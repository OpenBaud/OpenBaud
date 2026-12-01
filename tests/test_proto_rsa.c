/* Test-only key importer/signing oracle adapter. No OpenSSL runtime linkage. */
#include "proto_crypto.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#ifdef PC_RSA_TEST_FAULT
int pc_rsa_test_fault;
#endif
static double now_ms(void) { struct timespec t;(void)clock_gettime(CLOCK_MONOTONIC,&t);return (double)t.tv_sec*1000+(double)t.tv_nsec/1000000; }
static int entropy(void *owner,uint8_t *out,size_t size)
{
    unsigned *calls=owner;(*calls)++;
    while(size) { ssize_t n=getrandom(out,size,0);if(n<0&&errno==EINTR) continue;if(n<=0) return 0;out+=n;size-=(size_t)n; }
    return 1;
}
static int no_entropy(void *owner,uint8_t *out,size_t size) { (void)owner;(void)out;(void)size;return 0; }
static int zero_entropy(void *owner,uint8_t *out,size_t size) { (void)owner;memset(out,0,size);return 1; }
static pc_span read_file(const char *name,uint8_t *out,size_t size)
{
    FILE *file=fopen(name,"rb");assert(file);size_t n=fread(out,1,size,file);assert(!ferror(file)&&fgetc(file)==EOF);fclose(file);return (pc_span){out,n};
}
int main(int argc,char **argv)
{
    assert(argc==3||argc==4);uint8_t pem[6144],der[4097],digest[32],signature[PC_RSA_BYTES],again[PC_RSA_BYTES];
    pc_span p=read_file(argv[1],pem,sizeof(pem)),d=read_file(argv[2],der,sizeof(der)-1);
    pc_rsa_private *key=pc_rsa_private_pem(p),*other=pc_rsa_private_der(d);assert(key);
    const pc_rsa *pub=pc_rsa_private_public(key);pc_rsa public_key=*pub;
    if(argc==4) {
        assert(!strcmp(argv[3],"--fault"));unsigned count=0;
        assert(pc_sha256_hash("pure c server signing",21,digest));memset(signature,0x5a,sizeof(signature));
        assert(!other||!pc_rsa_sha256_sign(other,digest,entropy,&count,signature,sizeof(signature)));
        for(size_t i=0;i<sizeof(signature);i++) assert(signature[i]==0x5a);
        pc_rsa_private_free(key);pc_rsa_private_free(other);pc_wipe(pem,sizeof(pem));pc_wipe(der,sizeof(der));
        puts("private key fault rejected without releasing signature");return 0;
    }
    assert(other);
    assert(pub->size==pc_rsa_private_public(other)->size&&pc_equal(pub->modulus,pc_rsa_private_public(other)->modulus,pub->size));
    pc_rsa_private_free(other);
    assert(pc_sha256_hash("pure c server signing",21,digest));unsigned calls=0;
    double start=now_ms();assert(pc_rsa_sha256_sign(key,digest,entropy,&calls,signature,sizeof(signature))&&calls);double sign_ms=now_ms()-start;
    assert(pc_rsa_sha256_verify(pub,digest,(pc_span){signature,pub->size}));
    pc_rsa_private *copy=pc_rsa_private_clone(key);assert(copy);pc_rsa_private_free(key);key=copy;
    assert(pc_rsa_sha256_sign(key,digest,entropy,&calls,again,sizeof(again))&&pc_equal(signature,again,public_key.size));
    memset(again,0x5a,sizeof(again));assert(!pc_rsa_sha256_sign(key,digest,no_entropy,NULL,again,sizeof(again)));
    for(size_t i=0;i<sizeof(again);i++) assert(again[i]==0x5a);
    assert(!pc_rsa_sha256_sign(key,digest,zero_entropy,NULL,again,sizeof(again)));
    for(size_t i=0;i<sizeof(again);i++) assert(again[i]==0x5a);
    assert(!pc_rsa_sha256_sign(key,digest,entropy,&calls,again,public_key.size-1));
#ifdef PC_RSA_TEST_FAULT
    pc_rsa_test_fault=1;assert(!pc_rsa_sha256_sign(key,digest,entropy,&calls,again,sizeof(again)));pc_rsa_test_fault=0;
    for(size_t i=0;i<sizeof(again);i++) assert(again[i]==0x5a);
#endif
    signature[public_key.size/2]^=1;assert(!pc_rsa_sha256_verify(&public_key,digest,(pc_span){signature,public_key.size}));signature[public_key.size/2]^=1;
    for(size_t n=0;n<d.size;n++) assert(!pc_rsa_private_der((pc_span){der,n}));
    der[d.size]=0;assert(!pc_rsa_private_der((pc_span){der,d.size+1}));
    for(size_t i=0;i<d.size;i+=7) { der[i]^=0x80;other=pc_rsa_private_der(d);pc_rsa_private_free(other);der[i]^=0x80; }
    printf("{\"bits\":%zu,\"entropy_calls\":%u,\"key_bytes\":%zu,\"sign_ms\":%.3f,\"signature\":\"",public_key.size*8,calls,pc_rsa_private_memory(key),sign_ms);
    for(size_t i=0;i<public_key.size;i++) printf("%02x",signature[i]);
    puts("\"}");
    pc_rsa_private_free(key);pc_wipe(pem,sizeof(pem));pc_wipe(der,sizeof(der));pc_wipe(digest,sizeof(digest));pc_wipe(signature,sizeof(signature));return 0;
}
