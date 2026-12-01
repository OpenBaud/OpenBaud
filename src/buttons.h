#ifndef GW_BUTTONS_H
#define GW_BUTTONS_H
#include "gw.h"

/* Owned by the hardware loop, or the short-lived boot fallback. No GPIO writes. */
void buttons_init(int primary, int (*request_reboot)(void *), void *context);
void buttons_close(void);
int buttons_tick(void); /* 1: fallback has handed ownership to the primary. */
long long buttons_deadline(void);
cJSON *buttons_snapshot(void);
int buttons_request_reboot(void *unused);
int buttons_fallback(void);
#endif
