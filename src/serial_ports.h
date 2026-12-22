#ifndef GW_SERIAL_PORTS_H
#define GW_SERIAL_PORTS_H
#include "gw.h"

#define SERIAL_COM_MAX 256  /* Largest supported numeric panel label. */

/* Immutable board mapping, loaded before workers start. No file I/O when a
 * plugin resolves a channel. Listing probes device presence on the disk worker. */
void serial_ports_init(void);
void serial_ports_init_once(void);
/* Passive inspection only. Never open, lock or configure a tty. */
cJSON *serial_ports_inspect(void);
struct stat;
/* NULL when clear. Otherwise a reason to stop before configuring or sending. */
const char *serial_port_conflict(const struct stat *node, int skip);
/* One explicit, fixed FC03 request on an idle mapped COM port. Worker only. */
int serial_probe_run(const char *port, cJSON **out);
const char *serial_ports_resolve(const char *port);
cJSON *serial_ports_options(void);
cJSON *serial_ports_paths(void);
const char *serial_ports_status(void);
/* Shared by Wasm channels, native masters and RTU slaves. flock protects even
 * privileged callers; TIOCEXCL also rejects non-cooperating unprivileged opens. */
int serial_ports_open(const char *,unsigned,unsigned,const char *,unsigned,int);
void serial_ports_close(int);
#endif
