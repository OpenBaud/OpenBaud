#ifndef GW_APPS_H
#define GW_APPS_H
/* Gateway apps (docs/95): long-running programs Codex or a person deployed on the gateway — a directory,
 * systemd units, an optional port. Registered apps get a read-only credential; unregistered ones are
 * found by a periodic check of unit files, listening sockets and cron entries. Everything except the
 * credential lookup is serialized by the application owner; exports and turn preparation use a
 * nonblocking registry lock on the storage thread. */
#include "gw.h"

#define APPS_MAX 32
#define APP_UNITS_MAX 4
#define APP_DATA_MAX 4
#define APP_EXTRA_MAX 8
#define APP_TREE_FILES_MAX 4096
#define APP_TREE_BYTES_MAX (64u * 1024u * 1024u)
#define APP_TOKEN_PREFIX "gwa_"
#define APP_TOKEN_LEN 68   /* "gwa_" + 64 hex */

/* Main thread, before the storage owner starts. Loads the registry, takes the baseline the first time
 * and installs the disk hooks. GW_APPS_HOME (default /usr/local/gw-agent/apps); an empty value leaves
 * the feature off. */
void apps_init(void);
/* Transient CLI: gw-agent --app register|update|list ... */
int app_cli(int argc, char **argv);
#endif
