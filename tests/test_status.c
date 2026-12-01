#include <assert.h>
#include <ifaddrs.h>
#include <sys/stat.h>
#include "gw.h"
void telemetry_request(void) {}

static char status_path[256];
#define STATUS_PATH status_path
#include "../src/modem.c"

static int addr_calls, counter_reads;
static int counted_getifaddrs(struct ifaddrs **out)
{ addr_calls++; return getifaddrs(out); }
static FILE *counted_fopen(const char *path, const char *mode)
{ if (!strcmp(path, "/proc/net/dev")) counter_reads++; return fopen(path, mode); }
#define getifaddrs counted_getifaddrs
#define fopen counted_fopen
#include "../src/netman.c"
#undef getifaddrs
#undef fopen

static void write_status(const char *text)
{
    FILE *f = fopen(status_path, "w"); assert(f);
    assert(fwrite(text, 1, strlen(text), f) == strlen(text)); fclose(f);
}

static void unavailable(void)
{
    cJSON *o = modem_snapshot();
    assert(cJSON_IsFalse(cJSON_GetObjectItem(o, "available")));
    cJSON_Delete(o);
}

static pthread_barrier_t parse_barrier;
static void *parse_thread(void *arg)
{
    int second = arg != NULL;
    const char *bad = second ? "?" : "!";
    if (second) pthread_barrier_wait(&parse_barrier);
    assert(!gw_json_parse(bad, 1));
    if (!second) pthread_barrier_wait(&parse_barrier);
    pthread_barrier_wait(&parse_barrier);
    assert(cJSON_GetErrorPtr() == bad); /* 另一线程解析失败不能覆写自己的错误位置。 */
    return NULL;
}

int main(void)
{
    char dir[] = "/tmp/gw-status-test-XXXXXX";
    assert(mkdtemp(dir));
    snprintf(status_path, sizeof(status_path), "%s/status.json", dir);
    unavailable();
    assert(mkfifo(status_path, 0600) == 0);
    long long start = gw_now_ms(); unavailable();
    assert(gw_now_ms() - start < 100);
    unlink(status_path);
    assert(symlink("/dev/zero", status_path) == 0); unavailable(); unlink(status_path);
    write_status("{bad"); unavailable();
    write_status("{}");
    cJSON *o = modem_snapshot();
    assert(cJSON_IsNull(cJSON_GetObjectItem(o, "csq"))); cJSON_Delete(o);
    write_status("{}junk"); unavailable();
    write_status("[]"); unavailable();
    write_status("{\"iccid\":\"card-123\",\"imei\":\"modem-456\",\"signal_strength\":\"-81 dBm\"}");
    o = modem_snapshot();
    assert(cJSON_IsTrue(cJSON_GetObjectItem(o, "available")));
    assert(!strcmp(jstr(o, "iccid"), "card-123"));
    assert(!strcmp(jstr(o, "imei"), "modem-456"));
    assert(cJSON_GetObjectItem(o, "csq")->valuedouble == -81); cJSON_Delete(o);
    write_status("{\"signal_strength\":\"unknown\"}");
    o = modem_snapshot(); assert(cJSON_IsNull(cJSON_GetObjectItem(o, "csq"))); cJSON_Delete(o);
    unlink(status_path); rmdir(dir);
    puts("PASS modem rejects FIFO/symlink/malformed data; ICCID/IMEI and unknown signal remain distinct");

    char storage_dir[] = "/tmp/gw-storage-test-XXXXXX";
    assert(mkdtemp(storage_dir));
    assert(setenv("GW_UPLOAD_DIR", storage_dir, 1) == 0);
    o = netman_snapshot();
    assert(addr_calls == 1 && counter_reads == 1);
    cJSON *ifs = cJSON_GetObjectItem(o, "ifs");
    assert(cJSON_IsArray(ifs) && cJSON_GetArraySize(ifs) > 0);
    assert(cJSON_IsBool(cJSON_GetObjectItem(o, "linkOnline")));
    cJSON *storage = cJSON_GetObjectItem(o, "storage");
    struct statvfs expected_space;
    assert(statvfs(storage_dir, &expected_space) == 0);
    assert(cJSON_IsObject(storage));
    assert(cJSON_GetObjectItem(storage, "totalBytes")->valuedouble ==
           (double)expected_space.f_blocks * expected_space.f_frsize);
    assert(cJSON_GetObjectItem(storage, "availBytes")->valuedouble ==
           (double)expected_space.f_bavail * expected_space.f_frsize);
    cJSON_Delete(o);
    assert(unsetenv("GW_UPLOAD_DIR") == 0);
    assert(rmdir(storage_dir) == 0);
    puts("PASS network sampling enumerates addresses once and reports upload filesystem capacity");

    led_set_turn(1); led_set_approval(1); o = led_snapshot();
    assert(cJSON_IsFalse(cJSON_GetObjectItem(o, "hwManaged")));
    assert(cJSON_IsTrue(cJSON_GetObjectItem(o, "turn")));
    assert(cJSON_IsTrue(cJSON_GetObjectItem(o, "approval")));
    cJSON_Delete(o);
    assert(!gw_json_parse("{}\0junk", 7));
    assert(!gw_json_parse("{}junk", 6));
    assert(!gw_json_parse("\"\\u0000\"", 8));
    assert(!gw_json_parse("\"\xc0\xaf\"", 4));
    assert(!gw_json_parse("\"\xed\xa0\x80\"", 5));
    o = gw_json_parse("\"\\\\u0000\"", 9); assert(o); cJSON_Delete(o);
    o = gw_json_parse("{} \n", 4); assert(o); cJSON_Delete(o);
    puts("PASS virtual LED contract and strict JSON input boundaries");
    pthread_t first, second;
    assert(pthread_barrier_init(&parse_barrier, NULL, 2) == 0);
    assert(pthread_create(&first, NULL, parse_thread, NULL) == 0);
    assert(pthread_create(&second, NULL, parse_thread, &first) == 0);
    pthread_join(first, NULL); pthread_join(second, NULL);
    pthread_barrier_destroy(&parse_barrier);
    puts("PASS cJSON parser error state is isolated between concurrent threads");
    return 0;
}
