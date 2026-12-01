#include "proto_crypto.h"
#include <string.h>

void pc_wipe(void *data, size_t size)
{
    volatile uint8_t *p = data;
    while (size--) *p++ = 0;
}
int pc_equal(const void *a, const void *b, size_t size)
{
    const uint8_t *x = a, *y = b;
    uint32_t difference = 0;
    for (size_t i = 0; i < size; i++) difference |= (uint32_t)(x[i] ^ y[i]);
    return difference == 0;
}
static uint32_t load32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}
static uint32_t rr(uint32_t x, unsigned n) { return x >> n | x << (32 - n); }
static const uint32_t constants[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};
static void compress(pc_sha256 *ctx, const uint8_t block[64])
{
    uint32_t w[64], a=ctx->h[0], b=ctx->h[1], c=ctx->h[2], d=ctx->h[3],
             e=ctx->h[4], f=ctx->h[5], g=ctx->h[6], h=ctx->h[7];
    for (unsigned i=0; i<16; i++) w[i]=load32(block+4*i);
    for (unsigned i=16; i<64; i++) {
        uint32_t x=w[i-15], y=w[i-2];
        w[i]=w[i-16]+(rr(x,7)^rr(x,18)^(x>>3))+w[i-7]+(rr(y,17)^rr(y,19)^(y>>10));
    }
    for (unsigned i=0; i<64; i++) {
        uint32_t t1=h+(rr(e,6)^rr(e,11)^rr(e,25))+((e&f)^(~e&g))+constants[i]+w[i];
        uint32_t t2=(rr(a,2)^rr(a,13)^rr(a,22))+((a&b)^(a&c)^(b&c));
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    ctx->h[0]+=a; ctx->h[1]+=b; ctx->h[2]+=c; ctx->h[3]+=d;
    ctx->h[4]+=e; ctx->h[5]+=f; ctx->h[6]+=g; ctx->h[7]+=h;
    pc_wipe(w,sizeof(w));
}
void pc_sha256_init(pc_sha256 *ctx)
{
    static const uint32_t initial[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                                     0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    memset(ctx,0,sizeof(*ctx)); memcpy(ctx->h,initial,sizeof(initial));
}
int pc_sha256_update(pc_sha256 *ctx, const void *data, size_t size)
{
    const uint8_t *p=data;
    if (ctx->failed || size > UINT64_MAX/8-ctx->bytes || (!p && size)) {
        ctx->failed=1; return 0;
    }
    ctx->bytes+=size;
    while (size) {
        size_t n=64-ctx->used;
        if (n>size) n=size;
        memcpy(ctx->block+ctx->used,p,n); ctx->used+=n; p+=n; size-=n;
        if (ctx->used==64) { compress(ctx,ctx->block); ctx->used=0; }
    }
    return 1;
}
int pc_sha256_final(pc_sha256 *ctx, uint8_t digest[32])
{
    if (ctx->failed) { memset(digest,0,32); pc_wipe(ctx,sizeof(*ctx)); return 0; }
    uint64_t bits=ctx->bytes*8;
    ctx->block[ctx->used++]=0x80;
    if (ctx->used>56) {
        memset(ctx->block+ctx->used,0,64-ctx->used); compress(ctx,ctx->block); ctx->used=0;
    }
    memset(ctx->block+ctx->used,0,56-ctx->used);
    for (unsigned i=0; i<8; i++) ctx->block[63-i]=(uint8_t)(bits>>(8*i));
    compress(ctx,ctx->block);
    for (unsigned i=0; i<8; i++) {
        digest[4*i]=(uint8_t)(ctx->h[i]>>24); digest[4*i+1]=(uint8_t)(ctx->h[i]>>16);
        digest[4*i+2]=(uint8_t)(ctx->h[i]>>8); digest[4*i+3]=(uint8_t)ctx->h[i];
    }
    pc_wipe(ctx,sizeof(*ctx)); return 1;
}
int pc_sha256_hash(const void *data, size_t size, uint8_t digest[32])
{
    pc_sha256 ctx; pc_sha256_init(&ctx);
    (void)pc_sha256_update(&ctx,data,size); return pc_sha256_final(&ctx,digest);
}
int pc_hmac_sha256(pc_span key, const pc_span *parts, size_t count, uint8_t digest[32])
{
    uint8_t k[64]={0}, inner[32]; pc_sha256 ctx;
    if ((!key.data && key.size) || (!parts && count)) return 0;
    if (key.size>64) { if (!pc_sha256_hash(key.data,key.size,k)) return 0; }
    else if (key.size) memcpy(k,key.data,key.size);
    for (unsigned i=0; i<64; i++) k[i]^=0x36;
    pc_sha256_init(&ctx); (void)pc_sha256_update(&ctx,k,64);
    for (size_t i=0; i<count; i++) (void)pc_sha256_update(&ctx,parts[i].data,parts[i].size);
    int ok=pc_sha256_final(&ctx,inner);
    for (unsigned i=0; i<64; i++) k[i]^=0x36^0x5c;
    pc_sha256_init(&ctx); (void)pc_sha256_update(&ctx,k,64);
    (void)pc_sha256_update(&ctx,inner,32); ok=pc_sha256_final(&ctx,digest)&&ok;
    pc_wipe(k,sizeof(k)); pc_wipe(inner,sizeof(inner)); return ok;
}
int pc_p_sha256(pc_span key, const pc_span *seed, size_t count, uint8_t *out, size_t size)
{
    pc_span parts[9]; uint8_t a[32], block[32]; int ok=0;
    if (count>8 || (!out && size) || (!seed && count)) return 0;
    if (!pc_hmac_sha256(key,seed,count,a)) goto done;
    for (size_t i=0; i<count; i++) parts[i+1]=seed[i];
    parts[0]=(pc_span){a,32};
    while (size) {
        if (!pc_hmac_sha256(key,parts,count+1,block)) goto done;
        size_t n=size<32?size:32; memcpy(out,block,n); out+=n; size-=n;
        if (!pc_hmac_sha256(key,parts,1,a)) goto done;
    }
    ok=1;
done:
    pc_wipe(a,sizeof(a)); pc_wipe(block,sizeof(block)); return ok;
}
