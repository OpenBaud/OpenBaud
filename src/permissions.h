#ifndef GW_PERMISSIONS_H
#define GW_PERMISSIONS_H
#include "gw.h"

/* Bootstrap/disk-worker writes; HTTP and connector read a bounded memory snapshot.
 * An absent file preserves native Codex configuration. An invalid file blocks
 * new turns until repaired, rather than silently restoring broader permissions. */
void permissions_init(void);
cJSON *permissions_snapshot(void);
unsigned permissions_revision(void);
int permissions_save(const cJSON *request, cJSON **result);
int permissions_apply(cJSON *params, int turn, unsigned child_revision);
void permissions_resume(cJSON *resume, const cJSON *turn);
#endif
