/* Device history service (docs/91 §8.1-§8.2, §11). The producer side is a
 * byte-bounded queue shared with protocol owners; everything else, including
 * the store, the source bindings and the JSON adapters, belongs to the
 * storage owner thread. */
#include "history.h"
#include "history_store.h"
#include <ctype.h>
#include <math.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>

#define QUEUE_BYTES (4u * 1024u * 1024u)
#define DROP_SLOTS (2 * HISTORY_ROWS_MAX)
#define STEP_ROWS 4096         /* rows per owner step; the disk thread serves jobs in between */
#define LIST_MAX 200
#define LATEST_MAX 128
#define QUERY_SERIES_MAX 7
#define QUERY_VERTICES_MAX 16000

static const char *const level_names[HS_LEVELS] = {"raw", "s10", "m1", "m10", "h1", "d1"};
static const char *const quality_names[] = {"good", "bad", "stale", "uncertain"};
static const char *const type_names[] = {"bool", "i16", "u16", "i32", "u32", "f32", "f64", "i8", "u8"};
static const char *const kind_names[] = {"", "gap", "dropped", "late", "epoch"};

/* ---- producer queue ---- */
typedef struct { uint32_t key, name, unit, schema; uint8_t type, quality, has_value, has_source, notification; double value; long long observed_ms, mono_ms, source_ms; uint64_t seq; } qrow;
typedef struct qbatch {
    struct qbatch *next;
    size_t bytes, count;
    uint64_t run; long long expected_ms;
    char instance[65], name[161], protocol[33];
    qrow *rows; char *text;
} qbatch;
typedef struct {
    qbatch source; qrow point; char text[128 + 128 + 32 + 160];
    long long first_ms, last_ms;
    uint64_t samples, after_seq;
} qdrop;
/* Recent acquisition load of one source, kept whether or not history records: the capacity
 * estimates on the page come from it (docs/91 §9). */
typedef struct { char instance[65]; unsigned points, cycle; long long expected_ms, interval_ms, cycle_ms, last_ms; } qload;
#define LOAD_SLOTS 64
static struct {
    pthread_mutex_t lock;
    pthread_cond_t copied;
    int accepting;
    size_t copying;
    void (*wake)(void);
    qbatch *head, *tail; size_t bytes, peak; uint64_t seq;
    qdrop drops[DROP_SLOTS]; size_t ndrops; uint64_t overflow;  /* count losses beyond the detail budget without guessing a series */
    uint64_t batches, samples, dropped_batches, dropped_samples;
    qload load[LOAD_SLOTS]; size_t nload;
} q = {.lock = PTHREAD_MUTEX_INITIALIZER, .copied = PTHREAD_COND_INITIALIZER};

static void history_accept(int enabled)
{
    pthread_mutex_lock(&q.lock);
    q.accepting = enabled;
    if (!enabled)
        while (q.copying) pthread_cond_wait(&q.copied, &q.lock);
    pthread_mutex_unlock(&q.lock);
}

static size_t text_len(const char *s, size_t cap) { return s ? strnlen(s, cap - 1) + 1 : 1; }
static uint32_t put_text(char *base, size_t *at, const char *s, size_t cap)
{
    size_t n = text_len(s, cap) - 1; uint32_t off = (uint32_t)*at;
    if (n) memcpy(base + *at, s, n);
    base[*at + n] = 0; *at += n + 1;
    return off;
}
/* Keep the loss marker behind the last accepted row. Point metadata is immutable for one run. */
static void note_drop(const history_source *src, const history_row *rows, size_t count)
{
    q.dropped_batches++; q.dropped_samples += count;
    for (size_t i = 0; i < count; i++) {
        const history_row *r = &rows[i]; qdrop *d = NULL;
        if (!r->key || !*r->key) { q.overflow++; continue; }
        for (size_t k = q.ndrops; k > 0; k--) {
            qdrop *candidate = &q.drops[k - 1];
            if (candidate->after_seq != q.seq) break;
            if (candidate->source.run == src->run && !strcmp(candidate->source.instance, src->instance) &&
                !strcmp(candidate->text, r->key)) { d = candidate; break; }
        }
        if (!d) {
            if (q.ndrops == DROP_SLOTS) { q.overflow++; continue; }
            d = &q.drops[q.ndrops++]; memset(d, 0, sizeof(*d)); d->after_seq = q.seq;
            d->source.run = src->run; d->source.expected_ms = src->expected_ms;
            snprintf(d->source.instance, sizeof(d->source.instance), "%s", src->instance);
            snprintf(d->source.name, sizeof(d->source.name), "%s", src->name ? src->name : "");
            size_t at = 0;
            d->point.key = put_text(d->text, &at, r->key, 128);
            d->point.name = put_text(d->text, &at, r->name, 128);
            d->point.unit = put_text(d->text, &at, r->unit, 32);
            d->point.schema = put_text(d->text, &at, r->schema, 160);
            d->point.type = r->type;
            d->first_ms = d->last_ms = r->observed_ms;
        }
        d->samples++;
        if (r->observed_ms < d->first_ms) d->first_ms = r->observed_ms;
        if (r->observed_ms > d->last_ms) d->last_ms = r->observed_ms;
    }
    if (!q.head && q.wake) q.wake();
}
/* q.lock held. One poll cycle may arrive in several calls of at most HISTORY_ROWS_MAX rows. */
static void note_load(const history_source *src, size_t count)
{
    long long now = gw_now_ms(); size_t i = 0, old = 0;
    for (; i < q.nload && strcmp(q.load[i].instance, src->instance); i++) if (q.load[i].last_ms < q.load[old].last_ms) old = i;
    if (i == q.nload) {
        if (q.nload < LOAD_SLOTS) q.nload++; else i = old;
        memset(&q.load[i], 0, sizeof(q.load[i])); snprintf(q.load[i].instance, sizeof(q.load[i].instance), "%s", src->instance);
    }
    qload *l = &q.load[i];
    if (l->cycle_ms && now - l->cycle_ms < 20) l->cycle += (unsigned)count;   /* calls of the same cycle follow at once */
    else {
        if (l->cycle_ms) { l->points = l->cycle; l->interval_ms = now - l->cycle_ms; }
        l->cycle_ms = now; l->cycle = (unsigned)count;
    }
    l->expected_ms = src->expected_ms; l->last_ms = now;
}
void history_observe(const history_source *src, const history_row *rows, size_t count)
{
    if (!src || !src->instance || !*src->instance || strlen(src->instance) > 64 || !rows || !count || count > HISTORY_ROWS_MAX) return;
    pthread_mutex_lock(&q.lock);
    note_load(src, count);
    if (!q.accepting) { pthread_mutex_unlock(&q.lock); return; }
    size_t text = 0;
    for (size_t i = 0; i < count; i++)
        text += text_len(rows[i].key, 128) + text_len(rows[i].name, 128) + text_len(rows[i].unit, 32) + text_len(rows[i].schema, 160);
    size_t bytes = sizeof(qbatch) + count * sizeof(qrow) + text;
    if (q.bytes + bytes > QUEUE_BYTES) { note_drop(src, rows, count); pthread_mutex_unlock(&q.lock); return; }
    q.bytes += bytes;
    q.copying++;
    pthread_mutex_unlock(&q.lock);
    qbatch *b = malloc(bytes);
    if (!b) {
        pthread_mutex_lock(&q.lock);
        q.bytes -= bytes;
        note_drop(src, rows, count);
        if (!--q.copying && !q.accepting) pthread_cond_signal(&q.copied);
        pthread_mutex_unlock(&q.lock);
        return;
    }
    memset(b, 0, sizeof(*b));
    b->bytes = bytes; b->count = count; b->run = src->run; b->expected_ms = src->expected_ms > 0 ? src->expected_ms : 0;
    snprintf(b->instance, sizeof(b->instance), "%s", src->instance);
    snprintf(b->name, sizeof(b->name), "%s", src->name ? src->name : "");
    snprintf(b->protocol, sizeof(b->protocol), "%s", src->protocol ? src->protocol : "");
    b->rows = (qrow *)(b + 1); b->text = (char *)(b->rows + count);
    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        const history_row *r = &rows[i]; qrow *o = &b->rows[i];
        o->key = put_text(b->text, &at, r->key, 128); o->name = put_text(b->text, &at, r->name, 128);
        o->unit = put_text(b->text, &at, r->unit, 32); o->schema = put_text(b->text, &at, r->schema, 160);
        o->type = (uint8_t)r->type; o->quality = (uint8_t)r->quality;
        o->has_value = r->has_value && isfinite(r->value); o->value = o->has_value ? r->value : 0;
        o->observed_ms = r->observed_ms; o->mono_ms = r->mono_ms;
        o->notification = r->notification; o->has_source = r->has_source; o->source_ms = r->has_source ? r->source_ms : 0;
    }
    pthread_mutex_lock(&q.lock);
    for (size_t i = 0; i < count; i++) b->rows[i].seq = ++q.seq;  /* queue order is identity order */
    int idle = !q.head;
    if (q.tail) q.tail->next = b; else q.head = b;
    q.tail = b; q.batches++; q.samples += count;
    if (q.bytes > q.peak) q.peak = q.bytes;
    if (idle && q.wake) q.wake();  /* under the lock: stop clears it before the eventfd closes */
    if (!--q.copying && !q.accepting) pthread_cond_signal(&q.copied);
    pthread_mutex_unlock(&q.lock);
}

/* ---- storage owner ---- */
enum { ST_DISABLED, ST_UNAVAILABLE, ST_READY };
enum { SRC_NONE, SRC_SERVICE, SRC_PAGE };   /* GW_HISTORY_DIR, or enabled on the page */
typedef struct { char key[128], name[128], unit[32], schema[160]; uint8_t type; uint16_t rev; uint32_t sid, epoch; uint64_t run; long long expected_ms; } bpoint;
typedef struct { char instance[65], dataset[33], name[128]; bpoint *points; size_t n, cap; } binding;
static struct {
    hs_store *store; int state; char error[320], root[256], volume[40], logged[256];
    int source, quota_page;     /* SRC_*; the quota comes from <root>/manage.json */
    int recording;              /* ready and storing new readings; stopped on the page otherwise */
    long long space_logged;     /* the space removal last written to the log */
    binding *b; size_t nb, capb, cached_points;
    hs_sample *x; size_t capx;
    uint64_t quota; unsigned commit_ms, min_free_pct;
    unsigned shares[3];         /* m1, m10, h1 with d1 and quality: percent of quota */
    long long next_tick;
    uint64_t rejected, appended, unattributed_drops;
} own;

static void exports_start(void);
static void exports_stop(void);
static int exports_step(long long now);
static void exports_expire(long long now);
static long long wall_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static void *grow(void *p, size_t *cap, size_t need, size_t size)
{
    if (need <= *cap) return p;
    size_t n = *cap ? *cap * 2 : 16;
    while (n < need) n *= 2;
    void *q2 = realloc(p, n * size);
    if (q2) *cap = n;
    return q2;
}
static void clamp_utf8(char *out, size_t cap, const char *in)
{
    size_t n = strlen(in);
    if (n >= cap) { n = cap - 1; while (n && ((unsigned char)in[n] & 0xc0) == 0x80) n--; }
    memcpy(out, in, n); out[n] = 0;
}
static unsigned env_unsigned(const char *name, unsigned fallback, unsigned lo, unsigned hi)
{
    const char *v = getenv(name); char *end; unsigned long n;
    if (!v || !*v) return fallback;
    errno = 0; n = strtoul(v, &end, 10);
    if (errno || *end || n < lo || n > hi) { gw_log("忽略无效的 %s=%s", name, v); return fallback; }
    return (unsigned)n;
}
/* "8-4-4-4-12" hex digits; hyphens optional. */
static int parse_uuid(const char *s, uint8_t u[16])
{
    for (int i = 0; i < 16; i++) {
        unsigned v;
        if (*s == '-') s++;
        if (!isxdigit((unsigned char)s[0]) || !isxdigit((unsigned char)s[1]) || sscanf(s, "%2x", &v) != 1) return -1;
        u[i] = (uint8_t)v; s += 2;
    }
    return *s ? -1 : 0;
}
/* Dedicated volume (docs/91 §9.2): with GW_HISTORY_VOLUME_UUID set, root must
 * be on that mounted ext4 file system, never on the root partition under a
 * missing mount. ext4 reports f_fsid as the two halves of its UUID xor-ed. */
static int volume_check(const char *root, const struct stat *st)
{
    const char *uuid = getenv("GW_HISTORY_VOLUME_UUID"); uint8_t u[16]; struct stat rs; struct statfs fs;
    if (!uuid || !*uuid) return 0;
    if (parse_uuid(uuid, u)) { snprintf(own.error, sizeof(own.error), "历史卷标识配置无效"); return -1; }
    if (stat("/", &rs) || rs.st_dev == st->st_dev) { snprintf(own.error, sizeof(own.error), "历史卷未挂载，已暂停记录（不会写入根分区）"); return -1; }
    uint64_t lo = 0, hi = 0;
    for (int i = 7; i >= 0; i--) { lo = lo << 8 | u[i]; hi = hi << 8 | u[i + 8]; }
    uint64_t fsid = lo ^ hi;
    if (statfs(root, &fs) || fs.f_type != 0xEF53 || (uint32_t)fs.f_fsid.__val[0] != (uint32_t)fsid ||
        (uint32_t)fs.f_fsid.__val[1] != (uint32_t)(fsid >> 32)) {
        snprintf(own.error, sizeof(own.error), "挂载的历史卷身份不符，已暂停记录"); return -1;
    }
    snprintf(own.volume, sizeof(own.volume), "%s", uuid);
    return 0;
}
#include "history_flash.inc"

/* Page-enabled history (docs/91 §10.1) lives in <home>/store, home being GW_HISTORY_HOME or
 * /var/lib/gw-history; an empty value turns page enabling off (test fixtures). GW_HISTORY_DIR,
 * when set, always wins. */
static const char *history_home(void) { const char *h = getenv("GW_HISTORY_HOME"); return h ? h : "/var/lib/gw-history"; }
/* <store>/manage.json, the page's settings: the quota (it wins over GW_HISTORY_QUOTA_MB), when the
 * page enabled the store, and whether recording was stopped there. Absent fields keep defaults. */
typedef struct { unsigned quota_mb; long long enabled_ms; int recording; } manage_file;   /* quota 0: none */
static int read_manage(const char *root, manage_file *m)
{
    char path[300], buf[512];
    m->quota_mb = 0; m->enabled_ms = 0; m->recording = 1;
    if (snprintf(path, sizeof(path), "%s/manage.json", root) >= (int)sizeof(path) || read_small(path, buf, sizeof(buf))) return -1;
    cJSON *j = cJSON_Parse(buf);
    if (!cJSON_IsObject(j)) { cJSON_Delete(j); return -1; }
    const cJSON *mb = cJSON_GetObjectItem(j, "quotaMb"), *at = cJSON_GetObjectItem(j, "enabledAtMs"), *rec = cJSON_GetObjectItem(j, "recording");
    if (cJSON_IsNumber(mb) && mb->valuedouble >= 16 && mb->valuedouble <= (double)(1u << 20)) m->quota_mb = (unsigned)mb->valuedouble;
    if (cJSON_IsNumber(at) && at->valuedouble > 0) m->enabled_ms = (long long)at->valuedouble;
    if (cJSON_IsBool(rec)) m->recording = cJSON_IsTrue(rec);
    cJSON_Delete(j);
    return 0;
}
static int write_manage(const char *root, const manage_file *m)
{
    char path[300], tmp[310], text[128];
    if (snprintf(path, sizeof(path), "%s/manage.json", root) >= (int)sizeof(path)) return -1;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int n = snprintf(text, sizeof(text), "{");
    if (m->quota_mb) n += snprintf(text + n, sizeof(text) - (size_t)n, "\"quotaMb\":%u,", m->quota_mb);
    if (m->enabled_ms) n += snprintf(text + n, sizeof(text) - (size_t)n, "\"enabledAtMs\":%lld,", m->enabled_ms);
    if (!m->recording) n += snprintf(text + n, sizeof(text) - (size_t)n, "\"recording\":false,");
    if (text[n - 1] == ',') n--;
    n += snprintf(text + n, sizeof(text) - (size_t)n, "}\n");
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600), bad = fd < 0;
    if (!bad) { bad = write(fd, text, (size_t)n) != n || fsync(fd); close(fd); }
    if (!bad && rename(tmp, path)) bad = 1;
    if (!bad) { int d = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (d >= 0) { fsync(d); close(d); } }
    if (bad) { gw_log("设备历史设置写入失败：%s", strerror(errno)); unlink(tmp); }
    return bad ? -1 : 0;
}
static void (*owner_wake)(void);
static void open_history(const char *root, int source)
{
    own.state = ST_UNAVAILABLE; own.source = source;
    snprintf(own.root, sizeof(own.root), "%s", root);
    struct stat st; struct statvfs vs;
    if (stat(root, &st) || !S_ISDIR(st.st_mode)) {
        snprintf(own.error, sizeof(own.error), "历史目录不存在或不是目录");
        gw_log("设备历史未启动：%s 不存在或不是目录", root); return;
    }
    if (volume_check(root, &st)) { gw_log("设备历史未启动：%s（%s）", own.error, root); return; }
    uint64_t quota = (uint64_t)env_unsigned("GW_HISTORY_QUOTA_MB", 2048, 16, 1u << 20) << 20; manage_file mf;
    read_manage(root, &mf); own.quota_page = mf.quota_mb != 0;
    if (own.quota_page) quota = (uint64_t)mf.quota_mb << 20;
    if (!statvfs(root, &vs)) {
        uint64_t size = (uint64_t)vs.f_blocks * vs.f_frsize;
        if (size && quota > size / 10 * 9) quota = size / 10 * 9;  /* never budget the whole file system */
    }
    hs_config cfg; hs_config_defaults(&cfg);
    cfg.root = root; cfg.quota_bytes = quota;
    cfg.commit_ms = env_unsigned("GW_HISTORY_COMMIT_MS", 5000, 100, 60000);
    /* History shares its file system (normally the root partition) with everything else: below
     * this share of free space the oldest history goes, new readings keep being recorded. */
    cfg.min_free_pct = env_unsigned("GW_HISTORY_MIN_FREE_PCT", 10, 1, 50);
    char error[256] = {0};
    int r = hs_open(&cfg, &own.store, error, sizeof(error));
    if (r) {
        snprintf(own.error, sizeof(own.error), "历史存储打开失败（%d）：%s", r, error);
        gw_log("设备历史未启动：%s", own.error); return;
    }
    own.quota = quota; own.commit_ms = cfg.commit_ms; own.min_free_pct = cfg.min_free_pct; own.state = ST_READY;
    flash_load();
    own.shares[0] = cfg.m1_pct; own.shares[1] = cfg.m10_pct; own.shares[2] = cfg.top_pct;
    pthread_mutex_lock(&q.lock); q.wake = owner_wake; pthread_mutex_unlock(&q.lock);
    own.recording = mf.recording; history_accept(own.recording);
    gw_log("设备历史已启动：%s%s%s，配额 %llu MiB，提交间隔 %u ms%s", root, *own.volume ? "，历史卷 " : "", own.volume,
           (unsigned long long)(quota >> 20), own.commit_ms, own.recording ? "" : "，已在页面停止记录");
    exports_start();
}
void history_owner_start(void (*wake)(void))
{
    memset(&own, 0, sizeof(own)); memset(&flash, 0, sizeof(flash)); owner_wake = wake;
    const char *root = getenv("GW_HISTORY_DIR"), *home = history_home(); char page[300]; manage_file mf;
    if (root && *root) open_history(root, SRC_SERVICE);
    else if (*home && snprintf(page, sizeof(page), "%s/store", home) < (int)sizeof(page) && !read_manage(page, &mf)) open_history(page, SRC_PAGE);
    else own.state = ST_DISABLED;
}

static binding *bind_source(const qbatch *b)
{
    char name[128]; clamp_utf8(name, sizeof(name), *b->name ? b->name : b->instance);
    for (size_t i = 0; i < own.nb; i++) {
        binding *bd = &own.b[i];
        if (strcmp(bd->instance, b->instance)) continue;
        if (strcmp(bd->name, name) && !hs_dataset_update(own.store, bd->dataset, name, NULL)) snprintf(bd->name, sizeof(bd->name), "%s", name);
        return bd;
    }
    char id[33];
    if (hs_dataset_find_source(own.store, b->instance, id)) {
        if (hs_dataset_create(own.store, name, id) || hs_dataset_update(own.store, id, NULL, b->instance)) {
            gw_log("设备历史无法登记来源 %s：%s", b->instance, hs_error(own.store)); return NULL;
        }
    } else (void)hs_dataset_update(own.store, id, name, NULL);
    void *p = grow(own.b, &own.capb, own.nb + 1, sizeof(*own.b));
    if (!p) return NULL;
    own.b = p; binding *bd = &own.b[own.nb++]; memset(bd, 0, sizeof(*bd));
    snprintf(bd->instance, sizeof(bd->instance), "%s", b->instance); memcpy(bd->dataset, id, sizeof(id));
    snprintf(bd->name, sizeof(bd->name), "%s", name);
    return bd;
}
static int64_t gap_for(long long expected_ms) { return expected_ms > 0 ? 3 * (int64_t)expected_ms + 5000 : 0; }
/* Resolves the current revision of a point, creating or revising it when the
 * unit, type or conversion changed (docs/91 §3); a rename keeps the series. */
static int resolve(binding *bd, bpoint *p, const qbatch *b, const qrow *r)
{
    const char *key = b->text + r->key, *unit = b->text + r->unit, *schema = b->text + r->schema;
    char name[128]; clamp_utf8(name, sizeof(name), *(b->text + r->name) ? b->text + r->name : key);
    hs_series_spec spec = {.key = key, .name = name, .unit = unit, .schema = schema, .type = (enum pc_value_type)r->type,
                           .expected_ms = b->expected_ms, .max_gap_ms = gap_for(b->expected_ms)};
    uint32_t sid; hs_series_info info; char id[33]; int rc;
    if (!hs_series_lookup(own.store, bd->dataset, key, &sid) && !hs_series_info_get(own.store, sid, &info)) {
        if (info.type != r->type || strcmp(info.unit, unit) || (*info.schema && strcmp(info.schema, schema))) {
            rc = hs_series_revise(own.store, sid, &spec, id, &sid);
            if (!rc) p->run = 0;
        } else {
            rc = hs_series_update(own.store, sid, name, schema);
            if (!rc) rc = hs_series_contract(own.store, sid, spec.expected_ms, spec.max_gap_ms);
        }
    } else rc = hs_series_create(own.store, bd->dataset, &spec, id, &sid);
    if (rc) { gw_log("设备历史无法登记点位 %s/%s：%s", b->instance, key, hs_error(own.store)); return rc; }
    if (hs_series_info_get(own.store, sid, &info)) return HS_ENOENT;
    if (p->sid != sid) { p->run = 0; p->epoch = 0; }
    p->sid = sid; p->rev = info.schema_rev; p->type = r->type; p->expected_ms = b->expected_ms;
    snprintf(p->key, sizeof(p->key), "%s", key); snprintf(p->name, sizeof(p->name), "%s", name);
    snprintf(p->unit, sizeof(p->unit), "%s", unit); snprintf(p->schema, sizeof(p->schema), "%s", schema);
    return HS_OK;
}
static bpoint *bind_point(binding *bd, const qbatch *b, const qrow *r)
{
    const char *key = b->text + r->key;
    if (!*key) return NULL;
    bpoint *p = NULL;
    for (size_t i = 0; i < bd->n; i++) if (!strcmp(bd->points[i].key, key)) { p = &bd->points[i]; break; }
    if (!p) {
        bpoint fresh = {0};
        if (own.cached_points >= HS_SERIES_LIMIT - 1 || resolve(bd, &fresh, b, r)) return NULL;
        void *n = grow(bd->points, &bd->cap, bd->n + 1, sizeof(*bd->points));
        if (!n) return NULL;
        bd->points = n;
        p = &bd->points[bd->n++];
        *p = fresh;
        own.cached_points++;
    }
    char name[128]; clamp_utf8(name, sizeof(name), *(b->text + r->name) ? b->text + r->name : key);
    if (!p->sid || p->type != r->type || strcmp(p->unit, b->text + r->unit) || strcmp(p->schema, b->text + r->schema) ||
        strcmp(p->name, name) || p->expected_ms != b->expected_ms) {
        if (resolve(bd, p, b, r)) return NULL;
    }
    if (p->run != b->run) {  /* a new acquisition run is a new epoch (docs/91 §3) */
        if (!p->epoch) {
            hs_latest_info li;
            p->epoch = !hs_latest(own.store, p->sid, &li) ? li.accepted_epoch : 0;
        }
        p->epoch++; p->run = b->run;
    }
    return p;
}
static void apply_drop(qdrop *d)
{
    d->source.text = d->text;
    binding *bd = bind_source(&d->source);
    bpoint *p = bd ? bind_point(bd, &d->source, &d->point) : NULL;
    if (!p || hs_note_dropped(own.store, p->sid, d->first_ms, d->last_ms, d->samples))
        own.unattributed_drops += d->samples;
}
static void process(const qbatch *b, long long mono_ms)
{
    binding *bd = bind_source(b);
    if (!bd) { own.rejected += b->count; return; }
    hs_sample *x = grow(own.x, &own.capx, b->count, sizeof(*own.x));
    if (!x) { own.rejected += b->count; return; }
    own.x = x; size_t n = 0;
    for (size_t i = 0; i < b->count; i++) {
        const qrow *r = &b->rows[i];
        if (r->type > PC_VALUE_U8 || r->quality > PC_VALUE_UNCERTAIN) { own.rejected++; continue; }
        bpoint *p = bind_point(bd, b, r);
        if (!p) { own.rejected++; continue; }
        x[n++] = (hs_sample){.sid = p->sid, .schema_rev = p->rev, .type = r->type, .quality = r->quality, .origin = r->notification ? HS_ORIGIN_NOTIFY : HS_ORIGIN_READ,
                             .has_source = r->has_source, .source_ms = r->source_ms,
                             .has_value = r->has_value, .epoch = p->epoch, .seq = r->seq,
                             .observed_ms = r->observed_ms, .mono_ms = r->mono_ms, .value = r->value};
    }
    if (!n) return;
    int rc = hs_append(own.store, x, n, mono_ms);
    if (rc == HS_EINVAL || rc == HS_ENOMEM) { own.rejected += n; gw_log("设备历史写入被拒绝：%s", hs_error(own.store)); }
    else own.appended += n;
}
long long history_owner_poll(long long now_ms)
{
    flash_tick(now_ms);
    if (own.state != ST_READY) return 0;
    qbatch *list = NULL, **tail = &list; size_t rows = 0, bytes = 0;
    static qdrop drops[DROP_SLOTS];  /* single disk owner; keep scratch off its stack */
    size_t nd = 0, next_drop = 0;
    pthread_mutex_lock(&q.lock);
    while (q.head && rows < STEP_ROWS) {
        qbatch *b = q.head; q.head = b->next; if (!q.head) q.tail = NULL;
        b->next = NULL; *tail = b; tail = &b->next; rows += b->count; bytes += b->bytes;
    }
    q.bytes -= bytes;
    uint64_t through = q.head ? q.head->rows[0].seq - 1 : q.seq;
    while (nd < q.ndrops && q.drops[nd].after_seq <= through) nd++;
    if (nd) {
        memcpy(drops, q.drops, nd * sizeof(*drops));
        q.ndrops -= nd;
        memmove(q.drops, q.drops + nd, q.ndrops * sizeof(*drops));
    }
    own.unattributed_drops += q.overflow; q.overflow = 0;
    int more = q.head != NULL;
    pthread_mutex_unlock(&q.lock);
    long long wall = wall_ms();
    for (qbatch *b = list; b; ) {
        while (next_drop < nd && drops[next_drop].after_seq < b->rows[0].seq) apply_drop(&drops[next_drop++]);
        qbatch *next = b->next; process(b, now_ms); free(b); b = next;
    }
    while (next_drop < nd) apply_drop(&drops[next_drop++]);
    if (now_ms >= own.next_tick) {
        int r = hs_tick_at(own.store, wall, now_ms);
        if (r && r != HS_EFULL && strcmp(own.logged, hs_error(own.store))) {  /* once per reason, not per retry */
            snprintf(own.logged, sizeof(own.logged), "%s", hs_error(own.store)); gw_log("设备历史写入失败（%d）：%s", r, own.logged);
        } else if (!r && *own.logged) { hs_stats st; hs_get_stats(own.store, &st); if (!st.fault) { *own.logged = 0; gw_log("设备历史写入已恢复"); } }
        hs_stats sp; hs_get_stats(own.store, &sp);
        if (sp.last_space_evict_ms && sp.last_space_evict_ms - own.space_logged >= 3600000) {   /* at most hourly */
            own.space_logged = sp.last_space_evict_ms;
            gw_log("设备历史：所在分区剩余空间低于 %u%%，已删除最早的历史数据（累计 %llu 段）", own.min_free_pct, (unsigned long long)sp.space_evicted_segments);
        }
        unsigned step = own.commit_ms / 4;
        own.next_tick = now_ms + (step < 100 ? 100 : step > 1000 ? 1000 : step);
        exports_expire(wall);
    }
    more |= exports_step(wall);
    return more ? now_ms : own.next_tick;
}
void history_owner_stop(void)
{
    history_accept(0);
    if (own.state == ST_READY) {
        int more;
        do {
            pthread_mutex_lock(&q.lock); more = q.head != NULL; pthread_mutex_unlock(&q.lock);
            own.next_tick = 0; history_owner_poll(gw_now_ms());
        } while (more);
        exports_stop();
        int r = hs_close(own.store);
        if (r) gw_log("设备历史关闭时提交失败（%d）", r);
        own.store = NULL;
    }
    pthread_mutex_lock(&q.lock);
    while (q.head) { qbatch *b = q.head; q.head = b->next; free(b); }
    q.tail = NULL; q.bytes = 0; q.wake = NULL; q.ndrops = 0; q.overflow = 0;
    pthread_mutex_unlock(&q.lock);
    for (size_t i = 0; i < own.nb; i++) free(own.b[i].points);
    free(own.b); free(own.x);
    memset(&own, 0, sizeof(own));
}

/* ---- JSON adapters (docs/91 §11) ---- */
static void api_error(cJSON **out, const char *code, const char *message)
{
    cJSON_Delete(*out); *out = cJSON_CreateObject();
    cJSON_AddStringToObject(*out, "code", code); cJSON_AddStringToObject(*out, "error", message);
}
#define FAIL(status, code, message) do { api_error(out, code, message); return status; } while (0)
static const char *jtext(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : NULL;
}
static int jint(const cJSON *o, const char *k, long long lo, long long hi, long long fallback, long long *v)
{
    const cJSON *n = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!n || cJSON_IsNull(n)) { *v = fallback; return 0; }
    if (!cJSON_IsNumber(n) || !isfinite(n->valuedouble) || n->valuedouble != floor(n->valuedouble) ||
        n->valuedouble < (double)lo || n->valuedouble > (double)hi) return -1;
    *v = (long long)n->valuedouble; return 0;
}
static void add_ms(cJSON *o, const char *k, int64_t ms)
{
    if (ms < 0) cJSON_AddNullToObject(o, k); else cJSON_AddNumberToObject(o, k, (double)ms);
}
static cJSON *manage_json(void);
static cJSON *status_json(void)
{
    cJSON *o = cJSON_CreateObject();
    const char *states[] = {"disabled", "unavailable", "ready"};
    cJSON_AddBoolToObject(o, "enabled", own.state == ST_READY); cJSON_AddStringToObject(o, "state", states[own.state]);
    if (*own.error) cJSON_AddStringToObject(o, "error", own.error);
    if (*own.volume) cJSON_AddStringToObject(o, "volumeUuid", own.volume);
    cJSON_AddStringToObject(o, "timeAxis", "observedAtMs");
    if (own.state == ST_READY) {
        hs_stats st; hs_get_stats(own.store, &st);
        cJSON_AddNumberToObject(o, "commitMs", own.commit_ms); cJSON_AddBoolToObject(o, "recording", own.recording);
        cJSON_AddNumberToObject(o, "quotaBytes", (double)st.quota_bytes); cJSON_AddNumberToObject(o, "usageBytes", (double)st.usage_bytes);
        cJSON_AddNumberToObject(o, "rawBytes", (double)st.raw_bytes); cJSON_AddNumberToObject(o, "summaryBytes", (double)st.summary_bytes);
        cJSON_AddNumberToObject(o, "walBytes", (double)st.wal_bytes); add_ms(o, "rawOldestMs", st.raw_oldest_ms);
        cJSON_AddNumberToObject(o, "walUsedBytes", (double)st.wal_used_bytes); cJSON_AddNumberToObject(o, "walSyncs", (double)st.wal_syncs);
        cJSON_AddBoolToObject(o, "latestOnly", st.held != 0); cJSON_AddBoolToObject(o, "storageFault", st.fault != 0);
        cJSON *fs = cJSON_AddObjectToObject(o, "space");
        cJSON_AddNumberToObject(fs, "freeBytes", (double)st.fs_free_bytes); cJSON_AddNumberToObject(fs, "sizeBytes", (double)st.fs_size_bytes);
        cJSON_AddNumberToObject(fs, "minFreePct", own.min_free_pct); cJSON_AddNumberToObject(fs, "evictedSegments", (double)st.space_evicted_segments);
        add_ms(fs, "lastEvictionMs", st.last_space_evict_ms ? st.last_space_evict_ms : -1);
        if (st.fault && *hs_error(own.store)) cJSON_AddStringToObject(o, "storageError", hs_error(own.store));
        cJSON_AddBoolToObject(o, "paused", st.paused != 0); cJSON_AddBoolToObject(o, "walCorrupt", st.wal_corrupt != 0);
        cJSON_AddNumberToObject(o, "pendingSamples", (double)st.pending_samples);
        cJSON_AddNumberToObject(o, "committedRecords", (double)st.committed_rec);
        cJSON_AddNumberToObject(o, "unattributedDroppedSamples", (double)own.unattributed_drops);
        cJSON_AddNumberToObject(o, "droppedSamples", (double)(st.dropped + own.unattributed_drops)); cJSON_AddNumberToObject(o, "duplicates", (double)st.duplicates);
        cJSON_AddNumberToObject(o, "lateSamples", (double)st.late); cJSON_AddNumberToObject(o, "corruptBlocks", (double)st.corrupt_blocks);
        cJSON_AddNumberToObject(o, "evictedSegments", (double)(st.evicted_segments + st.evicted_summary_segments));
        cJSON_AddNumberToObject(o, "datasets", (double)st.datasets); cJSON_AddNumberToObject(o, "series", (double)st.series);
        cJSON_AddNumberToObject(o, "appendedSamples", (double)own.appended); cJSON_AddNumberToObject(o, "rejectedSamples", (double)own.rejected);
        cJSON *lv = cJSON_AddObjectToObject(o, "levels");   /* nothing goes for age, only for space (docs/91 §9) */
        const char *keys[] = {"raw", "s10", "m1", "m10", "h1", "d1", "quality"};
        for (int i = 0; i < HS_LEVELS + 1; i++) {
            cJSON *l = cJSON_AddObjectToObject(lv, keys[i]);
            cJSON_AddNumberToObject(l, "bytes", (double)st.level_bytes[i]); add_ms(l, "oldestMs", st.level_oldest_ms[i]);
        }
        cJSON *sh = cJSON_AddObjectToObject(o, "sharePct");
        cJSON_AddNumberToObject(sh, "m1", own.shares[0]); cJSON_AddNumberToObject(sh, "m10", own.shares[1]);
        cJSON_AddNumberToObject(sh, "top", own.shares[2]);
    }
    cJSON *qo = cJSON_AddObjectToObject(o, "queue");
    pthread_mutex_lock(&q.lock);
    cJSON_AddNumberToObject(qo, "bytes", (double)q.bytes); cJSON_AddNumberToObject(qo, "capacityBytes", QUEUE_BYTES);
    cJSON_AddNumberToObject(qo, "peakBytes", (double)q.peak);
    cJSON_AddNumberToObject(qo, "acceptedBatches", (double)q.batches); cJSON_AddNumberToObject(qo, "acceptedSamples", (double)q.samples);
    cJSON_AddNumberToObject(qo, "droppedBatches", (double)q.dropped_batches); cJSON_AddNumberToObject(qo, "droppedSamples", (double)q.dropped_samples);
    pthread_mutex_unlock(&q.lock);
    flash_json(o);
    cJSON_AddItemToObject(o, "manage", manage_json());
    return o;
}
/* Per-dataset view of the current series: latest readings come from memory,
 * not from flushed raw blocks, so a busy dataset never looks behind. */
typedef struct { hs_dataset_info d; int64_t observed_ms, good_ms; int quality, matched; } dataset_row;
static void dataset_fields(cJSON *o, const hs_dataset_info *d)
{
    cJSON *lv;
    cJSON_AddStringToObject(o, "id", d->id); cJSON_AddStringToObject(o, "name", d->name);
    if (*d->source) cJSON_AddStringToObject(o, "sourceInstanceId", d->source); else cJSON_AddNullToObject(o, "sourceInstanceId");
    cJSON_AddNumberToObject(o, "seriesCount", (double)d->current_series);
    cJSON_AddNumberToObject(o, "revisionCount", (double)d->series);
    add_ms(o, "rawOldestMs", d->oldest_ms[HS_LEVEL_RAW]); add_ms(o, "newestMs", d->newest_ms);
    lv = cJSON_AddObjectToObject(o, "oldestMs");
    for (int t = 0; t < HS_LEVELS; t++) add_ms(lv, level_names[t], d->oldest_ms[t]);
}
static cJSON *dataset_json(const dataset_row *r)
{
    cJSON *o = cJSON_CreateObject();
    dataset_fields(o, &r->d);
    add_ms(o, "lastObservedMs", r->observed_ms); add_ms(o, "lastGoodMs", r->good_ms);
    if (r->quality >= 0) cJSON_AddStringToObject(o, "lastQuality", quality_names[r->quality & 3]);
    else cJSON_AddNullToObject(o, "lastQuality");
    return o;
}
static int ci_contains(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    if (!n) return 1;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == n) return 1;
    }
    return 0;
}
static dataset_row *sort_base;
static int by_name(const void *a, const void *b)
{
    const dataset_row *x = &sort_base[*(const size_t *)a], *y = &sort_base[*(const size_t *)b];
    int c = strcmp(x->d.name, y->d.name);
    return c ? c : strcmp(x->d.id, y->d.id);
}
static int by_recent(const void *a, const void *b)
{
    const dataset_row *x = &sort_base[*(const size_t *)a], *y = &sort_base[*(const size_t *)b];
    if (x->observed_ms != y->observed_ms) return x->observed_ms > y->observed_ms ? -1 : 1;
    return by_name(a, b);
}
static int by_id(const void *a, const void *b)
{
    return strcmp(sort_base[*(const size_t *)a].d.id, sort_base[*(const size_t *)b].d.id);
}
static const char *find_key;
static int find_id(const void *key, const void *b)
{
    (void)key; return strcmp(find_key, sort_base[*(const size_t *)b].d.id);
}
static int api_datasets(const cJSON *req, cJSON **out)
{
    long long offset, limit; const char *search = jtext(req, "search"), *sort = jtext(req, "sort");
    if (jint(req, "offset", 0, 1 << 30, 0, &offset) || jint(req, "limit", 1, LIST_MAX, 50, &limit) || (search && strlen(search) > 120) ||
        (sort && strcmp(sort, "name") && strcmp(sort, "recent")))
        FAIL(400, "invalid", "资料列表参数无效");
    size_t n = hs_dataset_count(own.store), m = 0;
    dataset_row *all = calloc(n ? n : 1, sizeof(*all)); size_t *idx = calloc(n ? n : 1, sizeof(*idx)), *ids = calloc(n ? n : 1, sizeof(*ids));
    if (!all || !idx || !ids) { free(all); free(idx); free(ids); FAIL(503, "busy", "设备历史暂时不可用"); }
    size_t valid = 0;
    for (size_t i = 0; i < n; i++) {
        if (hs_dataset_at(own.store, i, &all[i].d)) { all[i].d.id[0] = 0; continue; }
        all[i].observed_ms = all[i].good_ms = -1; all[i].quality = -1;
        all[i].matched = !search || ci_contains(all[i].d.name, search) || ci_contains(all[i].d.source, search);
        ids[valid++] = i;
    }
    sort_base = all;
    if (valid > 1) qsort(ids, valid, sizeof(*ids), by_id);
    for (size_t i = 0, total = hs_series_count(own.store); i < total; i++) {
        hs_series_info s; hs_latest_info li;
        if (hs_series_at(own.store, i, &s) || s.retired) continue;
        find_key = s.dataset_id;
        size_t *hit = bsearch(s.dataset_id, ids, valid, sizeof(*ids), find_id);
        if (!hit) continue;
        dataset_row *r = &all[*hit];
        if (search && !r->matched) r->matched = ci_contains(s.name, search) || ci_contains(s.key, search);
        if (hs_latest(own.store, s.sid, &li)) continue;
        if (li.has_observed && li.observed.observed_ms > r->observed_ms) { r->observed_ms = li.observed.observed_ms; r->quality = li.observed.quality; }
        if (li.has_good && li.good.observed_ms > r->good_ms) r->good_ms = li.good.observed_ms;
    }
    for (size_t i = 0; i < valid; i++) if (all[ids[i]].matched) idx[m++] = ids[i];
    if (m > 1) qsort(idx, m, sizeof(*idx), sort && !strcmp(sort, "recent") ? by_recent : by_name);
    *out = cJSON_CreateObject(); cJSON *items = cJSON_AddArrayToObject(*out, "items");
    for (size_t i = (size_t)offset; i < m && i < (size_t)(offset + limit); i++) cJSON_AddItemToArray(items, dataset_json(&all[idx[i]]));
    cJSON_AddNumberToObject(*out, "total", (double)m); cJSON_AddNumberToObject(*out, "offset", (double)offset);
    free(all); free(idx); free(ids);
    return 200;
}
static cJSON *sample_json(const hs_sample *x)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "timeMs", (double)x->observed_ms);
    if (x->has_value && isfinite(x->value)) {
        if (x->type == PC_VALUE_BOOL) cJSON_AddBoolToObject(o, "value", x->value != 0);
        else cJSON_AddNumberToObject(o, "value", x->value);
    } else cJSON_AddNullToObject(o, "value");
    cJSON_AddStringToObject(o, "quality", quality_names[x->quality & 3]);
    cJSON_AddNumberToObject(o, "epoch", x->epoch); cJSON_AddNumberToObject(o, "seq", (double)x->seq);
    return o;
}
static void add_latest(cJSON *o, uint32_t sid)
{
    hs_latest_info li;
    if (hs_latest(own.store, sid, &li)) return;
    if (li.has_observed) cJSON_AddItemToObject(o, "lastObserved", sample_json(&li.observed)); else cJSON_AddNullToObject(o, "lastObserved");
    if (li.has_good) cJSON_AddItemToObject(o, "lastGood", sample_json(&li.good)); else cJSON_AddNullToObject(o, "lastGood");
    cJSON_AddNumberToObject(o, "dropped", (double)li.dropped); cJSON_AddNumberToObject(o, "duplicates", (double)li.duplicates);
    if (li.dropped && li.gap_last_ms >= li.gap_first_ms) {
        cJSON *g = cJSON_AddObjectToObject(o, "lastGap");
        cJSON_AddNumberToObject(g, "firstMs", (double)li.gap_first_ms); cJSON_AddNumberToObject(g, "lastMs", (double)li.gap_last_ms);
    }
}
static cJSON *series_json(const hs_series_info *s)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", s->id); cJSON_AddStringToObject(o, "datasetId", s->dataset_id);
    cJSON_AddStringToObject(o, "key", s->key); cJSON_AddStringToObject(o, "name", s->name); cJSON_AddStringToObject(o, "unit", s->unit);
    cJSON_AddStringToObject(o, "type", type_names[s->type < 9 ? s->type : 6]);
    cJSON_AddNumberToObject(o, "schemaRevision", s->schema_rev); cJSON_AddBoolToObject(o, "retired", s->retired != 0);
    cJSON_AddNumberToObject(o, "expectedMs", (double)s->expected_ms); cJSON_AddNumberToObject(o, "maxGapMs", (double)s->max_gap_ms);
    cJSON *lv = cJSON_AddArrayToObject(o, "levels");
    for (int t = 0; t < HS_LEVELS; t++) if (s->levels >> t & 1) cJSON_AddItemToArray(lv, cJSON_CreateString(level_names[t]));
    return o;
}
static int api_series(const cJSON *req, cJSON **out)
{
    const char *id = jtext(req, "datasetId"); hs_dataset_info d;
    int all = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(req, "includeRetired"));
    if (!id || hs_dataset_get(own.store, id, &d)) FAIL(404, "dataset_not_found", "设备历史资料不存在或已删除");
    *out = cJSON_CreateObject();
    cJSON *ds = cJSON_AddObjectToObject(*out, "dataset");
    dataset_fields(ds, &d);
    cJSON *items = cJSON_AddArrayToObject(*out, "items");
    for (size_t i = 0, n = hs_series_count(own.store); i < n; i++) {
        hs_series_info s;
        if (hs_series_at(own.store, i, &s) || strcmp(s.dataset_id, id) || (s.retired && !all)) continue;
        cJSON *o = series_json(&s); add_latest(o, s.sid); cJSON_AddItemToArray(items, o);
    }
    return 200;
}
static int series_ids(const cJSON *req, size_t max, uint32_t *sids, hs_series_info *info, size_t *count, cJSON **out)
{
    const cJSON *ids = cJSON_GetObjectItemCaseSensitive(req, "seriesIds"), *e; size_t n = 0;
    if (!cJSON_IsArray(ids) || !cJSON_GetArraySize(ids) || (size_t)cJSON_GetArraySize(ids) > max) FAIL(400, "invalid", "点位列表为空或超过上限");
    cJSON_ArrayForEach(e, ids) {
        if (!cJSON_IsString(e) || hs_series_find(own.store, e->valuestring, &sids[n]) || hs_series_info_get(own.store, sids[n], &info[n]))
            FAIL(404, "series_not_found", "点位不存在或已删除");
        for (size_t k = 0; k < n; k++) if (sids[k] == sids[n]) FAIL(400, "invalid", "点位重复");
        n++;
    }
    *count = n; return 0;
}
static int api_latest(const cJSON *req, cJSON **out)
{
    uint32_t sids[LATEST_MAX]; hs_series_info *info = calloc(LATEST_MAX, sizeof(*info)); size_t n;
    if (!info) FAIL(503, "busy", "设备历史暂时不可用");
    int r = series_ids(req, LATEST_MAX, sids, info, &n, out);
    if (r) { free(info); return r; }
    *out = cJSON_CreateObject(); cJSON *items = cJSON_AddArrayToObject(*out, "items");
    for (size_t i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "seriesId", info[i].id); cJSON_AddBoolToObject(o, "durable", 1);
        add_latest(o, sids[i]); cJSON_AddItemToArray(items, o);
    }
    free(info);
    return 200;
}
static void add_value(cJSON *row, int valid, uint8_t type, double v)
{
    if (!valid || !isfinite(v)) cJSON_AddItemToArray(row, cJSON_CreateNull());
    else if (type == PC_VALUE_BOOL) cJSON_AddItemToArray(row, cJSON_CreateBool(v != 0));
    else cJSON_AddItemToArray(row, cJSON_CreateNumber(v));
}
static cJSON *bucket_row(const hs_bucket *b, uint8_t type)
{
    cJSON *r = cJSON_CreateArray(); int v = b->nval > 0;
    double cell[] = {(double)b->start_ms, (double)b->width_ms};
    for (int i = 0; i < 2; i++) cJSON_AddItemToArray(r, cJSON_CreateNumber(cell[i]));
    cJSON_AddItemToArray(r, cJSON_CreateString(level_names[b->level >= 0 && b->level < HS_LEVELS ? b->level : 0]));
    double counts[] = {b->count, b->good, b->bad, b->stale, b->uncertain, b->flags};
    for (int i = 0; i < 6; i++) cJSON_AddItemToArray(r, cJSON_CreateNumber(counts[i]));
    const hs_point *pts[] = {&b->first, &b->min, &b->max, &b->last};
    for (int i = 0; i < 4; i++) {
        if (v) cJSON_AddItemToArray(r, cJSON_CreateNumber((double)pts[i]->t_ms)); else cJSON_AddItemToArray(r, cJSON_CreateNull());
        add_value(r, v, type, pts[i]->value);
    }
    add_value(r, v && type != PC_VALUE_BOOL, type, b->mean);
    add_value(r, v && type != PC_VALUE_BOOL, type, b->nval > 1 ? sqrt(b->m2 / (double)(b->nval - 1)) : 0);
    if (b->count) cJSON_AddItemToArray(r, cJSON_CreateNumber((double)b->t_last)); else cJSON_AddItemToArray(r, cJSON_CreateNull());
    return r;
}
static int api_query(const cJSON *req, cJSON **out)
{
    long long from, to, width, vertices, inputs, version;
    if (jint(req, "schemaVersion", 1, 1, 1, &version) || jint(req, "fromMs", 0, 9000000000000000LL, -1, &from) ||
        jint(req, "toMs", 1, 9000000000000000LL, -1, &to) || from < 0 || to <= from || to - from > 20LL * 366 * 86400000LL ||
        jint(req, "viewportWidth", 1, 8192, 960, &width) || jint(req, "maxVertices", 4, 4000, 0, &vertices) ||
        jint(req, "maxInputRecords", 1, 1 << 24, 0, &inputs))
        FAIL(400, "invalid", "查询范围或显示宽度无效");
    const char *res = jtext(req, "resolution"); int level = -1;
    if (res && strcmp(res, "auto")) {
        level = -2;
        for (int t = 0; t < HS_LEVELS; t++) if (!strcmp(res, level_names[t])) level = t;
        if (level == -2) FAIL(400, "invalid", "分辨率无效");
    }
    uint32_t sids[QUERY_SERIES_MAX]; hs_series_info info[QUERY_SERIES_MAX]; size_t n;
    int r = series_ids(req, QUERY_SERIES_MAX, sids, info, &n, out);
    if (r) return r;
    if (level > 0) for (size_t i = 0; i < n; i++) if (!(info[i].levels >> level & 1)) FAIL(400, "level_unavailable", "该点位不保存此分辨率");
    unsigned per = (unsigned)(vertices ? vertices : (width < 1000 ? 4 * width : 4000));
    if (per * n > QUERY_VERTICES_MAX) per = QUERY_VERTICES_MAX / (unsigned)n;
    *out = cJSON_CreateObject();
    cJSON_AddNumberToObject(*out, "schemaVersion", 1);
    cJSON_AddNumberToObject(*out, "fromMs", (double)from); cJSON_AddNumberToObject(*out, "toMs", (double)to);
    cJSON_AddStringToObject(*out, "timeAxis", "observedAtMs"); cJSON_AddStringToObject(*out, "timeZone", "UTC");
    const char *columns[] = {"startMs", "widthMs", "level", "count", "good", "bad", "stale", "uncertain", "flags",
                             "firstMs", "first", "minMs", "min", "maxMs", "max", "lastMs", "last", "mean", "std", "lastObservedMs"};
    cJSON_AddItemToObject(*out, "columns", cJSON_CreateStringArray(columns, sizeof(columns) / sizeof(*columns)));
    cJSON *bits = cJSON_AddObjectToObject(*out, "flagBits");
    cJSON_AddNumberToObject(bits, "gap", HS_BF_GAP); cJSON_AddNumberToObject(bits, "clock", HS_BF_CLOCK);
    cJSON_AddNumberToObject(bits, "provisional", HS_BF_PROVISIONAL); cJSON_AddNumberToObject(bits, "partial", HS_BF_PARTIAL);
    cJSON_AddNumberToObject(bits, "nonfinite", HS_BF_NONFINITE);
    cJSON *list = cJSON_AddArrayToObject(*out, "series");
    for (size_t i = 0; i < n; i++) {
        hs_query_in in = {.sid = sids[i], .from_ms = from, .to_ms = to, .viewport_px = (unsigned)width,
                          .max_vertices = per, .level = level, .max_input_records = (uint64_t)inputs};
        hs_query_out qo; int rc = hs_query(own.store, &in, &qo);
        cJSON *o = cJSON_CreateObject(); cJSON_AddItemToArray(list, o);
        cJSON_AddStringToObject(o, "seriesId", info[i].id); cJSON_AddStringToObject(o, "key", info[i].key);
        cJSON_AddStringToObject(o, "name", info[i].name); cJSON_AddStringToObject(o, "unit", info[i].unit);
        cJSON_AddStringToObject(o, "type", type_names[info[i].type < 9 ? info[i].type : 6]);
        if (rc && rc != HS_ECORRUPT) {
            cJSON_AddStringToObject(o, "status", rc == HS_ENOMEM ? "busy" : "error");
            cJSON_AddStringToObject(o, "error", hs_error(own.store));
            continue;
        }
        cJSON_AddStringToObject(o, "status", rc == HS_ECORRUPT ? "partially_unreadable" : "ok");
        cJSON_AddStringToObject(o, "level", level_names[qo.level >= 0 && qo.level < HS_LEVELS ? qo.level : 0]);
        cJSON_AddNumberToObject(o, "bucketMs", (double)qo.bucket_ms);
        cJSON_AddBoolToObject(o, "mixed", qo.mixed != 0); cJSON_AddBoolToObject(o, "provisional", qo.provisional != 0);
        cJSON_AddBoolToObject(o, "limitedByRetention", qo.limited_by_retention != 0); cJSON_AddBoolToObject(o, "truncated", qo.truncated != 0);
        add_ms(o, "coveredFromMs", qo.covered_from_ms); cJSON_AddNumberToObject(o, "inputRecords", (double)qo.input_records);
        cJSON *rows = cJSON_AddArrayToObject(o, "buckets");
        for (size_t k = 0; k < qo.count; k++) cJSON_AddItemToArray(rows, bucket_row(&qo.buckets[k], info[i].type));
        cJSON *ivs = cJSON_AddArrayToObject(o, "intervals");
        for (size_t k = 0; k < qo.interval_count; k++) {
            const hs_interval *iv = &qo.intervals[k]; cJSON *e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "kind", iv->kind < 5 ? kind_names[iv->kind] : "unknown");
            cJSON_AddNumberToObject(e, "startMs", (double)iv->start_ms); cJSON_AddNumberToObject(e, "endMs", (double)iv->end_ms);
            cJSON_AddItemToArray(ivs, e);
        }
        cJSON_AddBoolToObject(o, "intervalsTruncated", qo.intervals_truncated != 0);
        hs_query_free(&qo);
    }
    return 200;
}

/* ---- raw CSV exports (docs/91 §12) ----
 * One job at a time, written in hour-long pieces per series between disk jobs
 * into <root>/exports, so a long export never stalls acquisition or uploads.
 * Rows come from raw samples only, never from summaries. Finished files are
 * kept for a day, at most EXPORT_KEEP of them within EXPORT_BUDGET bytes. The
 * job table lives in memory, so the directory is emptied when the owner starts. */
#define EXPORT_KEEP 8
#define EXPORT_SERIES 64
#define EXPORT_MAX_BYTES (128ull << 20)
#define EXPORT_BUDGET (256ull << 20)
#define EXPORT_TTL_MS (24LL * 3600 * 1000)
#define EXPORT_WINDOW_MS 3600000LL
#define EXPORT_STEP_MS 40
enum { EX_FREE, EX_RUNNING, EX_DONE, EX_FAILED, EX_CANCELED };
typedef struct {
    int state, unreadable, partial_raw; char id[33], dataset[33], name[128], error[200];
    uint32_t sids[EXPORT_SERIES]; char series_ids[EXPORT_SERIES][33]; size_t nsid, cur;
    int64_t from_ms, to_ms, cursor;
    uint64_t rows, estimate_rows, estimate_bytes, bytes;
    long long created, finished;
    FILE *f;
} export_job;
static export_job ex[EXPORT_KEEP];

static void export_path(char *out, size_t cap, const char *id, const char *ext)
{
    snprintf(out, cap, "%s/exports%s%s%s%s", own.root, id ? "/" : "", id ? id : "", id ? "." : "", id ? ext : "");
}
static int hex32(const char *id)
{
    if (!id || strlen(id) != 32) return 0;
    for (int i = 0; i < 32; i++) if (!isxdigit((unsigned char)id[i]) || isupper((unsigned char)id[i])) return 0;
    return 1;
}
static void exports_start(void)
{
    char dir[320]; export_path(dir, sizeof(dir), NULL, NULL);
    if (mkdir(dir, 0700) && errno != EEXIST) { gw_log("设备历史导出目录不可用：%s", strerror(errno)); return; }
    DIR *d = opendir(dir); struct dirent *e;
    if (!d) return;
    while ((e = readdir(d))) {   /* files of a previous process have no job any more */
        char id[33], path[600]; const char *dot = strchr(e->d_name, '.');
        if (!dot || dot - e->d_name != 32 || (strcmp(dot, ".csv") && strcmp(dot, ".part"))) continue;
        memcpy(id, e->d_name, 32); id[32] = 0;
        if (!hex32(id)) continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name); unlink(path);
    }
    closedir(d);
}
static void export_remove(export_job *j)
{
    char path[400];
    if (j->f) { fclose(j->f); j->f = NULL; }
    export_path(path, sizeof(path), j->id, "part"); unlink(path);
    export_path(path, sizeof(path), j->id, "csv"); unlink(path);
}
static void exports_stop(void)
{
    for (int i = 0; i < EXPORT_KEEP; i++) if (ex[i].state == EX_RUNNING) export_remove(&ex[i]);
    memset(ex, 0, sizeof(ex));
}
static void exports_expire(long long now)
{
    for (int i = 0; i < EXPORT_KEEP; i++)
        if (ex[i].state > EX_RUNNING && now - ex[i].finished > EXPORT_TTL_MS) { export_remove(&ex[i]); memset(&ex[i], 0, sizeof(ex[i])); }
}
static int export_write(void *ctx, const char *data, size_t len)
{
    export_job *j = ctx;
    if (j->bytes + len > EXPORT_MAX_BYTES) {
        snprintf(j->error, sizeof(j->error), "导出超过单个文件上限 %llu MiB，请缩小时间范围或减少点位", (unsigned long long)(EXPORT_MAX_BYTES >> 20));
        return 1;
    }
    if (fwrite(data, 1, len, j->f) != len) { snprintf(j->error, sizeof(j->error), "写入导出文件失败：%s", strerror(errno)); return 1; }
    j->bytes += len; j->rows++;   /* the store writes one row per call */
    return 0;
}
static void export_finish(export_job *j, int ok, long long now)
{
    char part[400], done[400]; int failed = 0;
    export_path(part, sizeof(part), j->id, "part"); export_path(done, sizeof(done), j->id, "csv");
    if (ok && (fflush(j->f) || fsync(fileno(j->f)))) failed = 1;
    if (fclose(j->f)) failed = 1;
    j->f = NULL; j->finished = now;
    if (ok && !failed && !rename(part, done)) { j->state = EX_DONE; return; }
    if (ok && !*j->error) snprintf(j->error, sizeof(j->error), "保存导出文件失败：%s", strerror(errno));
    unlink(part); j->state = EX_FAILED;
}
static int exports_step(long long now)
{
    export_job *j = NULL;
    for (int i = 0; i < EXPORT_KEEP && !j; i++) if (ex[i].state == EX_RUNNING) j = &ex[i];
    if (!j) return 0;
    long long until = gw_now_ms() + EXPORT_STEP_MS;
    while (j->cur < j->nsid) {
        int64_t a = j->cursor, b = (a / EXPORT_WINDOW_MS + 1) * EXPORT_WINDOW_MS;
        if (b > j->to_ms) b = j->to_ms;
        int r = hs_export_csv_rows(own.store, j->sids[j->cur], a, b, export_write, j);
        if (r == HS_ECORRUPT) j->unreadable = 1;
        else if (r) {
            if (!*j->error) snprintf(j->error, sizeof(j->error), "读取历史失败（%d）：%s", r, hs_error(own.store));
            export_finish(j, 0, now); return 0;
        }
        j->cursor = b;
        if (b >= j->to_ms) { j->cur++; j->cursor = j->from_ms; }
        if (gw_now_ms() >= until) return 1;
    }
    if (j->partial_raw && !j->rows) {
        snprintf(j->error, sizeof(j->error), "%s", "所选时段的原始数据已过期，无法导出");
        export_finish(j, 0, now);
    } else export_finish(j, 1, now);
    return 0;
}
/* Disk thread: the download stream of a finished export (see disk_read). */
int history_export_open(const char *id, gw_file *file)
{
    if (own.state != ST_READY || !hex32(id)) return -404;
    for (int i = 0; i < EXPORT_KEEP; i++) {
        export_job *j = &ex[i];
        if (j->state != EX_DONE || strcmp(j->id, id)) continue;
        char path[400]; struct stat st; export_path(path, sizeof(path), id, "csv");
        int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) { if (fd >= 0) close(fd); return -404; }
        memset(file, 0, sizeof(*file));
        snprintf(file->id, sizeof(file->id), "%s", id); snprintf(file->name, sizeof(file->name), "%s.csv", j->name);
        snprintf(file->mime, sizeof(file->mime), "text/csv; charset=utf-8"); file->size = (size_t)st.st_size;
        return fd;
    }
    return -404;
}
static const char *const export_states[] = {"", "running", "done", "failed", "canceled"};
static cJSON *export_json(const export_job *j)
{
    cJSON *o = cJSON_CreateObject(), *ids = cJSON_AddArrayToObject(o, "seriesIds");
    cJSON_AddStringToObject(o, "id", j->id); cJSON_AddStringToObject(o, "datasetId", j->dataset);
    cJSON_AddStringToObject(o, "name", j->name); cJSON_AddStringToObject(o, "state", export_states[j->state]);
    cJSON_AddStringToObject(o, "format", "csv-long"); cJSON_AddStringToObject(o, "resolution", "raw");
    for (size_t i = 0; i < j->nsid; i++) cJSON_AddItemToArray(ids, cJSON_CreateString(j->series_ids[i]));
    cJSON_AddNumberToObject(o, "fromMs", (double)j->from_ms); cJSON_AddNumberToObject(o, "toMs", (double)j->to_ms);
    double span = (double)(j->to_ms - j->from_ms), part = span > 0 ? (double)(j->cursor - j->from_ms) / span : 1;
    double progress = j->state == EX_DONE ? 1 : j->nsid ? ((double)j->cur + (j->cur < j->nsid ? part : 0)) / (double)j->nsid : 1;
    cJSON_AddNumberToObject(o, "progress", progress < 0 ? 0 : progress > 1 ? 1 : progress);
    cJSON_AddNumberToObject(o, "rows", (double)j->rows); cJSON_AddNumberToObject(o, "bytes", (double)j->bytes);
    cJSON_AddNumberToObject(o, "estimateRows", (double)j->estimate_rows); cJSON_AddNumberToObject(o, "estimateBytes", (double)j->estimate_bytes);
    cJSON_AddNumberToObject(o, "createdMs", (double)j->created);
    if (j->state > EX_RUNNING) {
        cJSON_AddNumberToObject(o, "finishedMs", (double)j->finished);
        cJSON_AddNumberToObject(o, "expiresMs", (double)(j->finished + EXPORT_TTL_MS));
    }
    cJSON_AddBoolToObject(o, "partiallyUnreadable", j->unreadable != 0);
    if (*j->error) cJSON_AddStringToObject(o, "error", j->error);
    return o;
}
static export_job *export_find(const char *id)
{
    if (!hex32(id)) return NULL;
    for (int i = 0; i < EXPORT_KEEP; i++) if (ex[i].state != EX_FREE && !strcmp(ex[i].id, id)) return &ex[i];
    return NULL;
}
/* A free slot within the byte budget; finished jobs are evicted oldest first. */
static export_job *export_slot(uint64_t need)
{
    for (;;) {
        uint64_t used = 0; export_job *free_slot = NULL, *oldest = NULL;
        for (int i = 0; i < EXPORT_KEEP; i++) {
            export_job *j = &ex[i];
            if (j->state == EX_FREE) { if (!free_slot) free_slot = j; continue; }
            if (j->state == EX_DONE) used += j->bytes;
            if (j->state != EX_RUNNING && (!oldest || j->finished < oldest->finished)) oldest = j;
        }
        if (free_slot && used + need <= EXPORT_BUDGET) return free_slot;
        if (!oldest) return NULL;
        export_remove(oldest); memset(oldest, 0, sizeof(*oldest));
    }
}
static int api_export_create(const cJSON *req, cJSON **out)
{
    long long from, to; const char *dataset = jtext(req, "datasetId");
    int partial = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(req, "allowPartial"));
    long long now = wall_ms();
    if (jint(req, "fromMs", 0, 9000000000000000LL, -1, &from) || jint(req, "toMs", 1, 9000000000000000LL, -1, &to) || from < 0 || to <= from)
        FAIL(400, "invalid", "导出时间范围无效");
    if (to > now) to = now;   /* the watermark: nothing observed after the request */
    if (to <= from) FAIL(400, "invalid", "导出时间范围还没有数据");
    for (int i = 0; i < EXPORT_KEEP; i++) if (ex[i].state == EX_RUNNING) FAIL(409, "busy", "已有导出正在进行，请等待完成或取消后再试");
    uint32_t sids[EXPORT_SERIES]; hs_series_info *info = calloc(EXPORT_SERIES, sizeof(*info)); size_t n;
    if (!info) FAIL(503, "busy", "设备历史暂时不可用");
    int r = series_ids(req, EXPORT_SERIES, sids, info, &n, out);
    if (r) { free(info); return r; }
    for (size_t i = 0; i < n; i++)
        if (dataset && strcmp(info[i].dataset_id, dataset)) { free(info); FAIL(400, "invalid", "点位不属于同一份历史资料"); }
    /* A retained summary in the missing portion distinguishes expiration
     * from an empty range or a point that started recording later. */
    int lost = 0, missing_series = 0; int64_t available = -1;
    uint64_t rows = 0, bytes = strlen(hs_export_csv_header()) + 3;
    cJSON *coverage = cJSON_CreateArray();
    for (size_t i = 0; i < n; i++) {
        int64_t raw = hs_level_oldest(own.store, sids[i], HS_LEVEL_RAW);
        if (hs_raw_expired(own.store, sids[i], from, to, raw)) {
            cJSON *c = cJSON_CreateObject(); cJSON_AddItemToArray(coverage, c);
            cJSON_AddStringToObject(c, "seriesId", info[i].id); add_ms(c, "rawOldestMs", raw);
            if (raw > available) available = raw;
            if (raw < 0 || raw >= to) missing_series = 1;
            lost = 1;
        }
        uint64_t k = hs_raw_count(own.store, sids[i], from, to);
        rows += k; bytes += k * (110 + strlen(info[i].name) + strlen(info[i].unit) + 2 * 33);
    }
    if (lost && (!rows || !partial)) {
        free(info);
        if (!rows) api_error(out, "raw_unavailable", "所选时段的原始数据已过期，无法导出");
        else {
            api_error(out, "partial_raw", "所选时段的部分原始数据已过期");
            add_ms(*out, "availableFromMs", missing_series ? -1 : available);
        }
        cJSON_AddItemToObject(*out, "coverage", coverage); return 409;
    }
    cJSON_Delete(coverage);
    if (bytes > EXPORT_MAX_BYTES) {
        free(info); api_error(out, "too_large", "导出预计超过单个文件上限，请缩小时间范围或减少点位");
        cJSON_AddNumberToObject(*out, "estimateBytes", (double)bytes); cJSON_AddNumberToObject(*out, "maxBytes", (double)EXPORT_MAX_BYTES);
        return 413;
    }
    struct statvfs vs; char dir[320]; export_path(dir, sizeof(dir), NULL, NULL);
    if (statvfs(dir, &vs) || (uint64_t)vs.f_bavail * vs.f_frsize < bytes + bytes / 4 + (16ull << 20)) { free(info); FAIL(507, "no_space", "历史存储所在空间不足，无法导出"); }
    export_job *j = export_slot(bytes);
    if (!j) { free(info); FAIL(507, "no_space", "导出暂存空间已满，请稍后再试"); }
    memset(j, 0, sizeof(*j));
    uint8_t b[16];
    if (getrandom(b, sizeof(b), 0) != (ssize_t)sizeof(b)) { free(info); FAIL(503, "busy", "无法生成导出标识"); }
    for (int i = 0; i < 16; i++) snprintf(j->id + 2 * i, 3, "%02x", b[i]);
    char path[400]; export_path(path, sizeof(path), j->id, "part");
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    j->f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!j->f) { if (fd >= 0) close(fd); unlink(path); memset(j, 0, sizeof(*j)); free(info); FAIL(503, "io", "无法创建导出文件"); }
    hs_dataset_info d;
    snprintf(j->dataset, sizeof(j->dataset), "%s", info[0].dataset_id);
    snprintf(j->name, sizeof(j->name), "%s", hs_dataset_get(own.store, info[0].dataset_id, &d) ? "history" : d.name);
    for (size_t i = 0; i < n; i++) { j->sids[i] = sids[i]; snprintf(j->series_ids[i], sizeof(j->series_ids[i]), "%s", info[i].id); }
    j->nsid = n; j->from_ms = from; j->to_ms = to; j->cursor = from; j->created = now;
    j->estimate_rows = rows; j->estimate_bytes = bytes; j->partial_raw = lost; j->state = EX_RUNNING;
    free(info);
    static const char bom[] = "\xef\xbb\xbf";   /* spreadsheet programs read the names as UTF-8 */
    const char *head = hs_export_csv_header();
    if (fwrite(bom, 1, 3, j->f) != 3 || fwrite(head, 1, strlen(head), j->f) != strlen(head)) {
        snprintf(j->error, sizeof(j->error), "写入导出文件失败：%s", strerror(errno)); export_finish(j, 0, now);
    } else j->bytes = 3 + strlen(head);
    *out = export_json(j);
    return 200;
}
static int api_export_list(const cJSON *req, cJSON **out)
{
    const char *dataset = jtext(req, "datasetId");
    *out = cJSON_CreateObject(); cJSON *items = cJSON_AddArrayToObject(*out, "items");
    const export_job *order[EXPORT_KEEP]; size_t n = 0;
    for (int i = 0; i < EXPORT_KEEP; i++) if (ex[i].state != EX_FREE && (!dataset || !strcmp(ex[i].dataset, dataset))) order[n++] = &ex[i];
    for (size_t i = 1; i < n; i++) for (size_t k = i; k && order[k]->created > order[k - 1]->created; k--) { const export_job *t = order[k]; order[k] = order[k - 1]; order[k - 1] = t; }
    for (size_t i = 0; i < n; i++) cJSON_AddItemToArray(items, export_json(order[i]));
    cJSON_AddNumberToObject(*out, "maxBytes", (double)EXPORT_MAX_BYTES); cJSON_AddNumberToObject(*out, "keepMs", (double)EXPORT_TTL_MS);
    return 200;
}
static int api_export_get(const cJSON *req, cJSON **out)
{
    export_job *j = export_find(jtext(req, "id"));
    if (!j) FAIL(404, "export_not_found", "导出不存在或已过期");
    *out = export_json(j); return 200;
}
/* Cancels a running export, or deletes a finished one. */
static int api_export_cancel(const cJSON *req, cJSON **out)
{
    export_job *j = export_find(jtext(req, "id"));
    if (!j) FAIL(404, "export_not_found", "导出不存在或已过期");
    if (j->state == EX_RUNNING) {
        export_remove(j); j->state = EX_CANCELED; j->finished = wall_ms();
        *out = export_json(j); return 200;
    }
    export_remove(j); memset(j, 0, sizeof(*j));
    *out = cJSON_CreateObject(); cJSON_AddBoolToObject(*out, "deleted", 1); return 200;
}

/* ---- conversation references (docs/91 §10.2) ----
 * The model gets a short, exact-where-possible summary per point plus the ids
 * to ask for more; the browser keeps only the reference. Counts, extremes and
 * the last value come from full buckets; the mean is weighted and approximate. */
#define REF_SERIES_MAX 8
#define REF_TOTAL_SERIES 16
/* Time zone the browser sent with the latest turn of a conversation, so the
 * model reads and writes the user's local times. Storage owner only. */
typedef struct { char thread[80], name[48]; int offset; unsigned long long used; } turn_zone;
static turn_zone zones[32];
static unsigned long long zone_clock;
static int out_offset;   /* minutes east of UTC used by iso_time */
void history_turn_zone(const char *thread, const char *name, int offset_min)
{
    turn_zone *z = NULL, *old = &zones[0];
    for (size_t i = 0; i < sizeof(zones) / sizeof(zones[0]) && !z; i++) {
        if (!strcmp(zones[i].thread, thread)) z = &zones[i];
        else if (zones[i].used < old->used) old = &zones[i];
    }
    if (!z) z = old;
    snprintf(z->thread, sizeof(z->thread), "%s", thread); snprintf(z->name, sizeof(z->name), "%s", name ? name : "");
    z->offset = offset_min; z->used = ++zone_clock;
}
static const turn_zone *zone_find(const char *thread)
{
    for (size_t i = 0; thread && *thread && i < sizeof(zones) / sizeof(zones[0]); i++)
        if (!strcmp(zones[i].thread, thread)) return &zones[i];
    return NULL;
}
static void zone_label(char out[80], const turn_zone *z)
{
    int o = z ? z->offset : 0, a = o < 0 ? -o : o;
    if (!z) snprintf(out, 80, "UTC");
    else snprintf(out, 80, "%s%sUTC%c%02d:%02d%s", z->name, *z->name ? " (" : "", o < 0 ? '-' : '+', a / 60, a % 60, *z->name ? ")" : "");
}
static void iso_time(char out[32], int64_t ms)
{
    time_t t = (time_t)(ms / 1000 + out_offset * 60LL); struct tm tm; int a = out_offset < 0 ? -out_offset : out_offset;
    if (ms < 0 || !gmtime_r(&t, &tm)) { snprintf(out, 32, "unknown"); return; }
    size_t n = strftime(out, 32, "%Y-%m-%dT%H:%M:%S", &tm);
    if (!out_offset) snprintf(out + n, 32 - n, "Z");
    else snprintf(out + n, 32 - n, "%c%02d:%02d", out_offset < 0 ? '-' : '+', a / 60, a % 60);
}
static void add_value_field(cJSON *o, const char *k, uint8_t type, double v)
{
    if (!isfinite(v)) cJSON_AddNullToObject(o, k);
    else if (type == PC_VALUE_BOOL) cJSON_AddBoolToObject(o, k, v != 0);
    else cJSON_AddNumberToObject(o, k, round(v * 1e6) / 1e6);
}
static int ids_in(const cJSON *ids, size_t max, char out[][33], size_t *n)
{
    const cJSON *e; *n = 0;
    if (!cJSON_IsArray(ids) || !cJSON_GetArraySize(ids) || (size_t)cJSON_GetArraySize(ids) > max) return -1;
    cJSON_ArrayForEach(e, ids) {
        if (!cJSON_IsString(e) || !hex32(e->valuestring)) return -1;
        for (size_t k = 0; k < *n; k++) if (!strcmp(out[k], e->valuestring)) return -1;
        snprintf(out[(*n)++], 33, "%s", e->valuestring);
    }
    return 0;
}
int history_reference_valid(const char *dataset_id, const cJSON *series_ids)
{
    char ids[EXPORT_SERIES][33]; size_t n; hs_dataset_info d;
    if (own.state != ST_READY || !hex32(dataset_id) || ids_in(series_ids, EXPORT_SERIES, ids, &n) || hs_dataset_get(own.store, dataset_id, &d)) return 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t sid; hs_series_info info;
        if (hs_series_find(own.store, ids[i], &sid) || hs_series_info_get(own.store, sid, &info) || strcmp(info.dataset_id, dataset_id)) return 0;
    }
    return 1;
}
/* hs_query returns intervals in start-time order. Count the union inside the selected range. */
static int next_gap(const hs_query_out *q, size_t *index, int64_t from, int64_t to, int64_t *start, int64_t *end)
{
    int have = 0;
    for (; *index < q->interval_count; (*index)++) {
        const hs_interval *iv = &q->intervals[*index];
        if (iv->kind != HS_QI_GAP && iv->kind != HS_QI_DROPPED) continue;
        int64_t a = iv->start_ms > from ? iv->start_ms : from;
        int64_t b = iv->end_ms < to ? iv->end_ms : to;
        if (b <= a) continue;
        if (have && a > *end) break;
        if (!have) { *start = a; *end = b; have = 1; }
        else if (b > *end) *end = b;
    }
    return have;
}
static cJSON *series_summary(uint32_t sid, const hs_series_info *info, int64_t from, int64_t to)
{
    cJSON *o = cJSON_CreateObject(); char t[32];
    cJSON_AddStringToObject(o, "seriesId", info->id); cJSON_AddStringToObject(o, "key", info->key);
    cJSON_AddStringToObject(o, "name", info->name); cJSON_AddStringToObject(o, "unit", info->unit);
    cJSON_AddStringToObject(o, "type", type_names[info->type < 9 ? info->type : 6]);
    hs_query_in in = {.sid = sid, .from_ms = from, .to_ms = to, .viewport_px = 64, .max_vertices = 256, .level = -1, .max_input_records = 200000};
    hs_query_out q;
    int rc = hs_query(own.store, &in, &q);
    if (rc && rc != HS_ECORRUPT) { cJSON_AddStringToObject(o, "status", "unreadable"); return o; }
    uint64_t count = 0, good = 0, bad = 0, other = 0, gaps = 0; int64_t gap_ms = 0;
    double lo = NAN, hi = NAN, last = NAN, sum = 0, weight = 0; int64_t lo_t = -1, hi_t = -1, last_t = -1;
    for (size_t k = 0; k < q.count; k++) {
        const hs_bucket *b = &q.buckets[k];
        count += b->count; good += b->good; bad += b->bad; other += b->stale + b->uncertain;
        if (b->nval <= 0) continue;
        if (isnan(lo) || b->min.value < lo) { lo = b->min.value; lo_t = b->min.t_ms; }
        if (isnan(hi) || b->max.value > hi) { hi = b->max.value; hi_t = b->max.t_ms; }
        if (b->last.t_ms >= last_t) { last = b->last.value; last_t = b->last.t_ms; }
        if (isfinite(b->mean)) { sum += b->mean * (double)b->nval; weight += (double)b->nval; }
    }
    size_t index = 0; int64_t start, end;
    while (next_gap(&q, &index, from, to, &start, &end)) { gaps++; gap_ms += end - start; }
    if (q.intervals_truncated) cJSON_AddBoolToObject(o, "intervalsTruncated", 1);
    cJSON_AddStringToObject(o, "resolution", level_names[q.level >= 0 && q.level < HS_LEVELS ? q.level : 0]);
    cJSON_AddNumberToObject(o, "samples", (double)count); cJSON_AddNumberToObject(o, "good", (double)good);
    cJSON_AddNumberToObject(o, "bad", (double)bad); cJSON_AddNumberToObject(o, "otherQuality", (double)other);
    if (!isnan(lo)) {
        add_value_field(o, "min", info->type, lo); iso_time(t, lo_t); cJSON_AddStringToObject(o, "minAt", t);
        add_value_field(o, "max", info->type, hi); iso_time(t, hi_t); cJSON_AddStringToObject(o, "maxAt", t);
        if (weight > 0 && info->type != PC_VALUE_BOOL) add_value_field(o, "meanApprox", info->type, sum / weight);
        add_value_field(o, "last", info->type, last); iso_time(t, last_t); cJSON_AddStringToObject(o, "lastAt", t);
    }
    cJSON_AddNumberToObject(o, "gaps", (double)gaps); cJSON_AddNumberToObject(o, "gapMs", (double)gap_ms);
    if (q.limited_by_retention) cJSON_AddBoolToObject(o, "partlyExpired", 1);
    if (rc == HS_ECORRUPT) cJSON_AddBoolToObject(o, "partlyUnreadable", 1);
    hs_query_free(&q);
    return o;
}
int history_turn_context(const char *thread, const cJSON *resources, char **out)
{
    *out = NULL;
    if (own.state != ST_READY) return 409;
    if (!cJSON_IsArray(resources) || cJSON_GetArraySize(resources) > GW_HISTORY_REFS_MAX) return 400;
    const turn_zone *z = zone_find(thread); char label[80]; zone_label(label, z);
    cJSON *root = cJSON_CreateObject(), *refs = cJSON_AddArrayToObject(root, "references");
    cJSON_AddStringToObject(root, "kind", "device-history"); cJSON_AddNumberToObject(root, "version", 1);
    cJSON_AddStringToObject(root, "timeZone", label);
    cJSON_AddStringToObject(root, "note", "Gateway-computed summary of device history the user attached. Times are in the user's time zone. "
        "samples/good/bad, min, max and last are exact over the range; meanApprox is weighted from summaries. "
        "For more detail call the gateway_history tool (summary, then query) with these ids. "
        "To show a chart here, publish a card block {type:\"history\",datasetId,seriesIds,fromMs,toMs}. Never invent readings.");
    out_offset = z ? z->offset : 0;
    long long now = wall_ms(); size_t total = 0; int status = 0; const cJSON *r;
    cJSON_ArrayForEach(r, resources) {
        const char *dataset = jtext(r, "datasetId"), *kind = jtext(r, "kind"); long long from, to;
        char ids[REF_SERIES_MAX][33]; size_t n; hs_dataset_info d;
        if (!kind || strcmp(kind, "history") || !hex32(dataset) || ids_in(cJSON_GetObjectItemCaseSensitive(r, "seriesIds"), REF_SERIES_MAX, ids, &n) ||
            jint(r, "fromMs", 0, 9000000000000000LL, -1, &from) || jint(r, "toMs", 1, 9000000000000000LL, -1, &to) ||
            from < 0 || to <= from || to > now + 60000 || to - from > 366LL * 86400000) { status = 400; break; }
        if ((total += n) > REF_TOTAL_SERIES) { status = 400; break; }
        if (hs_dataset_get(own.store, dataset, &d)) { status = 404; break; }
        cJSON *ref = cJSON_CreateObject(), *list; char t[32];
        cJSON_AddItemToArray(refs, ref);
        cJSON_AddNumberToObject(ref, "ref", cJSON_GetArraySize(refs));
        cJSON_AddStringToObject(ref, "datasetId", d.id); cJSON_AddStringToObject(ref, "device", d.name);
        cJSON_AddNumberToObject(ref, "fromMs", (double)from); cJSON_AddNumberToObject(ref, "toMs", (double)to);
        iso_time(t, from); cJSON_AddStringToObject(ref, "from", t); iso_time(t, to); cJSON_AddStringToObject(ref, "to", t);
        list = cJSON_AddArrayToObject(ref, "series");
        for (size_t i = 0; i < n && !status; i++) {
            uint32_t sid; hs_series_info info;
            if (hs_series_find(own.store, ids[i], &sid) || hs_series_info_get(own.store, sid, &info) || strcmp(info.dataset_id, d.id)) { status = 404; break; }
            cJSON_AddItemToArray(list, series_summary(sid, &info, from, to));
        }
        if (status) break;
    }
    out_offset = 0;
    char *json = status ? NULL : cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (status) return status;
    if (!json) return 503;
    size_t len = strlen(GW_HISTORY_CONTEXT_PREFIX) + strlen(json);
    if (len > GW_HISTORY_CONTEXT_MAX) { free(json); return 413; }
    *out = malloc(len + 1);
    if (!*out) { free(json); return 503; }
    snprintf(*out, len + 1, "%s%s", GW_HISTORY_CONTEXT_PREFIX, json); free(json);
    return 0;
}

#include "history_tool.inc"
#include "history_manage.inc"

int history_api(const char *action, int app_read_only, const cJSON *req, cJSON **out)
{
    *out = NULL;
    if (!action || !*action || !cJSON_IsObject(req)) FAIL(400, "invalid", "无效的历史请求");
    if (app_read_only && strcmp(action, "status") && strcmp(action, "datasets") &&
        strcmp(action, "series") && strcmp(action, "latest") && strcmp(action, "query"))
        FAIL(403, "forbidden", "应用凭据只能读取设备历史");
    if (!strcmp(action, "status")) { *out = status_json(); return 200; }
    if (!strcmp(action, "manage.enable")) return api_enable(req, out);
    if (own.state != ST_READY)
        FAIL(409, own.state == ST_DISABLED ? "disabled" : "unavailable", own.state == ST_DISABLED ? "设备历史未启用" : "设备历史存储不可用");
    if (!strcmp(action, "datasets")) return api_datasets(req, out);
    if (!strcmp(action, "series")) return api_series(req, out);
    if (!strcmp(action, "latest")) return api_latest(req, out);
    if (!strcmp(action, "query")) return api_query(req, out);
    if (!strcmp(action, "export.create")) return api_export_create(req, out);
    if (!strcmp(action, "export.list")) return api_export_list(req, out);
    if (!strcmp(action, "export.get")) return api_export_get(req, out);
    if (!strcmp(action, "export.cancel")) return api_export_cancel(req, out);
    if (!strcmp(action, "manage.quota")) return api_quota(req, out);
    if (!strcmp(action, "manage.stop")) return api_stop(out);
    if (!strcmp(action, "manage.resume")) return api_resume(out);
    if (!strcmp(action, "manage.delete")) return api_delete(req, out);
    FAIL(404, "unknown_action", "未知的历史操作");
}
