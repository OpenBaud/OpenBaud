#ifndef GW_MODEL_PROBE_H
#define GW_MODEL_PROBE_H
#include "gw.h"
/* Network work advances in bounded steps on the existing disk worker. */
int model_probe_start(const cJSON *request, cJSON **out);
cJSON *model_probe_snapshot(void);
long long model_probe_step(void);
void model_probe_close(void); /* after disk_stop, before curl_global_cleanup */
#endif
