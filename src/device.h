#ifndef GW_DEVICE_H
#define GW_DEVICE_H
#include "gw.h"
#include <stdatomic.h>
#include <poll.h>

const char *device_path(const char *variable, const char *fallback);
int device_gpio_open(unsigned pin, int initial_value);
int device_gpio_set(int fd, int value);
int device_lock(const char *path);
int managers_start(void);
enum { DEVICE_RNDIS = 1, DEVICE_WAN = 2, DEVICE_LED = 4, DEVICE_BUTTON = 8, DEVICE_ALL = 15 };
/* Select components for isolated tests; production starts DEVICE_ALL. */
int managers_start_components(unsigned components);
void managers_stop(void);
void managers_reload(void);
void managers_reload_modem(void);
/* Ownership transfers to the shared loop after init. prepare/dispatch/reload/
 * deadline are loop-only; dispatch must never wait for a reply or deadline. */
int rndis_init(void);
void rndis_close(void);
void rndis_reload(void);
void rndis_prepare(struct pollfd *fd);
void rndis_dispatch(const struct pollfd *fd);
long long rndis_deadline(void);
cJSON *rndis_snapshot(void);
int wan_init(void);
void wan_close(void);
void wan_reload(void);
void wan_prepare(struct pollfd fds[3]);
void wan_dispatch(const struct pollfd fds[3]);
long long wan_deadline(void);
int wan_internet_state(void);
void wan_observe(void); /* Generic mode, telemetry thread only. */
cJSON *wan_snapshot(void);
void led_init(int wake_fd);
void led_close(void);
void led_dispatch(void);
long long led_deadline(void);
void led_modem_state(int registered, int searching);
void led_network_state(int has_default, int online, int activity);
void telemetry_request(void);
#endif
