#ifndef GW_PLUGIN_MODBUS_SERVER_H
#define GW_PLUGIN_MODBUS_SERVER_H
#include "plugin_native.h"
typedef struct plugin_modbus_server plugin_modbus_server;
int plugin_modbus_server_validate(const cJSON *, char *, size_t);
int plugin_modbus_server_config(const char *, const cJSON *, char *, size_t);
cJSON *plugin_modbus_server_schema(const char *);
plugin_modbus_server *plugin_modbus_server_new(const char *, const cJSON *, plugin_native_io, void *, int trial);
void plugin_modbus_server_event(plugin_modbus_server *, int);
int plugin_modbus_server_fd(const plugin_modbus_server *);
int plugin_modbus_server_call(plugin_modbus_server *, const char *, const cJSON *, cJSON **);
void plugin_modbus_server_free(plugin_modbus_server *);
void plugin_modbus_server_write_complete(plugin_modbus_server *,uint64_t,const pc_device_write *,int modbus_source);
#endif
