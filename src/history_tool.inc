/* ---- model tool gateway_history (docs/91 §11) ----
 * Low-token reads for the model in the order discover → summary → query.
 * Every result has one byte budget and is cut at whole buckets with
 * truncated/nextCursor; each turn has a limit on drilldown queries and on
 * records read. Readings are what the gateway stored, the tool never polls a
 * device. Times use the time zone the browser sent with the turn. Included by
 * history.c: storage owner only. */
#define TOOL_ROWS 64
#define TOOL_RAW_ROWS 128
#define TOOL_CALL_RECORDS 150000ull
#define TOOL_IDLE_MS 600000LL
#define TOOL_SERIES_MAX 8
#define TOOL_RESERVE 300      /* truncated, rowsTo, nextCursor without ids, budget, timeZone, total */
#define TOOL_ID_BYTES 34
typedef struct { size_t bytes, series; int queries; uint64_t records; } tool_limits;
static const tool_limits tool_default = {12288, 4, 3, 450000}, tool_extended = {24576, 8, 12, 3000000};
static struct { char key[176]; long long since; int queries; uint64_t records; } turn_use;
static const char *const tool_columns[] = {"start", "count", "good", "bad", "min", "max", "mean", "last", "q"};
static const char *const tool_raw_columns[] = {"at", "value", "quality"};
#define RANGE_HELP "give range like 1h/24h/7d (at most 366d), or from/to as ISO 8601 (no offset means the user's time zone), or fromMs/toMs"

static void tool_turn(const char *thread, const char *turn, long long now)
{
    char key[176]; snprintf(key, sizeof(key), "%s|%s", thread ? thread : "", turn ? turn : "");
    if (!strcmp(key, turn_use.key) && (*key != '|' || now - turn_use.since < TOOL_IDLE_MS)) return;
    memset(&turn_use, 0, sizeof(turn_use)); snprintf(turn_use.key, sizeof(turn_use.key), "%s", key); turn_use.since = now;
}
static uint64_t records_left(const tool_limits *l) { return turn_use.records < l->records ? l->records - turn_use.records : 0; }
static int tool_exhausted(cJSON **out, const tool_limits *l)
{
    api_error(out, "budget_exhausted", l == &tool_extended
        ? "The extended history budget of this turn is used up. Answer from the results you already have."
        : "This turn's history budget (3 query calls and a read limit) is used up. Answer from the results you already have and "
          "say that more detail is available; use budget=extended only when the user explicitly asked for a detailed analysis.");
    return 429;
}
static void add_budget(cJSON *o, const tool_limits *l)
{
    cJSON *b = cJSON_AddObjectToObject(o, "budget");
    cJSON_AddNumberToObject(b, "queriesLeft", turn_use.queries < l->queries ? l->queries - turn_use.queries : 0);
    cJSON_AddNumberToObject(b, "recordsLeft", (double)records_left(l));
}
static double sig6(double v)
{
    if (!isfinite(v) || v == 0) return v;
    double p = pow(10, 5 - (int)floor(log10(fabs(v))));
    return isfinite(p) && isfinite(v * p) ? round(v * p) / p : v;
}
static cJSON *tool_value(int valid, uint8_t type, double v)
{
    if (!valid || !isfinite(v)) return cJSON_CreateNull();
    return cJSON_CreateNumber(type == PC_VALUE_BOOL ? (v != 0) : sig6(v));
}
static void add_time(cJSON *o, const char *k, int64_t ms)
{
    char t[32];
    if (ms < 0) { cJSON_AddNullToObject(o, k); return; }
    iso_time(t, ms); cJSON_AddStringToObject(o, k, t);
}
static size_t encoded_size(const cJSON *o)
{
    char *s = cJSON_PrintUnformatted(o); size_t n = s ? strlen(s) : 0; free(s);
    return n;
}

/* "YYYY-MM-DD[THH:MM[:SS[.fff]]][Z|±HH:MM]"; without an offset the user's zone applies. */
static int parse_time(const char *s, int64_t *ms)
{
    int v[6] = {0}, n = 0, frac = 0, offset = out_offset; const char *p = s;
    if (!s || sscanf(p, "%4d-%2d-%2d%n", &v[0], &v[1], &v[2], &n) != 3 || n != 10) return -1;
    p += n;
    if (*p == 'T' || *p == ' ') {
        p++;
        if (sscanf(p, "%2d:%2d%n", &v[3], &v[4], &n) != 2 || n != 5) return -1;
        p += n;
        if (*p == ':') { if (sscanf(p + 1, "%2d%n", &v[5], &n) != 1 || n != 2) return -1; p += 3; }
        if (*p == '.') { int d = 0; for (p++; isdigit((unsigned char)*p); p++, d++) if (d < 3) frac = frac * 10 + (*p - '0'); if (!d) return -1; for (; d < 3; d++) frac *= 10; }
    }
    if (*p == 'Z' && !p[1]) offset = 0;
    else if (*p == '+' || *p == '-') {
        int h, m, k = 0;
        if (sscanf(p + 1, "%2d:%2d%n", &h, &m, &k) != 2 || k != 5 || p[6] || h > 14 || m > 59) return -1;
        offset = (h * 60 + m) * (*p == '-' ? -1 : 1);
    } else if (*p) return -1;
    if (v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 || v[4] > 59 || v[5] > 59 || v[0] < 1970) return -1;
    struct tm tm = {.tm_year = v[0] - 1900, .tm_mon = v[1] - 1, .tm_mday = v[2], .tm_hour = v[3], .tm_min = v[4], .tm_sec = v[5]};
    time_t t = timegm(&tm);
    if (t == (time_t)-1 || tm.tm_mday != v[2]) return -1;   /* timegm normalises 31 Feb */
    *ms = ((int64_t)t - offset * 60LL) * 1000 + frac;
    return 0;
}
static int parse_span(const char *s, int64_t *ms)
{
    long long n = 0; char unit = 0; int k = 0;
    if (!s || !isdigit((unsigned char)*s) || sscanf(s, "%lld%c%n", &n, &unit, &k) != 2 || s[k] || n < 1) return -1;
    int64_t u = unit == 'm' ? 60000 : unit == 'h' ? 3600000 : unit == 'd' ? 86400000 : 0;
    if (!u || n > 366LL * 86400000 / u) return -1;
    *ms = n * u; return 0;
}
/* One way to give each end; default the last 24 hours. The end is clamped to now. */
static int tool_range(const cJSON *a, long long now, int64_t *from, int64_t *to)
{
    long long f, t; int64_t pf = -1, pt = -1, span = 86400000;
    const char *fs = jtext(a, "from"), *ts = jtext(a, "to"), *range = jtext(a, "range");
    if (jint(a, "fromMs", 0, 9000000000000000LL, -1, &f) || jint(a, "toMs", 1, 9000000000000000LL, -1, &t) ||
        (fs && f >= 0) || (ts && t >= 0) || (range && (fs || f >= 0)) ||
        (fs && parse_time(fs, &pf)) || (ts && parse_time(ts, &pt)) || (range && parse_span(range, &span)))
        return -1;
    *to = t >= 0 ? t : ts ? pt : now;
    if (*to > now) *to = now;
    *from = f >= 0 ? f : fs ? pf : *to - span;
    return *from < 0 || *from >= *to || *to - *from > 366LL * 86400000 ? -1 : 0;
}
static const char *const tool_keys[] = {"action", "datasetId", "seriesIds", "search", "offset", "limit", "range", "from", "to",
                                        "fromMs", "toMs", "resolution", "cursor", "includeRetired", "allowPartial", "id", "budget"};
static const char *unknown_key(const cJSON *a)
{
    const cJSON *e;
    cJSON_ArrayForEach(e, a) {
        size_t i = 0;
        while (i < sizeof(tool_keys) / sizeof(tool_keys[0]) && strcmp(e->string, tool_keys[i])) i++;
        if (i == sizeof(tool_keys) / sizeof(tool_keys[0])) return e->string;
    }
    return NULL;
}
/* seriesIds of one dataset, or the first current points of datasetId. */
static int tool_series(const cJSON *a, size_t max, uint32_t *sids, hs_series_info *info, size_t *n, size_t *omitted, hs_dataset_info *d, cJSON **out)
{
    const char *dataset = jtext(a, "datasetId"); const cJSON *ids = cJSON_GetObjectItemCaseSensitive(a, "seriesIds");
    *n = *omitted = 0;
    if (ids) {
        if (!cJSON_IsArray(ids) || !cJSON_GetArraySize(ids)) FAIL(400, "invalid", "seriesIds must be a non-empty array of series ids");
        if ((size_t)cJSON_GetArraySize(ids) > max) {
            api_error(out, "too_many_series", "Too many points for one call; ask for fewer or several calls");
            cJSON_AddNumberToObject(*out, "maxSeries", (double)max); return 400;
        }
        int r = series_ids(a, max, sids, info, n, out);
        if (r) return r;
        for (size_t i = 0; i < *n; i++)
            if (strcmp(info[i].dataset_id, info[0].dataset_id) || (dataset && strcmp(dataset, info[i].dataset_id)))
                FAIL(400, "invalid", "All seriesIds must belong to one dataset (datasetId)");
        dataset = info[0].dataset_id;
    }
    if (!dataset) FAIL(400, "invalid", "datasetId or seriesIds is required; use action=discover to find them");
    if (hs_dataset_get(own.store, dataset, d)) FAIL(404, "dataset_not_found", "No such device history dataset; use action=discover");
    for (size_t i = 0, total = hs_series_count(own.store); !ids && i < total; i++) {
        hs_series_info s;
        if (hs_series_at(own.store, i, &s) || strcmp(s.dataset_id, d->id) || s.retired) continue;
        if (*n < max) { sids[*n] = s.sid; info[(*n)++] = s; } else (*omitted)++;
    }
    if (!*n) FAIL(404, "series_not_found", "The dataset has no points");
    return 0;
}
static void add_dataset(cJSON *o, const hs_dataset_info *d)
{
    cJSON *ds = cJSON_AddObjectToObject(o, "dataset");
    cJSON_AddStringToObject(ds, "datasetId", d->id); cJSON_AddStringToObject(ds, "name", d->name);
}
static void add_series_head(cJSON *o, const hs_series_info *s)
{
    cJSON_AddStringToObject(o, "seriesId", s->id); cJSON_AddStringToObject(o, "name", s->name);
    if (*s->unit) cJSON_AddStringToObject(o, "unit", s->unit);
    cJSON_AddStringToObject(o, "type", s->type == PC_VALUE_BOOL ? "bool" : "number");
}
static void add_query_ref(cJSON *o, const hs_dataset_info *d, const hs_series_info *info, size_t n, int64_t from, int64_t to)
{
    cJSON *ref = cJSON_AddObjectToObject(o, "queryRef"), *ids = cJSON_AddArrayToObject(ref, "seriesIds");
    cJSON_AddStringToObject(ref, "datasetId", d->id);
    for (size_t i = 0; i < n && i < 7; i++) cJSON_AddItemToArray(ids, cJSON_CreateString(info[i].id));
    cJSON_AddNumberToObject(ref, "fromMs", (double)from); cJSON_AddNumberToObject(ref, "toMs", (double)to);
}

static cJSON *tool_row(const hs_bucket *b, uint8_t type)
{
    char t[32], q[8]; int n = 0, v = b->nval > 0; cJSON *r = cJSON_CreateArray();
    iso_time(t, b->start_ms); cJSON_AddItemToArray(r, cJSON_CreateString(t));
    cJSON_AddItemToArray(r, cJSON_CreateNumber(b->count)); cJSON_AddItemToArray(r, cJSON_CreateNumber(b->good));
    cJSON_AddItemToArray(r, cJSON_CreateNumber(b->bad));
    cJSON_AddItemToArray(r, tool_value(v, type, b->min.value)); cJSON_AddItemToArray(r, tool_value(v, type, b->max.value));
    cJSON_AddItemToArray(r, !v ? cJSON_CreateNull() : cJSON_CreateNumber(type == PC_VALUE_BOOL ? round(b->mean * 1000) / 1000 : sig6(b->mean)));
    cJSON_AddItemToArray(r, tool_value(v, type, b->last.value));
    if (b->flags & HS_BF_GAP) q[n++] = 'g';
    if (b->flags & HS_BF_PARTIAL) q[n++] = 'p';
    if (b->flags & HS_BF_PROVISIONAL) q[n++] = 't';
    if (b->flags & HS_BF_CLOCK) q[n++] = 'l';
    if (b->flags & HS_BF_NONFINITE) q[n++] = 'n';
    q[n] = 0; cJSON_AddItemToArray(r, cJSON_CreateString(q));
    return r;
}
static void add_columns(cJSON *o, int raw)
{
    cJSON_AddItemToObject(o, "columns", raw ? cJSON_CreateStringArray(tool_raw_columns, 3) : cJSON_CreateStringArray(tool_columns, 9));
    if (!raw) cJSON_AddStringToObject(o, "q", "start is the bucket start (buckets align to UTC); q: g gap, dropped data or acquisition restart, "
                                             "p edge estimated from a coarser level, t bucket still open, l late sample or clock change, "
                                             "n non-finite value; bool values are 0/1 and mean is the share of 1");
}

/* Rows of every series in time order while the encoded result stays within the
 * budget. Returns the cut: rows that start before it are included, none after,
 * so a cursor from the cut neither skips nor repeats whole buckets. */
typedef struct { cJSON *obj, **rows; int64_t *at; size_t n; int64_t done; } tool_part;
static int64_t tool_rows(cJSON *root, tool_part *p, size_t np, int64_t to, size_t budget)
{
    size_t used = encoded_size(root) + np * (10 + TOOL_ID_BYTES) + TOOL_RESERVE, k[TOOL_SERIES_MAX] = {0};
    int64_t done = to, cut, first = INT64_MAX;
    for (size_t i = 0; i < np; i++) if (p[i].done < done) done = p[i].done;
    cut = done;
    for (;;) {
        size_t best = np;
        for (size_t i = 0; i < np; i++)
            if (k[i] < p[i].n && p[i].at[k[i]] < done && (best == np || p[i].at[k[i]] < p[best].at[k[best]])) best = i;
        if (best == np) break;
        if (first == INT64_MAX) first = p[best].at[k[best]];
        size_t len = encoded_size(p[best].rows[k[best]]) + 1;
        if (used + len > budget) { cut = p[best].at[k[best]]; break; }
        used += len; k[best]++;
    }
    if (first != INT64_MAX && cut <= first) {   /* nothing fit: still return the first time slice */
        cut = done;
        for (size_t i = 0; i < np; i++) for (size_t j = 0; j < p[i].n; j++) if (p[i].at[j] > first && p[i].at[j] < cut) cut = p[i].at[j];
    }
    for (size_t i = 0; i < np; i++) {
        cJSON *rows = cJSON_AddArrayToObject(p[i].obj, "rows");
        for (size_t j = 0; j < p[i].n; j++) {
            if (p[i].at[j] < cut) cJSON_AddItemToArray(rows, p[i].rows[j]); else cJSON_Delete(p[i].rows[j]);
        }
        free(p[i].rows); free(p[i].at); p[i].rows = NULL; p[i].at = NULL; p[i].n = 0;
    }
    return cut;
}
static void parts_free(tool_part *p, size_t np)
{
    for (size_t i = 0; i < np; i++) {
        for (size_t j = 0; j < p[i].n; j++) cJSON_Delete(p[i].rows[j]);
        free(p[i].rows); free(p[i].at);
    }
}
static int part_push(tool_part *p, cJSON *row, int64_t at)
{
    cJSON **rows = realloc(p->rows, (p->n + 1) * sizeof(*rows)); if (rows) p->rows = rows;
    int64_t *times = realloc(p->at, (p->n + 1) * sizeof(*times)); if (times) p->at = times;
    if (!rows || !times) { cJSON_Delete(row); return -1; }
    p->rows[p->n] = row; p->at[p->n++] = at; return 0;
}
static void add_cursor(cJSON *o, int64_t cut, int64_t to, int64_t width, const char *res, long long limit, const hs_series_info *info, size_t n)
{
    char c[400]; int k = snprintf(c, sizeof(c), "h1:%lld:%lld:%lld:%s:%lld:", (long long)cut, (long long)to, (long long)width, res, limit);
    for (size_t i = 0; i < n && k > 0 && (size_t)k < sizeof(c); i++) k += snprintf(c + k, sizeof(c) - (size_t)k, "%s%s", i ? "," : "", info[i].id);
    cJSON_AddBoolToObject(o, "truncated", 1); add_time(o, "rowsTo", cut);
    cJSON_AddStringToObject(o, "nextCursor", c);
}

/* Whole-range statistics of one series from the merged buckets. */
static void add_stats(cJSON *o, const hs_series_info *s, const hs_query_out *q, int rc, int64_t from, int64_t to)
{
    hs_bucket acc; hs_bucket_init(&acc, from, to - from, q->level); int partial = 0;
    for (size_t k = 0; k < q->count; k++) { hs_bucket_merge(&acc, &q->buckets[k]); partial |= q->buckets[k].flags & HS_BF_PARTIAL; }
    int bool_type = s->type == PC_VALUE_BOOL, v = acc.nval > 0;
    cJSON_AddStringToObject(o, "resolution", level_names[q->level >= 0 && q->level < HS_LEVELS ? q->level : 0]);
    cJSON_AddNumberToObject(o, "bucketMs", (double)q->bucket_ms);
    cJSON_AddNumberToObject(o, "samples", acc.count); cJSON_AddNumberToObject(o, "good", acc.good);
    cJSON_AddNumberToObject(o, "bad", acc.bad);
    if (acc.stale + acc.uncertain) cJSON_AddNumberToObject(o, "otherQuality", acc.stale + acc.uncertain);
    if (v) {
        cJSON_AddItemToObject(o, "first", tool_value(1, s->type, acc.first.value)); add_time(o, "firstAt", acc.first.t_ms);
        cJSON_AddItemToObject(o, "last", tool_value(1, s->type, acc.last.value)); add_time(o, "lastAt", acc.last.t_ms);
        cJSON_AddItemToObject(o, "min", tool_value(1, s->type, acc.min.value)); add_time(o, "minAt", acc.min.t_ms);
        cJSON_AddItemToObject(o, "max", tool_value(1, s->type, acc.max.value)); add_time(o, "maxAt", acc.max.t_ms);
        if (bool_type) { cJSON_AddNumberToObject(o, "share1", round(acc.mean * 1000) / 1000); cJSON_AddNumberToObject(o, "changes", acc.transitions); }
        else {
            cJSON_AddNumberToObject(o, "mean", sig6(acc.mean));
            if (acc.nval > 1) cJSON_AddNumberToObject(o, "std", sig6(sqrt(acc.m2 / (double)(acc.nval - 1))));
        }
    }
    if (acc.count) {
        if (!v || acc.last_quality != PC_VALUE_GOOD || acc.t_last != acc.last.t_ms) {   /* the last sample was not the last good value */
            add_time(o, "lastSampleAt", acc.t_last); cJSON_AddStringToObject(o, "lastQuality", quality_names[acc.last_quality & 3]);
        }
        int64_t start = q->covered_from_ms;   /* a later start of recording is not missing data */
        if (acc.first_quality == PC_VALUE_GOOD && v && acc.first.t_ms > start) start = acc.first.t_ms;   /* the first sample itself */
        if (start - from > (s->max_gap_ms > 0 ? s->max_gap_ms : 60000)) add_time(o, "dataFrom", start);
        if (s->expected_ms > 0 && start >= 0 && to > start) {
            double c = (double)acc.good * (double)s->expected_ms / (double)(to - start);
            cJSON_AddNumberToObject(o, "coverage", round((c > 1 ? 1 : c) * 1000) / 1000);
        }
        if (s->max_gap_ms > 0 && to - acc.t_last > s->max_gap_ms) add_time(o, "silentSince", acc.t_last);
    }
    /* Gaps and restarts in range, the three longest gaps listed. */
    int64_t gap_ms = 0, longest[3][2] = {{0}}; unsigned gaps = 0, restarts = 0;
    for (size_t k = 0; k < q->interval_count; k++) restarts += q->intervals[k].kind == HS_QI_EPOCH;
    size_t index = 0; int64_t a, b;
    while (next_gap(q, &index, from, to, &a, &b)) {
        gaps++; gap_ms += b - a;
        for (int i = 0; i < 3; i++) if (b - a > longest[i][1] - longest[i][0]) {
            for (int j = 2; j > i; j--) { longest[j][0] = longest[j - 1][0]; longest[j][1] = longest[j - 1][1]; }
            longest[i][0] = a; longest[i][1] = b; break;
        }
    }
    cJSON_AddNumberToObject(o, "gaps", gaps);
    if (gaps) {
        cJSON_AddNumberToObject(o, "gapMs", (double)gap_ms);
        cJSON *list = cJSON_AddArrayToObject(o, "longestGaps"); char a[32], b[32];
        for (int i = 0; i < 3 && longest[i][1] > longest[i][0]; i++) {
            iso_time(a, longest[i][0]); iso_time(b, longest[i][1]);
            const char *pair[] = {a, b}; cJSON_AddItemToArray(list, cJSON_CreateStringArray(pair, 2));
        }
    }
    if (restarts) cJSON_AddNumberToObject(o, "restarts", restarts);
    if (q->intervals_truncated) cJSON_AddBoolToObject(o, "intervalsTruncated", 1);
    add_time(o, "rawFrom", hs_level_oldest(own.store, s->sid, HS_LEVEL_RAW));   /* raw drilldown reaches back to here */
    cJSON *flags = cJSON_CreateArray();
    if (q->limited_by_retention) cJSON_AddItemToArray(flags, cJSON_CreateString("partlyExpired"));
    if (q->mixed) cJSON_AddItemToArray(flags, cJSON_CreateString("olderRowsCoarser"));
    if (partial) cJSON_AddItemToArray(flags, cJSON_CreateString("edgesApprox"));
    if (q->provisional) cJSON_AddItemToArray(flags, cJSON_CreateString("openTail"));
    if (q->truncated) cJSON_AddItemToArray(flags, cJSON_CreateString("readLimited"));
    if (rc == HS_ECORRUPT) cJSON_AddItemToArray(flags, cJSON_CreateString("partlyUnreadable"));
    if (cJSON_GetArraySize(flags)) cJSON_AddItemToObject(o, "flags", flags); else cJSON_Delete(flags);
}
static void add_events(cJSON *o, const hs_query_out *q, int64_t from, int64_t to)
{
    cJSON *list = NULL; char a[32], b[32];
    for (size_t k = 0, n = 0; k < q->interval_count && n < 8; k++) {
        const hs_interval *iv = &q->intervals[k];
        if (iv->kind < 1 || iv->kind > 4 || iv->end_ms < from || iv->start_ms >= to) continue;
        if (!list) list = cJSON_AddArrayToObject(o, "events");
        iso_time(a, iv->start_ms); iso_time(b, iv->end_ms);
        const char *e[] = {kind_names[iv->kind], a, b}; cJSON_AddItemToArray(list, cJSON_CreateStringArray(e, 3)); n++;
    }
}
/* Buckets of every series into parts; done is where complete data ends. */
static int query_buckets(const hs_series_info *info, const uint32_t *sids, size_t n, int64_t from, int64_t to, long long rows,
                         int level, int stats, const tool_limits *l, cJSON *list, tool_part *parts)
{
    for (size_t i = 0; i < n; i++) {
        uint64_t left = records_left(l);
        if (!left) return -1;
        hs_query_in in = {.sid = sids[i], .from_ms = from, .to_ms = to, .viewport_px = (unsigned)rows, .max_vertices = 4 * (unsigned)rows,
                          .level = level, .max_input_records = left < TOOL_CALL_RECORDS ? left : TOOL_CALL_RECORDS};
        hs_query_out q; int rc = hs_query(own.store, &in, &q);
        cJSON *o = cJSON_CreateObject(); cJSON_AddItemToArray(list, o); add_series_head(o, &info[i]);
        parts[i].obj = o; parts[i].done = to;
        if (rc && rc != HS_ECORRUPT) { cJSON_AddStringToObject(o, "status", rc == HS_ENOMEM ? "busy" : "unreadable"); continue; }
        turn_use.records += q.input_records;
        if (stats) add_stats(o, &info[i], &q, rc, from, to);
        else {
            cJSON_AddStringToObject(o, "resolution", level_names[q.level >= 0 && q.level < HS_LEVELS ? q.level : 0]);
            cJSON_AddNumberToObject(o, "bucketMs", (double)q.bucket_ms);
            if (q.mixed) cJSON_AddBoolToObject(o, "olderRowsCoarser", 1);
            if (q.limited_by_retention) cJSON_AddBoolToObject(o, "partlyExpired", 1);
            if (rc == HS_ECORRUPT) cJSON_AddBoolToObject(o, "partlyUnreadable", 1);
            add_events(o, &q, from, to);
        }
        for (size_t k = 0; k < q.count; k++)
            if (part_push(&parts[i], tool_row(&q.buckets[k], info[i].type), q.buckets[k].start_ms)) { hs_query_free(&q); return -2; }
        if (q.truncated) parts[i].done = q.count ? q.buckets[q.count - 1].start_ms + q.buckets[q.count - 1].width_ms : from;
        if (q.truncated && !stats) cJSON_AddBoolToObject(o, "readLimited", 1);
        hs_query_free(&q);
    }
    return 0;
}

static int tool_summary(const cJSON *a, const tool_limits *l, cJSON **out)
{
    long long limit; int64_t from, to; uint32_t sids[TOOL_SERIES_MAX]; hs_series_info info[TOOL_SERIES_MAX]; size_t n, omitted; hs_dataset_info d;
    if (jint(a, "limit", 1, TOOL_ROWS, 24, &limit)) FAIL(400, "invalid", "limit (buckets per point) must be 1-64");
    if (tool_range(a, wall_ms(), &from, &to)) FAIL(400, "invalid", "Invalid range: " RANGE_HELP);
    int r = tool_series(a, l->series, sids, info, &n, &omitted, &d, out);
    if (r) return r;
    if (!records_left(l)) return tool_exhausted(out, l);
    /* A default summary keeps the whole range: fewer, wider rows rather than a cursor. */
    int explicit = cJSON_GetObjectItemCaseSensitive(a, "limit") != NULL;
    for (int attempt = 0;; attempt++) {
        *out = cJSON_CreateObject();
        cJSON_AddStringToObject(*out, "action", "summary"); add_dataset(*out, &d);
        add_time(*out, "from", from); add_time(*out, "to", to);
        cJSON *ex = cJSON_AddObjectToObject(*out, "exactness");
        cJSON_AddStringToObject(ex, "exact", "samples, good, bad, first, last, min, max and their times; mean and std are sample-weighted over good values");
        cJSON_AddStringToObject(ex, "approximate", "coverage (good samples against the poll interval); rows and statistics marked edgesApprox at the range edges");
        cJSON_AddStringToObject(ex, "unsupported", "percentiles, time above a threshold, correlation, time-weighted averages");
        add_columns(*out, 0);
        cJSON *list = cJSON_AddArrayToObject(*out, "series");
        tool_part parts[TOOL_SERIES_MAX] = {0};
        int q = query_buckets(info, sids, n, from, to, limit, -1, 1, l, list, parts);
        if (q == -2) { parts_free(parts, n); FAIL(503, "busy", "Device history is busy, try again"); }
        if (q == -1) { parts_free(parts, n); cJSON_Delete(*out); *out = NULL; return tool_exhausted(out, l); }
        if (omitted) {
            cJSON_AddNumberToObject(*out, "omittedSeries", (double)omitted);
            cJSON_AddStringToObject(*out, "omittedHint", "Only the first points are summarised; pass seriesIds (see action=discover) for others");
        }
        add_query_ref(*out, &d, info, n, from, to);
        int64_t cut = tool_rows(*out, parts, n, to, l->bytes);
        if (cut >= to) { cJSON_AddBoolToObject(*out, "truncated", 0); break; }
        if (explicit || attempt == 2 || limit <= 8) { add_cursor(*out, cut, to, (to - from + limit - 1) / limit, "auto", limit, info, n); break; }
        cJSON_Delete(*out); *out = NULL; limit = limit * 2 / 3;
    }
    add_budget(*out, l);
    return 200;
}

static int sample_order(const hs_sample *x, const hs_sample *y)
{
    if (x->observed_ms != y->observed_ms) return x->observed_ms < y->observed_ms ? -1 : 1;
    if (x->epoch != y->epoch) return x->epoch < y->epoch ? -1 : 1;
    if (x->seq != y->seq) return x->seq < y->seq ? -1 : 1;
    return (x->sid > y->sid) - (x->sid < y->sid);
}
/* Keeps the earliest keep samples in time order while visiting the window in
 * storage order (late samples may come out of order). */
typedef struct { hs_sample *v; size_t n, keep; uint64_t seen, max; const hs_sample *resume; } raw_take;
static int take_raw(void *ctx, const hs_sample *x)
{
    raw_take *t = ctx;
    if (t->seen >= t->max) return 1;
    t->seen++;
    if (t->resume && sample_order(x, t->resume) < 0) return 0;
    if (t->n == t->keep && sample_order(x, &t->v[t->n - 1]) >= 0) return 0;
    size_t i = t->n < t->keep ? t->n++ : t->n - 1;
    while (i && sample_order(x, &t->v[i - 1]) < 0) { t->v[i] = t->v[i - 1]; i--; }
    t->v[i] = *x; return 0;
}
/* Read a complete time window: storage order can differ from event time.
 * An index estimate can include other times in the same block; at one millisecond
 * the actual scan is authoritative. */
static int64_t raw_window(const uint32_t *sids, size_t n, int64_t from, int64_t to, uint64_t left)
{
    while (to - from > 1) {
        uint64_t total = 0;
        size_t i = 0;
        for (; i < n; i++) {
            uint64_t records = hs_raw_count(own.store, sids[i], from, to);
            if (records > TOOL_CALL_RECORDS || records > left - total) break;
            total += records;
        }
        if (i == n) break;
        to = from + (to - from) / 2;
    }
    return to;
}
static int cursor_number(const char **p, unsigned long long max, unsigned long long *out)
{
    if (!isdigit((unsigned char)**p)) return -1;
    errno = 0;
    char *end;
    unsigned long long value = strtoull(*p, &end, 10);
    if (errno || value > max || *end != ':') return -1;
    *out = value; *p = end + 1;
    return 0;
}
static void raw_cursor(cJSON *out, const hs_sample *next, int64_t end, size_t limit, const hs_series_info *info, size_t n)
{
    char cursor[400];
    int pos = snprintf(cursor, sizeof(cursor), "h2:%lld:%u:%llu:%u:%lld:%zu:", (long long)next->observed_ms,
                       next->epoch, (unsigned long long)next->seq, next->sid, (long long)end, limit);
    for (size_t i = 0; i < n; i++) pos += snprintf(cursor + pos, sizeof(cursor) - (size_t)pos, "%s%s", i ? "," : "", info[i].id);
    cJSON_AddBoolToObject(out, "truncated", 1); add_time(out, "rowsTo", next->observed_ms);
    cJSON_AddStringToObject(out, "nextCursor", cursor);
}
static int query_raw(const hs_series_info *info, const uint32_t *sids, size_t n, int64_t from, int64_t to, size_t limit,
                     const hs_sample *resume, const tool_limits *l, cJSON *list, cJSON **out)
{
    raw_take page[TOOL_SERIES_MAX] = {0};
    cJSON *obj[TOOL_SERIES_MAX], *rows[TOOL_SERIES_MAX], *gaps[TOOL_SERIES_MAX] = {0};
    size_t at[TOOL_SERIES_MAX] = {0};
    int64_t end = raw_window(sids, n, from, to, records_left(l));
    hs_sample *storage = calloc(n * (limit + 1), sizeof(*storage));
    if (!storage) FAIL(503, "busy", "Device history is busy, try again");
    for (size_t i = 0; i < n; i++) {
        uint64_t left = records_left(l);
        page[i] = (raw_take){.v = storage + i * (limit + 1), .keep = limit + 1,
                             .max = left < TOOL_CALL_RECORDS ? left : TOOL_CALL_RECORDS, .resume = resume};
        int rc = hs_query_raw(own.store, sids[i], from, end, take_raw, &page[i]);
        turn_use.records += page[i].seen;
        if (rc == HS_ESTOP) {
            free(storage);
            FAIL(429, "budget_exhausted", "Raw samples in this window exceed the read budget. Select fewer points or use a summary.");
        }
        obj[i] = cJSON_CreateObject(); cJSON_AddItemToArray(list, obj[i]); add_series_head(obj[i], &info[i]);
        rows[i] = cJSON_AddArrayToObject(obj[i], "rows");
        if (rc == HS_ECORRUPT) cJSON_AddBoolToObject(obj[i], "partlyUnreadable", 1);
        else if (rc) { page[i].n = 0; cJSON_AddStringToObject(obj[i], "status", "unreadable"); }
    }
    size_t used = encoded_size(*out) + TOOL_RESERVE + n * TOOL_ID_BYTES;
    /* The inclusive cursor names the first omitted identity across all series. */
    hs_sample next = {.observed_ms = end};
    for (;;) {
        size_t best = n;
        for (size_t i = 0; i < n; i++)
            if (at[i] < page[i].n && (best == n || sample_order(&page[i].v[at[i]], &page[best].v[at[best]]) < 0)) best = i;
        if (best == n) break;
        size_t k = at[best]; const hs_sample *x = &page[best].v[k];
        if (k == limit) { next = *x; break; }
        char time[32]; iso_time(time, x->observed_ms);
        cJSON *row = cJSON_CreateArray(), *gap = NULL;
        cJSON_AddItemToArray(row, cJSON_CreateString(time));
        cJSON_AddItemToArray(row, tool_value(x->has_value && x->quality == PC_VALUE_GOOD, x->type, x->value));
        cJSON_AddItemToArray(row, cJSON_CreateString(quality_names[x->quality & 3]));
        if (k && info[best].max_gap_ms > 0 && x->observed_ms - page[best].v[k - 1].observed_ms > info[best].max_gap_ms &&
            cJSON_GetArraySize(gaps[best]) < 8) {
            char previous[32]; iso_time(previous, page[best].v[k - 1].observed_ms);
            const char *pair[] = {previous, time}; gap = cJSON_CreateStringArray(pair, 2);
        }
        size_t bytes = encoded_size(row) + 1 + (gap ? encoded_size(gap) + 10 : 0);
        if (used + bytes > l->bytes) { cJSON_Delete(row); cJSON_Delete(gap); next = *x; break; }
        used += bytes; at[best]++;
        cJSON_AddItemToArray(rows[best], row);
        if (gap) {
            if (!gaps[best]) gaps[best] = cJSON_AddArrayToObject(obj[best], "gaps");
            cJSON_AddItemToArray(gaps[best], gap);
        }
    }
    free(storage);
    if (next.observed_ms < to) raw_cursor(*out, &next, to, limit, info, n);
    else cJSON_AddBoolToObject(*out, "truncated", 0);
    add_budget(*out, l);
    return 200;
}
static int tool_query(const cJSON *a, const tool_limits *l, cJSON **out)
{
    const char *cursor = jtext(a, "cursor"), *res = jtext(a, "resolution");
    long long limit; int64_t from, to, end, width = 0; int level = -1, raw = 0; char resolution[8] = "auto";
    hs_sample resume = {0}; int has_resume = 0;
    cJSON *args = NULL;
    if (cursor) {   /* h1:from:to:width:resolution:limit:id,id */
        long long f, t, w; int k = 0; char rs[8];
        if (!strncmp(cursor, "h2:", 3)) {
            const char *p = cursor + 3;
            unsigned long long start, epoch, seq, sid, end, page_limit;
            if (cursor_number(&p, 9000000000000000ULL, &start) || cursor_number(&p, UINT32_MAX, &epoch) ||
                cursor_number(&p, UINT64_MAX, &seq) || cursor_number(&p, UINT32_MAX, &sid) ||
                cursor_number(&p, 9000000000000000ULL, &end) || cursor_number(&p, TOOL_RAW_ROWS, &page_limit) ||
                !page_limit || end <= start)
                FAIL(400, "invalid", "Invalid raw cursor");
            f = (long long)start; t = (long long)end; limit = (long long)page_limit; k = (int)(p - cursor);
            resume = (hs_sample){.observed_ms = f, .epoch = (uint32_t)epoch, .seq = seq, .sid = (uint32_t)sid};
            has_resume = 1; w = 0; strcpy(rs, "raw");
        } else if (sscanf(cursor, "h1:%lld:%lld:%lld:%7[a-z0-9]:%lld:%n", &f, &t, &w, rs, &limit, &k) != 5 || !k || w < 0)
            FAIL(400, "invalid", "Invalid cursor; pass nextCursor exactly as returned");
        args = cJSON_CreateObject(); cJSON *ids = cJSON_AddArrayToObject(args, "seriesIds");
        for (const char *p = cursor + k; *p;) {
            const char *e = strchr(p, ','); size_t len = e ? (size_t)(e - p) : strlen(p); char id[33];
            if (len != 32 || cJSON_GetArraySize(ids) >= TOOL_SERIES_MAX) { cJSON_Delete(args); FAIL(400, "invalid", "Invalid cursor; pass nextCursor exactly as returned"); }
            memcpy(id, p, 32); id[32] = 0; cJSON_AddItemToArray(ids, cJSON_CreateString(id));
            p += len + (e ? 1 : 0);
        }
        cJSON_AddNumberToObject(args, "fromMs", (double)f); cJSON_AddNumberToObject(args, "toMs", (double)t);
        cJSON_AddStringToObject(args, "resolution", rs); res = jtext(args, "resolution"); width = w;
        if (limit < 1 || limit > TOOL_RAW_ROWS) { cJSON_Delete(args); FAIL(400, "invalid", "Invalid cursor; pass nextCursor exactly as returned"); }
        a = args;
    }
    if (res && strcmp(res, "auto")) {
        level = -2;
        for (int t = 0; t < HS_LEVELS; t++) if (!strcmp(res, level_names[t])) level = t;
        if (level == -2) { cJSON_Delete(args); FAIL(400, "invalid", "resolution must be auto, raw, s10, m1, m10, h1 or d1"); }
        raw = level == HS_LEVEL_RAW; snprintf(resolution, sizeof(resolution), "%s", res);
    }
    if (cursor && !raw && limit > TOOL_ROWS) { cJSON_Delete(args); FAIL(400, "invalid", "Invalid cursor; pass nextCursor exactly as returned"); }
    if (!cursor && jint(a, "limit", 1, raw ? TOOL_RAW_ROWS : TOOL_ROWS, 64, &limit)) { cJSON_Delete(args); FAIL(400, "invalid", "limit must be 1-64 buckets or 1-128 raw samples per point"); }
    if (tool_range(a, wall_ms(), &from, &to)) { cJSON_Delete(args); FAIL(400, "invalid", "Invalid range: " RANGE_HELP); }
    uint32_t sids[TOOL_SERIES_MAX]; hs_series_info info[TOOL_SERIES_MAX]; size_t n, omitted; hs_dataset_info d;
    int r = tool_series(a, l->series, sids, info, &n, &omitted, &d, out);
    cJSON_Delete(args);
    if (r) return r;
    for (size_t i = 0; level > 0 && i < n; i++)
        if (!(info[i].levels >> level & 1)) FAIL(400, "level_unavailable", "A point does not store this resolution; see levels in summary or use auto");
    if (turn_use.queries >= l->queries || !records_left(l)) return tool_exhausted(out, l);
    turn_use.queries++;
    long long rows = limit; end = to;   /* one call covers at most limit buckets; the cursor continues to end */
    if (!raw) {
        if (!width) width = (to - from + limit - 1) / limit;
        long long need = (to - from + width - 1) / width;   /* a continuation keeps the bucket width */
        rows = need < limit ? need : limit;
        if (rows < 1) rows = 1;
        if (rows < need) to = from + rows * width;
    }
    *out = cJSON_CreateObject();
    cJSON_AddStringToObject(*out, "action", "query"); add_dataset(*out, &d);
    add_time(*out, "from", from); add_time(*out, "to", to);
    add_columns(*out, raw);
    cJSON *list = cJSON_AddArrayToObject(*out, "series");
    tool_part parts[TOOL_SERIES_MAX] = {0};
    if (raw) {
        add_query_ref(*out, &d, info, n, from, to);
        return query_raw(info, sids, n, from, to, (size_t)limit, has_resume ? &resume : NULL, l, list, out);
    }
    int q = query_buckets(info, sids, n, from, to, rows, level, 0, l, list, parts);
    if (q == -2) { parts_free(parts, n); FAIL(503, "busy", "Device history is busy, try again"); }
    if (q == -1) { parts_free(parts, n); cJSON_Delete(*out); *out = NULL; return tool_exhausted(out, l); }
    add_query_ref(*out, &d, info, n, from, to);
    int64_t cut = tool_rows(*out, parts, n, to, l->bytes);
    if (cut < end) add_cursor(*out, cut, end, raw ? 0 : width, resolution, limit, info, n);
    else cJSON_AddBoolToObject(*out, "truncated", 0);
    add_budget(*out, l);
    return 200;
}

/* Adds o to list unless the result would pass the budget; 0 when added. */
static int add_within(cJSON *list, cJSON *o, size_t *used, size_t budget)
{
    size_t len = encoded_size(o) + 1;
    if (*used + len > budget && cJSON_GetArraySize(list)) { cJSON_Delete(o); return -1; }
    *used += len; cJSON_AddItemToArray(list, o); return 0;
}
static void add_page(cJSON *o, long long offset, size_t shown, size_t total)
{
    cJSON_AddNumberToObject(o, "total", (double)total);
    if ((size_t)offset + shown < total) cJSON_AddNumberToObject(o, "nextOffset", (double)((size_t)offset + shown));
}
static void add_last(cJSON *o, uint32_t sid, uint8_t type)
{
    hs_latest_info li;
    if (hs_latest(own.store, sid, &li) || !li.has_observed) { cJSON_AddNullToObject(o, "value"); cJSON_AddNullToObject(o, "at"); return; }
    const hs_sample *x = &li.observed;
    cJSON_AddItemToObject(o, "value", tool_value(x->has_value && x->quality == PC_VALUE_GOOD, type, x->value));
    add_time(o, "at", x->observed_ms); cJSON_AddStringToObject(o, "quality", quality_names[x->quality & 3]);
    if (x->quality != PC_VALUE_GOOD && li.has_good) {
        cJSON_AddItemToObject(o, "lastGood", tool_value(1, type, li.good.value)); add_time(o, "lastGoodAt", li.good.observed_ms);
    }
}
static int tool_discover(const cJSON *a, const tool_limits *l, cJSON **out)
{
    const char *dataset = jtext(a, "datasetId"), *search = jtext(a, "search"); long long offset, limit;
    if (jint(a, "offset", 0, 1 << 30, 0, &offset) || jint(a, "limit", 1, 64, dataset ? 32 : 20, &limit) || (search && strlen(search) > 120))
        FAIL(400, "invalid", "offset, limit (1-64) or search is invalid");
    size_t used = 0, shown = 0, total = 0;
    if (!dataset) {
        cJSON *req = cJSON_CreateObject(), *list = NULL;
        if (search) cJSON_AddStringToObject(req, "search", search);
        cJSON_AddNumberToObject(req, "offset", (double)offset); cJSON_AddNumberToObject(req, "limit", (double)limit);
        cJSON_AddStringToObject(req, "sort", "recent");
        int r = api_datasets(req, &list); cJSON_Delete(req);
        if (r != 200) { *out = list; return r; }
        *out = cJSON_CreateObject(); cJSON_AddStringToObject(*out, "action", "discover");
        cJSON *items = cJSON_AddArrayToObject(*out, "datasets"), *e;
        used = encoded_size(*out) + TOOL_RESERVE + 100;   /* hint */
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(list, "items")) {
            cJSON *o = cJSON_CreateObject(), *src = cJSON_GetObjectItemCaseSensitive(e, "sourceInstanceId"), *lv;
            cJSON_AddStringToObject(o, "datasetId", jtext(e, "id")); cJSON_AddStringToObject(o, "name", jtext(e, "name"));
            cJSON_AddNumberToObject(o, "points", cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(e, "seriesCount")));
            const cJSON *last = cJSON_GetObjectItemCaseSensitive(e, "lastObservedMs"), *raw = cJSON_GetObjectItemCaseSensitive(e, "rawOldestMs");
            add_time(o, "lastObservedAt", cJSON_IsNumber(last) ? (int64_t)last->valuedouble : -1);
            if (jtext(e, "lastQuality")) cJSON_AddStringToObject(o, "lastQuality", jtext(e, "lastQuality"));
            int64_t oldest = -1;
            cJSON_ArrayForEach(lv, cJSON_GetObjectItemCaseSensitive(e, "oldestMs"))
                if (cJSON_IsNumber(lv) && (oldest < 0 || lv->valuedouble < oldest)) oldest = (int64_t)lv->valuedouble;
            add_time(o, "historyFrom", oldest); add_time(o, "rawFrom", cJSON_IsNumber(raw) ? (int64_t)raw->valuedouble : -1);
            if (cJSON_IsString(src)) cJSON_AddStringToObject(o, "sourceInstanceId", src->valuestring);
            if (add_within(items, o, &used, l->bytes)) break;
            shown++;
        }
        add_page(*out, offset, shown, (size_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(list, "total")));
        cJSON_Delete(list);
        cJSON_AddStringToObject(*out, "hint", "Pass datasetId to list its points with ids, units and last readings");
        return 200;
    }
    hs_dataset_info d; int all = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(a, "includeRetired"));
    if (hs_dataset_get(own.store, dataset, &d)) FAIL(404, "dataset_not_found", "No such device history dataset; use action=discover without datasetId");
    *out = cJSON_CreateObject(); cJSON_AddStringToObject(*out, "action", "discover"); add_dataset(*out, &d);
    cJSON *items = cJSON_AddArrayToObject(*out, "series"); int full = 0;
    used = encoded_size(*out) + TOOL_RESERVE;
    for (size_t i = 0, n = hs_series_count(own.store); i < n; i++) {
        hs_series_info s;
        if (hs_series_at(own.store, i, &s) || strcmp(s.dataset_id, d.id) || (s.retired && !all)) continue;
        if (search && !ci_contains(s.name, search) && !ci_contains(s.key, search)) continue;
        if (total++ < (size_t)offset || full || shown >= (size_t)limit) continue;
        cJSON *o = cJSON_CreateObject(), *lv; add_series_head(o, &s); cJSON_AddStringToObject(o, "key", s.key);
        if (s.retired) cJSON_AddBoolToObject(o, "retired", 1);
        if (s.expected_ms > 0) cJSON_AddNumberToObject(o, "intervalMs", (double)s.expected_ms);
        lv = cJSON_AddArrayToObject(o, "levels");
        for (int t = 0; t < HS_LEVELS; t++) if (s.levels >> t & 1) cJSON_AddItemToArray(lv, cJSON_CreateString(level_names[t]));
        add_time(o, "rawFrom", hs_level_oldest(own.store, s.sid, HS_LEVEL_RAW));
        add_last(o, s.sid, s.type);
        if (add_within(items, o, &used, l->bytes)) full = 1; else shown++;
    }
    add_page(*out, offset, shown, total);
    return 200;
}
static int tool_latest(const cJSON *a, const tool_limits *l, cJSON **out)
{
    long long offset, limit;
    if (jint(a, "offset", 0, 1 << 30, 0, &offset) || jint(a, "limit", 1, 64, 32, &limit)) FAIL(400, "invalid", "offset or limit (1-64) is invalid");
    uint32_t sids[16]; hs_series_info info[16]; size_t n = 0, used, shown = 0, total = 0; hs_dataset_info d;
    const char *dataset = jtext(a, "datasetId");
    if (cJSON_GetObjectItemCaseSensitive(a, "seriesIds")) {
        size_t omitted; int r = tool_series(a, 16, sids, info, &n, &omitted, &d, out);
        if (r) return r;
    } else if (!dataset) FAIL(400, "invalid", "datasetId or seriesIds is required; use action=discover to find them");
    else if (hs_dataset_get(own.store, dataset, &d)) FAIL(404, "dataset_not_found", "No such device history dataset; use action=discover");
    *out = cJSON_CreateObject(); cJSON_AddStringToObject(*out, "action", "latest"); add_dataset(*out, &d);
    cJSON_AddStringToObject(*out, "note", "Last readings the gateway stored; the device is not polled. Use gateway_plugins for live values.");
    cJSON *items = cJSON_AddArrayToObject(*out, "series"); int full = 0;
    used = encoded_size(*out) + TOOL_RESERVE;
    for (size_t i = 0, count = n ? n : hs_series_count(own.store); i < count; i++) {
        hs_series_info s;
        if (n) s = info[i];
        else if (hs_series_at(own.store, i, &s) || strcmp(s.dataset_id, d.id) || s.retired) continue;
        if (total++ < (size_t)offset || full || shown >= (size_t)limit) continue;
        cJSON *o = cJSON_CreateObject(); add_series_head(o, &s); add_last(o, s.sid, s.type);
        if (add_within(items, o, &used, l->bytes)) full = 1; else shown++;
    }
    add_page(*out, offset, shown, total);
    return 200;
}
/* A raw CSV the user downloads from the device history page; its content never
 * enters the conversation. */
static int tool_export(const cJSON *a, cJSON **out)
{
    const char *id = jtext(a, "id"); int r;
    if (id) {
        cJSON *req = cJSON_CreateObject(); cJSON_AddStringToObject(req, "id", id);
        r = api_export_get(req, out); cJSON_Delete(req);
    } else {
        int64_t from, to; uint32_t sids[TOOL_SERIES_MAX]; hs_series_info info[TOOL_SERIES_MAX]; size_t n, omitted; hs_dataset_info d;
        if (tool_range(a, wall_ms(), &from, &to)) FAIL(400, "invalid", "Invalid range: " RANGE_HELP);
        if ((r = tool_series(a, TOOL_SERIES_MAX, sids, info, &n, &omitted, &d, out))) return r;
        cJSON *req = cJSON_CreateObject(), *ids = cJSON_AddArrayToObject(req, "seriesIds");
        cJSON_AddStringToObject(req, "datasetId", d.id);
        for (size_t i = 0; i < n; i++) cJSON_AddItemToArray(ids, cJSON_CreateString(info[i].id));
        cJSON_AddNumberToObject(req, "fromMs", (double)from); cJSON_AddNumberToObject(req, "toMs", (double)to);
        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(a, "allowPartial"))) cJSON_AddBoolToObject(req, "allowPartial", 1);
        r = api_export_create(req, out); cJSON_Delete(req);
        const cJSON *avail = cJSON_GetObjectItemCaseSensitive(*out, "availableFromMs");
        if (r == 409 && cJSON_IsNumber(avail)) {
            add_time(*out, "availableFrom", (int64_t)avail->valuedouble);
            cJSON_AddStringToObject(*out, "hint", "Raw data before availableFrom has expired; ask the user, then retry with allowPartial=true");
        }
    }
    if (r == 200) {
        const cJSON *expires = cJSON_GetObjectItemCaseSensitive(*out, "expiresMs");
        if (cJSON_IsNumber(expires)) add_time(*out, "expiresAt", (int64_t)expires->valuedouble);
        cJSON_AddStringToObject(*out, "note", "The user downloads the CSV in Device history > this device > Export, within 24 hours. "
                                              "Its content is not sent to the conversation; check progress with action=export and id.");
    }
    return r;
}
int history_tool(const cJSON *args, const char *thread, const char *turn, cJSON **out)
{
    *out = NULL;
    const char *action = jtext(args, "action"), *budget = jtext(args, "budget"), *key = cJSON_IsObject(args) ? unknown_key(args) : NULL;
    if (!cJSON_IsObject(args) || !action) FAIL(400, "invalid", "action is required: discover, latest, summary, query or export");
    if (key) { api_error(out, "invalid", "Unknown argument"); cJSON_AddStringToObject(*out, "argument", key); return 400; }
    if (budget && strcmp(budget, "default") && strcmp(budget, "extended")) FAIL(400, "invalid", "budget must be default or extended");
    if (own.state != ST_READY)
        FAIL(409, own.state == ST_DISABLED ? "disabled" : "unavailable",
             "Device history is not enabled on this gateway or its storage is unavailable; say so instead of answering from history");
    const tool_limits *l = budget && !strcmp(budget, "extended") ? &tool_extended : &tool_default;
    const turn_zone *z = zone_find(thread); char label[80]; int r;
    tool_turn(thread, turn, wall_ms()); out_offset = z ? z->offset : 0; zone_label(label, z);
    if (!strcmp(action, "discover")) r = tool_discover(args, l, out);
    else if (!strcmp(action, "latest")) r = tool_latest(args, l, out);
    else if (!strcmp(action, "summary")) r = tool_summary(args, l, out);
    else if (!strcmp(action, "query")) r = tool_query(args, l, out);
    else if (!strcmp(action, "export")) r = tool_export(args, out);
    else { api_error(out, "invalid", "action must be discover, latest, summary, query or export"); r = 400; }
    if (r == 200) cJSON_AddStringToObject(*out, "timeZone", label);
    out_offset = 0;
    return r;
}
