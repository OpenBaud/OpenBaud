/* Gateway apps (docs/95). Storage-owner module: registry, baseline and the check for unregistered programs,
 * read-only credentials, service control, delete and export. Only token_match runs on the HTTP owner. */
#include "apps.h"
#include "disk.h"
#include "uploads.h"
#include "file_delivery.h"
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <zlib.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <strings.h>
#include <ctype.h>
#include <stdarg.h>

#define SCAN_PERIOD_MS (10LL * 60 * 1000)
#define SCAN_AFTER_TURN_MS 30000
#define CMD_TIMEOUT_MS 10000
#define LISTENERS_MAX 256
#define FOUND_MAX 64
#define IGNORED_MAX 256
#define LIST_FILES_MAX 500
#define PREVIEW_MAX (256u * 1024u)
#define LOG_MAX (64u * 1024u)
#define TOKEN_SCAN_FILE_MAX (4u * 1024u * 1024u)

static struct {
    int on;
    char home[256], units[256], proc[128], crond[256], crontab[256], systemctl[256], journalctl[256];
    char roots[512], user_roots[512], system_units[512], useradd[256], userdel[256], chown[256];
    cJSON *registry, *baseline, *ignored, *found, *stats, *embed;
    long long next_scan;
} A;
static pthread_mutex_t token_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char tokens[2 * APPS_MAX][32];
static int token_count;
static void isolation_reconcile(void);
static int isolation_refresh_credential(const cJSON *app);

/* ── small helpers ── */
static const cJSON *field(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
static const char *js(const cJSON *o, const char *k)
{
    const cJSON *v = field(o, k);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}
static int fail(cJSON **out, int status, const char *message)
{
    cJSON_Delete(*out);
    *out = cJSON_CreateObject();
    cJSON_AddStringToObject(*out, "error", message);
    return status;
}
static void setting(char *dst, size_t size, const char *env, const char *fallback)
{
    const char *v = getenv(env);
    snprintf(dst, size, "%s", v && *v ? v : fallback);
}
static void hex(const unsigned char *bytes, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) snprintf(out + i * 2, 3, "%02x", bytes[i]);
}
static int unhex(const char *s, unsigned char *out, size_t n)
{
    if (strlen(s) != n * 2) return -1;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(s + i * 2, "%2x", &v) != 1) return -1;
        out[i] = (unsigned char)v;
    }
    return 0;
}
static int sha256(const void *data, size_t n, unsigned char out[32])
{
    unsigned length = 0;
    return EVP_Digest(data, n, out, &length, EVP_sha256(), NULL) == 1 && length == 32 ? 0 : -1;
}
static int random_hex(char *out, size_t bytes)
{
    unsigned char b[32];
    if (bytes > sizeof(b) || getrandom(b, bytes, 0) != (ssize_t)bytes) return -1;
    hex(b, bytes, out);
    explicit_bzero(b, sizeof(b));
    return 0;
}
static int ends_with(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}
/* Absolute, normalized, printable, no trailing slash. */
static int clean_path(const char *p)
{
    size_t n = strlen(p);
    if (n < 2 || n >= 240 || p[0] != '/' || p[n - 1] == '/') return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)p[i] < 0x20 || p[i] == 0x7f) return 0;
    if (strstr(p, "//") || strstr(p, "/./") || strstr(p, "/../") || ends_with(p, "/.") || ends_with(p, "/..")) return 0;
    return 1;
}
static int clean_relative(const char *p)
{
    size_t n = strlen(p);
    if (!n || n >= 200 || p[0] == '/' || p[n - 1] == '/') return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)p[i] < 0x20 || p[i] == 0x7f) return 0;
    char buf[200];
    snprintf(buf, sizeof(buf), "%s", p);
    char *save = NULL;
    for (char *s = strtok_r(buf, "/", &save); s; s = strtok_r(NULL, "/", &save))
        if (!strcmp(s, ".") || !strcmp(s, "..")) return 0;
    return !strstr(p, "//");
}
static int inside(const char *path, const char *root)
{
    size_t n = strlen(root);
    if (!n) return 0;
    if (n == 1 && root[0] == '/') return path[0] == '/' && path[1];
    return !strncmp(path, root, n) && path[n] == '/';
}
static int at_or_inside(const char *path, const char *root) { return !strcmp(path, root) || inside(path, root); }
static int inside_list(const char *path, const char *list, int strictly)
{
    char buf[512], *save = NULL;
    snprintf(buf, sizeof(buf), "%s", list);
    for (char *s = strtok_r(buf, ":", &save); s; s = strtok_r(NULL, ":", &save))
        if (strictly ? inside(path, s) : at_or_inside(path, s)) return 1;
    return 0;
}
static char *slurp(const char *path, size_t max, size_t *size)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    if (fd < 0) return NULL;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || (size_t)st.st_size > max) { close(fd); return NULL; }
    char *data = malloc((size_t)st.st_size + 1);
    size_t used = 0;
    while (data && used < (size_t)st.st_size) {
        ssize_t n = read(fd, data + used, (size_t)st.st_size - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(fd);
    if (!data || used != (size_t)st.st_size) { free(data); return NULL; }
    data[used] = 0;
    if (size) *size = used;
    return data;
}
/* /proc files report size 0; read them by chunks. */
static size_t read_small(const char *path, char *out, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    size_t used = 0;
    if (fd < 0) { out[0] = 0; return 0; }
    while (used + 1 < cap) {
        ssize_t n = read(fd, out + used, cap - 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(fd);
    out[used] = 0;
    return used;
}
static int sync_parent_dir(const char *path)
{
    char dir[PATH_MAX];
    if (snprintf(dir, sizeof(dir), "%s", path) >= (int)sizeof(dir)) return -1;
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    const char *parent = slash ? (*dir ? dir : "/") : ".";
    int fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}
static int write_file(const char *path, const void *data, size_t size, mode_t mode)
{
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) return -1;
    (void)unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, (const char *)data + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += (size_t)n;
    }
    int bad = done != size || fsync(fd);
    if (close(fd)) bad = 1;
    if (bad || rename(tmp, path)) { (void)unlink(tmp); return -1; }
    return sync_parent_dir(path);
}
static cJSON *load(const char *name)
{
    char path[300];
    snprintf(path, sizeof(path), "%s/%s", A.home, name);
    size_t n = 0;
    char *data = slurp(path, 4u * 1024u * 1024u, &n);
    cJSON *o = data ? gw_json_parse(data, n) : NULL;
    free(data);
    if (o && !cJSON_IsObject(o)) { cJSON_Delete(o); o = NULL; }
    return o;
}
static int save(const char *name, const cJSON *o)
{
    char path[300], *json = cJSON_PrintUnformatted(o);
    if (!json) return -1;
    snprintf(path, sizeof(path), "%s/%s", A.home, name);
    int visible;
    enum gw_save_result r = gw_save_private(path, json, &visible);
    free(json);
    return r == GW_SAVED ? 0 : -1;
}
static cJSON *apps_array(void) { return cJSON_GetObjectItemCaseSensitive(A.registry, "apps"); }
static cJSON *app_find(const char *id)
{
    cJSON *app;
    cJSON_ArrayForEach(app, apps_array()) if (!strcmp(js(app, "id"), id)) return app;
    return NULL;
}
/* Isolation (docs/96 §3): one system user per app, named after the app id. */
static int isolated(const cJSON *app) { return cJSON_IsTrue(field(field(app, "isolation"), "on")); }
/* gwa-<first 8 digits of the id>; 16 digits when another app has that name already (docs/97 item 16). */
static void isolation_user(const cJSON *app, char *out, size_t size)
{
    const char *kept = js(field(app, "isolation"), "user");
    if (kept[0]) { snprintf(out, size, "%s", kept); return; }
    snprintf(out, size, "gwa-%.8s", js(app, "id"));
    const cJSON *other;
    cJSON_ArrayForEach(other, apps_array())
        if (other != app && !strcmp(js(field(other, "isolation"), "user"), out)) { snprintf(out, size, "gwa-%.16s", js(app, "id")); return; }
}
static int str_in(const cJSON *array, const char *s)
{
    const cJSON *v;
    cJSON_ArrayForEach(v, array) if (cJSON_IsString(v) && !strcmp(v->valuestring, s)) return 1;
    return 0;
}

/* ── credentials ── */
static void publish_tokens(void)
{
    pthread_mutex_lock(&token_lock);
    token_count = 0;
    const cJSON *app;
    cJSON_ArrayForEach(app, apps_array()) {
        if (token_count + 2 > (int)(sizeof(tokens) / sizeof(*tokens))) break;
        if (!unhex(js(app, "tokenSha256"), tokens[token_count], 32)) token_count++;
        const cJSON *pending = field(app, "credentialPending");
        if (pending && !unhex(js(pending, "previous"), tokens[token_count], 32)) token_count++;
    }
    pthread_mutex_unlock(&token_lock);
}
/* Used by authentication and the archive scanner. A hash error must deny both. */
static int app_token_lookup(const char *value, size_t length)
{
    if (length != APP_TOKEN_LEN || strncmp(value, APP_TOKEN_PREFIX, 4)) return 0;
    unsigned char digest[32];
    if (sha256(value, length, digest)) return -1;
    int found = 0;
    pthread_mutex_lock(&token_lock);
    for (int i = 0; i < token_count; i++) found |= !CRYPTO_memcmp(digest, tokens[i], 32);
    pthread_mutex_unlock(&token_lock);
    return found;
}
static int token_match(const char *value, size_t length)
{
    return app_token_lookup(value, length) == 1;
}
static void credential_path(const char *id, char *out, size_t size) { snprintf(out, size, "%s/%s/credential.env", A.home, id); }
/* New token: written to <home>/<id>/credential.env (0600), only its digest kept in the registry. */
static int issue_credential(cJSON *app, const char *staged)
{
    char dir[300], path[320], token[APP_TOKEN_LEN + 1], body[400];
    snprintf(dir, sizeof(dir), "%s/%s", A.home, js(app, "id"));
    if (mkdir(dir, 0700) && errno != EEXIST) return -1;
    memcpy(token, APP_TOKEN_PREFIX, 4);
    if (random_hex(token + 4, 32)) return -1;
    token[APP_TOKEN_LEN] = 0;
    int n = snprintf(body, sizeof(body), "# Read-only gateway credential for this app (docs/95). Do not copy it elsewhere.\n"
                     "GW_TOKEN=%s\nGW_AGENT_URL=http://127.0.0.1:%d\nGW_PLUGIN_URL=http://127.0.0.1:%d/api/plugins\n",
                     token, g_port, g_port);
    if (staged) snprintf(path, sizeof(path), "%s", staged);
    else credential_path(js(app, "id"), path, sizeof(path));
    unsigned char digest[32];
    char digest_hex[65];
    int bad = n <= 0 || (size_t)n >= sizeof(body) || sha256(token, APP_TOKEN_LEN, digest) || write_file(path, body, (size_t)n, 0600);
    explicit_bzero(token, sizeof(token));
    explicit_bzero(body, sizeof(body));
    if (bad) return -1;
    hex(digest, 32, digest_hex);
    cJSON_DeleteItemFromObjectCaseSensitive(app, "tokenSha256");
    cJSON_DeleteItemFromObjectCaseSensitive(app, "tokenCreatedAt");
    return cJSON_AddStringToObject(app, "tokenSha256", digest_hex) &&
           cJSON_AddNumberToObject(app, "tokenCreatedAt", (double)time(NULL) * 1000.0) ? 0 : -1;
}

/* ── commands: fixed argv, no shell, bounded output and time ── */
static int run(const char *const argv[], char *out, size_t cap, int timeout_ms)
{
    int p[2];
    if (out && cap) out[0] = 0;
    if (pipe2(p, O_CLOEXEC)) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&attr);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_adddup2(&fa, p[1], 2);
    sigset_t empty, all;
    sigemptyset(&empty);
    sigfillset(&all);
    posix_spawnattr_setsigmask(&attr, &empty);
    posix_spawnattr_setsigdefault(&attr, &all);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
    char *env[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "LANG=C.UTF-8", "SYSTEMD_PAGER=", "SYSTEMD_COLORS=0", "PAGER=cat", NULL};
    const char *test_state = getenv("FAKE_SYSTEMCTL_STATE");
    char state_env[300];
    if (test_state) { snprintf(state_env, sizeof(state_env), "FAKE_SYSTEMCTL_STATE=%s", test_state); env[4] = state_env; }
    pid_t pid;
    int status = posix_spawn(&pid, argv[0], &fa, &attr, (char *const *)argv, env);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    close(p[1]);
    if (status) { close(p[0]); return -1; }
    (void)fcntl(p[0], F_SETFL, O_NONBLOCK);
    size_t used = 0;
    long long deadline = gw_now_ms() + timeout_ms;
    int eof = 0;
    char sink[4096];
    while (!eof && gw_now_ms() < deadline) {
        struct pollfd fd = {p[0], POLLIN, 0};
        long long left = deadline - gw_now_ms();
        if (poll(&fd, 1, (int)(left > 200 ? 200 : left)) < 0 && errno != EINTR) break;
        for (;;) {
            char *dst = out && used + 1 < cap ? out + used : sink;
            size_t room = out && used + 1 < cap ? cap - 1 - used : sizeof(sink);
            ssize_t n = read(p[0], dst, room);
            if (n > 0) { if (dst != sink) { used += (size_t)n; out[used] = 0; } continue; }
            if (n == 0) eof = 1;
            break;
        }
    }
    close(p[0]);
    int child = 0;
    pid_t reaped = waitpid(pid, &child, WNOHANG);
    while (reaped == 0 && gw_now_ms() < deadline) {
        struct pollfd none = {-1, 0, 0};
        poll(&none, 0, 10);
        reaped = waitpid(pid, &child, WNOHANG);
    }
    if (reaped == 0) {
        kill(-pid, SIGKILL);
        while (waitpid(pid, &child, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    return reaped < 0 || !WIFEXITED(child) ? -1 : WEXITSTATUS(child);
}
static int systemctl(const char *verb, const cJSON *units, char *out, size_t cap)
{
    const char *argv[APP_UNITS_MAX + 6];
    int n = 0;
    argv[n++] = A.systemctl;
    argv[n++] = verb;
    if (!strcmp(verb, "enable") || !strcmp(verb, "disable")) argv[n++] = "--no-reload";
    argv[n++] = "--";
    const cJSON *u;
    cJSON_ArrayForEach(u, units) if (cJSON_IsString(u) && n < APP_UNITS_MAX + 5) argv[n++] = u->valuestring;
    argv[n] = NULL;
    char sink[512];
    return run(argv, out ? out : sink, out ? cap : sizeof(sink), CMD_TIMEOUT_MS);
}
static int daemon_reload(void)
{
    const char *argv[] = {A.systemctl, "daemon-reload", NULL};
    char sink[256];
    return run(argv, sink, sizeof(sink), CMD_TIMEOUT_MS);
}
/* unit name -> {load, active, sub, file, pid} for every name, in one systemctl call. */
static cJSON *unit_status(const cJSON *names)
{
    cJSON *result = cJSON_CreateObject();
    int count = cJSON_GetArraySize(names);
    if (!count || count > APPS_MAX * APP_UNITS_MAX) return result;
    const char **argv = calloc((size_t)count + 6, sizeof(*argv));
    char *out = malloc(LOG_MAX);
    if (!argv || !out) { free(argv); free(out); return result; }
    int n = 0;
    argv[n++] = A.systemctl;
    argv[n++] = "show";
    argv[n++] = "--no-pager";
    argv[n++] = "--property=Id,LoadState,ActiveState,SubState,UnitFileState,MainPID,NRestarts,Result";
    argv[n++] = "--";
    const cJSON *u;
    cJSON_ArrayForEach(u, names) if (cJSON_IsString(u)) argv[n++] = u->valuestring;
    argv[n] = NULL;
    if (run(argv, out, LOG_MAX, CMD_TIMEOUT_MS) >= 0) {
        cJSON *cur = cJSON_CreateObject();
        char name[128] = "";
        char *remaining = out, *line;
        while ((line = strsep(&remaining, "\n"))) {
            if (!line[0]) {
                if (name[0]) cJSON_AddItemToObject(result, name, cur);
                else cJSON_Delete(cur);
                cur = cJSON_CreateObject(); name[0] = 0;
                continue;
            }
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = 0;
            const char *v = eq + 1;
            if (!strcmp(line, "Id")) {
                snprintf(name, sizeof(name), "%s", v);
            } else if (cur) {
                const char *key = !strcmp(line, "LoadState") ? "load" : !strcmp(line, "ActiveState") ? "active" :
                                  !strcmp(line, "SubState") ? "sub" : !strcmp(line, "UnitFileState") ? "file" : !strcmp(line, "Result") ? "result" : NULL;
                if (key) cJSON_AddStringToObject(cur, key, v);
                else if (!strcmp(line, "MainPID")) cJSON_AddNumberToObject(cur, "pid", atof(v));
                else if (!strcmp(line, "NRestarts")) cJSON_AddNumberToObject(cur, "restarts", atof(v));
            }
        }
        if (name[0]) cJSON_AddItemToObject(result, name, cur);
        else cJSON_Delete(cur);
    }
    free(out);
    free(argv);
    return result;
}

/* ── unit files ── */
static int unit_name(const char *n)
{
    size_t l = strlen(n);
    if (l < 7 || l > 96 || n[0] == '.' || n[0] == '-') return 0;
    if (strspn(n, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789@._-:") != l) return 0;
    return ends_with(n, ".service") || ends_with(n, ".timer");
}
typedef struct {
    char description[128], exec[256], workdir[240], user[64];
    char env[APP_EXTRA_MAX][240];
    int nenv;
} unit_info;
static int unit_file(const char *name, char *path, size_t size)
{
    struct stat st;
    snprintf(path, size, "%s/%s", A.units, name);
    return !lstat(path, &st) && S_ISREG(st.st_mode);
}
static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
    size_t i = strspn(s, " \t");
    if (i) memmove(s, s + i, strlen(s + i) + 1);
}
static int parse_unit(const char *name, unit_info *u)
{
    memset(u, 0, sizeof(*u));
    char path[400];
    if (!unit_file(name, path, sizeof(path))) return -1;
    char *data = slurp(path, 64 * 1024, NULL), *save = NULL;
    if (!data) return -1;
    for (char *line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        trim(line);
        if (!line[0] || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = line, *value = eq + 1;
        trim(key);
        trim(value);
        if (!strcmp(key, "Description")) snprintf(u->description, sizeof(u->description), "%s", value);
        else if (!strcmp(key, "ExecStart") && !u->exec[0]) {
            value += strspn(value, "@-:+!");
            snprintf(u->exec, sizeof(u->exec), "%s", value);
        } else if (!strcmp(key, "WorkingDirectory")) snprintf(u->workdir, sizeof(u->workdir), "%s", value + (value[0] == '-'));
        else if (!strcmp(key, "User")) snprintf(u->user, sizeof(u->user), "%s", value);
        else if (!strcmp(key, "EnvironmentFile") && u->nenv < APP_EXTRA_MAX)
            snprintf(u->env[u->nenv++], sizeof(u->env[0]), "%s", value + (value[0] == '-'));
    }
    free(data);
    return 0;
}
/* Does the unit run something from where people and Codex put their own programs? */
static int user_content_unit(const unit_info *u)
{
    if (u->workdir[0] && inside_list(u->workdir, A.user_roots, 0)) return 1;
    char exec[256], *save = NULL;
    snprintf(exec, sizeof(exec), "%s", u->exec);
    for (char *t = strtok_r(exec, " \t", &save); t; t = strtok_r(NULL, " \t", &save))
        if (t[0] == '/' && inside_list(t, A.user_roots, 0)) return 1;
    return 0;
}
static int unit_enabled(const char *name)
{
    DIR *d = opendir(A.units);
    struct dirent *e;
    int found = 0;
    while (d && !found && (e = readdir(d))) {
        if (!ends_with(e->d_name, ".wants") && !ends_with(e->d_name, ".requires")) continue;
        char path[600];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s/%s", A.units, e->d_name, name);
        found = !lstat(path, &st);
    }
    if (d) closedir(d);
    return found;
}
static int system_unit(const char *name)
{
    char buf[512], *save = NULL;
    snprintf(buf, sizeof(buf), "%s", A.system_units);
    for (char *s = strtok_r(buf, ":", &save); s; s = strtok_r(NULL, ":", &save)) {
        char path[700];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", s, name);
        if (!lstat(path, &st)) return 1;
    }
    return 0;
}

/* ── listening sockets -> processes -> units ── */
typedef struct {
    pid_t pid;
    unsigned port;
    int loopback;
    char unit[128], exe[240], cmd[240];
} listener;
typedef struct { unsigned port; unsigned long inode; int loopback; } sock_t;
static int sockets(sock_t *out, int cap)
{
    int n = 0;
    const char *files[] = {"net/tcp", "net/tcp6"};
    for (int f = 0; f < 2; f++) {
        char path[200];
        snprintf(path, sizeof(path), "%s/%s", A.proc, files[f]);
        FILE *fp = fopen(path, "re");
        if (!fp) continue;
        char line[512];
        if (!fgets(line, sizeof(line), fp)) { fclose(fp); continue; }
        while (n < cap && fgets(line, sizeof(line), fp)) {
            char local[80], state[8];
            unsigned long inode = 0;
            if (sscanf(line, "%*s %79s %*s %7s %*s %*s %*s %*u %*u %lu", local, state, &inode) != 3 || strcmp(state, "0A")) continue;
            char *colon = strrchr(local, ':');
            if (!colon) continue;
            *colon = 0;
            unsigned port = (unsigned)strtoul(colon + 1, NULL, 16);
            int loop = f == 0 ? (strlen(local) == 8 && !strncasecmp(local + 6, "7F", 2))
                              : (!strcmp(local, "00000000000000000000000001000000") ||
                                 (!strncasecmp(local, "0000000000000000FFFF0000", 24) && !strncasecmp(local + 30, "7F", 2)));
            out[n++] = (sock_t){port, inode, loop};
        }
        fclose(fp);
    }
    return n;
}
static int port_listening(unsigned port, int *lan)
{
    sock_t s[LISTENERS_MAX];
    int n = sockets(s, LISTENERS_MAX), found = 0;
    if (lan) *lan = 0;
    for (int i = 0; i < n; i++)
        if (s[i].port == port) { found = 1; if (lan && !s[i].loopback) *lan = 1; }
    return found;
}
static void process_unit(pid_t pid, char *unit, size_t size)
{
    char path[200], data[2048];
    unit[0] = 0;
    snprintf(path, sizeof(path), "%s/%d/cgroup", A.proc, (int)pid);
    read_small(path, data, sizeof(data));
    char *save = NULL;
    for (char *line = strtok_r(data, "\n", &save); line && !unit[0]; line = strtok_r(NULL, "\n", &save)) {
        if (!strstr(line, ":name=systemd:") && strncmp(line, "0::", 3)) continue;
        char *p = strchr(strchr(line, ':') + 1, ':');
        if (!p) continue;
        char *cut = NULL, *s2 = NULL;
        for (char *c = strtok_r(p + 1, "/", &s2); c; c = strtok_r(NULL, "/", &s2))
            if (ends_with(c, ".service") || ends_with(c, ".scope")) cut = c;
        if (cut) snprintf(unit, size, "%s", cut);
    }
}
static int listeners(listener *out, int cap)
{
    sock_t socks[LISTENERS_MAX];
    int ns = sockets(socks, LISTENERS_MAX), n = 0;
    if (!ns) return 0;
    DIR *proc = opendir(A.proc);
    struct dirent *e;
    int pids = 0;
    while (proc && n < cap && pids < 4096 && (e = readdir(proc))) {
        if (strspn(e->d_name, "0123456789") != strlen(e->d_name)) continue;
        pids++;
        char path[400];
        snprintf(path, sizeof(path), "%s/%s/fd", A.proc, e->d_name);
        DIR *fds = opendir(path);
        struct dirent *f;
        int seen = 0;
        while (fds && n < cap && seen < 1024 && (f = readdir(fds))) {
            if (f->d_name[0] == '.') continue;
            seen++;
            char link[64];
            ssize_t len = readlinkat(dirfd(fds), f->d_name, link, sizeof(link) - 1);
            unsigned long inode;
            if (len <= 0) continue;
            link[len] = 0;
            if (sscanf(link, "socket:[%lu]", &inode) != 1) continue;
            for (int i = 0; i < ns; i++) {
                if (socks[i].inode != inode) continue;
                pid_t pid = (pid_t)atoi(e->d_name);
                int dup = 0;
                for (int j = 0; j < n; j++) if (out[j].pid == pid && out[j].port == socks[i].port) { dup = 1; if (!socks[i].loopback) out[j].loopback = 0; }
                if (dup) continue;
                listener *l = &out[n++];
                memset(l, 0, sizeof(*l));
                l->pid = pid;
                l->port = socks[i].port;
                l->loopback = socks[i].loopback;
                process_unit(pid, l->unit, sizeof(l->unit));
                snprintf(path, sizeof(path), "%s/%d/exe", A.proc, (int)pid);
                ssize_t x = readlink(path, l->exe, sizeof(l->exe) - 1);
                l->exe[x > 0 ? x : 0] = 0;
                snprintf(path, sizeof(path), "%s/%d/cmdline", A.proc, (int)pid);
                size_t c = read_small(path, l->cmd, sizeof(l->cmd));
                for (size_t k = 0; k + 1 < c; k++) if (!l->cmd[k]) l->cmd[k] = ' ';
                break;
            }
        }
        if (fds) closedir(fds);
    }
    if (proc) closedir(proc);
    return n;
}

/* ── cron ── */
static void cron_file(cJSON *out, const char *path)
{
    char *data = slurp(path, 64 * 1024, NULL), *save = NULL;
    if (!data) return;
    for (char *line = strtok_r(data, "\n", &save); line && cJSON_GetArraySize(out) < 256; line = strtok_r(NULL, "\n", &save)) {
        trim(line);
        if (!line[0] || line[0] == '#') continue;
        size_t name = strspn(line, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_");
        if (name && (line[name] == '=' || (line[name] == ' ' && strchr(line, '=') && !strchr(line, '/')))) continue;
        char keyed[600], key[40] = "cron:";
        unsigned char d[32];
        snprintf(keyed, sizeof(keyed), "%s\n%s", path, line);
        if (sha256(keyed, strlen(keyed), d)) continue;
        hex(d, 8, key + 5);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "key", key);
        cJSON_AddStringToObject(o, "file", path);
        cJSON_AddStringToObject(o, "line", line);
        cJSON_AddItemToArray(out, o);
    }
    free(data);
}
static cJSON *cron_lines(void)
{
    cJSON *out = cJSON_CreateArray();
    DIR *d = opendir(A.crond);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.' || strchr(e->d_name, '~')) continue;
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", A.crond, e->d_name);
        cron_file(out, path);
    }
    if (d) closedir(d);
    cron_file(out, A.crontab);
    return out;
}
static int user_content_text(const char *text)
{
    char buf[512], *save = NULL;
    snprintf(buf, sizeof(buf), "%s", A.user_roots);
    for (char *s = strtok_r(buf, ":", &save); s; s = strtok_r(NULL, ":", &save)) {
        char needle[300];
        snprintf(needle, sizeof(needle), "%s/", s);
        if (strstr(text, needle)) return 1;
    }
    return 0;
}

/* ── directory trees (openat, never following links) ── */
typedef struct {
    size_t files, entries, bytes, scanned;
    int truncated, mounts;
    dev_t dev;
    const cJSON *skip;        /* top-level relative paths left out (data directories) */
    int skip_caches;          /* __pycache__, .cache, *.pyc */
    const char *needle;
    size_t needle_len;
    int found, strict_scan;
    cJSON *list;
    cJSON *hashes;            /* relative path -> sha256 of every regular file (versions, docs/95 §7) */
    gzFile tar;
    const char *tar_prefix;
    int tar_error;
} walk_t;
/* Owner, mode and link target of one entry. Versions keep all three so a rollback puts back what was there
 * (docs/97 item 1); exports carry them too. */
typedef struct { unsigned mode, uid, gid; const char *link; } tar_meta;
static unsigned tar_sum(const char *h)
{
    unsigned sum = 0;
    for (unsigned i = 0; i < 512; i++) sum += i >= 148 && i < 156 ? ' ' : (unsigned char)h[i];
    return sum;
}
static int tar_raw(gzFile out, const char *name, const char *prefix, size_t size, char type, const tar_meta *m)
{
    if (m->uid > 07777777 || m->gid > 07777777) return -1;
    char h[512] = {0};
    memcpy(h, name, strnlen(name, 100));
    if (prefix) memcpy(h + 345, prefix, strnlen(prefix, 155));
    snprintf(h + 100, 8, "%07o", m->mode & 07777);
    snprintf(h + 108, 8, "%07o", m->uid & 07777777);
    snprintf(h + 116, 8, "%07o", m->gid & 07777777);
    snprintf(h + 124, 12, "%011lo", (unsigned long)size);
    snprintf(h + 136, 12, "%011lo", (unsigned long)time(NULL));
    h[156] = type;
    if (m->link) memcpy(h + 157, m->link, strnlen(m->link, 100));
    memcpy(h + 257, "ustar", 6);
    memcpy(h + 263, "00", 2);
    snprintf(h + 148, 7, "%06o", tar_sum(h));
    h[155] = ' ';
    return gzwrite(out, h, 512) == 512 ? 0 : -1;
}
/* GNU long name ('L') or long link target ('K'): a pseudo entry whose data is the text. */
static int tar_long(gzFile out, char type, const char *text)
{
    static const char pad[512];
    tar_meta none = {0644, 0, 0, NULL};
    size_t n = strlen(text) + 1, padding = (512 - n % 512) % 512;
    if (tar_raw(out, "././@LongLink", NULL, n, type, &none)) return -1;
    return gzwrite(out, text, (unsigned)n) == (int)n && (!padding || gzwrite(out, pad, (unsigned)padding) == (int)padding) ? 0 : -1;
}
static int tar_header(gzFile out, const char *name, size_t size, char type, const tar_meta *m)
{
    size_t n = strlen(name);
    if (m->link && strlen(m->link) > 100 && tar_long(out, 'K', m->link)) return -1;
    if (n <= 100) return tar_raw(out, name, NULL, size, type, m);
    const char *cut = NULL;
    for (const char *p = name; *p; p++) if (*p == '/' && (size_t)(p - name) <= 155 && n - (size_t)(p - name) - 1 <= 100) cut = p;
    if (cut) {
        char prefix[160];
        snprintf(prefix, sizeof(prefix), "%.*s", (int)(cut - name), name);
        return tar_raw(out, cut + 1, prefix, size, type, m);
    }
    return tar_long(out, 'L', name) || tar_raw(out, name, NULL, size, type, m) ? -1 : 0;
}
static int tar_data(gzFile out, const char *name, const void *data, size_t size, unsigned mode)
{
    tar_meta m = {mode, 0, 0, NULL};
    if (tar_header(out, name, size, '0', &m)) return -1;
    static const char pad[512];
    size_t padding = (512 - size % 512) % 512;
    if ((size && gzwrite(out, data, (unsigned)size) != (int)size) || (padding && gzwrite(out, pad, (unsigned)padding) != (int)padding)) return -1;
    return 0;
}
static int tar_fd(gzFile out, const char *name, int fd, size_t size, const struct stat *st)
{
    tar_meta m = {st->st_mode, st->st_uid, st->st_gid, NULL};
    if (tar_header(out, name, size, '0', &m)) return -1;
    char buf[64 * 1024];
    size_t done = 0;
    while (done < size) {
        size_t want = size - done > sizeof(buf) ? sizeof(buf) : size - done;
        ssize_t n = pread(fd, buf, want, (off_t)done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;   /* the file shrank while being packed */
        if (gzwrite(out, buf, (unsigned)n) != (int)n) return -1;
        done += (size_t)n;
    }
    static const char pad[512];
    size_t padding = (512 - size % 512) % 512;
    return padding && gzwrite(out, pad, (unsigned)padding) != (int)padding ? -1 : 0;
}
static int tar_path(gzFile out, const char *name, const char *path)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    int error = fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size > APP_TREE_BYTES_MAX;
    if (!error) error = tar_fd(out, name, fd, (size_t)st.st_size, &st);
    if (fd >= 0) close(fd);
    return error ? -1 : 0;
}
static int fd_sha(int fd, char out[65])
{
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned char buf[64 * 1024], digest[32];
    unsigned length = 0;
    off_t at = 0;
    int ok = ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1;
    while (ok) {
        ssize_t n = pread(fd, buf, sizeof(buf), at);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) ok = 0;
        if (n <= 0) break;
        ok = EVP_DigestUpdate(ctx, buf, (size_t)n) == 1;
        at += n;
    }
    ok = ok && EVP_DigestFinal_ex(ctx, digest, &length) == 1 && length == 32;
    EVP_MD_CTX_free(ctx);
    if (ok) hex(digest, 32, out);
    return ok ? 0 : -1;
}
static int path_sha(const char *path, char out[65])
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    if (fd < 0) return -1;
    int r = fstat(fd, &st) || !S_ISREG(st.st_mode) ? -1 : fd_sha(fd, out);
    close(fd);
    return r;
}
static int cache_name(const char *name) { return !strcmp(name, "__pycache__") || !strcmp(name, ".cache") || ends_with(name, ".pyc"); }
/* Both scanners retain the last needle_length - 1 bytes between reads. */
typedef struct {
    char bytes[64 * 1024 + 6 * GW_TOKEN_CAP];
    size_t carry;
} token_scan;
/* The registry includes both credentials while a rotation is pending. Search the
 * decompressed stream as bytes: archive entries need not be text or NUL-terminated. */
static int archive_app_token(const char *bytes, size_t length)
{
    const size_t prefix = sizeof(APP_TOKEN_PREFIX) - 1;
    while (length >= APP_TOKEN_LEN) {
        const char *p = memmem(bytes, length - APP_TOKEN_LEN + prefix, APP_TOKEN_PREFIX, prefix);
        if (!p) break;
        size_t i = prefix;
        while (i < APP_TOKEN_LEN && ((p[i] >= '0' && p[i] <= '9') || (p[i] >= 'a' && p[i] <= 'f'))) i++;
        if (i == APP_TOKEN_LEN) {
            int match = app_token_lookup(p, APP_TOKEN_LEN);
            if (match) return match;
        }
        length -= (size_t)(p - bytes) + prefix;
        bytes = p + prefix;
    }
    return 0;
}
static int scan_chunk(token_scan *scan, size_t count, const char *token, size_t length,
                      const char *escaped, size_t escaped_length)
{
    size_t total = scan->carry + count;
    if (memmem(scan->bytes, total, token, length) ||
        (escaped_length && memmem(scan->bytes, total, escaped, escaped_length))) return 1;
    size_t longest = length > escaped_length ? length : escaped_length;
    if (escaped) {
        int match = archive_app_token(scan->bytes, total);
        if (match) return match;
        if (longest < APP_TOKEN_LEN) longest = APP_TOKEN_LEN;
    }
    scan->carry = total < longest ? total : longest - 1;
    memmove(scan->bytes, scan->bytes + total - scan->carry, scan->carry);
    return 0;
}
static int file_scan_token(int fd, const char *token, size_t length, size_t size)
{
    token_scan scan;
    scan.carry = 0;
    for (size_t offset = 0; offset < size;) {
        size_t nread = size - offset < 64 * 1024 ? size - offset : 64 * 1024;
        ssize_t n = pread(fd, scan.bytes + scan.carry, nread, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        if (scan_chunk(&scan, (size_t)n, token, length, NULL, 0)) return 1;
        offset += (size_t)n;
    }
    return 0;
}
static int archive_scan_token(gzFile in, const char *token)
{
    size_t length = strlen(token);
    if (!in || !length) return -1;
    /* Archive metadata uses JSON escaping, including for quotes and backslashes. */
    cJSON *value = cJSON_CreateString(token);
    char *quoted = value ? cJSON_PrintUnformatted(value) : NULL;
    if (value) explicit_bzero(value->valuestring, length);
    cJSON_Delete(value);
    if (!quoted) return -1;
    size_t quoted_length = strlen(quoted), escaped_length = quoted_length - 2;
    token_scan scan;
    scan.carry = 0;
    int n, found = 0;
    while ((n = gzread(in, scan.bytes + scan.carry, 64 * 1024)) > 0) {
        found = scan_chunk(&scan, (size_t)n, token, length, quoted + 1,
                           escaped_length != length ? escaped_length : 0);
        if (found) break;
    }
    explicit_bzero(quoted, quoted_length);
    free(quoted);
    int error;
    (void)gzerror(in, &error);
    return n < 0 || (error != Z_OK && error != Z_STREAM_END) ? -1 : found;
}
static void walk(int dfd, const char *rel, int depth, walk_t *w)
{
    int copy = dup(dfd);
    DIR *d = copy >= 0 ? fdopendir(copy) : NULL;
    if (!d) { if (copy >= 0) close(copy); w->truncated = 1; return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (++w->entries > 20000 || w->files > APP_TREE_FILES_MAX * 4) { w->truncated = 1; break; }
        char path[1024];
        int n = snprintf(path, sizeof(path), "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        if (n < 0 || (size_t)n >= sizeof(path)) { w->truncated = 1; continue; }
        if (w->skip && str_in(w->skip, path)) continue;   /* data subdirectories, at any depth */
        if (w->skip_caches && cache_name(e->d_name)) continue;
        struct stat st;
        if (fstatat(dfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW)) { w->truncated = 1; continue; }
        if (st.st_dev != w->dev) { w->mounts++; continue; }
        if (w->list && cJSON_GetArraySize(w->list) < LIST_FILES_MAX) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "path", path);
            cJSON_AddStringToObject(o, "type", S_ISDIR(st.st_mode) ? "dir" : S_ISREG(st.st_mode) ? "file" : S_ISLNK(st.st_mode) ? "link" : "other");
            if (S_ISREG(st.st_mode)) cJSON_AddNumberToObject(o, "size", (double)st.st_size);
            cJSON_AddItemToArray(w->list, o);
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth >= 16) { w->truncated = 1; continue; }
            int sub = openat(dfd, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub < 0) { w->truncated = 1; continue; }
            if (w->tar && !w->tar_error) {
                char name[1100];
                snprintf(name, sizeof(name), "%s/%s/", w->tar_prefix, path);
                tar_meta m = {st.st_mode, st.st_uid, st.st_gid, NULL};
                if (tar_header(w->tar, name, 0, '5', &m)) w->tar_error = 1;
            }
            walk(sub, path, depth + 1, w);
            close(sub);
        } else if (S_ISREG(st.st_mode)) {
            if (st.st_nlink > 1 && (w->hashes || w->tar)) w->truncated = 1; /* hard links need a lossless format before rollback is safe */
            w->files++;
            w->bytes += (size_t)st.st_size;
            if (w->strict_scan && w->bytes > APP_TREE_BYTES_MAX) { w->truncated = 1; break; }
            int scan = w->needle && !w->found && (w->strict_scan ||
                ((size_t)st.st_size <= TOKEN_SCAN_FILE_MAX && w->scanned < APP_TREE_BYTES_MAX));
            if (scan || (w->tar && !w->tar_error) ||
                (w->hashes && w->files <= APP_TREE_FILES_MAX && w->bytes <= APP_TREE_BYTES_MAX)) {
                int fd = openat(dfd, e->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
                if (fd < 0) { w->truncated = 1; continue; }
                if (w->tar && !w->tar_error) {
                    char name[1100];
                    snprintf(name, sizeof(name), "%s/%s", w->tar_prefix, path);
                    if (w->files > APP_TREE_FILES_MAX || w->bytes > APP_TREE_BYTES_MAX || tar_fd(w->tar, name, fd, (size_t)st.st_size, &st)) w->tar_error = 1;
                }
                if (w->hashes && w->files <= APP_TREE_FILES_MAX && w->bytes <= APP_TREE_BYTES_MAX) {
                    char digest[65];
                    if (!fd_sha(fd, digest)) cJSON_AddStringToObject(w->hashes, path, digest);
                    else w->truncated = 1;
                }
                if (scan) {
                    int result = file_scan_token(fd, w->needle, w->needle_len, (size_t)st.st_size);
                    if (result > 0) w->found = 1;
                    if (result < 0) w->truncated = 1;
                    w->scanned += (size_t)st.st_size;
                }
                close(fd);
            }
        } else if (S_ISLNK(st.st_mode) && (w->tar || w->hashes)) {   /* kept as a link: a venv's bin/python, node_modules/.bin */
            char target[1024];
            ssize_t n = readlinkat(dfd, e->d_name, target, sizeof(target) - 1);
            if (n <= 0 || (size_t)n >= sizeof(target) - 1) { w->truncated = 1; continue; }
            target[n] = 0;
            if (w->tar && !w->tar_error) {
                char name[1100];
                tar_meta m = {0777, st.st_uid, st.st_gid, target};
                snprintf(name, sizeof(name), "%s/%s", w->tar_prefix, path);
                if (tar_header(w->tar, name, 0, '2', &m)) w->tar_error = 1;
            }
            if (w->hashes) {
                char value[1100];
                snprintf(value, sizeof(value), "link:%s", target);
                cJSON_AddStringToObject(w->hashes, path, value);
            }
        } else if (!S_ISLNK(st.st_mode)) w->truncated = 1; /* never claim a complete snapshot after skipping an entry */
    }
    closedir(d);
}
static int open_dirs(int root, const char *rel, int create);
static int open_absolute_dir(const char *path)
{
    int root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0 || !strcmp(path, "/")) return root;
    int fd = open_dirs(root, path + 1, 0);
    close(root);
    return fd;
}
static int open_tree(const char *dir, walk_t *w)
{
    struct stat st;
    int fd = clean_path(dir) ? open_absolute_dir(dir) : -1;
    if (fd < 0 || fstat(fd, &st)) { if (fd >= 0) close(fd); return -1; }
    w->dev = st.st_dev;
    return fd;
}
static int file_has_token(const char *path)
{
    char token[GW_TOKEN_CAP];
    gw_token_copy(token);
    char *data = token[0] ? slurp(path, TOKEN_SCAN_FILE_MAX, NULL) : NULL;
    int found = data && strstr(data, token);
    explicit_bzero(token, sizeof(token));
    free(data);
    return found;
}
static int remove_tree(int parent, const char *name, dev_t dev, int depth)
{
    struct stat st;
    if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW)) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlinkat(parent, name, 0) && errno != ENOENT ? -1 : 0;
    if (st.st_dev != dev || depth > 32) return -1;
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int copy = fd >= 0 ? dup(fd) : -1;
    DIR *d = copy >= 0 ? fdopendir(copy) : NULL;
    if (!d) { if (copy >= 0) close(copy); if (fd >= 0) close(fd); return -1; }
    struct dirent *e;
    int error = 0;
    while ((e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && remove_tree(fd, e->d_name, dev, depth + 1)) error = -1;
    closedir(d);
    close(fd);
    if (!error && unlinkat(parent, name, AT_REMOVEDIR)) error = -1;
    return error;
}

/* ── baseline and the check for unregistered programs ── */
static void unit_names(cJSON *out)
{
    DIR *d = opendir(A.units);
    struct dirent *e;
    while (d && (e = readdir(d)) && cJSON_GetArraySize(out) < 512) {
        char path[400];
        if (unit_name(e->d_name) && unit_file(e->d_name, path, sizeof(path))) cJSON_AddItemToArray(out, cJSON_CreateString(e->d_name));
    }
    if (d) closedir(d);
}
static cJSON *make_baseline(void)
{
    cJSON *b = cJSON_CreateObject(), *units = cJSON_AddArrayToObject(b, "units"), *ports = cJSON_AddArrayToObject(b, "ports"),
          *cron = cJSON_AddArrayToObject(b, "cron"), *names = cJSON_CreateArray(), *n;
    cJSON_AddNumberToObject(b, "createdAt", (double)time(NULL) * 1000.0);
    unit_names(names);
    cJSON_ArrayForEach(n, names) {
        unit_info u;
        if (!parse_unit(n->valuestring, &u) && !user_content_unit(&u)) cJSON_AddItemToArray(units, cJSON_CreateString(n->valuestring));
    }
    cJSON_Delete(names);
    listener *ls = calloc(LISTENERS_MAX, sizeof(*ls));
    int count = ls ? listeners(ls, LISTENERS_MAX) : 0;
    for (int i = 0; i < count; i++) {
        if (inside_list(ls[i].exe, A.user_roots, 0) || user_content_text(ls[i].cmd)) continue;
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "port", ls[i].port);
        cJSON_AddStringToObject(p, "exe", ls[i].exe);
        cJSON_AddItemToArray(ports, p);
    }
    free(ls);
    cJSON *lines = cron_lines(), *l;
    cJSON_ArrayForEach(l, lines) if (!user_content_text(js(l, "line"))) cJSON_AddItemToArray(cron, cJSON_CreateString(js(l, "key")));
    cJSON_Delete(lines);
    return b;
}
static int registered_unit(const char *name)
{
    const cJSON *app;
    cJSON_ArrayForEach(app, apps_array()) if (str_in(field(app, "units"), name)) return 1;
    return 0;
}
static int ignored_key(const char *key) { return str_in(field(A.ignored, "items"), key); }
static double first_seen(const char *key)
{
    const cJSON *c;
    cJSON_ArrayForEach(c, A.found) if (!strcmp(js(c, "key"), key)) return cJSON_GetNumberValue(field(c, "firstSeen"));
    return (double)time(NULL) * 1000.0;
}
static cJSON *candidate(cJSON *list, const char *key, const char *kind)
{
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "key", key);
    cJSON_AddStringToObject(c, "kind", kind);
    cJSON_AddNumberToObject(c, "firstSeen", first_seen(key));
    cJSON_AddBoolToObject(c, "ignored", ignored_key(key));
    cJSON_AddItemToArray(list, c);
    return c;
}
static int tree_has_token(const char *dir)
{
    if (!dir[0]) return 0;
    walk_t w = {0};
    int fd = open_tree(dir, &w);
    if (fd < 0) return 0;
    char token[GW_TOKEN_CAP];
    gw_token_copy(token);
    if (token[0]) {
        w.needle = token;
        w.needle_len = strlen(token);
        walk(fd, "", 0, &w);
    }
    close(fd);
    explicit_bzero(token, sizeof(token));
    return w.found;
}
static cJSON *scan(void)
{
    cJSON *list = cJSON_CreateArray(), *names = cJSON_CreateArray(), *n;
    unit_names(names);
    cJSON_ArrayForEach(n, names) {
        const char *name = n->valuestring;
        if (str_in(field(A.baseline, "units"), name) || registered_unit(name) || cJSON_GetArraySize(list) >= FOUND_MAX) continue;
        unit_info u;
        if (parse_unit(name, &u)) continue;
        char key[120], path[400];
        snprintf(key, sizeof(key), "unit:%s", name);
        cJSON *c = candidate(list, key, "service");
        cJSON_AddStringToObject(c, "unit", name);
        cJSON_AddStringToObject(c, "description", u.description);
        cJSON_AddStringToObject(c, "execStart", u.exec);
        cJSON_AddStringToObject(c, "workingDirectory", u.workdir);
        cJSON_AddBoolToObject(c, "enabled", unit_enabled(name));
        cJSON *env = cJSON_AddArrayToObject(c, "environmentFiles");
        int token = unit_file(name, path, sizeof(path)) && file_has_token(path);
        for (int i = 0; i < u.nenv; i++) {
            cJSON_AddItemToArray(env, cJSON_CreateString(u.env[i]));
            token |= file_has_token(u.env[i]);
        }
        if (!token && u.workdir[0] && clean_path(u.workdir) && inside_list(u.workdir, A.user_roots, 1)) token = tree_has_token(u.workdir);
        cJSON_AddBoolToObject(c, "fullToken", token);
        cJSON_AddArrayToObject(c, "ports");
    }
    cJSON_Delete(names);
    listener *ls = calloc(LISTENERS_MAX, sizeof(*ls));
    int count = ls ? listeners(ls, LISTENERS_MAX) : 0;
    for (int i = 0; i < count; i++) {
        listener *l = &ls[i];
        if (l->pid == getpid() || cJSON_GetArraySize(list) >= FOUND_MAX) continue;
        if (l->unit[0] && registered_unit(l->unit)) continue;
        int merged = 0;
        cJSON *c;
        cJSON_ArrayForEach(c, list) {
            if (strcmp(js(c, "kind"), "service") || strcmp(js(c, "unit"), l->unit)) continue;
            cJSON *p = cJSON_CreateObject();
            cJSON_AddNumberToObject(p, "port", l->port);
            cJSON_AddBoolToObject(p, "lan", !l->loopback);
            cJSON_AddItemToArray(cJSON_GetObjectItemCaseSensitive(c, "ports"), p);
            merged = 1;
            break;
        }
        if (merged) continue;
        const char *base = strrchr(l->exe, '/');
        base = base ? base + 1 : l->exe;
        int own = !strcmp(l->unit, "gw-agent.service");
        if (own && !strncmp(base, "codex", 5)) continue;
        if (!own && ends_with(l->unit, ".service") && (str_in(field(A.baseline, "units"), l->unit) || system_unit(l->unit))) continue;
        int known = 0;
        const cJSON *p;
        cJSON_ArrayForEach(p, field(A.baseline, "ports"))
            known |= cJSON_GetNumberValue(field(p, "port")) == l->port && !strcmp(js(p, "exe"), l->exe);
        if (known && !own) continue;
        char key[300];
        snprintf(key, sizeof(key), "port:%u:%s", l->port, l->exe);
        c = candidate(list, key, own ? "temporary" : "process");
        cJSON_AddNumberToObject(c, "port", l->port);
        cJSON_AddBoolToObject(c, "lan", !l->loopback);
        cJSON_AddNumberToObject(c, "pid", l->pid);
        cJSON_AddStringToObject(c, "exe", l->exe);
        cJSON_AddStringToObject(c, "command", l->cmd);
        cJSON_AddStringToObject(c, "scope", l->unit);
    }
    free(ls);
    cJSON *lines = cron_lines(), *l;
    cJSON_ArrayForEach(l, lines) {
        if (str_in(field(A.baseline, "cron"), js(l, "key")) || cJSON_GetArraySize(list) >= FOUND_MAX) continue;
        cJSON *c = candidate(list, js(l, "key"), "cron");
        cJSON_AddStringToObject(c, "file", js(l, "file"));
        cJSON_AddStringToObject(c, "line", js(l, "line"));
    }
    cJSON_Delete(lines);
    /* An ignored program that is gone leaves the ignore list too, so test runs and removed services do not pile up
     * there (2026-11-10: three finished test fixtures stayed listed as ignored). */
    cJSON *items = cJSON_GetObjectItemCaseSensitive(A.ignored, "items");
    int pruned = 0;
    for (int i = cJSON_GetArraySize(items) - 1; i >= 0; i--) {
        const cJSON *k = cJSON_GetArrayItem(items, i), *c;
        int present = 0;
        cJSON_ArrayForEach(c, list) present |= cJSON_IsString(k) && !strcmp(js(c, "key"), k->valuestring);
        if (!present) { cJSON_DeleteItemFromArray(items, i); pruned = 1; }
    }
    if (pruned && save("ignored.json", A.ignored)) gw_log("网关应用：忽略列表保存失败");
    return list;
}

/* ── registry: validation ── */
static int protected_dir(const char *dir)
{
    static const char *const deny[] = {"/usr/local/gw-agent", "/usr/local/bin", "/usr/local/sbin", "/usr/local/lib", "/usr/local/include",
                                       "/usr/local/share", "/usr/local/etc", "/root/gw-agent-releases", "/var/lib/gw-history", NULL};
    for (int i = 0; deny[i]; i++) if (at_or_inside(dir, deny[i])) return 1;
    if (at_or_inside(dir, A.home)) return 1;
    for (const char *p = dir; *p; p++) if (p[0] == '/' && p[1] == '.') return 1;   /* hidden directories (.codex, .ssh, ...) */
    const char *home = "/home/";
    if (!strncmp(dir, home, 6) && !strchr(dir + 6, '/')) return 1;   /* a whole home directory */
    return 0;
}
static int protected_file(const char *path)
{
    static const char *const exact[] = {"/etc/passwd", "/etc/shadow", "/etc/group", "/etc/gshadow", "/etc/fstab", "/etc/hosts", "/etc/hostname",
                                        "/etc/resolv.conf", "/etc/sudoers", "/etc/crontab", "/etc/environment", "/etc/profile", NULL};
    static const char *const trees[] = {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/boot", "/proc", "/sys", "/dev", "/run", "/etc/ssh",
                                        "/etc/systemd", "/etc/NetworkManager", "/etc/network", "/etc/sudoers.d", "/etc/pam.d", "/etc/security",
                                        "/etc/ssl", "/etc/gw-agent", "/etc/lanbridge", "/etc/wireguard", "/etc/apt", "/var/lib/gw-history", NULL};
    for (int i = 0; exact[i]; i++) if (!strcmp(path, exact[i])) return 1;
    for (int i = 0; trees[i]; i++) if (at_or_inside(path, trees[i])) return 1;
    char auth[PATH_MAX];
    return !strcmp(path, gw_auth_path()) || (realpath(gw_auth_path(), auth) && !strcmp(path, auth)) ||
           at_or_inside(path, A.home) || at_or_inside(path, A.units) || (path[0] && path[1] == '.');
}
static int app_dir_contains_auth(const char *dir)
{
    char auth[PATH_MAX];
    return at_or_inside(gw_auth_path(), dir) || at_or_inside("/etc/gw-agent", dir) ||
           (realpath(gw_auth_path(), auth) && at_or_inside(auth, dir));
}
/* Keep the parent open through the operation, with every component checked for links. */
static int extra_file(const char *path, char pinned[300], struct stat *st)
{
    if (!clean_path(path) || protected_file(path)) { errno = EPERM; return -1; }
    char parent[240];
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    const char *name = path + (slash - parent) + 1;
    *slash = 0;
    int fd = open_absolute_dir(parent[0] ? parent : "/");
    if (fd < 0) return -1;
    struct stat auth;
    if (fstatat(fd, name, st, AT_SYMLINK_NOFOLLOW)) {
        int error = errno;
        if (error != ENOENT) { close(fd); errno = error; return -1; }
        memset(st, 0, sizeof(*st));
    } else if (!S_ISREG(st->st_mode) ||
               (!stat(gw_auth_path(), &auth) && st->st_dev == auth.st_dev && st->st_ino == auth.st_ino)) {
        close(fd);
        errno = EPERM;
        return -1;
    }
    snprintf(pinned, 300, "/proc/self/fd/%d/%s", fd, name);
    return fd;
}
static int app_files_safe(const cJSON *app)
{
    const char *dir = js(app, "dir");
    if (!clean_path(dir) || app_dir_contains_auth(dir)) return 0;
    int directory = open_absolute_dir(dir);
    if (directory < 0 && errno != ENOENT) return 0;
    if (directory >= 0) close(directory);
    const cJSON *file;
    cJSON_ArrayForEach(file, field(app, "extraFiles")) {
        if (!cJSON_IsString(file)) return 0;
        char path[300];
        struct stat st;
        int fd = extra_file(file->valuestring, path, &st);
        if (fd < 0 && errno != ENOENT) return 0;
        if (fd >= 0) close(fd);
    }
    return 1;
}
static int valid_text(const char *s, size_t max, int allow_empty)
{
    size_t n = strlen(s);
    if ((!n && !allow_empty) || n > max) return 0;
    for (size_t i = 0; i < n; i++) if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f) return 0;
    return 1;
}
/* Builds a clean app object from a request (merged over an existing app on update). */
static int validate(const cJSON *req, const cJSON *existing, cJSON **app, cJSON **out)
{
    cJSON *a = existing ? cJSON_Duplicate(existing, 1) : cJSON_CreateObject();
    *app = a;
    const char *keys[] = {"name", "description", "dir", "entry", "thread"};
    for (int i = 0; i < 5; i++) {
        const cJSON *v = field(req, keys[i]);
        if (!v) continue;
        if (!cJSON_IsString(v)) return fail(out, 400, "登记参数类型无效");
        cJSON_DeleteItemFromObjectCaseSensitive(a, keys[i]);
        cJSON_AddStringToObject(a, keys[i], v->valuestring);
    }
    const char *arrays[] = {"units", "data", "extraFiles"};
    for (int i = 0; i < 3; i++) {
        const cJSON *v = field(req, arrays[i]), *s;
        if (!v) continue;
        if (!cJSON_IsArray(v)) return fail(out, 400, "登记参数类型无效");
        cJSON *copy = cJSON_CreateArray();
        cJSON_ArrayForEach(s, v) {
            if (!cJSON_IsString(s)) { cJSON_Delete(copy); return fail(out, 400, "登记参数类型无效"); }
            if (!str_in(copy, s->valuestring)) cJSON_AddItemToArray(copy, cJSON_CreateString(s->valuestring));
        }
        cJSON_DeleteItemFromObjectCaseSensitive(a, arrays[i]);
        cJSON_AddItemToObject(a, arrays[i], copy);
    }
    const cJSON *port = field(req, "port");
    if (port) {
        if (!cJSON_IsNull(port) && (!cJSON_IsNumber(port) || port->valuedouble != (int)port->valuedouble)) return fail(out, 400, "端口无效");
        cJSON_DeleteItemFromObjectCaseSensitive(a, "port");
        if (!cJSON_IsNull(port) && port->valueint) cJSON_AddNumberToObject(a, "port", port->valueint);
    }
    if (!field(a, "units")) cJSON_AddArrayToObject(a, "units");
    if (!field(a, "data")) cJSON_AddArrayToObject(a, "data");
    if (!field(a, "extraFiles")) cJSON_AddArrayToObject(a, "extraFiles");
    if (!valid_text(js(a, "name"), 96, 0)) return fail(out, 400, "名称不能为空，最多 96 字节");
    if (!valid_text(js(a, "description"), 480, 1)) return fail(out, 400, "说明最多 480 字节");
    const char *thread = js(a, "thread");
    if (thread[0] && !delivery_thread_valid(thread)) return fail(out, 400, "来源对话 id 无效");
    const char *dir = js(a, "dir");
    char real[PATH_MAX];
    struct stat st;
    if (!clean_path(dir)) return fail(out, 400, "目录必须是规范的绝对路径");
    if (app_dir_contains_auth(dir)) return fail(out, 400, "应用目录不能包含网关口令文件");
    if (!inside_list(dir, A.roots, 1) || protected_dir(dir)) return fail(out, 400, "这个目录不能登记为应用目录（系统目录、网关目录或隐藏目录）");
    if (lstat(dir, &st) || !S_ISDIR(st.st_mode) || !realpath(dir, real) || strcmp(real, dir)) return fail(out, 400, "目录不存在，或路径中含有符号链接");
    const cJSON *other;
    cJSON_ArrayForEach(other, apps_array()) {
        if (existing && !strcmp(js(other, "id"), js(existing, "id"))) continue;
        if (at_or_inside(dir, js(other, "dir")) || inside(js(other, "dir"), dir)) {
            cJSON_Delete(*out); *out = cJSON_CreateObject();
            cJSON_AddStringToObject(*out, "error", "目录与已登记的应用重叠，请用 --app update 修改那个应用");
            cJSON_AddStringToObject(*out, "id", js(other, "id"));
            return 409;
        }
    }
    const cJSON *units = field(a, "units"), *u;
    int nunits = cJSON_GetArraySize(units);
    if (nunits < 1 || nunits > APP_UNITS_MAX) return fail(out, 400, "需要 1 到 4 个系统服务");
    cJSON_ArrayForEach(u, units) {
        char path[400];
        if (!unit_name(u->valuestring)) return fail(out, 400, "服务名无效（只接受 .service 或 .timer）");
        if (!unit_file(u->valuestring, path, sizeof(path))) return fail(out, 400, "服务定义文件不存在（须是系统服务目录里的普通文件）");
        if (str_in(field(A.baseline, "units"), u->valuestring) || !strcmp(u->valuestring, "gw-agent.service"))
            return fail(out, 400, "这是网关的系统服务，不能登记为应用");
        cJSON_ArrayForEach(other, apps_array()) {
            if (existing && !strcmp(js(other, "id"), js(existing, "id"))) continue;
            if (str_in(field(other, "units"), u->valuestring)) {
                cJSON_Delete(*out); *out = cJSON_CreateObject();
                cJSON_AddStringToObject(*out, "error", "这个服务已属于另一个应用");
                cJSON_AddStringToObject(*out, "id", js(other, "id"));
                return 409;
            }
        }
    }
    const cJSON *p = field(a, "port");
    if (p) {
        int v = p->valueint;
        if (v < 1024 || v > 65535 || v == g_port) return fail(out, 400, "端口须在 1024–65535 之间，且不能是网关自己的端口");
        const cJSON *before = existing ? field(existing, "port") : NULL;   /* checked when registered or changed */
        if ((!before || before->valueint != v) && !port_listening((unsigned)v, NULL)) return fail(out, 409, "端口没有在监听：请先启动服务，再登记");
    }
    const char *entry = js(a, "entry");
    if (entry[0] && (entry[0] != '/' || !valid_text(entry, 128, 0) || strchr(entry, ' '))) return fail(out, 400, "页面入口须以 / 开头");
    const cJSON *d;
    if (cJSON_GetArraySize(field(a, "data")) > APP_DATA_MAX) return fail(out, 400, "数据子目录最多 4 个");
    cJSON_ArrayForEach(d, field(a, "data")) if (!clean_relative(d->valuestring)) return fail(out, 400, "数据子目录须是应用目录下的相对路径");
    /* Environment files of the units belong to the app too (except its own gateway credential). */
    char own[320];
    credential_path(js(a, "id"), own, sizeof(own));
    cJSON *extra = cJSON_GetObjectItemCaseSensitive(a, "extraFiles");
    cJSON_ArrayForEach(u, units) {
        unit_info info;
        if (parse_unit(u->valuestring, &info)) continue;
        for (int i = 0; i < info.nenv; i++)
            if (strcmp(info.env[i], own) && !inside(info.env[i], A.home) && !str_in(extra, info.env[i]) && !inside(info.env[i], dir))
                cJSON_AddItemToArray(extra, cJSON_CreateString(info.env[i]));
    }
    if (cJSON_GetArraySize(extra) > APP_EXTRA_MAX) return fail(out, 400, "目录外文件最多 8 个");
    cJSON_ArrayForEach(d, extra) {
        const char *f = d->valuestring;
        char pinned[300];
        int fd = extra_file(f, pinned, &st);
        int exists = fd >= 0 && S_ISREG(st.st_mode);
        if (fd >= 0) close(fd);
        if (!exists || at_or_inside(f, dir)) return fail(out, 400, "目录外文件须是应用所属的普通文件，不能是系统文件、网关文件或链接");
        cJSON_ArrayForEach(other, apps_array()) {
            if (existing && !strcmp(js(other, "id"), js(existing, "id"))) continue;
            if (str_in(field(other, "extraFiles"), f)) return fail(out, 409, "目录外文件已属于另一个应用");
        }
    }
    return 0;
}

/* ── public views ── */
static void refresh_stats(const cJSON *app)
{
    walk_t w = {0};
    int fd = open_tree(js(app, "dir"), &w), token = 0;
    if (fd >= 0) {
        char gateway_token[GW_TOKEN_CAP];
        gw_token_copy(gateway_token);
        if (gateway_token[0]) { w.needle = gateway_token; w.needle_len = strlen(gateway_token); }
        walk(fd, "", 0, &w);
        explicit_bzero(gateway_token, sizeof(gateway_token));
        close(fd);
        token = w.found;
    }
    const cJSON *f;
    cJSON_ArrayForEach(f, field(app, "extraFiles")) {
        char path[300];
        struct stat st;
        int parent = extra_file(f->valuestring, path, &st);
        if (parent < 0) continue;
        token |= file_has_token(path);
        close(parent);
    }
    cJSON_ArrayForEach(f, field(app, "units")) {
        char path[400];
        if (unit_file(f->valuestring, path, sizeof(path))) token |= file_has_token(path);
    }
    cJSON *s = cJSON_CreateObject();
    cJSON_AddNumberToObject(s, "bytes", (double)w.bytes);
    cJSON_AddNumberToObject(s, "files", (double)w.files);
    cJSON_AddBoolToObject(s, "truncated", w.truncated);
    cJSON_AddBoolToObject(s, "exists", fd >= 0);
    cJSON_AddBoolToObject(s, "fullToken", token);
    cJSON_DeleteItemFromObjectCaseSensitive(A.stats, js(app, "id"));
    cJSON_AddItemToObject(A.stats, js(app, "id"), s);
}
static cJSON *public_app(const cJSON *app, const cJSON *status)
{
    cJSON *o = cJSON_Duplicate(app, 1);
    cJSON_DeleteItemFromObjectCaseSensitive(o, "tokenSha256");
    cJSON_DeleteItemFromObjectCaseSensitive(o, "tokenCreatedAt");
    cJSON_DeleteItemFromObjectCaseSensitive(o, "credentialPending");
    cJSON_DeleteItemFromObjectCaseSensitive((cJSON *)field(o, "isolation"), "dataOwners");
    cJSON_DeleteItemFromObjectCaseSensitive((cJSON *)field(o, "isolation"), "recoveryActive");
    char path[320];
    credential_path(js(app, "id"), path, sizeof(path));
    cJSON *cred = cJSON_AddObjectToObject(o, "credential");
    cJSON_AddStringToObject(cred, "path", path);
    cJSON_AddNumberToObject(cred, "createdAt", cJSON_GetNumberValue(field(app, "tokenCreatedAt")));
    cJSON_AddBoolToObject(cred, "rotationPending", cJSON_IsObject(field(app, "credentialPending")));
    const cJSON *stats = field(A.stats, js(app, "id"));
    if (!stats) { refresh_stats(app); stats = field(A.stats, js(app, "id")); }
    cJSON_AddItemToObject(o, "stats", cJSON_Duplicate(stats, 1));
    if (status) {
        cJSON *units = cJSON_AddArrayToObject(o, "unitStatus");
        const cJSON *u;
        int running = 1, failed = 0, enabled = 0, any = 0;
        cJSON_ArrayForEach(u, field(app, "units")) {
            const cJSON *s = field(status, u->valuestring);
            cJSON *one = s ? cJSON_Duplicate(s, 1) : cJSON_CreateObject();
            cJSON_DeleteItemFromObjectCaseSensitive(one, "name");
            cJSON_AddStringToObject(one, "name", u->valuestring);
            cJSON_AddItemToArray(units, one);
            const char *active = js(s, "active"), *file = js(s, "file");
            any = 1;
            if (strcmp(active, "active")) running = 0;
            if (!strcmp(active, "failed")) failed = 1;
            if (isolated(app) && !strcmp(js(s, "result"), "oom-kill"))
                cJSON_AddStringToObject(o, "failureReason", "服务被 OOM 终止，请检查隔离内存上限及系统可用内存");
            if (!strcmp(file, "enabled")) enabled = 1;
        }
        int lan = 0, listening = 1;
        if (field(app, "port")) listening = port_listening((unsigned)field(app, "port")->valueint, &lan);
        cJSON_AddStringToObject(o, "state", failed ? "failed" : any && running ? (listening ? "running" : "no-port") : "stopped");
        cJSON_AddBoolToObject(o, "enabled", enabled);
        cJSON_AddBoolToObject(o, "listening", field(app, "port") && listening);
        cJSON_AddBoolToObject(o, "lan", lan);
        if (failed && isolated(app) && !field(o, "failureReason"))
            cJSON_AddStringToObject(o, "failureReason", "服务在隔离下运行失败，请检查日志、数据目录和资源上限");
    }
    return o;
}
static cJSON *all_units(const cJSON *only)
{
    cJSON *names = cJSON_CreateArray();
    const cJSON *app, *u;
    cJSON_ArrayForEach(app, apps_array()) {
        if (only && app != only) continue;
        cJSON_ArrayForEach(u, field(app, "units")) cJSON_AddItemToArray(names, cJSON_CreateString(u->valuestring));
    }
    return names;
}
static void rescan(void)
{
    cJSON *found = scan();
    cJSON_Delete(A.found);
    A.found = found;
    const cJSON *app;
    cJSON_ArrayForEach(app, apps_array()) refresh_stats(app);
    isolation_reconcile();
    A.next_scan = gw_now_ms() + SCAN_PERIOD_MS;
}
static const char *cached_embed_state(const cJSON *app, long long now);
static int act_list(cJSON **out)
{
    cJSON *names = all_units(NULL), *status = unit_status(names);
    cJSON_Delete(names);
    *out = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(*out, "apps");
    const cJSON *app;
    long long now = gw_now_ms();
    cJSON_ArrayForEach(app, apps_array()) {
        cJSON *view = public_app(app, status);
        const char *embed = cJSON_IsTrue(field(view, "listening")) ? cached_embed_state(app, now) : NULL;
        if (embed) cJSON_AddStringToObject(view, "embed", embed);
        cJSON_AddItemToArray(list, view);
    }
    cJSON_Delete(status);
    cJSON_AddItemToObject(*out, "discovered", cJSON_Duplicate(A.found, 1));
    cJSON_AddNumberToObject(*out, "baselineAt", cJSON_GetNumberValue(field(A.baseline, "createdAt")));
    cJSON_AddNumberToObject(*out, "nextScanInMs", (double)(A.next_scan > gw_now_ms() ? A.next_scan - gw_now_ms() : 0));
    cJSON *limits = cJSON_AddObjectToObject(*out, "limits");
    cJSON_AddNumberToObject(limits, "apps", APPS_MAX);
    cJSON_AddNumberToObject(limits, "treeBytes", APP_TREE_BYTES_MAX);
    cJSON_AddNumberToObject(limits, "treeFiles", APP_TREE_FILES_MAX);
    return 0;
}
static cJSON *version_list(const char *id);
static void add_change(cJSON *app, cJSON *record);
/* May the app's page be shown inside the gateway page (docs/96 §2)? The browser does not tell a page that a frame was
 * refused, so the gateway asks the app: one GET of its entry on 127.0.0.1, headers only (closed after them), 1 s in all,
 * at most once per 5 minutes per app. Not HEAD: found on 147, Python's http.server answers HEAD with a bare 501 while
 * its GET carries X-Frame-Options: DENY. "frame-options" or "csp" (frame-ancestors without *) mean no; "unknown" (no answer) still tries. */
#define EMBED_CHECK_MS (5LL * 60 * 1000)
#define EMBED_WAIT_MS 1000
static const char *header_value(const char *head, const char *name, char *out, size_t size)
{
    size_t n = strlen(name);
    for (const char *line = strchr(head, '\n'); line; line = strchr(line + 1, '\n')) {
        if (strncasecmp(line + 1, name, n) || line[1 + n] != ':') continue;
        const char *v = line + 2 + n, *end = v;
        while (*v == ' ' || *v == '\t') v++;
        end = v;
        while (*end && *end != '\r' && *end != '\n') end++;
        snprintf(out, size, "%.*s", (int)(end - v), v);
        return out;
    }
    return NULL;
}
static const char *embed_probe(unsigned port, const char *entry)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return "unknown";
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    long long until = gw_now_ms() + EMBED_WAIT_MS;
    char req[512], head[4097];
    size_t got = 0;
    int ok = 0;
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) && errno != EINPROGRESS) goto done;
    struct pollfd p = {fd, POLLOUT, 0};
    if (poll(&p, 1, EMBED_WAIT_MS) != 1) goto done;
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) || err) goto done;
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: 127.0.0.1:%u\r\nUser-Agent: gw-agent-apps\r\nConnection: close\r\n\r\n",
                     entry[0] == '/' ? entry : "/", port);
    if (n <= 0 || (size_t)n >= sizeof(req) || send(fd, req, (size_t)n, MSG_NOSIGNAL) != n) goto done;
    while (got < sizeof(head) - 1) {
        long long left = until - gw_now_ms();
        if (left <= 0) break;
        p.events = POLLIN;
        if (poll(&p, 1, (int)left) != 1) break;
        ssize_t r = recv(fd, head + got, sizeof(head) - 1 - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
        head[got] = 0;
        if (strstr(head, "\r\n\r\n")) break;
    }
    ok = got > 12 && !strncmp(head, "HTTP/", 5);
    /* Read a small page to its end, so the app does not log a reset connection every time the viewer opens. */
    for (size_t drained = 0; ok && drained < 64 * 1024;) {
        char sink[4096];
        long long left = until - gw_now_ms();
        p.events = POLLIN;
        if (left <= 0 || poll(&p, 1, (int)left) != 1) break;
        ssize_t r = recv(fd, sink, sizeof(sink), 0);
        if (r <= 0) break;
        drained += (size_t)r;
    }
done:
    close(fd);
    if (!ok) return "unknown";
    head[got] = 0;
    char value[1024];
    if (header_value(head, "x-frame-options", value, sizeof(value)) && value[0]) return "frame-options";
    if (header_value(head, "content-security-policy", value, sizeof(value))) {
        for (char *c = value; *c; c++) *c = (char)tolower((unsigned char)*c);
        char *fa = strstr(value, "frame-ancestors");
        if (fa) {
            char *end = strchr(fa, ';');
            if (end) *end = 0;
            /* Allowed: a lone star, or a source on the gateway page's port or on any port (host star or a named host, port
             * 8080 or star). The browser's host for the gateway is not known here, so any host on that port counts. 'self'
             * alone does not: the app is on another port, so another origin. */
            int allowed = 0;
            char *save = NULL, page_port[16];
            snprintf(page_port, sizeof(page_port), ":%d", g_port);
            for (char *w = strtok_r(fa + 15, " \t", &save); w; w = strtok_r(NULL, " \t", &save)) {
                if (!strcmp(w, "*")) allowed = 1;
                if (strncmp(w, "http://", 7) && strncmp(w, "https://", 8)) continue;
                char *host = strstr(w, "//") + 2, *slash = strchr(host, '/'), *colon;
                if (slash) *slash = 0;
                colon = strrchr(host, ':');
                if (colon && (!strcmp(colon, page_port) || !strcmp(colon, ":*"))) allowed = 1;
            }
            if (!allowed) return "csp";
        }
    }
    return "yes";
}
static const char *cached_embed_state(const cJSON *app, long long now)
{
    const cJSON *port = field(app, "port"), *seen = field(A.embed, js(app, "id"));
    if (!port || !seen || now - (long long)cJSON_GetNumberValue(field(seen, "at")) >= EMBED_CHECK_MS ||
        cJSON_GetNumberValue(field(seen, "port")) != port->valueint || strcmp(js(seen, "entry"), js(app, "entry"))) return NULL;
    return js(seen, "result");
}
static const char *embed_state(const cJSON *app, int listening)
{
    const cJSON *port = field(app, "port");
    if (!port || !listening) return "unknown";
    long long now = gw_now_ms();
    const char *cached = cached_embed_state(app, now);
    if (cached) return cached;
    const char *result = embed_probe((unsigned)port->valueint, js(app, "entry"));
    const char *id = js(app, "id");
    cJSON_DeleteItemFromObjectCaseSensitive(A.embed, id);
    cJSON *o = cJSON_AddObjectToObject(A.embed, id);
    cJSON_AddNumberToObject(o, "at", (double)now);
    cJSON_AddNumberToObject(o, "port", port->valueint);
    cJSON_AddStringToObject(o, "entry", js(app, "entry"));
    cJSON_AddStringToObject(o, "result", result);
    return result;
}
static void embed_forget(const char *id) { cJSON_DeleteItemFromObjectCaseSensitive(A.embed, id); }
static int isolation_enable(cJSON *app, const char **why);
static int save_isolation(const cJSON *app);
static int isolation_files_remove(const cJSON *units);
static const char *isolation_data(const cJSON *app, const char *user, int create, const cJSON *owners);
static int isolation_undo(const cJSON *app, const cJSON *units, const cJSON *before, const cJSON *owners);
static void isolation_set(cJSON *app, int on, const char *user, const char *error, const char *detail, cJSON *owners, int untested);
static void isolation_record(cJSON *app, int on, const char *error, int restored);
static void isolation_userdel(const char *user);
static cJSON *isolation_marks(const cJSON *app, const cJSON *before);
static int isolation_trial(const cJSON *app, const cJSON *before, const cJSON *previous);
static int isolation_restart(const cJSON *before);
static cJSON *active_units(const cJSON *app);
static int act_detail(const cJSON *app, cJSON **out)
{
    cJSON *names = all_units(app), *status = unit_status(names);
    cJSON_Delete(names);
    refresh_stats(app);
    *out = public_app(app, status);
    cJSON_Delete(status);
    cJSON_AddStringToObject(*out, "embed", embed_state(app, cJSON_IsTrue(field(*out, "listening"))));
    walk_t w = {0};
    w.list = cJSON_AddArrayToObject(*out, "files");
    int fd = open_tree(js(app, "dir"), &w);
    if (fd >= 0) { walk(fd, "", 0, &w); close(fd); }
    cJSON_AddBoolToObject(*out, "filesTruncated", w.truncated || cJSON_GetArraySize(w.list) >= LIST_FILES_MAX);
    cJSON_AddItemToObject(*out, "versions", version_list(js(app, "id")));
    return 0;
}
static int act_register(const cJSON *req, cJSON **out)
{
    if (cJSON_GetArraySize(apps_array()) >= APPS_MAX) return fail(out, 409, "已登记 32 个应用，达到上限");
    cJSON *app = NULL;
    char id[33];
    if (random_hex(id, 16)) return fail(out, 503, "无法生成应用 id");
    int status = validate(req, NULL, &app, out);
    if (!status) {
        cJSON_AddStringToObject(app, "id", id);
        const char *source = js(req, "source");
        cJSON_AddStringToObject(app, "source", !strcmp(source, "page") ? "page" : "cli");
        double now = (double)time(NULL) * 1000.0;
        cJSON_AddNumberToObject(app, "createdAt", now);
        cJSON_AddNumberToObject(app, "updatedAt", now);
        if (strcmp(source, "page") && js(app, "thread")[0]) {   /* deployed by Codex in a conversation: a card there (docs/96) */
            cJSON *record = cJSON_CreateObject();
            cJSON_AddStringToObject(record, "kind", "register");
            cJSON_AddStringToObject(record, "thread", js(app, "thread"));
            cJSON_AddNumberToObject(record, "at", now);
            add_change(app, record);
        }
        if (issue_credential(app, NULL)) status = fail(out, 503, "无法写入应用凭据");
    }
    if (!status) {
        cJSON_AddItemToArray(apps_array(), app);
        if (save("apps.json", A.registry)) {
            cJSON_DetachItemViaPointer(apps_array(), app);
            status = fail(out, 503, "无法保存登记表");
        } else {
            app = NULL;
            publish_tokens();
            rescan();
            cJSON *saved = app_find(id), *names = all_units(saved), *st = unit_status(names);
            cJSON_Delete(names);
            cJSON_Delete(*out);
            *out = cJSON_CreateObject();
            cJSON_AddItemToObject(*out, "app", public_app(saved, st));
            cJSON_Delete(st);
            char path[320];
            credential_path(id, path, sizeof(path));
            cJSON_AddStringToObject(*out, "credentialPath", path);
            if (strcmp(js(req, "source"), "page")) {   /* deployed by Codex: isolated by default; a page registration is switched on by the user */
                const char *why = NULL;
                int rc = isolation_enable(saved, &why);
                int saved_isolation = !save_isolation(saved);
                cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(*out, "app"));
                names = all_units(saved); st = unit_status(names);
                cJSON_Delete(names);
                cJSON_AddItemToObject(*out, "app", public_app(saved, st));
                cJSON_Delete(st);
                cJSON_AddStringToObject(*out, "isolation", !saved_isolation ? "pending: isolation could not be recorded; check the app's isolation status"
                    : rc == 0 ? "on: the service now runs as its own user; only its --data subdirectories are writable and it sees no devices"
                    : "off: the service did not run isolated (or cannot be isolated) and runs as before; see app.isolation.error");
            }
            cJSON_AddStringToObject(*out, "next", "Point EnvironmentFile= of the app's service at credentialPath (read-only: device values and history), "
                                                  "remove any GW_TOKEN copied into the app, then restart the service.");
        }
    }
    if (status) {
        char path[320];
        credential_path(id, path, sizeof(path));
        (void)unlink(path);
        snprintf(path, sizeof(path), "%s/%s", A.home, id);
        (void)rmdir(path);
    }
    cJSON_Delete(app);
    return status;
}
static int act_update(cJSON *app, const cJSON *req, cJSON **out)
{
    cJSON *next = NULL;
    int status = validate(req, app, &next, out);
    if (status) { cJSON_Delete(next); return status; }
    cJSON_DeleteItemFromObjectCaseSensitive(next, "updatedAt");
    cJSON_AddNumberToObject(next, "updatedAt", (double)time(NULL) * 1000.0);
    const char *thread = js(req, "thread");
    if (strcmp(js(req, "source"), "page") && thread[0]) {   /* changed by Codex in a conversation: which entries (docs/96) */
        const char *keys[] = {"name", "description", "dir", "units", "port", "entry", "data", "extraFiles"};
        cJSON *fields = cJSON_CreateArray();
        for (int i = 0; i < 8; i++) {
            const cJSON *a = field(app, keys[i]), *b = field(next, keys[i]);
            if (!(a && b ? cJSON_Compare(a, b, 1) : !a && !b)) cJSON_AddItemToArray(fields, cJSON_CreateString(keys[i]));
        }
        if (cJSON_GetArraySize(fields)) {
            cJSON *record = cJSON_CreateObject();
            cJSON_AddStringToObject(record, "kind", "update");
            cJSON_AddStringToObject(record, "thread", thread);
            cJSON_AddNumberToObject(record, "at", (double)time(NULL) * 1000.0);
            cJSON_AddItemToObject(record, "fields", fields);
            add_change(next, record);
        } else cJSON_Delete(fields);
    }
    const char *shape[] = {"dir", "units", "data"};
    int again = 0;
    for (int i = 0; i < 3; i++) if (!cJSON_Compare(field(app, shape[i]), field(next, shape[i]), 1)) again = 1;
    if (again && cJSON_IsTrue(field(field(app, "isolation"), "drift"))) {
        cJSON_Delete(next);
        return fail(out, 409, "请先关闭异常隔离并恢复原有服务设置");
    }
    again = again && isolated(app);
    cJSON *owners = again ? cJSON_Duplicate(field(field(app, "isolation"), "dataOwners"), 1) : NULL;
    if (again) {   /* the old shape first: its drop-ins go, its data goes back to its owners */
        (void)isolation_files_remove(field(app, "units"));
        (void)isolation_data(app, NULL, 0, owners);
    }
    embed_forget(js(app, "id"));
    cJSON_ReplaceItemViaPointer(apps_array(), app, next);
    if (again) {
        const char *why = NULL;
        cJSON_DeleteItemFromObjectCaseSensitive(next, "isolation");
        if (isolation_enable(next, &why) == 1) {   /* refused before anything was written: still drop what the old shape left */
            cJSON *before = active_units(next);
            (void)isolation_undo(next, field(next, "units"), before, owners);
            cJSON_Delete(before);
        }
    }
    cJSON_Delete(owners);
    if (again ? save_isolation(next) : save("apps.json", A.registry)) return fail(out, 503, "无法保存登记表");
    rescan();
    cJSON *names = all_units(next), *st = unit_status(names);
    cJSON_Delete(names);
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "app", public_app(next, st));
    cJSON_Delete(st);
    return 0;
}
static int act_control(const cJSON *app, const char *verb, cJSON **out)
{
    char msg[2048];
    int rc = systemctl(verb, field(app, "units"), msg, sizeof(msg));
    if (!strcmp(verb, "enable") || !strcmp(verb, "disable")) daemon_reload();
    embed_forget(js(app, "id"));
    cJSON *names = all_units(app), *st = unit_status(names);
    cJSON_Delete(names);
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "app", public_app(app, st));
    cJSON_Delete(st);
    if (rc) {
        cJSON_AddStringToObject(*out, "error", msg[0] ? msg : "systemctl 执行失败");
        return 502;
    }
    return 0;
}
static void redact(char *text)
{
    char token[GW_TOKEN_CAP];
    gw_token_copy(token);
    size_t length = strlen(token);
    if (length)
        for (char *p = strstr(text, token); p; p = strstr(p + length, token)) memset(p, '*', length);
    explicit_bzero(token, sizeof(token));
    for (char *p = strstr(text, APP_TOKEN_PREFIX); p; p = strstr(p + 4, APP_TOKEN_PREFIX)) {
        size_t n = strspn(p + 4, "0123456789abcdef");
        if (n >= 16) memset(p + 4, '*', n);
    }
}
static int act_logs(const cJSON *app, cJSON **out)
{
    const char *argv[APP_UNITS_MAX * 2 + 8];
    int n = 0;
    argv[n++] = A.journalctl;
    argv[n++] = "--no-pager";
    argv[n++] = "-o";
    argv[n++] = "short-iso";
    argv[n++] = "-n";
    argv[n++] = "200";
    const cJSON *u;
    cJSON_ArrayForEach(u, field(app, "units")) { argv[n++] = "-u"; argv[n++] = u->valuestring; }
    argv[n] = NULL;
    char *text = malloc(LOG_MAX);
    if (!text) return fail(out, 503, "内存不足");
    int rc = run(argv, text, LOG_MAX, CMD_TIMEOUT_MS);
    redact(text);
    *out = cJSON_CreateObject();
    cJSON_AddStringToObject(*out, "text", text);
    cJSON_AddBoolToObject(*out, "ok", rc == 0);
    free(text);
    return 0;
}
/* Read-only preview of a text file inside the app directory, opened component by component without links. */
static int act_file(const cJSON *app, const char *rel, cJSON **out)
{
    if (!clean_relative(rel)) return fail(out, 400, "文件路径无效");
    walk_t w = {0};
    int fd = open_tree(js(app, "dir"), &w);
    if (fd < 0) return fail(out, 404, "应用目录不存在");
    char buf[200], *save = NULL, *parts[32];
    int count = 0;
    snprintf(buf, sizeof(buf), "%s", rel);
    for (char *s = strtok_r(buf, "/", &save); s && count < 32; s = strtok_r(NULL, "/", &save)) parts[count++] = s;
    for (int i = 0; i < count && fd >= 0; i++) {
        int next = openat(fd, parts[i], (i + 1 < count ? O_DIRECTORY : 0) | O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        close(fd);
        fd = next;
    }
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) { if (fd >= 0) close(fd); return fail(out, 404, "文件不存在或不是普通文件"); }
    if ((size_t)st.st_size > PREVIEW_MAX) { close(fd); return fail(out, 413, "文件超过 256 KB，不提供预览"); }
    char *data = malloc((size_t)st.st_size + 1);
    ssize_t got = data ? pread(fd, data, (size_t)st.st_size, 0) : -1;
    close(fd);
    if (got < 0) { free(data); return fail(out, 503, "读取失败"); }
    data[got] = 0;
    if (memchr(data, 0, (size_t)got)) { free(data); return fail(out, 415, "不是文本文件"); }
    redact(data);
    *out = cJSON_CreateObject();
    cJSON_AddStringToObject(*out, "path", rel);
    cJSON_AddNumberToObject(*out, "size", (double)st.st_size);
    cJSON_AddStringToObject(*out, "text", data);
    free(data);
    return 0;
}
static int wait_settled(const cJSON *app, const cJSON *before);
static cJSON *credential_services(const cJSON *app)
{
    const cJSON *names = field(app, "units"), *u;
    const cJSON *previous = field(field(app, "credentialPending"), "services");
    cJSON *status = unit_status(names), *services = cJSON_CreateArray();
    cJSON_ArrayForEach(u, names) {
        const cJSON *unit = field(status, u->valuestring);
        if (!ends_with(u->valuestring, ".service")) continue;
        if (!unit) { cJSON_Delete(status); cJSON_Delete(services); return NULL; }
        if (!strcmp(js(unit, "active"), "active") || str_in(previous, u->valuestring))
            cJSON_AddItemToArray(services, cJSON_CreateString(u->valuestring));
    }
    cJSON_Delete(status);
    return services;
}
/* Keep the old digest valid until running services have picked up the new credential.
 * A new file is staged before committing the transition, so it can be installed again after a restart. */
static int stage_credential(cJSON *app, const char *staged, const cJSON *services)
{
    cJSON *pending = cJSON_CreateObject();
    if (!pending || !cJSON_AddStringToObject(pending, "previous", js(app, "tokenSha256")) ||
        !cJSON_AddItemToObject(pending, "services", cJSON_Duplicate(services, 1))) {
        cJSON_Delete(pending);
        return -1;
    }
    cJSON *digest = cJSON_DetachItemFromObjectCaseSensitive(app, "tokenSha256");
    cJSON *created = cJSON_DetachItemFromObjectCaseSensitive(app, "tokenCreatedAt");
    if (!issue_credential(app, staged) && cJSON_AddItemToObject(app, "credentialPending", pending)) {
        cJSON_Delete(digest);
        cJSON_Delete(created);
        return 0;
    }
    cJSON_Delete(pending);
    cJSON_DeleteItemFromObjectCaseSensitive(app, "credentialPending");
    cJSON_DeleteItemFromObjectCaseSensitive(app, "tokenSha256");
    cJSON_DeleteItemFromObjectCaseSensitive(app, "tokenCreatedAt");
    if (digest) cJSON_AddItemToObject(app, "tokenSha256", digest);
    if (created) cJSON_AddItemToObject(app, "tokenCreatedAt", created);
    (void)unlink(staged);
    return -1;
}
static int restart_credential_services(const cJSON *app, const cJSON *services)
{
    if (!cJSON_GetArraySize(services)) return 0;
    cJSON *before = unit_status(services);
    int error = systemctl("restart", services, NULL, 0) || wait_settled(app, services);
    cJSON *after = error ? NULL : unit_status(services);
    const cJSON *service;
    cJSON_ArrayForEach(service, services) {
        if (error) break;
        const cJSON *old = field(before, service->valuestring), *now = field(after, service->valuestring);
        if (!old || !now || strcmp(js(now, "active"), "active")) error = 1;
        else {
            const cJSON *pid = field(old, "pid");
            if (cJSON_IsNumber(pid) && pid->valuedouble > 0 &&
                pid->valuedouble == cJSON_GetNumberValue(field(now, "pid"))) error = 1;
        }
    }
    cJSON_Delete(before); cJSON_Delete(after);
    return error;
}
static int act_credential(cJSON *app, cJSON **out)
{
    cJSON *restart = credential_services(app);
    if (!restart) return fail(out, 502, "无法读取服务状态，凭据轮换已中止");
    char path[320], staged[320];
    credential_path(js(app, "id"), path, sizeof(path));
    snprintf(staged, sizeof(staged), "%s/%s/credential.next", A.home, js(app, "id"));
    if (!field(app, "credentialPending") && stage_credential(app, staged, restart)) {
        cJSON_Delete(restart);
        return fail(out, 503, "无法更新凭据");
    }
    /* A failed directory sync can leave a rename visible but not durable. Keep
     * the staged file and both digests; a retry must persist them before install. */
    if (save("apps.json", A.registry)) {
        cJSON_Delete(restart);
        return fail(out, 503, "凭据轮换尚未保存，请重试");
    }
    publish_tokens();
    /* The guard accepts either verified read-only digest during the durable transition. */
    if (isolated(app) && isolation_refresh_credential(app)) {
        cJSON_Delete(restart);
        return fail(out, 503, "无法更新隔离服务的凭据检查，旧凭据仍有效。请重试轮换");
    }
    size_t n;
    char *data = slurp(staged, 400, &n);
    int bad = !data || write_file(path, data, n, 0600);
    if (data) { explicit_bzero(data, n); free(data); }
    int started = cJSON_GetArraySize(restart);
    int restart_failed = !bad && restart_credential_services(app, restart);
    cJSON_Delete(restart);
    if (bad) return fail(out, 503, "新凭据尚未确认写入，旧凭据仍有效。请重试轮换");
    if (restart_failed) return fail(out, 502, "服务未全部恢复运行，旧凭据仍有效。请检查日志后重试轮换");
    cJSON *pending = cJSON_DetachItemFromObjectCaseSensitive(app, "credentialPending");
    if (save("apps.json", A.registry)) {
        cJSON_AddItemToObject(app, "credentialPending", pending);
        return fail(out, 503, "轮换结果尚未确认，请重试");
    }
    cJSON_Delete(pending);
    publish_tokens();
    (void)unlink(staged);
    if (isolated(app)) isolation_reconcile();
    cJSON *st = unit_status(field(app, "units"));
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "app", public_app(app, st));
    cJSON_AddNumberToObject(*out, "restarted", started);
    cJSON_Delete(st);
    return 0;
}

/* ── delete ── */
/* Units outside this app (registered or not) whose EnvironmentFile= names the file. Found 2026-11-10: two
 * Codex-made dashboards shared /etc/tp1608-dashboard.env; deleting one must not take the other's file. */
static cJSON *file_users(const cJSON *app, const char *path)
{
    cJSON *users = cJSON_CreateArray(), *names = cJSON_CreateArray(), *n;
    unit_names(names);
    cJSON_ArrayForEach(n, names) {
        if (str_in(field(app, "units"), n->valuestring)) continue;
        unit_info u;
        if (parse_unit(n->valuestring, &u)) continue;
        for (int i = 0; i < u.nenv; i++) if (!strcmp(u.env[i], path)) { cJSON_AddItemToArray(users, cJSON_CreateString(n->valuestring)); break; }
    }
    cJSON_Delete(names);
    const cJSON *other;
    cJSON_ArrayForEach(other, apps_array())
        if (other != app && strcmp(js(other, "id"), js(app, "id")) && str_in(field(other, "extraFiles"), path)) cJSON_AddItemToArray(users, cJSON_CreateString(js(other, "name")));
    return users;
}
static cJSON *delete_plan(const cJSON *app, int *status, const char **message)
{
    *status = 0;
    if (!app_files_safe(app)) {
        *status = 409; *message = "应用登记包含受保护的文件或链接，请先修正登记";
        return cJSON_CreateObject();
    }
    cJSON *plan = cJSON_CreateObject(), *units = cJSON_AddArrayToObject(plan, "units"), *paths = cJSON_AddArrayToObject(plan, "paths");
    const cJSON *u;
    cJSON_ArrayForEach(u, field(app, "units")) {
        char path[400];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", u->valuestring);
        cJSON_AddItemToArray(units, o);
        if (unit_file(u->valuestring, path, sizeof(path))) {
            cJSON *p = cJSON_CreateObject();
            cJSON_AddStringToObject(p, "path", path);
            cJSON_AddStringToObject(p, "kind", "unit");
            cJSON_AddItemToArray(paths, p);
        }
        snprintf(path, sizeof(path), "%s/%s.d", A.units, u->valuestring);
        struct stat st;
        if (!lstat(path, &st) && S_ISDIR(st.st_mode)) {
            cJSON *p = cJSON_CreateObject();
            cJSON_AddStringToObject(p, "path", path);
            cJSON_AddStringToObject(p, "kind", "unit-dropins");
            cJSON_AddItemToArray(paths, p);
        }
    }
    walk_t w = {0};
    int fd = open_tree(js(app, "dir"), &w);
    if (fd >= 0) {
        walk(fd, "", 0, &w);
        close(fd);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "path", js(app, "dir"));
        cJSON_AddStringToObject(p, "kind", "dir");
        cJSON_AddNumberToObject(p, "bytes", (double)w.bytes);
        cJSON_AddNumberToObject(p, "files", (double)w.files);
        cJSON_AddItemToArray(paths, p);
        if (w.mounts) { *status = 409; *message = "应用目录里有挂载点，不能删除"; }
        if (w.truncated) { *status = 409; *message = "应用目录太大或层级太深，不能自动删除"; }
    }
    if (isolated(app)) {
        char user[24];
        isolation_user(app, user, sizeof(user));
        cJSON_AddStringToObject(plan, "user", user);
    }
    cJSON *kept = cJSON_AddArrayToObject(plan, "kept");
    cJSON_ArrayForEach(u, field(app, "extraFiles")) {
        struct stat st;
        char path[300];
        int parent = extra_file(u->valuestring, path, &st);
        if (parent < 0) {
            if (errno != ENOENT) { *status = 409; *message = "目录外文件已变化，请重新查看应用登记"; }
            continue;
        }
        close(parent);
        if (!S_ISREG(st.st_mode)) continue;
        cJSON *users = file_users(app, u->valuestring);
        if (cJSON_GetArraySize(users)) {   /* another service still reads it: keep it */
            cJSON *k = cJSON_CreateObject();
            cJSON_AddStringToObject(k, "path", u->valuestring);
            cJSON_AddItemToObject(k, "usedBy", users);
            cJSON_AddItemToArray(kept, k);
            continue;
        }
        cJSON_Delete(users);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "path", u->valuestring);
        cJSON_AddStringToObject(p, "kind", "file");
        cJSON_AddNumberToObject(p, "bytes", (double)st.st_size);
        cJSON_AddItemToArray(paths, p);
    }
    char cred[320];
    credential_path(js(app, "id"), cred, sizeof(cred));
    cJSON_AddStringToObject(plan, "credential", cred);
    cJSON *versions = version_list(js(app, "id"));
    cJSON_AddNumberToObject(plan, "versions", cJSON_GetArraySize(versions));
    cJSON_Delete(versions);
    if (field(app, "port")) cJSON_AddNumberToObject(plan, "port", field(app, "port")->valueint);
    char *json = cJSON_PrintUnformatted(plan);
    unsigned char d[32];
    char fp[33];
    if (json && !sha256(json, strlen(json), d)) { hex(d, 16, fp); cJSON_AddStringToObject(plan, "fingerprint", fp); }
    free(json);
    return plan;
}
/* A deleted app leaves its name and the records that have conversation cards, so those cards say
 * "deleted" instead of vanishing. At most TOMBSTONES_MAX, the oldest go first (docs/96). */
#define TOMBSTONES_MAX 64
static void tombstone(const cJSON *app)
{
    cJSON *keep = cJSON_CreateArray();
    const cJSON *c;
    cJSON_ArrayForEach(c, field(app, "changes")) if (js(c, "turnId")[0]) cJSON_AddItemToArray(keep, cJSON_Duplicate(c, 1));
    if (!cJSON_GetArraySize(keep)) { cJSON_Delete(keep); return; }
    cJSON *list = cJSON_GetObjectItemCaseSensitive(A.registry, "removed");
    if (!cJSON_IsArray(list)) { cJSON_DeleteItemFromObjectCaseSensitive(A.registry, "removed"); list = cJSON_AddArrayToObject(A.registry, "removed"); }
    cJSON *t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "id", js(app, "id"));
    cJSON_AddStringToObject(t, "name", js(app, "name"));
    cJSON_AddNumberToObject(t, "deletedAt", (double)time(NULL) * 1000.0);
    cJSON_AddItemToObject(t, "changes", keep);
    cJSON_AddItemToArray(list, t);
    while (cJSON_GetArraySize(list) > TOMBSTONES_MAX) cJSON_DeleteItemFromArray(list, 0);
}
static int units_confirmed_stopped(const cJSON *names)
{
    cJSON *status = unit_status(names);
    const cJSON *u;
    int stopped = 1;
    cJSON_ArrayForEach(u, names) {
        const cJSON *state = field(status, u->valuestring);
        const char *active = js(state, "active");
        if ((strcmp(active, "inactive") && strcmp(active, "failed")) ||
            cJSON_GetNumberValue(field(state, "pid")) != 0) { stopped = 0; break; }
    }
    cJSON_Delete(status);
    return stopped;
}
static int delete_stop(const cJSON *app)
{
    const cJSON *names = field(app, "units"), *u;
    cJSON *status = unit_status(names), *targets = cJSON_CreateArray();
    int error = !targets;
    cJSON_ArrayForEach(u, names) {
        const cJSON *state = field(status, u->valuestring);
        if (!state) { error = 1; break; }
        if (strcmp(js(state, "load"), "not-found") || strcmp(js(state, "active"), "inactive"))
            cJSON_AddItemToArray(targets, cJSON_CreateString(u->valuestring));
    }
    cJSON_Delete(status);
    if (!error && cJSON_GetArraySize(targets)) {
        if (systemctl("stop", targets, NULL, 0) || !units_confirmed_stopped(targets)) error = 1;
        if (!error && (systemctl("disable", targets, NULL, 0) || daemon_reload())) error = 2;
    }
    cJSON_Delete(targets);
    return error;
}
static int act_delete(cJSON *app, const cJSON *req, int confirm, cJSON **out)
{
    int status;
    const char *message = "";
    cJSON *plan = delete_plan(app, &status, &message);
    if (!confirm) {
        *out = plan;
        if (status) cJSON_AddStringToObject(plan, "blocked", message);
        return 0;
    }
    if (status) { cJSON_Delete(plan); return fail(out, status, message); }
    if (strcmp(js(req, "fingerprint"), js(plan, "fingerprint"))) { cJSON_Delete(plan); return fail(out, 409, "应用内容已变化，请重新查看删除清单后再确认"); }
    int listening = field(app, "port") && port_listening((unsigned)field(app, "port")->valueint, NULL);
    int stop = delete_stop(app);
    if (stop) {
        cJSON_Delete(plan);
        return fail(out, 502, stop == 1 ? "无法确认应用服务已停止，删除已中止" : "无法取消服务开机自启，删除已中止");
    }
    cJSON *removed = cJSON_CreateArray(), *failed = cJSON_CreateArray();
    const cJSON *p;
    cJSON_ArrayForEach(p, field(plan, "paths")) {
        const char *path = js(p, "path"), *kind = js(p, "kind");
        int error;
        if (!strcmp(kind, "dir") || !strcmp(kind, "unit-dropins")) {
            char parent[300];
            snprintf(parent, sizeof(parent), "%s", path);
            char *slash = strrchr(parent, '/');
            *slash = 0;
            int pfd = open_absolute_dir(parent[0] ? parent : "/");
            struct stat st;
            if (pfd < 0 || fstatat(pfd, slash + 1, &st, AT_SYMLINK_NOFOLLOW)) error = errno != ENOENT;
            else error = remove_tree(pfd, slash + 1, st.st_dev, 0);
            if (pfd >= 0) close(pfd);
        } else if (!strcmp(kind, "file")) {
            char pinned[300];
            struct stat st;
            int parent = extra_file(path, pinned, &st);
            error = parent < 0 ? errno != ENOENT : unlink(pinned) && errno != ENOENT;
            if (parent >= 0) close(parent);
        } else error = unlink(path) && errno != ENOENT;
        cJSON_AddItemToArray(error ? failed : removed, cJSON_CreateString(path));
    }
    (void)daemon_reload();
    if (cJSON_GetArraySize(failed)) {
        cJSON_Delete(plan);
        *out = cJSON_CreateObject();
        cJSON_AddItemToObject(*out, "removed", removed);
        cJSON_AddItemToObject(*out, "failed", failed);
        cJSON_AddBoolToObject(*out, "deleted", 0);
        rescan();
        return 207;
    }
    char sink[256];
    const char *argv[APP_UNITS_MAX + 4];
    int n = 0;
    argv[n++] = A.systemctl;
    argv[n++] = "reset-failed";
    argv[n++] = "--";
    cJSON_ArrayForEach(p, field(app, "units")) argv[n++] = p->valuestring;
    argv[n] = NULL;
    (void)run(argv, sink, sizeof(sink), CMD_TIMEOUT_MS);
    const cJSON *old_records = field(A.registry, "removed");
    cJSON *records = cJSON_Duplicate(old_records, 1);
    if (old_records && !records) {
        cJSON_Delete(removed); cJSON_Delete(failed); cJSON_Delete(plan);
        return fail(out, 503, "登记仍保留，请重新查看删除清单后重试");
    }
    cJSON_DetachItemViaPointer(apps_array(), app);
    tombstone(app);
    if (save("apps.json", A.registry)) {
        cJSON_AddItemToArray(apps_array(), app);
        cJSON_DeleteItemFromObjectCaseSensitive(A.registry, "removed");
        if (records) cJSON_AddItemToObject(A.registry, "removed", records);
        cJSON_Delete(removed); cJSON_Delete(failed); cJSON_Delete(plan);
        return fail(out, 503, "登记仍保留，请重新查看删除清单后重试");
    }
    cJSON_Delete(records);
    publish_tokens();
    int hfd = open(A.home, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct stat hst;
    if (hfd < 0 || fstat(hfd, &hst) || remove_tree(hfd, js(app, "id"), hst.st_dev, 0)) {
        char dir[320];
        snprintf(dir, sizeof(dir), "%s/%s", A.home, js(app, "id"));
        cJSON_AddItemToArray(failed, cJSON_CreateString(dir));
    }
    if (hfd >= 0) close(hfd);
    if (isolated(app) || cJSON_IsTrue(field(field(app, "isolation"), "drift"))) {
        char user[24];
        isolation_user(app, user, sizeof(user));
        isolation_userdel(user);
    }
    cJSON_DeleteItemFromObjectCaseSensitive(A.stats, js(app, "id"));
    cJSON_DeleteItemFromObjectCaseSensitive(A.embed, js(app, "id"));
    cJSON_Delete(app);
    int released = 1;
    if (listening) {
        unsigned port = (unsigned)field(plan, "port")->valueint;
        for (int i = 0; i < 30 && (released = !port_listening(port, NULL)) == 0; i++) {
            struct pollfd none = {-1, 0, 0};
            poll(&none, 0, 100);
        }
    }
    cJSON_Delete(plan);
    rescan();
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "removed", removed);
    cJSON_AddItemToObject(*out, "failed", failed);
    cJSON_AddBoolToObject(*out, "portReleased", released);
    cJSON_AddBoolToObject(*out, "deleted", 1);
    return cJSON_GetArraySize(failed) ? 207 : 0;
}

/* ── discovered programs ── */
static const cJSON *found_by_key(const char *key)
{
    const cJSON *c;
    cJSON_ArrayForEach(c, A.found) if (!strcmp(js(c, "key"), key)) return c;
    return NULL;
}
static int act_ignore(const char *key, int ignore, cJSON **out)
{
    if (!valid_text(key, 300, 0) || (strncmp(key, "unit:", 5) && strncmp(key, "port:", 5) && strncmp(key, "cron:", 5))) return fail(out, 400, "条目无效");
    cJSON *items = cJSON_GetObjectItemCaseSensitive(A.ignored, "items");
    if (!items) items = cJSON_AddArrayToObject(A.ignored, "items");
    if (ignore && !str_in(items, key)) {
        if (cJSON_GetArraySize(items) >= IGNORED_MAX) return fail(out, 409, "忽略列表已满");
        cJSON_AddItemToArray(items, cJSON_CreateString(key));
    }
    if (!ignore) {
        for (int i = cJSON_GetArraySize(items) - 1; i >= 0; i--)
            if (!strcmp(cJSON_GetArrayItem(items, i)->valuestring, key)) cJSON_DeleteItemFromArray(items, i);
    }
    if (save("ignored.json", A.ignored)) return fail(out, 503, "无法保存忽略列表");
    cJSON *c;
    cJSON_ArrayForEach(c, A.found) if (!strcmp(js(c, "key"), key)) cJSON_ReplaceItemInObjectCaseSensitive(c, "ignored", cJSON_CreateBool(ignore));
    return act_list(out);
}
/* Prefill for registering a discovered service: its directory, units, port and environment files. */
static int act_adopt(const char *key, cJSON **out)
{
    const cJSON *c = found_by_key(key);
    if (!c) return fail(out, 404, "没有这个未登记的程序，请重新检查");
    if (strcmp(js(c, "kind"), "service")) return fail(out, 409, "这个程序不是系统服务，请让 Codex 把它做成系统服务后再登记");
    const char *unit = js(c, "unit");
    unit_info u;
    if (parse_unit(unit, &u)) return fail(out, 404, "服务定义已不存在");
    char dir[240] = "";
    struct stat st;
    if (u.workdir[0] && clean_path(u.workdir) && !lstat(u.workdir, &st) && S_ISDIR(st.st_mode)) snprintf(dir, sizeof(dir), "%s", u.workdir);
    if (!dir[0]) {
        char exec[256], *save = NULL;
        snprintf(exec, sizeof(exec), "%s", u.exec);
        for (char *t = strtok_r(exec, " \t", &save); t && !dir[0]; t = strtok_r(NULL, " \t", &save)) {
            if (t[0] != '/' || !inside_list(t, A.user_roots, 1) || !clean_path(t) || lstat(t, &st)) continue;
            snprintf(dir, sizeof(dir), "%s", t);
            if (!S_ISDIR(st.st_mode)) { char *slash = strrchr(dir, '/'); if (slash) *slash = 0; }
        }
    }
    *out = cJSON_CreateObject();
    cJSON_AddStringToObject(*out, "name", u.description[0] ? u.description : unit);
    cJSON_AddStringToObject(*out, "description", "");
    cJSON_AddStringToObject(*out, "dir", dir);
    cJSON *units = cJSON_AddArrayToObject(*out, "units");
    cJSON_AddItemToArray(units, cJSON_CreateString(unit));
    char timer[128], path[400];
    if (ends_with(unit, ".service") && strlen(unit) < 100) {
        snprintf(timer, sizeof(timer), "%.*s.timer", (int)(strlen(unit) - 8), unit);
        if (unit_file(timer, path, sizeof(path)) && !registered_unit(timer)) cJSON_AddItemToArray(units, cJSON_CreateString(timer));
    }
    const cJSON *ports = field(c, "ports"), *p = cJSON_GetArrayItem(ports, 0);
    if (p) cJSON_AddNumberToObject(*out, "port", cJSON_GetNumberValue(field(p, "port")));
    cJSON_AddStringToObject(*out, "entry", p ? "/" : "");
    cJSON *extra = cJSON_AddArrayToObject(*out, "extraFiles");
    for (int i = 0; i < u.nenv; i++) cJSON_AddItemToArray(extra, cJSON_CreateString(u.env[i]));
    cJSON_AddArrayToObject(*out, "data");
    cJSON_AddBoolToObject(*out, "fullToken", cJSON_IsTrue(field(c, "fullToken")));
    return 0;
}

/* ── export: directory (without data subdirectories and caches), units, extra files without GW_TOKEN lines ── */
static int package_open(const char *id, gw_file *file)
{
    if (!A.on) return -404;
    const cJSON *app = app_find(id);
    if (!app) return -404;
    if (!app_files_safe(app)) return -409;
    refresh_stats(app);   /* Keep the existing check for credentials in app files left out of the archive. */
    if (cJSON_IsTrue(field(field(A.stats, js(app, "id")), "fullToken"))) return -409;
    char nonce[33];
    if (random_hex(nonce, 16)) return -503;
    int out = open(A.home, O_TMPFILE | O_RDWR | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0) {
        if (errno != EOPNOTSUPP && errno != EINVAL && errno != EISDIR) return -503;
        char archive[400];
        snprintf(archive, sizeof(archive), "%s/export-XXXXXX", A.home);
        out = mkostemp(archive, O_CLOEXEC);
        if (out < 0) return -503;
        if (unlink(archive)) { close(out); return -503; }
    }
    int writer = fcntl(out, F_DUPFD_CLOEXEC, 0);
    gzFile gz = writer < 0 ? NULL : gzdopen(writer, "wb6");
    if (!gz) {
        if (writer >= 0) close(writer);
        close(out);
        return -503;
    }
    int error = 0;
    cJSON *meta = public_app(app, NULL);
    cJSON_DeleteItemFromObjectCaseSensitive(meta, "credential");
    cJSON_DeleteItemFromObjectCaseSensitive(meta, "stats");
    cJSON_AddNumberToObject(meta, "exportedAt", (double)time(NULL) * 1000.0);
    cJSON_AddStringToObject(meta, "format", "gw-app-export-1");
    char *json = cJSON_Print(meta);
    cJSON_Delete(meta);
    if (!json || tar_data(gz, "app.json", json, strlen(json), 0644)) error = 1;
    free(json);
    walk_t w = {0};
    int fd = open_tree(js(app, "dir"), &w);
    if (fd < 0) error = 1;
    else {
        w.skip = field(app, "data");
        w.skip_caches = 1;
        w.tar = gz;
        w.tar_prefix = "files";
        walk(fd, "", 0, &w);
        close(fd);
        if (w.tar_error || w.mounts || w.truncated) error = 1;
    }
    const cJSON *u;
    cJSON_ArrayForEach(u, field(app, "units")) {
        char path[400], name[200];
        size_t n = 0;
        if (!unit_file(u->valuestring, path, sizeof(path))) { error = 1; continue; }
        char *data = slurp(path, 64 * 1024, &n);
        snprintf(name, sizeof(name), "units/%s", u->valuestring);
        if (!data || tar_data(gz, name, data, n, 0644)) error = 1;
        free(data);
    }
    cJSON_ArrayForEach(u, field(app, "extraFiles")) {
        size_t n = 0;
        char path[300], name[300];
        struct stat st;
        int parent = extra_file(u->valuestring, path, &st);
        char *data = parent >= 0 ? slurp(path, 1024 * 1024, &n) : NULL;
        if (parent >= 0) close(parent);
        if (!data || memchr(data, 0, n)) { free(data); error = 1; continue; }
        char *keep = malloc(n + 1), *save = NULL;
        size_t used = 0;
        for (char *line = keep ? strtok_r(data, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
            const char *t = line + strspn(line, " \t");
            if (!strncmp(t, "GW_TOKEN=", 9) || !strncmp(t, "export GW_TOKEN=", 16)) continue;
            size_t l = strlen(line);
            memcpy(keep + used, line, l);
            used += l;
            keep[used++] = '\n';
        }
        snprintf(name, sizeof(name), "extra%s", u->valuestring);
        if (!keep || tar_data(gz, name, keep, used, 0600)) error = 1;
        explicit_bzero(data, n);
        free(data);
        free(keep);
    }
    char zero[1024] = {0};
    if (gzwrite(gz, zero, sizeof(zero)) != (int)sizeof(zero)) error = 1;
    if (gzclose(gz) != Z_OK) error = 1;
    if (error) {
        close(out);
        return w.files > APP_TREE_FILES_MAX || w.bytes > APP_TREE_BYTES_MAX ? -413 : -503;
    }
    /* Scan decompressed archive bytes, including member names, metadata and link targets. */
    if (lseek(out, 0, SEEK_SET) < 0) { close(out); return -503; }
    int reader = fcntl(out, F_DUPFD_CLOEXEC, 0);
    gzFile in = reader < 0 ? NULL : gzdopen(reader, "rb");
    if (!in) { if (reader >= 0) close(reader); close(out); return -503; }
    char token[GW_TOKEN_CAP];
    gw_token_copy(token);
    int scan = archive_scan_token(in, token);
    char current[GW_TOKEN_CAP];
    gw_token_copy(current);
    if (strcmp(token, current) && scan == 0) scan = 1;
    explicit_bzero(token, sizeof(token));
    explicit_bzero(current, sizeof(current));
    if (gzclose(in) != Z_OK && scan == 0) scan = -1;
    if (scan) { close(out); return scan > 0 ? -409 : -503; }
    struct stat st;
    if (lseek(out, 0, SEEK_SET) < 0 || fstat(out, &st) || st.st_size <= 0) { close(out); return -503; }
    memset(file, 0, sizeof(*file));
    memcpy(file->id, nonce, sizeof(file->id));
    snprintf(file->name, sizeof(file->name), "app-%s.tar.gz", id);
    snprintf(file->mime, sizeof(file->mime), "application/gzip");
    file->size = (size_t)st.st_size;
    return out;
}

/* ── versions, change records, rollback and the read-only credential switch (docs/95 §6.3, §7) ── */
#define VERSIONS_KEEP 5
#define VERSIONS_BYTES_MAX (256ull * 1024u * 1024u)
#define VERSION_FREE_MIN (512ull * 1024u * 1024u)
#define CHANGES_KEEP 50
/* 3: complete walks, links, owners and long names. Older snapshots cannot prove completeness. */
#define VERSION_FORMAT 3
#define PENDING_MAX_AGE_MS (2LL * 3600 * 1000)
#define CONTEXT_FILES_MAX 200
static const char *pinned_app;
static int pinned_seq;
static int archive_sound(const char *archive);
static void versions_dir(const char *id, char *out, size_t size) { snprintf(out, size, "%s/%s/versions", A.home, id); }
static double now_ms(void) { return (double)time(NULL) * 1000.0; }
/* What a version holds, file by file: the directory (without data subdirectories and caches), units, extra files. */
static cJSON *manifest(const cJSON *app, walk_t *out)
{
    cJSON *m = cJSON_CreateObject(), *files = cJSON_AddObjectToObject(m, "files"), *units = cJSON_AddObjectToObject(m, "units"),
          *extra = cJSON_AddObjectToObject(m, "extra");
    walk_t w = {0};
    int fd = open_tree(js(app, "dir"), &w);
    if (fd >= 0) {
        w.skip = field(app, "data");
        w.skip_caches = 1;
        w.hashes = files;
        walk(fd, "", 0, &w);
        close(fd);
    }
    const cJSON *u;
    cJSON_ArrayForEach(u, field(app, "units")) {
        char path[400], digest[65];
        if (unit_file(u->valuestring, path, sizeof(path)) && !path_sha(path, digest)) cJSON_AddStringToObject(units, u->valuestring, digest);
    }
    cJSON_ArrayForEach(u, field(app, "extraFiles")) {
        char digest[65], path[300];
        struct stat st;
        int parent = extra_file(u->valuestring, path, &st);
        if (parent < 0) continue;
        if (!path_sha(path, digest)) cJSON_AddStringToObject(extra, u->valuestring, digest);
        close(parent);
    }
    cJSON_AddNumberToObject(m, "bytes", (double)w.bytes);
    cJSON_AddNumberToObject(m, "fileCount", (double)w.files);
    if (out) *out = w;
    if (fd < 0 && out) out->truncated = 1;
    return m;
}
static cJSON *active_units(const cJSON *app)
{
    cJSON *names = all_units(app), *status = unit_status(names), *active = cJSON_CreateArray();
    const cJSON *u;
    cJSON_ArrayForEach(u, names) if (!strcmp(js(field(status, u->valuestring), "active"), "active")) cJSON_AddItemToArray(active, cJSON_CreateString(u->valuestring));
    cJSON_Delete(names);
    cJSON_Delete(status);
    return active;
}
static cJSON *load_version(const char *id, int seq)
{
    char dir[300], path[340];
    versions_dir(id, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/%d.json", dir, seq);
    size_t n = 0;
    char *data = slurp(path, 8u * 1024u * 1024u, &n);
    cJSON *v = data ? gw_json_parse(data, n) : NULL;
    free(data);
    return v;
}
static void remove_version(const char *id, int seq)
{
    char dir[300], path[340];
    versions_dir(id, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s/%d.tar.gz", dir, seq);
    (void)unlink(path);
    snprintf(path, sizeof(path), "%s/%d.json", dir, seq);
    (void)unlink(path);
}
static int version_restorable(const cJSON *version, const char *dir, int seq)
{
    char path[360];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%d.tar.gz", dir, seq);
    return cJSON_GetNumberValue(field(version, "format")) == VERSION_FORMAT &&
           strlen(js(version, "archiveSha256")) == 64 && !lstat(path, &st) && S_ISREG(st.st_mode);
}
/* Versions of one app, oldest first (no manifests). */
static cJSON *version_list(const char *id)
{
    char dir[300];
    versions_dir(id, dir, sizeof(dir));
    cJSON *list = cJSON_CreateArray();
    DIR *d = opendir(dir);
    struct dirent *e;
    int seqs[64], n = 0;
    while (d && n < 64 && (e = readdir(d))) {
        int seq;
        char tail[8];
        if (sscanf(e->d_name, "%d.%7s", &seq, tail) == 2 && !strcmp(tail, "json") && seq > 0) seqs[n++] = seq;
    }
    if (d) closedir(d);
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) if (seqs[j] < seqs[i]) { int x = seqs[i]; seqs[i] = seqs[j]; seqs[j] = x; }
    for (int i = 0; i < n; i++) {
        cJSON *v = load_version(id, seqs[i]);
        if (!v) continue;
        cJSON_DeleteItemFromObjectCaseSensitive(v, "manifest");
        cJSON_AddBoolToObject(v, "restorable", version_restorable(v, dir, seqs[i]));
        cJSON_AddItemToArray(list, v);
    }
    return list;
}
static int pending_version(const cJSON *app, int seq)
{
    const cJSON *p;
    cJSON_ArrayForEach(p, field(app, "pending")) if ((int)cJSON_GetNumberValue(field(p, "seq")) == seq) return 1;
    return 0;
}
/* Five versions per app, 256 MiB for all of them; the newest version and pending ones stay. */
static void prune_versions(const char *keep_id, int keep_seq)
{
    const cJSON *app;
    cJSON_ArrayForEach(app, apps_array()) {
        cJSON *list = version_list(js(app, "id"));
        int count = cJSON_GetArraySize(list);
        const cJSON *v;
        cJSON_ArrayForEach(v, list) {
            int seq = (int)cJSON_GetNumberValue(field(v, "seq"));
            if (count <= VERSIONS_KEEP) break;
            if (pinned_app && !strcmp(js(app, "id"), pinned_app) && seq == pinned_seq) continue;
            if ((!strcmp(js(app, "id"), keep_id) && seq == keep_seq) || pending_version(app, seq)) continue;
            remove_version(js(app, "id"), seq);
            count--;
        }
        cJSON_Delete(list);
    }
    for (int round = 0; round < 64; round++) {
        double total = 0, oldest = 0;
        const char *victim = NULL;
        int victim_seq = 0;
        cJSON *all = cJSON_CreateArray();
        cJSON_ArrayForEach(app, apps_array()) {
            cJSON *list = version_list(js(app, "id")), *v;
            cJSON_ArrayForEach(v, list) {
                int seq = (int)cJSON_GetNumberValue(field(v, "seq"));
                total += cJSON_GetNumberValue(field(v, "bytes"));
                if (pinned_app && !strcmp(js(app, "id"), pinned_app) && seq == pinned_seq) continue;
                if ((!strcmp(js(app, "id"), keep_id) && seq == keep_seq) || pending_version(app, seq)) continue;
                double at = cJSON_GetNumberValue(field(v, "createdAt"));
                if (!victim || at < oldest) { victim = js(app, "id"); victim_seq = seq; oldest = at; }
            }
            cJSON_AddItemToArray(all, list);
        }
        int over = total > (double)VERSIONS_BYTES_MAX && victim;
        if (over) remove_version(victim, victim_seq);
        cJSON_Delete(all);
        if (!over) break;
    }
}
static void set_number(cJSON *o, const char *key, double value)
{
    cJSON_DeleteItemFromObjectCaseSensitive(o, key);
    cJSON_AddNumberToObject(o, key, value);
}
/* The registry counter can lag behind an archive left by an interrupted save. */
static int next_version(const cJSON *app, const char *dir)
{
    const cJSON *counter = field(app, "versionSeq");
    int last = cJSON_IsNumber(counter) && counter->valueint > 0 ? counter->valueint : 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    const struct dirent *e;
    while ((e = readdir(d))) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        char *suffix;
        long seq = strtol(e->d_name, &suffix, 10);
        if (seq > last && seq <= INT_MAX &&
            (!strcmp(suffix, ".json") || !strcmp(suffix, ".tar.gz"))) last = (int)seq;
    }
    closedir(d);
    return last < INT_MAX ? last + 1 : 0;
}
/* Saves the app as it is now. 0 and *seq on success; 413 too large, 507 too little free space, 503 failure. */
static int snapshot(cJSON *app, const char *kind, const char *thread, int *seq_out)
{
    walk_t w = {0};
    if (!app_files_safe(app)) return 409;
    cJSON *m = manifest(app, &w);
    if (w.truncated || w.mounts || w.files > APP_TREE_FILES_MAX || w.bytes > APP_TREE_BYTES_MAX) { cJSON_Delete(m); return 413; }
    struct statvfs vfs;
    if (statvfs(A.home, &vfs) || (unsigned long long)vfs.f_bavail * vfs.f_frsize < VERSION_FREE_MIN + w.bytes) { cJSON_Delete(m); return 507; }
    char base[300], dir[300], tar[360], json_path[360];
    snprintf(base, sizeof(base), "%s/%s", A.home, js(app, "id"));
    versions_dir(js(app, "id"), dir, sizeof(dir));
    if ((mkdir(base, 0700) && errno != EEXIST) || (mkdir(dir, 0700) && errno != EEXIST)) { cJSON_Delete(m); return 503; }
    int seq = next_version(app, dir);
    if (!seq) { cJSON_Delete(m); return 503; }
    snprintf(tar, sizeof(tar), "%s/%d.tar.gz", dir, seq);
    snprintf(json_path, sizeof(json_path), "%s/%d.json", dir, seq);
    int archive = open(tar, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (archive < 0) { cJSON_Delete(m); return 503; }
    int stream = fcntl(archive, F_DUPFD_CLOEXEC, 0);
    gzFile gz = stream >= 0 ? gzdopen(stream, "wb6") : NULL;
    if (!gz && stream >= 0) close(stream);
    int error = !gz;
    if (gz) {
        walk_t t = {0};
        int fd = open_tree(js(app, "dir"), &t);
        if (fd < 0) error = 1;
        else {
            t.skip = field(app, "data");
            t.skip_caches = 1;
            t.tar = gz;
            t.tar_prefix = "files";
            walk(fd, "", 0, &t);
            close(fd);
            error |= t.tar_error || t.mounts || t.truncated;
        }
        const cJSON *u;
        cJSON_ArrayForEach(u, field(app, "units")) {
            char path[400], name[200];
            if (!unit_file(u->valuestring, path, sizeof(path))) { error = 1; continue; }
            snprintf(name, sizeof(name), "units/%s", u->valuestring);
            if (tar_path(gz, name, path)) error = 1;
        }
        cJSON_ArrayForEach(u, field(app, "extraFiles")) {
            char name[300], path[300];
            struct stat st;
            int parent = extra_file(u->valuestring, path, &st);
            snprintf(name, sizeof(name), "extra%s", u->valuestring);
            if (parent < 0 || tar_path(gz, name, path)) error = 1;
            if (parent >= 0) close(parent);
        }
        char zero[1024] = {0};
        if (gzwrite(gz, zero, sizeof(zero)) != (int)sizeof(zero)) error = 1;
        if (gzclose(gz) != Z_OK) error = 1;
    }
    struct stat st;
    if (!error && (fsync(archive) || fstat(archive, &st))) error = 1;
    if (close(archive)) error = 1;
    if (error || !archive_sound(tar)) { (void)unlink(tar); cJSON_Delete(m); return 503; }
    cJSON *v = cJSON_CreateObject();
    char digest[65];
    if (path_sha(tar, digest)) { (void)unlink(tar); cJSON_Delete(m); cJSON_Delete(v); return 503; }
    cJSON_AddStringToObject(v, "archiveSha256", digest);
    cJSON_AddNumberToObject(v, "seq", seq);
    cJSON_AddNumberToObject(v, "format", VERSION_FORMAT);
    cJSON_AddStringToObject(v, "kind", kind);
    if (thread && thread[0]) cJSON_AddStringToObject(v, "thread", thread);
    cJSON_AddNumberToObject(v, "createdAt", now_ms());
    cJSON_AddNumberToObject(v, "bytes", (double)st.st_size);
    cJSON_AddItemToObject(v, "active", active_units(app));
    cJSON_AddItemToObject(v, "manifest", m);
    char *json = cJSON_PrintUnformatted(v);
    cJSON_Delete(v);
    int bad = !json || write_file(json_path, json, strlen(json), 0600);
    free(json);
    if (bad) { (void)unlink(tar); return 503; }
    set_number(app, "versionSeq", seq);
    *seq_out = seq;
    prune_versions(js(app, "id"), seq);
    return 0;
}
static void diff_section(const cJSON *before, const cJSON *after, const char *prefix, cJSON *added, cJSON *modified, cJSON *removed)
{
    const cJSON *e;
    char name[1100];
    cJSON_ArrayForEach(e, after) {
        const cJSON *old = field(before, e->string);
        snprintf(name, sizeof(name), "%s%s", prefix, e->string);
        if (!old) cJSON_AddItemToArray(added, cJSON_CreateString(name));
        else if (strcmp(old->valuestring, e->valuestring)) cJSON_AddItemToArray(modified, cJSON_CreateString(name));
    }
    cJSON_ArrayForEach(e, before) {
        snprintf(name, sizeof(name), "%s%s", prefix, e->string);
        if (!field(after, e->string)) cJSON_AddItemToArray(removed, cJSON_CreateString(name));
    }
}
static void app_state(const cJSON *app, cJSON *record)
{
    cJSON *names = all_units(app), *status = unit_status(names), *view = public_app(app, status);
    cJSON_AddStringToObject(record, "state", js(view, "state"));
    cJSON_AddBoolToObject(record, "listening", cJSON_IsTrue(field(view, "listening")));
    cJSON_Delete(view);
    cJSON_Delete(status);
    cJSON_Delete(names);
}
static void add_change(cJSON *app, cJSON *record)
{
    cJSON *changes = cJSON_GetObjectItemCaseSensitive(app, "changes");
    if (!changes) changes = cJSON_AddArrayToObject(app, "changes");
    cJSON_InsertItemInArray(changes, 0, record);
    while (cJSON_GetArraySize(changes) > CHANGES_KEEP) cJSON_DeleteItemFromArray(changes, CHANGES_KEEP);
}
/* A turn that had the app attached ended: compare with the version saved before it. No change, no record.
 * The record carries the turn id, so the conversation shows a card under that turn's reply (docs/96). */
static int finalize(cJSON *app, int seq, const char *thread, const char *turn)
{
    cJSON *v = load_version(js(app, "id"), seq);
    if (!v) return 0;
    int added_record = 0;
    cJSON *now = manifest(app, NULL), *added = cJSON_CreateArray(), *modified = cJSON_CreateArray(), *removed = cJSON_CreateArray();
    const cJSON *old = field(v, "manifest");
    diff_section(field(old, "files"), field(now, "files"), "", added, modified, removed);
    diff_section(field(old, "units"), field(now, "units"), "unit:", added, modified, removed);
    diff_section(field(old, "extra"), field(now, "extra"), "", added, modified, removed);
    if (!cJSON_GetArraySize(added) && !cJSON_GetArraySize(modified) && !cJSON_GetArraySize(removed)) {
        remove_version(js(app, "id"), seq);
        cJSON_Delete(added); cJSON_Delete(modified); cJSON_Delete(removed);
    } else {
        cJSON *record = cJSON_CreateObject();
        cJSON_AddNumberToObject(record, "seq", seq);
        cJSON_AddStringToObject(record, "kind", "turn");
        if (thread && thread[0]) cJSON_AddStringToObject(record, "thread", thread);
        if (turn && turn[0]) cJSON_AddStringToObject(record, "turnId", turn);
        cJSON_AddNumberToObject(record, "at", now_ms());
        cJSON_AddItemToObject(record, "added", added);
        cJSON_AddItemToObject(record, "modified", modified);
        cJSON_AddItemToObject(record, "removed", removed);
        app_state(app, record);
        add_change(app, record);
        set_number(app, "updatedAt", now_ms());
        embed_forget(js(app, "id"));
        added_record = 1;
    }
    cJSON_Delete(now);
    cJSON_Delete(v);
    return added_record;
}
/* Register and update records written by the command during a turn learn the turn id when it ends:
 * the command itself cannot know it. Only records written before the end of the turn. */
static int stamp_turn(cJSON *app, const disk_apps_done_t *d)
{
    int n = 0;
    cJSON *c;
    if (!d->turn[0]) return 0;
    cJSON_ArrayForEach(c, cJSON_GetObjectItemCaseSensitive(app, "changes")) {
        const char *kind = js(c, "kind");
        if ((strcmp(kind, "register") && strcmp(kind, "update")) || strcmp(js(c, "thread"), d->thread) || field(c, "turnId")) continue;
        if (cJSON_GetNumberValue(field(c, "at")) > d->at) continue;
        cJSON_AddStringToObject(c, "turnId", d->turn);
        n++;
    }
    return n;
}
static void cards_changed(const char *thread)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "threadId", thread);
    char *s = cJSON_PrintUnformatted(o);
    if (s) httpd_broadcast("app_cards", s);
    free(s);
    cJSON_Delete(o);
}
static void finish_turns(void)
{
    disk_apps_done_t done[DISK_APPS_DONE_MAX];
    int n = disk_apps_take_done(done), cards[DISK_APPS_DONE_MAX] = {0};
    double now = now_ms();
    int changed = 0;
    cJSON *app;
    cJSON_ArrayForEach(app, apps_array()) {
        for (int k = 0; k < n; k++) if (stamp_turn(app, &done[k])) { cards[k] = 1; changed = 1; }
        cJSON *pending = cJSON_GetObjectItemCaseSensitive(app, "pending");
        for (int i = cJSON_GetArraySize(pending) - 1; i >= 0; i--) {
            const cJSON *p = cJSON_GetArrayItem(pending, i);
            const char *thread = js(p, "thread");
            int hit = -1;
            for (int k = 0; k < n && hit < 0; k++) if (!strcmp(done[k].thread, thread)) hit = k;
            if (hit < 0 && now - cJSON_GetNumberValue(field(p, "at")) <= PENDING_MAX_AGE_MS) continue;
            if (finalize(app, (int)cJSON_GetNumberValue(field(p, "seq")), thread, hit >= 0 ? done[hit].turn : "") && hit >= 0) cards[hit] = 1;
            cJSON_DeleteItemFromArray(pending, i);
            changed = 1;
        }
    }
    for (int k = 0; k < n; k++) if (cards[k]) cards_changed(done[k].thread);
    if (changed) {
        if (save("apps.json", A.registry)) gw_log("网关应用：修改记录保存失败");
        cJSON_ArrayForEach(app, apps_array()) refresh_stats(app);
    }
}
/* prepare_turn (storage owner): attached apps become a version saved now plus context for Codex. */
static int turn_context(const char *thread, const cJSON *refs, char **context)
{
    *context = NULL;
    if (!A.on) return 404;
    int count = cJSON_GetArraySize(refs);
    if (count < 1 || count > 2) return 400;
    cJSON *root = cJSON_CreateObject(), *list = cJSON_AddArrayToObject(root, "apps");
    cJSON_AddStringToObject(root, "instructions",
        "The user attached these gateway apps to change them. Change only their directory, services and listed files; after a change "
        "restart the service and check it runs (and that its port answers). Run /usr/local/gw-agent/gw-agent --app update <id> when the "
        "port, units, data subdirectories or files outside the directory change. Keep the service's EnvironmentFile on the read-only "
        "credential file; never print it or GW_TOKEN, never copy GW_TOKEN into the app. Keep a web page embeddable by the gateway "
        "page: no X-Frame-Options; CSP frame-ancestors 'self' http://*:<port of GW_AGENT_URL>. An app with isolatedAs runs as that user: "
        "it can write only its data subdirectories and sees no devices; leave the gateway's drop-in (50-gw-app-isolation.conf) and User= "
        "alone, and reach devices through GW_AGENT_URL. A version was saved before this message; the "
        "user can compare and roll back on the gateway apps page.");
    const cJSON *r;
    int status = 0, changed = 0;
    cJSON_ArrayForEach(r, refs) {
        cJSON *app = app_find(js(r, "id"));
        if (!app) { status = 404; break; }
        int seq = 0;
        const cJSON *p;
        cJSON_ArrayForEach(p, field(app, "pending")) if (!strcmp(js(p, "thread"), thread)) seq = (int)cJSON_GetNumberValue(field(p, "seq"));
        const char *note = "";
        if (!seq) {
            int rc = snapshot(app, "turn", thread, &seq);
            if (!rc) {
                cJSON *pending = cJSON_GetObjectItemCaseSensitive(app, "pending");
                if (!pending) pending = cJSON_AddArrayToObject(app, "pending");
                cJSON *entry = cJSON_CreateObject();
                cJSON_AddNumberToObject(entry, "seq", seq);
                cJSON_AddStringToObject(entry, "thread", thread);
                cJSON_AddNumberToObject(entry, "at", now_ms());
                cJSON_AddItemToArray(pending, entry);
                changed = 1;
            } else {
                seq = 0;
                note = rc == 413 ? "No version was saved: the app directory exceeds 64 MiB or 4096 files, so this change cannot be rolled back."
                     : rc == 507 ? "No version was saved: too little free space, so this change cannot be rolled back."
                                 : "No version could be saved, so this change cannot be rolled back.";
            }
        }
        cJSON *item = cJSON_CreateObject();
        const char *keys[] = {"id", "name", "description", "dir", "entry"};
        for (int i = 0; i < 5; i++) cJSON_AddStringToObject(item, keys[i], js(app, keys[i]));
        if (field(app, "port")) cJSON_AddNumberToObject(item, "port", field(app, "port")->valueint);
        const char *arrays[] = {"units", "data", "extraFiles"};
        for (int i = 0; i < 3; i++) cJSON_AddItemToObject(item, arrays[i], cJSON_Duplicate(field(app, arrays[i]), 1));
        char cred[320];
        credential_path(js(app, "id"), cred, sizeof(cred));
        cJSON_AddStringToObject(item, "credentialFile", cred);
        if (isolated(app)) cJSON_AddStringToObject(item, "isolatedAs", js(field(app, "isolation"), "user"));
        app_state(app, item);
        if (seq) cJSON_AddNumberToObject(item, "savedVersion", seq);
        if (note[0]) cJSON_AddStringToObject(item, "versionNote", note);
        walk_t w = {0};
        cJSON *files = cJSON_CreateArray();
        w.list = files;
        w.skip_caches = 1;
        int fd = open_tree(js(app, "dir"), &w);
        if (fd >= 0) { walk(fd, "", 0, &w); close(fd); }
        cJSON *names = cJSON_AddArrayToObject(item, "files");
        const cJSON *f;
        cJSON_ArrayForEach(f, files) if (cJSON_GetArraySize(names) < CONTEXT_FILES_MAX && !strcmp(js(f, "type"), "file"))
            cJSON_AddItemToArray(names, cJSON_CreateString(js(f, "path")));
        cJSON_Delete(files);
        cJSON_AddItemToArray(list, item);
    }
    if (changed && save("apps.json", A.registry)) status = 503;
    for (int attempt = 0; !status && attempt < 4; attempt++) {
        char *json = cJSON_PrintUnformatted(root);
        size_t need = json ? strlen(GW_APP_CONTEXT_PREFIX) + strlen(json) : 0;
        if (json && need <= GW_APP_CONTEXT_MAX) {
            *context = malloc(need + 1);
            if (*context) snprintf(*context, need + 1, "%s%s", GW_APP_CONTEXT_PREFIX, json);
            free(json);
            break;
        }
        free(json);
        cJSON *item;   /* too long: halve the file lists, then drop them */
        cJSON_ArrayForEach(item, list) {
            cJSON *files = cJSON_GetObjectItemCaseSensitive(item, "files");
            int keep = attempt < 3 ? cJSON_GetArraySize(files) / 4 : 0;
            while (cJSON_GetArraySize(files) > keep) cJSON_DeleteItemFromArray(files, cJSON_GetArraySize(files) - 1);
        }
    }
    cJSON_Delete(root);
    if (!status && !*context) status = 413;
    return status;
}
/* ── restoring a version ── */
static int octal_field(const char *s, size_t n, unsigned long long *out)
{
    *out = 0;
    for (size_t i = 0; i < n && s[i] && s[i] != ' '; i++) {
        if (s[i] < '0' || s[i] > '7') return -1;
        *out = *out * 8 + (unsigned)(s[i] - '0');
    }
    return 0;
}
/* Opens (creating) the directory rel below root, component by component, never through a link. */
static int open_dirs(int root, const char *rel, int create)
{
    char buf[1100], *save = NULL;
    snprintf(buf, sizeof(buf), "%s", rel);
    int fd = dup(root);
    for (char *s = strtok_r(buf, "/", &save); s && fd >= 0; s = strtok_r(NULL, "/", &save)) {
        if (create && mkdirat(fd, s, 0755) && errno != EEXIST) { close(fd); return -1; }
        int next = openat(fd, s, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd);
        fd = next;
    }
    return fd;
}
static int is_data_or_parent(const cJSON *data, const char *path, int *parent)
{
    const cJSON *d;
    size_t n = strlen(path);
    *parent = 0;
    cJSON_ArrayForEach(d, data) {
        size_t len = strlen(d->valuestring);
        if (!strncmp(d->valuestring, path, len) && (!path[len] || path[len] == '/')) return 1;
        if (!strncmp(d->valuestring, path, n) && d->valuestring[n] == '/') *parent = 1;
    }
    return 0;
}
/* Empties the app directory except its data subdirectories. */
static int clear_tree(int dfd, const char *rel, const cJSON *data, dev_t dev, int depth)
{
    int copy = dup(dfd), error = 0;
    DIR *d = copy >= 0 ? fdopendir(copy) : NULL;
    if (!d) { if (copy >= 0) close(copy); return -1; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char path[1024];
        snprintf(path, sizeof(path), "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        int parent;
        if (is_data_or_parent(data, path, &parent)) continue;
        struct stat st;
        if (parent && !fstatat(dfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) && S_ISDIR(st.st_mode) && depth < 16) {
            int sub = openat(dfd, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub < 0 || clear_tree(sub, path, data, dev, depth + 1)) error = -1;
            if (sub >= 0) close(sub);
            continue;
        }
        if (remove_tree(dfd, e->d_name, dev, 0)) error = -1;
    }
    closedir(d);
    return error;
}
/* A path inside a version archive: relative, no "." or ".." parts, up to the walk's own limit. */
static int archive_relative(const char *p)
{
    size_t n = strlen(p);
    if (!n || n >= 1024 || p[0] == '/' || p[n - 1] == '/' || strstr(p, "//")) return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)p[i] < 0x20 || p[i] == 0x7f) return 0;
    for (const char *s = p; s; s = strchr(s, '/') ? strchr(s, '/') + 1 : NULL) {
        size_t l = strcspn(s, "/");
        if ((l == 1 && s[0] == '.') || (l == 2 && s[0] == '.' && s[1] == '.')) return 0;
    }
    return 1;
}
/* One pass over a version archive. check: read everything and validate headers, checksums, names and types, write
 * nothing. Otherwise write each entry below root (owners too when owners is set). -1 on any problem. */
static int restore_pass(gzFile in, int root, const cJSON *app, int check, int owners)
{
    char h[512], longname[1100] = "", longlink[1100] = "";
    int error = 0, ended = 0;
    size_t total = 0, entries = 0;
    while (!error) {
        int got = gzread(in, h, sizeof(h));
        if (got != (int)sizeof(h)) { error = got != 0 || ended < 2 || longname[0] || longlink[0] || !gzeof(in); break; }
        int empty = 1;
        for (int i = 0; i < 512 && empty; i++) empty = !h[i];
        if (empty) { ended++; continue; }   /* the two zero blocks at the end */
        if (ended) { error = 1; break; }
        unsigned long long size, mode, uid, gid, sum;
        if (octal_field(h + 124, 12, &size) || octal_field(h + 100, 8, &mode) || octal_field(h + 108, 8, &uid) || octal_field(h + 116, 8, &gid) ||
            octal_field(h + 148, 8, &sum) || sum != tar_sum(h) || size > APP_TREE_BYTES_MAX) { error = 1; break; }
        char type = h[156] ? h[156] : '0';
        size_t padded = (size_t)((size + 511) / 512 * 512);
        total += padded;
        if (++entries > 60000 || total > APP_TREE_BYTES_MAX + 32u * 1024u * 1024u) { error = 1; break; }
        char *data = malloc(padded ? padded : 1);
        if (!data || (padded && gzread(in, data, (unsigned)padded) != (int)padded)) { free(data); error = 1; break; }
        if (type == 'L' || type == 'K') {
            char *dst = type == 'L' ? longname : longlink;
            if (!size || size >= sizeof(longname) || data[size - 1]) error = 1;
            else memcpy(dst, data, (size_t)size);
            free(data);
            continue;
        }
        char name[1100], link[1100];
        if (longname[0]) snprintf(name, sizeof(name), "%s", longname);
        else if (h[345]) snprintf(name, sizeof(name), "%.155s/%.100s", h + 345, h);
        else snprintf(name, sizeof(name), "%.100s", h);
        if (longlink[0]) snprintf(link, sizeof(link), "%s", longlink);
        else snprintf(link, sizeof(link), "%.100s", h + 157);
        longname[0] = longlink[0] = 0;
        size_t len = strlen(name);
        if (len && name[len - 1] == '/') name[--len] = 0;
        int in_files = !strncmp(name, "files/", 6);
        if (in_files && (!archive_relative(name + 6) || (type != '0' && type != '5' && type != '2') || (type == '2' && !link[0]))) error = 1;
        if ((type == '5' || type == '2') && size) error = 1;
        if (check || error) { explicit_bzero(data, padded); free(data); continue; }
        mode_t perm = (mode_t)(mode & (owners ? 07777 : 0777));
        if (in_files) {
            const char *rel = name + 6, *slash = strrchr(rel, '/');
            int parent;
            if (is_data_or_parent(field(app, "data"), rel, &parent) || parent) {
                explicit_bzero(data, padded);
                free(data);
                continue;
            }
            if (type == '5') {
                int fd = open_dirs(root, rel, 1);
                if (fd < 0 || (owners && fchown(fd, (uid_t)uid, (gid_t)gid)) || fchmod(fd, perm)) error = 1;
                if (fd >= 0) close(fd);
            } else {
                char parent[1100];
                snprintf(parent, sizeof(parent), "%.*s", slash ? (int)(slash - rel) : 0, rel);
                const char *base = slash ? slash + 1 : rel;
                int dir = open_dirs(root, parent, 1);
                if (dir < 0) error = 1;
                else if (type == '2') {
                    if (symlinkat(link, dir, base) || (owners && fchownat(dir, base, (uid_t)uid, (gid_t)gid, AT_SYMLINK_NOFOLLOW))) error = 1;
                } else {
                    int fd = openat(dir, base, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
                    size_t done = 0;
                    while (fd >= 0 && done < size) {
                        ssize_t n = write(fd, data + done, (size_t)size - done);
                        if (n < 0 && errno == EINTR) continue;
                        if (n <= 0) break;
                        done += (size_t)n;
                    }
                    /* owner first: chown clears set-id bits, the mode puts them back */
                    if (fd < 0 || done != size || (owners && fchown(fd, (uid_t)uid, (gid_t)gid)) || fchmod(fd, perm)) error = 1;
                    if (fd >= 0) close(fd);
                }
                if (dir >= 0) close(dir);
            }
        } else if (!strncmp(name, "units/", 6) && str_in(field(app, "units"), name + 6) && unit_name(name + 6)) {
            char path[400];
            snprintf(path, sizeof(path), "%s/%s", A.units, name + 6);
            if (write_file(path, data, (size_t)size, perm) || (owners && chown(path, (uid_t)uid, (gid_t)gid)) || chmod(path, perm)) error = 1;
        } else if (!strncmp(name, "extra/", 6) && str_in(field(app, "extraFiles"), name + 5)) {
            char path[300];
            struct stat st;
            int parent = extra_file(name + 5, path, &st), fd = -1;
            if (parent >= 0 && !write_file(path, data, (size_t)size, perm))
                fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
            if (fd < 0 || (owners && fchown(fd, (uid_t)uid, (gid_t)gid)) || fchmod(fd, perm)) error = 1;
            if (fd >= 0) close(fd);
            if (parent >= 0) close(parent);
        }
        explicit_bzero(data, padded);
        free(data);
    }
    return error ? -1 : 0;
}
/* The whole archive is read and checked first; only a sound archive empties the directory. */
static int archive_sound(const char *archive)
{
    gzFile in = gzopen(archive, "rb");
    int ok = in && !restore_pass(in, -1, NULL, 1, 0);
    if (in) gzclose(in);
    return ok;
}
static int restore(const cJSON *app, const char *archive, int owners)
{
    if (!app_files_safe(app) || !archive_sound(archive)) return -1;
    gzFile in = gzopen(archive, "rb");
    walk_t w = {0};
    int root = open_tree(js(app, "dir"), &w), error = !in || root < 0;
    if (!error) error = clear_tree(root, "", field(app, "data"), w.dev, 0);
    if (!error) error = restore_pass(in, root, app, 0, owners);
    if (in) gzclose(in);
    if (root >= 0) close(root);
    return error ? -1 : 0;
}
static int isolation_healthy(const cJSON *app, const cJSON *before);
static int wait_settled(const cJSON *app, const cJSON *before)
{
    if (!cJSON_GetArraySize(before)) return 0;
    long long deadline = gw_now_ms() + 3000;
    do {
        if (isolation_healthy(app, before)) return 0;
        struct pollfd none = {-1, 0, 0};
        poll(&none, 0, 100);
    } while (gw_now_ms() < deadline);
    return -1;
}
static int rollback_to(cJSON *app, int seq, const cJSON *restart_units, int *saved_seq, const char *kind)
{
    cJSON *v = load_version(js(app, "id"), seq);
    if (!v) return 404;
    if (cJSON_GetNumberValue(field(v, "format")) != VERSION_FORMAT) { cJSON_Delete(v); return 409; }
    char dir[300], tar[360];
    versions_dir(js(app, "id"), dir, sizeof(dir));
    snprintf(tar, sizeof(tar), "%s/%d.tar.gz", dir, seq);
    struct stat st;
    if (stat(tar, &st)) { cJSON_Delete(v); return 404; }
    char digest[65];
    if (path_sha(tar, digest) || strcmp(digest, js(v, "archiveSha256"))) { cJSON_Delete(v); return 422; }
    if (!archive_sound(tar)) { cJSON_Delete(v); return 422; }   /* damaged: nothing is touched */
    if (isolated(app)) {
        char token[GW_TOKEN_CAP];
        gw_token_copy(token);
        gzFile in = gzopen(tar, "rb");
        int found = archive_scan_token(in, token);
        explicit_bzero(token, sizeof(token));
        if (in && gzclose(in) != Z_OK && !found) found = -1;
        if (found) { cJSON_Delete(v); return found > 0 ? 403 : 422; }
    }
    int rc = 0;
    pinned_app = js(app, "id"); pinned_seq = seq;
    if (saved_seq) rc = snapshot(app, kind, NULL, saved_seq);
    pinned_app = NULL; pinned_seq = 0;
    if (rc) { cJSON_Delete(v); return 1000 + rc; }   /* the current state stays recoverable */
    cJSON *active = restart_units ? cJSON_Duplicate(restart_units, 1) : active_units(app);
    if (systemctl("stop", field(app, "units"), NULL, 0) || !units_confirmed_stopped(field(app, "units"))) {
        if (cJSON_GetArraySize(active)) (void)systemctl("start", active, NULL, 0);
        rc = 504;
    } else if (restore(app, tar, 1)) rc = 503;
    else if (daemon_reload() || (cJSON_GetArraySize(active) &&
             (systemctl("start", active, NULL, 0) || wait_settled(app, active)))) rc = 502;
    cJSON_Delete(active);
    cJSON_Delete(v);
    return rc;
}
static int act_versions(const cJSON *app, cJSON **out)
{
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "versions", version_list(js(app, "id")));
    const cJSON *changes = field(app, "changes");
    cJSON_AddItemToObject(*out, "changes", changes ? cJSON_Duplicate(changes, 1) : cJSON_CreateArray());
    return 0;
}
static int act_rollback(cJSON *app, const cJSON *req, cJSON **out)
{
    const cJSON *s = field(req, "seq");
    if (!cJSON_IsNumber(s) || s->valueint < 1) return fail(out, 400, "版本无效");
    if (!app_files_safe(app)) return fail(out, 409, "应用登记包含受保护的文件或链接，请先修正登记");
    int saved = 0, rc = rollback_to(app, s->valueint, NULL, &saved, "before-rollback");
    embed_forget(js(app, "id"));
    if (rc == 404) return fail(out, 404, "这个版本已不存在");
    if (rc == 403) return fail(out, 403, "这个版本包含网关管理口令，隔离应用不能恢复它");
    if (rc == 409) return fail(out, 409, "旧版本未完整保存链接和属主，不能安全回滚。应用保持原样，请从完整备份恢复");
    if (rc == 504) return fail(out, 504, "服务未能停止，没有恢复文件，请检查服务状态");
    if (rc == 422) return fail(out, 422, "这个版本的文件已损坏，没有回滚，应用保持原样");
    if (rc == 1413) return fail(out, 409, "应用目录超过 64 MiB 或 4096 个文件，无法先保存当前状态，不能回滚");
    if (rc == 1507) return fail(out, 409, "剩余空间不足，无法先保存当前状态，不能回滚");
    if (rc > 1000) return fail(out, 503, "无法先保存当前状态，没有回滚");
    cJSON *record = cJSON_CreateObject();
    cJSON_AddNumberToObject(record, "seq", saved);
    cJSON_AddStringToObject(record, "kind", "rollback");
    cJSON_AddNumberToObject(record, "to", s->valueint);
    cJSON_AddNumberToObject(record, "at", now_ms());
    if (rc) cJSON_AddStringToObject(record, "error", rc == 502 ? "service not restored" : "restore failed");
    app_state(app, record);
    add_change(app, record);
    set_number(app, "updatedAt", now_ms());
    int bad = save("apps.json", A.registry);
    refresh_stats(app);
    if (rc == 502) return fail(out, 502, "文件已回滚，但服务没有恢复运行。请检查服务状态，回滚前的版本仍可用");
    if (rc) return fail(out, 503, "恢复文件时出错，部分文件可能没有恢复。回滚前的状态已保存为新版本，可以再回滚过去");
    if (bad) return fail(out, 503, "已回滚，但登记表保存失败");
    cJSON *names = all_units(app), *st = unit_status(names);
    cJSON_Delete(names);
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "app", public_app(app, st));
    cJSON_AddNumberToObject(*out, "savedVersion", saved);
    cJSON_Delete(st);
    return 0;
}
/* Unit text with GW_TOKEN taken out of Environment= and the app credential as the last EnvironmentFile= of [Service]. */
static char *unit_with_credential(const char *text, const char *cred)
{
    size_t cap = strlen(text) + strlen(cred) + 64;
    char *out = malloc(cap), *copy = strdup(text), *save = NULL;
    if (!out || !copy) { free(out); free(copy); return NULL; }
    size_t used = 0;
    int in_service = 0, added = 0, present = strstr(text, cred) != NULL;
    char line_add[400];
    snprintf(line_add, sizeof(line_add), "EnvironmentFile=%s\n", cred);
    for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        const char *t = line + strspn(line, " \t");
        if (t[0] == '[') {
            if (in_service && !added && !present) { memcpy(out + used, line_add, strlen(line_add)); used += strlen(line_add); added = 1; }
            in_service = !strncmp(t, "[Service]", 9);
        }
        if (!strncmp(t, "Environment=", 12) && strstr(t, "GW_TOKEN=")) {
            /* keep the other assignments of the line */
            char kept[1024] = "Environment=";
            size_t k = strlen(kept);
            const char *p = t + 12;
            int count = 0;
            while (*p) {
                while (*p == ' ') p++;
                if (!*p) break;
                const char *start = p;
                if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; }
                else while (*p && *p != ' ') p++;
                size_t n = (size_t)(p - start);
                const char *word = start + (*start == '"');
                if (strncmp(word, "GW_TOKEN=", 9) && k + n + 2 < sizeof(kept)) {
                    if (count++) kept[k++] = ' ';
                    memcpy(kept + k, start, n);
                    k += n;
                    kept[k] = 0;
                }
            }
            if (count) { size_t n = strlen(kept); memcpy(out + used, kept, n); used += n; out[used++] = '\n'; }
            continue;
        }
        size_t n = strlen(line);
        if (used + n + strlen(line_add) + 2 > cap) { char *grown = realloc(out, cap * 2 + n); if (!grown) { free(out); free(copy); return NULL; } out = grown; cap = cap * 2 + n; }
        memcpy(out + used, line, n);
        used += n;
        out[used++] = '\n';
    }
    if (in_service && !added && !present) { memcpy(out + used, line_add, strlen(line_add)); used += strlen(line_add); }
    out[used] = 0;
    free(copy);
    return out;
}
static int act_use_credential(cJSON *app, cJSON **out)
{
    if (!app_files_safe(app)) return fail(out, 409, "应用登记包含受保护的文件或链接，请先修正登记");
    int seq = 0, rc = snapshot(app, "credential", NULL, &seq);
    if (rc) return fail(out, 409, rc == 413 ? "应用目录超过 64 MiB 或 4096 个文件，无法先保存版本，不能自动修改" : "无法先保存版本（空间不足或写入失败），不能自动修改");
    cJSON *before = active_units(app);
    char cred[320];
    cJSON *previous = isolation_marks(app, before);
    credential_path(js(app, "id"), cred, sizeof(cred));
    const cJSON *u;
    int error = 0;
    cJSON_ArrayForEach(u, field(app, "units")) {
        char path[400];
        if (!ends_with(u->valuestring, ".service") || !unit_file(u->valuestring, path, sizeof(path))) continue;
        char *text = slurp(path, 64 * 1024, NULL), *next = text ? unit_with_credential(text, cred) : NULL;
        if (!next || write_file(path, next, strlen(next), 0644)) error = 1;
        if (text) explicit_bzero(text, strlen(text));
        free(text);
        free(next);
    }
    cJSON_ArrayForEach(u, field(app, "extraFiles")) {
        size_t n = 0;
        struct stat st;
        char path[300], *save = NULL;
        int parent = extra_file(u->valuestring, path, &st);
        char *data = parent >= 0 ? slurp(path, 1024 * 1024, &n) : NULL;
        if (!data) { if (parent >= 0) close(parent); error = 1; continue; }
        char *keep = malloc(n + 2);
        size_t used = 0;
        int dropped = 0;
        for (char *line = keep ? strtok_r(data, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
            const char *t = line + strspn(line, " \t");
            if (!strncmp(t, "GW_TOKEN=", 9) || !strncmp(t, "export GW_TOKEN=", 16)) { dropped = 1; continue; }
            size_t l = strlen(line);
            memcpy(keep + used, line, l);
            used += l;
            keep[used++] = '\n';
        }
        if (!keep || (dropped && write_file(path, keep, used, st.st_mode & 0777))) error = 1;
        close(parent);
        explicit_bzero(data, n);
        free(data);
        free(keep);
    }
    daemon_reload();
    cJSON *restart = cJSON_CreateArray();
    cJSON_ArrayForEach(u, before) if (ends_with(u->valuestring, ".service")) cJSON_AddItemToArray(restart, cJSON_CreateString(u->valuestring));
    if (cJSON_GetArraySize(restart) && isolation_restart(restart)) error = 1;
    cJSON_Delete(restart);
    embed_forget(js(app, "id"));
    int healthy = !cJSON_GetArraySize(before) || isolation_trial(app, before, previous);
    cJSON_Delete(previous);
    cJSON *record = cJSON_CreateObject();
    cJSON_AddNumberToObject(record, "seq", seq);
    cJSON_AddStringToObject(record, "kind", "credential");
    cJSON_AddNumberToObject(record, "at", now_ms());
    int restored = 0;
    if (error || !healthy) {   /* put everything back as it was */
        restored = !rollback_to(app, seq, before, NULL, NULL);
        cJSON_AddStringToObject(record, "error", error ? "write failed" : "service not healthy");
        cJSON_AddBoolToObject(record, "restored", restored);
    }
    cJSON_Delete(before);
    app_state(app, record);
    add_change(app, record);
    set_number(app, "updatedAt", now_ms());
    (void)save("apps.json", A.registry);
    refresh_stats(app);
    if (error || !healthy)
        return fail(out, 502, restored ? "改用只读凭据后服务没有正常运行，已自动恢复原样。请让 Codex 检查应用读取凭据的方式" : "改用只读凭据后服务没有正常运行，自动恢复也失败了，请在修改记录里手动回滚");
    cJSON *names = all_units(app), *st = unit_status(names);
    cJSON_Delete(names);
    *out = cJSON_CreateObject();
    cJSON *view = public_app(app, st);
    cJSON_Delete(st);
    if (cJSON_IsTrue(field(field(view, "stats"), "fullToken")))
        cJSON_AddStringToObject(*out, "warning", "服务已改用只读凭据，但应用目录的文件里仍有完整口令，请让 Codex 删除");
    cJSON_AddItemToObject(*out, "app", view);
    cJSON_AddNumberToObject(*out, "savedVersion", seq);
    return 0;
}
/* ── isolation (docs/96 §3): the app runs as its own user, read-only but for its data subdirectories, without
 * devices, with resource limits. The gateway adds a drop-in next to the unit and never edits the unit itself.
 * Enabling is a trial: a service that does not come back healthy gets the drop-in removed again. ── */
#define ISOLATION_DROPIN "50-gw-app-isolation.conf"
#define ISOLATION_WAIT_MS 8000
#define ISOLATION_STABLE_MS 3000
#define ISOLATION_MEMORY_MB 256
#define ISOLATION_TASKS 64
#define ISOLATION_CPU_PCT 50
static int isolation_limit(const cJSON *app, const char *key, int fallback)
{
    const cJSON *v = field(field(app, "isolationLimits"), key);
    return cJSON_IsNumber(v) && v->valueint > 0 ? v->valueint : fallback;
}
static void pause_ms(int ms) { struct pollfd none = {-1, 0, 0}; poll(&none, 0, ms); }
/* Nothing systemd would read as a specifier, a separator or a quote. */
static int unit_safe_path(const char *p)
{
    return *p && strspn(p, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._/@+-") == strlen(p);
}
static int under(const char *path, const char *root)
{
    size_t n = strlen(root);
    return !strncmp(path, root, n) && (path[n] == '/' || !path[n]);
}
static int under_home(const char *dir) { return under(dir, "/root") || under(dir, "/home") || under(dir, "/run/user"); }
static void put_line(char *out, size_t size, size_t *used, const char *fmt, ...)
{
    if (*used >= size) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *used, size - *used, fmt, ap);
    va_end(ap);
    *used = n < 0 || (size_t)n >= size - *used ? size : *used + (size_t)n;
}
/* The services of the app that have a unit file here: those get the drop-in. */
static cJSON *isolation_services(const cJSON *app)
{
    cJSON *list = cJSON_CreateArray();
    const cJSON *u;
    char path[400];
    cJSON_ArrayForEach(u, field(app, "units"))
        if (ends_with(u->valuestring, ".service") && unit_file(u->valuestring, path, sizeof(path))) cJSON_AddItemToArray(list, cJSON_CreateString(u->valuestring));
    return list;
}
/* The drop-in. Besides its own user, read-only system and data subdirectories:
 * - no system bus: systemd hands every local user the Environment= of any unit over it (docs/97 item 2);
 * - the other registered apps' directories outside the home directories are hidden (item 6). Home directories
 *   are hidden as a whole already. Written when isolating; kept current when the registry changes. */
static int isolation_text(const cJSON *app, const char *user, char *out, size_t size)
{
    char credential[320];
    credential_path(js(app, "id"), credential, sizeof(credential));
    const char *digest = js(app, "tokenSha256");
    const char *previous = js(field(app, "credentialPending"), "previous");
    unsigned char decoded[32];
    if (!unit_safe_path(credential) || unhex(digest, decoded, sizeof(decoded)) ||
        (*previous && unhex(previous, decoded, sizeof(decoded)))) return -1;
    const char *dir = js(app, "dir");
    int home = under_home(dir);
    size_t used = 0;
    put_line(out, size, &used, "# Written by gw-agent for gateway app %s (docs/96 section 3, docs/97).\n# Managed from the gateway apps page; do not edit.\n"
             "[Service]\nUser=%s\nGroup=%s\nNoNewPrivileges=yes\nProtectSystem=strict\nProtectHome=%s\n", js(app, "id"), user, user, home ? "tmpfs" : "yes");
    /* systemd reads the credential before entering the sandbox. Verify the effective
     * value before each start, including starts after rollback or external unit changes. */
    put_line(out, size, &used, "EnvironmentFile=%s\n"
             "ExecStartPre=/bin/sh -ec 'actual=$$(printf \"%%%%s\" \"$$GW_TOKEN\" | /usr/bin/sha256sum); "
             "test \"$$actual\" = \"%s  -\" || test \"$$actual\" = \"%s  -\"'\n",
             credential, digest, *previous ? previous : digest);
    if (home) put_line(out, size, &used, "BindReadOnlyPaths=%s\n", dir);   /* of the home directories only its own, read-only */
    const cJSON *d, *other;
    cJSON_ArrayForEach(d, field(app, "data")) put_line(out, size, &used, "%s=%s/%s\n", home ? "BindPaths" : "ReadWritePaths", dir, d->valuestring);
    put_line(out, size, &used, "InaccessiblePaths=-/run/dbus/system_bus_socket -%s\n", A.home);
    cJSON_ArrayForEach(other, apps_array()) {
        const char *o = js(other, "dir");
        if (other == app || !o[0] || under_home(o) || under(dir, o) || under(o, dir) || !unit_safe_path(o)) continue;
        put_line(out, size, &used, "InaccessiblePaths=-%s\n", o);
    }
    put_line(out, size, &used, "PrivateTmp=yes\nPrivateDevices=yes\nProtectKernelTunables=yes\nProtectKernelModules=yes\nProtectControlGroups=yes\n"
             "RestrictAddressFamilies=AF_INET AF_INET6 AF_UNIX\nRestrictSUIDSGID=yes\nLockPersonality=yes\nCapabilityBoundingSet=\nAmbientCapabilities=\n"
             "MemoryMax=%dM\nTasksMax=%d\nCPUQuota=%d%%\n",
             isolation_limit(app, "memoryMB", ISOLATION_MEMORY_MB), isolation_limit(app, "tasks", ISOLATION_TASKS),
             isolation_limit(app, "cpuPercent", ISOLATION_CPU_PCT));
    return used < size ? 0 : -1;
}
static void isolation_dropin(const char *unit, char *dir, size_t dsize, char *file, size_t fsize)
{
    snprintf(dir, dsize, "%s/%s.d", A.units, unit);
    snprintf(file, fsize, "%s/%s", dir, ISOLATION_DROPIN);
}
static int isolation_update_dropins(const cJSON *units, const char *text, int *changed)
{
    const cJSON *u;
    int error = 0;
    cJSON_ArrayForEach(u, units) {
        char dir[400], file[480];
        isolation_dropin(u->valuestring, dir, sizeof(dir), file, sizeof(file));
        char *now = slurp(file, 64 * 1024, NULL);
        if (!now) error = 1;
        else if (strcmp(now, text)) {
            if (write_file(file, text, strlen(text), 0644)) error = 1;
            else *changed = 1;
        } else if (sync_parent_dir(file)) error = 1;
        free(now);
    }
    return error;
}
static int isolation_refresh_credential(const cJSON *app)
{
    cJSON *units = isolation_services(app);
    char text[4096];
    int changed = 0, error = !cJSON_GetArraySize(units) ||
        isolation_text(app, js(field(app, "isolation"), "user"), text, sizeof(text)) ||
        isolation_update_dropins(units, text, &changed);
    cJSON_Delete(units);
    return error || daemon_reload();
}
static int isolation_files_remove(const cJSON *units)
{
    const cJSON *u;
    int error = 0;
    cJSON_ArrayForEach(u, units) {
        char dir[400], file[480];
        if (!cJSON_IsString(u) || !ends_with(u->valuestring, ".service")) continue;
        isolation_dropin(u->valuestring, dir, sizeof(dir), file, sizeof(file));
        if (unlink(file) && errno != ENOENT) error = 1;
        (void)rmdir(dir);   /* only when nothing else is in it */
    }
    return error;
}
/* Capture/restore every entry, without following symlinks or crossing mounts. */
static int data_owners_walk(int fd, const char *rel, cJSON *owners, int restore_owners, dev_t dev, int depth, size_t *count)
{
    if (depth > 64 || ++*count > 100000) return -1;
    struct stat st;
    if (fstat(fd, &st) || st.st_dev != dev) return -1;
    char who[80];
    snprintf(who, sizeof(who), "%u:%u:%u", st.st_uid, st.st_gid, st.st_mode & 07777);
    if (!restore_owners) cJSON_AddStringToObject(owners, rel, who);
    else {
        unsigned uid, gid, mode;
        if (sscanf(js(owners, rel), "%u:%u:%u", &uid, &gid, &mode) == 3 && (fchown(fd, uid, gid) || fchmod(fd, mode))) return -1;
    }
    int copy = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC), error = 0;
    DIR *dir = copy < 0 ? NULL : fdopendir(copy);
    if (!dir) { if (copy >= 0) close(copy); return -1; }
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%s", rel, e->d_name) >= (int)sizeof(path) ||
            fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) || st.st_dev != dev || ++*count > 100000) { error = -1; break; }
        if (S_ISDIR(st.st_mode)) {
            int child = openat(fd, e->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child < 0 || data_owners_walk(child, path, owners, restore_owners, dev, depth + 1, count)) error = -1;
            if (child >= 0) close(child);
        } else if (!restore_owners) {
            snprintf(who, sizeof(who), "%u:%u:%u", st.st_uid, st.st_gid, st.st_mode & 07777);
            cJSON_AddStringToObject(owners, path, who);
        } else {
            unsigned uid, gid, mode;
            if (sscanf(js(owners, path), "%u:%u:%u", &uid, &gid, &mode) == 3) {
                if (fchownat(fd, e->d_name, uid, gid, AT_SYMLINK_NOFOLLOW)) error = -1;
                if (S_ISREG(st.st_mode)) {
                    int child = openat(fd, e->d_name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
                    if (child < 0 || fchmod(child, mode)) error = -1;
                    if (child >= 0) close(child);
                }
            }
        }
        if (error) break;
    }
    closedir(dir);
    return error;
}
/* Who owned each existing data subdirectory before isolating: {"data": "uid:gid"}. Putting back uses it, so a
 * service that ran as its own User= can write its data again afterwards (docs/97 item 4). */
static cJSON *isolation_owners(const cJSON *app)
{
    cJSON *owners = cJSON_CreateObject();
    cJSON *entries = cJSON_AddObjectToObject(owners, "entries");
    const cJSON *d;
    cJSON_ArrayForEach(d, field(app, "data")) {
        char path[480], who[48];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", js(app, "dir"), d->valuestring);
        if (lstat(path, &st)) { if (errno == ENOENT) continue; cJSON_Delete(owners); return NULL; }
        if (!S_ISDIR(st.st_mode)) { cJSON_Delete(owners); return NULL; }
        snprintf(who, sizeof(who), "%u:%u", (unsigned)st.st_uid, (unsigned)st.st_gid);
        cJSON_AddStringToObject(owners, d->valuestring, who);
        int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        size_t count = 0;
        int bad = fd < 0 || data_owners_walk(fd, d->valuestring, entries, 0, st.st_dev, 0, &count);
        if (fd >= 0) close(fd);
        if (bad) { cJSON_Delete(owners); return NULL; }
    }
    return owners;
}
/* Data subdirectories belong to the app's user while it is isolated (user set) and to their earlier owners
 * afterwards (user NULL: owners, root for a directory isolating created). Each must be a real directory inside the
 * app directory: a link there would hand the service a writable path somewhere else. */
static const char *isolation_data(const cJSON *app, const char *user, int create, const cJSON *owners)
{
    const cJSON *d;
    cJSON_ArrayForEach(d, field(app, "data")) {
        char path[480], real[PATH_MAX], part[480];
        snprintf(path, sizeof(path), "%s/%s", js(app, "dir"), d->valuestring);
        if (create) {
            size_t base = strlen(js(app, "dir"));
            for (size_t i = base + 1; ; i++) {
                if (path[i] && path[i] != '/') continue;
                snprintf(part, sizeof(part), "%.*s", (int)i, path);
                if (mkdir(part, 0755) && errno != EEXIST) return "无法创建数据子目录";
                if (!path[i]) break;
            }
        }
        struct stat st;
        if (lstat(path, &st)) { if (create) return "数据子目录不存在"; continue; }
        if (!S_ISDIR(st.st_mode) || !realpath(path, real) || strcmp(real, path)) {
            if (create) return "数据子目录不是应用目录里的真实目录（含符号链接），不能隔离";
            continue;   /* putting back: never follow it */
        }
        char who[80];
        const char *was = js(owners, d->valuestring);
        if (user) snprintf(who, sizeof(who), "%s:%s", user, user);
        else snprintf(who, sizeof(who), "%s", was[0] && strspn(was, "0123456789:") == strlen(was) ? was : "0:0");
        const char *argv[] = {A.chown, "-R", "-h", who, "--", path, NULL};
        char sink[512];
        if (run(argv, sink, sizeof(sink), CMD_TIMEOUT_MS)) return "无法修改数据子目录的属主";
        if (!user && field(owners, "entries")) {
            int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            size_t count = 0;
            int bad = fd < 0 || data_owners_walk(fd, d->valuestring, (cJSON *)field(owners, "entries"), 1, st.st_dev, 0, &count);
            if (fd >= 0) close(fd);
            if (bad) return "无法恢复数据文件原来的属主和权限";
        }
    }
    return NULL;
}
/* Main process and automatic restarts of each service that ran before: {unit: "pid/restarts"}. */
static cJSON *isolation_marks(const cJSON *app, const cJSON *before)
{
    cJSON *names = all_units(app), *status = unit_status(names), *marks = cJSON_CreateObject();
    const cJSON *u;
    cJSON_ArrayForEach(u, before) {
        if (!ends_with(u->valuestring, ".service")) continue;
        const cJSON *s = field(status, u->valuestring);
        if (strcmp(js(s, "active"), "active") || strcmp(js(s, "sub"), "running") ||
            !cJSON_IsNumber(field(s, "pid")) || cJSON_GetNumberValue(field(s, "pid")) <= 0 || !cJSON_IsNumber(field(s, "restarts"))) {
            cJSON_Delete(names); cJSON_Delete(status); cJSON_Delete(marks); return NULL;
        }
        char mark[64];
        snprintf(mark, sizeof(mark), "%.0f/%.0f", cJSON_GetNumberValue(field(s, "pid")), cJSON_GetNumberValue(field(s, "restarts")));
        cJSON_AddStringToObject(marks, u->valuestring, mark);
    }
    cJSON_Delete(names);
    cJSON_Delete(status);
    return marks;
}
static int isolation_healthy(const cJSON *app, const cJSON *before)
{
    cJSON *after = active_units(app);
    const cJSON *u;
    int ok = 1;
    cJSON_ArrayForEach(u, before) if (!str_in(after, u->valuestring)) ok = 0;
    cJSON_Delete(after);
    return ok && (!field(app, "port") || !cJSON_GetArraySize(before) || port_listening((unsigned)field(app, "port")->valueint, NULL));
}
/* Healthy, and still healthy a moment later with the same main processes and no automatic restart in between:
 * a service that dies at once, or crashes and is brought back by Restart= (docs/97 item 3), does not pass. */
static int isolation_trial(const cJSON *app, const cJSON *before, const cJSON *previous)
{
    long long deadline = gw_now_ms() + ISOLATION_WAIT_MS;
    while (gw_now_ms() < deadline) {
        if (isolation_healthy(app, before)) {
            cJSON *first = isolation_marks(app, before);
            int replaced = first != NULL;
            const cJSON *u;
            cJSON_ArrayForEach(u, previous) if (!strcmp(u->valuestring, js(first, u->string))) replaced = 0;
            if (!replaced) { cJSON_Delete(first); pause_ms(200); continue; }
            pause_ms(ISOLATION_STABLE_MS);
            cJSON *second = isolation_healthy(app, before) ? isolation_marks(app, before) : NULL;
            int same = second && cJSON_Compare(first, second, 1);
            cJSON_Delete(first);
            cJSON_Delete(second);
            if (same && gw_now_ms() <= deadline) return 1;
        }
        pause_ms(200);
    }
    return 0;
}
/* Restarts without waiting for the jobs: the trial and wait_settled bound the time (docs/97 item 10). */
static int isolation_restart(const cJSON *before)
{
    const char *argv[APP_UNITS_MAX + 6];
    int n = 0;
    argv[n++] = A.systemctl; argv[n++] = "restart"; argv[n++] = "--no-block"; argv[n++] = "--";
    const cJSON *u;
    cJSON_ArrayForEach(u, before) if (ends_with(u->valuestring, ".service") && n < APP_UNITS_MAX + 5) argv[n++] = u->valuestring;
    argv[n] = NULL;
    char sink[512];
    return n > 4 ? run(argv, sink, sizeof(sink), CMD_TIMEOUT_MS) : 0;
}
/* The last lines the services logged, for the reason shown to the user; credentials masked. */
static void isolation_log_tail(const cJSON *services, char *out, size_t size)
{
    const char *argv[APP_UNITS_MAX * 2 + 8];
    int n = 0;
    argv[n++] = A.journalctl; argv[n++] = "--no-pager"; argv[n++] = "-o"; argv[n++] = "cat"; argv[n++] = "-n"; argv[n++] = "8";
    const cJSON *u;
    cJSON_ArrayForEach(u, services) { argv[n++] = "-u"; argv[n++] = u->valuestring; }
    argv[n] = NULL;
    char text[4096];
    out[0] = 0;
    if (run(argv, text, sizeof(text), CMD_TIMEOUT_MS) < 0) return;
    redact(text);
    size_t len = strlen(text);
    while (len && (text[len - 1] == '\n' || text[len - 1] == ' ')) text[--len] = 0;
    const char *start = text;
    if (len >= size) { start = text + len - (size - 1); const char *nl = strchr(start, '\n'); if (nl) start = nl + 1; }
    size_t keep = strlen(start);
    if (keep >= size) keep = size - 1;
    memcpy(out, start, keep);
    out[keep] = 0;
}
/* on: isolated. untested: switched on while none of its services ran, so nothing was tried (docs/97 item 5). */
static void isolation_set(cJSON *app, int on, const char *user, const char *error, const char *detail, cJSON *owners, int untested)
{
    cJSON_DeleteItemFromObjectCaseSensitive(app, "isolation");
    cJSON *o = cJSON_AddObjectToObject(app, "isolation");
    cJSON_AddBoolToObject(o, "on", on);
    if (on) cJSON_AddStringToObject(o, "user", user);
    cJSON_AddNumberToObject(o, "at", now_ms());
    if (error) cJSON_AddStringToObject(o, "error", error);
    if (detail && detail[0]) cJSON_AddStringToObject(o, "detail", detail);
    if ((on || error) && owners) cJSON_AddItemToObject(o, "dataOwners", owners);
    else cJSON_Delete(owners);
    if (on && untested) cJSON_AddBoolToObject(o, "untested", 1);
    if (on) {
        cJSON *limits = cJSON_AddObjectToObject(o, "limits");
        cJSON_AddNumberToObject(limits, "memoryMB", isolation_limit(app, "memoryMB", ISOLATION_MEMORY_MB));
        cJSON_AddNumberToObject(limits, "tasks", isolation_limit(app, "tasks", ISOLATION_TASKS));
        cJSON_AddNumberToObject(limits, "cpuPercent", isolation_limit(app, "cpuPercent", ISOLATION_CPU_PCT));
    }
}
static void isolation_record(cJSON *app, int on, const char *error, int restored)
{
    cJSON *record = cJSON_CreateObject();
    cJSON_AddStringToObject(record, "kind", on ? "isolate" : "unisolate");
    cJSON_AddNumberToObject(record, "at", now_ms());
    if (error) { cJSON_AddStringToObject(record, "error", error); cJSON_AddBoolToObject(record, "restored", restored); }
    app_state(app, record);
    add_change(app, record);
}
static void isolation_userdel(const char *user)
{
    const char *argv[] = {A.userdel, user, NULL};
    char sink[512];
    int rc = run(argv, sink, sizeof(sink), CMD_TIMEOUT_MS);
    if (rc && rc != 6) gw_log("网关应用：系统用户 %s 没有删除（%d）", user, rc);   /* 6: no such user */
}
/* Back to running as before: drop-ins gone, services that ran restarted, data back to its owners, user removed. */
static int isolation_undo(const cJSON *app, const cJSON *units, const cJSON *before, const cJSON *owners)
{
    char user[40];
    isolation_user(app, user, sizeof(user));
    int error = isolation_files_remove(units);
    if (daemon_reload()) error = 1;
    if (isolation_data(app, NULL, 0, owners)) error = 1;   /* before the restart: the service finds its data writable */
    cJSON *previous = isolation_marks(app, before);
    if (isolation_restart(before)) error = 1;
    if (cJSON_GetArraySize(before) && !isolation_trial(app, before, previous)) error = 1;
    cJSON_Delete(previous);
    if (!error) isolation_userdel(user);
    embed_forget(js(app, "id"));
    return error;
}
static void isolation_recovery_path(const cJSON *app, char *path, size_t size)
{
    snprintf(path, size, "%s/%s/isolation-pending.json", A.home, js(app, "id"));
}
static int save_isolation_recovery(const cJSON *app, const cJSON *owners, const cJSON *active)
{
    cJSON *record = cJSON_CreateObject();
    if (!record) return -1;
    int ok = cJSON_AddItemReferenceToObject(record, "dataOwners", (cJSON *)owners) &&
             cJSON_AddItemReferenceToObject(record, "active", (cJSON *)active);
    char *data = ok ? cJSON_PrintUnformatted(record) : NULL;
    cJSON_Delete(record);
    char path[320];
    isolation_recovery_path(app, path, sizeof(path));
    int rc = data ? write_file(path, data, strlen(data), 0600) : -1;
    free(data);
    return rc;
}
static int save_isolation(const cJSON *app)
{
    if (save("apps.json", A.registry)) return -1;
    char path[320];
    isolation_recovery_path(app, path, sizeof(path));
    (void)unlink(path);
    return 0;
}
static int isolation_scan_file(const char *path, const char *token, size_t length)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    int result = -1;
    if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0 && st.st_size <= APP_TREE_BYTES_MAX)
        result = file_scan_token(fd, token, length, (size_t)st.st_size);
    if (fd >= 0) close(fd);
    return result;
}
static int isolation_admin_token(const cJSON *app, const cJSON *services)
{
    if (!app_files_safe(app)) return -1;
    char token[GW_TOKEN_CAP];
    gw_token_copy(token);
    size_t length = strlen(token);
    walk_t w = {.needle = token, .needle_len = length, .strict_scan = 1};
    int fd = open_tree(js(app, "dir"), &w), result = -1;
    if (fd >= 0) {
        if (length) {
            walk(fd, "", 0, &w);
            result = w.found ? 1 : w.truncated || w.mounts ? -1 : 0;
        }
        close(fd);
    }
    const cJSON *u;
    cJSON_ArrayForEach(u, services) {
        if (result) break;
        char path[400];
        result = unit_file(u->valuestring, path, sizeof(path)) ? isolation_scan_file(path, token, length) : -1;
    }
    cJSON_ArrayForEach(u, field(app, "extraFiles")) {
        if (result) break;
        char path[300];
        struct stat st;
        int parent = extra_file(u->valuestring, path, &st);
        result = parent >= 0 ? isolation_scan_file(path, token, length) : -1;
        if (parent >= 0) close(parent);
    }
    explicit_bzero(token, sizeof(token));
    return result;
}
static int isolation_credential_ready(const cJSON *app)
{
    char path[320];
    credential_path(js(app, "id"), path, sizeof(path));
    size_t size;
    char *data = slurp(path, 400, &size), *save = NULL;
    if (!data) return 0;
    unsigned char digest[32], expected[32];
    int seen = 0, ready = 0;
    if (!memchr(data, 0, size) && !unhex(js(app, "tokenSha256"), expected, sizeof(expected))) {
        for (char *line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (strncmp(line, "GW_TOKEN=", 9)) continue;
            const char *value = line + 9;
            if (seen++ || strlen(value) != APP_TOKEN_LEN || strncmp(value, APP_TOKEN_PREFIX, 4) ||
                sha256(value, APP_TOKEN_LEN, digest)) { ready = 0; break; }
            ready = !CRYPTO_memcmp(digest, expected, sizeof(expected));
        }
    }
    explicit_bzero(data, size);
    free(data);
    return ready;
}
/* 0: isolated (*untested when no service ran to try). 1: refused, nothing changed (*why). 2: the service did not
 * run isolated, everything put back. 3: as 2, but putting back failed in part. *owners: the data owners before. */
static int isolation_apply(cJSON *app, const char **why, char *detail, size_t dsize, cJSON **owners, int *untested)
{
    char user[40], text[4096];
    detail[0] = 0;
    *owners = NULL;
    *untested = 0;
    isolation_user(app, user, sizeof(user));
    cJSON *services = isolation_services(app);
    const cJSON *u, *d;
    *why = NULL;
    if (!cJSON_GetArraySize(services)) *why = "这个应用没有可以隔离的系统服务";
    if (!*why && !unit_safe_path(js(app, "dir"))) *why = "应用目录的路径里有空格或特殊字符，不能隔离";
    cJSON_ArrayForEach(d, field(app, "data")) if (!*why && !unit_safe_path(d->valuestring)) *why = "数据子目录的路径里有空格或特殊字符，不能隔离";
    if (!*why && !isolation_credential_ready(app)) *why = "无法验证应用的只读凭据，请先修复凭据";
    if (!*why) {
        int scan = isolation_admin_token(app, services);
        if (scan > 0) *why = "应用仍有网关管理口令，请清除它并改用只读凭据后再开启隔离";
        else if (scan < 0) *why = "无法完整检查应用文件中的管理口令，未开启隔离";
    }
    if (!*why && isolation_text(app, user, text, sizeof(text))) *why = "无法生成安全的隔离配置";
    if (*why) { cJSON_Delete(services); return 1; }
    cJSON *before = active_units(app);
    *owners = isolation_owners(app);
    if (!*owners) { *why = "无法完整保存数据目录属主，未开启隔离"; cJSON_Delete(before); cJSON_Delete(services); return 1; }
    if (save_isolation_recovery(app, *owners, before)) {
        *why = "无法保存隔离恢复信息，未开启隔离";
        cJSON_Delete(*owners); *owners = NULL;
        cJSON_Delete(before); cJSON_Delete(services);
        return 1;
    }
    cJSON *previous = isolation_marks(app, before);
    const char *add[] = {A.useradd, "--system", "--user-group", "--no-create-home", "--home-dir", "/nonexistent", "--shell", "/usr/sbin/nologin", user, NULL};
    char sink[512];
    int rc = run(add, sink, sizeof(sink), CMD_TIMEOUT_MS);
    if (rc && rc != 9) *why = "无法创建隔离用的系统用户";   /* 9: the user exists already */
    if (!*why) *why = isolation_data(app, user, 1, NULL);
    cJSON_ArrayForEach(u, services) {
        char dir[400], file[480];
        if (*why) break;
        isolation_dropin(u->valuestring, dir, sizeof(dir), file, sizeof(file));
        if ((mkdir(dir, 0755) && errno != EEXIST) || write_file(file, text, strlen(text), 0644)) *why = "无法写入服务的附加配置";
    }
    int result = 0;
    if (*why) result = isolation_undo(app, services, NULL, *owners) ? 3 : 2;   /* nothing was restarted yet */
    else {
        int restart_error = daemon_reload() || isolation_restart(before);
        int ran = 0;
        cJSON_ArrayForEach(u, before) if (ends_with(u->valuestring, ".service")) ran++;
        if (ran < cJSON_GetArraySize(services)) *untested = 1;
        if (!ran) *untested = 1;
        if (restart_error || (ran && !isolation_trial(app, before, previous))) {
            *why = "隔离后服务没有正常运行";
            isolation_log_tail(services, detail, dsize);
            result = isolation_undo(app, services, before, *owners) ? 3 : 2;
        }
    }
    embed_forget(js(app, "id"));
    cJSON_Delete(before);
    cJSON_Delete(previous);
    cJSON_Delete(services);
    return result;
}
/* Tries to isolate, keeps the outcome in the registry and in the change records. Returns isolation_apply's result. */
static int isolation_enable(cJSON *app, const char **why)
{
    char user[40], detail[400];
    isolation_user(app, user, sizeof(user));
    cJSON *owners = NULL;
    int untested = 0, rc = isolation_apply(app, why, detail, sizeof(detail), &owners, &untested);
    isolation_set(app, rc == 0, user, rc ? *why : NULL, detail, owners, untested);
    if (rc == 3) cJSON_AddBoolToObject((cJSON *)field(app, "isolation"), "drift", 1);
    if (rc == 3) cJSON_AddStringToObject((cJSON *)field(app, "isolation"), "user", user);
    isolation_record(app, 1, rc ? *why : NULL, rc != 3);
    set_number(app, "updatedAt", now_ms());
    return rc;
}
/* Registry and drop-ins agree (docs/97 item 8). At start and with every check for unregistered programs:
 * - a drop-in that differs from what the gateway writes now (an older gateway's, another app registered) is
 *   rewritten; services that run pick it up when they next restart;
 * - an isolated app with a drop-in removed outside the gateway is no longer isolated: the rest of its drop-ins
 *   go, its data goes back to its owners, and the page says why. */
static int isolation_recover_pending(cJSON *app)
{
    if (isolated(app) || cJSON_IsTrue(field(field(app, "isolation"), "drift"))) return 0;
    char path[320];
    isolation_recovery_path(app, path, sizeof(path));
    size_t n = 0;
    char *text = slurp(path, 4u * 1024u * 1024u, &n);
    cJSON *record = text ? gw_json_parse(text, n) : NULL;
    free(text);
    if (!cJSON_IsObject(field(record, "dataOwners"))) { cJSON_Delete(record); return 0; }
    cJSON *owners = cJSON_DetachItemFromObjectCaseSensitive(record, "dataOwners");
    cJSON *active = cJSON_DetachItemFromObjectCaseSensitive(record, "active");
    cJSON_Delete(record);
    isolation_set(app, 0, NULL, "上次开启隔离未完成，请关闭隔离以恢复原有服务设置", NULL, owners, 0);
    cJSON *state = cJSON_GetObjectItemCaseSensitive(app, "isolation");
    cJSON_AddBoolToObject(state, "drift", 1);
    if (active) cJSON_AddItemToObject(state, "recoveryActive", active);
    return 1;
}
static void isolation_reconcile(void)
{
    cJSON *app;
    int changed = 0, reload = 0;
    cJSON_ArrayForEach(app, apps_array()) {
        changed |= isolation_recover_pending(app);
        if (!isolated(app)) continue;
        char user[40], text[4096];
        isolation_user(app, user, sizeof(user));
        cJSON *services = isolation_services(app);
        const cJSON *u;
        int missing = 0;
        cJSON_ArrayForEach(u, services) {
            char dir[400], file[480];
            struct stat st;
            isolation_dropin(u->valuestring, dir, sizeof(dir), file, sizeof(file));
            if (lstat(file, &st)) missing = 1;
        }
        if (!cJSON_GetArraySize(services)) missing = 1;
        if (missing) {
            gw_log("网关应用：%s 的隔离附加配置在网关之外被删除，已改为未隔离", js(app, "id"));
            cJSON *owners = cJSON_Duplicate(field(field(app, "isolation"), "dataOwners"), 1);
            isolation_set(app, 0, NULL, "隔离配置缺失，无法保证隔离。请关闭隔离并恢复原有服务设置后再开启", NULL, owners, 0);
            cJSON_AddBoolToObject((cJSON *)field(app, "isolation"), "drift", 1);
            cJSON_AddStringToObject((cJSON *)field(app, "isolation"), "user", user);
            isolation_record(app, 0, "dropin removed", 0);
            embed_forget(js(app, "id"));
            changed = 1;
        } else if (isolation_text(app, user, text, sizeof(text)) || isolation_update_dropins(services, text, &reload)) {
            gw_log("网关应用：无法更新 %s 的隔离附加配置", js(app, "id"));
        }
        cJSON_Delete(services);
    }
    if (reload) daemon_reload();
    if (changed && save("apps.json", A.registry)) gw_log("网关应用：登记表保存失败");
}
static cJSON *app_answer(const cJSON *app)
{
    cJSON *names = all_units(app), *st = unit_status(names), *out = cJSON_CreateObject();
    cJSON_Delete(names);
    cJSON_AddItemToObject(out, "app", public_app(app, st));
    cJSON_Delete(st);
    return out;
}
static int act_isolate(cJSON *app, cJSON **out)
{
    if (isolated(app)) return fail(out, 409, "这个应用已经在隔离运行");
    if (cJSON_IsTrue(field(field(app, "isolation"), "drift"))) return fail(out, 409, "请先关闭异常隔离并恢复原有服务设置");
    const char *why = NULL;
    int rc = isolation_enable(app, &why);
    int bad = save_isolation(app);
    if (rc == 0) isolation_reconcile();   /* the others now hide this app's directory too */
    if (rc == 1) return fail(out, 409, why);
    if (rc == 2) return fail(out, 502, !strcmp(why, "隔离后服务没有正常运行") ? "隔离后服务没有正常运行，已恢复原样。原因见“详情”里的隔离运行" : why);
    if (rc) return fail(out, 502, "隔离没有成功，恢复原样时也出了错，请查看日志并检查服务");
    if (bad) return fail(out, 503, "隔离结果保存失败，恢复记录已保留");
    *out = app_answer(app);
    return 0;
}
static int act_unisolate(cJSON *app, cJSON **out)
{
    if (!isolated(app) && !field(field(app, "isolation"), "dataOwners")) return fail(out, 409, "这个应用没有在隔离运行");
    const cJSON *state = field(app, "isolation"), *previous = field(state, "recoveryActive");
    cJSON *before = active_units(app);
    const cJSON *unit;
    cJSON_ArrayForEach(unit, previous)
        if (str_in(field(app, "units"), unit->valuestring) && !str_in(before, unit->valuestring))
            cJSON_AddItemToArray(before, cJSON_CreateString(unit->valuestring));
    int error = isolation_undo(app, field(app, "units"), before, field(state, "dataOwners"));
    cJSON *owners = error ? cJSON_Duplicate(field(state, "dataOwners"), 1) : NULL;
    isolation_set(app, 0, NULL, error ? "恢复服务失败，请检查日志后重试关闭隔离" : NULL, NULL, owners, 0);
    if (error) {
        cJSON *recovery = cJSON_GetObjectItemCaseSensitive(app, "isolation");
        cJSON_AddBoolToObject(recovery, "drift", 1);
        cJSON_AddItemToObject(recovery, "recoveryActive", before);
    } else cJSON_Delete(before);
    isolation_record(app, 0, error ? "restore failed" : NULL, 0);
    set_number(app, "updatedAt", now_ms());
    int bad = save_isolation(app);
    if (error) return fail(out, 502, "关闭隔离时有文件没能恢复，请查看服务的附加配置");
    if (bad) return fail(out, 503, "已关闭隔离，但登记表保存失败");
    *out = app_answer(app);
    return 0;
}
static int act_isolation_limits(cJSON *app, const cJSON *req, cJSON **out)
{
    if (isolated(app) || cJSON_IsTrue(field(field(app, "isolation"), "drift"))) return fail(out, 409, "请先关闭隔离，再调整资源上限并重新开启试运行");
    const cJSON *limits = field(req, "limits");
    const char *keys[] = {"memoryMB", "tasks", "cpuPercent"};
    const int min[] = {16, 8, 1}, max[] = {16384, 4096, 6400};
    for (int i = 0; i < 3; i++) {
        const cJSON *v = field(limits, keys[i]);
        if (!cJSON_IsNumber(v) || v->valuedouble != v->valueint || v->valueint < min[i] || v->valueint > max[i])
            return fail(out, 400, "资源上限必须为整数：内存 16–16384 MB、进程 8–4096、CPU 1–6400%");
    }
    cJSON *old = cJSON_DetachItemFromObjectCaseSensitive(app, "isolationLimits");
    cJSON_AddItemToObject(app, "isolationLimits", cJSON_Duplicate(limits, 1));
    if (save("apps.json", A.registry)) {
        cJSON_DeleteItemFromObjectCaseSensitive(app, "isolationLimits");
        if (old) cJSON_AddItemToObject(app, "isolationLimits", old);
        return fail(out, 503, "资源上限保存失败");
    }
    cJSON_Delete(old);
    *out = app_answer(app);
    return 0;
}
/* Attached apps in history come back as references: id and name. */

/* Conversation cards (docs/96): the records of this conversation that have a turn id, one card per app and
 * turn. A turn that registered the app shows "deployed"; the file counts come from the turn's record. */
#define CARD_FILES_MAX 20
#define TURN_CARDS_MAX 64
static void card_files(cJSON *card, const char *key, const cJSON *list)
{
    char count[32];
    snprintf(count, sizeof(count), "%sCount", key);
    cJSON *copy = cJSON_AddArrayToObject(card, key);
    const cJSON *s;
    int n = 0;
    cJSON_ArrayForEach(s, list) if (n++ < CARD_FILES_MAX) cJSON_AddItemToArray(copy, cJSON_Duplicate(s, 0));
    cJSON_AddNumberToObject(card, count, n);
}
static void turn_cards_of(cJSON *cards, const cJSON *app, const char *thread, int deleted, const cJSON *status)
{
    const cJSON *changes = field(app, "changes"), *c, *latest = NULL;
    cJSON *view = NULL;
    /* "Undo" stays on the latest change of the files: switching isolation on or off changes none (docs/97 item 12). */
    cJSON_ArrayForEach(c, changes) if (strcmp(js(c, "kind"), "isolate") && strcmp(js(c, "kind"), "unisolate")) { latest = c; break; }
    cJSON_ArrayForEach(c, changes) {
        const char *kind = js(c, "kind"), *turn = js(c, "turnId");
        if (!turn[0] || strcmp(js(c, "thread"), thread) || (strcmp(kind, "turn") && strcmp(kind, "register") && strcmp(kind, "update"))) continue;
        cJSON *card = NULL, *e;
        cJSON_ArrayForEach(e, cards) if (!strcmp(js(e, "appId"), js(app, "id")) && !strcmp(js(e, "turnId"), turn)) card = e;
        if (!card) {
            if (cJSON_GetArraySize(cards) >= TURN_CARDS_MAX) continue;
            card = cJSON_CreateObject();
            cJSON_AddStringToObject(card, "appId", js(app, "id"));
            cJSON_AddStringToObject(card, "name", js(app, "name"));
            cJSON_AddStringToObject(card, "turnId", turn);
            cJSON_AddStringToObject(card, "kind", kind);
            cJSON_AddNumberToObject(card, "at", cJSON_GetNumberValue(field(c, "at")));
            cJSON_AddBoolToObject(card, "deleted", deleted);
            cJSON_AddBoolToObject(card, "undone", 0);
            cJSON_AddBoolToObject(card, "canUndo", 0);
            cJSON_AddItemToArray(cards, card);
        }
        const char *was = js(card, "kind");
        if (!strcmp(kind, "register") || (!strcmp(kind, "turn") && strcmp(was, "register"))) {
            cJSON_DeleteItemFromObjectCaseSensitive(card, "kind");
            cJSON_AddStringToObject(card, "kind", kind);
        }
        if (cJSON_GetNumberValue(field(c, "at")) > cJSON_GetNumberValue(field(card, "at"))) set_number(card, "at", cJSON_GetNumberValue(field(c, "at")));
        if (!strcmp(kind, "update")) {
            cJSON *fields = cJSON_GetObjectItemCaseSensitive(card, "fields");
            if (!fields) fields = cJSON_AddArrayToObject(card, "fields");
            const cJSON *f;
            cJSON_ArrayForEach(f, field(c, "fields")) if (cJSON_IsString(f) && !str_in(fields, f->valuestring)) cJSON_AddItemToArray(fields, cJSON_CreateString(f->valuestring));
        }
        if (strcmp(kind, "turn")) continue;
        int seq = (int)cJSON_GetNumberValue(field(c, "seq"));
        cJSON_AddNumberToObject(card, "seq", seq);
        card_files(card, "added", field(c, "added"));
        card_files(card, "modified", field(c, "modified"));
        card_files(card, "removed", field(c, "removed"));
        /* Undone: the latest successful rollback after this turn went back to the version saved before it
         * (rolling forward again to the version saved before that rollback makes it count as done again). */
        int undone = 0;
        for (const cJSON *r = changes ? changes->child : NULL; r && r != c; r = r->next)
            if (!strcmp(js(r, "kind"), "rollback") && !field(r, "error")) { undone = (int)cJSON_GetNumberValue(field(r, "to")) == seq; break; }
        cJSON_ReplaceItemInObjectCaseSensitive(card, "undone", cJSON_CreateBool(undone));
        char dir[300];
        versions_dir(js(app, "id"), dir, sizeof(dir));
        cJSON *version = !deleted && c == latest ? load_version(js(app, "id"), seq) : NULL;
        int restorable = version && version_restorable(version, dir, seq);
        cJSON_ReplaceItemInObjectCaseSensitive(card, "canUndo", cJSON_CreateBool(restorable));
        cJSON_Delete(version);
    }
    if (deleted) return;
    cJSON *e;
    cJSON_ArrayForEach(e, cards) {
        if (strcmp(js(e, "appId"), js(app, "id")) || field(e, "state")) continue;
        if (!view) view = public_app(app, status);
        cJSON_AddStringToObject(e, "state", js(view, "state"));
        cJSON_AddBoolToObject(e, "lan", cJSON_IsTrue(field(view, "lan")));
        cJSON_AddBoolToObject(e, "isolated", isolated(app));
        if (!isolated(app) && !strcmp(js(e, "kind"), "register") && js(field(app, "isolation"), "error")[0])
            cJSON_AddStringToObject(e, "isolationError", js(field(app, "isolation"), "error"));
        if (field(app, "port")) cJSON_AddNumberToObject(e, "port", field(app, "port")->valueint);
        cJSON_AddStringToObject(e, "entry", js(app, "entry"));
    }
    cJSON_Delete(view);
}
static int act_turn_cards(const char *thread, cJSON **out)
{
    if (!delivery_thread_valid(thread)) return fail(out, 400, "对话 id 无效");
    cJSON *cards = cJSON_CreateArray(), *status = NULL;
    const cJSON *app, *c;
    cJSON_ArrayForEach(app, apps_array()) {
        int mine = 0;
        cJSON_ArrayForEach(c, field(app, "changes")) if (js(c, "turnId")[0] && !strcmp(js(c, "thread"), thread)) mine = 1;
        if (!mine) continue;
        if (!status) { cJSON *names = all_units(NULL); status = unit_status(names); cJSON_Delete(names); }
        turn_cards_of(cards, app, thread, 0, status);
    }
    cJSON_ArrayForEach(app, field(A.registry, "removed")) turn_cards_of(cards, app, thread, 1, NULL);
    cJSON_Delete(status);
    /* Oldest first. Records are newest first, so on equal times the later position is the older card. */
    int n = cJSON_GetArraySize(cards);
    cJSON *sorted[TURN_CARDS_MAX];
    for (int i = 0; i < n; i++) sorted[i] = cJSON_GetArrayItem(cards, i);
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && cJSON_GetNumberValue(field(sorted[j], "at")) <= cJSON_GetNumberValue(field(sorted[j - 1], "at")); j--) {
            cJSON *x = sorted[j]; sorted[j] = sorted[j - 1]; sorted[j - 1] = x;
        }
    cJSON *list = cJSON_CreateArray();
    for (int i = 0; i < n; i++) cJSON_AddItemToArray(list, cJSON_DetachItemViaPointer(cards, sorted[i]));
    cJSON_Delete(cards);
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "cards", list);
    return 0;
}

/* ── entry points ── */
static int action(const cJSON *req, cJSON **out)
{
    *out = NULL;
    if (!A.on) return fail(out, 404, "网关应用未启用");
    if (!cJSON_IsObject(req)) return fail(out, 400, "请求无效");
    const char *a = js(req, "action");
    if (!strcmp(a, "list") || !strcmp(a, "detail")) isolation_reconcile();
    if (!strcmp(a, "list")) return act_list(out);
    if (!strcmp(a, "register")) return act_register(req, out);
    if (!strcmp(a, "scan")) { rescan(); return act_list(out); }
    if (!strcmp(a, "ignore") || !strcmp(a, "unignore")) return act_ignore(js(req, "key"), !strcmp(a, "ignore"), out);
    if (!strcmp(a, "adopt")) return act_adopt(js(req, "key"), out);
    if (!strcmp(a, "turn-cards")) return act_turn_cards(js(req, "thread"), out);
    cJSON *app = app_find(js(req, "id"));
    if (!app) return fail(out, 404, "应用不存在");
    if (!strcmp(a, "detail")) return act_detail(app, out);
    if (!strcmp(a, "update")) return act_update(app, req, out);
    if (!strcmp(a, "start") || !strcmp(a, "stop") || !strcmp(a, "restart") || !strcmp(a, "enable") || !strcmp(a, "disable"))
        return act_control(app, a, out);
    if (!strcmp(a, "logs")) return act_logs(app, out);
    if (!strcmp(a, "file")) return act_file(app, js(req, "path"), out);
    if (!strcmp(a, "credential")) return act_credential(app, out);
    if (!strcmp(a, "delete-preview")) return act_delete(app, req, 0, out);
    if (!strcmp(a, "delete")) return act_delete(app, req, cJSON_IsTrue(field(req, "confirm")), out);
    if (!strcmp(a, "versions")) return act_versions(app, out);
    if (!strcmp(a, "rollback")) return act_rollback(app, req, out);
    if (!strcmp(a, "use-credential")) return act_use_credential(app, out);
    if (!strcmp(a, "isolate")) return act_isolate(app, out);
    if (!strcmp(a, "unisolate")) return act_unisolate(app, out);
    if (!strcmp(a, "isolation-limits")) return act_isolation_limits(app, req, out);
    return fail(out, 400, "未知操作");
}
static void tick(int poked)
{
    if (!A.on) return;
    finish_turns();
    long long now = gw_now_ms();
    if (poked && A.next_scan > now + SCAN_AFTER_TURN_MS) A.next_scan = now + SCAN_AFTER_TURN_MS;
    if (now >= A.next_scan) rescan();
}
static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static int locked_action(const cJSON *req, cJSON **out)
{
    pthread_mutex_lock(&registry_lock);
    int rc = action(req, out);
    pthread_mutex_unlock(&registry_lock);
    return rc;
}
static void locked_tick(int poked)
{
    pthread_mutex_lock(&registry_lock);
    tick(poked);
    pthread_mutex_unlock(&registry_lock);
}
static int locked_package(const char *id, gw_file *file)
{
    if (pthread_mutex_trylock(&registry_lock)) return -503;
    int rc = package_open(id, file);
    pthread_mutex_unlock(&registry_lock);
    return rc;
}
/* Conversation attachments are prepared on the disk thread. Never wait there for systemd. */
static int locked_turn(const char *thread, const cJSON *refs, char **context)
{
    if (pthread_mutex_trylock(&registry_lock)) return 503;
    int rc = turn_context(thread, refs, context);
    pthread_mutex_unlock(&registry_lock);
    return rc;
}
static const disk_apps_ops ops = {locked_action, token_match, locked_package, locked_tick, locked_turn};
void apps_init(void)
{
    const char *h = getenv("GW_APPS_HOME");
    if (h && !*h) return;
    setting(A.home, sizeof(A.home), "GW_APPS_HOME", "/usr/local/gw-agent/apps");
    setting(A.units, sizeof(A.units), "GW_APPS_UNIT_DIR", "/etc/systemd/system");
    setting(A.proc, sizeof(A.proc), "GW_APPS_PROC", "/proc");
    setting(A.crond, sizeof(A.crond), "GW_APPS_CRON_DIR", "/etc/cron.d");
    setting(A.crontab, sizeof(A.crontab), "GW_APPS_CRONTAB", "/var/spool/cron/crontabs/root");
    setting(A.systemctl, sizeof(A.systemctl), "GW_SYSTEMCTL", "/usr/bin/systemctl");
    setting(A.journalctl, sizeof(A.journalctl), "GW_JOURNALCTL", "/usr/bin/journalctl");
    setting(A.useradd, sizeof(A.useradd), "GW_USERADD", "/usr/sbin/useradd");
    setting(A.userdel, sizeof(A.userdel), "GW_USERDEL", "/usr/sbin/userdel");
    setting(A.chown, sizeof(A.chown), "GW_CHOWN", "/bin/chown");
    setting(A.roots, sizeof(A.roots), "GW_APPS_ROOTS", "/root:/home:/opt:/srv:/var/www:/usr/local");
    setting(A.user_roots, sizeof(A.user_roots), "GW_APPS_USER_ROOTS", "/root:/home:/opt:/srv:/var/www:/tmp");
    setting(A.system_units, sizeof(A.system_units), "GW_APPS_SYSTEM_UNITS", "/lib/systemd/system:/usr/lib/systemd/system");
    struct stat st;
    if ((mkdir(A.home, 0700) && errno != EEXIST) || lstat(A.home, &st) || !S_ISDIR(st.st_mode)) {
        gw_log("网关应用目录不可用：%s", A.home);
        return;
    }
    A.registry = load("apps.json");
    if (!A.registry || !cJSON_IsArray(field(A.registry, "apps"))) {
        cJSON_Delete(A.registry);
        A.registry = cJSON_CreateObject();
        cJSON_AddNumberToObject(A.registry, "version", 1);
        cJSON_AddArrayToObject(A.registry, "apps");
    }
    A.ignored = load("ignored.json");
    if (!A.ignored) { A.ignored = cJSON_CreateObject(); cJSON_AddArrayToObject(A.ignored, "items"); }
    A.baseline = load("baseline.json");
    if (!A.baseline || !cJSON_IsArray(field(A.baseline, "units"))) {
        cJSON_Delete(A.baseline);
        A.baseline = make_baseline();
        if (save("baseline.json", A.baseline)) gw_log("网关应用基线保存失败");
    }
    A.found = cJSON_CreateArray();
    A.stats = cJSON_CreateObject();
    A.embed = cJSON_CreateObject();
    A.next_scan = 0;
    /* Leftover exports from an interrupted download. */
    DIR *d = opendir(A.home);
    struct dirent *e;
    while (d && (e = readdir(d)))
        if (!strncmp(e->d_name, "export-", 7) || ends_with(e->d_name, ".tmp")) (void)unlinkat(dirfd(d), e->d_name, 0);
    if (d) closedir(d);
    publish_tokens();
    isolation_reconcile();   /* before anything is served: registry and drop-ins agree (docs/97 item 8) */
    A.on = 1;
    disk_apps = &ops;
}
