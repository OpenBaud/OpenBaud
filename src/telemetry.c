/* 文件型设备接口没有可靠的变更通知:由 timerfd 触发采样,独立线程隔离文件 IO。
 * HTTP 只读最近一次完成的快照;采样期间仍可处理请求和 SSE。 */
#include "device.h"
#include <stdatomic.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>

static pthread_t tid;
static int wake_fd = -1, timer_fd = -1, started;
static atomic_int stopping;
static int observe_system_wan;
static pthread_mutex_t notify_lock = PTHREAD_MUTEX_INITIALIZER;

void telemetry_request(void)
{
    pthread_mutex_lock(&notify_lock);
    if (started) gw_wake(wake_fd);
    pthread_mutex_unlock(&notify_lock);
}

static void *sample_worker(void *arg)
{
    (void)arg;
    struct pollfd fds[] = {{wake_fd, POLLIN, 0}, {timer_fd, POLLIN, 0}};
    while (!atomic_load(&stopping)) {
        int n = poll(fds, 2, -1);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (fds[0].revents) gw_drain(wake_fd);
        if (atomic_load(&stopping)) break;
        if ((fds[1].revents & POLLIN) || (fds[0].revents & POLLIN)) {
            if (fds[1].revents & POLLIN) gw_drain(timer_fd);
            cJSON *o = cJSON_CreateObject();
            if (observe_system_wan) wan_observe();
            cJSON_AddItemToObject(o, "modem", modem_snapshot());
            cJSON_AddItemToObject(o, "net", netman_snapshot());
            cJSON_AddItemToObject(o, "codex", cx_health_snapshot());
            cJSON_AddNumberToObject(o, "sampledAt", (double)time(NULL));
            char *json = cJSON_PrintUnformatted(o);
            if (json) httpd_broadcast("telemetry", json);
            free(json);
            cJSON_Delete(o);
            if (gw_timer_at(timer_fd, gw_now_ms() + 5000) != 0) break;
        }
    }
    return NULL;
}

int telemetry_start(int observe_wan)
{
    observe_system_wan = observe_wan;
    atomic_store(&stopping, 0);
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (wake_fd < 0 || timer_fd < 0 ||
        gw_timer_at(timer_fd, gw_now_ms() + 1) != 0 ||
        pthread_create(&tid, NULL, sample_worker, NULL) != 0) {
        if (wake_fd >= 0) close(wake_fd);
        if (timer_fd >= 0) close(timer_fd);
        wake_fd = timer_fd = -1;
        return -1;
    }
    pthread_mutex_lock(&notify_lock); started = 1; pthread_mutex_unlock(&notify_lock);
    return 0;
}

void telemetry_stop(void)
{
    if (!started) return;
    pthread_mutex_lock(&notify_lock); started = 0; pthread_mutex_unlock(&notify_lock);
    atomic_store(&stopping, 1);
    gw_wake(wake_fd);
    pthread_join(tid, NULL);
    close(wake_fd); close(timer_fd);
    wake_fd = timer_fd = -1;
    started = 0;
}
