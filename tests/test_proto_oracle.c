/* Independent differential oracle. libcrypto is linked ONLY into this test,
 * never into protocol_probe or the native protocol core. */
#include "proto_crypto.h"
#include "proto_bignum.h"
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint32_t state=0x73656375;
static void sample(uint8_t *out, size_t n)
{
    for (size_t i=0; i<n; i++) { state^=state<<13; state^=state>>17; state^=state<<5; out[i]=(uint8_t)state; }
}
static void hashes(void)
{
    uint8_t message[513],key[97],got[32],expected[32];
    for (size_t n=0; n<=513; n++) {
        sample(message,n); sample(key,sizeof(key));
        assert(SHA256(message,n,expected)); assert(pc_sha256_hash(message,n,got)); assert(pc_equal(got,expected,32));
        unsigned size=0; size_t k=n%98;
        assert(HMAC(EVP_sha256(),key,(int)k,message,n,expected,&size)&&size==32);
        pc_span parts[2]={{message,n/2},{message+n/2,n-n/2}};
        assert(pc_hmac_sha256((pc_span){key,k},parts,2,got)); assert(pc_equal(got,expected,32));
    }
}
static void gcm(void)
{
    uint8_t key[32],nonce[12],aad[73],plain[2049],got[2049],expected[2049],tag[16],ref_tag[16],decoded[2049];
    for (unsigned trial=0; trial<96; trial++) {
        size_t n=trial<20?trial:(trial*137)%sizeof(plain),a=(trial*11)%sizeof(aad),k=trial&1?32:16;
        sample(key,k); sample(nonce,12); sample(aad,a); sample(plain,n);
        EVP_CIPHER_CTX *reference=EVP_CIPHER_CTX_new(); assert(reference); int used=0,tail=0;
        assert(EVP_EncryptInit_ex(reference,k==16?EVP_aes_128_gcm():EVP_aes_256_gcm(),NULL,NULL,NULL));
        assert(EVP_CIPHER_CTX_ctrl(reference,EVP_CTRL_GCM_SET_IVLEN,12,NULL));
        assert(EVP_EncryptInit_ex(reference,NULL,NULL,key,nonce));
        assert(EVP_EncryptUpdate(reference,NULL,&used,aad,(int)a));
        assert(EVP_EncryptUpdate(reference,expected,&used,plain,(int)n)); assert(used==(int)n);
        assert(EVP_EncryptFinal_ex(reference,expected+used,&tail)); assert(!tail);
        assert(EVP_CIPHER_CTX_ctrl(reference,EVP_CTRL_GCM_GET_TAG,16,ref_tag));
        EVP_CIPHER_CTX_free(reference);
        pc_aes ours; assert(pc_aes_init(&ours,key,k));
        assert(pc_gcm_seal(&ours,nonce,(pc_span){aad,a},plain,got,n,tag));
        assert(pc_equal(got,expected,n)&&pc_equal(tag,ref_tag,16));
        assert(pc_gcm_open(&ours,nonce,(pc_span){aad,a},got,decoded,n,tag)); assert(pc_equal(decoded,plain,n));
        tag[trial%16]^=1; memset(decoded,0xa5,sizeof(decoded));
        assert(!pc_gcm_open(&ours,nonce,(pc_span){aad,a},got,decoded,n,tag));
        for (size_t i=0; i<sizeof(decoded); i++) assert(decoded[i]==0xa5);
    }
}
static void cbc(void)
{
    uint8_t key[32],iv[16],plain[512],expected[528],cipher[512],decoded[512];
    for(unsigned trial=0;trial<66;trial++) {
        size_t n=(trial/2)*16,k=trial&1?32:16;sample(key,k);sample(iv,16);sample(plain,n);
        EVP_CIPHER_CTX *reference=EVP_CIPHER_CTX_new();assert(reference);int used=0,tail=0;
        assert(EVP_EncryptInit_ex(reference,k==16?EVP_aes_128_cbc():EVP_aes_256_cbc(),NULL,key,iv));
        assert(EVP_CIPHER_CTX_set_padding(reference,0));
        assert(EVP_EncryptUpdate(reference,expected,&used,plain,(int)n));
        assert(EVP_EncryptFinal_ex(reference,expected+used,&tail));assert(used+tail==(int)n);
        EVP_CIPHER_CTX_free(reference);
        pc_aes ours;assert(pc_aes_init(&ours,key,k));
        assert(pc_aes_cbc(&ours,iv,plain,cipher,n,1)&&pc_equal(cipher,expected,n));
        assert(pc_aes_cbc(&ours,iv,expected,decoded,n,0)&&pc_equal(decoded,plain,n));
        memcpy(decoded,expected,n);assert(pc_aes_cbc(&ours,iv,decoded,decoded,n,0)&&pc_equal(decoded,plain,n));
    }
}
static void modular(void)
{
    static const size_t sizes[]={4,32,64,256,384,512};
    BN_CTX *reference=BN_CTX_new(); BIGNUM *a=BN_new(),*b=BN_new(),*mod=BN_new(),*expected=BN_new();
    assert(reference&&a&&b&&mod&&expected);
    for (unsigned s=0; s<sizeof(sizes)/sizeof(*sizes); s++) for (unsigned trial=0; trial<12; trial++) {
        size_t n=sizes[s]; uint8_t modulus[512],ab[512],bb[512],wanted[512],got[512];
        sample(modulus,n); modulus[0]|=0x80; modulus[n-1]|=1; sample(ab,n); sample(bb,n);
        assert(BN_bin2bn(modulus,(int)n,mod)); assert(BN_bin2bn(ab,(int)n,a)); assert(BN_bin2bn(bb,(int)n,b));
        assert(BN_nnmod(a,a,mod,reference)); assert(BN_nnmod(b,b,mod,reference));
        assert(BN_bn2binpad(a,ab,(int)n)==(int)n); assert(BN_bn2binpad(b,bb,(int)n)==(int)n);
        pc_modulus ours; uint32_t x[PC_BN_WORDS],y[PC_BN_WORDS],xm[PC_BN_WORDS],ym[PC_BN_WORDS],z[PC_BN_WORDS];
        assert(pc_modulus_init(&ours,modulus,n)); pc_bn_load(x,ours.words,ab,n); pc_bn_load(y,ours.words,bb,n);
        pc_mod_in(&ours,xm,x); pc_mod_in(&ours,ym,y); pc_mod_mul(&ours,z,xm,ym); pc_mod_out(&ours,z,z); pc_bn_store(got,n,z);
        assert(BN_mod_mul(expected,a,b,mod,reference)); assert(BN_bn2binpad(expected,wanted,(int)n)==(int)n); assert(pc_equal(got,wanted,n));
        pc_mod_add(&ours,z,x,y); pc_bn_store(got,n,z); assert(BN_mod_add(expected,a,b,mod,reference));
        assert(BN_bn2binpad(expected,wanted,(int)n)==(int)n); assert(pc_equal(got,wanted,n));
        pc_mod_sub(&ours,z,x,y); pc_bn_store(got,n,z); assert(BN_mod_sub(expected,a,b,mod,reference));
        assert(BN_bn2binpad(expected,wanted,(int)n)==(int)n); assert(pc_equal(got,wanted,n));
    }
    BN_free(a); BN_free(b); BN_free(mod); BN_free(expected); BN_CTX_free(reference);
}
static void curve(void)
{
    EC_GROUP *group=EC_GROUP_new_by_curve_name(NID_X9_62_prime256v1); BN_CTX *context=BN_CTX_new();
    EC_POINT *point=EC_POINT_new(group),*peer=EC_POINT_new(group),*shared=EC_POINT_new(group);
    BIGNUM *scalar=BN_new(),*other=BN_new(),*order=BN_new(),*x=BN_new();
    assert(group&&context&&point&&peer&&shared&&scalar&&other&&order&&x);
    assert(EC_GROUP_get_order(group,order,context));
    for (unsigned trial=0; trial<24; trial++) {
        uint8_t bytes[32],other_bytes[32],got[65],expected[65],peer_bytes[65],secret[32],expected_secret[32];
        sample(bytes,32); sample(other_bytes,32); assert(BN_bin2bn(bytes,32,scalar)); assert(BN_bin2bn(other_bytes,32,other));
        assert(BN_nnmod(scalar,scalar,order,context)&&BN_nnmod(other,other,order,context));
        assert(!BN_is_zero(scalar)&&!BN_is_zero(other)); assert(BN_bn2binpad(scalar,bytes,32)==32);
        assert(EC_POINT_mul(group,point,scalar,NULL,NULL,context));
        assert(EC_POINT_point2oct(group,point,POINT_CONVERSION_UNCOMPRESSED,expected,65,context)==65);
        assert(pc_p256_public(bytes,got)); assert(pc_equal(got,expected,65));
        assert(EC_POINT_mul(group,peer,other,NULL,NULL,context));
        assert(EC_POINT_point2oct(group,peer,POINT_CONVERSION_UNCOMPRESSED,peer_bytes,65,context)==65);
        assert(pc_p256_shared(bytes,peer_bytes,secret)); assert(EC_POINT_mul(group,shared,NULL,peer,scalar,context));
        assert(EC_POINT_get_affine_coordinates_GFp(group,shared,x,NULL,context));
        assert(BN_bn2binpad(x,expected_secret,32)==32); assert(pc_equal(secret,expected_secret,32));
        peer_bytes[32]^=1; assert(!pc_p256_shared(bytes,peer_bytes,secret));
    }
    BN_free(scalar); BN_free(other); BN_free(order); BN_free(x); BN_CTX_free(context);
    EC_POINT_free(point); EC_POINT_free(peer); EC_POINT_free(shared); EC_GROUP_free(group);
}
static void rsa(void)
{
    for (unsigned trial=0; trial<3; trial++) {
        unsigned bits=trial==2?4096:2048; RSA *key=RSA_new(); BIGNUM *exponent=BN_new();
        assert(key&&exponent&&BN_set_word(exponent,trial==1?3:65537)); assert(RSA_generate_key_ex(key,(int)bits,exponent,NULL));
        const BIGNUM *n,*e; RSA_get0_key(key,&n,&e,NULL); pc_rsa ours={0};
        ours.size=(size_t)RSA_size(key); ours.exponent=(uint32_t)BN_get_word(e);
        assert(BN_bn2binpad(n,ours.modulus,(int)ours.size)==(int)ours.size);
        for (unsigned i=0; i<12; i++) {
            uint8_t message[113],digest[32],signature[512]; unsigned size=0;
            sample(message,sizeof(message)); assert(SHA256(message,sizeof(message),digest));
            assert(RSA_sign(NID_sha256,digest,32,signature,&size,key)); assert(size==ours.size);
            assert(pc_rsa_sha256_verify(&ours,digest,(pc_span){signature,size}));
            signature[i%size]^=1; assert(!pc_rsa_sha256_verify(&ours,digest,(pc_span){signature,size}));
            assert(!pc_rsa_sha256_verify(&ours,digest,(pc_span){signature,size-1}));
        }
        BN_free(exponent); RSA_free(key);
    }
}
int main(void)
{
    hashes(); cbc(); gcm(); modular(); curve(); rsa();
    printf("independent hash/HMAC/CBC/GCM/modular/P-256/RSA oracle passed (%s)\n",pc_aes_backend()); return 0;
}
