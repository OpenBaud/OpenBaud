#include "proto_crypto.h"
#include "proto_bignum.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static size_t unhex(const char *s, uint8_t *out)
{
    size_t n=strlen(s)/2;
    for (size_t i=0; i<n; i++) { unsigned x; assert(sscanf(s+2*i,"%2x",&x)==1); out[i]=(uint8_t)x; }
    return n;
}
static void expected(const uint8_t *bytes, size_t n, const char *hex)
{
    uint8_t reference[512]; assert(unhex(hex,reference)==n); assert(pc_equal(bytes,reference,n));
}
static void hashes(void)
{
    uint8_t digest[32], key[20]; pc_sha256 h;
    assert(pc_sha256_hash("",0,digest));
    expected(digest,32,"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    pc_sha256_init(&h); assert(pc_sha256_update(&h,"a",1)); assert(pc_sha256_update(&h,"bc",2));
    assert(pc_sha256_final(&h,digest));
    expected(digest,32,"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    memset(key,0x0b,20); pc_span part={(const uint8_t *)"Hi There",8};
    assert(pc_hmac_sha256((pc_span){key,20},&part,1,digest));
    expected(digest,32,"b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    char block[1000]; memset(block,'a',sizeof(block)); pc_sha256_init(&h);
    for (unsigned i=0; i<1000; i++) assert(pc_sha256_update(&h,block,sizeof(block)));
    assert(pc_sha256_final(&h,digest));
    expected(digest,32,"cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    pc_sha256_init(&h); assert(!pc_sha256_update(&h,NULL,1)); assert(!pc_sha256_final(&h,digest));
    pc_sha256_init(&h); h.bytes=UINT64_MAX/8; assert(!pc_sha256_update(&h,"x",1));
}
static void aes(void)
{
    pc_aes ctx; uint8_t key[32], plain[16], cipher[16], decoded[16], iv[16]={0};
    unhex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",key);
    unhex("00112233445566778899aabbccddeeff",plain);
    assert(pc_aes_init(&ctx,key,16)); pc_aes_encrypt(&ctx,plain,cipher);
    expected(cipher,16,"69c4e0d86a7b0430d8cdb78070b4c55a");
    pc_aes_decrypt(&ctx,cipher,decoded); assert(pc_equal(plain,decoded,16));
    assert(pc_aes_init(&ctx,key,32)); pc_aes_encrypt(&ctx,plain,cipher);
    expected(cipher,16,"8ea2b7ca516745bfeafc49904b496089");
    pc_aes_decrypt(&ctx,cipher,decoded); assert(pc_equal(plain,decoded,16));
    assert(pc_aes_cbc(&ctx,iv,plain,cipher,16,1));
    assert(pc_aes_cbc(&ctx,iv,cipher,cipher,16,0)); assert(pc_equal(plain,cipher,16));
    assert(!pc_aes_cbc(&ctx,iv,plain,cipher,15,1)); assert(!pc_aes_init(&ctx,key,24));
}
static void gcm(void)
{
    pc_aes ctx; uint8_t key[16]={0}, nonce[12]={0}, plain[16]={0}, cipher[16], tag[16], out[16];
    assert(pc_aes_init(&ctx,key,16));
    assert(pc_gcm_seal(&ctx,nonce,(pc_span){NULL,0},plain,cipher,0,tag));
    expected(tag,16,"58e2fccefa7e3061367f1d57a4e7455a");
    assert(pc_gcm_seal(&ctx,nonce,(pc_span){NULL,0},plain,cipher,16,tag));
    expected(cipher,16,"0388dace60b6a392f328c2b971b2fe78");
    expected(tag,16,"ab6e47d42cec13bdf53a67b21257bddf");
    assert(pc_gcm_open(&ctx,nonce,(pc_span){NULL,0},cipher,out,16,tag)); assert(pc_equal(out,plain,16));
    for (unsigned bit=0; bit<128; bit++) {
        tag[bit/8]^=(uint8_t)(1u<<(bit%8)); memset(out,0xa5,16);
        assert(!pc_gcm_open(&ctx,nonce,(pc_span){NULL,0},cipher,out,16,tag));
        for (unsigned i=0; i<16; i++) assert(out[i]==0xa5);
        tag[bit/8]^=(uint8_t)(1u<<(bit%8));
    }
    assert(pc_gcm_open(&ctx,nonce,(pc_span){NULL,0},cipher,cipher,16,tag)); assert(pc_equal(cipher,plain,16));
}
static void arithmetic(void)
{
    uint8_t modulus[]={0x01,0x01}; pc_modulus m; uint32_t a[PC_BN_WORDS]={253}, b[PC_BN_WORDS]={251};
    uint32_t x[PC_BN_WORDS],y[PC_BN_WORDS],z[PC_BN_WORDS];
    assert(pc_modulus_init(&m,modulus,sizeof(modulus)));
    pc_mod_in(&m,x,a); pc_mod_in(&m,y,b); pc_mod_mul(&m,z,x,y); pc_mod_out(&m,z,z);
    assert(z[0]==24); pc_mod_add(&m,z,a,b); assert(z[0]==247);
    pc_mod_sub(&m,z,a,b); assert(z[0]==2); pc_mod_sub(&m,z,b,a); assert(z[0]==255);
}
static void ec(void)
{
    uint8_t scalar[32]={0}, point[65], secret[32], other[65], scalar2[32]={0};
    scalar[31]=1; assert(pc_p256_public(scalar,point));
    expected(point,65,"046b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c2964fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5");
    scalar2[31]=2; assert(pc_p256_public(scalar2,other));
    expected(other,65,"047cf27b188d034f7e8a52380304b51ac3c08969e277f21b35a60b48fc4766997807775510db8ed040293d9ac69f7430dbba7dade63ce982299e04b79d227873d1");
    assert(pc_p256_shared(scalar,other,secret)); assert(pc_equal(secret,other+1,32));
    assert(pc_p256_shared(scalar2,point,secret)); assert(pc_equal(secret,other+1,32));
    unhex("c88f01f510d9ac3f70a292daa2316de544e9aab8afe84049c62a9c57862d1433",scalar);
    assert(pc_p256_public(scalar,point));
    expected(point,65,"04dad0b65394221cf9b051e1feca5787d098dfe637fc90b9ef945d0c37725811805271a0461cdb8252d61f1c456fa3e59ab1f45b33accf5f58389e0577b8990bb3");
    unhex("04d12dfb5289c8d4f81208b70270398c342296970a0bccb74c736fc7554494bf6356fbf3ca366cc23e8157854c13c58d6aac23f046ada30f8353e74f33039872ab",other);
    assert(pc_p256_shared(scalar,other,secret));
    expected(secret,32,"d6840f6b42f6edafd13116e0e12565202fef8e9ece7dce03812464d04b9442de");
    memset(scalar,0,32); assert(!pc_p256_public(scalar,point));
    scalar[31]=1; memset(other,0,65); other[0]=4; assert(!pc_p256_shared(scalar,other,secret));
    memset(other+1,0xff,32); assert(!pc_p256_shared(scalar,other,secret));
}
int main(void)
{
    hashes(); aes(); gcm(); arithmetic(); ec();
    printf("protocol crypto vectors passed (%s)\n",pc_aes_backend()); return 0;
}
