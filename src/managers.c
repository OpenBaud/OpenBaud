/* One event loop owns all hardware modules. Callbacks never wait for replies. */
#include "device.h"
#include "buttons.h"
#include <sys/eventfd.h>
#include <sys/timerfd.h>

static int manager_lock = -1, wake_fd = -1, timer_fd = -1, started;
static unsigned requested, selected;
static pthread_t thread;
static pthread_mutex_t notify_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int stopping, reload_requested;

static long long sooner(long long a, long long b)
{
    return !a || (b && b < a) ? b : a;
}
static void update_network(unsigned mask)
{
    if (mask & DEVICE_RNDIS) {
        if (selected & DEVICE_RNDIS) rndis_reload();
        else if (!rndis_init()) selected |= DEVICE_RNDIS;
    }
    if (mask & DEVICE_WAN) {
        if (selected & DEVICE_WAN) wan_reload();
        else if (!wan_init()) selected |= DEVICE_WAN;
    }
}
static void modules_close(void)
{
    if (selected & DEVICE_BUTTON) buttons_close();
    if (selected & DEVICE_LED) led_close();
    if (selected & DEVICE_RNDIS) rndis_close();
    if (selected & DEVICE_WAN) wan_close();
}
static void *device_loop(void *arg)
{
    (void)arg;
    if (selected & DEVICE_LED) led_dispatch();
    while (!atomic_load(&stopping)) {
        struct pollfd fds[6] = {{wake_fd,POLLIN,0}, {timer_fd,POLLIN,0},
                               {-1,0,0}, {-1,0,0}, {-1,0,0}, {-1,0,0}};
        long long due = 0;
        if (selected & DEVICE_RNDIS) { rndis_prepare(&fds[2]); due = rndis_deadline(); }
        if (selected & DEVICE_WAN) { wan_prepare(&fds[3]); due = sooner(due, wan_deadline()); }
        if (selected & DEVICE_LED) due = sooner(due, led_deadline());
        if (selected & DEVICE_BUTTON) due = sooner(due, buttons_deadline());
        if (gw_timer_at(timer_fd, due)) { gw_log("设备 timerfd 设置失败"); break; }
        int count = poll(fds, 6, -1);
        if (count < 0) { if (errno == EINTR) continue; gw_log("设备 poll 失败"); break; }
        if (fds[0].revents) gw_drain(wake_fd);
        if (fds[1].revents) gw_drain(timer_fd);
        if (atomic_load(&stopping)) break;
        unsigned reload = (unsigned)atomic_exchange(&reload_requested, 0);
        if (reload) {
            update_network(reload & requested);
            if (selected & reload & DEVICE_LED) led_dispatch();
            continue; /* Reload may close/reuse FDs: discard this poll batch. */
        }
        if (selected & DEVICE_RNDIS) rndis_dispatch(&fds[2]);
        if (selected & DEVICE_WAN) wan_dispatch(&fds[3]);
        if (selected & DEVICE_LED) led_dispatch();
        if (selected & DEVICE_BUTTON) buttons_tick();
    }
    modules_close();
    return NULL;
}
int managers_start_components(unsigned components)
{
    if (started || !components || (components & ~DEVICE_ALL)) return -1;
    manager_lock = device_lock(device_path("GW_MANAGER_LOCK", "/run/gw-agent-managers.lock"));
    if (manager_lock < 0) { gw_log("设备管理锁不可用"); return -1; }
    requested = components;
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    atomic_store(&stopping, 0); atomic_store(&reload_requested, 0);
    if (wake_fd < 0 || timer_fd < 0) goto failed;
    update_network(requested);
    if (requested & DEVICE_LED) {
        led_init(wake_fd);
        selected |= DEVICE_LED;
    }
    if (requested & DEVICE_BUTTON) {
        buttons_init(1, buttons_request_reboot, NULL);
        selected |= DEVICE_BUTTON;
    }
    if (!selected || pthread_create(&thread, NULL, device_loop, NULL)) goto failed;
    pthread_mutex_lock(&notify_lock); started = 1; pthread_mutex_unlock(&notify_lock);
    return 0;
failed:
    managers_stop();
    return -1;
}
int managers_start(void) { return managers_start_components(DEVICE_ALL); }
void managers_stop(void)
{
    pthread_mutex_lock(&notify_lock);
    int join = started; started = 0;
    if (join) { atomic_store(&stopping, 1); gw_wake(wake_fd); }
    pthread_mutex_unlock(&notify_lock);
    if (join) pthread_join(thread, NULL);
    else modules_close();
    if (wake_fd >= 0) close(wake_fd);
    if (timer_fd >= 0) close(timer_fd);
    if (manager_lock >= 0) close(manager_lock);
    wake_fd = timer_fd = manager_lock = -1; requested = selected = 0;
}
void managers_reload(void)
{
    pthread_mutex_lock(&notify_lock);
    if (started) { atomic_fetch_or(&reload_requested, DEVICE_ALL); gw_wake(wake_fd); }
    pthread_mutex_unlock(&notify_lock);
}
void managers_reload_modem(void)
{
    pthread_mutex_lock(&notify_lock);
    if (started) { atomic_fetch_or(&reload_requested, DEVICE_RNDIS); gw_wake(wake_fd); }
    pthread_mutex_unlock(&notify_lock);
}
