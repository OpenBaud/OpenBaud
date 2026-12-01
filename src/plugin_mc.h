#ifndef GW_PLUGIN_MC_H
#define GW_PLUGIN_MC_H
#include "plugin_native.h"
typedef struct plugin_mc plugin_mc;
int plugin_mc_validate(const cJSON *,char *,size_t);
int plugin_mc_config(const cJSON *,const cJSON *,char *,size_t);
cJSON *plugin_mc_schema(void);
plugin_mc *plugin_mc_new(const cJSON *,const cJSON *,plugin_native_io,void *,int);
void plugin_mc_event(plugin_mc *,int,const void *,size_t);
int plugin_mc_call(plugin_mc *,const char *,const cJSON *,cJSON **);
int plugin_mc_stop(plugin_mc *);
void plugin_mc_free(plugin_mc *);
int plugin_mc_write_status(plugin_mc *,uint64_t,pc_device_write *);
void plugin_mc_cancel_write(plugin_mc *,uint64_t);
#endif
