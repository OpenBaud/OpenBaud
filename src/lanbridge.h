#ifndef GW_LANBRIDGE_H
#define GW_LANBRIDGE_H
#include "gw.h"
void lanbridge_init(void);
void lanbridge_close(void); /* after disk_stop */
void lanbridge_refresh(void);
long long lanbridge_step(void); /* HTTP owner: queues bounded storage steps */
cJSON *lanbridge_snapshot(void);
int lanbridge_busy(void);
int lanbridge_action(const cJSON *request, cJSON **out); /* storage owner only */
#endif
