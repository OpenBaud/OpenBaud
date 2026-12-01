/* Deterministic guest tests: real Wasm execution, simulated SDK I/O only. */
#include "plugin_files.h"
#include "plugin_vm.h"
#include "plugins.h"
#include <limits.h>

typedef struct {
    const cJSON *config, *arguments, *open_results;
    cJSON *trace;
    unsigned budget, next_channel, open_index;
    int trace_timers;
} simulator;
static const char *str(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static int32_t simulated_host(void *context, plugin_vm *vm, int32_t op, int32_t a, int32_t b, int32_t c)
{
    simulator *sim = context;
    if (!sim->budget)
        return -10;
    sim->budget--;
    if (op == 1 || op == 2 || op == 3) {
        const char *key = plugin_vm_memory(vm, (uint32_t)a, 128);
        if (!key || !memchr(key, 0, 128))
            return -1;
        if (op == 3) {
            if (sim->next_channel == 4 || !cJSON_GetObjectItemCaseSensitive(
                                              cJSON_GetObjectItemCaseSensitive(sim->config, "channels"), key))
                return -2;
            const cJSON *result = cJSON_GetArrayItem(sim->open_results, (int)sim->open_index++);
            if (cJSON_IsNumber(result) && result->valueint < 0) return result->valueint;
            return (int)++sim->next_channel;
        }
        if (c < 1 || c > 4096)
            return -1;
        char *dest = plugin_vm_memory(vm, (uint32_t)b, (uint32_t)c);
        if (!dest)
            return -1;
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(op == 1 ? sim->config : sim->arguments, key);
        char *encoded = NULL;
        const char *data =
            cJSON_IsString(value) ? value->valuestring : (encoded = cJSON_PrintUnformatted(value));
        if (!data) {
            dest[0] = 0;
            free(encoded);
            return -2;
        }
        size_t length = strlen(data);
        if (length >= (size_t)c) {
            free(encoded);
            return -3;
        }
        memcpy(dest, data, length + 1);
        free(encoded);
        return (int)length;
    }
    if (op == 5)
        return 0;
    if (op == 6) {
        if (a < 0 || a > 86400000) return -1;
        if (sim->trace_timers) {
            if (cJSON_GetArraySize(sim->trace) >= 128) return -10;
            cJSON *entry = cJSON_CreateObject();
            cJSON_AddStringToObject(entry, "op", "after");
            cJSON_AddNumberToObject(entry, "milliseconds", a);
            cJSON_AddItemToArray(sim->trace, entry);
        }
        return 0;
    }
    if (op == 8)
        return 0;
    if (cJSON_GetArraySize(sim->trace) >= 128)
        return -10;
    cJSON *entry = cJSON_CreateObject();
    if (op == 4) {
        const unsigned char *bytes =
            c >= 0 && c <= 8192 ? plugin_vm_memory(vm, (uint32_t)b, (uint32_t)c) : NULL;
        if (!bytes || a < 1 || a > 4) {
            cJSON_Delete(entry);
            return -1;
        }
        char *hex = malloc((size_t)c * 2 + 1);
        if (!hex) {
            cJSON_Delete(entry);
            return -1;
        }
        for (int i = 0; i < c; i++)
            snprintf(hex + i * 2, 3, "%02x", bytes[i]);
        hex[c * 2] = 0;
        cJSON_AddStringToObject(entry, "op", "send");
        cJSON_AddNumberToObject(entry, "channel", a);
        cJSON_AddStringToObject(entry, "hex", hex);
        free(hex);
    } else if (op == 7 || op == 9) {
        const char *bytes = b >= 0 && b <= 8192 ? plugin_vm_memory(vm, (uint32_t)a, (uint32_t)b) : NULL;
        cJSON *value = bytes ? gw_json_parse(bytes, (size_t)b) : NULL;
        if (!value) {
            cJSON_Delete(entry);
            return -1;
        }
        cJSON_AddStringToObject(entry, "op", op == 7 ? "publish" : "reply");
        cJSON_AddItemToObject(entry, "value", value);
    } else {
        cJSON_Delete(entry);
        return -1;
    }
    cJSON_AddItemToArray(sim->trace, entry);
    return op == 4 ? c : 0;
}
static int run_step(plugin_vm *vm, simulator *sim, const cJSON *step)
{
    sim->budget = 64;
    if (!strcmp(str(step, "event"), "call")) {
        sim->arguments = cJSON_GetObjectItemCaseSensitive(step, "arguments");
        char *data = cJSON_PrintUnformatted(step);
        size_t length = data ? strlen(data) : 0;
        uint32_t args[] = {(uint32_t)length};
        int status = data ? plugin_vm_call(vm, "gw_call", args, 1, data, length) : -1;
        free(data);
        sim->arguments = NULL;
        return status || (int32_t)args[0] < 0 ? -1 : 0;
    }
    const char *hex = str(step, "hex");
    size_t length = strlen(hex);
    if (length % 2 || length > 16384)
        return -1;
    unsigned char bytes[8192];
    for (size_t i = 0; i < length; i += 2) {
        unsigned value = 0;
        for (unsigned j = 0; j < 2; j++) {
            char ch = hex[i + j];
            unsigned n = ch >= '0' && ch <= '9'   ? (unsigned)(ch - '0')
                         : ch >= 'a' && ch <= 'f' ? (unsigned)(ch - 'a' + 10)
                                                  : 99;
            if (n > 15)
                return -1;
            value = value * 16 + n;
        }
        bytes[i / 2] = (unsigned char)value;
    }
    const char *event = str(step, "event");
    unsigned type = !strcmp(event, "connected") ? 1
                    : !strcmp(event, "data")    ? 2
                    : !strcmp(event, "closed")  ? 3
                    : !strcmp(event, "timer")   ? 4
                    : !strcmp(event, "sent")    ? 5
                                                : 0;
    const cJSON *channel = cJSON_GetObjectItemCaseSensitive(step, "channel");
    if (!type || !cJSON_IsNumber(channel) || channel->valueint < 0 || channel->valueint > 4)
        return -1;
    uint32_t args[] = {type, (uint32_t)channel->valueint, (uint32_t)(length / 2)};
    return plugin_vm_call(vm, "gw_event", args, 3, bytes, length / 2) || (int32_t)args[0] < 0 ? -1 : 0;
}
int plugins_test(const char *directory)
{
    char path[PATH_MAX], error[192];
    if (snprintf(path, sizeof(path), "%s/test-report.json", directory) >= (int)sizeof(path))
        return 1;
    /* Failed or interrupted runs must not leave an earlier passing report. */
    if (unlink(path) && errno != ENOENT)
        return 1;
    if (snprintf(path, sizeof(path), "%s/tests.json", directory) >= (int)sizeof(path))
        return 1;
    size_t tests_size;
    unsigned char *test_bytes = pf_read(path, 65536, &tests_size);
    char tests_hash[65];
    if (!test_bytes)
        return 1;
    pf_hash(test_bytes, tests_size, tests_hash);
    cJSON *tests = gw_json_parse((char *)test_bytes, tests_size);
    free(test_bytes);
    const cJSON *cases = cJSON_GetObjectItemCaseSensitive(tests, "cases");
    if (!cJSON_IsArray(cases) || cJSON_GetArraySize(cases) < 1 || cJSON_GetArraySize(cases) > 32) {
        cJSON_Delete(tests);
        fprintf(stderr, "tests.json requires 1..32 cases\n");
        return 1;
    }
    snprintf(path, sizeof(path), "%s/module.wasm", directory);
    size_t size;
    unsigned char *module = pf_read(path, PLUGIN_MODULE_MAX, &size);
    if (!module || plugin_vm_init()) {
        free(module);
        cJSON_Delete(tests);
        return 1;
    }
    int failed = 0;
    cJSON *results = cJSON_CreateArray();
    const cJSON *test;
    cJSON_ArrayForEach(test, cases)
    {
        simulator sim = {.config = cJSON_GetObjectItemCaseSensitive(test, "config"),
                         .open_results = cJSON_GetObjectItemCaseSensitive(test, "openResults"),
                         .trace_timers = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(test, "traceTimers")),
                         .trace = cJSON_CreateArray(),
                         .budget = 64};
        plugin_vm *vm = plugin_vm_load(module, size, simulated_host, &sim, error, sizeof(error));
        uint32_t args[1] = {0};
        int bad = !vm;
        if (vm)
            bad = plugin_vm_call(vm, "gw_start", args, 0, NULL, 0) || (int32_t)args[0] < 0;
        const cJSON *steps = cJSON_GetObjectItemCaseSensitive(test, "steps"), *step;
        if (!cJSON_IsArray(steps) || cJSON_GetArraySize(steps) > 64)
            bad = 1;
        cJSON_ArrayForEach(step, steps) if (!bad && run_step(vm, &sim, step)) bad = 1;
        if (vm) {
            sim.budget = 64;
            args[0] = 0;
            if (plugin_vm_call(vm, "gw_stop", args, 0, NULL, 0) || (int32_t)args[0] < 0)
                bad = 1;
        }
        if (!cJSON_Compare(sim.trace, cJSON_GetObjectItemCaseSensitive(test, "expected"), 1))
            bad = 1;
        cJSON *result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "name", str(test, "name"));
        cJSON_AddBoolToObject(result, "passed", !bad);
        if (bad)
            cJSON_AddItemToObject(result, "actual", cJSON_Duplicate(sim.trace, 1));
        if (bad && vm && *plugin_vm_error(vm))
            cJSON_AddStringToObject(result, "error", plugin_vm_error(vm));
        cJSON_AddItemToArray(results, result);
        failed |= bad;
        cJSON_Delete(sim.trace);
        plugin_vm_free(vm);
    }
    char hash[65];
    pf_hash(module, size, hash);
    free(module);
    cJSON_Delete(tests);
    plugin_vm_shutdown();
    cJSON *report = cJSON_CreateObject();
    cJSON_AddBoolToObject(report, "simulationPassed", !failed);
    cJSON_AddBoolToObject(report, "deviceVerified", 0);
    cJSON_AddStringToObject(report, "moduleHash", hash);
    cJSON_AddStringToObject(report, "testsHash", tests_hash);
    cJSON_AddItemToObject(report, "cases", results);
    snprintf(path, sizeof(path), "%s/test-report.json", directory);
    if (pf_save(path, report))
        failed = 1;
    char *encoded = cJSON_PrintUnformatted(report);
    if (encoded)
        puts(encoded);
    free(encoded);
    cJSON_Delete(report);
    return failed ? 1 : 0;
}
