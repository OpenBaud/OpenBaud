#include "proto_bignum.h"
#include <string.h>

void pc_bn_load(uint32_t *out, size_t words, const uint8_t *in, size_t size)
{
    memset(out,0,words*sizeof(*out));
    for (size_t i=0; i<size; i++) out[i/4]|=(uint32_t)in[size-1-i]<<(8*(i%4));
}
void pc_bn_store(uint8_t *out, size_t size, const uint32_t *in)
{
    for (size_t i=0; i<size; i++) out[size-1-i]=(uint8_t)(in[i/4]>>(8*(i%4)));
}
uint32_t pc_bn_zero(const uint32_t *a, size_t words)
{
    uint32_t bits=0; for (size_t i=0; i<words; i++) bits|=a[i];
    return 1^((bits|(0u-bits))>>31);
}
static uint32_t subtract(uint32_t *out, const uint32_t *a, const uint32_t *b, size_t words)
{
    uint64_t borrow=0;
    for (size_t i=0; i<words; i++) {
        uint64_t value=(uint64_t)a[i]-b[i]-borrow;
        out[i]=(uint32_t)value; borrow=value>>63;
    }
    return (uint32_t)borrow;
}
uint32_t pc_bn_less(const uint32_t *a, const uint32_t *b, size_t words)
{
    uint32_t discarded[PC_BN_WORDS];
    uint32_t result=subtract(discarded,a,b,words); pc_wipe(discarded,words*4); return result;
}
void pc_bn_select(uint32_t *out, const uint32_t *a, const uint32_t *b,
                   size_t words, uint32_t choose_b)
{
    uint32_t mask=0u-choose_b;
    for (size_t i=0; i<words; i++) out[i]=(a[i]&~mask)|(b[i]&mask);
}
void pc_mod_add(const pc_modulus *ctx, uint32_t *out, const uint32_t *a, const uint32_t *b)
{
    uint32_t sum[PC_BN_WORDS], reduced[PC_BN_WORDS]; uint64_t carry=0;
    for (size_t i=0; i<ctx->words; i++) {
        uint64_t value=(uint64_t)a[i]+b[i]+carry; sum[i]=(uint32_t)value; carry=value>>32;
    }
    uint32_t borrow=subtract(reduced,sum,ctx->modulus,ctx->words);
    pc_bn_select(out,sum,reduced,ctx->words,(uint32_t)carry|(1^borrow));
    pc_wipe(sum,ctx->words*4); pc_wipe(reduced,ctx->words*4);
}
void pc_mod_sub(const pc_modulus *ctx, uint32_t *out, const uint32_t *a, const uint32_t *b)
{
    uint32_t difference[PC_BN_WORDS], borrow=subtract(difference,a,b,ctx->words);
    uint64_t carry=0; uint32_t mask=0u-borrow;
    for (size_t i=0; i<ctx->words; i++) {
        uint64_t value=(uint64_t)difference[i]+(ctx->modulus[i]&mask)+carry;
        out[i]=(uint32_t)value; carry=value>>32;
    }
    pc_wipe(difference,ctx->words*4);
}
#if defined(__SIZEOF_INT128__) && UINTPTR_MAX > UINT32_MAX
static void multiply_wide(const pc_modulus *ctx,uint32_t *out,const uint32_t *a,const uint32_t *b)
{
    /* Same Montgomery radix for even 32-bit widths, using the native 64-bit
     * multiply/high-multiply pair. Odd widths use the portable scan below.
     * No alignment casts, secret indices, carry loops or data-dependent
     * branches. Conversion also preserves all supported output aliases. */
    typedef __uint128_t wide;
    size_t n=ctx->words/2;
    uint64_t left[PC_BN_WORDS/2],right[PC_BN_WORDS/2],modulus[PC_BN_WORDS/2];
    uint64_t product[PC_BN_WORDS/2+1],reduced[PC_BN_WORDS/2];
    for(size_t j=0;j<n;j++) {
        left[j]=(uint64_t)a[2*j]|(uint64_t)a[2*j+1]<<32;
        right[j]=(uint64_t)b[2*j]|(uint64_t)b[2*j+1]<<32;
        modulus[j]=(uint64_t)ctx->modulus[2*j]|(uint64_t)ctx->modulus[2*j+1]<<32;
    }
    /* Lift the already verified 32-bit inverse by one Newton step. */
    uint64_t inverse=(uint32_t)(0u-ctx->inverse);
    inverse=0u-inverse*(2u-modulus[0]*inverse);
    memset(product,0,(n+1)*sizeof(*product));
    for(size_t i=0;i<n;i++) {
        uint64_t carry=0;
        for(size_t j=0;j<n;j++) {
            wide value=(wide)left[j]*right[i]+product[j]+carry;
            product[j]=(uint64_t)value;carry=(uint64_t)(value>>64);
        }
        wide top=(wide)product[n]+carry;product[n]=(uint64_t)top;
        uint64_t high=(uint64_t)(top>>64),multiplier=product[0]*inverse;
        carry=(uint64_t)(((wide)multiplier*modulus[0]+product[0])>>64);
        for(size_t j=1;j<n;j++) {
            wide value=(wide)multiplier*modulus[j]+product[j]+carry;
            product[j-1]=(uint64_t)value;carry=(uint64_t)(value>>64);
        }
        top=(wide)product[n]+carry;product[n-1]=(uint64_t)top;product[n]=high+(uint64_t)(top>>64);
    }
    uint64_t borrow=0;
    for(size_t j=0;j<n;j++) {
        wide value=(wide)product[j]-modulus[j]-borrow;
        reduced[j]=(uint64_t)value;borrow=(uint64_t)(value>>127);
    }
    uint64_t high=product[n],mask=0u-(((high|(0u-high))>>63)|(1u^borrow));
    for(size_t j=0;j<n;j++) {
        uint64_t value=(product[j]&~mask)|(reduced[j]&mask);
        out[2*j]=(uint32_t)value;out[2*j+1]=(uint32_t)(value>>32);
    }
    pc_wipe(left,n*sizeof(*left));pc_wipe(right,n*sizeof(*right));pc_wipe(modulus,n*sizeof(*modulus));
    pc_wipe(product,(n+1)*sizeof(*product));pc_wipe(reduced,n*sizeof(*reduced));
}
#endif
void pc_mod_mul(const pc_modulus *ctx, uint32_t *out, const uint32_t *a, const uint32_t *b)
{
    /* Coarsely integrated operand scanning. Reduction discards each known
     * zero low limb immediately, rather than propagating carries across an
     * entire double-width product twice. All loops have public fixed bounds;
     * carry values and the final reduction never control branches or indices.
     * Input/output aliasing is supported by writing out only after all scans. */
    size_t n=ctx->words;
#if defined(__SIZEOF_INT128__) && UINTPTR_MAX > UINT32_MAX
    if(n>=8&&!(n&1)) { multiply_wide(ctx,out,a,b);return; }
#endif
    uint32_t product[PC_BN_WORDS+1], reduced[PC_BN_WORDS];
    memset(product,0,(n+1)*sizeof(*product));
    for (size_t i=0; i<n; i++) {
        uint64_t carry=0;
        for (size_t j=0; j<n; j++) {
            uint64_t value=(uint64_t)a[j]*b[i]+product[j]+carry;
            product[j]=(uint32_t)value;carry=value>>32;
        }
        uint64_t top=(uint64_t)product[n]+carry;product[n]=(uint32_t)top;
        uint32_t high=(uint32_t)(top>>32),multiplier=product[0]*ctx->inverse;
        carry=((uint64_t)multiplier*ctx->modulus[0]+product[0])>>32;
        for (size_t j=1; j<n; j++) {
            uint64_t value=(uint64_t)multiplier*ctx->modulus[j]+product[j]+carry;
            product[j-1]=(uint32_t)value;carry=value>>32;
        }
        top=(uint64_t)product[n]+carry;product[n-1]=(uint32_t)top;product[n]=high+(uint32_t)(top>>32);
    }
    uint32_t borrow=subtract(reduced,product,ctx->modulus,n);
    uint32_t high=product[n];high=(high|(0u-high))>>31;
    pc_bn_select(out,product,reduced,n,high|(1^borrow));
    pc_wipe(product,(n+1)*sizeof(*product));pc_wipe(reduced,n*4);
}
int pc_modulus_init(pc_modulus *ctx, const uint8_t *bytes, size_t size)
{
    if (!ctx || !bytes || !size || size>PC_RSA_BYTES || !(bytes[size-1]&1) || !bytes[0]) return 0;
    memset(ctx,0,sizeof(*ctx)); ctx->words=(size+3)/4;
    pc_bn_load(ctx->modulus,ctx->words,bytes,size);
    if (ctx->words==1 && ctx->modulus[0]<3) return 0;
    uint32_t inverse=1;
    for (unsigned i=0; i<5; i++) inverse*=2u-ctx->modulus[0]*inverse;
    ctx->inverse=0u-inverse;
    /* With R=2^(32*words), the highest-word unit is below every normalized
     * odd modulus. Only 32 doublings are needed to obtain R mod n. Treat
     * that as Montgomery one and exponentiate Montgomery two to 32*words:
     * the result is 2^(32*words)*R = R^2 mod n. Multiplication itself needs
     * only n and its inverse, not r2. Loop bounds depend only on key width. */
    ctx->r2[ctx->words-1]=1;
    for (unsigned i=0;i<32;i++) pc_mod_add(ctx,ctx->r2,ctx->r2,ctx->r2);
    uint32_t two[PC_BN_WORDS];pc_mod_add(ctx,two,ctx->r2,ctx->r2);
    unsigned power=(unsigned)(32*ctx->words),bit=1;
    while(bit<=power/2) bit<<=1;
    for(;bit;bit>>=1) {
        pc_mod_mul(ctx,ctx->r2,ctx->r2,ctx->r2);
        if(power&bit) pc_mod_mul(ctx,ctx->r2,ctx->r2,two);
    }
    pc_wipe(two,ctx->words*4);
    return 1;
}
void pc_mod_in(const pc_modulus *ctx, uint32_t *out, const uint32_t *normal)
{
    pc_mod_mul(ctx,out,normal,ctx->r2);
}
void pc_mod_out(const pc_modulus *ctx, uint32_t *out, const uint32_t *montgomery)
{
    uint32_t one[PC_BN_WORDS]={1}; pc_mod_mul(ctx,out,montgomery,one);
}
int pc_rsa_public_block(const pc_rsa *key,const uint8_t *input,uint8_t *output)
{
    if(!key||!input||!output||key->size<256||key->size>PC_RSA_BYTES||key->size%4||
       !(key->modulus[0]&128)||key->exponent<3||!(key->exponent&1)) return 0;
    pc_modulus m;uint32_t base[PC_BN_WORDS],result[PC_BN_WORDS],normal[PC_BN_WORDS]={1};int ok=0;
    if(!pc_modulus_init(&m,key->modulus,key->size)) return 0;
    pc_bn_load(normal,m.words,input,key->size);
    if(!pc_bn_less(normal,m.modulus,m.words)) goto done;
    pc_mod_in(&m,base,normal);memset(normal,0,sizeof(normal));normal[0]=1;pc_mod_in(&m,result,normal);
    for(int bit=31;bit>=0;bit--) {
        pc_mod_mul(&m,result,result,result);
        if((key->exponent>>bit)&1) pc_mod_mul(&m,result,result,base);
    }
    pc_mod_out(&m,normal,result);pc_bn_store(output,key->size,normal);ok=1;
done:
    pc_wipe(&m,sizeof(m));pc_wipe(base,sizeof(base));pc_wipe(result,sizeof(result));pc_wipe(normal,sizeof(normal));return ok;
}
int pc_rsa_sha256_verify(const pc_rsa *key, const uint8_t digest[32], pc_span signature)
{
    static const uint8_t prefix[19]={0x30,0x31,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,
                                    0x65,0x03,0x04,0x02,0x01,0x05,0x00,0x04,0x20};
    pc_modulus ctx; uint32_t base[PC_BN_WORDS], result[PC_BN_WORDS], normal[PC_BN_WORDS]={1};
    uint8_t encoded[PC_RSA_BYTES]; int ok=0;
    if (!key || key->size<256 || key->size>PC_RSA_BYTES || key->size%4 ||
        !(key->modulus[0]&0x80) || key->exponent<3 || !(key->exponent&1) ||
        signature.size!=key->size || !signature.data) return 0;
    if (!pc_modulus_init(&ctx,key->modulus,key->size)) return 0;
    pc_bn_load(normal,ctx.words,signature.data,signature.size);
    if (!pc_bn_less(normal,ctx.modulus,ctx.words)) goto done;
    pc_mod_in(&ctx,base,normal); memset(normal,0,ctx.words*4); normal[0]=1;
    pc_mod_in(&ctx,result,normal);
    for (int bit=31; bit>=0; bit--) {
        pc_mod_mul(&ctx,result,result,result);
        if ((key->exponent>>bit)&1) pc_mod_mul(&ctx,result,result,base);
    }
    pc_mod_out(&ctx,normal,result); pc_bn_store(encoded,key->size,normal);
    size_t separator=key->size-32-sizeof(prefix)-1;
    uint32_t bad=encoded[0]|(uint32_t)(encoded[1]^1)|encoded[separator];
    for (size_t i=2; i<separator; i++) bad|=encoded[i]^0xff;
    ok=!bad && pc_equal(encoded+separator+1,prefix,sizeof(prefix)) &&
       pc_equal(encoded+key->size-32,digest,32);
done:
    pc_wipe(&ctx,sizeof(ctx)); pc_wipe(base,sizeof(base)); pc_wipe(result,sizeof(result));
    pc_wipe(normal,sizeof(normal)); pc_wipe(encoded,sizeof(encoded)); return ok;
}
