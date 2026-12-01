#ifndef GW_PLATFORM_SETUP_H
#define GW_PLATFORM_SETUP_H
#include "gw.h"
void platform_setup_init(int epfd);
long long platform_setup_step(int internet); /* -1 unknown, 0 offline, 1 online */
void platform_setup_close(void);
cJSON *platform_setup_snapshot(void);
int platform_setup_action(const char *action,const cJSON *req,cJSON **out);
int platform_rescue_valid(const cJSON *req);
void platform_ntp_saved(void);
#endif
