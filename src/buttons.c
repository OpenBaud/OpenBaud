/* GPIO96 is active-low. GPIO103 (factory reset) deliberately stays unused. */
#include "buttons.h"
#include "device.h"
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>

enum { SAMPLE_MS = 100, MAX_SAMPLE_GAP_MS = 150, PRESS_MS = 500, RETRY_MS = 1000 };
enum reboot_result { REBOOT_NONE, REBOOT_PENDING, REBOOT_ACCEPTED, REBOOT_FAILED, REBOOT_TIMEOUT };
static struct {
    int enabled, primary, input, owner, gate, armed, level;
    long long due, pressed, last_sample;
    unsigned requests;
    const char *phase, *exit_phase;
    enum reboot_result reboot_result;
    int (*request)(void *);
    void *context;
} b = {.input = -1, .owner = -1, .gate = -1, .level = -1};
static pthread_mutex_t report_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int enabled, primary, managed, armed, level;
    unsigned requests;
    enum reboot_result reboot_result;
    char phase[32];
} report;
static pid_t reboot_pid;
static long long reboot_due;

static void publish(void)
{
    pthread_mutex_lock(&report_lock);
    report.enabled = b.enabled; report.primary = b.primary;
    report.managed = b.owner >= 0; report.armed = b.armed;
    report.level = b.level; report.requests = b.requests;
    report.reboot_result = b.reboot_result;
    snprintf(report.phase, sizeof(report.phase), "%s", b.phase ? b.phase : "disabled");
    pthread_mutex_unlock(&report_lock);
}
static void close_fd(int *fd)
{
    if (*fd >= 0) close(*fd);
    *fd = -1;
}
static const char *lock_path(int gate)
{
    return gate ? device_path("GW_BUTTON_PRIMARY_LOCK", "/run/gw-agent-button-primary.lock")
                : device_path("GW_BUTTON_LOCK", "/run/gw-agent-button.lock");
}
static int take_lock(int gate)
{
    int fd = open(lock_path(gate), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) {
        close(fd); errno = EPERM; return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB)) {
        int error = errno; close(fd); errno = error; return -1;
    }
    return fd;
}
/* Probe without keeping a lock, so the fallback cannot block primary intent. */
static int busy(int gate)
{
    int fd = take_lock(gate);
    if (fd >= 0) { close(fd); return 0; }
    return errno == EWOULDBLOCK || errno == EAGAIN ? 1 : -1;
}
static int level(void)
{
    char value[4];
    ssize_t n;
    do { n = pread(b.input, value, sizeof(value), 0); } while (n < 0 && errno == EINTR);
    if ((n == 1 || (n == 2 && value[1] == '\n')) && (value[0] == '0' || value[0] == '1'))
        return value[0] - '0';
    return -1;
}
static int compatible_entry(void)
{
    /* A binary-only upgrade must leave the still-running legacy loop in charge. */
    int fd = open(device_path("GW_BUTTON_ENTRY", "/etc/btn_reboot.sh"), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    char text[512];
    ssize_t n = read(fd, text, sizeof(text) - 1); close(fd);
    if (n <= 0 || n >= (ssize_t)sizeof(text) - 1) return 0;
    text[n] = 0;
    return strstr(text, "# gw-agent-button-entry-v1\n") &&
           strstr(text, "\nexec /usr/local/gw-agent/gw-agent --button-fallback\n");
}
static int open_input(void)
{
    const char *root = device_path("GW_GPIO_ROOT", "/sys/class/gpio");
    char path[600], direction[8];
    if (strlen(root) > 480) return -1;
    snprintf(path, sizeof(path), "%s/gpio96/direction", root);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 && errno == ENOENT) {
        snprintf(path, sizeof(path), "%s/export", root);
        fd = open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return -1;
        /* Newly exported Linux GPIOs default to input. Never change an output. */
        ssize_t n = write(fd, "96", 2);
        int error = errno; close(fd);
        if (n != 2 && error != EBUSY) return -1;
        snprintf(path, sizeof(path), "%s/gpio96/direction", root);
        fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    }
    if (fd < 0) return -1;
    ssize_t n = read(fd, direction, sizeof(direction)); close(fd);
    if (!((n == 2 || (n == 3 && direction[2] == '\n')) && !memcmp(direction, "in", 2))) return -1;
    snprintf(path, sizeof(path), "%s/gpio96/value", root);
    b.input = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (b.input < 0 || level() < 0) { close_fd(&b.input); return -1; }
    return 0;
}
static void release(void)
{
    close_fd(&b.input); close_fd(&b.owner); close_fd(&b.gate);
    b.armed = 0; b.level = -1; b.pressed = b.last_sample = 0;
}
static void reap_reboot(long long now)
{
    if (!reboot_pid) return;
    int status;
    pid_t result = waitpid(reboot_pid, &status, WNOHANG);
    if (result == reboot_pid || (result < 0 && errno == ECHILD)) {
        if (b.reboot_result != REBOOT_TIMEOUT) {
            int failed = result < 0 || !WIFEXITED(status) || WEXITSTATUS(status);
            b.reboot_result = failed ? REBOOT_FAILED : REBOOT_ACCEPTED;
            if (failed) b.phase = "reboot-failed";
        }
        reboot_pid = 0;
    } else if (now >= reboot_due) {
        kill(-reboot_pid, SIGKILL);
        /* Reap on a later tick; never wait in the hardware loop. */
        b.reboot_result = REBOOT_TIMEOUT;
        b.phase = "reboot-timeout";
    }
}
void buttons_init(int primary, int (*request)(void *), void *context)
{
    memset(&b, 0, sizeof(b));
    b.enabled = 1; b.primary = !!primary;
    b.input = b.owner = b.gate = b.level = -1;
    b.request = request; b.context = context;
    b.phase = "starting"; b.due = gw_now_ms(); publish();
}
void buttons_close(void)
{
    release(); b.enabled = 0; b.due = 0; b.phase = "disabled";
    if (reboot_pid) {
        kill(-reboot_pid, SIGKILL);
        /* A killed local child has no I/O to finish. Shutdown owns its reap. */
        while (waitpid(reboot_pid, NULL, 0) < 0 && errno == EINTR) {}
        reboot_pid = 0;
    }
    publish();
}
long long buttons_deadline(void) { return b.due; }
int buttons_tick(void)
{
    long long now = gw_now_ms();
    if (!b.enabled || now < b.due) return 0;
    b.due = now + SAMPLE_MS; reap_reboot(now);
    if (b.exit_phase) goto done;
    if (!b.primary) {
        int primary = busy(1);
        if (primary < 0) { release(); b.phase = "lock-error"; b.due = now + RETRY_MS; goto done; }
        if (primary) {
            release();
            if (busy(0) == 1) b.exit_phase = "handed-over";
            b.phase = "yielding"; goto done;
        }
    }
    if (b.owner < 0 && !compatible_entry()) {
        release(); b.phase = "legacy-script"; b.due = now + RETRY_MS; goto done;
    }
    if (b.input < 0 && open_input()) {
        release(); b.phase = "gpio-unavailable"; b.due = now + RETRY_MS; goto done;
    }
    if (b.primary && b.gate < 0) {
        b.gate = take_lock(1);
        if (b.gate < 0) { release(); b.phase = "primary-busy"; goto done; }
    }
    if (b.owner < 0) {
        b.owner = take_lock(0);
        if (b.owner < 0) {
            if (!b.primary && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                release(); b.exit_phase = "duplicate";
            }
            b.phase = "waiting-owner"; goto done;
        }
        b.armed = 0; b.pressed = 0; b.phase = "waiting-release";
    }
    b.level = level();
    if (b.level < 0) {
        release(); b.phase = "gpio-unavailable"; b.due = now + RETRY_MS; goto done;
    }
    long long sampled = gw_now_ms();
    b.due = sampled + SAMPLE_MS;
    if (b.level) {
        b.armed = 1; b.pressed = 0;
        if (!reboot_pid) b.phase = "watching";
    } else if (b.armed) {
        if (!b.pressed || sampled - b.last_sample > MAX_SAMPLE_GAP_MS) {
            /* A gap in sampling may have hidden a release. */
            b.pressed = sampled; b.phase = "debouncing";
        } else if (sampled - b.pressed >= PRESS_MS) {
            b.armed = 0; b.pressed = 0;
            if (!reboot_pid) {
                b.requests++;
                if (!b.request || b.request(b.context)) {
                    b.reboot_result = REBOOT_FAILED;
                    b.phase = "reboot-failed";
                } else {
                    b.reboot_result = reboot_pid ? REBOOT_PENDING : REBOOT_ACCEPTED;
                    b.phase = "reboot-requested";
                }
            }
        }
    }
    b.last_sample = sampled;
done:
    /* Release GPIO ownership promptly. Reap any submitted request before exiting. */
    if (b.exit_phase) b.phase = b.exit_phase;
    publish();
    return b.exit_phase && !reboot_pid;
}
cJSON *buttons_snapshot(void)
{
    static const char *const results[] = {"none", "pending", "accepted", "failed", "timeout"};
    pthread_mutex_lock(&report_lock);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "enabled", report.enabled);
    cJSON_AddBoolToObject(o, "managed", report.managed);
    cJSON_AddStringToObject(o, "owner", report.enabled ? (report.primary ? "gw-agent" : "fallback") : "none");
    cJSON_AddNumberToObject(o, "gpio", 96);
    cJSON_AddNumberToObject(o, "level", report.level);
    cJSON_AddBoolToObject(o, "armed", report.armed);
    cJSON_AddNumberToObject(o, "requests", report.requests);
    cJSON_AddStringToObject(o, "phase", report.phase[0] ? report.phase : "disabled");
    cJSON_AddStringToObject(o, "rebootResult", results[report.reboot_result]);
    pthread_mutex_unlock(&report_lock); return o;
}
int buttons_request_reboot(void *unused)
{
    (void)unused;
    if (reboot_pid) return -1;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t actions;
    if (posix_spawnattr_init(&attr)) return -1;
    if (posix_spawn_file_actions_init(&actions)) { posix_spawnattr_destroy(&attr); return -1; }
    sigset_t empty, defaults;
    sigemptyset(&empty); sigemptyset(&defaults);
    sigaddset(&defaults, SIGTERM); sigaddset(&defaults, SIGINT); sigaddset(&defaults, SIGPIPE);
    int error = posix_spawnattr_setsigmask(&attr, &empty);
    error |= posix_spawnattr_setsigdefault(&attr, &defaults);
    error |= posix_spawnattr_setpgroup(&attr, 0);
    error |= posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
    error |= posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
    error |= posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    error |= posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
    char *argv[] = {"/sbin/reboot", NULL};
    char *env[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "LANG=C", NULL};
    pid_t child = 0;
    if (!error) error = posix_spawn(&child, argv[0], &actions, &attr, argv, env);
    posix_spawn_file_actions_destroy(&actions); posix_spawnattr_destroy(&attr);
    if (error) { gw_log("重启按键：无法提交重启请求 (%d)", error); return -1; }
    reboot_pid = child; reboot_due = gw_now_ms() + 5000;
    gw_log("重启按键：已请求正常重启"); return 0;
}
static volatile sig_atomic_t fallback_stop;
static void stop_fallback(int sig) { (void)sig; fallback_stop = 1; }
int buttons_fallback(void)
{
    struct sigaction sa = {.sa_handler = stop_fallback};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL); sigaction(SIGHUP, &sa, NULL);
    buttons_init(0, buttons_request_reboot, NULL);
    while (!fallback_stop && !buttons_tick()) poll(NULL, 0, SAMPLE_MS);
    buttons_close(); return 0;
}
