/* Development-only TLS echo listener. Binds loopback only, reads test identity
 * files only. Not an MQTT Broker and never changes production configuration. */
#include "tls_listener.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
static int entropy(void *owner,uint8_t *out,size_t size)
{
    (void)owner;while(size) { ssize_t n=getrandom(out,size,GRND_NONBLOCK);if(n<0&&errno==EINTR) continue;if(n<=0) return 0;out+=n;size-=(size_t)n; }return 1;
}
static int64_t wall(void *owner) { (void)owner;return (int64_t)time(NULL); }
static int echo(void *owner,uint64_t id,pc_span bytes)
{
    tls_listener *s=*(tls_listener **)owner;
    if(bytes.size==12&&pc_equal(bytes.data,"server-close",12)) { tls_listener_close(s,id);return 1; }
    return tls_listener_write(s,id,bytes)==1;
}
static pc_span read_file(const char *path,uint8_t *bytes,size_t capacity)
{
    FILE *file=fopen(path,"rb");if(!file) return (pc_span){0};
    size_t size=fread(bytes,1,capacity,file);int ok=!ferror(file)&&fgetc(file)==EOF;fclose(file);return ok?(pc_span){bytes,size}:(pc_span){0};
}
int main(int argc,char **argv)
{
    if(argc<3||argc>5) return 2;
    uint8_t pem[32768],key_pem[6144],der[PC_CHAIN_MAX][PC_CERT_MAX];
    pc_span certificates=read_file(argv[1],pem,sizeof(pem)),private=read_file(argv[2],key_pem,sizeof(key_pem));
    pc_rsa_private *key=pc_rsa_private_pem(private);pc_wipe(key_pem,sizeof(key_pem));
    tls_listener *listener=NULL;
    tls_listener_config cfg={.host=argc>=4&&!strcmp(argv[3],"ipv6")?"::1":"127.0.0.1",.max_connections=128,.max_handshakes=16,
        .handshakes_per_second=32,.handshake_timeout_ms=10000,.idle_timeout_ms=30000,.memory_budget=32u*1024u*1024u,
        .tls={.key=key,.wall_time=wall,.random=entropy},.plaintext=echo,.owner=&listener};
    while(certificates.size) {
        while(certificates.size&&(*certificates.data==' '||*certificates.data=='\r'||*certificates.data=='\n'||*certificates.data=='\t')) { certificates.data++;certificates.size--; }
        if(!certificates.size) break;
        size_t count=cfg.tls.chain_count,size=0,used=0;
        if(count==PC_CHAIN_MAX||!pc_certificate_pem(certificates,der[count],sizeof(der[count]),&size,&used)) { pc_rsa_private_free(key);return 3; }
        cfg.tls.chain[count]=(pc_span){der[count],size};cfg.tls.chain_count++;certificates.data+=used;certificates.size-=used;
    }
    unsigned seconds=argc==5?(unsigned)strtoul(argv[4],NULL,10):20;if(!seconds||seconds>600) { pc_rsa_private_free(key);return 2; }
#ifdef __SANITIZE_ADDRESS__
    cfg.handshake_timeout_ms=30000;
#endif
    if(argc>=4&&!strcmp(argv[3],"short")) cfg.handshake_timeout_ms=1000;
    if(argc>=4&&!strcmp(argv[3],"quota")) cfg.memory_budget=1;
    char error[160];listener=tls_listener_new(&cfg,error,sizeof(error));
    if(!listener) { fprintf(stderr,"%s\n",error);pc_rsa_private_free(key);return 3; }
    int fillers[64];unsigned filler_count=0;
    if(argc>=4&&!strcmp(argv[3],"fd-pressure")) {
        struct rlimit limit;if(getrlimit(RLIMIT_NOFILE,&limit)) return 4;
        limit.rlim_cur=64;if(setrlimit(RLIMIT_NOFILE,&limit)) return 4;
        while(filler_count<64) { int fd=open("/dev/null",O_RDONLY|O_CLOEXEC);if(fd<0) break;fillers[filler_count++]=fd; }
    }
    printf("{\"ready\":true,\"port\":%u}\n",tls_listener_port(listener));fflush(stdout);
    struct timespec start,current;(void)clock_gettime(CLOCK_MONOTONIC,&start);int status=0;
    do {
        if(tls_listener_poll(listener,25,64)<0) { status=4;break; }
        struct pollfd input={.fd=STDIN_FILENO,.events=POLLIN};
        if(poll(&input,1,0)>0&&(input.revents&(POLLIN|POLLHUP))) {
            char stop[16];ssize_t n=read(STDIN_FILENO,stop,sizeof(stop));
            if(n>=7&&!memcmp(stop,"release",7)&&filler_count) { while(filler_count) close(fillers[--filler_count]); }
            else if(n>=0) break;
        }
        (void)clock_gettime(CLOCK_MONOTONIC,&current);
    } while(current.tv_sec-start.tv_sec<(time_t)seconds);
    tls_listener_stats stats=tls_listener_snapshot(listener);
    printf("{\"accepted\":%llu,\"opened\":%llu,\"closed\":%llu,\"failed\":%llu,\"active_peak\":%u,\"stale_jobs\":%llu,\"cancelled_jobs\":%llu,\"owner_peak_bytes\":%zu,\"job_peak_bytes\":%zu,\"rejected\":%llu}\n",
        (unsigned long long)stats.accepted,(unsigned long long)stats.opened,(unsigned long long)stats.closed,(unsigned long long)stats.failed,
        stats.active_peak,(unsigned long long)stats.stale_jobs,(unsigned long long)stats.cancelled_jobs,stats.owner_peak_bytes,stats.job_peak_bytes,(unsigned long long)stats.rejected);fflush(stdout);
    while(filler_count) close(fillers[--filler_count]);
    tls_listener_free(listener);pc_rsa_private_free(key);pc_wipe(der,sizeof(der));return status;
}
