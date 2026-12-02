/* HTTP-owned asynchronous system services. No subprocesses, sync D-Bus or file IO. */
#include "platform_setup.h"
#include "recovery.h"
#include "systemd/sd-bus.h"
#include <poll.h>
#include <sys/epoll.h>

#define NM "org.freedesktop.NetworkManager"
#define NP "/org/freedesktop/NetworkManager"
#define SM "org.freedesktop.systemd1"
#define SP "/org/freedesktop/systemd1"
#define TD "org.freedesktop.timedate1"
#define TP "/org/freedesktop/timedate1"
#define PR "org.freedesktop.DBus.Properties"
#define MAX_PROFILES 32
typedef struct {
    char path[192], uuid[40], name[100], iface[32], ssid[33], address[64];
    int secure, ap;
} ap_profile;
static struct {
    sd_bus *bus;
    sd_bus_message *profile_paths;
    sd_bus_slot *time_slot, *ap_slot;
    int fd, epfd;
    long long reconnect, clock_due, ap_due, ap_scan_due, offline_since, time_deadline;
    int time_phase, ap_phase, time_available, ntp_available, ntp_running, synced, time_action, resume_ntp,
        ap_active, ap_available, time_failed, ntp_reload_pending, ap_start;
    int count, found_count, internet;
    unsigned rescue_revision, ap_revision;
    int64_t manual_usec;
    long long manual_at;
    char unit_path[192], ntp_unit[64], timezone[80], time_message[256], ap_message[256], device[192], ap_connection[192];
    ap_profile profiles[MAX_PROFILES], found[MAX_PROFILES], reading;
} p;
enum { T_CLOCK, T_UNIT, T_STATE, T_ENABLE, T_START, T_DISABLE, T_STOP, T_WAIT_STOP, T_SET, T_WAIT_START,
       T_RESTORE, T_WAIT_RESTORE, T_RELOAD };
enum { A_LIST, A_PROFILE, A_LOOKUP, A_TARGET, A_DEVICE, A_STATE, A_ACTIVE, A_ACTIVATE, A_VERIFY };
enum { AP_INSPECT, AP_MANUAL, AP_AUTOMATIC };
static int time_reply(sd_bus_message *, void *, sd_bus_error *);
static int ap_reply(sd_bus_message *, void *, sd_bus_error *);
static int select_ap(const rescue_settings *cfg);
static int inspect_ap(int mode, const rescue_settings *cfg);
static int automatic_due(const rescue_settings *cfg, long long now);
static const char *js(const cJSON *j, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static void cp(char *d, size_t size, const char *s) { snprintf(d, size, "%s", s ? s : ""); }
static int call(int ap, const char *dest, const char *path, const char *iface, const char *method, const char *sig,
                ...)
{
    if (!p.bus)
        return -1;
    sd_bus_message *m = NULL;
    int rc = sd_bus_message_new_method_call(p.bus, &m, dest, path, iface, method);
    va_list args;
    va_start(args, sig);
    if (rc >= 0 && sig)
        rc = sd_bus_message_appendv(m, sig, args);
    va_end(args);
    if (rc >= 0)
        rc =
            sd_bus_call_async(p.bus, ap ? &p.ap_slot : &p.time_slot, m, ap ? ap_reply : time_reply, NULL, 8000000);
    sd_bus_message_unref(m);
    return rc;
}
static int unit_call(const char *method)
{
    return call(0, SM, SP, SM ".Manager", method, "ss", p.ntp_unit, "replace");
}
static int unit_files(int enable)
{
    sd_bus_message *m = NULL;
    int rc = sd_bus_message_new_method_call(p.bus, &m, SM, SP, SM ".Manager",
                                            enable ? "EnableUnitFiles" : "DisableUnitFiles");
    if (rc >= 0)
        rc = sd_bus_message_open_container(m, 'a', "s");
    if (rc >= 0)
        rc = sd_bus_message_append(m, "s", p.ntp_unit);
    if (rc >= 0)
        rc = sd_bus_message_close_container(m);
    if (rc >= 0)
        rc = sd_bus_message_append(m, enable ? "bb" : "b", 0, 0);
    if (rc >= 0)
        rc = sd_bus_call_async(p.bus, &p.time_slot, m, time_reply, NULL, 8000000);
    sd_bus_message_unref(m);
    return rc;
}
static void time_end(const char *message)
{
    cp(p.time_message, sizeof(p.time_message), message);
    p.time_action = 0;
    p.resume_ntp = 0;
    p.time_phase = T_CLOCK;
    p.clock_due = gw_now_ms() + 1000;
}
static int restoring_ntp(void)
{
    return p.time_phase == T_RESTORE || p.time_phase == T_WAIT_RESTORE;
}
static void restore_ntp(int failed)
{
    long long now = gw_now_ms();
    int retry = restoring_ntp();
    if (!retry)
        p.time_deadline = now + 20000;
    p.time_failed |= failed;
    p.time_phase = T_RESTORE;
    p.clock_due = now + (retry ? 1000 : 0);
    cp(p.time_message, sizeof(p.time_message), p.time_failed ? "手动校时失败，正在恢复原自动校时服务" :
       "手动校时完成，正在恢复原自动校时服务");
}
static void read_props(sd_bus_message *m, int clock)
{
    if (sd_bus_message_enter_container(m, 'a', "{sv}") <= 0)
        return;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *k = NULL, *v = NULL;
        sd_bus_message_read(m, "s", &k);
        if (k && clock && !strcmp(k, "NTPSynchronized")) {
            if (sd_bus_message_enter_container(m, 'v', "b") > 0) {
                sd_bus_message_read(m, "b", &p.synced);
                sd_bus_message_exit_container(m);
            }
        } else if (k && ((clock && !strcmp(k, "Timezone")) || (!clock && !strcmp(k, "ActiveState")))) {
            if (sd_bus_message_enter_container(m, 'v', "s") > 0) {
                sd_bus_message_read(m, "s", &v);
                if (clock)
                    cp(p.timezone, sizeof(p.timezone), v);
                else
                    p.ntp_running = v && !strcmp(v, "active")                                       ? 1
                                    : v && (!strcmp(v, "activating") || !strcmp(v, "deactivating")) ? 2
                                                                                                    : 0;
                sd_bus_message_exit_container(m);
            }
        } else if (!clock && p.time_phase == T_STATE && k && !strcmp(k, "LoadState")) {
            if (sd_bus_message_enter_container(m, 'v', "s") > 0) {
                sd_bus_message_read(m, "s", &v);
                p.ntp_available = v && !strcmp(v, "loaded");
                sd_bus_message_exit_container(m);
            }
        } else
            sd_bus_message_skip(m, "v");
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
}
static int time_reply(sd_bus_message *m, void *userdata, sd_bus_error *error)
{
    (void)userdata;
    (void)error;
    p.time_slot = sd_bus_slot_unref(p.time_slot);
    int bad = sd_bus_message_is_method_error(m, NULL);
    const char *path = NULL;
    if (bad) {
        if (p.time_action) {
            if (p.resume_ntp) {
                restore_ntp(!restoring_ntp());
                return 0;
            }
            time_end(p.time_phase == T_RELOAD ? "NTP 配置已保存，但无法重启运行中的校时服务" :
                     "时间服务操作失败，请检查本地系统服务与权限");
        } else {
            if (p.time_phase == T_CLOCK)
                p.time_available = 0;
            else
                p.ntp_available = p.ntp_running = 0;
            p.clock_due = gw_now_ms() + 10000;
            p.time_phase = T_CLOCK;
        }
        return 0;
    }
    switch (p.time_phase) {
    case T_CLOCK:
        p.time_available = 1;
        read_props(m, 1);
        p.time_phase = T_UNIT;
        if (call(0, SM, SP, SM ".Manager", "LoadUnit", "s", p.ntp_unit) < 0) {
            p.ntp_available = p.ntp_running = 0;
            p.time_phase = T_CLOCK;
            p.clock_due = gw_now_ms() + 10000;
        }
        break;
    case T_UNIT:
        if (sd_bus_message_read(m, "o", &path) > 0) {
            cp(p.unit_path, sizeof(p.unit_path), path);
            p.time_phase = T_STATE;
            if (call(0, SM, path, PR, "GetAll", "s", SM ".Unit") >= 0)
                break;
        }
        {
            p.ntp_available = p.ntp_running = 0;
            p.time_phase = T_CLOCK;
            p.clock_due = gw_now_ms() + 10000;
        }
        break;
    case T_STATE:
        p.ntp_available = p.ntp_running = 0;
        read_props(m, 0);
        if (!p.ntp_available)
            p.ntp_running = 0;
        p.time_phase = T_CLOCK;
        p.clock_due = gw_now_ms() + 10000;
        break;
    case T_ENABLE:
        p.time_phase = T_START;
        if (unit_call("StartUnit") < 0)
            time_end("无法启动自动校时服务");
        break;
    case T_DISABLE:
        p.time_phase = T_STOP;
        if (unit_call("StopUnit") < 0)
            time_end("无法停止自动校时服务");
        break;
    case T_STOP:
        p.time_phase = T_WAIT_STOP;
        p.clock_due = gw_now_ms() + 100;
        break;
    case T_START:
        p.time_phase = T_WAIT_START;
        p.clock_due = gw_now_ms() + 100;
        break;
    case T_WAIT_STOP:
        read_props(m, 0);
        if (!p.ntp_running) {
            if (p.time_action == 1) {
                p.time_phase = T_SET;
                int64_t usec = p.manual_usec + (gw_now_ms() - p.manual_at) * 1000;
                if (call(0, TD, TP, TD, "SetTime", "xbb", usec, 0, 0) < 0)
                    restore_ntp(1);
            } else
                time_end("自动校时已关闭");
        } else if (gw_now_ms() >= p.time_deadline) {
            if (p.resume_ntp)
                restore_ntp(1);
            else
                time_end("停止自动校时超时，未更改设备时间");
        }
        else
            p.clock_due = gw_now_ms() + 200;
        break;
    case T_SET:
        if (p.resume_ntp)
            restore_ntp(0);
        else
            time_end("已按浏览器时间校准设备；此操作不能验证 NTP 同步");
        break;
    case T_WAIT_START:
        read_props(m, 0);
        if (p.ntp_running == 1)
            time_end("自动校时服务已运行");
        else if (gw_now_ms() > p.time_deadline)
            time_end("自动校时服务尚未运行，请检查设备 NTP 配置");
        else
            p.clock_due = gw_now_ms() + 200;
        break;
    case T_RESTORE:
        p.time_phase = T_WAIT_RESTORE;
        p.clock_due = gw_now_ms() + 100;
        break;
    case T_WAIT_RESTORE:
        read_props(m, 0);
        if (p.ntp_running == 1)
            time_end(p.time_failed ? "手动校时失败，原自动校时服务已恢复" : "已使用浏览器时间校准，并恢复自动校时");
        else
            p.clock_due = gw_now_ms() + 200;
        break;
    case T_RELOAD:
        time_end("NTP 服务器已保存，已请求重启运行中的自动校时服务");
        break;
    }
    return 0;
}
static void read_profile(sd_bus_message *m, ap_profile *a)
{
    if (sd_bus_message_enter_container(m, 'a', "{sa{sv}}") <= 0)
        return;
    while (sd_bus_message_enter_container(m, 'e', "sa{sv}") > 0) {
        const char *section = NULL;
        sd_bus_message_read(m, "s", &section);
        sd_bus_message_enter_container(m, 'a', "{sv}");
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *key = NULL, *value = NULL;
            sd_bus_message_read(m, "s", &key);
            int string = section && key &&
                         ((!strcmp(section, "connection") &&
                           (!strcmp(key, "uuid") || !strcmp(key, "id") || !strcmp(key, "interface-name"))) ||
                          (!strcmp(section, "802-11-wireless") && !strcmp(key, "mode")) ||
                          (!strcmp(section, "802-11-wireless-security") && !strcmp(key, "key-mgmt")));
            if (string && sd_bus_message_enter_container(m, 'v', "s") > 0) {
                sd_bus_message_read(m, "s", &value);
                if (!strcmp(key, "uuid"))
                    cp(a->uuid, sizeof(a->uuid), value);
                else if (!strcmp(key, "id"))
                    cp(a->name, sizeof(a->name), value);
                else if (!strcmp(key, "interface-name"))
                    cp(a->iface, sizeof(a->iface), value);
                else if (!strcmp(key, "mode"))
                    a->ap = value && !strcmp(value, "ap");
                else if (!strcmp(key, "key-mgmt"))
                    a->secure = value && (!strcmp(value, "wpa-psk") || !strcmp(value, "sae"));
                sd_bus_message_exit_container(m);
            } else if (section && key && !strcmp(section, "802-11-wireless") && !strcmp(key, "ssid") &&
                       sd_bus_message_enter_container(m, 'v', "ay") > 0) {
                const void *bytes = NULL;
                size_t len = 0;
                if (sd_bus_message_read_array(m, 'y', &bytes, &len) > 0 && len <= 32) {
                    memcpy(a->ssid, bytes, len);
                    a->ssid[len] = 0;
                }
                sd_bus_message_exit_container(m);
            } else if (section && key && !strcmp(section, "ipv4") && !strcmp(key, "address-data") &&
                       sd_bus_message_enter_container(m, 'v', "aa{sv}") > 0) {
                sd_bus_message_enter_container(m, 'a', "a{sv}");
                while (sd_bus_message_enter_container(m, 'a', "{sv}") > 0) {
                    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                        const char *k = NULL;
                        sd_bus_message_read(m, "s", &k);
                        if (k && !strcmp(k, "address") && sd_bus_message_enter_container(m, 'v', "s") > 0) {
                            sd_bus_message_read(m, "s", &value);
                            cp(a->address, sizeof(a->address), value);
                            sd_bus_message_exit_container(m);
                        } else
                            sd_bus_message_skip(m, "v");
                        sd_bus_message_exit_container(m);
                    }
                    sd_bus_message_exit_container(m);
                }
                sd_bus_message_exit_container(m);
                sd_bus_message_exit_container(m);
            } else
                sd_bus_message_skip(m, "v");
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
}
static void keep_profile(void)
{
    ap_profile *a = &p.reading;
    if (!a->ap || !a->secure || !a->iface[0] || !a->uuid[0]) return;
    if (p.found_count < MAX_PROFILES) {
        p.found[p.found_count++] = *a;
    } else {
        rescue_settings cfg;
        rescue_copy(&cfg);
        if (!strcmp(cfg.profile, a->uuid)) p.found[MAX_PROFILES - 1] = *a;
    }
}
static void profile_next(void)
{
    const char *path;
    if (p.profile_paths && sd_bus_message_read(p.profile_paths, "o", &path) > 0) {
        memset(&p.reading, 0, sizeof(p.reading));
        cp(p.reading.path, sizeof(p.reading.path), path);
        p.ap_phase = A_PROFILE;
        if (call(1, NM, path, NM ".Settings.Connection", "GetSettings", NULL) >= 0) return;
        p.profile_paths = sd_bus_message_unref(p.profile_paths);
        p.ap_phase = A_LIST;
        p.ap_due = gw_now_ms() + 3000;
        return;
    }
    p.profile_paths = sd_bus_message_unref(p.profile_paths);
    p.count = p.found_count;
    memcpy(p.profiles, p.found, p.count * sizeof(p.profiles[0]));
    p.ap_available = 1;
    p.ap_phase = A_LIST;
    p.ap_due = gw_now_ms() + 10000;
    rescue_settings cfg;
    rescue_copy(&cfg);
    if (select_ap(&cfg) >= 0)
        inspect_ap(automatic_due(&cfg, gw_now_ms()) ? AP_AUTOMATIC : AP_INSPECT, &cfg);
    else {
        p.ap_active = 0;
        p.ap_message[0] = 0;
    }
}
static int automatic_due(const rescue_settings *cfg, long long now)
{
    return p.internet == 0 && cfg->enabled && p.offline_since &&
           now - p.offline_since >= (long long)cfg->delay * 1000;
}
static int ap_reply(sd_bus_message *m, void *userdata, sd_bus_error *error)
{
    (void)userdata;
    (void)error;
    p.ap_slot = sd_bus_slot_unref(p.ap_slot);
    int bad = sd_bus_message_is_method_error(m, NULL);
    const char *path = NULL;
    if (bad) {
        if (p.ap_phase == A_PROFILE) {
            profile_next();
            return 0;
        }
        if (p.ap_phase == A_LIST) {
            p.ap_available = 0;
            p.count = 0;
        } else
            cp(p.ap_message, sizeof(p.ap_message), "热点检查或开启失败；保留原连接，已启用的自动策略会继续重试");
        p.ap_phase = A_LIST;
        p.ap_due = gw_now_ms() + 10000;
        p.ap_active = 0;
        return 0;
    }
    if (p.ap_phase == A_LIST) {
        p.ap_scan_due = gw_now_ms() + 30000;
        p.found_count = 0;
        if (sd_bus_message_enter_container(m, 'a', "o") > 0)
            p.profile_paths = sd_bus_message_ref(m);
        profile_next();
    } else if (p.ap_phase == A_PROFILE) {
        read_profile(m, &p.reading);
        keep_profile();
        profile_next();
    } else if (p.ap_phase == A_LOOKUP || p.ap_phase == A_TARGET) {
        if (p.ap_phase == A_LOOKUP) {
            if (sd_bus_message_read(m, "o", &path) > 0) {
                memset(&p.reading, 0, sizeof(p.reading));
                cp(p.reading.path, sizeof(p.reading.path), path);
                p.ap_phase = A_TARGET;
                if (call(1, NM, path, NM ".Settings.Connection", "GetSettings", NULL) >= 0) return 0;
            }
        } else {
            rescue_settings cfg;
            rescue_copy(&cfg);
            read_profile(m, &p.reading);
            if (p.ap_revision == cfg.revision && !strcmp(p.reading.uuid, cfg.profile) &&
                p.reading.ap && p.reading.secure && p.reading.iface[0]) {
                p.ap_phase = A_DEVICE;
                if (call(1, NM, NP, NM, "GetDeviceByIpIface", "s", p.reading.iface) >= 0) return 0;
            }
        }
        p.ap_active = 0;
        p.ap_phase = A_LIST;
        p.ap_due = gw_now_ms() + 3000;
        cp(p.ap_message, sizeof(p.ap_message), "热点状态未确认");
    } else if (p.ap_phase == A_DEVICE) {
        if (sd_bus_message_read(m, "o", &path) > 0) {
            cp(p.device, sizeof(p.device), path);
            p.ap_phase = A_STATE;
            call(1, NM, path, PR, "Get", "ss", NM ".Device", "ActiveConnection");
        } else {
            p.ap_phase = A_LIST;
            p.ap_due = gw_now_ms() + 10000;
        }
    } else if (p.ap_phase == A_STATE) {
        if (sd_bus_message_enter_container(m, 'v', "o") > 0)
            sd_bus_message_read(m, "o", &path);
        if (path && strcmp(path, "/")) {
            cp(p.ap_connection,sizeof(p.ap_connection),path);
            p.ap_phase=A_ACTIVE;
            if(call(1,NM,path,PR,"Get","ss",NM ".Connection.Active","Connection")<0){
                p.ap_active=0;p.ap_phase=A_LIST;p.ap_due=gw_now_ms()+3000;
            }
        } else if (path && p.ap_start != AP_INSPECT) {
            rescue_settings cfg;
            rescue_copy(&cfg);
            long long now = gw_now_ms();
            p.ap_active = 0;
            if (p.ap_revision == cfg.revision && !strcmp(cfg.profile, p.reading.uuid) &&
                (p.ap_start == AP_MANUAL || automatic_due(&cfg, now))) {
                p.ap_phase = A_ACTIVATE;
                if (call(1, NM, NP, NM, "ActivateConnection", "ooo", p.reading.path, p.device, "/") >= 0)
                    return 0;
                cp(p.ap_message, sizeof(p.ap_message), "热点状态未确认");
            } else {
                cp(p.ap_message, sizeof(p.ap_message), p.ap_start == AP_MANUAL ?
                   "热点设置已更改，请重新读取后再开启。" : "热点尚未开启");
            }
            p.ap_phase = A_LIST;
            p.ap_due = now + 10000;
        } else {
            p.ap_active = 0;
            p.ap_phase = A_LIST;
            p.ap_due = gw_now_ms() + 10000;
            cp(p.ap_message, sizeof(p.ap_message), path ? "热点尚未开启" : "热点状态未确认");
        }
    } else if (p.ap_phase == A_ACTIVE) {
        if (sd_bus_message_enter_container(m, 'v', "o") > 0)
            sd_bus_message_read(m, "o", &path);
        if(path && !strcmp(path,p.reading.path)){
            p.ap_phase=A_VERIFY;
            if(call(1,NM,p.ap_connection,PR,"Get","ss",NM ".Connection.Active","State")>=0)return 0;
            cp(p.ap_message,sizeof(p.ap_message),"热点状态未确认");
        }else cp(p.ap_message,sizeof(p.ap_message),"热点接口正用于其他连接，无法开启热点。");
        p.ap_active=0;p.ap_phase=A_LIST;p.ap_due=gw_now_ms()+10000;
    }else if(p.ap_phase==A_VERIFY){
        unsigned state=0;
        if(sd_bus_message_enter_container(m,'v',"u")>0)sd_bus_message_read(m,"u",&state);
        p.ap_active=state==2;
        cp(p.ap_message,sizeof(p.ap_message),p.ap_active?"热点已开启，恢复联网后保持开启。":
           state==1?"热点正在启动，等待接口激活。":"热点状态未确认");
        p.ap_phase=A_LIST;p.ap_due=gw_now_ms()+(state==1?3000:10000);
    } else if (p.ap_phase == A_ACTIVATE) {
        cp(p.ap_message, sizeof(p.ap_message), "已请求开启热点，等待连接完成。");
        p.ap_phase = A_LIST;
        p.ap_due = gw_now_ms() + 3000;
    }
    return 0;
}
int platform_rescue_valid(const cJSON *req)
{
    if (!cJSON_IsTrue(cJSON_GetObjectItem(req, "enabled")))
        return 1;
    const char *uuid = js(req, "profile");
    for (int i = 0; i < p.count; i++) {
        ap_profile *a = &p.profiles[i];
        if (a->ap && a->secure && a->iface[0] && !strcmp(a->uuid, uuid))
            return 1;
    }
    return 0;
}
static int select_ap(const rescue_settings *cfg)
{
    for (int i = 0; i < p.count; i++)
        if (p.profiles[i].ap && p.profiles[i].secure && p.profiles[i].iface[0] &&
            !strcmp(cfg->profile, p.profiles[i].uuid))
            return i;
    return -1;
}
static int inspect_ap(int mode, const rescue_settings *cfg)
{
    if (p.ap_slot || !p.ap_available)
        return -1;
    int i = select_ap(cfg);
    if (i < 0)
        return -1;
    p.ap_start = mode;
    p.ap_revision = cfg->revision;
    p.ap_phase = A_LOOKUP;
    return call(1, NM, NP "/Settings", NM ".Settings", "GetConnectionByUuid", "s", cfg->profile);
}
void platform_ntp_saved(void)
{
    p.ntp_reload_pending = 1;
    if (!p.time_action)
        cp(p.time_message, sizeof(p.time_message), "NTP 服务器已保存");
}
int platform_setup_action(const char *action, const cJSON *req, cJSON **out)
{
    int code = 0;
    const char *error = NULL;
    if (!strcmp(action, "hotspot/start")) {
        rescue_settings cfg;
        rescue_copy(&cfg);
        const cJSON *revision = cJSON_GetObjectItem(req, "revision");
        const cJSON *profile = cJSON_GetObjectItem(req, "profile");
        /* Legacy callers may omit both fields. UI callers bind the request to the displayed saved target. */
        if ((revision || profile) && (!cJSON_IsNumber(revision) || revision->valuedouble != cfg.revision ||
                                     !cJSON_IsString(profile) || strcmp(profile->valuestring, cfg.profile))) {
            code = 409;
            error = "热点设置已更改，请重新读取后再开启。";
        } else if (inspect_ap(AP_MANUAL, &cfg) < 0) {
            code = 409;
            error = "请选择可用的加密热点配置，并等待本地网络服务就绪";
        }
    } else if (!p.bus || !p.time_available) {
        code = 503;
        error = "设备校时服务不可用";
    } else if (p.time_action || p.time_slot) {
        code = 409;
        error = "正在读取或设置时间，请稍后重试";
    } else if (!strcmp(action, "time/sync")) {
        const cJSON *v = cJSON_GetObjectItem(req, "epochMs");
        if (!cJSON_IsNumber(v) || v->valuedouble < 1577836800000.0 || v->valuedouble > 4102444800000.0 ||
            v->valuedouble != (double)(int64_t)v->valuedouble) {
            code = 400;
            error = "浏览器时间无效，请先校准当前电脑或手机时间";
        } else if (p.ntp_running == 2) {
            code = 409;
            error = "自动校时服务正在切换状态，请稍候重试";
        } else {
            p.manual_usec = (int64_t)v->valuedouble * 1000;
            p.manual_at = gw_now_ms();
            p.resume_ntp = p.ntp_running;
            p.time_failed = 0;
            p.time_action = 1;
            p.time_deadline = gw_now_ms() + 20000;
            cp(p.time_message, sizeof(p.time_message), "正在使用浏览器时间校准设备");
            if (p.ntp_running) {
                p.time_phase = T_STOP;
                if (unit_call("StopUnit") < 0)
                    time_end("无法暂停自动校时，未更改设备时间");
            } else {
                p.time_phase = T_SET;
                if (call(0, TD, TP, TD, "SetTime", "xbb", p.manual_usec, 0, 0) < 0)
                    time_end("无法提交时间校准");
            }
        }
    } else if (!strcmp(action, "time/auto")) {
        if (!p.ntp_available) {
            code = 503;
            error = "设备没有可用的 ntpd 服务，仍可使用浏览器时间校准";
        } else {
            int enabled = cJSON_IsTrue(cJSON_GetObjectItem(req, "enabled"));
            p.time_failed = 0;
            p.time_action = 2;
            p.resume_ntp = 0;
            p.time_deadline = gw_now_ms() + 20000;
            p.time_phase = enabled ? T_ENABLE : T_DISABLE;
            cp(p.time_message, sizeof(p.time_message), enabled ? "正在开启自动校时" : "正在关闭自动校时");
            if (unit_files(enabled) < 0)
                time_end("无法更改自动校时服务");
        }
    } else {
        code = 404;
        error = "未知设备恢复操作";
    }
    *out = platform_setup_snapshot();
    if (error)
        cJSON_AddStringToObject(*out, "error", error);
    return code;
}
cJSON *platform_setup_snapshot(void)
{
    cJSON *j = cJSON_CreateObject(), *t = cJSON_AddObjectToObject(j, "time"),
          *h = cJSON_AddObjectToObject(j, "hotspot"), *list = cJSON_AddArrayToObject(h, "profiles");
    cJSON_AddBoolToObject(t, "available", p.time_available);
    cJSON_AddBoolToObject(t, "ntpAvailable", p.ntp_available);
    cJSON_AddBoolToObject(t, "ntpRunning", p.ntp_running);
    cJSON_AddBoolToObject(t, "synchronized", p.time_available && p.synced);
    cJSON_AddBoolToObject(t, "busy", p.time_action);
    cJSON_AddStringToObject(t, "timezone", p.timezone);
    cJSON_AddStringToObject(t, "message", p.time_message);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    cJSON_AddNumberToObject(t, "epochMs", (double)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
    cJSON_AddBoolToObject(h, "available", p.ap_available);
    cJSON_AddBoolToObject(h, "active", p.ap_active);
    cJSON_AddStringToObject(h, "message", p.ap_message);
    for (int i = 0; i < p.count; i++) {
        ap_profile *a = &p.profiles[i];
        if (!a->ap || !a->secure || !a->iface[0])
            continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "uuid", a->uuid);
        cJSON_AddStringToObject(o, "name", a->name);
        cJSON_AddStringToObject(o, "ssid", a->ssid);
        cJSON_AddStringToObject(o, "interface", a->iface);
        cJSON_AddStringToObject(o, "address", a->address);
        cJSON_AddItemToArray(list, o);
    }
    rescue_settings cfg;
    rescue_copy(&cfg);
    long long remaining = p.offline_since ? cfg.delay - (gw_now_ms() - p.offline_since) / 1000 : cfg.delay;
    cJSON_AddNumberToObject(h, "remainingSec", remaining > 0 ? remaining : 0);
    return j;
}
static void connect_bus(void)
{
    const char *addr = getenv("GW_DBUS_ADDRESS");
    if (sd_bus_new(&p.bus) < 0 ||
        sd_bus_set_address(p.bus, addr ? addr : "unix:path=/run/dbus/system_bus_socket") < 0 ||
        sd_bus_set_bus_client(p.bus, 1) < 0 || sd_bus_start(p.bus) < 0)
        goto fail;
    p.fd = sd_bus_get_fd(p.bus);
    struct epoll_event ev = {.events = EPOLLIN | EPOLLOUT, .data.u64 = 7};
    if (p.fd < 0 || epoll_ctl(p.epfd, EPOLL_CTL_ADD, p.fd, &ev))
        goto fail;
    return;
fail:
    if (p.bus)
        sd_bus_close(p.bus);
    p.bus = sd_bus_unref(p.bus);
    p.fd = -1;
    p.reconnect = gw_now_ms() + 5000;
}
void platform_setup_init(int epfd)
{
    memset(&p, 0, sizeof(p));
    p.fd = -1;
    p.epfd = epfd;
    p.internet = -1;
    cp(p.ntp_unit, sizeof(p.ntp_unit), getenv("GW_NTP_UNIT") ? getenv("GW_NTP_UNIT") : "ntp.service");
    if (!getenv("GW_DISABLE_NETWORK_SETUP"))
        connect_bus();
}
long long platform_setup_step(int internet)
{
    if (getenv("GW_DISABLE_NETWORK_SETUP"))
        return 0;
    long long now = gw_now_ms();
    p.internet = internet;
    if (internet != 0) p.offline_since = 0;
    if (restoring_ntp() && now >= p.time_deadline && !p.time_slot)
        time_end(p.time_failed ? "手动校时失败，未能恢复原自动校时服务，请重试开启" :
                 "已完成手动校时，未能恢复原自动校时服务，请重试开启");
    if (!p.bus && now >= p.reconnect)
        connect_bus();
    if (!p.bus)
        return p.reconnect;
    for (int i = 0; i < 32; i++) {
        int rc = sd_bus_process(p.bus, NULL);
        if (!rc)
            break;
        if (rc < 0) {
            p.time_slot = sd_bus_slot_unref(p.time_slot);
            p.ap_slot = sd_bus_slot_unref(p.ap_slot);
            epoll_ctl(p.epfd, EPOLL_CTL_DEL, p.fd, NULL);
            sd_bus_close(p.bus);
            p.bus = sd_bus_unref(p.bus);
            p.time_available = p.ntp_available = p.ntp_running = p.ap_available = p.ap_active = 0;
            if (p.resume_ntp)
                restore_ntp(!restoring_ntp());
            else {
                if (p.time_phase == T_RELOAD)
                    p.ntp_reload_pending = 1;
                if (p.time_action)
                    time_end("时间服务连接中断，请核对当前状态");
                p.time_phase = T_CLOCK;
                p.clock_due = now;
            }
            p.ap_phase = A_LIST;
            p.profile_paths = sd_bus_message_unref(p.profile_paths);
            p.count = 0;
            p.ap_due = p.ap_scan_due = now;
            p.reconnect = now + 5000;
            return p.reconnect;
        }
    }
    if (!p.time_slot && !p.time_action && p.ntp_available && p.ntp_reload_pending) {
        p.ntp_reload_pending = 0;
        p.time_action = 2;
        p.time_phase = T_RELOAD;
        if (unit_call("TryRestartUnit") < 0)
            time_end("NTP 配置已保存，但无法重启运行中的校时服务");
    }
    if (!p.time_slot && now >= p.clock_due) {
        int rc;
        if (p.time_phase == T_RESTORE) {
            if (unit_call("StartUnit") < 0)
                restore_ntp(0);
        } else if (p.time_phase == T_WAIT_RESTORE) {
            if (call(0, SM, p.unit_path, PR, "GetAll", "s", SM ".Unit") < 0)
                restore_ntp(0);
        } else if (p.time_phase == T_WAIT_START || p.time_phase == T_WAIT_STOP) {
            rc = call(0, SM, p.unit_path, PR, "GetAll", "s", SM ".Unit");
            if (rc < 0) {
                if (p.resume_ntp)
                    restore_ntp(1);
                else
                    time_end("无法读取自动校时服务状态，请重试");
            }
        } else {
            p.time_phase = T_CLOCK;
            rc = call(0, TD, TP, PR, "GetAll", "s", TD);
            if (rc < 0)
                p.clock_due = now + 10000;
        }
    }
    rescue_settings cfg;
    rescue_copy(&cfg);
    if (!cfg.enabled)
        p.offline_since = 0;
    else if (internet == 0 && !p.offline_since)
        p.offline_since = now;
    if (cfg.revision != p.rescue_revision) {
        p.rescue_revision = cfg.revision;
        p.ap_due = now;
        p.ap_active = 0;
    }
    if (!p.ap_slot && now >= p.ap_due) {
        if (p.ap_available && now < p.ap_scan_due && automatic_due(&cfg, now) && select_ap(&cfg) >= 0) {
            if (inspect_ap(AP_AUTOMATIC, &cfg) < 0)
                p.ap_due = now + 10000;
        } else {
            p.ap_phase = A_LIST;
            if (call(1, NM, NP "/Settings", NM ".Settings", "ListConnections", NULL) < 0)
                p.ap_due = now + 10000;
        }
    }
    struct epoll_event ev = {.events = EPOLLIN, .data.u64 = 7};
    if (sd_bus_get_events(p.bus) & POLLOUT)
        ev.events |= EPOLLOUT;
    epoll_ctl(p.epfd, EPOLL_CTL_MOD, p.fd, &ev);
    uint64_t timeout = UINT64_MAX;
    sd_bus_get_timeout(p.bus, &timeout);
    long long due = now + 10000;
    if (timeout != UINT64_MAX && (long long)(timeout / 1000 + 1) < due)
        due = (long long)(timeout / 1000 + 1);
    if (!p.time_slot && p.clock_due < due)
        due = p.clock_due;
    if (!p.ap_slot && p.ap_due < due)
        due = p.ap_due;
    return due > now ? due : now + 1;
}
void platform_setup_close(void)
{
    p.profile_paths = sd_bus_message_unref(p.profile_paths);
    p.time_slot = sd_bus_slot_unref(p.time_slot);
    p.ap_slot = sd_bus_slot_unref(p.ap_slot);
    if (p.bus)
        sd_bus_close(p.bus);
    p.bus = sd_bus_unref(p.bus);
}
