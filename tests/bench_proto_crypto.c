#include "proto_crypto.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static double seconds(void)
{
    struct timespec t; assert(clock_gettime(CLOCK_MONOTONIC,&t)==0);
    return (double)t.tv_sec+(double)t.tv_nsec/1e9;
}
int main(void)
{
    static const size_t sizes[]={64,512,4096,16384};
    uint8_t plain[16384],out[16384],tag[16],nonce[12]={0},key[16]={0},aad[13]={0};
    memset(plain,0x5a,sizeof(plain)); volatile uint8_t check=0;
    for (unsigned trial=0; trial<4; trial++) {
        pc_aes aes; key[0]=(uint8_t)trial; assert(pc_aes_init(&aes,key,16));
        uint64_t loops=0; double start=seconds(),elapsed=0;
        do {
            for (unsigned batch=0; batch<16; batch++) {
                for (unsigned i=0; i<8; i++) nonce[11-i]=(uint8_t)(loops>>(8*i));
                assert(pc_gcm_seal(&aes,nonce,(pc_span){aad,13},plain,out,sizes[trial],tag));
                check^=tag[loops%16]; loops++;
            }
            elapsed=seconds()-start;
        } while (elapsed<0.25);
        printf("{\"backend\":\"%s\",\"plaintext_bytes\":%zu,\"records\":%llu,\"seconds\":%.6f,\"mib_per_second\":%.3f}\n",
               pc_aes_backend(),sizes[trial],(unsigned long long)loops,elapsed,(double)loops*sizes[trial]/elapsed/1048576.0);
    }
    (void)check; return 0;
}
