#ifndef GW_HISTORY_STORE_H
#define GW_HISTORY_STORE_H

/* SID zero is reserved. The owner cache shares the on-disk SID ceiling. */
#define HS_SERIES_LIMIT 65536u
/* Device history storage (docs/91 §13 steps 1-2): identity, WAL with group
 * commit, raw segments, multi-resolution summaries (s10 m1 m10 h1 d1),
 * quality intervals, latest readings, checkpoints, crash recovery,
 * capacity-driven retention, the screen-budget query planner and raw CSV export.
 * Single owner: every call on one store must come from the same thread. */
#include <stddef.h>
#include <stdint.h>
#include "protocol/proto_value.h"

enum hs_status { HS_OK = 0, HS_EINVAL = -1, HS_EIO = -2, HS_ENOENT = -3, HS_EDUP = -4,
                 HS_EFULL = -5, HS_ECORRUPT = -6, HS_ENOMEM = -7, HS_ESTOP = -8, HS_EBUSY = -9 };
enum hs_origin { HS_ORIGIN_READ, HS_ORIGIN_NOTIFY, HS_ORIGIN_LOCAL };
enum hs_level { HS_LEVEL_RAW, HS_LEVEL_S10, HS_LEVEL_M1, HS_LEVEL_M10, HS_LEVEL_H1, HS_LEVEL_D1, HS_LEVELS };
enum { HS_BF_GAP = 1, HS_BF_CLOCK = 2, HS_BF_PROVISIONAL = 4, HS_BF_PARTIAL = 8, HS_BF_NONFINITE = 16 };
enum hs_interval_kind { HS_QI_GAP = 1, HS_QI_DROPPED = 2, HS_QI_LATE = 3, HS_QI_EPOCH = 4 };

typedef struct {
    const char *root;            /* existing directory owned by the store */
    uint64_t quota_bytes;        /* hard budget for everything under root */
    unsigned commit_ms;          /* group commit interval, default 5000 (docs/91 §9.3) */
    size_t commit_bytes;         /* group commit size trigger, default 256 KiB */
    size_t wal_segment_bytes;    /* preallocated and reused, default 4 MiB */
    size_t raw_segment_bytes;    /* default 16 MiB, also used for summary segments */
    size_t block_bytes;          /* block payload target, default 32 KiB */
    unsigned checkpoint_ms;      /* default 300000 */
    unsigned high_pct, low_pct;  /* eviction watermarks of quota, default 95 / 90 */
    unsigned min_free_pct;       /* free-space floor of root's file system in percent, 0 = none */
    /* Optional stand-in for statvfs(root): bytes available and file-system size (tests). */
    int (*space)(void *ctx, uint64_t *free_bytes, uint64_t *size_bytes);
    void *space_ctx;
    /* Nothing is removed for age (docs/91 §9): under space pressure the oldest raw goes first and
     * s10 follows it; a summary level gives up its oldest chunk only above its share of quota. */
    unsigned m1_pct, m10_pct, top_pct;  /* default 10 / 5 / 2; top: h1, d1 and quality together */
    unsigned close_grace_ms;     /* open buckets ending this long ago are closed, default 60000 */
    /* Optional extra veto on raw eviction; summary coverage is always checked. */
    int (*can_evict)(void *ctx, const char *dataset_id, int64_t min_ms, int64_t max_ms);
    void *can_evict_ctx;
} hs_config;

typedef struct {
    uint32_t sid;                /* store-internal series handle */
    uint16_t schema_rev;
    uint8_t type, quality, origin; /* pc_value_type, pc_value_quality, hs_origin */
    uint8_t has_value, has_source, time_quality;
    uint32_t epoch;              /* acquisition epoch */
    uint64_t seq;                /* strictly increasing per series inside an epoch */
    int64_t observed_ms, source_ms, mono_ms;
    double value;
} hs_sample;

typedef struct { double value; int64_t t_ms; uint32_t epoch; uint64_t seq; } hs_point;
/* Summary bucket (docs/91 §5.1). Statistics cover good samples with a finite
 * value; the points are valid when nval > 0 and carry the real sample identity. */
typedef struct {
    int64_t start_ms, width_ms;
    int level;
    uint32_t count, nval, good, bad, stale, uncertain, transitions;
    uint16_t flags;
    uint8_t first_quality, last_quality;
    double mean, m2, tv;         /* m2: sum of squared deviations; tv: summed absolute change */
    int64_t t_last;              /* last sample of any quality */
    uint32_t last_epoch; uint64_t last_seq;
    hs_point first, min, max, last;
} hs_bucket;
typedef struct { int64_t start_ms, end_ms; unsigned kind; uint32_t epoch; uint64_t seq; } hs_interval;

typedef struct {
    int has_observed, has_good;
    uint32_t accepted_epoch;     /* includes durable raw identities even when a block is unreadable */
    hs_sample observed, good;    /* last observation, last good measurement */
    uint64_t dropped, duplicates;
    int64_t gap_first_ms, gap_last_ms; /* latest span not kept as full history */
} hs_latest_info;

typedef struct {
    uint64_t usage_bytes, raw_bytes, summary_bytes, wal_bytes, quota_bytes;  /* wal_bytes: preallocated WAL files */
    uint64_t wal_used_bytes, wal_syncs;  /* records in the active segment; WAL syncs since open */
    uint64_t committed_rec, materialized_rec, pending_samples;
    uint64_t dropped, duplicates, late, evicted_segments, evicted_summary_segments, corrupt_blocks, quarantined_bytes;
    int64_t raw_oldest_ms;       /* -1 when no raw sample is stored */
    int paused, wal_corrupt, held;  /* held: hs_hold, latest readings only */
    int fault;                   /* a write failed: latest readings only until a checkpoint succeeds */
    uint64_t fs_free_bytes, fs_size_bytes, space_evicted_segments;  /* at the last space check (min_free_pct set) */
    long long last_space_evict_ms;   /* latest removal for free space, 0 = none */
    uint64_t level_bytes[HS_LEVELS + 1];     /* per level, quality last */
    int64_t level_oldest_ms[HS_LEVELS + 1];  /* earliest stored record per level, -1 when empty */
    size_t datasets, series, segments, summary_segments;
} hs_stats;

typedef struct {
    uint32_t sid;
    int64_t from_ms, to_ms;      /* half-open */
    unsigned viewport_px;        /* plot width in CSS pixels */
    unsigned max_vertices;       /* 0: min(4 * viewport_px, 4000) */
    unsigned max_amplification;  /* finer input per output bucket, 0: 8 */
    int level;                   /* -1: automatic */
    uint64_t max_input_records;  /* 0: 8 MiB worth of raw samples */
} hs_query_in;
typedef struct {
    hs_bucket *buckets; size_t count;     /* ascending, each with its own level and width */
    hs_interval *intervals; size_t interval_count;
    int level; int64_t bucket_ms;         /* resolution of the newest part */
    int mixed, provisional, limited_by_retention, truncated, intervals_truncated;
    int64_t covered_from_ms;              /* earliest time served, -1 when empty */
    uint64_t input_records;
} hs_query_out;

typedef struct {
    char id[33], name[128], source[80];   /* source: binding of the acquisition instance, "" when none */
    size_t series, current_series;         /* all revisions / not superseded */
    int64_t oldest_ms[HS_LEVELS];          /* earliest stored record per level, -1 when empty */
    int64_t newest_ms;                     /* latest raw record on disk, -1 when empty */
} hs_dataset_info;
typedef struct {
    char id[33], dataset_id[33], key[128], name[128], unit[32], schema[160];
    uint32_t sid; uint16_t schema_rev; uint8_t type; int retired;
    int64_t expected_ms, max_gap_ms;
    unsigned levels;                       /* bit per hs_level that is stored */
} hs_series_info;

typedef struct hs_store hs_store;
typedef int (*hs_sample_cb)(void *ctx, const hs_sample *);
typedef int (*hs_write_cb)(void *ctx, const char *data, size_t len);

void hs_config_defaults(hs_config *);
int hs_open(const hs_config *, hs_store **out, char *error, size_t capacity);
int hs_close(hs_store *);                 /* commit, checkpoint, free */
int hs_dataset_create(hs_store *, const char *name, char id[33]);
int hs_series_add(hs_store *, const char *dataset_id, const char *key, const char *name,
                  const char *unit, enum pc_value_type, char id[33], uint32_t *sid);
/* Sampling contract (docs/91 §5.2): initial expected interval selects summary
 * levels. Later updates preserve those levels and apply max_gap to new samples. */
int hs_series_contract(hs_store *, uint32_t sid, int64_t expected_ms, int64_t max_gap_ms);
int hs_series_find(hs_store *, const char *series_id, uint32_t *sid);
/* Catalog (docs/91 §3). A dataset may be bound to one acquisition source; the
 * current revision of a key is the one that is not superseded. Renames keep the
 * identity; a different unit, type or conversion schema needs a new revision. */
int hs_dataset_update(hs_store *, const char *dataset_id, const char *name, const char *source);
int hs_dataset_find_source(hs_store *, const char *source, char id[33]);
/* Removes a dataset with all its series and files; HS_ENOENT when unknown. Pending samples are
 * committed first, so other datasets lose nothing. */
int hs_dataset_delete(hs_store *, const char *dataset_id);
size_t hs_dataset_count(hs_store *);
int hs_dataset_at(hs_store *, size_t index, hs_dataset_info *);
int hs_dataset_get(hs_store *, const char *dataset_id, hs_dataset_info *);
typedef struct {
    const char *key, *name, *unit, *schema;  /* schema: conversion fingerprint, may be NULL */
    enum pc_value_type type;
    int64_t expected_ms, max_gap_ms;          /* sampling contract, see hs_series_contract */
} hs_series_spec;
int hs_series_create(hs_store *, const char *dataset_id, const hs_series_spec *, char id[33], uint32_t *sid);
int hs_series_lookup(hs_store *, const char *dataset_id, const char *key, uint32_t *sid);
int hs_series_update(hs_store *, uint32_t sid, const char *name, const char *schema);
/* New revision of the same key (schema_rev + 1, new id); spec->key is ignored. */
int hs_series_revise(hs_store *, uint32_t sid, const hs_series_spec *, char id[33], uint32_t *new_sid);
size_t hs_series_count(hs_store *);
int hs_series_at(hs_store *, size_t index, hs_series_info *);
int hs_series_info_get(hs_store *, uint32_t sid, hs_series_info *);
/* Samples lost before they reached the store (queue overflow). Recorded like a
 * pause: the next accepted sample of the series closes a DROPPED interval. */
int hs_note_dropped(hs_store *, uint32_t sid, int64_t first_ms, int64_t last_ms, uint64_t count);
int hs_append(hs_store *, const hs_sample *, size_t count, long long mono_ms);
int hs_commit(hs_store *);
int hs_checkpoint(hs_store *, long long now_ms);
int hs_tick(hs_store *, long long now_ms); /* one clock for fixtures */
int hs_tick_at(hs_store *, long long wall_ms, long long mono_ms); /* commit, close due buckets, checkpoint and retention */
int hs_set_quota(hs_store *, uint64_t quota_bytes, long long now_ms);
int hs_latest(hs_store *, uint32_t sid, hs_latest_info *);
/* Committed samples of one series in storage order, observed_ms in [from,to).
 * Unreadable blocks are skipped and counted; the result is HS_ECORRUPT then. */
int hs_query_raw(hs_store *, uint32_t sid, int64_t from_ms, int64_t to_ms, hs_sample_cb, void *ctx);
/* Screen-budget query (docs/91 §7): picks the level, merges whole buckets,
 * computes partial edge buckets from finer data, falls back to coarser levels
 * where finer ones have expired and returns quality intervals in range. */
int hs_query(hs_store *, const hs_query_in *, hs_query_out *);
void hs_query_free(hs_query_out *);
int hs_export_csv(hs_store *, const uint32_t *sids, size_t count, int64_t from_ms, int64_t to_ms,
                  hs_write_cb, void *ctx);
/* The same CSV in resumable pieces: the header once, then rows of one series
 * whose observed time lies in [from,to), in storage order. */
const char *hs_export_csv_header(void);
int hs_export_csv_rows(hs_store *, uint32_t sid, int64_t from_ms, int64_t to_ms, hs_write_cb, void *ctx);
/* Earliest record of a level still stored (-1 when none or not kept) and an
 * upper-bound count of raw samples in [from,to) from block indexes, without
 * reading data. */
int64_t hs_level_oldest(hs_store *, uint32_t sid, int level);
/* A retained summary overlaps this range and predates the surviving raw data. */
int hs_raw_expired(hs_store *, uint32_t sid, int64_t from_ms, int64_t to_ms, int64_t raw_oldest_ms);
uint64_t hs_raw_count(hs_store *, uint32_t sid, int64_t from_ms, int64_t to_ms);
void hs_get_stats(hs_store *, hs_stats *);
const char *hs_error(hs_store *);

/* Bucket arithmetic, shared by the store and the planner. Samples must be
 * added in identity order; merge appends a later bucket into an earlier one. */
void hs_bucket_init(hs_bucket *, int64_t start_ms, int64_t width_ms, int level);
void hs_bucket_add(hs_bucket *, const hs_sample *);
void hs_bucket_merge(hs_bucket *into, const hs_bucket *later);
int hs_bucket_vertices(const hs_bucket *, hs_point out[4]); /* M4 points, time order, deduplicated */

/* Capacity estimate (docs/91 §9): pure arithmetic, no store needed. Steady state once every
 * summary share is full; a share too small for raw's span still holds that span. */
typedef struct { unsigned points; double samples_per_second; } hs_load;   /* one source */
typedef struct {
    unsigned points;
    double samples_per_second;   /* per point */
    const hs_load *groups; size_t ngroups;   /* several sources, each at its own rate; replaces the two above */
    double raw_sample_bytes, bucket_bytes;
    uint64_t quota_bytes;
    double margin;               /* left free below quota after eviction (low watermark), 0.1 */
    unsigned m1_pct, m10_pct, top_pct;
} hs_admission_in;
typedef struct {
    double raw_bytes_per_day, s10_bytes_per_day, m1_bytes_per_day, m10_bytes_per_day, top_bytes_per_day;
    double raw_days;             /* raw with its s10 */
    double m1_days, m10_days, h1_days;
} hs_admission_out;
void hs_admission_defaults(hs_admission_in *);
void hs_admission(const hs_admission_in *, hs_admission_out *);

/* Flash wear policy (docs/91 §9.3): change the commit interval; hold keeps latest readings
 * only (appends update latest and count as dropped, as with a full store). */
void hs_set_commit_ms(hs_store *, unsigned ms);
void hs_hold(hs_store *, int on);

/* Test hooks: simulate a crash without commit/checkpoint, or a crash right
 * after blocks reached disk but before the checkpoint was written. */
void hs_abandon(hs_store *);
int hs_debug_flush_blocks(hs_store *);
#endif
