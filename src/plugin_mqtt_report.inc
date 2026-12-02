/* MQTT northbound reports (docs/53), included by plugin_mqtt.c. Each report sends one device's points
 * as the user's own message template, on a period and optionally on change. Messages that cannot go
 * out (offline, or no room in flight) wait on disk and are resent oldest first after reconnecting,
 * while live messages keep going first; QoS 1 messages leave the disk only once acknowledged. */
#include "plugin_spool.h"
#include <limits.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define REPORTS 16u
#define REPORT_POINTS 128u
#define REPORT_TEMPLATE_MAX 4096u
#define LIVE_FLIGHT 32u     /* thousands of devices need a window, not 3 at a time (docs/94 §15) */
#define BACKLOG_FLIGHT PLUGIN_SPOOL_WINDOW  /* report and disk handout windows must agree */
#define RESEND_GAP_MS 50u   /* old messages go out in bursts of RESEND_BURST: at most 200 a second, in the room live messages leave */
#define RESEND_BURST 10u
#define MODEL_SLOT_MS 50u   /* a model rule wakes at most 20 times a second and sends everything due */
#define MODEL_SKIPPED 5u

typedef struct { double value; int state; } report_value;   /* state: 0 null, 1 number, 2 on/off */
typedef struct { char id[65]; report_value *last; int has_last; uint64_t due, checked, last_ms; } report_member;   /* one device of a model rule */
typedef struct {
    const cJSON *spec; report_value *last;
    uint64_t due, checked, last_ms, last_wall, sent, cached, failed;
    int has_last; char result[24], error[192];
    /* model rules: the model's running devices, refetched when instances come or go */
    plugin_model_device *devices; report_member *members; size_t member_count; uint64_t generation, listed_at, minute_at, minute_sent, per_minute;
    unsigned online; char skipped[MODEL_SKIPPED][161]; unsigned skipped_next; uint64_t peeked_at;
    char warning[192];   /* model rules: devices whose messages land on the same topic */
} report_state;
typedef struct { uint16_t packet; unsigned report; plugin_spool_message message; uint8_t *copy; } live_flight;
typedef struct { uint16_t packet; uint64_t sequence; unsigned live_report; } backlog_flight;
struct mqtt_reports {
    report_state items[REPORTS]; unsigned count;
    plugin_spool *spool; char dir[PATH_MAX]; uint64_t capacity, started, resend_at, resent; int spool_failed, drained;   /* drained: nothing left to resend */
    live_flight live[LIVE_FLIGHT]; unsigned live_count;
    backlog_flight backlog[BACKLOG_FLIGHT]; unsigned backlog_count;
    char gateway[65];
    uint8_t buffer[PLUGIN_SPOOL_MESSAGE_MAX];
};
static const char *const reserved[] = {"device", "gateway", "timestamp", "time"};
static int reserved_name(const char *s) { for (unsigned i = 0; i < 4; i++) if (!strcmp(s, reserved[i])) return (int)i + 1; return 0; }
static const char *const device_fields[] = {"deviceId", "registration", "unit"};
static int device_field(const char *s) { for (unsigned i = 0; i < 3; i++) if (!strcmp(s, device_fields[i])) return (int)i + 1; return 0; }
static const char *model_of(const cJSON *spec) { return text(spec, "model"); }
/* One device placeholder as text: ${device} the name, ${deviceId}, ${registration}, ${unit}. */
static const char *device_text(const plugin_model_device *d, int field, char *buf, size_t cap)
{
    if (field == 0) return d->name;
    if (field == 1) return d->id;
    if (field == 2) return d->registration;
    snprintf(buf, cap, "%u", d->unit); return buf;
}
static uint64_t wall_ms(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
/* JSON string content without the quotes: the template writes "${device}". */
static size_t escaped(const char *s, char *out, size_t cap)
{
    size_t used = 0;
    for (; *s; s++) {
        char piece[8]; unsigned char c = (unsigned char)*s; size_t n;
        if (c == '"' || c == '\\') n = (size_t)snprintf(piece, sizeof(piece), "\\%c", c);
        else if (c < 0x20) n = (size_t)snprintf(piece, sizeof(piece), "\\u%04x", c);
        else { piece[0] = (char)c; n = 1; }
        if (used + n >= cap) return SIZE_MAX;
        memcpy(out + used, piece, n); used += n;
    }
    return used;
}
/* A topic may carry ${gateway}, so one configuration serves several gateways; a model rule's topic also
 * ${device} ${deviceId} ${registration} ${unit}. With device NULL and as_filter set (control subscriptions)
 * each device placeholder must fill a whole level and becomes +. A device value containing / + # or empty
 * cannot name a topic level: 0. */
static int device_topic(const char *topic, const char *gateway, const plugin_model_device *device, int as_filter, char *out, size_t cap)
{
    size_t used = 0;
    for (const char *s = topic; *s;) {
        const char *piece = s; size_t n = 1; char buf[16];
        if (!strncmp(s, "${gateway}", 10)) { piece = gateway; n = strlen(gateway); s += 10; }
        else if (s[0] == '$' && s[1] == '{') {
            const char *end = strchr(s + 2, '}'); char name[24]; int field = -1;
            if (!end || end - s - 2 >= (long)sizeof(name)) return 0;
            memcpy(name, s + 2, (size_t)(end - s - 2)); name[end - s - 2] = 0;
            if (!strcmp(name, "device")) field = 0; else if (device_field(name)) field = device_field(name);
            if (field < 0 || (!device && !as_filter)) return 0;
            if (as_filter) {   /* the placeholder is a whole level */
                if ((s != topic && s[-1] != '/') || (end[1] && end[1] != '/')) return 0;
                piece = "+"; n = 1;
            } else {
                piece = device_text(device, field, buf, sizeof(buf)); n = strlen(piece);
                if (!n || strpbrk(piece, "/+#")) return 0;
            }
            s = end + 1;
        } else s++;
        if (used + n >= cap) return 0;
        memcpy(out + used, piece, n); used += n;
    }
    out[used] = 0; return used > 0 && used <= 256;
}
static int report_topic(const char *topic, const char *gateway, char *out, size_t cap) { return device_topic(topic, gateway, NULL, 0, out, cap); }
static int has_device_placeholder(const char *topic)
{ return strstr(topic, "${device}") || strstr(topic, "${deviceId}") || strstr(topic, "${registration}") || strstr(topic, "${unit}"); }
/* A model report's topic must tell devices apart: the id, the registration packet or the name (${unit} alone
 * repeats across DTUs). */
static int names_device(const char *topic)
{ return strstr(topic, "${device}") || strstr(topic, "${deviceId}") || strstr(topic, "${registration}"); }
typedef struct { char topic[300]; size_t device; } rendered_topic;
static int rendered_order(const void *a, const void *b) { return strcmp(((const rendered_topic *)a)->topic, ((const rendered_topic *)b)->topic); }
static int point_index(const cJSON *points, const char *name)
{ int i = 0; const cJSON *p; cJSON_ArrayForEach(p, points) { if (cJSON_IsString(p) && !strcmp(p->valuestring, name)) return i; i++; } return -1; }
/* The user's template with ${point}, ${device}, ${gateway}, ${timestamp} (ms) and ${time} (ISO 8601 UTC).
 * Points are JSON numbers, true/false, or null when there is no valid reading. 0 when invalid or too long. */
static size_t report_render(const cJSON *spec, const report_value *values, const char *gateway, const plugin_model_device *device, uint64_t wall, char *out, size_t cap)
{
    const char *s = text(spec, "template"); const cJSON *points = get(spec, "points"); size_t used = 0;
    for (; *s;) {
        char piece[64]; const char *chunk = s; size_t n = 1;
        if (s[0] == '$' && s[1] == '{') {
            const char *end = strchr(s + 2, '}'); char name[49];
            if (!end || end - s - 2 < 1 || end - s - 2 > 48) return 0;
            memcpy(name, s + 2, (size_t)(end - s - 2)); name[end - s - 2] = 0; s = end + 1;
            if (strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != strlen(name)) return 0;
            int r = reserved_name(name), i = r ? -1 : point_index(points, name), f = device && i < 0 ? device_field(name) : 0;
            if (r == 1 || r == 2 || f) {   /* strings go in escaped; the template supplies the quotes */
                char buf[16];
                n = escaped(f ? device_text(device, f, buf, sizeof(buf)) : r == 2 ? gateway : device ? device->name : text(spec, "name"), out + used, cap - used);
                if (n == SIZE_MAX) return 0;
                used += n; continue;
            }
            if (r == 3) n = (size_t)snprintf(piece, sizeof(piece), "%llu", (unsigned long long)wall);
            else if (r == 4) {
                time_t t = (time_t)(wall / 1000); struct tm tm; gmtime_r(&t, &tm);
                n = strftime(piece, sizeof(piece), "%Y-%m-%dT%H:%M:%S", &tm);
                n += (size_t)snprintf(piece + n, sizeof(piece) - n, ".%03uZ", (unsigned)(wall % 1000));
            } else if (i < 0) return 0;
            else if (values[i].state == 2) n = (size_t)snprintf(piece, sizeof(piece), "%s", values[i].value != 0 ? "true" : "false");
            else if (values[i].state == 1 && isfinite(values[i].value)) {
                n = (size_t)snprintf(piece, sizeof(piece), "%.15g", values[i].value);
                if (strtod(piece, NULL) != values[i].value) n = (size_t)snprintf(piece, sizeof(piece), "%.17g", values[i].value);
            } else n = (size_t)snprintf(piece, sizeof(piece), "null");
            chunk = piece;
        } else s++;
        if (used + n >= cap) return 0;
        memcpy(out + used, chunk, n); used += n;
    }
    out[used] = 0; return used;
}
/* A report in the device configuration; the sources themselves are checked on save (plugins.c). */
static int report_valid(const cJSON *r, char *error, size_t size)
{
    const cJSON *points = get(r, "points"), *p, *v; int count = cJSON_GetArraySize(points), i = 0;
    int model = *model_of(r) != 0;
    if (!cJSON_IsObject(r) || !pc_value_key(text(r, "key")) || strlen(text(r, "key")) > 48 || strlen(text(r, "name")) > 96 ||
        (model ? *text(r, "instanceId") || strlen(model_of(r)) > 64 : !*text(r, "instanceId") || strlen(text(r, "instanceId")) > 64))
        return fail(error, size, "每条上报须有英文标识、名称，以及一台设备或一个型号");
    if (!cJSON_IsArray(points) || count < 1 || count > (int)REPORT_POINTS) return fail(error, size, "每条上报须选择 1 至 128 个点位");
    cJSON_ArrayForEach(p, points) {
        if (!cJSON_IsString(p) || !pc_value_key(p->valuestring) || strlen(p->valuestring) > 48 || point_index(points, p->valuestring) != i++)
            return fail(error, size, "上报点位标识无效或重复");
        if (reserved_name(p->valuestring) || (model && device_field(p->valuestring)))
            return fail(error, size, "点位标识与内置占位符 device、deviceId、registration、unit、gateway、timestamp、time 重名，无法上报");
    }
    const char *topic = text(r, "topic"); char rendered[300];
    static const plugin_model_device sample_device = {.id="id0", .name="device", .registration="REG0001", .unit=1, .online=1};
    if (!cJSON_IsString(get(r, "topic")) || strlen(topic) > 256 || !device_topic(topic, "gw", model ? &sample_device : NULL, 0, rendered, sizeof(rendered)) || !pc_mqtt_topic(span(rendered), 0))
        return fail(error, size, model ? "上报主题须为不含 + 或 # 的具体主题，最长 256 字节；可以用 ${gateway} 和设备占位符" : "上报主题须为不含 + 或 # 的具体主题，最长 256 字节；可以用 ${gateway}");
    if (model && !names_device(topic)) return fail(error, size, "按型号上报的主题须能区分设备：带 ${deviceId}、${registration} 或 ${device}，例如 ${registration}/${unit}");
    if ((get(r, "qos") && !integer(r, "qos", 0, 1)) || ((v = get(r, "retain")) && !cJSON_IsBool(v)) || ((v = get(r, "enabled")) && !cJSON_IsBool(v)) ||
        ((v = get(r, "onChange")) && !cJSON_IsBool(v))) return fail(error, size, "上报的 QoS、保留消息或开关设置无效");
    if (!integer(r, "interval", 1, 86400)) return fail(error, size, "定时上报间隔须为 1 至 86400 秒");
    if ((v = get(r, "deadband")) && (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble < 0)) return fail(error, size, "变化死区须为不小于 0 的数字");
    const char *t = text(r, "template");
    if (!cJSON_IsString(get(r, "template")) || !*t || strlen(t) > REPORT_TEMPLATE_MAX) return fail(error, size, "请填写消息模板，最长 4096 字节");
    report_value sample[REPORT_POINTS]; char *out = malloc(PAYLOAD_MAX + 1);
    for (unsigned k = 0; k < REPORT_POINTS; k++) sample[k] = (report_value){1, 1};
    size_t n = out ? report_render(r, sample, "gw", model ? &sample_device : NULL, (uint64_t)1700000000000ULL, out, PAYLOAD_MAX + 1) : 0;
    int valid = n > 0;
    const char *s = out; while (valid && isspace((unsigned char)*s)) s++;
    if (valid && (*s == '{' || *s == '[')) {   /* JSON stays JSON with any reading, including null */
        const char *end = NULL; cJSON *json = cJSON_ParseWithLengthOpts(out, n, &end, 0);
        while (json && end < out + n && isspace((unsigned char)*end)) end++;
        valid = json && end == out + n; cJSON_Delete(json);
    }
    free(out);
    return valid ? 1 : fail(error, size, model ? "消息模板无效：占位符只能是所选点位和 device、deviceId、registration、unit、gateway、timestamp、time；以 { 或 [ 开头时须是有效 JSON；代入后最长 8 KiB" :
                                               "消息模板无效：占位符只能是所选点位和 device、gateway、timestamp、time；以 { 或 [ 开头时须是有效 JSON；代入后最长 8 KiB");
}
static int reports_valid(const cJSON *config, char *error, size_t size)
{
    const cJSON *list = get(config, "reports"), *r; int i = 0;
    if (get(config, "spoolMb") && !integer(config, "spoolMb", 8, 1024)) return fail(error, size, "断线缓存须为 8 至 1024 MB");
    if (!list) return 1;
    if (!cJSON_IsArray(list) || cJSON_GetArraySize(list) > (int)REPORTS) return fail(error, size, "每台设备最多 16 条上报");
    cJSON_ArrayForEach(r, list) {
        if (!report_valid(r, error, size)) return 0;
        const cJSON *o; int j = 0;
        cJSON_ArrayForEach(o, list) { if (j++ < i && !strcmp(text(o, "key"), text(r, "key"))) return fail(error, size, "上报标识不能重复"); }
        i++;
    }
    return 1;
}
static void reports_free(mqtt_reports *R);
static mqtt_reports *reports_new(const cJSON *config, const char *id, int trial)
{
    const cJSON *list = get(config, "reports"), *r;
    if (trial || !cJSON_GetArraySize(list)) return NULL;
    mqtt_reports *R = calloc(1, sizeof(*R));
    if (!R) return NULL;
    cJSON_ArrayForEach(r, list) {
        if (R->count >= REPORTS) break;
        report_state *s = &R->items[R->count++]; s->spec = r;
        if (!(s->last = calloc(REPORT_POINTS, sizeof(*s->last)))) { reports_free(R); return NULL; }   /* the device does not start */
    }
    const char *home = getenv("GW_PLUGIN_HOME");
    snprintf(R->dir, sizeof(R->dir), "%s/spool/%s", home && *home ? home : "/usr/local/gw-agent/plugins", id);
    R->capacity = (uint64_t)number(config, "spoolMb", 64) << 20; R->started = (uint64_t)gw_now_ms();
    if (gethostname(R->gateway, sizeof(R->gateway) - 1)) strcpy(R->gateway, "gateway");
    struct stat st;   /* messages left from before a restart or power cut go out once online */
    if (!stat(R->dir, &st) && S_ISDIR(st.st_mode)) {
        R->spool = plugin_spool_open(R->dir, R->capacity);
        if (!R->spool) { reports_free(R); return NULL; }
    }
    return R;
}
static void reports_free(mqtt_reports *R)
{
    if (!R) return;
    for (unsigned i = 0; i < R->live_count; i++) free(R->live[i].copy);
    for (unsigned i = 0; i < R->count; i++) {
        report_state *r = &R->items[i];
        for (size_t k = 0; k < r->member_count; k++) free(r->members[k].last);
        free(r->members); free(r->devices); free(r->last);
    }
    plugin_spool_close_async(R->spool); free(R);
}
static int lookup_from(plugin_mqtt *n, const report_state *r, const char *source, report_value *values)   /* number of valid readings */
{
    const cJSON *p; unsigned i = 0; int valid = 0;
    cJSON_ArrayForEach(p, get(r->spec, "points")) {
        pc_value v; values[i] = (report_value){0, 0};
        if (n->io.value_lookup && n->io.value_lookup(n->owner, source, p->valuestring, 0, &v) &&
            (v.quality == PC_VALUE_GOOD || v.quality == PC_VALUE_UNCERTAIN) && isfinite(v.value)) {
            values[i] = (report_value){v.value, v.type == PC_VALUE_BOOL ? 2 : 1}; valid++;
        }
        i++;
    }
    return valid;
}
static int lookup(plugin_mqtt *n, const report_state *r, report_value *values) { return lookup_from(n, r, text(r->spec, "instanceId"), values); }
static int changed_from(const report_state *r, const report_value *last, int has_last, const report_value *values)
{
    double deadband = real(r->spec, "deadband", 0); int count = cJSON_GetArraySize(get(r->spec, "points"));
    if (!has_last) return 1;
    for (int i = 0; i < count; i++) {
        const report_value *a = &last[i], *b = &values[i];
        if (a->state != b->state) return 1;
        if (b->state == 2 ? (a->value != 0) != (b->value != 0) : b->state == 1 && fabs(b->value - a->value) > deadband) return 1;
    }
    return 0;
}
static int changed(const report_state *r, const report_value *values) { return changed_from(r, r->last, r->has_last, values); }
static int spool_put(plugin_mqtt *n, const plugin_spool_message *m, report_state *r)
{
    mqtt_reports *R = n->reports;
    if (!R->spool && !(R->spool = plugin_spool_open(R->dir, R->capacity))) {
        R->spool_failed = 1; if (r) snprintf(r->error, sizeof(r->error), "断线缓存目录无法打开"); return 0;
    }
    int kept = plugin_spool_append(R->spool, m, (uint64_t)gw_now_ms());
    if (kept == 1) R->drained = 0;
    if (kept != 1 && r) snprintf(r->error, sizeof(r->error), "%s", kept < 0 ? "断线缓存写入失败" : "磁盘剩余空间不足 10%，消息没有缓存");
    if (kept == 1 && r) r->error[0] = 0;
    return kept == 1;
}
/* At most one live retained publication per topic is outstanding outside the
 * spool. When a newer snapshot arrives, give the older one a FIFO position first.
 * Its original PUBACK can commit that position without republishing it. */
static int retained_to_spool(plugin_mqtt *n,const plugin_spool_message *next)
{
    mqtt_reports *R=n->reports;
    for(unsigned i=0;i<R->live_count;i++) {
        live_flight *flight=&R->live[i];
        if(!flight->message.retain||flight->message.topic_size!=next->topic_size||
           memcmp(flight->message.topic,next->topic,next->topic_size)) continue;
        int at_tail=!plugin_spool_waiting(R->spool)&&R->backlog_count<BACKLOG_FLIGHT;
        report_state *r=&R->items[flight->report];
        if(!spool_put(n,&flight->message,r)) return -1;
        plugin_spool_message stored;
        uint64_t sequence;
        if(at_tail&&plugin_spool_next(R->spool,&stored,&sequence,R->buffer,sizeof(R->buffer)))
            R->backlog[R->backlog_count++]=(backlog_flight){flight->packet,sequence,flight->report+1};
        free(flight->copy);
        R->live[i]=R->live[--R->live_count];
        return 1;
    }
    return 0;
}
/* Non-retained telemetry keeps live priority. Retained snapshots follow the
 * queued publications, including any still waiting for acknowledgement. */
static void deliver(plugin_mqtt *n, unsigned index, const plugin_model_device *device, const char *payload, size_t size, uint64_t wall)
{
    mqtt_reports *R = n->reports; report_state *r = &R->items[index]; char topic[300];
    unsigned qos = number(r->spec, "qos", 1), retain = cJSON_IsTrue(get(r->spec, "retain"));
    if (!device_topic(text(r->spec, "topic"), R->gateway, device, 0, topic, sizeof(topic)) || !pc_mqtt_topic(span(topic), 0)) {
        r->failed++; snprintf(r->result, sizeof(r->result), "not_sent"); n->dirty = 1;
        if (device) { snprintf(r->skipped[r->skipped_next], sizeof(r->skipped[0]), "%s", device->name); r->skipped_next = (r->skipped_next + 1) % MODEL_SKIPPED;
                      snprintf(r->error, sizeof(r->error), "设备“%.40s”的名称或注册包含 / + # 或为空，不能放进主题，已跳过", device->name); }
        else snprintf(r->error, sizeof(r->error), "代入网关名称后主题无效或超过 256 字节");
        return;
    }
    plugin_spool_message m = {wall, qos, retain, topic, strlen(topic), (const uint8_t *)payload, size};
    r->last_wall = wall; n->dirty = 1;
    int queued=0;
    if(retain) {
        queued=retained_to_spool(n,&m);
        if(queued<0) {
            r->failed++;snprintf(r->result,sizeof(r->result),"not_sent");
            snprintf(r->error,sizeof(r->error),"无法缓存尚未确认的保留消息");return;
        }
        queued=queued||R->backlog_count||plugin_spool_waiting(R->spool);
    }
    if (!queued && n->ready && !n->stopping && n->mqtt && (!qos || R->live_count < LIVE_FLIGHT)) {
        uint8_t *copy = qos ? malloc(m.topic_size + size) : NULL; uint16_t id = 0;
        if ((!qos || copy) && mqtt_publish_local(n, span(topic), (pc_span){(const uint8_t *)payload, size}, qos, retain, &id) == 1) {
            r->sent++; r->minute_sent++; if (!device) r->error[0] = 0;
            snprintf(r->result, sizeof(r->result), "%s", qos ? "pending_puback" : "sent");
            if (qos) {   /* kept until acknowledged, so a dropped connection puts it on disk */
                memcpy(copy, topic, m.topic_size); memcpy(copy + m.topic_size, payload, size);
                m.topic = (const char *)copy; m.payload = copy + m.topic_size;
                R->live[R->live_count++] = (live_flight){id, index, m, copy};
            }
            return;
        }
        free(copy);
    }
    if (spool_put(n, &m, r)) { r->cached++; snprintf(r->result, sizeof(r->result), "cached"); }
    else { r->failed++; snprintf(r->result, sizeof(r->result), "not_sent"); }
}
/* A model rule's devices: refetched when instances started or stopped; a device keeps its last values and
 * its slot. New devices are spread over the interval by their place in the list. */
static void model_refresh(plugin_mqtt *n, report_state *r, uint64_t now, uint64_t interval)
{
    uint64_t generation = 0; size_t points = (size_t)cJSON_GetArraySize(get(r->spec, "points"));
    if (!n->io.model_devices || (r->listed_at && now - r->peeked_at < 1000)) return;   /* devices come and go: noticed within a second */
    r->peeked_at = now;
    size_t total = n->io.model_devices(n->owner, model_of(r->spec), NULL, 0, &generation);
    if (r->listed_at && generation == r->generation && now - r->listed_at < 5000) return;
    plugin_model_device *devices = total ? calloc(total, sizeof(*devices)) : NULL;
    report_member *members = total ? calloc(total, sizeof(*members)) : NULL;
    if (total && (!devices || !members)) { free(devices); free(members); return; }
    total = n->io.model_devices(n->owner, model_of(r->spec), devices, total, &generation);
    unsigned online = 0; int fresh_set = !r->listed_at || generation != r->generation;
    size_t *was = total ? malloc(total * sizeof(*was)) : NULL;   /* where each device was in the old list */
    if (total && !was) { free(devices); free(members); return; }
    for (size_t k = 0; k < total; k++) {   /* new members get their buffers first: a failure keeps the old list */
        size_t old = k < r->member_count && !strcmp(r->members[k].id, devices[k].id) ? k : 0;   /* usually where it was */
        if (old != k) while (old < r->member_count && strcmp(r->members[old].id, devices[k].id)) old++;
        was[k] = old;
        if (old == r->member_count && !(members[k].last = calloc(points ? points : 1, sizeof(*members[k].last)))) {
            for (size_t j = 0; j < k; j++) if (was[j] == r->member_count) free(members[j].last);
            free(was); free(devices); free(members); return;
        }
    }
    for (size_t k = 0; k < total; k++) {
        report_member *m = &members[k]; online += devices[k].online != 0;
        if (was[k] < r->member_count) { *m = r->members[was[k]]; r->members[was[k]].last = NULL; continue; }
        snprintf(m->id, sizeof(m->id), "%s", devices[k].id);
        m->due = now + (total > 1 ? interval * k / total : 0);   /* stagger: never all devices in one burst */
    }
    free(was);
    if (fresh_set) {   /* two devices on one topic: the platform could not tell them apart */
        rendered_topic *list = total > 1 ? malloc(total * sizeof(*list)) : NULL; size_t used = 0;
        r->warning[0] = 0;
        for (size_t k = 0; list && k < total; k++)
            if (device_topic(text(r->spec, "topic"), n->reports->gateway, &devices[k], 0, list[used].topic, sizeof(list[0].topic))) list[used++].device = k;
        if (list) qsort(list, used, sizeof(*list), rendered_order);
        for (size_t i = 1; list && i < used && !r->warning[0]; i++)
            if (!strcmp(list[i - 1].topic, list[i].topic))
                snprintf(r->warning, sizeof(r->warning), "设备“%.40s”和“%.40s”的上报主题相同，平台无法区分；请在主题里加上 ${unit} 或 ${deviceId}",
                         devices[list[i - 1].device].name, devices[list[i].device].name);
        free(list);
    }
    for (size_t k = 0; k < r->member_count; k++) free(r->members[k].last);
    free(r->members); free(r->devices);
    r->members = members; r->devices = devices; r->member_count = total; r->generation = generation; r->listed_at = now; r->online = online;
}
static void model_tick(plugin_mqtt *n, unsigned index, uint64_t now, report_value *values, char **payload)
{
    mqtt_reports *R = n->reports; report_state *r = &R->items[index]; uint64_t interval = (uint64_t)number(r->spec, "interval", 60) * 1000;
    size_t points = (size_t)cJSON_GetArraySize(get(r->spec, "points"));
    int on_change = cJSON_IsTrue(get(r->spec, "onChange")), check = on_change && now - r->checked >= 1000;
    if (!r->listed_at && !n->ready && now - R->started < interval) return;   /* as single rules: first messages once online */
    model_refresh(n, r, now, interval);
    if (check) r->checked = now;
    if (now - r->minute_at >= 60000) { r->per_minute = r->minute_sent; r->minute_sent = 0; r->minute_at = now; }
    for (size_t k = 0; k < r->member_count; k++) {
        report_member *m = &r->members[k]; const plugin_model_device *d = &r->devices[k]; int have = 0, due = now >= m->due;
        if (!due && check && now - m->last_ms >= 1000) { lookup_from(n, r, d->id, values); have = 1; due = changed_from(r, m->last, m->has_last, values); }
        if (!due) continue;
        if (now >= m->due) m->due = now - m->due < interval ? m->due + interval : now + interval;
        if (!have) lookup_from(n, r, d->id, values);
        if (!*payload && !(*payload = malloc(PAYLOAD_MAX + 1))) return;
        uint64_t wall = wall_ms(); size_t size = report_render(r->spec, values, R->gateway, d, wall, *payload, PAYLOAD_MAX + 1);
        if (!size) { r->failed++; snprintf(r->error, sizeof(r->error), "设备“%.40s”的消息超过 8 KiB，没有发送", d->name); n->dirty = 1; continue; }
        deliver(n, index, d, *payload, size, wall);
        memcpy(m->last, values, points * sizeof(*values)); m->has_last = 1; m->last_ms = now;
    }
}
/* Due reports go out; called on every wake, connected or not. */
static void reports_tick(plugin_mqtt *n, uint64_t now)
{
    mqtt_reports *R = n->reports;
    if (!R) return;
    report_value values[REPORT_POINTS]; char *payload = NULL;
    for (unsigned i = 0; i < R->count; i++) {
        report_state *r = &R->items[i]; uint64_t interval = (uint64_t)number(r->spec, "interval", 60) * 1000; int have = 0;
        if (cJSON_IsFalse(get(r->spec, "enabled"))) continue;
        if (*model_of(r->spec)) { model_tick(n, i, now, values, &payload); continue; }
        if (!r->due) {   /* first message as soon as online, or one period after start */
            if (!n->ready && now - R->started < interval) continue;
            r->due = now;
        }
        int due = now >= r->due;
        if (!due && cJSON_IsTrue(get(r->spec, "onChange")) && now - r->checked >= 1000 && now - r->last_ms >= 1000) {
            r->checked = now; lookup(n, r, values); have = 1; due = changed(r, values);
        }
        if (!due) continue;
        if (now >= r->due) r->due = now - r->due < interval ? r->due + interval : now + interval;
        int valid = have ? 1 : lookup(n, r, values);
        if (have) for (int k = valid = 0; k < cJSON_GetArraySize(get(r->spec, "points")); k++) valid += values[k].state != 0;
        if (!payload && !(payload = malloc(PAYLOAD_MAX + 1))) return;
        uint64_t wall = wall_ms(); size_t size = report_render(r->spec, values, R->gateway, NULL, wall, payload, PAYLOAD_MAX + 1);
        if (!size) { r->failed++; snprintf(r->result, sizeof(r->result), "not_sent"); snprintf(r->error, sizeof(r->error), "消息超过 8 KiB，没有发送"); n->dirty = 1; continue; }
        deliver(n, i, NULL, payload, size, wall);
        if (!valid && strcmp(r->result, "not_sent")) snprintf(r->error, sizeof(r->error), "设备未运行或没有有效读数，点位按 null 上报");
        memcpy(r->last, values, (size_t)cJSON_GetArraySize(get(r->spec, "points")) * sizeof(*values)); r->has_last = 1; r->last_ms = now;
    }
    free(payload);
    if (R->spool) plugin_spool_sync(R->spool, now, 0);
}
/* Old messages, oldest first, in the room live messages leave. */
static void reports_resend(plugin_mqtt *n, uint64_t now)
{
    mqtt_reports *R = n->reports;
    if (!R || !R->spool || !n->ready || n->stopping || now < R->resend_at) return;
    for (unsigned burst = 0; burst < RESEND_BURST && R->backlog_count < BACKLOG_FLIGHT; burst++) {
        plugin_spool_message m; uint64_t sequence; uint16_t id = 0;
        if (!plugin_spool_next(R->spool, &m, &sequence, R->buffer, sizeof(R->buffer))) {   /* empty, or the window is full */
            R->drained = !plugin_spool_waiting(R->spool); if (!R->drained) R->resend_at = now + RESEND_GAP_MS;
            return;
        }
        if (mqtt_publish_local(n, (pc_span){(const uint8_t *)m.topic, m.topic_size}, (pc_span){m.payload, m.payload_size}, m.qos, m.retain, &id) != 1) {
            plugin_spool_unget(R->spool); R->resend_at = now + 200; return;
        }
        if (m.qos) R->backlog[R->backlog_count++] = (backlog_flight){id, sequence, 0};
        else plugin_spool_done(R->spool, sequence);
        R->resent++; n->dirty = 1;
    }
    R->resend_at = now + RESEND_GAP_MS;
}
static void reports_acknowledged(plugin_mqtt *n, uint16_t id)
{
    mqtt_reports *R = n->reports;
    if (!R || !id) return;
    for (unsigned i = 0; i < R->live_count; i++) if (R->live[i].packet == id) {
        report_state *r = &R->items[R->live[i].report];
        snprintf(r->result, sizeof(r->result), "broker_acknowledged"); free(R->live[i].copy);
        R->live[i] = R->live[--R->live_count]; n->dirty = 1; return;
    }
    for (unsigned i = 0; i < R->backlog_count; i++) if (R->backlog[i].packet == id) {
        if(R->backlog[i].live_report) {
            report_state *r=&R->items[R->backlog[i].live_report-1];
            snprintf(r->result,sizeof(r->result),"broker_acknowledged");
        }
        plugin_spool_done(R->spool, R->backlog[i].sequence); R->backlog[i] = R->backlog[--R->backlog_count]; n->dirty = 1; return;
    }
}
/* The connection is gone: what was in flight is not known to have arrived, so it waits on disk again. */
static void reports_lost(plugin_mqtt *n)
{
    mqtt_reports *R = n->reports;
    if (!R) return;
    for (unsigned i = 0; i < R->live_count; i++) {
        report_state *r = &R->items[R->live[i].report];
        if (spool_put(n, &R->live[i].message, r)) { r->cached++; snprintf(r->result, sizeof(r->result), "cached"); }
        else { r->failed++; snprintf(r->result, sizeof(r->result), "not_sent"); }
        free(R->live[i].copy);
    }
    R->live_count = 0; R->backlog_count = 0; plugin_spool_rewind(R->spool); R->drained = 0; n->dirty = 1;
}
static unsigned reports_wait(const plugin_mqtt *n, uint64_t now)   /* ms until a report needs attention */
{
    const mqtt_reports *R = n->reports; uint64_t wait = UINT_MAX;
    for (unsigned i = 0; R && i < R->count; i++) {
        const report_state *r = &R->items[i]; uint64_t interval = (uint64_t)number(r->spec, "interval", 60) * 1000;
        if (cJSON_IsFalse(get(r->spec, "enabled"))) continue;
        if (*model_of(r->spec)) {   /* the earliest device, in slots */
            uint64_t soonest = r->listed_at ? UINT64_MAX : R->started + interval;
            for (size_t k = 0; k < r->member_count; k++) if (r->members[k].due < soonest) soonest = r->members[k].due;
            uint64_t w = soonest > now ? soonest - now : 0;
            if (w < MODEL_SLOT_MS) w = MODEL_SLOT_MS;
            if (cJSON_IsTrue(get(r->spec, "onChange")) && w > 1000) w = 1000;
            if (w > 5000) w = 5000;   /* notice devices coming and going */
            if (w < wait) wait = w;
            continue;
        }
        uint64_t due = r->due ? r->due : R->started + interval, w = due > now ? due - now : 0;
        if (cJSON_IsTrue(get(r->spec, "onChange")) && w > 1000) w = 1000;
        if (w < wait) wait = w;
    }
    if (R && R->spool && wait > 5000) wait = 5000;   /* keep the disk queue synced */
    if (R && R->spool && n->ready && !R->drained && wait > RESEND_GAP_MS) wait = RESEND_GAP_MS;   /* a backlog goes out in bursts */
    return (unsigned)wait;
}
static void reports_status(plugin_mqtt *n, cJSON *out)
{
    mqtt_reports *R = n->reports;
    if (!R) return;
    cJSON *list = cJSON_AddArrayToObject(out, "reports");
    for (unsigned i = 0; i < R->count; i++) {
        const report_state *r = &R->items[i]; cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "key", text(r->spec, "key")); cJSON_AddStringToObject(o, "name", text(r->spec, "name"));
        cJSON_AddStringToObject(o, "instanceId", text(r->spec, "instanceId")); cJSON_AddStringToObject(o, "topic", text(r->spec, "topic"));
        if (*model_of(r->spec)) {
            cJSON_AddStringToObject(o, "model", model_of(r->spec)); cJSON_AddNumberToObject(o, "devices", (double)r->member_count);
            cJSON_AddNumberToObject(o, "online", r->online); cJSON_AddNumberToObject(o, "perMinute", (double)r->per_minute);
            cJSON *skipped = cJSON_AddArrayToObject(o, "skipped");
            for (unsigned k = 0; k < MODEL_SKIPPED; k++) if (r->skipped[k][0]) cJSON_AddItemToArray(skipped, cJSON_CreateString(r->skipped[k]));
        }
        cJSON_AddBoolToObject(o, "enabled", !cJSON_IsFalse(get(r->spec, "enabled")));
        cJSON_AddNumberToObject(o, "lastMs", (double)r->last_wall); cJSON_AddStringToObject(o, "result", r->result);
        cJSON_AddNumberToObject(o, "sent", (double)r->sent); cJSON_AddNumberToObject(o, "cached", (double)r->cached); cJSON_AddNumberToObject(o, "failed", (double)r->failed);
        if (r->error[0]) cJSON_AddStringToObject(o, "error", r->error);
        if (r->warning[0]) cJSON_AddStringToObject(o, "warning", r->warning);
        cJSON_AddItemToArray(list, o);
    }
    plugin_spool_stats st; plugin_spool_stats_get(R->spool, &st); cJSON *s = cJSON_AddObjectToObject(out, "spool");
    cJSON_AddNumberToObject(s, "messages", (double)st.messages); cJSON_AddNumberToObject(s, "bytes", (double)st.bytes);
    cJSON_AddNumberToObject(s, "oldestMs", (double)st.oldest_ms); cJSON_AddNumberToObject(s, "dropped", (double)st.dropped);
    cJSON_AddNumberToObject(s, "capacityBytes", (double)R->capacity); cJSON_AddNumberToObject(s, "resent", (double)R->resent);
    cJSON_AddBoolToObject(s, "resending", n->ready && st.messages > 0); cJSON_AddBoolToObject(s, "full", st.full);
    cJSON_AddBoolToObject(s, "error", st.error || R->spool_failed);
}
