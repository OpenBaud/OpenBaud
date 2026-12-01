#ifndef GW_LANBRIDGE_BUS_H
#define GW_LANBRIDGE_BUS_H
#include "gw.h"
#include <netinet/in.h>
int lb_bus_init(const char *root);
void lb_bus_close(void);
int lb_bus_resolve(const char *host);
struct in_addr lb_bus_address(void);
int lb_bus_port(const char *iface, unsigned index, int claim); /* preserve prior NM ownership */
int lb_bus_dhcp(int enable); /* 0 stop, 1 reconcile, 2 observe; never a default route */
int lb_bus_step(void); /* 0 pending, 1 completed, negative errno */
#endif
