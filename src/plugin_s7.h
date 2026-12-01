#ifndef GW_PLUGIN_S7_H
#define GW_PLUGIN_S7_H
#include "plugin_native.h"
typedef struct plugin_s7 plugin_s7;
int plugin_s7_validate(const cJSON *,char *,size_t);
int plugin_s7_config(const cJSON *,const cJSON *,char *,size_t);
cJSON *plugin_s7_schema(void);
plugin_s7 *plugin_s7_new(const cJSON *,const cJSON *,plugin_native_io,void *,int);
void plugin_s7_event(plugin_s7 *,int,const void *,size_t);
int plugin_s7_call(plugin_s7 *,const char *,const cJSON *,cJSON **);
int plugin_s7_stop(plugin_s7 *);
void plugin_s7_free(plugin_s7 *);
int plugin_s7_write_status(plugin_s7 *,uint64_t,pc_device_write *);
void plugin_s7_cancel_write(plugin_s7 *,uint64_t);
#endif
