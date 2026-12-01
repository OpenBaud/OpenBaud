/* Test transport: length/time framed stdio, no production listener or writes. */
#include "protocol/proto_ua_server.h"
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
int main(int argc,char **argv)
{
    if(argc!=9&&argc!=10) return 3;
#ifdef _WIN32
    _setmode(_fileno(stdin),_O_BINARY);_setmode(_fileno(stdout),_O_BINARY);
#endif
    uint8_t own[4096],peer[4096],pem[6144],frame[8192],header[20];char error[256];
    ua_server_point points[]={ {.key="temperature",.name="Temperature",.type=11,.writable=1,.initial=21.5},
        {.key="readonly",.name="Read only",.type=6,.initial=7}, {.key="enabled",.name="Enabled",.type=1,.writable=1,.initial=0} };
    int none=atoi(argv[8])==UA_NONE;pc_rsa_private *key=NULL;
    if(!none) { pc_span private=load(argv[2],pem,sizeof(pem));key=pc_rsa_private_pem(private);if(!key) return 4; }
    ua_server_config cfg={.security={.certificate=none?(pc_span){NULL,0}:load(argv[1],own,sizeof(own)),.peer_certificate=none?(pc_span){NULL,0}:load(argv[3],peer,sizeof(peer)),
        .private_key=key,.application_uri=argv[4],.peer_uri=argv[5],.policy=(enum ua_policy)atoi(argv[8]),.mode=argc==10?(enum ua_security_mode)atoi(argv[9]):0,.server=1,.random=entropy},
        .endpoint_url=argv[6],.namespace_uri=argv[7],.points=points,.point_count=3,.allow_write=1};
    ua_server *s=ua_server_new(&cfg,1,(uint64_t)time(NULL)*1000,error,sizeof(error));
    if(!s) { fprintf(stderr,"UA initialization: %s\n",error);pc_rsa_private_free(key);return 5; }
    int exit_code=0;
    while(fread(header,1,sizeof(header),stdin)==sizeof(header)) {
        ua_reader h=ua_read((pc_span){header,sizeof(header)});uint32_t n=ua_u32(&h);uint64_t now=ua_u64(&h),epoch=ua_u64(&h);
        if(n>sizeof(frame)||(n&&fread(frame,1,n,stdin)!=n)) { exit_code=6;break; }
        int ok=n?ua_server_frame(s,(pc_span){frame,n},now,epoch):ua_server_tick(s,now,epoch);
        if(!ok) { fprintf(stderr,"UA rejected %.3s frame %u at %llu\n",n?(char *)frame:"TIC",n,(unsigned long long)now);exit_code=2;break; }
        pc_span output=ua_server_output(s);uint8_t size[4];ua_writer w=ua_write(size,4);ua_put32(&w,(uint32_t)output.size);
        if(fwrite(size,1,4,stdout)!=4||(output.size&&fwrite(output.data,1,output.size,stdout)!=output.size)||fflush(stdout)) { exit_code=7;break; }
    }
    ua_server_free(s);pc_rsa_private_free(key);pc_wipe(pem,sizeof(pem));return exit_code;
}
