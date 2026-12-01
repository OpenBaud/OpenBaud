#ifndef GW_PLUGIN_WORK_H
#define GW_PLUGIN_WORK_H
#include "protocol/proto_tls.h"

#define PLUGIN_WORK_CAPACITY 16u
#define PLUGIN_WORK_ADDRESSES 4u
#define PLUGIN_WORK_MAX_WORKERS 3u
typedef struct plugin_work plugin_work;
enum plugin_work_kind { PLUGIN_WORK_TLS, PLUGIN_WORK_DNS, PLUGIN_WORK_UA };
/* The queue owns accepted items. No instance pointers cross to workers. */
typedef struct plugin_work_item {
    enum plugin_work_kind kind;
    uint64_t owner, connection;
    pc_tls_job *tls;
    /* UA jobs own their protocol state and immutable credentials. They never
     * contain a gateway instance or socket; generation checks discard returns
     * after stop/reconfigure. The destructor also handles cancelled work. */
    void *payload;
    void (*execute)(void *);
    void (*destroy)(void *);
    char host[254], addresses[PLUGIN_WORK_ADDRESSES][46];
    unsigned address_count;
    int error;
} plugin_work_item;
plugin_work *plugin_work_new(void (*notify)(void *), void *owner);
plugin_work *plugin_work_new_with_workers(void (*notify)(void *),void *owner,unsigned workers);
int plugin_work_submit(plugin_work *, plugin_work_item *);
plugin_work_item *plugin_work_take(plugin_work *);
/* Removes one queued/completed item for a closed owner. Caller frees it.
 * Already executing work finishes normally and is discarded by generation. */
plugin_work_item *plugin_work_cancel(plugin_work *,uint64_t owner);
void plugin_work_item_free(plugin_work_item *);
void plugin_work_free(plugin_work *);
#endif
