#include "proto_crypto.h"
#include <string.h>
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO)
#include <arm_neon.h>
#define PC_ARM_AES 1
#else
#define PC_ARM_AES 0
#endif

/* Fixed-operation portable S-box: no key-indexed lookup tables. */
static uint8_t xt(uint8_t x) { return (uint8_t)((x<<1)^(0x1b&(0u-(x>>7)))); }
static uint8_t gf(uint8_t a, uint8_t b)
{
    uint8_t out=0;
    for (unsigned i=0; i<8; i++) { out^=a&(uint8_t)(0u-(b&1)); a=xt(a); b>>=1; }
    return out;
}
static uint8_t inverse(uint8_t x)
{
    uint8_t y=x, z=1;
    /* 254 is public; zero maps to zero as required by AES. */
    for (unsigned i=0; i<8; i++) {
        uint8_t product=gf(z,y), mask=(uint8_t)(0u-((254u>>i)&1u));
        z=(uint8_t)((z&~mask)|(product&mask)); y=gf(y,y);
    }
    return z;
}
static uint8_t rot(uint8_t x, unsigned n) { return (uint8_t)((x<<n)|(x>>(8-n))); }
static uint8_t sbox(uint8_t x)
{
    uint8_t y=inverse(x); return (uint8_t)(y^rot(y,1)^rot(y,2)^rot(y,3)^rot(y,4)^0x63);
}
#if !PC_ARM_AES
static uint8_t inv_sbox(uint8_t x) { return inverse((uint8_t)(rot(x,1)^rot(x,3)^rot(x,6)^5)); }
#endif
int pc_aes_init(pc_aes *ctx, const uint8_t *key, size_t size)
{
    if (!ctx || !key || (size!=16 && size!=32)) return 0;
    memset(ctx,0,sizeof(*ctx)); ctx->rounds=size==16?10:14;
    uint8_t *bytes=ctx->round, rcon=1, word[4];
    memcpy(bytes,key,size);
    for (size_t used=size; used<16*(ctx->rounds+1); used+=4) {
        memcpy(word,bytes+used-4,4);
        if (used%size==0) {
            uint8_t t=word[0]; word[0]=sbox(word[1])^rcon; word[1]=sbox(word[2]);
            word[2]=sbox(word[3]); word[3]=sbox(t); rcon=xt(rcon);
        } else if (size==32 && used%size==16) {
            for (unsigned j=0; j<4; j++) word[j]=sbox(word[j]);
        }
        for (unsigned j=0; j<4; j++) bytes[used+j]=bytes[used+j-size]^word[j];
    }
    pc_wipe(word,sizeof(word)); return 1;
}
#if !PC_ARM_AES
static void add_key(uint8_t state[16], const uint8_t key[16])
{
    for (unsigned i=0; i<16; i++) state[i]^=key[i];
}
static void shift(uint8_t state[16], int reverse)
{
    uint8_t t[16];
    for (unsigned c=0; c<4; c++) for (unsigned r=0; r<4; r++)
        t[4*c+r]=state[4*((c+(reverse?4-r:r))%4)+r];
    memcpy(state,t,16); pc_wipe(t,sizeof(t));
}
static void mix(uint8_t state[16], int reverse)
{
    for (unsigned c=0; c<4; c++) {
        uint8_t *s=state+4*c, a=s[0], b=s[1], d=s[2], e=s[3];
        if (reverse) {
            s[0]=gf(a,14)^gf(b,11)^gf(d,13)^gf(e,9);
            s[1]=gf(a,9)^gf(b,14)^gf(d,11)^gf(e,13);
            s[2]=gf(a,13)^gf(b,9)^gf(d,14)^gf(e,11);
            s[3]=gf(a,11)^gf(b,13)^gf(d,9)^gf(e,14);
        } else {
            uint8_t all=a^b^d^e;
            s[0]=a^all^xt(a^b); s[1]=b^all^xt(b^d);
            s[2]=d^all^xt(d^e); s[3]=e^all^xt(e^a);
        }
    }
}
#endif
void pc_aes_encrypt(const pc_aes *ctx, const uint8_t in[16], uint8_t out[16])
{
#if PC_ARM_AES
    uint8x16_t state=vld1q_u8(in);
    for (unsigned i=0; i<ctx->rounds-1; i++) {
        state=vaeseq_u8(state,vld1q_u8(ctx->round+16*i)); state=vaesmcq_u8(state);
    }
    state=vaeseq_u8(state,vld1q_u8(ctx->round+16*(ctx->rounds-1)));
    vst1q_u8(out,veorq_u8(state,vld1q_u8(ctx->round+16*ctx->rounds)));
#else
    uint8_t state[16]; memcpy(state,in,16); add_key(state,ctx->round);
    for (unsigned r=1; r<=ctx->rounds; r++) {
        for (unsigned i=0; i<16; i++) state[i]=sbox(state[i]);
        shift(state,0); if (r<ctx->rounds) mix(state,0); add_key(state,ctx->round+16*r);
    }
    memcpy(out,state,16); pc_wipe(state,sizeof(state));
#endif
}
void pc_aes_decrypt(const pc_aes *ctx, const uint8_t in[16], uint8_t out[16])
{
#if PC_ARM_AES
    /* AESD with a zero round key supplies only InvShiftRows/InvSubBytes.
     * Keep the existing encryption schedule and apply AddRoundKey before
     * InvMixColumns, exactly as in the portable inverse cipher below. */
    uint8x16_t state=veorq_u8(vld1q_u8(in),vld1q_u8(ctx->round+16*ctx->rounds));
    const uint8x16_t zero=vdupq_n_u8(0);
    for(unsigned r=ctx->rounds;r-- >0;) {
        state=vaesdq_u8(state,zero);
        state=veorq_u8(state,vld1q_u8(ctx->round+16*r));
        if(r) state=vaesimcq_u8(state);
    }
    vst1q_u8(out,state);
#else
    uint8_t state[16]; memcpy(state,in,16); add_key(state,ctx->round+16*ctx->rounds);
    for (unsigned r=ctx->rounds; r-- > 0;) {
        shift(state,1); for (unsigned i=0; i<16; i++) state[i]=inv_sbox(state[i]);
        add_key(state,ctx->round+16*r); if (r) mix(state,1);
    }
    memcpy(out,state,16); pc_wipe(state,sizeof(state));
#endif
}
const char *pc_aes_backend(void) { return PC_ARM_AES?"armv8-crypto":"portable-fixed-operations"; }
int pc_aes_cbc(const pc_aes *ctx, const uint8_t iv[16], const uint8_t *in,
               uint8_t *out, size_t size, int encrypt)
{
    uint8_t previous[16], block[16], saved[16];
    if (size%16 || (!in && size) || (!out && size)) return 0;
    memcpy(previous,iv,16);
    for (size_t pos=0; pos<size; pos+=16) {
        memcpy(block,in+pos,16);
        if (encrypt) {
            for (unsigned j=0; j<16; j++) block[j]^=previous[j];
            pc_aes_encrypt(ctx,block,out+pos); memcpy(previous,out+pos,16);
        } else {
            memcpy(saved,block,16); pc_aes_decrypt(ctx,block,out+pos);
            for (unsigned j=0; j<16; j++) out[pos+j]^=previous[j];
            memcpy(previous,saved,16);
        }
    }
    pc_wipe(previous,16); pc_wipe(block,16); pc_wipe(saved,16); return 1;
}
#if !PC_ARM_AES
static uint64_t load64(const uint8_t *p)
{
    uint64_t x=0; for (unsigned i=0; i<8; i++) x=(x<<8)|p[i]; return x;
}
#endif
static void store64(uint8_t *p, uint64_t x)
{
    for (unsigned i=0; i<8; i++) p[7-i]=(uint8_t)(x>>(8*i));
}
static void multiply(uint8_t x[16], const uint8_t h[16])
{
#if PC_ARM_AES
    /* GHASH numbers put coefficient zero at the first byte's MSB. Reverse
     * bits within bytes to obtain PMULL's little-endian polynomial form. */
    uint64x2_t a=vreinterpretq_u64_u8(vrbitq_u8(vld1q_u8(x)));
    uint64x2_t b=vreinterpretq_u64_u8(vrbitq_u8(vld1q_u8(h)));
    poly64_t a0=(poly64_t)vgetq_lane_u64(a,0),a1=(poly64_t)vgetq_lane_u64(a,1);
    poly64_t b0=(poly64_t)vgetq_lane_u64(b,0),b1=(poly64_t)vgetq_lane_u64(b,1);
    poly128_t ll=vmull_p64(a0,b0),hh=vmull_p64(a1,b1);
    poly128_t middle=vmull_p64(a0,b1)^vmull_p64(a1,b0);
    uint64_t p0=(uint64_t)ll,p1=(uint64_t)(ll>>64)^(uint64_t)middle;
    uint64_t p2=(uint64_t)hh^(uint64_t)(middle>>64),p3=(uint64_t)(hh>>64);
    /* Reduce modulo x^128+x^7+x^2+x+1, including the second fold. */
    uint64_t lo=p0^p2^(p2<<1)^(p2<<2)^(p2<<7);
    uint64_t hi=p1^p3^(p3<<1)^(p3<<2)^(p3<<7)^(p2>>63)^(p2>>62)^(p2>>57);
    uint64_t overflow=(p3>>63)^(p3>>62)^(p3>>57);
    lo^=overflow^(overflow<<1)^(overflow<<2)^(overflow<<7);
    uint64x2_t result=vdupq_n_u64(lo); result=vsetq_lane_u64(hi,result,1);
    vst1q_u8(x,vrbitq_u8(vreinterpretq_u8_u64(result)));
#else
    uint64_t a=load64(x), b=load64(x+8), vh=load64(h), vl=load64(h+8), zh=0,zl=0;
    for (unsigned i=0; i<128; i++) {
        uint64_t bit=i<64?(a>>(63-i))&1:(b>>(127-i))&1, mask=0-bit;
        zh^=vh&mask; zl^=vl&mask;
        uint64_t carry=vl&1; vl=(vl>>1)|(vh<<63); vh=(vh>>1)^(UINT64_C(0xe100000000000000)&(0-carry));
    }
    store64(x,zh); store64(x+8,zl);
#endif
}
static void hash_part(uint8_t x[16], const uint8_t h[16], const uint8_t *data, size_t size)
{
    while (size) {
        size_t n=size<16?size:16;
        for (size_t i=0; i<n; i++) x[i]^=data[i];
        multiply(x,h); data+=n; size-=n;
    }
}
static void gcm_tag(const pc_aes *ctx, const uint8_t nonce[12], pc_span aad,
                    const uint8_t *cipher, size_t size, uint8_t tag[16])
{
    uint8_t zero[16]={0}, h[16], j0[16]={0}, lengths[16], x[16]={0};
    pc_aes_encrypt(ctx,zero,h); memcpy(j0,nonce,12); j0[15]=1;
    hash_part(x,h,aad.data,aad.size); hash_part(x,h,cipher,size);
    store64(lengths,(uint64_t)aad.size*8); store64(lengths+8,(uint64_t)size*8);
    hash_part(x,h,lengths,16); pc_aes_encrypt(ctx,j0,tag);
    for (unsigned i=0; i<16; i++) tag[i]^=x[i];
    pc_wipe(h,16); pc_wipe(x,16); pc_wipe(j0,16);
}
static void gcm_ctr(const pc_aes *ctx, const uint8_t nonce[12], const uint8_t *in,
                    uint8_t *out, size_t size)
{
    uint8_t counter[16]={0}, stream[16]; uint32_t number=2;
    memcpy(counter,nonce,12);
    while (size) {
        counter[12]=(uint8_t)(number>>24); counter[13]=(uint8_t)(number>>16);
        counter[14]=(uint8_t)(number>>8); counter[15]=(uint8_t)number;
        pc_aes_encrypt(ctx,counter,stream); number++;
        size_t n=size<16?size:16;
        for (size_t i=0; i<n; i++) out[i]=in[i]^stream[i];
        in+=n; out+=n; size-=n;
    }
    pc_wipe(counter,16); pc_wipe(stream,16);
}
static int lengths_ok(pc_span aad, const uint8_t *in, uint8_t *out, size_t size)
{
    return aad.size<=UINT64_MAX/8 && size<=UINT64_C(68719476704) &&
           (aad.data || !aad.size) && (in || !size) && (out || !size);
}
int pc_gcm_seal(const pc_aes *ctx, const uint8_t nonce[12], pc_span aad,
                const uint8_t *in, uint8_t *out, size_t size, uint8_t tag[16])
{
    if (!lengths_ok(aad,in,out,size)) return 0;
    gcm_ctr(ctx,nonce,in,out,size); gcm_tag(ctx,nonce,aad,out,size,tag); return 1;
}
int pc_gcm_open(const pc_aes *ctx, const uint8_t nonce[12], pc_span aad,
                const uint8_t *in, uint8_t *out, size_t size, const uint8_t tag[16])
{
    uint8_t expected[16];
    if (!lengths_ok(aad,in,out,size)) return 0;
    gcm_tag(ctx,nonce,aad,in,size,expected); int ok=pc_equal(expected,tag,16);
    pc_wipe(expected,16); if (ok) gcm_ctr(ctx,nonce,in,out,size); return ok;
}
