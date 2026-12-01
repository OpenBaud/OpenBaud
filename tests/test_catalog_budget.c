/* Exercise catalog admission without filling the machine or opening slow network peers. */
#include "../src/httpd.c"
#include <assert.h>
#include <ftw.h>

static size_t arena_limit;
void __real_cJSON_BeginScratch(void *, size_t, size_t);
void __wrap_cJSON_BeginScratch(void *memory, size_t size, size_t wire_limit)
{
    __real_cJSON_BeginScratch(memory, arena_limit && arena_limit < size ? arena_limit : size, wire_limit);
}
static http_io *staged_reply(uint64_t cookie)
{
    assert(catalog_reserve());
    assert(!catalog_reserve());
    http_io *io = calloc(1, sizeof(*io));
    assert(io);
    io->op = IO_PLUGIN;
    io->catalog = 1;
    io->job.cookie = cookie;
    io->wire = strdup("{\"instances\":[]}");
    assert(io->wire);
    io->wire_charge = strlen(io->wire) + 1;
    catalog_release(PLUGIN_RESPONSE_MAX - io->wire_charge);
    return io;
}
static void disconnects(void)
{
    int peers[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, peers));
    client *c = &CL[0];
    c->fd = peers[0]; c->cookie = 42; c->io_pending = 1; c->state = CST_DISK;
    http_io *io = staged_reply(c->cookie);
    size_t charge = io->wire_charge;
    io_complete(&io->job);
    io_destroy(&io->job);
    assert(c->catalog_body && catalog_bytes == charge);
    cl_free(c);
    close(peers[1]);
    assert(!catalog_bytes && !output_bytes);

    io = staged_reply(43); /* disconnected before the storage completion arrived */
    io_complete(&io->job);
    io_destroy(&io->job);
    assert(!catalog_bytes);
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *tree)
{
    (void)st; (void)type; (void)tree;
    return remove(path);
}
int main(void)
{
    disconnects();
    char home[] = "/tmp/gw-catalog-XXXXXX", dir[256];
    assert(mkdtemp(home));
    snprintf(dir, sizeof(dir), "%s/plugins", home);
    setenv("GW_PLUGIN_HOME", dir, 1);
    setenv("GW_PLUGIN_USER_HOME", home, 1);
    plugins_init();
    cJSON *req = cJSON_Parse("{\"action\":\"list\"}");
    char *wire = NULL;
    arena_limit = 1024;
    assert(plugins_catalog_json(req, 0, &wire) == 503 && !wire);
    arena_limit = 0;
    assert(!plugins_catalog_json(req, 0, &wire) && wire);
    cJSON *response = cJSON_Parse(wire);
    assert(cJSON_IsArray(cJSON_GetObjectItem(response, "instances")));
    cJSON_Delete(response); free(wire); cJSON_Delete(req);
    assert(!nftw(home, remove_entry, 8, FTW_DEPTH | FTW_PHYS));
    puts("PASS catalog admission, both disconnect paths, bounded rendering failure and recovery");
    return 0;
}
