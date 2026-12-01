#ifndef GW_PROTO_UA_SECURE_H
#define GW_PROTO_UA_SECURE_H
#include "proto_ua_binary.h"
#include "proto_ua_crypto.h"
#include "proto_x509.h"
#define UA_CHUNK_MAX 8192u
#define UA_MESSAGE_MAX 65536u
#define UA_CERT_MAX 4096u
#define UA_POLICY_BASIC "http://opcfoundation.org/UA/SecurityPolicy#Basic256Sha256"
#define UA_POLICY_PSS "http://opcfoundation.org/UA/SecurityPolicy#Aes256_Sha256_RsaPss"
#define UA_POLICY_NONE "http://opcfoundation.org/UA/SecurityPolicy#None"
enum ua_policy { UA_BASIC256=1,UA_AES256_PSS=2,UA_NONE=3 };
enum ua_security_mode { UA_SECURITY_NONE=1,UA_SECURITY_SIGN=2,UA_SECURITY_SIGN_ENCRYPT=3 };
typedef struct ua_secure ua_secure;
typedef struct {
    pc_span certificate,peer_certificate;
    const pc_rsa_private *private_key;
    const char *application_uri,*peer_uri,*peer_dns;
    const uint8_t *peer_ip;size_t peer_ip_size;
    enum ua_policy policy;int server;
    /* An omitted field preserves the existing SignAndEncrypt default. */
    enum ua_security_mode mode;
    pc_random_fn random;void *random_owner;
} ua_secure_config;
typedef struct {
    char type[4];char final;
    uint32_t channel,token,request,sequence;
    pc_span body; /* Valid until next open call or destruction. */
} ua_message;
ua_secure *ua_secure_new(const ua_secure_config *,int64_t epoch_sec,char *,size_t);
void ua_secure_free(ua_secure *);
const char *ua_policy_uri(enum ua_policy);
enum ua_security_mode ua_config_mode(const ua_secure_config *);
/* Install only after the authenticated OPN service response was validated.
 * Clocks are monotonic ms; old-token overlap ends on first authenticated new
 * token or its original expiry. Sequence counters never reset on renewal. */
int ua_secure_install(ua_secure *,uint32_t,uint32_t,pc_span,pc_span,uint32_t,uint64_t);
uint32_t ua_secure_channel(const ua_secure *);
uint32_t ua_secure_token(const ua_secure *);
int ua_secure_valid(const ua_secure *,uint64_t);
size_t ua_secure_body_limit(const ua_secure *,const char *,size_t chunk_size);
size_t ua_secure_seal(ua_secure *,const char *,char,uint32_t,pc_span,uint8_t *,size_t,uint64_t);
int ua_secure_open(ua_secure *,pc_span,uint64_t,int64_t,ua_message *);
/* Transport frame length: 0=incomplete, -1=invalid; validates type and cap. */
int ua_tcp_length(const uint8_t *,size_t);
/* Bounded message assembly, no interleaved request IDs or fragment deadline
 * extension. A valid abort discards assembly and returns -2. */
typedef struct { uint8_t bytes[UA_MESSAGE_MAX];size_t used;uint32_t request;unsigned chunks;uint64_t started;char type[4]; } ua_assembly;
int ua_assemble(ua_assembly *,const ua_message *,uint64_t,pc_span *);
#endif
