#ifndef GW_PLUGIN_HTTP_CLIENT_H
#define GW_PLUGIN_HTTP_CLIENT_H
#include "plugin_native.h"

typedef struct plugin_http_client plugin_http_client;
cJSON *plugin_http_schema(void);
int plugin_http_validate(const cJSON *definition, char *why, size_t size);
int plugin_http_config(const cJSON *config, char *why, size_t size);
void plugin_http_restore(cJSON *config, const cJSON *previous);
void plugin_http_defaults(cJSON *config, const cJSON *definition);
plugin_http_client *plugin_http_new(const cJSON *config, plugin_native_io io,
                                    void *owner, const char *id, int trial);
void plugin_http_tick(plugin_http_client *client);
int plugin_http_resolve(plugin_http_client *client, const cJSON *request);
void plugin_http_free(plugin_http_client *client);
#endif
