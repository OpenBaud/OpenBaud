#ifndef GW_PLUGIN_NATIVE_H
#define GW_PLUGIN_NATIVE_H
#include "gw.h"
#include "plugin_work.h"
#include "protocol/proto_value.h"
#include "protocol/proto_write.h"
typedef struct plugin_native plugin_native;
/* One accepted observation (docs/91 §8.1): a point that was actually read in
 * this cycle, failures included. Cached values, status refreshes and write
 * receipts are never observations. mono_ms is gw_now_ms() at acceptance. */
typedef struct { const char *key; int has_value; double value; enum pc_value_quality quality; uint64_t mono_ms;
    int has_source, notification; uint64_t source_ms; } plugin_observation;
/* One running device of a model, for rules that cover a whole model (docs/94 §15). registration is the
 * packet as text, or its bytes as upper-case hex without spaces when it was configured as hex. */
/* hex: the registration is a hex packet, shown upper-case without spaces (commands may write it otherwise) */
typedef struct { char id[65], name[161], registration[520]; unsigned unit; int online; unsigned char hex; } plugin_model_device;
typedef struct {
    int (*open)(void *);
    void (*close)(void *, int);
    int (*send)(void *, int, const void *, size_t);
    void (*timer)(void *, unsigned);
    void (*publish)(void *, cJSON *);
    void (*status)(void *, const char *);
    int (*open_host)(void *, const char *);
    int (*work)(void *, plugin_work_item *);
    void (*report)(void *, cJSON *, int);
    void (*finished)(void *);
    void (*failed)(void *,const char *);
    int (*value_lookup)(void *,const char *,const char *,uint64_t,pc_value *);
    void (*traffic)(void *,uint64_t,uint64_t);
    /* Owner-only asynchronous routing. Return a Modbus-style exception or 0.
     * Values are copied/validated before return; completion carries a unique ID. */
    int (*write_begin)(void *,const pc_device_value *,size_t,uint64_t *);
    void (*observe)(void *,const plugin_observation *,size_t);   /* optional */
    /* Fills up to cap running devices of the plugin (model); returns how many there are. *generation changes
     * whenever instances start or stop, so a caller refetches only then. Optional. */
    size_t (*model_devices)(void *,const char *,plugin_model_device *,size_t,uint64_t *);
    void (*heartbeat)(void *,uint64_t wall_ms); /* optional metadata-only snapshot update */
} plugin_native_io;
/* Definitions contain protocol + points; connections belong to instances. */
int plugin_native_validate(const cJSON *definition, char *error, size_t size);
/* New drafts enforce point rules while installed definitions remain readable. */
int plugin_native_validate_draft(const cJSON *definition, char *error, size_t size);
int plugin_native_supported(const char *protocol);
cJSON *plugin_local_io_points(void);
void plugin_dlt645_defaults(cJSON *points);
cJSON *plugin_native_protocols(void);
cJSON *plugin_native_tools(const char *protocol);
int plugin_native_config(const cJSON *definition, const cJSON *config, char *error, size_t size);
cJSON *plugin_native_schema(const char *protocol);
plugin_native *plugin_native_new(const cJSON *, const cJSON *, plugin_native_io, void *, const char *, int);
void plugin_native_event(plugin_native *, int, const void *, size_t);
void plugin_native_complete(plugin_native *, plugin_work_item *);
int plugin_native_stop(plugin_native *);
int plugin_native_fd(const plugin_native *);
void plugin_native_flush(plugin_native *);   /* report what is pending before read_status answers */
/* Last bytes for the channel *handle before the runtime closes it (MQTT: DISCONNECT, so no will). */
size_t plugin_native_goodbye(plugin_native *, uint8_t *out, size_t cap, int *handle);
int plugin_native_call(plugin_native *, const char *, const cJSON *, cJSON **);
int plugin_native_http_resolve(plugin_native *,const cJSON *);
void plugin_native_free(plugin_native *);
int plugin_native_write(plugin_native *,const pc_device_value *,size_t,uint64_t *);
int plugin_native_write_status(plugin_native *,uint64_t,pc_device_write *);
void plugin_native_write_complete(plugin_native *,uint64_t,const pc_device_write *,const plugin_native *source);
void plugin_native_cancel_write(plugin_native *,uint64_t);
/* Dial-in devices (docs/94): results from the engine are handed to the instance that owns the token. */
struct dialin_result;
uint64_t plugin_native_dialin_token(const plugin_native *);
void plugin_native_dialin(plugin_native *,const struct dialin_result *);
#endif
