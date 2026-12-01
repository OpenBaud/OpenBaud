/* Link wrapping guarantees that even reboot-spawn tests cannot reboot the host. */
#include "buttons.h"
#include <signal.h>
#include <spawn.h>
#include <poll.h>

static volatile sig_atomic_t stopping;
static int fail_request;
static const char *spawn_mode;
static void stop(int sig) { (void)sig; stopping = 1; }
static int request(void *context) { (void)context; return fail_request ? -1 : 0; }
int __real_posix_spawn(pid_t *, const char *, const posix_spawn_file_actions_t *,
                      const posix_spawnattr_t *, char *const[], char *const[]);
int __wrap_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                      const posix_spawnattr_t *attr, char *const argv[], char *const env[])
{
    short flags; sigset_t mask, defaults; pid_t group;
    if (strcmp(path, "/sbin/reboot") || strcmp(argv[0], path) || argv[1] || !spawn_mode ||
        strcmp(env[0], "PATH=/usr/sbin:/usr/bin:/sbin:/bin") || strcmp(env[1], "LANG=C") || env[2] ||
        posix_spawnattr_getflags(attr, &flags) ||
        flags != (POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP) ||
        posix_spawnattr_getsigmask(attr, &mask) || sigismember(&mask, SIGTERM) ||
        posix_spawnattr_getsigdefault(attr, &defaults) || !sigismember(&defaults, SIGTERM) ||
        posix_spawnattr_getpgroup(attr, &group) || group) abort();
    if (!strcmp(spawn_mode, "spawn-error")) return ENOENT;
    if (!strcmp(spawn_mode, "spawn-gated") || !strcmp(spawn_mode, "spawn-gated-fail")) {
        const char *gate = getenv("GW_BUTTON_TEST_REBOOT_GATE");
        if (!gate || !*gate) abort();
        char *status = !strcmp(spawn_mode, "spawn-gated-fail") ? "7" : "0";
        char *safe[] = {"/bin/sh", "-c", "while [ ! -f \"$1\" ]; do sleep .05; done; exit \"$2\"",
                        "gw-button-fixture", (char *)gate, status, NULL};
        return __real_posix_spawn(pid, safe[0], actions, attr, safe, env);
    }
    const char *script = !strcmp(spawn_mode, "spawn-timeout") ? "exec sleep 30" :
                         !strcmp(spawn_mode, "spawn-fail") ? "exit 7" : "exit 0";
    char *safe[] = {"/bin/sh", "-c", (char *)script, NULL};
    return __real_posix_spawn(pid, safe[0], actions, attr, safe, env);
}
int main(int argc, char **argv)
{
    /* Refuse to run the fixture against real hardware, even by accident. */
    const char *root = getenv("GW_GPIO_ROOT");
    if (argc != 2 || !root || !strncmp(root, "/sys", 4) ||
        !getenv("GW_BUTTON_LOCK") || !getenv("GW_BUTTON_PRIMARY_LOCK")) return 2;
    struct sigaction sa = {.sa_handler = stop}; sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
    fail_request = !strcmp(argv[1], "request-fail");
    if (!strncmp(argv[1], "spawn-", 6)) spawn_mode = argv[1];
    if (!strcmp(argv[1], "fallback-spawn")) spawn_mode = "spawn-gated";
    int primary = strcmp(argv[1], "fallback") && strcmp(argv[1], "fallback-spawn");
    buttons_init(primary, spawn_mode ? buttons_request_reboot : request, NULL);
    while (!stopping) {
        int done = buttons_tick();
        cJSON *o = buttons_snapshot(); char *json = cJSON_PrintUnformatted(o);
        if (json) { puts(json); fflush(stdout); free(json); } cJSON_Delete(o);
        if (done) break;
        poll(NULL, 0, 20);
    }
    buttons_close(); return 0;
}
