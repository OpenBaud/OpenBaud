#ifndef GW_INSTALLER_H
#define GW_INSTALLER_H
#include "gw.h"
cx_maintenance_t installer_init(void); /* recover interrupted replacement before startup */
cJSON *installer_snapshot(void);
int installer_action(const char *action,const cJSON *req,cJSON **out); /* disk owner */
int installer_chunk(const char *session,size_t offset,const void *data,size_t length,cJSON **out);
long long installer_step(void); /* HTTP owner; bounded jobs in existing disk queue */
void installer_close(void); /* after disk owner joined */
#endif
