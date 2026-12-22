/* Device history storage (docs/91 §5-§9). Every on-disk structure is an
 * explicit little-endian record guarded by CRC32; no C struct is dumped.
 * Layout under root: store.json, checkpoint.bin, wal/<rec>.wal,
 * datasets/<id>/manifest.json and one directory per tier
 * (raw s10 m1 m10 h1 d1 quality)/YYYY/MM/<window start>-NN.hseg (+ .hidx when sealed).
 * Summaries are always derivable: s10 from raw samples, every coarser level
 * from the next finer closed buckets, so checkpoints never store open buckets. */
#include "history_store.h"
#include "cJSON.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define TIERS 7
#define T_RAW 0
#define T_S10 1
#define T_D1 5
#define T_Q 6
#define SAMPLE_BYTES 56u
#define BUCKET_BYTES 216u
#define QI_BYTES 40u
#define WAL_HDR 32u
#define SEG_HDR 40u
#define BLK_HDR 64u
#define IDX_HDR 48u
#define IDX_ENT 48u
#define CK_HDR 40u
#define CK_ENT 168u
#define MAG_WAL 0x4c415748u /* HWAL */
#define MAG_SEG 0x47455348u /* HSEG */
#define MAG_BLK 0x4b4c4248u /* HBLK */
#define MAG_IDX 0x58444948u /* HIDX */
#define MAG_CK 0x4b435348u  /* HSCK */
#define FORMAT 1u
#define DAY_MS 86400000LL
#define PATH_CAP 512
#define ROOT_MAX 200        /* keeps every derived path below PATH_CAP */
#define NAME_CAP 128
#define UNIT_CAP 32
#define SOURCE_CAP 80
#define SCHEMA_CAP 160

#define PEND_MAX (4u * 1024u * 1024u / SAMPLE_BYTES)
#define FILE_MAX (256u * 1024u * 1024u)
#define QI_MAX 1000

static const int64_t level_ms[TIERS] = {0, 10000, 60000, 600000, 3600000, DAY_MS, 0};
static const char *const tier_dir[TIERS] = {"raw", "s10", "m1", "m10", "h1", "d1", "quality"};
static const unsigned rec_size[TIERS] = {SAMPLE_BYTES, BUCKET_BYTES, BUCKET_BYTES, BUCKET_BYTES, BUCKET_BYTES, BUCKET_BYTES, QI_BYTES};
static const char tier_window[TIERS] = {'d', 'd', 'm', 'm', 'y', 'y', 'm'};

struct ent { uint32_t sid, count, len, last_epoch; uint64_t off, last_seq; int64_t min_ms, max_ms; };
typedef struct {
    int64_t win, min_ms, max_ms;   /* window start day; time range of the records */
    unsigned nn;
    int sealed, dirty;
    uint64_t size, idx_size;
    struct ent *ents; size_t n, cap;
    char path[PATH_CAP];
} seg;
typedef struct {
    char id[33], name[NAME_CAP], dir[PATH_CAP], source[SOURCE_CAP];
    uint8_t bin[16];
    seg *segs[TIERS]; size_t nseg[TIERS], capseg[TIERS];
    int64_t max_win[TIERS];
} dset;
typedef struct { uint32_t e; uint64_t s; int has; } ident;
typedef struct {
    uint32_t sid; size_t ds; uint16_t schema_rev; uint8_t type;
    char id[33], key[NAME_CAP], name[NAME_CAP], unit[UNIT_CAP], schema[SCHEMA_CAP];
    int retired;                   /* superseded by a newer schema revision */
    int64_t expected_ms, max_gap_ms; unsigned levels;  /* enabled summary levels, bit per tier */
    int has_last, in_gap; uint32_t last_epoch; uint64_t last_seq;  /* accepted by hs_append */
    ident mat, wr[TIERS], dur[TIERS];  /* raw applied; per tier written / on disk */
    hs_latest_info latest;
    uint8_t *buf[TIERS]; size_t buf_n[TIERS], buf_cap[TIERS];  /* records not yet in a block */
    hs_bucket open[TIERS]; int has_open[TIERS]; int64_t closed_end[TIERS];
    int has_prev; int64_t prev_t; uint32_t prev_epoch;
} series;
struct hs_store {
    hs_config cfg;
    char root[PATH_CAP], store_id[33], err[256];
    uint32_t next_sid; int64_t created;
    dset *ds; size_t nds, capds;
    series *ser; size_t nser, capser;
    uint32_t *sidmap; size_t sidcap;      /* sid -> series index + 1 */
    int wal_fd, lock_fd; uint64_t wal_size, next_rec, committed, materialized;
    uint64_t wal_cap, wal_first, wal_alloc, wal_syncs;  /* active segment size and first record; all WAL files */
    struct pending_sample { hs_sample sample; int follows_gap; int64_t gap_start, gap_end; } *pend; size_t npend, cappend;
    long long last_commit, last_ckpt; int clock_set;
    uint64_t tier_bytes[TIERS], meta_bytes, evicted, evicted_sum, corrupt_blocks, quarantined, dropped, dups, late;
    int paused, fault, wal_corrupt, held;
    uint64_t fs_free, fs_size, space_evicted;          /* last space check; segments removed for free space */
    long long last_space_evict;                        /* wall ms of the latest such removal, 0 = none */
};

static const char *type_names[] = {"bool", "i16", "u16", "i32", "u32", "f32", "f64", "i8", "u8"};
static const char *quality_names[] = {"good", "bad", "stale", "uncertain"};
static const char *origin_names[] = {"read", "notify", "local"};

static int fail(hs_store *s, int code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int fail(hs_store *s, int code, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vsnprintf(s->err, sizeof(s->err), fmt, ap); va_end(ap);
    return code;
}
static int pathf(char *out, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int pathf(char *out, size_t cap, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); int n = vsnprintf(out, cap, fmt, ap); va_end(ap);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

/* ---- encoding ---- */
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
static void putf(uint8_t *p, double d) { uint64_t v; memcpy(&v, &d, sizeof(v)); put64(p, v); }
static double getf(const uint8_t *p) { uint64_t v = get64(p); double d; memcpy(&d, &v, sizeof(d)); return d; }
static uint32_t crc(const void *p, size_t n) { return (uint32_t)crc32(0L, p, (uInt)n); }

static void put_sample(uint8_t *p, const hs_sample *x)
{
    memset(p, 0, SAMPLE_BYTES);
    put32(p, x->sid); put16(p + 4, x->schema_rev); p[6] = x->type;
    p[7] = (uint8_t)((x->quality & 3) | (x->has_value ? 4 : 0) | (x->has_source ? 8 : 0) |
                     (x->origin & 3) << 4 | (x->time_quality & 3) << 6);
    put32(p + 8, x->epoch); put64(p + 16, x->seq); put64(p + 24, (uint64_t)x->observed_ms);
    put64(p + 32, (uint64_t)x->source_ms); put64(p + 40, (uint64_t)x->mono_ms); putf(p + 48, x->value);
}
static void get_sample(const uint8_t *p, hs_sample *x)
{
    memset(x, 0, sizeof(*x));
    x->sid = get32(p); x->schema_rev = get16(p + 4); x->type = p[6];
    x->quality = p[7] & 3; x->has_value = !!(p[7] & 4); x->has_source = !!(p[7] & 8);
    x->origin = (p[7] >> 4) & 3; x->time_quality = p[7] >> 6;
    x->epoch = get32(p + 8); x->seq = get64(p + 16); x->observed_ms = (int64_t)get64(p + 24);
    x->source_ms = (int64_t)get64(p + 32); x->mono_ms = (int64_t)get64(p + 40); x->value = getf(p + 48);
}
static void put_point(uint8_t *p, const hs_point *x) { putf(p, x->value); put64(p + 8, (uint64_t)x->t_ms); put64(p + 16, x->seq); put32(p + 24, x->epoch); put32(p + 28, 0); }
static void get_point(const uint8_t *p, hs_point *x) { x->value = getf(p); x->t_ms = (int64_t)get64(p + 8); x->seq = get64(p + 16); x->epoch = get32(p + 24); }
static void put_bucket(uint8_t *p, const hs_bucket *b)
{
    memset(p, 0, BUCKET_BYTES);
    put64(p, (uint64_t)b->start_ms); put32(p + 8, b->count); put32(p + 12, b->nval); put32(p + 16, b->good);
    put32(p + 20, b->bad); put32(p + 24, b->stale); put32(p + 28, b->uncertain); put32(p + 32, b->transitions);
    put16(p + 36, (uint16_t)(b->flags & ~HS_BF_PROVISIONAL)); p[38] = b->first_quality; p[39] = b->last_quality;
    putf(p + 40, b->mean); putf(p + 48, b->m2); putf(p + 56, b->tv); put64(p + 64, (uint64_t)b->t_last);
    put32(p + 72, b->last_epoch); put64(p + 80, b->last_seq);
    put_point(p + 88, &b->first); put_point(p + 120, &b->min); put_point(p + 152, &b->max); put_point(p + 184, &b->last);
}
static void get_bucket(const uint8_t *p, int tier, hs_bucket *b)
{
    memset(b, 0, sizeof(*b));
    b->start_ms = (int64_t)get64(p); b->width_ms = level_ms[tier]; b->level = tier;
    b->count = get32(p + 8); b->nval = get32(p + 12); b->good = get32(p + 16); b->bad = get32(p + 20);
    b->stale = get32(p + 24); b->uncertain = get32(p + 28); b->transitions = get32(p + 32); b->flags = get16(p + 36);
    b->first_quality = p[38]; b->last_quality = p[39]; b->mean = getf(p + 40); b->m2 = getf(p + 48); b->tv = getf(p + 56);
    b->t_last = (int64_t)get64(p + 64); b->last_epoch = get32(p + 72); b->last_seq = get64(p + 80);
    get_point(p + 88, &b->first); get_point(p + 120, &b->min); get_point(p + 152, &b->max); get_point(p + 184, &b->last);
}
static void put_qi(uint8_t *p, const hs_interval *q)
{
    memset(p, 0, QI_BYTES);
    put64(p, (uint64_t)q->start_ms); put64(p + 8, (uint64_t)q->end_ms); put32(p + 16, q->kind); put32(p + 20, q->epoch); put64(p + 24, q->seq);
}
static void get_qi(const uint8_t *p, hs_interval *q)
{
    q->start_ms = (int64_t)get64(p); q->end_ms = (int64_t)get64(p + 8); q->kind = get32(p + 16); q->epoch = get32(p + 20); q->seq = get64(p + 24);
}
static int64_t rec_time(int tier, const uint8_t *p) { return (int64_t)get64(p + (tier == T_RAW ? 24 : 0)); }
static void rec_ident(int tier, const uint8_t *p, uint32_t *e, uint64_t *s)
{
    *e = get32(p + (tier == T_RAW ? 8 : tier == T_Q ? 20 : 72));
    *s = get64(p + (tier == T_RAW ? 16 : tier == T_Q ? 24 : 80));
}
static int newer(uint32_t e1, uint64_t s1, uint32_t e2, uint64_t s2) { return e1 > e2 || (e1 == e2 && s1 > s2); }
static int id_newer(uint32_t e, uint64_t s, const ident *w) { return !w->has || newer(e, s, w->e, w->s); }
static void id_set(ident *w, uint32_t e, uint64_t s) { if (id_newer(e, s, w)) { w->has = 1; w->e = e; w->s = s; } }
static int64_t day_of(int64_t ms) { return ms >= 0 ? ms / DAY_MS : -((-ms + DAY_MS - 1) / DAY_MS); }
static int64_t floor_to(int64_t t, int64_t w) { int64_t r = t % w; return r < 0 ? t - r - w : t - r; }
static int64_t ceil_to(int64_t t, int64_t w) { return -floor_to(-t, w); }

/* Howard Hinnant's civil calendar conversions: UTC only, no locale or TZ. */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400), mp = m > 2 ? m - 3 : m + 9;
    unsigned doy = (153 * mp + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static void civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1; *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)((int64_t)yoe + era * 400 + (*m <= 2));
}
static int64_t win_of(int tier, int64_t ms)
{
    int64_t day = day_of(ms);
    if (tier_window[tier] == 'd') return day;
    int y; unsigned m, d; civil_from_days(day, &y, &m, &d);
    return days_from_civil(y, tier_window[tier] == 'm' ? m : 1, 1);
}

/* ---- files ---- */
static int write_all(int fd, const void *data, size_t n)
{
    const uint8_t *p = data;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}
static int pwrite_all(int fd, const void *data, size_t n, uint64_t off)
{
    const uint8_t *p = data;
    while (n) {
        ssize_t w = pwrite(fd, p, n, (off_t)off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w; n -= (size_t)w; off += (uint64_t)w;
    }
    return 0;
}
static ssize_t pread_full(int fd, void *data, size_t n, uint64_t off)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, (uint8_t *)data + got, n - got, (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        if (!r) break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}
static int fsync_path(const char *path, int dir)
{
    int fd = open(path, O_RDONLY | (dir ? O_DIRECTORY : 0) | O_CLOEXEC);
    if (fd < 0) return -1;
    int r = fsync(fd); close(fd); return r;
}
static int fsync_parent(const char *path)
{
    char dir[PATH_CAP]; pathf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash) return -1;
    if (slash == dir) slash[1] = 0; else *slash = 0;
    return fsync_path(dir, 1);
}
static int mkdirs(const char *path)
{
    char tmp[PATH_CAP];
    if (pathf(tmp, sizeof(tmp), "%s", path)) return -1;
    for (char *p = tmp + 1;; p++) {
        if (*p != '/' && *p) continue;
        char c = *p; *p = 0;
        if (!mkdir(tmp, 0700)) { if (fsync_parent(tmp)) return -1; }
        else if (errno != EEXIST) return -1;
        if (!c) return 0;
        *p = c;
    }
}
static int atomic_write(const char *path, const void *data, size_t n)
{
    char tmp[PATH_CAP];
    if (pathf(tmp, sizeof(tmp), "%s.tmp", path)) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int bad = write_all(fd, data, n) || fsync(fd);
    if (close(fd)) bad = 1;
    if (bad || rename(tmp, path)) { unlink(tmp); return -1; }
    return fsync_parent(path);
}
static int read_file(const char *path, uint8_t **data, size_t *n, size_t max)
{
    *data = NULL; *n = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? HS_ENOENT : HS_EIO;
    struct stat st; int r = HS_OK;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > max) r = HS_EIO;
    else if (!(*data = malloc((size_t)st.st_size + 1))) r = HS_ENOMEM;
    else if (pread_full(fd, *data, (size_t)st.st_size, 0) != (ssize_t)st.st_size) r = HS_EIO;
    close(fd);
    if (r) { free(*data); *data = NULL; return r; }
    (*data)[st.st_size] = 0; *n = (size_t)st.st_size;
    return HS_OK;
}
static uint64_t file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) ? 0 : (uint64_t)st.st_size;
}
static void *grow(void *p, size_t *cap, size_t need, size_t size)
{
    if (need <= *cap) return p;
    size_t n = *cap ? *cap : 8;
    while (n < need) n *= 2;
    void *q = realloc(p, n * size);
    if (!q) return NULL;
    memset((char *)q + *cap * size, 0, (n - *cap) * size);
    *cap = n; return q;
}
static int new_id(char id[33])
{
    uint8_t b[16];
    if (getrandom(b, sizeof(b), 0) != (ssize_t)sizeof(b)) return -1;
    for (int i = 0; i < 16; i++) snprintf(id + 2 * i, 3, "%02x", b[i]);
    return 0;
}
static int hex_id(const char *text, uint8_t bin[16])
{
    if (strlen(text) != 32) return -1;
    for (int i = 0; i < 32; i++) {
        char c = text[i]; int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return -1;
        if (bin) bin[i / 2] = (uint8_t)(i % 2 ? bin[i / 2] | v : v << 4);
    }
    return 0;
}
/* Copies [off, size) aside before truncating, so a damaged tail is kept for inspection. */
static int quarantine_tail(hs_store *s, int fd, const char *path, uint64_t off, uint64_t size)
{
    char side[PATH_CAP]; uint8_t chunk[65536];
    if (pathf(side, sizeof(side), "%s.q%" PRIu64, path, off)) return HS_EINVAL;
    int q = open(side, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (q < 0) return fail(s, HS_EIO, "quarantine %s: %s", side, strerror(errno));
    int bad = 0;
    for (uint64_t at = off; at < size && !bad;) {
        size_t want = size - at < sizeof(chunk) ? (size_t)(size - at) : sizeof(chunk);
        ssize_t got = pread_full(fd, chunk, want, at);
        if (got <= 0 || write_all(q, chunk, (size_t)got)) bad = 1;
        at += got > 0 ? (uint64_t)got : 0;
    }
    if (fsync(q)) bad = 1;
    close(q);
    if (bad || ftruncate(fd, (off_t)off) || fsync(fd) || fsync_parent(path))
        return fail(s, HS_EIO, "truncate %s at %" PRIu64 ": %s", path, off, strerror(errno));
    s->quarantined += size - off;
    return HS_OK;
}

/* ---- catalog ---- */
static series *by_sid(hs_store *s, uint32_t sid)
{
    return sid < s->sidcap && s->sidmap[sid] ? &s->ser[s->sidmap[sid] - 1] : NULL;
}
static int find_ds(hs_store *s, const char *id)
{
    for (size_t i = 0; i < s->nds; i++) if (!strcmp(s->ds[i].id, id)) return (int)i;
    return -1;
}
static unsigned levels_for(int64_t expected_ms)
{
    unsigned m = 0;
    for (int t = T_S10; t <= T_D1; t++) if (level_ms[t] > expected_ms || t == T_D1) m |= 1u << t;
    return m;
}
static int first_level(const series *se) { for (int t = T_S10; t <= T_D1; t++) if (se->levels >> t & 1) return t; return T_D1; }
static int next_level(const series *se, int t) { for (int u = t + 1; u <= T_D1; u++) if (se->levels >> u & 1) return u; return 0; }
static int prev_level(const series *se, int t) { for (int u = t - 1; u >= T_S10; u--) if (se->levels >> u & 1) return u; return T_RAW; }
static int save_store(hs_store *s)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return HS_ENOMEM;
    cJSON_AddNumberToObject(o, "format", FORMAT); cJSON_AddStringToObject(o, "storeId", s->store_id);
    cJSON_AddNumberToObject(o, "nextSid", s->next_sid); cJSON_AddNumberToObject(o, "created", (double)s->created);
    char *text = cJSON_PrintUnformatted(o), path[PATH_CAP]; cJSON_Delete(o);
    if (!text) return HS_ENOMEM;
    pathf(path, sizeof(path), "%s/store.json", s->root);
    int bad = atomic_write(path, text, strlen(text)); free(text);
    return bad ? fail(s, HS_EIO, "write %s: %s", path, strerror(errno)) : HS_OK;
}
static int save_manifest(hs_store *s, size_t di)
{
    dset *d = &s->ds[di];
    cJSON *o = cJSON_CreateObject(), *list = cJSON_CreateArray();
    if (!o || !list) { cJSON_Delete(o); cJSON_Delete(list); return HS_ENOMEM; }
    cJSON_AddNumberToObject(o, "format", FORMAT); cJSON_AddStringToObject(o, "id", d->id);
    cJSON_AddStringToObject(o, "name", d->name); cJSON_AddStringToObject(o, "source", d->source);
    cJSON_AddItemToObject(o, "series", list);
    for (size_t i = 0; i < s->nser; i++) {
        series *se = &s->ser[i];
        if (se->ds != di) continue;
        cJSON *e = cJSON_CreateObject();
        if (!e) { cJSON_Delete(o); return HS_ENOMEM; }
        cJSON_AddStringToObject(e, "id", se->id); cJSON_AddNumberToObject(e, "sid", se->sid);
        cJSON_AddStringToObject(e, "key", se->key); cJSON_AddStringToObject(e, "name", se->name);
        cJSON_AddStringToObject(e, "unit", se->unit); cJSON_AddStringToObject(e, "type", type_names[se->type]);
        cJSON_AddNumberToObject(e, "schemaRevision", se->schema_rev); cJSON_AddStringToObject(e, "schema", se->schema);
        if (se->retired) cJSON_AddBoolToObject(e, "retired", 1);
        cJSON_AddNumberToObject(e, "expectedMs", (double)se->expected_ms); cJSON_AddNumberToObject(e, "maxGapMs", (double)se->max_gap_ms);
        if (se->levels != levels_for(se->expected_ms)) cJSON_AddNumberToObject(e, "summaryLevels", se->levels);
        cJSON_AddItemToArray(list, e);
    }
    char *text = cJSON_PrintUnformatted(o), path[PATH_CAP]; cJSON_Delete(o);
    if (!text) return HS_ENOMEM;
    pathf(path, sizeof(path), "%s/manifest.json", d->dir);
    int bad = atomic_write(path, text, strlen(text)); free(text);
    return bad ? fail(s, HS_EIO, "write %s: %s", path, strerror(errno)) : HS_OK;
}
static int add_ds(hs_store *s, const char *id, const char *name)
{
    void *q = grow(s->ds, &s->capds, s->nds + 1, sizeof(*s->ds));
    if (!q) return HS_ENOMEM;
    s->ds = q; dset *d = &s->ds[s->nds];
    memset(d, 0, sizeof(*d));
    for (int t = 0; t < TIERS; t++) d->max_win[t] = INT64_MIN;
    snprintf(d->id, sizeof(d->id), "%s", id); snprintf(d->name, sizeof(d->name), "%s", name);
    if (hex_id(id, d->bin) || pathf(d->dir, sizeof(d->dir), "%s/datasets/%s", s->root, id)) return HS_EINVAL;
    s->nds++; return HS_OK;
}
static int add_series(hs_store *s, size_t di, uint32_t sid, const char *id, const char *key, const char *name,
                      const char *unit, uint8_t type, uint16_t rev, int64_t expected_ms, int64_t max_gap_ms)
{
    if (!sid || sid >= HS_SERIES_LIMIT || by_sid(s, sid)) return HS_EINVAL;
    void *q = grow(s->ser, &s->capser, s->nser + 1, sizeof(*s->ser));
    if (!q) return HS_ENOMEM;
    s->ser = q;
    if (!(q = grow(s->sidmap, &s->sidcap, (size_t)sid + 1, sizeof(*s->sidmap)))) return HS_ENOMEM;
    s->sidmap = q;
    series *se = &s->ser[s->nser]; memset(se, 0, sizeof(*se));
    se->sid = sid; se->ds = di; se->type = type; se->schema_rev = rev;
    se->expected_ms = expected_ms; se->max_gap_ms = max_gap_ms; se->levels = levels_for(expected_ms);
    for (int t = 0; t < TIERS; t++) se->closed_end[t] = INT64_MIN;
    snprintf(se->id, sizeof(se->id), "%s", id); snprintf(se->key, sizeof(se->key), "%s", key);
    snprintf(se->name, sizeof(se->name), "%s", name); snprintf(se->unit, sizeof(se->unit), "%s", unit ? unit : "");
    s->sidmap[sid] = (uint32_t)++s->nser;
    if (sid >= s->next_sid) s->next_sid = sid + 1;
    return HS_OK;
}
static const char *json_text(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : NULL;
}
static double json_number(const cJSON *o, const char *key, double fallback)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(v) ? v->valuedouble : fallback;
}
static int load_store(hs_store *s)
{
    char path[PATH_CAP]; uint8_t *data; size_t n;
    pathf(path, sizeof(path), "%s/store.json", s->root);
    int r = read_file(path, &data, &n, 65536);
    if (r == HS_ENOENT) {
        char wal[PATH_CAP], dsd[PATH_CAP];
        pathf(wal, sizeof(wal), "%s/wal", s->root); pathf(dsd, sizeof(dsd), "%s/datasets", s->root);
        if (mkdirs(wal) || mkdirs(dsd) || new_id(s->store_id)) return fail(s, HS_EIO, "initialize %s: %s", s->root, strerror(errno));
        s->next_sid = 1; s->created = (int64_t)time(NULL) * 1000;
        return save_store(s);
    }
    if (r) return fail(s, r, "read %s", path);
    cJSON *o = cJSON_Parse((const char *)data); free(data);
    const char *id = json_text(o, "storeId"); double fmt = json_number(o, "format", 0), next = json_number(o, "nextSid", 0);
    if (fmt != FORMAT || !id || hex_id(id, NULL) || next < 1 || next >= HS_SERIES_LIMIT) { cJSON_Delete(o); return fail(s, HS_ECORRUPT, "bad %s", path); }
    snprintf(s->store_id, sizeof(s->store_id), "%s", id); s->next_sid = (uint32_t)next;
    s->created = (int64_t)json_number(o, "created", 0);
    cJSON_Delete(o); return HS_OK;
}
static int load_manifest(hs_store *s, const char *id)
{
    char path[PATH_CAP]; uint8_t *data; size_t n;
    if (pathf(path, sizeof(path), "%s/datasets/%s/manifest.json", s->root, id)) return HS_EINVAL;
    int r = read_file(path, &data, &n, 16u * 1024u * 1024u);
    if (r) return fail(s, r == HS_ENOENT ? HS_ECORRUPT : r, "read %s", path);
    cJSON *o = cJSON_Parse((const char *)data); free(data);
    const char *mid = json_text(o, "id"), *name = json_text(o, "name");
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(o, "series"), *e;
    if (!mid || strcmp(mid, id) || !name || !cJSON_IsArray(list)) { cJSON_Delete(o); return fail(s, HS_ECORRUPT, "bad %s", path); }
    if ((r = add_ds(s, id, name))) { cJSON_Delete(o); return r; }
    const char *source = json_text(o, "source");
    if (source) snprintf(s->ds[s->nds - 1].source, SOURCE_CAP, "%s", source);
    cJSON_ArrayForEach(e, list) {
        const char *sidtext = json_text(e, "id"), *key = json_text(e, "key"), *sname = json_text(e, "name"),
                   *unit = json_text(e, "unit"), *type = json_text(e, "type");
        double sid = json_number(e, "sid", 0), rev = json_number(e, "schemaRevision", -1);
        int t = -1;
        for (int i = 0; type && i < (int)(sizeof(type_names) / sizeof(*type_names)); i++) if (!strcmp(type, type_names[i])) t = i;
        if (sid < 1 || rev < 0 || !sidtext || hex_id(sidtext, NULL) || !key || !sname || t < 0 ||
            (r = add_series(s, s->nds - 1, (uint32_t)sid, sidtext, key, sname, unit, (uint8_t)t, (uint16_t)rev,
                            (int64_t)json_number(e, "expectedMs", 0), (int64_t)json_number(e, "maxGapMs", 0)))) {
            cJSON_Delete(o); return fail(s, r ? r : HS_ECORRUPT, "bad series in %s", path);
        }
        series *se = &s->ser[s->nser - 1]; const char *schema = json_text(e, "schema");
        if (schema) snprintf(se->schema, sizeof(se->schema), "%s", schema);
        double mask = json_number(e, "summaryLevels", se->levels);
        const unsigned all = levels_for(0);
        if (mask < 0 || mask > all || mask != (unsigned)mask ||
            ((unsigned)mask & ~all) || !((unsigned)mask & (1u << T_D1))) {
            cJSON_Delete(o); return fail(s, HS_ECORRUPT, "bad summary levels in %s", path);
        }
        se->levels = (unsigned)mask;
        se->retired = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "retired"));
    }
    cJSON_Delete(o); return HS_OK;
}
static int rm_entry(const char *path, const struct stat *st, int flag, struct FTW *f) { (void)st; (void)flag; (void)f; return remove(path); }
static int remove_tree(const char *path) { return nftw(path, rm_entry, 16, FTW_DEPTH | FTW_PHYS); }
static int load_datasets(hs_store *s)
{
    char path[PATH_CAP]; uint32_t before = s->next_sid;
    pathf(path, sizeof(path), "%s/datasets", s->root);
    DIR *dir = opendir(path);
    if (!dir) return fail(s, HS_EIO, "open %s: %s", path, strerror(errno));
    int r = HS_OK; struct dirent *e;
    while (!r && (e = readdir(dir))) {
        if (strlen(e->d_name) == 40 && !strcmp(e->d_name + 32, ".deleted")) {   /* a deletion cut short: finish it */
            char gone[PATH_CAP];
            if (!pathf(gone, sizeof(gone), "%s/%s", path, e->d_name)) remove_tree(gone);
        } else if (!hex_id(e->d_name, NULL)) r = load_manifest(s, e->d_name);
    }
    closedir(dir);
    if (!r && s->next_sid != before) r = save_store(s);
    return r;
}

/* ---- segments (one implementation for every tier) ---- */
static void ent_put(uint8_t *p, const struct ent *e)
{
    put32(p, e->sid); put32(p + 4, e->count); put64(p + 8, e->off); put32(p + 16, e->len);
    put32(p + 20, e->last_epoch); put64(p + 24, (uint64_t)e->min_ms); put64(p + 32, (uint64_t)e->max_ms); put64(p + 40, e->last_seq);
}
static void ent_get(const uint8_t *p, struct ent *e)
{
    e->sid = get32(p); e->count = get32(p + 4); e->off = get64(p + 8); e->len = get32(p + 16); e->last_epoch = get32(p + 20);
    e->min_ms = (int64_t)get64(p + 24); e->max_ms = (int64_t)get64(p + 32); e->last_seq = get64(p + 40);
}
static int blk_header(const uint8_t *h, unsigned rs, struct ent *e, uint32_t *payload_crc)
{
    if (get32(h) != MAG_BLK || get16(h + 4) != FORMAT || get16(h + 6) != BLK_HDR || get32(h + 56) != crc(h, 56)) return -1;
    uint32_t count = get32(h + 12), plen = get32(h + 48);
    if (!count || count > (UINT32_MAX - BLK_HDR) / rs || plen != count * rs) return -1;
    e->sid = get32(h + 8); e->count = count; e->len = BLK_HDR + plen;
    e->min_ms = (int64_t)get64(h + 16); e->max_ms = (int64_t)get64(h + 24);
    e->last_epoch = get32(h + 32); e->last_seq = get64(h + 40); *payload_crc = get32(h + 52);
    return 0;
}
static int block_ok(const uint8_t *b, const struct ent *e, unsigned rs)
{
    struct ent h; uint32_t pcrc;
    return !blk_header(b, rs, &h, &pcrc) && h.sid == e->sid && h.count == e->count && h.len == e->len &&
           crc(b + BLK_HDR, e->len - BLK_HDR) == pcrc;
}
static int seg_add_ent(seg *g, const struct ent *e)
{
    void *q = grow(g->ents, &g->cap, g->n + 1, sizeof(*g->ents));
    if (!q) return HS_ENOMEM;
    g->ents = q; g->ents[g->n++] = *e;
    if (g->n == 1 || e->min_ms < g->min_ms) g->min_ms = e->min_ms;
    if (g->n == 1 || e->max_ms > g->max_ms) g->max_ms = e->max_ms;
    return HS_OK;
}
static void note_ent(hs_store *s, int tier, const struct ent *e)
{
    series *se = by_sid(s, e->sid);
    if (!se) return;
    if (tier == T_RAW) id_set(&se->mat, e->last_epoch, e->last_seq);
    id_set(&se->wr[tier], e->last_epoch, e->last_seq); id_set(&se->dur[tier], e->last_epoch, e->last_seq);
    if (tier >= T_S10 && tier <= T_D1 && e->max_ms + level_ms[tier] > se->closed_end[tier]) se->closed_end[tier] = e->max_ms + level_ms[tier];
}
static int seg_cmp(const void *a, const void *b)
{
    const seg *x = a, *y = b;
    return x->win != y->win ? (x->win < y->win ? -1 : 1) : (x->nn > y->nn) - (x->nn < y->nn);
}
static int seg_path(hs_store *s, size_t di, int tier, int64_t win, unsigned nn, char *path, size_t cap, int dir_only)
{
    int y; unsigned m, d; civil_from_days(win, &y, &m, &d);
    int bad = dir_only ? pathf(path, cap, "%s/%s/%04d/%02u", s->ds[di].dir, tier_dir[tier], y, m)
                       : pathf(path, cap, "%s/%s/%04d/%02u/%04d%02u%02u-%02u.hseg", s->ds[di].dir, tier_dir[tier], y, m, y, m, d, nn);
    return bad ? HS_EINVAL : HS_OK;
}
static void idx_path(const char *path, char *out, size_t cap)
{
    pathf(out, cap, "%s", path); size_t n = strlen(out);
    if (n > 5) memcpy(out + n - 5, ".hidx", 5);
}
static int load_index(hs_store *s, int tier, seg *g, const char *ipath, uint64_t data_size)
{
    uint8_t *b; size_t n;
    int r = read_file(ipath, &b, &n, FILE_MAX);
    if (r) return r;
    int bad = n < IDX_HDR || get32(b) != MAG_IDX || get16(b + 4) != FORMAT || get16(b + 6) != IDX_HDR ||
              get32(b + 44) != crc(b, 44) || get64(b + 16) != data_size;
    uint32_t count = bad ? 0 : get32(b + 8);
    if (!bad && (n != IDX_HDR + (uint64_t)count * IDX_ENT || get32(b + 40) != crc(b + IDX_HDR, n - IDX_HDR))) bad = 1;
    /* A sealed segment never grows. Reserve exactly the validated entry count. */
    if (!bad && count) {
        g->ents = malloc((size_t)count * sizeof(*g->ents));
        if (!g->ents) { free(b); return HS_ENOMEM; }
        g->cap = count;
    }
    for (uint32_t i = 0; !bad && i < count; i++) {
        struct ent e; ent_get(b + IDX_HDR + (size_t)i * IDX_ENT, &e);
        if (e.off < SEG_HDR || e.off > data_size || e.len > data_size - e.off || seg_add_ent(g, &e)) bad = 1;
    }
    free(b);
    if (bad) {
        free(g->ents); g->ents = NULL; g->n = g->cap = 0;
        return HS_ECORRUPT;
    }
    for (size_t i = 0; i < g->n; i++) note_ent(s, tier, &g->ents[i]);
    g->sealed = 1; g->idx_size = n;
    return 0;
}
static int seg_header_ok(const uint8_t *h, const dset *d, int tier, int64_t win)
{
    return get32(h) == MAG_SEG && get16(h + 4) == FORMAT && get16(h + 6) == SEG_HDR && !memcmp(h + 8, d->bin, 16) &&
           (int64_t)(int32_t)get32(h + 24) == win && get16(h + 28) == tier && get16(h + 30) == rec_size[tier] && get32(h + 36) == crc(h, 36);
}
static int scan_active(hs_store *s, size_t di, int tier, seg *g)
{
    int fd = open(g->path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return fail(s, HS_EIO, "open %s: %s", g->path, strerror(errno));
    uint8_t h[BLK_HDR], *payload = NULL; size_t cap = 0; int r = HS_OK; unsigned rs = rec_size[tier];
    uint64_t off = SEG_HDR;
    if (pread_full(fd, h, SEG_HDR, 0) != (ssize_t)SEG_HDR || !seg_header_ok(h, &s->ds[di], tier, g->win)) off = 0;
    while (off && off < g->size) {
        struct ent e; uint32_t pcrc;
        if (pread_full(fd, h, BLK_HDR, off) != (ssize_t)BLK_HDR || blk_header(h, rs, &e, &pcrc) || off + e.len > g->size) break;
        void *q = grow(payload, &cap, e.len, 1);
        if (!q) { r = HS_ENOMEM; break; }
        payload = q;
        size_t plen = e.len - BLK_HDR;
        if (pread_full(fd, payload, plen, off + BLK_HDR) != (ssize_t)plen || crc(payload, plen) != pcrc) break;
        e.off = off;
        if ((r = seg_add_ent(g, &e))) break;
        note_ent(s, tier, &e); off += e.len;
    }
    if (!r && off < g->size && (r = quarantine_tail(s, fd, g->path, off, g->size)) == HS_OK) g->size = off;
    free(payload); close(fd);
    return r;
}
static int load_segment(hs_store *s, size_t di, int tier, const char *path, int64_t win, unsigned nn)
{
    dset *d = &s->ds[di];
    void *q = grow(d->segs[tier], &d->capseg[tier], d->nseg[tier] + 1, sizeof(seg));
    if (!q) return HS_ENOMEM;
    d->segs[tier] = q; seg *g = &d->segs[tier][d->nseg[tier]]; memset(g, 0, sizeof(*g));
    pathf(g->path, sizeof(g->path), "%s", path); g->win = win; g->nn = nn;
    g->size = file_size(path); g->min_ms = g->max_ms = win * DAY_MS;
    char ipath[PATH_CAP]; idx_path(path, ipath, sizeof(ipath));
    int r;
    if (access(ipath, F_OK) == 0) {
        r = load_index(s, tier, g, ipath, g->size);
        if (r == HS_ENOMEM) return r;  /* low memory does not invalidate the on-disk index */
        if (r) { unlink(ipath); fsync_parent(ipath); }
    }
    if (!g->sealed) {
        if (g->size < SEG_HDR) { s->quarantined += g->size; char bad[PATH_CAP + 8]; pathf(bad, sizeof(bad), "%s.bad", path); rename(path, bad); return HS_OK; }
        if ((r = scan_active(s, di, tier, g))) { free(g->ents); return r; }
        if (g->size < SEG_HDR) { free(g->ents); unlink(path); fsync_parent(path); return HS_OK; } /* content kept in .q0 */
    }
    s->tier_bytes[tier] += g->size + g->idx_size;
    if (win > d->max_win[tier]) d->max_win[tier] = win;
    d->nseg[tier]++; return HS_OK;
}
static int two_digits(const char *t, unsigned *v)
{
    if (t[0] < '0' || t[0] > '9' || t[1] < '0' || t[1] > '9') return -1;
    *v = (unsigned)(t[0] - '0') * 10 + (unsigned)(t[1] - '0'); return 0;
}
static int scan_tier(hs_store *s, size_t di, int tier)
{
    char base[PATH_CAP], ydir[PATH_CAP], mdir[PATH_CAP], file[PATH_CAP];
    pathf(base, sizeof(base), "%s/%s", s->ds[di].dir, tier_dir[tier]);
    DIR *yd = opendir(base);
    if (!yd) return errno == ENOENT ? HS_OK : fail(s, HS_EIO, "open %s: %s", base, strerror(errno));
    struct dirent *ye; int r = HS_OK;
    while (!r && (ye = readdir(yd))) {
        if (strlen(ye->d_name) != 4 || ye->d_name[0] == '.' || pathf(ydir, sizeof(ydir), "%s/%s", base, ye->d_name)) continue;
        DIR *md = opendir(ydir); struct dirent *me;
        while (!r && md && (me = readdir(md))) {
            if (strlen(me->d_name) != 2 || me->d_name[0] == '.' || pathf(mdir, sizeof(mdir), "%s/%s", ydir, me->d_name)) continue;
            DIR *fd = opendir(mdir); struct dirent *fe;
            while (!r && fd && (fe = readdir(fd))) {
                const char *n = fe->d_name; unsigned yh, yl, m, d, nn;
                if (strlen(n) != 16 || strcmp(n + 11, ".hseg") || n[8] != '-' || two_digits(n, &yh) || two_digits(n + 2, &yl) ||
                    two_digits(n + 4, &m) || two_digits(n + 6, &d) || two_digits(n + 9, &nn) || !m || m > 12 || !d || d > 31 ||
                    pathf(file, sizeof(file), "%s/%s", mdir, n)) continue;
                r = load_segment(s, di, tier, file, days_from_civil((int)(yh * 100 + yl), m, d), nn);
            }
            if (fd) closedir(fd);
        }
        if (md) closedir(md);
    }
    closedir(yd);
    if (!r && s->ds[di].nseg[tier] > 1) qsort(s->ds[di].segs[tier], s->ds[di].nseg[tier], sizeof(seg), seg_cmp);
    return r;
}
static int scan_all(hs_store *s)
{
    int r = HS_OK;
    for (size_t di = 0; !r && di < s->nds; di++)
        for (int t = 0; !r && t < TIERS; t++) r = scan_tier(s, di, t);
    return r;
}
static int create_seg(hs_store *s, size_t di, int tier, int64_t win, unsigned nn, size_t *out)
{
    char dir[PATH_CAP], path[PATH_CAP]; uint8_t h[SEG_HDR] = {0};
    if (nn > 99) return fail(s, HS_EFULL, "too many segments for one window");
    if (seg_path(s, di, tier, win, nn, dir, sizeof(dir), 1) || seg_path(s, di, tier, win, nn, path, sizeof(path), 0)) return HS_EINVAL;
    put32(h, MAG_SEG); put16(h + 4, FORMAT); put16(h + 6, SEG_HDR); memcpy(h + 8, s->ds[di].bin, 16);
    put32(h + 24, (uint32_t)(int32_t)win); put16(h + 28, (uint16_t)tier); put16(h + 30, (uint16_t)rec_size[tier]); put32(h + 36, crc(h, 36));
    if (mkdirs(dir)) return fail(s, HS_EIO, "mkdir %s: %s", dir, strerror(errno));
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return fail(s, HS_EIO, "create %s: %s", path, strerror(errno));
    int bad = write_all(fd, h, SEG_HDR) || fsync(fd);
    if (close(fd)) bad = 1;
    if (bad || fsync_parent(path)) { unlink(path); return fail(s, HS_EIO, "create %s: %s", path, strerror(errno)); }
    dset *d = &s->ds[di];
    void *q = grow(d->segs[tier], &d->capseg[tier], d->nseg[tier] + 1, sizeof(seg));
    if (!q) return HS_ENOMEM;
    d->segs[tier] = q; seg *g = &d->segs[tier][d->nseg[tier]++]; memset(g, 0, sizeof(*g));
    pathf(g->path, sizeof(g->path), "%s", path); g->win = win; g->nn = nn; g->size = SEG_HDR;
    g->min_ms = g->max_ms = win * DAY_MS;
    s->tier_bytes[tier] += SEG_HDR;
    if (win > d->max_win[tier]) d->max_win[tier] = win;
    qsort(d->segs[tier], d->nseg[tier], sizeof(seg), seg_cmp);
    *out = d->nseg[tier] - 1;
    for (size_t k = 0; k < d->nseg[tier]; k++) if (d->segs[tier][k].win == win && d->segs[tier][k].nn == nn) *out = k;
    return HS_OK;
}
static int seal_seg(hs_store *s, size_t di, int tier, size_t k)
{
    seg *g = &s->ds[di].segs[tier][k];
    if (fsync_path(g->path, 0)) return fail(s, HS_EIO, "fsync %s: %s", g->path, strerror(errno));
    size_t len = IDX_HDR + g->n * IDX_ENT; uint8_t *b = calloc(1, len);
    if (!b) return HS_ENOMEM;
    for (size_t i = 0; i < g->n; i++) ent_put(b + IDX_HDR + i * IDX_ENT, &g->ents[i]);
    put32(b, MAG_IDX); put16(b + 4, FORMAT); put16(b + 6, IDX_HDR); put32(b + 8, (uint32_t)g->n);
    put64(b + 16, g->size); put64(b + 24, (uint64_t)g->min_ms); put64(b + 32, (uint64_t)g->max_ms);
    put32(b + 40, crc(b + IDX_HDR, g->n * IDX_ENT)); put32(b + 44, crc(b, 44));
    char ipath[PATH_CAP]; idx_path(g->path, ipath, sizeof(ipath));
    int bad = atomic_write(ipath, b, len); free(b);
    if (bad) return fail(s, HS_EIO, "write %s: %s", ipath, strerror(errno));
    g->sealed = 1; g->dirty = 0; g->idx_size = len; s->tier_bytes[tier] += len;
    if (g->n && g->n < g->cap) {
        struct ent *p = realloc(g->ents, g->n * sizeof(*p));
        if (p) { g->ents = p; g->cap = g->n; }
    }
    return HS_OK;
}
static int active_seg(hs_store *s, size_t di, int tier, int64_t win, size_t need, size_t *out)
{
    dset *d = &s->ds[di]; size_t best = SIZE_MAX; unsigned nn = 0; int any = 0;
    for (size_t k = 0; k < d->nseg[tier]; k++) {
        seg *g = &d->segs[tier][k];
        if (g->win != win) continue;
        if (!any || g->nn >= nn) { nn = g->nn; any = 1; }
        if (!g->sealed) best = k;
    }
    if (best != SIZE_MAX && d->segs[tier][best].size > SEG_HDR && d->segs[tier][best].size + need > s->cfg.raw_segment_bytes) {
        int r = seal_seg(s, di, tier, best);
        if (r) return r;
        best = SIZE_MAX;
    }
    if (best != SIZE_MAX) { *out = best; return HS_OK; }
    return create_seg(s, di, tier, win, any ? nn + 1 : 0, out);
}
static int write_block(hs_store *s, size_t i, int tier, const uint8_t *data, size_t n)
{
    series *se = &s->ser[i]; unsigned rs = rec_size[tier]; size_t plen = n * rs, k = 0;
    struct ent e = {.sid = se->sid, .count = (uint32_t)n, .len = (uint32_t)(BLK_HDR + plen)};
    ident top = {0};
    e.min_ms = e.max_ms = rec_time(tier, data);
    for (size_t j = 0; j < n; j++) {
        const uint8_t *p = data + j * rs; int64_t t = rec_time(tier, p); uint32_t ep; uint64_t sq;
        if (t < e.min_ms) e.min_ms = t;
        if (t > e.max_ms) e.max_ms = t;
        rec_ident(tier, p, &ep, &sq); id_set(&top, ep, sq);
    }
    e.last_epoch = top.e; e.last_seq = top.s;  /* highest identity in the block */
    int r = active_seg(s, se->ds, tier, win_of(tier, e.min_ms), e.len, &k);
    if (r) return r;
    seg *g = &s->ds[se->ds].segs[tier][k];
    uint8_t h[BLK_HDR] = {0};
    put32(h, MAG_BLK); put16(h + 4, FORMAT); put16(h + 6, BLK_HDR); put32(h + 8, e.sid); put32(h + 12, e.count);
    put64(h + 16, (uint64_t)e.min_ms); put64(h + 24, (uint64_t)e.max_ms); put32(h + 32, e.last_epoch);
    put64(h + 40, e.last_seq); put32(h + 48, (uint32_t)plen); put32(h + 52, crc(data, plen)); put32(h + 56, crc(h, 56));
    int fd = open(g->path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return fail(s, HS_EIO, "open %s: %s", g->path, strerror(errno));
    if (pwrite_all(fd, h, BLK_HDR, g->size) || pwrite_all(fd, data, plen, g->size + BLK_HDR)) {
        int saved = errno;
        if (ftruncate(fd, (off_t)g->size)) saved = errno;
        close(fd); return fail(s, HS_EIO, "write %s: %s", g->path, strerror(saved));
    }
    close(fd);
    e.off = g->size;
    if ((r = seg_add_ent(g, &e))) return r;
    g->size += e.len; g->dirty = 1; s->tier_bytes[tier] += e.len;
    id_set(&se->wr[tier], top.e, top.s);
    return HS_OK;
}
/* Writes all but the newest `keep` buffered records, one block per window. */
static int flush_series(hs_store *s, size_t i, int tier, size_t keep)
{
    series *se = &s->ser[i]; unsigned rs = rec_size[tier];
    if (se->buf_n[tier] <= keep) return HS_OK;
    size_t upto = se->buf_n[tier] - keep, start = 0; int r = HS_OK; uint8_t *b = se->buf[tier];
    while (start < upto) {
        int64_t win = win_of(tier, rec_time(tier, b + start * rs)); size_t end = start + 1;
        while (end < upto && win_of(tier, rec_time(tier, b + end * rs)) == win) end++;
        if ((r = write_block(s, i, tier, b + start * rs, end - start))) break;
        start = end;
    }
    memmove(b, b + start * rs, (se->buf_n[tier] - start) * rs);
    se->buf_n[tier] -= start;
    if (r) s->fault = 1;
    return r;
}
static int buf_add(hs_store *s, size_t i, int tier, const uint8_t *rec)
{
    series *se = &s->ser[i]; unsigned rs = rec_size[tier];
    void *q = grow(se->buf[tier], &se->buf_cap[tier], (se->buf_n[tier] + 1) * rs, 1);
    if (!q) return HS_ENOMEM;
    se->buf[tier] = q;
    int change = se->buf_n[tier] && win_of(tier, rec_time(tier, se->buf[tier] + (se->buf_n[tier] - 1) * rs)) != win_of(tier, rec_time(tier, rec));
    memcpy(se->buf[tier] + se->buf_n[tier]++ * rs, rec, rs);
    if (change) return flush_series(s, i, tier, 1);
    if (se->buf_n[tier] * rs >= s->cfg.block_bytes) return flush_series(s, i, tier, 0);
    return HS_OK;
}

/* ---- buckets (docs/91 §5.1) ---- */
void hs_bucket_init(hs_bucket *b, int64_t start_ms, int64_t width_ms, int level)
{
    memset(b, 0, sizeof(*b)); b->start_ms = start_ms; b->width_ms = width_ms; b->level = level;
}
void hs_bucket_add(hs_bucket *b, const hs_sample *x)
{
    if (!b->count) b->first_quality = x->quality;
    b->count++; b->last_quality = x->quality;
    if (x->quality == PC_VALUE_GOOD) b->good++;
    else if (x->quality == PC_VALUE_BAD) b->bad++;
    else if (x->quality == PC_VALUE_STALE) b->stale++;
    else b->uncertain++;
    b->t_last = x->observed_ms; b->last_epoch = x->epoch; b->last_seq = x->seq;
    if (x->quality != PC_VALUE_GOOD || !x->has_value) return;
    if (!isfinite(x->value)) { b->flags |= HS_BF_NONFINITE; return; }
    hs_point p = {x->value, x->observed_ms, x->epoch, x->seq}; double v = x->value;
    if (!b->nval) { b->first = b->min = b->max = b->last = p; b->mean = v; b->m2 = 0; b->nval = 1; return; }
    b->nval++;
    double d = v - b->mean; b->mean += d / b->nval; b->m2 += d * (v - b->mean);
    if (v < b->min.value) b->min = p;
    if (v > b->max.value) b->max = p;
    b->tv += fabs(v - b->last.value); b->transitions += v != b->last.value; b->last = p;
}
void hs_bucket_merge(hs_bucket *a, const hs_bucket *b)
{
    if (!b->count) return;
    if (!a->count) {
        int64_t start = a->start_ms, width = a->width_ms; int level = a->level; uint16_t flags = a->flags;
        *a = *b; a->start_ms = start; a->width_ms = width; a->level = level; a->flags |= flags;
        return;
    }
    a->count += b->count; a->good += b->good; a->bad += b->bad; a->stale += b->stale; a->uncertain += b->uncertain;
    a->last_quality = b->last_quality; a->flags |= b->flags; a->transitions += b->transitions;
    a->t_last = b->t_last; a->last_epoch = b->last_epoch; a->last_seq = b->last_seq;
    if (!b->nval) return;
    if (!a->nval) { a->nval = b->nval; a->mean = b->mean; a->m2 = b->m2; a->tv = b->tv; a->first = b->first; a->min = b->min; a->max = b->max; a->last = b->last; return; }
    double n = (double)a->nval + b->nval, d = b->mean - a->mean;   /* Chan et al. pairwise update */
    a->m2 += b->m2 + d * d * a->nval * b->nval / n; a->mean += d * b->nval / n; a->nval += b->nval;
    a->tv += b->tv + fabs(b->first.value - a->last.value); a->transitions += b->first.value != a->last.value;
    if (b->min.value < a->min.value) a->min = b->min;
    if (b->max.value > a->max.value) a->max = b->max;
    a->last = b->last;
}
static int point_before(const hs_point *x, const hs_point *y)
{
    return x->t_ms != y->t_ms ? x->t_ms < y->t_ms : newer(y->epoch, y->seq, x->epoch, x->seq);
}
int hs_bucket_vertices(const hs_bucket *b, hs_point out[4])
{
    if (!b->nval) return 0;
    hs_point p[4] = {b->first, b->min, b->max, b->last}; int n = 0;
    for (int i = 1; i < 4; i++) for (int j = i; j > 0 && point_before(&p[j], &p[j - 1]); j--) { hs_point t = p[j]; p[j] = p[j - 1]; p[j - 1] = t; }
    for (int i = 0; i < 4; i++) if (!n || p[i].epoch != out[n - 1].epoch || p[i].seq != out[n - 1].seq) out[n++] = p[i];
    return n;
}

/* ---- rollup ---- */
static int emit_qi(hs_store *s, size_t i, unsigned kind, int64_t a, int64_t b, uint32_t e, uint64_t q)
{
    series *se = &s->ser[i];
    if (!id_newer(e, q, &se->dur[T_Q])) return HS_OK;  /* regenerated interval already on disk */
    hs_interval iv = {a, b, kind, e, q}; uint8_t rec[QI_BYTES]; put_qi(rec, &iv);
    return buf_add(s, i, T_Q, rec);
}
static int feed_level(hs_store *s, size_t i, int t, const hs_bucket *child);
static int emit_bucket(hs_store *s, size_t i, int t)
{
    series *se = &s->ser[i]; hs_bucket b = se->open[t]; uint8_t rec[BUCKET_BYTES];
    se->has_open[t] = 0; se->closed_end[t] = b.start_ms + b.width_ms;
    if (!id_newer(b.last_epoch, b.last_seq, &se->dur[t])) return HS_OK;  /* already durable and already fed upward */
    put_bucket(rec, &b);
    int r = buf_add(s, i, t, rec), up = next_level(se, t);
    if (up) { int f = feed_level(s, i, up, &b); if (!r) r = f; }
    return r;
}
static int feed_level(hs_store *s, size_t i, int t, const hs_bucket *child)
{
    series *se = &s->ser[i];
    if (!id_newer(child->last_epoch, child->last_seq, &se->dur[t])) return HS_OK;
    int64_t start = floor_to(child->start_ms, level_ms[t]), floor_ok = se->has_open[t] ? se->open[t].start_ms : se->closed_end[t];
    if (start < floor_ok) { s->late++; return emit_qi(s, i, HS_QI_LATE, child->start_ms, child->start_ms + child->width_ms, child->last_epoch, child->last_seq); }
    int r = HS_OK;
    if (se->has_open[t] && start > se->open[t].start_ms) r = emit_bucket(s, i, t);
    if (!se->has_open[t]) { hs_bucket_init(&se->open[t], start, level_ms[t], t); se->has_open[t] = 1; }
    hs_bucket_merge(&se->open[t], child);
    return r;
}
static int rollup_sample(hs_store *s, size_t i, const hs_sample *x)
{
    series *se = &s->ser[i]; int r = HS_OK, l0 = first_level(se);
    if (se->has_prev) {
        if (x->epoch != se->prev_epoch) r = emit_qi(s, i, HS_QI_EPOCH, se->prev_t, x->observed_ms, x->epoch, x->seq);
        else if (se->max_gap_ms > 0 && x->observed_ms - se->prev_t > se->max_gap_ms) r = emit_qi(s, i, HS_QI_GAP, se->prev_t, x->observed_ms, x->epoch, x->seq);
    }
    int64_t start = floor_to(x->observed_ms, level_ms[l0]), floor_ok = se->has_open[l0] ? se->open[l0].start_ms : se->closed_end[l0];
    if (start < floor_ok) {  /* clock went back or the bucket closed already: raw keeps it, summaries do not */
        s->late++; int q = emit_qi(s, i, HS_QI_LATE, x->observed_ms, x->observed_ms, x->epoch, x->seq);
        return r ? r : q;
    }
    se->has_prev = 1; se->prev_t = x->observed_ms; se->prev_epoch = x->epoch;
    if (!id_newer(x->epoch, x->seq, &se->dur[l0])) return r;  /* already inside durable buckets */
    if (se->has_open[l0] && start > se->open[l0].start_ms) { int e = emit_bucket(s, i, l0); if (!r) r = e; }
    if (!se->has_open[l0]) { hs_bucket_init(&se->open[l0], start, level_ms[l0], l0); se->has_open[l0] = 1; }
    hs_bucket_add(&se->open[l0], x);
    return r;
}
static int close_due(hs_store *s, long long now)
{
    int r = HS_OK;
    for (size_t i = 0; i < s->nser; i++)
        for (int t = T_S10; t <= T_D1; t++) {
            series *se = &s->ser[i];
            if (se->has_open[t] && se->open[t].start_ms + se->open[t].width_ms <= now - (long long)s->cfg.close_grace_ms) {
                int e = emit_bucket(s, i, t);
                if (!r) r = e;
            }
        }
    return r;
}
static void latest_update(series *se, const hs_sample *x)
{
    hs_latest_info *l = &se->latest;
    if (!l->has_observed || newer(x->epoch, x->seq, l->observed.epoch, l->observed.seq)) {
        l->observed = *x; l->has_observed = 1;
    }
    if (x->quality == PC_VALUE_GOOD && x->has_value &&
        (!l->has_good || newer(x->epoch, x->seq, l->good.epoch, l->good.seq))) {
        l->good = *x; l->has_good = 1;
    }
}
static int apply_sample(hs_store *s, const hs_sample *x, const struct pending_sample *pending)
{
    series *se = by_sid(s, x->sid);
    if (!se) return HS_OK;
    size_t i = (size_t)(se - s->ser); uint8_t rec[SAMPLE_BYTES];
    put_sample(rec, x);
    int r = buf_add(s, i, T_RAW, rec);
    id_set(&se->mat, x->epoch, x->seq); latest_update(se, x);
    if (pending && pending->follows_gap) {
        int q = emit_qi(s, i, HS_QI_DROPPED, pending->gap_start, pending->gap_end, x->epoch, x->seq);
        if (!r) r = q;
    }
    int q = rollup_sample(s, i, x);
    return r ? r : q;
}

/* ---- reading ---- */
typedef int (*rec_cb)(void *ctx, const uint8_t *rec);
/* Visits records of blocks overlapping [a,b) whose highest identity is newer than `after`. */
static int scan_records(hs_store *s, const series *se, int tier, int64_t a, int64_t b, const ident *after,
                        rec_cb cb, void *ctx, uint64_t *count)
{
    const dset *d = &s->ds[se->ds]; unsigned rs = rec_size[tier]; uint8_t *blk = NULL; size_t cap = 0; int rc = HS_OK;
    for (size_t k = 0; k < d->nseg[tier]; k++) {
        const seg *g = &d->segs[tier][k]; int fd = -1;
        if (!g->n || g->max_ms < a || g->min_ms >= b) continue;
        for (size_t i = 0; i < g->n; i++) {
            const struct ent *e = &g->ents[i];
            if (e->sid != se->sid || e->max_ms < a || e->min_ms >= b) continue;
            if (after && !id_newer(e->last_epoch, e->last_seq, after)) continue;
            if (fd < 0 && (fd = open(g->path, O_RDONLY | O_CLOEXEC)) < 0) { rc = fail(s, HS_EIO, "open %s: %s", g->path, strerror(errno)); break; }
            void *q = grow(blk, &cap, e->len, 1);
            if (!q) { close(fd); free(blk); return HS_ENOMEM; }
            blk = q;
            if (pread_full(fd, blk, e->len, e->off) != (ssize_t)e->len || !block_ok(blk, e, rs)) {
                s->corrupt_blocks++; rc = fail(s, HS_ECORRUPT, "damaged block in %s at %" PRIu64, g->path, e->off); continue;
            }
            if (count) *count += e->count;
            for (uint32_t j = 0; j < e->count; j++)
                if (cb(ctx, blk + BLK_HDR + (size_t)j * rs)) { close(fd); free(blk); return HS_ESTOP; }
        }
        if (fd >= 0) close(fd);
    }
    free(blk);
    return rc;
}
static int restore_latest_record(void *ctx, const uint8_t *rec)
{
    hs_sample x;
    get_sample(rec, &x);
    latest_update(ctx, &x);
    return 0;
}
static int scan_buffer(const series *se, int tier, rec_cb cb, void *ctx)
{
    for (size_t j = 0; j < se->buf_n[tier]; j++) if (cb(ctx, se->buf[tier] + j * rec_size[tier])) return HS_ESTOP;
    return HS_OK;
}
struct sample_list { hs_sample *v; size_t n, cap; int64_t a, b; const ident *after; int err; };
static int collect_sample(void *p, const uint8_t *rec)
{
    struct sample_list *l = p; hs_sample x; get_sample(rec, &x);
    if (x.observed_ms < l->a || x.observed_ms >= l->b || (l->after && !id_newer(x.epoch, x.seq, l->after))) return 0;
    void *q = grow(l->v, &l->cap, l->n + 1, sizeof(*l->v));
    if (!q) { l->err = 1; return 1; }
    l->v = q; l->v[l->n++] = x;
    return 0;
}
static int sample_cmp(const void *a, const void *b)
{
    const hs_sample *x = a, *y = b;
    return newer(x->epoch, x->seq, y->epoch, y->seq) - newer(y->epoch, y->seq, x->epoch, x->seq);
}
/* Committed samples in [a,b) newer than `after`, in identity order. */
static int load_samples(hs_store *s, const series *se, int64_t a, int64_t b, const ident *after, struct sample_list *l, uint64_t *count)
{
    memset(l, 0, sizeof(*l)); l->a = a; l->b = b; l->after = after;
    int r = scan_records(s, se, T_RAW, a, b, after, collect_sample, l, count);
    if (!l->err) scan_buffer(se, T_RAW, collect_sample, l);
    if (count) *count += se->buf_n[T_RAW];
    if (l->err) { free(l->v); l->v = NULL; l->n = 0; return HS_ENOMEM; }
    if (l->n > 1) qsort(l->v, l->n, sizeof(*l->v), sample_cmp);
    return r == HS_ESTOP ? HS_OK : r;
}
struct bucket_list { hs_bucket *v; size_t n, cap; int tier; int64_t a, b; const ident *after; int err; };
static int collect_bucket(void *p, const uint8_t *rec)
{
    struct bucket_list *l = p; hs_bucket x; get_bucket(rec, l->tier, &x);
    if (x.start_ms < l->a || x.start_ms >= l->b || (l->after && !id_newer(x.last_epoch, x.last_seq, l->after))) return 0;
    void *q = grow(l->v, &l->cap, l->n + 1, sizeof(*l->v));
    if (!q) { l->err = 1; return 1; }
    l->v = q; l->v[l->n++] = x;
    return 0;
}
static int bucket_cmp(const void *a, const void *b)
{
    const hs_bucket *x = a, *y = b;
    return x->start_ms != y->start_ms ? (x->start_ms < y->start_ms ? -1 : 1) :
           newer(x->last_epoch, x->last_seq, y->last_epoch, y->last_seq) - newer(y->last_epoch, y->last_seq, x->last_epoch, x->last_seq);
}
/* Buckets of one level starting in [a,b): on disk, buffered and (optionally) the open one. */
static int load_buckets(hs_store *s, const series *se, int tier, int64_t a, int64_t b, const ident *after, int with_open,
                        struct bucket_list *l, uint64_t *count)
{
    memset(l, 0, sizeof(*l)); l->tier = tier; l->a = a; l->b = b; l->after = after;
    int r = scan_records(s, se, tier, a, b, after, collect_bucket, l, count);
    if (!l->err) scan_buffer(se, tier, collect_bucket, l);
    if (!l->err && with_open && se->has_open[tier] && se->open[tier].start_ms >= a && se->open[tier].start_ms < b) {
        void *q = grow(l->v, &l->cap, l->n + 1, sizeof(*l->v));
        if (!q) l->err = 1;
        else { l->v = q; l->v[l->n] = se->open[tier]; l->v[l->n++].flags |= HS_BF_PROVISIONAL; }
    }
    if (count) *count += se->buf_n[tier];
    if (l->err) { free(l->v); l->v = NULL; l->n = 0; return HS_ENOMEM; }
    if (l->n > 1) qsort(l->v, l->n, sizeof(*l->v), bucket_cmp);
    return r == HS_ESTOP ? HS_OK : r;
}
static int last_bucket(hs_store *s, const series *se, int tier, hs_bucket *out)
{
    const dset *d = &s->ds[se->ds]; const seg *bg = NULL; const struct ent *be = NULL;
    for (size_t k = 0; k < d->nseg[tier]; k++)
        for (size_t i = 0; i < d->segs[tier][k].n; i++) {
            const struct ent *e = &d->segs[tier][k].ents[i];
            if (e->sid == se->sid && (!be || newer(e->last_epoch, e->last_seq, be->last_epoch, be->last_seq))) { bg = &d->segs[tier][k]; be = e; }
        }
    if (!be) return HS_ENOENT;
    uint8_t *blk = malloc(be->len); int fd = open(bg->path, O_RDONLY | O_CLOEXEC), r = HS_ECORRUPT;
    if (blk && fd >= 0 && pread_full(fd, blk, be->len, be->off) == (ssize_t)be->len && block_ok(blk, be, BUCKET_BYTES)) {
        for (uint32_t j = 0; j < be->count; j++) {
            hs_bucket x; get_bucket(blk + BLK_HDR + (size_t)j * BUCKET_BYTES, tier, &x);
            if (r || newer(x.last_epoch, x.last_seq, out->last_epoch, out->last_seq)) *out = x;
            r = HS_OK;
        }
    }
    if (fd >= 0) close(fd);
    free(blk);
    return r;
}
/* Top-down: every level first takes the finer closed buckets on disk it has not
 * absorbed yet, then the first level replays raw samples newer than its own
 * durable buckets. Open buckets are rebuilt; nothing is counted twice. */
static int regenerate(hs_store *s)
{
    for (size_t i = 0; i < s->nser; i++) {
        series *se = &s->ser[i]; int lv[TIERS], nl = 0, r = HS_OK;
        for (int t = T_S10; t <= T_D1; t++) if (se->levels >> t & 1) lv[nl++] = t;
        for (int j = nl - 1; j >= 1; j--) {
            struct bucket_list l;
            r = load_buckets(s, se, lv[j - 1], INT64_MIN, INT64_MAX, &se->dur[lv[j]], 0, &l, NULL);
            for (size_t k = 0; (r == HS_OK || r == HS_ECORRUPT) && k < l.n; k++) { int f = feed_level(s, i, lv[j], &l.v[k]); if (f) r = f; }
            free(l.v);
            if (r && r != HS_ECORRUPT) return r;
        }
        hs_bucket last;
        if (se->dur[lv[0]].has && last_bucket(s, se, lv[0], &last) == HS_OK) { se->has_prev = 1; se->prev_t = last.t_last; se->prev_epoch = last.last_epoch; }
        struct sample_list sl;
        r = load_samples(s, se, INT64_MIN, INT64_MAX, &se->dur[lv[0]], &sl, NULL);
        for (size_t k = 0; (r == HS_OK || r == HS_ECORRUPT) && k < sl.n; k++) { int f = rollup_sample(s, i, &sl.v[k]); if (f) r = f; }
        free(sl.v);
        if (r && r != HS_ECORRUPT) return r;
    }
    return HS_OK;
}

/* ---- WAL ----
 * Segments are filled with real zeros when created and then reused (docs/91 §9.3): a commit
 * rewrites data pages in place, so fdatasync changes no size or block map and costs no
 * file-system journal commit. A segment is named by the number of its first record; records
 * follow back to back with consecutive numbers, and every write ends with an empty header.
 * Recovery stops at an empty header or at a record numbered out of sequence, which is left
 * from the segment's previous use. One emptied segment is kept as the spare for rotation. */
#define WAL_SPARE "spare.wal"
static const uint8_t wal_zeros[65536];
static int zero_range(int fd, uint64_t from, uint64_t to)
{
    while (from < to) {
        size_t n = to - from < sizeof(wal_zeros) ? (size_t)(to - from) : sizeof(wal_zeros);
        if (pwrite_all(fd, wal_zeros, n, from)) return -1;
        from += n;
    }
    return 0;
}
static int all_zero(const uint8_t *p, size_t n) { while (n && !*p) { p++; n--; } return !n; }
static void wal_account(hs_store *s)
{
    char dir[PATH_CAP], path[PATH_CAP]; uint64_t n = 0; struct stat st;
    pathf(dir, sizeof(dir), "%s/wal", s->root);
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d));) {
        size_t l = strlen(e->d_name);
        if (l > 4 && !strcmp(e->d_name + l - 4, ".wal") && !pathf(path, sizeof(path), "%s/%s", dir, e->d_name) &&
            !stat(path, &st) && S_ISREG(st.st_mode)) n += (uint64_t)st.st_size;
    }
    if (d) closedir(d);
    s->wal_alloc = n;
}
static int wal_ready(hs_store *s, size_t len)
{
    size_t need = len + WAL_HDR;
    if (s->wal_fd >= 0 && s->wal_size + need <= s->wal_cap) return HS_OK;
    if (s->wal_fd >= 0) { close(s->wal_fd); s->wal_fd = -1; }
    char path[PATH_CAP], spare[PATH_CAP]; struct stat st;
    uint64_t want = s->cfg.wal_segment_bytes >= need ? s->cfg.wal_segment_bytes : (need + 4095) / 4096 * 4096;
    pathf(path, sizeof(path), "%s/wal/%016" PRIx64 ".wal", s->root, s->next_rec);
    pathf(spare, sizeof(spare), "%s/wal/" WAL_SPARE, s->root);
    if (stat(path, &st) && !stat(spare, &st) && (uint64_t)st.st_size >= want && (rename(spare, path) || fsync_parent(path)))
        return fail(s, HS_EIO, "reuse %s: %s", spare, strerror(errno));
    int fd;
    if (!stat(path, &st) && S_ISREG(st.st_mode) && (uint64_t)st.st_size >= want) {
        if ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0) return fail(s, HS_EIO, "open %s: %s", path, strerror(errno));
        want = (uint64_t)st.st_size;
    } else {
        if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) < 0) return fail(s, HS_EIO, "create %s: %s", path, strerror(errno));
        if (zero_range(fd, 0, want) || fsync(fd) || fsync_parent(path)) {
            int e = errno; close(fd); unlink(path); wal_account(s);
            return fail(s, HS_EIO, "create %s: %s", path, strerror(e));
        }
    }
    s->wal_fd = fd; s->wal_size = 0; s->wal_cap = want; s->wal_first = s->next_rec;
    wal_account(s);
    return HS_OK;
}
static int commit_pending(hs_store *s)
{
    if (!s->npend) return HS_OK;
    size_t plen = s->npend * SAMPLE_BYTES, len = WAL_HDR + plen;
    uint8_t *b = calloc(1, len + WAL_HDR);   /* the record, then the empty header that ends it */
    if (!b) return HS_ENOMEM;
    for (size_t i = 0; i < s->npend; i++) put_sample(b + WAL_HDR + i * SAMPLE_BYTES, &s->pend[i].sample);
    put32(b, MAG_WAL); put16(b + 4, FORMAT); put16(b + 6, 1); put64(b + 8, s->next_rec);
    put32(b + 16, (uint32_t)s->npend); put32(b + 20, (uint32_t)plen); put32(b + 24, crc(b + WAL_HDR, plen)); put32(b + 28, crc(b, 28));
    int r = wal_ready(s, len);
    if (!r && (pwrite_all(s->wal_fd, b, len + WAL_HDR, s->wal_size) || fdatasync(s->wal_fd))) {
        r = fail(s, HS_EIO, "wal write: %s", strerror(errno)); s->fault = 1;  /* checkpoint retries every 10 s */
        /* The retry writes the same place; clear what may have landed, or move to a new segment. */
        if (zero_range(s->wal_fd, s->wal_size, s->wal_size + len + WAL_HDR)) { close(s->wal_fd); s->wal_fd = -1; }
    }
    free(b);
    if (r) return r;
    s->wal_size += len; s->wal_syncs++; s->committed = s->next_rec++;
    for (size_t i = 0; i < s->npend; i++) { int a = apply_sample(s, &s->pend[i].sample, &s->pend[i]); if (!r) r = a; }
    s->npend = 0;
    return r;
}
/* A torn last write [off, end): copied aside to <segment>.q<off>, then zeroed in place so the
 * segment keeps its size and ends cleanly at off. */
static int wal_clear_tail(hs_store *s, const char *path, const uint8_t *b, size_t off, size_t end)
{
    char side[PATH_CAP];
    if (pathf(side, sizeof(side), "%s.q%zu", path, off)) return HS_EINVAL;
    int q = open(side, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (q < 0) return fail(s, HS_EIO, "quarantine %s: %s", side, strerror(errno));
    int bad = write_all(q, b + off, end - off) || fsync(q);
    if (close(q)) bad = 1;
    int fd = bad ? -1 : open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0 || zero_range(fd, off, end) || fdatasync(fd) || fsync_parent(path)) bad = 1;
    if (fd >= 0) close(fd);
    if (bad) return fail(s, HS_EIO, "clear %s at %zu: %s", path, off, strerror(errno));
    s->quarantined += end - off;
    return HS_OK;
}
static int name_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static int list_wal(hs_store *s, char ***names, size_t *count)
{
    char path[PATH_CAP]; size_t cap = 0; *names = NULL; *count = 0;
    pathf(path, sizeof(path), "%s/wal", s->root);
    DIR *dir = opendir(path);
    if (!dir) return fail(s, HS_EIO, "open %s: %s", path, strerror(errno));
    struct dirent *e; int r = HS_OK;
    while ((e = readdir(dir))) {
        const char *n = e->d_name;
        if (strlen(n) != 20 || strcmp(n + 16, ".wal") || strspn(n, "0123456789abcdef") != 16) continue;
        void *q = grow(*names, &cap, *count + 1, sizeof(char *));
        char *copy = strdup(n);
        if (!q || !copy) { free(copy); r = HS_ENOMEM; if (q) *names = q; break; }
        *names = q; (*names)[(*count)++] = copy;
    }
    closedir(dir);
    if (!r && *count > 1) qsort(*names, *count, sizeof(char *), name_cmp);
    return r;
}
static void free_names(char **names, size_t n) { for (size_t i = 0; i < n; i++) free(names[i]); free(names); }
static int replay_wal(hs_store *s)
{
    char **names; size_t count; int r = list_wal(s, &names, &count);
    for (size_t f = 0; !r && f < count; f++) {
        char path[PATH_CAP]; uint8_t *b; size_t n, off = 0; int stale = 0;
        uint64_t expect = strtoull(names[f], NULL, 16);
        pathf(path, sizeof(path), "%s/wal/%s", s->root, names[f]);
        if ((r = read_file(path, &b, &n, FILE_MAX))) { r = fail(s, r, "read %s", path); break; }
        while (off + WAL_HDR <= n) {
            const uint8_t *h = b + off;
            uint32_t cnt = get32(h + 16), plen = get32(h + 20);
            if (get32(h) != MAG_WAL || get16(h + 4) != FORMAT || get16(h + 6) != 1 || get32(h + 28) != crc(h, 28) ||
                plen != (uint64_t)cnt * SAMPLE_BYTES || off + WAL_HDR + plen > n || get32(h + 24) != crc(h + WAL_HDR, plen)) break;
            uint64_t rec = get64(h + 8);
            if (rec != expect) { stale = 1; break; }  /* left from the segment's previous use */
            if (rec >= s->next_rec) s->next_rec = rec + 1;
            if (rec > s->committed) s->committed = rec;
            for (uint32_t i = 0; !r && rec > s->materialized && i < cnt; i++) {
                hs_sample x; get_sample(h + WAL_HDR + (size_t)i * SAMPLE_BYTES, &x);
                series *se = by_sid(s, x.sid);
                if (!se) continue;
                struct pending_sample pending = {.follows_gap = se->in_gap, .gap_start = se->latest.gap_first_ms,
                                                 .gap_end = se->latest.gap_last_ms};
                se->in_gap = 0;
                if (id_newer(x.epoch, x.seq, &se->mat)) r = apply_sample(s, &x, &pending);
                else {
                    latest_update(se, &x);  /* the block can be newer than the latest checkpoint */
                    if (pending.follows_gap)
                        r = emit_qi(s, (size_t)(se - s->ser), HS_QI_DROPPED, pending.gap_start, pending.gap_end, x.epoch, x.seq);
                }
            }
            off += WAL_HDR + plen; expect = rec + 1;
        }
        int clean = stale || all_zero(b + off, n - off < WAL_HDR ? n - off : WAL_HDR);
        if (!r && !clean) {
            if (f + 1 == count) {  /* a torn last write: keep it aside, clear it, write on from there */
                const uint8_t *h = b + off; size_t end = off + 1, cap = n - off > (1u << 20) ? off + (1u << 20) : n;
                if (n - off >= WAL_HDR && get32(h) == MAG_WAL && get32(h + 28) == crc(h, 28)) end = off + WAL_HDR + get32(h + 20) < cap ? off + WAL_HDR + get32(h + 20) : cap;
                else  /* up to an empty header or a leftover record from the segment's previous use */
                    for (; end < cap; end++) {
                        size_t left = n - end;
                        if (all_zero(b + end, left < WAL_HDR ? left : WAL_HDR)) break;
                        if (left >= WAL_HDR && get32(b + end) == MAG_WAL && get32(b + end + 28) == crc(b + end, 28)) break;
                    }
                r = wal_clear_tail(s, path, b, off, end);
                clean = !r;
            } else {  /* damage inside an older segment: keep the file, replay what follows */
                char qdir[PATH_CAP], qpath[PATH_CAP];
                pathf(qdir, sizeof(qdir), "%s/wal/quarantine", s->root); pathf(qpath, sizeof(qpath), "%s/%s", qdir, names[f]);
                if (mkdirs(qdir) || rename(path, qpath) || fsync_parent(path)) r = fail(s, HS_EIO, "quarantine %s: %s", path, strerror(errno));
                s->wal_corrupt = 1; s->quarantined += n - off;
            }
        }
        /* Write on in the last segment when it is preallocated and numbering continues there;
         * otherwise (an earlier unpreallocated format) the first commit starts a new segment. */
        if (!r && clean && f + 1 == count && n >= s->cfg.wal_segment_bytes && expect == s->next_rec) {
            int fd = open(path, O_WRONLY | O_CLOEXEC);
            if (fd < 0) r = fail(s, HS_EIO, "open %s: %s", path, strerror(errno));
            else { s->wal_fd = fd; s->wal_size = off; s->wal_cap = n; s->wal_first = strtoull(names[f], NULL, 16); }
        }
        free(b);
    }
    free_names(names, count);
    wal_account(s);
    return r;
}
/* Every record is materialized: older segments go (one stays as the spare), the active
 * segment keeps being written; its records replay as already applied. */
static int drop_wal(hs_store *s)
{
    char **names, spare[PATH_CAP]; size_t count; struct stat st; int r = list_wal(s, &names, &count), changed = 0;
    pathf(spare, sizeof(spare), "%s/wal/" WAL_SPARE, s->root);
    int have_spare = !stat(spare, &st);
    for (size_t i = 0; !r && i < count; i++) {
        if (s->wal_fd >= 0 && strtoull(names[i], NULL, 16) == s->wal_first) continue;
        char path[PATH_CAP]; pathf(path, sizeof(path), "%s/wal/%s", s->root, names[i]);
        if (!have_spare && !stat(path, &st) && (uint64_t)st.st_size >= s->cfg.wal_segment_bytes) {
            if (rename(path, spare)) r = fail(s, HS_EIO, "keep %s: %s", path, strerror(errno));
            else have_spare = 1;
        } else if (unlink(path) && errno != ENOENT) r = fail(s, HS_EIO, "unlink %s: %s", path, strerror(errno));
        changed = 1;
    }
    if (!r && changed) { char dir[PATH_CAP]; pathf(dir, sizeof(dir), "%s/wal", s->root); if (fsync_path(dir, 1)) r = HS_EIO; }
    free_names(names, count); wal_account(s);
    return r;
}

/* ---- checkpoint ---- */
static int save_checkpoint(hs_store *s)
{
    size_t len = CK_HDR + s->nser * CK_ENT + 4; uint8_t *b = calloc(1, len);
    if (!b) return HS_ENOMEM;
    put32(b, MAG_CK); put16(b + 4, FORMAT); put16(b + 6, CK_HDR); put64(b + 8, s->committed);
    put64(b + 16, s->next_rec); put32(b + 24, (uint32_t)s->nser); put32(b + 28, (uint32_t)s->paused);
    put64(b + 32, (uint64_t)time(NULL) * 1000u);
    for (size_t i = 0; i < s->nser; i++) {
        series *se = &s->ser[i]; uint8_t *p = b + CK_HDR + i * CK_ENT; hs_latest_info *l = &se->latest;
        put32(p, se->sid); put32(p + 4, (uint32_t)(se->has_last | l->has_observed << 1 | l->has_good << 2 | se->in_gap << 3));
        put32(p + 8, se->last_epoch); put64(p + 16, se->last_seq); put64(p + 24, l->dropped); put64(p + 32, l->duplicates);
        put64(p + 40, (uint64_t)l->gap_first_ms); put64(p + 48, (uint64_t)l->gap_last_ms);
        if (l->has_observed) put_sample(p + 56, &l->observed);
        if (l->has_good) put_sample(p + 112, &l->good);
    }
    put32(b + len - 4, crc(b, len - 4));
    char path[PATH_CAP]; pathf(path, sizeof(path), "%s/checkpoint.bin", s->root);
    int bad = atomic_write(path, b, len); free(b);
    return bad ? fail(s, HS_EIO, "write %s: %s", path, strerror(errno)) : HS_OK;
}
static int load_checkpoint(hs_store *s)
{
    char path[PATH_CAP]; uint8_t *b; size_t n;
    pathf(path, sizeof(path), "%s/checkpoint.bin", s->root);
    int r = read_file(path, &b, &n, CK_HDR + (size_t)HS_SERIES_LIMIT * CK_ENT + 4);
    if (r == HS_ENOENT) return HS_OK;
    if (r) return fail(s, r, "read %s", path);
    uint32_t count = n >= CK_HDR ? get32(b + 24) : 0;
    if (n < CK_HDR + 4 || get32(b) != MAG_CK || get16(b + 4) != FORMAT || get16(b + 6) != CK_HDR ||
        n != CK_HDR + (size_t)count * CK_ENT + 4 || get32(b + n - 4) != crc(b, n - 4)) {
        free(b);  /* replay starts from the oldest WAL segment; raw blocks still dedupe */
        return HS_OK;
    }
    s->materialized = s->committed = get64(b + 8); s->next_rec = get64(b + 16); s->paused = get32(b + 28) != 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *p = b + CK_HDR + (size_t)i * CK_ENT; series *se = by_sid(s, get32(p));
        if (!se) continue;
        uint32_t flags = get32(p + 4); hs_latest_info *l = &se->latest;
        se->in_gap = !!(flags & 8); se->has_last = flags & 1; se->last_epoch = get32(p + 8); se->last_seq = get64(p + 16);
        l->dropped = get64(p + 24); l->duplicates = get64(p + 32);
        l->gap_first_ms = (int64_t)get64(p + 40); l->gap_last_ms = (int64_t)get64(p + 48);
        if ((l->has_observed = !!(flags & 2))) get_sample(p + 56, &l->observed);
        if ((l->has_good = !!(flags & 4))) get_sample(p + 112, &l->good);
    }
    free(b);
    if (s->next_rec <= s->committed) s->next_rec = s->committed + 1;
    return HS_OK;
}
static void update_meta(hs_store *s)
{
    char path[PATH_CAP]; uint64_t n = 0;
    pathf(path, sizeof(path), "%s/store.json", s->root); n += file_size(path);
    pathf(path, sizeof(path), "%s/checkpoint.bin", s->root); n += file_size(path);
    for (size_t i = 0; i < s->nds; i++) { pathf(path, sizeof(path), "%s/manifest.json", s->ds[i].dir); n += file_size(path); }
    s->meta_bytes = n;
}
static int flush_all(hs_store *s)
{
    int r = HS_OK;
    for (size_t i = 0; !r && i < s->nser; i++)
        for (int t = 0; !r && t < TIERS; t++) r = flush_series(s, i, t, 0);
    for (size_t di = 0; !r && di < s->nds; di++)
        for (int t = 0; !r && t < TIERS; t++)
            for (size_t k = 0; !r && k < s->ds[di].nseg[t]; k++) {
                seg *g = &s->ds[di].segs[t][k];
                if (g->sealed || !g->dirty) continue;
                if (fsync_path(g->path, 0)) r = fail(s, HS_EIO, "fsync %s: %s", g->path, strerror(errno));
                else g->dirty = 0;
            }
    if (r) { s->fault = 1; return r; }
    for (size_t i = 0; i < s->nser; i++) memcpy(s->ser[i].dur, s->ser[i].wr, sizeof(s->ser[i].dur));
    return HS_OK;
}
static int checkpoint_now(hs_store *s)
{
    int r = commit_pending(s);
    if (!r) r = flush_all(s);
    for (size_t di = 0; !r && di < s->nds; di++)
        for (int t = 0; !r && t < TIERS; t++)
            for (size_t k = 0; !r && k < s->ds[di].nseg[t]; k++)
                if (!s->ds[di].segs[t][k].sealed && s->ds[di].segs[t][k].win < s->ds[di].max_win[t]) r = seal_seg(s, di, t, k);
    if (!r) r = save_checkpoint(s);
    if (!r) { s->materialized = s->committed; r = drop_wal(s); }
    if (r) { s->fault = 1; return r; }
    update_meta(s); s->fault = 0;
    return HS_OK;
}

/* ---- retention ---- */
static uint64_t usage(hs_store *s)
{
    uint64_t n = s->wal_alloc + s->meta_bytes;
    for (int t = 0; t < TIERS; t++) n += s->tier_bytes[t];
    return n;
}
static int delete_seg(hs_store *s, size_t di, int tier, size_t k)
{
    dset *d = &s->ds[di]; seg *g = &d->segs[tier][k]; char ipath[PATH_CAP];
    idx_path(g->path, ipath, sizeof(ipath));
    if ((unlink(ipath) && errno != ENOENT) || (unlink(g->path) && errno != ENOENT) || fsync_parent(g->path))
        return fail(s, HS_EIO, "delete %s: %s", g->path, strerror(errno));
    s->tier_bytes[tier] -= g->size + g->idx_size;
    if (tier == T_RAW) s->evicted++; else s->evicted_sum++;
    free(g->ents);
    memmove(g, g + 1, (d->nseg[tier] - k - 1) * sizeof(*g)); d->nseg[tier]--;
    return HS_OK;
}
/* A segment may go only after the next enabled level holds every identity in it on disk. */
static int covered(hs_store *s, int tier, const seg *g)
{
    for (size_t i = 0; i < g->n; i++) {
        series *se = by_sid(s, g->ents[i].sid);
        if (!se) continue;
        int up = tier == T_RAW ? first_level(se) : tier == T_Q ? 0 : next_level(se, tier);
        if (up && id_newer(g->ents[i].last_epoch, g->ents[i].last_seq, &se->dur[up])) return 0;
    }
    return 1;
}
/* Earliest record of level t in a dataset, INT64_MAX when it holds none. */
static int64_t tier_oldest(const dset *d, int t)
{
    int64_t best = INT64_MAX;
    for (size_t k = 0; k < d->nseg[t]; k++) if (d->segs[t][k].n && d->segs[t][k].min_ms < best) best = d->segs[t][k].min_ms;
    return best;
}
static int64_t raw_oldest(const dset *d) { return tier_oldest(d, T_RAW); }
/* Queries take older parts from coarser levels (docs/91 §7.1), so a summary chunk goes only when
 * no finer level of its dataset reaches back to its end; quality counts as the coarsest. */
static int finer_after(const dset *d, int t, const seg *g)
{
    int64_t end = g->max_ms + level_ms[t];
    for (int u = T_RAW; u < t; u++) if (tier_oldest(d, u) < end) return 0;
    return 1;
}
/* Oldest chunk of level t that may go now, if older than the one in *have: sealed, holding data,
 * no finer level reaching past it, its next level on disk and not vetoed. Chunks failing only
 * the last two count in *waiting. Returns 1 when it chose one. */
static int oldest_seg(hs_store *s, int t, size_t *odi, size_t *ok, int64_t *omax, int *have, size_t *waiting)
{
    int chose = 0;
    for (size_t di = 0; di < s->nds; di++) {
        dset *d = &s->ds[di];
        for (size_t k = 0; k < d->nseg[t]; k++) {
            seg *g = &d->segs[t][k];
            if (!g->sealed || !g->n || (*have && g->max_ms >= *omax) || !finer_after(d, t, g)) continue;
            if (!covered(s, t, g) || (s->cfg.can_evict && !s->cfg.can_evict(s->cfg.can_evict_ctx, d->id, g->min_ms, g->max_ms))) {
                ++*waiting; continue;
            }
            *odi = di; *ok = k; *omax = g->max_ms; *have = chose = 1;
        }
    }
    return chose;
}
/* s10 follows raw: s10 of a time no raw is left for goes too (its next level holding it on disk). */
static int follow_raw(hs_store *s, size_t di)
{
    dset *d = &s->ds[di]; int64_t oldest = raw_oldest(d); int r = HS_OK;
    for (size_t k = 0; !r && k < d->nseg[T_S10];) {
        seg *g = &d->segs[T_S10][k];
        if (g->sealed && g->max_ms + level_ms[T_S10] <= oldest && covered(s, T_S10, g)) r = delete_seg(s, di, T_S10, k); else k++;
    }
    return r;
}
static int space_now(hs_store *s, uint64_t *free_bytes, uint64_t *size_bytes)
{
    if (s->cfg.space) return s->cfg.space(s->cfg.space_ctx, free_bytes, size_bytes);
    struct statvfs v;
    if (statvfs(s->root, &v)) return -1;
    *free_bytes = (uint64_t)v.f_bavail * v.f_frsize; *size_bytes = (uint64_t)v.f_blocks * v.f_frsize;
    return 0;
}
static int retention(hs_store *s, long long now)
{
    int r = HS_OK; uint64_t quota = s->cfg.quota_bytes, high = quota / 100 * s->cfg.high_pct, low = quota / 100 * s->cfg.low_pct;
    /* Nothing goes for age (docs/91 §9, 2026-11-03), only for space. */
    for (size_t di = 0; !r && di < s->nds; di++) r = follow_raw(s, di);
    /* Space pressure: usage above the high watermark, or the file system below its free-space
     * floor. New samples are never refused for space; whole chunks go instead, one at a time: a
     * summary group above its share of quota (m1, m10, then h1 with d1 and quality) gives up its
     * oldest chunk, otherwise the oldest raw chunk goes and s10 follows. Raw waiting for its
     * summaries on disk stops the round; with no sealed raw left the summaries go, finest first.
     * Usage goes down to the low watermark, free space up to one percent above its floor
     * (counted from the bytes removed: freed blocks may show late). */
    uint64_t fsfree = 0, fssize = 0;
    int fs = s->cfg.min_free_pct && !space_now(s, &fsfree, &fssize);
    s->fs_free = fs ? fsfree : 0; s->fs_size = fs ? fssize : 0;
    uint64_t floor_free = fs ? fssize / 100 * s->cfg.min_free_pct : 0, start_usage = usage(s);
    uint64_t need_free = fs && fsfree < floor_free ? fssize / 100 * (s->cfg.min_free_pct + 1) - fsfree : 0;
    int over = start_usage > high;
    static const int group[][2] = {{2, 2}, {3, 3}, {4, T_Q}};
    const unsigned share[] = {s->cfg.m1_pct, s->cfg.m10_pct, s->cfg.top_pct};
#define RELIEVED() ((!over || usage(s) <= low) && start_usage - usage(s) >= need_free)
    while (!r && (over || need_free) && !RELIEVED()) {
        size_t di = 0, k = 0, waiting = 0; int64_t mx = 0; int t = -1, have = 0;
        for (size_t gi = 0; t < 0 && gi < sizeof(share) / sizeof(*share); gi++) {
            uint64_t b = 0;
            for (int u = group[gi][0]; u <= group[gi][1]; u++) b += s->tier_bytes[u];
            if (b > quota / 100 * share[gi])
                for (int u = group[gi][0]; u <= group[gi][1]; u++) if (oldest_seg(s, u, &di, &k, &mx, &have, &waiting)) t = u;
        }
        if (t < 0) {
            waiting = 0;
            if (oldest_seg(s, T_RAW, &di, &k, &mx, &have, &waiting)) t = T_RAW;
            else if (waiting) break;
        }
        for (int u = 2; t < 0 && u < TIERS; u++) if (oldest_seg(s, u, &di, &k, &mx, &have, &waiting)) t = u;
        if (t < 0 || (r = delete_seg(s, di, t, k))) break;
        if (need_free) { s->space_evicted++; s->last_space_evict = now; }
        if (t == T_RAW) r = follow_raw(s, di);
    }
#undef RELIEVED
    s->paused = 0;   /* an earlier format paused at the quota; writes now always continue */
    return r;
}

/* ---- public ---- */
void hs_config_defaults(hs_config *c)
{
    memset(c, 0, sizeof(*c));
    c->commit_ms = 5000; c->commit_bytes = 256u * 1024u; c->wal_segment_bytes = 4u * 1024u * 1024u;
    c->raw_segment_bytes = 16u * 1024u * 1024u; c->block_bytes = 32u * 1024u; c->checkpoint_ms = 300000;
    c->high_pct = 95; c->low_pct = 90; c->m1_pct = 10; c->m10_pct = 5; c->top_pct = 2; c->close_grace_ms = 60000;
}
static void free_store(hs_store *s)
{
    if (!s) return;
    if (s->wal_fd >= 0) close(s->wal_fd);
    if (s->lock_fd >= 0) close(s->lock_fd);
    for (size_t i = 0; i < s->nds; i++)
        for (int t = 0; t < TIERS; t++) { for (size_t k = 0; k < s->ds[i].nseg[t]; k++) free(s->ds[i].segs[t][k].ents); free(s->ds[i].segs[t]); }
    for (size_t i = 0; i < s->nser; i++) for (int t = 0; t < TIERS; t++) free(s->ser[i].buf[t]);
    free(s->ds); free(s->ser); free(s->sidmap); free(s->pend); free(s);
}
int hs_open(const hs_config *cfg, hs_store **out, char *error, size_t capacity)
{
    *out = NULL;
    hs_store *s = calloc(1, sizeof(*s));
    if (!s) return HS_ENOMEM;
    hs_config d; hs_config_defaults(&d);
    s->cfg = *cfg; s->wal_fd = -1; s->lock_fd = -1; s->next_rec = 1;
#define DEF(f) if (!s->cfg.f) s->cfg.f = d.f
    DEF(commit_ms); DEF(commit_bytes); DEF(wal_segment_bytes); DEF(raw_segment_bytes); DEF(block_bytes); DEF(checkpoint_ms);
    DEF(high_pct); DEF(low_pct); DEF(m1_pct); DEF(m10_pct); DEF(top_pct); DEF(close_grace_ms);
#undef DEF
    struct stat st; int r = HS_OK;
    if (!cfg->root || strlen(cfg->root) > ROOT_MAX || !cfg->quota_bytes || s->cfg.low_pct >= s->cfg.high_pct ||
        s->cfg.high_pct > 100 || pathf(s->root, sizeof(s->root), "%s", cfg->root)) r = fail(s, HS_EINVAL, "invalid configuration");
    else if (stat(s->root, &st) || !S_ISDIR(st.st_mode)) r = fail(s, HS_ENOENT, "history root %s is not a directory", s->root);
    if (!r) {   /* one writer per store: a second process (a test fixture, a sandbox) is refused */
        char lock[PATH_CAP];
        if (pathf(lock, sizeof(lock), "%s/.lock", s->root) || (s->lock_fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600)) < 0)
            r = fail(s, HS_EIO, "lock %s: %s", lock, strerror(errno));
        else if (flock(s->lock_fd, LOCK_EX | LOCK_NB)) r = fail(s, HS_EBUSY, "history root %s is in use by another process", s->root);
    }
    if (!r) r = load_store(s);
    if (!r) r = load_datasets(s);
    if (!r) r = load_checkpoint(s);
    if (!r) r = scan_all(s);
    if (!r) r = regenerate(s);
    /* Older releases could checkpoint stale latest values after clearing their WAL. */
    for (size_t i = 0; !r && i < s->nser; i++) {
        series *se = &s->ser[i]; const hs_latest_info *l = &se->latest;
        if (se->mat.has && (!l->has_observed || newer(se->mat.e, se->mat.s, l->observed.epoch, l->observed.seq))) {
            ident after = {.has = l->has_good, .e = l->good.epoch, .s = l->good.seq};
            r = scan_records(s, se, T_RAW, INT64_MIN, INT64_MAX, &after, restore_latest_record, se, NULL);
            if (r == HS_ECORRUPT) r = HS_OK;  /* readable blocks still contribute */
        }
    }
    if (!r) r = replay_wal(s);
    for (size_t i = 0; !r && i < s->nser; i++) {
        series *se = &s->ser[i];
        if (se->mat.has && (!se->has_last || newer(se->mat.e, se->mat.s, se->last_epoch, se->last_seq))) {
            se->has_last = 1; se->last_epoch = se->mat.e; se->last_seq = se->mat.s;
        }
    }
    if (!r) r = checkpoint_now(s);
    if (r) { if (error && capacity) snprintf(error, capacity, "%s", s->err); free_store(s); return r; }
    *out = s; return HS_OK;
}
int hs_close(hs_store *s)
{
    if (!s) return HS_OK;
    int r = checkpoint_now(s);
    free_store(s); return r;
}
void hs_abandon(hs_store *s) { free_store(s); }
/* Flash wear policy (docs/91 §9.3): a longer commit interval, or latest readings only. */
void hs_set_commit_ms(hs_store *s, unsigned ms) { if (ms) s->cfg.commit_ms = ms; }
void hs_hold(hs_store *s, int on) { s->held = on != 0; }
int hs_debug_flush_blocks(hs_store *s) { return flush_all(s); }
int hs_dataset_create(hs_store *s, const char *name, char id[33])
{
    char nid[33];
    if (!name || !*name || strlen(name) >= NAME_CAP) return fail(s, HS_EINVAL, "invalid dataset name");
    if (new_id(nid)) return fail(s, HS_EIO, "random: %s", strerror(errno));
    int r = add_ds(s, nid, name);
    if (r) return r;
    if (mkdirs(s->ds[s->nds - 1].dir)) { s->nds--; return fail(s, HS_EIO, "mkdir: %s", strerror(errno)); }
    if ((r = save_manifest(s, s->nds - 1))) { s->nds--; return r; }
    update_meta(s); memcpy(id, nid, 33);
    return HS_OK;
}
static int series_create(hs_store *s, size_t di, const hs_series_spec *p, uint16_t rev, uint32_t retire, char id[33], uint32_t *sid)
{
    char nid[33];
    if (!p->key || !*p->key || strlen(p->key) >= NAME_CAP || !p->name || !*p->name || strlen(p->name) >= NAME_CAP ||
        (p->unit && strlen(p->unit) >= UNIT_CAP) || (p->schema && strlen(p->schema) >= SCHEMA_CAP) ||
        (unsigned)p->type > PC_VALUE_U8 || p->expected_ms < 0 || p->max_gap_ms < 0)
        return fail(s, HS_EINVAL, "invalid series");
    for (size_t i = 0; i < s->nser; i++)
        if (s->ser[i].sid != retire && s->ser[i].ds == di && !s->ser[i].retired && !strcmp(s->ser[i].key, p->key))
            return fail(s, HS_EDUP, "series key exists");
    if (s->next_sid >= HS_SERIES_LIMIT) return fail(s, HS_EFULL, "too many series");
    if (new_id(nid)) return fail(s, HS_EIO, "random: %s", strerror(errno));
    uint32_t n = s->next_sid++;
    int r = save_store(s);  /* the sid is burnt before any manifest can reference it */
    if (!r) r = add_series(s, di, n, nid, p->key, p->name, p->unit, (uint8_t)p->type, rev, p->expected_ms, p->max_gap_ms);
    if (r) return r;
    snprintf(s->ser[s->nser - 1].schema, SCHEMA_CAP, "%s", p->schema ? p->schema : "");
    if (retire) by_sid(s, retire)->retired = 1;   /* one manifest write publishes both revisions */
    if ((r = save_manifest(s, di))) {
        s->sidmap[n] = 0; s->nser--;
        if (retire) by_sid(s, retire)->retired = 0;
        return r;
    }
    update_meta(s); memcpy(id, nid, 33); *sid = n;
    return HS_OK;
}
int hs_series_create(hs_store *s, const char *dataset_id, const hs_series_spec *spec, char id[33], uint32_t *sid)
{
    int di = dataset_id ? find_ds(s, dataset_id) : -1;
    if (di < 0) return fail(s, HS_ENOENT, "unknown dataset");
    return series_create(s, (size_t)di, spec, 1, 0, id, sid);
}
int hs_series_add(hs_store *s, const char *dataset_id, const char *key, const char *name, const char *unit,
                  enum pc_value_type type, char id[33], uint32_t *sid)
{
    hs_series_spec spec = {.key = key, .name = name, .unit = unit, .type = type};
    return hs_series_create(s, dataset_id, &spec, id, sid);
}
int hs_series_revise(hs_store *s, uint32_t sid, const hs_series_spec *spec, char id[33], uint32_t *new_sid)
{
    series *se = by_sid(s, sid);
    if (!se) return HS_ENOENT;
    if (se->retired) return fail(s, HS_EINVAL, "series already superseded");
    if (se->schema_rev == UINT16_MAX) return fail(s, HS_EFULL, "too many schema revisions");
    char key[NAME_CAP]; snprintf(key, sizeof(key), "%s", se->key);
    hs_series_spec p = *spec; p.key = key;
    return series_create(s, se->ds, &p, (uint16_t)(se->schema_rev + 1), sid, id, new_sid);
}
int hs_series_update(hs_store *s, uint32_t sid, const char *name, const char *schema)
{
    series *se = by_sid(s, sid);
    if (!se) return HS_ENOENT;
    if ((name && (!*name || strlen(name) >= NAME_CAP)) || (schema && strlen(schema) >= SCHEMA_CAP))
        return fail(s, HS_EINVAL, "invalid series");
    if (schema && *se->schema && strcmp(schema, se->schema)) return fail(s, HS_EINVAL, "schema changes need a new revision");
    if ((!name || !strcmp(name, se->name)) && (!schema || !strcmp(schema, se->schema))) return HS_OK;
    char old_name[NAME_CAP], old_schema[SCHEMA_CAP];
    memcpy(old_name, se->name, sizeof(old_name)); memcpy(old_schema, se->schema, sizeof(old_schema));
    if (name) snprintf(se->name, sizeof(se->name), "%s", name);
    if (schema) snprintf(se->schema, sizeof(se->schema), "%s", schema);
    int r = save_manifest(s, se->ds);
    if (r) { memcpy(se->name, old_name, sizeof(old_name)); memcpy(se->schema, old_schema, sizeof(old_schema)); return r; }
    update_meta(s); return HS_OK;
}
int hs_series_lookup(hs_store *s, const char *dataset_id, const char *key, uint32_t *sid)
{
    int di = dataset_id ? find_ds(s, dataset_id) : -1;
    for (size_t i = 0; di >= 0 && key && i < s->nser; i++)
        if (s->ser[i].ds == (size_t)di && !s->ser[i].retired && !strcmp(s->ser[i].key, key)) { *sid = s->ser[i].sid; return HS_OK; }
    return HS_ENOENT;
}
int hs_dataset_update(hs_store *s, const char *dataset_id, const char *name, const char *source)
{
    int di = dataset_id ? find_ds(s, dataset_id) : -1;
    if (di < 0) return HS_ENOENT;
    dset *d = &s->ds[di];
    if ((name && (!*name || strlen(name) >= NAME_CAP)) || (source && strlen(source) >= SOURCE_CAP))
        return fail(s, HS_EINVAL, "invalid dataset");
    if ((!name || !strcmp(name, d->name)) && (!source || !strcmp(source, d->source))) return HS_OK;
    char old_name[NAME_CAP], old_source[SOURCE_CAP];
    memcpy(old_name, d->name, sizeof(old_name)); memcpy(old_source, d->source, sizeof(old_source));
    if (name) snprintf(d->name, sizeof(d->name), "%s", name);
    if (source) snprintf(d->source, sizeof(d->source), "%s", source);
    int r = save_manifest(s, (size_t)di);
    if (r) { memcpy(d->name, old_name, sizeof(old_name)); memcpy(d->source, old_source, sizeof(old_source)); return r; }
    update_meta(s); return HS_OK;
}
/* A dataset with every series and file goes (docs/91 §9, deletion on the page). Its directory first
 * leaves the catalog by rename, so a crash never leaves half a dataset: the next open removes the
 * rest. Its samples still in the WAL or the checkpoint belong to no series any more and are skipped;
 * series numbers are never reused. */
int hs_dataset_delete(hs_store *s, const char *dataset_id)
{
    int found = dataset_id ? find_ds(s, dataset_id) : -1, r;
    if (found < 0) return HS_ENOENT;
    if ((r = commit_pending(s))) return r;
    size_t di = (size_t)found; dset *d = &s->ds[di]; char gone[PATH_CAP];
    if (pathf(gone, sizeof(gone), "%s/datasets/%s.deleted", s->root, d->id) || rename(d->dir, gone) || fsync_parent(gone))
        return fail(s, HS_EIO, "delete %s: %s", d->dir, strerror(errno));
    for (int t = 0; t < TIERS; t++) {
        for (size_t k = 0; k < d->nseg[t]; k++) { s->tier_bytes[t] -= d->segs[t][k].size + d->segs[t][k].idx_size; free(d->segs[t][k].ents); }
        free(d->segs[t]);
    }
    size_t keep = 0;
    for (size_t i = 0; i < s->nser; i++) {
        series *se = &s->ser[i];
        if (se->ds == di) { for (int t = 0; t < TIERS; t++) free(se->buf[t]); s->sidmap[se->sid] = 0; continue; }
        if (se->ds > di) se->ds--;
        if (keep != i) s->ser[keep] = *se;
        s->sidmap[s->ser[keep].sid] = (uint32_t)(keep + 1); keep++;
    }
    s->nser = keep;
    memmove(d, d + 1, (s->nds - di - 1) * sizeof(*d)); s->nds--;
    remove_tree(gone);   /* what stays is removed at the next open */
    update_meta(s);
    return HS_OK;
}
int hs_dataset_find_source(hs_store *s, const char *source, char id[33])
{
    for (size_t i = 0; source && *source && i < s->nds; i++)
        if (!strcmp(s->ds[i].source, source)) { memcpy(id, s->ds[i].id, 33); return HS_OK; }
    return HS_ENOENT;
}
size_t hs_dataset_count(hs_store *s) { return s->nds; }
int hs_dataset_at(hs_store *s, size_t index, hs_dataset_info *o)
{
    if (index >= s->nds) return HS_ENOENT;
    const dset *d = &s->ds[index];
    memset(o, 0, sizeof(*o));
    snprintf(o->id, sizeof(o->id), "%s", d->id); snprintf(o->name, sizeof(o->name), "%s", d->name);
    snprintf(o->source, sizeof(o->source), "%s", d->source);
    for (size_t i = 0; i < s->nser; i++) if (s->ser[i].ds == index) { o->series++; if (!s->ser[i].retired) o->current_series++; }
    o->newest_ms = -1;
    for (int t = 0; t < HS_LEVELS; t++) {
        o->oldest_ms[t] = -1;
        for (size_t k = 0; k < d->nseg[t]; k++) {
            const seg *g = &d->segs[t][k];
            if (!g->n) continue;
            if (o->oldest_ms[t] < 0 || g->min_ms < o->oldest_ms[t]) o->oldest_ms[t] = g->min_ms;
            if (!t && g->max_ms > o->newest_ms) o->newest_ms = g->max_ms;
        }
    }
    return HS_OK;
}
int hs_dataset_get(hs_store *s, const char *dataset_id, hs_dataset_info *o)
{
    int di = dataset_id ? find_ds(s, dataset_id) : -1;
    return di < 0 ? HS_ENOENT : hs_dataset_at(s, (size_t)di, o);
}
size_t hs_series_count(hs_store *s) { return s->nser; }
int hs_series_at(hs_store *s, size_t index, hs_series_info *o)
{
    if (index >= s->nser) return HS_ENOENT;
    const series *se = &s->ser[index];
    memset(o, 0, sizeof(*o));
    snprintf(o->id, sizeof(o->id), "%s", se->id); snprintf(o->dataset_id, sizeof(o->dataset_id), "%s", s->ds[se->ds].id);
    snprintf(o->key, sizeof(o->key), "%s", se->key); snprintf(o->name, sizeof(o->name), "%s", se->name);
    snprintf(o->unit, sizeof(o->unit), "%s", se->unit); snprintf(o->schema, sizeof(o->schema), "%s", se->schema);
    o->sid = se->sid; o->schema_rev = se->schema_rev; o->type = se->type; o->retired = se->retired;
    o->expected_ms = se->expected_ms; o->max_gap_ms = se->max_gap_ms; o->levels = se->levels | 1u;
    return HS_OK;
}
int hs_series_info_get(hs_store *s, uint32_t sid, hs_series_info *o)
{
    return sid < s->sidcap && s->sidmap[sid] ? hs_series_at(s, s->sidmap[sid] - 1, o) : HS_ENOENT;
}
int hs_note_dropped(hs_store *s, uint32_t sid, int64_t first_ms, int64_t last_ms, uint64_t count)
{
    series *se = by_sid(s, sid);
    if (!se) return HS_ENOENT;
    if (first_ms > last_ms || !count) return fail(s, HS_EINVAL, "invalid dropped span");
    se->latest.dropped += count; s->dropped += count;
    if (!se->in_gap) { se->latest.gap_first_ms = first_ms; se->latest.gap_last_ms = last_ms; se->in_gap = 1; }
    else {
        if (first_ms < se->latest.gap_first_ms) se->latest.gap_first_ms = first_ms;
        if (last_ms > se->latest.gap_last_ms) se->latest.gap_last_ms = last_ms;
    }
    return HS_OK;
}
int hs_series_contract(hs_store *s, uint32_t sid, int64_t expected_ms, int64_t max_gap_ms)
{
    series *se = by_sid(s, sid);
    if (!se) return HS_ENOENT;
    if (expected_ms < 0 || max_gap_ms < 0) return fail(s, HS_EINVAL, "invalid contract");
    if (expected_ms == se->expected_ms && max_gap_ms == se->max_gap_ms) return HS_OK;
    int64_t old_expected = se->expected_ms, old_gap = se->max_gap_ms;
    unsigned old_levels = se->levels;
    se->expected_ms = expected_ms; se->max_gap_ms = max_gap_ms;
    if (!se->has_last && !se->mat.has) se->levels = levels_for(expected_ms);
    int r = save_manifest(s, se->ds);
    if (r) {
        se->expected_ms = old_expected; se->max_gap_ms = old_gap; se->levels = old_levels;
    } else update_meta(s);
    return r;
}
int hs_series_find(hs_store *s, const char *series_id, uint32_t *sid)
{
    for (size_t i = 0; series_id && i < s->nser; i++) if (!strcmp(s->ser[i].id, series_id)) { *sid = s->ser[i].sid; return HS_OK; }
    return HS_ENOENT;
}
int hs_append(hs_store *s, const hs_sample *x, size_t count, long long mono_ms)
{
    for (size_t i = 0; i < count; i++) {
        series *se = by_sid(s, x[i].sid);
        if (!se || x[i].type != se->type || x[i].schema_rev != se->schema_rev || x[i].quality > PC_VALUE_UNCERTAIN ||
            x[i].origin > HS_ORIGIN_LOCAL || x[i].time_quality > 3) return fail(s, HS_EINVAL, "invalid sample %zu", i);
    }
    int rc = HS_OK;
    for (size_t i = 0; i < count; i++) {
        series *se = by_sid(s, x[i].sid);
        if (se->has_last && !newer(x[i].epoch, x[i].seq, se->last_epoch, se->last_seq)) { se->latest.duplicates++; s->dups++; continue; }
        se->has_last = 1; se->last_epoch = x[i].epoch; se->last_seq = x[i].seq;
        if (s->paused || s->held || s->fault || s->npend >= PEND_MAX) {
            latest_update(se, &x[i]); se->latest.dropped++; s->dropped++;
            if (!se->in_gap) { se->latest.gap_first_ms = x[i].observed_ms; se->in_gap = 1; }
            se->latest.gap_last_ms = x[i].observed_ms;
            rc = s->fault ? HS_EIO : HS_EFULL; continue;
        }
        void *q = grow(s->pend, &s->cappend, s->npend + 1, sizeof(*s->pend));
        if (!q) return HS_ENOMEM;
        s->pend = q;
        s->pend[s->npend++] = (struct pending_sample){.sample = x[i], .follows_gap = se->in_gap,
            .gap_start = se->latest.gap_first_ms, .gap_end = se->latest.gap_last_ms};
        se->in_gap = 0;
    }
    if (s->npend * SAMPLE_BYTES >= s->cfg.commit_bytes) {
        int r = commit_pending(s); s->last_commit = mono_ms;
        if (!rc) rc = r;
    }
    return rc;
}
int hs_commit(hs_store *s) { return commit_pending(s); }
static int checkpoint_at(hs_store *s, long long wall_ms, long long mono_ms)
{
    int p = commit_pending(s), c = close_due(s, wall_ms), r = checkpoint_now(s), t = retention(s, wall_ms);
    s->last_commit = s->last_ckpt = mono_ms;
    return r ? r : p ? p : c ? c : t;
}
int hs_checkpoint(hs_store *s, long long now_ms)
{
    return checkpoint_at(s, now_ms, now_ms);
}
int hs_tick_at(hs_store *s, long long wall_ms, long long mono_ms)
{
    if (!s->clock_set) { s->last_commit = s->last_ckpt = mono_ms; s->clock_set = 1; }
    int r = HS_OK;
    if (s->npend && mono_ms - s->last_commit >= (long long)s->cfg.commit_ms) {
        r = commit_pending(s); s->last_commit = mono_ms;
    }
    long long every = s->fault ? 10000 : (long long)s->cfg.checkpoint_ms;
    int c = HS_OK, t;
    if (mono_ms - s->last_ckpt >= every) t = checkpoint_at(s, wall_ms, mono_ms);
    else { c = close_due(s, wall_ms); t = retention(s, wall_ms); }
    return r ? r : c ? c : t;
}
int hs_tick(hs_store *s, long long now_ms)
{
    return hs_tick_at(s, now_ms, now_ms);
}
int hs_set_quota(hs_store *s, uint64_t quota_bytes, long long now_ms)
{
    if (!quota_bytes) return fail(s, HS_EINVAL, "quota must be positive");
    s->cfg.quota_bytes = quota_bytes;
    return retention(s, now_ms);
}
int hs_latest(hs_store *s, uint32_t sid, hs_latest_info *out)
{
    series *se = by_sid(s, sid);
    if (!se) return HS_ENOENT;
    *out = se->latest; out->accepted_epoch = se->has_last ? se->last_epoch : 0; return HS_OK;
}
struct raw_visit_ctx { hs_sample_cb cb; void *ctx; int64_t a, b; };
static int raw_visit(void *p, const uint8_t *rec)
{
    struct raw_visit_ctx *q = p; hs_sample x; get_sample(rec, &x);
    return x.observed_ms >= q->a && x.observed_ms < q->b && q->cb(q->ctx, &x);
}
int hs_query_raw(hs_store *s, uint32_t sid, int64_t from_ms, int64_t to_ms, hs_sample_cb cb, void *ctx)
{
    series *se = by_sid(s, sid);
    if (!se) return HS_ENOENT;
    if (from_ms >= to_ms || !cb) return HS_EINVAL;
    struct raw_visit_ctx q = {cb, ctx, from_ms, to_ms};
    int r = scan_records(s, se, T_RAW, from_ms, to_ms, NULL, raw_visit, &q, NULL);
    if (r == HS_ESTOP) return r;
    int b = scan_buffer(se, T_RAW, raw_visit, &q);
    return b ? b : r;
}

/* ---- query planner (docs/91 §7) ---- */
typedef struct { hs_store *s; series *se; uint64_t records, max_records; } qctx;
static int64_t avail(qctx *q, int tier)
{
    const series *se = q->se; const dset *d = &q->s->ds[se->ds]; int64_t best = INT64_MAX;
    for (size_t k = 0; k < d->nseg[tier]; k++)
        for (size_t i = 0; i < d->segs[tier][k].n; i++)
            if (d->segs[tier][k].ents[i].sid == se->sid && d->segs[tier][k].ents[i].min_ms < best) best = d->segs[tier][k].ents[i].min_ms;
    for (size_t j = 0; j < se->buf_n[tier]; j++) { int64_t t = rec_time(tier, se->buf[tier] + j * rec_size[tier]); if (t < best) best = t; }
    if (tier >= T_S10 && tier <= T_D1 && se->has_open[tier] && se->open[tier].start_ms < best) best = se->open[tier].start_ms;
    return best;
}
static uint64_t raw_estimate(qctx *q, int64_t a, int64_t b)
{
    const series *se = q->se; const dset *d = &q->s->ds[se->ds]; uint64_t n = 0;
    for (size_t k = 0; k < d->nseg[T_RAW]; k++)
        for (size_t i = 0; i < d->segs[T_RAW][k].n; i++) {
            const struct ent *e = &d->segs[T_RAW][k].ents[i];
            if (e->sid == se->sid && e->max_ms >= a && e->min_ms < b) n += e->count;
        }
    for (size_t j = 0; j < se->buf_n[T_RAW]; j++) { int64_t t = rec_time(T_RAW, se->buf[T_RAW] + j * SAMPLE_BYTES); n += t >= a && t < b; }
    return n;
}
int64_t hs_level_oldest(hs_store *s, uint32_t sid, int level)
{
    series *se = by_sid(s, sid);
    if (!se || level < HS_LEVEL_RAW || level >= HS_LEVELS || (level != HS_LEVEL_RAW && !(se->levels >> level & 1))) return -1;
    qctx q = {s, se, 0, 0}; int64_t t = avail(&q, level);  /* tiers 0-5 are the public levels */
    return t == INT64_MAX ? -1 : t;
}
typedef struct { int64_t from, to; int tier; } record_span;
static int record_in_span(void *ctx, const uint8_t *rec)
{
    const record_span *span = ctx; int64_t t = rec_time(span->tier, rec);
    return t >= span->from && t < span->to;
}
int hs_raw_expired(hs_store *s, uint32_t sid, int64_t from_ms, int64_t to_ms, int64_t raw_oldest_ms)
{
    series *se = by_sid(s, sid);
    if (!se || (raw_oldest_ms >= 0 && raw_oldest_ms <= from_ms)) return 0;
    for (int t = first_level(se); t; t = next_level(se, t)) {
        int64_t end = raw_oldest_ms < 0 ? to_ms : floor_to(raw_oldest_ms, level_ms[t]);
        if (end > to_ms) end = to_ms;
        if (end <= from_ms) continue;
        record_span span = {floor_to(from_ms, level_ms[t]), end, t};
        if ((se->has_open[t] && se->open[t].start_ms >= span.from && se->open[t].start_ms < span.to) ||
            scan_buffer(se, t, record_in_span, &span) == HS_ESTOP ||
            scan_records(s, se, t, span.from, span.to, NULL, record_in_span, &span, NULL) == HS_ESTOP) return 1;
    }
    return 0;
}
uint64_t hs_raw_count(hs_store *s, uint32_t sid, int64_t from_ms, int64_t to_ms)
{
    series *se = by_sid(s, sid);
    if (!se || from_ms >= to_ms) return 0;
    qctx q = {s, se, 0, 0};
    return raw_estimate(&q, from_ms, to_ms);
}
/* Nothing of level t expired when its first record lies in the first bucket of
 * every coarser level: those are kept longer, so an expired finer level starts
 * in a later coarse bucket. Time before the series' first sample is not loss. */
static int complete(qctx *q, int t, int64_t av)
{
    for (int u = t + 1; u <= T_D1; u++) {
        if (!(q->se->levels >> u & 1)) continue;
        int64_t au = avail(q, u);
        if (au != INT64_MAX && (av == INT64_MAX || floor_to(av, level_ms[u]) > au)) return 0;
    }
    return 1;
}
/* Level t holds every summarized sample before this time; later ones still sit in finer open buckets. */
static int64_t cover(const series *se, int t)
{
    int64_t c = INT64_MAX;
    for (int u = T_S10; u < t; u++) if ((se->levels >> u & 1) && se->has_open[u] && se->open[u].start_ms < c) c = se->open[u].start_ms;
    return c;
}
static int collect(qctx *q, int t, int64_t a, int64_t b, hs_bucket *acc);
/* Partial range below one bucket of level t: exact from the finer level when it
 * still has data, otherwise the whole overlapping bucket marked partial. */
static int edge(qctx *q, int t, int f, int64_t a, int64_t b, hs_bucket *acc)
{
    if (a >= b) return HS_OK;
    int64_t finer = avail(q, f);
    if (finer <= a || complete(q, f, finer)) return collect(q, f, a, b, acc);
    int64_t w = level_ms[t]; struct bucket_list l;
    int r = load_buckets(q->s, q->se, t, floor_to(a, w), ceil_to(b, w), NULL, 1, &l, &q->records);
    if (l.n) acc->flags |= HS_BF_PARTIAL;
    for (size_t i = 0; i < l.n; i++) hs_bucket_merge(acc, &l.v[i]);
    free(l.v);
    return r;
}
/* Everything of the series in [a,b) appended to acc in time order. */
static int collect(qctx *q, int t, int64_t a, int64_t b, hs_bucket *acc)
{
    if (a >= b) return HS_OK;
    if (q->records > q->max_records) return HS_ESTOP;
    if (t == T_RAW) {
        struct sample_list l; int r = load_samples(q->s, q->se, a, b, NULL, &l, &q->records);
        for (size_t i = 0; i < l.n; i++) hs_bucket_add(acc, &l.v[i]);
        free(l.v);
        return r;
    }
    int64_t w = level_ms[t], c = cover(q->se, t), fa = ceil_to(a, w), fb = floor_to(b < c ? b : c, w); int f = prev_level(q->se, t), r;
    if (b > c) {
        int prefix = collect(q, t, a, c < a ? a : c, acc);
        if (prefix && prefix != HS_ECORRUPT) return prefix;
        uint32_t before = acc->count;
        int tail = collect(q, f, a > c ? a : c, b, acc);
        if (acc->count != before) acc->flags |= HS_BF_PROVISIONAL;
        return tail ? tail : prefix;
    }
    if (fa >= fb) return edge(q, t, f, a, b, acc);
    if ((r = edge(q, t, f, a, fa, acc)) && r != HS_ECORRUPT) return r;
    struct bucket_list l; int m = load_buckets(q->s, q->se, t, fa, fb, NULL, 1, &l, &q->records);
    for (size_t i = 0; i < l.n; i++) hs_bucket_merge(acc, &l.v[i]);
    free(l.v);
    if (m && m != HS_ECORRUPT) return m;
    int e = edge(q, t, f, fb, b, acc);
    return e ? e : r ? r : m;
}
static int push_bucket(hs_bucket **res, size_t *n, size_t *cap, const hs_bucket *b)
{
    void *q = grow(*res, cap, *n + 1, sizeof(**res));
    if (!q) return HS_ENOMEM;
    *res = q; (*res)[(*n)++] = *b;
    return HS_OK;
}
static int raw_part(qctx *q, int64_t a, int64_t b, int64_t w, hs_bucket **res, size_t *n, size_t *cap)
{
    int64_t g0 = floor_to(a, w), nb = (b - g0 + w - 1) / w;
    if (nb > 1000000) return HS_EINVAL;
    struct sample_list l; int r = load_samples(q->s, q->se, a, b, NULL, &l, &q->records);
    if (r && r != HS_ECORRUPT) { free(l.v); return r; }
    hs_bucket *tmp = calloc((size_t)nb, sizeof(*tmp));
    if (!tmp) { free(l.v); return HS_ENOMEM; }
    for (int64_t j = 0; j < nb; j++) hs_bucket_init(&tmp[j], g0 + j * w, w, T_RAW);
    for (size_t i = 0; i < l.n; i++) hs_bucket_add(&tmp[(l.v[i].observed_ms - g0) / w], &l.v[i]);
    int64_t live = q->se->latest.has_observed ? q->se->latest.observed.observed_ms : INT64_MIN;
    for (int64_t j = 0; j < nb && r != HS_ENOMEM; j++) {
        if (!tmp[j].count) continue;
        if (tmp[j].start_ms + w > live) tmp[j].flags |= HS_BF_PROVISIONAL;
        if (push_bucket(res, n, cap, &tmp[j])) r = HS_ENOMEM;
    }
    free(tmp); free(l.v);
    return r;
}
static int level_part(qctx *q, int t, int64_t a, int64_t b, int64_t w, hs_bucket **res, size_t *n, size_t *cap)
{
    int64_t lw = level_ms[t], fa = ceil_to(a, lw), fb = floor_to(b, lw); struct bucket_list l = {0}; int r = HS_OK;
    if (fa < fb && (r = load_buckets(q->s, q->se, t, fa, fb, NULL, 1, &l, &q->records)) && r != HS_ECORRUPT) { free(l.v); return r; }
    size_t li = 0; int64_t c = cover(q->se, t);
    for (int64_t S = floor_to(a, w); S < b; S += w) {
        if (q->records > q->max_records) { r = HS_ESTOP; break; }
        int64_t ra = S > a ? S : a, rb = S + w < b ? S + w : b; hs_bucket ob; hs_bucket_init(&ob, S, w, t);
        if (ra == S && rb == S + w && S + w <= c) {
            while (li < l.n && l.v[li].start_ms < S) li++;
            while (li < l.n && l.v[li].start_ms < S + w) hs_bucket_merge(&ob, &l.v[li++]);
        } else {
            int c = collect(q, t, ra, rb, &ob);
            if (c == HS_ESTOP || c == HS_ENOMEM || c == HS_EIO) { r = c; break; }
            if (c) r = c;
        }
        if (ob.count) { ob.start_ms = S; ob.width_ms = w; ob.level = t; if (push_bucket(res, n, cap, &ob)) { r = HS_ENOMEM; break; } }
    }
    free(l.v);
    return r;
}
struct qi_list { hs_interval *v; size_t n, cap; int64_t a, b; int err; };
static int collect_qi(void *p, const uint8_t *rec)
{
    struct qi_list *l = p; hs_interval x; get_qi(rec, &x);
    if (x.start_ms >= l->b || x.end_ms < l->a) return 0;
    void *q = grow(l->v, &l->cap, l->n + 1, sizeof(*l->v));
    if (!q) { l->err = 1; return 1; }
    l->v = q; l->v[l->n++] = x;
    return 0;
}
static int qi_cmp(const void *a, const void *b)
{
    const hs_interval *x = a, *y = b;
    return (x->start_ms > y->start_ms) - (x->start_ms < y->start_ms);
}
int hs_query(hs_store *s, const hs_query_in *in, hs_query_out *out)
{
    memset(out, 0, sizeof(*out)); out->covered_from_ms = -1;
    series *se = by_sid(s, in->sid);
    if (!se) return HS_ENOENT;
    if (in->from_ms >= in->to_ms || in->level < -1 || in->level >= HS_LEVELS || (in->level > 0 && !(se->levels >> in->level & 1))) return HS_EINVAL;
    unsigned px = in->viewport_px ? in->viewport_px : 1, v = in->max_vertices ? in->max_vertices : (px < 1000 ? 4 * px : 4000);
    int64_t budget = v / 4 ? v / 4 : 1, amp = in->max_amplification ? in->max_amplification : 8;
    qctx q = {s, se, 0, in->max_input_records ? in->max_input_records : (8u << 20) / SAMPLE_BYTES};
    int64_t from = in->from_ms, to = in->to_ms, target = (to - from + budget - 1) / budget, W; int L;
    if (target < 1) target = 1;
    if (in->level == HS_LEVEL_RAW) { L = T_RAW; W = target; }
    else if (in->level > 0) { L = in->level; W = level_ms[L] * ((target + level_ms[L] - 1) / level_ms[L]); }
    else if (raw_estimate(&q, from, to) <= v && (avail(&q, T_RAW) <= from || complete(&q, T_RAW, avail(&q, T_RAW)))) { L = T_RAW; W = target; }
    else {  /* coarsest level not wider than the target, merged by an integer factor */
        L = 0;
        for (int t = T_S10; t <= T_D1; t++) if ((se->levels >> t & 1) && level_ms[t] <= target) L = t;
        if (!L) { L = first_level(se); W = level_ms[L]; }
        else {
            int64_t k = (target + level_ms[L] - 1) / level_ms[L]; int up = next_level(se, L);
            if (k > amp && up) { L = up; k = 1; }
            W = k * level_ms[L];
        }
    }
    /* Newest part at the chosen level, older parts at coarser levels where finer ones expired. */
    struct { int t; int64_t a, b, w; } part[HS_LEVELS + 1]; int np = 0, t = L; int64_t end = to;
    while (end > from && np < HS_LEVELS + 1) {
        int64_t w = t == L ? W : t == T_RAW ? target : level_ms[t] * ((target + level_ms[t] - 1) / level_ms[t]), av = avail(&q, t);
        int64_t tail = cover(se, t);
        if (tail < av) av = tail;  /* finer open buckets also supply this level */
        int whole = av <= from || complete(&q, t, av);
        if (av < end) {
            int64_t start = whole ? from : t == T_RAW ? av : floor_to(av, w);
            if (start < from) start = from;
            if (start < end) { part[np].t = t; part[np].a = start; part[np].b = end; part[np].w = w; np++; end = start; }
        } else if (whole) end = from;   /* no data in range at this level and none expired */
        int nt = t == T_RAW ? first_level(se) : next_level(se, t);
        if (!nt) break;
        t = nt;
    }
    out->limited_by_retention = end > from; out->mixed = np > 1;
    out->level = np ? part[0].t : L; out->bucket_ms = np ? part[0].w : W;
    hs_bucket *res = NULL; size_t n = 0, cap = 0; int rc = HS_OK;
    for (int p = np - 1; p >= 0; p--) {
        int r = part[p].t == T_RAW ? raw_part(&q, part[p].a, part[p].b, part[p].w, &res, &n, &cap)
                                   : level_part(&q, part[p].t, part[p].a, part[p].b, part[p].w, &res, &n, &cap);
        if (r == HS_ESTOP) { out->truncated = 1; break; }
        if (r == HS_ENOMEM || r == HS_EIO || r == HS_EINVAL) { free(res); return r; }
        if (r) rc = r;
    }
    struct qi_list ql = {0}; ql.a = from; ql.b = to;
    int qr = scan_records(s, se, T_Q, INT64_MIN, to, NULL, collect_qi, &ql, NULL);
    if (!ql.err) scan_buffer(se, T_Q, collect_qi, &ql);
    if (ql.err) { free(ql.v); free(res); return HS_ENOMEM; }
    if (ql.n > 1) qsort(ql.v, ql.n, sizeof(*ql.v), qi_cmp);
    if (ql.n > QI_MAX) { ql.n = QI_MAX; out->intervals_truncated = 1; }
    for (size_t i = 0; i < n; i++) {
        for (size_t j = 0; j < ql.n; j++)
            if (ql.v[j].start_ms < res[i].start_ms + res[i].width_ms && ql.v[j].end_ms >= res[i].start_ms)
                res[i].flags |= ql.v[j].kind == HS_QI_LATE ? HS_BF_CLOCK : HS_BF_GAP;
        if (res[i].flags & HS_BF_PROVISIONAL) out->provisional = 1;
    }
    out->buckets = res; out->count = n; out->intervals = ql.v; out->interval_count = ql.n; out->input_records = q.records;
    if (n) out->covered_from_ms = res[0].start_ms > from ? res[0].start_ms : from;
    return rc ? rc : (qr == HS_ESTOP ? HS_OK : qr);
}
void hs_query_free(hs_query_out *out)
{
    free(out->buckets); free(out->intervals);
    out->buckets = NULL; out->intervals = NULL; out->count = out->interval_count = 0;
}

/* ---- CSV export (docs/91 §12): long table, formula-safe text fields ---- */
static void csv_text(char *out, size_t cap, size_t *len, const char *text)
{
    int quote = strpbrk(text, ",\"\r\n") != NULL, guard = strchr("=+-@\t\r", text[0]) && text[0];
    if (*len + 1 < cap && quote) out[(*len)++] = '"';
    if (*len + 1 < cap && guard) out[(*len)++] = '\'';
    for (const char *p = text; *p && *len + 2 < cap; p++) {
        if (*p == '"' && quote) out[(*len)++] = '"';
        out[(*len)++] = *p;
    }
    if (*len + 1 < cap && quote) out[(*len)++] = '"';
    out[*len] = 0;
}
static void fmt_time(int64_t ms, char *out, size_t cap)
{
    int64_t day = day_of(ms), rest = ms - day * DAY_MS; int y; unsigned m, d;
    civil_from_days(day, &y, &m, &d);
    snprintf(out, cap, "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ", y, m, d, (int)(rest / 3600000), (int)(rest / 60000 % 60),
             (int)(rest / 1000 % 60), (int)(rest % 1000));
}
static void fmt_value(const hs_sample *x, char *out, size_t cap)
{
    if (!x->has_value) { out[0] = 0; return; }
    if (isnan(x->value)) snprintf(out, cap, "NaN");
    else if (isinf(x->value)) snprintf(out, cap, x->value > 0 ? "Infinity" : "-Infinity");
    else if (x->type == PC_VALUE_BOOL) snprintf(out, cap, "%d", x->value != 0);
    else if (x->type == PC_VALUE_F32 || x->type == PC_VALUE_F64) snprintf(out, cap, "%.17g", x->value);
    else snprintf(out, cap, "%.0f", x->value);
}
struct exporter { hs_store *s; series *se; hs_write_cb write; void *ctx; };
static int export_row(void *p, const hs_sample *x)
{
    struct exporter *e = p; char line[1024], obs[32], src[32] = "", val[40]; size_t n = 0;
    fmt_time(x->observed_ms, obs, sizeof(obs)); fmt_value(x, val, sizeof(val));
    if (x->has_source) fmt_time(x->source_ms, src, sizeof(src));
    n = (size_t)snprintf(line, sizeof(line), "%s,%s,", e->s->ds[e->se->ds].id, e->se->id);
    csv_text(line, sizeof(line), &n, e->se->name);
    if (n + 1 < sizeof(line)) line[n++] = ',';
    csv_text(line, sizeof(line), &n, e->se->unit);
    int w = snprintf(line + n, sizeof(line) - n, ",%s,%s,%s,%" PRIu32 ",%" PRIu64 ",%s,%s,%s\n", type_names[x->type < 9 ? x->type : 0],
                     obs, src, x->epoch, x->seq, val, quality_names[x->quality & 3], origin_names[x->origin < 3 ? x->origin : 0]);
    if (w < 0 || (size_t)w >= sizeof(line) - n) return 1;
    return e->write(e->ctx, line, n + (size_t)w) != 0;
}
static const char csv_head[] = "dataset_id,series_id,name,unit,type,observed_at,source_at,epoch,seq,value,quality,origin\n";
const char *hs_export_csv_header(void) { return csv_head; }
int hs_export_csv_rows(hs_store *s, uint32_t sid, int64_t from_ms, int64_t to_ms, hs_write_cb write, void *ctx)
{
    series *se = by_sid(s, sid);
    if (!se) return HS_ENOENT;
    if (!write) return HS_EINVAL;
    struct exporter e = {s, se, write, ctx};
    int r = hs_query_raw(s, sid, from_ms, to_ms, export_row, &e);
    return r == HS_ESTOP ? HS_EIO : r;
}
int hs_export_csv(hs_store *s, const uint32_t *sids, size_t count, int64_t from_ms, int64_t to_ms, hs_write_cb write, void *ctx)
{
    if (!write || !count) return HS_EINVAL;
    for (size_t i = 0; i < count; i++) if (!by_sid(s, sids[i])) return HS_ENOENT;
    if (write(ctx, csv_head, sizeof(csv_head) - 1)) return HS_EIO;
    int rc = HS_OK;
    for (size_t i = 0; i < count; i++) {
        int r = hs_export_csv_rows(s, sids[i], from_ms, to_ms, write, ctx);
        if (r == HS_EIO) return r;
        if (r && !rc) rc = r;
    }
    return rc;
}
void hs_get_stats(hs_store *s, hs_stats *o)
{
    memset(o, 0, sizeof(*o)); o->raw_oldest_ms = -1;
    for (int t = 0; t < TIERS; t++) {
        o->level_bytes[t] = s->tier_bytes[t]; o->level_oldest_ms[t] = -1;
        for (size_t di = 0; di < s->nds; di++) {
            int64_t oldest = tier_oldest(&s->ds[di], t);
            if (oldest != INT64_MAX && (o->level_oldest_ms[t] < 0 || oldest < o->level_oldest_ms[t])) o->level_oldest_ms[t] = oldest;
        }
    }
    o->usage_bytes = usage(s); o->raw_bytes = s->tier_bytes[T_RAW]; o->wal_bytes = s->wal_alloc; o->quota_bytes = s->cfg.quota_bytes;
    o->wal_used_bytes = s->wal_size; o->wal_syncs = s->wal_syncs;
    for (int t = T_S10; t < TIERS; t++) o->summary_bytes += s->tier_bytes[t];
    o->committed_rec = s->committed; o->materialized_rec = s->materialized; o->pending_samples = s->npend;
    o->dropped = s->dropped; o->duplicates = s->dups; o->late = s->late; o->evicted_segments = s->evicted;
    o->evicted_summary_segments = s->evicted_sum; o->corrupt_blocks = s->corrupt_blocks;
    o->quarantined_bytes = s->quarantined; o->paused = s->paused; o->wal_corrupt = s->wal_corrupt; o->held = s->held; o->fault = s->fault;
    o->fs_free_bytes = s->fs_free; o->fs_size_bytes = s->fs_size; o->space_evicted_segments = s->space_evicted;
    o->last_space_evict_ms = s->last_space_evict;
    o->datasets = s->nds; o->series = s->nser;
    for (size_t di = 0; di < s->nds; di++) {
        int64_t oldest = raw_oldest(&s->ds[di]);
        if (oldest != INT64_MAX && (o->raw_oldest_ms < 0 || oldest < o->raw_oldest_ms)) o->raw_oldest_ms = oldest;
        o->segments += s->ds[di].nseg[T_RAW];
        for (int t = T_S10; t < TIERS; t++) o->summary_segments += s->ds[di].nseg[t];
    }
}
const char *hs_error(hs_store *s) { return s->err; }

/* ---- admission ---- */
void hs_admission_defaults(hs_admission_in *a)
{
    memset(a, 0, sizeof(*a));
    a->points = 8; a->samples_per_second = 1; a->raw_sample_bytes = SAMPLE_BYTES; a->bucket_bytes = BUCKET_BYTES;
    a->quota_bytes = 2ull * 1024 * 1024 * 1024; a->margin = 0.1; a->m1_pct = 10; a->m10_pct = 5; a->top_pct = 2;
}
static double buckets(double per_day, double cap) { return per_day < cap ? per_day : cap; }
static double span(double share, double per_day, double raw_days) { return per_day > 0 && share / per_day > raw_days ? share / per_day : raw_days; }
/* A level is kept when its buckets are wider than the sampling interval, as for a series; d1 always. */
static double kept(int t, double interval_ms) { return t == T_D1 || (double)level_ms[t] > interval_ms ? 1 : 0; }
void hs_admission(const hs_admission_in *a, hs_admission_out *o)
{
    const hs_load one = {a->points, a->samples_per_second}, *g = a->ngroups ? a->groups : &one;
    o->raw_bytes_per_day = o->s10_bytes_per_day = o->m1_bytes_per_day = o->m10_bytes_per_day = o->top_bytes_per_day = 0;
    for (size_t i = 0; i < (a->ngroups ? a->ngroups : 1); i++) {
        double per_day = g[i].samples_per_second * 86400.0, b = a->bucket_bytes * g[i].points;
        double iv = g[i].samples_per_second > 0 ? 1000 / g[i].samples_per_second : INFINITY;
        o->raw_bytes_per_day += per_day * g[i].points * a->raw_sample_bytes;
        o->s10_bytes_per_day += b * buckets(per_day, 8640) * kept(T_S10, iv);
        o->m1_bytes_per_day += b * buckets(per_day, 1440) * kept(2, iv); o->m10_bytes_per_day += b * buckets(per_day, 144) * kept(3, iv);
        o->top_bytes_per_day += b * (buckets(per_day, 24) * kept(4, iv) + buckets(per_day, 1));
    }
    double q = (double)a->quota_bytes, room = q * (1 - a->margin), fine = o->raw_bytes_per_day + o->s10_bytes_per_day;
    const double share[] = {q * a->m1_pct / 100, q * a->m10_pct / 100, q * a->top_pct / 100};
    const double rate[] = {o->m1_bytes_per_day, o->m10_bytes_per_day, o->top_bytes_per_day};
    double lo = 0, hi = fine > 0 ? room / fine : 0;   /* raw days d: fine * d + sum(max(share, rate * d)) = room */
    for (int i = 0; i < 100 && hi > 0; i++) {
        double d = (lo + hi) / 2, used = fine * d;
        for (int g = 0; g < 3; g++) if (rate[g] > 0) used += fmax(share[g], rate[g] * d);   /* a level not kept leaves its share */
        if (used > room) hi = d; else lo = d;
    }
    o->raw_days = lo;
    o->m1_days = span(share[0], rate[0], lo); o->m10_days = span(share[1], rate[1], lo); o->h1_days = span(share[2], rate[2], lo);
}
