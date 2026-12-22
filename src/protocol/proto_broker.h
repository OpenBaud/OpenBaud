#ifndef GW_PROTO_BROKER_H
#define GW_PROTO_BROKER_H
#include "proto_mqtt.h"
typedef struct pc_broker pc_broker;
enum pc_broker_permission { PC_BROKER_PUBLISH,PC_BROKER_SUBSCRIBE,PC_BROKER_RECEIVE };
typedef struct {
    unsigned connections,sessions,subscriptions,subscriptions_per_session;
    unsigned queued_per_session,inflight_per_session,retained;
    size_t queued_bytes_per_session,memory_budget;
    unsigned connect_timeout_ms,blocked_timeout_ms;
    /* The host MUST call open only after authenticated, encrypted TLS opens.
     * Callbacks run in the owner thread: bounded, nonblocking, no reentry.
     * authenticate returns a stable nonzero account ID, or zero to deny.
     * All permissions default to deny. RECEIVE is checked on actual topics,
     * including retained/replayed messages, independently of SUBSCRIBE. */
    uint64_t (*authenticate)(void *,pc_span client,pc_span username,pc_span password);
    int (*authorize)(void *,uint64_t account,pc_span topic,enum pc_broker_permission);
    /* 1 copies plaintext, 0 temporarily full, -1 connection lost. */
    int (*send)(void *,uint64_t connection,pc_span);
    void (*close)(void *,uint64_t connection);
    void *owner;
} pc_broker_config;
typedef struct {
    uint64_t connected,disconnected,authenticated,auth_refused,denied,published,delivered,blocked,will_dropped;
    unsigned connections,sessions,subscriptions,retained,queued,inbound_qos2;
    size_t memory_bytes,peak_bytes;
} pc_broker_stats;
/* Bounded MQTT 3.1.1 owner. Sessions/retained data are RAM-only and survive
 * transport reconnects, not process restarts. Topic/filter <=512 bytes, <=16
 * levels, client IDs <=128, credentials <=256, <=16 filters per request.
 * ID low 16 bits are a 1-based slot <=config.connections, upper bits are a
 * host generation (same convention as tls_listener); stale IDs are ignored.
 * One caller thread drives all APIs; no sockets, threads or JSON in this core. */
pc_broker *pc_broker_new(const pc_broker_config *);
void pc_broker_free(pc_broker *);
int pc_broker_open(pc_broker *,uint64_t connection,uint64_t now_ms);
int pc_broker_input(pc_broker *,uint64_t connection,pc_span);
/* Transport read control: stop receiving when complete packets accumulate;
 * continue an incomplete packet so a large frame cannot deadlock at a water
 * mark. RX is bounded to 64 KiB; TX is bounded to 32 KiB per peer. */
int pc_broker_pause_read(pc_broker *,uint64_t connection);
void pc_broker_closed(pc_broker *,uint64_t connection);
/* Fair rotating peer budget; returns processed packets, -1 invalid budget.
 * Each step queues <=64 deliveries and submits <=256 KiB to the transport.
 * Fanout is indexed and bounded by configured subscriptions/session limits.
 * A full subscriber queue defers the publisher's packet, WITHOUT its ACK.
 * After blocked_timeout the publisher disconnects; QoS2 state is preserved
 * in persistent sessions. Administrators must free exhausted offline queues. */
int pc_broker_step(pc_broker *,uint64_t now_ms,unsigned packet_budget);
/* Continue without sleeping until one rotation has made no progress.
 * Partial input and blocked or unacknowledged deliveries do not keep it set. */
int pc_broker_has_work(const pc_broker *);
pc_broker_stats pc_broker_snapshot(const pc_broker *);
/* Administrative session removal, including its offline messages. */
int pc_broker_forget(pc_broker *,pc_span client);
#endif
