/* Review fixture for the device history UI (docs/91 §10): back-fills a private
 * store with days of synthetic samples so long ranges, gaps, bad quality, epochs
 * and a removed source can be seen on a page. Never used by gw-agent itself.
 *
 *   history_review_seed <reference-dir> <out-dir> <source-instance-id> <days>
 *
 * The reference store was written by a short real run and supplies the exact
 * dataset name and series specs (unit, type, conversion fingerprint, contract),
 * so the next real run binds to the seeded series instead of revising them.
 * Values follow the same formulas as tests/history_review_sandbox.py. */
#include "../src/history_store.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DAY 86400000LL
#define HOUR 3600000LL

/* Free space as the store sees it: plenty while filling, then one byte short of the floor so that
 * every tick removes the oldest raw chunk, as on a full partition. */
static int tight;
static int seed_space(void *ctx, uint64_t *free_bytes, uint64_t *size_bytes)
{
    (void)ctx; *size_bytes = 10000; *free_bytes = tight ? 99 : 5000; return 0;
}
static double noise(double t)
{
    uint32_t h = (uint32_t)(long long)floor(t) * 2654435761u;
    h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
    return (double)(h & 0xffff) / 32767.5 - 1;
}
/* Same formulas as the simulated device; t in seconds since the epoch. */
static double wave(const char *key, double t)
{
    const double tau = 6.283185307179586;
    if (!strcmp(key, "supply")) return 45 + 6 * sin(tau * t / 86400) + 1.5 * sin(tau * t / 3700) + 0.25 * noise(t);
    if (!strcmp(key, "return")) return 39 + 5 * sin(tau * (t - 1800) / 86400) + 1.2 * sin(tau * t / 3700 + 0.6) + 0.25 * noise(t + 7);
    if (!strcmp(key, "ambient")) return 22 + 4 * sin(tau * (t - 21600) / 86400) + 0.15 * noise(t + 13);
    if (!strcmp(key, "pressure")) {
        double v = 310 + 25 * sin(tau * t / 7200) + 2 * noise(t + 29);
        long long slot = (long long)floor(t / 900);
        if (slot % 37 == 0 && fmod(t, 900) < 10) v += 60;
        return v;
    }
    if (!strcmp(key, "running")) return fmod(t, 5400) < 4200;
    return 0;
}

typedef struct { hs_series_info info; uint32_t sid, epoch; uint64_t seq; } seeded;

static void die(const char *what, hs_store *s)
{
    fprintf(stderr, "%s failed: %s\n", what, s ? hs_error(s) : "");
    exit(1);
}
static long long now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
/* Fills [from, to) at the series contract interval. Events: an epoch boundary,
 * a silent gap and a bad-quality period, all given as absolute ms. */
static void fill(hs_store *s, seeded *x, size_t n, long long from, long long to, long long epoch_at,
                 long long gap_from, long long gap_to, long long bad_from, long long bad_to)
{
    long long step = x[0].info.expected_ms, next_tick = from + 60000;
    hs_sample batch[16];
    for (long long t = from; t < to; t += step) {
        if (t >= gap_from && t < gap_to) continue;
        uint32_t epoch = t >= epoch_at ? 2 : 1;
        size_t m = 0;
        for (size_t i = 0; i < n; i++) {
            if (x[i].epoch != epoch) { x[i].epoch = epoch; x[i].seq = 0; }
            int bad = t >= bad_from && t < bad_to;
            double v = wave(x[i].info.key, (double)t / 1000);
            batch[m++] = (hs_sample){.sid = x[i].sid, .schema_rev = x[i].info.schema_rev, .type = x[i].info.type,
                                     .quality = bad ? PC_VALUE_BAD : PC_VALUE_GOOD, .origin = HS_ORIGIN_READ,
                                     .has_value = !bad, .epoch = epoch, .seq = ++x[i].seq,
                                     .observed_ms = t, .mono_ms = t - from + 1000, .value = bad ? 0 : v};
        }
        if (hs_append(s, batch, m, t)) die("append", s);
        if (t >= next_tick) { int r = hs_tick(s, t); if (r && r != HS_EFULL) die("tick", s); next_tick = t + 60000; }
    }
}

int main(int argc, char **argv)
{
    if (argc != 5) { fprintf(stderr, "usage: %s <reference-dir> <out-dir> <source-instance-id> <days>\n", argv[0]); return 2; }
    const char *source = argv[3]; int days = atoi(argv[4]);
    if (days < 1 || days > 60) { fprintf(stderr, "days must be 1-60\n"); return 2; }
    char error[256]; hs_config c; hs_store *ref = NULL, *s = NULL;
    hs_config_defaults(&c); c.root = argv[1]; c.quota_bytes = 1ULL << 30;
    if (hs_open(&c, &ref, error, sizeof(error))) { fprintf(stderr, "reference: %s\n", error); return 1; }
    char did[33]; hs_dataset_info d;
    if (hs_dataset_find_source(ref, source, did) || hs_dataset_get(ref, did, &d)) die("reference dataset", ref);
    seeded live[16]; size_t n = 0;
    for (size_t i = 0, total = hs_series_count(ref); i < total && n < 16; i++) {
        hs_series_info info;
        if (!hs_series_at(ref, i, &info) && !strcmp(info.dataset_id, did) && !info.retired) live[n++].info = info;
    }
    hs_abandon(ref);
    if (!n) { fprintf(stderr, "reference dataset has no series\n"); return 1; }

    c.root = argv[2];
    /* The 30-day datasets keep their summaries but lose raw older than 10 days, as on a full
     * partition (docs/91 §9); the summary shares stay out of the way. */
    c.min_free_pct = 1; c.space = seed_space; c.m1_pct = c.m10_pct = c.top_pct = 100;
    if (hs_open(&c, &s, error, sizeof(error))) { fprintf(stderr, "output: %s\n", error); return 1; }
    char id[33];
    if (hs_dataset_create(s, d.name, id) || hs_dataset_update(s, id, d.name, source)) die("dataset", s);
    for (size_t i = 0; i < n; i++) {
        hs_series_spec spec = {.key = live[i].info.key, .name = live[i].info.name, .unit = live[i].info.unit,
                               .schema = live[i].info.schema, .type = (enum pc_value_type)live[i].info.type,
                               .expected_ms = live[i].info.expected_ms, .max_gap_ms = live[i].info.max_gap_ms};
        char sid[33];
        if (hs_series_create(s, id, &spec, sid, &live[i].sid)) die("series", s);
        live[i].epoch = 0; live[i].seq = 0;
    }
    long long now = now_ms(), start = now - days * DAY, end = now - 30000;
    start -= start % live[0].info.expected_ms;
    fill(s, live, n, start, end, now - 4 * DAY, now - 2 * DAY - 3 * HOUR, now - 2 * DAY,
         now - DAY + 2 * HOUR, now - DAY + 2 * HOUR + 15 * 60000);
    printf("live dataset %s: %zu series, %d days\n", id, n, days);

    /* A dataset whose acquisition instance no longer exists. */
    seeded old[3]; const char *keys[] = {"supply", "return", "pressure"};
    const char *names[] = {"进水温度", "回水温度", "供水压力"}, *units[] = {"℃", "℃", "kPa"};
    if (hs_dataset_create(s, "2 号锅炉", id) || hs_dataset_update(s, id, "2 号锅炉", "removed-demo-0001")) die("dataset", s);
    for (int i = 0; i < 3; i++) {
        hs_series_spec spec = {.key = keys[i], .name = names[i], .unit = units[i], .schema = "review-seed",
                               .type = PC_VALUE_F64, .expected_ms = 60000, .max_gap_ms = 185000};
        char sid[33];
        if (hs_series_create(s, id, &spec, sid, &old[i].sid) || hs_series_info_get(s, old[i].sid, &old[i].info)) die("series", s);
        old[i].epoch = 0; old[i].seq = 0;
    }
    long long old_end = now - 2 * DAY, old_start = old_end - 30 * DAY;
    old_start -= old_start % 60000;
    fill(s, old, 3, old_start, old_end, old_end + 1, old_end - 12 * DAY, old_end - 12 * DAY + 5 * HOUR, 0, 0);
    printf("removed-source dataset %s: 3 series, 30 days\n", id);
    /* The simulated clock went back for the second dataset, so seal everything
     * with a checkpoint first; then the oldest raw goes chunk by chunk. */
    if (hs_checkpoint(s, now)) fprintf(stderr, "checkpoint: %s\n", hs_error(s));
    tight = 1;
    for (long long i = 1; i < 100000; i++) {
        hs_stats st; hs_get_stats(s, &st);
        if (st.raw_oldest_ms < 0 || st.raw_oldest_ms >= now - 10 * DAY) break;
        uint64_t before = st.usage_bytes;
        if (hs_tick(s, now + i) && hs_error(s)[0]) { fprintf(stderr, "tick: %s\n", hs_error(s)); break; }
        hs_get_stats(s, &st);
        if (st.usage_bytes >= before) break;   /* nothing left to remove */
    }
    tight = 0;
    if (hs_close(s)) { fprintf(stderr, "close failed\n"); return 1; }
    return 0;
}
