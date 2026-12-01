/* GPIO output has one owner; producers publish state and wake its event loop. */
#include "device.h"
#include <poll.h>
enum { ACTIVITY_PULSE_MS = 250 };
static atomic_int turn, approval, registered, searching, has_route, online, managed, requested;
static _Atomic long long activity_until;
static pthread_mutex_t wake_lock = PTHREAD_MUTEX_INITIALIZER;
static int notify_fd = -1;
static void changed(void)
{
    pthread_mutex_lock(&wake_lock);
    if (notify_fd >= 0) gw_wake(notify_fd);
    pthread_mutex_unlock(&wake_lock);
}
void led_set_turn(int on) { atomic_store(&turn, on != 0); changed(); }
void led_set_approval(int on) { atomic_store(&approval, on != 0); changed(); }
void led_modem_state(int reg, int search)
{
    atomic_store(&registered, reg != 0); atomic_store(&searching, search != 0); changed();
}
void led_network_state(int route, int connected, int activity)
{
    atomic_store(&has_route, route != 0); atomic_store(&online, connected != 0);
    if (activity) atomic_store(&activity_until, gw_now_ms() + ACTIVITY_PULSE_MS);
    changed();
}
static int gpio_fd[4] = {-1,-1,-1,-1}, previous[4] = {-1,-1,-1,-1};
static long long due, retry_at;
long long led_deadline(void) { return due; }
void led_dispatch(void)
{
    const unsigned pins[] = {97, 104, 109, 110};
    long long now = gw_now_ms();
    int ready = 1;
    for (int i = 0; i < 4; i++) {
        if (gpio_fd[i] < 0 && now >= retry_at) gpio_fd[i] = device_gpio_open(pins[i], 1);
        if (gpio_fd[i] < 0) ready = 0;
    }
    int blink = (int)((now / 500) & 1), fast = (int)((now / 125) & 1);
    int in_turn = atomic_load(&turn), awaiting_approval = atomic_load(&approval);
    int is_searching = atomic_load(&searching), has_default = atomic_load(&has_route);
    int is_online = atomic_load(&online);
    long long pulse_end = atomic_load(&activity_until);
    int data = pulse_end > now;
    if (in_turn) data = blink;
    if (awaiting_approval) data = fast;
    int values[] = {1, atomic_load(&registered) ? 1 : is_searching ? blink : 0,
                    data, !has_default ? 0 : is_online ? 1 : blink};
    for (int i = 0; i < 4; i++) if (gpio_fd[i] >= 0 && values[i] != previous[i]) {
        if (device_gpio_set(gpio_fd[i], !values[i])) {
            close(gpio_fd[i]); gpio_fd[i] = -1; ready = 0; previous[i] = -1;
        } else previous[i] = values[i];
    }
    atomic_store(&managed, ready);
    if (!ready && now >= retry_at) retry_at = now + 1000;
    due = ready ? 0 : retry_at;
    long long blink_at = 0;
    if (is_searching || (has_default && !is_online) || in_turn) blink_at = (now / 500 + 1) * 500;
    if (awaiting_approval) blink_at = (now / 125 + 1) * 125;
    if (blink_at && (!due || blink_at < due)) due = blink_at;
    if (!awaiting_approval && !in_turn && pulse_end > now && (!due || pulse_end < due)) due = pulse_end;
}
void led_init(int wake_fd)
{
    due = gw_now_ms(); retry_at = 0;
    atomic_store(&requested, 1);
    pthread_mutex_lock(&wake_lock); notify_fd = wake_fd; pthread_mutex_unlock(&wake_lock);
}
void led_close(void)
{
    pthread_mutex_lock(&wake_lock); notify_fd = -1; pthread_mutex_unlock(&wake_lock);
    atomic_store(&managed, 0); atomic_store(&requested, 0);
    for (int i = 0; i < 4; i++) {
        if (gpio_fd[i] >= 0) { device_gpio_set(gpio_fd[i], 1); close(gpio_fd[i]); }
        gpio_fd[i] = previous[i] = -1;
    }
    due = 0;
}
cJSON *led_snapshot(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "turn", atomic_load(&turn));
    cJSON_AddBoolToObject(o, "approval", atomic_load(&approval));
    cJSON_AddBoolToObject(o, "hwManaged", atomic_load(&managed));
    cJSON_AddStringToObject(o, "mode", atomic_load(&managed) ? "gpio" : atomic_load(&requested) ? "gpio_error" : "virtual");
    return o;
}
