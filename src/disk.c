/* Bounded storage executor. All attachment filesystem state has one owner. */
#include "disk.h"
#include "history.h"
#include <stdatomic.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>

#define JOBS_MAX 32
#define BYTES_MAX (8u * 1024u * 1024u)
#define DELETED_THREADS_MAX 1024
static pthread_t thread;
static pthread_t app_thread;
static int app_started, app_wake_fd = -1;
typedef struct {
    disk_job *head, *tail;
    size_t count, bytes;
} disk_queue;
static disk_queue storage_queue, app_queue;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int stopping, accepting;
static _Atomic uint64_t live[DISK_CLIENTS];
static int started, wake_fd = -1, done_fd = -1, timer_fd = -1;
static disk_job *done_head, *done_tail;
static char deleted_threads[DELETED_THREADS_MAX][80];
static size_t deleted_count;
typedef struct { uint64_t cookie; int fd; gw_file file; } disk_stream;
static disk_stream storage_streams[DISK_CLIENTS], app_streams[DISK_CLIENTS];

static int alive(uint64_t cookie)
{
    for (size_t i = 0; i < DISK_CLIENTS; i++)
        if (atomic_load(&live[i]) == cookie && cookie) return 1;
    return 0;
}
void disk_watch(size_t slot, uint64_t cookie)
{
    if (slot >= DISK_CLIENTS) return;
    atomic_store(&live[slot], cookie);
    if (started) gw_wake(wake_fd);
    if (app_started) gw_wake(app_wake_fd);
}
void disk_thread_deleted(const char *thread)
{
    if(!thread||!*thread||strlen(thread)>=sizeof(deleted_threads[0]))return;
    pthread_mutex_lock(&lock);
    if(!started||atomic_load(&stopping)){pthread_mutex_unlock(&lock);return;}
    for(size_t i=0;i<deleted_count;i++)if(!strcmp(deleted_threads[i],thread)){
        pthread_mutex_unlock(&lock);return;
    }
    if(deleted_count==DELETED_THREADS_MAX){
        pthread_mutex_unlock(&lock);gw_log("Deleted conversation receipt queue is full");return;
    }
    snprintf(deleted_threads[deleted_count++],sizeof(deleted_threads[0]),"%s",thread);
    gw_wake(wake_fd);
    pthread_mutex_unlock(&lock);
}
/* Keep a failed receipt in memory until storage can accept it. The file then
 * owns cleanup retries, including across a process restart. */
static int persist_thread_deletes(void)
{
    for(int budget=0;budget<4;budget++){
        char thread[80];
        pthread_mutex_lock(&lock);
        if(!deleted_count){pthread_mutex_unlock(&lock);return 0;}
        memcpy(thread,deleted_threads[0],sizeof(thread));
        pthread_mutex_unlock(&lock);
        if(uploads_record_thread_delete(thread))return -1;
        pthread_mutex_lock(&lock);
        deleted_count--;
        memmove(deleted_threads,deleted_threads+1,deleted_count*sizeof(deleted_threads[0]));
        pthread_mutex_unlock(&lock);
    }
    pthread_mutex_lock(&lock);
    if(deleted_count)gw_wake(wake_fd);
    pthread_mutex_unlock(&lock);
    return 0;
}
static void close_stream(disk_stream *stream)
{
    if (stream->cookie) close(stream->fd);
    stream->cookie = 0;
}
static void reap_streams(disk_stream streams[DISK_CLIENTS], int all)
{
    for (size_t i = 0; i < DISK_CLIENTS; i++)
        if (streams[i].cookie && (all || !alive(streams[i].cookie))) close_stream(&streams[i]);
}
int (*disk_plugin_package_open)(const char *, gw_file *);
const disk_apps_ops *disk_apps;
static atomic_int apps_poked;
static pthread_mutex_t apps_lock = PTHREAD_MUTEX_INITIALIZER;
static disk_apps_done_t apps_done[DISK_APPS_DONE_MAX];
static int apps_done_count;
void disk_apps_poke(void) { atomic_store(&apps_poked, 1); if (started && app_wake_fd >= 0) gw_wake(app_wake_fd); }
void disk_apps_turn_done(const char *thread, const char *turn)
{
    pthread_mutex_lock(&apps_lock);
    if (apps_done_count == DISK_APPS_DONE_MAX) { memmove(apps_done, apps_done + 1, sizeof(apps_done[0]) * (DISK_APPS_DONE_MAX - 1)); apps_done_count--; }
    disk_apps_done_t *d = &apps_done[apps_done_count++];
    snprintf(d->thread, sizeof(d->thread), "%s", thread ? thread : "");
    snprintf(d->turn, sizeof(d->turn), "%s", turn ? turn : "");
    d->at = (double)time(NULL) * 1000.0;
    pthread_mutex_unlock(&apps_lock);
    disk_apps_poke();
}
int disk_apps_take_done(disk_apps_done_t out[DISK_APPS_DONE_MAX])
{
    pthread_mutex_lock(&apps_lock);
    int n = apps_done_count;
    memcpy(out, apps_done, sizeof(apps_done[0]) * (size_t)n);
    apps_done_count = 0;
    pthread_mutex_unlock(&apps_lock);
    return n;
}
ssize_t disk_read(uint64_t cookie, const char *id, size_t offset,
                  void *data, size_t capacity, gw_file *file)
{
    int apps = !strncmp(id, "app-package:", 12);
    if (apps && !disk_apps) return -404;
    disk_stream *streams = apps ? app_streams : storage_streams;
    size_t slot = DISK_CLIENTS;
    for (size_t i = 0; i < DISK_CLIENTS; i++)
        if (streams[i].cookie == cookie) { slot = i; break; }
    if (slot == DISK_CLIENTS) {
        if (offset) return -404;
        for (size_t i = 0; i < DISK_CLIENTS; i++)
            if (!streams[i].cookie) { slot = i; break; }
        if (slot == DISK_CLIENTS) return -503;
        /* Device history exports and plugin packages stream like uploads; their owners open them. */
        int fd = !strncmp(id, "history-export:", 15) ? history_export_open(id + 15, &streams[slot].file)
               : !strncmp(id, "plugin-package:", 15)
                     ? (disk_plugin_package_open ? disk_plugin_package_open(id + 15, &streams[slot].file) : -404)
               : apps ? disk_apps->package_open(id + 12, &streams[slot].file)
                     : uploads_open(id, &streams[slot].file);
        if (fd < 0) return fd;
        streams[slot].cookie = cookie; streams[slot].fd = fd;
    }
    *file = streams[slot].file;
    if (offset >= file->size) { close_stream(&streams[slot]); return -409; }
    size_t wanted = file->size - offset;
    if (wanted > capacity) wanted = capacity;
    ssize_t n;
    do { n = pread(streams[slot].fd, data, wanted, (off_t)offset); }
    while (n < 0 && errno == EINTR);
    if (n <= 0) { close_stream(&streams[slot]); return -503; }
    if (offset + (size_t)n == file->size) close_stream(&streams[slot]);
    return n;
}
int disk_submit(disk_job *job)
{
    pthread_mutex_lock(&lock);
    int apps = job->apps && app_started;
    disk_queue *queue = apps ? &app_queue : &storage_queue;
    if (!started || !atomic_load(&accepting) || atomic_load(&stopping) || queue->count >= JOBS_MAX ||
        job->charge > BYTES_MAX - queue->bytes) { pthread_mutex_unlock(&lock); return -1; }
    job->apps = apps;
    job->next = NULL;
    if (queue->tail) queue->tail->next = job; else queue->head = job;
    queue->tail = job;
    queue->count++;
    queue->bytes += job->charge;
    gw_wake(apps ? app_wake_fd : wake_fd);
    pthread_mutex_unlock(&lock);
    return 0;
}
void disk_dispatch(void)
{
    gw_drain(done_fd);
    pthread_mutex_lock(&lock);
    disk_job *jobs = done_head;
    done_head = done_tail = NULL;
    pthread_mutex_unlock(&lock);
    while (jobs) {
        disk_job *next = jobs->next;
        pthread_mutex_lock(&lock);
        disk_queue *queue = jobs->apps ? &app_queue : &storage_queue;
        queue->count--;
        queue->bytes -= jobs->charge;
        pthread_mutex_unlock(&lock);
        if (!atomic_load(&stopping) && (jobs->detached || alive(jobs->cookie))) jobs->complete(jobs);
        jobs->destroy(jobs);
        jobs = next;
    }
}
static void wake_worker(void) { gw_wake(wake_fd); }
static disk_job *take_job(disk_queue *queue)
{
    pthread_mutex_lock(&lock);
    disk_job *job = queue->head;
    if (job) {
        queue->head = job->next;
        if (!queue->head) queue->tail = NULL;
    }
    pthread_mutex_unlock(&lock);
    return job;
}
static void run_job(disk_job *job)
{
    if (atomic_load(&stopping) || (!job->detached && !alive(job->cookie))) job->error = 499;
    else if (job->deadline <= gw_now_ms()) job->error = 504;
    else job->run(job);
    pthread_mutex_lock(&lock);
    job->next = NULL;
    if (done_tail) done_tail->next = job; else done_head = job;
    done_tail = job;
    pthread_mutex_unlock(&lock);
    gw_wake(done_fd);
}
/* Application service operations may wait for systemd. They must not hold up history or uploads. */
static void *app_worker(void *arg)
{
    (void)arg;
    struct pollfd fd = {app_wake_fd, POLLIN, 0};
    long long next_tick = 0;
    while (!atomic_load(&stopping)) {
        int poked = atomic_exchange(&apps_poked, 0);
        if (disk_apps && (poked || gw_now_ms() >= next_tick)) {
            disk_apps->tick(poked);
            next_tick = gw_now_ms() + 15000;
        }
        reap_streams(app_streams, 0);
        disk_job *job = take_job(&app_queue);
        if (!job) {
            int rc = poll(&fd, 1, 1000);
            if (rc > 0) gw_drain(app_wake_fd);
            continue;
        }
        run_job(job);
    }
    reap_streams(app_streams, 1);
    return NULL;
}
/* Deadlines: upload maintenance every 15 s and the history commit clock;
 * history work is cut into bounded steps that alternate with queued jobs. */
static int arm(long long maintenance, long long history)
{
    return gw_timer_at(timer_fd, history > 0 && history < maintenance ? history : maintenance);
}
static void *worker(void *arg)
{
    (void)arg;
    struct pollfd fds[] = {{wake_fd, POLLIN, 0}, {timer_fd, POLLIN, 0}};
    history_owner_start(wake_worker);
    uploads_retry_thread_cleanup();
    long long receipts_retry_at=0;
    long long maintenance = gw_now_ms() + 15000, history = history_owner_poll(gw_now_ms());
    if (arm(maintenance, history)) goto finished;
    for (;;) {
        int n = poll(fds, 2, history > 0 && history <= gw_now_ms() ? 0 : -1);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (fds[0].revents) gw_drain(wake_fd);
        if (fds[1].revents) gw_drain(timer_fd);
        reap_streams(storage_streams, 0);
        if (atomic_load(&stopping)) break;
        long long now = gw_now_ms();
        if(now>=receipts_retry_at)receipts_retry_at=persist_thread_deletes()?now+15000:0;
        if (now >= maintenance) {
            uploads_retry_thread_cleanup();
            uploads_tick();
            maintenance = gw_now_ms() + 15000;
        }
        history = history_owner_poll(now);
        for (int budget = 0; budget < 4; budget++) {
            disk_job *job = take_job(&storage_queue);
            if (!job) break;
            run_job(job);
        }
        pthread_mutex_lock(&lock);
        if (storage_queue.head) gw_wake(wake_fd);
        pthread_mutex_unlock(&lock);
        long long next=receipts_retry_at&&receipts_retry_at<maintenance?receipts_retry_at:maintenance;
        if (arm(next, history)) break;
    }
finished:
    history_owner_stop();
    /* The connector stops publishing before normal HTTP shutdown. */
    while(!persist_thread_deletes()){
        pthread_mutex_lock(&lock);
        int remaining=deleted_count!=0;
        pthread_mutex_unlock(&lock);
        if(!remaining)break;
    }
    pthread_mutex_lock(&lock);
    if (deleted_count) gw_log("无法持久化 %zu 条会话删除回执，资料引用仍保留", deleted_count);
    atomic_store(&accepting, 0);
    if (!atomic_load(&stopping)) {
        for (disk_job *job = storage_queue.head; job; job = job->next) job->error = 503;
        if (done_tail) done_tail->next = storage_queue.head; else done_head = storage_queue.head;
        if (storage_queue.tail) done_tail = storage_queue.tail;
        storage_queue.head = storage_queue.tail = NULL;
        gw_wake(done_fd);
    }
    pthread_mutex_unlock(&lock);
    reap_streams(storage_streams, 1);
    uploads_destroy();
    return NULL;
}
int disk_start(void)
{
    atomic_store(&stopping, 0);
    atomic_store(&accepting, 1);
    wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    done_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (wake_fd < 0 || done_fd < 0 || timer_fd < 0 || pthread_create(&thread, NULL, worker, NULL)) {
        if (wake_fd >= 0) close(wake_fd);
        if (done_fd >= 0) close(done_fd);
        if (timer_fd >= 0) close(timer_fd);
        wake_fd = done_fd = timer_fd = -1;
        return -1;
    }
    started = 1;
    if (disk_apps) {
        app_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (app_wake_fd < 0 || pthread_create(&app_thread, NULL, app_worker, NULL)) {
            if (app_wake_fd >= 0) close(app_wake_fd);
            app_wake_fd = -1;
            disk_stop();
            return -1;
        }
        app_started = 1;
    }
    return 0;
}
int disk_event_fd(void) { return done_fd; }
static void discard_queue(disk_queue *queue)
{
    while (queue->head) {
        disk_job *job = queue->head;
        queue->head = job->next;
        job->destroy(job);
    }
    *queue = (disk_queue){0};
}
void disk_stop(void)
{
    if (!started) return;
    atomic_store(&stopping, 1);
    gw_wake(wake_fd);
    if (app_started) gw_wake(app_wake_fd);
    pthread_join(thread, NULL);
    if (app_started) { pthread_join(app_thread, NULL); close(app_wake_fd); app_wake_fd = -1; app_started = 0; }
    disk_dispatch();
    discard_queue(&storage_queue);
    discard_queue(&app_queue);
    deleted_count = 0;
    close(wake_fd); close(done_fd); close(timer_fd);
    wake_fd = done_fd = timer_fd = -1; started = 0;
    for (size_t i = 0; i < DISK_CLIENTS; i++) atomic_store(&live[i], 0);
}
