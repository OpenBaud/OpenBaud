#include "proto_x509.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pc_span certificate(const char *path, uint8_t der[PC_CERT_MAX])
{
    FILE *file=fopen(path,"rb"); assert(file);
    uint8_t pem[32768]; size_t n=fread(pem,1,sizeof(pem),file); assert(!ferror(file)); fclose(file);
    size_t size,consumed; assert(pc_certificate_pem((pc_span){pem,n},der,PC_CERT_MAX,&size,&consumed));
    assert(consumed<=n); return (pc_span){der,size};
}
int main(int argc, char **argv)
{
    assert(argc==3);
    uint8_t leaf_der[PC_CERT_MAX],root_der[PC_CERT_MAX],changed[PC_CERT_MAX+1]; char error[160];
    pc_span leaf=certificate(argv[1],leaf_der),root=certificate(argv[2],root_der); pc_certificate parsed;
    assert(pc_certificate_parse(leaf,&parsed,error,sizeof(error)));
    int64_t now=parsed.not_before+1; assert(now<=parsed.not_after);
    pc_identity id={0}; id.dns="localhost"; id.eku=PC_EKU_SERVER; pc_rsa key;
    assert(pc_certificate_chain(&leaf,1,&root,1,&id,now,&key,error,sizeof(error)));
    static const uint8_t ip[4]={127,0,0,1}; id.dns=NULL; id.ip=ip; id.ip_size=4;
    assert(pc_certificate_chain(&leaf,1,&root,1,&id,now,&key,error,sizeof(error)));
    id.ip=NULL; id.ip_size=0; id.dns="wrong.example.test";
    assert(!pc_certificate_chain(&leaf,1,&root,1,&id,now,&key,error,sizeof(error)));
    id.dns="localhost";
    assert(!pc_certificate_chain(&leaf,1,&root,1,&id,parsed.not_before-1,&key,error,sizeof(error)));
    assert(!pc_certificate_chain(&leaf,1,&root,1,&id,parsed.not_after+1,&key,error,sizeof(error)));
    for (size_t i=0; i<leaf.size; i++) {
        pc_certificate temporary;
        assert(!pc_certificate_parse((pc_span){leaf.data,i},&temporary,error,sizeof(error)));
    }
    memcpy(changed,leaf.data,leaf.size); changed[leaf.size]=0;
    assert(!pc_certificate_parse((pc_span){changed,leaf.size+1},&parsed,error,sizeof(error)));
    changed[1]=0x80; assert(!pc_certificate_parse((pc_span){changed,leaf.size},&parsed,error,sizeof(error)));
    uint32_t rng=0x63657274;
    for (unsigned i=0; i<320; i++) {
        memcpy(changed,leaf.data,leaf.size); rng^=rng<<13; rng^=rng>>17; rng^=rng<<5;
        size_t offset=rng%leaf.size; changed[offset]^=(uint8_t)(1u<<(i%8));
        pc_span corrupted={changed,leaf.size};
        assert(!pc_certificate_chain(&corrupted,1,&root,1,&id,now,&key,error,sizeof(error)));
    }
    for (unsigned trial=0; trial<3000; trial++) {
        size_t n=trial%2048;
        for (size_t i=0; i<n; i++) { rng^=rng<<13; rng^=rng>>17; rng^=rng<<5; changed[i]=(uint8_t)rng; }
        assert(!pc_certificate_parse((pc_span){changed,n},&parsed,error,sizeof(error)));
    }
    puts("X.509 identity/time/signature/truncation/mutation boundaries passed"); return 0;
}
