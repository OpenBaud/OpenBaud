/* One event owner for every plugin. Guest code cannot access host pointers,
 * file descriptors, OS APIs, threads, or unconfigured communication targets. */
#include "plugin_runtime.h"
#include "plugin_vm.h"
#include "plugin_native.h"
#include "plugin_spool.h"
#include "serial_ports.h"
#include "history.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <fcntl.h>
#include <linux/serial.h>
#include <poll.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/timerfd.h>
#include "dialin.h"
#include <malloc.h>
#include <termios.h>
#include <math.h>

#define INSTANCES rt.capacity
#define DIRTY_DATA 1
#define DIRTY_STATE 2
#define CHANNELS 4
#define QUEUE 16
#define WRITES 96   /* routed writes in flight: an MQTT model rule alone may hold 64 (docs/94 §15) */
#define OUTPUT_MAX 8192
typedef struct {
    int fd, connecting, notify, datagram, listening;
    unsigned generation;
    unsigned char *output;
    size_t length, offset;
    long long deadline;
} channel;
typedef struct { char key[49], name[97], unit[33], schema[24]; enum pc_value_type type; } history_meta;
typedef struct {
    char id[65], plugin[65], version[40], phase[24], error[192], name[161], protocol[33];
    history_meta *history; size_t history_points; long long poll_ms;  /* recording metadata of native points */
    int record;                    /* the device's "record history" switch */
    plugin_vm *vm;
    plugin_native *native;
    pc_values *values; size_t values_cap;
    long long trial_deadline, trial_reap;
    int trial_done, native_done;
    uint64_t work_generation;
    cJSON *config, *arguments, *data, *reply, *tools;
    channel channels[CHANNELS];
    long long timer, last_rx, last_data;
    uint64_t rx, tx;
    unsigned host_budget;
    int running, dry_run;
    int dirty;                     /* what changed since the last publish */
    cJSON *snap;                   /* this instance's entry in rt.snapshot */
} instance;
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    atomic_int refs;
    char action[24];
    cJSON *request, *result;
    unsigned char *module;
    size_t size;
    long long deadline;
    int done, status;
} command;
typedef struct {
    uint64_t id,consumer_generation,source_generation,device_id;
    unsigned consumer,source;long long deadline;
} routed_write;
#define CARD_RECEIPTS 128u
typedef struct {
    uint64_t generation, request;
    cJSON *terminal;
} card_receipt;
static struct {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t startup;
    command *queue[QUEUE];
    unsigned head, count;
    int wake, timer, started, ready;
    atomic_int stop;
    instance *instances;
    unsigned capacity, high;       /* slots allocated; one past the highest slot ever used */
    cJSON *snapshot;
    long long publish_at;
    int structure;                 /* instances came or went: rebuild the snapshot list */
    int trim;                      /* after a batch start, hand the freed request copies back to the system */
    unsigned *dirty_list; size_t dirty_count;   /* slots touched since the last publish */
    unsigned *index; size_t index_size; int index_stale;   /* id -> slot + 1, open addressing; rebuilt after instances change */
    unsigned char *quiet;          /* per slot: a dial-in device with nothing for the worker to poll (skipped on wakes) */
    uint64_t members;              /* bumped whenever an instance starts or stops (model-wide rules refetch) */
    long long data_sent;
    cJSON *data_ids;               /* readings changed since the last plugin_data event */
    unsigned generation;
    uint64_t work_generation;
    plugin_work *work;
    routed_write writes[WRITES];uint64_t write_id;
    card_receipt card_receipts[CARD_RECEIPTS];
    unsigned next_card_receipt;
} rt = {.lock = PTHREAD_MUTEX_INITIALIZER, .startup = PTHREAD_COND_INITIALIZER, .wake = -1, .timer = -1};
static const char *js(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static int integer(const cJSON *o, const char *key, int fallback)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(v) ? v->valueint : fallback;
}
static uint64_t receipt_request(const cJSON *result)
{
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(result, "requestId");
    return cJSON_IsNumber(id) && id->valuedouble > 0 && id->valuedouble < 9007199254740992.0
        ? (uint64_t)id->valuedouble : 0;
}
/* Network callbacks can report a terminal result and accept another request
 * before the storage worker sees even one runtime snapshot. */
static void remember_card_receipt(const instance *in, const cJSON *data)
{
    const cJSON *last = cJSON_GetObjectItemCaseSensitive(data, "lastWrite");
    const char *delivery = js(last, "delivery");
    if (!*delivery || !strcmp(delivery, "none") || !strcmp(delivery, "queued") ||
        !strcmp(delivery, "pending_response") || !strcmp(delivery, "pending_puback") ||
        !strcmp(delivery, "awaiting_readback")) return;
    uint64_t request = receipt_request(last);
    if (!request) return;
    pthread_mutex_lock(&rt.lock);
    for (unsigned i = 0; i < CARD_RECEIPTS; i++) {
        card_receipt *entry = &rt.card_receipts[i];
        if (entry->generation == in->work_generation && entry->request == request && !entry->terminal) {
            entry->terminal = cJSON_Duplicate(last, 1);
            break;
        }
    }
    pthread_mutex_unlock(&rt.lock);
}
static void track_card_receipt(const instance *in, uint64_t request)
{
    if (!request) return;
    pthread_mutex_lock(&rt.lock);
    card_receipt *entry = &rt.card_receipts[rt.next_card_receipt++ % CARD_RECEIPTS];
    cJSON_Delete(entry->terminal);
    *entry = (card_receipt){.generation = in->work_generation, .request = request};
    pthread_mutex_unlock(&rt.lock);
    remember_card_receipt(in, in->data);
}
cJSON *plugin_runtime_write_receipt(const char *generation, uint64_t request)
{
    char process[32];
    snprintf(process, sizeof(process), "%ld:", (long)getpid());
    size_t prefix = strlen(process);
    if (!request || strncmp(generation, process, prefix)) return NULL;
    char *end;
    uint64_t run = strtoull(generation + prefix, &end, 10);
    if (!run || *end) return NULL;
    cJSON *result = NULL;
    pthread_mutex_lock(&rt.lock);
    for (unsigned i = 0; i < CARD_RECEIPTS; i++) {
        const card_receipt *entry = &rt.card_receipts[i];
        if (entry->generation == run && entry->request == request) {
            result = cJSON_Duplicate(entry->terminal, 1);
            break;
        }
    }
    pthread_mutex_unlock(&rt.lock);
    return result;
}
static cJSON *failure(const char *message)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", message);
    return o;
}
static void unref(command *c)
{
    if (atomic_fetch_sub(&c->refs, 1) != 1)
        return;
    cJSON_Delete(c->request);
    cJSON_Delete(c->result);
    free(c->module);
    pthread_cond_destroy(&c->changed);
    pthread_mutex_destroy(&c->lock);
    free(c);
}
static void touch(instance *in, int kind)
{
    if (!in->dirty) {
        if (rt.dirty_count < rt.capacity) rt.dirty_list[rt.dirty_count++] = (unsigned)(in - rt.instances);
        else rt.structure = 1;
    }
    in->dirty |= kind; rt.publish_at = 1;
}
static void channel_close(instance *in, channel *ch)
{
    if (ch->fd >= 0) {
        if (isatty(ch->fd)) (void)ioctl(ch->fd, TIOCNXCL);
        close(ch->fd);
    }
    ch->fd = -1;
    free(ch->output);
    ch->output = NULL;
    ch->length = ch->offset = 0;
    ch->connecting = ch->notify = ch->listening = 0;
    ch->deadline = 0;
    ch->generation = ++rt.generation;
    touch(in, DIRTY_STATE);
}
/* A device's last words on a channel that is about to close: what the channel still holds, then `bytes`,
 * as far as the socket takes them now (never blocks; a partial write just ends there). */
static void channel_farewell(channel *ch, const uint8_t *bytes, size_t size)
{
    if (ch->fd < 0 || ch->connecting || ch->listening || ch->datagram) return;
    const uint8_t *parts[2] = {ch->output ? ch->output + ch->offset : NULL, bytes};
    size_t sizes[2] = {ch->output ? ch->length - ch->offset : 0, size};
    for (unsigned k = 0; k < 2; k++)
        for (size_t done = 0; done < sizes[k];) {
            ssize_t n = send(ch->fd, parts[k] + done, sizes[k] - done, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return;
            done += (size_t)n;
        }
}
static void loud(instance *in) { if (rt.quiet && in >= rt.instances && in < rt.instances + rt.capacity) rt.quiet[in - rt.instances] = 0; }
static void halt(instance *in, const char *phase, const char *why)
{
    loud(in);
    in->work_generation=++rt.work_generation;
    if (in->vm && in->running) {
        in->running = 0;
        in->host_budget = 0;
        uint32_t args[1] = {0};
        (void)plugin_vm_call(in->vm, "gw_stop", args, 0, NULL, 0);
    }
    in->running = 0;
    in->timer = 0;
    if (in->native) {   /* MQTT: DISCONNECT, so the broker does not publish the will for a device stopped on purpose */
        static uint8_t goodbye[2 * 16384 + 4096]; int handle = 0;
        size_t size = plugin_native_goodbye(in->native, goodbye, sizeof(goodbye), &handle);
        if (size && handle > 0 && handle <= CHANNELS) channel_farewell(&in->channels[handle - 1], goodbye, size);
    }
    for (unsigned i = 0; i < CHANNELS; i++)
        channel_close(in, &in->channels[i]);
    plugin_vm_free(in->vm);
    in->vm = NULL;
    plugin_native_free(in->native);
    in->native = NULL;
    pc_values_free(in->values);
    in->values = NULL; in->values_cap = 0;
    free(in->history);
    in->history = NULL; in->history_points = 0;
    snprintf(in->phase, sizeof(in->phase), "%s", phase);
    if (why)
        snprintf(in->error, sizeof(in->error), "%s", why);
    touch(in, DIRTY_STATE);
    rt.members++; rt.index_stale = 1;
}
static int invoke(instance *in, const char *name, uint32_t *args, unsigned count, const void *data,
                  size_t length)
{
    in->host_budget = 64;
    if (plugin_vm_call(in->vm, name, args, count, data, length) || (int32_t)args[0] < 0) {
        char error[192];
        snprintf(error, sizeof(error), "%s", plugin_vm_error(in->vm));
        halt(in, "failed", error[0] ? error : "Plugin callback rejected the event");
        return -1;
    }
    return 0;
}
static void event(instance *in, int type, int handle, const void *data, size_t length)
{
    if (!in->running)
        return;
    if (in->native) {
        plugin_native_event(in->native, type, data, length);
        if (in->trial_done) {
            halt(in, cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(in->data, "ok")) ? "trial_success" : "trial_failed", NULL);
            in->trial_deadline = 0;
        } else if (in->native_done) {
            halt(in, in->native_done==2?"failed":"stopped", NULL);
        }
        return;
    }
    uint32_t args[3] = {(uint32_t)type, (uint32_t)handle, (uint32_t)length};
    (void)invoke(in, "gw_event", args, 3, data, length);
}
static const char *guest_string(plugin_vm *vm, int32_t off)
{
    char *p = plugin_vm_memory(vm, (uint32_t)off, 128);
    return p && memchr(p, 0, 128) ? p : NULL;
}
static int copy_value(plugin_vm *vm, int32_t keyoff, int32_t outoff, int32_t cap, const cJSON *object)
{
    const char *key = guest_string(vm, keyoff);
    if (!key || cap < 1 || cap > 4096)
        return -1;
    char *dest = plugin_vm_memory(vm, (uint32_t)outoff, (uint32_t)cap);
    if (!dest)
        return -1;
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, key);
    char *encoded = NULL;
    const char *text = cJSON_IsString(value) ? value->valuestring : (encoded = cJSON_PrintUnformatted(value));
    if (!value || !text) {
        dest[0] = 0;
        free(encoded);
        return -2;
    }
    size_t length = strlen(text);
    if (length >= (size_t)cap) {
        free(encoded);
        return -3;
    }
    memcpy(dest, text, length + 1);
    free(encoded);
    return (int)length;
}
static int open_target(instance *in, const char *name, const char *target)
{
    const cJSON *defs = cJSON_GetObjectItemCaseSensitive(in->config, "channels");
    const cJSON *def = cJSON_GetObjectItemCaseSensitive(defs, name);
    if (!cJSON_IsObject(def))
        return -2;
    int index = -1;
    for (int i = 0; i < CHANNELS; i++)
        if (in->channels[i].fd < 0) {
            index = i;
            break;
        }
    if (index < 0)
        return -3;
    if (in->dry_run)
        return index + 1;
    const char *transport = js(def, "transport");
    int fd = -1, connecting = 0, listening = 0, datagram = 0;
    if (!strcmp(transport, "serial")) {
        fd=serial_ports_open(js(def,"path"),(unsigned)integer(def,"baud",0),
            (unsigned)integer(def,"dataBits",integer(def,"bits",8)),
            *js(def,"parity")?js(def,"parity"):"none",(unsigned)integer(def,"stopBits",1),
            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(def,"rs485")));
        if(fd<0) return -5;
    } else if (!strcmp(transport, "tcp") || !strcmp(transport, "udp")) {
        datagram = !strcmp(transport, "udp");
        listening = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(def, "listen"));
        if (datagram && listening)
            return -4;
        int port = integer(def, "port", 0);
        struct sockaddr_storage storage={0}; struct sockaddr_in *addr=(struct sockaddr_in *)&storage;
        struct sockaddr_in6 *addr6=(struct sockaddr_in6 *)&storage; socklen_t size;
        const char *address=target?target:js(def,"host");
        if (port < 1 || port > 65535) return -4;
        if (inet_pton(AF_INET,address,&addr->sin_addr)==1) { addr->sin_family=AF_INET; addr->sin_port=htons((uint16_t)port); size=sizeof(*addr); }
        else if (target && inet_pton(AF_INET6,address,&addr6->sin6_addr)==1) { addr6->sin6_family=AF_INET6; addr6->sin6_port=htons((uint16_t)port); size=sizeof(*addr6); }
        else return -4;
        fd = socket(storage.ss_family, (datagram ? SOCK_DGRAM : SOCK_STREAM) | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return -5;
        if (listening) {
            int on = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
            if (bind(fd, (struct sockaddr *)&storage, size) || listen(fd, 4)) {
                close(fd);
                return -5;
            }
        } else if (connect(fd, (struct sockaddr *)&storage, size)) {
            if (errno != EINPROGRESS) {
                close(fd);
                return -5;
            }
            connecting = 1;
        }
    } else
        return -4;
    channel *ch = &in->channels[index];
    ch->fd = fd; loud(in);
    ch->connecting = connecting;
    ch->datagram = datagram;
    ch->listening = listening;
    ch->notify = !connecting;
    ch->length = ch->offset = 0;
    ch->deadline = connecting ? gw_now_ms() + 5000 : 0;
    ch->generation = ++rt.generation;
    touch(in, DIRTY_STATE);
    return index + 1;
}
static int open_channel(instance *in,const char *name) { return open_target(in,name,NULL); }
static void cache_data(instance *in,const cJSON *data)
{
    const cJSON *rows=cJSON_GetObjectItemCaseSensitive(data,"channels");
    pc_values_clear(in->values);
    int count=cJSON_GetArraySize(rows);
    if(!cJSON_IsArray(rows)||count<1||count>128) return;
    if(in->values&&in->values_cap<(size_t)count){pc_values_free(in->values);in->values=NULL;}   /* sized to the device, not 128 rows each */
    if(!in->values){in->values=pc_values_new((size_t)count);in->values_cap=in->values?(size_t)count:0;}
    if(!in->values) return;
    uint64_t now=(uint64_t)gw_now_ms(),epoch=(uint64_t)time(NULL)*1000;
    for(int i=0;i<count;i++) {
        const cJSON *row=cJSON_GetArrayItem(rows,i),*v=cJSON_GetObjectItemCaseSensitive(row,"value");
        const char *key=js(row,"key");char generated[24];
        if(!*key) { snprintf(generated,sizeof(generated),"channel_%d",i+1);key=generated; }
        if(!pc_value_key(key)) continue;
        pc_value prior;
        if(pc_values_get(in->values,key,now,0,&prior)) { pc_values_clear(in->values);return; }
        int valid=(cJSON_IsBool(v)||cJSON_IsNumber(v))&&(!cJSON_IsNumber(v)||isfinite(v->valuedouble));
        const char *quality=js(row,"quality"),*state=js(row,"status");
        int uncertain=!strcmp(quality,"uncertain")||(!*quality&&!*state);
        if((*quality&&strcmp(quality,"good")&&strcmp(quality,"uncertain"))||
           (*state&&strcmp(state,"ok")&&!(uncertain&&!strcmp(state,"已采集，未标注质量")))) valid=0;
        pc_value sample={.value=cJSON_IsBool(v)?cJSON_IsTrue(v):cJSON_IsNumber(v)?v->valuedouble:0,
            .type=cJSON_IsBool(v)?PC_VALUE_BOOL:PC_VALUE_F64,.quality=valid?(uncertain?PC_VALUE_UNCERTAIN:PC_VALUE_GOOD):!strcmp(quality,"stale")?PC_VALUE_STALE:PC_VALUE_BAD,
            .access=PC_VALUE_READ,.timestamp_ms=epoch,.observed_ms=now};
        const cJSON *stamp=cJSON_GetObjectItemCaseSensitive(row,"timestampMs"),*age=cJSON_GetObjectItemCaseSensitive(row,"ageMs");
        if(cJSON_IsNumber(stamp)&&isfinite(stamp->valuedouble)&&stamp->valuedouble>=0&&stamp->valuedouble<=9e15) sample.timestamp_ms=(uint64_t)stamp->valuedouble;
        if(cJSON_IsNumber(age)&&isfinite(age->valuedouble)&&age->valuedouble>=0) sample.observed_ms=age->valuedouble>(double)now?0:now-(uint64_t)age->valuedouble;
        if(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(row,"writable"))) sample.access|=PC_VALUE_WRITE;
        if(!strcmp(js(row,"writeResult"),"applied_local")) sample.write_result=PC_WRITE_LOCAL;
        else if(!strcmp(js(row,"writeResult"),"plc_acknowledged")) sample.write_result=PC_WRITE_ACKNOWLEDGED;
        else if(!strcmp(js(row,"writeResult"),"uncertain")) sample.write_result=PC_WRITE_UNCERTAIN;
        else if(!strcmp(js(row,"writeResult"),"plc_rejected")) sample.write_result=PC_WRITE_REJECTED;
        const cJSON *written=cJSON_GetObjectItemCaseSensitive(row,"writtenAtMs");
        if(cJSON_IsNumber(written)&&isfinite(written->valuedouble)&&written->valuedouble>=0&&written->valuedouble<=9e15) sample.written_ms=(uint64_t)written->valuedouble;
        (void)pc_values_set(in->values,key,&sample);
    }
}
static int32_t host(void *context, plugin_vm *vm, int32_t op, int32_t a, int32_t b, int32_t c)
{
    instance *in = context;
    if (!in->host_budget)
        return -10;
    in->host_budget--;
    if (op == 1 || op == 2)
        return copy_value(vm, a, b, c, op == 1 ? in->config : in->arguments);
    if (op == 3) {
        const char *name = guest_string(vm, a);
        return name ? open_channel(in, name) : -1;
    }
    if (op == 4) {
        if (a < 1 || a > CHANNELS || c < 0 || c > OUTPUT_MAX)
            return -1;
        const void *data = plugin_vm_memory(vm, (uint32_t)b, (uint32_t)c);
        if (!data)
            return -1;
        if (in->dry_run)
            return c;
        channel *ch = &in->channels[a - 1];
        if (ch->fd < 0 || ch->listening)
            return -2;
        if (ch->length)
            return -11;
        if(c&&!ch->output&&!(ch->output=malloc(OUTPUT_MAX)))return -5;
        if(c)memcpy(ch->output, data, (size_t)c);
        ch->length = (size_t)c;
        ch->offset = 0;
        if (c)
            ch->deadline = gw_now_ms() + 5000;
        return c;
    }
    if (op == 5) {
        if (a < 1 || a > CHANNELS)
            return -1;
        channel_close(in, &in->channels[a - 1]);
        return 0;
    }
    if (op == 6) {
        if (a < 0 || a > 86400000)
            return -1;
        in->timer = a ? gw_now_ms() + (a < 10 ? 10 : a) : 0;
        return 0;
    }
    if (op == 7 || op == 8 || op == 9) {
        if (b < 0 || b > 8192)
            return -1;
        const char *data = plugin_vm_memory(vm, (uint32_t)a, (uint32_t)b);
        if (!data)
            return -1;
        if (op == 8) {
            snprintf(in->error, sizeof(in->error), "%.*s", b > 160 ? 160 : b, data);
            touch(in, DIRTY_STATE);
            return 0;
        }
        cJSON *value = gw_json_parse(data, (size_t)b);
        if (!value)
            return -1;
        cJSON **destination = op == 7 ? &in->data : &in->reply;
        cJSON_Delete(*destination);
        *destination = value;
        if (op == 7) {
            cache_data(in,value);
            in->last_data = (long long)time(NULL);
        }
        touch(in, op == 7 ? DIRTY_DATA : DIRTY_STATE);
        return 0;
    }
    return -1;
}
static cJSON *instance_snapshot(const instance *in)
{
    cJSON *o=cJSON_CreateObject();
    cJSON_AddStringToObject(o,"id",in->id);cJSON_AddStringToObject(o,"plugin",in->plugin);cJSON_AddStringToObject(o,"version",in->version);
    cJSON_AddStringToObject(o,"phase",in->phase);cJSON_AddStringToObject(o,"error",in->error);
    char generation[64];snprintf(generation,sizeof(generation),"%ld:%llu",(long)getpid(),(unsigned long long)in->work_generation);cJSON_AddStringToObject(o,"runtimeGeneration",generation);
    cJSON_AddNumberToObject(o,"rxBytes",(double)in->rx);cJSON_AddNumberToObject(o,"txBytes",(double)in->tx);
    cJSON_AddNumberToObject(o,"receivedAt",(double)in->last_rx);cJSON_AddNumberToObject(o,"publishedAt",(double)in->last_data);
    unsigned connected=0,connecting=0,listening=0;
    for(unsigned i=0;i<CHANNELS;i++) if(in->channels[i].fd>=0) {
        if(in->channels[i].listening) listening++;else if(in->channels[i].connecting) connecting++;else connected++;
    }
    cJSON_AddNumberToObject(o,"connectedChannels",connected);cJSON_AddNumberToObject(o,"connectingChannels",connecting);cJSON_AddNumberToObject(o,"listeningChannels",listening);
    if(in->data) cJSON_AddItemToObject(o,"data",cJSON_Duplicate(in->data,1));
    return o;
}
/* docs/94 §5.3: only changed instances are rebuilt. A state change (phase, message, connections,
 * instances coming or going) is announced as plugins_changed; new readings only as plugin_data with
 * their ids, at most once a second, so pages do not refetch every device for every reading. */
static void publish(void)
{
    long long now = gw_now_ms();
    int state = 0;
    pthread_mutex_lock(&rt.lock);
    if (rt.structure || !rt.snapshot) {
        cJSON *list = cJSON_CreateArray();
        for (unsigned i = 0; i < rt.high; i++) {
            instance *in = &rt.instances[i];
            in->dirty = 0; in->snap = NULL;
            if (!in->id[0]) continue;
            in->snap = instance_snapshot(in);
            cJSON_AddItemToArray(list, in->snap);
        }
        cJSON_Delete(rt.snapshot);
        rt.snapshot = list; rt.structure = 0; state = 1;
        if (rt.trim) { rt.trim = 0; malloc_trim(0); }   /* the old snapshot is gone too */
    } else {
        for (size_t k = 0; k < rt.dirty_count; k++) {
            instance *in = &rt.instances[rt.dirty_list[k]];
            if (!in->id[0] || !in->dirty || !in->snap) continue;
            cJSON *fresh = instance_snapshot(in);
            cJSON_ReplaceItemViaPointer(rt.snapshot, in->snap, fresh);
            in->snap = fresh;
            if (in->dirty & DIRTY_STATE) state = 1;
            else {
                if (!rt.data_ids) rt.data_ids = cJSON_CreateArray();
                if (cJSON_GetArraySize(rt.data_ids) <= 200) cJSON_AddItemToArray(rt.data_ids, cJSON_CreateString(in->id));
            }
            in->dirty = 0;
        }
    }
    for (size_t k = 0; k < rt.dirty_count; k++) rt.instances[rt.dirty_list[k]].dirty = 0;
    rt.dirty_count = 0;
    cJSON *ids = NULL;
    if (rt.data_ids && now - rt.data_sent >= 1000) { ids = rt.data_ids; rt.data_ids = NULL; rt.data_sent = now; }
    pthread_mutex_unlock(&rt.lock);
    rt.publish_at = rt.data_ids ? 1 : 0;   /* a held plugin_data event goes out with a later publish */
    if (state) httpd_broadcast("plugins_changed", "{}");   /* the worker publishes at most every 100 ms */
    if (ids) {
        cJSON *o = cJSON_CreateObject();
        if (cJSON_GetArraySize(ids) > 200) { cJSON_AddBoolToObject(o, "many", 1); cJSON_Delete(ids); }
        else cJSON_AddItemToObject(o, "ids", ids);
        char *json = cJSON_PrintUnformatted(o);
        if (json) httpd_broadcast("plugin_data", json);
        free(json); cJSON_Delete(o);
    }
}
cJSON *plugin_runtime_snapshot(void)
{
    pthread_mutex_lock(&rt.lock);
    cJSON *copy = rt.snapshot ? cJSON_Duplicate(rt.snapshot, 1) : cJSON_CreateArray();
    pthread_mutex_unlock(&rt.lock);
    return copy;
}
static cJSON *select_rows(const cJSON *ids, int only)
{
    cJSON *copy = cJSON_CreateArray(), *row, *item;
    pthread_mutex_lock(&rt.lock);
    cJSON_ArrayForEach(row, rt.snapshot) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(row, "id"), *wanted;
        int full = 0;
        cJSON_ArrayForEach(wanted, ids) if (cJSON_IsString(wanted) && cJSON_IsString(id) && !strcmp(wanted->valuestring, id->valuestring)) full = 1;
        if (only && !full) continue;
        cJSON *out = cJSON_CreateObject();
        cJSON_ArrayForEach(item, row) {
            if (full || strcmp(item->string, "data")) { cJSON_AddItemToObject(out, item->string, cJSON_Duplicate(item, 1)); continue; }
            cJSON *light = cJSON_AddObjectToObject(out, "data"), *field;   /* scalars plus the two small objects pages read */
            cJSON_ArrayForEach(field, item)
                if (!cJSON_IsArray(field) && (!cJSON_IsObject(field) || !strcmp(field->string, "connection") || !strcmp(field->string, "lastWrite")))
                    cJSON_AddItemToObject(light, field->string, cJSON_Duplicate(field, 1));
        }
        cJSON_AddItemToArray(copy, out);
    }
    pthread_mutex_unlock(&rt.lock);
    return copy;
}
cJSON *plugin_runtime_select(const cJSON *ids) { return select_rows(ids, 0); }
cJSON *plugin_runtime_rows(const cJSON *ids) { return select_rows(ids, 1); }
unsigned plugin_instance_limit(void)
{
    static unsigned limit;
    if (!limit) {
        const char *text = getenv("GW_PLUGIN_INSTANCE_MAX");
        char *end = NULL;
        unsigned long value = text && *text ? strtoul(text, &end, 10) : 0;
        limit = value >= 16 && value <= PLUGIN_INSTANCE_CEILING && end && !*end ? (unsigned)value : PLUGIN_INSTANCE_DEFAULT;
    }
    return limit;
}
static int native_open(void *owner) { return open_channel(owner, "device"); }
static int native_open_host(void *owner,const char *address) { return open_target(owner,"device",address); }
static void work_notify(void *unused) { (void)unused; gw_wake(rt.wake); }
static int native_work(void *owner,plugin_work_item *item) {
    instance *in=owner;
    if (!rt.work) {
        cpu_set_t available;unsigned workers=2;
        if(!sched_getaffinity(0,sizeof(available),&available)&&CPU_COUNT(&available)>=4) workers=3;
        rt.work=plugin_work_new_with_workers(work_notify,NULL,workers);
    }
    item->owner=in->work_generation;
    return plugin_work_submit(rt.work,item);
}
static void native_close(void *owner, int handle) {
    instance *in = owner;
    if (handle > 0 && handle <= CHANNELS) channel_close(in, &in->channels[handle-1]);
}
static int native_send(void *owner, int handle, const void *data, size_t length) {
    instance *in = owner;
    if (handle < 1 || handle > CHANNELS || length > OUTPUT_MAX) return -1;
    channel *ch = &in->channels[handle-1];
    if (ch->fd < 0) return -1;
    if (ch->length) return 1;
    if(length&&!ch->output&&!(ch->output=malloc(OUTPUT_MAX)))return -1;
    if(length)memcpy(ch->output, data, length);
    ch->offset = 0; ch->length = length;
    ch->deadline = gw_now_ms() + 5000; gw_wake(rt.wake); return 0;
}
static void native_timer(void *owner, unsigned ms) { ((instance *)owner)->timer = gw_now_ms() + ms; loud(owner); }
static void native_status(void *owner, const char *message) {
    instance *in = owner;
    if (strncmp(in->error, message, sizeof(in->error) - 1)) { snprintf(in->error, sizeof(in->error), "%s", message); touch(in, DIRTY_STATE); }
}
static void native_report(void *owner, cJSON *data,int verified) {
    instance *in = owner; cJSON_Delete(in->data); in->data = data; in->last_data = time(NULL);
    remember_card_receipt(in, data);
    cache_data(in,data);
    if (in->trial_deadline&&verified) in->trial_done = 1;
    touch(in, DIRTY_DATA);
}
static void native_publish(void *owner,cJSON *data) { native_report(owner,data,1); }
static void native_heartbeat(void *owner,uint64_t wall_ms)
{
    instance *in=owner;
    cJSON *connection=cJSON_GetObjectItemCaseSensitive(in->data,"connection");
    cJSON *stamp=cJSON_GetObjectItemCaseSensitive(connection,"heartbeatMs");
    if(cJSON_IsNumber(stamp)) {
        cJSON_SetNumberValue(stamp,(double)wall_ms);
        touch(in,DIRTY_DATA);
    }
}
static void native_finished(void *owner) { ((instance *)owner)->native_done=1; }
static void native_failed(void *owner,const char *message) { native_status(owner,message);((instance *)owner)->native_done=2; }
static uint32_t id_hash(const char *s) { uint32_t h=2166136261u; while(*s) h=(h^(unsigned char)*s++)*16777619u; return h; }
/* id -> instance, rebuilt only after instances came or went: lookups stay O(1) with thousands of devices. */
static instance *find_instance(const char *id)
{
    if(!id||!*id) return NULL;
    if(rt.index_stale||!rt.index) {
        size_t size=64; while(size<(size_t)rt.capacity*2) size<<=1;
        if(size!=rt.index_size) { free(rt.index); rt.index=calloc(size,sizeof(*rt.index)); rt.index_size=rt.index?size:0; }
        else memset(rt.index,0,size*sizeof(*rt.index));
        if(!rt.index) return NULL;
        for(unsigned i=0;i<rt.high;i++) if(rt.instances[i].id[0]) {
            size_t at=id_hash(rt.instances[i].id)&(rt.index_size-1);
            while(rt.index[at]) at=(at+1)&(rt.index_size-1);
            rt.index[at]=i+1;
        }
        rt.index_stale=0;
    }
    for(size_t at=id_hash(id)&(rt.index_size-1);rt.index[at];at=(at+1)&(rt.index_size-1))
        if(!strcmp(rt.instances[rt.index[at]-1].id,id)) return &rt.instances[rt.index[at]-1];
    return NULL;
}
static int native_value_lookup(void *owner,const char *source,const char *key,uint64_t max_age,pc_value *value)
{
    instance *consumer=owner,*in=find_instance(source);
    if(!strcmp(consumer->id,source)||!in||!in->running) return 0;
    return pc_values_get(in->values,key,(uint64_t)gw_now_ms(),max_age,value);
}
/* The running devices of one model (plugin), with what model-wide rules address them by. */
static size_t native_model_devices(void *owner,const char *plugin,plugin_model_device *out,size_t cap,uint64_t *generation)
{
    (void)owner;size_t count=0;
    if(generation) *generation=rt.members;
    for(unsigned i=0;i<rt.high;i++) {
        instance *in=&rt.instances[i];
        if(!in->id[0]||!in->running||in->trial_deadline||in->dry_run||strcmp(in->plugin,plugin)) continue;
        if(count<cap) {
            plugin_model_device *d=&out[count];
            const cJSON *config=in->config,*device=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(config,"channels"),"device");
            const char *reg=js(device,"registration");size_t n=0;
            snprintf(d->id,sizeof(d->id),"%s",in->id);snprintf(d->name,sizeof(d->name),"%s",in->name);
            if(!strncmp(reg,"hex:",4)) { for(const char *s=reg+4;*s&&n+1<sizeof(d->registration);s++) if(*s!=' ') d->registration[n++]=(char)toupper((unsigned char)*s); d->registration[n]=0; d->hex=1; }
            else snprintf(d->registration,sizeof(d->registration),"%s",reg);
            const cJSON *unit=cJSON_GetObjectItemCaseSensitive(config,"unitId");d->unit=cJSON_IsNumber(unit)&&unit->valuedouble>=0?(unsigned)unit->valuedouble:0;
            const cJSON *c=cJSON_GetObjectItemCaseSensitive(in->data,"connection");
            d->online=c?!strcmp(js(c,"state"),"online"):1;
        }
        count++;
    }
    return count;
}
static void native_traffic(void *owner,uint64_t rx,uint64_t tx)
{ instance *in=owner;in->rx+=rx;in->tx+=tx;if(rx) in->last_rx=time(NULL); }
static int native_write_begin(void *owner,const pc_device_value *values,size_t count,uint64_t *id)
{
    instance *consumer=owner,*source=NULL;unsigned slot=WRITES,index=INSTANCES;
    if(!count||count>PC_DEVICE_WRITE_MAX)return 3;
    if(consumer->trial_deadline||consumer->dry_run)return 10;
    for(size_t i=0;i<count;i++) {
        if(!values[i].instance||!values[i].key||!pc_value_key(values[i].key)||!isfinite(values[i].value))return 3;
        if(!strcmp(consumer->id,values[i].instance)||strcmp(values[0].instance,values[i].instance))return 2;
        for(size_t j=0;j<i;j++)if(!strcmp(values[j].key,values[i].key))return 3;
    }
    if((source=find_instance(values[0].instance))) index=(unsigned)(source-rt.instances);
    if(!source||!source->running||!source->native||source->trial_deadline||source->dry_run)return 10;
    for(size_t i=0;i<count;i++) { pc_value v;if(!pc_values_get(source->values,values[i].key,(uint64_t)gw_now_ms(),0,&v)||!(v.access&PC_VALUE_WRITE))return 2; }
    for(unsigned i=0;i<WRITES;i++) {
        if(rt.writes[i].id&&rt.writes[i].source==index&&rt.writes[i].source_generation==source->work_generation)return 6;
        if(!rt.writes[i].id)slot=i;
    }
    if(slot==WRITES)return 6;
    uint64_t device=0;int code=plugin_native_write(source->native,values,count,&device);if(code)return code;
    *id=++rt.write_id;
    rt.writes[slot]=(routed_write){*id,consumer->work_generation,source->work_generation,device,(unsigned)(consumer-rt.instances),index,gw_now_ms()+20000};
    gw_wake(rt.wake);return 0;
}
static void complete_writes(void)
{
    for(unsigned i=0;i<WRITES;i++) {
        routed_write *w=rt.writes+i;if(!w->id)continue;
        instance *source=rt.instances+w->source,*consumer=rt.instances+w->consumer;
        int source_valid=source->running&&source->work_generation==w->source_generation;
        int consumer_valid=consumer->running&&consumer->work_generation==w->consumer_generation;
        pc_device_write result={.id=w->device_id,.delivery=PC_DELIVERY_UNCERTAIN};
        int found=source_valid&&plugin_native_write_status(source->native,w->device_id,&result);
        if(found&&(result.delivery==PC_DELIVERY_QUEUED||result.delivery==PC_DELIVERY_PENDING)&&consumer_valid&&gw_now_ms()<w->deadline)continue;
        if(source_valid&&found&&(result.delivery==PC_DELIVERY_QUEUED||result.delivery==PC_DELIVERY_PENDING)) {
            plugin_native_cancel_write(source->native,w->device_id);
            /* A dial-in cancellation can still be in the engine queue at the routing deadline. */
            if(!plugin_native_write_status(source->native,w->device_id,&result)||
               result.delivery==PC_DELIVERY_QUEUED||result.delivery==PC_DELIVERY_PENDING)
                result=(pc_device_write){.id=w->device_id,.delivery=PC_DELIVERY_UNCERTAIN};
        }
        if(!found)result=(pc_device_write){.id=w->device_id,.delivery=PC_DELIVERY_UNCERTAIN};
        uint64_t id=w->id;memset(w,0,sizeof(*w));
        if(consumer_valid)plugin_native_write_complete(consumer->native,id,&result,source_valid?source->native:NULL);
    }
}
/* Recording metadata, fixed per run: the conversion fingerprint covers every
 * definition field except presentation and access, in name order (docs/91 §3). */
static int field_order(const void *a,const void *b)
{ return strcmp((*(const cJSON *const *)a)->string,(*(const cJSON *const *)b)->string); }
static void history_prepare(instance *in,const cJSON *definition)
{
    const cJSON *points=cJSON_GetObjectItemCaseSensitive(definition,"points"),*p;
    if(!strcmp(js(definition,"protocol"),"http-client"))points=cJSON_GetObjectItemCaseSensitive(in->config,"mappings");
    int count=cJSON_GetArraySize(points);
    snprintf(in->protocol,sizeof(in->protocol),"%s",js(definition,"protocol"));
    const cJSON *poll=cJSON_GetObjectItemCaseSensitive(in->config,"pollInterval");
    in->poll_ms=cJSON_IsNumber(poll)&&isfinite(poll->valuedouble)&&poll->valuedouble>0&&poll->valuedouble<=3600?(long long)(poll->valuedouble*1000):0;
    if(!strcmp(in->protocol,"opcua-client")) {
        const cJSON *interval=cJSON_GetObjectItemCaseSensitive(in->config,"intervalMs");
        const cJSON *subscribe=cJSON_GetObjectItemCaseSensitive(in->config,"subscribe");
        in->poll_ms=cJSON_IsFalse(subscribe)&&cJSON_IsNumber(interval)&&interval->valueint>=100&&interval->valueint<=60000?interval->valueint:0;
    }
    if(!cJSON_IsArray(points)||count<1||count>4096||!(in->history=calloc((size_t)count,sizeof(*in->history)))) return;
    cJSON_ArrayForEach(p,points) {
        history_meta *m=&in->history[in->history_points];const cJSON *fields[64],*f;size_t n=0;
        if(!pc_value_key(js(p,"key"))) continue;
        snprintf(m->key,sizeof(m->key),"%s",js(p,"key"));snprintf(m->name,sizeof(m->name),"%s",*js(p,"name")?js(p,"name"):m->key);
        snprintf(m->unit,sizeof(m->unit),"%s",js(p,"unit"));m->type=!strcmp(js(p,"type"),"bool")?PC_VALUE_BOOL:PC_VALUE_F64;
        cJSON_ArrayForEach(f,p) if(f->string&&n<64&&strcmp(f->string,"key")&&strcmp(f->string,"name")&&strcmp(f->string,"writable")&&
                                    strcmp(f->string,"description")&&strcmp(f->string,"initial")&&strcmp(f->string,"publication")&&
                                    strcmp(f->string,"template")&&strcmp(f->string,"confirmSeconds")) fields[n++]=f;   /* MQTT write settings are access too */
        qsort(fields,n,sizeof(*fields),field_order);
        uint64_t h=UINT64_C(1469598103934665603);
        for(size_t i=0;i<n;i++) {
            char *v=cJSON_PrintUnformatted(fields[i]);const char *parts[]={fields[i]->string,"=",v?v:"",";"};
            for(unsigned k=0;k<4;k++) for(const unsigned char *c=(const unsigned char *)parts[k];*c;c++) h=(h^*c)*UINT64_C(1099511628211);
            free(v);
        }
        snprintf(m->schema,sizeof(m->schema),"v1:%016llx",(unsigned long long)h);in->history_points++;
    }
}
static long long wall_now_ms(void)
{ struct timespec ts;clock_gettime(CLOCK_REALTIME,&ts);return (long long)ts.tv_sec*1000+ts.tv_nsec/1000000; }
/* Only running, formal instances with their switch on record; trials and validation never do
 * (docs/91 §8.1). A cycle with more points than one history batch goes in several batches. */
static void native_observe(void *owner,const plugin_observation *rows,size_t count)
{
    instance *in=owner;history_row out[HISTORY_ROWS_MAX];size_t n=0;
    if(!in->running||in->dry_run||in->trial_deadline||!in->history_points||!in->record) return;
    history_source src={.instance=in->id,.name=in->name,.protocol=in->protocol,.run=in->work_generation,.expected_ms=in->poll_ms};
    long long mono=gw_now_ms(),wall=wall_now_ms();
    for(size_t i=0;i<count;i++) {
        if(n==HISTORY_ROWS_MAX) { history_observe(&src,out,n);n=0; }
        const history_meta *m=NULL;
        for(size_t k=0;k<in->history_points&&rows[i].key;k++) if(!strcmp(in->history[k].key,rows[i].key)) { m=&in->history[k];break; }
        if(!m) continue;
        long long at=(long long)rows[i].mono_ms,age=at&&at<=mono?mono-at:0;
        out[n++]=(history_row){.key=m->key,.name=m->name,.unit=m->unit,.schema=m->schema,.type=m->type,.quality=rows[i].quality,
            .has_value=rows[i].has_value,.value=rows[i].value,.observed_ms=wall-age,.mono_ms=mono-age,.source_ms=rows[i].source_ms,
            .has_source=rows[i].has_source,.notification=rows[i].notification};
    }
    if(n) history_observe(&src,out,n);
}
static const plugin_native_io native_io = {
    .open=native_open,.close=native_close,.send=native_send,.timer=native_timer,.publish=native_publish,.status=native_status,
    .open_host=native_open_host,.work=native_work,.report=native_report,.finished=native_finished,.failed=native_failed,
    .value_lookup=native_value_lookup,.traffic=native_traffic,.write_begin=native_write_begin,.observe=native_observe,
    .model_devices=native_model_devices,.heartbeat=native_heartbeat
};
/* One instance from its start request; the batch form starts many in one command (docs/94 §5.3). */
static int start_one(const cJSON *request, const unsigned char *module, size_t size, int dry, cJSON **result)
{
    const char *id = js(request, "id");
    instance *in = NULL;
    int status = 0;
    if (!*id || strlen(id) > 64) { *result = failure("Invalid instance ID"); return 400; }
    for (unsigned i = 0; i < rt.high; i++)
        if (!strcmp(rt.instances[i].id, id)) { in = &rt.instances[i]; break; }
    {
        if (!in)
            for (unsigned i = 0; i < INSTANCES; i++)
                if (!rt.instances[i].id[0]) {
                    in = &rt.instances[i];
                    break;
                }
        if (!in) {
            *result = failure("Instance limit reached");
            return 429;
        }
        if ((unsigned)(in - rt.instances) + 1 > rt.high) rt.high = (unsigned)(in - rt.instances) + 1;
        rt.index_stale = 1; rt.members++; loud(in);
        halt(in, "stopped", NULL);
        cJSON_Delete(in->config);
        cJSON_Delete(in->data);
        cJSON_Delete(in->tools);
        cJSON_Delete(in->arguments);
        cJSON_Delete(in->reply);
        memset(in, 0, sizeof(*in));
        in->work_generation=++rt.work_generation;
        for (unsigned i = 0; i < CHANNELS; i++)
            in->channels[i].fd = -1;
        snprintf(in->id, sizeof(in->id), "%s", id);
        snprintf(in->plugin, sizeof(in->plugin), "%s", js(request, "plugin"));
        snprintf(in->version, sizeof(in->version), "%s", js(request, "version"));
        snprintf(in->name, sizeof(in->name), "%s", js(request, "name"));
        in->config = cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(request, "config"), 1);
        in->tools = cJSON_CreateArray();   /* calls are matched by name; descriptions and schemas stay in the package */
        const cJSON *tool;
        cJSON_ArrayForEach(tool, cJSON_GetObjectItemCaseSensitive(request, "tools")) {
            cJSON *named = cJSON_CreateObject();
            cJSON_AddStringToObject(named, "name", js(tool, "name"));
            cJSON_AddItemToArray(in->tools, named);
        }
        in->dry_run = dry;
        const cJSON *definition = cJSON_GetObjectItemCaseSensitive(request, "native");
        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(request, "trial"))) {
            in->trial_deadline = gw_now_ms() + 15000;
            in->trial_reap = gw_now_ms() + 120000;
        }
        in->record = !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(request, "history"));   /* absent: saved before the switch */
        if (definition) {
            if (!dry) history_prepare(in, definition);
            if (plugin_native_config(definition, in->config, in->error, sizeof(in->error)))
                in->native = plugin_native_new(definition, in->config, native_io, in, in->id, in->trial_deadline!=0);
            if (!in->native && !in->error[0]) snprintf(in->error, sizeof(in->error), "Native driver allocation failed");
        } else in->vm = plugin_vm_load(module, size, host, in, in->error, sizeof(in->error));
        if (!in->vm && !in->native) {
            snprintf(in->phase, sizeof(in->phase), "failed");
            status = 422;
        } else if (!dry) {
            in->running = 1;
            uint32_t args[1] = {0};
            snprintf(in->phase, sizeof(in->phase), "running");
            if (in->native) in->timer = gw_now_ms() + 1;
            else if (invoke(in, "gw_start", args, 0, NULL, 0))
                status = 422;
        }
        if (status)
            *result = failure(in->error);
        else {
            *result = cJSON_CreateObject();
            cJSON_AddBoolToObject(*result, "ok", 1);
        }
        if (dry) {
            halt(in, "stopped", NULL);
            in->id[0] = 0;
        }
    }
    return status;
}
static void execute(command *cmd)
{
    if (!strcmp(cmd->action, "validate")) {
        char error[192] = {0};
        plugin_vm *vm = plugin_vm_load(cmd->module, cmd->size, NULL, NULL, error, sizeof(error));
        cmd->status = vm ? 0 : 422;
        cmd->result = vm ? cJSON_CreateObject() : failure(error);
        plugin_vm_free(vm);
        return;
    }
    const char *id = js(cmd->request, "id");
    instance *in = NULL;
    cmd->status = 0;
    if (!strcmp(cmd->action, "history_batch")) {   /* the record switch of many devices, from the next cycle on */
        const cJSON *item;
        cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(cmd->request, "items")) {
            instance *target = find_instance(js(item, "id"));
            if (target) target->record = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "history"));
        }
        cmd->result = cJSON_CreateObject();
        return;
    }
    if (!strcmp(cmd->action, "start_batch")) {
        const cJSON *item, *items = cJSON_GetObjectItemCaseSensitive(cmd->request, "items");
        cJSON *results = cJSON_CreateArray();
        cJSON_ArrayForEach(item, items) {
            cJSON *one = NULL, *row = cJSON_CreateObject();
            int status = start_one(item, NULL, 0, 0, &one);
            cJSON_AddStringToObject(row, "id", js(item, "id"));
            cJSON_AddNumberToObject(row, "status", status);
            if (status) cJSON_AddStringToObject(row, "error", js(one, "error"));
            cJSON_Delete(one);
            cJSON_AddItemToArray(results, row);
        }
        cmd->result = cJSON_CreateObject();
        cJSON_AddItemToObject(cmd->result, "results", results);
        rt.structure = 1; rt.publish_at = 1; rt.trim = 1;
        return;
    }
    if (!*id || strlen(id) > 64) {
        cmd->status = 400;
        cmd->result = failure("Invalid instance ID");
        return;
    }
    for (unsigned i = 0; i < rt.high; i++)
        if (!strcmp(rt.instances[i].id, id)) {
            in = &rt.instances[i];
            break;
        }
    if (!strcmp(cmd->action, "start") || !strcmp(cmd->action, "validate")) {
        cmd->status = start_one(cmd->request, cmd->module, cmd->size, !strcmp(cmd->action, "validate"), &cmd->result);
    } else if (!in) {
        cmd->status = 404;
        cmd->result = failure("Instance not found");
    } else if (!strcmp(cmd->action,"inspect")) {
        cmd->result=instance_snapshot(in);
    } else if (!strcmp(cmd->action,"http.resolve")) {
        cmd->status=in->running?plugin_native_http_resolve(in->native,cmd->request):409;
        cmd->result=cmd->status?failure(cmd->status==422?"消息仍无法渲染，已保留原记录":
                     cmd->status==503?"HTTP 缓存写入失败":"异常消息已变化，请刷新后重试"):cJSON_CreateObject();
    } else if (!strcmp(cmd->action, "history")) {   /* the switch, applied from the next cycle on */
        in->record = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cmd->request, "history"));
        cmd->result = cJSON_CreateObject();
    } else if (!strcmp(cmd->action, "stop")) {
        if (in->native && plugin_native_stop(in->native) && !in->native_done) snprintf(in->phase,sizeof(in->phase),"stopping");
        else halt(in, "stopped", NULL);
        cmd->result = cJSON_CreateObject();
    } else if (!strcmp(cmd->action, "remove")) {
        halt(in, "stopped", NULL);
        cJSON_Delete(in->config);
        cJSON_Delete(in->data);
        cJSON_Delete(in->tools);
        cJSON_Delete(in->arguments);
        cJSON_Delete(in->reply);
        memset(in, 0, sizeof(*in));
        for (unsigned j = 0; j < CHANNELS; j++)
            in->channels[j].fd = -1;
        cmd->result = cJSON_CreateObject();
    } else if(!strcmp(cmd->action,"cancel_write")) {
        char generation[64];snprintf(generation,sizeof(generation),"%ld:%llu",(long)getpid(),(unsigned long long)in->work_generation);
        const cJSON *id=cJSON_GetObjectItemCaseSensitive(cmd->request,"requestId");pc_device_write result;
        uint64_t request=cJSON_IsNumber(id)&&id->valuedouble>0&&id->valuedouble<9007199254740992.0?(uint64_t)id->valuedouble:0;
        if(!in->running||!in->native||strcmp(generation,js(cmd->request,"runtimeGeneration"))||!plugin_native_write_status(in->native,request,&result)){
            cmd->status=409;cmd->result=failure("写入来源或请求已经变化");
        }else{
            plugin_native_cancel_write(in->native,request);(void)plugin_native_write_status(in->native,request,&result);
            const char *names[]={"none","queued","pending_response","plc_acknowledged","plc_rejected","uncertain","not_sent","partially_applied"};
            cmd->result=cJSON_CreateObject();cJSON_AddStringToObject(cmd->result,"delivery",names[result.delivery]);cJSON_AddNumberToObject(cmd->result,"exceptionCode",result.code);
        }
    } else if (!strcmp(cmd->action, "call")) {
        if(*js(cmd->request,"expectedGeneration")){
            char generation[64];snprintf(generation,sizeof(generation),"%ld:%llu",(long)getpid(),(unsigned long long)in->work_generation);
            if(strcmp(generation,js(cmd->request,"expectedGeneration"))){cmd->status=409;cmd->result=failure("来源设备已经重新配置，请重新核对");return;}
        }
        const char *tool = js(cmd->request, "tool");
        const cJSON *spec = NULL, *entry;
        cJSON_ArrayForEach(entry, in->tools) if (!strcmp(js(entry, "name"), tool))
        {
            spec = entry;
            break;
        }
        if (!in->running) {
            cmd->status = 409;
            cmd->result = failure("Instance is not running");
        } else if (!spec) {
            cmd->status = 404;
            cmd->result = failure("Tool is not registered by this plugin");
        } else if (in->native) {
            if(strcmp(tool,"read_status"))for(unsigned j=0;j<WRITES;j++)if(rt.writes[j].id&&rt.writes[j].source==(unsigned)(in-rt.instances)&&rt.writes[j].source_generation==in->work_generation){cmd->status=409;cmd->result=failure("设备正在执行服务写回，请稍后重试");return;}
            if (!strcmp(tool, "read_status")) { plugin_native_flush(in->native); cmd->result = in->data ? cJSON_Duplicate(in->data, 1) : cJSON_CreateObject(); }
            else {
                cmd->status=plugin_native_call(in->native,tool,cJSON_GetObjectItemCaseSensitive(cmd->request,"arguments"),&cmd->result);
                if ((cmd->status == 0 || cmd->status == 200) && *js(cmd->request, "expectedGeneration"))
                    track_card_receipt(in, receipt_request(cmd->result));
                if (cmd->status&&!cmd->result) cmd->result=failure(cmd->status==409?"MQTT 尚未就绪":cmd->status==429?"MQTT 在途或队列已满":"MQTT 发布参数无效");
            }
        } else {
            cJSON_Delete(in->arguments);
            in->arguments = cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(cmd->request, "arguments"), 1);
            cJSON_Delete(in->reply);
            in->reply = NULL;
            char *input = cJSON_PrintUnformatted(cmd->request);
            size_t length = input ? strlen(input) : 0;
            uint32_t args[1] = {(uint32_t)length};
            if (!input || length > PLUGIN_BUFFER_MAX || invoke(in, "gw_call", args, 1, input, length)) {
                cmd->status = 422;
                cmd->result = failure(in->error[0] ? in->error : "Invalid call payload");
            } else {
                cmd->result = in->reply ? cJSON_Duplicate(in->reply, 1) : cJSON_CreateObject();
                if (!in->reply)
                    cJSON_AddBoolToObject(cmd->result, "accepted", 1);
            }
            free(input);
            cJSON_Delete(in->arguments);
            in->arguments = NULL;
        }
    } else {
        cmd->status = 400;
        cmd->result = failure("Unknown runtime action");
    }
    if (!strcmp(cmd->action, "start") || !strcmp(cmd->action, "validate") || !strcmp(cmd->action, "remove")) rt.structure = 1;
    else if (in && !strcmp(cmd->action, "stop")) touch(in, DIRTY_STATE);
    else if (in && (!strcmp(cmd->action, "call") || !strcmp(cmd->action, "cancel_write"))) touch(in, DIRTY_DATA);
    rt.publish_at = 1;
}
static int drain_mqtt(instance *in)
{
    if (!in || !in->running || !in->native || strcmp(in->protocol,"mqtt-client")) return 0;
    if (plugin_native_stop(in->native) && !in->native_done) {
        snprintf(in->phase,sizeof(in->phase),"stopping"); loud(in); return 1;
    }
    return 0;
}
static int drain_command(command *cmd)
{
    int waiting=0;
    if (!strcmp(cmd->action,"start_batch")) {
        const cJSON *item;
        cJSON_ArrayForEach(item,cJSON_GetObjectItemCaseSensitive(cmd->request,"items"))
            waiting |= drain_mqtt(find_instance(js(item,"id")));
    } else if (!strcmp(cmd->action,"start") || !strcmp(cmd->action,"remove"))
        waiting=drain_mqtt(find_instance(js(cmd->request,"id")));
    return waiting;
}
static void *worker(void *unused)
{
    (void)unused;
    long long published = 0;
    size_t slots = (size_t)INSTANCES * (CHANNELS+1);   /* sized once from the configured ceiling */
    struct pollfd *fds = malloc((2 + slots) * sizeof(*fds));
    instance **owners = malloc(slots * sizeof(*owners));
    unsigned *indices = malloc(slots * sizeof(*indices));
    uint64_t *generations = malloc(slots * sizeof(*generations));
    int ready = fds && owners && indices && generations;
    pthread_mutex_lock(&rt.lock);
    rt.ready = ready ? 1 : -1;
    pthread_cond_signal(&rt.startup);
    pthread_mutex_unlock(&rt.lock);
    if (!ready) {
        free(fds); free(owners); free(indices); free(generations);
        return NULL;
    }
    command *held=NULL;
    long long shutdown_at=0;
    for (;;) {
        if (atomic_load(&rt.stop)) {
            if (!shutdown_at) shutdown_at=gw_now_ms()+2500;
            int waiting=0;
            for (unsigned i=0;i<rt.high;i++) waiting |= drain_mqtt(&rt.instances[i]);
            if (!waiting || gw_now_ms()>=shutdown_at) break;
        }
        complete_writes();
        unsigned count = 2;
        long long now = gw_now_ms(), due = (held || shutdown_at) ? now + 10 : 0;
        fds[0] = (struct pollfd){rt.wake, POLLIN, 0};
        fds[1] = (struct pollfd){rt.timer, POLLIN, 0};
        for (unsigned i = 0; i < rt.high; i++) {
            if (rt.quiet[i]) continue;   /* a dial-in device: the engine thread polls it */
            instance *in = &rt.instances[i];
            if (in->trial_reap && now >= in->trial_reap) {
                halt(in, "stopped", NULL);
                cJSON_Delete(in->config); cJSON_Delete(in->data); cJSON_Delete(in->tools);
                cJSON_Delete(in->arguments); cJSON_Delete(in->reply);
                memset(in, 0, sizeof(*in));
                for (unsigned j=0;j<CHANNELS;j++) in->channels[j].fd=-1;
                rt.structure = 1; rt.publish_at = 1;
            }
            if (in->trial_reap && (!due || in->trial_reap < due)) due=in->trial_reap;
            if (!in->running) continue;
            if (in->trial_deadline && now >= in->trial_deadline) {
                halt(in, "trial_failed", "试读超时，连接已释放"); in->trial_deadline=0; continue;
            }
            if (in->trial_deadline && (!due || in->trial_deadline < due)) due=in->trial_deadline;
            if (in->timer && (!due || in->timer < due))
                due = in->timer;
            for (unsigned j = 0; j < CHANNELS; j++) {
                channel *ch = &in->channels[j];
                if (ch->fd < 0)
                    continue;
                if (ch->notify) {
                    ch->notify = 0;
                    event(in, 1, (int)j + 1, NULL, 0);
                    if (!in->running)
                        break;
                }
                if (ch->fd < 0)
                    continue;
                fds[count] = (struct pollfd){
                    ch->fd, (short)(POLLIN | ((ch->connecting || ch->length) ? POLLOUT : 0)), 0};
                owners[count - 2] = in;
                indices[count - 2] = j;
                generations[count - 2] = ch->generation;
                count++;
                if (ch->deadline && (!due || ch->deadline < due))
                    due = ch->deadline;
            }
            int native_fd=in->running?plugin_native_fd(in->native):-1;
            if(native_fd>=0) {
                fds[count]=(struct pollfd){native_fd,POLLIN,0};owners[count-2]=in;
                indices[count-2]=CHANNELS;generations[count-2]=in->work_generation;count++;
            } else if(in->running&&!in->timer&&!in->trial_deadline&&!in->trial_reap&&plugin_native_dialin_token(in->native)) {
                int open=0; for(unsigned j=0;j<CHANNELS;j++) open|=in->channels[j].fd>=0||in->channels[j].notify;
                if(!open) rt.quiet[i]=1;   /* loud() clears it: a timer, a channel, start or stop */
            }
        }
        if (rt.publish_at) {
            long long at = published + 100;
            if (at < now)
                at = now;
            if (!due || at < due)
                due = at;
        }
        for(unsigned j=0;j<WRITES;j++)if(rt.writes[j].id&&(!due||rt.writes[j].deadline<due))due=rt.writes[j].deadline;
        gw_timer_at(rt.timer, due);
        if (poll(fds, count, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[0].revents)
            gw_drain(rt.wake);
        if (fds[1].revents)
            gw_drain(rt.timer);
        for (unsigned budget = 0; !atomic_load(&rt.stop) && budget < 4; budget++) {
            pthread_mutex_lock(&rt.lock);
            command *cmd = held; held=NULL;
            if (!cmd && rt.count) {
                cmd = rt.queue[rt.head];
                rt.head = (rt.head + 1) % QUEUE;
                rt.count--;
            }
            pthread_mutex_unlock(&rt.lock);
            if (!cmd)
                break;
            if (cmd->deadline < gw_now_ms()) {
                cmd->status = 504;
                cmd->result = failure("Runtime request expired");
            } else if (drain_command(cmd)) { held=cmd; break; }
            else execute(cmd);
            pthread_mutex_lock(&cmd->lock);
            cmd->done = 1;
            pthread_cond_signal(&cmd->changed);
            pthread_mutex_unlock(&cmd->lock);
            unref(cmd);
        }
        pthread_mutex_lock(&rt.lock);
        if (rt.count && !held)
            gw_wake(rt.wake);
        pthread_mutex_unlock(&rt.lock);
        now = gw_now_ms();
        for (unsigned budget=0;budget<4;budget++) {
            plugin_work_item *item=plugin_work_take(rt.work); if (!item) break;
            for (unsigned i=0;i<rt.high;i++) {
                instance *in=&rt.instances[i];
                if (in->running&&in->native&&in->work_generation==item->owner) {
                    plugin_native_complete(in->native,item);
                    if (in->trial_done) { halt(in,cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(in->data,"ok"))?"trial_success":"trial_failed",NULL); in->trial_deadline=0; }
                    else if (in->native_done) halt(in,in->native_done==2?"failed":"stopped",NULL);
                    break;
                }
            }
            plugin_work_item_free(item);
            if (budget==3) gw_wake(rt.wake);
        }
        /* Dial-in results (docs/94): the token proves the instance still runs the attaching device. */
        for (unsigned budget=0;budget<512;budget++) {
            dialin_result *r=dialin_take(); if (!r) break;
            instance *in=r->owner;
            if (in>=rt.instances&&in<rt.instances+INSTANCES&&in->running&&in->native&&plugin_native_dialin_token(in->native)==r->token)
                plugin_native_dialin(in->native,r);
            free(r);
            if (budget==511) gw_wake(rt.wake);
        }
        for (unsigned k = 2; k < count; k++) {
            instance *in = owners[k - 2];
            unsigned index = indices[k - 2];
            if(index==CHANNELS) {
                if(in->running&&in->native&&in->work_generation==generations[k-2]&&
                   plugin_native_fd(in->native)==fds[k].fd&&fds[k].revents) event(in,6,0,NULL,0);
                continue;
            }
            channel *ch = &in->channels[index];
            short events = fds[k].revents;
            if (!in->running || ch->fd != fds[k].fd || ch->generation != generations[k - 2])
                continue;
            if (ch->deadline && now >= ch->deadline) {
                channel_close(in, ch);
                event(in, 3, (int)index + 1, "timeout", 7);
                continue;
            }
            if (ch->connecting && (events & (POLLOUT | POLLERR | POLLHUP))) {
                int error = 0;
                socklen_t size = sizeof(error);
                if (getsockopt(ch->fd, SOL_SOCKET, SO_ERROR, &error, &size) || error) {
                    channel_close(in, ch);
                    event(in, 3, (int)index + 1, "connect", 7);
                    continue;
                }
                ch->connecting = 0;
                ch->deadline = ch->length ? now + 5000 : 0;
                event(in, 1, (int)index + 1, NULL, 0);
            }
            if (!in->running || ch->fd < 0 || ch->generation != generations[k - 2])
                continue;
            if (ch->listening && (events & POLLIN)) {
                int fd = accept4(ch->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (fd >= 0) {
                    int slot = -1;
                    for (int j = 0; j < CHANNELS; j++)
                        if (in->channels[j].fd < 0) {
                            slot = j;
                            break;
                        }
                    if (slot < 0)
                        close(fd);
                    else {
                        channel *peer = &in->channels[slot];
                        peer->fd = fd; loud(in);
                        peer->generation = ++rt.generation;
                        peer->notify = 1;
                        peer->datagram = 0;
                        touch(in, DIRTY_STATE);
                        gw_wake(rt.wake);
                    }
                }
                continue;
            }
            if (!ch->connecting && ch->length && (events & POLLOUT)) {
                ssize_t n = write(ch->fd, ch->output + ch->offset, ch->length - ch->offset);
                if (ch->datagram && n >= 0 && (size_t)n != ch->length) {
                    channel_close(in, ch);
                    event(in, 3, (int)index + 1, "datagram", 8);
                    continue;
                }
                if (n > 0) {
                    ch->offset += (size_t)n;
                    in->tx += (uint64_t)n;
                    if (ch->offset == ch->length) {
                        ch->offset = ch->length = 0;
                        ch->deadline = 0;
                        event(in, 5, (int)index + 1, NULL, 0);
                    }
                    touch(in, DIRTY_DATA);
                } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
                    channel_close(in, ch);
                    event(in, 3, (int)index + 1, "write", 5);
                    continue;
                }
            }
            if (!in->running || ch->fd < 0 || ch->generation != generations[k - 2])
                continue;
            if (events & POLLIN) {
                unsigned char buffer[PLUGIN_BUFFER_MAX];
                ssize_t n = ch->datagram ? recv(ch->fd, buffer, sizeof(buffer), MSG_TRUNC)
                                         : read(ch->fd, buffer, sizeof(buffer));
                if (n > (ssize_t)sizeof(buffer)) {
                    channel_close(in, ch);
                    event(in, 3, (int)index + 1, "oversize", 8);
                    continue;
                }
                if (n > 0 || (n == 0 && ch->datagram)) {
                    in->rx += (uint64_t)n;
                    in->last_rx = (long long)time(NULL);
                    touch(in, DIRTY_DATA);
                    event(in, 2, (int)index + 1, buffer, (size_t)n);
                } else if (!n || (errno != EAGAIN && errno != EINTR)) {
                    channel_close(in, ch);
                    event(in, 3, (int)index + 1, NULL, 0);
                }
            }
            if (in->running && ch->fd >= 0 && ch->generation == generations[k - 2] &&
                (events & (POLLHUP | POLLERR | POLLNVAL))) {
                channel_close(in, ch);
                event(in, 3, (int)index + 1, NULL, 0);
            }
        }
        for (unsigned i = 0; i < rt.high; i++) {
            if (rt.quiet[i]) continue;   /* quiet: no timer */
            instance *in = &rt.instances[i];
            if (in->running && in->timer && now >= in->timer) {
                in->timer = 0;
                event(in, 4, 0, NULL, 0);
            }
        }
        complete_writes();
        if (rt.publish_at && now >= published + 100) {
            publish();
            published = now;
        }
    }
    if (held) {
        pthread_mutex_lock(&held->lock); held->status=503; held->done=1;
        pthread_cond_signal(&held->changed); pthread_mutex_unlock(&held->lock); unref(held);
    }
    for (unsigned i = 0; i < INSTANCES; i++) {
        instance *in = &rt.instances[i];
        halt(in, "stopped", NULL);
        cJSON_Delete(in->config);
        cJSON_Delete(in->data);
        cJSON_Delete(in->reply);
        cJSON_Delete(in->arguments);
        cJSON_Delete(in->tools);
    }
    plugin_vm_shutdown();
    plugin_work_free(rt.work); rt.work=NULL;
    memset(rt.instances, 0, (size_t)INSTANCES * sizeof(*rt.instances));
    free(fds); free(owners); free(indices); free(generations);
    return NULL;
}
int plugin_runtime_start(void)
{
    if (rt.started)
        return 0;
    /* The inherited 1024-FD soft limit cannot serve 1024 network instances.
     * Raise only this process's soft limit, within the inherited hard limit. */
    struct rlimit limit;
    if(getrlimit(RLIMIT_NOFILE,&limit))return -1;
    rt.capacity=plugin_instance_limit();
    rlim_t minimum=(rlim_t)rt.capacity*(CHANNELS+4u)+256u;   /* also covers one dial-in connection per device */
    if(minimum>limit.rlim_max)minimum=limit.rlim_max;
    if(limit.rlim_cur<minimum) { limit.rlim_cur=minimum;if(setrlimit(RLIMIT_NOFILE,&limit))return -1; }
    serial_ports_init_once();
    rt.dirty_count = 0;
    if (!(rt.instances = calloc(rt.capacity, sizeof(*rt.instances))) || !(rt.dirty_list = calloc(rt.capacity, sizeof(*rt.dirty_list))) ||
        !(rt.quiet = calloc(rt.capacity, 1))) goto failed;
    rt.high = 0;
    for (unsigned i = 0; i < INSTANCES; i++)
        for (unsigned j = 0; j < CHANNELS; j++)
            rt.instances[i].channels[j].fd = -1;
    atomic_store(&rt.stop, 0);
    rt.wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    rt.timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (rt.wake >= 0 && dialin_start(rt.wake))
        gw_log("[plugins] dial-in engine did not start");
    if (rt.wake < 0 || rt.timer < 0 || pthread_create(&rt.thread, NULL, worker, NULL))
        goto failed;
    pthread_mutex_lock(&rt.lock);
    while (!rt.ready) pthread_cond_wait(&rt.startup, &rt.lock);
    rt.started = rt.ready > 0;
    pthread_mutex_unlock(&rt.lock);
    if (rt.started) return 0;
    pthread_join(rt.thread, NULL);
failed:
    dialin_stop();
    if (rt.wake >= 0) close(rt.wake);
    if (rt.timer >= 0) close(rt.timer);
    rt.wake = rt.timer = -1;
    pthread_mutex_lock(&rt.lock);
    rt.ready = 0;
    free(rt.instances); rt.instances = NULL;
    free(rt.dirty_list); rt.dirty_list = NULL;
    free(rt.quiet); rt.quiet = NULL;
    pthread_mutex_unlock(&rt.lock);
    return -1;
}
void plugin_runtime_stop(void)
{
    if (!rt.started)
        return;
    atomic_store(&rt.stop, 1);
    gw_wake(rt.wake);
    pthread_join(rt.thread, NULL);
    plugin_spool_flush_all();
    dialin_stop();
    pthread_mutex_lock(&rt.lock);
    while (rt.count) {
        command *c = rt.queue[rt.head];
        rt.head = (rt.head + 1) % QUEUE;
        rt.count--;
        pthread_mutex_lock(&c->lock);
        c->status = 503;
        c->done = 1;
        pthread_cond_signal(&c->changed);
        pthread_mutex_unlock(&c->lock);
        unref(c);
    }
    for (unsigned i = 0; i < CARD_RECEIPTS; i++)
        cJSON_Delete(rt.card_receipts[i].terminal);
    memset(rt.card_receipts, 0, sizeof(rt.card_receipts));
    rt.next_card_receipt = 0;
    cJSON_Delete(rt.snapshot);
    rt.snapshot = NULL;
    cJSON_Delete(rt.data_ids);
    rt.data_ids = NULL;
    free(rt.instances);
    rt.instances = NULL;
    free(rt.dirty_list);
    rt.dirty_list = NULL; rt.dirty_count = 0;
    free(rt.quiet); rt.quiet = NULL;
    free(rt.index); rt.index = NULL; rt.index_size = 0; rt.index_stale = 1;
    rt.started = 0;
    rt.ready = 0;
    pthread_mutex_unlock(&rt.lock);
    close(rt.wake);
    close(rt.timer);
    rt.wake = rt.timer = -1;
}
int plugin_runtime_request(const char *action, const cJSON *request, const void *module, size_t size,
                           cJSON **result)
{
    *result = NULL;
    if (size > PLUGIN_MODULE_MAX)
        return 413;
    command *cmd = calloc(1, sizeof(*cmd));
    if (!cmd)
        return 503;
    pthread_mutex_init(&cmd->lock, NULL);
    pthread_cond_init(&cmd->changed, NULL);
    atomic_init(&cmd->refs, 1);
    snprintf(cmd->action, sizeof(cmd->action), "%s", action);
    cmd->request = cJSON_Duplicate(request, 1);
    int drains = !strcmp(action,"start") || !strcmp(action,"start_batch") || !strcmp(action,"remove");
    cmd->deadline = gw_now_ms() + (drains ? 5000 : 2000);
    if (size) {
        cmd->module = malloc(size);
        if (!cmd->module) {
            unref(cmd);
            return 503;
        }
        memcpy(cmd->module, module, size);
    }
    cmd->size = size;
    pthread_mutex_lock(&rt.lock);
    if (!rt.started || rt.ready < 0 || atomic_load(&rt.stop) || rt.count == QUEUE) {
        pthread_mutex_unlock(&rt.lock);
        unref(cmd);
        return 503;
    }
    atomic_fetch_add(&cmd->refs, 1);
    rt.queue[(rt.head + rt.count) % QUEUE] = cmd;
    rt.count++;
    gw_wake(rt.wake);
    pthread_mutex_unlock(&rt.lock);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += drains ? 6 : 3;
    pthread_mutex_lock(&cmd->lock);
    while (!cmd->done)
        if (pthread_cond_timedwait(&cmd->changed, &cmd->lock, &deadline) == ETIMEDOUT)
            break;
    int status = cmd->done ? cmd->status : 504;
    if (cmd->done) {
        *result = cmd->result;
        cmd->result = NULL;
    }
    pthread_mutex_unlock(&cmd->lock);
    unref(cmd);
    return status;
}
