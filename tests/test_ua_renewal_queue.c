/* Public adapter APIs, real encrypted TCP peers and a controlled work queue.
 * A valid old-token Publish arrives during a slow OPN renewal. It must be
 * checked against its receive time; a request arriving after expiry must fail. */
#include "plugin_ua.h"
#include "protocol/proto_ua_client.h"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <assert.h>
#include <sys/random.h>
#include <unistd.h>

static long long clock_ms=1000000;
long long gw_now_ms(void) { return clock_ms; }
uint64_t gw_wall_ms(void) { struct timespec t;assert(clock_gettime(CLOCK_REALTIME,&t)==0);return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000; }
typedef struct { plugin_ua *server;plugin_work_item *pending;cJSON *data; } owner;
static void timer_io(void *o,unsigned ms) { (void)o;(void)ms; }
static void report_io(void *o,cJSON *data,int active) { owner *s=o;(void)active;cJSON_Delete(s->data);s->data=data; }
static int work_io(void *o,plugin_work_item *item) { owner *s=o;assert(!s->pending);s->pending=item;return 1; }
static void failed_io(void *o,const char *why) { (void)o;fprintf(stderr,"unexpected UA failure: %s\n",why);abort(); }
static int entropy(void *o,uint8_t *out,size_t n)
{ (void)o;while(n) { ssize_t got=getrandom(out,n,0);if(got<0&&errno==EINTR)continue;assert(got>0);out+=got;n-=(size_t)got; }return 1; }
static pc_span load(const char *path,uint8_t *out,size_t cap)
{ FILE *f=fopen(path,"rb");assert(f);size_t n=fread(out,1,cap,f);assert(!ferror(f)&&fgetc(f)==EOF);fclose(f);return (pc_span){out,n}; }
static void send_all(int fd,pc_span bytes)
{ assert(bytes.size);while(bytes.size) { ssize_t n=send(fd,bytes.data,bytes.size,MSG_NOSIGNAL);if(n<0&&errno==EINTR)continue;assert(n>0);bytes.data+=n;bytes.size-=(size_t)n; } }
static int connect_peer(unsigned port)
{ int fd=socket(AF_INET,SOCK_STREAM,0);assert(fd>=0);int one=1;assert(!setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&one,sizeof(one)));struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons((uint16_t)port),.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};assert(!connect(fd,(struct sockaddr *)&address,sizeof(address)));return fd; }
static void finish_work(owner *s)
{ if(s->pending) { plugin_work_item *item=s->pending;s->pending=NULL;item->execute(item->payload);plugin_ua_complete(s->server,item);plugin_work_item_free(item); } }
static void event(owner *s) { plugin_ua_event(s->server,0);finish_work(s); }
typedef struct { ua_client *client;int fd,rejected,allow_reject;uint32_t rejection;unsigned opens;uint8_t input[UA_CHUNK_MAX];size_t used; } peer;
static void pump(owner *s,peer *p)
{
    event(s);if(p->rejected)return;
    ssize_t n=recv(p->fd,p->input+p->used,sizeof(p->input)-p->used,MSG_DONTWAIT);
    if(n<0) { assert(errno==EAGAIN||errno==EWOULDBLOCK);return; }assert(n>0);p->used+=(size_t)n;
    for(;;) {
        int length=ua_tcp_length(p->input,p->used);assert(length>=0);if(!length||p->used<(size_t)length)break;
        int ok=ua_client_frame(p->client,(pc_span){p->input,(size_t)length},(uint64_t)clock_ms,(uint64_t)time(NULL)*1000);
        if(!ok) {
            if(length>=12&&!memcmp(p->input,"ERRF",4)) { ua_reader error=ua_read((pc_span){p->input+8,4});p->rejection=ua_u32(&error); }
            fprintf(stderr,"peer rejection wire=0x%08X client=0x%08X opens=%u clock=%lld\n",p->rejection,ua_client_error(p->client),p->opens,clock_ms);assert(p->allow_reject);p->rejected=1;return;
        }
        if(!memcmp(p->input,"OPN",3))p->opens++;
        memmove(p->input,p->input+length,p->used-(size_t)length);p->used-=(size_t)length;
        pc_span output=ua_client_output(p->client);if(output.size)send_all(p->fd,output);
    }
}
int main(int argc,char **argv)
{
    assert(argc==6);int partial=!strcmp(argv[5],"partial"),late=partial||!strcmp(argv[5],"late");assert(late||!strcmp(argv[5],"timely"));
    uint8_t json[49153]={0},cd[4096],sd[4096],pem[6144];assert(load(argv[1],json,sizeof(json)-1).size);
    cJSON *cfg=cJSON_Parse((const char *)json),*def=cJSON_Parse("{\"protocol\":\"opcua-server\"}");assert(cfg&&def);
    const char *url=cJSON_GetObjectItemCaseSensitive(cfg,"endpointUrl")->valuestring;unsigned port=0;assert(sscanf(url,"opc.tcp://127.0.0.1:%u",&port)==1);
    owner s={0};plugin_native_io io={.timer=timer_io,.work=work_io,.report=report_io,.failed=failed_io};s.server=plugin_ua_new(def,cfg,io,&s,0);assert(s.server);event(&s);
    pc_rsa_private *key=pc_rsa_private_pem(load(argv[3],pem,sizeof(pem)));assert(key);uint8_t ip[]={127,0,0,1};char error[256];
    ua_client_point point={.key="p",.name="Point",.node="ns=2;s=p",.type=11,.array_index=-1,.scale=1};
    ua_client_config client_cfg={.security={.certificate=load(argv[2],cd,sizeof(cd)),.peer_certificate=load(argv[4],sd,sizeof(sd)),.private_key=key,
        .application_uri="urn:gateway:test:client",.peer_uri="urn:gateway:test:server",.peer_ip=ip,.peer_ip_size=4,.policy=UA_AES256_PSS,.random=entropy},
        .endpoint_url=url,.namespace_uri="urn:gateway:test:renewal",.points=&point,.point_count=1,.interval_ms=60000,.timeout_ms=60000,.channel_lifetime_ms=30000,.subscribe=1};
    peer p={.fd=connect_peer(port),.allow_reject=late};p.client=ua_client_new(&client_cfg,(uint64_t)clock_ms,(uint64_t)time(NULL)*1000,error,sizeof(error));assert(p.client);send_all(p.fd,ua_client_output(p.client));
    for(unsigned i=0;i<1000&&ua_client_state(p.client)!=UA_READY;i++) { clock_ms+=10;pump(&s,&p);usleep(1000); }
    assert(ua_client_state(p.client)==UA_READY&&ua_client_values(p.client)[0].status==0&&ua_client_values(p.client)[0].value==1&&p.opens==1);
    /* First send renewal. The independent Publish may use the old token while
     * OPN is still in flight; its sequence follows the OPN on the same stream. */
    clock_ms=1023000;assert(ua_client_tick(p.client,(uint64_t)clock_ms,(uint64_t)time(NULL)*1000));
    pc_span renew=ua_client_output(p.client);assert(renew.size&&!memcmp(renew.data,"OPN",3));send_all(p.fd,renew);
    for(unsigned i=0;i<50&&!s.pending;i++) { plugin_ua_event(s.server,0);usleep(1000); }assert(s.pending);
    clock_ms=1023500;assert(ua_client_tick(p.client,(uint64_t)clock_ms,(uint64_t)time(NULL)*1000));
    pc_span publish=ua_client_output(p.client);assert(publish.size&&!memcmp(publish.data,"MSG",3));
    if(partial) {
        clock_ms=1029500;size_t half=publish.size/2;send_all(p.fd,(pc_span){publish.data,half});
        for(unsigned i=0;i<8;i++) { plugin_ua_event(s.server,0);usleep(1000); }
        clock_ms=1031000;send_all(p.fd,(pc_span){publish.data+half,publish.size-half});
    } else { if(late)clock_ms=1031000;send_all(p.fd,publish); }
    for(unsigned i=0;i<8;i++) { plugin_ua_event(s.server,0);usleep(1000); }
    /* Hold the worker until after the old token's 30s expiry. */
    clock_ms=1032000;finish_work(&s);
    for(unsigned i=0;i<1000&&p.opens<2&&!p.rejected;i++) { pump(&s,&p);usleep(1000); }
    assert(p.opens==2);
    if(late) {
        for(unsigned i=0;i<1000&&!p.rejected;i++) { pump(&s,&p);usleep(1000); }
        assert(p.rejected&&ua_client_state(p.client)==UA_CLIENT_FAILED&&p.rejection==UINT32_C(0x80130000));
    } else {
        for(unsigned i=0;i<8;i++)pump(&s,&p);
        assert(ua_client_queue_browse(p.client,"i=85",0,7));assert(ua_client_tick(p.client,(uint64_t)clock_ms,(uint64_t)time(NULL)*1000));send_all(p.fd,ua_client_output(p.client));
        for(unsigned i=0;i<1000&&ua_client_browse_result(p.client)->pending;i++) { pump(&s,&p);usleep(1000); }
        const ua_browse_result *result=ua_client_browse_result(p.client);assert(result->id==7&&!result->pending&&!result->status&&ua_client_state(p.client)==UA_READY);
    }
    close(p.fd);ua_client_free(p.client);plugin_ua_free(s.server);plugin_work_item_free(s.pending);cJSON_Delete(s.data);cJSON_Delete(cfg);cJSON_Delete(def);pc_rsa_private_free(key);pc_wipe(pem,sizeof(pem));pc_wipe(json,sizeof(json));
    puts(late?"PASS expired-on-arrival old-token Publish is rejected":"PASS old-token Publish received during blocked renewal survives later processing and authenticates a new-token Browse");return 0;
}
