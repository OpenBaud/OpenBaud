#include "recovery.h"
#include "disk.h"
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/random.h>
#include <sys/stat.h>

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static proxy_settings proxy;
static rescue_settings rescue;
typedef struct {
    char apn[64], user[64], pass[64];
    unsigned revision, action;
    int auth, pending, invalid, restored, confirming;
    long long deadline;
} apn_state;
static apn_state apn;
static char apn_path[512], policy_path[512], ntp_path[512], ntp_servers[1024];
static const char apn_confirmed[] = "confirmed\n";
static int rollback_busy;
static long long rollback_retry_at;
static const char *js(const cJSON *j, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static void cp(char *d, size_t n, const char *s) { snprintf(d, n, "%s", s ? s : ""); }
static int failure(cJSON **out, int code, const char *s)
{
    *out = cJSON_CreateObject();
    cJSON_AddStringToObject(*out, "error", s);
    return code;
}
static int plain(const char *s, size_t max, int spaces)
{
    if (strlen(s) >= max)
        return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < (spaces ? 32 : 33) || *p == 127)
            return 0;
    return 1;
}
char *setup_read_file(const char *path, size_t limit)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || (size_t)st.st_size > limit) {
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    size_t n = (size_t)st.st_size, used = 0;
    char *data = calloc(1, n + 1);
    if (!data) {
        close(fd);
        return NULL;
    }
    while (used < n) {
        ssize_t r = read(fd, data + used, n - used);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            int saved = r < 0 ? errno : EIO;
            free(data);
            close(fd);
            errno = saved;
            return NULL;
        }
        used += (size_t)r;
    }
    close(fd);
    return data;
}
static int sync_parent(const char *path)
{
    char dir[600];
    if (strlen(path) >= sizeof(dir))
        return -1;
    cp(dir, sizeof(dir), path);
    char *slash = strrchr(dir, '/');
    if (slash)
        *slash = 0;
    int fd = open(slash ? (*dir ? dir : "/") : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int bad = fsync(fd);
    close(fd);
    return bad ? -1 : 0;
}
static int remove_marker(const char *path)
{
    if (unlink(path) && errno != ENOENT)
        return -1;
    return sync_parent(path);
}
int setup_write_file(const char *path, const void *data, size_t length, unsigned mode)
{
    char temp[600];
    if (strlen(path) >= sizeof(temp) - sizeof(".tmp.XXXXXX"))
        return -1;
    snprintf(temp, sizeof(temp), "%s.tmp.XXXXXX", path);
    int fd = mkstemp(temp);
    if (fd < 0)
        return -1;
    int bad = fchmod(fd, (mode_t)mode);
    size_t used = 0;
    while (!bad && used < length) {
        ssize_t n = write(fd, (const char *)data + used, length - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            bad = 1;
            break;
        }
        used += (size_t)n;
    }
    if (!bad)
        bad = fsync(fd);
    if (close(fd))
        bad = 1;
    if (!bad)
        bad = rename(temp, path);
    if (bad) {
        unlink(temp);
        return -1;
    }
    return sync_parent(path);
}
static void erase(char *s)
{
    if (s) {
        explicit_bzero(s, strlen(s));
        free(s);
    }
}
static int apn_text(const char *s) { return plain(s, 64, 1) && !strpbrk(s, "\"\\"); }
static void read_apn(apn_state *out)
{
    apn_state apn = *out;
    char *data = setup_read_file(apn_path, 16384);
    apn.apn[0] = apn.user[0] = apn.pass[0] = 0;
    apn.auth = -1;
    apn.invalid = 0;
    if (!data) {
        apn.invalid = errno != ENOENT;
        apn.auth = 0;
        *out = apn;
        return;
    }
    size_t bytes = strlen(data);
    char *save = NULL;
    for (char *line = strtok_r(data, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        char *v = strchr(line, '=');
        if (!v)
            continue;
        *v++ = 0;
        if (!strcmp(line, "APN") || !strcmp(line, "USER") || !strcmp(line, "PASS")) {
            if (!apn_text(v)) {
                apn.invalid = 1;
                continue;
            }
            cp(!strcmp(line, "APN") ? apn.apn : !strcmp(line, "USER") ? apn.user : apn.pass, 64, v);
        } else if (!strcmp(line, "AUTH")) {
            if (strlen(v) == 1 && *v >= '0' && *v <= '3')
                apn.auth = *v - '0';
            else
                apn.invalid = 1;
        }
    }
    if (apn.auth < 0)
        apn.auth = apn.user[0] ? 2 : 0;
    /* strtok inserts NULs: erase the allocated bounded file in one pass. */
    *out = apn;
    explicit_bzero(data, bytes);
    free(data);
}
static void ntp_read(char ntp_servers[1024])
{
    char *data = setup_read_file(ntp_path, 65536);
    ntp_servers[0] = 0;
    if (!data)
        return;
    char *save = NULL;
    for (char *line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char cmd[32], host[256];
        if (sscanf(line, "%31s %255s", cmd, host) != 2 || (strcmp(cmd, "server") && strcmp(cmd, "pool")))
            continue;
        size_t len = strlen(ntp_servers);
        if (len + strlen(host) + 2 >= 1024)
            break;
        if (len)
            strcat(ntp_servers, ", ");
        strcat(ntp_servers, host);
    }
    free(data);
}
static enum gw_save_result policy_write(const proxy_settings *p, const rescue_settings *r, int *visible)
{
    cJSON *j = cJSON_CreateObject(), *a = cJSON_AddObjectToObject(j, "proxy"),
          *b = cJSON_AddObjectToObject(j, "rescue");
    cJSON_AddNumberToObject(a, "mode", p->mode);
    cJSON_AddNumberToObject(a, "revision", p->revision);
    cJSON_AddStringToObject(a, "server", p->server);
    cJSON_AddStringToObject(a, "username", p->username);
    cJSON_AddStringToObject(a, "password", p->password);
    cJSON_AddStringToObject(a, "noProxy", p->no_proxy);
    cJSON_AddBoolToObject(b, "enabled", r->enabled);
    cJSON_AddNumberToObject(b, "delay", r->delay);
    cJSON_AddNumberToObject(b, "revision", r->revision);
    cJSON_AddStringToObject(b, "profile", r->profile);
    char *data = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    enum gw_save_result rc = gw_save_private(policy_path, data, visible);
    erase(data);
    return rc;
}
static int proxy_valid(const char *url)
{
    const char *p = !strncmp(url, "http://", 7)       ? url + 7
                    : !strncmp(url, "https://", 8)    ? url + 8
                    : !strncmp(url, "socks5h://", 10) ? url + 10
                                                      : NULL;
    return p && *p && plain(url, 512, 0) && !strpbrk(p, "/@?#\\\"");
}
static int restore_apn(const char *backup)
{
    char *data = setup_read_file(backup, 16384);
    int failed = !data || setup_write_file(apn_path, data, strlen(data), 0600);
    erase(data);
    return failed;
}
void recovery_init(void)
{
    const char *p = getenv("GW_RECOVERY_PATH"), *base = getenv("GW_SETTINGS_PATH");
    if (p)
        cp(policy_path, sizeof(policy_path), p);
    else if (base)
        snprintf(policy_path, sizeof(policy_path), "%s.recovery", base);
    else
        cp(policy_path, sizeof(policy_path), "/usr/local/gw-agent/recovery.json");
    cp(apn_path, sizeof(apn_path),
       getenv("GW_RNDIS_CONFIG") ? getenv("GW_RNDIS_CONFIG") : "/etc/rndis_config.ini");
    cp(ntp_path, sizeof(ntp_path), getenv("GW_NTP_CONFIG") ? getenv("GW_NTP_CONFIG") : "/etc/ntp.conf");
    char marker[560], prev[560];
    snprintf(marker, sizeof(marker), "%s.gw-pending", apn_path);
    snprintf(prev, sizeof(prev), "%s.gw-prev", apn_path);
    char *data = setup_read_file(marker, 128);
    if (data && !strcmp(data, apn_confirmed)) {
        if (sync_parent(marker)) {
            apn.pending = apn.confirming = 1;
            apn.action = 1;
            apn.deadline = gw_now_ms();
        } else {
            (void)remove_marker(marker);
        }
    } else if (data || errno != ENOENT) {
        unsigned action = 1;
        if (data && isdigit((unsigned char)*data)) {
            char *end;
            errno = 0;
            unsigned long id = strtoul(data, &end, 10);
            if (!errno && id > 0 && id <= UINT_MAX && (!*end || (*end == '\n' && !end[1])))
                action = (unsigned)id;
        }
        int restored = data && !restore_apn(prev);
        if (!restored || remove_marker(marker)) {
            apn.pending = 1;
            apn.restored = restored;
            apn.action = action;
            apn.deadline = gw_now_ms();
        }
    }
    free(data);
    read_apn(&apn);
    ntp_read(ntp_servers);
    memset(&proxy, 0, sizeof(proxy));
    memset(&rescue, 0, sizeof(rescue));
    rescue.delay = 90;
    cp(proxy.no_proxy, sizeof(proxy.no_proxy), "localhost,127.0.0.1,::1");
    data = setup_read_file(policy_path, 16384);
    if (data) {
        cJSON *j = gw_json_parse(data, strlen(data)), *a = cJSON_GetObjectItem(j, "proxy"),
              *b = cJSON_GetObjectItem(j, "rescue");
        const cJSON *mode_value = cJSON_GetObjectItem(a, "mode");
        int mode = cJSON_IsNumber(mode_value) ? mode_value->valueint : 0;
        if (mode >= 0 && mode <= 2 && (mode != 2 || proxy_valid(js(a, "server")))) {
            proxy.mode = mode;
            cp(proxy.server, sizeof(proxy.server), js(a, "server"));
            cp(proxy.username, sizeof(proxy.username), js(a, "username"));
            cp(proxy.password, sizeof(proxy.password), js(a, "password"));
            cp(proxy.no_proxy, sizeof(proxy.no_proxy), js(a, "noProxy"));
            const cJSON *v = cJSON_GetObjectItem(a, "revision");
            if (cJSON_IsNumber(v) && v->valuedouble > 0 && v->valuedouble < 2147483647)
                proxy.revision = (unsigned)v->valuedouble;
        }
        const cJSON *v = cJSON_GetObjectItem(b, "delay");
        if (cJSON_IsNumber(v) && v->valueint >= 30 && v->valueint <= 600)
            rescue.delay = v->valueint;
        cp(rescue.profile, sizeof(rescue.profile), js(b, "profile"));
        rescue.enabled = cJSON_IsTrue(cJSON_GetObjectItem(b, "enabled"));
        v = cJSON_GetObjectItem(b, "revision");
        if (cJSON_IsNumber(v) && v->valuedouble > 0 && v->valuedouble < 2147483647)
            rescue.revision = (unsigned)v->valuedouble;
        cJSON_Delete(j);
        erase(data);
    }
}
void proxy_copy(proxy_settings *out)
{
    pthread_mutex_lock(&lk);
    *out = proxy;
    pthread_mutex_unlock(&lk);
}
void rescue_copy(rescue_settings *out)
{
    pthread_mutex_lock(&lk);
    *out = rescue;
    pthread_mutex_unlock(&lk);
}
static void encoded(const char *s, char *d, size_t size)
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p && n + 4 < size; p++) {
        if (isalnum(*p) || strchr("-._~", *p))
            d[n++] = (char)*p;
        else {
            snprintf(d + n, size - n, "%%%02X", *p);
            n += 3;
        }
    }
    d[n] = 0;
}
void proxy_url(const proxy_settings *p, char *out, size_t size)
{
    if (p->mode != 2) {
        out[0] = 0;
        return;
    }
    const char *host = strstr(p->server, "://");
    if (!p->username[0] || !host) {
        cp(out, size, p->server);
        return;
    }
    char user[384], pass[768];
    encoded(p->username, user, sizeof(user));
    encoded(p->password, pass, sizeof(pass));
    snprintf(out, size, "%.*s://%s:%s@%s", (int)(host - p->server), p->server, user, pass, host + 3);
    explicit_bzero(pass, sizeof(pass));
}
cJSON *recovery_snapshot(void)
{
    pthread_mutex_lock(&lk);
    cJSON *j = cJSON_CreateObject(), *a = cJSON_AddObjectToObject(j, "apn"),
          *p = cJSON_AddObjectToObject(j, "proxy"), *r = cJSON_AddObjectToObject(j, "rescue"),
          *t = cJSON_AddObjectToObject(j, "ntp");
    cJSON_AddStringToObject(a, "apn", apn.apn);
    cJSON_AddStringToObject(a, "username", apn.user);
    cJSON_AddBoolToObject(a, "passwordSet", !!apn.pass[0]);
    cJSON_AddNumberToObject(a, "auth", apn.auth);
    cJSON_AddBoolToObject(a, "invalid", apn.invalid);
    cJSON_AddBoolToObject(a, "managerAvailable", g_modem_reload != NULL);
    cJSON_AddNumberToObject(a, "revision", apn.revision);
    cJSON_AddBoolToObject(a, "pending", apn.pending);
    cJSON_AddBoolToObject(a, "confirming", apn.confirming);
    cJSON_AddNumberToObject(a, "actionId", apn.action);
    cJSON_AddNumberToObject(a, "remainingSec",
                            apn.pending && apn.deadline > gw_now_ms() ? (apn.deadline - gw_now_ms() + 999) / 1000
                                                                      : 0);
    cJSON_AddStringToObject(p, "mode", proxy.mode == 2 ? "manual" : proxy.mode == 1 ? "direct" : "inherit");
    cJSON_AddStringToObject(p, "server", proxy.server);
    cJSON_AddStringToObject(p, "username", proxy.username);
    cJSON_AddStringToObject(p, "noProxy", proxy.no_proxy);
    cJSON_AddBoolToObject(p, "passwordSet", !!proxy.password[0]);
    cJSON_AddNumberToObject(p, "revision", proxy.revision);
    cJSON_AddBoolToObject(r, "enabled", rescue.enabled);
    cJSON_AddStringToObject(r, "profile", rescue.profile);
    cJSON_AddNumberToObject(r, "delay", rescue.delay);
    cJSON_AddNumberToObject(r, "revision", rescue.revision);
    cJSON_AddStringToObject(t, "servers", ntp_servers);
    pthread_mutex_unlock(&lk);
    return j;
}
static int save_apn(const char *action, const cJSON *j, cJSON **out, int *reload_modem)
{
    char marker[560], prev[560];
    snprintf(marker, sizeof(marker), "%s.gw-pending", apn_path);
    snprintf(prev, sizeof(prev), "%s.gw-prev", apn_path);
    if (!strcmp(action, "apn/apply")) {
        const char *a = js(j, "apn"), *u = js(j, "username"), *p = js(j, "password");
        const cJSON *v = cJSON_GetObjectItem(j, "auth"), *rev = cJSON_GetObjectItem(j, "revision");
        if (apn.pending)
            return failure(out, 409, "请先确认或恢复上一次 APN 配置");
        if (!cJSON_IsNumber(rev) || rev->valuedouble != apn.revision)
            return failure(out, 409, "APN 配置已变更，请重新读取");
        if (!apn_text(a) || !apn_text(u) || !apn_text(p) || !cJSON_IsNumber(v) || v->valueint < 0 ||
            v->valueint > 3 || v->valuedouble != v->valueint)
            return failure(out, 400, "APN、账号和密码最多 63 字节，不能包含引号、反斜杠或控制字符");
        if (!*p && !cJSON_IsTrue(cJSON_GetObjectItem(j, "clearPassword")) && apn.pass[0]) {
            if (strcmp(a, apn.apn) || strcmp(u, apn.user))
                return failure(out, 400, "更换 APN 或账号时请重新填写密码，或明确清除密码");
            p = apn.pass;
        }
        char text[300];
        snprintf(text, sizeof(text), "APN=%s\nUSER=%s\nPASS=%s\nAUTH=%d\n", a, u, p, v->valueint);
        char *old = setup_read_file(apn_path, 16384);
        if (!old && errno == ENOENT)
            old = strdup("");
        unsigned id = 0;
        int bad = getrandom(&id, sizeof(id), 0) != sizeof(id) || !old;
        if (!bad)
            bad = setup_write_file(prev, old, strlen(old), 0600);
        erase(old);
        if (bad) {
            explicit_bzero(text, sizeof(text));
            return failure(out, 507, "无法备份原 APN，未应用新配置");
        }
        if (!id)
            id = 1;
        char mark[32];
        snprintf(mark, sizeof(mark), "%u\n", id);
        if (!bad)
            bad = setup_write_file(marker, mark, strlen(mark), 0600);
        if (!bad)
            bad = setup_write_file(apn_path, text, strlen(text), 0600);
        explicit_bzero(text, sizeof(text));
        /* A rename may have succeeded even when directory fsync failed. Keep
         * the transaction pending so retries cannot overwrite its backup. */
        apn_state next = apn;
        read_apn(&next);
        pthread_mutex_lock(&lk);
        apn = next;
        apn.revision++;
        apn.action = id;
        apn.pending = 1;
        apn.restored = 0;
        apn.deadline = gw_now_ms() + (bad ? 0 : 120000);
        pthread_mutex_unlock(&lk);
        if (bad)
            return failure(out, 507, "APN 写入未完成，已安排恢复原配置；请检查存储");
        *reload_modem = 1;
    } else {
        const cJSON *id = cJSON_GetObjectItem(j, "actionId");
        if (!apn.pending || !cJSON_IsNumber(id) || id->valuedouble != apn.action)
            return failure(out, 409, "APN 操作已结束，请重新读取");
        if (!strcmp(action, "apn/confirm")) {
            if (apn.confirming) {
                if (sync_parent(marker))
                    return failure(out, 503, "正在核对 APN 确认结果，请检查设备存储。");
            } else {
                if (gw_now_ms() >= apn.deadline)
                    return failure(out, 409, "确认已超时，正在恢复原 APN");
                int visible;
                enum gw_save_result saved = gw_save_private(marker, apn_confirmed, &visible);
                if (saved == GW_SAVE_UNCERTAIN) {
                    pthread_mutex_lock(&lk);
                    apn.confirming = visible;
                    apn.deadline = gw_now_ms();
                    pthread_mutex_unlock(&lk);
                    return failure(out, 503, "正在核对 APN 确认结果，请检查设备存储。");
                }
                if (saved != GW_SAVED)
                    return failure(out, 507, "无法确认 APN，请检查存储权限");
            }
            /* The confirmed decision is durable. An interrupted cleanup replays it. */
            (void)remove_marker(marker);
        } else if (!strcmp(action, "apn/cancel")) {
            if (!apn.restored && !apn.confirming) {
                /* An unreadable receipt at startup could contain a durable commit.
                 * Wait until it can be read before overwriting the live APN. */
                char *record = setup_read_file(marker, 128);
                if (!record && errno != ENOENT)
                    return failure(out, 507, "无法读取 APN 恢复记录，请检查设备存储。");
                if (record && !strcmp(record, apn_confirmed)) {
                    pthread_mutex_lock(&lk);
                    apn.confirming = 1;
                    apn.deadline = gw_now_ms();
                    pthread_mutex_unlock(&lk);
                }
                free(record);
            }
            if (apn.confirming)
                return failure(out, 409, "正在核对 APN 确认结果，请检查设备存储。");
            if (!apn.restored) {
                pthread_mutex_lock(&lk);
                apn.deadline = gw_now_ms();
                pthread_mutex_unlock(&lk);
                if (restore_apn(prev))
                    return failure(out, 507, "原 APN 恢复失败，保留备份以便重试");
                apn_state next = apn;
                read_apn(&next);
                next.restored = 1;
                pthread_mutex_lock(&lk);
                apn = next;
                pthread_mutex_unlock(&lk);
                *reload_modem = 1;
            }
            if (remove_marker(marker))
                return failure(out, 507, "原 APN 已恢复，但恢复标记未落盘，请重试");
        } else
            return failure(out, 404, "未知 APN 操作");
        apn_state next = apn;
        read_apn(&next);
        pthread_mutex_lock(&lk);
        apn = next;
        apn.pending = 0;
        apn.confirming = 0;
        apn.restored = 0;
        apn.deadline = 0;
        apn.revision++;
        pthread_mutex_unlock(&lk);
    }
    *out = recovery_snapshot();
    return 0;
}
static int save_failure(cJSON **out, enum gw_save_result result)
{
    return failure(out, 507, result == GW_SAVE_RESTORED ? "配置未能持久化，已恢复保存前的配置" :
                   result == GW_SAVE_UNCERTAIN ? "配置持久化结果不确定，请检查存储并重新读取当前配置" :
                   "配置写入失败，请检查设备存储空间和权限");
}

int recovery_save(const char *action, const cJSON *req, cJSON **out, int *reload_modem, int *visible_change)
{
    *reload_modem = 0;
    if (visible_change)
        *visible_change = 0;
    if (!strncmp(action, "apn/", 4))
        return save_apn(action, req, out, reload_modem);
    proxy_settings p;
    rescue_settings r;
    proxy_copy(&p);
    rescue_copy(&r);
    int error = 0;
    if (!strcmp(action, "proxy")) {
        const cJSON *v = cJSON_GetObjectItem(req, "revision");
        const char *mode = js(req, "mode"), *url = js(req, "server"), *user = js(req, "username"),
                   *pass = js(req, "password"), *no = js(req, "noProxy");
        if (!cJSON_IsNumber(v) || v->valuedouble != p.revision)
            error = failure(out, 409, "代理配置已更新，请重新读取");
        else if ((strcmp(mode, "inherit") && strcmp(mode, "direct") && strcmp(mode, "manual")) ||
                 ((!strcmp(mode, "manual") || *url) && !proxy_valid(url)) || !plain(user, sizeof(p.username), 1) ||
                 !plain(pass, sizeof(p.password), 1) || !plain(no, sizeof(p.no_proxy), 0))
            error = failure(out, 400, "代理地址需为 HTTP、HTTPS 或 socks5h 地址；账号和密码请分开填写");
        else if (!*pass && !cJSON_IsTrue(cJSON_GetObjectItem(req, "clearPassword")) && p.password[0] &&
                 (strcmp(url, p.server) || strcmp(user, p.username)))
            error = failure(out, 400, "更换代理地址或账号时请重新输入密码，或明确清除密码");
        if (!error) {
            p.mode = !strcmp(mode, "manual") ? 2 : !strcmp(mode, "direct") ? 1 : 0;
            cp(p.server, sizeof(p.server), url);
            cp(p.username, sizeof(p.username), user);
            cp(p.no_proxy, sizeof(p.no_proxy), no);
            if (*pass)
                cp(p.password, sizeof(p.password), pass);
            else if (cJSON_IsTrue(cJSON_GetObjectItem(req, "clearPassword")))
                p.password[0] = 0;
            p.revision++;
        }
    } else if (!strcmp(action, "rescue")) {
        const cJSON *v = cJSON_GetObjectItem(req, "revision"), *d = cJSON_GetObjectItem(req, "delay");
        const char *profile = js(req, "profile");
        if (!cJSON_IsNumber(v) || v->valuedouble != r.revision)
            error = failure(out, 409, "救援热点配置已更新，请重新读取");
        else if (!plain(profile, sizeof(r.profile), 0) || !cJSON_IsNumber(d) || d->valuedouble != d->valueint ||
                 d->valueint < 30 || d->valueint > 600)
            error = failure(out, 400, "请选择设备已有的加密热点；断网等待时间为 30–600 秒");
        else {
            r.enabled = cJSON_IsTrue(cJSON_GetObjectItem(req, "enabled"));
            r.delay = d->valueint;
            cp(r.profile, sizeof(r.profile), profile);
            r.revision++;
        }
    } else if (!strcmp(action, "ntp")) {
        const char *servers = js(req, "servers");
        if (!*servers || strlen(servers) >= 1024)
            return failure(out, 400, "请填写 1–8 个 NTP 服务器");
        char hosts[1024];
        cp(hosts, sizeof(hosts), servers);
        char added[1400] = "", *save = NULL;
        int count = 0;
        for (char *h = strtok_r(hosts, ", \t\r\n", &save); h; h = strtok_r(NULL, ", \t\r\n", &save)) {
            if (++count > 8 || strlen(h) > 253 ||
                strspn(h, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:") != strlen(h) ||
                *h == '-')
                return failure(out, 400, "NTP 服务器须为域名或 IP 地址，最多 8 个");
            size_t n = strlen(added);
            if (n + strlen(h) + 16 >= sizeof(added))
                return failure(out, 400, "NTP 服务器列表过长");
            snprintf(added + n, sizeof(added) - n, "server %s iburst\n", h);
        }
        if (!count)
            return failure(out, 400, "请填写 NTP 服务器");
        char *old = setup_read_file(ntp_path, 65536);
        if (!old)
            return failure(out, 503, "未找到受支持的 ntpd 配置文件");
        size_t capacity = strlen(old) + strlen(added) + 128;
        char *next = calloc(1, capacity);
        if (!next) {
            free(old);
            return failure(out, 503, "内存不足");
        }
        char prev[560];
        snprintf(prev, sizeof(prev), "%s.gw-prev", ntp_path);
        int bad = setup_write_file(prev, old, strlen(old), 0600);
        char *ptr = old;
        while (*ptr) {
            char *end = strchr(ptr, '\n');
            size_t len = end ? (size_t)(end - ptr) + 1 : strlen(ptr);
            char word[16] = "";
            sscanf(ptr, "%15s", word);
            if (strcmp(word, "pool") && strcmp(word, "server"))
                strncat(next, ptr, len);
            ptr += len;
        }
        strcat(next, "\n# gw-agent time settings\n");
        strcat(next, added);
        int visible = 0;
        enum gw_save_result saved = bad ? GW_SAVE_FAILED : gw_save_text(ntp_path, next, 0644, &visible);
        free(old);
        free(next);
        if (bad)
            return failure(out, 507, "无法备份原 NTP 配置，未替换配置");
        if (visible) {
            char fresh[1024];
            ntp_read(fresh);
            pthread_mutex_lock(&lk);
            cp(ntp_servers, sizeof(ntp_servers), fresh);
            pthread_mutex_unlock(&lk);
        }
        if (visible_change)
            *visible_change = visible;
        if (saved != GW_SAVED)
            return save_failure(out, saved);
        *out = recovery_snapshot();
        return 0;
    } else
        error = failure(out, 404, "未知恢复设置");
    if (!error) {
        int visible = 0;
        enum gw_save_result saved = policy_write(&p, &r, &visible);
        if (visible) {
            pthread_mutex_lock(&lk);
            proxy = p;
            rescue = r;
            pthread_mutex_unlock(&lk);
        }
        if (visible_change)
            *visible_change = visible;
        if (saved == GW_SAVED)
            *out = recovery_snapshot();
        else
            error = save_failure(out, saved);
    }
    explicit_bzero(&p, sizeof(p));
    return error;
}
typedef struct {
    disk_job job;
    unsigned action;
    int reload_modem, confirming;
} apn_rollback;
static void rollback_run(disk_job *job)
{
    apn_rollback *rollback = (apn_rollback *)job;
    cJSON *q = cJSON_CreateObject(), *out = NULL;
    cJSON_AddNumberToObject(q, "actionId", rollback->action);
    job->error = recovery_save(rollback->confirming ? "apn/confirm" : "apn/cancel",
                               q, &out, &rollback->reload_modem, NULL);
    cJSON_Delete(q);
    cJSON_Delete(out);
}
static void rollback_done(disk_job *job)
{
    if (((apn_rollback *)job)->reload_modem && g_modem_reload)
        g_modem_reload();
}
static void rollback_destroy(disk_job *job)
{
    rollback_busy = 0;
    free(job);
}
long long recovery_step(void)
{
    pthread_mutex_lock(&lk);
    int pending = apn.pending;
    int confirming = apn.confirming;
    long long due = apn.deadline;
    unsigned action = apn.action;
    pthread_mutex_unlock(&lk);
    long long now = gw_now_ms();
    if (due < rollback_retry_at) due = rollback_retry_at;
    if (pending && now >= due && !rollback_busy) {
        rollback_retry_at = now + 1000;
        apn_rollback *rollback = calloc(1, sizeof(*rollback));
        if (rollback) {
            rollback->action = action;
            rollback->confirming = confirming;
            rollback->job = (disk_job){.detached = 1,
                                       .deadline = now + 30000,
                                       .charge = sizeof(*rollback),
                                       .run = rollback_run,
                                       .complete = rollback_done,
                                       .destroy = rollback_destroy};
            if (disk_submit(&rollback->job))
                free(rollback);
            else
                rollback_busy = 1;
        }
        return rollback_retry_at;
    }
    return pending ? (due > now ? due : now + 1000) : 0;
}
