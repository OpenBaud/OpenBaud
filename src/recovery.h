#ifndef GW_RECOVERY_H
#define GW_RECOVERY_H
#include "gw.h"

typedef struct {
    int mode; /* 0 inherited, 1 direct, 2 manual */
    unsigned revision;
    char server[512], username[128], password[256], no_proxy[512];
} proxy_settings;
typedef struct { int enabled, delay; unsigned revision; char profile[40]; } rescue_settings;
/* Startup / disk owner only for files. Readers only copy bounded memory. */
void recovery_init(void);
char *setup_read_file(const char *path, size_t limit);
int setup_write_file(const char *path, const void *data, size_t length, unsigned mode);
void proxy_copy(proxy_settings *out);
void proxy_url(const proxy_settings *p, char *out, size_t size);
void rescue_copy(rescue_settings *out);
cJSON *recovery_snapshot(void);
/* Report a durable APN change even if retiring its transaction marker fails. */
int recovery_save(const char *action, const cJSON *req, cJSON **result, int *reload_modem, int *visible_change);
long long recovery_step(void); /* HTTP owner; queues rollback IO */
#endif
