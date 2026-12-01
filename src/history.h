#ifndef GW_HISTORY_H
#define GW_HISTORY_H
/* Device history service (docs/91 §8, §11). Protocol owners only copy accepted
 * observations into a bounded queue; the storage owner (disk thread) owns the
 * store, drains the queue, commits on its own deadline and answers queries.
 * Disabled unless GW_HISTORY_DIR names an existing directory. */
#include "gw.h"
#include "protocol/proto_value.h"
#include "uploads.h"

#define HISTORY_ROWS_MAX 128
typedef struct {
    const char *instance, *name, *protocol;   /* instance id is the dataset binding */
    uint64_t run;                             /* differs for every (re)start of the instance */
    long long expected_ms;                    /* configured poll interval, 0 when unknown */
} history_source;
typedef struct {
    const char *key, *name, *unit, *schema;   /* schema: conversion fingerprint */
    enum pc_value_type type;
    enum pc_value_quality quality;
    int has_value; double value;
    long long observed_ms;                    /* Unix ms when the gateway accepted the observation */
    long long mono_ms;                        /* gw_now_ms() at the same moment */
    int has_source, notification; int64_t source_ms;
} history_row;

/* Any thread; never waits for IO. Rows beyond the queue budget are counted
 * by point within the loss-detail budget; excess losses retain a global count. */
void history_observe(const history_source *, const history_row *, size_t count);

/* Storage owner only. poll returns the next deadline on the gw_now_ms clock,
 * or 0 when history is not running. */
void history_owner_start(void (*wake)(void));
long long history_owner_poll(long long now_ms);
void history_owner_stop(void);
/* The HTTP owner supplies the authorized route separately from request parameters. */
int history_api(const char *action, int app_read_only, const cJSON *request, cJSON **out);
/* What recording `devices` more sources of `points` points each, `samples_per_second` per point, would do to
 * daily growth and to how long each level is kept at the current quota (docs/94 §15). */
cJSON *history_estimate(unsigned devices, unsigned points, double samples_per_second);
/* Storage owner: opens a finished export for streaming; fd or -HTTP status. */
int history_export_open(const char *id, gw_file *file);
/* Storage owner: the browser's time zone for a conversation (minutes east of
 * UTC and an IANA name or ""); later summaries and tool results use it. */
void history_turn_zone(const char *thread, const char *name, int offset_min);
/* Storage owner: turns [{kind:"history",datasetId,seriesIds,fromMs,toMs}] into
 * GW_HISTORY_CONTEXT_PREFIX + a short JSON summary per point (malloc'd, at most
 * GW_HISTORY_CONTEXT_MAX bytes). Returns 0 or an HTTP status. */
int history_turn_context(const char *thread, const cJSON *resources, char **out);
/* Storage owner: 1 when every series id exists in the dataset (card blocks). */
int history_reference_valid(const char *dataset_id, const cJSON *series_ids);
/* Storage owner: the gateway_history model tool (discover/latest/summary/query/
 * export) with its result and per-turn budgets; thread/turn are "" outside a
 * turn. Returns 200 or an HTTP status with {code,error}. */
int history_tool(const cJSON *args, const char *thread, const char *turn, cJSON **out);
#endif
