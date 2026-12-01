#ifndef GW_PLUGIN_VM_H
#define GW_PLUGIN_VM_H
#include <stddef.h>
#include <stdint.h>
#define PLUGIN_MODULE_MAX (1024u * 1024u)
#define PLUGIN_BUFFER_MAX 8192u
typedef struct plugin_vm plugin_vm;
typedef int32_t (*plugin_host)(void *, plugin_vm *, int32_t, int32_t, int32_t, int32_t);
int plugin_vm_init(void);
void plugin_vm_shutdown(void);
plugin_vm *plugin_vm_load(const void *, size_t, plugin_host, void *, char *, size_t);
void plugin_vm_free(plugin_vm *);
int plugin_vm_call(plugin_vm *, const char *, uint32_t *, unsigned, const void *, size_t);
void *plugin_vm_memory(plugin_vm *, uint32_t, uint32_t);
const char *plugin_vm_error(plugin_vm *);
#endif
