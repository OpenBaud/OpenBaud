/* Native adapter only: JSON/configuration and host IO stop at this boundary.
 * TLS/MQTT/crypto themselves are the independent self-authored C core. */
#include "plugin_mqtt.h"
#include "protocol/proto_mqtt.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <math.h>
#include <strings.h>
#include <sys/random.h>

#define TOPICS 16u
#define SUBSCRIPTIONS 48u   /* the definition's 16 and up to 32 platform control topics */
#define POINTS 32u
#define PEM_MAX 16384u
#define PAYLOAD_MAX 8192u
#define WRITES 8u
#define TEMPLATE_MAX 512u
/* A point read from subscribed messages (southbound): the latest value, when it came, why not. */
typedef struct { double value, write_value; uint64_t observed_ms, timestamp_ms, revision, written_ms; int has; enum pc_value_quality quality; char status[48], write_result[24]; } mqtt_point;
/* One write (southbound): each point's template published to its topic, then confirmed when the device
 * itself reports the written value on the point's subscription (readback). One write at a time. */
typedef struct { unsigned point, qos; double target, readback; uint16_t packet; int sent, acked, confirmed, has_readback; } mqtt_write_entry;
typedef struct { uint64_t id, accepted_ms, deadline; unsigned count; int active; char delivery[24], reason[128]; mqtt_write_entry entries[WRITES]; } mqtt_write;
typedef struct mqtt_reports mqtt_reports;   /* northbound, plugin_mqtt_report.inc */
typedef struct mqtt_controls mqtt_controls;   /* platform control, plugin_mqtt_control.inc */
struct plugin_mqtt {
    plugin_native_io io;
    mqtt_point points[POINTS]; uint32_t stale_mask; mqtt_write write; mqtt_reports *reports; mqtt_controls *controls;
    const char *readback_filters[POINTS]; uint32_t local_readback;
    void *owner;
    cJSON *definition,*config,*message;
    pc_tls *tls;
    pc_mqtt *mqtt;
    pc_tls_job *pending_job;
    pc_span trust[PC_TRUST_MAX];
    uint8_t *trust_bytes[PC_TRUST_MAX];
    size_t trust_count;
    uint8_t *will_payload;size_t will_size;
    uint64_t connection,deadline,retry_at,online_at,received,accepted,acknowledged;
    uint16_t subscribe_id[SUBSCRIPTIONS];
    unsigned confirmed,next_sub,address_count,address_index,backoff,attempts;
    unsigned last_publish_id,last_publish_qos;
    char addresses[PLUGIN_WORK_ADDRESSES][46],client_id[129],state[24],error[192],last_publish_key[49];
    int handle,sending,sent_mqtt,authenticated,connected,ready,dirty,trial,stopping,finished,last_acked,last_uncertain;
    uint64_t reported_at; char reported_state[24];   /* counters are reported at most every 250 ms (docs/94 §15.7) */
    int urgent;                    /* readings, writes, state: reported at once (other devices read them from the report) */
};
static const cJSON *get(const cJSON *o,const char *key) { return cJSON_GetObjectItemCaseSensitive(o,key); }
static const char *text(const cJSON *o,const char *key) { const cJSON *v=get(o,key); return cJSON_IsString(v)?v->valuestring:""; }
static int encrypted(const cJSON *cfg) { return strcmp(text(cfg,"transportSecurity"),"none")!=0; }
static pc_span span(const char *s) { return (pc_span){(const uint8_t *)s,strlen(s)}; }
static unsigned number(const cJSON *o,const char *key,unsigned fallback) { const cJSON *v=get(o,key); return cJSON_IsNumber(v)?(unsigned)v->valuedouble:fallback; }
static int fail(char *out,size_t size,const char *error) { snprintf(out,size,"%s",error); return 0; }
static int decode64(const char *input,uint8_t *out,size_t *size);
static int integer(const cJSON *o,const char *key,unsigned lo,unsigned hi) {
    const cJSON *v=get(o,key); return cJSON_IsNumber(v)&&isfinite(v->valuedouble)&&v->valuedouble>=lo&&v->valuedouble<=hi&&floor(v->valuedouble)==v->valuedouble;
}
static int entropy(void *unused,uint8_t *out,size_t size)
{
    (void)unused;
    while (size) {
        ssize_t n=getrandom(out,size,GRND_NONBLOCK);
        if (n<0&&errno==EINTR) continue;
        if (n<=0) return 0;
        out+=n; size-=(size_t)n;
    }
    return 1;
}
static int64_t wall_time(void *unused) { (void)unused; struct timespec t; return clock_gettime(CLOCK_REALTIME,&t)?-1:(int64_t)t.tv_sec; }
static int hostname(const char *host)
{
    uint8_t address[16];
    if (inet_pton(AF_INET,host,address)==1||inet_pton(AF_INET6,host,address)==1) return 1;
    size_t n=strlen(host),label=0;
    if (!n||n>253) return 0;
    for (size_t i=0;i<n;i++) {
        unsigned char c=(unsigned char)host[i];
        if (c=='.') { if (!label||host[i-1]=='-') return 0; label=0; continue; }
        if (!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-')||(!label&&c=='-')||++label>63) return 0;
    }
    return label&&host[n-1]!='-';
}
static int load_trust(const char *pem,pc_span *trust,uint8_t **bytes,size_t *count)
{
    pc_span input=span(pem); *count=0;
    while (input.size) {
        while (input.size&&isspace((unsigned char)*input.data)) { input.data++; input.size--; }
        if (!input.size) break;
        if (*count==PC_TRUST_MAX) return 0;
        uint8_t *der=malloc(PC_CERT_MAX); if (!der) return 0;
        size_t size=0,consumed=0; pc_certificate certificate; char error[160];
        if (!pc_certificate_pem(input,der,PC_CERT_MAX,&size,&consumed)||!consumed||
            !pc_certificate_parse((pc_span){der,size},&certificate,error,sizeof(error))) { free(der); return 0; }
        bytes[*count]=der; trust[(*count)++]=(pc_span){der,size}; input.data+=consumed; input.size-=consumed;
    }
    return *count!=0;
}
static void release_trust(uint8_t **bytes,size_t count) { for (size_t i=0;i<count;i++) free(bytes[i]); }
/* Field path into a JSON message: "data.temp", "values[0].v", "[2]"; "" is the whole message. */
static int path_valid(const char *path)
{
    const char *s=path;
    if (strlen(path)>128) return 0;
    while (*s) {
        if (*s=='[') { const char *d=s+1;while (*d>='0'&&*d<='9') d++;if (d==s+1||d-s>8||*d!=']') return 0;s=d+1; }
        else { size_t n=strcspn(s,".[]");if (!n) return 0;s+=n; }
        if (*s=='.') { s++;if (!*s||*s=='.'||*s=='[') return 0; }
        else if (*s&&*s!='[') return 0;
    }
    return 1;
}
static const cJSON *path_get(const cJSON *at,const char *path)
{
    char key[129];const char *s=path;
    while (at&&*s) {
        if (*s=='[') { char *end;long i=strtol(s+1,&end,10);at=cJSON_IsArray(at)?cJSON_GetArrayItem(at,(int)i):NULL;s=end+1; }
        else { size_t n=strcspn(s,".[");memcpy(key,s,n);key[n]=0;at=cJSON_IsObject(at)?cJSON_GetObjectItemCaseSensitive(at,key):NULL;s+=n; }
        if (*s=='.') s++;
    }
    return at;
}
/* MQTT filter match: + is one level, # the rest; $-topics only by an explicit first level. */
static int topic_matches(const char *filter,pc_span topic)
{
    if (topic.size&&*topic.data=='$'&&(*filter=='+'||*filter=='#')) return 0;
    for (;;) {
        if (*filter=='#') return 1;
        if (*filter=='+') { while (topic.size&&*topic.data!='/') { topic.data++;topic.size--; }filter++; }
        else while (*filter&&*filter!='/') {
            if (!topic.size||(uint8_t)*filter!=*topic.data) return 0;
            filter++;topic.data++;topic.size--;
        }
        if (!*filter) return !topic.size;
        if (!topic.size||*topic.data!='/') return !topic.size&&filter[1]=='#'&&!filter[2];
        filter++;topic.data++;topic.size--;
    }
}
static int topic_match(const char *filter,const char *topic) { return topic_matches(filter,span(topic)); }
static int mqtt_publish_local(plugin_mqtt *n,pc_span topic,pc_span payload,unsigned qos,unsigned retain,uint16_t *id)
{
    int result=pc_mqtt_publish(n->mqtt,topic,payload,qos,retain,id);
    if(result==1) for(unsigned i=0;i<POINTS;i++) {
        uint32_t bit=UINT32_C(1)<<i;
        if(n->readback_filters[i]&&!(n->local_readback&bit)&&topic_matches(n->readback_filters[i],topic)) {
            n->local_readback|=bit;n->dirty=n->urgent=1;
        }
    }
    return result;
}
static int text_value(const char *data,size_t size,int boolean,double *out)
{
    char buf[64];
    while (size&&isspace((unsigned char)*data)) { data++;size--; }
    while (size&&isspace((unsigned char)data[size-1])) size--;
    if (!size||size>=sizeof(buf)) return 0;
    memcpy(buf,data,size);buf[size]=0;
    if (boolean) {
        if (!strcasecmp(buf,"true")||!strcasecmp(buf,"on")) { *out=1;return 1; }
        if (!strcasecmp(buf,"false")||!strcasecmp(buf,"off")) { *out=0;return 1; }
    }
    char *end;double v=strtod(buf,&end);
    if (end==buf||*end||!isfinite(v)) return 0;
    *out=v;return 1;
}
/* The point's value in one message, or why there is none. */
static const char *point_value(const cJSON *p,const cJSON *json,pc_span payload,double *out)
{
    const char *path=text(p,"path");int boolean=!strcmp(text(p,"type"),"bool");const cJSON *v=json;double x=0;
    if (*path) { if (!json) return "消息不是 JSON";v=path_get(json,path);if (!v) return "消息中没有该字段"; }
    if (v) {
        if (cJSON_IsBool(v)) x=cJSON_IsTrue(v);
        else if (cJSON_IsNumber(v)) x=v->valuedouble;
        else if (!cJSON_IsString(v)||!text_value(v->valuestring,strlen(v->valuestring),boolean,&x)) return boolean?"字段不是开关量":"字段不是数值";
    } else if (!text_value((const char *)payload.data,payload.size,boolean,&x)) return boolean?"消息不是开关量":"消息不是数值";
    if (!isfinite(x)) return "字段不是数值";
    if (boolean) x=x!=0;
    else {
        const cJSON *scale=get(p,"scale"),*offset=get(p,"offset");
        x=x*(cJSON_IsNumber(scale)?scale->valuedouble:1)+(cJSON_IsNumber(offset)?offset->valuedouble:0);
        if (!isfinite(x)) return "换算后超出范围";
    }
    *out=x;return NULL;
}
static double real(const cJSON *o,const char *key,double fallback) { const cJSON *v=get(o,key); return cJSON_IsNumber(v)&&isfinite(v->valuedouble)?v->valuedouble:fallback; }
static const cJSON *publication_of(const cJSON *definition,const cJSON *point)
{
    const cJSON *e;cJSON_ArrayForEach(e,get(definition,"publications")) if (!strcmp(text(e,"key"),text(point,"publication"))) return e;
    return NULL;
}
static const cJSON *subscription_of(const cJSON *definition,const cJSON *point)
{
    const cJSON *e;cJSON_ArrayForEach(e,get(definition,"subscriptions")) if (!strcmp(text(e,"key"),text(point,"subscription"))) return e;
    return NULL;
}
static int readback_conflict(const cJSON *definition,const char *filter)
{
    const cJSON *e;cJSON_ArrayForEach(e,get(definition,"publications")) if (topic_match(filter,text(e,"topic"))) return 1;
    return 0;
}
/* A write template with ${value} (the device's own value: the reading converted back through scale and
 * offset; true/false for on/off) and ${timestamp} (gateway time, ms). 0 when invalid or too long. */
static size_t render(const char *template,int boolean,double raw,uint64_t now_ms,char *out,size_t cap)
{
    char value[32],stamp[24];size_t used=0;
    if (boolean) snprintf(value,sizeof(value),"%s",raw!=0?"true":"false");
    else { snprintf(value,sizeof(value),"%.15g",raw);if (strtod(value,NULL)!=raw) snprintf(value,sizeof(value),"%.17g",raw); }
    snprintf(stamp,sizeof(stamp),"%llu",(unsigned long long)now_ms);
    for (const char *s=template;*s;) {
        const char *piece=s;size_t n=1;
        if (!strncmp(s,"${value}",8)) { piece=value;n=strlen(value);s+=8; }
        else if (!strncmp(s,"${timestamp}",12)) { piece=stamp;n=strlen(stamp);s+=12; }
        else if (!strncmp(s,"${",2)) return 0;
        else s++;
        if (used+n>=cap) return 0;
        memcpy(out+used,piece,n);used+=n;
    }
    out[used]=0;return used;
}
/* Templates starting with { or [ must give valid JSON; anything else is sent as text (e.g. "${value}"). */
static int template_valid(const char *template,int boolean)
{
    char out[TEMPLATE_MAX*4];size_t size=strlen(template);
    if (!size||size>TEMPLATE_MAX||!strstr(template,"${value}")) return 0;
    if (!(size=render(template,boolean,1,(uint64_t)1000000000000ULL,out,sizeof(out)))) return 0;
    const char *s=out;while (isspace((unsigned char)*s)) s++;
    if (*s!='{'&&*s!='[') return 1;
    const char *end=NULL;cJSON *json=cJSON_ParseWithLengthOpts(out,size,&end,0);
    while (json&&end<out+size&&isspace((unsigned char)*end)) end++;
    int valid=json&&end==out+size;cJSON_Delete(json);return valid;
}
/* Moves the write on: confirmed by readback, still waiting for the broker or the device, or over because
 * the wait ran out (cause 0, or 3 when the caller gave up), the connection dropped (1) or the device stopped (2). */
static void write_update(plugin_mqtt *n,uint64_t now,int cause)
{
    mqtt_write *w=&n->write;if (!w->active) return;
    unsigned sent=0,confirmed=0,waiting=0,unknown=0,readback=0;
    for (unsigned i=0;i<w->count;i++) {
        const mqtt_write_entry *e=&w->entries[i];if (!e->sent) continue;
        sent++;confirmed+=(unsigned)e->confirmed;readback+=(unsigned)e->has_readback;
        if (e->qos&&!e->acked) waiting++;
        if (!e->confirmed&&!(e->qos&&e->acked)) unknown++;
    }
    const char *delivery=waiting?"pending_puback":"awaiting_readback";
    if (sent==w->count&&confirmed==sent) { delivery="device_confirmed";w->active=0; }
    else if (cause||now>=w->deadline) {
        const char *when=cause==1?"连接已断开":cause==2?"设备已停止":"等待读回超时";
        delivery=unknown?"uncertain":"not_confirmed";w->active=0;
        if (!w->reason[0]) {   /* a reason set earlier (some points not sent) stays */
            if (waiting) snprintf(w->reason,sizeof(w->reason),"%s，Broker 尚未确认，交付结果不确定",when);
            else if (unknown) snprintf(w->reason,sizeof(w->reason),"%s：QoS 0 没有 Broker 确认，也没有读回写入值",when);
            else snprintf(w->reason,sizeof(w->reason),"%s：%s",when,cause==1||cause==2?"未能读回设备的值":readback?"设备报告的值与写入值不一致":"没有收到该点位的新消息");
        }
    }
    for (unsigned i=0;i<w->count;i++) {   /* each point keeps the result of its own last write */
        const mqtt_write_entry *e=&w->entries[i];mqtt_point *s=&n->points[e->point];
        snprintf(s->write_result,sizeof(s->write_result),"%s",!e->sent?"not_sent":e->confirmed?"device_confirmed":delivery);
    }
    if (strcmp(w->delivery,delivery)||!w->active) { snprintf(w->delivery,sizeof(w->delivery),"%s",delivery);n->dirty=n->urgent=1; }
}
/* A message on the point's own subscription is the device's report: it confirms the write when it
 * carries the written value. */
static void write_readback(plugin_mqtt *n,unsigned point,double value)
{
    mqtt_write *w=&n->write;
    for (unsigned i=0;w->active&&i<w->count;i++) {
        mqtt_write_entry *e=&w->entries[i];if (!e->sent||e->confirmed||e->point!=point) continue;
        e->has_readback=1;e->readback=value;
        e->confirmed=fabs(value-e->target)<=1e-9*fabs(e->target);
    }
}
#include "plugin_mqtt_report.inc"
#include "plugin_mqtt_control.inc"
/* Every point bound to a subscription matching the topic takes this message (last one wins). */
static void parse_points(plugin_mqtt *n,const char *topic,pc_span payload,int fresh_readback)
{
    const cJSON *points=get(n->definition,"points"),*p;
    if (!cJSON_GetArraySize(points)) return;
    plugin_observation rows[POINTS];size_t count=0;unsigned i=0;cJSON *json=NULL;int parsed=0;
    struct timespec t;clock_gettime(CLOCK_REALTIME,&t);
    uint64_t mono=(uint64_t)gw_now_ms(),wall=(uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
    cJSON_ArrayForEach(p,points) {
        if (i>=POINTS) break;
        mqtt_point *s=&n->points[i++];const cJSON *sub=subscription_of(n->definition,p);
        if (!sub||!topic_match(text(sub,"topic"),topic)) continue;
        if (!parsed) { parsed=1;json=cJSON_ParseWithLength((const char *)payload.data,payload.size); }
        double v=0;const char *why=point_value(p,json,payload,&v);
        s->revision++;s->observed_ms=mono;s->timestamp_ms=wall;s->has=!why;s->value=why?0:v;
        s->quality=why?PC_VALUE_BAD:PC_VALUE_GOOD;snprintf(s->status,sizeof(s->status),"%s",why?why:"ok");
        if (!why&&fresh_readback&&!(n->local_readback&(UINT32_C(1)<<(i-1)))) write_readback(n,i-1,v);
        rows[count++]=(plugin_observation){.key=text(p,"key"),.has_value=s->has,.value=s->value,.quality=s->quality,.mono_ms=mono,.notification=1};
    }
    cJSON_Delete(json);write_update(n,mono,0);
    if (count) { n->dirty=n->urgent=1;if (n->io.observe&&!n->trial) n->io.observe(n->owner,rows,count); }
}
/* Points not refreshed within staleAfter seconds, or while the connection is down, show their last
 * value as stale. */
static uint32_t stale_points(const plugin_mqtt *n,uint64_t now)
{
    uint32_t mask=0;unsigned limit=number(n->config,"staleAfter",0);
    for (unsigned i=0;i<POINTS&&i<(unsigned)cJSON_GetArraySize(get(n->definition,"points"));i++) {
        const mqtt_point *s=&n->points[i];
        if (s->revision&&(!n->ready||(limit&&now-s->observed_ms>(uint64_t)limit*1000))) mask|=1u<<i;
    }
    return mask;
}
int plugin_mqtt_validate(const cJSON *definition,char *error,size_t size,int draft)
{
    unsigned total=0;
    const char *fields[]={"subscriptions","publications"};
    for (unsigned kind=0;kind<2;kind++) {
        const cJSON *list=get(definition,fields[kind]),*entry;
        if (list&&!cJSON_IsArray(list)) return fail(error,size,"MQTT 主题配置须为数组");
        int count=cJSON_GetArraySize(list),index=0;
        if (count>(int)TOPICS) return fail(error,size,"订阅和发布分别最多 16 个主题");
        total+=(unsigned)count;
        cJSON_ArrayForEach(entry,list) {
            const char *key=text(entry,"key"),*topic=text(entry,"topic"),*name=text(entry,"name");
            if (!*key||strlen(key)>48||strspn(key,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")!=strlen(key)||
                !*name||strlen(name)>96||strlen(topic)>256||!pc_mqtt_topic(span(topic),kind==0)||!integer(entry,"qos",0,1))
                return fail(error,size,"请填写主题名称、唯一英文标识、合法主题和 QoS 0 或 1");
            for (int i=0;i<index;i++) if (!strcmp(key,text(cJSON_GetArrayItem(list,i),"key"))) return fail(error,size,"同类主题标识不能重复");
            if (get(entry,"retain")&&!cJSON_IsBool(get(entry,"retain"))) return fail(error,size,"retain 须为布尔值");
            index++;
        }
    }
    if (!total) return fail(error,size,"至少配置一个订阅或发布主题");
    const cJSON *points=get(definition,"points"),*p;int index=0;
    if (points&&!cJSON_IsArray(points)) return fail(error,size,"MQTT 点位配置须为数组");
    if (cJSON_GetArraySize(points)>(int)POINTS) return fail(error,size,"最多 32 个点位");
    cJSON_ArrayForEach(p,points) {
        const char *key=text(p,"key"),*name=text(p,"name"),*type=text(p,"type");
        if (!pc_value_key(key)||strlen(key)>48||!*name||strlen(name)>96||strlen(text(p,"unit"))>32||(get(p,"unit")&&!cJSON_IsString(get(p,"unit"))))
            return fail(error,size,"请填写点位名称、唯一英文标识，单位不超过 32 个字符");
        for (int i=0;i<index;i++) if (!strcmp(key,text(cJSON_GetArrayItem(points,i),"key"))) return fail(error,size,"点位标识不能重复");
        const cJSON *sub=subscription_of(definition,p);
        if (!sub) return fail(error,size,"每个点位须选择一个订阅主题");
        if ((get(p,"path")&&!cJSON_IsString(get(p,"path")))||!path_valid(text(p,"path"))) return fail(error,size,"字段路径格式无效，例如 data.temp 或 values[0]");
        if (*type&&strcmp(type,"float64")&&strcmp(type,"bool")) return fail(error,size,"点位类型须为数值或开关量");
        for (const char *const *k=(const char *const[]){"scale","offset",NULL};*k;k++) {
            const cJSON *v=get(p,*k);if (v&&(!cJSON_IsNumber(v)||!isfinite(v->valuedouble))) return fail(error,size,"倍率和偏移须为数字");
        }
        if (get(p,"writable")&&!cJSON_IsBool(get(p,"writable"))) return fail(error,size,"点位写入设置无效");
        if (cJSON_IsTrue(get(p,"writable"))) {   /* southbound write: a publication, a template, a readback wait */
            if (!publication_of(definition,p)) return fail(error,size,"可写点位须选择一个发布主题");
            if (draft&&readback_conflict(definition,text(sub,"topic"))) return fail(error,size,"可写点位的读回订阅须与本机发布主题分开");
            if (!cJSON_IsString(get(p,"template"))||!template_valid(text(p,"template"),!strcmp(type,"bool")))
                return fail(error,size,"消息模板须包含 ${value}，只能使用 ${value} 和 ${timestamp}，最长 512 字节；以 { 或 [ 开头时须是有效 JSON");
            if (get(p,"confirmSeconds")&&!integer(p,"confirmSeconds",1,15)) return fail(error,size,"等待读回须为 1 至 15 秒");
            if (strcmp(type,"bool")&&real(p,"scale",1)==0) return fail(error,size,"可写点位的倍率不能为 0");
        }
        index++;
    }
    return 1;
}
int plugin_mqtt_config(const cJSON *config,char *error,size_t size)
{
    const cJSON *security=get(config,"transportSecurity");
    if(security&&(!cJSON_IsString(security)||(strcmp(security->valuestring,"tls")&&strcmp(security->valuestring,"none"))))
        return fail(error,size,"请选择 TLS 或 TCP 明文通信模式");
    const cJSON *device=get(get(config,"channels"),"device");
    if (strcmp(text(device,"transport"),"tcp")||cJSON_IsTrue(get(device,"listen"))||
        !hostname(text(device,"host"))||!integer(device,"port",1,65535)) return fail(error,size,"请填写 MQTT 服务器地址和端口");
    const char *name=text(config,"serverName"),*client=text(config,"clientId");
    if ((*name&&!hostname(name))||strlen(client)>128||(*client&&!pc_mqtt_utf8(span(client)))) return fail(error,size,"TLS 服务身份或客户端 ID 无效");
    if (get(config,"staleAfter")&&!integer(config,"staleAfter",0,86400)) return fail(error,size,"数据超时须为 0 至 86400 秒");
    if (!integer(config,"keepAlive",1,3600)||!integer(config,"timeoutMs",1000,30000)||
        !integer(config,"reconnectMinMs",200,60000)||!integer(config,"reconnectMaxMs",200,300000)||
        number(config,"reconnectMinMs",0)>number(config,"reconnectMaxMs",0)) return fail(error,size,"请检查心跳、超时及重连间隔");
    const char *user=text(config,"username"),*password=text(config,"password"),*pem=text(config,"caCertificate");
    if ((get(config,"username")&&!cJSON_IsString(get(config,"username")))||
        (get(config,"password")&&!cJSON_IsString(get(config,"password")))||strlen(user)>256||
        strlen(password)>1024||(*user&&!pc_mqtt_utf8(span(user)))||(*password&&!*user)) return fail(error,size,"用户名或密码格式无效");
    const cJSON *will=get(config,"will");
    if(will&&(!cJSON_IsObject(will)||!cJSON_IsBool(get(will,"enabled")))) return fail(error,size,"遗嘱设置须包含启用开关");
    if(cJSON_IsTrue(get(will,"enabled"))) {
        const char *topic=text(will,"topic"),*payload=text(will,"payload"),*encoding=text(will,"encoding");
        if(!cJSON_IsString(get(will,"topic"))||strlen(topic)>256||!pc_mqtt_topic(span(topic),0)||
           !cJSON_IsString(get(will,"payload"))||!cJSON_IsString(get(will,"encoding"))||
           (strcmp(encoding,"utf8")&&strcmp(encoding,"base64"))||!integer(will,"qos",0,1)||!cJSON_IsBool(get(will,"retain")))
            return fail(error,size,"请填写有效遗嘱主题、消息编码、QoS 和保留设置");
        uint8_t bytes[PAYLOAD_MAX];size_t decoded=0;
        int valid=!strcmp(encoding,"base64")?decode64(payload,bytes,&decoded):strlen(payload)<=PAYLOAD_MAX;
        pc_wipe(bytes,sizeof(bytes));
        if(!valid) return fail(error,size,"遗嘱消息须为有效文本或规范 Base64，解码后最多 8 KiB");
    }
    if(!reports_valid(config,error,size)||!controls_valid(config,error,size)) return 0;
    if(!encrypted(config)) return 1;
    if (!*pem||strlen(pem)>PEM_MAX) return fail(error,size,"请导入不超过 16 KiB 的 PEM CA 证书");
    pc_span trust[PC_TRUST_MAX]={0}; uint8_t *bytes[PC_TRUST_MAX]={0}; size_t count=0;
    int valid=load_trust(pem,trust,bytes,&count); release_trust(bytes,count);
    return valid?1:fail(error,size,"CA 证书格式或算法不支持，当前支持 RSA/SHA-256 证书");
}
cJSON *plugin_mqtt_schema(void)
{
    cJSON *schema=cJSON_Parse("{\"type\":\"object\",\"required\":[\"channels\",\"keepAlive\",\"timeoutMs\",\"reconnectMinMs\",\"reconnectMaxMs\"],\"properties\":{"
        "\"transportSecurity\":{\"type\":\"string\",\"title\":\"通信模式\",\"enum\":[\"tls\",\"none\"],\"enumNames\":[\"TLS（加密）\",\"TCP（明文）\"],\"default\":\"none\"},"
        "\"channels\":{\"type\":\"object\",\"title\":\"MQTT 服务器\",\"required\":[\"device\"],\"properties\":{\"device\":{\"type\":\"object\",\"required\":[\"transport\",\"host\",\"port\"],\"properties\":{\"transport\":{\"type\":\"string\",\"title\":\"传输方式\",\"enum\":[\"tcp\"],\"default\":\"tcp\"},\"host\":{\"type\":\"string\",\"title\":\"服务器地址\",\"maxLength\":253},\"port\":{\"type\":\"integer\",\"title\":\"端口\",\"minimum\":1,\"maximum\":65535,\"default\":1883}}}}},"
        "\"serverName\":{\"type\":\"string\",\"title\":\"TLS 服务身份\",\"description\":\"留空使用服务器地址；通过 IP 连接时可填写证书中的 DNS 名称。\",\"maxLength\":253},"
        "\"caCertificate\":{\"type\":\"string\",\"title\":\"受信任 CA 证书\",\"format\":\"certificate-pem\",\"maxLength\":16384,\"description\":\"导入 PEM 文件，最多 4 张 RSA/SHA-256 证书；连接始终验证证书与服务身份。\"},"
        "\"clientId\":{\"type\":\"string\",\"title\":\"客户端 ID\",\"description\":\"留空按设备实例自动生成，断线重连时保持一致。\",\"maxLength\":128},"
        "\"username\":{\"type\":\"string\",\"title\":\"用户名\",\"maxLength\":256},"
        "\"password\":{\"type\":\"string\",\"title\":\"密码\",\"format\":\"password\",\"writeOnly\":true,\"maxLength\":1024,\"description\":\"已保存密码不会回显；留空保留原密码。\"},"
        "\"clearPassword\":{\"type\":\"boolean\",\"title\":\"清除已保存密码\",\"default\":false},"
        "\"will\":{\"type\":\"object\",\"title\":\"异常离线通知（遗嘱）\",\"format\":\"mqtt-will\",\"description\":\"连接异常断开时由 Broker 发布；正常停止不发送。验证连接时不注册遗嘱。\"},"
        "\"reports\":{\"type\":\"array\",\"title\":\"数据上报\",\"format\":\"mqtt-reports\",\"maxItems\":16,\"items\":{\"type\":\"object\"},\"description\":\"把网关上其他设备的点位按自定义消息模板发布到平台：一台设备一条消息，定时发送，也可在变化时立即发送；断线期间的消息存到磁盘，重连后补发。\"},"
        "\"controls\":{\"type\":\"array\",\"title\":\"平台控制\",\"format\":\"mqtt-controls\",\"maxItems\":32,\"items\":{\"type\":\"object\"},\"description\":\"订阅平台的控制主题，把命令里的值写到明确允许的点位，并按回执模板回复最终结果；没加进规则的点位平台写不了。\"},"
        "\"spoolMb\":{\"type\":\"integer\",\"title\":\"断线缓存（MB）\",\"minimum\":8,\"maximum\":1024,\"default\":64,\"description\":\"断线期间待发消息最多占用的磁盘空间；满了先丢最旧的。根分区剩余不足 10% 时不再缓存。\"},"
        "\"staleAfter\":{\"type\":\"integer\",\"title\":\"数据超时（秒）\",\"minimum\":0,\"maximum\":86400,\"default\":0,\"description\":\"点位超过这个时间没有收到新消息时标为数据过期；0 表示不判断。连接断开时点位总是标为过期。\"},"
        "\"keepAlive\":{\"type\":\"integer\",\"title\":\"心跳间隔（秒）\",\"minimum\":1,\"maximum\":3600,\"default\":60},"
        "\"timeoutMs\":{\"type\":\"integer\",\"title\":\"握手与响应超时（毫秒）\",\"minimum\":1000,\"maximum\":30000,\"default\":10000},"
        "\"reconnectMinMs\":{\"type\":\"integer\",\"title\":\"初始重连间隔（毫秒）\",\"minimum\":200,\"maximum\":60000,\"default\":1000},"
        "\"reconnectMaxMs\":{\"type\":\"integer\",\"title\":\"最大重连间隔（毫秒）\",\"minimum\":200,\"maximum\":300000,\"default\":60000}}}");
    cJSON *properties=cJSON_GetObjectItemCaseSensitive(schema,"properties");
    cJSON_AddItemToObject(cJSON_GetObjectItemCaseSensitive(properties,"caCertificate"),"visibleWhen",cJSON_Parse("{\"key\":\"transportSecurity\",\"values\":[\"tls\"]}"));
    cJSON_AddBoolToObject(cJSON_GetObjectItemCaseSensitive(properties,"caCertificate"),"requiredWhenVisible",1);
    cJSON_AddItemToObject(cJSON_GetObjectItemCaseSensitive(properties,"serverName"),"visibleWhen",cJSON_Parse("{\"key\":\"transportSecurity\",\"values\":[\"tls\"]}"));
    cJSON *channels=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(properties,"channels"),"properties");
    cJSON *device=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(channels,"device"),"properties");
    cJSON_AddBoolToObject(cJSON_GetObjectItemCaseSensitive(device,"port"),"mqttPort",1);
    return schema;
}
static void state(plugin_mqtt *n,const char *value) { if (strcmp(n->state,value)) { snprintf(n->state,sizeof(n->state),"%s",value); n->dirty=n->urgent=1; } }
static void report(plugin_mqtt *n,int verified)
{
    cJSON *out=cJSON_CreateObject();
    cJSON_AddStringToObject(out,"protocol","mqtt-client"); cJSON_AddStringToObject(out,"state",n->state);
    cJSON_AddBoolToObject(out,"ok",n->ready); cJSON_AddBoolToObject(out,"tlsAuthenticated",encrypted(n->config)&&n->authenticated);
    cJSON_AddStringToObject(out,"transportSecurity",encrypted(n->config)?"tls":"none");
    cJSON_AddBoolToObject(out,"mqttConnected",n->connected); cJSON_AddStringToObject(out,"clientId",n->client_id);
    cJSON_AddNumberToObject(out,"subscriptionsConfirmed",n->confirmed);
    cJSON_AddNumberToObject(out,"subscriptionCount",cJSON_GetArraySize(get(n->definition,"subscriptions"))+(n->controls?(int)n->controls->filter_count:0));
    cJSON_AddNumberToObject(out,"connectionAttempts",n->attempts); cJSON_AddNumberToObject(out,"messagesReceived",(double)n->received);
    cJSON_AddNumberToObject(out,"publishesAccepted",(double)n->accepted); cJSON_AddNumberToObject(out,"publishesAcknowledged",(double)n->acknowledged);
    cJSON_AddNumberToObject(out,"timestamp",(double)time(NULL));
    cJSON_AddBoolToObject(out,"willEnabled",!n->trial&&cJSON_IsTrue(get(get(n->config,"will"),"enabled")));
    if (n->error[0]) cJSON_AddStringToObject(out,"error",n->error);
    reports_status(n,out);controls_status(n,out);
    if (n->message) cJSON_AddItemToObject(out,"message",cJSON_Duplicate(n->message,1));
    const cJSON *points=get(n->definition,"points"),*p;
    if (cJSON_GetArraySize(points)) {   /* the points as channels, like every other acquisition protocol */
        cJSON *rows=cJSON_AddArrayToObject(out,"channels");uint64_t now=(uint64_t)gw_now_ms();unsigned i=0;
        n->stale_mask=stale_points(n,now);
        cJSON_ArrayForEach(p,points) {
            if (i>=POINTS) break;
            uint32_t bit=UINT32_C(1)<<i;
            const mqtt_point *s=&n->points[i++];int stale=(n->stale_mask&bit)!=0;cJSON *r=cJSON_CreateObject();
            cJSON_AddStringToObject(r,"key",text(p,"key"));cJSON_AddStringToObject(r,"name",text(p,"name"));cJSON_AddStringToObject(r,"unit",text(p,"unit"));
            cJSON_AddStringToObject(r,"type",!strcmp(text(p,"type"),"bool")?"bool":"float64");
            cJSON_AddStringToObject(r,"subscription",text(p,"subscription"));cJSON_AddStringToObject(r,"path",text(p,"path"));
            if (!s->has) cJSON_AddNullToObject(r,"value");
            else if (!strcmp(text(p,"type"),"bool")) cJSON_AddBoolToObject(r,"value",s->value!=0);else cJSON_AddNumberToObject(r,"value",s->value);
            const char *quality=!s->revision?"bad":stale&&s->has?"stale":s->quality==PC_VALUE_GOOD?"good":"bad";
            cJSON_AddStringToObject(r,"quality",quality);
            cJSON_AddStringToObject(r,"status",!s->revision?"等待消息":stale&&s->has?(n->ready?"数据过期":"连接已断开，显示最后读数"):s->status);
            cJSON_AddNumberToObject(r,"timestampMs",(double)s->timestamp_ms);cJSON_AddNumberToObject(r,"ageMs",(double)(s->revision&&now>=s->observed_ms?now-s->observed_ms:0));
            cJSON_AddNumberToObject(r,"revision",(double)s->revision);cJSON_AddBoolToObject(r,"writable",cJSON_IsTrue(get(p,"writable"))&&!(n->local_readback&bit));
            if (s->written_ms) {   /* this point's own last write */
                cJSON_AddStringToObject(r,"writeResult",s->write_result);cJSON_AddNumberToObject(r,"writtenAtMs",(double)s->written_ms);
                if (!strcmp(text(p,"type"),"bool")) cJSON_AddBoolToObject(r,"writeValue",s->write_value!=0);else cJSON_AddNumberToObject(r,"writeValue",s->write_value);
            }
            cJSON_AddItemToArray(rows,r);
        }
    }
    if (n->last_publish_key[0]) {
        cJSON *p=cJSON_CreateObject(); cJSON_AddStringToObject(p,"key",n->last_publish_key);
        cJSON_AddNumberToObject(p,"id",n->last_publish_id); cJSON_AddNumberToObject(p,"qos",n->last_publish_qos);
        cJSON_AddBoolToObject(p,"acknowledged",n->last_acked); cJSON_AddItemToObject(out,"lastPublish",p);
        cJSON_AddStringToObject(p,"delivery",n->last_acked?"broker_acknowledged":n->last_uncertain?"uncertain":n->last_publish_qos?"pending_puback":"unconfirmed");
    }
    if (n->write.id) {
        const mqtt_write *w=&n->write;cJSON *o=cJSON_AddObjectToObject(out,"lastWrite"),*values=cJSON_AddArrayToObject(o,"values");
        cJSON_AddNumberToObject(o,"requestId",(double)w->id);cJSON_AddStringToObject(o,"delivery",w->delivery);
        cJSON_AddNumberToObject(o,"timestampMs",(double)w->accepted_ms);if (w->reason[0]) cJSON_AddStringToObject(o,"reason",w->reason);
        for (unsigned i=0;i<w->count;i++) {
            const mqtt_write_entry *e=&w->entries[i];const cJSON *p=cJSON_GetArrayItem(points,(int)e->point);int boolean=!strcmp(text(p,"type"),"bool");
            cJSON *v=cJSON_CreateObject();cJSON_AddStringToObject(v,"key",text(p,"key"));
            if (boolean) cJSON_AddBoolToObject(v,"value",e->target!=0);else cJSON_AddNumberToObject(v,"value",e->target);
            cJSON_AddBoolToObject(v,"sent",e->sent);cJSON_AddNumberToObject(v,"qos",e->qos);
            cJSON_AddBoolToObject(v,"brokerAcknowledged",e->qos&&e->acked);cJSON_AddBoolToObject(v,"confirmed",e->confirmed);
            if (!e->has_readback) cJSON_AddNullToObject(v,"readback");
            else if (boolean) cJSON_AddBoolToObject(v,"readback",e->readback!=0);else cJSON_AddNumberToObject(v,"readback",e->readback);
            cJSON_AddItemToArray(values,v);
        }
    }
    n->io.report(n->owner,out,verified); n->dirty=n->urgent=0; n->reported_at=(uint64_t)gw_now_ms(); snprintf(n->reported_state,sizeof(n->reported_state),"%s",n->state);
}
/* Under load the counters change hundreds of times a second and the page reads at most every 100 ms: a state
 * change reports at once, counters at most every 250 ms; the pump runs again within 50 ms. */
static void report_due(plugin_mqtt *n)
{
    if (n->dirty && !n->finished && (n->urgent || n->trial || strcmp(n->reported_state, n->state) || (uint64_t)gw_now_ms() - n->reported_at >= 250)) report(n,0);
}
void plugin_mqtt_flush(plugin_mqtt *n) { if (n && n->dirty && !n->finished) report(n,0); }   /* read_status sees the present */
size_t plugin_mqtt_goodbye(plugin_mqtt *n,uint8_t *out,size_t cap,int *handle)
{
    *handle=0;
    if (!n||!n->mqtt||n->handle<=0) return 0;
    enum pc_mqtt_state st=pc_mqtt_status(n->mqtt);
    if (st==PC_MQTT_ONLINE&&pc_mqtt_disconnect_now(n->mqtt)!=1) return 0;   /* no room behind the queue */
    else if (st!=PC_MQTT_ONLINE&&st!=PC_MQTT_STOPPED) return 0;
    pc_span bytes=pc_mqtt_output(n->mqtt);
    if (encrypted(n->config)) {
        if (!n->tls||pc_tls_status(n->tls)!=PC_TLS_OPEN) return 0;
        while (bytes.size) {
            pc_span chunk=bytes; if (chunk.size>16384) chunk.size=16384;
            if (pc_tls_write(n->tls,chunk)!=1||pc_mqtt_written(n->mqtt,chunk.size)!=1) return 0;
            bytes=pc_mqtt_output(n->mqtt);
        }
        bytes=pc_tls_output(n->tls);
    }
    if (!bytes.size||bytes.size>cap) return 0;
    memcpy(out,bytes.data,bytes.size); *handle=n->handle; return bytes.size;
}
static void disconnect(plugin_mqtt *n)
{
    if (n->handle>0) n->io.close(n->owner,n->handle);
    n->handle=0; n->sending=n->sent_mqtt=0; n->pending_job=NULL;
    for (unsigned i=0;i<n->write.count;i++) n->write.entries[i].packet=0;
    pc_tls_free(n->tls); n->tls=NULL; pc_mqtt_free(n->mqtt); n->mqtt=NULL;
    if(n->controls) memset(n->controls->packets,0,sizeof(n->controls->packets));
}
/* Wake for the connection or for the next report, whichever is first. */
static void arm(plugin_mqtt *n,uint64_t now,unsigned ms) { unsigned w=reports_wait(n,now); n->io.timer(n->owner,ms<w?ms:w); }
static void failed(plugin_mqtt *n,const char *error)
{
    char message[sizeof(n->error)]; snprintf(message,sizeof(message),"%s",error);
    memcpy(n->error,message,sizeof(n->error)); n->io.status(n->owner,n->error);
    if(n->last_publish_qos&&!n->last_acked&&n->last_publish_key[0]) n->last_uncertain=1;
    write_update(n,(uint64_t)gw_now_ms(),1);reports_lost(n);
    disconnect(n); n->authenticated=n->connected=n->ready=0; n->dirty=n->urgent=1;
    if (n->trial) { state(n,"failed"); report(n,-1); return; }
    if (n->stopping) { n->finished=1; n->io.finished(n->owner); return; }
    state(n,"retrying");
    if (!n->backoff) n->backoff=number(n->config,"reconnectMinMs",1000);
    uint8_t jitter=0; (void)entropy(NULL,&jitter,1);
    unsigned delay=n->backoff+(unsigned)jitter*n->backoff/1024;
    unsigned maximum=number(n->config,"reconnectMaxMs",60000); if (delay>maximum) delay=maximum;
    n->retry_at=(uint64_t)gw_now_ms()+delay; n->backoff=n->backoff>maximum/2?maximum:n->backoff*2;
    report(n,0); arm(n,(uint64_t)gw_now_ms(),delay);
}
static char *base64(pc_span bytes)
{
    static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out=malloc((bytes.size+2)/3*4+1); if (!out) return NULL; size_t at=0;
    for (size_t i=0;i<bytes.size;i+=3) {
        unsigned v=(unsigned)bytes.data[i]<<16; if (i+1<bytes.size) v|=(unsigned)bytes.data[i+1]<<8; if (i+2<bytes.size) v|=bytes.data[i+2];
        out[at++]=alphabet[v>>18]; out[at++]=alphabet[(v>>12)&63]; out[at++]=i+1<bytes.size?alphabet[(v>>6)&63]:'='; out[at++]=i+2<bytes.size?alphabet[v&63]:'=';
    }
    out[at]=0; return out;
}
static int mqtt_event(void *context,const pc_mqtt_event *event)
{
    plugin_mqtt *n=context; n->dirty=1;
    if (event->type==PC_MQTT_CONNECTED) { n->connected=1; state(n,"subscribing"); }
    else if (event->type==PC_MQTT_SUBSCRIBED) {
        if (event->code==128) { snprintf(n->error,sizeof(n->error),"MQTT 服务器拒绝主题订阅"); return 0; }
        for (unsigned i=0;i<SUBSCRIPTIONS;i++) if (n->subscribe_id[i]==event->id) { n->subscribe_id[i]=0; n->confirmed++; break; }
    } else if (event->type==PC_MQTT_PUBLISHED) {
        n->acknowledged++;
        if (event->id&&n->last_publish_qos&&!n->last_uncertain&&!n->last_acked&&event->id==n->last_publish_id) n->last_acked=n->urgent=1;
        for (unsigned i=0;event->id&&i<n->write.count;i++) {
            mqtt_write_entry *e=&n->write.entries[i];
            if (e->packet==event->id) { e->acked=n->urgent=1; e->packet=0; }
        }
        write_update(n,(uint64_t)gw_now_ms(),0);reports_acknowledged(n,event->id);
    } else if (event->type==PC_MQTT_REFUSED) snprintf(n->error,sizeof(n->error),"MQTT 服务器拒绝连接，返回码 %u",event->code);
    else if (event->type==PC_MQTT_MESSAGE) {
        char *topic=malloc(event->topic.size+1),*payload=base64(event->payload);
        if (!topic||!payload) { free(topic); free(payload); return 0; }
        memcpy(topic,event->topic.data,event->topic.size); topic[event->topic.size]=0;
        cJSON_Delete(n->message); n->message=cJSON_CreateObject();
        cJSON_AddStringToObject(n->message,"topic",topic); cJSON_AddStringToObject(n->message,"encoding","base64");
        cJSON_AddStringToObject(n->message,"payload",payload); cJSON_AddNumberToObject(n->message,"bytes",(double)event->payload.size);
        cJSON_AddNumberToObject(n->message,"qos",event->qos); cJSON_AddBoolToObject(n->message,"retain",event->retain);
        cJSON_AddBoolToObject(n->message,"duplicate",event->duplicate); cJSON_AddNumberToObject(n->message,"timestamp",(double)time(NULL));
        /* A retained or retransmitted report can predate the write, even if
         * this client first sees it now. It still updates the telemetry. */
        parse_points(n,topic,event->payload,!event->retain&&!event->duplicate);
        if (!n->stopping) controls_message(n,topic,event->payload,event->retain,event->id,event->duplicate);
        free(topic); free(payload); n->received++;
    }
    return 1;
}
/* More than the receive queue at once (a platform commanding thousands of devices): take it in pieces and work
 * off complete packets in between, instead of failing the connection (docs/94 §15.6). */
static int feed(plugin_mqtt *n,pc_span bytes)
{
    while (n->mqtt&&bytes.size) {
        size_t room=pc_mqtt_input_room(n->mqtt),take=bytes.size<room?bytes.size:room;
        if (take) { if (pc_mqtt_input(n->mqtt,(pc_span){bytes.data,take})!=1) return 0; bytes.data+=take; bytes.size-=take; }
        if (!bytes.size) break;
        if (pc_mqtt_step(n->mqtt,(uint64_t)gw_now_ms(),64)<0||!pc_mqtt_input_room(n->mqtt)) return 0;
    }
    return n->mqtt!=NULL;
}
static int plaintext(void *context,pc_span bytes) { return feed(context,bytes); }
static void pump(plugin_mqtt *n);
static void connect_address(plugin_mqtt *n)
{
    n->handle=n->io.open_host(n->owner,n->addresses[n->address_index]);
    if (n->handle<=0) {
        if (++n->address_index<n->address_count) { connect_address(n); return; }
        failed(n,"MQTT TCP 连接失败"); return;
    }
    state(n,"connecting"); n->io.timer(n->owner,50);
}
static void begin(plugin_mqtt *n)
{
    n->connection++; n->attempts++; n->address_count=n->address_index=0; n->next_sub=n->confirmed=0;
    memset(n->subscribe_id,0,sizeof(n->subscribe_id)); n->ready=n->authenticated=n->connected=0;
    n->error[0]=0; n->dirty=n->urgent=1; n->deadline=(uint64_t)gw_now_ms()+number(n->config,"timeoutMs",10000);
    const char *host=text(get(get(n->config,"channels"),"device"),"host"); uint8_t bytes[16];
    if (inet_pton(AF_INET,host,bytes)==1||inet_pton(AF_INET6,host,bytes)==1) { strcpy(n->addresses[0],host); n->address_count=1; connect_address(n); }
    else {
        plugin_work_item *item=calloc(1,sizeof(*item));
        if (!item) { failed(n,"DNS 作业分配失败"); return; }
        item->kind=PLUGIN_WORK_DNS; item->connection=n->connection; strcpy(item->host,host);
        if (!n->io.work(n->owner,item)) { plugin_work_item_free(item); failed(n,"握手工作队列已满"); return; }
        state(n,"resolving"); n->io.timer(n->owner,50);
    }
    if (n->dirty) report(n,0);
}
static void start_transport(plugin_mqtt *n)
{
    pc_mqtt_config mqtt={0}; mqtt.client_id=span(n->client_id); mqtt.clean_session=1;
    if (*text(n->config,"username")) mqtt.username=span(text(n->config,"username"));
    if (*text(n->config,"password")) mqtt.password=span(text(n->config,"password"));
    const cJSON *will=get(n->config,"will");
    if(!n->trial&&cJSON_IsTrue(get(will,"enabled"))) {
        mqtt.will_topic=span(text(will,"topic"));mqtt.will_payload=(pc_span){n->will_payload,n->will_size};
        mqtt.will_qos=number(will,"qos",0);mqtt.will_retain=cJSON_IsTrue(get(will,"retain"));
    }
    mqtt.keep_alive=(uint16_t)number(n->config,"keepAlive",60); mqtt.timeout_ms=number(n->config,"timeoutMs",10000);
    mqtt.event=mqtt_event; mqtt.owner=n; n->mqtt=pc_mqtt_new(&mqtt);
    if(!n->mqtt) { failed(n,"MQTT 客户端初始化失败");return; }
    if(!encrypted(n->config)) { state(n,"mqtt_connecting");pump(n);return; }
    pc_tls_config tls={0}; const char *name=text(n->config,"serverName");
    tls.server_name=*name?name:text(get(get(n->config,"channels"),"device"),"host");
    tls.trust_count=n->trust_count; memcpy(tls.trust,n->trust,sizeof(tls.trust));
    tls.wall_time=wall_time; tls.random=entropy; tls.plaintext=plaintext; tls.plaintext_owner=n;
    n->tls=pc_tls_new(&tls);
    if (!n->mqtt||!n->tls||pc_tls_start(n->tls)!=1) { failed(n,"TLS 客户端初始化失败"); return; }
    state(n,"tls_handshake"); pump(n);
}
static void pump(plugin_mqtt *n)
{
    if (!n->mqtt) return;
    uint64_t now=(uint64_t)gw_now_ms();
    write_update(n,now,0);reports_tick(n,now);
    if (!n->ready&&!n->stopping&&now>=n->deadline) { failed(n,"MQTT 握手或订阅超时"); return; }
    int secure=encrypted(n->config);
    enum pc_tls_state tls_state=secure?pc_tls_status(n->tls):PC_TLS_OPEN;
    if (tls_state==PC_TLS_FAILED) { failed(n,pc_tls_error(n->tls)); return; }
    if (tls_state==PC_TLS_WORK&&!n->pending_job) {
        plugin_work_item *item=calloc(1,sizeof(*item));
        if (!item) { failed(n,"TLS 作业分配失败"); return; }
        item->kind=PLUGIN_WORK_TLS; item->connection=n->connection; item->tls=pc_tls_take_job(n->tls);
        if (!item->tls||!n->io.work(n->owner,item)) { plugin_work_item_free(item); failed(n,"握手工作队列已满"); return; }
        n->pending_job=item->tls; state(n,"tls_verifying");
    }
    if (tls_state==PC_TLS_OPEN&&!n->authenticated) {
        n->authenticated=1; state(n,"mqtt_connecting");
        if (pc_mqtt_start(n->mqtt,now)!=1) { failed(n,pc_mqtt_error(n->mqtt)); return; }
    }
    if (n->stopping && pc_mqtt_status(n->mqtt)==PC_MQTT_ONLINE) {
        if (now<n->deadline) {
            if (pc_mqtt_step(n->mqtt,now,8)<0) { failed(n,pc_mqtt_error(n->mqtt)); return; }
            (void)pc_mqtt_disconnect(n->mqtt);
        } else (void)pc_mqtt_disconnect_now(n->mqtt);
    }
    if (n->stopping && now>=n->deadline+250) { failed(n,"MQTT 关闭超时，连接已释放"); return; }
    if (n->authenticated && !n->stopping && tls_state==PC_TLS_OPEN) {
        if (pc_mqtt_step(n->mqtt,now,8)<0) { failed(n,n->error[0]?n->error:pc_mqtt_error(n->mqtt)); return; }
        if (n->connected) {
            const cJSON *topics=get(n->definition,"subscriptions"); unsigned own=(unsigned)cJSON_GetArraySize(topics);
            unsigned count=own+(n->controls?n->controls->filter_count:0);   /* then the platform's control topics */
            for (unsigned budget=0;budget<2 && n->next_sub<count;budget++) {
                const cJSON *topic=n->next_sub<own?cJSON_GetArrayItem(topics,(int)n->next_sub):NULL; uint16_t id;
                const char *filter=topic?text(topic,"topic"):n->controls->filters[n->next_sub-own];
                int result=pc_mqtt_subscribe(n->mqtt,span(filter),topic?number(topic,"qos",0):n->controls->filter_qos[n->next_sub-own],&id);
                if (!result) break;
                if (result<0) { failed(n,"MQTT 订阅排队失败"); return; }
                n->subscribe_id[n->next_sub++]=id;
            }
            if (!n->ready&&n->confirmed==count) {
                n->ready=1; n->online_at=now; n->error[0]=0; n->io.status(n->owner,""); state(n,"online");
                if (n->trial) { report(n,1); return; }
            }
            if (n->ready&&now-n->online_at>=30000) n->backoff=number(n->config,"reconnectMinMs",1000);
            reports_resend(n,now); controls_flush(n);
        }
    }
    if (stale_points(n,(uint64_t)gw_now_ms())!=n->stale_mask) n->dirty=n->urgent=1;
    if(!secure) {
        if(!n->sending) {
            pc_span bytes=pc_mqtt_output(n->mqtt);if(bytes.size>8192) bytes.size=8192;
            if(bytes.size) {
                int result=n->io.send(n->owner,n->handle,bytes.data,bytes.size);
                if(result<0) { failed(n,"MQTT 传输发送失败");return; }
                if(!result) {
                    if(pc_mqtt_written(n->mqtt,bytes.size)!=1) { failed(n,"MQTT 发送状态无效");return; }
                    n->sending=n->sent_mqtt=1;
                }
            } else if(n->stopping && pc_mqtt_status(n->mqtt)==PC_MQTT_STOPPED) {
                disconnect(n);n->ready=n->connected=n->authenticated=0;n->finished=1;state(n,"stopped");n->io.finished(n->owner);report(n,0);return;
            }
        }
        report_due(n);
        n->io.timer(n->owner,pc_mqtt_has_work(n->mqtt)?1:50);return;
    }
    if (tls_state==PC_TLS_OPEN && !n->sending && !pc_tls_output(n->tls).size) {
        for (unsigned budget=0;budget<4;budget++) {
            pc_span bytes=pc_mqtt_output(n->mqtt); if (!bytes.size) break;
            if (bytes.size>16384) bytes.size=16384;
            int result=pc_tls_write(n->tls,bytes); if (!result) break;
            if (result<0||pc_mqtt_written(n->mqtt,bytes.size)!=1) { failed(n,"MQTT 加密发送失败"); return; }
            n->sent_mqtt=1;
        }
        if (n->stopping&&pc_mqtt_status(n->mqtt)==PC_MQTT_STOPPED&&!pc_mqtt_output(n->mqtt).size) (void)pc_tls_close(n->tls);
    }
    if (!n->sending) {
        pc_span bytes=pc_tls_output(n->tls);
        if (bytes.size) {
            if (bytes.size>8192) bytes.size=8192;
            int result=n->io.send(n->owner,n->handle,bytes.data,bytes.size);
            if (result<0) { failed(n,"MQTT 传输发送失败"); return; }
            if (!result) { (void)pc_tls_written(n->tls,bytes.size); n->sending=1; }
        } else if (pc_tls_status(n->tls)==PC_TLS_CLOSED) {
            if (!n->stopping) { failed(n,"MQTT 服务端已关闭连接"); return; }
            disconnect(n); n->ready=n->connected=n->authenticated=0; n->finished=1; state(n,"stopped"); n->io.finished(n->owner); report(n,0); return;
        }
    }
    report_due(n);
    n->io.timer(n->owner,pc_mqtt_has_work(n->mqtt)?1:50);
}
plugin_mqtt *plugin_mqtt_new(const cJSON *definition,const cJSON *config,plugin_native_io io,void *owner,const char *id,int trial)
{
    if (!io.open_host||!io.work||!io.report||!io.finished) return NULL;
    plugin_mqtt *n=calloc(1,sizeof(*n)); if (!n) return NULL;
    n->io=io; n->owner=owner; n->trial=trial; n->definition=cJSON_Duplicate(definition,1); n->config=cJSON_Duplicate(config,1);
    if (!n->definition||!n->config||(encrypted(config)&&!load_trust(text(config,"caCertificate"),n->trust,n->trust_bytes,&n->trust_count))) { plugin_mqtt_free(n); return NULL; }
    const cJSON *p;unsigned index=0;
    cJSON_ArrayForEach(p,get(n->definition,"points")) {
        if(index==POINTS) break;
        if(cJSON_IsTrue(get(p,"writable"))) {
            const char *filter=text(subscription_of(n->definition,p),"topic");
            n->readback_filters[index]=filter;
            if(readback_conflict(n->definition,filter)) n->local_readback|=UINT32_C(1)<<index;
        }
        index++;
    }
    const cJSON *will=get(n->config,"will");
    if(!trial&&cJSON_IsTrue(get(will,"enabled"))) {
        n->will_payload=malloc(PAYLOAD_MAX);if(!n->will_payload) { plugin_mqtt_free(n);return NULL; }
        if(!strcmp(text(will,"encoding"),"base64")) {
            if(!decode64(text(will,"payload"),n->will_payload,&n->will_size)) { plugin_mqtt_free(n);return NULL; }
        } else {
            n->will_size=strlen(text(will,"payload"));if(n->will_size>PAYLOAD_MAX) { plugin_mqtt_free(n);return NULL; }
            memcpy(n->will_payload,text(will,"payload"),n->will_size);
        }
    }
    const char *client=text(config,"clientId");
    if (*client&&!trial) strcpy(n->client_id,client);
    else {
        uint8_t digest[32]; (void)pc_sha256_hash(id,strlen(id),digest); strcpy(n->client_id,"gw-");
        for (unsigned i=0;i<10;i++) (void)snprintf(n->client_id+3+2*i,3,"%02x",digest[i]);
    }
    n->reports=reports_new(n->config,id,trial);n->controls=controls_new(n->config,id,trial);
    if (!trial&&((cJSON_GetArraySize(get(n->config,"reports"))&&!n->reports)||(cJSON_GetArraySize(get(n->config,"controls"))&&!n->controls))) { plugin_mqtt_free(n); return NULL; }   /* not without them */
    n->backoff=number(config,"reconnectMinMs",1000); state(n,"idle"); return n;
}
void plugin_mqtt_complete(plugin_mqtt *n,plugin_work_item *item)
{
    if (item->connection!=n->connection||n->stopping||n->finished) return;
    if (item->kind==PLUGIN_WORK_DNS) {
        if (strcmp(n->state,"resolving")) return;
        if (item->error||!item->address_count) { failed(n,"MQTT 服务器地址解析失败"); return; }
        memcpy(n->addresses,item->addresses,sizeof(n->addresses)); n->address_count=item->address_count; connect_address(n);
    } else if (n->tls && n->pending_job==item->tls) {
        pc_tls_job *job=item->tls; item->tls=NULL; n->pending_job=NULL;
        if (pc_tls_finish_job(n->tls,job)<0) { failed(n,pc_tls_error(n->tls)); return; }
        state(n,"tls_handshake"); pump(n);
    }
}
void plugin_mqtt_event(plugin_mqtt *n,int type,const void *data,size_t length)
{
    if (n->finished) return;
    uint64_t now=(uint64_t)gw_now_ms();
    if (type==4) {
        if (!n->mqtt) {   /* not connected: reports still fall due and wait on disk */
            reports_tick(n,now);
            if (!strcmp(n->state,"idle")||(!strcmp(n->state,"retrying")&&now>=n->retry_at)) begin(n);
            else if (!strcmp(n->state,"resolving")||!strcmp(n->state,"connecting")) {
                if (now>=n->deadline) failed(n,"MQTT 连接超时"); else n->io.timer(n->owner,50);
            } else if (!strcmp(n->state,"retrying")) arm(n,now,(unsigned)(n->retry_at-now));
            if (n->dirty&&!n->finished) report(n,0);
            return;
        }
    } else if (type==1) { start_transport(n); return; }
    else if (type==3) {
        n->handle=0;
        if (!n->mqtt && !n->stopping && ++n->address_index<n->address_count) { connect_address(n); return; }
        if (n->tls) (void)pc_tls_eof(n->tls);
        failed(n,"MQTT 连接已断开，未确认的发布结果可能不确定"); return;
    } else if (type==5) {
        n->sending=0;
        if (n->sent_mqtt && (!encrypted(n->config)||(n->tls&&!pc_tls_output(n->tls).size))) { pc_mqtt_sent(n->mqtt,now); n->sent_mqtt=0; }
    } else if(type==2&&n->mqtt&&!encrypted(n->config)) {
        if(!feed(n,(pc_span){data,length})) { failed(n,n->error[0]?n->error:pc_mqtt_error(n->mqtt));return; }
    } else if (type==2&&n->tls) {
        pc_span bytes={data,length};
        for (unsigned budget=0;bytes.size&&budget<256;budget++) {
            size_t used=0;
            if (pc_tls_input(n->tls,bytes,&used)<0||!used) { failed(n,pc_tls_error(n->tls)); return; }
            bytes.data+=used; bytes.size-=used;
        }
        if (bytes.size) { failed(n,"TLS 输入预算超限"); return; }
    }
    pump(n);
}
int plugin_mqtt_stop(plugin_mqtt *n)
{
    if (n->stopping) return !n->finished;
    write_update(n,(uint64_t)gw_now_ms(),2);
    if (!n->ready||!n->mqtt||(encrypted(n->config)&&(!n->tls||pc_tls_status(n->tls)!=PC_TLS_OPEN))) return 0;
    n->stopping=1; n->deadline=(uint64_t)gw_now_ms()+2000; state(n,"stopping");
    (void)pc_mqtt_disconnect(n->mqtt);
    pump(n); return 1;
}
static int decode64(const char *input,uint8_t *out,size_t *size)
{
    static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n=strlen(input),used=0; if (n%4||n>(PAYLOAD_MAX+2)/3*4) return 0;
    for (size_t i=0;i<n;i+=4) {
        unsigned v=0,padding=0;
        for (unsigned j=0;j<4;j++) {
            char c=input[i+j]; const char *p=strchr(alphabet,c);
            if (c=='=') { if (j<2||i+4!=n) return 0; padding++; v<<=6; }
            else { if (!c||!p||padding) return 0; v=v<<6|(unsigned)(p-alphabet); }
        }
        if (padding>2||(padding==2&&(v&65535))||(padding==1&&(v&255))||used+3-padding>PAYLOAD_MAX) return 0;
        out[used++]=(uint8_t)(v>>16); if (padding<2) out[used++]=(uint8_t)(v>>8); if (!padding) out[used++]=(uint8_t)v;
    }
    *size=used; return 1;
}
static double mqtt_write_raw(const cJSON *point,double value)
{
    double scale=real(point,"scale",1),offset=real(point,"offset",0);
    double raw=(value-offset)/scale;
    /* MQTT values can be fractional. Integer cleanup must not erase a small
     * nonzero value before the device even has a chance to report it. */
    return fabs(raw)<0.5?raw:pc_write_raw(value,scale,offset,0);
}
/* mqtt_write: values are engineering values (the reading's units), on/off as true/false or 0/1. Each point
 * publishes its own template to its own topic; the result follows in lastWrite. Never resent. */
static int write_points(plugin_mqtt *n,const cJSON *arguments,cJSON **out)
{
    *out=cJSON_CreateObject();
    if (n->trial||!n->ready||n->stopping||n->write.active) {
        cJSON_AddStringToObject(*out,"error",n->write.active?"上一次写入还在等待结果，请稍后再试":"MQTT 连接尚未就绪，请先查看设备状态");return 409;
    }
    const cJSON *rows=get(arguments,"values"),*points=get(n->definition,"points"),*p;int count=cJSON_GetArraySize(rows);mqtt_write w={0};
    if (!cJSON_IsArray(rows)||count<1||count>(int)WRITES) goto invalid;
    for (int r=0;r<count;r++) {
        const cJSON *row=cJSON_GetArrayItem(rows,r),*v=get(row,"value");int index=-1,i=0;
        cJSON_ArrayForEach(p,points) { if (i<(int)POINTS&&!strcmp(text(p,"key"),text(row,"key"))) index=i;i++; }
        if (index<0) goto invalid;
        p=cJSON_GetArrayItem(points,index);int boolean=!strcmp(text(p,"type"),"bool");double x;
        if (!cJSON_IsTrue(get(p,"writable"))||!publication_of(n->definition,p)) goto invalid;
        if (n->local_readback&(UINT32_C(1)<<index)) {
            cJSON_AddStringToObject(*out,"error","写入未发送：点位的读回订阅包含本机发布主题");return 400;
        }
        for (int k=0;k<r;k++) if (w.entries[k].point==(unsigned)index) goto invalid;
        if (cJSON_IsBool(v)&&boolean) x=cJSON_IsTrue(v);
        else if (cJSON_IsNumber(v)&&isfinite(v->valuedouble)&&(!boolean||v->valuedouble==0||v->valuedouble==1)) x=v->valuedouble;
        else goto invalid;
        if (!boolean&&!isfinite(mqtt_write_raw(p,x))) goto invalid;
        w.entries[r]=(mqtt_write_entry){.point=(unsigned)index,.target=x};
    }
    w.count=(unsigned)count;
    char *payload=malloc(PAYLOAD_MAX);
    if (!payload) { cJSON_AddStringToObject(*out,"error","内存不足，写入未发送");return 503; }
    struct timespec t;clock_gettime(CLOCK_REALTIME,&t);
    uint64_t wall=(uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000,mono=(uint64_t)gw_now_ms();unsigned wait=0,sent=0;
    for (unsigned r=0;r<w.count;r++) {
        mqtt_write_entry *e=&w.entries[r];p=cJSON_GetArrayItem(points,(int)e->point);
        const cJSON *publication=publication_of(n->definition,p);int boolean=!strcmp(text(p,"type"),"bool");
        double raw=boolean?e->target:mqtt_write_raw(p,e->target);
        size_t size=render(text(p,"template"),boolean,raw,wall,payload,PAYLOAD_MAX);uint16_t id=0;unsigned qos=number(publication,"qos",0);
        int result=size?mqtt_publish_local(n,span(text(publication,"topic")),(pc_span){(const uint8_t *)payload,size},qos,cJSON_IsTrue(get(publication,"retain")),&id):-1;
        if (result!=1) {
            if (sent) continue;   /* earlier points are out: the write goes on and says which were not sent */
            free(payload);cJSON_AddStringToObject(*out,"error",result?"写入消息无效，未发送":"MQTT 发送队列已满，请稍后再试");return result?400:429;
        }
        e->sent=1;e->qos=qos;e->packet=id;n->accepted++;sent++;
        unsigned seconds=number(p,"confirmSeconds",10);if (seconds>wait) wait=seconds;
    }
    free(payload);
    w.id=n->write.id+1;w.active=1;w.accepted_ms=wall;w.deadline=mono+(uint64_t)wait*1000;
    if (sent<w.count) snprintf(w.reason,sizeof(w.reason),"部分点位未能发出（MQTT 发送队列已满）");
    for (unsigned r=0;r<w.count;r++) { mqtt_point *s=&n->points[w.entries[r].point];s->write_value=w.entries[r].target;s->written_ms=wall; }
    n->write=w;write_update(n,mono,0);n->dirty=n->urgent=1;
    cJSON_AddBoolToObject(*out,"accepted",1);cJSON_AddNumberToObject(*out,"requestId",(double)w.id);cJSON_AddStringToObject(*out,"delivery",n->write.delivery);
    pump(n);return 0;
invalid:
    cJSON_AddStringToObject(*out,"error","写入未发送：点位须是可写的消息点位，每次最多 8 个且不重复；开关量用 true/false 或 0/1，数值须有效");return 400;
}
int plugin_mqtt_write_status(plugin_mqtt *n,uint64_t id,pc_device_write *out)
{
    if (!n||!id||n->write.id!=id) return 0;
    const char *d=n->write.delivery;
    *out=(pc_device_write){.id=id,.delivery=!strcmp(d,"device_confirmed")?PC_DELIVERY_ACKNOWLEDGED:!strcmp(d,"pending_puback")||!strcmp(d,"awaiting_readback")?PC_DELIVERY_PENDING:PC_DELIVERY_UNCERTAIN};
    return 1;
}
void plugin_mqtt_write_complete(plugin_mqtt *n,uint64_t id,const pc_device_write *result)
{ if (n) { controls_completed(n,id,result); if (n->dirty&&!n->finished) report(n,0); } }
void plugin_mqtt_cancel_write(plugin_mqtt *n,uint64_t id)
{ if (n&&n->write.active&&n->write.id==id) { write_update(n,(uint64_t)gw_now_ms(),3);report(n,0); } }
int plugin_mqtt_call(plugin_mqtt *n,const char *tool,const cJSON *arguments,cJSON **out)
{
    if (!strcmp(tool,"mqtt_write")) return write_points(n,arguments,out);
    if (strcmp(tool,"mqtt_publish")) return 404;
    if (!n->ready||n->stopping) return 409;
    const cJSON *publication=NULL,*entry;
    cJSON_ArrayForEach(entry,get(n->definition,"publications")) if (!strcmp(text(entry,"key"),text(arguments,"key"))) publication=entry;
    if (!publication||!cJSON_IsString(get(arguments,"payload"))) return 400;
    const char *payload=text(arguments,"payload"),*encoding=text(arguments,"encoding");
    uint8_t bytes[PAYLOAD_MAX]; pc_span body=span(payload);
    if (!strcmp(encoding,"base64")) {
        size_t size=0; if (!decode64(payload,bytes,&size)) return 400; body=(pc_span){bytes,size};
    } else if (*encoding&&strcmp(encoding,"utf8")) return 400;
    if (body.size>PAYLOAD_MAX) { pc_wipe(bytes,sizeof(bytes)); return 413; }
    uint16_t id=0; unsigned qos=number(publication,"qos",0);
    int result=mqtt_publish_local(n,span(text(publication,"topic")),body,qos,cJSON_IsTrue(get(publication,"retain")),&id);
    pc_wipe(bytes,sizeof(bytes)); if (result!=1) return result?400:429;
    n->accepted++; n->last_publish_id=id; n->last_publish_qos=qos; n->last_acked=0;
    n->last_uncertain=0;
    snprintf(n->last_publish_key,sizeof(n->last_publish_key),"%s",text(publication,"key")); n->dirty=n->urgent=1;
    *out=cJSON_CreateObject(); cJSON_AddBoolToObject(*out,"accepted",1); cJSON_AddNumberToObject(*out,"packetId",id);
    cJSON_AddStringToObject(*out,"delivery",qos?"pending_puback":"unconfirmed"); pump(n); return 0;
}
void plugin_mqtt_free(plugin_mqtt *n)
{
    if (!n) return;
    reports_lost(n);   /* in flight and unconfirmed: kept on disk */
    disconnect(n);
    reports_free(n->reports);
    controls_free(n->controls);   /* commands still open get no reply: their writes are cancelled with this device */
    release_trust(n->trust_bytes,n->trust_count); cJSON_Delete(n->definition); cJSON_Delete(n->message);
    if(n->will_payload) { pc_wipe(n->will_payload,PAYLOAD_MAX);free(n->will_payload); }
    cJSON *password=cJSON_GetObjectItemCaseSensitive(n->config,"password");
    if (cJSON_IsString(password)) pc_wipe(password->valuestring,strlen(password->valuestring));
    cJSON_Delete(n->config); pc_wipe(n,sizeof(*n)); free(n);
}
