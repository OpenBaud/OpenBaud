/* A bounded, nonblocking WireGuard/rtnetlink owner. No command-line tools.
 * All mutations reconcile a fresh kernel dump, and only claim tagged/adopted
 * interfaces. Closing this controller deliberately keeps established tunnels. */
#include "lanbridge_kernel.h"
#include "lanbridge_bus.h"
#include "lanbridge_wg.h"
#include "recovery.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <limits.h>
#include <net/if.h>
#include <linux/netlink.h>
#include <linux/genetlink.h>
#include <linux/rtnetlink.h>
#include <linux/if_link.h>
#include <openssl/evp.h>
#include <openssl/crypto.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/random.h>

#define KL_MAX 512
#define KBUF 65536
enum { K_IDLE, K_LINK, K_ADDR, K_ROUTE, K_FAMILY, K_WG, K_PLAN, K_WRITE, K_BUS };
enum { B_RESOLVE, B_CLAIM, B_RESTORE, B_DHCP_UP, B_DHCP_DOWN, B_DHCP_CHECK };
enum { SYSCTL_RESTORE, SYSCTL_CLAIM, SYSCTL_PREPARE };
typedef struct {
    unsigned index, master, mtu, flags, lower, vni, local, remote;
    unsigned short port;
    char name[16], kind[16], alias[80];
} klink;
static struct {
    char root[480], tag[80], creating[16], create_target[16], create_kind[16];
    unsigned create_index;
    int route_fd, generic_fd, fake_route, fake_generic, stage, action, configured, error;
    int waiting, request_fd, request_kind, dump, acknowledged, done, round, bus_action;
    int address, route, route_conflict, lan_address, bridge_address, port_occupied, public_seen, peer_count, peer_bad, allowed_count, allowed_good;
    int claimed, restored, dhcp_done, resolved, sysctls_prepared;
    unsigned sequence, pending, family, adopt[3], count;
    long long deadline, request_until;
    unsigned short listen, keepalive;
    unsigned char public_key[32], peer_key[32], previous_peer[32], kernel_public[32];
    struct in_addr endpoint;
    lb_config cfg;
    klink links[KL_MAX];
    lb_kernel_status status;
} k = {.route_fd=-1, .generic_fd=-1};

static int fail(int error)
{
    if (getenv("GW_LANBRIDGE_DEBUG")) fprintf(stderr,"LAN Bridge native stage=%d request=%d error=%d\n",k.stage,k.request_kind,error);
    k.error = error > 0 ? error : EIO; k.status.error = k.error;
    k.waiting = 0; k.stage = K_IDLE; return -1;
}
static const char *env(const char *name)
{
    const char *value = getenv(name); return value && *value ? value : NULL;
}
static int transport(int protocol, const char *variable, int *fake)
{
    const char *path = env(variable); *fake = path != NULL;
    int family = path ? AF_UNIX : AF_NETLINK;
    int fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, path ? 0 : protocol);
    if (fd < 0) return -1;
    if (path) {
        struct sockaddr_un local = {.sun_family=AF_UNIX}, peer = {.sun_family=AF_UNIX};
        if (strlen(path) >= sizeof(peer.sun_path)) { close(fd); errno=ENAMETOOLONG; return -1; }
        memcpy(peer.sun_path, path, strlen(path)+1);
        /* Linux autobind supplies an abstract client address: no files to leak. */
        if (bind(fd, (struct sockaddr *)&local, sizeof(sa_family_t)) ||
            connect(fd, (struct sockaddr *)&peer, sizeof(peer))) { close(fd); return -1; }
    } else {
        struct sockaddr_nl local = {.nl_family=AF_NETLINK};
        if (bind(fd, (struct sockaddr *)&local, sizeof(local))) { close(fd); return -1; }
    }
    return fd;
}
static int attrs(const void *data, size_t size, const struct rtattr **out, unsigned maximum)
{
    memset(out, 0, (maximum+1)*sizeof(*out));
    const unsigned char *p = data;
    while (size) {
        if (size < sizeof(struct rtattr)) return -1;
        const struct rtattr *a = (const struct rtattr *)p;
        if (a->rta_len < sizeof(*a) || a->rta_len > size) return -1;
        unsigned type = a->rta_type & NLA_TYPE_MASK;
        if (type <= maximum) { if (out[type]) return -1; out[type] = a; }
        size_t step = RTA_ALIGN(a->rta_len);
        if (step > size) { if (a->rta_len != size) return -1; step=size; }
        p += step; size -= step;
    }
    return 0;
}
static int nested(const struct rtattr *a, const struct rtattr **out, unsigned maximum)
{
    if (!a) { memset(out, 0, (maximum+1)*sizeof(*out)); return 0; }
    return attrs(RTA_DATA(a), RTA_PAYLOAD(a), out, maximum);
}
static int value(const struct rtattr *a, void *out, size_t length)
{
    if (!a || RTA_PAYLOAD(a) != length) return -1;
    memcpy(out, RTA_DATA(a), length); return 0;
}
static unsigned u32(const struct rtattr *a) { unsigned n=0; value(a,&n,sizeof(n)); return n; }
static int string(const struct rtattr *a, char *out, size_t capacity)
{
    if (!a) return 0;
    size_t n=RTA_PAYLOAD(a);
    if (!n || n>capacity || ((const char *)RTA_DATA(a))[n-1] || strnlen(RTA_DATA(a),n)!=n-1) return -1;
    memcpy(out,RTA_DATA(a),n); return 0;
}
static klink *link_name(const char *name)
{
    for (unsigned i=0;i<k.count;i++) if (!strcmp(k.links[i].name,name)) return &k.links[i];
    return NULL;
}
static unsigned index_of(const char *name) { klink *l=link_name(name); return l?l->index:0; }
static int tagged(const klink *l, unsigned which)
{
    return l && ((*k.tag && !strcmp(l->alias,k.tag)) || (k.adopt[which] && l->index==k.adopt[which]));
}
static int read_link(const struct nlmsghdr *h)
{
    if (h->nlmsg_len<NLMSG_LENGTH(sizeof(struct ifinfomsg)) || k.count==KL_MAX) return -1;
    const struct ifinfomsg *m=NLMSG_DATA(h); const struct rtattr *a[IFLA_MAX+1], *info[IFLA_INFO_MAX+1];
    if (attrs(IFLA_RTA(m),IFLA_PAYLOAD(h),a,IFLA_MAX) || nested(a[IFLA_LINKINFO],info,IFLA_INFO_MAX)) return -1;
    klink *l=&k.links[k.count++]; memset(l,0,sizeof(*l));
    l->index=(unsigned)m->ifi_index; l->flags=m->ifi_flags;
    if (!l->index || string(a[IFLA_IFNAME],l->name,sizeof(l->name)) || !*l->name) return -1;
    int target=!strcmp(l->name,"wg0") || !strcmp(l->name,"vxlan-lb") || !strcmp(l->name,"br0") ||
        (*k.creating && !strcmp(l->name,k.creating));
    if (target && (string(a[IFLA_IFALIAS],l->alias,sizeof(l->alias)) ||
        string(info[IFLA_INFO_KIND],l->kind,sizeof(l->kind)))) return -1;
    l->mtu=u32(a[IFLA_MTU]); l->master=u32(a[IFLA_MASTER]);
    if (!strcmp(l->kind,"vxlan")) {
        const struct rtattr *v[IFLA_VXLAN_MAX+1];
        if (nested(info[IFLA_INFO_DATA],v,IFLA_VXLAN_MAX)) return -1;
        l->vni=u32(v[IFLA_VXLAN_ID]); l->local=u32(v[IFLA_VXLAN_LOCAL]);
        l->remote=u32(v[IFLA_VXLAN_GROUP]); l->lower=u32(v[IFLA_VXLAN_LINK]);
        if (v[IFLA_VXLAN_PORT] && value(v[IFLA_VXLAN_PORT],&l->port,2)) return -1;
        l->port=ntohs(l->port);
    }
    return 0;
}
static int read_address(const struct nlmsghdr *h)
{
    if (h->nlmsg_len<NLMSG_LENGTH(sizeof(struct ifaddrmsg))) return -1;
    const struct ifaddrmsg *m=NLMSG_DATA(h);
    if (m->ifa_family!=AF_INET && m->ifa_family!=AF_INET6) return 0;
    const struct rtattr *a[IFA_MAX+1];
    if (attrs(IFA_RTA(m),IFA_PAYLOAD(h),a,IFA_MAX)) return -1;
    if (m->ifa_index==index_of(k.cfg.port) &&
        (m->ifa_family==AF_INET || m->ifa_scope<RT_SCOPE_LINK)) k.port_occupied=1;
    if (m->ifa_family!=AF_INET) return 0;
    unsigned ip=u32(a[IFA_LOCAL]?a[IFA_LOCAL]:a[IFA_ADDRESS]); struct in_addr want;
    if (m->ifa_index==index_of("br0") && m->ifa_scope==RT_SCOPE_UNIVERSE && ip) k.bridge_address=1;
    if (k.configured && inet_pton(AF_INET,k.cfg.address,&want)==1 && m->ifa_index==index_of("wg0") &&
        m->ifa_prefixlen==24 && ip==want.s_addr) k.address=1;
    if (k.configured && *k.cfg.lan_address && m->ifa_index==index_of("br0")) {
        char text[24]; snprintf(text,sizeof(text),"%s",k.cfg.lan_address); char *slash=strchr(text,'/');
        if (slash) { *slash++=0; if (inet_pton(AF_INET,text,&want)==1 && ip==want.s_addr && m->ifa_prefixlen==atoi(slash)) k.lan_address=1; }
    }
    return 0;
}
static int read_route(const struct nlmsghdr *h)
{
    if (h->nlmsg_len<NLMSG_LENGTH(sizeof(struct rtmsg))) return -1;
    const struct rtmsg *m=NLMSG_DATA(h);
    if (m->rtm_family!=AF_INET && m->rtm_family!=AF_INET6) return 0;
    const struct rtattr *a[RTA_MAX+1]; if (attrs(RTM_RTA(m),RTM_PAYLOAD(h),a,RTA_MAX)) return -1;
    unsigned port=index_of(k.cfg.port);
    if (port && !m->rtm_dst_len && m->rtm_type==RTN_UNICAST) {
        if (u32(a[RTA_OIF])==port) k.port_occupied=1;
        if (a[RTA_MULTIPATH]) {
            int size=RTA_PAYLOAD(a[RTA_MULTIPATH]);
            for (struct rtnexthop *nh=RTA_DATA(a[RTA_MULTIPATH]);RTNH_OK(nh,size);) {
                if ((unsigned)nh->rtnh_ifindex==port) k.port_occupied=1;
                int step=RTNH_ALIGN(nh->rtnh_len); size-=step; nh=RTNH_NEXT(nh);
            }
            if (size) return -1;
        }
    }
    if (m->rtm_family!=AF_INET || m->rtm_dst_len!=10) return 0;
    unsigned table=a[RTA_TABLE]?u32(a[RTA_TABLE]):m->rtm_table;
    if (table!=RT_TABLE_MAIN || u32(a[RTA_DST])!=htonl(0x64400000U)) return 0;
    if (m->rtm_type==RTN_UNICAST && !a[RTA_GATEWAY] && !a[RTA_MULTIPATH] &&
        u32(a[RTA_OIF])==index_of("wg0")) k.route=1;
    else k.route_conflict=1;
    return 0;
}
static int allowed(const struct rtattr *items)
{
    if (!items) return 0;
    int remaining=RTA_PAYLOAD(items);
    for (const struct rtattr *entry=RTA_DATA(items); RTA_OK(entry,remaining);entry=RTA_NEXT(entry,remaining)) {
        const struct rtattr *a[WGALLOWEDIP_A_MAX+1]; unsigned short family; unsigned char prefix;
        if (nested(entry,a,WGALLOWEDIP_A_MAX) || value(a[WGALLOWEDIP_A_FAMILY],&family,2) ||
            value(a[WGALLOWEDIP_A_CIDR_MASK],&prefix,1)) return -1;
        k.allowed_count++;
        if (family==AF_INET && prefix==10 && u32(a[WGALLOWEDIP_A_IPADDR])==htonl(0x64400000U)) k.allowed_good++;
    }
    return remaining ? -1 : 0;
}
static int read_wg(const struct nlmsghdr *h)
{
    if (h->nlmsg_len<NLMSG_LENGTH(GENL_HDRLEN)) return -1;
    const struct genlmsghdr *m=NLMSG_DATA(h); const struct rtattr *a[WGDEVICE_A_MAX+1];
    if (m->cmd!=WG_CMD_GET_DEVICE || attrs((const char *)m+GENL_HDRLEN,h->nlmsg_len-NLMSG_LENGTH(GENL_HDRLEN),a,WGDEVICE_A_MAX)) return -1;
    if (a[WGDEVICE_A_PUBLIC_KEY]) {
        if (value(a[WGDEVICE_A_PUBLIC_KEY],k.kernel_public,32)) return -1;
        k.public_seen=1;
    }
    if (a[WGDEVICE_A_LISTEN_PORT] && value(a[WGDEVICE_A_LISTEN_PORT],&k.listen,2)) return -1;
    if (!a[WGDEVICE_A_PEERS]) return 0;
    int remaining=RTA_PAYLOAD(a[WGDEVICE_A_PEERS]);
    for (const struct rtattr *entry=RTA_DATA(a[WGDEVICE_A_PEERS]);RTA_OK(entry,remaining);entry=RTA_NEXT(entry,remaining)) {
        const struct rtattr *p[WGPEER_A_MAX+1]; unsigned char key[32];
        if (nested(entry,p,WGPEER_A_MAX) || value(p[WGPEER_A_PUBLIC_KEY],key,32)) return -1;
        if (!k.peer_count || memcmp(k.previous_peer,key,32)) {
            if (++k.peer_count>8) return -1;
            memcpy(k.previous_peer,key,32);
        }
        if (memcmp(key,k.peer_key,32)) { k.peer_bad=1; continue; }
        if (p[WGPEER_A_PERSISTENT_KEEPALIVE_INTERVAL] && value(p[WGPEER_A_PERSISTENT_KEEPALIVE_INTERVAL],&k.keepalive,2)) return -1;
        if (p[WGPEER_A_LAST_HANDSHAKE_TIME]) {
            int64_t stamp[2]; if (value(p[WGPEER_A_LAST_HANDSHAKE_TIME],stamp,sizeof(stamp)) || stamp[0]<0 || stamp[1]<0 || stamp[1]>=1000000000) return -1;
            k.status.handshake=stamp[0];
        }
        if (p[WGPEER_A_RX_BYTES] && value(p[WGPEER_A_RX_BYTES],&k.status.received,8)) return -1;
        if (p[WGPEER_A_TX_BYTES] && value(p[WGPEER_A_TX_BYTES],&k.status.sent,8)) return -1;
        if (allowed(p[WGPEER_A_ALLOWEDIPS])) return -1;
    }
    return remaining ? -1 : 0;
}
static int read_family(const struct nlmsghdr *h)
{
    if (h->nlmsg_len<NLMSG_LENGTH(GENL_HDRLEN)) return -1;
    const struct genlmsghdr *m=NLMSG_DATA(h); const struct rtattr *a[CTRL_ATTR_MAX+1]; unsigned short family;
    if (attrs((const char *)m+GENL_HDRLEN,h->nlmsg_len-NLMSG_LENGTH(GENL_HDRLEN),a,CTRL_ATTR_MAX) ||
        value(a[CTRL_ATTR_FAMILY_ID],&family,2) || family<NLMSG_MIN_TYPE) return -1;
    char name[32]={0}; if (string(a[CTRL_ATTR_FAMILY_NAME],name,sizeof(name)) || strcmp(name,WG_GENL_NAME)) return -1;
    k.family=family; return 0;
}
static void header(struct nlmsghdr *h, unsigned type, unsigned flags, size_t body)
{
    memset(h,0,KBUF); h->nlmsg_len=NLMSG_LENGTH(body); h->nlmsg_type=(unsigned short)type;
    h->nlmsg_flags=(unsigned short)(NLM_F_REQUEST|flags); h->nlmsg_seq=++k.sequence;
}
static int add(struct nlmsghdr *h, unsigned type, const void *data, size_t size)
{
    size_t offset=NLMSG_ALIGN(h->nlmsg_len), length=RTA_LENGTH(size);
    if (offset+RTA_ALIGN(length)>KBUF) return -1;
    struct rtattr *a=(struct rtattr *)((char *)h+offset);
    a->rta_type=(unsigned short)type; a->rta_len=(unsigned short)length;
    if (size) memcpy(RTA_DATA(a),data,size);
    h->nlmsg_len=(unsigned)(offset+RTA_ALIGN(length)); return 0;
}
static size_t nest(struct nlmsghdr *h,unsigned type)
{
    size_t offset=NLMSG_ALIGN(h->nlmsg_len);
    if (add(h,type|NLA_F_NESTED,NULL,0)) return 0;
    return offset;
}
static void end_nest(struct nlmsghdr *h,size_t offset)
{
    ((struct rtattr *)((char *)h+offset))->rta_len=(unsigned short)(h->nlmsg_len-offset);
}
static int send_request(struct nlmsghdr *h,int generic,int kind,int dump)
{
    int fd=generic?k.generic_fd:k.route_fd, fake=generic?k.fake_generic:k.fake_route;
    ssize_t n;
    if (fake) n=send(fd,h,h->nlmsg_len,MSG_DONTWAIT|MSG_NOSIGNAL);
    else {
        struct sockaddr_nl peer={.nl_family=AF_NETLINK};
        n=sendto(fd,h,h->nlmsg_len,MSG_DONTWAIT|MSG_NOSIGNAL,(struct sockaddr *)&peer,sizeof(peer));
    }
    if (n!=(ssize_t)h->nlmsg_len) return fail(errno);
    k.pending=h->nlmsg_seq; k.waiting=1; k.request_fd=fd; k.request_kind=kind;
    k.dump=dump; k.done=k.acknowledged=0; k.request_until=gw_now_ms()+4000; return 0;
}
static int query(int stage)
{
    unsigned char buffer[KBUF]; struct nlmsghdr *h=(struct nlmsghdr *)buffer;
    k.stage=stage;
    if (stage==K_LINK) { header(h,RTM_GETLINK,NLM_F_DUMP,sizeof(struct ifinfomsg)); return send_request(h,0,stage,1); }
    if (stage==K_ADDR) { header(h,RTM_GETADDR,NLM_F_DUMP,sizeof(struct ifaddrmsg)); return send_request(h,0,stage,1); }
    if (stage==K_ROUTE) { header(h,RTM_GETROUTE,NLM_F_DUMP,sizeof(struct rtmsg)); return send_request(h,0,stage,1); }
    if (stage==K_FAMILY) {
        header(h,GENL_ID_CTRL,0,GENL_HDRLEN); ((struct genlmsghdr *)NLMSG_DATA(h))->cmd=CTRL_CMD_GETFAMILY;
        add(h,CTRL_ATTR_FAMILY_NAME,WG_GENL_NAME,sizeof(WG_GENL_NAME)); return send_request(h,1,stage,0);
    }
    header(h,k.family,NLM_F_DUMP,GENL_HDRLEN); struct genlmsghdr *g=NLMSG_DATA(h);
    g->cmd=WG_CMD_GET_DEVICE; g->version=WG_GENL_VERSION;
    unsigned index=index_of("wg0");
    if (!index && !strcmp(k.create_kind,"wireguard")) index=index_of(k.creating);
    add(h,WGDEVICE_A_IFINDEX,&index,4); return send_request(h,1,K_WG,1);
}
static int receive(void)
{
    unsigned char buffer[KBUF];
    for (int batch=0;batch<8;batch++) {
        struct sockaddr_storage peer={0}; struct iovec iov={buffer,sizeof(buffer)};
        struct msghdr msg={.msg_name=&peer,.msg_namelen=sizeof(peer),.msg_iov=&iov,.msg_iovlen=1};
        ssize_t n=recvmsg(k.request_fd,&msg,MSG_DONTWAIT);
        if (n<0) { if (errno==EAGAIN || errno==EWOULDBLOCK) break; if (errno==EINTR) continue; return fail(errno); }
        if (!n || (msg.msg_flags&MSG_TRUNC)) return fail(EMSGSIZE);
        int fake=k.request_fd==k.route_fd?k.fake_route:k.fake_generic;
        const struct sockaddr_nl *source=(const struct sockaddr_nl *)&peer;
        if (msg.msg_namelen>sizeof(peer) || (!fake && (msg.msg_namelen<sizeof(*source) ||
            source->nl_family!=AF_NETLINK || source->nl_pid!=0))) return fail(EPROTO);
        int length=(int)n;
        for (struct nlmsghdr *h=(struct nlmsghdr *)buffer;NLMSG_OK(h,length);h=NLMSG_NEXT(h,length)) {
            if (h->nlmsg_seq!=k.pending) continue;
            if (h->nlmsg_flags&NLM_F_DUMP_INTR) { OPENSSL_cleanse(buffer,sizeof(buffer)); return fail(EAGAIN); }
            if (h->nlmsg_type==NLMSG_ERROR) {
                if (h->nlmsg_len<NLMSG_LENGTH(sizeof(struct nlmsgerr))) { OPENSSL_cleanse(buffer,sizeof(buffer)); return fail(EPROTO); }
                struct nlmsgerr *e=NLMSG_DATA(h);
                if (e->error) { int error=e->error>=-4095 && e->error<0?-e->error:EPROTO; OPENSSL_cleanse(buffer,sizeof(buffer)); return fail(error); }
                k.acknowledged=1; if (!k.dump) k.done=1;
            } else if (h->nlmsg_type==NLMSG_DONE) {
                if (h->nlmsg_len>=NLMSG_LENGTH(sizeof(int))) {
                    int error; memcpy(&error,NLMSG_DATA(h),sizeof(error));
                    if (error) { int code=error>=-4095 && error<0?-error:EPROTO; OPENSSL_cleanse(buffer,sizeof(buffer)); return fail(code); }
                }
                k.done=1;
            } else {
                int bad=0;
                if (k.request_kind==K_LINK && h->nlmsg_type==RTM_NEWLINK) bad=read_link(h);
                else if (k.request_kind==K_ADDR && h->nlmsg_type==RTM_NEWADDR) bad=read_address(h);
                else if (k.request_kind==K_ROUTE && h->nlmsg_type==RTM_NEWROUTE) bad=read_route(h);
                else if (k.request_kind==K_FAMILY && h->nlmsg_type==GENL_ID_CTRL) { bad=read_family(h); k.done=1; }
                else if (k.request_kind==K_WG && h->nlmsg_type==k.family) bad=read_wg(h);
                else bad=-1;
                if (bad) { OPENSSL_cleanse(buffer,sizeof(buffer)); return fail(EPROTO); }
            }
        }
        OPENSSL_cleanse(buffer,sizeof(buffer));
        if (length) return fail(EPROTO);
        if (k.done) { k.waiting=0; return 1; }
    }
    if (gw_now_ms()>=k.request_until) return fail(ETIMEDOUT);
    return 0;
}
static int scan(void)
{
    k.count=0; k.address=k.route=k.route_conflict=k.lan_address=k.bridge_address=k.port_occupied=0;
    k.public_seen=k.peer_count=k.peer_bad=k.allowed_count=k.allowed_good=0;
    k.listen=k.keepalive=0; memset(k.kernel_public,0,32); memset(k.previous_peer,0,32);
    memset(&k.status,0,sizeof(k.status)); return query(K_LINK);
}
static int owned(void)
{
    klink *wg=link_name("wg0"), *vx=link_name("vxlan-lb"), *br=link_name("br0");
    unsigned char zero[32]={0};
    if (wg && (strcmp(wg->kind,"wireguard") || !tagged(wg,0) ||
        (k.public_seen && memcmp(k.kernel_public,zero,32) && memcmp(k.kernel_public,k.public_key,32)) ||
        k.peer_count>1 || k.peer_bad)) {
        return EEXIST;
    }
    if (vx) {
        if (strcmp(vx->kind,"vxlan") || !tagged(vx,1)) return EEXIST;
        if (k.configured && strcmp(vx->alias,k.tag)) {
            struct in_addr local,remote; inet_pton(AF_INET,k.cfg.address,&local); inet_pton(AF_INET,k.cfg.hub_address,&remote);
            if (vx->vni!=k.cfg.site || vx->local!=local.s_addr || vx->remote!=remote.s_addr ||
                vx->lower!=(wg?wg->index:0) || vx->port!=4789) return EEXIST;
        }
        if (vx->master && (!br || !tagged(br,2) || vx->master!=br->index)) return EBUSY;
    }
    if (br && tagged(br,2)) {
        if (strcmp(br->kind,"bridge")) return EEXIST;
        for (unsigned i=0;i<k.count;i++) if (k.links[i].master==br->index &&
            strcmp(k.links[i].name,"vxlan-lb") && (!k.configured || strcmp(k.links[i].name,k.cfg.port))) return EBUSY;
    } else if (br && k.configured && k.cfg.bridge) return EEXIST;
    return 0;
}
static int peer_ready(void)
{
    return k.public_seen && !memcmp(k.kernel_public,k.public_key,32) && k.listen==k.cfg.listen &&
        k.peer_count==1 && !k.peer_bad && k.keepalive==k.cfg.keepalive && k.allowed_count==1 && k.allowed_good==1;
}
static int vx_matches(const klink *vx);
static void summarize(void)
{
    klink *wg=link_name("wg0"), *vx=link_name("vxlan-lb"), *br=link_name("br0");
    k.status.wireguard=wg!=NULL; k.status.vxlan=vx!=NULL; k.status.bridge=br && tagged(br,2);
    k.status.wg_index=wg?wg->index:0; k.status.vx_index=vx?vx->index:0; k.status.bridge_index=k.status.bridge?br->index:0;
    k.status.error=owned();
    k.status.active=k.configured && !k.status.error && wg && vx && vx_matches(vx) && peer_ready() && k.address && k.route && !k.route_conflict &&
        (wg->flags&IFF_UP) && wg->mtu==1420 && (vx->flags&IFF_UP) && vx->mtu==1370;
    if (k.status.active && k.cfg.bridge) {
        klink *port=link_name(k.cfg.port);
        k.status.active=br && port && tagged(br,2) && (br->flags&IFF_UP) &&
            vx->master==br->index && port->master==br->index &&
            (!*k.cfg.lan_address || k.lan_address) && (!k.cfg.dhcp || *k.cfg.lan_address || k.bridge_address);
    }
}
static int write_message(struct nlmsghdr *h,int generic)
{
    k.stage=K_WRITE; return send_request(h,generic,K_WRITE,0);
}
static int send_create(const char *name,const char *kind)
{
    unsigned char buffer[KBUF]; struct nlmsghdr *h=(struct nlmsghdr *)buffer;
    header(h,RTM_NEWLINK,NLM_F_CREATE|NLM_F_EXCL|NLM_F_ACK,sizeof(struct ifinfomsg));
    add(h,IFLA_IFNAME,name,strlen(name)+1); add(h,IFLA_IFALIAS,k.tag,strlen(k.tag)+1);
    size_t info=nest(h,IFLA_LINKINFO); add(h,IFLA_INFO_KIND,kind,strlen(kind)+1);
    if (!strcmp(kind,"vxlan")) {
        size_t data=nest(h,IFLA_INFO_DATA); struct in_addr local,remote;
        inet_pton(AF_INET,k.cfg.address,&local); inet_pton(AF_INET,k.cfg.hub_address,&remote);
        unsigned parent=index_of("wg0"); unsigned short port=htons(4789); unsigned char learning=1;
        add(h,IFLA_VXLAN_ID,&k.cfg.site,4); add(h,IFLA_VXLAN_LOCAL,&local,4);
        add(h,IFLA_VXLAN_GROUP,&remote,4); add(h,IFLA_VXLAN_LINK,&parent,4);
        add(h,IFLA_VXLAN_PORT,&port,2); add(h,IFLA_VXLAN_LEARNING,&learning,1);
        end_nest(h,data);
    }
    end_nest(h,info); return write_message(h,0);
}
static int set_link(const klink *link,int up,unsigned mtu,int master)
{
    unsigned char buffer[KBUF]; struct nlmsghdr *h=(struct nlmsghdr *)buffer;
    header(h,RTM_NEWLINK,NLM_F_ACK,sizeof(struct ifinfomsg)); struct ifinfomsg *m=NLMSG_DATA(h);
    m->ifi_index=(int)link->index;
    if (up>=0) { m->ifi_change=IFF_UP; m->ifi_flags=up?IFF_UP:0; }
    if (mtu) add(h,IFLA_MTU,&mtu,4);
    if (master>=0) { unsigned index=(unsigned)master; add(h,IFLA_MASTER,&index,4); }
    return write_message(h,0);
}
static int delete_link(const klink *link)
{
    unsigned char buffer[KBUF]; struct nlmsghdr *h=(struct nlmsghdr *)buffer;
    header(h,RTM_DELLINK,NLM_F_ACK,sizeof(struct ifinfomsg));
    ((struct ifinfomsg *)NLMSG_DATA(h))->ifi_index=(int)link->index; return write_message(h,0);
}
static int creation_save(void)
{
    char path[560],boot[64]; snprintf(path,sizeof(path),"%s/gw-native-create.json",k.root);
    if (!*k.creating) return unlink(path) && errno!=ENOENT?-1:0;
    if (lb_boot_id(boot)) return -1;
    cJSON *o=cJSON_CreateObject(); cJSON_AddStringToObject(o,"bootId",boot); cJSON_AddStringToObject(o,"tag",k.tag);
    cJSON_AddStringToObject(o,"name",k.creating); cJSON_AddStringToObject(o,"target",k.create_target);
    cJSON_AddStringToObject(o,"kind",k.create_kind); cJSON_AddNumberToObject(o,"index",k.create_index);
    char *text=cJSON_PrintUnformatted(o); int bad=!text || setup_write_file(path,text,strlen(text),0600);
    free(text); cJSON_Delete(o); return bad?-1:0;
}
static const char *json_string(const cJSON *o,const char *name)
{
    const cJSON *v=cJSON_GetObjectItemCaseSensitive(o,name); return cJSON_IsString(v)?v->valuestring:"";
}
static int creation_load(void)
{
    k.creating[0]=k.create_target[0]=k.create_kind[0]=0; k.create_index=0;
    char path[560],boot[64]; snprintf(path,sizeof(path),"%s/gw-native-create.json",k.root);
    errno=0; char *text=setup_read_file(path,2048); if (!text) return errno==ENOENT?0:-1;
    cJSON *o=gw_json_parse(text,strlen(text)); free(text);
    int bad=!cJSON_IsObject(o) || cJSON_GetArraySize(o)!=6 || lb_boot_id(boot);
    const char *name=json_string(o,"name"),*target=json_string(o,"target"),*kind=json_string(o,"kind");
    const char *epoch=json_string(o,"bootId");
    const cJSON *index=cJSON_GetObjectItemCaseSensitive(o,"index");
    bad|=strcmp(json_string(o,"tag"),k.tag)!=0 || strlen(name)!=15 || strncmp(name,"lb-",3) ||
        !*epoch || strlen(epoch)>=64 || strspn(epoch,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")!=strlen(epoch) ||
        strspn(name+3,"0123456789abcdef")!=12 ||
        !cJSON_IsNumber(index) || index->valuedouble<0 || index->valuedouble>INT_MAX || index->valuedouble!=index->valueint;
    bad|=!((!strcmp(target,"wg0") && !strcmp(kind,"wireguard")) ||
           (!strcmp(target,"vxlan-lb") && !strcmp(kind,"vxlan")) || (!strcmp(target,"br0") && !strcmp(kind,"bridge")));
    if (!bad && strcmp(json_string(o,"bootId"),boot)) { cJSON_Delete(o); return creation_save(); }
    if (!bad) {
        snprintf(k.creating,sizeof(k.creating),"%s",name); snprintf(k.create_target,sizeof(k.create_target),"%s",target);
        snprintf(k.create_kind,sizeof(k.create_kind),"%s",kind); k.create_index=(unsigned)index->valueint;
    }
    cJSON_Delete(o); return bad?-1:0;
}
static int create_link(const char *name,const char *kind)
{
    /* Linux 5.10 ignores IFLA_IFALIAS on creation. Use a journaled random
     * staging name, then atomically set the alias and final name via NEWLINK.
     * A crash can only leave that recorded staging link, never an unowned wg0. */
    unsigned char random[6]; if (getrandom(random,sizeof(random),0)!=(ssize_t)sizeof(random)) return fail(EIO);
    snprintf(k.creating,sizeof(k.creating),"lb-%02x%02x%02x%02x%02x%02x",random[0],random[1],random[2],random[3],random[4],random[5]);
    snprintf(k.create_target,sizeof(k.create_target),"%s",name); snprintf(k.create_kind,sizeof(k.create_kind),"%s",kind); k.create_index=0;
    if (link_name(k.creating)) return fail(EEXIST);
    if (creation_save()) return fail(EIO);
    return send_create(k.creating,k.create_kind);
}
static int creation_plan(void)
{
    if (!*k.creating) return 2;
    klink *stage=link_name(k.creating),*target=link_name(k.create_target);
    if (target && (!k.create_index || target->index!=k.create_index || strcmp(target->kind,k.create_kind) || strcmp(target->alias,k.tag))) return fail(EEXIST);
    if (!stage) {
        if (!target && k.action==LBK_UP) return send_create(k.creating,k.create_kind);
        k.creating[0]=k.create_kind[0]=k.create_target[0]=0;
        return creation_save()?fail(EIO):2;
    }
    if (target || strcmp(stage->kind,k.create_kind) || (stage->master) ||
        (*stage->alias && strcmp(stage->alias,k.tag)) || (k.create_index && stage->index!=k.create_index)) return fail(EEXIST);
    if (!strcmp(k.create_kind,"wireguard")) {
        unsigned char zero[32]={0};
        if (k.peer_count || (k.public_seen && memcmp(k.kernel_public,zero,32) && memcmp(k.kernel_public,k.public_key,32))) return fail(EEXIST);
    }
    k.create_index=stage->index; if (creation_save()) return fail(EIO);
    if (k.action==LBK_DOWN) return delete_link(stage);
    unsigned char buffer[KBUF]; struct nlmsghdr *h=(struct nlmsghdr *)buffer;
    header(h,RTM_NEWLINK,NLM_F_ACK,sizeof(struct ifinfomsg)); ((struct ifinfomsg *)NLMSG_DATA(h))->ifi_index=(int)stage->index;
    add(h,IFLA_IFNAME,k.create_target,strlen(k.create_target)+1); add(h,IFLA_IFALIAS,k.tag,strlen(k.tag)+1);
    return write_message(h,0);
}
static int add_address(unsigned index,const char *address,unsigned prefix)
{
    unsigned char buffer[KBUF]; struct nlmsghdr *h=(struct nlmsghdr *)buffer; struct in_addr ip;
    if (inet_pton(AF_INET,address,&ip)!=1) return fail(EINVAL);
    header(h,RTM_NEWADDR,NLM_F_CREATE|NLM_F_EXCL|NLM_F_ACK,sizeof(struct ifaddrmsg));
    struct ifaddrmsg *m=NLMSG_DATA(h); m->ifa_family=AF_INET; m->ifa_prefixlen=(unsigned char)prefix;
    m->ifa_scope=RT_SCOPE_UNIVERSE; m->ifa_index=index;
    add(h,IFA_LOCAL,&ip,4); add(h,IFA_ADDRESS,&ip,4); return write_message(h,0);
}
static int add_route(unsigned index)
{
    unsigned char buffer[KBUF]; struct nlmsghdr *h=(struct nlmsghdr *)buffer; unsigned destination=htonl(0x64400000U);
    header(h,RTM_NEWROUTE,NLM_F_CREATE|NLM_F_EXCL|NLM_F_ACK,sizeof(struct rtmsg));
    struct rtmsg *m=NLMSG_DATA(h); m->rtm_family=AF_INET; m->rtm_dst_len=10; m->rtm_table=RT_TABLE_MAIN;
    m->rtm_protocol=RTPROT_STATIC; m->rtm_scope=RT_SCOPE_LINK; m->rtm_type=RTN_UNICAST;
    add(h,RTA_DST,&destination,4); add(h,RTA_OIF,&index,4); return write_message(h,0);
}
static int decode_key(const char *text,unsigned char out[32])
{
    unsigned char temporary[64]; int bad=1;
    if (strlen(text)==44 && text[43]=='=' && EVP_DecodeBlock(temporary,(const unsigned char *)text,44)==33) {
        char canonical[45]; EVP_EncodeBlock((unsigned char *)canonical,temporary,32);
        if (!strcmp(text,canonical)) { memcpy(out,temporary,32); bad=0; }
    }
    OPENSSL_cleanse(temporary,sizeof(temporary)); return bad?-1:0;
}
static int set_wireguard(unsigned index)
{
    char path[560]; snprintf(path,sizeof(path),"%s/wg.key",k.root);
    char *text=setup_read_file(path,128); unsigned char secret[32],buffer[KBUF];
    struct nlmsghdr *h=(struct nlmsghdr *)buffer;
    if (!text) return fail(errno);
    text[strcspn(text,"\r\n")]=0; int bad=decode_key(text,secret);
    OPENSSL_cleanse(text,strlen(text)); free(text);
    if (bad) return fail(EKEYREJECTED);
    header(h,k.family,NLM_F_ACK,GENL_HDRLEN); struct genlmsghdr *g=NLMSG_DATA(h);
    g->cmd=WG_CMD_SET_DEVICE; g->version=WG_GENL_VERSION;
    unsigned short listen=(unsigned short)k.cfg.listen, keepalive=(unsigned short)k.cfg.keepalive;
    unsigned flags=WGPEER_F_REPLACE_ALLOWEDIPS;
    add(h,WGDEVICE_A_IFINDEX,&index,4); add(h,WGDEVICE_A_PRIVATE_KEY,secret,32);
    add(h,WGDEVICE_A_LISTEN_PORT,&listen,2);
    /* Existing pinned peers are updated in place, preserving their handshake. */
    size_t peers=nest(h,WGDEVICE_A_PEERS),peer=nest(h,0);
    add(h,WGPEER_A_PUBLIC_KEY,k.peer_key,32); add(h,WGPEER_A_FLAGS,&flags,4);
    struct sockaddr_in endpoint={.sin_family=AF_INET,.sin_addr=k.endpoint};
    const char *colon=strrchr(k.cfg.endpoint,':'); endpoint.sin_port=htons((unsigned short)atoi(colon+1));
    add(h,WGPEER_A_ENDPOINT,&endpoint,sizeof(endpoint)); add(h,WGPEER_A_PERSISTENT_KEEPALIVE_INTERVAL,&keepalive,2);
    size_t allowed=nest(h,WGPEER_A_ALLOWEDIPS),one=nest(h,0);
    unsigned short family=AF_INET; unsigned char prefix=10; unsigned address=htonl(0x64400000U);
    add(h,WGALLOWEDIP_A_FAMILY,&family,2); add(h,WGALLOWEDIP_A_IPADDR,&address,4); add(h,WGALLOWEDIP_A_CIDR_MASK,&prefix,1);
    end_nest(h,one); end_nest(h,allowed); end_nest(h,peer); end_nest(h,peers);
    int result=write_message(h,1); OPENSSL_cleanse(secret,sizeof(secret)); OPENSSL_cleanse(buffer,sizeof(buffer)); return result;
}
static int vx_matches(const klink *vx)
{
    struct in_addr local,remote; inet_pton(AF_INET,k.cfg.address,&local); inet_pton(AF_INET,k.cfg.hub_address,&remote);
    return vx->vni==k.cfg.site && vx->local==local.s_addr && vx->remote==remote.s_addr &&
        vx->lower==index_of("wg0") && vx->port==4789;
}
static int bus_start(int action)
{
    int result;
    if (action==B_RESOLVE) {
        char host[256]; snprintf(host,sizeof(host),"%s",k.cfg.endpoint); *strrchr(host,':')=0;
        result=lb_bus_resolve(host);
    } else if (action==B_CLAIM || action==B_RESTORE) result=lb_bus_port(k.cfg.port,index_of(k.cfg.port),action==B_CLAIM);
    else result=lb_bus_dhcp(action==B_DHCP_CHECK?2:action==B_DHCP_UP);
    if (result<0 && action==B_DHCP_CHECK) { k.status.active=0; k.stage=K_IDLE; return 1; }
    if (result<0) return fail(-result);
    k.bus_action=action; k.stage=K_BUS; return 0;
}
static int save_sysctls(const char *journal, const cJSON *saved)
{
    char *json=cJSON_PrintUnformatted(saved);
    int bad=!json || setup_write_file(journal,json,strlen(json),0600);
    free(json);
    return bad;
}
static int sysctls(int action)
{
    const char *which[]={"bridge-nf-call-iptables","bridge-nf-call-ip6tables","bridge-nf-call-arptables"};
    char journal[560]; snprintf(journal,sizeof(journal),"%s/gw-native-sysctls.json",k.root);
    errno=0; char *text=setup_read_file(journal,2048); int missing=!text && errno==ENOENT;
    cJSON *saved=text?gw_json_parse(text,strlen(text)):NULL; free(text);
    int claim=action==SYSCTL_CLAIM;
    if (missing && !claim) return 0;
    char boot[64];
    int bad=lb_boot_id(boot) || (!missing && !cJSON_IsObject(saved));
    const cJSON *epoch=cJSON_GetObjectItemCaseSensitive(saved,"bootId");
    if (!bad && epoch && !cJSON_IsString(epoch)) bad=1;
    if (!bad && saved) {
        if (!epoch && tagged(link_name("br0"),2)) {
            /* Upgrade an old record while its managed bridge still exists. */
            bad=!cJSON_AddStringToObject(saved,"bootId",boot) || save_sysctls(journal,saved);
        } else if (!epoch || strcmp(epoch->valuestring,boot)) {
            bad=unlink(journal) && errno!=ENOENT;
            cJSON_Delete(saved); saved=NULL;
        }
    }
    if (bad || action==SYSCTL_PREPARE || (!saved && !claim)) { cJSON_Delete(saved); return bad?-1:0; }
    if (!saved) {
        saved=cJSON_CreateObject();
        if (!cJSON_AddStringToObject(saved,"bootId",boot)) { cJSON_Delete(saved); return -1; }
    }
    const char *base=env("GW_LANBRIDGE_SYSCTL_ROOT"); if (!base) base="/proc/sys/net/bridge";
    for (unsigned i=0;i<3 && (!claim || !bad);i++) {
        const cJSON *previous=cJSON_GetObjectItemCaseSensitive(saved,which[i]);
        if (!claim && !previous) continue;
        char path[600],data[8]={0}; snprintf(path,sizeof(path),"%s/%s",base,which[i]);
        int fd=open(path,O_RDWR|O_CLOEXEC|O_NOFOLLOW);
        if (fd<0) { if (errno!=ENOENT) bad=-1; continue; }
        ssize_t n=pread(fd,data,sizeof(data)-1,0);
        int failed=n<1 || (data[0]!='0' && data[0]!='1') || (n>1 && data[1]!='\n');
        if (!failed && claim && !previous) {
            char original[2]={data[0],0};
            if (!cJSON_AddStringToObject(saved,which[i],original) || save_sysctls(journal,saved)) failed=1;
        }
        char desired='0';
        if (!claim) {
            if (!cJSON_IsString(previous) || strlen(previous->valuestring)!=1 ||
                (previous->valuestring[0]!='0' && previous->valuestring[0]!='1')) failed=1;
            else desired=previous->valuestring[0];
        }
        /* Restore only values still matching the claimed zero. */
        if (!failed && (claim || data[0]=='0') && data[0]!=desired && pwrite(fd,&desired,1,0)!=1) failed=1;
        if (failed) bad=-1;
        close(fd);
    }
    cJSON_Delete(saved);
    if (!bad && !claim && unlink(journal) && errno!=ENOENT) bad=-1;
    return bad;
}
static int plan(void)
{
    summarize();
    if (k.action==LBK_SCAN) {
        if (k.status.active && k.cfg.bridge && k.cfg.dhcp && !*k.cfg.lan_address && !k.dhcp_done) return bus_start(B_DHCP_CHECK);
        k.stage=K_IDLE; return 1;
    }
    if (k.action==LBK_DOWN && !k.dhcp_done) return bus_start(B_DHCP_DOWN);
    int created=creation_plan(); if (created!=2) return created;
    int conflict=owned(); if (conflict) return fail(conflict);
    klink *wg=link_name("wg0"),*vx=link_name("vxlan-lb"),*br=link_name("br0"),*port=link_name(k.cfg.port);
    if (k.action==LBK_DOWN) {
        if (!k.sysctls_prepared) {
            if (sysctls(SYSCTL_PREPARE)) return fail(EIO);
            k.sysctls_prepared=1;
        }
        if (br && tagged(br,2) && port && port->master==br->index) return set_link(port,-1,0,0);
        if (vx) return delete_link(vx);
        if (br && tagged(br,2)) return delete_link(br);
        if (!k.restored && *k.cfg.port) return bus_start(B_RESTORE);
        if (wg) return delete_link(wg);
        if (sysctls(SYSCTL_RESTORE)) return fail(EIO);
        k.stage=K_IDLE; return 1;
    }
    if (!k.configured || k.route_conflict) return fail(k.route_conflict?EEXIST:EINVAL);
    /* Repeat the port check from a fresh dump before any attachment or NM claim. */
    if (k.cfg.bridge && (!port || (k.port_occupied && (!br || !tagged(br,2) || port->master!=br->index)))) return fail(EBUSY);
    if (!wg) return create_link("wg0","wireguard");
    if (!peer_ready()) {
        if (!k.resolved) {
            char host[256]; snprintf(host,sizeof(host),"%s",k.cfg.endpoint); *strrchr(host,':')=0;
            if (inet_pton(AF_INET,host,&k.endpoint)==1) k.resolved=1;
            else return bus_start(B_RESOLVE);
        }
        return set_wireguard(wg->index);
    }
    if (!k.address) return add_address(wg->index,k.cfg.address,24);
    if (!(wg->flags&IFF_UP) || wg->mtu!=1420) return set_link(wg,1,1420,-1);
    if (!k.route) return add_route(wg->index);
    if (!vx) return create_link("vxlan-lb","vxlan");
    if (!vx_matches(vx)) return fail(EEXIST);
    if (vx->mtu!=1370 || !(vx->flags&IFF_UP)) return set_link(vx,1,1370,-1);
    if (k.cfg.bridge) {
        if (!port || (!tagged(br,2) && br) || (port->master && (!br || port->master!=br->index))) return fail(EBUSY);
        if (!k.claimed) return bus_start(B_CLAIM);
        if (sysctls(SYSCTL_CLAIM)) return fail(EIO);
        if (!br) return create_link("br0","bridge");
        if (!(br->flags&IFF_UP) || br->mtu!=1370) return set_link(br,1,1370,-1);
        if (vx->master!=br->index) return set_link(vx,1,1370,(int)br->index);
        if (port->master!=br->index || !(port->flags&IFF_UP)) return set_link(port,1,0,(int)br->index);
        if (*k.cfg.lan_address && !k.lan_address) {
            char text[24]; snprintf(text,sizeof(text),"%s",k.cfg.lan_address); char *slash=strchr(text,'/');
            *slash++=0; return add_address(br->index,text,(unsigned)atoi(slash));
        }
        if (k.cfg.dhcp && !*k.cfg.lan_address && !k.dhcp_done) return bus_start(B_DHCP_UP);
    } else if (vx->master) return fail(EBUSY);
    summarize(); if (!k.status.active) return fail(EIO);
    k.stage=K_IDLE; return 1;
}
static int identity(void)
{
    char public_key[45];
    if (lb_identity(k.root,0,public_key) || decode_key(public_key,k.public_key)) return -1;
    char digest[65]; lb_digest(public_key,digest); snprintf(k.tag,sizeof(k.tag),"gw-agent:lanbridge:%.32s",digest);
    return 0;
}
int lb_kernel_init(const char *root)
{
    if (strlen(root)>=sizeof(k.root) || k.route_fd>=0) return -1;
    snprintf(k.root,sizeof(k.root),"%s",root);
    k.route_fd=transport(NETLINK_ROUTE,"GW_LANBRIDGE_ROUTE_SOCKET",&k.fake_route);
    k.generic_fd=transport(NETLINK_GENERIC,"GW_LANBRIDGE_GENERIC_SOCKET",&k.fake_generic);
    if (k.route_fd<0 || k.generic_fd<0 || lb_bus_init(root)) { lb_kernel_close(); return -1; }
    return 0;
}
void lb_kernel_close(void)
{
    if (k.route_fd>=0) close(k.route_fd);
    if (k.generic_fd>=0) close(k.generic_fd);
    k.route_fd=k.generic_fd=-1; k.stage=K_IDLE; k.waiting=0; lb_bus_close();
}
int lb_kernel_begin(int action,const lb_config *config,int configured)
{
    if (k.stage!=K_IDLE || k.route_fd<0 || k.generic_fd<0 || action<LBK_SCAN || action>LBK_DOWN) return -1;
    k.cfg=*config; k.configured=configured; k.action=action; k.error=0;
    k.claimed=k.restored=k.dhcp_done=k.resolved=k.round=k.sysctls_prepared=0;
    memset(k.public_key,0,sizeof(k.public_key)); k.tag[0]=0;
    memset(k.adopt,0,sizeof(k.adopt)); memset(k.peer_key,0,sizeof(k.peer_key));
    if (identity() && action!=LBK_SCAN) return fail(EKEYREJECTED);
    if (creation_load()) return fail(EPROTO);
    if (configured && decode_key(k.cfg.hub_key,k.peer_key)) return fail(EKEYREJECTED);
    char path[560]; snprintf(path,sizeof(path),"%s/gw-native.json",k.root);
    char *text=setup_read_file(path,4096); cJSON *state=text?gw_json_parse(text,strlen(text)):NULL; free(text);
    char boot[64]={0}; lb_boot_id(boot);
    const cJSON *epoch=cJSON_GetObjectItemCaseSensitive(state,"bootId"),*adopt=cJSON_GetObjectItemCaseSensitive(state,"adopt");
    if (cJSON_IsString(epoch) && !strcmp(epoch->valuestring,boot) && cJSON_IsObject(adopt)) {
        const char *names[]={"wg0","vxlan-lb","br0"};
        for (unsigned i=0;i<3;i++) {
            const cJSON *v=cJSON_GetObjectItemCaseSensitive(adopt,names[i]);
            if (cJSON_IsNumber(v) && v->valueint>0 && v->valuedouble==v->valueint) k.adopt[i]=(unsigned)v->valueint;
        }
    }
    cJSON_Delete(state); k.deadline=gw_now_ms()+65000;
    return scan();
}
int lb_kernel_step(void)
{
    if (k.stage==K_IDLE) return k.error?-1:1;
    if (gw_now_ms()>=k.deadline) return fail(ETIMEDOUT);
    if (k.stage==K_BUS) {
        int result=lb_bus_step(); if (!result) return 0;
        if (result<0 && k.bus_action==B_DHCP_CHECK) { k.status.active=0; k.stage=K_IDLE; return 1; }
        if (result<0) return fail(-result);
        if (k.bus_action==B_RESOLVE) { k.endpoint=lb_bus_address(); k.resolved=1; }
        else if (k.bus_action==B_CLAIM) k.claimed=1;
        else if (k.bus_action==B_RESTORE) k.restored=1;
        else k.dhcp_done=1;
        return scan();
    }
    if (k.waiting) {
        int result=receive(); if (result<=0) return result;
        if (k.stage==K_LINK) return query(K_ADDR);
        if (k.stage==K_ADDR) return query(K_ROUTE);
        if (k.stage==K_ROUTE) {
            if (index_of("wg0") || (!strcmp(k.create_kind,"wireguard") && index_of(k.creating))) return query(k.family?K_WG:K_FAMILY);
            k.stage=K_PLAN;
        } else if (k.stage==K_FAMILY) return query(K_WG);
        else if (k.stage==K_WG) k.stage=K_PLAN;
        else if (k.stage==K_WRITE) {
            if (++k.round>48) return fail(ELOOP);
            return scan();
        }
    }
    return plan();
}
const lb_kernel_status *lb_kernel_snapshot(void) { return &k.status; }
int lb_kernel_busy(void) { return k.stage!=K_IDLE; }
