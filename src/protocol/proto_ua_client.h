#ifndef GW_PROTO_UA_CLIENT_H
#define GW_PROTO_UA_CLIENT_H
#include "proto_ua_server.h"
typedef struct {
    char key[49],name[97],node[224];unsigned type;
    int array_index; /* -1 scalar, otherwise read-only numeric array element. */
    double scale,offset;int writable;
} ua_client_point;
typedef struct {
    ua_secure_config security;const char *endpoint_url,*namespace_uri;
    const ua_client_point *points;size_t point_count;
    unsigned interval_ms,timeout_ms,channel_lifetime_ms;int subscribe;
} ua_client_config;
enum ua_client_phase { UA_WAIT_ACK,UA_WAIT_OPEN,UA_WAIT_CREATE,UA_WAIT_ACTIVATE,UA_WAIT_NAMESPACE,UA_WAIT_READ,UA_WAIT_SUB,UA_WAIT_MONITORS,UA_READY,UA_CLIENT_FAILED };
enum ua_write_result { UA_WRITE_NONE,UA_WRITE_QUEUED,UA_WRITE_PENDING,UA_WRITE_ACKNOWLEDGED,UA_WRITE_REJECTED,UA_WRITE_UNCERTAIN,UA_WRITE_NOT_SENT,UA_WRITE_PARTIAL };
typedef struct { enum ua_write_result result;uint64_t id,at;uint32_t codes[32];unsigned count;int has_codes; } ua_write_status;
typedef struct { char node_id[224],browse_name[193],display_name[193];unsigned node_class; } ua_browse_entry;
typedef struct { uint64_t id;uint32_t status;int pending,has_more;size_t count;ua_browse_entry entries[32]; } ua_browse_result;
typedef struct ua_client ua_client;
ua_client *ua_client_new(const ua_client_config *,uint64_t,uint64_t,char *,size_t);
void ua_client_free(ua_client *);
int ua_client_frame(ua_client *,pc_span,uint64_t,uint64_t);
/* Trusted embedding timestamps, matching ua_server_frame_received. */
int ua_client_frame_received(ua_client *,pc_span,uint64_t received_at,uint64_t now,uint64_t epoch);
int ua_client_tick(ua_client *,uint64_t,uint64_t);
pc_span ua_client_output(ua_client *);
enum ua_client_phase ua_client_state(const ua_client *);
unsigned ua_client_node_index(const ua_client *,unsigned point); /* First point with this resolved NodeId. */
const ua_sample *ua_client_values(const ua_client *);
typedef struct { double value; uint64_t mono_ms, source_ms; uint32_t status; unsigned point; int has_source, notification; } ua_client_observation;
/* Consume the actual values in the last accepted frame, in wire order. */
size_t ua_client_take_observations(ua_client *, const ua_client_observation **);
uint64_t ua_client_revision(const ua_client *);
uint32_t ua_client_error(const ua_client *);
int ua_client_queue_write(ua_client *,const unsigned *,const double *,size_t,uint64_t,uint64_t);
ua_write_status ua_client_last_write(const ua_client *);
int ua_client_queue_browse(ua_client *,const char *,int next_page,uint64_t);
const ua_browse_result *ua_client_browse_result(const ua_client *);
void ua_client_disconnect(ua_client *,uint64_t);
#endif
