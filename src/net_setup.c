#include "net_setup.h"
#include "net_guard.h"
#include "recovery.h"
#include "disk.h"
#include <inttypes.h>
#include "systemd/sd-bus.h"
#include <sys/epoll.h>
#include <arpa/inet.h>
#include <poll.h>
#include <ctype.h>
#include <sys/random.h>

#define NM "org.freedesktop.NetworkManager"
#define ROOT "/org/freedesktop/NetworkManager"
#define PROP "org.freedesktop.DBus.Properties"
#define DEV NM ".Device"
#define CON NM ".Settings.Connection"
#define ACTIVE NM ".Connection.Active"
#define SETTINGS ROOT "/Settings"
#define SETTINGS_IFACE NM ".Settings"
#define CHECKPOINT_PREFIX ROOT "/Checkpoint/"
#define BUS_EVENT 6
#define MAX_DEV 16

#define MAX_AP 32
typedef struct { char ssid[33]; unsigned flags, wpa, rsn; unsigned char strength; } wifi_ap;
typedef struct {
    char path[192], iface[32], method[24], address[16], gateway[16], ssid[33], security[32], owner[64];
    uint64_t applied_version;
    char active_connection[192];
    unsigned type, state, mode, prefix, dns[3];
    int offline, profile_blocked;
    char profile_path[192], profile_uuid[37], profile_name[128];
    int dns_n, known, ap_count, enterprise_auth, local4, local6, ignore_dns4, ignore_dns6, manual_dns6, multiple_ipv4, extra_dns4;
    wifi_ap aps[MAX_AP];
    uint64_t revision;
} device_info;
typedef struct {
    char iface[32], ssid[33], password[65], address[16], gateway[16], uuid[37], purpose[16];
    unsigned prefix, dns[3]; int dns_n, wifi, manual, open, local4, local6, ignore_dns4, ignore_dns6;
} network_config;
static struct {
    sd_bus *bus; sd_bus_slot *slot;
    sd_bus_message *applied, *ap_paths, *profile_paths, *best_profile;
    device_info offline_check;
    const char *profile_cursor;
    int best_priority, profile_tied, profile_disabled, offline_operation, disconnect_operation;
    uint64_t best_timestamp;
    int epfd, fd, available, count, index, phase, active, error, guarded, published_count;
    uint64_t revision, expected_version;
    unsigned expected_state;
    int result_phase, refresh_required, journal_present;
    long long refresh_at, poll_at, rollback_at, reconcile_at;
    long long disconnect_deadline;
    char epoch[37], request_id[33], owner[64], bus_id[33], candidate_owner[64], expected_owner[64], journal_path[512];
    char checkpoint[192], connection[192], active_path[192], device[192];
    char message[256];
    device_info devices[MAX_DEV], published[MAX_DEV];
    network_config cfg;
} n;
enum { IDLE, DISCOVER, DEVICE, DEVICE_WIFI, DEVICE_CONFIG, DEVICE_APS, DEVICE_AP, SCAN,
       CARRIER, PROFILE_LIST, PROFILE_READ,
       CHECK_CURRENT, CHECK_CARRIER, CHECK_PROFILE_LIST, CHECK_PROFILE_READ, CHECK_WRITE_CARRIER, OFFLINE_SAVE,
       DISCONNECT_MODE, DISCONNECT_DEVICE, DISCONNECT_SEND, DISCONNECT_VERIFY,
       CHECKPOINT, ACTIVATE, WAIT, RECORD, SAVE, RECOVER_FIND, RECOVER_STATUS,
       DESTROY, ROLLBACK, VERIFY_DESTROY, VERIFY_DEVICE, VERIFY_ACTIVE_PATH,
       VERIFY_UUID, VERIFY_ACTIVE_STATE, VERIFY_ROLLBACK, DONE, ERROR };
static int reply(sd_bus_message *, void *, sd_bus_error *);
static int eligible(const device_info *d);
static void inspect_config(void);
static const device_info *find_device(const char *iface);
static int send_method_to(const char *dest, const char *path, const char *iface, const char *method, const char *sig, ...)
{
    sd_bus_message *m = NULL;
    int r = sd_bus_message_new_method_call(n.bus, &m, dest, path, iface, method);
    va_list args; va_start(args, sig);
    if (r >= 0 && sig) r = sd_bus_message_appendv(m, sig, args);
    va_end(args);
    if (r >= 0) r = sd_bus_call_async(n.bus, &n.slot, m, reply, NULL, 8000000);
    sd_bus_message_unref(m); return r;
}
#define send_method(path, iface, method, ...) send_method_to(NM, path, iface, method, __VA_ARGS__)
static int make_uuid(char out[37])
{
    unsigned char uuid[16];
    if(getrandom(uuid,sizeof(uuid),GRND_NONBLOCK)!=(ssize_t)sizeof(uuid))return 0;
    uuid[6]=(uuid[6]&15)|64;uuid[8]=(uuid[8]&63)|128;
    snprintf(out,37,"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             uuid[0],uuid[1],uuid[2],uuid[3],uuid[4],uuid[5],uuid[6],uuid[7],
             uuid[8],uuid[9],uuid[10],uuid[11],uuid[12],uuid[13],uuid[14],uuid[15]);
    return 1;
}
static const char *jstr(const cJSON *j, const char *key)
{ const cJSON *v=cJSON_GetObjectItemCaseSensitive(j,key);return cJSON_IsString(v)?v->valuestring:""; }
static int valid_hex(const char *s, size_t length)
{ return strlen(s)==length && strspn(s,"0123456789abcdef")==length; }
static int valid_uuid(const char *s)
{
    if(strlen(s)!=36)return 0;
    for(size_t i=0;i<36;i++)
        if((i==8||i==13||i==18||i==23)?s[i]!='-':!strchr("0123456789abcdef",s[i]))return 0;
    return 1;
}
static int current_bus_id(char out[33])
{
    sd_id128_t id;
    return n.bus && sd_bus_get_bus_id(n.bus,&id)>=0 && sd_id128_to_string(id,out);
}
static int network_busy(void)
{ return n.phase>=CHECK_CURRENT && n.phase<=VERIFY_ROLLBACK; }
static void message(const char *s) { snprintf(n.message, sizeof(n.message), "%s", s); }
static int open_c(sd_bus_message *m, char type, const char *contents)
{ return sd_bus_message_open_container(m, type, contents); }
static int close_c(sd_bus_message *m) { return sd_bus_message_close_container(m); }
#define TRY(call) do { if ((r = (call)) < 0) goto fail; } while (0)
static int entry(sd_bus_message *m, const char *name, const char *type, ...)
{
    int r; va_list args; va_start(args, type);
    TRY(open_c(m, 'e', "sv")); TRY(sd_bus_message_append(m, "s", name));
    TRY(open_c(m, 'v', type)); TRY(sd_bus_message_appendv(m, type, args));
    TRY(close_c(m)); TRY(close_c(m));
fail: va_end(args); return r;
}
static int section(sd_bus_message *m, const char *name)
{
    int r; TRY(open_c(m, 'e', "sa{sv}")); TRY(sd_bus_message_append(m, "s", name)); TRY(open_c(m, 'a', "{sv}"));
fail: return r;
}
static int end_section(sd_bus_message *m)
{ int r; TRY(close_c(m)); TRY(close_c(m)); fail: return r; }
/* Keep effective IP properties the setup form does not edit. When both D-Bus
 * representations exist, the legacy aliases would override the richer values. */
static int copy_applied_ip(sd_bus_message *out, int ipv4)
{
    sd_bus_message *in = n.applied;
    if (!in)
        return 0;
    int r, method = 0;
    TRY(sd_bus_message_rewind(in, 1));
    TRY(sd_bus_message_enter_container(in, 'a', "{sa{sv}}"));
    while ((r = sd_bus_message_enter_container(in, 'e', "sa{sv}")) > 0) {
        const char *name;
        TRY(sd_bus_message_read(in, "s", &name));
        if (strcmp(name, ipv4 ? "ipv4" : "ipv6")) {
            TRY(sd_bus_message_skip(in, "a{sv}"));
            TRY(sd_bus_message_exit_container(in));
            continue;
        }
        int routes = 0, addresses = 0, dns = 0;
        TRY(sd_bus_message_enter_container(in, 'a', "{sv}"));
        while ((r = sd_bus_message_enter_container(in, 'e', "sv")) > 0) {
            const char *key;
            TRY(sd_bus_message_read(in, "s", &key));
            routes |= !strcmp(key, "route-data");
            addresses |= !strcmp(key, "address-data");
            dns |= !strcmp(key, "dns-data");
            TRY(sd_bus_message_skip(in, "v"));
            TRY(sd_bus_message_exit_container(in));
        }
        if (r < 0)
            return r;
        TRY(sd_bus_message_rewind(in, 0));
        while ((r = sd_bus_message_enter_container(in, 'e', "sv")) > 0) {
            const char *key;
            TRY(sd_bus_message_read(in, "s", &key));
            if (!strcmp(key, "never-default") || !strcmp(key, "ignore-auto-dns") ||
                (routes && !strcmp(key, "routes")) || (addresses && !strcmp(key, "addresses")) ||
                (dns && !strcmp(key, "dns")) ||
                (ipv4 && (!strcmp(key, "method") || !strcmp(key, "gateway") ||
                          !strcmp(key, "addresses") || !strcmp(key, "address-data") ||
                          !strcmp(key, "dns") || !strcmp(key, "dns-data")))) {
                TRY(sd_bus_message_skip(in, "v"));
            } else {
                method |= !strcmp(key, "method");
                TRY(open_c(out, 'e', "sv"));
                TRY(sd_bus_message_append(out, "s", key));
                TRY(sd_bus_message_copy(out, in, 0));
                TRY(close_c(out));
            }
            TRY(sd_bus_message_exit_container(in));
        }
        return r < 0 ? r : method;
    }
fail:
    return r;
}
/* Effective settings omit secrets, so enterprise authentication is read-only.
 * An ordinary Ethernet link section can be copied verbatim, including MTU. */
static int copy_ethernet(sd_bus_message *out)
{
    sd_bus_message *in = n.applied;
    if (!in) return 0;
    int r;
    TRY(sd_bus_message_rewind(in, 1));
    TRY(sd_bus_message_enter_container(in, 'a', "{sa{sv}}"));
    while ((r = sd_bus_message_enter_container(in, 'e', "sa{sv}")) > 0) {
        const char *name;
        TRY(sd_bus_message_read(in, "s", &name));
        if (!strcmp(name, "802-3-ethernet")) {
            TRY(open_c(out, 'e', "sa{sv}"));
            TRY(sd_bus_message_append(out, "s", name));
            TRY(sd_bus_message_copy(out, in, 0));
            return close_c(out);
        }
        TRY(sd_bus_message_skip(in, "a{sv}"));
        TRY(sd_bus_message_exit_container(in));
    }
fail:
    return r;
}
/* Retain the saved profile identity, Ethernet options and other settings.
 * The two IP sections below replace only properties editable in the form. */
static int copy_saved_sections(sd_bus_message *out)
{
    sd_bus_message *in = n.applied;
    int r;
    TRY(sd_bus_message_rewind(in, 1));
    TRY(sd_bus_message_enter_container(in, 'a', "{sa{sv}}"));
    while ((r = sd_bus_message_enter_container(in, 'e', "sa{sv}")) > 0) {
        const char *name;
        TRY(sd_bus_message_read(in, "s", &name));
        if (strcmp(name, "ipv4") && strcmp(name, "ipv6")) {
            TRY(open_c(out, 'e', "sa{sv}"));
            TRY(sd_bus_message_append(out, "s", name));
            TRY(sd_bus_message_copy(out, in, 0));
            TRY(close_c(out));
        } else TRY(sd_bus_message_skip(in, "a{sv}"));
        TRY(sd_bus_message_exit_container(in));
    }
fail: return r;
}
static int connection_link_data(sd_bus_message *m, int persist)
{
    int r; char id[64]; snprintf(id, sizeof(id), "gw-setup-%s", n.cfg.iface);
    if (n.phase == OFFLINE_SAVE && n.applied) return copy_saved_sections(m);
    TRY(section(m, "connection"));
    TRY(entry(m, "id", "s", id));
    TRY(entry(m, "uuid", "s", n.cfg.uuid));
    TRY(entry(m, "type", "s", n.cfg.wifi ? "802-11-wireless" : "802-3-ethernet"));
    TRY(entry(m, "interface-name", "s", n.cfg.iface));
    TRY(entry(m, "autoconnect", "b", persist));
    TRY(entry(m, "autoconnect-priority", "i", 100));
    TRY(end_section(m));
    if (n.cfg.wifi) {
        TRY(section(m, "802-11-wireless"));
        TRY(entry(m, "mode", "s", "infrastructure"));
        TRY(open_c(m, 'e', "sv")); TRY(sd_bus_message_append(m, "s", "ssid"));
        TRY(open_c(m, 'v', "ay")); TRY(sd_bus_message_append_array(m, 'y', n.cfg.ssid, strlen(n.cfg.ssid)));
        TRY(close_c(m)); TRY(close_c(m));
        TRY(end_section(m));
        if (!n.cfg.open) {
            TRY(section(m, "802-11-wireless-security"));
            TRY(entry(m, "key-mgmt", "s", "wpa-psk"));
            TRY(entry(m, "psk", "s", n.cfg.password));
            TRY(end_section(m));
        }
    }
    if (!n.cfg.wifi) TRY(copy_ethernet(m));
fail: return r;
}
static int connection_data(sd_bus_message *m, int persist)
{
    int r;
    TRY(open_c(m, 'a', "{sa{sv}}"));
    TRY(connection_link_data(m, persist));
    TRY(section(m, "ipv4"));
    TRY(copy_applied_ip(m, 1));
    TRY(entry(m, "method", "s", n.cfg.manual ? "manual" : "auto"));
    TRY(entry(m, "never-default", "b", n.cfg.local4));
    if (n.cfg.ignore_dns4 && !n.cfg.dns_n) TRY(entry(m, "ignore-auto-dns", "b", 1));
    if (n.cfg.manual) {
        TRY(open_c(m, 'e', "sv")); TRY(sd_bus_message_append(m, "s", "address-data"));
        TRY(open_c(m, 'v', "aa{sv}")); TRY(open_c(m, 'a', "a{sv}")); TRY(open_c(m, 'a', "{sv}"));
        TRY(entry(m, "address", "s", n.cfg.address)); TRY(entry(m, "prefix", "u", n.cfg.prefix));
        TRY(close_c(m)); TRY(close_c(m)); TRY(close_c(m)); TRY(close_c(m));
        if (n.cfg.gateway[0]) TRY(entry(m, "gateway", "s", n.cfg.gateway));
    }
    if (n.cfg.dns_n) {
        TRY(open_c(m, 'e', "sv")); TRY(sd_bus_message_append(m, "s", "dns"));
        TRY(open_c(m, 'v', "au")); TRY(sd_bus_message_append_array(m, 'u', n.cfg.dns, (size_t)n.cfg.dns_n * 4));
        TRY(close_c(m)); TRY(close_c(m));
        TRY(entry(m, "ignore-auto-dns", "b", 1));
    }
    TRY(end_section(m));
    TRY(section(m, "ipv6"));
    TRY(copy_applied_ip(m, 0));
    if (!r) TRY(entry(m, "method", "s", "auto"));
    TRY(entry(m, "never-default", "b", n.cfg.local6));
    if (n.cfg.ignore_dns6) TRY(entry(m, "ignore-auto-dns", "b", 1));
    TRY(end_section(m));
    TRY(close_c(m));
fail: return r;
}
static int send_connection(int save)
{
    sd_bus_message *m = NULL; int r;
    TRY(sd_bus_message_new_method_call(n.bus, &m, n.owner, save ? n.connection : ROOT,
                                      save ? CON : NM, save ? "Update2" : "AddAndActivateConnection2"));
    TRY(connection_data(m, save));
    if (save) TRY(sd_bus_message_append(m, "u", 1U)); /* persist TO_DISK only after explicit confirmation */
    else TRY(sd_bus_message_append(m, "oo", n.device, "/"));
    TRY(open_c(m, 'a', "{sv}"));
    if (!save) TRY(entry(m, "persist", "s", "volatile"));
    TRY(close_c(m));
    TRY(sd_bus_call_async(n.bus, &n.slot, m, reply, NULL, 8000000));
fail: sd_bus_message_unref(m); return r;
}
static int create_checkpoint(void)
{
    sd_bus_message *m = NULL; int r;
    TRY(sd_bus_message_new_method_call(n.bus, &m, n.expected_owner, ROOT, NM, "CheckpointCreate"));
    TRY(open_c(m, 'a', "o")); TRY(sd_bus_message_append(m, "o", n.device)); TRY(close_c(m));
    TRY(sd_bus_message_append(m, "uu", 90U, 0U));
    TRY(sd_bus_call_async(n.bus, &n.slot, m, reply, NULL, 8000000));
fail: sd_bus_message_unref(m); return r;
}
typedef struct {
    disk_job job;
    char path[sizeof(n.journal_path)];
    char *record;
} network_journal_job;
static int send_checkpoint_action(const char *method)
{ return send_method_to(n.owner,ROOT,NM,method,"o",n.checkpoint); }

static void journal_run(disk_job *job)
{
    network_journal_job *j=(network_journal_job *)job;
    if(j->record)job->error=setup_write_file(j->path,j->record,strlen(j->record),0600);
    else if(unlink(j->path) && errno!=ENOENT)job->error=-1;
}
static void journal_removed(disk_job *job)
{
    if(job->error)gw_log("接口确认记录暂未清除");
}
static void journal_destroy(disk_job *job)
{
    network_journal_job *j=(network_journal_job *)job;
    free(j->record);free(j);
}
static int submit_journal(char *record, void (*complete)(disk_job *))
{
    network_journal_job *j=calloc(1,sizeof(*j));
    if(!j){free(record);return -1;}
    j->job=(disk_job){.detached=1,.deadline=gw_now_ms()+30000,.charge=sizeof(*j),
                     .run=journal_run,.complete=complete,.destroy=journal_destroy};
    j->record=record;strcpy(j->path,n.journal_path);
    if(disk_submit(&j->job)){journal_destroy(&j->job);return -1;}
    return 0;
}
static void finish_action(int phase, const char *result, int checkpoint_resolved)
{
    n.phase=n.result_phase=phase;
    if(checkpoint_resolved)n.rollback_at=0;
    if(result)message(result);
    if(n.journal_present && checkpoint_resolved){
        (void)submit_journal(NULL,journal_removed);
        n.journal_present=0;
    }
    n.refresh_required=1;
    n.refresh_at=gw_now_ms();
    n.applied = sd_bus_message_unref(n.applied);
    explicit_bzero(n.cfg.password,sizeof(n.cfg.password));
}
static void fail_action(const char *s)
{
    message(s); n.error=1;
    if(n.checkpoint[0]){
        n.phase=ROLLBACK;
        if(send_checkpoint_action("CheckpointRollback")>=0)return;
        finish_action(ERROR,"撤销请求未获确认，请重新检查接口状态。",0);
    }else finish_action(ERROR,NULL,0);
}
static void save_after_journal(disk_job *job)
{
    if(n.phase!=RECORD || !n.bus)return;
    if(job->error || n.rollback_at<=gw_now_ms()+8000){
        fail_action("未能安全提交接口配置，正在撤销本次修改。");
        return;
    }
    n.phase=SAVE;
    if(send_connection(1)<0)fail_action("此接口配置未能保存，正在撤销本次修改。");
}
static int record_confirmation(void)
{
    if(!n.journal_path[0])return -1;
    cJSON *o=cJSON_CreateObject();
    if(!o)return -1;
    int ok=cJSON_AddStringToObject(o,"uuid",n.cfg.uuid) &&
           cJSON_AddStringToObject(o,"requestId",n.request_id) &&
           cJSON_AddStringToObject(o,"interface",n.cfg.iface) &&
           cJSON_AddStringToObject(o,"checkpoint",n.checkpoint) &&
           cJSON_AddStringToObject(o,"device",n.device) &&
           cJSON_AddStringToObject(o,"owner",n.owner) && cJSON_AddStringToObject(o,"bus",n.bus_id);
    char *record=ok?cJSON_PrintUnformatted(o):NULL;
    cJSON_Delete(o);
    if(!record || submit_journal(record,save_after_journal)<0)return -1;
    n.journal_present=1;
    return 0;
}
static void read_confirmation(void)
{
    char *text=setup_read_file(n.journal_path,2048);
    if(!text)return;
    cJSON *o=gw_json_parse(text,strlen(text));
    free(text);
    const char *uuid=jstr(o,"uuid"), *request=jstr(o,"requestId"), *iface=jstr(o,"interface");
    const char *checkpoint=jstr(o,"checkpoint"), *device=jstr(o,"device"), *owner=jstr(o,"owner"), *bus=jstr(o,"bus");
    if(valid_uuid(uuid) && valid_hex(request,32) && *iface && strlen(iface)<sizeof(n.cfg.iface) &&
       !strncmp(checkpoint,CHECKPOINT_PREFIX,strlen(CHECKPOINT_PREFIX)) && strlen(checkpoint)<sizeof(n.checkpoint) &&
       !strncmp(device,ROOT "/Devices/",strlen(ROOT "/Devices/")) && strlen(device)<sizeof(n.device) &&
       owner[0]==':' && strlen(owner)<sizeof(n.owner) && valid_hex(bus,32)){
        strcpy(n.cfg.uuid,uuid);strcpy(n.cfg.iface,iface);strcpy(n.request_id,request);
        strcpy(n.checkpoint,checkpoint);strcpy(n.device,device);strcpy(n.owner,owner);strcpy(n.bus_id,bus);
        n.guarded=net_guard_acquire(NET_GUARD_SETUP);
        n.journal_present=n.error=1;
        n.phase=RECOVER_FIND;
        n.rollback_at=gw_now_ms()+90000;
        message("正在核对中断的接口配置。");
    }
    cJSON_Delete(o);
}
static int same_checkpoint_owner(sd_bus_message *m)
{
    char bus[33];const char *owner=sd_bus_message_get_sender(m);
    return owner && !strcmp(owner,n.owner) && current_bus_id(bus) && !strcmp(bus,n.bus_id);
}
static void retry_confirmation(void)
{
    n.phase=RECOVER_FIND;
    n.reconcile_at=gw_now_ms()+1000;
    message("正在核对中断的接口配置。");
}
static void check_saved_device(void)
{
    n.checkpoint[0]=0;
    n.phase=VERIFY_DEVICE;
    if(send_method_to(n.candidate_owner,ROOT,NM,"GetDeviceByIpIface","s",n.cfg.iface)<0)
        retry_confirmation();
}
static void destroy_checkpoint(void)
{
    n.phase=DESTROY;
    if(send_checkpoint_action("CheckpointDestroy")<0)retry_confirmation();
}
static void reconcile_confirmation(sd_bus_message *m, int saved)
{
    if(!n.checkpoint[0] || !same_checkpoint_owner(m)){
        if(saved)check_saved_device();
        else finish_action(ERROR,"此接口配置未保存，请重新检查当前连接。",1);
        return;
    }
    if(!saved){fail_action("此接口配置未能保存，正在撤销本次修改。");return;}
    destroy_checkpoint();
}
static int checkpoint_absent(sd_bus_message *m)
{
    if(sd_bus_message_enter_container(m,'v',"ao")<=0 || sd_bus_message_enter_container(m,'a',"o")<=0)return 0;
    const char *path;
    int rc;
    while((rc=sd_bus_message_read(m,"o",&path))>0)
        if(!strcmp(path,n.checkpoint))return 0;
    return rc==0;
}
static void finish_checkpoint_check(int absent)
{
    if(n.phase==VERIFY_DESTROY){
        if(absent)check_saved_device();
        else retry_confirmation();
    }else finish_action(ERROR,"撤销请求未获确认，请重新检查接口状态。",absent);
}
/* Resolve the interface name again: a restarted NM may reuse device paths.
 * Pin every subsequent read to that same owner and active connection. */
static void verify_saved_connection(sd_bus_message *m, int bad)
{
    const char *value=NULL;
    const char *inactive="此接口配置已写入，但当前连接未使用该配置。";
    int r=-1;
    if(bad){
        if(n.phase==VERIFY_DEVICE && sd_bus_message_is_method_error(m,NM ".UnknownDevice")){
            finish_action(ERROR,inactive,1);return;
        }
    }else if(n.phase==VERIFY_DEVICE && sd_bus_message_read(m,"o",&value)>0){
        n.phase=VERIFY_ACTIVE_PATH;
        r=send_method_to(n.candidate_owner,value,PROP,"Get","ss",DEV,"ActiveConnection");
    }else if(n.phase==VERIFY_ACTIVE_PATH && sd_bus_message_read(m,"v","o",&value)>0){
        if(!strcmp(value,"/")){finish_action(ERROR,inactive,1);return;}
        if(strlen(value)<sizeof(n.active_path)){
            strcpy(n.active_path,value);
            n.phase=VERIFY_UUID;
            r=send_method_to(n.candidate_owner,n.active_path,PROP,"Get","ss",ACTIVE,"Uuid");
        }
    }else if(n.phase==VERIFY_UUID && sd_bus_message_read(m,"v","s",&value)>0){
        if(strcmp(value,n.cfg.uuid)){finish_action(ERROR,inactive,1);return;}
        n.phase=VERIFY_ACTIVE_STATE;
        r=send_method_to(n.candidate_owner,n.active_path,PROP,"Get","ss",ACTIVE,"State");
    }else if(n.phase==VERIFY_ACTIVE_STATE){
        unsigned state=0;
        if(sd_bus_message_read(m,"v","u",&state)>0 && state!=1){
            finish_action(state==2?DONE:ERROR,state==2?"此接口设置已保存并生效":inactive,1);
            return;
        }
    }
    if(r<0)retry_confirmation();
}
static void verify_checkpoint(int phase)
{
    n.phase=phase;
    if(send_method_to(n.owner,ROOT,PROP,"Get","ss",NM,"Checkpoints")<0)finish_checkpoint_check(0);
}
static int rollback_result(sd_bus_message *m)
{
    if(sd_bus_message_enter_container(m,'a',"{su}")<=0)return -1;
    while(sd_bus_message_enter_container(m,'e',"su")>0){
        const char *device=NULL;unsigned status;
        if(sd_bus_message_read(m,"su",&device,&status)<=0)return -1;
        if(!strcmp(device,n.device))return status==0?0:1;
        if(sd_bus_message_exit_container(m)<0)return -1;
    }
    return -1;
}
static void config_revision(const device_info *d, char out[64])
{ snprintf(out,64,"%s-%" PRIu64,n.epoch,d->revision); }
static int device_supported(const device_info *d)
{
    return !d->profile_blocked && !d->enterprise_auth && !d->multiple_ipv4 && !d->extra_dns4 && !d->manual_dns6 &&
           (!strcmp(d->method,"auto") || !strcmp(d->method,"manual")) &&
           (!d->security[0] || !strcmp(d->security,"wpa-psk"));
}
static int same_offline_config(const device_info *a, const device_info *b)
{
    /* Both snapshots start zeroed and contain no APs for a wired device. */
    return !memcmp(a, b, offsetof(device_info, aps));
}
static void publish_devices(void)
{
    for(int i=0;i<n.count;i++){
        device_info *d=&n.devices[i];
        for(int j=0;j<n.published_count;j++){
            const device_info *old=&n.published[j];
            if(strcmp(d->path,old->path) || strcmp(d->iface,old->iface))continue;
            if(d->state==old->state && d->known==old->known && d->applied_version==old->applied_version &&
               !strcmp(d->owner,old->owner) && d->mode==old->mode && !strcmp(d->active_connection,old->active_connection) &&
               device_supported(d)==device_supported(old) &&
               (!(d->offline || old->offline) || same_offline_config(d,old)) && !(n.refresh_required && !strcmp(n.cfg.iface,d->iface)))
                d->revision=old->revision;
            break;
        }
        if(!d->revision)d->revision=++n.revision;
    }
    memcpy(n.published,n.devices,sizeof(n.devices));n.published_count=n.count;
    n.refresh_required=0;
}
static void next_device(void)
{
    if (n.index >= n.count) { publish_devices(); n.phase=IDLE; n.refresh_at=gw_now_ms()+30000; return; }
    n.phase = DEVICE;
    if (send_method(n.devices[n.index].path, PROP, "GetAll", "s", DEV) < 0) {
        n.phase = IDLE; n.available = 0; n.refresh_at = gw_now_ms() + 5000;
    }
}
static void read_device(sd_bus_message *m, device_info *d)
{
    const char *sender=sd_bus_message_get_sender(m);
    if(sender && sender[0]==':' && strlen(sender)<sizeof(d->owner))strcpy(d->owner,sender);
    if (sd_bus_message_enter_container(m, 'a', "{sv}") <= 0) return;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *key = NULL; sd_bus_message_read(m, "s", &key);
        if (key && !strcmp(key, "Interface")) {
            const char *s = NULL;
            if (sd_bus_message_enter_container(m, 'v', "s") > 0) {
                if (sd_bus_message_read(m, "s", &s) > 0) snprintf(d->iface, sizeof(d->iface), "%s", s);
                sd_bus_message_exit_container(m);
            }
        } else if (key && !strcmp(key,"ActiveConnection")) {
            const char *path = NULL;
            if (sd_bus_message_read(m,"v","o",&path)>0 && strlen(path)<sizeof(d->active_connection))
                strcpy(d->active_connection,path);
        } else if (key && (!strcmp(key, "DeviceType") || !strcmp(key, "State"))) {
            unsigned v = 0;
            if (sd_bus_message_enter_container(m, 'v', "u") > 0) {
                sd_bus_message_read(m, "u", &v);
                if (!strcmp(key, "DeviceType")) d->type = v; else d->state = v;
                sd_bus_message_exit_container(m);
            }
        } else sd_bus_message_skip(m, "v");
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
}
/* Only public, effective settings are read. Never request NM secrets. */
static void read_applied(sd_bus_message *m, device_info *d)
{
    int modern_dns4 = 0;
    if (sd_bus_message_enter_container(m, 'a', "{sa{sv}}") <= 0) return;
    while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
        const char *section = NULL; sd_bus_message_read(m, "s", &section);
        if (section && !strcmp(section, "802-1x")) d->enterprise_auth = 1;
        sd_bus_message_enter_container(m, 'a', "{sv}");
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *key = NULL, *v = NULL; sd_bus_message_read(m, "s", &key);
            int ip = section && !strcmp(section, "ipv4");
            if (key && ((ip && (!strcmp(key, "method") || !strcmp(key, "gateway"))) ||
                (section && !strcmp(section, "802-11-wireless-security") && !strcmp(key, "key-mgmt")))) {
                if (sd_bus_message_enter_container(m, 'v', "s") > 0) {
                    if (sd_bus_message_read(m, "s", &v) > 0) {
                        if (!strcmp(key, "method")) snprintf(d->method, sizeof(d->method), "%s", v);
                        else if (!strcmp(key, "gateway")) snprintf(d->gateway, sizeof(d->gateway), "%s", v);
                        else snprintf(d->security, sizeof(d->security), "%s", v);
                    }
                    sd_bus_message_exit_container(m);
                }
            } else if (key && (!strcmp(key, "never-default") || !strcmp(key, "ignore-auto-dns")) && section &&
                       (!strcmp(section, "ipv4") || !strcmp(section, "ipv6"))) {
                if (sd_bus_message_enter_container(m, 'v', "b") > 0) {
                    int restricted = 0;
                    sd_bus_message_read(m, "b", &restricted);
                    if (!strcmp(key, "never-default")) {
                        if (ip) d->local4 = restricted; else d->local6 = restricted;
                    } else if (ip) d->ignore_dns4 = restricted; else d->ignore_dns6 = restricted;
                    sd_bus_message_exit_container(m);
                }
            } else if (section && !strcmp(section,"ipv6") && key &&
                       (!strcmp(key,"dns") || !strcmp(key,"dns-data"))) {
                char type;
                const char *signature=NULL;
                int variant=sd_bus_message_peek_type(m,&type,&signature);
                if(variant>0 && type=='v' && signature &&
                   (!strcmp(signature,"aay") || !strcmp(signature,"as"))){
                    const char *item=signature+1;
                    if(sd_bus_message_enter_container(m,'v',signature)>0){
                        if(sd_bus_message_enter_container(m,'a',item)>0){
                            while(sd_bus_message_skip(m,item)>0)d->manual_dns6=1;
                            sd_bus_message_exit_container(m);
                        }
                        sd_bus_message_exit_container(m);
                    }
                }else{
                    d->manual_dns6=1;
                    sd_bus_message_skip(m,"v");
                }
            } else if (ip && key && !strcmp(key, "dns-data")) {
                modern_dns4 = 1;
                d->dns_n = d->extra_dns4 = 0;
                if (sd_bus_message_enter_container(m, 'v', "as") > 0) {
                    if (sd_bus_message_enter_container(m, 'a', "s") > 0) {
                        while (sd_bus_message_read(m, "s", &v) > 0) {
                            if (d->dns_n < 3 && inet_pton(AF_INET, v, &d->dns[d->dns_n]) == 1)
                                d->dns_n++;
                            else
                                d->extra_dns4 = 1;
                        }
                        sd_bus_message_exit_container(m);
                    }
                    sd_bus_message_exit_container(m);
                } else {
                    d->extra_dns4 = 1;
                    sd_bus_message_skip(m, "v");
                }
            } else if (ip && key && !strcmp(key, "dns") && !modern_dns4) {
                if (sd_bus_message_enter_container(m, 'v', "au") > 0) {
                    const void *bytes; size_t len;
                    if (sd_bus_message_read_array(m, 'u', &bytes, &len) > 0) {
                        d->dns_n = (int)(len / 4);
                        if (d->dns_n > 3) {
                            d->dns_n = 3;
                            d->extra_dns4 = 1;
                        }
                        memcpy(d->dns, bytes, (size_t)d->dns_n * 4);
                    }
                    sd_bus_message_exit_container(m);
                }
            } else if (section && key && !strcmp(section, "802-11-wireless") && !strcmp(key, "ssid")) {
                if (sd_bus_message_enter_container(m, 'v', "ay") > 0) {
                    const void *bytes; size_t len;
                    if (sd_bus_message_read_array(m, 'y', &bytes, &len) > 0 && len <= 32 && !memchr(bytes, 0, len)) {
                        memcpy(d->ssid, bytes, len); d->ssid[len] = 0;
                    }
                    sd_bus_message_exit_container(m);
                }
            } else if(ip && key && !strcmp(key,"addresses")) {
                if(sd_bus_message_enter_container(m,'v',"aau")>0){
                    sd_bus_message_enter_container(m,'a',"au");
                    if(sd_bus_message_skip(m,"au")>0 && sd_bus_message_skip(m,"au")>0)d->multiple_ipv4=1;
                    while(sd_bus_message_skip(m,"au")>0){}
                    sd_bus_message_exit_container(m);sd_bus_message_exit_container(m);
                }
            } else if (ip && key && !strcmp(key, "address-data")) {
                if (sd_bus_message_enter_container(m, 'v', "aa{sv}") > 0) {
                    sd_bus_message_enter_container(m, 'a', "a{sv}");
                    if (sd_bus_message_enter_container(m, 'a', "{sv}") > 0) {
                        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                            const char *k = NULL; sd_bus_message_read(m, "s", &k);
                            if (k && !strcmp(k, "address") && sd_bus_message_enter_container(m, 'v', "s") > 0) {
                                if (sd_bus_message_read(m, "s", &v) > 0) snprintf(d->address, sizeof(d->address), "%s", v);
                                sd_bus_message_exit_container(m);
                            } else if (k && !strcmp(k, "prefix") && sd_bus_message_enter_container(m, 'v', "u") > 0) {
                                sd_bus_message_read(m, "u", &d->prefix); sd_bus_message_exit_container(m);
                            } else sd_bus_message_skip(m, "v");
                            sd_bus_message_exit_container(m);
                        }
                        sd_bus_message_exit_container(m);
                    }
                    while (sd_bus_message_skip(m, "a{sv}") > 0) d->multiple_ipv4=1;
                    sd_bus_message_exit_container(m); sd_bus_message_exit_container(m);
                }
            } else sd_bus_message_skip(m, "v");
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m); sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
    d->known = (d->offline || sd_bus_message_read(m,"t",&d->applied_version)>0) && d->method[0] &&
        (strcmp(d->method,"manual") || (d->address[0] && d->prefix));
}
static void read_ap(sd_bus_message *m, wifi_ap *a)
{
    if (sd_bus_message_enter_container(m, 'a', "{sv}") <= 0) return;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *k = NULL; sd_bus_message_read(m, "s", &k);
        if (k && !strcmp(k, "Ssid") && sd_bus_message_enter_container(m, 'v', "ay") > 0) {
            const void *bytes; size_t len;
            if (sd_bus_message_read_array(m, 'y', &bytes, &len) > 0 && len <= 32 && !memchr(bytes, 0, len)) {
                memcpy(a->ssid, bytes, len); a->ssid[len] = 0;
            }
            sd_bus_message_exit_container(m);
        } else if (k && !strcmp(k, "Strength") && sd_bus_message_enter_container(m, 'v', "y") > 0) {
            sd_bus_message_read(m, "y", &a->strength); sd_bus_message_exit_container(m);
        } else if (k && (!strcmp(k, "Flags") || !strcmp(k, "WpaFlags") || !strcmp(k, "RsnFlags")) && sd_bus_message_enter_container(m, 'v', "u") > 0) {
            unsigned v=0; sd_bus_message_read(m, "u", &v);
            if (!strcmp(k, "Flags")) a->flags=v; else if (!strcmp(k, "WpaFlags")) a->wpa=v; else a->rsn=v;
            sd_bus_message_exit_container(m);
        } else sd_bus_message_skip(m, "v");
        sd_bus_message_exit_container(m);
    }
}
static void keep_ap(device_info *d, const wifi_ap *ap)
{
    if (!ap->ssid[0]) return;
    int weakest = 0;
    for (int i = 0; i < d->ap_count; i++) {
        if (!strcmp(d->aps[i].ssid, ap->ssid)) {
            if (ap->strength > d->aps[i].strength) d->aps[i] = *ap;
            return;
        }
        if (d->aps[i].strength < d->aps[weakest].strength) weakest = i;
    }
    if (d->ap_count < MAX_AP) d->aps[d->ap_count++] = *ap;
    else if (ap->strength > d->aps[weakest].strength) d->aps[weakest] = *ap;
}
static void next_ap(void)
{
    const char *path;
    if (n.ap_paths && sd_bus_message_read(n.ap_paths, "o", &path) > 0) {
        n.phase = DEVICE_AP;
        if (send_method(path, PROP, "GetAll", "s", NM ".AccessPoint") >= 0) return;
    }
    n.ap_paths = sd_bus_message_unref(n.ap_paths);
    n.index++; next_device();
}
static void inspect_aps(void)
{
    device_info *d=&n.devices[n.index];
    if (eligible(d) && d->type==2) {
        n.phase=DEVICE_APS;
        if (send_method(d->path, DEV ".Wireless", "GetAllAccessPoints", NULL) >= 0) return;
    }
    n.index++; next_device();
}
static void clear_profile_scan(void)
{
    n.best_profile = sd_bus_message_unref(n.best_profile);
    n.profile_paths = sd_bus_message_unref(n.profile_paths);
    n.profile_cursor = NULL;
    n.profile_tied = n.profile_disabled = 0;
}

static void consider_profile(sd_bus_message *m, device_info *d)
{
    const char *iface = "", *type = "", *uuid = "", *id = "";
    int enabled = 1, priority = 0, restricted = 0;
    uint64_t timestamp = 0;
    if (sd_bus_message_enter_container(m, 'a', "{sa{sv}}") <= 0) return;
    while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
        const char *group;
        sd_bus_message_read(m, "s", &group);
        if (strcmp(group, "connection")) {
            sd_bus_message_skip(m, "a{sv}");
            sd_bus_message_exit_container(m);
            continue;
        }
        sd_bus_message_enter_container(m, 'a', "{sv}");
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *key;
            sd_bus_message_read(m, "s", &key);
            if (!strcmp(key, "interface-name")) sd_bus_message_read(m, "v", "s", &iface);
            else if (!strcmp(key, "type")) sd_bus_message_read(m, "v", "s", &type);
            else if (!strcmp(key, "id")) sd_bus_message_read(m, "v", "s", &id);
            else if (!strcmp(key, "uuid")) sd_bus_message_read(m, "v", "s", &uuid);
            else if (!strcmp(key, "autoconnect")) sd_bus_message_read(m, "v", "b", &enabled);
            else if (!strcmp(key, "autoconnect-priority")) sd_bus_message_read(m, "v", "i", &priority);
            else if (!strcmp(key, "timestamp")) sd_bus_message_read(m, "v", "t", &timestamp);
            else {
                if (!strcmp(key, "master") || !strcmp(key, "controller") || !strcmp(key, "port-type") || !strcmp(key, "slave-type"))
                    restricted = 1;
                sd_bus_message_skip(m, "v");
            }
            sd_bus_message_exit_container(m);
        }
        break;
    }
    if (strcmp(iface, d->iface) || strcmp(type, "802-3-ethernet")) return;
    if (!enabled) { n.profile_disabled = 1; return; }
    if (n.best_profile) {
        if (priority < n.best_priority || (priority == n.best_priority && timestamp < n.best_timestamp)) return;
        if (priority == n.best_priority && timestamp == n.best_timestamp) { n.profile_tied = 1; return; }
    }
    n.profile_tied = 0;
    n.best_priority = priority;
    n.best_timestamp = timestamp;
    sd_bus_message_unref(n.best_profile);
    n.best_profile = sd_bus_message_ref(m);
    d->profile_blocked = restricted || !valid_uuid(uuid);
    snprintf(d->profile_uuid, sizeof(d->profile_uuid), "%s", uuid);
    snprintf(d->profile_name, sizeof(d->profile_name), "%s", id);
    snprintf(d->profile_path, sizeof(d->profile_path), "%s", n.profile_cursor);
}

static void finish_profile_scan(device_info *d, int checking, int success)
{
    if (success) {
        if (n.best_profile) {
            sd_bus_message_rewind(n.best_profile, 1);
            read_applied(n.best_profile, d);
            d->profile_blocked |= n.profile_tied;
        } else {
            d->known = 1;
            strcpy(d->method, "auto");
            d->profile_blocked = n.profile_disabled;
        }
    }
    if (checking) {
        const device_info *previous = find_device(d->iface);
        if (!success || !previous || !d->known || !device_supported(d) || !same_offline_config(d, previous)) {
            finish_action(ERROR, "接口配置已变化，请重新读取后修改。", 1);
        } else {
            n.applied = sd_bus_message_ref(n.best_profile);
            n.phase = CHECK_WRITE_CARRIER;
            if (send_method_to(d->owner, d->path, PROP, "Get", "ss", DEV ".Wired", "Carrier") < 0)
                finish_action(ERROR, "无法读取当前接口配置，未更改网络。", 1);
        }
    }
    clear_profile_scan();
    if (!checking) inspect_aps();
}

static void profile_reply(sd_bus_message *m, int bad)
{
    int checking = n.phase == CHECK_PROFILE_LIST || n.phase == CHECK_PROFILE_READ;
    device_info *d = checking ? &n.offline_check : &n.devices[n.index];
    if (!bad && (n.phase == PROFILE_LIST || n.phase == CHECK_PROFILE_LIST)) {
        if (sd_bus_message_enter_container(m, 'a', "o") > 0) n.profile_paths = sd_bus_message_ref(m);
        else bad = 1;
    } else if (!bad) consider_profile(m, d);
    if (!bad) {
        int next = sd_bus_message_read(n.profile_paths, "o", &n.profile_cursor);
        if (next > 0) {
            n.phase = checking ? CHECK_PROFILE_READ : PROFILE_READ;
            if (send_method_to(d->owner, n.profile_cursor, CON, "GetSettings", NULL) >= 0) return;
        }
        bad = next != 0;
    }
    finish_profile_scan(d, checking, !bad);
}

static int save_offline(device_info *d)
{
    sd_bus_message *call = NULL;
    int r;
    n.phase = OFFLINE_SAVE;
    if (d->profile_path[0]) {
        TRY(sd_bus_message_new_method_call(n.bus, &call, d->owner, d->profile_path, CON, "Update"));
    } else {
        TRY(sd_bus_message_new_method_call(n.bus, &call, d->owner, SETTINGS, SETTINGS_IFACE, "AddConnection"));
    }
    TRY(connection_data(call, 1));
    TRY(sd_bus_call_async(n.bus, &n.slot, call, reply, NULL, 8000000));
fail:
    sd_bus_message_unref(call);
    return r;
}

static void carrier_reply(sd_bus_message *m, int bad)
{
    int checking = n.phase != CARRIER;
    device_info *d = checking ? &n.offline_check : &n.devices[n.index];
    int carrier;
    if (!bad && sd_bus_message_read(m, "v", "b", &carrier) > 0) {
        if (!carrier) {
            if (n.phase == CHECK_WRITE_CARRIER) {
                if (save_offline(d) < 0) finish_action(ERROR, "离线配置保存失败，请重新读取后重试。", 1);
                return;
            }
            d->offline = 1;
            n.phase = checking ? CHECK_PROFILE_LIST : PROFILE_LIST;
            if (send_method_to(d->owner, SETTINGS, SETTINGS_IFACE, "ListConnections", NULL) >= 0) return;
        } else if (!checking && d->state == 30) {
            d->known = 1;
            strcpy(d->method, "auto");
        }
    }
    if (checking) finish_action(ERROR, "接口配置已变化，请重新读取后修改。", 1);
    else inspect_aps();
}
static void inspect_config(void)
{
    device_info *d=&n.devices[n.index];
    if (eligible(d) && d->state==100) {
        n.phase=DEVICE_CONFIG;
        if (send_method(d->path, DEV, "GetAppliedConnection", "u", 0U) >= 0) return;
    } else if (eligible(d) && d->type == 1 && (d->state == 20 || d->state == 30)) {
        n.phase = CARRIER;
        if (send_method_to(d->owner, d->path, PROP, "Get", "ss", DEV ".Wired", "Carrier") >= 0) return;
    } else if (eligible(d) && d->state==30) { d->known=1; snprintf(d->method,sizeof(d->method),"auto"); }
    inspect_aps();
}
static int reply(sd_bus_message *m, void *userdata, sd_bus_error *error)
{
    (void)userdata; (void)error; n.slot = sd_bus_slot_unref(n.slot);
    int bad = sd_bus_message_is_method_error(m, NULL);
    const char *path = NULL;
    if (n.phase >= DISCONNECT_MODE && n.phase <= DISCONNECT_VERIFY) {
        unsigned value;
        if (n.phase == DISCONNECT_MODE || n.phase == DISCONNECT_DEVICE) {
            if (n.phase == DISCONNECT_MODE && !bad && sd_bus_message_read(m,"v","u",&value)>0 && value==2) {
                n.phase=DISCONNECT_DEVICE;
                if (send_method_to(n.expected_owner,n.device,PROP,"GetAll","s",DEV)>=0) return 0;
            } else if (n.phase == DISCONNECT_DEVICE && !bad) {
                device_info current={0};
                read_device(m,&current);
                if (current.type==2 && current.state==100 && !strcmp(current.iface,n.cfg.iface) &&
                    !strcmp(current.active_connection,n.active_path) && !strcmp(current.owner,n.expected_owner)) {
                    n.phase=DISCONNECT_SEND;
                    if (send_method_to(n.expected_owner,n.device,DEV,"Disconnect",NULL)>=0) return 0;
                }
            }
            finish_action(ERROR,"Wi-Fi 连接已变化，请刷新后重试。",1);
        } else if (n.phase == DISCONNECT_SEND && !bad) {
            n.phase=DISCONNECT_VERIFY;
            n.disconnect_deadline=gw_now_ms()+10000;
            n.poll_at=gw_now_ms();
        } else if (n.phase == DISCONNECT_VERIFY && !bad && sd_bus_message_read(m,"v","u",&value)>0) {
            if (value==20 || value==30)
                finish_action(DONE,"Wi-Fi 已断开，连接配置已保留。",1);
            else n.poll_at=gw_now_ms()+250;
        } else finish_action(ERROR,"未能确认 Wi-Fi 已断开，请刷新查看连接状态。",1);
        return 0;
    }
    if (n.phase == CARRIER || n.phase == CHECK_CARRIER || n.phase == CHECK_WRITE_CARRIER) {
        carrier_reply(m, bad); return 0;
    }
    if (n.phase == PROFILE_LIST || n.phase == PROFILE_READ || n.phase == CHECK_PROFILE_LIST || n.phase == CHECK_PROFILE_READ) {
        profile_reply(m, bad); return 0;
    }
    if (n.phase == OFFLINE_SAVE) {
        finish_action(bad ? ERROR : DONE, bad ? "未能确认离线配置已保存，请重新读取。" : "离线配置已保存，接入网线后自动连接。", 1);
        return 0;
    }
    if (n.phase == DISCOVER) {
        n.available = !bad; n.count = n.index = 0;
        if (!bad && sd_bus_message_enter_container(m, 'a', "o") > 0) {
            while (n.count < MAX_DEV && sd_bus_message_read(m, "o", &path) > 0) {
                device_info *d = &n.devices[n.count++]; memset(d, 0, sizeof(*d));
                snprintf(d->path, sizeof(d->path), "%s", path);
            }
        }
        if (bad) { n.phase = IDLE; n.refresh_at = gw_now_ms() + 5000; }
        else next_device();
        return 0;
    }
    if (n.phase == DEVICE) {
        if (!bad) read_device(m, &n.devices[n.index]);
        if (!bad && n.devices[n.index].type == 2) {
            n.devices[n.index].mode = 3; /* unknown Wi-Fi mode is protected too */
            n.phase = DEVICE_WIFI;
            if (send_method(n.devices[n.index].path, PROP, "Get", "ss", DEV ".Wireless", "Mode") >= 0) return 0;
        }
        inspect_config(); return 0;
    }
    if (n.phase == DEVICE_WIFI) {
        if (!bad && sd_bus_message_enter_container(m, 'v', "u") > 0)
            sd_bus_message_read(m, "u", &n.devices[n.index].mode);
        inspect_config(); return 0;
    }
    if (n.phase == DEVICE_CONFIG) {
        const char *sender=sd_bus_message_get_sender(m);
        if(!bad && sender && !strcmp(sender,n.devices[n.index].owner))read_applied(m,&n.devices[n.index]);
        inspect_aps(); return 0;
    }
    if (n.phase == DEVICE_APS) {
        if (!bad && sd_bus_message_enter_container(m, 'a', "o") > 0)
            n.ap_paths = sd_bus_message_ref(m);
        next_ap(); return 0;
    }
    if (n.phase == DEVICE_AP) {
        if (!bad) {
            wifi_ap ap = {0};
            read_ap(m, &ap);
            keep_ap(&n.devices[n.index], &ap);
        }
        next_ap(); return 0;
    }
    if (n.phase == SCAN) { n.phase=IDLE; n.refresh_at=gw_now_ms()+2000; return 0; }
    if(n.phase==CHECK_CURRENT){
        device_info check={0};
        if(!bad){
            if(n.expected_state==100)read_applied(m,&check);
            else read_device(m,&check);
        }
        const char *sender=sd_bus_message_get_sender(m);
        if(bad || !sender || strcmp(sender,n.expected_owner) || (n.expected_state==100 ?
                   !check.known || !device_supported(&check) || check.applied_version!=n.expected_version :
                   check.state!=n.expected_state || strcmp(check.iface,n.cfg.iface))){
            finish_action(ERROR,"接口配置已变化，请重新读取后修改。",1);
        }else if(n.offline_operation){
            n.offline_check=check;
            strcpy(n.offline_check.path,n.device);
            n.phase=CHECK_CARRIER;
            if(send_method_to(check.owner,n.device,PROP,"Get","ss",DEV ".Wired","Carrier")<0)
                finish_action(ERROR,"无法读取当前接口配置，未更改网络。",1);
        }else{
            if(n.expected_state==100)n.applied=sd_bus_message_ref(m);
            n.phase=CHECKPOINT;
            n.rollback_at=gw_now_ms()+100000;
            message("正在为此接口建立回退点，随后应用设置");
            if(create_checkpoint()<0)finish_action(ERROR,"无法建立回退点，未更改网络",1);
        }
        return 0;
    }
    if(n.phase==RECOVER_FIND){
        const sd_bus_error *err=sd_bus_message_get_error(m);
        if(bad && err && err->name && (!strcmp(err->name,SETTINGS_IFACE ".InvalidConnection") ||
                                  !strcmp(err->name,SETTINGS_IFACE ".ConnectionNotFound")))
            reconcile_confirmation(m,0);
        else if(!bad && sd_bus_message_read(m,"o",&path)>0 && sd_bus_message_get_sender(m)){
            const char *sender=sd_bus_message_get_sender(m);
            snprintf(n.candidate_owner,sizeof(n.candidate_owner),"%s",sender);
            n.phase=RECOVER_STATUS;
            if(send_method_to(n.candidate_owner,path,PROP,"Get","ss",CON,"Unsaved")<0){
                n.phase=RECOVER_FIND;n.reconcile_at=gw_now_ms()+2000;
            }
        }else n.reconcile_at=gw_now_ms()+2000;
        return 0;
    }
    if(n.phase==RECOVER_STATUS){
        int unsaved;
        if(!bad && sd_bus_message_enter_container(m,'v',"b")>0 && sd_bus_message_read(m,"b",&unsaved)>0)
            reconcile_confirmation(m,!unsaved);
        else {n.phase=RECOVER_FIND;n.reconcile_at=gw_now_ms()+2000;}
        return 0;
    }
    if(n.phase==VERIFY_DESTROY || n.phase==VERIFY_ROLLBACK){
        finish_checkpoint_check(!bad && checkpoint_absent(m));
        return 0;
    }
    if(n.phase>=VERIFY_DEVICE && n.phase<=VERIFY_ACTIVE_STATE){
        verify_saved_connection(m,bad);return 0;
    }
    if(n.phase==ROLLBACK){
        if(bad){verify_checkpoint(VERIFY_ROLLBACK);return 0;}
        int status=rollback_result(m);
        if(status==0){
            n.checkpoint[0]=0;
            finish_action(ERROR,n.error?"本次接口修改失败，已撤销。":"已撤销本次接口修改，请检查该接口的连接。",1);
        }else{
            finish_action(ERROR,status<0?"撤销请求未获确认，请重新检查接口状态。":
                          "接口未能恢复原配置，请重新检查当前连接。",status>0);
        }
        return 0;
    }
    if(bad && n.phase==SAVE){
        n.phase=RECOVER_FIND;n.reconcile_at=gw_now_ms();
        return 0;
    }
    if(bad && n.phase==DESTROY){
        verify_checkpoint(VERIFY_DESTROY);
        return 0;
    }
    if (bad) {
        if (n.phase == WAIT) { n.active = 0; n.poll_at = gw_now_ms() + 1500; return 0; }
        fail_action(n.phase==CHECKPOINT?"无法建立网络回退点，未更改网络。请检查 NetworkManager 是否可用。":
                    "此接口配置失败，正在撤销本次修改。请检查网线、Wi-Fi 名称和密码。");
        return 0;
    }
    switch (n.phase) {
    case CHECKPOINT:
        if (sd_bus_message_read(m, "o", &path) <= 0) { fail_action("网络回退点响应无效，未更改网络"); break; }
        snprintf(n.checkpoint,sizeof(n.checkpoint),"%s",path);
        const char *owner=sd_bus_message_get_sender(m);
        if(!owner || strlen(owner)>=sizeof(n.owner) || !current_bus_id(n.bus_id)){
            finish_action(ERROR,"无法校验网络回退点，未更改网络。",0);break;
        }
        strcpy(n.owner,owner);
        n.rollback_at=gw_now_ms()+88000;n.phase=ACTIVATE;
        if (send_connection(0) < 0) fail_action("无法提交接口配置，正在撤销本次修改");
        break;
    case ACTIVATE: {
        const char *active = NULL;
        if (sd_bus_message_read(m, "oo", &path, &active) <= 0) { fail_action("网络连接响应无效，正在回退"); break; }
        snprintf(n.connection, sizeof(n.connection), "%s", path);
        snprintf(n.active_path, sizeof(n.active_path), "%s", active);
        n.phase = WAIT; n.poll_at = gw_now_ms(); message("正在应用此接口设置；90 秒内未确认将撤销本次修改");
        break;
    }
    case WAIT: {
        unsigned state = 0;
        if (sd_bus_message_enter_container(m, 'v', "u") > 0) sd_bus_message_read(m, "u", &state);
        n.active = state == 2; n.poll_at = gw_now_ms() + 1000;
        if (n.active) message("此接口已激活，等待确认保留；请按连接用途检查通信");
        else if (state == 4) fail_action("此接口连接失败，正在撤销本次修改。请检查网络参数或 Wi-Fi 密码。");
        break;
    }
    case SAVE:
        strcpy(n.candidate_owner,n.owner);
        destroy_checkpoint();
        break;
    case DESTROY:
        check_saved_device();
        break;
    default: break;
    }
    return 0;
}
static int eligible(const device_info *d)
{
    /* Preserve the recovery AP and the RNDIS manager's USB interfaces. */
    /* NM unmanaged devices include physical ports owned by LAN Bridge. */
    return d->state != 10 && ((d->type == 1 && (!strncmp(d->iface, "eth", 3) || !strncmp(d->iface, "en", 2))) ||
           (d->type == 2 && d->mode != 3 && !strncmp(d->iface, "wl", 2)));
}
static const char *device_purpose(const device_info *device)
{
    if (device->local4 && device->local6 && device->ignore_dns4 && device->ignore_dns6 &&
        !device->dns_n && !device->manual_dns6) return "local";
    if (device->local4 || device->local6 || device->manual_dns6 || device->ignore_dns6 ||
        (device->ignore_dns4 && !device->dns_n)) return "keep";
    return "internet";
}
static int can_disconnect_wifi(const device_info *d)
{
    return eligible(d) && d->type==2 && d->mode==2 && d->state==100 &&
           d->active_connection[0]=='/' && d->active_connection[1] && d->owner[0];
}
cJSON *net_setup_snapshot(void)
{
    cJSON *o = cJSON_CreateObject(), *devices = cJSON_CreateArray();
    cJSON_AddBoolToObject(o, "available", n.available);
    cJSON_AddStringToObject(o,"phase",n.phase==WAIT?"confirm":network_busy()?"applying":
                           n.result_phase==DONE?"saved":n.result_phase==ERROR?"error":"idle");
    cJSON_AddStringToObject(o,"message",n.message);
    cJSON_AddStringToObject(o,"actionId",n.cfg.uuid);
    cJSON_AddStringToObject(o,"requestId",n.request_id);
    cJSON_AddBoolToObject(o,"refreshing",n.refresh_required);
    cJSON_AddBoolToObject(o,"offline",n.offline_operation);
    cJSON_AddBoolToObject(o,"disconnect",n.disconnect_operation);
    cJSON_AddBoolToObject(o, "canConfirm", n.phase == WAIT && n.active && n.rollback_at > gw_now_ms() + 10000);
    cJSON_AddNumberToObject(o, "remainingSec", n.rollback_at > gw_now_ms() ? (n.rollback_at - gw_now_ms()) / 1000 : 0);
    cJSON_AddStringToObject(o, "interface", n.cfg.iface);
    cJSON_AddStringToObject(o, "address", n.cfg.address);
    cJSON_AddStringToObject(o, "purpose", n.cfg.purpose[0] ? n.cfg.purpose : "internet");
    cJSON_AddStringToObject(o, "method", n.cfg.manual ? "manual" : "auto");
    for (int i = 0; i < n.published_count; i++) {
        device_info *d = &n.published[i]; if (!eligible(d)) continue;
        cJSON *one = cJSON_CreateObject();
        cJSON_AddStringToObject(one, "name", d->iface);
        cJSON_AddStringToObject(one, "kind", d->type == 2 ? "wifi" : "wired");
        cJSON_AddNumberToObject(one, "state", d->state);
        if (can_disconnect_wifi(d)) cJSON_AddTrueToObject(one,"canDisconnect");
        cJSON *cfg=cJSON_AddObjectToObject(one,"current"), *dns=cJSON_AddArrayToObject(cfg,"dns");
        char revision[64];config_revision(d,revision);
        cJSON_AddStringToObject(cfg,"revision",revision);
        cJSON_AddBoolToObject(cfg,"known",d->known);
        if(d->offline){
            cJSON_AddTrueToObject(cfg,"offline");
            cJSON_AddStringToObject(cfg,"profile",d->profile_name);
            if(d->profile_blocked)cJSON_AddStringToObject(cfg,"unsupportedReason","此接口的自动连接配置无法唯一确定或由其他连接管理。");
        }
        if(d->multiple_ipv4)cJSON_AddStringToObject(cfg,"unsupportedReason","此接口有多个 IPv4 地址，请通过设备管理工具修改。");
        cJSON_AddStringToObject(cfg,"method",d->method); cJSON_AddStringToObject(cfg,"address",d->address);
        cJSON_AddNumberToObject(cfg,"prefix",d->prefix); cJSON_AddStringToObject(cfg,"gateway",d->gateway);
        cJSON_AddStringToObject(cfg,"ssid",d->ssid); cJSON_AddBoolToObject(cfg,"open",!d->security[0]);
        cJSON_AddStringToObject(cfg,"purpose",device_purpose(d));
        cJSON_AddBoolToObject(cfg,"supported",device_supported(d));
        for (int j=0;j<d->dns_n;j++) { char ip[16]; if(inet_ntop(AF_INET,&d->dns[j],ip,sizeof(ip))) cJSON_AddItemToArray(dns,cJSON_CreateString(ip)); }
        cJSON *aps=cJSON_AddArrayToObject(one,"networks");
        for (int j=0;j<d->ap_count;j++) {
            wifi_ap *a=&d->aps[j]; if(!a->ssid[0]) continue;
            cJSON *ap=cJSON_CreateObject(); cJSON_AddStringToObject(ap,"ssid",a->ssid);
            cJSON_AddNumberToObject(ap,"strength",a->strength);
            int open=!(a->flags&1) && !a->wpa && !a->rsn;
            cJSON_AddBoolToObject(ap,"open",open); cJSON_AddBoolToObject(ap,"supported",open || ((a->wpa|a->rsn)&0x100));
            cJSON_AddItemToArray(aps,ap);
        }
        cJSON_AddItemToArray(devices, one);
    }
    cJSON_AddItemToObject(o, "devices", devices); return o;
}
static int valid_ip(const char *s, unsigned *out)
{ struct in_addr ip; if (inet_pton(AF_INET, s, &ip) != 1 || ip.s_addr == 0 || ip.s_addr == 0xffffffffU) return 0; *out = ip.s_addr; return 1; }
static const device_info *find_device(const char *iface)
{
    for(int i=0;i<n.count;i++)if(eligible(&n.devices[i]) && !strcmp(iface,n.devices[i].iface))return &n.devices[i];
    return NULL;
}
static int parse_config(const cJSON *j, const device_info *found, network_config *c)
{
    memset(c,0,sizeof(*c));
    if(!make_uuid(c->uuid))return 0;
    strcpy(c->iface,found->iface);c->wifi=found->type==2;
    const cJSON *purpose = cJSON_GetObjectItem(j, "purpose");
    if (purpose && !cJSON_IsString(purpose)) return 0;
    const char *usage = purpose ? purpose->valuestring : device_purpose(found);
    if (!strcmp(usage, "keep")) {
        c->local4 = found->local4; c->local6 = found->local6;
        c->ignore_dns4 = found->ignore_dns4; c->ignore_dns6 = found->ignore_dns6;
    } else if (!strcmp(usage, "local")) c->local4 = c->local6 = c->ignore_dns4 = c->ignore_dns6 = 1;
    else if (strcmp(usage, "internet")) return 0;
    snprintf(c->purpose,sizeof(c->purpose),"%s",usage);
    const char *method = jstr(j, "method");
    if (strcmp(method, "auto") && strcmp(method, "manual")) return 0;
    c->manual = !strcmp(method, "manual");
    if (c->manual) {
        unsigned ip; const char *address = jstr(j, "address"), *gateway = jstr(j, "gateway");
        const cJSON *prefix = cJSON_GetObjectItem(j, "prefix");
        if (!valid_ip(address, &ip) || !cJSON_IsNumber(prefix) || prefix->valuedouble < 1 || prefix->valuedouble > 32 ||
            (double)(unsigned)prefix->valuedouble != prefix->valuedouble || (*gateway && !valid_ip(gateway, &ip))) return 0;
        snprintf(c->address, sizeof(c->address), "%s", address); snprintf(c->gateway, sizeof(c->gateway), "%s", gateway);
        c->prefix = (unsigned)prefix->valuedouble;
    }
    const cJSON *dns = cJSON_GetObjectItem(j, "dns");
    if (dns && !cJSON_IsArray(dns)) return 0;
    c->dns_n = cJSON_GetArraySize(dns); if (c->dns_n > 3) return 0;
    for (int i = 0; i < c->dns_n; i++) {
        const cJSON *v = cJSON_GetArrayItem(dns, i);
        if (!cJSON_IsString(v) || !valid_ip(v->valuestring, &c->dns[i])) return 0;
    }
    if (!strcmp(c->purpose,"local")) { c->gateway[0]=0; c->dns_n=0; }
    if (c->wifi) {
        const char *ssid = jstr(j, "ssid"), *pass = jstr(j, "password");
        if (!*ssid || strlen(ssid) > 32) return 0;
        c->open = cJSON_IsTrue(cJSON_GetObjectItem(j, "open"));
        if (!c->open && (strlen(pass) < 8 || strlen(pass) > 64)) return 0;
        if (!c->open && strlen(pass) == 64) for (int i = 0; i < 64; i++) if (!isxdigit((unsigned char)pass[i])) return 0;
        snprintf(c->ssid, sizeof(c->ssid), "%s", ssid); if (!c->open) snprintf(c->password, sizeof(c->password), "%s", pass);
    }
    return 1;
}
int net_setup_action(const char *action, const cJSON *req, cJSON **result)
{
    int code = 0; const char *error = NULL;
    if (!n.available || !n.bus) { code = 503; error = "本地网络管理服务不可用，请检查 NetworkManager"; }
    else if (!strcmp(action, "refresh")) {
        if (n.slot || network_busy()) { code=409; error="正在处理网络配置，请稍候"; }
        else {
            n.refresh_at=0;
            for(int i=0;i<n.count;i++) if(eligible(&n.devices[i]) && n.devices[i].type==2 && !strcmp(n.devices[i].iface,jstr(req,"interface"))) {
                sd_bus_message *m=NULL; int rc=sd_bus_message_new_method_call(n.bus,&m,NM,n.devices[i].path,DEV ".Wireless","RequestScan");
                if(rc>=0) rc=open_c(m,'a',"{sv}");
                if(rc>=0) rc=close_c(m);
                if(rc>=0) { n.phase=SCAN; rc=sd_bus_call_async(n.bus,&n.slot,m,reply,NULL,8000000); }
                sd_bus_message_unref(m); if(rc<0) n.phase=IDLE;
                break;
            }
        }
    } else if(!strcmp(action,"apply") || !strcmp(action,"disconnect")){
        int disconnect=!strcmp(action,"disconnect");
        const char *request=jstr(req,"requestId");
        if(valid_hex(request,32) && !strcmp(request,n.request_id)){
            if(disconnect!=n.disconnect_operation || strcmp(jstr(req,"interface"),n.cfg.iface)){
                code=409;error="接口提交标识无效，请刷新页面重试。";
            }
            goto result;
        }
        if(n.slot || network_busy() || n.refresh_required){code=409;error="正在处理网络配置，请稍候";}
        else{
            const device_info *device=find_device(jstr(req,"interface"));
            network_config cfg={0};
            if(disconnect && (!device || !can_disconnect_wifi(device))){
                code=409;error="仅可断开已连接的 Wi-Fi 客户端。";
            }else if(!device || (disconnect ? !make_uuid(cfg.uuid) : !parse_config(req,device,&cfg))){
                code=400;error="网络参数无效；请检查接口、IPv4、前缀长度、DNS 或 Wi-Fi 密码";
            }else if(!disconnect && (!device->known || !device_supported(device) || !device->owner[0])){
                code=409;error=device->multiple_ipv4?"此接口有多个 IPv4 地址，请通过设备管理工具修改。":
                    "无法完整读取或保留当前接口配置。";
            }else if(!valid_hex(request,32)){
                code=400;error="接口提交标识无效，请刷新页面重试。";
            }else{
                char revision[64];config_revision(device,revision);
                if(!n.epoch[0] || strcmp(jstr(req,"baseRevision"),revision)){
                    code=409;error="接口配置已变化，请重新读取后修改。";
                }else if(n.guarded || !net_guard_acquire(NET_GUARD_SETUP)){
                    code=409;error="设备正在更改网络，请先完成或恢复。";
                }else{
                    if(disconnect){strcpy(cfg.iface,device->iface);cfg.wifi=1;}
                    n.guarded=1;n.cfg=cfg;n.disconnect_operation=disconnect;
                    strcpy(n.request_id,request);strcpy(n.device,device->path);strcpy(n.expected_owner,device->owner);
                    n.expected_version=device->applied_version;n.expected_state=device->state;
                    n.offline_operation=device->offline;
                    n.active=n.error=n.result_phase=0;
                    n.checkpoint[0]=n.connection[0]=n.owner[0]=0;n.rollback_at=0;
                    int r;
                    if(disconnect){
                        strcpy(n.active_path,device->active_connection);
                        n.phase=DISCONNECT_MODE;message("正在断开 Wi-Fi…");
                        r=send_method_to(n.expected_owner,n.device,PROP,"Get","ss",DEV ".Wireless","Mode");
                    }else{
                        n.phase=CHECK_CURRENT;message("正在核对当前接口配置。");
                        r=device->state==100?send_method(n.device,DEV,"GetAppliedConnection","u",0U):
                            send_method(n.device,PROP,"GetAll","s",DEV);
                    }
                    if(r<0){finish_action(ERROR,"无法读取当前接口配置，未更改网络。",1);code=503;error=n.message;}
                }
            }
            explicit_bzero(&cfg,sizeof(cfg));
        }
    }else{
        const char *id=jstr(req,"actionId");
        if(!valid_uuid(id) || strcmp(id,n.cfg.uuid) || n.phase!=WAIT || n.slot){
            code=409;error="此网络操作已结束或正在更新，请刷新状态";
        }else if(!strcmp(action,"confirm")){
            if(!n.active || n.rollback_at<=gw_now_ms()+10000){
                code=409;error="尚未连接成功或即将回退，请重新配置";
            }else{
                n.phase=RECORD;message("正在保存接口设置，回退点仍有效。");
                if(record_confirmation()<0)fail_action("未能安全提交接口配置，正在撤销本次修改。");
            }
        }else if(!strcmp(action,"cancel")){
            n.phase=ROLLBACK;message("正在撤销本次接口修改");
            if(send_checkpoint_action("CheckpointRollback")<0)
                finish_action(ERROR,"撤销请求未获确认，请重新检查接口状态。",0);
        }else{code=404;error="未知网络操作";}
    }
result:
    *result = net_setup_snapshot();
    if (error) cJSON_AddStringToObject(*result, "error", error);
    return code;
}
static void connect_bus(void)
{
    const char *addr = getenv("GW_DBUS_ADDRESS");
    if (sd_bus_new(&n.bus) < 0 || sd_bus_set_address(n.bus, addr ? addr : "unix:path=/run/dbus/system_bus_socket") < 0 ||
        sd_bus_set_bus_client(n.bus, 1) < 0 || sd_bus_start(n.bus) < 0) {
        n.bus = sd_bus_unref(n.bus); n.refresh_at = gw_now_ms() + 5000; return;
    }
    n.fd = sd_bus_get_fd(n.bus);
    struct epoll_event ev = {.events = EPOLLIN | EPOLLOUT, .data.u64 = BUS_EVENT};
    if (n.fd < 0 || epoll_ctl(n.epfd, EPOLL_CTL_ADD, n.fd, &ev)) {
        sd_bus_close(n.bus); n.bus = sd_bus_unref(n.bus); n.fd = -1; n.refresh_at = gw_now_ms() + 5000;
    }
}
void net_setup_init(int epoll_fd)
{
    memset(&n,0,sizeof(n));n.epfd=epoll_fd;n.fd=-1;
    if(getenv("GW_DISABLE_NETWORK_SETUP"))return;
    (void)make_uuid(n.epoch);
    const char *settings=getenv("GW_SETTINGS_PATH");
    int written=snprintf(n.journal_path,sizeof(n.journal_path),"%s.network",settings?settings:"/usr/local/gw-agent/settings.json");
    if(written>0 && (size_t)written<sizeof(n.journal_path))read_confirmation();
    else n.journal_path[0]=0;
    connect_bus();
}
long long net_setup_step(void)
{
    long long now = gw_now_ms();
    /* A resolved checkpoint cannot roll the device back. If NM still cannot
     * identify the active connection, release the guard with an unverified result. */
    if(n.phase==RECOVER_FIND && !n.slot && !n.checkpoint[0] && now>=n.rollback_at)
        finish_action(ERROR,"此接口配置已保存，请重新检查实际生效的地址。",1);
    if(n.guarded && !network_busy() && now>=n.rollback_at){
        net_guard_release(NET_GUARD_SETUP); n.guarded = 0;
    }
    if (getenv("GW_DISABLE_NETWORK_SETUP")) return 0;
    if (!n.bus && now >= n.refresh_at) connect_bus();
    if (!n.bus) return n.refresh_at;
    for (int i = 0; i < 32; i++) {
        int r = sd_bus_process(n.bus, NULL);
        if (r == 0) break;
        if (r < 0) {
            clear_profile_scan();
            n.ap_paths = sd_bus_message_unref(n.ap_paths);
            n.available = 0; n.slot = sd_bus_slot_unref(n.slot);
            n.applied = sd_bus_message_unref(n.applied);
            epoll_ctl(n.epfd, EPOLL_CTL_DEL, n.fd, NULL); sd_bus_close(n.bus); n.bus = sd_bus_unref(n.bus); n.fd = -1;
            if(n.journal_present && network_busy()){
                n.phase=RECOVER_FIND;n.reconcile_at=now+5000;
                message("正在核对中断的接口配置。");
                explicit_bzero(n.cfg.password,sizeof(n.cfg.password));
            }else if(network_busy() && n.disconnect_operation)finish_action(ERROR,"未能确认 Wi-Fi 已断开，请刷新查看连接状态。",1);
            else if(network_busy() && n.offline_operation)finish_action(ERROR,"未能确认离线配置已保存，请重新读取。",1);
            else if(network_busy())finish_action(ERROR,"网络管理连接已中断；未确认的配置将由 NetworkManager 自动回退",0);
            else n.phase=IDLE;
            n.refresh_at=now+5000;
            return n.refresh_at;
        }
    }
    if (!n.slot) {
        if(n.phase==DISCONNECT_VERIFY && now>=n.poll_at){
            if(now>=n.disconnect_deadline || send_method_to(n.expected_owner,n.device,PROP,"Get","ss",DEV,"State")<0)
                finish_action(ERROR,"未能确认 Wi-Fi 已断开，请刷新查看连接状态。",1);
        }else if(n.phase==RECOVER_FIND && now>=n.reconcile_at){
            if(send_method(SETTINGS,SETTINGS_IFACE,"GetConnectionByUuid","s",n.cfg.uuid)<0)n.reconcile_at=now+2000;
        }else if(n.phase==WAIT && now>=n.rollback_at){
            n.phase=ROLLBACK;message("确认超时，正在撤销本次接口修改");
            if(send_checkpoint_action("CheckpointRollback")<0)
                finish_action(ERROR,"撤销请求未获确认，请重新检查接口状态。",0);
        }else if(n.phase==WAIT && now>=n.poll_at){
            if(send_method_to(n.owner,n.active_path,PROP,"Get","ss",ACTIVE,"State")<0)n.poll_at=now+1500;
        } else if ((n.phase == IDLE || n.phase == DONE || n.phase == ERROR) && now >= n.refresh_at) {
            n.phase = DISCOVER; if (send_method(ROOT, NM, "GetDevices", NULL) < 0) { n.phase = IDLE; n.refresh_at = now + 5000; }
        }
    }
    int events = sd_bus_get_events(n.bus);
    struct epoll_event ev = {.events = EPOLLIN, .data.u64 = BUS_EVENT};
    if (events & POLLOUT) ev.events |= EPOLLOUT;
    epoll_ctl(n.epfd, EPOLL_CTL_MOD, n.fd, &ev);
    uint64_t timeout = UINT64_MAX; sd_bus_get_timeout(n.bus, &timeout);
    long long due = timeout != UINT64_MAX ? (long long)(timeout / 1000) + 1 : now + 30000;
    long long tick = n.phase == WAIT ? (n.slot ? n.rollback_at : n.poll_at) :
                     n.phase == IDLE || n.phase == DONE || n.phase == ERROR ? n.refresh_at : now + 30000;
    if(n.phase==RECOVER_FIND && !n.slot && n.reconcile_at<tick)tick=n.reconcile_at;
    if(n.phase==DISCONNECT_VERIFY && !n.slot && n.poll_at<tick)tick=n.poll_at;
    if(n.guarded && !network_busy() && n.rollback_at>now && n.rollback_at<tick)tick=n.rollback_at;
    if (tick < due) due = tick;
    return due > now ? due : now + 1;
}
void net_setup_close(void)
{
    clear_profile_scan();
    n.ap_paths = sd_bus_message_unref(n.ap_paths);
    n.applied = sd_bus_message_unref(n.applied);
    net_guard_release(NET_GUARD_SETUP);
    n.slot = sd_bus_slot_unref(n.slot);
    /* Do not block shutdown flushing D-Bus. An unconfirmed checkpoint lives in NM. */
    if (n.bus) { sd_bus_close(n.bus); n.bus = sd_bus_unref(n.bus); }
    explicit_bzero(&n.cfg, sizeof(n.cfg));
}
