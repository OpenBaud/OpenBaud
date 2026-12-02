/* MQTT platform control (docs/53), included by plugin_mqtt.c after plugin_mqtt_report.inc. The platform
 * publishes commands on topics this device subscribes to; each rule names one writable point of another
 * device (nothing else can be written), where the value is in the message and how to reply. Writes go
 * through the runtime's routed write (as service write-back does) and the reply is sent once, with the
 * device's final result. A device with a write still open answers "busy"; nothing is queued. */
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#define CONTROLS 32u
#define CONTROL_JOBS 64u   /* a model rule commands many devices at once; still one write per device */
#define CONTROL_FIELDS 13u
#define CONTROL_LOG 20u
#define CONTROL_TEMPLATE_MAX 4096u
#define CONTROL_REPLY_QUEUE 4096u   /* replies waiting for room in flight: a burst of busy answers still arrives (docs/94 §15.6) */
#define CONTROL_REPLY_BYTES (4u << 20)
#define CONTROL_REPLY_AGE_MS 60000u   /* older replies are dropped: the platform gave up on them (docs/94 §16) */
#define CONTROL_RECENT 4096u
#define CONTROL_RECENT_PROBES 64u
#define CONTROL_RECENT_PACKETS 256u
typedef struct control_reply { struct control_reply *next; unsigned qos; uint64_t at; size_t topic_size, size; char data[]; } control_reply;
typedef struct {
    uint64_t wall;double value,readback;int boolean,has_readback,readback_boolean;
    char result[12],reason[96];
} control_receipt;
typedef struct { unsigned char key[16];uint64_t expires;control_receipt receipt; } control_recent;
typedef struct { uint64_t at;uint16_t id;uint8_t key[16]; } control_packet;

/* level[k]: which device placeholder fills topic level k of a model rule (0 none, 1 device, 2 deviceId, 3 registration, 4 unit) */
typedef struct { const cJSON *spec; char filter[257], reply[257]; unsigned char level[257]; plugin_model_device *devices; size_t device_count; uint64_t listed_at, generation; } control_rule;
typedef struct { unsigned rule; int used, boolean, next; double value; uint64_t write_id; char id[65]; plugin_model_device device; unsigned recent; } control_job;   /* next: chained job on the same device, or -1; device.id: the target */
typedef struct { uint64_t at; unsigned rule; int has_value, boolean, replied; double value; char result[12], reason[96], id[65], device[161]; } control_entry;
struct mqtt_controls {
    control_rule rules[CONTROLS]; unsigned count;
    char filters[CONTROLS][257]; unsigned filter_qos[CONTROLS], filter_count;
    control_job jobs[CONTROL_JOBS];
    control_entry log[CONTROL_LOG]; unsigned log_count, log_next; uint64_t received, executed;
    control_reply *reply_head, *reply_tail; unsigned reply_count; size_t reply_bytes; uint64_t replies_dropped;
    control_recent *recent;control_packet packets[CONTROL_RECENT_PACKETS];
    unsigned char loaded[CONTROL_RECENT];
    char directory[PATH_MAX];
    int directory_fd;
    char gateway[65];
};
static const char *const control_reserved[CONTROL_FIELDS] = {"id", "result", "value", "readback", "reason", "point", "device", "gateway", "timestamp", "time", "deviceId", "registration", "unit"};
/* The reply template: ${id} ${result} ${reason} ${point} ${device} ${gateway} ${time} are text (the template
 * writes the quotes), ${value} ${readback} JSON numbers, true/false or null, ${timestamp} ms. */
static size_t control_render(const char *template, const char *const text_values[CONTROL_FIELDS], const char *const literal_values[CONTROL_FIELDS], char *out, size_t cap)
{
    size_t used = 0;
    for (const char *s = template; *s;) {
        const char *chunk = s; size_t n = 1;
        if (s[0] == '$' && s[1] == '{') {
            const char *end = strchr(s + 2, '}'); unsigned k = 0;
            if (!end) return 0;
            for (; k < CONTROL_FIELDS; k++) if ((size_t)(end - s - 2) == strlen(control_reserved[k]) && !strncmp(s + 2, control_reserved[k], (size_t)(end - s - 2))) break;
            if (k == CONTROL_FIELDS || !(text_values[k] || literal_values[k][0] || k < 10)) return 0;
            s = end + 1;
            if (text_values[k]) { n = escaped(text_values[k], out + used, cap - used); if (n == SIZE_MAX) return 0; used += n; continue; }
            chunk = literal_values[k]; n = strlen(chunk);
        } else s++;
        if (used + n >= cap) return 0;
        memcpy(out + used, chunk, n); used += n;
    }
    out[used] = 0; return used;
}
static int control_valid(const cJSON *c, char *error, size_t size)
{
    const cJSON *v, *m = get(c, "match"), *paths = get(c, "devicePaths"); char rendered[300]; int model = *model_of(c) != 0;
    if (!cJSON_IsObject(c) || !pc_value_key(text(c, "key")) || strlen(text(c, "key")) > 48 || strlen(text(c, "name")) > 96 ||
        (model ? *text(c, "instanceId") || strlen(model_of(c)) > 64 : !*text(c, "instanceId") || strlen(text(c, "instanceId")) > 64) ||
        !pc_value_key(text(c, "point")) || strlen(text(c, "point")) > 48)
        return fail(error, size, "每条控制规则须有英文标识、名称、点位，以及一台设备或一个型号");
    const char *topic = text(c, "topic");
    if (!cJSON_IsString(get(c, "topic")) || strlen(topic) > 256 || !device_topic(topic, "gw", NULL, model, rendered, sizeof(rendered)) || !pc_mqtt_topic(span(rendered), 1))
        return fail(error, size, model ? "控制主题无效：最长 256 字节，可以用 + # 通配、${gateway}，设备占位符须单独占一级" : "控制主题无效：最长 256 字节，可以用 + # 通配和 ${gateway}");
    if (paths && (!model || !cJSON_IsObject(paths))) return fail(error, size, "只有按型号的控制规则能用消息字段找设备");
    for (const cJSON *p = paths ? paths->child : NULL; p; p = p->next)
        if ((strcmp(p->string, "device") && !device_field(p->string)) || !cJSON_IsString(p) || !*p->valuestring || !path_valid(p->valuestring))
            return fail(error, size, "设备字段只能是 device、deviceId、registration、unit，值为字段路径，例如 dtu 或 data.unit");
    if (model && !has_device_placeholder(topic) && !(paths && paths->child)) return fail(error, size, "按型号控制须在控制主题里放设备占位符，或填写设备所在的消息字段");
    if ((get(c, "qos") && !integer(c, "qos", 0, 1)) || (get(c, "replyQos") && !integer(c, "replyQos", 0, 1)) ||
        ((v = get(c, "enabled")) && !cJSON_IsBool(v)) || ((v = get(c, "acceptRetained")) && !cJSON_IsBool(v))) return fail(error, size, "控制规则的 QoS 或开关设置无效");
    for (const char *const *k = (const char *const[]){"valuePath", "idPath", "timePath", NULL}; *k; k++)
        if ((get(c, *k) && !cJSON_IsString(get(c, *k))) || !path_valid(text(c, *k))) return fail(error, size, "字段路径格式无效，例如 data.value 或 values[0]");
    if (m && (!cJSON_IsObject(m) || !*text(m, "path") || !path_valid(text(m, "path")) ||
              !(cJSON_IsString(get(m, "equals")) ? strlen(text(m, "equals")) <= 128 : cJSON_IsNumber(get(m, "equals")) || cJSON_IsBool(get(m, "equals")))))
        return fail(error, size, "匹配条件须有字段路径和要等于的值");
    const cJSON *lo = get(c, "min"), *hi = get(c, "max");
    if ((lo && (!cJSON_IsNumber(lo) || !isfinite(lo->valuedouble))) || (hi && (!cJSON_IsNumber(hi) || !isfinite(hi->valuedouble))) ||
        (lo && hi && lo->valuedouble > hi->valuedouble)) return fail(error, size, "允许范围须为数字，且最小值不大于最大值");
    if (get(c, "maxAgeSeconds") && !integer(c, "maxAgeSeconds", 0, 86400)) return fail(error, size, "命令有效期须为 0 至 86400 秒");
    if (number(c, "maxAgeSeconds", 0) && !*text(c, "timePath")) return fail(error, size, "设置命令有效期时须填写时间字段");
    const char *reply = text(c, "replyTopic");
    if (!*reply) return 1;   /* no reply wanted */
    static const plugin_model_device sample = {.id="id0", .name="device", .registration="REG0001", .unit=1, .online=1};
    if (!cJSON_IsString(get(c, "replyTopic")) || strlen(reply) > 256 || !device_topic(reply, "gw", model ? &sample : NULL, 0, rendered, sizeof(rendered)) || !pc_mqtt_topic(span(rendered), 0))
        return fail(error, size, model ? "回执主题须为不含 + 或 # 的具体主题，最长 256 字节；可以用 ${gateway} 和设备占位符" : "回执主题须为不含 + 或 # 的具体主题，最长 256 字节；可以用 ${gateway}");
    const char *t = text(c, "replyTemplate");
    if (!cJSON_IsString(get(c, "replyTemplate")) || !*t || strlen(t) > CONTROL_TEMPLATE_MAX) return fail(error, size, "请填写回执模板，最长 4096 字节");
    const char *texts[CONTROL_FIELDS] = {"x", "ok", NULL, NULL, "x", "x", "x", "gw", NULL, "2026-01-01T00:00:00.000Z", model ? "id0" : NULL, model ? "REG0001" : NULL, model ? "1" : NULL},
               *literals[CONTROL_FIELDS] = {"", "", "1", "1", "", "", "", "", "1700000000000", "", "", "", ""};
    char *out = malloc(PAYLOAD_MAX + 1); size_t n = out ? control_render(t, texts, literals, out, PAYLOAD_MAX + 1) : 0; int valid = n > 0;
    const char *s = out; while (valid && isspace((unsigned char)*s)) s++;
    if (valid && (*s == '{' || *s == '[')) {
        const char *end = NULL; cJSON *json = cJSON_ParseWithLengthOpts(out, n, &end, 0);
        while (json && end < out + n && isspace((unsigned char)*end)) end++;
        valid = json && end == out + n; cJSON_Delete(json);
    }
    free(out);
    return valid ? 1 : fail(error, size, model ? "回执模板无效：占位符只能是 id、result、value、readback、reason、point、device、deviceId、registration、unit、gateway、timestamp、time；以 { 或 [ 开头时须是有效 JSON" :
                                               "回执模板无效：占位符只能是 id、result、value、readback、reason、point、device、gateway、timestamp、time；以 { 或 [ 开头时须是有效 JSON");
}
static int controls_valid(const cJSON *config, char *error, size_t size)
{
    const cJSON *list = get(config, "controls"), *c; int i = 0;
    if (!list) return 1;
    if (!cJSON_IsArray(list) || cJSON_GetArraySize(list) > (int)CONTROLS) return fail(error, size, "每台设备最多 32 条控制规则");
    cJSON_ArrayForEach(c, list) {
        if (!control_valid(c, error, size)) return 0;
        const cJSON *o; int j = 0;
        cJSON_ArrayForEach(o, list) { if (j++ < i && !strcmp(text(o, "key"), text(c, "key"))) return fail(error, size, "控制规则标识不能重复"); }
        i++;
    }
    return 1;
}
static mqtt_controls *controls_new(const cJSON *config, const char *id, int trial)
{
    const cJSON *list = get(config, "controls"), *c;
    if (trial || !cJSON_GetArraySize(list)) return NULL;
    mqtt_controls *C = calloc(1, sizeof(*C));
    if (!C) return NULL;
    C->directory_fd=-1;
    const char *home=getenv("GW_PLUGIN_HOME");
    if (snprintf(C->directory,sizeof(C->directory),"%s/spool/%s",home&&*home?home:"/usr/local/gw-agent/plugins",id)>=(int)sizeof(C->directory))
        C->directory[0]=0;
    if (gethostname(C->gateway, sizeof(C->gateway) - 1)) strcpy(C->gateway, "gateway");
    cJSON_ArrayForEach(c, list) {
        if (C->count >= CONTROLS) break;
        control_rule *r = &C->rules[C->count++]; r->spec = c; int model = *model_of(c) != 0;
        if (!device_topic(text(c, "topic"), C->gateway, NULL, model, r->filter, sizeof(r->filter))) r->filter[0] = 0;
        if (model) {   /* which level carries which device field */
            unsigned k = 0; const char *t = text(c, "topic");
            for (const char *s = t; *s && k < sizeof(r->level); k++) {
                const char *e = strchr(s, '/'); size_t len = e ? (size_t)(e - s) : strlen(s); char name[24] = "";
                if (len > 3 && len < sizeof(name) + 3 && s[0] == '$' && s[1] == '{' && s[len - 1] == '}') { memcpy(name, s + 2, len - 3); name[len - 3] = 0; }
                r->level[k] = !strcmp(name, "device") ? 1 : device_field(name) ? (unsigned char)(device_field(name) + 1) : 0;
                if (!e) break;
                s = e + 1;
            }
        }
        if (!*text(c, "replyTopic") || (!model && !report_topic(text(c, "replyTopic"), C->gateway, r->reply, sizeof(r->reply)))) r->reply[0] = 0;
        else if (model) snprintf(r->reply, sizeof(r->reply), "%s", text(c, "replyTopic"));   /* rendered per device when replying */
        if (!r->filter[0] || cJSON_IsFalse(get(c, "enabled"))) continue;
        unsigned k = 0, qos = number(c, "qos", 1);
        while (k < C->filter_count && strcmp(C->filters[k], r->filter)) k++;
        if (k == C->filter_count) { strcpy(C->filters[C->filter_count], r->filter); C->filter_qos[C->filter_count++] = qos; }
        else if (qos > C->filter_qos[k]) C->filter_qos[k] = qos;
    }
    for (unsigned i = 0; i < CONTROL_JOBS; i++) C->jobs[i].next = -1;
    return C;
}
static void controls_free(mqtt_controls *C)
{
    if (!C) return;
    for (unsigned i = 0; i < C->count; i++) free(C->rules[i].devices);
    for (control_reply *q = C->reply_head, *next; q; q = next) { next = q->next; free(q); }
    if(C->directory_fd>=0) close(C->directory_fd);
    free(C->recent);free(C);
}
static void control_log(mqtt_controls *C, const control_job *j, unsigned rule, const char *result, const char *reason, int replied)
{
    control_entry *e = &C->log[C->log_next]; C->log_next = (C->log_next + 1) % CONTROL_LOG; if (C->log_count < CONTROL_LOG) C->log_count++;
    *e = (control_entry){wall_ms(), rule, j != NULL, j && j->boolean, replied, j ? j->value : 0, "", "", "", ""};
    snprintf(e->result, sizeof(e->result), "%s", result); snprintf(e->reason, sizeof(e->reason), "%s", reason ? reason : "");
    if (j) { snprintf(e->id, sizeof(e->id), "%s", j->id); if (*model_of(C->rules[rule].spec)) snprintf(e->device, sizeof(e->device), "%s", j->device.name); }
}
static void literal(char *out, size_t cap, int has, int boolean, double v)
{
    if (!has || !isfinite(v)) snprintf(out, cap, "null");
    else if (boolean) snprintf(out, cap, "%s", v != 0 ? "true" : "false");
    else { snprintf(out, cap, "%.15g", v); if (strtod(out, NULL) != v) snprintf(out, cap, "%.17g", v); }
}
/* Queued replies go out in order while there is room in flight; called on every pass while connected. */
static void controls_flush(plugin_mqtt *n)
{
    mqtt_controls *C = n->controls;
    uint64_t now = (uint64_t)gw_now_ms();
    while (C && C->reply_head && n->ready && !n->stopping && n->mqtt) {
        control_reply *q = C->reply_head; uint16_t id = 0; int sent = -1;
        if (now - q->at <= CONTROL_REPLY_AGE_MS)
            sent = mqtt_publish_local(n, (pc_span){(const uint8_t *)q->data, q->topic_size}, (pc_span){(const uint8_t *)q->data + q->topic_size, q->size}, q->qos, 0, &id);
        if (!sent) return;   /* no room yet */
        if (sent < 0) C->replies_dropped++;   /* too old, or not sendable */
        C->reply_head = q->next; if (!C->reply_head) C->reply_tail = NULL; C->reply_count--; C->reply_bytes -= q->topic_size + q->size; free(q);
    }
}
/* Straight out when there is room and nothing is waiting, otherwise behind the queued ones. */
static int control_reply_send(plugin_mqtt *n, const char *topic, const char *payload, size_t size, unsigned qos)
{
    mqtt_controls *C = n->controls; uint16_t id = 0;
    if (!n->ready || n->stopping || !n->mqtt) return 0;
    if (!C->reply_head) { int sent = mqtt_publish_local(n, span(topic), (pc_span){(const uint8_t *)payload, size}, qos, 0, &id); if (sent) return sent == 1; }
    size_t t = strlen(topic);
    control_reply *q = C->reply_count < CONTROL_REPLY_QUEUE && C->reply_bytes + t + size <= CONTROL_REPLY_BYTES ? malloc(sizeof(*q) + t + size) : NULL;
    if (!q) { C->replies_dropped++; return 0; }
    *q = (control_reply){NULL, qos, (uint64_t)gw_now_ms(), t, size}; memcpy(q->data, topic, t); memcpy(q->data + t, payload, size);
    if (C->reply_tail) C->reply_tail->next = q; else C->reply_head = q;
    C->reply_tail = q; C->reply_count++; C->reply_bytes += t + size; return 1;
}
static int control_send_receipt(plugin_mqtt *n,const control_job *j,const control_receipt *receipt)
{
    mqtt_controls *C=n->controls;const control_rule *r=&C->rules[j->rule];
    if(!r->reply[0]) return 0;
    int model=*model_of(r->spec)!=0;char reply[300],unit[16];
    if(model&&!device_topic(r->reply,C->gateway,&j->device,0,reply,sizeof(reply))) return 0;
    if(!model) snprintf(reply,sizeof(reply),"%s",r->reply);
    snprintf(unit,sizeof(unit),"%u",j->device.unit);
    char value[32],readback[32],stamp[24],iso[40];time_t t=(time_t)(receipt->wall/1000);struct tm tm;gmtime_r(&t,&tm);
    literal(value,sizeof(value),1,receipt->boolean,receipt->value);
    literal(readback,sizeof(readback),receipt->has_readback,receipt->readback_boolean,receipt->readback);
    snprintf(stamp,sizeof(stamp),"%llu",(unsigned long long)receipt->wall);
    size_t k=strftime(iso,sizeof(iso),"%Y-%m-%dT%H:%M:%S",&tm);snprintf(iso+k,sizeof(iso)-k,".%03uZ",(unsigned)(receipt->wall%1000));
    const char *texts[CONTROL_FIELDS]={j->id,receipt->result,NULL,NULL,receipt->reason,text(r->spec,"point"),model?j->device.name:text(r->spec,"name"),C->gateway,NULL,iso,
                                      model?j->device.id:NULL,model?j->device.registration:NULL,model?unit:NULL};
    const char *literals[CONTROL_FIELDS]={"","",value,readback,"","","","",stamp,"","","",""};
    char *payload=malloc(PAYLOAD_MAX+1);size_t size=payload?control_render(text(r->spec,"replyTemplate"),texts,literals,payload,PAYLOAD_MAX+1):0;
    int sent=size&&control_reply_send(n,reply,payload,size,number(r->spec,"replyQos",1));
    free(payload);return sent;
}
/* Fixed slots bound disk usage. Atomic replacement keeps the previous receipt
 * readable if the process exits while writing the new one. Busy/expired slots
 * remain tombstones so colliding keys can still be found after restart. */
static int control_store_open(mqtt_controls *C)
{
    if(C->directory_fd>=0) return 1;
    if(!C->directory[0]||plugin_spool_make_dirs(C->directory)) return 0;
    int fd=open(C->directory,O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(fd<0) return 0;
    if(flock(fd,LOCK_EX|LOCK_NB)) { close(fd);return 0; }
    C->directory_fd=fd;
    return 1;
}
static int control_load_slot(mqtt_controls *C,unsigned slot)
{
    if(C->loaded[slot]) return 1;
    char name[32];
    snprintf(name,sizeof(name),"receipt-v1-%u",slot);
    int fd=openat(C->directory_fd,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0&&errno!=ENOENT) return 0;
    if(fd>=0) {
        control_recent record;
        struct stat st;
        int valid=!fstat(fd,&st)&&st.st_size==(off_t)sizeof(record)&&read(fd,&record,sizeof(record))==(ssize_t)sizeof(record);
        close(fd);
        if(!valid||!record.expires||record.expires==UINT64_MAX||
           !memchr(record.receipt.result,0,sizeof(record.receipt.result))||!memchr(record.receipt.reason,0,sizeof(record.receipt.reason))) return 0;
        C->recent[slot]=record;
    }
    C->loaded[slot]=1;
    return 1;
}
static int control_save_slot(mqtt_controls *C,unsigned slot,const control_recent *record)
{
    char name[32];
    snprintf(name,sizeof(name),"receipt-v1-%u",slot);
    int fd=openat(C->directory_fd,".receipt-tmp",O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0) return 0;
    int ok=write(fd,record,sizeof(*record))==(ssize_t)sizeof(*record);
    if(close(fd)||!ok||renameat(C->directory_fd,".receipt-tmp",C->directory_fd,name)) return 0;
    return 1;
}
static uint64_t control_window(const cJSON *rule)
{
    uint64_t age=(uint64_t)number(rule,"maxAgeSeconds",0)*1000;
    return age>CONTROL_REPLY_AGE_MS?age:CONTROL_REPLY_AGE_MS;
}
static void control_finish(plugin_mqtt *n,control_job *j,const char *result,const char *reason)
{
    mqtt_controls *C=n->controls;const control_rule *r=&C->rules[j->rule];
    control_receipt receipt={.wall=wall_ms(),.value=j->value,.boolean=j->boolean};
    snprintf(receipt.result,sizeof(receipt.result),"%s",result);
    snprintf(receipt.reason,sizeof(receipt.reason),"%s",reason?reason:"");
    pc_value v;
    if(r->reply[0]&&j->device.id[0]&&n->io.value_lookup&&n->io.value_lookup(n->owner,j->device.id,text(r->spec,"point"),0,&v)&&
       (v.quality==PC_VALUE_GOOD||v.quality==PC_VALUE_UNCERTAIN)) {
        receipt.has_readback=1;receipt.readback=v.value;receipt.readback_boolean=v.type==PC_VALUE_BOOL;
    }
    if(j->recent) {
        control_recent *entry=&C->recent[j->recent-1];
        control_recent completed=*entry;
        completed.receipt=receipt;
        completed.expires=!strcmp(result,"busy")?1:receipt.wall+control_window(r->spec);
        if(control_save_slot(C,j->recent-1,&completed)) *entry=completed;
        else {
            /* The reservation on disk still says uncertain. Return the same
             * receipt now and after a restart, even when the disk fills up. */
            entry->expires=entry->receipt.wall+control_window(r->spec);
            receipt=entry->receipt;
            result=receipt.result;reason=receipt.reason;
        }
    }
    int replied=control_send_receipt(n,j,&receipt);
    if (!strcmp(result, "ok")) C->executed++;
    control_log(C, j, j->rule, result, reason, replied); n->dirty = 1;
}
/* An entry is reserved before routing the write. Keep it until completion and
 * for the retry window afterwards, even if the MQTT transport reconnects. */
static int control_reserve(plugin_mqtt *n,control_job *j,const cJSON *id,int allow_new)
{
    mqtt_controls *C=n->controls;
    if(!C->recent) C->recent=calloc(CONTROL_RECENT,sizeof(*C->recent));
    if(!C->recent||!control_store_open(C)) return -1;
    pc_sha256 hash;uint8_t key[32];int string=cJSON_IsString(id);
    const cJSON *rule=C->rules[j->rule].spec;
    const char *rule_key=text(rule,"key"), *point=text(rule,"point");
    pc_sha256_init(&hash);
    pc_sha256_update(&hash,rule_key,strlen(rule_key)+1);
    pc_sha256_update(&hash,point,strlen(point)+1);
    pc_sha256_update(&hash,j->device.id,strlen(j->device.id)+1);
    pc_sha256_update(&hash,&string,sizeof(string));
    if(string) pc_sha256_update(&hash,id->valuestring,strlen(id->valuestring));
    else { double value=id->valuedouble==0?0:id->valuedouble;pc_sha256_update(&hash,&value,sizeof(value)); }
    pc_sha256_final(&hash,key);
    uint64_t now=wall_ms();unsigned start=((unsigned)key[0]<<8)|key[1];
    control_recent *free_slot=NULL;
    for(unsigned i=0;i<CONTROL_RECENT_PROBES;i++) {
        unsigned slot=(start+i)%CONTROL_RECENT;
        if(!control_load_slot(C,slot)) return -1;
        control_recent *entry=&C->recent[slot];
        if(entry->expires>now) {
            if(!pc_equal(entry->key,key,sizeof(entry->key))) continue;
            if(entry->expires!=UINT64_MAX) control_send_receipt(n,j,&entry->receipt);
            return 0;
        }
        if(!free_slot) free_slot=entry;
        if(!entry->expires) break;
    }
    if(!allow_new) return 1;
    if(!free_slot) return -1;
    unsigned slot=(unsigned)(free_slot-C->recent);
    control_recent pending={.expires=now+control_window(rule),
        .receipt={.wall=now,.value=j->value,.boolean=j->boolean,.result="uncertain",.reason="命令已受理，设备执行结果未确认"}};
    memcpy(pending.key,key,sizeof(pending.key));
    if(!control_save_slot(C,slot,&pending)) return -1;
    *free_slot=pending;free_slot->expires=UINT64_MAX;
    j->recent=slot+1;
    return 1;
}
/* Packet identifiers can be reused. Match recent content as well as the
 * identifier when suppressing a retransmission without a command ID. */
static int control_redelivered(mqtt_controls *C,const char *topic,pc_span payload,uint16_t packet,int duplicate)
{
    if(!packet) return 0;
    pc_sha256 hash;uint8_t key[32];
    pc_sha256_init(&hash);
    pc_sha256_update(&hash,topic,strlen(topic)+1);
    pc_sha256_update(&hash,payload.data,payload.size);
    pc_sha256_final(&hash,key);
    uint64_t now=(uint64_t)gw_now_ms();
    control_packet *prior=&C->packets[packet%CONTROL_RECENT_PACKETS];
    int seen=duplicate&&prior->id==packet&&now-prior->at<=CONTROL_REPLY_AGE_MS&&pc_equal(prior->key,key,sizeof(prior->key));
    prior->id=packet;prior->at=now;memcpy(prior->key,key,sizeof(prior->key));
    return seen;
}
static void control_start(plugin_mqtt *n, int index);
static void control_done(plugin_mqtt *n, int index, const char *result, const char *reason)   /* finish, then the next on the same device */
{
    mqtt_controls *C = n->controls; control_job *j = &C->jobs[index]; int next = j->next;
    control_finish(n, j, result, reason); j->used = 0; j->next = -1; j->write_id = 0;
    if (next < 0) return;
    if (!strcmp(result, "busy")) { control_done(n, next, "busy", "设备上一个写入还没有完成"); return; }
    control_start(n, next);
}
static void control_start(plugin_mqtt *n, int index)
{
    mqtt_controls *C = n->controls; control_job *j = &C->jobs[index]; const control_rule *r = &C->rules[j->rule];
    pc_device_value value = {j->device.id, text(r->spec, "point"), j->value, 0}; uint64_t id = 0;
    int code = n->io.write_begin ? n->io.write_begin(n->owner, &value, 1, &id) : 3;
    if (!code) { j->write_id = id; return; }
    control_done(n, index, code == 6 ? "busy" : "rejected", code == 6 ? "设备上一个写入还没有完成" : code == 10 ? "设备没有在运行" :
                 code == 2 ? "点位没有开放写入，或设备不存在" : "写入请求无效");
}
static int control_value(const cJSON *json, pc_span payload, const char *path, int boolean, double *out)   /* 1 value, 0 absent, -1 not a value */
{
    const cJSON *v = json;
    if (*path) { if (!json || !(v = path_get(json, path))) return 0; }
    if (v) {
        if (cJSON_IsBool(v)) *out = cJSON_IsTrue(v);
        else if (cJSON_IsNumber(v)) *out = v->valuedouble;
        else if (!cJSON_IsString(v) || !text_value(v->valuestring, strlen(v->valuestring), boolean, out)) return -1;
    } else if (!text_value((const char *)payload.data, payload.size, boolean, out)) return -1;
    if (!isfinite(*out)) return -1;
    if (boolean) { if (*out != 0 && *out != 1) return -1; }
    return 1;
}
static int control_matches(const cJSON *rule, const cJSON *json)
{
    const cJSON *m = get(rule, "match"), *want, *got;
    if (!m) return 1;
    if (!json || !(got = path_get(json, text(m, "path")))) return 0;
    want = get(m, "equals");
    if (cJSON_IsString(want)) return cJSON_IsString(got) && !strcmp(got->valuestring, want->valuestring);
    if (cJSON_IsBool(want)) return cJSON_IsBool(got) && cJSON_IsTrue(got) == cJSON_IsTrue(want);
    return cJSON_IsNumber(got) && got->valuedouble == want->valuedouble;
}
/* The device a model rule's command is for: its topic levels and message fields give some of name, id,
 * registration and unit; exactly one running device of the model must match all of them. On failure *found
 * holds what the command named, so the reply can still use it. */
static int device_order(const void *a, const void *b)
{
    const plugin_model_device *x = a, *y = b; int c = strcmp(x->registration, y->registration);
    return c ? c : (x->unit > y->unit) - (x->unit < y->unit);
}
static int unit_number(const char *s, unsigned *unit)
{
    size_t n = strlen(s);
    if (!n || n > 9 || strspn(s, "0123456789") != n) return 0;
    *unit = (unsigned)strtoul(s, NULL, 10);
    return 1;
}
/* Registration text stays case-sensitive. Only a hex-mode device may use the
 * normalized spelling to reconcile two otherwise different identifiers. */
static int hex_registration(const char *s, char out[520])
{
    size_t n = 0;
    for (; *s; s++) {
        if (*s == ' ') continue;
        if (!isxdigit((unsigned char)*s) || n >= 519) return 0;
        out[n++] = (char)toupper((unsigned char)*s);
    }
    out[n] = 0;
    return n != 0;
}
static int merge_identity(char current[520], const char *value, size_t len, int field, int *hex_required)
{
    if (!len || len >= 520) return 0;
    if (!*current) {
        memcpy(current, value, len);
        current[len] = 0;
        return 1;
    }
    if (strlen(current) == len && !memcmp(current, value, len)) return 1;
    char other[520];
    memcpy(other, value, len);
    other[len] = 0;
    if (field == 3) {
        unsigned a, b;
        return unit_number(current, &a) && unit_number(other, &b) && a == b;
    }
    if (field == 2) {
        char a[520], b[520];
        if (hex_registration(current, a) && hex_registration(other, b) && !strcmp(a, b)) {
            *hex_required = 1;
            return 1;
        }
    }
    return 0;
}
static const char *control_target(plugin_mqtt *n, control_rule *r, const char *topic, const cJSON *json, plugin_model_device *found)
{
    char want[4][520] = {"", "", "", ""}; int given[4] = {0, 0, 0, 0}; unsigned k = 0;
    int conflict = 0, hex_required = 0;
    for (const char *s = topic; k < sizeof(r->level); k++) {
        const char *e = strchr(s, '/'); size_t len = e ? (size_t)(e - s) : strlen(s);
        if (r->level[k]) {
            int f = r->level[k] - 1;
            if (!merge_identity(want[f], s, len, f, &hex_required)) conflict = 1;
            given[f] = 1;
        }
        if (!e) break;
        s = e + 1;
    }
    for (const cJSON *p = get(r->spec, "devicePaths") ? get(r->spec, "devicePaths")->child : NULL; p; p = p->next) {
        int f = !strcmp(p->string, "device") ? 0 : device_field(p->string); const cJSON *v = json ? path_get(json, p->valuestring) : NULL;
        if (f < 0 || !v) continue;
        char number_text[32];
        const char *value = "";
        if (cJSON_IsString(v)) value = v->valuestring;
        else if (cJSON_IsNumber(v)) {
            snprintf(number_text, sizeof(number_text), f == 3 ? "%.17g" : "%.15g", v->valuedouble);
            value = number_text;
        }
        if (!merge_identity(want[f], value, strlen(value), f, &hex_required)) conflict = 1;
        given[f] = 1;
    }
    memset(found, 0, sizeof(*found));
    snprintf(found->name, sizeof(found->name), "%.160s", want[0]); snprintf(found->id, sizeof(found->id), "%.64s", want[1]);
    snprintf(found->registration, sizeof(found->registration), "%s", want[2]);
    int unit_ok = given[3] && unit_number(want[3], &found->unit);
    if (conflict) return "命令中的设备标识无效或不一致";
    if (!given[0] && !given[1] && !given[2] && !given[3]) return "命令里没有设备标识";
    for (int attempt = 0; attempt < 2; attempt++) {
        uint64_t now = (uint64_t)gw_now_ms(), generation = 0;
        if (!r->listed_at || now - r->listed_at > 2000 || attempt) {   /* the list is at most 2 s old; a miss refetches once */
            size_t total = n->io.model_devices ? n->io.model_devices(n->owner, model_of(r->spec), NULL, 0, &generation) : 0;
            if (!attempt || generation != r->generation || !r->listed_at) {
                plugin_model_device *list = total ? calloc(total, sizeof(*list)) : NULL;
                if (total && !list) return "网关内存不足";
                total = total ? n->io.model_devices(n->owner, model_of(r->spec), list, total, &generation) : 0;
                if (total > 1) qsort(list, total, sizeof(*list), device_order);   /* by registration, then unit: commands search it */
                free(r->devices); r->devices = list; r->device_count = total; r->generation = generation; r->listed_at = now;
            } else if (attempt) break;
        }
        const plugin_model_device *hit = NULL; unsigned hits = 0;
        size_t from = 0, to = r->device_count;
        char hexed[520];
        int as_hex = given[2] && hex_registration(want[2], hexed) && strcmp(hexed, want[2]);
        for (int pass = 0; pass < 1 + as_hex && !hits; pass++) {   /* as written, then (hex devices only) normalised */
            const char *reg = pass ? hexed : want[2];
            if (given[2]) {   /* the devices of this registration packet are side by side */
                size_t lo = 0, hi = r->device_count;
                while (lo < hi) { size_t mid = lo + (hi - lo) / 2; if (strcmp(r->devices[mid].registration, reg) < 0) lo = mid + 1; else hi = mid; }
                from = to = lo; while (to < r->device_count && !strcmp(r->devices[to].registration, reg)) to++;
            }
            for (size_t i = from; i < to; i++) {
                const plugin_model_device *d = &r->devices[i];
                if (((pass || hex_required) && !d->hex) || (given[0] && strcmp(d->name, want[0])) || (given[1] && strcmp(d->id, want[1])) || (given[3] && (!unit_ok || d->unit != found->unit))) continue;
                hit = d; hits++;
            }
        }
        if (hits == 1) { *found = *hit; return NULL; }
        if (hits > 1) return given[3] ? "命令对应多台设备" : "这个注册包下有多台设备，请同时给出站号";
    }
    return "没有这台设备";
}
/* A message on a control topic: every rule it carries a value for, checked, then written device by device. */
static void controls_message(plugin_mqtt *n,const char *topic,pc_span payload,int retain,uint16_t packet,int duplicate)
{
    mqtt_controls *C = n->controls;
    if (!C) return;
    unsigned matched[CONTROLS], count = 0;
    for (unsigned i = 0; i < C->count; i++)
        if (C->rules[i].filter[0] && !cJSON_IsFalse(get(C->rules[i].spec, "enabled")) && topic_match(C->rules[i].filter, topic)) matched[count++] = i;
    if (!count) return;
    C->received++; n->dirty = 1;
    if (retain) {   /* an old command kept by the broker is not run again */
        unsigned kept = 0;
        for (unsigned i = 0; i < count; i++) if (cJSON_IsTrue(get(C->rules[matched[i]].spec, "acceptRetained"))) matched[kept++] = matched[i];
        if (!kept) { control_log(C, NULL, matched[0], "ignored", "保留消息不执行", 0); return; }
        count = kept;
    }
    int retransmitted=control_redelivered(C,topic,payload,packet,duplicate);
    cJSON *json = cJSON_ParseWithLength((const char *)payload.data, payload.size); int started[CONTROL_JOBS], any = 0;
    for (unsigned k = 0; k < CONTROL_JOBS; k++) started[k] = 0;
    for (unsigned i = 0; i < count; i++) {
        control_rule *r = &C->rules[matched[i]]; const cJSON *rule = r->spec; double value = 0;
        int boolean = 0; plugin_model_device target = {0}; const char *missing = NULL;
        if (!control_matches(rule, json)) continue;
        if (*model_of(rule)) missing = control_target(n, r, topic, json, &target);
        else snprintf(target.id, sizeof(target.id), "%s", text(rule, "instanceId"));
        { pc_value current; if (!missing && n->io.value_lookup && n->io.value_lookup(n->owner, target.id, text(rule, "point"), 0, &current)) boolean = current.type == PC_VALUE_BOOL; }
        int got = control_value(json, payload, text(rule, "valuePath"), boolean, &value);
        if (!got) continue;   /* this command is not for this point */
        any = 1; int slot = -1;
        for (unsigned k = 0; k < CONTROL_JOBS && slot < 0; k++) if (!C->jobs[k].used) slot = (int)k;
        control_job scratch = {.rule=matched[i],.used=1,.boolean=boolean,.next=-1,.value=value,.device=target}, *j = slot >= 0 ? &C->jobs[slot] : &scratch;
        *j = scratch;
        const cJSON *id = path_get(json, *text(rule, "idPath") ? text(rule, "idPath") : "id");
        if (cJSON_IsString(id)) snprintf(j->id, sizeof(j->id), "%s", id->valuestring);
        else if (cJSON_IsNumber(id)) snprintf(j->id, sizeof(j->id), "%.15g", id->valuedouble);
        const char *reject = NULL, *result = "rejected"; char why[96];
        const cJSON *lo = get(rule, "min"), *hi = get(rule, "max");
        if (missing) reject = missing;
        else if (got < 0) reject = boolean ? "值不是开关量" : "值不是数字";
        else if (!boolean && ((lo && value < lo->valuedouble) || (hi && value > hi->valuedouble))) {
            char a[32] = "", b[32] = "";
            if (lo) literal(a, sizeof(a), 1, 0, lo->valuedouble);
            if (hi) literal(b, sizeof(b), 1, 0, hi->valuedouble);
            snprintf(why, sizeof(why), "超出允许范围 %s–%s", lo ? a : "", hi ? b : ""); reject = why;
        } else if (number(rule, "maxAgeSeconds", 0)) {
            const cJSON *ts = path_get(json, text(rule, "timePath"));
            if (!cJSON_IsNumber(ts) || !isfinite(ts->valuedouble) || ts->valuedouble <= 0) reject = "命令缺少时间字段";
            else {
                double sent = ts->valuedouble < 1e11 ? ts->valuedouble * 1000 : ts->valuedouble, age = (double)wall_ms() - sent;
                if (age > (double)number(rule, "maxAgeSeconds", 0) * 1000) { snprintf(why, sizeof(why), "命令已过期（%.0f 秒前发出）", age / 1000); reject = why; result = "expired"; }
            }
        }
        int has_id=(cJSON_IsString(id)&&*id->valuestring)||(cJSON_IsNumber(id)&&isfinite(id->valuedouble));
        if(!has_id&&retransmitted) { if(slot>=0) j->used=0;continue; }
        if (!reject && slot < 0) { reject = "网关同时处理的命令已满"; result = "busy"; }
        if(!missing&&has_id) {
            int reserved=control_reserve(n,j,id,!reject);
            if(!reserved) { j->used=0;continue; }
            if(reserved<0&&!reject) { reject="命令去重记录已满或无法保存，请稍后再试";result="busy"; }
        }
        if (reject) { control_finish(n, j, result, reject); if (slot >= 0) j->used = 0; continue; }
        /* one write at a time per device: later points of the same device follow the first */
        int chained = 0;
        for (unsigned k = 0; k < CONTROL_JOBS; k++) {
            control_job *o = &C->jobs[k];
            if ((int)k == slot || !o->used || !started[k] || strcmp(o->device.id, j->device.id)) continue;
            int last = (int)k; while (C->jobs[last].next >= 0) last = C->jobs[last].next;
            C->jobs[last].next = slot; chained = 1; break;
        }
        if (!chained) { started[slot] = 1; control_start(n, slot); }
    }
    if (!any) control_log(C, NULL, matched[0], "ignored", json || !payload.size ? "消息里没有可执行的字段" : "消息不是 JSON", 0);
    cJSON_Delete(json);
}
/* The routed write is over (runtime): acknowledged, refused, uncertain or never sent. */
static void controls_completed(plugin_mqtt *n, uint64_t id, const pc_device_write *w)
{
    mqtt_controls *C = n->controls;
    for (unsigned k = 0; C && k < CONTROL_JOBS; k++) {
        if (!C->jobs[k].used || C->jobs[k].write_id != id) continue;
        char why[96] = "";
        if (w->delivery == PC_DELIVERY_REJECTED) snprintf(why, sizeof(why), w->code ? "设备拒绝写入（异常码 %u）" : "设备拒绝写入", w->code);
        control_done(n, (int)k, w->delivery == PC_DELIVERY_ACKNOWLEDGED ? "ok" : w->delivery == PC_DELIVERY_REJECTED || w->delivery == PC_DELIVERY_NOT_SENT ? "rejected" : "uncertain",
                     w->delivery == PC_DELIVERY_ACKNOWLEDGED ? "" : w->delivery == PC_DELIVERY_REJECTED ? why : w->delivery == PC_DELIVERY_NOT_SENT ? "命令没有发到设备" : "等待设备结果超时或连接中断，执行结果不确定");
        return;
    }
}
static void controls_status(plugin_mqtt *n, cJSON *out)
{
    mqtt_controls *C = n->controls;
    if (!C) return;
    cJSON *o = cJSON_AddObjectToObject(out, "controls"), *list = cJSON_AddArrayToObject(o, "log");
    cJSON_AddNumberToObject(o, "rules", C->count); cJSON_AddNumberToObject(o, "topics", C->filter_count);
    cJSON_AddNumberToObject(o, "received", (double)C->received); cJSON_AddNumberToObject(o, "executed", (double)C->executed);
    unsigned pending = 0; for (unsigned k = 0; k < CONTROL_JOBS; k++) pending += (unsigned)C->jobs[k].used;
    cJSON_AddNumberToObject(o, "pending", pending);
    cJSON_AddNumberToObject(o, "queuedReplies", C->reply_count); cJSON_AddNumberToObject(o, "droppedReplies", (double)C->replies_dropped);
    for (unsigned i = 0; i < C->log_count; i++) {   /* newest first */
        const control_entry *e = &C->log[(C->log_next + CONTROL_LOG - 1 - i) % CONTROL_LOG]; const cJSON *rule = C->rules[e->rule].spec; cJSON *x = cJSON_CreateObject();
        cJSON_AddNumberToObject(x, "atMs", (double)e->at); cJSON_AddStringToObject(x, "rule", text(rule, "name")); cJSON_AddStringToObject(x, "point", text(rule, "point"));
        if (e->device[0]) cJSON_AddStringToObject(x, "device", e->device);
        if (!e->has_value) cJSON_AddNullToObject(x, "value"); else if (e->boolean) cJSON_AddBoolToObject(x, "value", e->value != 0); else cJSON_AddNumberToObject(x, "value", e->value);
        cJSON_AddStringToObject(x, "result", e->result); if (e->reason[0]) cJSON_AddStringToObject(x, "reason", e->reason);
        if (e->id[0]) cJSON_AddStringToObject(x, "id", e->id);
        cJSON_AddBoolToObject(x, "replied", e->replied); cJSON_AddItemToArray(list, x);
    }
}
