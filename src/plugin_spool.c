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
    uint64_t first, last, head, dropped;
} sync_batch;
typedef struct sync_state {
    struct sync_state *next, *queued_next;
    sync_batch pending;
    int owner, queued, busy, error, have_head;
    uint64_t head, dropped;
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
    uint64_t capacity, next_sequence, dropped, oldest_ms;
    uint64_t head, head_offset;                      /* oldest unconfirmed, always in segments[0] */
    uint64_t cursor, cursor_first, cursor_offset;    /* next to hand out */
    uint64_t data_synced, head_synced, space_checked, sync_retry;
    segment *segments; size_t count, allocated;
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
    int n = snprintf(line, sizeof(line), "%016llx %llu\n",
                     (unsigned long long)batch->head, (unsigned long long)batch->dropped);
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
/* A record at offset: its total size, or 0 when it is damaged or missing. */
static size_t record_at(int fd, uint64_t offset, uint64_t end, uint8_t *body, size_t size)
{
    uint8_t h[HEADER];
    if (offset + HEADER > end || read_at(fd, h, HEADER, offset)) return 0;
    uint32_t n = le32(h), sum = le32(h + 4);
    if (n < FIXED || n > PLUGIN_SPOOL_MESSAGE_MAX || n > size || offset + HEADER + n > end || read_at(fd, body, n, offset + HEADER)) return 0;
    if ((uint32_t)crc32(0L, body, (uInt)n) != sum || FIXED + ((size_t)body[10] | (size_t)body[11] << 8) > n) return 0;
    return HEADER + n;
}
static int scan(plugin_spool *s, segment *g)   /* count the records, cut a damaged tail */
{
    char path[PATH_MAX]; path_of(s, g->first, path, sizeof(path));
    int fd = open(path, O_RDWR | O_CLOEXEC); struct stat st;
    if (fd < 0 || fstat(fd, &st)) { if (fd >= 0) close(fd); return -1; }
    uint8_t *body = malloc(PLUGIN_SPOOL_MESSAGE_MAX); uint64_t offset = 0; size_t n;
    if (!body) { close(fd); return -1; }
    g->records = 0;
    while ((n = record_at(fd, offset, (uint64_t)st.st_size, body, PLUGIN_SPOOL_MESSAGE_MAX))) { offset += n; g->records++; }
    free(body);
    int failed = offset < (uint64_t)st.st_size && ftruncate(fd, (off_t)offset);
    close(fd); g->bytes = offset; return failed ? -1 : 0;
}
static uint64_t offset_after(plugin_spool *s, const segment *g, uint64_t records)   /* bytes taken by the first n records */
{
    char path[PATH_MAX]; path_of(s, g->first, path, sizeof(path));
    int fd = open(path, O_RDONLY | O_CLOEXEC); uint64_t offset = 0; uint8_t h[HEADER];
    for (uint64_t i = 0; fd >= 0 && i < records && !read_at(fd, h, HEADER, offset); i++) offset += HEADER + le32(h);
    if (fd >= 0) close(fd);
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
    for (struct dirent *e; (e = readdir(d));) {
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
    for (size_t i = 0; i < s->count; i++) if (scan(s, &s->segments[i])) s->error = 1;
    char path[PATH_MAX]; snprintf(path, sizeof(path), "%s/head", s->dir);
    FILE *f = fopen(path, "re"); unsigned long long head = 0, dropped = 0; int known = 0;
    if (f) { known = fscanf(f, "%llx %llu", &head, &dropped) == 2; fclose(f); }
    /* An immediate replacement can open while the preceding close is flushing. */
    pthread_mutex_lock(&syncer.lock);
    if (s->sync->have_head) { head = s->sync->head; dropped = s->sync->dropped; known = 1; }
    pthread_mutex_unlock(&syncer.lock);
    s->dropped = known ? dropped : 0;
    if (!known) head = s->count ? s->segments[0].first : 0;
    /* Confirmed or empty segments go; the queue starts at the head. */
    while (s->count && (s->segments[0].first + s->segments[0].records <= head || !s->segments[0].records)) remove_first(s);
    s->next_sequence = s->count ? s->segments[s->count - 1].first + s->segments[s->count - 1].records : head;
    if (s->count && head < s->segments[0].first) head = s->segments[0].first;
    s->head = s->cursor = head; s->cursor_first = s->count ? s->segments[0].first : 0;
    s->head_offset = s->cursor_offset = s->count ? offset_after(s, &s->segments[0], head - s->segments[0].first) : 0;
    return s;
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
    size_t body = FIXED + m->topic_size + m->payload_size, total = HEADER + body;
    if (!s || m->topic_size > 65535 || body > PLUGIN_SPOOL_MESSAGE_MAX) return 0;
    if (!space_left(s, now)) { s->full = 1; return 0; }
    s->full = 0;
    while (s->count && disk_bytes(s) + total > s->capacity) drop_oldest(s);
    segment *t = s->count ? &s->segments[s->count - 1] : NULL; char path[PATH_MAX];
    if (!t || t->bytes + total > SEGMENT_MAX) {
        if (s->count == s->allocated) {
            size_t more = s->allocated ? s->allocated * 2 : 16; segment *grown = realloc(s->segments, more * sizeof(*grown));
            if (!grown) return -1;
            s->segments = grown; s->allocated = more;
        }
        if (s->tail >= 0) {
            if (s->dirty_data) sync_submit(s, 1, 0);
            close(s->tail);
            s->tail = -1; s->dirty_data = 0;
        }
        path_of(s, s->next_sequence, path, sizeof(path));
        s->tail = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
        if (s->tail < 0) { s->error = 1; return -1; }
        s->segments[s->count++] = (segment){s->next_sequence, 0, 0}; t = &s->segments[s->count - 1];
        if (s->count == 1) { s->head = s->cursor = s->next_sequence; s->head_offset = s->cursor_offset = 0; s->cursor_first = t->first; }
    } else if (s->tail < 0) {
        path_of(s, t->first, path, sizeof(path));
        s->tail = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
        if (s->tail < 0) { s->error = 1; return -1; }
    }
    uint8_t *record = malloc(total);
    if (!record) return -1;
    put64(record + HEADER, m->created_ms); record[HEADER + 8] = (uint8_t)(m->qos ? 1 : 0); record[HEADER + 9] = (uint8_t)(m->retain ? 1 : 0);
    record[HEADER + 10] = (uint8_t)m->topic_size; record[HEADER + 11] = (uint8_t)(m->topic_size >> 8);
    memcpy(record + HEADER + FIXED, m->topic, m->topic_size); memcpy(record + HEADER + FIXED + m->topic_size, m->payload, m->payload_size);
    put32(record, (uint32_t)body); put32(record + 4, (uint32_t)crc32(0L, record + HEADER, (uInt)body));
    int failed = write_all(s->tail, record, total); free(record);
    if (failed) { s->error = 1; if (ftruncate(s->tail, (off_t)t->bytes)) {} return -1; }
    t->bytes += total; t->records++; s->next_sequence++; s->dirty_data = 1; s->error = 0;
    return 1;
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
    size_t n = record_at(s->reader, s->cursor_offset, s->segments[i].bytes, buffer, size);
    if (!n) { s->error = 1; return 0; }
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
static int remove_files(const char *directory)
{
    DIR *d = opendir(directory);
    if (!d) return errno == ENOENT ? 0 : -1;
    char path[PATH_MAX];
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(path, sizeof(path), "%s/%s", directory, e->d_name); unlink(path);
    }
    closedir(d); return rmdir(directory);
}
int plugin_spool_remove(const char *directory)
{
    /* Called by the storage owner. Pin the directory until any old checkpoint
     * has completed and deletion is finished, including against immediate reuse. */
    struct stat st;
    if (stat(directory, &st) && errno == ENOENT) return 0;
    sync_state *state = sync_acquire(directory);
    if (!state) return -1;
    sync_wait(state);
    int result = remove_files(directory);
    sync_release(state);
    return result;
}
