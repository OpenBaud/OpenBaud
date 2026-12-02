/* Real UA TCP sockets and authenticated C peers, with a deliberately full work
 * queue and a controlled clock. No private adapter state is accessed. */
#include "plugin_ua.h"
#include "protocol/proto_ua_client.h"
#include <arpa/inet.h>
#include <assert.h>
#include <sys/random.h>
#include <unistd.h>

static long long clock_ms=1000000;
long long gw_now_ms(void) { return clock_ms; }
uint64_t gw_wall_ms(void) { struct timespec t;assert(clock_gettime(CLOCK_REALTIME,&t)==0);return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000; }
typedef struct { plugin_ua *server;plugin_work_item *pending;cJSON *data;unsigned blocked;int block; } owner;
static void timer_io(void *o,unsigned ms) { (void)o;(void)ms; }
static void report_io(void *o,cJSON *data,int active) { owner *s=o;(void)active;cJSON_Delete(s->data);s->data=data; }
static int work_io(void *o,plugin_work_item *item)
{ owner *s=o;if(s->block) { s->blocked++;return 0; }assert(!s->pending);s->pending=item;return 1; }
static void failed_io(void *o,const char *why) { (void)o;fprintf(stderr,"unexpected UA adapter failure: %s\n",why);abort(); }
static int entropy(void *o,uint8_t *out,size_t n)
{ (void)o;while(n) { ssize_t got=getrandom(out,n,0);if(got<0&&errno==EINTR)continue;assert(got>0);out+=got;n-=(size_t)got; }return 1; }
static pc_span load(const char *path,uint8_t *out,size_t cap)
{ FILE *f=fopen(path,"rb");assert(f);size_t n=fread(out,1,cap,f);assert(!ferror(f)&&fgetc(f)==EOF);fclose(f);return (pc_span){out,n}; }
static void send_all(int fd,pc_span bytes)
{ while(bytes.size) { ssize_t n=send(fd,bytes.data,bytes.size,MSG_NOSIGNAL);if(n<0&&errno==EINTR)continue;assert(n>0);bytes.data+=n;bytes.size-=(size_t)n; } }
static int connect_peer(unsigned port)
{ int fd=socket(AF_INET,SOCK_STREAM,0);assert(fd>=0);struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons((uint16_t)port),.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};assert(!connect(fd,(struct sockaddr *)&address,sizeof(address)));return fd; }
static void event(owner *s)
{
    plugin_ua_event(s->server,0);
    if(s->pending) { plugin_work_item *item=s->pending;s->pending=NULL;item->execute(item->payload);plugin_ua_complete(s->server,item);plugin_work_item_free(item); }
}
static void open_socket(int fd)
{ uint8_t byte;ssize_t n=recv(fd,&byte,1,MSG_DONTWAIT|MSG_PEEK);assert(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)); }
static void closed_socket(int fd)
{ uint8_t byte;ssize_t n=recv(fd,&byte,1,MSG_DONTWAIT);assert(!n||(n<0&&errno==ECONNRESET)); }
typedef struct { ua_client *client;int fd;uint8_t input[UA_CHUNK_MAX];size_t used; } peer;
static void pump(owner *s,peer *p)
{
    event(s);ssize_t n=recv(p->fd,p->input+p->used,sizeof(p->input)-p->used,MSG_DONTWAIT);
    if(n<0) { assert(errno==EAGAIN||errno==EWOULDBLOCK);return; }assert(n>0);p->used+=(size_t)n;
    for(;;) {
        int length=ua_tcp_length(p->input,p->used);assert(length>=0);if(!length||p->used<(size_t)length)break;
        assert(ua_client_frame(p->client,(pc_span){p->input,(size_t)length},(uint64_t)clock_ms,(uint64_t)time(NULL)*1000));
        memmove(p->input,p->input+length,p->used-(size_t)length);p->used-=(size_t)length;send_all(p->fd,ua_client_output(p->client));
    }
}
int main(int argc,char **argv)
{
    assert(argc==5);uint8_t json[49153]={0},cd[4096],sd[4096],pem[6144];assert(load(argv[1],json,sizeof(json)-1).size);
    cJSON *cfg=cJSON_Parse((const char *)json),*def=cJSON_Parse("{\"protocol\":\"opcua-server\"}");assert(cfg&&def);
    const char *url=cJSON_GetObjectItemCaseSensitive(cfg,"endpointUrl")->valuestring;unsigned port=0;assert(sscanf(url,"opc.tcp://127.0.0.1:%u",&port)==1);
    owner s={.block=1};plugin_native_io io={.timer=timer_io,.work=work_io,.report=report_io,.failed=failed_io};s.server=plugin_ua_new(def,cfg,io,&s,0);assert(s.server);event(&s);
    pc_rsa_private *key=pc_rsa_private_pem(load(argv[3],pem,sizeof(pem)));assert(key);uint8_t ip[]={127,0,0,1};char error[256];
    ua_client_point point={.key="p",.name="Point",.node="ns=2;s=p",.type=11,.array_index=-1,.scale=1};
    ua_client_config client_cfg={.security={.certificate=load(argv[2],cd,sizeof(cd)),.peer_certificate=load(argv[4],sd,sizeof(sd)),.private_key=key,
        .application_uri="urn:gateway:test:client",.peer_uri="urn:gateway:test:server",.peer_ip=ip,.peer_ip_size=4,.policy=UA_AES256_PSS,.random=entropy},
        .endpoint_url=url,.namespace_uri="urn:gateway:test:backpressure",.points=&point,.point_count=1,.interval_ms=100,.timeout_ms=60000,.channel_lifetime_ms=600000};
    peer p={.fd=connect_peer(port)};p.client=ua_client_new(&client_cfg,(uint64_t)clock_ms,(uint64_t)time(NULL)*1000,error,sizeof(error));assert(p.client);send_all(p.fd,ua_client_output(p.client));
    for(unsigned i=0;i<1000&&!s.blocked;i++) { pump(&s,&p);usleep(1000); }assert(s.blocked&&ua_client_state(p.client)==UA_WAIT_OPEN);
    clock_ms+=5200;event(&s);open_socket(p.fd);assert(s.blocked>1);
    s.block=0;
    for(unsigned i=0;i<1000&&ua_client_state(p.client)!=UA_READY;i++) { clock_ms+=10;pump(&s,&p);usleep(1000); }
    assert(ua_client_state(p.client)==UA_READY&&ua_client_values(p.client)[0].status==0&&ua_client_values(p.client)[0].value==1);
    /* Trickle bytes must not restart a partial header's assembly deadline. */
    int slow=connect_peer(port);send_all(slow,(pc_span){(const uint8_t *)"H",1});for(unsigned i=0;i<4;i++)event(&s);
    clock_ms+=4500;send_all(slow,(pc_span){(const uint8_t *)"E",1});for(unsigned i=0;i<4;i++)event(&s);clock_ms+=700;for(unsigned i=0;i<4;i++)event(&s);
    closed_socket(slow);open_socket(p.fd);close(slow);
    /* Completing the header after 5s cannot erase its first-byte deadline. */
    ua_client *late_client=ua_client_new(&client_cfg,(uint64_t)clock_ms,(uint64_t)time(NULL)*1000,error,sizeof(error));assert(late_client);
    pc_span hello=ua_client_output(late_client);assert(hello.size>8);int completed_late=connect_peer(port);
    send_all(completed_late,(pc_span){hello.data,1});for(unsigned i=0;i<4;i++)event(&s);
    clock_ms+=5100;send_all(completed_late,(pc_span){hello.data+1,hello.size-1});for(unsigned i=0;i<4;i++)event(&s);
    closed_socket(completed_late);close(completed_late);ua_client_free(late_client);
    /* Waiting for the first message still has the independent setup cap. */
    int idle=connect_peer(port);for(unsigned i=0;i<4;i++)event(&s);clock_ms+=30001;for(unsigned i=0;i<4;i++)event(&s);closed_socket(idle);close(idle);
    close(p.fd);ua_client_free(p.client);plugin_ua_free(s.server);plugin_work_item_free(s.pending);cJSON_Delete(s.data);cJSON_Delete(cfg);cJSON_Delete(def);pc_rsa_private_free(key);pc_wipe(pem,sizeof(pem));pc_wipe(json,sizeof(json));
    puts("PASS real UA adapter: complete encrypted OPN survives 5.2s queue backpressure; partial trickle and late header completion expire at 5s; idle setup expires at 30s");return 0;
}
