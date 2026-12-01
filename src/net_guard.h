#ifndef GW_NET_GUARD_H
#define GW_NET_GUARD_H
/* Serializes control-plane transactions across the HTTP and storage owners. */
enum { NET_GUARD_SETUP = 1, NET_GUARD_LANBRIDGE = 2 };
int net_guard_acquire(int owner);
void net_guard_release(int owner);
#endif
