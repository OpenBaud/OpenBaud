/* C-only WAMR interpreter: all guest execution, including lifecycle exports,
 * has a fuel budget. Automatic start/constructor paths are rejected first. */
#include "plugin_vm.h"
#include "wasm_export.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
struct plugin_vm {
    unsigned char *bytes;
    wasm_module_t module;
    wasm_module_inst_t instance;
    wasm_exec_env_t env;
    uint32_t buffer;
    plugin_host host;
    void *context;
    char error[160];
};
static int active;
/* Shared, bounded loader/interpreter heap. Linear memories additionally have
 * explicit per-instance limits. This is BSS, not 32 MiB of executable data. */
static union {
    uint64_t alignment;
    unsigned char bytes[32u * 1024u * 1024u];
} heap;
typedef struct {
    const unsigned char *p, *end;
    int bad;
} reader;
static uint32_t leb(reader *r)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 5; i++) {
        if (r->p == r->end)
            break;
        unsigned b = *r->p++;
        if (i == 4 && (b & 0xf0))
            break;
        v |= (uint32_t)(b & 127) << (7 * i);
        if (!(b & 128))
            return v;
    }
    r->bad = 1;
    return 0;
}
static int string(reader *r, char *s, size_t cap)
{
    uint32_t n = leb(r);
    if (r->bad || n >= cap || (size_t)(r->end - r->p) < n || memchr(r->p, 0, n)) {
        r->bad = 1;
        return -1;
    }
    memcpy(s, r->p, n);
    s[n] = 0;
    r->p += n;
    return 0;
}
static int limits(reader *r, uint32_t bound)
{
    uint32_t flags = leb(r), initial = leb(r), maximum = leb(r);
    return !r->bad && flags == 1 && initial <= maximum && maximum <= bound;
}
static int validate(const unsigned char *p, size_t size)
{
    if (size < 8 || size > PLUGIN_MODULE_MAX || memcmp(p, "\0asm\1\0\0\0", 8))
        return -1;
    reader r = {p + 8, p + size, 0};
    while (r.p < r.end && !r.bad) {
        unsigned section = *r.p++;
        uint32_t n = leb(&r);
        if (r.bad || n > (size_t)(r.end - r.p) || section == 8)
            return -1;
        reader s = {r.p, r.p + n, 0};
        r.p += n;
        if (section == 2) {
            unsigned count = leb(&s);
            if (count > 1)
                return -1;
            for (unsigned i = 0; i < count; i++) {
                char module[32], name[32];
                if (string(&s, module, sizeof(module)) || string(&s, name, sizeof(name)) ||
                    strcmp(module, "gw") || strcmp(name, "call") || s.p == s.end || *s.p++ != 0)
                    return -1;
                (void)leb(&s);
            }
        } else if (section == 4) {
            unsigned count = leb(&s);
            if (count > 1)
                return -1;
            if (count && (s.p == s.end || *s.p++ != 0x70 || !limits(&s, 128)))
                return -1;
        } else if (section == 5) {
            unsigned count = leb(&s);
            if (count != 1 || !limits(&s, 8))
                return -1;
        } else if (section == 7) {
            unsigned count = leb(&s);
            if (count > 64)
                return -1;
            for (unsigned i = 0; i < count; i++) {
                char name[128];
                if (string(&s, name, sizeof(name)) || s.p == s.end)
                    return -1;
                if (!strcmp(name, "__post_instantiate") || !strcmp(name, "__wasm_call_ctors") ||
                    !strcmp(name, "_initialize"))
                    return -1;
                s.p++;
                (void)leb(&s);
            }
        }
        if (s.bad)
            return -1;
    }
    return r.bad ? -1 : 0;
}
static void host_raw(wasm_exec_env_t env, uint64_t *args)
{
    plugin_vm *vm = wasm_runtime_get_custom_data(wasm_runtime_get_module_inst(env));
    int32_t result = vm && vm->host ? vm->host(vm->context, vm, (int32_t)args[0], (int32_t)args[1],
                                               (int32_t)args[2], (int32_t)args[3])
                                    : -1;
    args[0] = (uint32_t)result;
}
int plugin_vm_init(void)
{
    if (active)
        return 0;
    RuntimeInitArgs init = {0};
    init.mem_alloc_type = Alloc_With_Pool;
    init.mem_alloc_option.pool.heap_buf = heap.bytes;
    init.mem_alloc_option.pool.heap_size = sizeof(heap.bytes);
    if (!wasm_runtime_full_init(&init))
        return -1;
    static NativeSymbol symbols[] = {{"call", (void *)host_raw, "(iiii)i", NULL}};
    if (!wasm_runtime_register_natives_raw("gw", symbols, 1)) {
        wasm_runtime_destroy();
        return -1;
    }
    active = 1;
    return 0;
}
void plugin_vm_shutdown(void)
{
    if (active)
        wasm_runtime_destroy();
    active = 0;
}
void *plugin_vm_memory(plugin_vm *vm, uint32_t off, uint32_t size)
{
    if (!vm || !vm->instance || !wasm_runtime_validate_app_addr(vm->instance, off, size))
        return NULL;
    return wasm_runtime_addr_app_to_native(vm->instance, off);
}
const char *plugin_vm_error(plugin_vm *vm)
{
    return vm->error;
}
int plugin_vm_call(plugin_vm *vm, const char *name, uint32_t *args, unsigned argc, const void *input,
                   size_t length)
{
    if (length > PLUGIN_BUFFER_MAX)
        return -1;
    if (input && length) {
        void *dst = plugin_vm_memory(vm, vm->buffer, (uint32_t)length);
        if (!dst)
            return -1;
        memcpy(dst, input, length);
    }
    wasm_function_inst_t fn = wasm_runtime_lookup_function(vm->instance, name);
    if (!fn || wasm_func_get_param_count(fn, vm->instance) != argc ||
        wasm_func_get_result_count(fn, vm->instance) != 1) {
        snprintf(vm->error, sizeof(vm->error), "Invalid SDK export: %s", name);
        return -1;
    }
    wasm_valkind_t types[4];
    if (argc > 4)
        return -1;
    wasm_func_get_param_types(fn, vm->instance, types);
    for (unsigned i = 0; i < argc; i++)
        if (types[i] != WASM_I32)
            return -1;
    wasm_func_get_result_types(fn, vm->instance, types);
    if (types[0] != WASM_I32)
        return -1;
    wasm_runtime_clear_exception(vm->instance);
    wasm_runtime_set_instruction_count_limit(vm->env, 300000);
    if (!wasm_runtime_call_wasm(vm->env, fn, argc, args)) {
        const char *why = wasm_runtime_get_exception(vm->instance);
        snprintf(vm->error, sizeof(vm->error), "%s", why ? why : "Guest execution failed");
        return -1;
    }
    return 0;
}
plugin_vm *plugin_vm_load(const void *bytes, size_t size, plugin_host host, void *context, char *error,
                          size_t capacity)
{
    plugin_vm *vm = NULL;
    if (!bytes || validate(bytes, size)) {
        snprintf(error, capacity, "Unsupported module: SDK imports, memory limits or automatic entry");
        return NULL;
    }
    /* Only the VM owner loads modules. Native-only gateways leave the pool untouched. */
    if (plugin_vm_init()) {
        snprintf(error, capacity, "WebAssembly runtime initialization failed");
        return NULL;
    }
    vm = calloc(1, sizeof(*vm));
    if (!vm)
        return NULL;
    vm->bytes = malloc(size);
    if (!vm->bytes)
        goto failed;
    memcpy(vm->bytes, bytes, size);
    vm->host = host;
    vm->context = context;
    vm->module = wasm_runtime_load(vm->bytes, (uint32_t)size, vm->error, sizeof(vm->error));
    if (!vm->module)
        goto failed;
    vm->instance = wasm_runtime_instantiate(vm->module, 32768, 0, vm->error, sizeof(vm->error));
    if (!vm->instance)
        goto failed;
    wasm_runtime_set_custom_data(vm->instance, vm);
    vm->env = wasm_runtime_create_exec_env(vm->instance, 32768);
    if (!vm->env)
        goto failed;
    const char *exports[] = {"gw_buffer", "gw_start", "gw_event", "gw_call", "gw_stop"};
    const unsigned counts[] = {0, 0, 3, 1, 0};
    for (unsigned i = 0; i < 5; i++) {
        wasm_function_inst_t fn = wasm_runtime_lookup_function(vm->instance, exports[i]);
        if (!fn || wasm_func_get_param_count(fn, vm->instance) != counts[i] ||
            wasm_func_get_result_count(fn, vm->instance) != 1) {
            snprintf(vm->error, sizeof(vm->error), "Invalid SDK export: %s", exports[i]);
            goto failed;
        }
        wasm_valkind_t types[4];
        wasm_func_get_param_types(fn, vm->instance, types);
        for (unsigned j = 0; j < counts[i]; j++)
            if (types[j] != WASM_I32) {
                snprintf(vm->error, sizeof(vm->error), "Invalid SDK argument type");
                goto failed;
            }
        wasm_func_get_result_types(fn, vm->instance, types);
        if (types[0] != WASM_I32) {
            snprintf(vm->error, sizeof(vm->error), "Invalid SDK result type");
            goto failed;
        }
    }
    uint32_t result[1] = {0};
    if (plugin_vm_call(vm, "gw_buffer", result, 0, NULL, 0))
        goto failed;
    vm->buffer = result[0];
    if (!plugin_vm_memory(vm, vm->buffer, PLUGIN_BUFFER_MAX))
        goto failed;
    return vm;
failed:
    snprintf(error, capacity, "%s", vm->error[0] ? vm->error : "Module allocation failed");
    plugin_vm_free(vm);
    return NULL;
}
void plugin_vm_free(plugin_vm *vm)
{
    if (!vm)
        return;
    if (vm->env)
        wasm_runtime_destroy_exec_env(vm->env);
    if (vm->instance)
        wasm_runtime_deinstantiate(vm->instance);
    if (vm->module)
        wasm_runtime_unload(vm->module);
    free(vm->bytes);
    free(vm);
}
