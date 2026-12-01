#include "proto_bignum.h"
#include <stdlib.h>
#include <string.h>

#define KEY_DER_MAX 4096u
#define KEY_PEM_MAX 6144u
#ifdef PC_RSA_TEST_FAULT
/* Test binaries only: emulate a fault after CRT recombination. */
extern int pc_rsa_test_fault;
#endif
struct pc_rsa_private {
    pc_rsa public;
    pc_modulus mod,p,q;
    uint32_t dp[PC_BN_WORDS],dq[PC_BN_WORDS],q_inverse[PC_BN_WORDS];
};
/* Fixed iteration reduction also works for the even moduli p-1 and q-1.
 * Iteration counts depend on the public key width, never on secret bits. */
static void reduce(uint32_t *out,const uint32_t *input,size_t bits,const uint32_t *mod,size_t words)
{
    uint32_t value[PC_BN_WORDS]={0},candidate[PC_BN_WORDS];
    for(size_t bit=bits;bit;bit--) {
        uint64_t carry=(input[(bit-1)/32]>>((bit-1)%32))&1;
        for(size_t i=0;i<words;i++) { uint64_t v=(uint64_t)value[i]*2+carry;value[i]=(uint32_t)v;carry=v>>32; }
        uint64_t borrow=0;
        for(size_t i=0;i<words;i++) { uint64_t v=(uint64_t)value[i]-mod[i]-borrow;candidate[i]=(uint32_t)v;borrow=v>>63; }
        pc_bn_select(value,value,candidate,words,(uint32_t)carry|(1^(uint32_t)borrow));
    }
    memcpy(out,value,words*4);pc_wipe(value,sizeof(value));pc_wipe(candidate,sizeof(candidate));
}
static void multiply(uint32_t *out,const uint32_t *a,size_t an,const uint32_t *b,size_t bn)
{
    memset(out,0,(an+bn)*4);
    for(size_t i=0;i<an;i++) {
        uint64_t carry=0;
        for(size_t j=0;j<bn;j++) { uint64_t v=(uint64_t)a[i]*b[j]+out[i+j]+carry;out[i+j]=(uint32_t)v;carry=v>>32; }
        out[i+bn]=(uint32_t)carry;
    }
}
static int validate_crt(pc_rsa_private *key,pc_span d,pc_span p,pc_span q,pc_span dp,pc_span dq,pc_span qi)
{
    size_t width=key->public.size/2;
    /* Balanced two-prime keys; unusual unbalanced keys are rejected explicitly. */
    if(p.size!=width||q.size!=width||!(p.data[0]&128)||!(q.data[0]&128)||
       !(p.data[width-1]&1)||!(q.data[width-1]&1)||dp.size>width||dq.size>width||qi.size>width) return 0;
    uint32_t primes[2][PC_BN_WORDS],priv[PC_BN_WORDS],prod[2*PC_BN_WORDS],value[PC_BN_WORDS],order[PC_BN_WORDS],factor[1];
    size_t words=(width+3)/4;int ok=0;
    pc_bn_load(primes[0],words,p.data,p.size);pc_bn_load(primes[1],words,q.data,q.size);
    multiply(prod,primes[0],words,primes[1],words);
    uint32_t bad=0;
    for(size_t i=0;i<2*words;i++) bad|=prod[i]^(i<key->mod.words?key->mod.modulus[i]:0);
    if(bad||pc_equal(primes[0],primes[1],words*4)) goto done;
    pc_bn_load(priv,key->mod.words,d.data,d.size);
    if(!pc_bn_less(priv,key->mod.modulus,key->mod.words)) goto done;
    pc_bn_load(key->dp,words,dp.data,dp.size);pc_bn_load(key->dq,words,dq.data,dq.size);
    factor[0]=key->public.exponent;
    for(unsigned i=0;i<2;i++) {
        const uint32_t *exp=i?key->dq:key->dp;
        memcpy(order,primes[i],words*4);order[0]--; /* Odd prime: no borrow. */
        if(pc_bn_zero(exp,words)||!pc_bn_less(exp,order,words)) goto done;
        reduce(value,priv,key->mod.words*32,order,words);
        if(!pc_equal(value,exp,words*4)) goto done;
        multiply(prod,exp,words,factor,1);reduce(value,prod,(words+1)*32,order,words);
        bad=value[0]^1;for(size_t j=1;j<words;j++) bad|=value[j];if(bad) goto done;
    }
    pc_bn_load(value,words,qi.data,qi.size);
    if(pc_bn_zero(value,words)||!pc_bn_less(value,primes[0],words)) goto done;
    if(!pc_modulus_init(&key->p,p.data,p.size)||!pc_modulus_init(&key->q,q.data,q.size)) goto done;
    pc_mod_in(&key->p,key->q_inverse,value);
    reduce(value,primes[1],words*32,primes[0],words);pc_mod_in(&key->p,value,value);
    pc_mod_mul(&key->p,value,value,key->q_inverse);pc_mod_out(&key->p,value,value);
    bad=value[0]^1;for(size_t j=1;j<words;j++) bad|=value[j];ok=!bad;
done:
    pc_wipe(primes,sizeof(primes));pc_wipe(priv,sizeof(priv));pc_wipe(prod,sizeof(prod));
    pc_wipe(value,sizeof(value));pc_wipe(order,sizeof(order));pc_wipe(factor,sizeof(factor));return ok;
}
typedef struct { const uint8_t *p; size_t n; } der_reader;
static int take(der_reader *r,unsigned tag,pc_span *out)
{
    if (r->n<2||r->p[0]!=tag) return 0;
    size_t head=2,n=r->p[1];
    if(n&128) {
        size_t bytes=n&127;n=0;
        if(!bytes||bytes>4||r->n<2+bytes||!r->p[2]) return 0;
        for(size_t i=0;i<bytes;i++) n=(n<<8)|r->p[2+i];
        if(n<128) return 0;
        head+=bytes;
    }
    if(n>r->n-head) return 0;
    *out=(pc_span){r->p+head,n};r->p+=head+n;r->n-=head+n;return 1;
}
static int integer(der_reader *r,pc_span *out)
{
    if(!take(r,2,out)||!out->size||(out->data[0]&128)) return 0;
    if(out->size>1&&!out->data[0]) {
        if(!(out->data[1]&128)) return 0;
        out->data++;out->size--;
    }
    return 1;
}
static int zero(der_reader *r)
{
    pc_span v;return integer(r,&v)&&v.size==1&&!v.data[0];
}
static pc_rsa_private *pkcs1(pc_span der)
{
    der_reader outer={der.data,der.size};pc_span seq,n,e,d,crt[5];
    if(!take(&outer,0x30,&seq)||outer.n) return NULL;
    der_reader r={seq.data,seq.size};
    if(!zero(&r)||!integer(&r,&n)||n.size<256||n.size>PC_RSA_BYTES||n.size%4||
       !(n.data[0]&128)||!(n.data[n.size-1]&1)||!integer(&r,&e)||e.size>4||
       !integer(&r,&d)||!d.data[0]||d.size>n.size||!(d.data[d.size-1]&1)) return NULL;
    uint32_t exponent=0;for(size_t i=0;i<e.size;i++) exponent=(exponent<<8)|e.data[i];
    if(exponent<3||!(exponent&1)) return NULL;
    for(unsigned i=0;i<5;i++) if(!integer(&r,&crt[i])||!crt[i].data[0]||crt[i].size>n.size) return NULL;
    if(r.n) return NULL;
    pc_rsa_private *key=calloc(1,sizeof(*key));if(!key) return NULL;
    key->public.size=n.size;key->public.exponent=exponent;
    memcpy(key->public.modulus,n.data,n.size);
    if(!pc_modulus_init(&key->mod,n.data,n.size)) { pc_rsa_private_free(key);return NULL; }
    if(!validate_crt(key,d,crt[0],crt[1],crt[2],crt[3],crt[4])) { pc_rsa_private_free(key);return NULL; }
    return key;
}
pc_rsa_private *pc_rsa_private_der(pc_span der)
{
    static const uint8_t oid[]={0x2a,0x86,0x48,0x86,0xf7,0x0d,1,1,1};
    if(!der.data||!der.size||der.size>KEY_DER_MAX) return NULL;
    der_reader r={der.data,der.size};pc_span seq,alg,name,param,octets;
    if(!take(&r,0x30,&seq)||r.n) return NULL;
    r=(der_reader){seq.data,seq.size};if(!zero(&r)||!r.n) return NULL;
    if(r.p[0]==2) return pkcs1(der);
    if(!take(&r,0x30,&alg)||!take(&r,4,&octets)||r.n) return NULL;
    r=(der_reader){alg.data,alg.size};
    if(!take(&r,6,&name)||name.size!=sizeof(oid)||!pc_equal(name.data,oid,sizeof(oid))) return NULL;
    if(r.n&&(!take(&r,5,&param)||param.size)) return NULL;
    return r.n?NULL:pkcs1(octets);
}
static int whitespace(uint8_t c) { return c==' '||c=='\r'||c=='\n'||c=='\t'; }
static int digit(uint8_t c)
{
    if(c>='A'&&c<='Z') return c-'A';
    if(c>='a'&&c<='z') return c-'a'+26;
    if(c>='0'&&c<='9') return c-'0'+52;
    if(c=='+') return 62;
    if(c=='/') return 63;
    return c=='='?64:-1;
}
pc_rsa_private *pc_rsa_private_pem(pc_span pem)
{
    static const char *begins[]={"-----BEGIN RSA PRIVATE KEY-----","-----BEGIN PRIVATE KEY-----"};
    static const char *ends[]={"-----END RSA PRIVATE KEY-----","-----END PRIVATE KEY-----"};
    uint8_t der[KEY_DER_MAX],q[4];size_t out=0,used=0;int ended=0;pc_rsa_private *key=NULL;
    if(!pem.data||!pem.size||pem.size>KEY_PEM_MAX) return NULL;
    while(pem.size&&whitespace(*pem.data)) { pem.data++;pem.size--; }
    unsigned kind=0;
    for(;kind<2;kind++) if(pem.size>=strlen(begins[kind])&&!memcmp(pem.data,begins[kind],strlen(begins[kind]))) break;
    if(kind==2) return NULL;
    pem.data+=strlen(begins[kind]);pem.size-=strlen(begins[kind]);
    size_t i=0;
    for(;i<pem.size;i++) {
        if(pem.data[i]=='-') break;
        if(whitespace(pem.data[i])) continue;
        int d=digit(pem.data[i]);if(d<0||ended) goto done;
        q[used++]=(uint8_t)d;if(used!=4) continue;
        if(q[0]>=64||q[1]>=64||(q[2]==64&&q[3]!=64)) goto done;
        size_t n=q[2]==64?1:q[3]==64?2:3;
        if(n>sizeof(der)-out||(n==1&&(q[1]&15))||(n==2&&(q[2]&3))) goto done;
        der[out++]=(uint8_t)(q[0]<<2|q[1]>>4);
        if(n>1) der[out++]=(uint8_t)(q[1]<<4|q[2]>>2);
        if(n>2) der[out++]=(uint8_t)(q[2]<<6|q[3]);
        ended=n<3;used=0;
    }
    size_t end=strlen(ends[kind]);if(used||!out||end>pem.size-i||memcmp(pem.data+i,ends[kind],end)) goto done;
    i+=end;for(;i<pem.size;i++) if(!whitespace(pem.data[i])) goto done;
    key=pc_rsa_private_der((pc_span){der,out});
done:pc_wipe(der,sizeof(der));pc_wipe(q,sizeof(q));return key;
}
pc_rsa_private *pc_rsa_private_clone(const pc_rsa_private *key)
{
    if(!key) return NULL;
    pc_rsa_private *copy=malloc(sizeof(*copy));if(copy) *copy=*key;return copy;
}
const pc_rsa *pc_rsa_private_public(const pc_rsa_private *key) { return key?&key->public:NULL; }
void pc_rsa_private_free(pc_rsa_private *key) { if(key) { pc_wipe(key,sizeof(*key));free(key); } }
size_t pc_rsa_private_memory(const pc_rsa_private *key) { return key?sizeof(*key):0; }
static int one(const uint32_t *a,size_t n)
{
    uint32_t other=a[0]^1;for(size_t i=1;i<n;i++) other|=a[i];return !other;
}
static void shift(uint32_t *a,size_t n,uint32_t carry)
{
    for(size_t i=n;i;i--) { uint32_t next=a[i-1]&1;a[i-1]=(a[i-1]>>1)|(carry<<31);carry=next; }
}
static void half(const pc_modulus *m,uint32_t *a)
{
    uint64_t carry=0;uint32_t mask=0u-(a[0]&1);
    for(size_t i=0;i<m->words;i++) {
        uint64_t v=(uint64_t)a[i]+(m->modulus[i]&mask)+carry;a[i]=(uint32_t)v;carry=v>>32;
    }
    shift(a,m->words,(uint32_t)carry);
}
static void subtract(uint32_t *a,const uint32_t *b,size_t n)
{
    uint64_t borrow=0;for(size_t i=0;i<n;i++) { uint64_t v=(uint64_t)a[i]-b[i]-borrow;a[i]=(uint32_t)v;borrow=v>>63; }
}
/* Variable-time inversion sees only fresh blinding randomness and public n.
 * Secret exponent operations below use fixed windows and full table scans. */
static int inverse(const pc_modulus *m,uint32_t *out,const uint32_t *a)
{
    uint32_t u[PC_BN_WORDS],v[PC_BN_WORDS],x[PC_BN_WORDS]={1},y[PC_BN_WORDS]={0};
    size_t n=m->words;memcpy(u,a,n*4);memcpy(v,m->modulus,n*4);int ok=0;
    for(size_t budget=0;budget<8*n*32;budget++) {
        if(pc_bn_zero(u,n)||pc_bn_zero(v,n)) break;
        if(one(u,n)) { memcpy(out,x,n*4);ok=1;break; }
        if(one(v,n)) { memcpy(out,y,n*4);ok=1;break; }
        if(!(u[0]&1)) { shift(u,n,0);half(m,x); }
        else if(!(v[0]&1)) { shift(v,n,0);half(m,y); }
        else if(!pc_bn_less(u,v,n)) { subtract(u,v,n);pc_mod_sub(m,x,x,y); }
        else { subtract(v,u,n);pc_mod_sub(m,y,y,x); }
    }
    pc_wipe(u,sizeof(u));pc_wipe(v,sizeof(v));pc_wipe(x,sizeof(x));pc_wipe(y,sizeof(y));return ok;
}
static void public_power(const pc_rsa_private *key,uint32_t *out,const uint32_t *base)
{
    uint32_t normal[PC_BN_WORDS]={1};pc_mod_in(&key->mod,out,normal);
    for(int bit=31;bit>=0;bit--) {
        pc_mod_mul(&key->mod,out,out,out);
        if((key->public.exponent>>bit)&1) pc_mod_mul(&key->mod,out,out,base);
    }
    pc_wipe(normal,sizeof(normal));
}
static void private_power(const pc_modulus *m,uint32_t *out,const uint32_t *base,const uint32_t *exponent)
{
    /* Fixed four-bit windows: the exponent width, multiplication count and
     * table scan are independent of secret exponent bits. Never index the
     * powers table with a secret digit. Blinding and CRT verification remain
     * in pc_rsa_private_block, including for OAEP decryption. */
    uint32_t powers[16][PC_BN_WORDS],acc[PC_BN_WORDS],selected[PC_BN_WORDS],normal[PC_BN_WORDS]={1};
    pc_mod_in(m,powers[0],normal);pc_mod_in(m,powers[1],base);
    for(unsigned i=2;i<16;i++) pc_mod_mul(m,powers[i],powers[i-1],powers[1]);
    memcpy(acc,powers[0],m->words*4);
    for(size_t bit=m->words*32;bit;bit-=4) {
        for(unsigned square=0;square<4;square++) pc_mod_mul(m,acc,acc,acc);
        uint32_t digit=(exponent[(bit-1)/32]>>((bit-4)%32))&15;
        memset(selected,0,m->words*4);
        for(unsigned i=0;i<16;i++) {
            uint32_t difference=i^digit,match=1^((difference|(0u-difference))>>31),mask=0u-match;
            for(size_t word=0;word<m->words;word++) selected[word]|=powers[i][word]&mask;
        }
        pc_mod_mul(m,acc,acc,selected);
    }
    pc_mod_out(m,out,acc);pc_wipe(powers,sizeof(powers));pc_wipe(acc,sizeof(acc));
    pc_wipe(selected,sizeof(selected));pc_wipe(normal,sizeof(normal));
}
static void crt_power(const pc_rsa_private *key,uint32_t *out,const uint32_t *base)
{
    uint32_t a[PC_BN_WORDS],b[PC_BN_WORDS],h[PC_BN_WORDS],product[2*PC_BN_WORDS];
    size_t bits=key->mod.words*32,pn=key->p.words,qn=key->q.words;
    reduce(a,base,bits,key->p.modulus,pn);private_power(&key->p,a,a,key->dp);
    reduce(b,base,bits,key->q.modulus,qn);private_power(&key->q,b,b,key->dq);
    reduce(h,b,qn*32,key->p.modulus,pn);pc_mod_sub(&key->p,h,a,h);
    pc_mod_in(&key->p,h,h);pc_mod_mul(&key->p,h,h,key->q_inverse);pc_mod_out(&key->p,h,h);
    multiply(product,key->q.modulus,qn,h,pn);
    uint64_t carry=0;
    for(size_t i=0;i<pn+qn;i++) { uint64_t v=(uint64_t)product[i]+(i<qn?b[i]:0)+carry;product[i]=(uint32_t)v;carry=v>>32; }
    memcpy(out,product,key->mod.words*4);
    pc_wipe(a,sizeof(a));pc_wipe(b,sizeof(b));pc_wipe(h,sizeof(h));pc_wipe(product,sizeof(product));
}
int pc_rsa_private_block(const pc_rsa_private *key,const uint8_t *encoded,pc_random_fn random,
                          void *owner,uint8_t *signature)
{
    if(!key||!encoded||!random||!signature) return 0;
    uint8_t blind[PC_RSA_BYTES],result[PC_RSA_BYTES],checked[PC_RSA_BYTES];
    uint32_t r[PC_BN_WORDS],inv[PC_BN_WORDS],base[PC_BN_WORDS],power[PC_BN_WORDS],acc[PC_BN_WORDS],normal[PC_BN_WORDS]={1};
    const pc_modulus *m=&key->mod;size_t size=key->public.size,n=m->words;int ok=0,found=0;
    pc_bn_load(normal,n,encoded,size);
    if(!pc_bn_less(normal,m->modulus,n)) goto done;
    for(unsigned attempt=0;attempt<32;attempt++) {
        if(!random(owner,blind,size)) goto done;
        pc_bn_load(r,n,blind,size);
        if(pc_bn_zero(r,n)||!pc_bn_less(r,m->modulus,n)||!inverse(m,inv,r)) continue;
        found=1;break;
    }
    if(!found) goto done;
    pc_bn_load(normal,n,encoded,size);pc_mod_in(m,base,normal);pc_mod_in(m,r,r);
    public_power(key,power,r);pc_mod_mul(m,base,base,power);
    pc_mod_out(m,normal,base);crt_power(key,acc,normal);
#ifdef PC_RSA_TEST_FAULT
    if(pc_rsa_test_fault) acc[0]^=1;
#endif
    pc_mod_in(m,acc,acc);
    pc_mod_in(m,inv,inv);pc_mod_mul(m,acc,acc,inv);pc_mod_out(m,normal,acc);pc_bn_store(result,size,normal);
    if(!pc_rsa_public_block(&key->public,result,checked)||!pc_equal(checked,encoded,size)) goto done;
    memcpy(signature,result,size);ok=1;
done:
    pc_wipe(checked,sizeof(checked));pc_wipe(blind,sizeof(blind));pc_wipe(result,sizeof(result));
    pc_wipe(r,sizeof(r));pc_wipe(inv,sizeof(inv));pc_wipe(base,sizeof(base));pc_wipe(power,sizeof(power));
    pc_wipe(acc,sizeof(acc));pc_wipe(normal,sizeof(normal));return ok;
}
int pc_rsa_sha256_sign(const pc_rsa_private *key,const uint8_t digest[32],pc_random_fn random,
                       void *owner,uint8_t *signature,size_t capacity)
{
    static const uint8_t prefix[19]={0x30,0x31,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x01,0x05,0x00,0x04,0x20};
    if(!key||!digest||!signature||capacity<key->public.size) return 0;
    uint8_t encoded[PC_RSA_BYTES];size_t size=key->public.size,separator=size-32-sizeof(prefix)-1;
    memset(encoded,0xff,size);encoded[0]=0;encoded[1]=1;encoded[separator]=0;
    memcpy(encoded+separator+1,prefix,sizeof(prefix));memcpy(encoded+size-32,digest,32);
    int ok=pc_rsa_private_block(key,encoded,random,owner,signature);pc_wipe(encoded,sizeof(encoded));return ok;
}
