/* LAN Bridge control plane. The existing disk owner handles bounded file work;
 * Netlink, D-Bus, HTTP and ICMP progress in bounded nonblocking steps.
 * Configuration and desired runtime state share one durable rollback record. */
#include "lanbridge.h"
#include "lanbridge_config.h"
#include "disk.h"
#include "recovery.h"
#include "net_guard.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <openssl/rand.h>
#include <signal.h>
#include "lanbridge_kernel.h"
#include "device.h"
#include <curl/curl.h>
#include <netinet/ip_icmp.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/random.h>
#include <stdatomic.h>
#include <sys/stat.h>

enum { IDLE, SCAN_SERVICE, PREFLIGHT, FETCH, STOP, BOOT, START, VERIFY,
       RB_STOP, RB_BOOT, RB_START, RB_VERIFY, PROBE, CONFIRM, AUTO_START };
static struct {
    char root[480], config[520], assignment[520], pending_file[520], previous_file[520];
    char setup[512], sysfs[480], revision[65], public_key[45], action_id[33], message[192];
    char rollback_revision[65];
    char unit_state[32], unit_result[48], operation[24], probe_target[16], probe_kind[8], probe_revision[65];
    int available, trusted, service_known, configured, invalid, key_set, active, autostart, pending, stage, failed, recovering;
    int desired_active, desired_enabled, desired_autostart, rollback_active;
    int probe_result, signature_verified, guarded, background_scan;
    int wireguard, vxlan, bridge, can_restore;
    unsigned wg_index, vx_index, bridge_index;
    long long sampled, handshake, probe_at, confirm_until;
    unsigned long long received, sent;
    lb_config conf, candidate;
    lb_trust trust;
    cJSON *transaction, *package, *request, *ports, *queued;
    char *candidate_text, *candidate_assignment;
    int command, command_timed_out, controller_open, owner_lock;
    int native_valid, native_enabled, auto_mode, retry_count, probe_fd, probe_sequence;
    long long scan_due, retry_at, probe_due, probe_until;
    uint64_t probe_nonce;
    char native_file[520];
    cJSON *native_state;
    CURL *easy; CURLM *multi;
    char *fetch_url;
    size_t used;
    char output[65537];
} l = {.owner_lock=-1,.probe_fd=-1};
static pthread_mutex_t report_lock = PTHREAD_MUTEX_INITIALIZER;
static cJSON *report;
static atomic_int job_pending, refresh_requested, active_work;
static atomic_llong refresh_after;
static long long next_step;
static int transaction_valid(const cJSON *tx);
static int request_revision(const cJSON *request);
static const char *str(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static void cp(char *out, size_t n, const char *in) { snprintf(out, n, "%s", in ? in : ""); }
static const char *setting(const char *name, const char *fallback)
{
    const char *s = getenv(name); return s && *s ? s : fallback;
}
static int failure(cJSON **out, int code, const char *message)
{
    *out = cJSON_CreateObject(); cJSON_AddStringToObject(*out, "error", message); return code;
}
static void message(const char *s) { cp(l.message, sizeof(l.message), s); }
static char *read_json_text(const char *path) { return setup_read_file(path, 65536); }
static cJSON *read_json(const char *path)
{
    char *s = read_json_text(path); if (!s) return NULL;
    cJSON *o = gw_json_parse(s, strlen(s)); free(s); return o;
}
/* Missing is a legitimate snapshot value. Unreadable/oversize must never be
 * mistaken for absence, otherwise rollback could erase the original file. */
static int read_optional(const char *path, char **out)
{
    errno = 0; *out = setup_read_file(path, LB_CONFIG_MAX);
    return !*out && errno != ENOENT ? -1 : 0;
}
static int config_digest(char out[65])
{
    char *text;
    if (read_optional(l.config, &text)) return -1;
    lb_digest(text ? text : "", out); free(text); return 0;
}
static void settings_revision(const char *config, const char *assignment, const char *native, char out[65])
{
    /* The editable revision tracks saved inputs, independent of link status. */
    const char *files[] = {config, assignment, native};
    char hashes[3][65] = {{0}}, combined[3 * 65];
    for (int i = 0; i < 3; i++) if (files[i]) lb_digest(files[i], hashes[i]);
    snprintf(combined, sizeof(combined), "%s/%s/%s", hashes[0], hashes[1], hashes[2]);
    lb_digest(combined, out);
}
static int read_revision(char out[65])
{
    char *config = NULL, *assignment = NULL, *native = NULL;
    int failed = read_optional(l.config, &config) || read_optional(l.assignment, &assignment) ||
                 read_optional(l.native_file, &native);
    if (!failed) settings_revision(config, assignment, native, out);
    free(config); free(assignment); free(native);
    return failed;
}
static int save_json(const char *path, const cJSON *o)
{
    char *s = cJSON_PrintUnformatted(o); if (!s) return -1;
    int bad = setup_write_file(path, s, strlen(s), 0600); free(s); return bad;
}
static int remove_file(const char *path)
{
    if (unlink(path) && errno != ENOENT) return -1;
    int fd = open(l.root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int result = fsync(fd); close(fd); return result;
}
static int restore_file(const char *path, const cJSON *value)
{
    return cJSON_IsString(value) ? setup_write_file(path, value->valuestring, strlen(value->valuestring), 0600) : remove_file(path);
}
static int link_exists(const char *name)
{
    char path[520]; snprintf(path, sizeof(path), "%s/%s", l.sysfs, name);
    struct stat st; return !stat(path, &st);
}
/* carrier is tri-state: an unreadable/down interface is not proof of a cable fault. */
static int port_carrier(const char *name)
{
    char path[560], value = 0; snprintf(path, sizeof(path), "%s/%.15s/carrier", l.sysfs, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK); if (fd < 0) return -1;
    ssize_t n = read(fd, &value, 1); close(fd);
    return n == 1 && (value == '0' || value == '1') ? value - '0' : -1;
}
static int has_address(const char *name)
{
    struct ifaddrs *all = NULL; if (getifaddrs(&all)) return 1;
    int found = 0;
    for (struct ifaddrs *a = all; a; a = a->ifa_next) if (a->ifa_addr && !strcmp(a->ifa_name, name)) {
        if (a->ifa_addr->sa_family == AF_INET) found = 1;
        if (a->ifa_addr->sa_family == AF_INET6) {
            const struct in6_addr *ip = &((struct sockaddr_in6 *)a->ifa_addr)->sin6_addr;
            if (!IN6_IS_ADDR_LINKLOCAL(ip)) found = 1;
        }
    }
    freeifaddrs(all); return found;
}
static int default_route(const char *name)
{
    FILE *file = fopen("/proc/net/route", "re"); if (!file) return 1;
    char line[512], iface[32], destination[32]; int found = 0;
    while (fgets(line, sizeof(line), file)) if (sscanf(line, "%31s %31s", iface, destination) == 2 &&
        !strcmp(iface, name) && !strcmp(destination, "00000000")) found = 1;
    fclose(file); return found;
}
static int attached(const char *name)
{
    char path[560], target[600]; snprintf(path, sizeof(path), "%s/%s/master", l.sysfs, name);
    ssize_t n = readlink(path, target, sizeof(target) - 1); if (n < 0) return 0;
    target[n] = 0; const char *last = strrchr(target, '/'); return last && !strcmp(last + 1, "br0");
}
static cJSON *ports(void)
{
    cJSON *array = cJSON_CreateArray(); DIR *dir = opendir(l.sysfs); if (!dir) return array;
    struct dirent *ent; unsigned count = 0;
    while ((ent = readdir(dir)) && count < 16) {
        const char *name = ent->d_name;
        if (strlen(name) >= 16 || (strncmp(name, "eth", 3) && strncmp(name, "en", 2))) continue;
        char path[560]; struct stat st; snprintf(path, sizeof(path), "%s/%.15s/device", l.sysfs, name);
        if (stat(path, &st)) continue;
        int owned = l.configured && l.conf.bridge && !strcmp(name, l.conf.port) && attached(name);
        snprintf(path, sizeof(path), "%s/%.15s/master", l.sysfs, name);
        int occupied = !lstat(path, &st) && !owned;
        int blocked = occupied || (!owned && (has_address(name) || default_route(name)));
        cJSON *p = cJSON_CreateObject(); cJSON_AddStringToObject(p, "name", name);
        /* No invented LAN1/LAN2 mapping: this hardware's device-config has none. */
        cJSON_AddStringToObject(p, "label", name); cJSON_AddBoolToObject(p, "blocked", blocked);
        cJSON_AddStringToObject(p, "reason", blocked ? "网口已有网络地址、外网路由或其他网桥用途" : "");
        cJSON_AddNumberToObject(p, "carrier", port_carrier(name));
        cJSON_AddBoolToObject(p, "attached", owned); cJSON_AddItemToArray(array, p); count++;
    }
    closedir(dir); return array;
}
static int port_allowed(const char *port)
{
    if (!*port) return 1;
    cJSON *choices = ports(); const cJSON *p; int allowed = 0;
    cJSON_ArrayForEach(p, choices) if (!strcmp(str(p, "name"), port) && !cJSON_IsTrue(cJSON_GetObjectItem(p, "blocked"))) allowed = 1;
    cJSON_Delete(choices); return allowed;
}
static int address_conflict(const char *cidr)
{
    if (!*cidr) return 0;
    char ip[32]; cp(ip, sizeof(ip), cidr); char *slash = strchr(ip, '/');
    if (!slash) return 1;
    *slash++ = 0; unsigned prefix = (unsigned)atoi(slash);
    if (!prefix || prefix > 32) return 1;
    struct in_addr a; if (inet_pton(AF_INET, ip, &a) != 1) return 1;
    uint32_t address = ntohl(a.s_addr), mask = UINT32_MAX << (32 - prefix);
    uint32_t wgmask = UINT32_MAX << 22, common = mask & wgmask;
    if ((address & common) == (0x64400000U & common)) return 1;
    struct ifaddrs *all = NULL; if (getifaddrs(&all)) return 1;
    int conflict = 0;
    for (struct ifaddrs *p = all; p; p = p->ifa_next) {
        if (!p->ifa_addr || !p->ifa_netmask || p->ifa_addr->sa_family != AF_INET ||
            (l.active && !strcmp(p->ifa_name, "br0"))) continue;
        uint32_t other = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
        common = mask & ntohl(((struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr);
        if ((other & common) == (address & common)) conflict = 1;
    }
    freeifaddrs(all); return conflict;
}
#include "lanbridge_native.inc"

static void read_files(void)
{
    char *native_contents = native_read(), *text, *assignment;
    int unreadable = read_optional(l.config, &text);
    int receipt_unreadable = read_optional(l.assignment, &assignment);
    l.configured = text && !lb_config_parse(text, &l.conf);
    l.invalid = unreadable || (text && !l.configured);
    l.revision[0] = 0;
    if (!unreadable && !receipt_unreadable) settings_revision(text, assignment, native_contents, l.revision);
    free(text); free(native_contents);
    l.public_key[0] = 0;
    l.key_set = !lb_identity(l.root, 0, l.public_key);
    l.trusted = !lb_trust_read(l.setup, &l.trust);
    l.available = l.trusted && l.native_valid && l.controller_open && l.service_known;
    l.signature_verified = 0;
    cJSON *package = assignment ? gw_json_parse(assignment, strlen(assignment)) : NULL;
    free(assignment);
    if (package && l.configured && l.trusted) {
        lb_config checked = l.conf;
        l.signature_verified = !lb_assignment(package, &l.trust, &checked) &&
            checked.site == l.conf.site && !strcmp(checked.address, l.conf.address) &&
            !strcmp(checked.hub_address, l.conf.hub_address) && !strcmp(checked.endpoint, l.conf.endpoint) &&
            !strcmp(checked.hub_key, l.conf.hub_key) && checked.keepalive == l.conf.keepalive;
    }
    cJSON_Delete(package);
    cJSON_Delete(l.ports); l.ports = ports();
    const lb_kernel_status *native=lb_kernel_snapshot();
    l.received=native->received; l.sent=native->sent; l.handshake=native->handshake;
    l.wireguard=native->wireguard; l.vxlan=native->vxlan; l.bridge=native->bridge;
    l.wg_index=native->wg_index; l.vx_index=native->vx_index; l.bridge_index=native->bridge_index;
    cJSON *previous = read_json(l.previous_file); l.can_restore = transaction_valid(previous); cJSON_Delete(previous);
}
/* Expose only the local fields needed to review a change; never raw config or keys. */
static cJSON *local_summary(const lb_config *c, int configured, int active, int autostart)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "configured", configured);
    cJSON_AddBoolToObject(o, "active", active); cJSON_AddBoolToObject(o, "autostart", autostart);
    cJSON_AddNumberToObject(o, "siteId", configured ? c->site : 0);
    cJSON_AddStringToObject(o, "port", configured ? c->port : "");
    cJSON_AddStringToObject(o, "addressMode", !configured ? "none" : *c->lan_address ? "static" : c->dhcp ? "dhcp" : "none");
    cJSON_AddStringToObject(o, "address", configured ? c->lan_address : "");
    return o;
}
static void publish(void)
{
    cJSON *o = cJSON_CreateObject();
    int busy = l.queued || (l.stage != IDLE && !l.background_scan) || (l.recovering && !l.failed);
    int actionable = !busy && (l.stage == IDLE || l.background_scan);
    cJSON_AddStringToObject(o, "manager", "gw-agent");
    cJSON_AddBoolToObject(o, "native", l.native_valid && l.controller_open);
    cJSON_AddBoolToObject(o, "enabled", l.native_enabled);
    cJSON_AddBoolToObject(o, "available", l.available); cJSON_AddBoolToObject(o, "configured", l.configured);
    cJSON_AddBoolToObject(o, "invalid", l.invalid); cJSON_AddBoolToObject(o, "keySet", l.key_set);
    cJSON_AddBoolToObject(o, "active", l.active); cJSON_AddBoolToObject(o, "autostart", l.autostart);
    cJSON_AddBoolToObject(o, "busy", busy);
    cJSON_AddBoolToObject(o, "refreshing", l.background_scan);
    cJSON_AddBoolToObject(o, "pending", l.pending); cJSON_AddBoolToObject(o, "canConfirm", l.pending && actionable && !l.recovering);
    cJSON_AddBoolToObject(o, "canCancel", l.pending && actionable && transaction_valid(l.transaction));
    cJSON_AddBoolToObject(o, "signatureVerified", l.signature_verified);
    cJSON_AddStringToObject(o, "phase", l.recovering ? "recovering" : busy ? "working" : l.pending ? "confirm" : l.failed ? "error" : "idle");
    cJSON_AddStringToObject(o, "message", l.message); cJSON_AddStringToObject(o, "revision", l.revision);
    cJSON_AddStringToObject(o, "actionId", l.action_id); cJSON_AddStringToObject(o, "publicKey", l.public_key);
    cJSON_AddBoolToObject(o, "serviceKnown", l.service_known);
    cJSON_AddStringToObject(o, "serviceState", l.service_known ? l.unit_state : "unknown");
    cJSON_AddStringToObject(o, "serviceResult", l.service_known ? l.unit_result : "");
    cJSON_AddNumberToObject(o, "sampledAt", (double)l.sampled);
    long long remaining = l.confirm_until > gw_now_ms() ? (l.confirm_until - gw_now_ms() + 999) / 1000 : 0;
    cJSON_AddNumberToObject(o, "remainingSec", (double)remaining);
    cJSON_AddItemToObject(o, "ports", l.ports ? cJSON_Duplicate(l.ports, 1) : cJSON_CreateArray());
    cJSON *config = cJSON_CreateObject();
    cJSON_AddStringToObject(config, "port", l.configured ? l.conf.port : "");
    cJSON_AddStringToObject(config, "addressMode", !l.configured ? "none" : *l.conf.lan_address ? "static" : l.conf.dhcp ? "dhcp" : "none");
    cJSON_AddStringToObject(config, "address", l.configured ? l.conf.lan_address : "");
    cJSON_AddNumberToObject(config, "siteId", l.configured ? l.conf.site : 0);
    cJSON_AddStringToObject(config, "tunnelAddress", l.configured ? l.conf.address : "");
    cJSON_AddStringToObject(config, "hubAddress", l.configured ? l.conf.hub_address : "");
    cJSON_AddStringToObject(config, "endpoint", l.configured ? l.conf.endpoint : "");
    cJSON_AddNumberToObject(config, "mtu", 1370); cJSON_AddNumberToObject(config, "keepalive", l.configured ? l.conf.keepalive : 0);
    cJSON_AddItemToObject(o, "config", config);
    cJSON *runtime = cJSON_CreateObject();
    /* These observations are sampled by the storage owner, not at HTTP read time. */
    cJSON_AddBoolToObject(runtime, "wireguard", l.wireguard);
    cJSON_AddBoolToObject(runtime, "vxlan", l.vxlan);
    cJSON_AddBoolToObject(runtime, "bridge", l.bridge);
    cJSON_AddNumberToObject(runtime, "lastHandshake", (double)l.handshake);
    cJSON_AddNumberToObject(runtime, "receivedBytes", (double)l.received);
    cJSON_AddNumberToObject(runtime, "sentBytes", (double)l.sent);
    cJSON_AddNumberToObject(runtime,"wireguardIndex",l.wg_index);
    cJSON_AddNumberToObject(runtime,"vxlanIndex",l.vx_index);
    cJSON_AddNumberToObject(runtime,"bridgeIndex",l.bridge_index);
    cJSON_AddItemToObject(o, "runtime", runtime);
    cJSON *probe = cJSON_CreateObject(); cJSON_AddStringToObject(probe, "target", l.probe_target);
    cJSON_AddStringToObject(probe, "kind", l.probe_kind); cJSON_AddNumberToObject(probe, "checkedAt", (double)l.probe_at);
    cJSON_AddStringToObject(probe, "result", !l.probe_at ? "untested" : l.probe_result ? "reachable" : "no-response");
    cJSON_AddItemToObject(o, "probe", probe);
    cJSON_AddStringToObject(probe, "revision", l.probe_revision);
    if (l.pending && transaction_valid(l.transaction)) {
        lb_config before = {0}; int valid = !lb_config_parse(str(l.transaction, "config"), &before);
        cJSON_AddItemToObject(o, "previous", local_summary(&before, valid,
            transaction_enabled(l.transaction),
            cJSON_IsTrue(cJSON_GetObjectItem(l.transaction, "autostart"))));
    }
    cJSON_AddBoolToObject(o, "canRestore", l.can_restore);
    atomic_store(&active_work, l.stage != IDLE || l.queued ? 1 : l.pending || l.recovering ? 2 : 0);
    pthread_mutex_lock(&report_lock); cJSON_Delete(report); report = o; pthread_mutex_unlock(&report_lock);
}
cJSON *lanbridge_snapshot(void)
{
    pthread_mutex_lock(&report_lock); cJSON *o = report ? cJSON_Duplicate(report, 1) : cJSON_CreateObject(); pthread_mutex_unlock(&report_lock);
    return o;
}
void lanbridge_refresh(void)
{
    long long now = gw_now_ms(), after = atomic_load(&refresh_after);
    if (now >= after && atomic_compare_exchange_strong(&refresh_after, &after, now + 2000))
        atomic_store(&refresh_requested, 1);
}
int lanbridge_busy(void) { return atomic_load(&active_work); }

static int parse_service(void)
{
    char *save; unsigned seen = 0; l.service_known = 0;
    l.active = 0; l.autostart = 0; l.unit_state[0] = 0; l.unit_result[0] = 0;
    for (char *line = strtok_r(l.output, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!strncmp(line, "ActiveState=", 12)) { cp(l.unit_state, sizeof(l.unit_state), line + 12); l.active = !strcmp(line + 12, "active"); seen |= 1; }
        else if (!strncmp(line, "UnitFileState=", 14)) {
            if (strcmp(line + 14, "enabled") && strcmp(line + 14, "disabled")) return -1;
            l.autostart = !strcmp(line + 14, "enabled"); seen |= 2;
        }
        else if (!strcmp(line, "LoadState=loaded")) seen |= 4;
        else if (!strncmp(line, "Result=", 7)) cp(l.unit_result, sizeof(l.unit_result), line + 7);
    }
    l.service_known = seen == 7 && (!strcmp(l.unit_state, "active") || !strcmp(l.unit_state, "inactive") || !strcmp(l.unit_state, "failed"));
    l.available = l.trusted && l.native_valid && l.controller_open && l.service_known;
    return l.service_known ? 0 : -1;
}
static void finish_scan(void)
{
    l.scan_due=gw_now_ms()+5000;
    l.stage = IDLE; l.background_scan = 0; l.sampled = (long long)time(NULL); read_files(); publish();
}
static void scan_handshake(void) { finish_scan(); }
static void auto_reconcile(void)
{
    if (l.pending || l.recovering || l.queued || !l.native_valid || !l.configured || !l.trusted ||
        !l.key_set || gw_now_ms()<l.retry_at || lb_kernel_snapshot()->error) return;
    if (l.native_enabled && l.active) {
        if (!strcmp(l.message,"现场互联暂未恢复，将自动重试")) {
            l.failed=0; l.retry_count=0; l.retry_at=0; message("");
        }
        return;
    }
    char lease[560],creation[560],sysctls[560]; snprintf(lease,sizeof(lease),"%s/gw-native-dhcp.json",l.root);
    snprintf(creation,sizeof(creation),"%s/gw-native-create.json",l.root);
    snprintf(sysctls,sizeof(sysctls),"%s/gw-native-sysctls.json",l.root);
    if (!l.native_enabled && !l.wireguard && !l.vxlan && !l.bridge &&
        access(lease,F_OK) && access(creation,F_OK) && access(sysctls,F_OK)) return;
    if (!net_guard_acquire(NET_GUARD_LANBRIDGE)) return;
    l.guarded=1; l.auto_mode=1; l.background_scan=0;
    message(l.native_enabled?"正在恢复现场互联连接":"正在停止现场互联连接");
    if (native_begin(AUTO_START,l.native_enabled?LBK_UP:LBK_DOWN)) {
        l.auto_mode=0; l.retry_at=gw_now_ms()+10000; l.failed=1;
        net_guard_release(NET_GUARD_LANBRIDGE); l.guarded=0;
    }
}
static void clear_operation(void)
{
    cJSON_Delete(l.request); l.request = NULL; cJSON_Delete(l.package); l.package = NULL;
    free(l.candidate_text); l.candidate_text = NULL;
    free(l.candidate_assignment); l.candidate_assignment = NULL; l.operation[0] = 0;
    if (!l.pending && l.guarded) { net_guard_release(NET_GUARD_LANBRIDGE); l.guarded = 0; }
}
static void operation_error(const char *text)
{
    l.failed = 1; message(text); l.stage = IDLE; l.background_scan = 0; clear_operation(); read_files(); publish();
}
static int assignment_matches(int candidate_only)
{
    const cJSON *next = cJSON_GetObjectItemCaseSensitive(l.transaction, "candidateAssignmentDigest");
    if (!next) return 1; /* Legacy records did not save the candidate receipt. */
    char *actual;
    if (read_optional(l.assignment, &actual)) return 0;
    const cJSON *old = cJSON_GetObjectItemCaseSensitive(l.transaction, "assignment");
    int matches = !candidate_only && (actual ? cJSON_IsString(old) && !strcmp(actual, old->valuestring) : cJSON_IsNull(old));
    if (!matches && actual && cJSON_IsString(next)) {
        char digest[65];
        lb_digest(actual, digest);
        matches = !strcmp(digest, next->valuestring);
    } else if (!actual && cJSON_IsNull(next)) matches = 1;
    free(actual);
    return matches;
}
static void rollback_conflict(void)
{
    operation_error("LAN Bridge 配置被其他程序修改，已保留回退记录，请本地检查");
}
static void rollback(void)
{
    char digest[65], old[65];
    if (!transaction_valid(l.transaction)) { operation_error("LAN Bridge 回退记录损坏，需要本地检查"); return; }
    l.confirm_until = 0;
    l.recovering = 1;
    if (!l.guarded && !net_guard_acquire(NET_GUARD_LANBRIDGE)) {
        l.failed = 0;
        message("正在等待其他网络配置恢复");
        return;
    }
    l.guarded = 1;
    lb_digest(str(l.transaction, "config"), old);
    if (read_revision(l.rollback_revision) || !native_unchanged(0) || !assignment_matches(0) ||
        config_digest(digest) || (strcmp(digest, old) && strcmp(digest, str(l.transaction, "candidateRevision")))) {
        rollback_conflict(); return;
    }
    if (rollback_runtime(&l.rollback_active)) {
        operation_error("LAN Bridge 无法读取系统启动状态，请重试恢复"); return;
    }
    message("正在恢复 LAN Bridge 原配置");
    if (service(RB_STOP, "stop")) operation_error("无法启动 LAN Bridge 回退，请检查网络状态");
}
static void fail_operation(const char *text)
{
    l.failed = 1; message(text);
    if (l.pending && l.transaction && !l.recovering) rollback();
    else operation_error(text);
}
static int transaction_valid(const cJSON *tx)
{
    const cJSON *conf = cJSON_GetObjectItem(tx, "config"), *assignment = cJSON_GetObjectItem(tx, "assignment");
    const cJSON *next = cJSON_GetObjectItemCaseSensitive(tx, "candidateAssignmentDigest");
    return cJSON_IsObject(tx) && (cJSON_IsNull(conf) || (cJSON_IsString(conf) && strlen(conf->valuestring) <= LB_CONFIG_MAX)) &&
        (cJSON_IsNull(assignment) || (cJSON_IsString(assignment) && strlen(assignment->valuestring) <= LB_CONFIG_MAX)) &&
        (!next || cJSON_IsNull(next) || (cJSON_IsString(next) && strlen(next->valuestring) == 64)) &&
        cJSON_IsBool(cJSON_GetObjectItem(tx, "active")) && cJSON_IsBool(cJSON_GetObjectItem(tx, "autostart")) &&
        strlen(str(tx, "actionId")) == 32 && strlen(str(tx, "candidateRevision")) == 64 &&
        cJSON_IsBool(cJSON_GetObjectItem(tx, "desiredActive")) && cJSON_IsBool(cJSON_GetObjectItem(tx, "desiredAutostart"));
}
static int snapshot_transaction(void)
{
    if (mkdir(l.root, 0700) && errno != EEXIST) return -1;
    unsigned char random[16]; if (RAND_bytes(random, sizeof(random)) != 1) return -1;
    for (unsigned i = 0; i < sizeof(random); i++) snprintf(l.action_id + i * 2, 3, "%02x", random[i]);
    char *conf = NULL, *assignment = NULL;
    if (read_optional(l.config, &conf) || read_optional(l.assignment, &assignment)) { free(conf); free(assignment); return -1; }
    cJSON *tx = cJSON_CreateObject();
    cJSON_AddItemToObject(tx, "config", conf ? cJSON_CreateString(conf) : cJSON_CreateNull());
    cJSON_AddItemToObject(tx, "assignment", assignment ? cJSON_CreateString(assignment) : cJSON_CreateNull());
    free(conf); free(assignment);
    cJSON_AddBoolToObject(tx, "active", l.active); cJSON_AddBoolToObject(tx, "autostart", l.autostart);
    cJSON_AddStringToObject(tx, "actionId", l.action_id);
    char digest[65]; lb_digest(l.candidate_text ? l.candidate_text : "", digest);
    cJSON_AddStringToObject(tx, "candidateRevision", digest);
    cJSON *receipt_digest;
    if (l.candidate_assignment) {
        lb_digest(l.candidate_assignment, digest);
        receipt_digest = cJSON_AddStringToObject(tx, "candidateAssignmentDigest", digest);
    } else receipt_digest = cJSON_AddNullToObject(tx, "candidateAssignmentDigest");
    if (!receipt_digest) { cJSON_Delete(tx); return -1; }
    cJSON_AddBoolToObject(tx, "desiredActive", l.desired_active);
    cJSON_AddBoolToObject(tx, "desiredAutostart", l.desired_autostart);
    char *native_before=NULL, *native_after=native_text(l.desired_enabled,l.desired_autostart);
    if (read_optional(l.native_file,&native_before) || !native_before || !native_after) {
        free(native_before); free(native_after); cJSON_Delete(tx); return -1;
    }
    cJSON_AddStringToObject(tx,"nativeState",native_before);
    cJSON_AddStringToObject(tx,"candidateNativeState",native_after);
    free(native_before); free(native_after);
    if (save_json(l.pending_file, tx)) { cJSON_Delete(tx); return -1; }
    cJSON_Delete(l.transaction); l.transaction = tx; l.pending = 1; return 0;
}
static int check_candidate(void)
{
    if (!strcmp(l.operation, "stop")) return 0;
    if (!l.desired_enabled && !l.desired_autostart) return 0;
    if (!l.candidate_text) return -1;
    if (lb_config_parse(l.candidate_text, &l.candidate) ||
        strcmp(l.candidate.hub_key, l.trust.hub_key)) return -1;
    if (!l.key_set || !port_allowed(l.candidate.port) ||
        (l.candidate.bridge && !*l.candidate.port)) return -1;
    if (l.candidate.bridge && address_conflict(l.candidate.lan_address)) return -1;
    if (l.desired_active && !l.active && (l.wireguard || l.vxlan || l.bridge)) return -1;
    return 0;
}
static void begin_change(void)
{
    if (!request_revision(l.request)) { operation_error("LAN Bridge 配置已变化，请重新读取后再应用"); return; }
    if (l.desired_active < 0) l.desired_active = l.native_enabled;
    if (l.desired_enabled < 0) l.desired_enabled = l.desired_active;
    if (l.desired_autostart < 0) l.desired_autostart = l.autostart;
    if (!strcmp(l.unit_state, "activating") || !strcmp(l.unit_state, "deactivating") || !l.available) {
        operation_error("LAN Bridge 原生管理尚未就绪"); return;
    }
    if (check_candidate()) { operation_error("LAN Bridge 配置或网口不可应用，请检查密钥、网口用途与地址模式"); return; }
    if (snapshot_transaction()) { operation_error("LAN Bridge 回退记录保存失败，未应用更改"); return; }
    message("正在应用 LAN Bridge 配置");
    if (service(STOP, "stop")) fail_operation("LAN Bridge 连接停止失败");
}
static void after_stop(void)
{
    /* Service stop can take time. Refuse to overwrite an intervening edit. */
    if (!request_revision(l.request)) { fail_operation("LAN Bridge 配置已变化，请重新读取后再应用"); return; }
    int bad = l.candidate_text ? setup_write_file(l.config, l.candidate_text, strlen(l.candidate_text), 0600) : remove_file(l.config);
    if (!bad) bad = l.candidate_assignment ? setup_write_file(l.assignment, l.candidate_assignment, strlen(l.candidate_assignment), 0600) : remove_file(l.assignment);
    if (bad) { fail_operation("LAN Bridge 配置保存失败"); return; }
    if (service(BOOT, l.desired_autostart ? "enable" : "disable")) fail_operation("LAN Bridge 开机启动设置失败");
}
static void complete_command(int code)
{
    int stage = l.stage; l.stage = IDLE;
    if (stage == AUTO_START) {
        l.auto_mode=0;
        if (code) {
            l.failed=1;
            unsigned delay=10U << (l.retry_count<3?l.retry_count++:3);
            l.retry_at=gw_now_ms()+(delay>60?60:delay)*1000;
            message("现场互联暂未恢复，将自动重试");
        } else { l.failed=0; l.retry_count=0; l.retry_at=0; message(""); }
        clear_operation(); l.background_scan=1;
        if (inspect_service(SCAN_SERVICE)) operation_error("无法读取现场互联运行状态");
        return;
    }
    if (stage == SCAN_SERVICE) {
        if (code || parse_service()) { l.service_known = 0; if (!l.pending) message("无法读取现场互联运行状态"); finish_scan(); return; }
        /* Clear only a recovered observation error, never an operation failure. */
        if (!strcmp(l.message, "无法读取现场互联运行状态")) { message(""); l.failed = 0; }
        scan_handshake(); auto_reconcile(); return;
    }
    if (stage == PROBE) {
        l.probe_result = !code; l.probe_at = (long long)time(NULL);
        message(code ? "检测未收到回应；不等同于远端设备离线" : "连通性检测收到回应");
        scan_handshake(); return;
    }
    if (stage == FETCH) {
        if (code) { operation_error("无法获取 LAN Bridge 配置，请检查网络或使用签名配置文件"); return; }
        while (l.used && (l.output[l.used - 1] == '\n' || l.output[l.used - 1] == '\r')) l.output[--l.used] = 0;
        char *http = strrchr(l.output, '\n'); int status = http ? atoi(http + 1) : 0;
        if (http) *http = 0;
        if (status != 200) { operation_error(status == 404 ? "设备公钥尚未在平台登记" : "平台未返回有效的 LAN Bridge 配置"); return; }
        l.package = gw_json_parse(l.output, strlen(l.output));
        if (!l.package || lb_assignment(l.package, &l.trust, &l.candidate)) { operation_error("LAN Bridge 配置签名或内容无效"); return; }
        l.candidate_text = lb_config_text(&l.candidate);
        free(l.candidate_assignment); l.candidate_assignment = cJSON_PrintUnformatted(l.package);
        if (!l.candidate_text || inspect_service(PREFLIGHT)) operation_error("无法准备 LAN Bridge 配置");
        return;
    }
    if (code) {
        fail_operation(l.recovering ? "LAN Bridge 自动回退失败，请检查网络后重试恢复" :
                       l.command_timed_out ? "LAN Bridge 网络操作超时" : "LAN Bridge 网络操作失败"); return;
    }
    if (stage == PREFLIGHT) {
        if (parse_service()) operation_error("LAN Bridge 原生管理尚未就绪");
        else { read_files(); begin_change(); }
    }
    else if (stage == STOP) after_stop();
    else if (stage == BOOT) {
        if ((l.desired_active ? service(START, "start") : inspect_service(VERIFY))) fail_operation("无法检查 LAN Bridge 应用结果");
    } else if (stage == START) {
        if (inspect_service(VERIFY)) fail_operation("无法检查 LAN Bridge 应用结果");
    } else if (stage == VERIFY) {
        if (parse_service()) { fail_operation("无法检查 LAN Bridge 应用结果"); return; }
        read_files();
        if (l.active != l.desired_active || l.autostart != l.desired_autostart) { fail_operation("LAN Bridge 运行状态与目标不一致"); return; }
        if (l.active && (!l.wireguard || !l.vxlan || (l.conf.bridge && (!l.bridge || !attached(l.conf.port))))) {
            fail_operation("LAN Bridge 接口未完整建立，正在恢复"); return;
        }
        l.confirm_until = gw_now_ms() + 120000;
        message("LAN Bridge 更改等待确认；120 秒内未保留将自动恢复"); clear_operation(); scan_handshake();
    } else if (stage == CONFIRM) {
        char digest[65];
        if (!native_unchanged(1) || !assignment_matches(1) || parse_service() ||
            config_digest(digest) || strcmp(digest, str(l.transaction, "candidateRevision")) ||
            l.active != cJSON_IsTrue(cJSON_GetObjectItem(l.transaction, "desiredActive")) ||
            l.autostart != cJSON_IsTrue(cJSON_GetObjectItem(l.transaction, "desiredAutostart")) || gw_now_ms() >= l.confirm_until) {
            fail_operation("LAN Bridge 确认条件已变化，正在恢复"); return;
        }
        if (save_json(l.previous_file, l.transaction) || remove_file(l.pending_file)) {
            fail_operation("LAN Bridge 确认保存失败"); return;
        }
        l.pending = 0; l.confirm_until = 0; l.action_id[0] = 0;
        cJSON_Delete(l.transaction); l.transaction = NULL; clear_operation();
        message("LAN Bridge 更改已保留"); scan_handshake();
    } else if (stage == RB_STOP) {
        char revision[65];
        if (read_revision(revision) || strcmp(revision, l.rollback_revision)) {
            rollback_conflict(); return;
        }
        if (restore_file(l.config, cJSON_GetObjectItem(l.transaction, "config")) ||
            restore_file(l.assignment, cJSON_GetObjectItem(l.transaction, "assignment"))) {
            operation_error("LAN Bridge 原配置恢复失败，回退记录已保留"); return;
        }
        if (service(RB_BOOT, cJSON_IsTrue(cJSON_GetObjectItem(l.transaction, "autostart")) ? "enable" : "disable"))
            operation_error("LAN Bridge 开机启动设置恢复失败");
    } else if (stage == RB_BOOT) {
        if (l.rollback_active ? service(RB_START, "start") : inspect_service(RB_VERIFY))
            operation_error("LAN Bridge 原运行状态恢复失败");
    } else if (stage == RB_START) {
        if (inspect_service(RB_VERIFY)) operation_error("无法检查 LAN Bridge 恢复结果");
    } else if (stage == RB_VERIFY) {
        if (parse_service()) { operation_error("无法检查 LAN Bridge 恢复结果"); return; }
        if (l.active != l.rollback_active ||
            l.autostart != cJSON_IsTrue(cJSON_GetObjectItem(l.transaction, "autostart")) || remove_file(l.pending_file)) {
            operation_error("LAN Bridge 原运行状态恢复失败"); return;
        }
        l.pending = 0; l.recovering = 0; l.confirm_until = 0; l.action_id[0] = 0;
        cJSON_Delete(l.transaction); l.transaction = NULL; clear_operation();
        message("已恢复 LAN Bridge 原配置和运行状态"); scan_handshake();
    }
}
static void tick(disk_job *job)
{
    (void)job;
    if (l.command) child_step();
    else if (l.queued) {
        cJSON *request = l.queued, *result = NULL; l.queued = NULL;
        /* One user action takes priority over periodic reads. Validation still
         * uses fresh files, service state and the original revision/action ID. */
        if (lanbridge_action(request, &result)) { l.failed = 1; message(str(result, "error")); }
        cJSON_Delete(request); cJSON_Delete(result);
    }
    else if (l.recovering && l.transaction && !l.failed) rollback();
    else if (l.pending && !l.recovering && l.confirm_until && gw_now_ms() >= l.confirm_until) rollback();
    else if ((!l.pending || (!l.recovering && l.confirm_until)) && atomic_exchange(&refresh_requested, 0)) {
        read_files(); l.background_scan = 1;
        if (inspect_service(SCAN_SERVICE)) operation_error("无法读取现场互联运行状态");
    }
    publish();
}
static void completed(disk_job *job) { (void)job; atomic_store(&job_pending, 0); }
static void destroyed(disk_job *job) { atomic_store(&job_pending, 0); free(job); }
long long lanbridge_step(void)
{
    if (!*l.root) return 0;
    long long now = gw_now_ms();
    if (atomic_load(&job_pending)) return now + 25;
    if (!atomic_load(&active_work) && !atomic_load(&refresh_requested)) {
        if (now<l.scan_due) return l.scan_due;
        atomic_store(&refresh_requested,1);
    }
    if (now < next_step) return next_step;
    disk_job *job = calloc(1, sizeof(*job)); if (!job) return now + 1000;
    *job = (disk_job){.deadline = now + 5000, .charge = sizeof(*job), .detached = 1,
        .run = tick, .complete = completed, .destroy = destroyed};
    atomic_store(&job_pending, 1); next_step = now + (atomic_load(&active_work) == 2 ? 1000 : 25);
    if (disk_submit(job)) destroyed(job);
    return next_step;
}
static int request_revision(const cJSON *request)
{
    char digest[65]; return !read_revision(digest) && !strcmp(str(request, "revision"), digest);
}
int lanbridge_action(const cJSON *request, cJSON **out)
{
    if (!*l.root) return failure(out, 503, "LAN Bridge 本地管理组件不可用");
    if (!cJSON_IsObject(request)) return failure(out, 400, "LAN Bridge 请求无效");
    const char *action = str(request, "action");
    if (!strcmp(action, "status") || !strcmp(action, "diagnostics")) { lanbridge_refresh(); *out = lanbridge_snapshot(); return 0; }
    if (!strcmp(action, "refresh")) { lanbridge_refresh(); *out = lanbridge_snapshot(); return 0; }
    int control = !strcmp(action, "confirm") || !strcmp(action, "cancel");
    if (!control && strcmp(action, "identity") && strcmp(action, "apply") && strcmp(action, "import") && strcmp(action, "provision") &&
        strcmp(action, "start") && strcmp(action, "stop") && strcmp(action, "restart") && strcmp(action, "restore") && strcmp(action, "check"))
        return failure(out, 400, "未知 LAN Bridge 操作");
    if (l.queued) return failure(out, 409, "LAN Bridge 有操作尚未完成，请先确认或恢复");
    if (l.background_scan) {
        if (l.recovering || (l.pending && !control)) return failure(out, 409, "LAN Bridge 有操作尚未完成，请先确认或恢复");
        if (control && (!l.pending || !transaction_valid(l.transaction) || strcmp(str(request, "actionId"), l.action_id)))
            return failure(out, 409, "LAN Bridge 操作已变化，请重新读取");
        if (!control && strcmp(action, "identity") && strcmp(action, "check") && !request_revision(request))
            return failure(out, 409, "LAN Bridge 配置已变化，请重新读取后再应用");
        l.queued = cJSON_Duplicate(request, 1);
        if (!l.queued) return failure(out, 503, "LAN Bridge 请求无效");
        message("正在处理 LAN Bridge 请求"); publish(); *out = lanbridge_snapshot(); return 0;
    }
    if (!strcmp(action, "confirm") || !strcmp(action, "cancel")) {
        if (!l.pending || l.command || !transaction_valid(l.transaction) || strcmp(str(request, "actionId"), l.action_id)) return failure(out, 409, "LAN Bridge 操作已变化，请重新读取");
        if (!strcmp(action, "cancel")) { l.failed = 0; rollback(); }
        else {
            if (l.recovering || !l.confirm_until || gw_now_ms() >= l.confirm_until) return failure(out, 409, "LAN Bridge 确认已超时");
            if (inspect_service(CONFIRM)) return failure(out, 503, "无法检查 LAN Bridge 应用结果");
            message("正在确认 LAN Bridge 更改");
        }
        publish(); *out = lanbridge_snapshot(); return 0;
    }
    if (l.command || l.pending || l.recovering) return failure(out, 409, "LAN Bridge 有操作尚未完成，请先确认或恢复");
    read_files(); l.failed = 0;
    if (!l.trusted) return failure(out, 503, "LAN Bridge 本地管理组件不可用");
    if (!strcmp(action, "identity")) {
        if ((mkdir(l.root, 0700) && errno != EEXIST) || lb_identity(l.root, 1, l.public_key)) return failure(out, 503, "LAN Bridge 设备身份生成失败，已有私钥保留");
        read_files(); message("LAN Bridge 设备身份已就绪"); publish(); *out = lanbridge_snapshot(); return 0;
    }
    if (!strcmp(action, "check")) {
        const char *target = str(request, "target");
        if (!l.configured || !l.active || (target[0] && !lb_ipv4(target))) return failure(out, 400, "请先启用 LAN Bridge 并填写有效的检测地址");
        const char *iface = *target ? "br0" : "wg0";
        if (!link_exists(iface)) return failure(out, 409, "检测所需的 LAN Bridge 接口尚未建立");
        cp(l.probe_target, sizeof(l.probe_target), *target ? target : l.conf.hub_address);
        cp(l.probe_kind, sizeof(l.probe_kind), *target ? "lan" : "hub");
        cp(l.probe_revision, sizeof(l.probe_revision), l.revision); l.probe_at = 0; l.probe_result = 0;
        if (begin_probe(iface)) return failure(out,503,"LAN Bridge 检测无法启动");
        message("正在检测 LAN Bridge 连通性"); publish(); *out = lanbridge_snapshot(); return 0;
    }
    if (!request_revision(request)) return failure(out, 409, "LAN Bridge 配置已变化，请重新读取后再应用");
    l.candidate = l.configured ? l.conf : (lb_config){.listen = 51820, .keepalive = 25};
    strcpy(l.candidate.implementation, "kernel");
    l.desired_active = l.desired_enabled = l.desired_autostart = -1;
    const cJSON *v = cJSON_GetObjectItem(request, "enabled");
    if (v && !cJSON_IsBool(v)) return failure(out, 400, "LAN Bridge 启用参数无效");
    if (v) l.desired_active = cJSON_IsTrue(v);
    v = cJSON_GetObjectItem(request, "autostart");
    if (v && !cJSON_IsBool(v)) return failure(out, 400, "LAN Bridge 开机启动参数无效");
    if (v) l.desired_autostart = cJSON_IsTrue(v);
    if (lb_config_local(&l.candidate, request)) return failure(out, 400, "LAN Bridge 本地网口或地址配置无效");
    if (!strcmp(action, "start") || !strcmp(action, "restart")) l.desired_active = 1;
    if (!strcmp(action, "stop")) l.desired_active = 0;
    if (!strcmp(action, "restore")) {
        cJSON *previous = read_json(l.previous_file);
        if (!transaction_valid(previous)) { cJSON_Delete(previous); return failure(out, 409, "没有可恢复的 LAN Bridge 配置"); }
        const cJSON *conf = cJSON_GetObjectItem(previous, "config");
        l.candidate_text = cJSON_IsString(conf) ? strdup(conf->valuestring) : NULL;
        const cJSON *assignment = cJSON_GetObjectItem(previous, "assignment");
        l.candidate_assignment = cJSON_IsString(assignment) ? strdup(assignment->valuestring) : NULL;
        l.desired_enabled = transaction_enabled(previous);
        l.desired_active = l.desired_enabled && cJSON_IsTrue(cJSON_GetObjectItem(previous, "active"));
        l.desired_autostart = cJSON_IsTrue(cJSON_GetObjectItem(previous, "autostart"));
        cJSON_Delete(previous);
    } else if (!strcmp(action, "provision")) {
        if (!l.key_set) return failure(out, 409, "请先生成 LAN Bridge 设备身份并登记公钥");
        if (!net_guard_acquire(NET_GUARD_LANBRIDGE)) return failure(out, 409, "其他网络配置尚未完成，请先确认或恢复");
        l.guarded = 1; l.request = cJSON_Duplicate(request, 1);
        cp(l.operation,sizeof(l.operation),action);
        if (begin_fetch()) { clear_operation(); return failure(out,503,"无法启动 LAN Bridge 配置获取"); }
        message("正在向平台获取 LAN Bridge 签名配置"); publish(); *out = lanbridge_snapshot(); return 0;
    } else {
        if (!strcmp(action, "import")) {
            const cJSON *package = cJSON_GetObjectItemCaseSensitive(request, "package");
            if (lb_assignment(package, &l.trust, &l.candidate)) return failure(out, 400, "LAN Bridge 配置签名或内容无效");
            l.package = cJSON_Duplicate(package, 1);
            l.candidate_assignment = cJSON_PrintUnformatted(package);
        } else {
            if (read_optional(l.assignment, &l.candidate_assignment)) return failure(out, 503, "无法读取 LAN Bridge 配置");
            if (!l.configured && strcmp(action, "stop")) { clear_operation(); return failure(out, 409, "请先获取或导入有效的 LAN Bridge 配置"); }
        }
        if (!strcmp(action, "stop")) {
            if (read_optional(l.config, &l.candidate_text)) { clear_operation(); return failure(out, 503, "无法读取 LAN Bridge 配置"); }
        } else {
            l.candidate_text = lb_config_text(&l.candidate);
            if (!l.candidate_text) { clear_operation(); return failure(out, 400, "LAN Bridge 配置内容无效"); }
        }
    }
    if (!net_guard_acquire(NET_GUARD_LANBRIDGE)) { clear_operation(); return failure(out, 409, "其他网络配置尚未完成，请先确认或恢复"); }
    l.guarded = 1; l.request = cJSON_Duplicate(request, 1);
    cp(l.operation, sizeof(l.operation), action);
    if (inspect_service(PREFLIGHT)) { clear_operation(); return failure(out, 503, "无法读取现场互联运行状态"); }
    message("正在校验 LAN Bridge 应用条件"); publish(); *out = lanbridge_snapshot(); return 0;
}
void lanbridge_init(void)
{
    if (*l.root || getenv("GW_DISABLE_LANBRIDGE")) return;
    cp(l.root, sizeof(l.root), setting("GW_LANBRIDGE_ROOT", "/etc/lanbridge"));
    snprintf(l.setup,sizeof(l.setup),"%s/trust.json",l.root);
    cp(l.sysfs, sizeof(l.sysfs), setting("GW_LANBRIDGE_SYSFS", "/sys/class/net"));
    snprintf(l.native_file,sizeof(l.native_file),"%s/gw-native.json",l.root);
    l.owner_lock=device_lock(setting("GW_LANBRIDGE_LOCK","/run/gw-agent-lanbridge.lock"));
    l.controller_open=l.owner_lock>=0 && !lb_kernel_init(l.root);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    snprintf(l.config, sizeof(l.config), "%s/gateway.conf", l.root);
    snprintf(l.assignment, sizeof(l.assignment), "%s/gw-assignment.json", l.root);
    snprintf(l.pending_file, sizeof(l.pending_file), "%s/gw-pending.json", l.root);
    snprintf(l.previous_file, sizeof(l.previous_file), "%s/gw-previous.json", l.root);
    /* Startup storage precedes HTTP. Never change an established tunnel here. */
    struct stat st;
    l.transaction = read_json(l.pending_file);
    if (l.transaction || !lstat(l.pending_file, &st)) {
        l.pending = 1; l.recovering = 1;
        l.guarded = net_guard_acquire(NET_GUARD_LANBRIDGE);
        if (!transaction_valid(l.transaction)) { l.failed = 1; message("LAN Bridge 回退记录损坏，需要本地检查"); }
        else cp(l.action_id, sizeof(l.action_id), str(l.transaction, "actionId"));
    }
    read_files(); publish(); lanbridge_refresh();
}
void lanbridge_close(void)
{
    native_cleanup_io(); lb_kernel_close(); l.controller_open=0;
    if (l.owner_lock>=0) close(l.owner_lock);
    l.owner_lock=-1; cJSON_Delete(l.native_state); l.native_state=NULL;
    clear_operation(); cJSON_Delete(l.transaction); l.transaction = NULL;
    cJSON_Delete(l.queued); l.queued = NULL;
    cJSON_Delete(l.ports); l.ports = NULL;
    pthread_mutex_lock(&report_lock); cJSON_Delete(report); report = NULL; pthread_mutex_unlock(&report_lock);
    net_guard_release(NET_GUARD_LANBRIDGE);
}
