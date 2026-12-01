/* The MQTT northbound disk queue (src/plugin_spool.c): order, out-of-order confirmation, rewind,
 * restart, capacity, damaged tails and an emptied queue. Private temporary directory only. */
#include "plugin_spool.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/syscall.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static uint8_t buffer[PLUGIN_SPOOL_MESSAGE_MAX];

static int put(plugin_spool *s, const char *topic, const char *payload, uint64_t created)
{
    plugin_spool_message m = {created, 1, 0, topic, strlen(topic), (const uint8_t *)payload, strlen(payload)};
    return plugin_spool_append(s, &m, 1000);
}
static int take(plugin_spool *s, uint64_t *sequence, char *payload, size_t size, uint64_t *created)
{
    plugin_spool_message m;
    if (!plugin_spool_next(s, &m, sequence, buffer, sizeof(buffer))) return 0;
    snprintf(payload, size, "%.*s", (int)m.payload_size, (const char *)m.payload);
    if (created) *created = m.created_ms;
    return 1;
}
static unsigned segments(const char *dir)
{
    DIR *d = opendir(dir); unsigned n = 0;
    for (struct dirent *e; d && (e = readdir(d));) if (strstr(e->d_name, ".seg")) n++;
    if (d) closedir(d);
    return n;
}
static void last_segment(const char *dir, char *out, size_t size)
{
    DIR *d = opendir(dir); char best[256] = "";
    for (struct dirent *e; d && (e = readdir(d));) if (strstr(e->d_name, ".seg") && strcmp(e->d_name, best) > 0) snprintf(best, sizeof(best), "%s", e->d_name);
    if (d) closedir(d);
    snprintf(out, size, "%s/%s", dir, best);
}

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int hold_sync, entered;
static unsigned sync_calls;
int fdatasync(int fd)
{
    pthread_mutex_lock(&gate);
    sync_calls++;
    if (hold_sync) {
        entered = 1;
        pthread_cond_broadcast(&changed);
        while (hold_sync) pthread_cond_wait(&changed, &gate);
    }
    pthread_mutex_unlock(&gate);
    return (int)syscall(SYS_fdatasync, fd);
}

static void async_close(const char *dir)
{
    char text[64];
    uint64_t sequence;
    plugin_spool *s = plugin_spool_open(dir, 8u << 20);
    CHECK(s && put(s, "site/a", "first", 1) == 1);
    pthread_mutex_lock(&gate);
    hold_sync = 1;
    unsigned before = sync_calls;
    pthread_mutex_unlock(&gate);
    alarm(15);
    plugin_spool_sync(s, 5000, 0);
    pthread_mutex_lock(&gate);
    while (!entered) pthread_cond_wait(&changed, &gate);
    pthread_mutex_unlock(&gate);
    for (unsigned i = 1; i <= 32; i++) {
        CHECK(put(s, "site/a", "next", i + 1) == 1);
        plugin_spool_sync(s, (i + 1) * 5000u, 0);
    }
    CHECK(take(s, &sequence, text, sizeof(text), NULL));
    plugin_spool_done(s, sequence);
    plugin_spool_close_async(s);
    s = plugin_spool_open(dir, 8u << 20);
    CHECK(s && take(s, &sequence, text, sizeof(text), NULL) && !strcmp(text, "next"));
    plugin_spool_close_async(s);
    pthread_mutex_lock(&gate);
    hold_sync = 0;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&gate);
    plugin_spool_flush_all();
    alarm(0);
    CHECK(sync_calls == before + 3); /* initial data, coalesced data, final checkpoint */
    s = plugin_spool_open(dir, 8u << 20);
    plugin_spool_stats st;
    plugin_spool_stats_get(s, &st);
    CHECK(st.messages == 32);
    plugin_spool_close(s);
    CHECK(!plugin_spool_remove(dir));
    puts("PASS coalesced sync, asynchronous close and immediate same-directory reopen");
}

int main(void)
{
    char root[] = "/tmp/gw-spool-XXXXXX", dir[256], text[64], path[512];
    if (!mkdtemp(root)) return 2;
    snprintf(dir, sizeof(dir), "%s/spool/device", root);
    plugin_spool_stats st; uint64_t seq[8], created;
    async_close(dir);

    /* Order, contents and out-of-order confirmation; rewind hands the unconfirmed ones out again. */
    plugin_spool *s = plugin_spool_open(dir, 8u << 20);
    CHECK(s);
    for (int i = 0; i < 4; i++) { snprintf(text, sizeof(text), "{\"n\": %d}", i); CHECK(put(s, "site/a", text, 100 + (uint64_t)i) == 1); }
    plugin_spool_stats_get(s, &st); CHECK(st.messages == 4 && st.oldest_ms == 100 && st.dropped == 0);
    for (int i = 0; i < 3; i++) { CHECK(take(s, &seq[i], text, sizeof(text), &created)); snprintf(path, sizeof(path), "{\"n\": %d}", i); CHECK(!strcmp(text, path) && created == 100 + (uint64_t)i); }
    plugin_spool_done(s, seq[1]); plugin_spool_stats_get(s, &st); CHECK(st.messages == 4);   /* 0 still open */
    plugin_spool_done(s, seq[0]); plugin_spool_stats_get(s, &st); CHECK(st.messages == 2 && st.oldest_ms == 102);
    plugin_spool_rewind(s);
    CHECK(take(s, &seq[2], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 2}"));
    plugin_spool_unget(s);   /* could not be sent: the same one comes next */
    CHECK(take(s, &seq[2], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 2}"));
    CHECK(take(s, &seq[3], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 3}"));
    plugin_spool_unget(s); plugin_spool_rewind(s);
    /* Restart: the position is kept; what was handed out but not confirmed comes back. */
    plugin_spool_close(s); s = plugin_spool_open(dir, 8u << 20); CHECK(s);
    plugin_spool_stats_get(s, &st); CHECK(st.messages == 2 && st.oldest_ms == 102);
    CHECK(take(s, &seq[0], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 2}"));
    CHECK(take(s, &seq[1], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 3}"));
    CHECK(!take(s, &seq[2], text, sizeof(text), NULL));
    plugin_spool_done(s, seq[0]); plugin_spool_done(s, seq[1]);
    plugin_spool_stats_get(s, &st); CHECK(st.messages == 0 && st.bytes == 0 && segments(dir) == 0);   /* emptied: files go */
    CHECK(put(s, "site/a", "after", 200) == 1 && take(s, &seq[0], text, sizeof(text), NULL) && !strcmp(text, "after"));
    plugin_spool_done(s, seq[0]); plugin_spool_close(s);

    /* All 32 slots are usable; a full window is not an empty backlog. */
    s = plugin_spool_open(dir, 8u << 20); CHECK(s);
    uint64_t window[33];
    for (unsigned i=0;i<33;i++) CHECK(put(s,"window","payload",300+i)==1);
    for (unsigned i=0;i<32;i++) CHECK(take(s,&window[i],text,sizeof(text),NULL));
    CHECK(!take(s,&window[32],text,sizeof(text),NULL) && plugin_spool_waiting(s));
    plugin_spool_done(s,window[0]);
    CHECK(take(s,&window[32],text,sizeof(text),NULL) && !plugin_spool_waiting(s));
    for (unsigned i=1;i<33;i++) plugin_spool_done(s,window[i]);
    plugin_spool_stats_get(s,&st); CHECK(st.messages==0); plugin_spool_close(s);

    /* Capacity: 8 MiB of 4 KiB messages; the oldest whole segments go, the count says how many. */
    s = plugin_spool_open(dir, 8u << 20); CHECK(s);
    char *big = malloc(4097); memset(big, 'x', 4096); big[4096] = 0;
    unsigned appended = 0;
    for (; appended < 2600; appended++) CHECK(put(s, "site/big", big, 1000 + appended) == 1);
    plugin_spool_stats_get(s, &st);
    CHECK(st.dropped > 0 && st.messages + st.dropped == appended && st.bytes <= 8u << 20 && segments(dir) <= 9);
    CHECK(st.oldest_ms == 1000 + st.dropped);
    /* Outstanding messages in a dropped segment are forgotten; the next one is the oldest kept. */
    CHECK(take(s, &seq[0], text, sizeof(text), &created) && created == 1000 + st.dropped);
    for (unsigned i = 0; i < 300; i++) CHECK(put(s, "site/big", big, 5000 + i) == 1);
    plugin_spool_stats_get(s, &st);
    CHECK(take(s, &seq[1], text, sizeof(text), &created) && created == st.oldest_ms);
    free(big); plugin_spool_close(s); plugin_spool_remove(dir);

    /* A damaged tail (power cut mid-write) is cut off at open; earlier records stay. */
    s = plugin_spool_open(dir, 8u << 20);
    CHECK(put(s, "site/a", "kept", 1) == 1 && put(s, "site/a", "torn", 2) == 1); plugin_spool_close(s);
    last_segment(dir, path, sizeof(path)); struct stat sb; CHECK(!stat(path, &sb) && !truncate(path, sb.st_size - 3));
    s = plugin_spool_open(dir, 8u << 20); plugin_spool_stats_get(s, &st); CHECK(st.messages == 1);
    CHECK(take(s, &seq[0], text, sizeof(text), NULL) && !strcmp(text, "kept"));
    CHECK(put(s, "site/a", "next", 3) == 1 && take(s, &seq[1], text, sizeof(text), NULL) && !strcmp(text, "next"));
    plugin_spool_close(s);
    /* A flipped byte fails the checksum: that record and the rest of the segment are cut. */
    last_segment(dir, path, sizeof(path)); int fd = open(path, O_RDWR); CHECK(fd >= 0 && pwrite(fd, "?", 1, 22) == 1); close(fd);
    s = plugin_spool_open(dir, 8u << 20); plugin_spool_stats_get(s, &st); CHECK(st.messages == 0 && st.bytes == 0); plugin_spool_close(s);
    CHECK(!plugin_spool_remove(dir));

    char cleanup[600]; snprintf(cleanup, sizeof(cleanup), "rm -rf %s", root); if (system(cleanup)) {}
    if (failures) { fprintf(stderr, "%d spool checks failed\n", failures); return 1; }
    puts("PASS MQTT northbound disk queue: order, out-of-order confirmation, rewind, restart, capacity, damaged tails, emptied queue");
    return 0;
}
