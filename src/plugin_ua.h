#ifndef GW_PLUGIN_UA_H
#define GW_PLUGIN_UA_H
#include "plugin_native.h"
typedef struct plugin_ua plugin_ua;
int plugin_ua_validate(const cJSON *,char *,size_t);
int plugin_ua_config(const cJSON *,const cJSON *,char *,size_t);
cJSON *plugin_ua_schema(const char *);
plugin_ua *plugin_ua_new(const cJSON *,const cJSON *,plugin_native_io,void *,int);
void plugin_ua_event(plugin_ua *,int);
void plugin_ua_complete(plugin_ua *,plugin_work_item *);
int plugin_ua_fd(const plugin_ua *);
int plugin_ua_call(plugin_ua *,const char *,const cJSON *,cJSON **);
int plugin_ua_stop(plugin_ua *);
void plugin_ua_free(plugin_ua *);
int plugin_ua_write_status(plugin_ua *,uint64_t,pc_device_write *);
void plugin_ua_write_complete(plugin_ua *,uint64_t,const pc_device_write *);
void plugin_ua_cancel_write(plugin_ua *,uint64_t);
#endif
