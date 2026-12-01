/* Independently implemented RFC 8017 encodings; no crypto library calls. */
#include "proto_ua_crypto.h"
#include "proto_bignum.h"
#include <string.h>

static uint32_t rol(uint32_t x,unsigned n) { return x<<n|x>>(32-n); }
int pc_sha1_hash(const void *data,size_t size,uint8_t out[20])
{
    if((!data&&size)||!out||size>1048576) return 0;
    const uint8_t *p=data;uint32_t h[5]={0x67452301,0xefcdab89,0x98badcfe,0x10325476,0xc3d2e1f0},w[80];
    size_t blocks=(size+9+63)/64;uint8_t block[64];
    for(size_t b=0;b<blocks;b++) {
        for(size_t i=0;i<64;i++) {
            size_t at=b*64+i;block[i]=at<size?p[at]:at==size?128:0;
            if(at>=blocks*64-8) block[i]=(uint8_t)(((uint64_t)size*8)>>(8*(blocks*64-1-at)));
        }
        for(unsigned i=0;i<16;i++) w[i]=(uint32_t)block[i*4]<<24|(uint32_t)block[i*4+1]<<16|(uint32_t)block[i*4+2]<<8|block[i*4+3];
        for(unsigned i=16;i<80;i++) w[i]=rol(w[i-3]^w[i-8]^w[i-14]^w[i-16],1);
        uint32_t a=h[0],c=h[2],d=h[3],e=h[4],v=h[1];
        for(unsigned i=0;i<80;i++) {
            uint32_t f=i<20?((v&c)|(~v&d)):i<40?(v^c^d):i<60?((v&c)|(v&d)|(c&d)):(v^c^d);
            uint32_t k=i<20?0x5a827999:i<40?0x6ed9eba1:i<60?0x8f1bbcdc:0xca62c1d6;
            uint32_t t=rol(a,5)+f+e+k+w[i];e=d;d=c;c=rol(v,30);v=a;a=t;
        }
        h[0]+=a;h[1]+=v;h[2]+=c;h[3]+=d;h[4]+=e;
    }
    for(unsigned i=0;i<20;i++) out[i]=(uint8_t)(h[i/4]>>(24-8*(i%4)));
    pc_wipe(h,sizeof(h));pc_wipe(w,sizeof(w));pc_wipe(block,sizeof(block));return 1;
}
static int hash(int modern,const void *p,size_t n,uint8_t *out)
{ return modern?pc_sha256_hash(p,n,out):pc_sha1_hash(p,n,out); }
static void mask(int modern,pc_span seed,uint8_t *bytes,size_t n)
{
    uint8_t input[PC_RSA_BYTES+4],digest[32];size_t h=modern?32:20;
    memcpy(input,seed.data,seed.size);
    for(uint32_t c=0;n;c++) {
        for(unsigned i=0;i<4;i++) input[seed.size+i]=(uint8_t)(c>>(24-8*i));
        (void)hash(modern,input,seed.size+4,digest);
        size_t take=n<h?n:h;for(size_t i=0;i<take;i++) bytes[i]^=digest[i];bytes+=take;n-=take;
    }
    pc_wipe(input,sizeof(input));pc_wipe(digest,sizeof(digest));
}
int pc_rsa_oaep_seal(const pc_rsa *key,int modern,pc_span plain,pc_random_fn random,void *owner,uint8_t *out,size_t cap)
{
    size_t h=modern?32:20;
    if(!key||key->size<256||key->size>PC_RSA_BYTES||!random||!out||cap<key->size||
       (!plain.data&&plain.size)||plain.size>key->size-2*h-2) return 0;
    uint8_t em[PC_RSA_BYTES]={0},result[PC_RSA_BYTES];size_t dbn=key->size-h-1;uint8_t *db=em+1+h;
    int ok=0;if(!random(owner,em+1,h)||!hash(modern,NULL,0,db)) goto done;
    db[dbn-plain.size-1]=1;if(plain.size) memcpy(db+dbn-plain.size,plain.data,plain.size);
    mask(modern,(pc_span){em+1,h},db,dbn);mask(modern,(pc_span){db,dbn},em+1,h);
    if(pc_rsa_public_block(key,em,result)) { memcpy(out,result,key->size);ok=1; }
done:pc_wipe(em,sizeof(em));pc_wipe(result,sizeof(result));return ok;
}
int pc_rsa_oaep_open(const pc_rsa_private *key,int modern,pc_span cipher,pc_random_fn random,void *owner,uint8_t *out,size_t cap,size_t *size)
{
    const pc_rsa *pub=pc_rsa_private_public(key);size_t h=modern?32:20;
    if(!pub||!out||!size||!cipher.data||cipher.size!=pub->size) return 0;
    uint8_t em[PC_RSA_BYTES],label[32];int ok=0;
    if(!pc_rsa_private_block(key,cipher.data,random,owner,em)) goto done;
    size_t dbn=pub->size-h-1;uint8_t *db=em+1+h;
    mask(modern,(pc_span){db,dbn},em+1,h);mask(modern,(pc_span){em+1,h},db,dbn);(void)hash(modern,NULL,0,label);
    uint32_t bad=em[0];for(size_t i=0;i<h;i++) bad|=db[i]^label[i];
    size_t start=0;unsigned seen=0;
    for(size_t i=h;i<dbn;i++) {
        unsigned isone=db[i]==1,iszero=db[i]==0,first=(!seen)&isone;
        bad|=(!seen)&!(isone|iszero);size_t pick=(size_t)0-first;start=(start&~pick)|((i+1)&pick);seen|=isone;
    }
    if(!bad&&seen&&dbn-start<=cap) { memcpy(out,db+start,dbn-start);*size=dbn-start;ok=1; }
done:pc_wipe(em,sizeof(em));pc_wipe(label,sizeof(label));return ok;
}
int pc_rsa_pss_sign(const pc_rsa_private *key,const uint8_t digest[32],pc_random_fn random,void *owner,uint8_t *out,size_t cap)
{
    const pc_rsa *pub=pc_rsa_private_public(key);
    if(!pub||!digest||!random||!out||cap<pub->size) return 0;
    uint8_t em[PC_RSA_BYTES]={0},input[72]={0};size_t dbn=pub->size-33;int ok=0;
    memcpy(input+8,digest,32);if(!random(owner,input+40,32)) goto done;
    (void)pc_sha256_hash(input,sizeof(input),em+dbn);em[dbn-33]=1;memcpy(em+dbn-32,input+40,32);
    mask(1,(pc_span){em+dbn,32},em,dbn);em[0]&=127;em[pub->size-1]=0xbc;
    ok=pc_rsa_private_block(key,em,random,owner,out);
done:pc_wipe(em,sizeof(em));pc_wipe(input,sizeof(input));return ok;
}
int pc_rsa_pss_verify(const pc_rsa *key,const uint8_t digest[32],pc_span sig)
{
    if(!key||!digest||!sig.data||sig.size!=key->size) return 0;
    uint8_t em[PC_RSA_BYTES],input[72]={0},h[32];int ok=0;
    if(!pc_rsa_public_block(key,sig.data,em)) goto done;
    size_t dbn=key->size-33;unsigned bad=(em[0]&128)|(em[key->size-1]^0xbc);
    mask(1,(pc_span){em+dbn,32},em,dbn);em[0]&=127;
    for(size_t i=0;i<dbn-33;i++) bad|=em[i];
    bad|=em[dbn-33]^1;memcpy(input+8,digest,32);memcpy(input+40,em+dbn-32,32);
    (void)pc_sha256_hash(input,sizeof(input),h);ok=!bad&&pc_equal(h,em+dbn,32);
done:pc_wipe(em,sizeof(em));pc_wipe(input,sizeof(input));pc_wipe(h,sizeof(h));return ok;
}
