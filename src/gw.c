/* gw.c — 全局变量 + 日志(其余公共函数分布在各模块) */
#include "gw.h"
#include <signal.h>
#include <sys/timerfd.h>
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/random.h>
#include <sys/stat.h>

volatile int g_stop = 0;
int          g_port = 8080;
char         g_token[GW_TOKEN_CAP] = "";
static pthread_mutex_t token_lock = PTHREAD_MUTEX_INITIALIZER;
void       (*g_reload)(void);
void       (*g_modem_reload)(void);
int        (*g_wan_internet)(void);

void gw_token_copy(char out[GW_TOKEN_CAP])
{
    pthread_mutex_lock(&token_lock);
    memcpy(out, g_token, GW_TOKEN_CAP);
    pthread_mutex_unlock(&token_lock);
}

void gw_token_set(const char *value)
{
    pthread_mutex_lock(&token_lock);
    explicit_bzero(g_token, sizeof(g_token));
    snprintf(g_token, sizeof(g_token), "%s", value);
    pthread_mutex_unlock(&token_lock);
}

const char *gw_auth_path(void)
{
    const char *path = getenv("GW_AUTH_FILE");
    return path && *path ? path : "/etc/gw-agent/auth.env";
}

int gw_random_id(char out[GW_SECURITY_ID_LEN + 1])
{
    static const char hex[] = "0123456789abcdef";
    unsigned char bytes[GW_SECURITY_ID_LEN / 2];
    size_t used = 0;
    while (used < sizeof(bytes)) {
        ssize_t n = getrandom(bytes + used, sizeof(bytes) - used, GRND_NONBLOCK);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        used += (size_t)n;
    }
    for (size_t i = 0; i < sizeof(bytes); i++) {
        out[2*i] = hex[bytes[i] >> 4];
        out[2*i + 1] = hex[bytes[i] & 15];
    }
    out[GW_SECURITY_ID_LEN] = 0;
    return 0;
}

int gw_valid_security_id(const char *id)
{
    return id && strlen(id) == GW_SECURITY_ID_LEN && strspn(id, "0123456789abcdef") == GW_SECURITY_ID_LEN;
}

/* The caller only commits its in-memory revision after the directory sync.
 * Keep the previous inode available in case the new rename cannot be synced. */
enum gw_save_result gw_save_text(const char *path, const char *text, unsigned mode, int *new_visible)
{
    *new_visible = 0;
    static const char suffix[] = ".tmp.XXXXXX";
    char dir[PATH_MAX], temp[PATH_MAX], backup[PATH_MAX];
    size_t length = strlen(path);
    if (!text || !length || length > sizeof(temp) - sizeof(".tmp.XXXXXX.old")) return GW_SAVE_FAILED;
    memcpy(dir, path, length + 1);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    int dirfd = open(slash ? (*dir ? dir : "/") : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) return GW_SAVE_FAILED;
    memcpy(temp, path, length);
    memcpy(temp + length, suffix, sizeof(suffix));
    int fd = mkstemp(temp);
    if (fd < 0) { close(dirfd); return GW_SAVE_FAILED; }
    size_t templen = length + sizeof(suffix) - 1;
    memcpy(backup, temp, templen);
    memcpy(backup + templen, ".old", sizeof(".old"));
    size_t used = 0, len = strlen(text);
    int bad = fchmod(fd, mode);
    while (!bad && used < len) {
        ssize_t n = write(fd, text + used, len - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { bad = 1; break; }
        used += (size_t)n;
    }
    if (!bad) bad = fsync(fd);
    if (close(fd)) bad = 1;
    int had_previous = 0;
    if (!bad) {
        had_previous = !link(path, backup);
        if (!had_previous && errno != ENOENT) bad = 1;
    }
    enum gw_save_result result = GW_SAVE_FAILED;
    if (!bad && !rename(temp, path)) {
        *new_visible = 1;
        if (!fsync(dirfd)) result = GW_SAVED;
        else {
            result = GW_SAVE_UNCERTAIN;
            if (!(had_previous ? rename(backup, path) : unlink(path))) {
                *new_visible = 0;
                if (!fsync(dirfd)) result = GW_SAVE_RESTORED;
            }
        }
    }
    unlink(temp);
    if (had_previous && !(result == GW_SAVE_UNCERTAIN && *new_visible)) unlink(backup);
    close(dirfd);
    return result;
}

enum gw_save_result gw_save_private(const char *path, const char *text, int *new_visible)
{
    return gw_save_text(path, text, 0600, new_visible);
}

cJSON *gw_json_parse(const char *json, size_t len)
{
    if (!json || !len || memchr(json, '\0', len)) return NULL;
    /* cJSON 的字符串接口以 NUL 结尾:拒绝不能无损表示的 \u0000,
     * 以及可能使下游 JSON-RPC 进程退出的无效 UTF-8。 */
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)json[i];
        if (ch == '\\' && i + 1 < len) {
            if (json[i + 1] == 'u' && len - i >= 6 && !memcmp(json + i + 2, "0000", 4)) return NULL;
            i++; continue;
        }
        if (ch < 128) continue;
        size_t count = ch >= 0xc2 && ch <= 0xdf ? 1 : ch >= 0xe0 && ch <= 0xef ? 2 : ch >= 0xf0 && ch <= 0xf4 ? 3 : 0;
        if (!count || count >= len - i) return NULL;
        unsigned char first = (unsigned char)json[i + 1];
        if ((ch == 0xe0 && first < 0xa0) || (ch == 0xed && first >= 0xa0) ||
            (ch == 0xf0 && first < 0x90) || (ch == 0xf4 && first >= 0x90)) return NULL;
        for (size_t j = 1; j <= count; j++)
            if (((unsigned char)json[i + j] & 0xc0) != 0x80) return NULL;
        i += count;
    }
    const char *end = NULL;
    cJSON *o = cJSON_ParseWithLengthOpts(json, len, &end, 0);
    if (!o) return NULL;
    while (end < json + len && isspace((unsigned char)*end)) end++;
    if (end != json + len) { cJSON_Delete(o); return NULL; }
    return o;
}

int gw_block_signals(void)
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGHUP);
    return pthread_sigmask(SIG_BLOCK, &mask, NULL);
}

long long gw_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

uint64_t gw_wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

void gw_wake(int fd)
{
    uint64_t one = 1;
    ssize_t n;
    do { n = write(fd, &one, sizeof(one)); } while (n < 0 && errno == EINTR);
    /* EAGAIN 表示已有唤醒在队列中。 */
}

void gw_drain(int fd)
{
    uint64_t value;
    for (;;) {
        ssize_t n = read(fd, &value, sizeof(value));
        if (n == (ssize_t)sizeof(value)) continue;
        if (n < 0 && errno == EINTR) continue;
        return;
    }
}

int gw_timer_at(int fd, long long deadline_ms)
{
    struct itimerspec ts = {0};
    if (deadline_ms) {
        ts.it_value.tv_sec = deadline_ms / 1000;
        ts.it_value.tv_nsec = (deadline_ms % 1000) * 1000000L;
    }
    return timerfd_settime(fd, TFD_TIMER_ABSTIME, &ts, NULL);
}

void gw_log(const char *fmt, ...)
{
    char buf[2048];
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    printf("%04d-%02d-%02d %02d:%02d:%02d [gw-agent] %s\n",
           tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
           tmv.tm_hour, tmv.tm_min, tmv.tm_sec, buf);
    fflush(stdout);
}
