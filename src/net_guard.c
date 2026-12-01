#include "net_guard.h"
#include <stdatomic.h>
static atomic_int holder;
int net_guard_acquire(int owner)
{
    int empty = 0;
    return atomic_compare_exchange_strong(&holder, &empty, owner);
}
void net_guard_release(int owner)
{
    atomic_compare_exchange_strong(&holder, &owner, 0);
}
