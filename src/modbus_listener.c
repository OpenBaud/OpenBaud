/* Bounded Modbus TCP transport. No JSON, protocol library or per-client thread. */
#include "modbus_listener.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#define TX_SIZE (8u*PC_MODBUS_ADU_MAX)
#define EVENT_BUDGET 64
#define PEER_BUDGET 32u
#define REQUEST_BUDGET 8u
typedef struct {
    int fd, eof, pending;
    uint64_t generation, active_at, packet_at, output_at;
    size_t used, length, offset;
    uint8_t input[PC_MODBUS_ADU_MAX], output[TX_SIZE];
    uint64_t write_id;uint8_t write_header[12];
} peer;
struct modbus_listener {
    int epoll, listen, wake, listening, reserved;
    modbus_listener_config config;pc_modbus *modbus;
    peer **peers;uint64_t *generations;unsigned cursor;
    uint64_t backoff_until;
    modbus_listener_stats stats;
};
static unsigned reserved_connections;
int modbus_listener_cidr(const char *s,modbus_cidr *out)
{
    if(!s||!out||!*s||strlen(s)>18) return 0;
    char address[19];memcpy(address,s,strlen(s)+1);char *slash=strchr(address,'/');unsigned bits=32;
    if(slash) {
        *slash++=0;if(!*slash||strspn(slash,"0123456789")!=strlen(slash)) return 0;
        char *end;unsigned long n=strtoul(slash,&end,10);if(*end||n>32) return 0;bits=(unsigned)n;
    }
    struct in_addr a;if(inet_pton(AF_INET,address,&a)!=1) return 0;
    out->mask=bits?UINT32_MAX<<(32-bits):0;out->network=ntohl(a.s_addr)&out->mask;return 1;
}
static void schedule(modbus_listener *s)
{ uint64_t one=1;ssize_t n=write(s->wake,&one,sizeof(one));(void)n; }
static int listener_events(modbus_listener *s,uint64_t now)
{
    int enabled=s->stats.connections<s->config.max_connections&&now>=s->backoff_until;
    if(enabled==s->listening) return 1;
    struct epoll_event event={.events=EPOLLIN,.data.u64=0};
    if(epoll_ctl(s->epoll,enabled?EPOLL_CTL_ADD:EPOLL_CTL_DEL,s->listen,enabled?&event:NULL)) return 0;
    s->listening=enabled;return 1;
}
static void close_peer(modbus_listener *s,unsigned slot)
{
    peer *p=s->peers[slot];if(!p) return;
    epoll_ctl(s->epoll,EPOLL_CTL_DEL,p->fd,NULL);close(p->fd);free(p);s->peers[slot]=NULL;
    s->stats.connections--;s->stats.closed++;
}
static uint64_t token(unsigned slot,uint64_t generation) { return generation<<16|(uint64_t)(slot+2); }
static size_t output_space(peer *p) { return TX_SIZE-(p->length-p->offset); }
static int peer_events(modbus_listener *s,unsigned slot)
{
    peer *p=s->peers[slot];struct epoll_event event={.data.u64=token(slot,p->generation)};
    if(!p->eof&&!p->write_id&&output_space(p)>=PC_MODBUS_ADU_MAX) event.events|=EPOLLIN|EPOLLRDHUP;
    if(p->length>p->offset) event.events|=EPOLLOUT;
    return epoll_ctl(s->epoll,EPOLL_CTL_MOD,p->fd,&event)==0;
}
static int flush(modbus_listener *s,peer *p,uint64_t now,size_t *budget)
{
    while(p->offset<p->length&&*budget) {
        size_t size=p->length-p->offset;if(size>*budget) size=*budget;
        ssize_t n=send(p->fd,p->output+p->offset,size,MSG_NOSIGNAL);
        if(n<0&&errno==EINTR) continue;
        if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) break;
        if(n<=0) return 0;
        p->offset+=(size_t)n;*budget-=(size_t)n;s->stats.tx_bytes+=(uint64_t)n;p->active_at=now;
    }
    if(p->offset==p->length) { p->offset=p->length=0;p->output_at=0; }
    return 1;
}
static int complete(const peer *p)
{ int n=pc_modbus_tcp_length(p->input,p->used);return n<0||(n>0&&p->used>=(size_t)n); }
static int serve(modbus_listener *s,unsigned slot,uint64_t now,uint64_t epoch)
{
    peer *p=s->peers[slot];size_t write_budget=TX_SIZE,read_budget=TX_SIZE;unsigned requests=REQUEST_BUDGET;
    p->pending=0;if(!flush(s,p,now,&write_budget)) return 0;
    if(p->write_id) return peer_events(s,slot);
    while(requests) {
        int total=pc_modbus_tcp_length(p->input,p->used);
        if(total<0) { s->stats.invalid_frames++;return 0; }
        if(total>0&&p->used>=(size_t)total&&output_space(p)>=PC_MODBUS_ADU_MAX) {
            uint8_t unit=p->input[6];
            if(unit!=s->config.unit&&unit!=0&&unit!=255) s->stats.ignored_units++;
            else {
                uint64_t pending=0;uint8_t response[PC_MODBUS_ADU_MAX];size_t size=pc_modbus_pdu_async(s->modbus,p->input+7,(size_t)total-7,response+7,PC_MODBUS_PDU_MAX,now,epoch,&pending);
                if(!size) return 0;
                if(size==PC_MODBUS_PENDING) {
                    p->write_id=pending;memcpy(p->write_header,p->input,12);
                    memmove(p->input,p->input+total,p->used-(size_t)total);p->used-=(size_t)total;p->packet_at=0;
                    return peer_events(s,slot);
                }
                memcpy(response,p->input,4);response[4]=0;response[5]=(uint8_t)(size+1);response[6]=unit;
                if(p->offset) { memmove(p->output,p->output+p->offset,p->length-p->offset);p->length-=p->offset;p->offset=0; }
                if(!p->length) p->output_at=now;
                memcpy(p->output+p->length,response,size+7);p->length+=size+7;
            }
            memmove(p->input,p->input+total,p->used-(size_t)total);p->used-=(size_t)total;
            p->packet_at=p->used?now:0;requests--;continue;
        }
        if(p->eof||!read_budget||output_space(p)<PC_MODBUS_ADU_MAX) break;
        size_t space=sizeof(p->input)-p->used;if(space>read_budget) space=read_budget;
        if(!space) return 0;
        ssize_t n=recv(p->fd,p->input+p->used,space,0);
        if(n<0&&errno==EINTR) continue;
        if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) break;
        if(n<0) return 0;
        if(!n) { p->eof=1;continue; }
        if(!p->used) p->packet_at=now;
        p->used+=(size_t)n;read_budget-=(size_t)n;s->stats.rx_bytes+=(uint64_t)n;p->active_at=now;
    }
    if(!flush(s,p,now,&write_budget)) return 0;
    if(p->eof&&!complete(p)&&p->offset==p->length) return 0;
    if(complete(p)&&output_space(p)>=PC_MODBUS_ADU_MAX) p->pending=1;
    return peer_events(s,slot);
}
static int permitted(const modbus_listener *s,uint32_t ip)
{
    for(size_t i=0;i<s->config.allowed_count;i++) if((ip&s->config.allowed[i].mask)==s->config.allowed[i].network) return 1;
    return 0;
}
static int accept_peers(modbus_listener *s,uint64_t now)
{
    for(unsigned budget=0;budget<16&&s->stats.connections<s->config.max_connections;budget++) {
        struct sockaddr_in address;socklen_t length=sizeof(address);
        int fd=accept4(s->listen,(struct sockaddr *)&address,&length,SOCK_NONBLOCK|SOCK_CLOEXEC);
        if(fd<0) {
            if(errno==EINTR) { budget--;continue; }
            if(errno==EAGAIN||errno==EWOULDBLOCK) break;
            if(errno==EMFILE||errno==ENFILE||errno==ENOMEM||errno==ENOBUFS) { s->backoff_until=now+1000;break; }
            return -1;
        }
        if(!permitted(s,ntohl(address.sin_addr.s_addr))) { s->stats.refused++;close(fd);continue; }
        unsigned slot=0;while(slot<s->config.max_connections&&s->peers[slot]) slot++;
        peer *p=calloc(1,sizeof(*p));if(!p) { close(fd);s->backoff_until=now+1000;break; }
        p->fd=fd;p->generation=++s->generations[slot];p->active_at=now;
        int one=1;setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&one,sizeof(one));
        struct epoll_event event={.events=EPOLLIN|EPOLLRDHUP,.data.u64=token(slot,p->generation)};
        if(epoll_ctl(s->epoll,EPOLL_CTL_ADD,fd,&event)) { close(fd);free(p);s->backoff_until=now+1000;break; }
        s->peers[slot]=p;s->stats.connections++;s->stats.accepted++;
        if(s->stats.connections>s->stats.peak_connections) s->stats.peak_connections=s->stats.connections;
    }
    return listener_events(s,now)?0:-1;
}
modbus_listener *modbus_listener_new(const modbus_listener_config *cfg,pc_modbus *core,uint64_t now,char *error,size_t error_size)
{
    if(!cfg||!core||!cfg->address||cfg->port<1||cfg->port>65535||cfg->unit>247||!cfg->unit||
       !cfg->max_connections||cfg->max_connections>256||!cfg->allowed_count||cfg->allowed_count>16||
       cfg->idle_timeout_ms<1000||cfg->idle_timeout_ms>3600000) { snprintf(error,error_size,"Invalid Modbus listener configuration");return NULL; }
    struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons((uint16_t)cfg->port)};
    if(inet_pton(AF_INET,cfg->address,&address.sin_addr)!=1) { snprintf(error,error_size,"Invalid listener IPv4 address");return NULL; }
    struct rlimit fds;rlim_t required=(rlim_t)reserved_connections+cfg->max_connections+256;
    if(required>4352||getrlimit(RLIMIT_NOFILE,&fds)||(fds.rlim_cur<required&&
       (fds.rlim_max<required||(fds.rlim_cur=required,setrlimit(RLIMIT_NOFILE,&fds))))) {
        snprintf(error,error_size,"Insufficient process file descriptor allowance");return NULL;
    }
    modbus_listener *s=calloc(1,sizeof(*s));if(!s) { snprintf(error,error_size,"Modbus listener allocation failed");return NULL; }
    s->epoll=s->listen=s->wake=-1;s->config=*cfg;s->modbus=core;
    s->peers=calloc(cfg->max_connections,sizeof(peer *));s->generations=calloc(cfg->max_connections,sizeof(uint64_t));
    if(!s->peers||!s->generations) { errno=ENOMEM;goto failed; }
    s->epoll=epoll_create1(EPOLL_CLOEXEC);s->wake=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
    s->listen=socket(AF_INET,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
    if(s->epoll<0||s->wake<0||s->listen<0) goto failed;
    int one=1;setsockopt(s->listen,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
    if(bind(s->listen,(struct sockaddr *)&address,sizeof(address))||listen(s->listen,128)) goto failed;
    struct epoll_event wake={.events=EPOLLIN,.data.u64=1};
    if(epoll_ctl(s->epoll,EPOLL_CTL_ADD,s->wake,&wake)||!listener_events(s,now)) goto failed;
    reserved_connections+=cfg->max_connections;s->reserved=1;return s;
failed:
    snprintf(error,error_size,"Modbus TCP listen failed: %s",strerror(errno));modbus_listener_free(s);return NULL;
}
int modbus_listener_fd(const modbus_listener *s) { return s?s->epoll:-1; }
int modbus_listener_poll(modbus_listener *s,uint64_t now,uint64_t epoch)
{
    if(!s) return -1;
    struct epoll_event events[EVENT_BUDGET];int count=epoll_wait(s->epoll,events,EVENT_BUDGET,0);
    if(count<0) return errno==EINTR?0:-1;
    for(int i=0;i<count;i++) {
        uint64_t id=events[i].data.u64;
        if(!id) { if(accept_peers(s,now)<0) return -1;continue; }
        if(id==1) { uint64_t n;while(read(s->wake,&n,sizeof(n))>0) {}continue; }
        unsigned slot=(unsigned)(id&65535)-2;
        if(slot>=s->config.max_connections) continue;
        peer *p=s->peers[slot];if(!p||p->generation!=(id>>16)) continue;
        if(events[i].events&(EPOLLERR|EPOLLHUP)) close_peer(s,slot);
        else p->pending=1;
    }
    for(unsigned visited=0,budget=PEER_BUDGET;visited<s->config.max_connections&&budget;visited++) {
        unsigned slot=s->cursor;s->cursor=(s->cursor+1)%s->config.max_connections;
        peer *p=s->peers[slot];if(!p) continue;
        if((!p->write_id&&now-p->active_at>=s->config.idle_timeout_ms)||(p->packet_at&&now-p->packet_at>=5000)||
           (p->output_at&&now-p->output_at>=5000)) { s->stats.timeouts++;close_peer(s,slot);continue; }
        if(p->pending) { budget--;if(!serve(s,slot,now,epoch)) close_peer(s,slot); }
    }
    int pending=0;
    for(unsigned i=0;i<s->config.max_connections;i++) if(s->peers[i]&&s->peers[i]->pending) { pending=1;break; }
    if(pending) schedule(s);
    return listener_events(s,now)?0:-1;
}
modbus_listener_stats modbus_listener_snapshot(const modbus_listener *s) { return s?s->stats:(modbus_listener_stats){0}; }
void modbus_listener_free(modbus_listener *s)
{
    if(!s) return;
    if(s->peers) for(unsigned i=0;i<s->config.max_connections;i++) close_peer(s,i);
    if(s->listen>=0) close(s->listen);
    if(s->wake>=0) close(s->wake);
    if(s->epoll>=0) close(s->epoll);
    if(s->reserved) reserved_connections-=s->config.max_connections;
    free(s->peers);free(s->generations);free(s);
}
void modbus_listener_write_complete(modbus_listener *s,uint64_t id,unsigned code,uint64_t now)
{
    if(!s||!id)return;
    for(unsigned i=0;i<s->config.max_connections;i++) {
        peer *p=s->peers[i];if(!p||p->write_id!=id)continue;
        uint8_t response[12];memcpy(response,p->write_header,12);size_t size=code?9:12;
        response[4]=0;response[5]=(uint8_t)(size-6);
        if(code){response[7]|=128;response[8]=(uint8_t)code;}
        if(p->offset){memmove(p->output,p->output+p->offset,p->length-p->offset);p->length-=p->offset;p->offset=0;}
        if(!p->length)p->output_at=now;
        memcpy(p->output+p->length,response,size);p->length+=size;p->write_id=0;p->active_at=now;
        p->packet_at=p->used?now:0;p->pending=1;
        if(!peer_events(s,i))close_peer(s,i);else schedule(s);return;
    }
}
