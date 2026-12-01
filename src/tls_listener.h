#ifndef GW_TLS_LISTENER_H
#define GW_TLS_LISTENER_H
#include "protocol/proto_tls.h"
/* Linux transport owner. No JSON or gateway/plugin instance dependency.
 * Caller drives poll from one event domain; two bounded shared workers handle
 * RSA/P-256. Callbacks must not block, poll recursively, or free the listener.
 * Certificate/key/platform owners remain valid until listener_free returns. */
typedef struct tls_listener tls_listener;
typedef struct {
    const char *host; unsigned port,max_connections,max_handshakes,handshakes_per_second;
    /* Explicit transport selection. Zero preserves TLS for existing callers.
     * Plain TCP creates no TLS state or crypto worker pool. */
    int plaintext_mode;
    unsigned handshake_timeout_ms,idle_timeout_ms;
    size_t memory_budget;
    pc_tls_server_config tls;
    int (*plaintext)(void *,uint64_t,pc_span);
    void (*event)(void *,uint64_t,int,const char *);
    void *owner;
} tls_listener_config;
typedef struct {
    uint64_t accepted,opened,closed,rejected,failed,stale_jobs,cancelled_jobs,received,sent;
    unsigned active,handshakes,active_peak;
    size_t owner_bytes,owner_peak_bytes,job_bytes,job_peak_bytes;
} tls_listener_stats;
tls_listener *tls_listener_new(const tls_listener_config *config,char *error,size_t size);
unsigned tls_listener_port(const tls_listener *listener);
int tls_listener_poll(tls_listener *listener,unsigned timeout_ms,unsigned event_budget);
int tls_listener_write(tls_listener *listener,uint64_t connection,pc_span bytes);
/* Owner-only read backpressure. Ciphertext already read can still deliver one
 * record; applications must reserve room for that bounded remainder. */
int tls_listener_pause_read(tls_listener *,uint64_t connection,int paused);
/* Graceful close is deferred to the owner loop; IDs never expose descriptors. */
void tls_listener_close(tls_listener *listener,uint64_t connection);
tls_listener_stats tls_listener_snapshot(const tls_listener *listener);
void tls_listener_free(tls_listener *listener);
#endif
