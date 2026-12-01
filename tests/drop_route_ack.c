/* Test only: discard one route-add request, emulating a missing kernel ACK.
 * No data is sent and no route is changed by the intercepted call. */
#define _GNU_SOURCE
#include <sys/socket.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdatomic.h>

ssize_t sendto(int fd, const void *data, size_t size, int flags,
               const struct sockaddr *address, socklen_t length)
{
    static _Atomic int dropped;
    ssize_t (*original)(int,const void *,size_t,int,const struct sockaddr *,socklen_t) = dlsym(RTLD_NEXT,"sendto");
    const char *marker = getenv("GW_TEST_DROP_ROUTE_ACK");
    if (marker && address && length>=sizeof(struct sockaddr_nl) && address->sa_family==AF_NETLINK &&
        size>=sizeof(struct nlmsghdr) && ((const struct nlmsghdr *)data)->nlmsg_type==RTM_NEWROUTE &&
        !atomic_exchange(&dropped,1)) {
        int output=open(marker,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
        if(output>=0){ssize_t written=write(output,"pending",7);(void)written;close(output);}
        return (ssize_t)size;
    }
    return original(fd,data,size,flags,address,length);
}
