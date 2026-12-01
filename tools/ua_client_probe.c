/* Independent test transport, fixed binary snapshots and framed stdio. */
#include "protocol/proto_ua_client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <fcntl.h>
#include <io.h>
#else
#include <sys/random.h>
#include <errno.h>
#endif
static int entropy(void *unused,uint8_t *out,size_t n)
{
    (void)unused;
#ifdef _WIN32
    return BCryptGenRandom(NULL,out,(ULONG)n,BCRYPT_USE_SYSTEM_PREFERRED_RNG)==0;
#else
    while(n) { ssize_t got=getrandom(out,n,0);if(got<0&&errno==EINTR) continue;if(got<=0) return 0;out+=got;n-=(size_t)got; }return 1;
#endif
}
static pc_span load(const char *path,uint8_t *out,size_t cap)
{ FILE *f=fopen(path,"rb");if(!f) return (pc_span){NULL,0};size_t n=fread(out,1,cap,f);int ok=!ferror(f)&&fgetc(f)==EOF;fclose(f);return (pc_span){out,ok?n:0}; }
static uint64_t monotonic(void)
{
#ifdef _WIN32
    LARGE_INTEGER counter,frequency;QueryPerformanceCounter(&counter);QueryPerformanceFrequency(&frequency);
    return (uint64_t)(counter.QuadPart/frequency.QuadPart)*1000+(uint64_t)(counter.QuadPart%frequency.QuadPart)*1000/(uint64_t)frequency.QuadPart;
#else
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
#endif
}
int main(int argc,char **argv)
{
    if(argc!=10&&argc!=11) return 3;
#ifdef _WIN32
    _setmode(_fileno(stdin),_O_BINARY);_setmode(_fileno(stdout),_O_BINARY);
#endif
    uint8_t own[4096],peer[4096],pem[6144],frame[8192],header[20],snapshot[256];char error[256]={0};
    ua_client_point points[]={ {.key="temperature",.name="Temperature",.node="ns=2;s=temperature",.type=11,.array_index=-1,.scale=1,.writable=1},
        {.key="readonly",.name="Read only",.node="ns=2;s=readonly",.type=6,.array_index=-1,.scale=1},
        {.key="enabled",.name="Enabled",.node="ns=2;s=enabled",.type=1,.array_index=-1,.scale=1,.writable=1} };
    int none=atoi(argv[8])==UA_NONE;pc_rsa_private *key=NULL;
    if(!none) { pc_span private=load(argv[2],pem,sizeof(pem));key=pc_rsa_private_pem(private);if(!key) return 4; }
    uint8_t ip[]={127,0,0,1};
    ua_client_config cfg={.security={.certificate=none?(pc_span){NULL,0}:load(argv[1],own,sizeof(own)),.peer_certificate=none?(pc_span){NULL,0}:load(argv[3],peer,sizeof(peer)),.private_key=key,
        .application_uri=argv[4],.peer_uri=argv[5],.peer_ip=ip,.peer_ip_size=4,.policy=(enum ua_policy)atoi(argv[8]),.mode=argc==11?(enum ua_security_mode)atoi(argv[10]):0,.random=entropy},
        .endpoint_url=argv[6],.namespace_uri=argv[7],.points=points,.point_count=3,.interval_ms=100,.timeout_ms=10000,.channel_lifetime_ms=4000,.subscribe=atoi(argv[9])};
    ua_client *c=ua_client_new(&cfg,monotonic(),(uint64_t)time(NULL)*1000,error,sizeof(error));
    if(!c) { fprintf(stderr,"UA client initialization: %s\n",error);pc_rsa_private_free(key);return 5; }
    int exit_code=0,first=1;
    while(fread(header,1,sizeof(header),stdin)==sizeof(header)) {
        ua_reader h=ua_read((pc_span){header,sizeof(header)});uint32_t n=ua_u32(&h);uint64_t now=ua_u64(&h),epoch=ua_u64(&h);int ok=1;
        if(n==UINT32_MAX) {
            if(fread(frame,1,12,stdin)!=12) { exit_code=6;break; }ua_reader r=ua_read((pc_span){frame,12});unsigned index=ua_u32(&r);double value=ua_double(&r);
            ok=ua_client_queue_write(c,&index,&value,1,epoch,epoch)&&ua_client_tick(c,now,epoch);
        } else if(first) { if(n) ok=0;first=0; }
        else if(n>sizeof(frame)||(n&&fread(frame,1,n,stdin)!=n)) ok=0;
        else ok=n?ua_client_frame(c,(pc_span){frame,n},now,epoch):ua_client_tick(c,now,epoch);
        pc_span output=ua_client_output(c);ua_writer w=ua_write(snapshot,sizeof(snapshot));ua_put32(&w,(uint32_t)output.size);
        ua_put32(&w,(unsigned)ua_client_state(c));ua_put32(&w,ua_client_error(c));ua_put64(&w,ua_client_revision(c));
        ua_write_status write=ua_client_last_write(c);ua_put32(&w,(unsigned)write.result);const ua_sample *v=ua_client_values(c);
        for(unsigned i=0;i<3;i++) { ua_put_double(&w,v[i].value);ua_put32(&w,v[i].status);ua_put64(&w,v[i].source_ms); }
        if(fwrite(snapshot,1,w.at,stdout)!=w.at||(output.size&&fwrite(output.data,1,output.size,stdout)!=output.size)||fflush(stdout)) { exit_code=7;break; }
        if(!ok) { fprintf(stderr,"UA client failed phase=%d code=%08x\n",ua_client_state(c),ua_client_error(c));exit_code=2;break; }
    }
    ua_client_free(c);pc_rsa_private_free(key);pc_wipe(pem,sizeof(pem));return exit_code;
}
