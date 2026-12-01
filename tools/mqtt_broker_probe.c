/* Test-only loopback MQTT/TLS Broker. Test credentials only. */
#include "tls_listener.h"
#include "protocol/proto_broker.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>
typedef struct { tls_listener *tls;pc_broker *broker;uint64_t paused[1024]; } host;
static uint64_t now_ms(void) { struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000; }
static int entropy(void *p,uint8_t *out,size_t size)
{
    (void)p;while(size) { ssize_t n=getrandom(out,size,GRND_NONBLOCK);if(n<0&&errno==EINTR) continue;if(n<=0) return 0;out+=n;size-=(size_t)n; }return 1;
}
static int64_t wall(void *p) { (void)p;return (int64_t)time(NULL); }
static int equal(pc_span s,const char *text) { return s.size==strlen(text)&&pc_equal(s.data,text,s.size); }
static uint64_t authenticate(void *p,pc_span client,pc_span user,pc_span pass)
{ (void)p;(void)client;return equal(pass,"test-password")?(equal(user,"test-user")?1:equal(user,"limited")?2:0):0; }
static int authorize(void *p,uint64_t account,pc_span name,enum pc_broker_permission op)
{
    (void)p;if(account==1) return 1;
    if(account!=2) return 0;
    if(op==PC_BROKER_SUBSCRIBE) return 1; /* Deliberately broad filter; delivery ACL still applies. */
    return name.size>=8&&!memcmp(name.data,"allowed/",8);
}
static int send_plain(void *p,uint64_t id,pc_span data) { return tls_listener_write(((host *)p)->tls,id,data); }
static void close_peer(void *p,uint64_t id) { tls_listener_close(((host *)p)->tls,id); }
static int input(void *p,uint64_t id,pc_span data)
{
    host *h=p;if(!pc_broker_input(h->broker,id,data)) return 0;
    if(pc_broker_step(h->broker,now_ms(),64)<0) return 0;
    int pause=pc_broker_pause_read(h->broker,id);h->paused[(id&65535)-1]=pause?id:0;
    return tls_listener_pause_read(h->tls,id,pause);
}
static void event(void *p,uint64_t id,int open,const char *reason)
{
    host *h=p;(void)reason;
    if(open) { if(!pc_broker_open(h->broker,id,now_ms())) tls_listener_close(h->tls,id); }
    else { if(h->paused[(id&65535)-1]==id) h->paused[(id&65535)-1]=0;pc_broker_closed(h->broker,id); }
}
static pc_span read_file(const char *path,uint8_t *out,size_t cap)
{
    FILE *file=fopen(path,"rb");if(!file) return (pc_span){0};size_t n=fread(out,1,cap,file);int ok=!ferror(file)&&fgetc(file)==EOF;fclose(file);return ok?(pc_span){out,n}:(pc_span){0};
}
int main(int argc,char **argv)
{
    if(argc<3||argc>4) return 2;
    host h={0};
    uint8_t cert_pem[32768],key_pem[6144],der[PC_CHAIN_MAX][PC_CERT_MAX];
    pc_span cert=read_file(argv[1],cert_pem,sizeof(cert_pem)),private=read_file(argv[2],key_pem,sizeof(key_pem));
    pc_rsa_private *key=pc_rsa_private_pem(private);pc_wipe(key_pem,sizeof(key_pem));
    pc_broker_config bc={.connections=128,.sessions=256,.subscriptions=4096,.subscriptions_per_session=32,
        .queued_per_session=64,.inflight_per_session=16,.retained=256,.queued_bytes_per_session=262144,
        .memory_budget=16u*1024u*1024u,.connect_timeout_ms=10000,.blocked_timeout_ms=5000,
        .authenticate=authenticate,.authorize=authorize,.send=send_plain,.close=close_peer,.owner=&h};
    if(argc==4&&!strcmp(argv[3],"small")) { bc.queued_per_session=2;bc.inflight_per_session=2; }
    if(argc==4&&!strcmp(argv[3],"scale")) { bc.connections=1024;bc.sessions=2048;bc.subscriptions=8192;bc.memory_budget=64u*1024u*1024u; }
    h.broker=pc_broker_new(&bc);if(!h.broker) { pc_rsa_private_free(key);return 3; }
    tls_listener_config cfg={.host="127.0.0.1",.max_connections=128,.max_handshakes=16,.handshakes_per_second=64,
        .handshake_timeout_ms=30000,.idle_timeout_ms=180000,.memory_budget=32u*1024u*1024u,
        .tls={.key=key,.wall_time=wall,.random=entropy},.plaintext=input,.event=event,.owner=&h};
    if(argc==4&&!strcmp(argv[3],"scale")) { cfg.max_connections=1024;cfg.memory_budget=256u*1024u*1024u; }
    while(cert.size) {
        while(cert.size&&(*cert.data==' '||*cert.data=='\n'||*cert.data=='\r'||*cert.data=='\t')) { cert.data++;cert.size--; }
        if(!cert.size) break;
        size_t i=cfg.tls.chain_count,n=0,used=0;
        if(i==PC_CHAIN_MAX||!pc_certificate_pem(cert,der[i],sizeof(der[i]),&n,&used)) { pc_broker_free(h.broker);pc_rsa_private_free(key);return 3; }
        cfg.tls.chain[i]=(pc_span){der[i],n};cfg.tls.chain_count++;cert.data+=used;cert.size-=used;
    }
    char error[160];h.tls=tls_listener_new(&cfg,error,sizeof(error));
    if(!h.tls) { fprintf(stderr,"%s\n",error);pc_broker_free(h.broker);pc_rsa_private_free(key);return 3; }
    printf("{\"ready\":true,\"port\":%u}\n",tls_listener_port(h.tls));fflush(stdout);
    uint64_t end=now_ms()+300000;int result=0;
    while(now_ms()<end) {
        if(tls_listener_poll(h.tls,5,128)<0||pc_broker_step(h.broker,now_ms(),64)<0) { result=4;break; }
        for(unsigned i=0;i<bc.connections;i++) if(h.paused[i]&&!pc_broker_pause_read(h.broker,h.paused[i])) {
            (void)tls_listener_pause_read(h.tls,h.paused[i],0);h.paused[i]=0;
        }
        struct pollfd fd={.fd=STDIN_FILENO,.events=POLLIN};if(poll(&fd,1,0)>0&&(fd.revents&(POLLIN|POLLHUP))) { char v[16];if(read(STDIN_FILENO,v,sizeof(v))>=0) break; }
    }
    pc_broker_stats s=pc_broker_snapshot(h.broker);tls_listener_stats t=tls_listener_snapshot(h.tls);
    printf("{\"connections\":%u,\"sessions\":%u,\"subscriptions\":%u,\"retained\":%u,\"queued\":%u,\"inbound_qos2\":%u,\"published\":%llu,\"delivered\":%llu,\"denied\":%llu,\"auth_refused\":%llu,\"blocked\":%llu,\"will_dropped\":%llu,\"memory_bytes\":%zu,\"peak_bytes\":%zu,\"tls_opened\":%llu,\"job_peak_bytes\":%zu}\n",
        s.connections,s.sessions,s.subscriptions,s.retained,s.queued,s.inbound_qos2,(unsigned long long)s.published,(unsigned long long)s.delivered,
        (unsigned long long)s.denied,(unsigned long long)s.auth_refused,(unsigned long long)s.blocked,(unsigned long long)s.will_dropped,s.memory_bytes,s.peak_bytes,
        (unsigned long long)t.opened,t.job_peak_bytes);fflush(stdout);
    tls_listener_free(h.tls);pc_broker_free(h.broker);pc_rsa_private_free(key);pc_wipe(der,sizeof(der));return result;
}
