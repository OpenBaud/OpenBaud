#ifndef GW_PROTO_TLS_H
#define GW_PROTO_TLS_H
#include "proto_x509.h"

/* TLS 1.2 client: ECDHE_RSA / P-256 / AES-128-GCM / SHA-256, EMS required.
 * No sockets, threads, third-party crypto or insecure verification switch.
 * Output belongs to the connection owner and supports partial transport writes.
 * Immutable trust DER remains alive for the TLS context. Jobs copy peer/trust
 * DER; platform callback owners outlive jobs. Each job obtains fresh time. */
typedef struct pc_tls pc_tls;
typedef struct pc_tls_job pc_tls_job;
typedef int64_t (*pc_wall_time_fn)(void *owner);
typedef int (*pc_plain_fn)(void *owner, pc_span plaintext);
typedef struct {
    const char *server_name;
    pc_span trust[PC_TRUST_MAX];
    size_t trust_count;
    pc_wall_time_fn wall_time;
    void *time_owner;
    pc_random_fn random;
    void *random_owner;
    pc_plain_fn plaintext;
    void *plaintext_owner;
} pc_tls_config;
typedef struct {
    pc_span chain[PC_CHAIN_MAX]; size_t chain_count;
    const pc_rsa_private *key;
    pc_wall_time_fn wall_time; void *time_owner;
    pc_random_fn random; void *random_owner;
    pc_plain_fn plaintext; void *plaintext_owner;
} pc_tls_server_config;
enum pc_tls_state {
    PC_TLS_INITIAL, PC_TLS_SERVER_HELLO, PC_TLS_CERTIFICATE, PC_TLS_KEY_EXCHANGE,
    PC_TLS_HELLO_DONE, PC_TLS_WORK, PC_TLS_SERVER_CCS, PC_TLS_SERVER_FINISHED,
    PC_TLS_CLIENT_HELLO, PC_TLS_CLIENT_KEY_EXCHANGE, PC_TLS_CLIENT_CCS,
    PC_TLS_CLIENT_FINISHED, PC_TLS_SERVER_FINALIZE,
    PC_TLS_OPEN, PC_TLS_CLOSING, PC_TLS_CLOSED, PC_TLS_FAILED
};
pc_tls *pc_tls_new(const pc_tls_config *config);
/* Server chain/key are immutable caller-owned for the context lifetime. Jobs
 * clone private keys/scalars and may outlive the context. No client certificate
 * requests, session resumption, ALPN, renegotiation or insecure TLS modes. */
pc_tls *pc_tls_server_new(const pc_tls_server_config *config);
void pc_tls_free(pc_tls *tls);
int pc_tls_start(pc_tls *tls);
int pc_tls_input(pc_tls *tls, pc_span input, size_t *consumed);
pc_span pc_tls_output(const pc_tls *tls);
int pc_tls_written(pc_tls *tls, size_t size);
/* 1 accepted, 0 output backpressure, -1 failed. Plaintext is bounded to 16 KiB. */
int pc_tls_write(pc_tls *tls, pc_span plaintext);
int pc_tls_close(pc_tls *tls);
int pc_tls_eof(pc_tls *tls);
enum pc_tls_state pc_tls_status(const pc_tls *tls);
const char *pc_tls_error(const pc_tls *tls);
/* A job owns its peer data and contains no TLS context pointer. It can outlive
 * the connection. The owner checks its connection generation before finishing.
 * execute is worker-only; finish consumes the job on the connection owner. */
pc_tls_job *pc_tls_take_job(pc_tls *tls);
void pc_tls_execute_job(pc_tls_job *job);
int pc_tls_finish_job(pc_tls *tls, pc_tls_job *job);
void pc_tls_free_job(pc_tls_job *job);
size_t pc_tls_job_memory(const pc_tls_job *job);
size_t pc_tls_memory(const pc_tls *tls);
#endif
