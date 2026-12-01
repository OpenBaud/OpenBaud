#ifndef GW_PROTO_X509_H
#define GW_PROTO_X509_H
#include "proto_crypto.h"
#define PC_CERT_MAX 16384u
#define PC_CHAIN_MAX 5u
#define PC_TRUST_MAX 4u
#define PC_EKU_SERVER 1u
#define PC_EKU_CLIENT 2u
typedef struct {
    pc_span der,tbs,signature,issuer,subject;
    pc_span dns[16],ips[8],uris[8];
    unsigned dns_count,ip_count,uri_count;
    pc_rsa key;
    uint8_t fingerprint[32];
    int64_t not_before,not_after;
    unsigned ca,path_limit,has_path_limit,key_usage,has_key_usage,eku,has_eku;
} pc_certificate;
typedef struct {
    const char *dns;
    const uint8_t *ip;
    size_t ip_size;
    const char *application_uri;
    unsigned eku;
} pc_identity;
/* Certificates retain spans into immutable caller-owned DER. */
int pc_certificate_parse(pc_span der, pc_certificate *cert, char *error, size_t size);
int pc_certificate_chain(const pc_span *chain, size_t count,
                          const pc_span *trust, size_t trust_count,
                          const pc_identity *identity, int64_t now,
                          pc_rsa *peer_key, char *error, size_t size);
/* Reads one PEM certificate; consumed permits bounded certificate bundles. */
int pc_certificate_pem(pc_span input, uint8_t *der, size_t capacity,
                        size_t *der_size, size_t *consumed);
#endif
