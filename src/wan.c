/* WAN policy owner. NetworkManager retains DHCP/Wi-Fi; no nmcli/ip/ping child. */
#include "device.h"
#include <poll.h>
#include <ctype.h>
#include <limits.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sys/random.h>

#define WAN_MAX 8
#define ROUTE_MAX 64
#define GW_ROUTE_PROTOCOL 242 /* Local application tag; reserve on the target. */
typedef struct { char iface[IFNAMSIZ], profile[64]; unsigned metric, index; } wan_entry;
typedef struct { wan_entry entries[WAN_MAX]; int count; struct in_addr target; } wan_config;
typedef struct { unsigned iface, metric, source; uint32_t gateway, prefsrc; unsigned char scope; } wan_route;
typedef struct { int active, checked, route, online, error; char iface[IFNAMSIZ]; } wan_state;

#define PLAN_MAX (ROUTE_MAX * 4 + WAN_MAX * 2)
enum { WAN_IDLE, WAN_SCAN, WAN_PROBE, WAN_VERIFY, WAN_WRITE };
typedef struct { struct icmphdr h; uint64_t nonce; } probe_packet;
typedef struct { wan_route route; int remove; } route_change;
static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static wan_state published;
static struct {
    wan_config config;
    int command_fd, event_fd, probe_fd, phase, dirty;
    uint32_t sequence, pending_seq, gateway;
    long long deadline, next_check, next_activity;
    unsigned long long previous[WAN_MAX];
    int have_previous[WAN_MAX];
    wan_state status;
    wan_route routes[ROUTE_MAX];
    int count, candidate, best;
    probe_packet packet;
    route_change changes[PLAN_MAX];
    int change_count, change_index;
} net = {.command_fd=-1, .event_fd=-1, .probe_fd=-1};

static int valid_iface(const char *name)
{
    if (!*name || strlen(name) >= IFNAMSIZ || !strcmp(name, "lo") ||
        !strncmp(name, "wg", 2) || !strncmp(name, "br", 2) ||
        !strncmp(name, "vxlan", 5) || !strncmp(name, "tun", 3) || !strncmp(name, "tap", 3)) return 0;
    for (const unsigned char *p=(const unsigned char *)name; *p; p++)
        if (!isalnum(*p) && *p != '_' && *p != '-' && *p != '.') return 0;
    return 1;
}
static int load_config(wan_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    const char *names[] = {"eth0", "eth1", "wlan0", "usb1"};
    const char *profiles[] = {"winif-conf-eth0", "winif-conf-eth1", "wlan0-client", "usb1-dhcp"};
    cfg->count = 4; inet_pton(AF_INET, "223.5.5.5", &cfg->target);
    for (int i=0; i<4; i++) {
        snprintf(cfg->entries[i].iface, IFNAMSIZ, "%s", names[i]);
        snprintf(cfg->entries[i].profile, 64, "%s", profiles[i]);
        cfg->entries[i].metric = (unsigned)(i+1)*100;
    }
    FILE *f=fopen(device_path("GW_WAN_CONFIG", "/etc/led_manager.conf"), "re");
    if (!f) return errno == ENOENT ? 0 : -1;
    char line[256]; int count=0, error=0;
    while(fgets(line,sizeof(line),f)) {
        if (!strchr(line,'\n') && !feof(f)) { error=-1; break; }
        char *p=line; while(isspace((unsigned char)*p))p++;
        if (!*p || *p=='#')continue;
        char first[64], second[64], extra; unsigned metric;
        if (sscanf(p,"%63s",first)!=1)continue;
        if (!strcmp(first,"target")) {
            if (sscanf(p,"%*s %63s %c",second,&extra)!=1 || inet_pton(AF_INET,second,&cfg->target)!=1) {error=-1;break;}
        } else {
            if (count>=WAN_MAX || sscanf(p,"%63s %63s %u %c",first,second,&metric,&extra)!=3 ||
                !valid_iface(first) || metric<10 || metric>1000000) {error=-1;break;}
            for(int i=0;i<count;i++)if(!strcmp(cfg->entries[i].iface,first)){error=-1;break;}
            if(error)break;
            memcpy(cfg->entries[count].iface,first,strlen(first)+1);
            snprintf(cfg->entries[count].profile,64,"%s",second);
            cfg->entries[count++].metric=metric;
        }
    }
    if(ferror(f))error=-1;
    fclose(f);
    if(count)cfg->count=count;
    return error;
}
static int open_netlink(unsigned groups)
{
    int fd=socket(AF_NETLINK,SOCK_RAW|SOCK_NONBLOCK|SOCK_CLOEXEC,NETLINK_ROUTE);
    if(fd<0)return -1;
    struct sockaddr_nl addr={.nl_family=AF_NETLINK,.nl_groups=groups};
    if(bind(fd,(struct sockaddr *)&addr,sizeof(addr))){close(fd);return -1;}
    return fd;
}
static int send_nl(struct nlmsghdr *message)
{
    struct sockaddr_nl kernel={.nl_family=AF_NETLINK};
    message->nlmsg_seq=++net.sequence;
    return sendto(net.command_fd,message,message->nlmsg_len,0,(struct sockaddr *)&kernel,sizeof(kernel))==(ssize_t)message->nlmsg_len ? 0:-1;
}
static unsigned attr_u32(const struct rtattr *attr)
{
    unsigned value=0;
    if(RTA_PAYLOAD(attr)>=sizeof(value))memcpy(&value,RTA_DATA(attr),sizeof(value));
    return value;
}
static int configured_interface(unsigned iface)
{
    if (iface)
        for (int i = 0; i < net.config.count; i++)
            if (net.config.entries[i].index == iface) return 1;
    return 0;
}
static int parse_route(const struct nlmsghdr *h, wan_route *out)
{
    if(h->nlmsg_len<NLMSG_LENGTH(sizeof(struct rtmsg)))return 0;
    const struct rtmsg *m=NLMSG_DATA(h);
    if(m->rtm_family!=AF_INET || m->rtm_dst_len || m->rtm_src_len || m->rtm_tos || m->rtm_type!=RTN_UNICAST)return 0;
    unsigned table=m->rtm_table;
    *out=(wan_route){.source=m->rtm_protocol,.scope=m->rtm_scope};
    int length=RTM_PAYLOAD(h);
    for(const struct rtattr *a=RTM_RTA(m);RTA_OK(a,length);a=RTA_NEXT(a,length)) {
        if(a->rta_type==RTA_MULTIPATH || a->rta_type==RTA_ENCAP)return 0;
        if(a->rta_type==RTA_TABLE)table=attr_u32(a);
        if(a->rta_type==RTA_OIF)out->iface=attr_u32(a);
        if(a->rta_type==RTA_GATEWAY)out->gateway=attr_u32(a);
        if(a->rta_type==RTA_PRIORITY)out->metric=attr_u32(a);
        if(a->rta_type==RTA_PREFSRC)out->prefsrc=attr_u32(a);
    }
    if(length || table!=RT_TABLE_MAIN || !out->gateway || !out->iface)return 0;
    return out->source == GW_ROUTE_PROTOCOL || configured_interface(out->iface);
}
static void add_attr(struct nlmsghdr *h, unsigned type, uint32_t value)
{
    struct rtattr *a=(void *)((char *)h+NLMSG_ALIGN(h->nlmsg_len));
    a->rta_type=(unsigned short)type;a->rta_len=RTA_LENGTH(sizeof(value));
    memcpy(RTA_DATA(a),&value,sizeof(value));
    h->nlmsg_len=NLMSG_ALIGN(h->nlmsg_len)+RTA_ALIGN(a->rta_len);
}
static uint16_t checksum(const void *data,size_t size)
{
    const unsigned char *p=data;unsigned sum=0;
    while(size>=2){sum+=(unsigned)p[0]*256+p[1];p+=2;size-=2;}
    if(size)sum+=(unsigned)p[0]*256;
    while(sum>>16)sum=(sum&65535)+(sum>>16);
    return htons((uint16_t)~sum);
}
static int gateway_for(const wan_route *routes, int count, const wan_entry *entry)
{
    int native = -1, owned = -1;
    if (!entry->index) return -1;
    for (int i = 0; i < count; i++) {
        if (routes[i].iface != entry->index) continue;
        int *best = routes[i].source == GW_ROUTE_PROTOCOL ? &owned : &native;
        if (*best < 0 || routes[i].metric < routes[*best].metric) *best = i;
    }
    if (native < 0) return owned;
    if (owned < 0 || routes[owned].gateway == routes[native].gateway) return native;
    /* A new DHCP lease replaces the old next hop. A lower-priority static
     * gateway added after we took ownership remains a standby. */
    if (routes[native].source != RTPROT_DHCP && routes[native].metric > entry->metric) {
        for (int i = 0; i < count; i++)
            if (routes[i].iface == entry->index && routes[i].source != GW_ROUTE_PROTOCOL &&
                routes[i].gateway != routes[native].gateway) return native;
        return owned;
    }
    return native;
}
static void publish(void)
{
    pthread_mutex_lock(&state_lock);published=net.status;pthread_mutex_unlock(&state_lock);
    led_network_state(net.status.route,net.status.online,0);telemetry_request();
}
static void close_probe(void)
{
    if (net.probe_fd >= 0) close(net.probe_fd);
    net.probe_fd = -1;
}
static void finish_cycle(int error)
{
    close_probe();
    /* Discard late replies after a failed transaction, including partial dumps.
     * An acknowledged add is never followed by a delete after timeout/reload. */
    if (error && net.command_fd >= 0) { close(net.command_fd); net.command_fd = -1; }
    net.phase = WAN_IDLE; net.deadline = 0;
    net.next_check = gw_now_ms() + (net.dirty ? 250 : 10000);
    net.dirty = 0; net.status.error = error;
    net.status.checked = 1;
    net.status.online = !error && net.best >= 0;
    net.status.iface[0] = 0;
    if (net.status.online)
        snprintf(net.status.iface, sizeof(net.status.iface), "%s", net.config.entries[net.best].iface);
    publish();
}
static int begin_dump(int phase)
{
    if (net.command_fd < 0) net.command_fd = open_netlink(0);
    if (net.command_fd < 0) return -1;
    struct { struct nlmsghdr h; struct rtmsg m; } query = {
        .h={.nlmsg_len=NLMSG_LENGTH(sizeof(struct rtmsg)), .nlmsg_type=RTM_GETROUTE,
            .nlmsg_flags=NLM_F_REQUEST|NLM_F_DUMP}, .m={.rtm_family=AF_INET}};
    if (send_nl(&query.h)) return -1;
    net.phase = phase; net.count = 0; net.pending_seq = net.sequence;
    net.deadline = gw_now_ms() + 2000;
    return 0;
}
static int append_change(const wan_route *route, int remove)
{
    if (net.change_count == PLAN_MAX) return -1;
    net.changes[net.change_count++] = (route_change){*route, remove};
    return 0;
}
/* Build a bounded plan before any mutation. Every subsequent step requires
 * the previous kernel ACK; cancellation can never run pending deletions. */
static int plan_routes(void)
{
    wan_route routes[ROUTE_MAX + WAN_MAX];
    int count = net.count;
    memcpy(routes, net.routes, (size_t)count * sizeof(*routes));
    unsigned metric[WAN_MAX] = {0};
    int selected[WAN_MAX];
    unsigned char preserve[ROUTE_MAX + WAN_MAX] = {0};
    for (int i = 0; i < net.config.count; i++) {
        selected[i] = gateway_for(routes, count, &net.config.entries[i]);
        if (selected[i] < 0) continue;
        const wan_route *primary = &routes[selected[i]];
        int multiple = 0;
        for (int j = 0; j < count; j++)
            if (routes[j].iface == primary->iface && routes[j].source != GW_ROUTE_PROTOCOL &&
                routes[j].gateway != primary->gateway) multiple = 1;
        /* Keep the original metrics, protocol and next hops together, so a
         * later reconcile or process restart can still identify the primary. */
        if (multiple)
            for (int j = 0; j < count; j++)
                if (routes[j].iface == primary->iface && routes[j].source != GW_ROUTE_PROTOCOL) preserve[j] = 1;
    }
    metric[net.best] = net.config.entries[net.best].metric - 10;
    for (int j = 0; j < count; j++) {
        if (!preserve[j]) continue;
        const wan_route *winner = &net.routes[selected[net.best]];
        if (routes[j].iface == winner->iface && routes[j].gateway == winner->gateway) continue;
        if (routes[j].metric <= metric[net.best]) {
            if (!routes[j].metric) return -1;
            metric[net.best] = routes[j].metric - 1;
        }
    }
    for (int i=0; i<net.config.count; i++) if (i != net.best) {
        metric[i] = net.config.entries[i].metric + 1000;
        if (metric[i] <= metric[net.best]) metric[i] = metric[net.best] + 1000 + (unsigned)i;
        /* A standby metric may already belong to an independent next hop. */
        for (;;) {
            int used = 0;
            for (int j = 0; j < i; j++) used |= metric[j] == metric[i];
            for (int j = 0; j < count; j++)
                if (preserve[j] && routes[j].metric == metric[i] &&
                    (selected[i] < 0 || routes[j].iface != net.routes[selected[i]].iface ||
                     routes[j].gateway != net.routes[selected[i]].gateway)) used = 1;
            if (!used) break;
            metric[i]++;
        }
    }
    net.change_count = net.change_index = 0;
    for (int pass=0; pass<net.config.count; pass++) {
        int i = pass==0 ? net.best : pass<=net.best ? pass-1 : pass;
        int old_route = selected[i];
        if (old_route < 0) continue;
        wan_route desired = net.routes[old_route];
        desired.metric = metric[i]; desired.source = GW_ROUTE_PROTOCOL;
        /* Move a collision aside only for a configured interface or an old route we own. */
        for (int j=0; j<count; j++) if (routes[j].iface && routes[j].metric==desired.metric &&
            (routes[j].iface!=desired.iface || routes[j].gateway!=desired.gateway)) {
            if (preserve[j]) return -1;
            wan_route staged = routes[j];
            staged.metric = 2000000; staged.source = GW_ROUTE_PROTOCOL;
            for (int k=0; k<count; k++)
                if (routes[k].iface && routes[k].metric==staged.metric) { staged.metric++; k=-1; }
            if (append_change(&staged, 0) || append_change(&routes[j], 1)) return -1;
            routes[j] = staged;
        }
        int exists = 0;
        for (int j=0; j<count; j++) if (routes[j].iface==desired.iface &&
            routes[j].metric==desired.metric && routes[j].gateway==desired.gateway) exists=1;
        if (!exists && append_change(&desired, 0)) return -1;
        for (int j=0; j<count; j++) if (!preserve[j] && routes[j].iface==desired.iface &&
            !(routes[j].metric==desired.metric && routes[j].gateway==desired.gateway)) {
            if (append_change(&routes[j], 1)) return -1;
            routes[j].iface = 0;
        }
        if (!exists) {
            int slot;
            for (slot=0; slot<count && routes[slot].iface; slot++) {}
            if (slot == count) {
                if (count == ROUTE_MAX + WAN_MAX) return -1;
                count++;
            }
            routes[slot] = desired;
        }
    }
    /* Keep the previous policy routes until the new policy has a confirmed next hop. */
    for (int i = 0; i < count; i++)
        if (routes[i].iface && routes[i].source == GW_ROUTE_PROTOCOL && !configured_interface(routes[i].iface) &&
            append_change(&routes[i], 1)) return -1;
    return 0;
}
static void next_change(void)
{
    if (net.change_index == net.change_count) { finish_cycle(0); return; }
    const route_change *change = &net.changes[net.change_index];
    const wan_route *route = &change->route;
    struct { struct nlmsghdr h; struct rtmsg m; char attributes[96]; } message = {0};
    message.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
    message.h.nlmsg_type = change->remove ? RTM_DELROUTE : RTM_NEWROUTE;
    message.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | (change->remove ? 0 : NLM_F_CREATE|NLM_F_EXCL);
    message.m = (struct rtmsg){.rtm_family=AF_INET, .rtm_table=RT_TABLE_MAIN,
        .rtm_protocol=(unsigned char)route->source, .rtm_scope=route->scope, .rtm_type=RTN_UNICAST};
    add_attr(&message.h, RTA_OIF, route->iface);
    add_attr(&message.h, RTA_GATEWAY, route->gateway);
    add_attr(&message.h, RTA_PRIORITY, route->metric);
    if (route->prefsrc) add_attr(&message.h, RTA_PREFSRC, route->prefsrc);
    if (send_nl(&message.h)) { finish_cycle(1); return; }
    net.phase = WAN_WRITE; net.pending_seq = net.sequence;
    net.deadline = gw_now_ms() + 2000;
}
static void next_probe(void)
{
    close_probe();
    for (; net.candidate < net.config.count; net.candidate++) {
        wan_entry *entry = &net.config.entries[net.candidate];
        if (gateway_for(net.routes, net.count, entry) < 0) continue;
        int fd = socket(AF_INET, SOCK_RAW|SOCK_NONBLOCK|SOCK_CLOEXEC, IPPROTO_ICMP);
        if (fd < 0) continue;
        net.packet = (probe_packet){.h={.type=ICMP_ECHO}};
        if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, entry->iface, (socklen_t)strlen(entry->iface)+1) ||
            getrandom(&net.packet.nonce, sizeof(net.packet.nonce), GRND_NONBLOCK) != (ssize_t)sizeof(net.packet.nonce)) {
            close(fd); continue;
        }
        net.packet.h.un.echo.id = htons((uint16_t)getpid());
        net.packet.h.un.echo.sequence = htons((uint16_t)++net.sequence);
        net.packet.h.checksum = checksum(&net.packet, sizeof(net.packet));
        struct sockaddr_in target = {.sin_family=AF_INET, .sin_addr=net.config.target};
        if (sendto(fd, &net.packet, sizeof(net.packet), 0, (struct sockaddr *)&target, sizeof(target)) != (ssize_t)sizeof(net.packet)) {
            close(fd); continue;
        }
        net.probe_fd = fd; net.phase = WAN_PROBE;
        net.deadline = gw_now_ms() + 2000;
        return;
    }
    net.best = -1;
    finish_cycle(0); /* Every probe failed: preserve existing routes. */
}
static void dump_complete(void)
{
    net.status.route = net.count > 0;
    if (net.phase == WAN_SCAN) { net.candidate=0; next_probe(); return; }
    /* DHCP may have changed while probes were pending: verify the gateway. */
    int winner = gateway_for(net.routes, net.count, &net.config.entries[net.best]);
    if (winner < 0 || net.routes[winner].gateway != net.gateway || plan_routes()) {
        finish_cycle(1); return;
    }
    next_change();
}
static void command_readable(void)
{
    /* Bounded drains keep serial and LED deadlines responsive during storms. */
    for (int budget=0; budget<8 && net.command_fd>=0; budget++) {
        union { struct nlmsghdr align; unsigned char bytes[32768]; } buffer;
        struct sockaddr_nl from = {0}; socklen_t len = sizeof(from);
        ssize_t n = recvfrom(net.command_fd, buffer.bytes, sizeof(buffer.bytes), MSG_TRUNC,
                             (struct sockaddr *)&from, &len);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) finish_cycle(1);
            return;
        }
        if (n > (ssize_t)sizeof(buffer.bytes) || !n) { finish_cycle(1); return; }
        if (from.nl_pid) continue;
        int remaining = (int)n;
        for (struct nlmsghdr *h=(void *)buffer.bytes; NLMSG_OK(h, remaining); h=NLMSG_NEXT(h, remaining)) {
            if (h->nlmsg_seq != net.pending_seq || net.phase==WAN_IDLE || net.phase==WAN_PROBE) continue;
            if (h->nlmsg_flags & NLM_F_DUMP_INTR) { finish_cycle(1); return; }
            if (h->nlmsg_type == NLMSG_ERROR) {
                if (h->nlmsg_len < NLMSG_LENGTH(sizeof(struct nlmsgerr))) { finish_cycle(1); return; }
                const struct nlmsgerr *error = NLMSG_DATA(h);
                if (net.phase == WAN_WRITE) {
                    if (error->error && !(net.changes[net.change_index].remove && error->error == -ESRCH)) {
                        finish_cycle(1); return;
                    }
                    net.change_index++; next_change();
                } else if (error->error) { finish_cycle(1); return; }
            } else if (net.phase==WAN_SCAN || net.phase==WAN_VERIFY) {
                if (h->nlmsg_type == NLMSG_DONE) {
                    int error = 0;
                    if (h->nlmsg_len >= NLMSG_LENGTH(sizeof(error))) memcpy(&error, NLMSG_DATA(h), sizeof(error));
                    if (error) { finish_cycle(1); return; }
                    dump_complete();
                } else if (h->nlmsg_type == RTM_NEWROUTE) {
                    wan_route route;
                    if (parse_route(h, &route)) {
                        if (net.count == ROUTE_MAX) { finish_cycle(1); return; }
                        net.routes[net.count++] = route;
                    }
                }
            }
        }
        if (remaining) { finish_cycle(1); return; }
        if (net.phase==WAN_IDLE || net.phase==WAN_PROBE) return;
    }
}
static void probe_readable(void)
{
    for (int budget=0; budget<16; budget++) {
        unsigned char buffer[2048]; struct sockaddr_in peer = {0}; socklen_t len = sizeof(peer);
        ssize_t n = recvfrom(net.probe_fd, buffer, sizeof(buffer), 0, (struct sockaddr *)&peer, &len);
        if (n < 0) {
            if (errno==EINTR) continue;
            if (errno!=EAGAIN && errno!=EWOULDBLOCK) { net.candidate++; next_probe(); }
            return;
        }
        if (n<20 || peer.sin_addr.s_addr!=net.config.target.s_addr) continue;
        size_t skip = (buffer[0]&15u)*4u;
        if ((buffer[0]>>4)!=4 || skip<20 || (size_t)n<skip+sizeof(net.packet)) continue;
        struct icmphdr reply; memcpy(&reply, buffer+skip, sizeof(reply));
        if (reply.type!=ICMP_ECHOREPLY || reply.code ||
            reply.un.echo.id!=net.packet.h.un.echo.id || reply.un.echo.sequence!=net.packet.h.un.echo.sequence ||
            memcmp(buffer+skip+sizeof(reply), &net.packet.nonce, sizeof(net.packet.nonce))) continue;
        net.best = net.candidate;
        int route = gateway_for(net.routes, net.count, &net.config.entries[net.best]);
        net.gateway = net.routes[route].gateway;
        close_probe();
        if (begin_dump(WAN_VERIFY)) finish_cycle(1);
        return;
    }
}
static void activity(void)
{
    unsigned long long delta=0;
    unsigned long long current[WAN_MAX]={0};
    int valid[WAN_MAX]={0};
    FILE *f=fopen("/proc/net/dev","re");
    if(f) {
        char line[512];
        while(fgets(line,sizeof(line),f)) {
            char *colon=strchr(line,':');if(!colon)continue;*colon=0;
            char name[IFNAMSIZ];unsigned long long v[9];
            if(sscanf(line," %15s",name)!=1 ||
               sscanf(colon+1,"%llu %llu %llu %llu %llu %llu %llu %llu %llu",
                      &v[0],&v[1],&v[2],&v[3],&v[4],&v[5],&v[6],&v[7],&v[8])!=9)continue;
            for(int i=0;i<net.config.count;i++)if(!strcmp(name,net.config.entries[i].iface)) {
                current[i]=v[0]+v[8];valid[i]=1;
            }
        }
        fclose(f);
    }
    for(int i=0;i<net.config.count;i++) {
        if(valid[i] && net.have_previous[i] && current[i]>=net.previous[i])delta+=current[i]-net.previous[i];
        net.previous[i]=current[i];net.have_previous[i]=valid[i];
    }
    led_network_state(net.status.route,net.status.online,delta>=1024);
}
void wan_prepare(struct pollfd fds[3])
{
    fds[0] = (struct pollfd){net.command_fd, POLLIN, 0};
    fds[1] = (struct pollfd){net.event_fd, POLLIN, 0};
    fds[2] = (struct pollfd){net.probe_fd, POLLIN, 0};
}
long long wan_deadline(void)
{
    long long due = net.phase==WAN_IDLE ? net.next_check : net.deadline;
    return net.next_activity < due ? net.next_activity : due;
}
void wan_dispatch(const struct pollfd fds[3])
{
    if (gw_now_ms() >= net.next_activity) { activity(); net.next_activity=gw_now_ms()+500; }
    if (fds[1].fd>=0 && fds[1].fd==net.event_fd && fds[1].revents) {
        char buffer[16384];
        for (int budget=0; budget<16; budget++)
            if (recv(net.event_fd, buffer, sizeof(buffer), MSG_DONTWAIT)<=0) break;
        if (fds[1].revents & (POLLERR|POLLHUP|POLLNVAL)) { close(net.event_fd); net.event_fd=-1; }
        if (net.phase != WAN_IDLE) net.dirty=1;
        else { long long soon=gw_now_ms()+250; if (soon<net.next_check) net.next_check=soon; }
    }
    if (fds[0].fd>=0 && fds[0].fd==net.command_fd && fds[0].revents) {
        if (fds[0].revents & (POLLERR|POLLHUP|POLLNVAL)) finish_cycle(1);
        else if (fds[0].revents & POLLIN) command_readable();
    }
    if (fds[2].fd>=0 && fds[2].fd==net.probe_fd && net.phase==WAN_PROBE && fds[2].revents) {
        if (fds[2].revents & (POLLERR|POLLHUP|POLLNVAL)) { net.candidate++; next_probe(); }
        else if (fds[2].revents & POLLIN) probe_readable();
    }
    if (net.phase!=WAN_IDLE && gw_now_ms()>=net.deadline) {
        if (net.phase==WAN_PROBE) { net.candidate++; next_probe(); }
        else finish_cycle(1);
    }
    if (net.phase==WAN_IDLE && gw_now_ms()>=net.next_check) {
        if (net.event_fd<0) net.event_fd=open_netlink(RTMGRP_LINK|RTMGRP_IPV4_IFADDR|RTMGRP_IPV4_ROUTE);
        for (int i=0; i<net.config.count; i++)
            net.config.entries[i].index=if_nametoindex(net.config.entries[i].iface);
        net.best=-1; net.dirty=0;
        if (begin_dump(WAN_SCAN)) finish_cycle(1);
    }
}
int wan_init(void)
{
    wan_config config;
    if (load_config(&config)) {
        gw_log("WAN 配置无效");
        goto failed;
    }
    memset(&net, 0, sizeof(net));
    net.config=config; net.probe_fd=-1; net.best=-1;
    net.command_fd=open_netlink(0);
    net.event_fd=open_netlink(RTMGRP_LINK|RTMGRP_IPV4_IFADDR|RTMGRP_IPV4_ROUTE);
    if (net.command_fd<0 || net.event_fd<0) {
        wan_close();
        gw_log("WAN 无法初始化 Netlink 套接字");
        goto failed;
    }
    net.next_check=net.next_activity=gw_now_ms(); net.status.active=1;
    publish();
    return 0;
failed:
    net.status = (wan_state){.error=1};
    publish();
    return -1;
}
void wan_close(void)
{
    close_probe();
    if (net.command_fd>=0) close(net.command_fd);
    if (net.event_fd>=0) close(net.event_fd);
    net.command_fd=net.event_fd=-1; net.status.active=0;
    pthread_mutex_lock(&state_lock); published.active=0; pthread_mutex_unlock(&state_lock);
}
void wan_reload(void)
{
    wan_config updated;
    if (load_config(&updated)) {
        net.status.error=1; publish(); gw_log("WAN 配置无效，保留当前配置"); return;
    }
    close_probe();
    if (net.command_fd>=0) close(net.command_fd);
    net.command_fd=-1; net.config=updated; net.phase=WAN_IDLE;
    net.deadline=0; net.dirty=0; net.change_count=net.change_index=0;
    memset(net.have_previous, 0, sizeof(net.have_previous));
    net.next_check=gw_now_ms();
}
int wan_internet_state(void)
{
    pthread_mutex_lock(&state_lock);
    int internet = published.active && published.checked ? published.online : -1;
    pthread_mutex_unlock(&state_lock);
    return internet;
}

/* Ask the kernel which interface an ordinary outbound connection would use.
 * This also respects policy routes and point-to-point links without a gateway. */
static int egress_index(int fd, int family, const void *address)
{
    size_t size = family == AF_INET ? sizeof(struct in_addr) : sizeof(struct in6_addr);
    struct {
        struct nlmsghdr header;
        struct rtmsg route;
        struct rtattr destination;
        unsigned char address[16];
    } query = {
        .header = {.nlmsg_type = RTM_GETROUTE, .nlmsg_flags = NLM_F_REQUEST,
                   .nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg)) + RTA_SPACE(size)},
        .route = {.rtm_family = family, .rtm_dst_len = size * 8},
        .destination = {.rta_type = RTA_DST, .rta_len = RTA_LENGTH(size)}
    };
    memcpy(query.address, address, size);
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    if (sendto(fd, &query, query.header.nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) < 0) return -1;
    struct pollfd ready = {fd, POLLIN, 0};
    if (poll(&ready, 1, 200) != 1) return -1;
    union { struct nlmsghdr header; unsigned char bytes[8192]; } reply;
    int len = recv(fd, &reply, sizeof(reply), MSG_TRUNC);
    if (len <= 0 || len > (int)sizeof(reply) || !NLMSG_OK(&reply.header, len)) return -1;
    if (reply.header.nlmsg_type == NLMSG_ERROR && reply.header.nlmsg_len >= NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
        const struct nlmsgerr *e = NLMSG_DATA(&reply.header);
        return e->error == -ENETUNREACH || e->error == -EHOSTUNREACH || e->error == -EACCES ||
               e->error == -EAFNOSUPPORT ? 0 : -1;
    }
    if (reply.header.nlmsg_type != RTM_NEWROUTE || reply.header.nlmsg_len < NLMSG_LENGTH(sizeof(struct rtmsg))) return -1;
    const struct rtmsg *route = NLMSG_DATA(&reply.header);
    if (route->rtm_type != RTN_UNICAST) return 0;
    len = RTM_PAYLOAD(&reply.header);
    for (const struct rtattr *a = RTM_RTA(route); RTA_OK(a, len); a = RTA_NEXT(a, len))
        if (a->rta_type == RTA_OIF) return (int)attr_u32(a);
    return -1;
}

static int connect_probe(const struct sockaddr *peer, socklen_t size)
{
    int fd = socket(peer->sa_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    int connected = connect(fd, peer, size) == 0;
    if (!connected && errno == EINPROGRESS) {
        struct pollfd ready = {fd, POLLOUT, 0};
        int result = poll(&ready, 1, 1200);
        int error = 0;
        socklen_t len = sizeof(error);
        if (result < 0 || (result && getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len))) connected = -1;
        else connected = result > 0 && !error;
    }
    close(fd);
    return connected;
}

void wan_observe(void)
{
    /* Numeric public HTTPS endpoints keep DNS, ICMP permissions and local proxies
     * out of the measurement. Stop after the first successful TCP handshake. */
    static const char *const targets[] = {"223.5.5.5", "1.1.1.1", "2606:4700:4700::1111"};
    enum { count = sizeof(targets) / sizeof(targets[0]) };
    static int previous[count];
    static long long next_check;
    int indices[count];
    struct sockaddr_storage peers[count] = {0};
    socklen_t sizes[count];
    for (int i = 0; i < count; ++i) {
        int family = strchr(targets[i], ':') ? AF_INET6 : AF_INET;
        struct sockaddr_in *v4 = (void *)&peers[i];
        struct sockaddr_in6 *v6 = (void *)&peers[i];
        void *address;
        if (family == AF_INET) {
            v4->sin_family = AF_INET; v4->sin_port = htons(443);
            address = &v4->sin_addr; sizes[i] = sizeof(*v4);
        } else {
            v6->sin6_family = AF_INET6; v6->sin6_port = htons(443);
            address = &v6->sin6_addr; sizes[i] = sizeof(*v6);
        }
        inet_pton(family, targets[i], address);
        int fd = open_netlink(0);
        indices[i] = fd < 0 ? -1 : egress_index(fd, family, address);
        if (fd >= 0) close(fd);
    }
    if (gw_now_ms() < next_check && !memcmp(previous, indices, sizeof(indices))) return;
    memcpy(previous, indices, sizeof(indices));
    wan_state status = {0};
    int selected = 0;
    for (int i = 0; i < count; ++i) {
        if (indices[i] < 0) status.error = 1;
        if (indices[i] <= 0) continue;
        if (!selected) selected = indices[i];
        int result = connect_probe((const struct sockaddr *)&peers[i], sizes[i]);
        if (result < 0) status.error = 1;
        if (result > 0) {
            selected = indices[i]; status.online = 1; status.error = 0;
            break;
        }
    }
    status.route = selected > 0;
    if (selected && !if_indextoname(selected, status.iface)) status.error = 1;
    status.checked = status.online || !status.error;
    next_check = gw_now_ms() + (status.online ? 30000 : 5000);
    pthread_mutex_lock(&state_lock);
    published = status;
    pthread_mutex_unlock(&state_lock);
}

cJSON *wan_snapshot(void)
{
    pthread_mutex_lock(&state_lock);wan_state s=published;pthread_mutex_unlock(&state_lock);
    cJSON *o=cJSON_CreateObject();
    cJSON_AddBoolToObject(o,"checked",s.checked);
    cJSON_AddBoolToObject(o,"managed",s.active);cJSON_AddBoolToObject(o,"internetOnline",s.online);
    cJSON_AddBoolToObject(o,"hasDefaultRoute",s.route);cJSON_AddStringToObject(o,"activeInterface",s.iface);
    cJSON_AddBoolToObject(o,"error",s.error);return o;
}
