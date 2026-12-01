#include "gw.h"
#include "recovery.h"
#include "platform_setup.h"
#include <sys/epoll.h>
/* The platform fixture has no HTTP event stream. */
void httpd_broadcast(const char *event, const char *json)
{
    (void)event;
    (void)json;
}
/* Dedicated private-bus harness: simulate a prolonged outage without modifying routes. */
int main(void)
{
    if(!getenv("GW_DBUS_ADDRESS")||!getenv("GW_RECOVERY_PATH")||!getenv("GW_RNDIS_CONFIG")||!getenv("GW_NTP_CONFIG"))return 2;
    recovery_init();int fd=epoll_create1(EPOLL_CLOEXEC);platform_setup_init(fd);
    long long end=gw_now_ms()+34000;
    while(gw_now_ms()<end){long long due=platform_setup_step(0);struct epoll_event events[8];int wait=due?due-gw_now_ms():100;if(wait<1)wait=1;if(wait>100)wait=100;epoll_wait(fd,events,8,wait);}
    platform_setup_close();close(fd);return 0;
}
