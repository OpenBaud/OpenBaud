#ifndef GW_PROTO_UA_SERVER_H
#define GW_PROTO_UA_SERVER_H
#include "proto_ua_secure.h"
#define UA_POINTS_MAX 32u
#define UA_OUTPUT_MAX (UA_MESSAGE_MAX+16u*128u)
typedef struct {
    char key[49],name[97];unsigned type;int writable,external;double initial;
} ua_server_point;
typedef struct { double value;uint32_t status;uint64_t source_ms,observed_ms; } ua_sample;
typedef struct {
    ua_secure_config security;
    const char *endpoint_url,*namespace_uri;
    const ua_server_point *points;size_t point_count;
    int allow_write;
    int defer_writes;
} ua_server_config;
typedef struct ua_server ua_server;
/* Single connection service core; immutable credentials/config must outlive it.
 * Transfer exclusive ownership to the bounded crypto work queue when used by
 * the gateway. No sockets, JSON, threads or gateway pointers live in this core. */
ua_server *ua_server_new(const ua_server_config *,uint64_t,uint64_t,char *,size_t);
void ua_server_free(ua_server *);
int ua_server_frame(ua_server *,pc_span,uint64_t,uint64_t);
/* Complete-chunk receive time and processing time are monotonic milliseconds.
 * Token expiry is checked at receipt; service/output timers use processing.
 * The embedding event owner must capture receive time, never the remote peer. */
int ua_server_frame_received(ua_server *,pc_span,uint64_t received_at,uint64_t now,uint64_t epoch);
int ua_server_tick(ua_server *,uint64_t,uint64_t);
pc_span ua_server_output(ua_server *);
void ua_server_snapshot(ua_server *,const ua_sample *,size_t);
/* Consume local writes only after the authenticated operation completed. */
uint32_t ua_server_writes(ua_server *,ua_sample[UA_POINTS_MAX]);
int ua_server_active(const ua_server *);
/* Deferred source writes cross the worker boundary as plain typed values.
 * The embedding owner starts IO and returns a status before the reply is sealed. */
size_t ua_server_take_write(ua_server *,unsigned[UA_POINTS_MAX],double[UA_POINTS_MAX]);
int ua_server_complete_write(ua_server *,uint32_t fallback,const uint32_t *codes,size_t count,uint64_t now,uint64_t epoch);
#endif
