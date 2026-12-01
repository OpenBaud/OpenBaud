/* Dial-in administration (docs/94 §3.2–3.3, §5.4): the checks across devices on save, the paged
 * device query, batch import and port status. Only enabled devices take part in the checks: a
 * disabled device never registers, so it cannot collide. Included by plugins.c. */
typedef struct dgroup {
    struct dgroup *next;
    unsigned port, count;
    int reg_len, hb_len;
    unsigned char reg[DIALIN_REG_MAX], hb[DIALIN_HEARTBEAT_MAX], units[248];
    char first[64];
} dgroup;
typedef struct { unsigned port, devices; int reg_len; char first[64]; } dport;
typedef struct { unsigned port; char name[64]; } dservice;
typedef struct {
    dgroup *buckets[1024];
    dport *ports; dservice *services;   /* grown as needed: any number of ports and services */
    size_t nports, nservices, ports_cap, services_cap;
} dindex;
typedef struct { unsigned port, unit; int reg_len, hb_len; unsigned char reg[DIALIN_REG_MAX], hb[DIALIN_HEARTBEAT_MAX]; } dentry;

static const char *instance_protocol(const cJSON *in) { return js(field(find("plugins", js(in, "plugin")), "manifest"), "protocol"); }
static unsigned config_number(const cJSON *o, const char *key, unsigned fallback)
{
    const cJSON *v = field(o, key);
    return cJSON_IsNumber(v) && v->valuedouble >= 0 && v->valuedouble <= 65535 ? (unsigned)v->valuedouble : fallback;
}
static int dentry_of(const cJSON *config, dentry *e)
{
    const cJSON *ch = field(field(config, "channels"), "device");
    memset(e, 0, sizeof(*e));
    e->port = config_number(ch, "port", 0); e->unit = config_number(config, "unitId", 1);
    e->reg_len = dialin_bytes(js(ch, "registration"), e->reg, sizeof(e->reg));
    e->hb_len = field(ch, "heartbeat") ? dialin_bytes(js(ch, "heartbeat"), e->hb, sizeof(e->hb)) : 0;
    if (e->hb_len < 0) e->hb_len = 0;
    return e->reg_len > 0 && e->port;
}
static unsigned dhash(unsigned port, const unsigned char *reg, int len)
{
    uint32_t h = 2166136261u ^ port;
    for (int i = 0; i < len; i++) h = (h ^ reg[i]) * 16777619u;
    return h % 1024;
}
static dgroup *dindex_group(dindex *x, const dentry *e)
{
    for (dgroup *g = x->buckets[dhash(e->port, e->reg, e->reg_len)]; g; g = g->next)
        if (g->port == e->port && g->reg_len == e->reg_len && !memcmp(g->reg, e->reg, (size_t)e->reg_len)) return g;
    return NULL;
}
static void dindex_free(dindex *x)
{
    if (!x) return;
    for (unsigned i = 0; i < 1024; i++) while (x->buckets[i]) { dgroup *g = x->buckets[i]; x->buckets[i] = g->next; free(g); }
    free(x->ports); free(x->services); free(x);
}
static void dindex_add(dindex *x, const dentry *e, const char *name)
{
    size_t i = 0;
    while (i < x->nports && x->ports[i].port != e->port) i++;
    if (i == x->nports && i == x->ports_cap) {
        size_t more = x->ports_cap ? x->ports_cap * 2 : 16; dport *grown = realloc(x->ports, more * sizeof(*grown));
        if (grown) { x->ports = grown; x->ports_cap = more; }
    }
    if (i == x->nports && i < x->ports_cap) {
        x->ports[i].port = e->port; x->ports[i].reg_len = e->reg_len; x->ports[i].devices = 0;
        snprintf(x->ports[i].first, sizeof(x->ports[i].first), "%s", name); x->nports++;
    }
    if (i < x->nports) x->ports[i].devices++;
    dgroup *g = dindex_group(x, e);
    if (!g && (g = calloc(1, sizeof(*g)))) {
        unsigned h = dhash(e->port, e->reg, e->reg_len);
        g->port = e->port; g->reg_len = e->reg_len; memcpy(g->reg, e->reg, (size_t)e->reg_len);
        g->hb_len = e->hb_len; memcpy(g->hb, e->hb, (size_t)e->hb_len);
        snprintf(g->first, sizeof(g->first), "%s", name);
        g->next = x->buckets[h]; x->buckets[h] = g;
    }
    if (g) { g->count++; if (e->unit < 248) g->units[e->unit] = 1; }
}
static void dindex_service(dindex *x, unsigned port, const char *name)
{
    if (!port) return;
    if (x->nservices == x->services_cap) {
        size_t more = x->services_cap ? x->services_cap * 2 : 8; dservice *grown = realloc(x->services, more * sizeof(*grown));
        if (!grown) return;
        x->services = grown; x->services_cap = more;
    }
    x->services[x->nservices].port = port;
    snprintf(x->services[x->nservices++].name, sizeof(x->services[0].name), "%s", name);
}
/* Every enabled device but `skip`: dial-in devices by port and packet, and the ports of listening services. */
static dindex *dindex_build(const char *skip)
{
    dindex *x = calloc(1, sizeof(*x));
    const cJSON *in;
    if (!x) return NULL;
    cJSON_ArrayForEach(in, field(state, "instances")) {
        if (!cJSON_IsTrue(field(in, "enabled")) || (skip && !strcmp(js(in, "id"), skip))) continue;
        const char *protocol = instance_protocol(in);
        dentry e;
        if (!strcmp(protocol, "modbus-dialin") && dentry_of(field(in, "config"), &e)) dindex_add(x, &e, js(in, "name"));
        else if (!strcmp(protocol, "modbus-tcp-server") || !strcmp(protocol, "mqtt-broker")) dindex_service(x, config_number(field(in, "config"), "port", 0), js(in, "name"));
    }
    return x;
}
static int dindex_check(const dindex *x, const dentry *e, char *why, size_t size)
{
    if (e->port == 8080) { snprintf(why, size, "端口 8080 是网关网页使用的端口，请换一个"); return 0; }
    for (size_t i = 0; i < x->nservices; i++)
        if (x->services[i].port == e->port) { snprintf(why, size, "端口 %u 已被设备“%.60s”使用", e->port, x->services[i].name); return 0; }
    for (size_t i = 0; i < x->nports; i++)
        if (x->ports[i].port == e->port && x->ports[i].reg_len != e->reg_len) {
            snprintf(why, size, "端口 %u 的注册包固定为 %d 字节（已有 %u 台设备，例如“%.60s”），这台是 %d 字节",
                     e->port, x->ports[i].reg_len, x->ports[i].devices, x->ports[i].first, e->reg_len);
            return 0;
        }
    const dgroup *g = dindex_group((dindex *)x, e);
    if (!g) return 1;
    if (e->unit < 248 && g->units[e->unit]) { snprintf(why, size, "注册包和站号都与设备“%.60s”所在的 DTU 重复", g->first); return 0; }
    if (g->hb_len != e->hb_len || memcmp(g->hb, e->hb, (size_t)e->hb_len)) {
        snprintf(why, size, "同一注册包（同一台 DTU）的设备心跳包必须一致，与设备“%.60s”不同", g->first); return 0;
    }
    if (g->count >= DIALIN_GROUP_MAX) { snprintf(why, size, "同一注册包（同一台 DTU）最多 %d 台设备", DIALIN_GROUP_MAX); return 0; }
    if (e->hb_len && e->hb[0] < 248 && g->units[e->hb[0]]) { snprintf(why, size, "心跳包的第一个字节不能等于同一台 DTU 上的任一站号"); return 0; }
    return 1;
}
/* instance.save / instance.start of an enabled dial-in device, and services that listen on a port. */
static int dialin_save_valid(const char *self, const char *protocol, const cJSON *config, char *why, size_t size)
{
    int dialin = !strcmp(protocol, "modbus-dialin"), service = !strcmp(protocol, "modbus-tcp-server") || !strcmp(protocol, "mqtt-broker");
    if (!dialin && !service) return 1;
    dindex *x = dindex_build(self);
    if (!x) { snprintf(why, size, "内存不足，请重试"); return 0; }
    int valid = 1;
    if (dialin) {
        dentry e;
        valid = dentry_of(config, &e) && dindex_check(x, &e, why, size);
        if (!valid && !*why) snprintf(why, size, "注册包或端口无效");
    } else {
        unsigned port = config_number(config, "port", 0);
        for (size_t i = 0; i < x->nports && valid; i++)
            if (x->ports[i].port == port) { snprintf(why, size, "端口 %u 已被设备连入使用（例如“%.60s”）", port, x->ports[i].first); valid = 0; }
    }
    dindex_free(x);
    return valid;
}

/* ---- the paged device query ------------------------------------------------------------------ */
static int runtime_order(const void *a, const void *b)
{ return strcmp(js(*(const cJSON *const *)a, "id"), js(*(const cJSON *const *)b, "id")); }
static int runtime_find(const void *id, const void *row) { return strcmp((const char *)id, js(*(const cJSON *const *)row, "id")); }
static const char *device_state(const cJSON *in, const cJSON *run)
{
    if (!cJSON_IsTrue(field(in, "enabled"))) return "disabled";
    const char *connection = js(field(field(run, "data"), "connection"), "state");
    if (*connection) return connection;
    if (!strcmp(instance_protocol(in), "modbus-dialin")) return "never";   /* started, no connection news yet */
    return run && !strcmp(js(run, "phase"), "running") ? "online" : "offline";
}
static int contains(const char *haystack, const char *needle)
{
    for (; *haystack; haystack++) {
        size_t i = 0;
        while (needle[i] && haystack[i] && tolower((unsigned char)haystack[i]) == tolower((unsigned char)needle[i])) i++;
        if (!needle[i]) return 1;
    }
    return !*needle;
}
static int instances_query(const cJSON *req, cJSON **out)
{
    const char *plugin = js(req, "plugin"), *protocol = js(req, "protocol"), *q = js(req, "q"), *wanted = js(req, "state");
    unsigned port = config_number(req, "port", 0);
    const cJSON *limit_field = field(req, "limit"), *offset_field = field(req, "offset");
    int limit = cJSON_IsNumber(limit_field) ? (int)limit_field->valuedouble : 50, offset = cJSON_IsNumber(offset_field) ? (int)offset_field->valuedouble : 0;
    if (limit < 1 || limit > 200 || offset < 0 || strlen(q) > 120) return error(out, 400, "查询参数无效");
    cJSON *runtime = plugin_runtime_select(NULL), *run;
    size_t count = (size_t)cJSON_GetArraySize(runtime), n = 0;
    const cJSON **sorted = calloc(count ? count : 1, sizeof(*sorted));
    if (!sorted) { cJSON_Delete(runtime); return error(out, 503, "内存不足"); }
    cJSON_ArrayForEach(run, runtime) sorted[n++] = run;
    qsort(sorted, n, sizeof(*sorted), runtime_order);
    *out = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(*out, "rows"), *counts = cJSON_AddObjectToObject(*out, "counts");
    unsigned totals[5] = {0}, matched = 0;
    static const char *const states[] = {"online", "offline", "never", "disabled"};
    const cJSON *in;
    cJSON_ArrayForEach(in, field(state, "instances")) {
        if (*plugin && strcmp(js(in, "plugin"), plugin)) continue;
        if (*protocol && strcmp(instance_protocol(in), protocol)) continue;
        const cJSON *config = field(in, "config"), *ch = field(field(config, "channels"), "device");
        if (port && config_number(ch, "port", 0) != port) continue;
        char unit[16];
        snprintf(unit, sizeof(unit), "%u", config_number(config, "unitId", 0));
        if (*q && !contains(js(in, "name"), q) && !contains(js(ch, "registration"), q) && strcmp(unit, q)) continue;
        const cJSON **hit = n ? bsearch(js(in, "id"), sorted, n, sizeof(*sorted), runtime_find) : NULL;
        const cJSON *found = hit ? *hit : NULL;
        const char *now_state = device_state(in, found);
        totals[0]++;
        for (unsigned i = 0; i < 4; i++) if (!strcmp(now_state, states[i])) totals[i + 1]++;
        if (*wanted && strcmp(wanted, now_state)) continue;
        if (matched++ < (unsigned)offset || cJSON_GetArraySize(rows) >= limit) continue;
        const cJSON *connection = field(field(found, "data"), "connection");
        cJSON *row = cJSON_CreateObject();
        text(row, "id", js(in, "id")); text(row, "name", js(in, "name")); text(row, "plugin", js(in, "plugin"));
        flag(row, "enabled", cJSON_IsTrue(field(in, "enabled"))); flag(row, "history", !cJSON_IsFalse(field(in, "history")));
        cJSON_AddNumberToObject(row, "unitId", config_number(config, "unitId", 0));
        cJSON_AddNumberToObject(row, "port", config_number(ch, "port", 0));
        text(row, "registration", js(ch, "registration")); text(row, "heartbeat", js(ch, "heartbeat"));
        text(row, "state", now_state); text(row, "peer", js(connection, "peer"));
        cJSON_AddNumberToObject(row, "sinceMs", cJSON_GetNumberValue(field(connection, "sinceMs")) > 0 ? cJSON_GetNumberValue(field(connection, "sinceMs")) : 0);
        cJSON_AddNumberToObject(row, "publishedAt", cJSON_GetNumberValue(field(found, "publishedAt")) > 0 ? cJSON_GetNumberValue(field(found, "publishedAt")) : 0);
        double data_ms = cJSON_GetNumberValue(field(connection, "dataMs"));   /* dial-in: the last reading received */
        cJSON_AddNumberToObject(row, "lastDataMs", connection ? (data_ms > 0 ? data_ms : 0) : cJSON_GetNumberValue(field(row, "publishedAt")) * 1000);
        text(row, "phase", js(found, "phase")); text(row, "error", js(found, "error"));
        cJSON_AddItemToArray(rows, row);
    }
    cJSON_AddNumberToObject(counts, "all", totals[0]);
    for (unsigned i = 0; i < 4; i++) cJSON_AddNumberToObject(counts, states[i], totals[i + 1]);
    cJSON_AddNumberToObject(*out, "total", matched);
    cJSON_AddNumberToObject(*out, "offset", offset);
    free(sorted); cJSON_Delete(runtime);
    return 0;
}

/* ---- batch import ------------------------------------------------------------------------------ */
static void import_error(cJSON *errors, int row, const char *message)
{
    if (cJSON_GetArraySize(errors) >= 50) return;
    cJSON *e = cJSON_CreateObject();
    cJSON_AddNumberToObject(e, "row", row); text(e, "message", message);
    cJSON_AddItemToArray(errors, e);
}
/* Rows into {name, enabled, config}; every row is checked against the devices already enabled and the
 * rows before it. Row numbers in errors count on from offset, so the parts of a batch number as one file. */
static int import_check(const cJSON *manifest, const cJSON *defaults, const cJSON *rows, dindex *x, int offset, cJSON *items, cJSON *errors)
{
    const cJSON *row;
    int failures = 0, index = offset;
    cJSON_ArrayForEach(row, rows) {
        index++;
        char why[192] = "";
        const char *name = js(row, "name");
        int enabled = !cJSON_IsFalse(field(row, "enabled"));
        cJSON *config = cJSON_CreateObject(), *channels = cJSON_AddObjectToObject(config, "channels"), *device = cJSON_AddObjectToObject(channels, "device");
        cJSON_AddNumberToObject(config, "unitId", cJSON_IsNumber(field(row, "unitId")) ? field(row, "unitId")->valuedouble : 1);
        cJSON_AddNumberToObject(config, "pollInterval", cJSON_IsNumber(field(defaults, "pollInterval")) ? field(defaults, "pollInterval")->valuedouble : 10);
        cJSON_AddNumberToObject(config, "timeoutMs", cJSON_IsNumber(field(defaults, "timeoutMs")) ? field(defaults, "timeoutMs")->valuedouble : 3000);
        text(device, "transport", "dialin");
        cJSON_AddNumberToObject(device, "port", cJSON_IsNumber(field(defaults, "port")) ? field(defaults, "port")->valuedouble : 1502);
        text(device, "registration", js(row, "registration"));
        if (*js(row, "heartbeat")) text(device, "heartbeat", js(row, "heartbeat"));
        dentry e;
        if (!*name || strlen(name) > 160) snprintf(why, sizeof(why), "名称不能为空，最长 160 字节");
        else if (!protocol_schema_valid(manifest, field(manifest, "configSchema"), config) || !plugin_native_config(manifest, config, why, sizeof(why))) { if (!*why) snprintf(why, sizeof(why), "设置不符合要求"); }
        else if (enabled && (!dentry_of(config, &e) || !dindex_check(x, &e, why, sizeof(why)))) { if (!*why) snprintf(why, sizeof(why), "注册包或端口无效"); }
        else if (enabled) dindex_add(x, &e, name);
        if (*why) { failures++; import_error(errors, index, why); cJSON_Delete(config); continue; }
        cJSON *item = cJSON_CreateObject();
        text(item, "name", name); flag(item, "enabled", enabled); put(item, "config", config);
        cJSON_AddItemToArray(items, item);
    }
    return failures;
}
/* One save for the whole batch, then the enabled devices start. */
static int import_commit(const char *plugin, const cJSON *items, cJSON **out)
{
    cJSON *created = cJSON_CreateArray();
    const cJSON *item, *id;
    cJSON_ArrayForEach(item, items) {
        char ident[33];
        if (pf_id(ident)) break;
        cJSON *in = cJSON_CreateObject();
        text(in, "id", ident); text(in, "plugin", plugin); text(in, "name", js(item, "name"));
        put(in, "config", cJSON_Duplicate(field(item, "config"), 1));
        flag(in, "enabled", cJSON_IsTrue(field(item, "enabled")));
        flag(in, "history", 0);   /* new devices record only once switched on (docs/91 §8.1) */
        cJSON_AddItemToArray(field(state, "instances"), in);
        cJSON_AddItemToArray(created, cJSON_CreateString(ident));
    }
    if (cJSON_GetArraySize(created) != cJSON_GetArraySize(items) || save()) {   /* nothing was started: take the batch back out */
        cJSON_ArrayForEach(id, created) cJSON_Delete(cJSON_DetachItemViaPointer(field(state, "instances"), find("instances", id->valuestring)));
        cJSON_Delete(created);
        return error(out, 503, "设备配置保存失败");
    }
    unsigned started = 0, failed = 0;
    size_t count = 0;
    cJSON **start = calloc((size_t)cJSON_GetArraySize(created) + 1, sizeof(*start));
    if (start) {
        cJSON_ArrayForEach(id, created) { cJSON *in = find("instances", id->valuestring); if (cJSON_IsTrue(field(in, "enabled"))) start[count++] = in; }
        started = instances_start_many(start, count, &failed);
        free(start);
    }
    *out = cJSON_CreateObject();
    cJSON_AddNumberToObject(*out, "created", cJSON_GetArraySize(created));
    cJSON_AddNumberToObject(*out, "started", started);
    cJSON_AddNumberToObject(*out, "failed", failed);
    put(*out, "ids", created);
    httpd_broadcast("plugins_changed", "{}");
    return 0;
}
static int import_failed(cJSON **out, int failures, cJSON *errors)
{
    *out = cJSON_CreateObject();
    char why[96];
    snprintf(why, sizeof(why), "有 %d 行不能导入，整批未导入", failures);
    text(*out, "error", why); cJSON_AddNumberToObject(*out, "errorCount", failures); put(*out, "errors", errors);
    return 400;
}
static int import_capacity(int adding, cJSON **out)
{
    int existing = cJSON_GetArraySize(field(state, "instances"));
    if (existing + adding <= (int)plugin_instance_limit()) return 0;
    char why[160];
    snprintf(why, sizeof(why), "超出设备上限：已有 %d 台，上限 %u 台，本次最多还能导入 %d 台", existing, plugin_instance_limit(), (int)plugin_instance_limit() - existing);
    return error(out, 429, why);
}
/* A request body is at most 64 KiB, so a large file comes as parts of one batch: each part is checked and
 * staged, and only a commit after every part arrived clean creates anything. One batch at a time; a batch
 * left alone for 10 minutes is dropped. */
static struct { char id[48], plugin[65]; int parts, next, failures, total; long long at; dindex *index; cJSON *items, *defaults; } staged;
static void staged_clear(void)
{
    dindex_free(staged.index); cJSON_Delete(staged.items); cJSON_Delete(staged.defaults);
    memset(&staged, 0, sizeof(staged));
}
static int import_part(const char *plugin, const cJSON *manifest, const cJSON *defaults, const cJSON *rows, const cJSON *batch, cJSON **out)
{
    const cJSON *part = field(batch, "part"), *parts = field(batch, "parts");
    int n = cJSON_IsNumber(part) ? (int)part->valuedouble : -1, total = cJSON_IsNumber(parts) ? (int)parts->valuedouble : 0, count = cJSON_GetArraySize(rows);
    size_t idlen = strlen(js(batch, "id"));
    if (idlen < 8 || idlen >= sizeof(staged.id) || total < 2 || total > 100 || n < 0 || n >= total) return error(out, 400, "导入分段参数无效");
    if (n == 0) {
        staged_clear();
        snprintf(staged.id, sizeof(staged.id), "%s", js(batch, "id")); snprintf(staged.plugin, sizeof(staged.plugin), "%s", plugin);
        staged.parts = total; staged.items = cJSON_CreateArray(); staged.defaults = cJSON_Duplicate(defaults, 1);
        if (!(staged.index = dindex_build(NULL))) { staged_clear(); return error(out, 503, "内存不足，请重试"); }
    } else if (strcmp(staged.id, js(batch, "id")) || strcmp(staged.plugin, plugin) || staged.next != n || staged.parts != total)
        return error(out, 409, "导入分段顺序不对或已过期，请重新导入");
    int code = import_capacity(staged.total + count, out);
    if (code) { staged_clear(); return code; }
    cJSON *errors = cJSON_CreateArray();
    int failures = import_check(manifest, staged.defaults, rows, staged.index, staged.total, staged.items, errors);
    staged.total += count; staged.next++; staged.failures += failures; staged.at = gw_now_ms();
    if (failures) return import_failed(out, failures, errors);
    cJSON_Delete(errors);
    *out = cJSON_CreateObject(); flag(*out, "ok", 1); cJSON_AddNumberToObject(*out, "staged", staged.total);
    return 0;
}
static int instance_import(const cJSON *req, cJSON **out)
{
    const char *plugin = js(req, "plugin");
    cJSON *pkg = find("plugins", plugin);
    if (!pkg) return error(out, 404, "插件不存在");
    const cJSON *manifest = field(pkg, "manifest"), *defaults = field(req, "defaults"), *rows = field(req, "rows"), *batch = field(req, "batch");
    if (strcmp(js(manifest, "protocol"), "modbus-dialin")) return error(out, 400, "批量导入目前只支持 Modbus RTU over TCP");
    if (staged.at && gw_now_ms() - staged.at > 600000) staged_clear();
    if (cJSON_IsObject(batch) && cJSON_IsTrue(field(batch, "commit"))) {
        if (!*staged.id || strcmp(staged.id, js(batch, "id")) || strcmp(staged.plugin, plugin) || staged.next != staged.parts)
            return error(out, 409, "导入数据不完整或已过期，请重新导入");
        int code = staged.failures ? error(out, 409, "导入数据有错误，整批未导入") : import_capacity(cJSON_GetArraySize(staged.items), out);
        if (!code) code = import_commit(plugin, staged.items, out);
        staged_clear();
        return code;
    }
    int count = cJSON_GetArraySize(rows);
    if (!cJSON_IsArray(rows) || count < 1 || count > 5000) return error(out, 400, "每次导入 1–5000 台设备");
    if (cJSON_IsObject(batch)) return import_part(plugin, manifest, defaults, rows, batch, out);
    int code = import_capacity(count, out);
    if (code) return code;
    dindex *x = dindex_build(NULL);
    if (!x) return error(out, 503, "内存不足，请重试");
    cJSON *items = cJSON_CreateArray(), *errors = cJSON_CreateArray();
    int failures = import_check(manifest, defaults, rows, x, 0, items, errors);
    dindex_free(x);
    if (failures) { cJSON_Delete(items); return import_failed(out, failures, errors); }
    cJSON_Delete(errors);
    if (cJSON_IsTrue(field(req, "dryRun"))) {
        cJSON_Delete(items);
        *out = cJSON_CreateObject(); flag(*out, "ok", 1); cJSON_AddNumberToObject(*out, "count", count);
        return 0;
    }
    code = import_commit(plugin, items, out);
    cJSON_Delete(items);
    return code;
}
/* instances.history {plugin, ids? | q?, state?, enabled, dryRun?}: one model's devices, all of them or the
 * page's selection, switch history together. dryRun answers with the estimate (only a warning, never a refusal,
 * 2026-11-03); otherwise one save and one runtime command. */
static int instances_history(const cJSON *req, cJSON **out)
{
    const char *plugin = js(req, "plugin"), *q = js(req, "q"), *wanted = js(req, "state");
    const cJSON *ids = field(req, "ids"), *enabled = field(req, "enabled"), *in;
    cJSON *pkg = find("plugins", plugin);
    if (!pkg) return error(out, 404, "插件不存在");
    if (!cJSON_IsBool(enabled) || (ids && !cJSON_IsArray(ids)) || strlen(q) > 120) return error(out, 400, "批量记录历史的参数无效");
    int on = cJSON_IsTrue(enabled);
    cJSON *runtime = plugin_runtime_select(NULL), *run;
    size_t count = (size_t)cJSON_GetArraySize(runtime), n = 0;
    const cJSON **sorted = calloc(count ? count : 1, sizeof(*sorted));
    if (!sorted) { cJSON_Delete(runtime); return error(out, 503, "内存不足"); }
    cJSON_ArrayForEach(run, runtime) sorted[n++] = run;
    qsort(sorted, n, sizeof(*sorted), runtime_order);
    cJSON *chosen = cJSON_CreateArray();
    unsigned selected = 0, changing = 0; double rate = 0;
    cJSON_ArrayForEach(in, field(state, "instances")) {
        if (strcmp(js(in, "plugin"), plugin)) continue;
        if (ids) {
            const cJSON *id; int hit = 0;
            cJSON_ArrayForEach(id, ids) if (cJSON_IsString(id) && !strcmp(id->valuestring, js(in, "id"))) { hit = 1; break; }
            if (!hit) continue;
        } else {
            const cJSON *config = field(in, "config"), *ch = field(field(config, "channels"), "device");
            char unit[16]; snprintf(unit, sizeof(unit), "%u", config_number(config, "unitId", 0));
            if (*q && !contains(js(in, "name"), q) && !contains(js(ch, "registration"), q) && strcmp(unit, q)) continue;
            if (*wanted) {
                const cJSON **hit = n ? bsearch(js(in, "id"), sorted, n, sizeof(*sorted), runtime_find) : NULL;
                if (strcmp(wanted, device_state(in, hit ? *hit : NULL))) continue;
            }
        }
        selected++;
        int recording = !cJSON_IsFalse(field(in, "history"));
        if (recording == on) continue;
        changing++; cJSON_AddItemToArray(chosen, cJSON_CreateString(js(in, "id")));
        const cJSON *poll = field(field(in, "config"), "pollInterval");
        rate += cJSON_IsNumber(poll) && poll->valuedouble > 0 ? 1.0 / poll->valuedouble : 0.1;
    }
    free(sorted); cJSON_Delete(runtime);
    if (cJSON_IsTrue(field(req, "dryRun"))) {
        unsigned points = (unsigned)cJSON_GetArraySize(field(field(pkg, "manifest"), "points"));
        *out = cJSON_CreateObject();
        cJSON_AddNumberToObject(*out, "selected", selected); cJSON_AddNumberToObject(*out, "changing", changing);
        put(*out, "estimate", history_estimate(on ? changing : 0, points, changing ? rate / changing : 0));
        cJSON_Delete(chosen);
        return 0;
    }
    const cJSON *id;
    cJSON_ArrayForEach(id, chosen) flag(find("instances", id->valuestring), "history", on);
    if (changing && save()) {
        cJSON_ArrayForEach(id, chosen) flag(find("instances", id->valuestring), "history", !on);
        cJSON_Delete(chosen);
        return error(out, 503, "设备状态保存失败");
    }
    cJSON *request = cJSON_CreateObject(), *items = cJSON_AddArrayToObject(request, "items"), *result = NULL;
    cJSON_ArrayForEach(id, chosen) { cJSON *item = cJSON_CreateObject(); text(item, "id", id->valuestring); flag(item, "history", on); cJSON_AddItemToArray(items, item); }
    int code = changing ? plugin_runtime_request("history_batch", request, NULL, 0, &result) : 0;
    cJSON_Delete(request); cJSON_Delete(result); cJSON_Delete(chosen);
    *out = cJSON_CreateObject();
    cJSON_AddNumberToObject(*out, "selected", selected); cJSON_AddNumberToObject(*out, "changed", changing);
    if (code) text(*out, "warning", "已保存，正在运行的设备从重新启动后开始生效");
    if (changing) httpd_broadcast("plugins_changed", "{}");
    return 0;
}
static int dialin_status_action(const cJSON *req, cJSON **out)
{
    *out = cJSON_CreateObject();
    put(*out, "ports", dialin_status(config_number(req, "port", 0)));
    return 0;
}
/* The model's summary list (docs/93): a model with more than 50 devices is shown as a count and its
 * first 10 devices; the rest stay one instances.query away, so the context does not grow with the fleet. */
static int id_order(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }
static void summary_group(cJSON *o)
{
    cJSON *instances = field(o, "instances"), *runtime = field(o, "runtime"), *in, *next, *groups = NULL, *counts = cJSON_CreateObject();
    cJSON_ArrayForEach(in, instances) {
        cJSON *c = field(counts, js(in, "plugin"));
        if (c) cJSON_SetNumberValue(c, c->valuedouble + 1); else cJSON_AddNumberToObject(counts, js(in, "plugin"), 1);
    }
    size_t omitted_count = 0, cap = (size_t)cJSON_GetArraySize(instances);
    const char **omitted = calloc(cap ? cap : 1, sizeof(*omitted));
    cJSON *shown = cJSON_CreateObject();
    for (in = instances ? instances->child : NULL; in && omitted; in = next) {
        next = in->next;
        const cJSON *c = field(counts, js(in, "plugin"));
        if (!c || c->valuedouble <= 50) continue;
        cJSON *k = field(shown, js(in, "plugin"));
        if (!k) k = cJSON_AddNumberToObject(shown, js(in, "plugin"), 0);
        if (!k) break;
        if (k->valuedouble < 10) { cJSON_SetNumberValue(k, k->valuedouble + 1); continue; }
        if ((omitted[omitted_count] = strdup(js(in, "id")))) omitted_count++;
    }
    if (omitted_count) {
        qsort(omitted, omitted_count, sizeof(*omitted), id_order);
        cJSON *online = cJSON_CreateObject(), *row;
        cJSON_ArrayForEach(row, runtime) {
            const char *connection = js(field(field(row, "data"), "connection"), "state");
            if (!strcmp(connection, "online") || (!*connection && !strcmp(js(row, "phase"), "running"))) {
                const char *plugin = js(row, "plugin");
                cJSON *c = field(online, plugin);
                if (c) cJSON_SetNumberValue(c, c->valuedouble + 1); else cJSON_AddNumberToObject(online, plugin, 1);
            }
        }
        for (row = runtime ? runtime->child : NULL; row; row = next) {
            next = row->next;
            const char *id = js(row, "id");
            if (bsearch(&id, omitted, omitted_count, sizeof(*omitted), id_order)) cJSON_Delete(cJSON_DetachItemViaPointer(runtime, row));
        }
        groups = cJSON_CreateArray();
        cJSON *c;
        cJSON_ArrayForEach(c, counts) if (c->valuedouble > 50) {
            cJSON *g = cJSON_CreateObject();
            text(g, "plugin", c->string); cJSON_AddNumberToObject(g, "devices", c->valuedouble);
            cJSON_AddNumberToObject(g, "online", cJSON_GetNumberValue(field(online, c->string)) > 0 ? cJSON_GetNumberValue(field(online, c->string)) : 0);
            cJSON_AddNumberToObject(g, "shown", 10);
            text(g, "more", "{\"action\":\"instances.query\",\"plugin\":\"<plugin>\",\"q\":\"<name, packet or unit>\",\"state\":\"online|offline|never|disabled\"}");
            cJSON_AddItemToArray(groups, g);
        }
        cJSON_Delete(online);
        for (in = instances->child; in; in = next) {
            next = in->next;
            const char *id = js(in, "id");
            if (bsearch(&id, omitted, omitted_count, sizeof(*omitted), id_order)) cJSON_Delete(cJSON_DetachItemViaPointer(instances, in));
        }
        put(o, "instanceGroups", groups);
    }
    for (size_t i = 0; i < omitted_count; i++) free((char *)omitted[i]);
    free(omitted); cJSON_Delete(shown); cJSON_Delete(counts);
}
