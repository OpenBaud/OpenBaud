#ifndef GW_PROTO_BIGNUM_H
#define GW_PROTO_BIGNUM_H
#include "proto_crypto.h"
#define PC_BN_WORDS (PC_RSA_BYTES / 4u)
/* Internal fixed-width RSA primitives for the standard OAEP/PSS encodings.
 * Private operations blind, verify the result and never expose partial output. */
int pc_rsa_public_block(const pc_rsa *,const uint8_t *,uint8_t *);
int pc_rsa_private_block(const pc_rsa_private *,const uint8_t *,pc_random_fn,void *,uint8_t *);
typedef struct {
    size_t words;
    uint32_t modulus[PC_BN_WORDS], r2[PC_BN_WORDS], inverse;
} pc_modulus;
int pc_modulus_init(pc_modulus *ctx, const uint8_t *bytes, size_t size);
void pc_bn_load(uint32_t *out, size_t words, const uint8_t *in, size_t size);
void pc_bn_store(uint8_t *out, size_t size, const uint32_t *in);
uint32_t pc_bn_zero(const uint32_t *a, size_t words);
uint32_t pc_bn_less(const uint32_t *a, const uint32_t *b, size_t words);
void pc_bn_select(uint32_t *out, const uint32_t *a, const uint32_t *b,
                   size_t words, uint32_t choose_b);
void pc_mod_add(const pc_modulus *ctx, uint32_t *out,
                 const uint32_t *a, const uint32_t *b);
void pc_mod_sub(const pc_modulus *ctx, uint32_t *out,
                 const uint32_t *a, const uint32_t *b);
void pc_mod_mul(const pc_modulus *ctx, uint32_t *out,
                 const uint32_t *a, const uint32_t *b);
void pc_mod_in(const pc_modulus *ctx, uint32_t *out, const uint32_t *normal);
void pc_mod_out(const pc_modulus *ctx, uint32_t *out, const uint32_t *montgomery);
#endif
