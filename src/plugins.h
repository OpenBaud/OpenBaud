#ifndef GW_PLUGINS_H
#define GW_PLUGINS_H
#include "gw.h"
#define PLUGIN_STATE_MAX (64u * 1024u * 1024u)
#define PLUGIN_RESPONSE_MAX (128u * 1024u * 1024u)
void plugins_init(void);
/* Storage owner only. All mutations and native CLI calls stay off HTTP. */
int plugins_action(const cJSON *, cJSON **);
int plugins_mcp(const cJSON *, cJSON **);
int plugins_is_catalog(const cJSON *request, int mcp);
int plugins_catalog_json(const cJSON *request, int mcp, char **json);
int plugins_thread(const cJSON *, cJSON **);
int plugins_thread_started(const char *,const cJSON *,cJSON **);
int plugins_release_thread(const char *); /* Storage owner; release creation state owned by a deleted conversation. */
/* Enrich only the initial goal on the oldest history page; storage owner, read-only. */
void plugins_history_context(const char *, cJSON *);
/* Disk thread: [{kind:"device",instanceId}] -> GW_DEVICE_CONTEXT_PREFIX + JSON of each device as the
 * gateway holds it now (malloc'd, at most GW_DEVICE_CONTEXT_MAX bytes). 0 or an HTTP status. */
int plugins_turn_context(const cJSON *refs, char **out);
cJSON *plugins_conversation_task(const char *); /* Unique task, storage owner; read-only. */
cJSON *plugins_conversation_cards(const char *); /* Storage owner, bounded card snapshots. */
int plugins_cards_release_thread(const char *);
int plugins_cards_feedback(const char *,const cJSON *,char **); /* Storage owner; consume one user submission for a turn. */
int plugins_cards_feedback_rejected(const char *thread, const char *id, const char *request_id);
int plugins_library(const cJSON *, cJSON **);
void plugins_tick(void); /* HTTP owner; only schedules a detached disk job. */
const char *plugins_home(void);
int plugins_cli(int, char **);
int plugins_test(const char *);
#endif
