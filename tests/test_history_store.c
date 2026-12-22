/* History storage (docs/91 §13 steps 1-2): admission arithmetic, durable writes,
 * crash recovery, damage isolation, dedupe, retention, CSV export, bucket
 * statistics on fixed data, cascaded summaries and the screen-budget planner. */
#include "history_store.h"
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DAY 86400000LL
#define HOUR 3600000LL
#define T0 1793232000000LL /* 2026-10-29T00:00:00Z */
#define MIB (1024.0 * 1024.0)
#define SEG_HDR 40

struct col { size_t n; uint32_t epoch; uint64_t seq; int ordered; hs_sample last; hs_bucket b; };
static int collect(void *p, const hs_sample *x)
{
    struct col *c = p;
    if (c->n && !(x->epoch > c->epoch || (x->epoch == c->epoch && x->seq > c->seq))) c->ordered = 0;
    c->epoch = x->epoch; c->seq = x->seq; c->last = *x; c->n++; hs_bucket_add(&c->b, x);
    return 0;
}
/* Storage order equals identity order unless a late sample went into an earlier day's segment. */
static struct col query_any(hs_store *s, uint32_t sid, int64_t from, int64_t to, int expect)
{
    struct col c = {.ordered = 1}; hs_bucket_init(&c.b, from, to - from, HS_LEVEL_RAW);
    assert(hs_query_raw(s, sid, from, to, collect, &c) == expect);
    return c;
}
static struct col query_range(hs_store *s, uint32_t sid, int64_t from, int64_t to, int expect)
{
    struct col c = query_any(s, sid, from, to, expect);
    assert(c.ordered);
    return c;
}
static struct col query(hs_store *s, uint32_t sid, int expect) { return query_range(s, sid, 0, INT64_MAX, expect); }
struct buf { char *p; size_t n, cap; };
static int buf_write(void *ctx, const char *data, size_t n)
{
    struct buf *b = ctx;
    if (b->n + n + 1 > b->cap) { b->cap = (b->n + n + 1) * 2; b->p = realloc(b->p, b->cap); assert(b->p); }
    memcpy(b->p + b->n, data, n); b->n += n; b->p[b->n] = 0;
    return 0;
}
static hs_sample mk(uint32_t sid, uint8_t type, uint32_t epoch, uint64_t seq, int64_t t, double v, uint8_t quality, int has_value)
{
    hs_sample x = {.sid = sid, .schema_rev = 1, .type = type, .quality = quality, .has_value = (uint8_t)has_value,
                   .epoch = epoch, .seq = seq, .observed_ms = t, .mono_ms = t - T0, .value = v};
    return x;
}
static hs_config cfg(const char *root, uint64_t quota)
{
    hs_config c; hs_config_defaults(&c);
    c.root = root; c.quota_bytes = quota; c.checkpoint_ms = 36000000; /* tests checkpoint explicitly */
    return c;
}
static hs_store *open_store(const hs_config *c)
{
    char err[256] = ""; hs_store *s = NULL; int r = hs_open(c, &s, err, sizeof(err));
    if (r) fprintf(stderr, "hs_open %d: %s\n", r, err);
    assert(!r && s);
    return s;
}
static int find_suffix(const char *dir, const char *suffix, char *out, size_t cap)
{
    DIR *d = opendir(dir); struct dirent *e; int found = 0;
    if (!d) return 0;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[1024]; struct stat st; snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (stat(path, &st)) continue;
        if (S_ISDIR(st.st_mode)) found = find_suffix(path, suffix, out, cap);
        else if (strlen(e->d_name) >= strlen(suffix) && !strcmp(e->d_name + strlen(e->d_name) - strlen(suffix), suffix)) {
            snprintf(out, cap, "%s", path); found = 1;
        }
    }
    closedir(d);
    return found;
}
static void append_bytes(const char *path, const void *data, size_t n)
{
    int fd = open(path, O_WRONLY | O_APPEND); assert(fd >= 0);
    assert(write(fd, data, n) == (ssize_t)n); close(fd);
}
static void flip_byte(const char *path, off_t off)
{
    int fd = open(path, O_RDWR); unsigned char c; assert(fd >= 0);
    assert(pread(fd, &c, 1, off) == 1); c ^= 0xff; assert(pwrite(fd, &c, 1, off) == 1); close(fd);
}
static off_t size_of(const char *path) { struct stat st; assert(!stat(path, &st)); return st.st_size; }
static void write_at(const char *path, off_t off, const void *data, size_t n)
{
    int fd = open(path, O_WRONLY); assert(fd >= 0); assert(pwrite(fd, data, n, off) == (ssize_t)n); close(fd);
}
/* Logical end of a WAL segment: the offset of the first empty header. */
static off_t wal_end(const char *path)
{
    int fd = open(path, O_RDONLY); assert(fd >= 0); off_t off = 0; uint8_t h[32];
    while (pread(fd, h, 32, off) == 32 && !memcmp(h, "HWAL", 4)) off += 32 + (off_t)(h[20] | h[21] << 8 | h[22] << 16 | (uint32_t)h[23] << 24);
    close(fd); return off;
}
static void make_root(char *root, size_t cap)
{
    const char *base = getenv("HS_TEST_DIR");
    snprintf(root, cap, "%s/hs-XXXXXX", base && *base ? base : "/tmp"); assert(mkdtemp(root));
}
static void remove_root(const char *root) { char cmd[600]; snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root); assert(!system(cmd)); }
static int near(double a, double b, double rel) { return fabs(a - b) <= rel * (fabs(a) > fabs(b) ? fabs(a) : fabs(b)) + 1e-12; }

/* WAL files of the store: count, and whether each is fully allocated at a fixed size. */
static int wal_files(const char *root, off_t size, ino_t *spare)
{
    char dir[600], p[1200]; snprintf(dir, sizeof(dir), "%s/wal", root);
    DIR *d = opendir(dir); assert(d); int n = 0; struct dirent *e; struct stat st;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l < 5 || strcmp(e->d_name + l - 4, ".wal")) continue;
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name); assert(!stat(p, &st));
        assert(st.st_size == size && st.st_blocks * 512 >= size);   /* zero-filled, not sparse */
        if (spare && !strcmp(e->d_name, "spare.wal")) *spare = st.st_ino;
        n++;
    }
    closedir(d); return n;
}
static void active_wal(const char *root, char *out, size_t cap)
{
    char dir[600]; snprintf(dir, sizeof(dir), "%s/wal", root); out[0] = 0;
    DIR *d = opendir(dir); assert(d); struct dirent *e;
    while ((e = readdir(d))) if (strlen(e->d_name) == 20 && (!out[0] || strcmp(e->d_name, strrchr(out, '/') + 1) > 0)) snprintf(out, cap, "%s/%s", dir, e->d_name);
    closedir(d); assert(out[0]);
}
/* docs/91 §9.3: commits rewrite preallocated pages (no size or block change), emptied segments
 * are reused, and recovery tells reused leftovers and torn writes apart from damage. */
static void test_wal_reuse(void)
{
    char root[512], ds[33], tid[33], wal[1300]; uint32_t sid; hs_stats st; struct stat a, b; ino_t spare = 0;
    make_root(root, sizeof(root));
    hs_config conf = cfg(root, 64ull << 20); conf.wal_segment_bytes = 8192;   /* 13 records of 10 samples */
    hs_store *s = open_store(&conf);
    assert(!hs_dataset_create(s, "d", ds)); assert(!hs_series_add(s, ds, "k", "k", "", PC_VALUE_F64, tid, &sid));
    int64_t t = T0; uint64_t seq = 0, total = 0;
    #define COMMITS(k) for (int c_ = 0; c_ < (k); c_++) { for (int i_ = 0; i_ < 10; i_++, t += 1000) { seq++; hs_sample x = mk(sid, PC_VALUE_F64, 1, seq, t, (double)seq, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, t)); } assert(!hs_commit(s)); total += 10; }
    COMMITS(1); active_wal(root, wal, sizeof(wal)); assert(!stat(wal, &a));
    COMMITS(5); assert(!stat(wal, &b));
    assert(a.st_ino == b.st_ino && a.st_size == 8192 && b.st_size == 8192 && a.st_blocks == b.st_blocks);   /* in place */
    COMMITS(30); assert(wal_files(root, 8192, NULL) >= 3);
    hs_get_stats(s, &st); assert(st.wal_syncs == 36 && st.wal_bytes == (uint64_t)wal_files(root, 8192, NULL) * 8192);
    assert(!hs_checkpoint(s, t)); assert(wal_files(root, 8192, &spare) == 2 && spare);   /* active + spare */
    /* Fill the active segment: the next one is the spare, renamed, its old records left behind. */
    for (int k = 0; k < 20; k++) {
        COMMITS(1); hs_get_stats(s, &st);
        if (st.wal_used_bytes == 32 + 560) break;
    }
    active_wal(root, wal, sizeof(wal)); assert(!stat(wal, &a)); assert(a.st_ino == spare && wal_files(root, 8192, NULL) == 2);
    COMMITS(3);
    hs_abandon(s); s = open_store(&conf); hs_get_stats(s, &st);   /* crash inside the reused segment */
    assert(!st.wal_corrupt && st.quarantined_bytes == 0 && query(s, sid, HS_OK).n == total);
    COMMITS(2); assert(query(s, sid, HS_OK).n == total);
    /* Torn last write over the end marker of a reused segment: set aside up to the next intact
     * leftover record (the rest of the overwritten leftover goes with it), cleared, numbering
     * continues behind it. */
    hs_abandon(s); active_wal(root, wal, sizeof(wal)); off_t torn = wal_end(wal); write_at(wal, torn, "HWAL-torn-tail", 14);
    s = open_store(&conf); hs_get_stats(s, &st);
    assert(st.quarantined_bytes >= 14 && st.quarantined_bytes <= 32 + 560 && !st.wal_corrupt && wal_end(wal) == torn);
    COMMITS(4); hs_abandon(s); s = open_store(&conf); hs_get_stats(s, &st);
    assert(st.quarantined_bytes == 0 && !st.wal_corrupt && query(s, sid, HS_OK).n == total);
    /* An earlier, unpreallocated segment (cut at its last record) replays; writing moves to a new one. */
    COMMITS(2); hs_abandon(s); active_wal(root, wal, sizeof(wal)); assert(!truncate(wal, wal_end(wal)));
    s = open_store(&conf); assert(query(s, sid, HS_OK).n == total);
    COMMITS(1); assert(wal_files(root, 8192, NULL) >= 1); assert(query(s, sid, HS_OK).n == total);
    #undef COMMITS
    assert(!hs_close(s)); remove_root(root);
}
/* Free-space floor of the file system (history on the root partition, docs/91 §9.2): below it the
 * oldest raw goes, whole chunks, until free space is one percent above the floor, and writing
 * never stops. Nothing goes for age. statvfs is stood in for. */
static uint64_t fake_free, fake_size;
static int fake_space(void *ctx, uint64_t *free_bytes, uint64_t *size_bytes) { (void)ctx; *free_bytes = fake_free; *size_bytes = fake_size; return 0; }
static void test_space_floor(void)
{
    char root[512], ds[33], tid[33]; uint32_t sid; hs_stats st;
    make_root(root, sizeof(root));
    hs_config conf = cfg(root, 1ull << 30); conf.min_free_pct = 10; conf.space = fake_space; conf.wal_segment_bytes = 65536;
    fake_size = 1ull << 20; fake_free = fake_size / 2;
    hs_store *s = open_store(&conf);
    assert(!hs_dataset_create(s, "d", ds)); assert(!hs_series_add(s, ds, "k", "k", "", PC_VALUE_F64, tid, &sid));
    assert(!hs_series_contract(s, sid, 10000, 0));
    uint32_t inactive; char retired_id[33];
    assert(!hs_series_add(s, ds, "inactive", "inactive", "", PC_VALUE_F64, retired_id, &inactive));
    hs_sample old = mk(inactive, PC_VALUE_F64, 1, 1, T0 + 12000, 0, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &old, 1, T0 + 12000));
    int64_t t = T0; uint64_t seq = 0;
    for (int day = 0; day < 4; day++) {
        for (int i = 0; i < 8640; i++, t += 10000) { hs_sample x = mk(sid, PC_VALUE_F64, 1, ++seq, t, i, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, t)); if (i % 1000 == 999) assert(!hs_commit(s)); }
        assert(!hs_checkpoint(s, t));
    }
    assert(!hs_tick(s, t)); hs_get_stats(s, &st);
    assert(st.raw_oldest_ms == T0 && !st.space_evicted_segments && st.fs_free_bytes == fake_size / 2);
    /* One byte short of the floor: the oldest raw day goes, nothing more. */
    fake_free = fake_size / 100 * 10 - 1;
    assert(!hs_tick(s, t + 1)); hs_get_stats(s, &st);
    assert(st.raw_oldest_ms == T0 + DAY && st.space_evicted_segments == 1 && st.last_space_evict_ms == t + 1 && !st.paused);
    assert(st.level_oldest_ms[HS_LEVEL_RAW] == T0 + DAY && st.level_oldest_ms[HS_LEVEL_M1] == T0 && st.level_bytes[HS_LEVEL_RAW] == st.raw_bytes);
    assert(hs_level_oldest(s, inactive, HS_LEVEL_RAW) == -1);
    assert(hs_raw_expired(s, inactive, T0 + 12000, T0 + 13000, -1));
    assert(!hs_raw_expired(s, inactive, T0 - 2 * DAY, T0 - DAY, -1));
    assert(hs_raw_expired(s, sid, T0, T0 + DAY, T0 + DAY));
    assert(!hs_raw_expired(s, sid, T0 + DAY, T0 + 2 * DAY, T0 + DAY));
    hs_sample x = mk(sid, PC_VALUE_F64, 1, ++seq, t + 10000, 1, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &x, 1, t + 10000)); assert(!hs_commit(s));
    fake_free = fake_size / 2; assert(!hs_tick(s, t + 20000)); hs_get_stats(s, &st);
    assert(st.raw_oldest_ms == T0 + DAY && st.space_evicted_segments == 1);
    assert(query(s, sid, HS_OK).seq == seq);
    assert(!hs_close(s)); remove_root(root);
}
/* Deleting one dataset: the other keeps every sample, the deleted one does not come back from the
 * WAL or the checkpoint after a crash, its files go, and a deletion cut short is finished at open. */
static void test_dataset_delete(void)
{
    char root[512], a[33], b[33], ta[33], tb[33], path[1100]; uint32_t sa, sb; hs_stats st;
    make_root(root, sizeof(root));
    hs_config conf = cfg(root, 64ull << 20); hs_store *s = open_store(&conf);
    assert(!hs_dataset_create(s, "keep", a)); assert(!hs_series_add(s, a, "k", "k", "", PC_VALUE_F64, ta, &sa));
    assert(!hs_dataset_create(s, "drop", b)); assert(!hs_series_add(s, b, "k", "k", "", PC_VALUE_F64, tb, &sb));
    for (int i = 0; i < 3000; i++) {
        hs_sample x[2] = {mk(sa, PC_VALUE_F64, 1, (uint64_t)i + 1, T0 + i * 1000LL, i, PC_VALUE_GOOD, 1), mk(sb, PC_VALUE_F64, 1, (uint64_t)i + 1, T0 + i * 1000LL, -i, PC_VALUE_GOOD, 1)};
        assert(!hs_append(s, x, 2, T0 + i * 1000LL));
        if (i == 1999) assert(!hs_checkpoint(s, T0 + i * 1000LL));   /* the last 1000 only in the WAL */
    }
    hs_get_stats(s, &st); uint64_t before = st.usage_bytes;
    assert(hs_dataset_delete(s, "00000000000000000000000000000000") == HS_ENOENT);
    assert(!hs_dataset_delete(s, b)); hs_get_stats(s, &st);
    assert(st.datasets == 1 && st.series == 1 && st.usage_bytes < before);
    snprintf(path, sizeof(path), "%s/datasets/%s", root, b); assert(access(path, F_OK));
    assert(query(s, sa, HS_OK).n == 3000); hs_dataset_info d; assert(hs_dataset_get(s, b, &d) == HS_ENOENT);
    hs_abandon(s); s = open_store(&conf); hs_get_stats(s, &st);   /* crash: the WAL still holds samples of both */
    assert(st.datasets == 1 && st.series == 1 && query(s, sa, HS_OK).n == 3000 && hs_dataset_get(s, b, &d) == HS_ENOENT);
    char t2[33]; uint32_t s2; assert(!hs_series_add(s, a, "k2", "k2", "", PC_VALUE_F64, t2, &s2)); assert(s2 > sb);   /* numbers are not reused */
    assert(!hs_close(s));
    snprintf(path, sizeof(path), "%s/datasets/%s.deleted", root, b); assert(!mkdir(path, 0700));
    snprintf(path, sizeof(path), "%s/datasets/%s.deleted/raw", root, b); assert(!mkdir(path, 0700));
    s = open_store(&conf); snprintf(path, sizeof(path), "%s/datasets/%s.deleted", root, b); assert(access(path, F_OK));
    assert(!hs_close(s)); remove_root(root);
}
/* One writer per store; several sources at their own rates add up (the page's estimates). */
static void test_lock_and_load(void)
{
    char root[512], error[256]; make_root(root, sizeof(root));
    hs_config conf = cfg(root, 64ull << 20); hs_store *s = open_store(&conf), *t = NULL;
    assert(hs_open(&conf, &t, error, sizeof(error)) == HS_EBUSY && !t && strstr(error, "in use"));
    assert(!hs_close(s)); s = open_store(&conf); assert(!hs_close(s)); remove_root(root);
    hs_admission_in a; hs_admission_out o, one; hs_admission_defaults(&a); hs_admission(&a, &one);   /* 8 points at 1 Hz */
    hs_load halves[] = {{4, 1}, {4, 1}}; a.groups = halves; a.ngroups = 2; hs_admission(&a, &o);
    assert(fabs(o.raw_days - one.raw_days) < 1e-6 && fabs(o.s10_bytes_per_day - one.s10_bytes_per_day) < 1e-6);
    hs_load mixed[] = {{8, 1}, {8, 0.1}}; a.groups = mixed; hs_admission(&a, &o);   /* the 10 s source has no s10 */
    assert(fabs(o.s10_bytes_per_day - one.s10_bytes_per_day) < 1e-6 && fabs(o.raw_bytes_per_day - one.raw_bytes_per_day * 1.1) < 1);
    assert(o.raw_days < one.raw_days && o.m1_bytes_per_day > one.m1_bytes_per_day);
}
static void test_admission(void)
{
    hs_admission_in a; hs_admission_out o; hs_admission_defaults(&a);
    const struct { unsigned mib, points; double hz, raw, m1, m10, h1; } rows[] = {   /* docs/91 §9 table */
        {1024, 8, 1, 14.6, 43.2, 215.8, 497.1}, {1600, 8, 1, 22.8, 67.4, 337.1, 776.7},
        {2048, 8, 1, 29.2, 86.3, 431.5, 994.2}, {3072, 8, 1, 43.8, 129.5, 647.3, 1491.3},
        {1600, 16, 1, 11.4, 33.7, 168.6, 388.4}, {1600, 8, 0.2, 54.0, 67.4, 337.1, 776.7},
        {1600, 8, 0.1, 219.0, 219.0, 337.1, 776.7}};
    for (size_t i = 0; i < sizeof(rows) / sizeof(*rows); i++) {
        a.quota_bytes = (uint64_t)rows[i].mib << 20; a.points = rows[i].points; a.samples_per_second = rows[i].hz;
        hs_admission(&a, &o);
        assert(fabs(o.raw_days - rows[i].raw) < 0.06 && fabs(o.m1_days - rows[i].m1) < 0.06);
        assert(fabs(o.m10_days - rows[i].m10) < 0.06 && fabs(o.h1_days - rows[i].h1) < 0.06);
        assert(o.m1_days >= o.raw_days && o.m10_days >= o.m1_days && o.h1_days >= o.m10_days);
    }
    hs_admission_defaults(&a); hs_admission(&a, &o);   /* 8 points at 1 Hz, as measured on the target gateway */
    assert(fabs(o.raw_bytes_per_day / MIB - 36.91) < 0.01 && fabs(o.s10_bytes_per_day / MIB - 14.24) < 0.01 && fabs(o.m1_bytes_per_day / MIB - 2.37) < 0.01);
    a.samples_per_second = 0.001; hs_admission(&a, &o);   /* slow sources: the shares outlast raw, which takes the rest */
    assert(o.raw_days > 1000 && o.m1_days == o.raw_days && o.h1_days == o.raw_days);
    a.quota_bytes = 1u << 20; a.samples_per_second = 1; a.m1_pct = 60; a.m10_pct = 30; hs_admission(&a, &o);
    assert(o.raw_days == 0);   /* shares alone exceed the room */
}

/* docs/91 §5.1 and §13: fixed data, exact statistics and M4 points. */
static void test_buckets(void)
{
    hs_bucket b; hs_point v[4];
    hs_bucket_init(&b, T0, 10000, HS_LEVEL_S10);   /* nine 20s and one 100: the mean says 28, the bucket keeps 100 */
    for (int i = 0; i < 10; i++) { hs_sample x = mk(1, PC_VALUE_F64, 1, (uint64_t)i + 1, T0 + i * 1000, i == 4 ? 100 : 20, PC_VALUE_GOOD, 1); hs_bucket_add(&b, &x); }
    assert(b.count == 10 && b.nval == 10 && near(b.mean, 28, 1e-15) && near(b.m2, 5760, 1e-12));
    assert(b.max.value == 100 && b.max.t_ms == T0 + 4000 && b.min.value == 20 && b.min.t_ms == T0 && b.last.t_ms == T0 + 9000);
    assert(b.transitions == 2 && near(b.tv, 160, 1e-15));
    assert(hs_bucket_vertices(&b, v) == 3 && v[0].t_ms == T0 && v[1].value == 100 && v[2].t_ms == T0 + 9000);
    hs_bucket_init(&b, T0, 10000, HS_LEVEL_S10);   /* maximum before minimum keeps time order */
    const double seq4[] = {5, 9, 1, 5};
    for (int i = 0; i < 4; i++) { hs_sample x = mk(1, PC_VALUE_F64, 1, (uint64_t)i + 1, T0 + i * 1000, seq4[i], PC_VALUE_GOOD, 1); hs_bucket_add(&b, &x); }
    assert(hs_bucket_vertices(&b, v) == 4 && v[0].value == 5 && v[1].value == 9 && v[2].value == 1 && v[3].value == 5 && v[3].t_ms == T0 + 3000);
    hs_bucket_init(&b, T0, 10000, HS_LEVEL_S10);   /* same millisecond: identity decides order */
    hs_sample s1 = mk(1, PC_VALUE_F64, 1, 1, T0, 1, PC_VALUE_GOOD, 1), s2 = mk(1, PC_VALUE_F64, 1, 2, T0, 3, PC_VALUE_GOOD, 1);
    hs_bucket_add(&b, &s1); hs_bucket_add(&b, &s2);
    assert(b.first.seq == 1 && b.last.seq == 2 && hs_bucket_vertices(&b, v) == 2 && v[0].seq == 1 && v[1].seq == 2);
    hs_bucket_init(&b, T0, 10000, HS_LEVEL_S10);   /* switch: transitions and duty */
    const double sw[] = {0, 1, 1, 0, 1};
    for (int i = 0; i < 5; i++) { hs_sample x = mk(1, PC_VALUE_BOOL, 1, (uint64_t)i + 1, T0 + i * 1000, sw[i], PC_VALUE_GOOD, 1); hs_bucket_add(&b, &x); }
    assert(b.transitions == 3 && near(b.mean, 0.6, 1e-15));
    hs_bucket_init(&b, T0, 10000, HS_LEVEL_S10);   /* failures, uncertain and non-finite values stay out of the statistics */
    hs_sample q[4] = {mk(1, PC_VALUE_F64, 1, 1, T0, 0, PC_VALUE_BAD, 0), mk(1, PC_VALUE_F64, 1, 2, T0 + 1, 999, PC_VALUE_UNCERTAIN, 1),
                      mk(1, PC_VALUE_F64, 1, 3, T0 + 2, NAN, PC_VALUE_GOOD, 1), mk(1, PC_VALUE_F64, 1, 4, T0 + 3, 5, PC_VALUE_GOOD, 1)};
    for (int i = 0; i < 4; i++) hs_bucket_add(&b, &q[i]);
    assert(b.count == 4 && b.good == 2 && b.bad == 1 && b.uncertain == 1 && b.nval == 1 && b.max.value == 5 && (b.flags & HS_BF_NONFINITE));
    assert(b.first_quality == PC_VALUE_BAD && b.last_quality == PC_VALUE_GOOD && b.last_seq == 4);

    /* Merging uneven pieces equals one pass over all samples. */
    hs_bucket whole, merged, part; uint32_t lcg = 12345; const int cut[] = {0, 13, 140, 141, 500, 777, 990, 1000};
    hs_bucket_init(&whole, T0, DAY, HS_LEVEL_D1); hs_bucket_init(&merged, T0, DAY, HS_LEVEL_D1);
    hs_sample xs[1000];
    for (int i = 0; i < 1000; i++) {
        lcg = lcg * 1103515245u + 12345u; int bad = i % 37 == 5;
        xs[i] = mk(1, PC_VALUE_F64, 1, (uint64_t)i + 1, T0 + i * 1000, (double)(lcg >> 8 & 2047) / 10.0 - 100, bad ? PC_VALUE_BAD : PC_VALUE_GOOD, !bad);
        hs_bucket_add(&whole, &xs[i]);
    }
    for (int c = 0; c < 7; c++) {
        hs_bucket_init(&part, T0, 1000, HS_LEVEL_S10);
        for (int i = cut[c]; i < cut[c + 1]; i++) hs_bucket_add(&part, &xs[i]);
        hs_bucket_merge(&merged, &part);
    }
    assert(merged.count == whole.count && merged.nval == whole.nval && merged.good == whole.good && merged.bad == whole.bad);
    assert(near(merged.mean, whole.mean, 1e-12) && near(merged.m2, whole.m2, 1e-9) && near(merged.tv, whole.tv, 1e-12));
    assert(merged.transitions == whole.transitions && merged.min.seq == whole.min.seq && merged.max.seq == whole.max.seq);
    assert(merged.first.seq == whole.first.seq && merged.last.seq == whole.last.seq && merged.last_seq == whole.last_seq);
}

static int64_t sum_counts(const hs_query_out *o) { int64_t n = 0; for (size_t i = 0; i < o->count; i++) n += o->buckets[i].count; return n; }
static double max_value(const hs_query_out *o, int64_t *at)
{
    double m = -INFINITY;
    for (size_t i = 0; i < o->count; i++) if (o->buckets[i].nval && o->buckets[i].max.value > m) { m = o->buckets[i].max.value; if (at) *at = o->buckets[i].max.t_ms; }
    return m;
}
static hs_query_out run(hs_store *s, uint32_t sid, int64_t from, int64_t to, unsigned px, int level)
{
    hs_query_in in = {.sid = sid, .from_ms = from, .to_ms = to, .viewport_px = px, .level = level}; hs_query_out o;
    int r = hs_query(s, &in, &o);
    if (r) fprintf(stderr, "hs_query %d: %s\n", r, hs_error(s));
    assert(!r);
    return o;
}
static double signal(int64_t i)
{
    if (i == 12 * 3600) return 1000;                        /* day 0 12:00:00 */
    if (i == DAY / 1000 + 10 * 3600 + 3 * 60 + 11) return 1e6;  /* day 1 10:03:11, just outside the boundary query */
    if (i == DAY / 1000 + 10 * 3600 + 3 * 60 + 13) return 5e5;  /* day 1 10:03:13, just inside */
    return 50 + 10 * sin(2 * M_PI * (double)i / 3600.0);
}
static void ingest(hs_store *s, uint32_t sid, uint64_t *seq, int64_t first, int64_t count, int64_t *t_out)
{
    for (int64_t i = 0; i < count; i++) {
        int64_t k = first + i, t = T0 + k * 1000; int bad = k >= DAY / 1000 + 3 * 3600 && k < DAY / 1000 + 3 * 3600 + 30;
        hs_sample x = mk(sid, PC_VALUE_F64, 1, ++*seq, t, signal(k), bad ? PC_VALUE_BAD : PC_VALUE_GOOD, !bad);
        assert(!hs_append(s, &x, 1, t));
        if (k % 1000 == 999) assert(!hs_tick(s, t + 1));
        *t_out = t;
    }
}

/* docs/91 §5, §7 and §13 step 2: cascaded summaries, planner choices, exact
 * boundaries, provisional tail, regeneration, quality intervals and contracts. */
static void test_rollup(void)
{
    char root[512], ds[33], id[33], path[1100]; uint32_t a; uint64_t seq = 0; int64_t t = 0; hs_stats st;
    make_root(root, sizeof(root));
    hs_config conf = cfg(root, 1ull << 30);
    hs_store *s = open_store(&conf);
    assert(!hs_dataset_create(s, "rollup", ds)); assert(!hs_series_add(s, ds, "a", "a", "", PC_VALUE_F64, id, &a));
    ingest(s, a, &seq, 0, 2 * DAY / 1000, &t);
    assert(!hs_checkpoint(s, t + 120000));

    /* 24 h at 960 px: 1 440 minute buckets merged by two, 720 output buckets, the spike kept. */
    hs_query_out o = run(s, a, T0, T0 + DAY, 960, -1); int64_t at = 0;
    assert(o.level == HS_LEVEL_M1 && o.bucket_ms == 120000 && o.count == 720 && !o.mixed && !o.provisional && !o.limited_by_retention);
    assert(sum_counts(&o) == 86400 && max_value(&o, &at) == 1000 && at == T0 + 12 * HOUR);
    hs_query_free(&o);
    /* 2 h: 7 200 raw points exceed the budget, 720 ten-second buckets. */
    o = run(s, a, T0 + HOUR, T0 + 3 * HOUR, 960, -1);
    assert(o.level == HS_LEVEL_S10 && o.bucket_ms == 10000 && o.count == 720 && sum_counts(&o) == 7200); hs_query_free(&o);
    /* 10 min: raw points fit the budget and are returned one per bucket. */
    o = run(s, a, T0 + 5 * HOUR, T0 + 5 * HOUR + 600000, 960, -1);
    assert(o.level == HS_LEVEL_RAW && o.count == 600 && sum_counts(&o) == 600); hs_query_free(&o);
    /* A year: hours would need ten-fold merging, so whole days are used; before the first sample nothing is invented,
     * and an empty stretch before recording started is not reported as expired data. */
    o = run(s, a, T0 - 300 * DAY, T0 + 65 * DAY, 960, -1);
    assert(o.level == HS_LEVEL_D1 && o.count == 2 && sum_counts(&o) == 2 * 86400 && !o.limited_by_retention && o.covered_from_ms == T0);
    hs_query_free(&o);
    /* Arbitrary boundaries 10:03:12-10:17:47: edge buckets come from finer data, so the spike one second outside is excluded. */
    int64_t from = T0 + DAY + 10 * HOUR + 3 * 60000 + 12000, to = T0 + DAY + 10 * HOUR + 17 * 60000 + 47000;
    o = run(s, a, from, to, 1000, HS_LEVEL_M1);
    assert(o.level == HS_LEVEL_M1 && o.bucket_ms == 60000 && sum_counts(&o) == 875 && max_value(&o, &at) == 5e5 && at == from + 1000);
    for (size_t i = 0; i < o.count; i++) assert(!(o.buckets[i].flags & HS_BF_PARTIAL));
    hs_query_free(&o);
    /* The failed stretch counts as bad samples without values. */
    o = run(s, a, T0 + DAY + 3 * HOUR, T0 + DAY + 3 * HOUR + 60000, 1000, HS_LEVEL_M1);
    assert(o.count == 1 && o.buckets[0].bad == 30 && o.buckets[0].nval == 30); hs_query_free(&o);

    /* The open tail is provisional and counted once before and after it closes. */
    ingest(s, a, &seq, 2 * DAY / 1000, 30, &t); assert(!hs_commit(s));
    o = run(s, a, T0 + 2 * DAY - 570000, T0 + 2 * DAY + 30000, 1000, HS_LEVEL_S10);
    assert(o.provisional && sum_counts(&o) == 600); hs_query_free(&o);
    assert(!hs_tick(s, t + 200000));
    o = run(s, a, T0 + 2 * DAY - 570000, T0 + 2 * DAY + 30000, 1000, HS_LEVEL_S10);
    assert(!o.provisional && sum_counts(&o) == 600); hs_query_free(&o);

    /* Crash with open and buffered buckets: everything is regenerated from finer data, nothing twice. */
    ingest(s, a, &seq, 2 * DAY / 1000 + 30, 300, &t); assert(!hs_commit(s));
    hs_abandon(s); s = open_store(&conf);
    o = run(s, a, T0, T0 + 3 * DAY, 1000, HS_LEVEL_D1);
    assert(o.count == 3 && sum_counts(&o) == 2 * 86400 + 330);
    struct col day0 = query_range(s, a, T0, T0 + DAY, HS_OK);
    assert(o.buckets[0].count == day0.b.count && o.buckets[0].nval == day0.b.nval && near(o.buckets[0].mean, day0.b.mean, 1e-12));
    assert(near(o.buckets[0].m2, day0.b.m2, 1e-9) && o.buckets[0].max.seq == day0.b.max.seq && o.buckets[0].min.seq == day0.b.min.seq);
    hs_query_free(&o);
    ingest(s, a, &seq, 2 * DAY / 1000 + 330, 100, &t); assert(!hs_commit(s)); assert(!hs_debug_flush_blocks(s));
    hs_abandon(s); s = open_store(&conf);
    o = run(s, a, T0, T0 + 3 * DAY, 1000, HS_LEVEL_D1); assert(sum_counts(&o) == 2 * 86400 + 430); hs_query_free(&o);
    o = run(s, a, T0, T0 + 3 * DAY, 1000, HS_LEVEL_H1); assert(sum_counts(&o) == 2 * 86400 + 430); hs_query_free(&o);

    /* A late sample stays in raw only and is reported; an epoch change breaks the line. */
    hs_sample late = mk(a, PC_VALUE_F64, 1, ++seq, t - 30 * 60000, 7, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &late, 1, t)); assert(!hs_commit(s));
    hs_sample next = mk(a, PC_VALUE_F64, 2, 1, t + 1000, 8, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &next, 1, t + 1000)); assert(!hs_commit(s));
    hs_get_stats(s, &st); assert(st.late == 1);
    o = run(s, a, T0 + 2 * DAY - HOUR, t + 2000, 1000, HS_LEVEL_S10);
    assert(sum_counts(&o) == 3600 + 430 + 1);   /* the late sample (day 1 23:37) is not summarized; the new epoch is */
    int late_seen = 0, epoch_seen = 0, clock_flag = 0;
    for (size_t i = 0; i < o.interval_count; i++) { late_seen |= o.intervals[i].kind == HS_QI_LATE; epoch_seen |= o.intervals[i].kind == HS_QI_EPOCH; }
    for (size_t i = 0; i < o.count; i++) clock_flag |= !!(o.buckets[i].flags & HS_BF_CLOCK);
    assert(late_seen && epoch_seen && clock_flag); hs_query_free(&o);
    struct col raw = query_any(s, a, T0 + 2 * DAY - HOUR, t + 2000, HS_OK);
    assert(raw.n == 3600 + 430 + 1 + 1 && !raw.ordered);   /* raw keeps the late sample, in its day's segment */

    /* Contract: silences longer than max_gap become intervals. */
    char id2[33]; uint32_t g; int64_t base = T0 + 3 * DAY;
    assert(!hs_series_add(s, ds, "g", "g", "", PC_VALUE_F64, id2, &g)); assert(!hs_series_contract(s, g, 1000, 5000));
    uint64_t gs = 0;
    for (int i = 0; i < 180; i++) {
        if (i >= 60 && i < 120) continue;
        hs_sample x = mk(g, PC_VALUE_F64, 1, ++gs, base + i * 1000, i, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, base + i * 1000));
    }
    assert(!hs_commit(s)); assert(!hs_series_contract(s, g, 2000, 5000));
    o = run(s, g, base, base + 180000, 1000, HS_LEVEL_S10);
    assert(o.interval_count == 1 && o.intervals[0].kind == HS_QI_GAP && o.intervals[0].start_ms == base + 59000 && o.intervals[0].end_ms == base + 120000);
    int gap_flags = 0; for (size_t i = 0; i < o.count; i++) gap_flags += !!(o.buckets[i].flags & HS_BF_GAP);
    assert(gap_flags == 2 && sum_counts(&o) == 120); hs_query_free(&o);

    /* A 10 s source gets no ten-second level at all. */
    char ds2[33], id3[33]; uint32_t c;
    assert(!hs_dataset_create(s, "slow", ds2)); assert(!hs_series_add(s, ds2, "c", "c", "", PC_VALUE_F64, id3, &c));
    assert(!hs_series_contract(s, c, 10000, 0));
    uint64_t cs = 0;
    for (int i = 0; i < 720; i++) { hs_sample x = mk(c, PC_VALUE_F64, 1, ++cs, base + i * 10000, i, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, base)); }
    assert(!hs_checkpoint(s, base + 2 * HOUR + 120000));
    snprintf(path, sizeof(path), "%s/datasets/%s/s10", root, ds2); assert(access(path, F_OK));
    snprintf(path, sizeof(path), "%s/datasets/%s/m1", root, ds2); assert(!access(path, F_OK));
    assert(hs_query(s, &(hs_query_in){.sid = c, .from_ms = base, .to_ms = base + HOUR, .viewport_px = 100, .level = HS_LEVEL_S10}, &o) == HS_EINVAL);
    o = run(s, c, base, base + 2 * HOUR, 1000, HS_LEVEL_M1); assert(o.count == 120 && sum_counts(&o) == 720); hs_query_free(&o);

    /* Input budget: the answer says it is cut instead of pretending to be complete. */
    hs_query_in in = {.sid = a, .from_ms = T0, .to_ms = T0 + 2 * DAY, .viewport_px = 1000, .level = HS_LEVEL_S10, .max_input_records = 1000};
    assert(!hs_query(s, &in, &o) && o.truncated && sum_counts(&o) < 2 * 86400); hs_query_free(&o);

    /* Finer levels gone for space: one raw chunk per tick below the floor, oldest first; s10 follows
     * raw; edges fall back to whole minutes marked partial. */
    assert(!hs_close(s)); conf.min_free_pct = 10; conf.space = fake_space; fake_size = 1ull << 20; fake_free = fake_size / 100 * 10 - 1;
    s = open_store(&conf);
    for (int i = 0; i < 10; i++) { hs_get_stats(s, &st); if (st.raw_oldest_ms >= T0 + 2 * DAY) break; assert(!hs_tick(s, base + 3 * HOUR + i)); }
    hs_get_stats(s, &st); fake_free = fake_size / 2;
    assert(st.raw_oldest_ms == T0 + 2 * DAY && st.evicted_segments == 3 && st.evicted_summary_segments == 2);
    assert(st.level_oldest_ms[HS_LEVEL_S10] == T0 + 2 * DAY && st.level_oldest_ms[HS_LEVEL_M1] == T0);
    o = run(s, a, from, to, 1000, HS_LEVEL_M1);
    int partial = 0; for (size_t i = 0; i < o.count; i++) partial += !!(o.buckets[i].flags & HS_BF_PARTIAL);
    assert(partial == 2 && sum_counts(&o) == 900 && max_value(&o, NULL) == 1e6); hs_query_free(&o);
    o = run(s, a, T0 + HOUR, T0 + 3 * HOUR, 960, -1);   /* the 2 h view that used s10 now uses minutes */
    assert(o.level == HS_LEVEL_M1 && sum_counts(&o) == 7200); hs_query_free(&o);
    assert(!hs_close(s)); remove_root(root);
}

/* Catalog for the acquisition binding (docs/91 §3): source binding, renames,
 * schema revisions, enumeration across reopen, max-gap updates and queue drops. */
static void test_catalog(void)
{
    char root[512], ds[33], found[33], sid_text[33], rid[33]; uint32_t sid, rev, look;
    make_root(root, sizeof(root));
    hs_config conf = cfg(root, 64ull << 20);
    hs_store *s = open_store(&conf);
    assert(!hs_dataset_create(s, "1 号空压机", ds) && !hs_dataset_update(s, ds, NULL, "inst-a"));
    assert(!hs_dataset_find_source(s, "inst-a", found) && !strcmp(found, ds));
    assert(hs_dataset_find_source(s, "inst-b", found) == HS_ENOENT && hs_dataset_find_source(s, "", found) == HS_ENOENT);
    hs_series_spec spec = {.key = "p", .name = "出口压力", .unit = "MPa", .schema = "v1:a", .type = PC_VALUE_F64, .expected_ms = 1000, .max_gap_ms = 8000};
    assert(!hs_series_create(s, ds, &spec, sid_text, &sid));
    hs_series_info si; assert(!hs_series_info_get(s, sid, &si));
    assert(!strcmp(si.schema, "v1:a") && si.expected_ms == 1000 && si.max_gap_ms == 8000 && si.schema_rev == 1 && !si.retired);
    assert((si.levels & 1u) && (si.levels >> HS_LEVEL_S10 & 1) && (si.levels >> HS_LEVEL_D1 & 1));
    assert(hs_series_update(s, sid, NULL, "v1:b") == HS_EINVAL);           /* conversion change needs a revision */
    assert(!hs_series_update(s, sid, "排气压力", "v1:a"));
    uint64_t seq = 0; hs_sample x[3];
    for (int i = 0; i < 3; i++) x[i] = mk(sid, PC_VALUE_F64, 1, ++seq, T0 + i * 1000, 0.5 + i, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, x, 3, T0 + 3000) && !hs_commit(s));
    assert(!hs_series_contract(s, sid, 12000, 41000));
    assert(!hs_series_info_get(s, sid, &si) && si.expected_ms == 12000 && si.max_gap_ms == 41000);
    assert(si.levels >> HS_LEVEL_S10 & 1);    /* the existing summary grid survives slower polling */
    /* Lost in the queue: the next accepted sample closes a DROPPED interval. */
    assert(!hs_note_dropped(s, sid, T0 + 3000, T0 + 5000, 3));
    x[0] = mk(sid, PC_VALUE_F64, 1, ++seq, T0 + 6000, 9, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, x, 1, T0 + 6000) && !hs_commit(s));
    hs_query_out o = run(s, sid, T0, T0 + 10000, 1000, HS_LEVEL_RAW);
    assert(o.interval_count == 1 && o.intervals[0].kind == HS_QI_DROPPED && o.intervals[0].start_ms == T0 + 3000 && o.intervals[0].end_ms == T0 + 5000);
    hs_query_free(&o);
    /* "Last hour" of a series recorded for seconds: raw, not mixed, nothing expired. */
    o = run(s, sid, T0 + 7000 - HOUR, T0 + 7000, 960, -1);
    assert(o.level == HS_LEVEL_RAW && !o.mixed && !o.limited_by_retention && sum_counts(&o) == 4); hs_query_free(&o);
    o = run(s, sid, T0 - 2 * HOUR, T0 - HOUR, 960, -1);
    assert(!o.count && !o.mixed && !o.limited_by_retention); hs_query_free(&o);
    hs_latest_info li; assert(!hs_latest(s, sid, &li) && li.dropped == 3 && li.observed.seq == seq);
    /* A new unit is a new revision of the same key; the old one keeps its data. */
    hs_series_spec next = spec; next.unit = "kPa"; next.schema = "v1:c";
    assert(!hs_series_revise(s, sid, &next, rid, &rev) && rev != sid && strcmp(rid, sid_text));
    assert(hs_series_revise(s, sid, &next, rid, &look) == HS_EINVAL);    /* already superseded */
    assert(!hs_series_lookup(s, ds, "p", &look) && look == rev);
    assert(!hs_series_info_get(s, sid, &si) && si.retired && !strcmp(si.name, "排气压力"));
    assert(!hs_series_info_get(s, rev, &si) && !si.retired && si.schema_rev == 2 && !strcmp(si.unit, "kPa"));
    assert(hs_series_create(s, ds, &spec, rid, &look) == HS_EDUP);
    assert(!hs_close(s));
    s = open_store(&conf);
    assert(hs_dataset_count(s) == 1 && hs_series_count(s) == 2);
    hs_dataset_info di; assert(!hs_dataset_at(s, 0, &di) && !strcmp(di.source, "inst-a") && di.series == 2 && di.current_series == 1);
    assert(di.oldest_ms[HS_LEVEL_RAW] == T0 && di.newest_ms == T0 + 6000);
    assert(!hs_series_lookup(s, ds, "p", &look) && look == rev);
    assert(!hs_series_info_get(s, sid, &si) && si.retired && si.expected_ms == 12000 && si.max_gap_ms == 41000 && !strcmp(si.schema, "v1:a"));
    assert(si.levels >> HS_LEVEL_S10 & 1);
    struct col c = query_any(s, sid, 0, INT64_MAX, HS_OK); assert(c.n == 4);
    assert(!hs_dataset_update(s, ds, "空压机 A", NULL) && !hs_dataset_get(s, ds, &di) && !strcmp(di.name, "空压机 A"));
    assert(!hs_close(s)); remove_root(root);
}
static void test_monotonic_commit(void)
{
    char root[] = "/tmp/gw-history-clock-XXXXXX", ds[33], id[33]; uint32_t sid;
    assert(mkdtemp(root));
    hs_config conf = cfg(root, 64ull << 20); conf.commit_ms = 5000;
    hs_store *s = open_store(&conf);
    assert(!hs_dataset_create(s, "clock", ds));
    assert(!hs_series_add(s, ds, "p", "p", "", PC_VALUE_F64, id, &sid));
    assert(!hs_tick_at(s, T0, 1000));
    hs_sample x = mk(sid, PC_VALUE_F64, 1, 1, T0 + 1, 0, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &x, 1, 1001));
    hs_stats st;
    assert(!hs_tick_at(s, T0 - HOUR, 5999));
    hs_get_stats(s, &st); assert(st.pending_samples == 1);
    assert(!hs_tick_at(s, T0 - HOUR + 1, 6000));
    hs_get_stats(s, &st); assert(!st.pending_samples && st.committed_rec == 1);
    assert(!hs_close(s)); remove_root(root);
}
static void test_history_watermarks(void)
{
    char root[512], ds[33], id[33]; uint32_t sid;
    make_root(root, sizeof(root));
    hs_config conf = cfg(root, 1ull << 30);
    hs_store *s = open_store(&conf);
    assert(!hs_dataset_create(s, "meter", ds));
    assert(!hs_series_add(s, ds, "value", "value", "", PC_VALUE_F64, id, &sid));
    hs_sample x = mk(sid, PC_VALUE_F64, 1, 1, T0, 10, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &x, 1, T0) && !hs_checkpoint(s, T0));
    /* Both the latest good value and the later failed observation are beyond the checkpoint. */
    x = mk(sid, PC_VALUE_F64, 2, 100, T0 + 1000, 20, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &x, 1, T0 + 1000));
    x = mk(sid, PC_VALUE_F64, 2, 101, T0 + 2000, 0, PC_VALUE_BAD, 0);
    assert(!hs_append(s, &x, 1, T0 + 2000) && !hs_commit(s) && !hs_debug_flush_blocks(s));
    hs_abandon(s); s = open_store(&conf);
    hs_latest_info latest;
    assert(!hs_latest(s, sid, &latest) && latest.accepted_epoch == 2);
    assert(latest.observed.seq == 101 && latest.observed.quality == PC_VALUE_BAD && latest.good.value == 20);
    x = mk(sid, PC_VALUE_F64, latest.accepted_epoch + 1, 1, T0 + 3000, 30, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &x, 1, T0 + 3000));
    hs_hold(s, 1);
    x = mk(sid, PC_VALUE_F64, 3, 2, T0 + 4000, 40, PC_VALUE_GOOD, 1);
    assert(hs_append(s, &x, 1, T0 + 4000) == HS_EFULL && !hs_commit(s));
    assert(!hs_latest(s, sid, &latest) && latest.observed.value == 40 && latest.good.value == 40);
    assert(!latest.duplicates && query(s, sid, HS_OK).n == 4);
    assert(!hs_close(s)); remove_root(root);
}
static void test_first_hour_summary(void)
{
    char root[512], ds[33], id[33]; uint32_t sid;
    make_root(root, sizeof(root));
    hs_config conf = cfg(root, 1ull << 30);
    hs_store *s = open_store(&conf);
    assert(!hs_dataset_create(s, "meter", ds));
    assert(!hs_series_add(s, ds, "value", "value", "", PC_VALUE_F64, id, &sid));
    for (int i = 0; i < 110; i++) {
        hs_sample x = mk(sid, PC_VALUE_F64, 1, i + 1, T0 + 1000 * i, i, PC_VALUE_GOOD, 1);
        assert(!hs_append(s, &x, 1, 1000 * i));
    }
    assert(!hs_commit(s) && !hs_tick_at(s, T0 + 111000, 111000));
    hs_query_out out = run(s, sid, T0 + 111000 - DAY, T0 + 111000, 24, -1);
    assert(out.level == HS_LEVEL_H1 && sum_counts(&out) == 110 && max_value(&out, NULL) == 109);
    assert(out.count && out.buckets[0].min.value == 0);
    hs_query_free(&out); assert(!hs_close(s)); remove_root(root);
}
int main(void)
{
    test_history_watermarks();
    test_first_hour_summary();
    test_monotonic_commit();
    test_admission();
    test_lock_and_load();
    test_dataset_delete();
    test_wal_reuse();
    test_space_floor();
    test_buckets();
    test_catalog();
    char root[512], ds[33], tid[33], pid[33], path[1024], seg0[1100], seg1[1100];
    uint32_t temp, press; struct col c; hs_latest_info l; hs_stats st;
    make_root(root, sizeof(root));
    hs_config conf = cfg(root, 64ull << 20);
    hs_store *s = open_store(&conf);

    /* Catalog: identities are random hex; keys are unique inside a dataset. */
    assert(!hs_dataset_create(s, "锅炉房 PLC-1", ds));
    assert(!hs_series_add(s, ds, "ch1", "温度,\"A\"", "℃", PC_VALUE_F32, tid, &temp));
    assert(!hs_series_add(s, ds, "ch2", "=SUM(A1)", "MPa", PC_VALUE_F64, pid, &press));
    char dup[33]; uint32_t dsid;
    assert(hs_series_add(s, ds, "ch1", "again", "", PC_VALUE_F32, dup, &dsid) == HS_EDUP);
    assert(hs_series_add(s, "00000000000000000000000000000000", "x", "x", "", PC_VALUE_F32, dup, &dsid) == HS_ENOENT);
    hs_sample bad = mk(temp, PC_VALUE_F64, 1, 1, T0, 1, PC_VALUE_GOOD, 1);
    assert(hs_append(s, &bad, 1, T0) == HS_EINVAL);
    bad = mk(999, PC_VALUE_F32, 1, 1, T0, 1, PC_VALUE_GOOD, 1);
    assert(hs_append(s, &bad, 1, T0) == HS_EINVAL);

    /* 1200 s of 1 Hz data across UTC midnight; failures keep no value. */
    int64_t start = T0 + DAY - 600000; long long now = start;
    for (int i = 0; i < 1200; i++) {
        int64_t t = start + i * 1000LL; int failed = i % 100 == 7;
        hs_sample x[2] = {mk(temp, PC_VALUE_F32, 1, (uint64_t)i + 1, t, i * 0.5, failed ? PC_VALUE_BAD : PC_VALUE_GOOD, !failed),
                          mk(press, PC_VALUE_F64, 1, (uint64_t)i + 1, t, 0.4 + i * 1e-4, i % 50 == 3 ? PC_VALUE_UNCERTAIN : PC_VALUE_GOOD, 1)};
        assert(!hs_append(s, x, 2, t)); now = t + 1;
        if (i % 10 == 9) assert(!hs_tick(s, now));
    }
    assert(!hs_commit(s));
    c = query(s, temp, HS_OK); assert(c.n == 1200 && c.last.seq == 1200);
    c = query(s, press, HS_OK); assert(c.n == 1200);
    assert(!hs_latest(s, temp, &l) && l.has_observed && l.has_good && l.observed.seq == 1200 && l.good.seq == 1200);
    hs_sample fail1 = mk(temp, PC_VALUE_F32, 1, 1201, now, 0, PC_VALUE_BAD, 0);
    assert(!hs_append(s, &fail1, 1, now)); assert(!hs_commit(s));
    assert(!hs_latest(s, temp, &l) && l.observed.seq == 1201 && l.good.seq == 1200 && fabs(l.good.value - 599.5) < 1e-9);

    /* Dedupe: replayed cache, stale epoch; a new epoch restarts numbering. */
    hs_sample again = mk(temp, PC_VALUE_F32, 1, 1201, now, 0, PC_VALUE_BAD, 0), stale = mk(temp, PC_VALUE_F32, 0, 5000, now, 1, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &again, 1, now) && !hs_append(s, &stale, 1, now));
    assert(!hs_latest(s, temp, &l) && l.duplicates == 2);
    hs_sample fresh = mk(temp, PC_VALUE_F32, 2, 1, now + 1000, 7, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &fresh, 1, now + 1000)); assert(!hs_commit(s));
    c = query(s, temp, HS_OK); assert(c.n == 1202 && c.epoch == 2 && c.seq == 1);

    /* Checkpoint seals yesterday's segment; every WAL record is materialized, the preallocated
     * active segment (and at most one spare) stays. */
    assert(!hs_checkpoint(s, now + 2000)); hs_get_stats(s, &st);
    assert(st.segments == 2 && st.materialized_rec == st.committed_rec && !st.paused);
    assert(st.wal_bytes >= conf.wal_segment_bytes && st.wal_bytes <= 2 * conf.wal_segment_bytes && st.wal_used_bytes < st.wal_bytes);
    snprintf(path, sizeof(path), "%s/datasets/%s/raw/2026/10", root, ds);
    snprintf(seg0, sizeof(seg0), "%s/20261029-00.hseg", path); snprintf(seg1, sizeof(seg1), "%s/20261030-00.hseg", path);
    char idx0[1100]; snprintf(idx0, sizeof(idx0), "%s/20261029-00.hidx", path);
    assert(!access(seg0, F_OK) && !access(idx0, F_OK) && !access(seg1, F_OK));

    /* CSV: header, one row per sample, quoted and formula-guarded names, empty failed values. */
    struct buf b = {0}; uint32_t both[2] = {temp, press};
    assert(!hs_export_csv(s, both, 2, 0, INT64_MAX, buf_write, &b));
    size_t lines = 0; for (size_t i = 0; i < b.n; i++) lines += b.p[i] == '\n';
    assert(lines == 1 + 1202 + 1200);
    assert(!strncmp(b.p, "dataset_id,series_id,name,unit,type,observed_at,source_at,epoch,seq,value,quality,origin\n", 89));
    assert(strstr(b.p, ",\"温度,\"\"A\"\"\",℃,f32,2026-10-29T23:50:00.000Z,,1,1,0,good,read\n"));
    assert(strstr(b.p, ",'=SUM(A1),MPa,f64,"));
    assert(strstr(b.p, ",f32,2026-10-29T23:50:07.000Z,,1,8,,bad,read\n"));
    /* Resumable export: the header plus hour windows per series is the same file. */
    struct buf w = {0}; const char *head = hs_export_csv_header();
    assert(!buf_write(&w, head, strlen(head)));
    int64_t oldest_raw = hs_level_oldest(s, temp, HS_LEVEL_RAW);
    assert(oldest_raw > 0 && hs_level_oldest(s, temp, HS_LEVEL_D1) <= oldest_raw && hs_level_oldest(s, 999999, HS_LEVEL_RAW) == -1);
    for (int i = 0; i < 2; i++)
        for (int64_t a = oldest_raw - oldest_raw % 3600000; a < oldest_raw + 2 * 86400000LL; a += 3600000)
            assert(!hs_export_csv_rows(s, both[i], a, a + 3600000, buf_write, &w));
    assert(w.n == b.n && !memcmp(w.p, b.p, b.n));
    assert(hs_raw_count(s, temp, 0, INT64_MAX) >= 1202 && hs_raw_count(s, temp, 0, oldest_raw) == 0);
    free(w.p); free(b.p);

    /* Clean restart: catalog, raw data and latest survive. */
    assert(!hs_close(s)); s = open_store(&conf);
    uint32_t found; assert(!hs_series_find(s, tid, &found) && found == temp);
    c = query(s, temp, HS_OK); assert(c.n == 1202);
    assert(!hs_latest(s, temp, &l) && l.observed.epoch == 2 && l.good.epoch == 2 && l.duplicates == 2);

    /* A damaged sealed index falls back to blocks, then seals and reloads cleanly. */
    assert(!hs_close(s));
    flip_byte(idx0, 48);
    s = open_store(&conf);
    assert(query(s, temp, HS_OK).n == 1202 && query(s, press, HS_OK).n == 1200);
    assert(!hs_checkpoint(s, now + 3000) && !access(idx0, F_OK));
    assert(!hs_close(s)); s = open_store(&conf);
    assert(query(s, temp, HS_OK).n == 1202 && query(s, press, HS_OK).n == 1200);

    /* Crash after commits but before a checkpoint: committed samples replay once, pending ones are lost. */
    int64_t t = now + 5000; uint64_t seq = 1;
    for (int i = 0; i < 300; i++, t += 1000) { hs_sample x = mk(temp, PC_VALUE_F32, 2, ++seq, t, i, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, t)); if (i % 10 == 9) assert(!hs_tick(s, t)); }
    assert(!hs_commit(s));
    for (int i = 0; i < 5; i++, t += 1000) { hs_sample x = mk(temp, PC_VALUE_F32, 2, ++seq, t, i, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, t)); }
    hs_abandon(s); s = open_store(&conf);
    c = query(s, temp, HS_OK); assert(c.n == 1502 && c.seq == 301);
    assert(!hs_latest(s, temp, &l) && l.observed.seq == 301);
    seq = 301;

    /* Crash after blocks reached disk but before the checkpoint: replay must not duplicate. */
    for (int i = 0; i < 500; i++, t += 1000) { hs_sample x = mk(temp, PC_VALUE_F32, 2, ++seq, t, i, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, t)); if (i % 10 == 9) assert(!hs_tick(s, t)); }
    assert(!hs_commit(s)); assert(!hs_debug_flush_blocks(s));
    hs_abandon(s); s = open_store(&conf);
    c = query(s, temp, HS_OK); assert(c.n == 2002 && c.seq == seq);

    /* Torn WAL tail: the partial record is kept aside and cut; committed data stays. */
    for (int i = 0; i < 100; i++, t += 1000) { hs_sample x = mk(temp, PC_VALUE_F32, 2, ++seq, t, i, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, t)); }
    assert(!hs_commit(s)); hs_abandon(s);
    char wal[1100], waldir[600]; snprintf(waldir, sizeof(waldir), "%s/wal", root); assert(find_suffix(waldir, ".wal", wal, sizeof(wal)));
    write_at(wal, wal_end(wal), "HWAL-partial-record", 19);
    s = open_store(&conf); hs_get_stats(s, &st);
    assert(st.quarantined_bytes == 19 && !st.wal_corrupt);
    c = query(s, temp, HS_OK); assert(c.n == 2102 && c.seq == seq);

    /* Torn raw block at the end of the active segment. */
    assert(!hs_close(s));
    off_t before = size_of(seg1); append_bytes(seg1, "HBLK-torn-block-header-garbage", 30);
    s = open_store(&conf); hs_get_stats(s, &st);
    assert(st.quarantined_bytes == 30 && size_of(seg1) == before);
    c = query(s, temp, HS_OK); assert(c.n == 2102);
    hs_sample more = mk(temp, PC_VALUE_F32, 2, ++seq, t, 1, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &more, 1, t)); assert(!hs_checkpoint(s, t)); c = query(s, temp, HS_OK); assert(c.n == 2103);

    /* A damaged sealed block is reported and skipped; the file is not rewritten or removed. */
    assert(!hs_close(s)); flip_byte(seg0, SEG_HDR + 64 + 10);
    s = open_store(&conf);
    c = query(s, temp, HS_ECORRUPT); assert(c.n < 2103 && c.n >= 2103 - 600);
    hs_get_stats(s, &st); assert(st.corrupt_blocks >= 1 && !access(seg0, F_OK));
    c = query(s, press, HS_OK); assert(c.n == 1200);
    assert(!hs_close(s)); remove_root(root);

    /* Damage inside an older WAL segment: valid records elsewhere still replay, the file is kept. */
    make_root(root, sizeof(root)); conf = cfg(root, 64ull << 20); conf.wal_segment_bytes = 4096;
    s = open_store(&conf); assert(!hs_dataset_create(s, "d", ds)); assert(!hs_series_add(s, ds, "k", "k", "", PC_VALUE_F64, tid, &temp));
    t = T0; seq = 0;
    for (int i = 0; i < 400; i++, t += 1000) { hs_sample x = mk(temp, PC_VALUE_F64, 1, ++seq, t, i, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, t)); if (i % 10 == 9) assert(!hs_commit(s)); }
    hs_abandon(s);
    snprintf(waldir, sizeof(waldir), "%s/wal", root);
    char first[1100] = ""; DIR *wd = opendir(waldir); struct dirent *we; int wal_files = 0;
    while ((we = readdir(wd))) if (strlen(we->d_name) == 20) { wal_files++; if (!first[0] || strcmp(we->d_name, first + strlen(waldir) + 1) < 0) snprintf(first, sizeof(first), "%s/%s", waldir, we->d_name); }
    closedir(wd); assert(wal_files >= 3);
    flip_byte(first, 32 + 56 * 3 + 20);
    s = open_store(&conf); hs_get_stats(s, &st);
    assert(st.wal_corrupt && st.quarantined_bytes > 0);
    c = query(s, temp, HS_OK); assert(c.n >= 300 && c.n < 400);
    snprintf(path, sizeof(path), "%s/quarantine", waldir); assert(find_suffix(path, ".wal", wal, sizeof(wal)));
    assert(!hs_close(s)); remove_root(root);

    /* Retention on a 10 s source (no ten-second level), 2026-10-29 to 11-03: nothing goes for age; below
     * the free-space floor the oldest raw goes; over quota a summary level above its share gives up
     * its oldest chunk first, never one a finer level still reaches back past; writing goes on. */
    make_root(root, sizeof(root)); conf = cfg(root, 256ull << 20); conf.wal_segment_bytes = 65536;
    s = open_store(&conf); assert(!hs_dataset_create(s, "d", ds)); assert(!hs_series_add(s, ds, "k", "k", "", PC_VALUE_F64, tid, &temp));
    assert(!hs_series_contract(s, temp, 10000, 0));
    t = T0; seq = 0;
    for (int day = 0; day < 6; day++) {
        for (int i = 0; i < 8640; i++, t += 10000) { hs_sample x = mk(temp, PC_VALUE_F64, 1, ++seq, t, i, PC_VALUE_GOOD, 1); assert(!hs_append(s, &x, 1, t)); if (i % 1000 == 999) assert(!hs_commit(s)); }
        assert(!hs_checkpoint(s, t));
    }
    hs_get_stats(s, &st); assert(st.segments == 6 && st.raw_oldest_ms == T0 && !st.evicted_segments);
    assert(!hs_tick(s, t + 100 * DAY)); hs_get_stats(s, &st);   /* old is not a reason */
    assert(!st.evicted_segments && !st.evicted_summary_segments);
    assert(!hs_close(s));
    conf.min_free_pct = 10; conf.space = fake_space; fake_size = 1ull << 20; fake_free = fake_size / 100 * 10 - 1;
    s = open_store(&conf);
    for (int i = 0; i < 3; i++) assert(!hs_tick(s, t + i));
    hs_get_stats(s, &st); assert(st.evicted_segments == 3 && !st.evicted_summary_segments && st.raw_oldest_ms == T0 + 3 * DAY);
    conf.min_free_pct = 0; conf.space = NULL;
    hs_query_out o = run(s, temp, T0 + DAY, T0 + DAY + 2 * HOUR, 960, -1);   /* raw gone: minutes serve day 1 */
    assert(o.level == HS_LEVEL_M1 && o.count == 120 && sum_counts(&o) == 720 && !o.mixed); hs_query_free(&o);
    o = run(s, temp, T0 + 3 * DAY - HOUR, T0 + 3 * DAY + HOUR, 960, HS_LEVEL_RAW);  /* raw asked across its boundary: minutes before it */
    assert(o.mixed && o.level == HS_LEVEL_RAW && sum_counts(&o) == 720 && !o.limited_by_retention);
    assert(o.buckets[0].level == HS_LEVEL_M1 && o.buckets[o.count - 1].level == HS_LEVEL_RAW); hs_query_free(&o);
    assert(!hs_close(s)); s = open_store(&conf);
    /* Over quota with minutes (a third of this store) far above their 10 % share: October's minutes go,
     * raw stays. The preallocated WAL is fixed overhead: size the quota so that data alone sits at 97 %. */
    hs_get_stats(s, &st); uint64_t used = st.usage_bytes, quota = (used - st.wal_bytes) * 100 / 97 + st.wal_bytes * 100 / 90;
    assert(st.level_bytes[HS_LEVEL_M1] > quota / 10);
    assert(!hs_set_quota(s, quota, t)); hs_get_stats(s, &st);
    assert(!st.evicted_segments && st.evicted_summary_segments == 1 && st.raw_oldest_ms == T0 + 3 * DAY && !st.paused);
    assert(st.level_oldest_ms[HS_LEVEL_M1] == T0 + 3 * DAY && st.level_oldest_ms[HS_LEVEL_M10] == T0 && st.usage_bytes <= quota / 100 * 90);
    o = run(s, temp, T0 + 2 * DAY, T0 + 2 * DAY + 2 * HOUR, 960, -1);   /* raw and minutes gone: ten minutes serve Oct 31 */
    assert(o.level == HS_LEVEL_M10 && o.count == 12 && sum_counts(&o) == 720 && !o.limited_by_retention); hs_query_free(&o);
    c = query(s, temp, HS_OK); assert(c.seq == seq);
    /* Far over quota: everything removable goes, oldest first (the current day stays); hours, days and
     * quality of October stay while hours reach back past them; writing goes on. */
    assert(!hs_set_quota(s, 64 * 1024, t)); hs_get_stats(s, &st);
    assert(!st.paused && st.raw_oldest_ms == T0 + 5 * DAY && st.evicted_segments == 2 && st.evicted_summary_segments == 2);
    assert(st.level_oldest_ms[HS_LEVEL_M10] == T0 + 3 * DAY && st.level_oldest_ms[HS_LEVEL_H1] == T0 && st.level_oldest_ms[HS_LEVEL_D1] == T0);
    hs_sample over = mk(temp, PC_VALUE_F64, 1, ++seq, t + 1000, 42, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &over, 1, t + 1000));
    /* Latest readings only (flash wear policy): appends update latest and leave a dropped span. */
    hs_hold(s, 1);
    hs_sample held = mk(temp, PC_VALUE_F64, 1, ++seq, t + 2000, 44, PC_VALUE_GOOD, 1);
    assert(hs_append(s, &held, 1, t + 2000) == HS_EFULL); hs_get_stats(s, &st); assert(st.held);
    assert(!hs_latest(s, temp, &l) && l.observed.seq == seq && l.good.value == 44 && l.dropped == 1 && l.gap_first_ms == t + 2000);
    hs_hold(s, 0); assert(!hs_set_quota(s, 256ull << 20, t + 2500));
    hs_sample back = mk(temp, PC_VALUE_F64, 1, ++seq, t + 3000, 43, PC_VALUE_GOOD, 1);
    assert(!hs_append(s, &back, 1, t + 3000)); assert(!hs_commit(s));
    c = query(s, temp, HS_OK); assert(c.seq == seq);
    o = run(s, temp, t, t + 4000, 1000, HS_LEVEL_M1);   /* the dropped span is a quality interval */
    assert(o.interval_count == 1 && o.intervals[0].kind == HS_QI_DROPPED && o.intervals[0].start_ms == t + 2000); hs_query_free(&o);
    assert(!hs_close(s)); remove_root(root);

    test_rollup();
    puts("test_history_store: ok");
    return 0;
}
