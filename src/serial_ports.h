#ifndef GW_SERIAL_PORTS_H
#define GW_SERIAL_PORTS_H
#include "gw.h"

/* Immutable board mapping, loaded before workers start. No file I/O when a
 * plugin resolves a channel. Listing probes device presence on the disk worker. */
void serial_ports_init(void);
const char *serial_ports_resolve(const char *port);
cJSON *serial_ports_options(void);
cJSON *serial_ports_paths(void);
const char *serial_ports_status(void);
/* Shared by Wasm channels, native masters and RTU slaves. flock protects even
 * privileged callers; TIOCEXCL also rejects non-cooperating unprivileged opens. */
int serial_ports_open(const char *,unsigned,unsigned,const char *,unsigned,int);
void serial_ports_close(int);
#endif
