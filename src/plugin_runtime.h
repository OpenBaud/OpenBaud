#ifndef GW_PLUGIN_RUNTIME_H
#define GW_PLUGIN_RUNTIME_H
#include "gw.h"
/* Device ceiling per hardware spec (docs/94 §5.3): GW_PLUGIN_INSTANCE_MAX, default 1024, at most 8192. */
#define PLUGIN_INSTANCE_DEFAULT 1024u
#define PLUGIN_INSTANCE_CEILING 8192u
unsigned plugin_instance_limit(void);
int plugin_runtime_start(void);
void plugin_runtime_stop(void);
/* Call from storage/development workers, never from the HTTP event owner.
 * The command is copied into a bounded mailbox; execution has a deadline. */
int plugin_runtime_request(const char *action, const cJSON *request, const void *module, size_t size,
                           cJSON **result);
cJSON *plugin_runtime_snapshot(void);
/* Terminal receipt captured from the device owner independently of snapshots. */
cJSON *plugin_runtime_write_receipt(const char *generation, uint64_t request);
/* Every instance with its data reduced to scalars plus connection/lastWrite; full data only for the
 * listed ids (NULL: none). The plugin page asks for what it shows, not for every reading. */
cJSON *plugin_runtime_select(const cJSON *ids);
cJSON *plugin_runtime_rows(const cJSON *ids);   /* only the listed instances, with all their data */
#endif
