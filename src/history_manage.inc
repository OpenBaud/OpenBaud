/* Device history settings on the page (docs/91 §9, §10.1, §11): enable recording without a
 * service drop-in, change the quota, stop and resume recording, delete one device's history.
 * Included by history.c; storage owner only. The page picks a quota from presets that fit above
 * the partition's free-space floor, each with the retention it buys at the current load. */
#define QUOTA_MIN_MB 256u
static const unsigned quota_presets[] = {512, 1024, 1600, 2048, 3072, 4096};

/* Free and total bytes of the file system holding path, or its nearest existing parent. */
static int fs_space(const char *path, uint64_t *free_b, uint64_t *size_b)
{
    char p[300]; struct statvfs v;
    snprintf(p, sizeof(p), "%s", *path ? path : "/");
    while (statvfs(p, &v)) {
        char *slash = strrchr(p, '/');
        if (!slash) return -1;
        if (slash == p) { if (statvfs("/", &v)) return -1; break; }
        *slash = 0;
    }
    *free_b = (uint64_t)v.f_bavail * v.f_frsize; *size_b = (uint64_t)v.f_blocks * v.f_frsize;
    return 0;
}
/* Largest quota the partition holds above its floor, counting what history already uses:
 * whole 64 MiB steps, at most 90 % of the file system (as open_history clamps). */
static unsigned quota_max_mb(uint64_t free_b, uint64_t size_b, uint64_t used, unsigned min_free)
{
    uint64_t floor = size_b / 100 * min_free, room = free_b + used > floor ? free_b + used - floor : 0, cap = size_b / 10 * 9;
    if (room > cap) room = cap;
    return (unsigned)((room >> 20) / 64 * 64);
}
/* The page creates <home> and <home>/store; the nearest existing one must be a writable directory. */
static int home_writable(const char *home)
{
    char p[300]; struct stat st;
    snprintf(p, sizeof(p), "%s", home);
    if (!stat(p, &st)) return S_ISDIR(st.st_mode) && !access(p, W_OK | X_OK);
    char *slash = strrchr(p, '/');
    if (!slash || slash == p) return 0;
    *slash = 0;
    return !stat(p, &st) && S_ISDIR(st.st_mode) && !access(p, W_OK | X_OK);
}
/* Sources seen within three of their poll intervals (and 10 s): points and samples per second. */
static size_t load_groups(hs_load *g, size_t cap, unsigned *points, double *rate)
{
    long long now = gw_now_ms(); size_t n = 0; *points = 0; *rate = 0;
    pthread_mutex_lock(&q.lock);
    for (size_t i = 0; i < q.nload && n < cap; i++) {
        const qload *l = &q.load[i]; unsigned pts = l->points > l->cycle ? l->points : l->cycle;
        long long every = l->expected_ms > 0 ? l->expected_ms : l->interval_ms > 0 ? l->interval_ms : 1000;
        if (!pts || now - l->last_ms > 3 * every + 10000) continue;
        g[n].points = pts; g[n].samples_per_second = 1000.0 / (double)every;
        *points += pts; *rate += pts * g[n].samples_per_second; n++;
    }
    pthread_mutex_unlock(&q.lock);
    return n;
}
static double round1(double v) { return floor(v * 10 + 0.5) / 10; }

typedef struct {
    uint64_t free_b, size_b; unsigned min_free, max_mb;
    int can_enable, can_quota; const char *reason;
} manage_state;
static void manage_probe(manage_state *m)
{
    memset(m, 0, sizeof(*m));
    const char *home = history_home(); hs_stats st = {0};
    m->min_free = own.state == ST_READY ? own.min_free_pct : env_unsigned("GW_HISTORY_MIN_FREE_PCT", 10, 1, 50);
    if (own.state == ST_READY) hs_get_stats(own.store, &st);
    if (fs_space(own.state == ST_READY ? own.root : home, &m->free_b, &m->size_b)) { m->reason = "无法读取所在分区的空间"; return; }
    m->max_mb = quota_max_mb(m->free_b, m->size_b, st.usage_bytes, m->min_free);
    if (own.state == ST_READY) { m->can_quota = m->max_mb >= QUOTA_MIN_MB; return; }
    if (own.state != ST_DISABLED) return;
    if (!*home) m->reason = "此网关未开放页面内启用，需要在网关上配置历史目录";
    else if (!home_writable(home)) m->reason = "历史目录所在位置不可写";
    else if (m->max_mb < QUOTA_MIN_MB) m->reason = "所在分区剩余空间不足：保留安全线后不到 256 MiB";
    else m->can_enable = 1;
}
static cJSON *manage_json(void)
{
    static const char *const sources[] = {NULL, "service", "page"};
    cJSON *m = cJSON_CreateObject(); manage_state ms; manage_probe(&ms);
    if (own.source) cJSON_AddStringToObject(m, "source", sources[own.source]); else cJSON_AddNullToObject(m, "source");
    cJSON_AddBoolToObject(m, "canEnable", ms.can_enable); cJSON_AddBoolToObject(m, "canChangeQuota", ms.can_quota);
    cJSON_AddBoolToObject(m, "canStop", own.state == ST_READY && own.recording);
    cJSON_AddBoolToObject(m, "canResume", own.state == ST_READY && !own.recording);
    cJSON_AddBoolToObject(m, "canDelete", own.state == ST_READY);
    if (ms.reason) cJSON_AddStringToObject(m, "reason", ms.reason);
    unsigned current = 0;
    if (own.state == ST_READY) {
        hs_stats st; hs_get_stats(own.store, &st); current = (unsigned)(st.quota_bytes >> 20);
        cJSON_AddNumberToObject(m, "quotaMb", current); cJSON_AddStringToObject(m, "quotaSource", own.quota_page ? "page" : "service");
    }
    cJSON_AddNumberToObject(m, "fsFreeBytes", (double)ms.free_b); cJSON_AddNumberToObject(m, "fsSizeBytes", (double)ms.size_b);
    cJSON_AddNumberToObject(m, "minFreePct", ms.min_free);
    if (!ms.can_enable && !ms.can_quota) return m;
    cJSON_AddNumberToObject(m, "minQuotaMb", QUOTA_MIN_MB); cJSON_AddNumberToObject(m, "maxQuotaMb", ms.max_mb);
    unsigned options[8]; size_t n = 0, presets = sizeof(quota_presets) / sizeof(*quota_presets);
    for (size_t i = 0; i < presets; i++) if (quota_presets[i] <= ms.max_mb) options[n++] = quota_presets[i];
    if (!n) options[n++] = ms.max_mb;
    if (current && current <= ms.max_mb) {   /* the current quota is always one of the choices */
        size_t k = 0;
        while (k < n && options[k] < current) k++;
        if (k == n || options[k] != current) { memmove(options + k + 1, options + k, (n - k) * sizeof(*options)); options[k] = current; n++; }
    }
    unsigned suggested = options[0], half = ms.max_mb / 2 > 512 ? ms.max_mb / 2 : 512;
    for (size_t i = 0; i < n; i++) if (options[i] <= half) suggested = options[i];
    cJSON *list = cJSON_AddArrayToObject(m, "quotaOptionsMb");
    for (size_t i = 0; i < n; i++) cJSON_AddItemToArray(list, cJSON_CreateNumber(options[i]));
    if (ms.can_enable) cJSON_AddNumberToObject(m, "suggestedQuotaMb", suggested);
    hs_load groups[LOAD_SLOTS]; unsigned points; double rate; size_t ng = load_groups(groups, LOAD_SLOTS, &points, &rate);
    cJSON *load = cJSON_AddObjectToObject(m, "load");
    cJSON_AddNumberToObject(load, "sources", (double)ng); cJSON_AddNumberToObject(load, "points", points);
    cJSON_AddNumberToObject(load, "samplesPerSecond", round1(rate));
    if (!ng) { cJSON_AddNullToObject(m, "estimates"); return m; }
    cJSON *est = cJSON_AddArrayToObject(m, "estimates");
    for (size_t i = 0; i < n; i++) {   /* steady state once every summary share is full (docs/91 §9) */
        hs_admission_in a; hs_admission_out o; hs_admission_defaults(&a);
        a.groups = groups; a.ngroups = ng; a.quota_bytes = (uint64_t)options[i] << 20; hs_admission(&a, &o);
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "quotaMb", options[i]); cJSON_AddNumberToObject(e, "rawDays", round1(o.raw_days));
        cJSON_AddNumberToObject(e, "m1Days", round1(o.m1_days)); cJSON_AddNumberToObject(e, "m10Days", round1(o.m10_days));
        cJSON_AddNumberToObject(e, "h1Days", round1(o.h1_days)); cJSON_AddItemToArray(est, e);
    }
    return m;
}
static cJSON *estimate_json(const hs_load *groups, size_t ng, uint64_t quota_bytes)
{
    cJSON *e = cJSON_CreateObject();
    hs_admission_in a; hs_admission_out o; hs_admission_defaults(&a);
    a.groups = groups; a.ngroups = ng; a.quota_bytes = quota_bytes;
    if (ng) hs_admission(&a, &o); else memset(&o, 0, sizeof(o));
    cJSON_AddNumberToObject(e, "bytesPerDay", round1(o.raw_bytes_per_day + o.s10_bytes_per_day + o.m1_bytes_per_day + o.m10_bytes_per_day + o.top_bytes_per_day));
    if (ng) {
        cJSON_AddNumberToObject(e, "rawDays", round1(o.raw_days)); cJSON_AddNumberToObject(e, "m1Days", round1(o.m1_days));
        cJSON_AddNumberToObject(e, "m10Days", round1(o.m10_days)); cJSON_AddNumberToObject(e, "h1Days", round1(o.h1_days));
    }
    return e;
}
cJSON *history_estimate(unsigned devices, unsigned points, double samples_per_second)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ready", own.state == ST_READY);
    if (own.state != ST_READY) return o;
    hs_stats st; hs_get_stats(own.store, &st);
    hs_load groups[LOAD_SLOTS + 1]; unsigned now_points; double rate; size_t ng = load_groups(groups, LOAD_SLOTS, &now_points, &rate);
    cJSON_AddNumberToObject(o, "quotaMb", (double)(st.quota_bytes >> 20));
    cJSON_AddNumberToObject(o, "recordingPoints", now_points);
    cJSON_AddItemToObject(o, "before", estimate_json(groups, ng, st.quota_bytes));
    if (devices && points && samples_per_second > 0) groups[ng++] = (hs_load){devices * points, samples_per_second};
    cJSON_AddItemToObject(o, "after", estimate_json(groups, ng, st.quota_bytes));
    return o;
}
static int quota_arg(const cJSON *req, unsigned max_mb, unsigned *mb, cJSON **out)
{
    long long v;
    if (jint(req, "quotaMb", QUOTA_MIN_MB, max_mb, -1, &v) || v < 0) FAIL(400, "invalid", "配额超出可用范围");
    *mb = (unsigned)v; return 0;
}
/* {quotaMb}: creates <home>/store (0700), records the choice and starts recording at once. */
static int api_enable(const cJSON *req, cJSON **out)
{
    if (own.state != ST_DISABLED) FAIL(409, "enabled", own.state == ST_READY ? "设备历史已启用" : "设备历史存储不可用，不能在页面启用");
    manage_state ms; manage_probe(&ms); unsigned mb;
    if (!ms.can_enable) FAIL(409, "cannot_enable", ms.reason ? ms.reason : "不能在页面启用设备历史");
    int r = quota_arg(req, ms.max_mb, &mb, out);
    if (r) return r;
    const char *home = history_home(); char store[300];
    if (snprintf(store, sizeof(store), "%s/store", home) >= (int)sizeof(store)) FAIL(500, "io", "历史目录路径过长");
    if ((mkdir(home, 0700) && errno != EEXIST) || (mkdir(store, 0700) && errno != EEXIST)) {
        gw_log("设备历史目录创建失败：%s：%s", store, strerror(errno)); FAIL(500, "io", "无法创建历史目录");
    }
    manage_file mf = {mb, wall_ms(), 1};
    if (write_manage(store, &mf)) FAIL(500, "io", "无法保存历史设置");
    open_history(store, SRC_PAGE);
    if (own.state != ST_READY) FAIL(500, "unavailable", *own.error ? own.error : "设备历史存储不可用");
    gw_log("设备历史已在页面启用：%s，配额 %u MiB", store, mb);
    *out = status_json(); return 200;
}
/* {quotaMb}: kept in <root>/manage.json, so it also outlasts a service drop-in's value. A lower
 * quota than the current use removes the oldest history at once (docs/91 §9). */
static int api_quota(const cJSON *req, cJSON **out)
{
    manage_state ms; manage_probe(&ms); unsigned mb; manage_file mf;
    if (!ms.can_quota) FAIL(409, "cannot_change", "所在分区剩余空间不足，不能调整配额");
    int r = quota_arg(req, ms.max_mb, &mb, out);
    if (r) return r;
    read_manage(own.root, &mf); mf.quota_mb = mb;
    if (write_manage(own.root, &mf)) FAIL(500, "io", "无法保存历史设置");
    own.quota_page = 1; own.quota = (uint64_t)mb << 20;
    r = hs_set_quota(own.store, own.quota, wall_ms());
    if (r && r != HS_EFULL) gw_log("设备历史调整配额后清理失败（%d）：%s", r, hs_error(own.store));
    gw_log("设备历史配额已改为 %u MiB", mb);
    *out = status_json(); return 200;
}
/* Stop recording: new readings are no longer stored (nor their latest values); what is stored
 * stays readable and exportable and the space rules keep running. Survives restarts. */
static int api_stop(cJSON **out)
{
    if (!own.recording) FAIL(409, "stopped", "设备历史已停止记录");
    manage_file mf; read_manage(own.root, &mf); mf.recording = 0;
    if (write_manage(own.root, &mf)) FAIL(500, "io", "无法保存历史设置");
    history_accept(0); own.recording = 0;
    int more;   /* what was already queued is still stored */
    do {
        pthread_mutex_lock(&q.lock); more = q.head != NULL; pthread_mutex_unlock(&q.lock);
        own.next_tick = 0; history_owner_poll(gw_now_ms());
    } while (more);
    int r = hs_commit(own.store);
    if (r) gw_log("设备历史停止记录时提交失败（%d）：%s", r, hs_error(own.store));
    gw_log("设备历史已在页面停止记录，已有历史保留");
    *out = status_json(); return 200;
}
static int api_resume(cJSON **out)
{
    if (own.recording) FAIL(409, "recording", "设备历史正在记录");
    manage_file mf; read_manage(own.root, &mf); mf.recording = 1;
    if (write_manage(own.root, &mf)) FAIL(500, "io", "无法保存历史设置");
    own.recording = 1; history_accept(1);
    gw_log("设备历史已在页面继续记录");
    *out = status_json(); return 200;
}
/* {datasetId}: one device's history goes for good, with its exports. A source still acquiring
 * starts a new history at its next reading. */
static int api_delete(const cJSON *req, cJSON **out)
{
    const char *id = jtext(req, "datasetId"); hs_dataset_info d;
    if (!hex32(id) || hs_dataset_get(own.store, id, &d)) FAIL(404, "dataset_not_found", "设备历史不存在");
    for (int i = 0; i < EXPORT_KEEP; i++)
        if (ex[i].state != EX_FREE && !strcmp(ex[i].dataset, id)) { export_remove(&ex[i]); memset(&ex[i], 0, sizeof(ex[i])); }
    int r = hs_dataset_delete(own.store, id);
    if (r) { gw_log("设备历史删除失败（%d）：%s", r, hs_error(own.store)); FAIL(500, "io", "删除设备历史失败"); }
    for (size_t i = 0; i < own.nb;)   /* the next reading of the source binds a new dataset */
        if (!strcmp(own.b[i].dataset, id)) {
            own.cached_points -= own.b[i].n;
            free(own.b[i].points);
            own.b[i] = own.b[--own.nb];
        } else i++;
    gw_log("设备历史已在页面删除：%s（%s）", d.name, id);
    *out = cJSON_CreateObject(); cJSON_AddStringToObject(*out, "deleted", id); return 200;
}
