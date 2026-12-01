#ifndef GW_PLUGIN_MQTT_H
#define GW_PLUGIN_MQTT_H
#include "plugin_native.h"
typedef struct plugin_mqtt plugin_mqtt;
int plugin_mqtt_validate(const cJSON *, char *, size_t, int);
int plugin_mqtt_config(const cJSON *, char *, size_t);
cJSON *plugin_mqtt_schema(void);
plugin_mqtt *plugin_mqtt_new(const cJSON *,const cJSON *,plugin_native_io,void *,const char *,int);
void plugin_mqtt_event(plugin_mqtt *,int,const void *,size_t);
void plugin_mqtt_complete(plugin_mqtt *,plugin_work_item *);
int plugin_mqtt_stop(plugin_mqtt *);
int plugin_mqtt_call(plugin_mqtt *,const char *,const cJSON *,cJSON **);
int plugin_mqtt_write_status(plugin_mqtt *,uint64_t,pc_device_write *);
void plugin_mqtt_cancel_write(plugin_mqtt *,uint64_t);
void plugin_mqtt_write_complete(plugin_mqtt *,uint64_t,const pc_device_write *);
void plugin_mqtt_free(plugin_mqtt *);
void plugin_mqtt_flush(plugin_mqtt *);
/* The device goes away: the bytes still owed on its connection, ending with DISCONNECT, for the channel
 * *handle. 0 when there is nothing to say or it does not fit in cap (then the connection just closes). */
size_t plugin_mqtt_goodbye(plugin_mqtt *, uint8_t *out, size_t cap, int *handle);
#endif
