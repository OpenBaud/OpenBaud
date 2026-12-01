#ifndef GW_PLUGIN_BROKER_H
#define GW_PLUGIN_BROKER_H
#include "plugin_native.h"
typedef struct plugin_broker plugin_broker;
int plugin_broker_validate(const cJSON *,char *,size_t);
int plugin_broker_config(const cJSON *,char *,size_t);
cJSON *plugin_broker_schema(void);
plugin_broker *plugin_broker_new(const cJSON *,plugin_native_io,void *,int);
void plugin_broker_event(plugin_broker *,int);
int plugin_broker_stop(plugin_broker *);
int plugin_broker_call(plugin_broker *,const char *,cJSON **);
void plugin_broker_free(plugin_broker *);
#endif
