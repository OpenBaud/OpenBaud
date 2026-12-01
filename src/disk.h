#ifndef GW_DISK_H
#define GW_DISK_H
#include "uploads.h"

#define DISK_CLIENTS 64
#define DISK_CHUNK (64u * 1024u)
/* run executes on the storage owner, or on the application owner when apps is set; complete/destroy run on the HTTP owner.
 * The queue owns a successfully submitted job until destroy returns. */
typedef struct disk_job {
    struct disk_job *next;
    uint64_t cookie;
    long long deadline;
    size_t charge;
    int error, detached, apps; /* apps: run on the independent application queue */
    void (*run)(struct disk_job *);
    void (*complete)(struct disk_job *);
    void (*destroy)(struct disk_job *);
} disk_job;
int disk_start(void);
void disk_stop(void);
int disk_event_fd(void);
int disk_submit(disk_job *job);
void disk_dispatch(void);
void disk_watch(size_t slot, uint64_t cookie);
/* Connector confirmation is independent of the HTTP client and regular queue. */
void disk_thread_deleted(const char *thread);
/* The application owner streams app packages. The storage owner streams everything else. */
ssize_t disk_read(uint64_t cookie, const char *id, size_t offset,
                  void *data, size_t capacity, gw_file *file);
/* "plugin-package:<id>" downloads. Set once by plugins_init before the storage owner starts; binaries
 * without the plugin module leave it NULL and such downloads answer 404. Returns an fd or -status. */
extern int (*disk_plugin_package_open)(const char *id, gw_file *file);
/* Gateway apps (docs/95). Set once by apps_init before the storage owner starts; NULL leaves /api/apps
 * answering 404 and app credentials unknown. action, package_open and tick run on the
 * application owner; turn runs on the storage owner; token runs on the HTTP owner. */
typedef struct {
    int (*action)(const cJSON *request, cJSON **result);
    int (*token)(const char *value, size_t length);
    int (*package_open)(const char *id, gw_file *file);
    void (*tick)(int poked);
    int (*turn)(const char *thread, const cJSON *refs, char **context);   /* prepare_turn: save versions, build context */
} disk_apps_ops;
extern const disk_apps_ops *disk_apps;
void disk_apps_poke(void);   /* any thread: check for unregistered programs soon */
#define DISK_APPS_DONE_MAX 8
typedef struct { char thread[80], turn[80]; double at; } disk_apps_done_t;   /* at: wall clock ms, like change records */
void disk_apps_turn_done(const char *thread, const char *turn);   /* any thread: a turn of this conversation ended */
int disk_apps_take_done(disk_apps_done_t out[DISK_APPS_DONE_MAX]);   /* storage owner */
#endif
