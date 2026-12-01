/* Ownership and admission invariants using a private store and native runtime. */
#include "../src/history.c"
#include "plugin_runtime.h"
#include <assert.h>
#include <poll.h>
#include <stdatomic.h>
#include <ftw.h>

void httpd_broadcast(const char *event, const char *json) { (void)event; (void)json; }

static atomic_size_t fail_size;
void *__real_malloc(size_t);
void *__wrap_malloc(size_t size)
{
    size_t expected = size;
    if (size && atomic_compare_exchange_strong(&fail_size, &expected, 0)) return NULL;
    return __real_malloc(size);
}

static void startup(void)
{
    /* First poll table in a 16-instance runtime, with four channels per device. */
    setenv("GW_PLUGIN_INSTANCE_MAX", "16", 1);
    atomic_store(&fail_size, (2u + 16u * 5u) * sizeof(struct pollfd));
    assert(plugin_runtime_start() == -1);
    assert(!atomic_load(&fail_size));
    cJSON *result = NULL;
    assert(plugin_runtime_request("inspect", NULL, NULL, 0, &result) == 503 && !result);
    assert(!plugin_runtime_start());
    plugin_runtime_stop();
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *tree)
{
    (void)st; (void)type; (void)tree;
    return remove(path);
}

static void cache_admission(void)
{
    char root[] = "/tmp/gw-bindings-XXXXXX", why[160];
    assert(mkdtemp(root));
    hs_config config;
    hs_config_defaults(&config);
    config.root = root;
    config.quota_bytes = 64u << 20;
    assert(!hs_open(&config, &own.store, why, sizeof(why)));
    binding source = {0};
    char names[] = "p1\0Pressure\0";
    qbatch batch = {.text=names, .expected_ms=1000, .run=1};
    qrow row = {.key=0, .name=3, .unit=12, .schema=12, .type=PC_VALUE_F64};
    assert(!bind_point(&source, &batch, &row)); /* dataset has not been registered */
    assert(!source.n && !source.cap && !own.cached_points);
    assert(!hs_dataset_create(own.store, "device", source.dataset));
    bpoint *first = bind_point(&source, &batch, &row);
    assert(first && first->sid && first->epoch == 1);
    assert(bind_point(&source, &batch, &row) == first);
    assert(source.n == 1 && own.cached_points == 1);
    free(source.points);
    assert(!hs_close(own.store));
    assert(!nftw(root, remove_entry, 8, FTW_DEPTH | FTW_PHYS));
}

static void scratch_scope(void)
{
    max_align_t storage[32];
    cJSON_BeginScratch(storage, sizeof(storage), 256);
    cJSON *read = cJSON_CreateString("catalog");
    char *wire = cJSON_PrintUnformatted(read);
    assert(wire && cJSON_EndScratch() && !strcmp(wire, "\"catalog\""));
    free(wire);
    cJSON_BeginScratch(storage, sizeof(cJSON), 256);
    assert(!cJSON_CreateString("over budget"));
    assert(!cJSON_EndScratch());
    cJSON *ordinary = cJSON_CreateArray();
    assert(ordinary);
    cJSON_Delete(ordinary);
}
int main(void)
{
    startup();
    cache_admission();
    scratch_scope();
    puts("PASS runtime startup failure/retry, history binding admission and catalog arena lifetime");
    return 0;
}
