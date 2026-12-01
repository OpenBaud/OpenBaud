#ifndef GW_NET_SETUP_H
#define GW_NET_SETUP_H
#include "gw.h"
/* HTTP owner only. All NetworkManager D-Bus calls are asynchronous. */
void net_setup_init(int epoll_fd);
long long net_setup_step(void);
void net_setup_close(void);
cJSON *net_setup_snapshot(void);
int net_setup_action(const char *action, const cJSON *req, cJSON **result);
#endif
