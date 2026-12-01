#ifndef GW_PROTO_CRYPTO_H
#define GW_PROTO_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

/* This core has no gateway, JSON, socket or third-party library dependency. */
typedef struct { const uint8_t *data; size_t size; } pc_span;
typedef int (*pc_random_fn)(void *owner, uint8_t *out, size_t size);
void pc_wipe(void *data, size_t size);
int pc_equal(const void *a, const void *b, size_t size);

typedef struct {
    uint32_t h[8];
    uint64_t bytes;
    uint8_t block[64];
    size_t used;
    int failed;
} pc_sha256;
void pc_sha256_init(pc_sha256 *ctx);
int pc_sha256_update(pc_sha256 *ctx, const void *data, size_t size);
int pc_sha256_final(pc_sha256 *ctx, uint8_t digest[32]);
int pc_sha256_hash(const void *data, size_t size, uint8_t digest[32]);
int pc_hmac_sha256(pc_span key, const pc_span *parts, size_t count,
                   uint8_t digest[32]);
int pc_p_sha256(pc_span key, const pc_span *seed, size_t count,
                uint8_t *out, size_t size);

typedef struct { uint8_t round[240]; unsigned rounds; } pc_aes;
int pc_aes_init(pc_aes *ctx, const uint8_t *key, size_t size);
void pc_aes_encrypt(const pc_aes *ctx, const uint8_t in[16], uint8_t out[16]);
void pc_aes_decrypt(const pc_aes *ctx, const uint8_t in[16], uint8_t out[16]);
int pc_aes_cbc(const pc_aes *ctx, const uint8_t iv[16], const uint8_t *in,
               uint8_t *out, size_t size, int encrypt);
int pc_gcm_seal(const pc_aes *ctx, const uint8_t nonce[12], pc_span aad,
                const uint8_t *in, uint8_t *out, size_t size, uint8_t tag[16]);
/* On authentication failure the output is left untouched, including in-place. */
int pc_gcm_open(const pc_aes *ctx, const uint8_t nonce[12], pc_span aad,
                const uint8_t *in, uint8_t *out, size_t size,
                const uint8_t tag[16]);
const char *pc_aes_backend(void);

#define PC_RSA_BYTES 512u
typedef struct { uint8_t modulus[PC_RSA_BYTES]; size_t size; uint32_t exponent; } pc_rsa;
int pc_rsa_sha256_verify(const pc_rsa *key, const uint8_t digest[32],
                         pc_span signature);
typedef struct pc_rsa_private pc_rsa_private;
/* Balanced two-prime RSA, 2048..4096 bits (modulus width a multiple of 32).
 * Unencrypted PKCS#1/PKCS#8 only. Import checks n=p*q, d/CRT exponent relations
 * and q's inverse modulo p; it does not perform a primality test.
 * Signing uses fresh multiplicative blinding, fixed-width CRT operations and
 * public verification before release. Outputs are unchanged on failure. */
pc_rsa_private *pc_rsa_private_der(pc_span der);
pc_rsa_private *pc_rsa_private_pem(pc_span pem);
pc_rsa_private *pc_rsa_private_clone(const pc_rsa_private *key);
const pc_rsa *pc_rsa_private_public(const pc_rsa_private *key);
void pc_rsa_private_free(pc_rsa_private *key);
size_t pc_rsa_private_memory(const pc_rsa_private *key);
int pc_rsa_sha256_sign(const pc_rsa_private *key,const uint8_t digest[32],
                       pc_random_fn random,void *owner,uint8_t *signature,size_t capacity);
/* SEC1 uncompressed P-256 points; rejects invalid scalars and curve points. */
int pc_p256_public(const uint8_t scalar[32], uint8_t point[65]);
int pc_p256_shared(const uint8_t scalar[32], const uint8_t point[65],
                    uint8_t secret[32]);

#endif
