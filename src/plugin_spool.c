/* Disk queue for messages a device could not send (plugin_spool.h). Segment files are named by the
 * sequence number of their first record; a record is [u32 size][u32 crc32] then size bytes:
 * [u64 created_ms][u8 qos][u8 retain][u16 topic size][topic][payload], little-endian. The file "head"
 * holds the oldest unconfirmed sequence and the dropped count. Damaged tails are cut off at open.
 * Records in [head, cursor) are exactly the outstanding ones, in order. */
#include "plugin_spool.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <pthread.h>
#include <unistd.h>
#include <zlib.h>

#define SEGMENT_MAX (1u << 20)
#define WINDOW PLUGIN_SPOOL_WINDOW
#define HEADER 8u
#define FIXED 12u
#define FLOOR_PCT 10u

typedef struct { uint64_t first, records, bytes; } segment;
/* One slot per open or draining directory. A slot can be queued once while a
 * previous batch runs. Pending segments are represented by their sequence range,
 * so a stalled disk consumes no additional job allocations or queued FDs. */
#define SYNC_DIRECTORIES_MAX 8192u
typedef struct {
    int data, checkpoint;
    uint64_t first, last, head, dropped, attempted;
} sync_batch;
typedef struct sync_state {
    struct sync_state *next, *queued_next;
    sync_batch pending;
    int owner, queued, busy, error, have_head;
    uint64_t head, dropped, attempted;
    char dir[];
} sync_state;
static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    sync_state *states, *head, *tail;
    unsigned count;
    int started, busy;
} syncer = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};
typedef struct { uint64_t sequence, first, start, next; int done; } handed;   /* offsets of the record in segment `first` */
struct plugin_spool {
    char dir[PATH_MAX - 64];
    uint64_t capacity, next_sequence, dropped, oldest_ms, attempted;
    uint64_t head, head_offset;                      /* oldest unconfirmed, always in segments[0] */
    uint64_t cursor, cursor_first, cursor_offset;    /* next to hand out */
    uint64_t data_synced, head_synced, space_checked, sync_retry;
    segment *segments; size_t count, allocated;
    uint64_t last_offset;
    /* A single-owner FIFO transfer has a separate checkpoint. A delayed
     * asynchronous head write must never undo a committed transfer. */
    char transfer[160];
    unsigned transfer_qos;
    handed out[WINDOW]; unsigned outstanding;
    int tail, reader; uint64_t reader_first;
    sync_state *sync;
    int dirty_data, dirty_head, full, error, oldest_known, space_ok;
};

static int write_all(int fd, const void *p, size_t n);

static int sync_segment(const char *dir, uint64_t first)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%016llx.seg", dir, (unsigned long long)first);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -1; /* already acknowledged or evicted */
    int result = fdatasync(fd);
    if (close(fd)) result = -1;
    return result;
}

static int sync_segments(const char *dir, const sync_batch *batch)
{
    if (batch->first == batch->last) return sync_segment(dir, batch->first);
    DIR *d = opendir(dir);
    if (!d) return -1;
    int result = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) { if (errno) result = -1; break; }
        char *end;
        uint64_t first = strtoull(e->d_name, &end, 16);
        if (end - e->d_name == 16 && !strcmp(end, ".seg") &&
            first >= batch->first && first <= batch->last && sync_segment(dir, first)) result = -1;
    }
    closedir(d);
    return result;
}

static int sync_checkpoint(const char *dir, const sync_batch *batch)
{
    char path[PATH_MAX], temporary[PATH_MAX], line[64];
    snprintf(path, sizeof(path), "%s/head", dir);
    snprintf(temporary, sizeof(temporary), "%s/head.tmp", dir);
    int n = snprintf(line, sizeof(line), "%016llx %llu %016llx\n",
                     (unsigned long long)batch->head, (unsigned long long)batch->dropped,
                     (unsigned long long)batch->attempted);
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int failed = write_all(fd, line, (size_t)n) || fdatasync(fd);
    if (close(fd)) failed = 1;
    return failed ? -1 : rename(temporary, path);
}

/* The registry owns the state through the last in-flight write. */
static void sync_reap(sync_state *state)
{
    if (state->owner || state->queued || state->busy) return;
    sync_state **link = &syncer.states;
    while (*link != state) link = &(*link)->next;
    *link = state->next;
    syncer.count--;
    free(state);
}

static void *sync_worker(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&syncer.lock);
    for (;;) {
        while (!syncer.head && syncer.count) pthread_cond_wait(&syncer.changed, &syncer.lock);
        if (!syncer.head) break;
        sync_state *state = syncer.head;
        syncer.head = state->queued_next;
        if (!syncer.head) syncer.tail = NULL;
        state->queued_next = NULL;
        state->queued = 0;
        state->busy = syncer.busy = 1;
        sync_batch batch = state->pending;
        state->pending = (sync_batch){0};
        pthread_mutex_unlock(&syncer.lock);

        int failed = batch.data && sync_segments(state->dir, &batch);
        if (!failed && batch.checkpoint) failed = sync_checkpoint(state->dir, &batch);
        if (failed) fprintf(stderr, "MQTT spool sync failed for %s\n", state->dir);

        pthread_mutex_lock(&syncer.lock);
        if (failed) {
            state->error = 1;
            /* Retry these segments before publishing a later checkpoint. Keep
             * a more recent checkpoint if the owner queued one during I/O. */
            sync_batch *pending = &state->pending;
            if (batch.data) {
                if (!pending->data) pending->last = batch.last;
                pending->first = batch.first;
                pending->data = 1;
            }
            if (batch.checkpoint && !pending->checkpoint) {
                pending->checkpoint = 1;
                pending->head = batch.head;
                pending->dropped = batch.dropped;
                pending->attempted = batch.attempted;
            }
        }
        state->busy = syncer.busy = 0;
        sync_reap(state);
        pthread_cond_broadcast(&syncer.changed);
    }
    syncer.started = 0;
    pthread_mutex_unlock(&syncer.lock);
    return NULL;
}

static sync_state *sync_acquire(const char *dir)
{
    pthread_mutex_lock(&syncer.lock);
    sync_state *state = syncer.states;
    while (state && strcmp(state->dir, dir)) state = state->next;
    if (state && state->owner) { state = NULL; goto done; }
    if (!state) {
        if (syncer.count >= SYNC_DIRECTORIES_MAX) goto done;
        state = calloc(1, sizeof(*state) + strlen(dir) + 1);
        if (!state) goto done;
        if (!syncer.started) {
            pthread_t thread;
            if (pthread_create(&thread, NULL, sync_worker, NULL)) { free(state); state = NULL; goto done; }
            pthread_detach(thread);
            syncer.started = 1;
        }
        strcpy(state->dir, dir);
        state->next = syncer.states;
        syncer.states = state;
        syncer.count++;
    }
    state->owner = 1;
done:
    pthread_mutex_unlock(&syncer.lock);
    return state;
}

static void sync_release(sync_state *state)
{
    pthread_mutex_lock(&syncer.lock);
    state->owner = 0;
    sync_reap(state);
    pthread_cond_broadcast(&syncer.changed);
    pthread_mutex_unlock(&syncer.lock);
}

static void sync_submit(plugin_spool *s, int data, int checkpoint)
{
    sync_state *state = s->sync;
    pthread_mutex_lock(&syncer.lock);
    sync_batch *batch = &state->pending;
    if (data) {
        uint64_t first = s->segments[s->count-1].first;
        if (!batch->data) batch->first = first;
        batch->last = first;
        batch->data = 1;
    }
    if (checkpoint) {
        state->have_head = batch->checkpoint = 1;
        state->head = batch->head = s->head;
        state->dropped = batch->dropped = s->dropped;
        state->attempted = batch->attempted = s->attempted;
    }
    if ((batch->data || batch->checkpoint) && !state->queued) {
        if (syncer.tail) syncer.tail->queued_next = state; else syncer.head = state;
        syncer.tail = state;
        state->queued = 1;
        pthread_cond_broadcast(&syncer.changed);
    }
    pthread_mutex_unlock(&syncer.lock);
}

static void sync_wait(sync_state *state)
{
    pthread_mutex_lock(&syncer.lock);
    while (state->queued || state->busy) pthread_cond_wait(&syncer.changed, &syncer.lock);
    pthread_mutex_unlock(&syncer.lock);
}

void plugin_spool_flush_all(void)
{
    pthread_mutex_lock(&syncer.lock);
    while (syncer.head || syncer.busy) pthread_cond_wait(&syncer.changed, &syncer.lock);
    pthread_mutex_unlock(&syncer.lock);
}

static int sync_failed(plugin_spool *s)
{
    pthread_mutex_lock(&syncer.lock);
    int failed = s->sync->error;
    s->sync->error = 0;
    pthread_mutex_unlock(&syncer.lock);
    return failed;
}
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32; }
static void put32(uint8_t *p, uint32_t v) { for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i); }
static void put64(uint8_t *p, uint64_t v) { for (unsigned i = 0; i < 8; i++) p[i] = (uint8_t)(v >> 8 * i); }
static void path_of(const plugin_spool *s, uint64_t first, char *out, size_t size)
{ snprintf(out, size, "%s/%016llx.seg", s->dir, (unsigned long long)first); }
static int read_at(int fd, void *p, size_t n, uint64_t offset)
{
    for (size_t done = 0; done < n;) {
        ssize_t r = pread(fd, (uint8_t *)p + done, n - done, (off_t)(offset + done));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        done += (size_t)r;
    }
    return 0;
}
static int write_all(int fd, const void *p, size_t n)
{
    for (size_t done = 0; done < n;) {
        ssize_t w = write(fd, (const uint8_t *)p + done, n - done);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        done += (size_t)w;
    }
    return 0;
}
int plugin_spool_make_dirs(const char *dir)
{
    char path[PATH_MAX]; snprintf(path, sizeof(path), "%s", dir);
    for (char *p = path + 1; *p; p++)
        if (*p == '/') { *p = 0; if (mkdir(path, 0700) && errno != EEXIST) return -1; *p = '/'; }
    return mkdir(path, 0700) && errno != EEXIST ? -1 : 0;
}
/* Negative means an I/O failure. Only a confirmed, malformed tail may
 * be truncated. Short reads of bytes present at fstat are also failures. */
static ssize_t record_at(int fd, uint64_t offset, uint64_t end, uint8_t *body, size_t size)
{
    uint8_t h[HEADER];
    if (offset + HEADER > end) return 0;
    if (read_at(fd, h, HEADER, offset)) return -1;
    uint32_t n = le32(h), sum = le32(h + 4);
    if (n < FIXED || n > PLUGIN_SPOOL_MESSAGE_MAX || offset + HEADER + n > end) return 0;
    if (n > size || read_at(fd, body, n, offset + HEADER)) return -1;
    if ((uint32_t)crc32(0L, body, (uInt)n) != sum || FIXED + ((size_t)body[10] | (size_t)body[11] << 8) > n) return 0;
    return HEADER + n;
}
static int scan(plugin_spool *s, segment *g)   /* count the records, cut a damaged tail */
{
    char path[PATH_MAX]; path_of(s, g->first, path, sizeof(path));
    int fd = open(path, O_RDWR | O_CLOEXEC); struct stat st;
    if (fd < 0 || fstat(fd, &st)) { if (fd >= 0) close(fd); return -1; }
    uint8_t *body = malloc(PLUGIN_SPOOL_MESSAGE_MAX); uint64_t offset = 0; ssize_t n = 0;
    if (!body) { close(fd); return -1; }
    g->records = 0;
    while ((n = record_at(fd, offset, (uint64_t)st.st_size, body, PLUGIN_SPOOL_MESSAGE_MAX)) > 0) {
        s->last_offset = offset;
        offset += (uint64_t)n; g->records++;
    }
    free(body);
    int failed = n < 0 || (offset < (uint64_t)st.st_size && ftruncate(fd, (off_t)offset));
    close(fd); g->bytes = offset; return failed ? -1 : 0;
}
static uint64_t offset_after(plugin_spool *s, const segment *g, uint64_t records)   /* bytes taken by the first n records */
{
    char path[PATH_MAX]; path_of(s, g->first, path, sizeof(path));
    int fd = open(path, O_RDONLY | O_CLOEXEC); uint64_t offset = 0; uint8_t h[HEADER];
    if (fd < 0) return UINT64_MAX;
    for (uint64_t i = 0; i < records; i++) {
        if (read_at(fd, h, HEADER, offset)) { close(fd); return UINT64_MAX; }
        offset += HEADER + le32(h);
    }
    close(fd);
    return offset;
}
static void remove_first(plugin_spool *s)
{
    char path[PATH_MAX]; uint64_t first = s->segments[0].first; path_of(s, first, path, sizeof(path));
    if (s->reader >= 0 && s->reader_first == first) { close(s->reader); s->reader = -1; }
    if (s->tail >= 0 && s->count == 1) { close(s->tail); s->tail = -1; }
    unlink(path);
    memmove(s->segments, s->segments + 1, (s->count - 1) * sizeof(*s->segments)); s->count--;
}
static int compare(const void *a, const void *b)
{ uint64_t x = ((const segment *)a)->first, y = ((const segment *)b)->first; return x < y ? -1 : x > y; }
plugin_spool *plugin_spool_open(const char *directory, uint64_t capacity)
{
    plugin_spool *s = calloc(1, sizeof(*s));
    if (!s || strlen(directory) >= sizeof(s->dir)) { free(s); return NULL; }
    strcpy(s->dir, directory); s->capacity = capacity; s->tail = s->reader = -1; s->space_ok = 1;
    if (!(s->sync = sync_acquire(directory))) { free(s); return NULL; }
    DIR *d = plugin_spool_make_dirs(s->dir) ? NULL : opendir(s->dir);
    if (!d) { sync_release(s->sync); free(s); return NULL; }
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno) { closedir(d); goto unavailable; }
            break;
        }
        char *end; unsigned long long first = strtoull(e->d_name, &end, 16);
        if (strlen(e->d_name) != 20 || end != e->d_name + 16 || strcmp(end, ".seg")) continue;
        if (s->count == s->allocated) {
            size_t more = s->allocated ? s->allocated * 2 : 16; segment *grown = realloc(s->segments, more * sizeof(*grown));
            if (!grown) { closedir(d); plugin_spool_close_async(s); return NULL; }
            s->segments = grown; s->allocated = more;
        }
        s->segments[s->count++] = (segment){first, 0, 0};
    }
    closedir(d);
    if (s->count) qsort(s->segments, s->count, sizeof(*s->segments), compare);
    for (size_t i = 0; i < s->count; i++) if (scan(s, &s->segments[i])) goto unavailable;
    char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/head", s->dir);
    FILE *f = fopen(path, "re"); unsigned long long head = 0, dropped = 0; int known = 0;
    unsigned long long attempted = 0;
    if (f) {
        known = fscanf(f, "%llx %llu %llx", &head, &dropped, &attempted) >= 2;
        int error = ferror(f);
        fclose(f);
        if (error || !known) goto unavailable;
    } else if (errno != ENOENT) goto unavailable;
    /* An immediate replacement can open while the preceding close is flushing. */
    pthread_mutex_lock(&syncer.lock);
    if (s->sync->have_head) { head = s->sync->head; dropped = s->sync->dropped; attempted = s->sync->attempted; known = 1; }
    pthread_mutex_unlock(&syncer.lock);
    s->dropped = known ? dropped : 0;
    s->attempted = known ? attempted : 0;
    if (!known) head = s->count ? s->segments[0].first : 0;
    unsigned long long floor = 0;
    snprintf(path, sizeof(path), "%s/transfer", s->dir);
    f = fopen(path, "re");
    if (f) {
        int fields = fscanf(f, "%llx %u %159s", &floor, &s->transfer_qos, s->transfer);
        int error = ferror(f);
        fclose(f);
        if (error || fields != 3 || s->transfer_qos > 1) goto unavailable;
        if (!strcmp(s->transfer, "-")) s->transfer[0] = 0;
        if (head > floor && *s->transfer) goto unavailable;
        if (head < floor) head = floor;
    } else if (errno != ENOENT) goto unavailable;
    /* Confirmed or empty segments go; the queue starts at the head. */
    while (s->count && (s->segments[0].first + s->segments[0].records <= head || !s->segments[0].records)) remove_first(s);
    s->next_sequence = s->count ? s->segments[s->count - 1].first + s->segments[s->count - 1].records : head;
    if (s->count && head < s->segments[0].first) head = s->segments[0].first;
    s->head = s->cursor = head; s->cursor_first = s->count ? s->segments[0].first : 0;
    s->head_offset = s->cursor_offset = s->count ? offset_after(s, &s->segments[0], head - s->segments[0].first) : 0;
    if (s->head_offset == UINT64_MAX || (*s->transfer && (!s->count || head != floor))) goto unavailable;
    return s;
unavailable:
    plugin_spool_close_async(s);
    return NULL;
}
int plugin_spool_at(const plugin_spool *s, const char *dir) { return s && !strcmp(s->dir, dir); }
int plugin_spool_attempt(plugin_spool *s, uint64_t sequence)
{
    if (sequence < s->attempted) return 1;
    s->attempted = sequence + 1;
    s->dirty_head = 1;
    return 0;
}
static void schedule_sync(plugin_spool *s, uint64_t now, int force);
void plugin_spool_close_async(plugin_spool *s)
{
    if (!s) return;
    schedule_sync(s, 0, 1);
    if (s->tail >= 0) close(s->tail);
    if (s->reader >= 0) close(s->reader);
    sync_release(s->sync);
    free(s->segments);
    free(s);
}
void plugin_spool_close(plugin_spool *s)
{
    if (s) plugin_spool_sync(s, 0, 1);
    plugin_spool_close_async(s);
}
static uint64_t disk_bytes(const plugin_spool *s)
{ uint64_t n = 0; for (size_t i = 0; i < s->count; i++) n += s->segments[i].bytes; return n; }
static void drop_oldest(plugin_spool *s)   /* over capacity: the oldest segment goes, sent or not */
{
    segment g = s->segments[0]; unsigned kept = 0;
    s->dropped += g.first + g.records - (s->head > g.first ? s->head : g.first);
    for (unsigned i = 0; i < s->outstanding; i++) if (s->out[i].first != g.first) s->out[kept++] = s->out[i];
    s->outstanding = kept; remove_first(s);
    s->head = s->count ? s->segments[0].first : s->next_sequence; s->head_offset = 0;
    if (s->cursor_first == g.first || s->cursor < s->head) {   /* the cursor was in it: start at the new head */
        s->cursor = s->head; s->cursor_first = s->count ? s->segments[0].first : 0; s->cursor_offset = 0;
    }
    s->dirty_head = 1; s->oldest_known = 0;
}
static int space_left(plugin_spool *s, uint64_t now)   /* the root partition keeps 10 % free */
{
    if (!s->space_checked || now - s->space_checked >= 5000 || now < s->space_checked) {
        struct statvfs v; s->space_checked = now ? now : 1;
        s->space_ok = statvfs(s->dir, &v) || (unsigned long long)v.f_bavail * 100 >= (unsigned long long)v.f_blocks * FLOOR_PCT;
    }
    return s->space_ok;
}
int plugin_spool_append(plugin_spool *s, const plugin_spool_message *m, uint64_t now)
{
    return plugin_spool_append_shared(s, m, now, &s, 1);
}
enum append_policy { NORMAL, DRAINING, RECLASSIFY };
static int append_record(plugin_spool *s, const plugin_spool_message *m, uint64_t now,
                         plugin_spool *const *queues, size_t count, const plugin_spool *source,
                         enum append_policy policy)
{
    size_t body = FIXED + m->topic_size + m->payload_size, total = HEADER + body;
    if (!s || m->topic_size > 65535 || body > PLUGIN_SPOOL_MESSAGE_MAX) return 0;
    if (!space_left(s, now)) { s->full = 1; return 0; }
    s->full = 0;
    uint64_t used = 0;
    uint64_t protected_bytes = 0;
    for (size_t i = 0; i < count; i++) {
        plugin_spool *q = queues[i];
        used += disk_bytes(q);
        if (*q->transfer) protected_bytes += disk_bytes(q);
    }
    if (source) {
        /* A required move reclassifies one already admitted value. Only
         * the rejection metadata grows. Waiting for its own source segment
         * to drain would prevent the head from ever advancing. A voluntary
         * retry must fit after releasing the completed source segment and
         * crediting the destination's already confirmed prefix. */
        const segment *first = &source->segments[0];
        if (source->head + 1 == first->first + first->records) used -= first->bytes;
        if (policy != RECLASSIFY && used + total > s->capacity + s->head_offset) return 0;
    } else if (policy == DRAINING) {
        /* Only the target FIFO can spend its own confirmed prefix. It is
         * bounded by one segment and never includes an outstanding send. */
        if (used + total > s->capacity + s->head_offset) return PLUGIN_SPOOL_DEFER;
    } else if (protected_bytes + total > s->capacity) return 0;
    /* A failed allocation, open or short write must never consume a different
     * rule's quota. Stage the new record first. At the limit use a fresh
     * segment so evicting the last old segment cannot erase the new data. */
    if (total > s->capacity) return 0;
    segment *tail = s->count ? &s->segments[s->count - 1] : NULL;
    /* Only ordinary new samples can invoke the configured eviction policy. */
    int evict = !source && policy == NORMAL && used + total > s->capacity;
    int rotate = !tail || tail->bytes + total > SEGMENT_MAX || evict;
    if (rotate && s->count == s->allocated) {
        size_t more = s->allocated ? s->allocated * 2 : 16;
        segment *grown = realloc(s->segments, more * sizeof(*grown));
        if (!grown) return -1;
        s->segments = grown; s->allocated = more;
    }
    uint8_t *record = malloc(total);
    if (!record) return -1;
    put64(record + HEADER, m->created_ms); record[HEADER + 8] = (uint8_t)(m->qos ? 1 : 0); record[HEADER + 9] = (uint8_t)(m->retain ? 1 : 0);
    record[HEADER + 10] = (uint8_t)m->topic_size; record[HEADER + 11] = (uint8_t)(m->topic_size >> 8);
    memcpy(record + HEADER + FIXED, m->topic, m->topic_size); memcpy(record + HEADER + FIXED + m->topic_size, m->payload, m->payload_size);
    put32(record, (uint32_t)body); put32(record + 4, (uint32_t)crc32(0L, record + HEADER, (uInt)body));
    char path[PATH_MAX];
    int fd = s->tail;
    if (rotate || fd < 0) {
        path_of(s, rotate ? s->next_sequence : tail->first, path, sizeof(path));
        fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC | (rotate ? O_CREAT | O_EXCL : 0), 0600);
    }
    int failed = fd < 0 || write_all(fd, record, total);
    free(record);
    if (failed) {
        if (fd >= 0) {
            if (rotate) unlink(path);
            else if (ftruncate(fd, (off_t)tail->bytes)) s->error = 1;
            if (fd != s->tail) close(fd);
        }
        s->error = 1;
        return -1;
    }
    if (rotate) {
        if (s->tail >= 0) {
            if (s->dirty_data) sync_submit(s, 1, 0);
            close(s->tail);
        }
        tail = &s->segments[s->count++];
        *tail = (segment){s->next_sequence, 0, 0};
        if (s->count == 1) {
            s->head = s->cursor = s->next_sequence;
            s->head_offset = s->cursor_offset = 0;
            s->cursor_first = tail->first;
        }
    }
    s->tail = fd;
    s->last_offset = tail->bytes;
    tail->bytes += total; tail->records++; s->next_sequence++; s->dirty_data = 1; s->error = 0;
    while (evict && used + total > s->capacity) {
        plugin_spool *oldest = NULL;
        for (size_t i = 0; i < count; i++) {
            plugin_spool *q = queues[i];
            if (!q->count || *q->transfer || (q == s && q->count == 1)) continue;
            if (count > 1 && !q->oldest_known) {
                plugin_spool_stats stats;
                plugin_spool_stats_get(q, &stats);
            }
            if (!oldest || q->oldest_ms < oldest->oldest_ms) oldest = q;
        }
        if (!oldest) break;
        used -= oldest->segments[0].bytes;
        drop_oldest(oldest);
    }
    return 1;
}
int plugin_spool_append_shared(plugin_spool *s, const plugin_spool_message *m, uint64_t now,
                               plugin_spool *const *queues, size_t count)
{
    return append_record(s, m, now, queues, count, NULL, NORMAL);
}
int plugin_spool_append_draining(plugin_spool *s, const plugin_spool_message *m, uint64_t now,
                                 plugin_spool *const *queues, size_t count)
{
    return append_record(s, m, now, queues, count, NULL, DRAINING);
}
int plugin_spool_append_if_room(plugin_spool *s, const plugin_spool_message *m, uint64_t now,
                                plugin_spool *const *queues, size_t count)
{
    uint64_t bytes = HEADER + FIXED + m->topic_size + m->payload_size;
    for (size_t i = 0; i < count; i++) bytes += disk_bytes(queues[i]);
    if (!s || bytes > s->capacity) return 0;
    return append_record(s, m, now, queues, count, NULL, NORMAL);
}
int plugin_spool_next(plugin_spool *s, plugin_spool_message *m, uint64_t *sequence, uint8_t *buffer, size_t size)
{
    if (!s || s->outstanding >= WINDOW || s->cursor >= s->next_sequence || !s->count) return 0;
    size_t i = 0;
    while (i < s->count && s->segments[i].first != s->cursor_first) i++;
    if (i == s->count) { i = 0; s->cursor = s->head; s->cursor_first = s->segments[0].first; s->cursor_offset = s->head_offset; s->outstanding = 0; }
    if (s->cursor >= s->segments[i].first + s->segments[i].records) {   /* on to the next segment */
        if (++i == s->count) return 0;
        /* its own first sequence: a segment cut short by damage leaves a gap that must not shift the rest */
        s->cursor_first = s->segments[i].first; s->cursor_offset = 0; s->cursor = s->segments[i].first;
    }
    if (s->reader < 0 || s->reader_first != s->cursor_first) {
        char path[PATH_MAX]; path_of(s, s->cursor_first, path, sizeof(path));
        if (s->reader >= 0) close(s->reader);
        s->reader = open(path, O_RDONLY | O_CLOEXEC); s->reader_first = s->cursor_first;
        if (s->reader < 0) { s->error = 1; return 0; }
    }
    ssize_t n = record_at(s->reader, s->cursor_offset, s->segments[i].bytes, buffer, size);
    if (n <= 0) { s->error = 1; return 0; }
    size_t topic = (size_t)buffer[10] | (size_t)buffer[11] << 8;
    *m = (plugin_spool_message){le64(buffer), buffer[8], buffer[9], (const char *)buffer + FIXED, topic, buffer + FIXED + topic, n - HEADER - FIXED - topic};
    s->out[s->outstanding++] = (handed){s->cursor, s->cursor_first, s->cursor_offset, s->cursor_offset + n, 0};
    *sequence = s->cursor++; s->cursor_offset += n;
    return 1;
}
void plugin_spool_done(plugin_spool *s, uint64_t sequence)
{
    if (!s) return;
    for (unsigned i = 0; i < s->outstanding; i++) if (s->out[i].sequence == sequence) s->out[i].done = 1;
    while (s->outstanding && s->out[0].done) {
        if (s->count && s->out[0].first == s->segments[0].first) { s->head = s->out[0].sequence + 1; s->head_offset = s->out[0].next; }
        memmove(s->out, s->out + 1, (--s->outstanding) * sizeof(*s->out));
        s->dirty_head = 1; s->oldest_known = 0;
        while (s->count && s->head >= s->segments[0].first + s->segments[0].records) {   /* fully confirmed */
            remove_first(s);
            if (s->count) { s->head = s->segments[0].first; s->head_offset = 0; }
            else { s->head_offset = s->cursor_offset = 0; s->cursor_first = 0; }   /* empty: the next append starts a segment */
        }
    }
}
int plugin_spool_waiting(const plugin_spool *s)
{
    if (!s || !s->count) return 0;
    const segment *last = &s->segments[s->count - 1];
    return s->cursor < last->first + last->records;
}
void plugin_spool_unget(plugin_spool *s)
{
    if (!s || !s->outstanding || s->out[s->outstanding - 1].done) return;
    handed *h = &s->out[--s->outstanding];
    s->cursor = h->sequence; s->cursor_first = h->first; s->cursor_offset = h->start;
}
void plugin_spool_rewind(plugin_spool *s)
{
    if (!s) return;
    s->outstanding = 0; s->cursor = s->head; s->cursor_offset = s->head_offset; s->cursor_first = s->count ? s->segments[0].first : 0;
}
/* This sidecar is separate from the asynchronous head. A move first
 * records the source sequence and the new topic. Only after the destination
 * contains that exact topic do we publish a new lower bound for the source.
 * A process restart can therefore replay either half without a second send.
 * Like the queue itself, this uses the OS write cache, not a power-loss barrier. */
static int transfer_mark(const plugin_spool *s, uint64_t seq, const char *topic, unsigned qos)
{
    char path[PATH_MAX], tmp[PATH_MAX], line[192];
    snprintf(path, sizeof(path), "%s/transfer", s->dir);
    snprintf(tmp, sizeof(tmp), "%s/transfer.tmp", s->dir);
    int n = snprintf(line, sizeof(line), "%016llx %u %s\n", (unsigned long long)seq, qos, topic ? topic : "-");
    if (n <= 0 || (size_t)n >= sizeof(line)) return 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return 0;
    int failed = write_all(fd, line, (size_t)n);
    if (close(fd)) failed = 1;
    if (!failed && !rename(tmp, path)) return 1;
    unlink(tmp);
    return 0;
}

int plugin_spool_last_topic(const plugin_spool *s, char *topic, size_t size)
{
    if (!s || !s->count) return 0;
    size_t end = s->count;
    /* A process can stop between creating a segment and its first write. */
    while (end && !s->segments[end - 1].records) end--;
    if (!end) return 0;
    const segment *last = &s->segments[end - 1];
    char path[PATH_MAX]; uint8_t buf[PLUGIN_SPOOL_MESSAGE_MAX];
    path_of(s, last->first, path, sizeof(path));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = record_at(fd, s->last_offset, last->bytes, buf, sizeof(buf));
    close(fd);
    if (n <= 0) return -1;
    size_t len = buf[10] | (size_t)buf[11] << 8;
    if (len >= size) return -1;
    memcpy(topic, buf + FIXED, len); topic[len] = 0;
    return 1;
}

int plugin_spool_held(const plugin_spool *s) { return s && *s->transfer; }

static int transfer_finish(plugin_spool *from, plugin_spool *to, uint64_t now,
                           plugin_spool *const *queues, size_t count, int required)
{
    if (!from || !*from->transfer || from->outstanding) return 0;
    if (!transfer_mark(from, from->head, from->transfer, from->transfer_qos)) {
        if (!required) *from->transfer = 0;
        return 0;
    }
    char last[sizeof(from->transfer)];
    int found = plugin_spool_last_topic(to, last, sizeof(last));
    int copied = found > 0 && !strcmp(last, from->transfer);
    uint64_t seq;
    uint8_t buf[PLUGIN_SPOOL_MESSAGE_MAX]; plugin_spool_message msg;
    if (found < 0 || !to || plugin_spool_next(from, &msg, &seq, buf, sizeof(buf)) != 1) {
        if (!required && transfer_mark(from, from->head, NULL, 0)) *from->transfer = 0;
        return 0;
    }
    if (!copied) {
        msg.topic = from->transfer; msg.topic_size = strlen(msg.topic);
        msg.qos = from->transfer_qos;
        if (append_record(to, &msg, now, queues, count, from, required ? RECLASSIFY : NORMAL) != 1) {
            plugin_spool_unget(from);
            if (!required && transfer_mark(from, seq, NULL, 0)) *from->transfer = 0;
            return 0;
        }
    }
    if (!transfer_mark(from, seq + 1, NULL, 0)) {
        plugin_spool_unget(from);
        return 0;
    }
    *from->transfer = 0;
    plugin_spool_done(from, seq);
    return 1;
}

int plugin_spool_resume(plugin_spool *from, plugin_spool *to, uint64_t now,
                        plugin_spool *const *queues, size_t count)
{
    return transfer_finish(from, to, now, queues, count, 1);
}

int plugin_spool_move(plugin_spool *from, uint64_t seq, plugin_spool *to,
                      const char *topic, unsigned qos, int required, uint64_t now,
                      plugin_spool *const *queues, size_t count)
{
    if (!from || from->outstanding != 1 || from->out[0].sequence != seq || from->head != seq) return 0;
    if (!topic && transfer_mark(from, seq + 1, NULL, 0)) {
        plugin_spool_done(from, seq);
        return 1;
    }
    plugin_spool_unget(from);
    if (!topic || !*topic || strlen(topic) >= sizeof(from->transfer) || *from->transfer || (!required && !to)) return 0;
    strcpy(from->transfer, topic);
    from->transfer_qos = !!qos;
    return transfer_finish(from, to, now, queues, count, required);
}

int plugin_spool_writable(plugin_spool *s)
{
    if (!s) return 0;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/write-test.tmp", s->dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return 0;
    int failed = write_all(fd, "1", 1);
    if (close(fd)) failed = 1;
    if (unlink(path)) failed = 1;
    if (!failed) s->error = s->full = 0;
    return !failed;
}
static void schedule_sync(plugin_spool *s, uint64_t now, int force)
{
    int data = s->dirty_data && s->tail >= 0 && (force || now - s->data_synced >= 5000);
    int head = s->dirty_head && (force || now - s->head_synced >= 2000);
    if (data || head || force || now - s->sync_retry >= 5000) {
        sync_submit(s, data, head);
        s->sync_retry = now;
    }
    if (data) { s->dirty_data = 0; s->data_synced = now; }
    if (head) { s->dirty_head = 0; s->head_synced = now; }
}
void plugin_spool_sync(plugin_spool *s, uint64_t now, int force)
{
    if (!s) return;
    schedule_sync(s, now, force);
    if (force) sync_wait(s->sync);
    if (sync_failed(s)) s->error = 1;
}
void plugin_spool_stats_get(plugin_spool *s, plugin_spool_stats *out)
{
    *out = (plugin_spool_stats){0};
    if (!s) return;
    uint64_t records = 0;
    for (size_t i = 0; i < s->count; i++) records += s->segments[i].records;
    out->messages = s->count ? records - (s->head - s->segments[0].first) : 0;
    out->bytes = s->count ? disk_bytes(s) - s->head_offset : 0;
    if (out->messages && !s->oldest_known) {   /* created time of the oldest unconfirmed message */
        char path[PATH_MAX]; path_of(s, s->segments[0].first, path, sizeof(path)); uint8_t b[8];
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0 && !read_at(fd, b, 8, s->head_offset + HEADER)) { s->oldest_ms = le64(b); s->oldest_known = 1; }
        if (fd >= 0) close(fd);
    }
    out->oldest_ms = out->messages ? s->oldest_ms : 0;
    if (sync_failed(s)) s->error = 1;
    out->dropped = s->dropped; out->capacity = s->capacity; out->full = s->full; out->error = s->error;
}
int plugin_spool_partition_name(const char *name)
{
    return (!strncmp(name, "h2-", 3) || !strncmp(name, "e2-", 3)) &&
           strlen(name) == 67 && strspn(name + 3, "0123456789abcdef") == 64;
}
static int remove_spool(const char *directory, int partitions);
static int remove_files(const char *directory, int partitions)
{
    DIR *d = opendir(directory);
    if (!d) return errno == ENOENT ? 0 : -1;
    char path[PATH_MAX];
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (snprintf(path, sizeof(path), "%s/%s", directory, e->d_name) >= (int)sizeof(path)) continue;
        struct stat st;
        if (partitions && plugin_spool_partition_name(e->d_name) && !lstat(path, &st) && S_ISDIR(st.st_mode))
            remove_spool(path, 0);
        else unlink(path);
    }
    closedir(d); return rmdir(directory);
}
static int remove_spool(const char *directory, int partitions)
{
    /* Called by the storage owner. Pin the directory until any old checkpoint
     * has completed and deletion is finished, including against immediate reuse. */
    struct stat st;
    if (stat(directory, &st) && errno == ENOENT) return 0;
    sync_state *state = sync_acquire(directory);
    if (!state) return -1;
    sync_wait(state);
    int result = remove_files(directory, partitions);
    sync_release(state);
    return result;
}
int plugin_spool_remove(const char *directory)
{
    return remove_spool(directory, 1);
}
