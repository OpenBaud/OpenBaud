#ifndef GW_PROTO_UA_CRYPTO_H
#define GW_PROTO_UA_CRYPTO_H
#include "proto_crypto.h"
/* SHA-1 is confined to the mandated UA certificate thumbprint and legacy
 * Basic256Sha256 OAEP. Never used for certificate signatures or integrity. */
int pc_sha1_hash(const void *,size_t,uint8_t[20]);
/* OAEP empty label, MGF1 with the same hash; sha256=0 selects SHA-1.
 * One RSA block. Output and length stay unchanged on failure. */
int pc_rsa_oaep_seal(const pc_rsa *,int,pc_span,pc_random_fn,void *,uint8_t *,size_t);
int pc_rsa_oaep_open(const pc_rsa_private *,int,pc_span,pc_random_fn,void *,uint8_t *,size_t,size_t *);
/* PSS SHA256/MGF1-SHA256, salt length exactly 32, emBits=modBits-1. */
int pc_rsa_pss_sign(const pc_rsa_private *,const uint8_t[32],pc_random_fn,void *,uint8_t *,size_t);
int pc_rsa_pss_verify(const pc_rsa *,const uint8_t[32],pc_span);
#endif
