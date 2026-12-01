#include "tls_listener.h"
#include "plugin_work.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define INPUT_LIMIT 32768u
#define CONNECTION_CREDIT (UINT64_C(196608))
#define JOB_CREDIT 8192u
#define LISTEN_ID UINT64_MAX
typedef struct connection {
    struct tls_listener *listener;
    pc_tls *tls;
    uint8_t *input;
    size_t size,capacity;
    uint8_t *output;size_t output_size,output_offset,output_capacity;
    int fd,opened,close_requested,closing,read_paused,peer_closed;
    uint64_t id,deadline;
} connection;
struct tls_listener {
    tls_listener_config config;
    connection **connections;
    plugin_work *workers;
    int epoll,fd,wake,listen_enabled;
    unsigned port,tokens;
    uint64_t generation,refill;
    tls_listener_stats stats;
};
static uint64_t now_ms(void)
{
    struct timespec t;(void)clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;
}
static connection *lookup(tls_listener *s,uint64_t id)
{
    unsigned slot=(unsigned)(id&65535);if(!slot||slot>s->config.max_connections) return NULL;
    connection *c=s->connections[slot-1];return c&&c->id==id?c:NULL;
}
static void notify(void *owner)
{
    tls_listener *s=owner;uint64_t n=1;ssize_t result;
    do { result=write(s->wake,&n,sizeof(n)); } while(result<0&&errno==EINTR);
}
static void account(tls_listener *s)
{
    size_t bytes=sizeof(*s)+s->config.max_connections*sizeof(connection *);
    for(unsigned i=0;i<s->config.max_connections;i++) {
        connection *c=s->connections[i];if(c) bytes+=sizeof(*c)+c->capacity+c->output_capacity+pc_tls_memory(c->tls);
    }
    s->stats.owner_bytes=bytes;if(bytes>s->stats.owner_peak_bytes) s->stats.owner_peak_bytes=bytes;
}
static void remove_connection(connection *c,const char *reason)
{
    tls_listener *s=c->listener;uint64_t id=c->id;
    /* Only a newly generated fatal alert can remain after core failure; all
     * pending application/handshake bytes have been wiped. Best effort only. */
    if(c->tls&&pc_tls_status(c->tls)==PC_TLS_FAILED) {
        pc_span alert=pc_tls_output(c->tls);
        if(alert.size) { ssize_t sent=send(c->fd,alert.data,alert.size,MSG_NOSIGNAL);if(sent>0) s->stats.sent+=(uint64_t)sent; }
    }
    (void)epoll_ctl(s->epoll,EPOLL_CTL_DEL,c->fd,NULL);close(c->fd);
    s->connections[(id&65535)-1]=NULL;s->stats.active--;s->stats.closed++;
    plugin_work_item *cancelled;
    while((cancelled=plugin_work_cancel(s->workers,id))) {
        s->stats.job_bytes-=pc_tls_job_memory(cancelled->tls);s->stats.cancelled_jobs++;plugin_work_item_free(cancelled);
    }
    if(!c->opened) s->stats.handshakes--;
    if(c->tls&&pc_tls_status(c->tls)==PC_TLS_FAILED) s->stats.failed++;
    char message[160];snprintf(message,sizeof(message),"%s",reason);
    pc_tls_free(c->tls);if(c->input) { pc_wipe(c->input,c->capacity);free(c->input); }
    if(c->output) { pc_wipe(c->output,c->output_capacity);free(c->output); }
    pc_wipe(c,sizeof(*c));free(c);
    if(s->config.event) s->config.event(s->config.owner,id,0,message);
}
static void opened(connection *c)
{
    tls_listener *s=c->listener;
    if(pc_tls_status(c->tls)==PC_TLS_OPEN&&!c->opened) {
        c->opened=1;s->stats.handshakes--;s->stats.opened++;
        c->deadline=now_ms()+s->config.idle_timeout_ms;
        if(s->config.event) s->config.event(s->config.owner,c->id,1,"");
    }
}
static int plain(void *owner,pc_span bytes)
{
    connection *c=owner;tls_listener *s=c->listener;
    /* Finished and application records can share one transport read. Notify
     * the application before its first plaintext callback in that case too. */
    opened(c);
    return !c->close_requested&&(!s->config.plaintext||s->config.plaintext(s->config.owner,c->id,bytes));
}
static int interest(connection *c)
{
    uint32_t events=0;
    if(c->listener->config.plaintext_mode) {
        if(!c->read_paused&&!c->close_requested) events|=EPOLLIN|EPOLLRDHUP;
        else if(!c->peer_closed) events|=EPOLLRDHUP;
        if(c->output_offset<c->output_size) events|=EPOLLOUT;
        struct epoll_event e={.events=events,.data.u64=c->id};
        return epoll_ctl(c->listener->epoll,EPOLL_CTL_MOD,c->fd,&e)==0;
    }
    enum pc_tls_state state=pc_tls_status(c->tls);
    if((!c->read_paused||c->closing)&&state!=PC_TLS_WORK&&state!=PC_TLS_CLOSED&&state!=PC_TLS_FAILED&&(!c->closing||state==PC_TLS_CLOSING)&&pc_tls_output(c->tls).size<16384) events|=EPOLLIN|EPOLLRDHUP;
    else if(!c->peer_closed) events|=EPOLLRDHUP;
    if(pc_tls_output(c->tls).size) events|=EPOLLOUT;
    struct epoll_event e={.events=events,.data.u64=c->id};return epoll_ctl(c->listener->epoll,EPOLL_CTL_MOD,c->fd,&e)==0;
}
static int submit(connection *c)
{
    pc_tls_job *job=pc_tls_take_job(c->tls);if(!job) return 1;
    if(pc_tls_job_memory(job)>JOB_CREDIT) { pc_tls_free_job(job);return 0; }
    plugin_work_item *item=calloc(1,sizeof(*item));if(!item) { pc_tls_free_job(job);return 0; }
    item->kind=PLUGIN_WORK_TLS;item->owner=c->id;item->tls=job;
    if(!plugin_work_submit(c->listener->workers,item)) { plugin_work_item_free(item);return 0; }
    c->listener->stats.job_bytes+=pc_tls_job_memory(job);
    if(c->listener->stats.job_bytes>c->listener->stats.job_peak_bytes) c->listener->stats.job_peak_bytes=c->listener->stats.job_bytes;
    return 1;
}
static int pump(connection *c)
{
    if(c->listener->config.plaintext_mode) {
        if(c->close_requested&&!c->closing) { c->closing=1;c->deadline=now_ms()+2000; }
        return !(c->close_requested&&c->output_offset==c->output_size)&&interest(c);
    }
    for(unsigned budget=0;c->size&&budget<16;budget++) {
        if(pc_tls_status(c->tls)==PC_TLS_WORK) break;
        size_t used=0;int result=pc_tls_input(c->tls,(pc_span){c->input,c->size},&used);
        if(result<0||!used) return 0;
        c->size-=used;memmove(c->input,c->input+used,c->size);
    }
    if(!submit(c)) return 0;
    opened(c);
    if(c->close_requested&&!c->closing) {
        if(pc_tls_status(c->tls)!=PC_TLS_OPEN) return 0;
        int result=pc_tls_close(c->tls);if(result<0) return 0;
        if(result==1) { c->closing=1;c->deadline=now_ms()+2000; }
    }
    if(pc_tls_status(c->tls)==PC_TLS_CLOSED&&!pc_tls_output(c->tls).size) return 0;
    return interest(c);
}
static int append_input(connection *c,const uint8_t *bytes,size_t size)
{
    if(size>INPUT_LIMIT-c->size) return 0;
    if(c->size+size>c->capacity) {
        size_t n=c->capacity?c->capacity:1024;while(n<c->size+size) n*=2;
        uint8_t *p=realloc(c->input,n);if(!p) return 0;c->input=p;c->capacity=n;
    }
    memcpy(c->input+c->size,bytes,size);c->size+=size;return 1;
}
static void service_plain(connection *c,uint32_t events)
{
    tls_listener *s=c->listener;
    if(events&EPOLLOUT) for(unsigned budget=0;budget<4&&c->output_offset<c->output_size;budget++) {
        ssize_t n=send(c->fd,c->output+c->output_offset,c->output_size-c->output_offset,MSG_NOSIGNAL);
        if(n<0&&errno==EINTR) continue;
        if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) break;
        if(n<=0) { remove_connection(c,"TCP transport send failed");return; }
        c->output_offset+=(size_t)n;s->stats.sent+=(uint64_t)n;
    }
    if(c->output_offset==c->output_size) c->output_offset=c->output_size=0;
    if(events&(EPOLLIN|EPOLLRDHUP)) for(unsigned budget=0;budget<4&&!c->read_paused&&!c->close_requested;budget++) {
        uint8_t bytes[8192];ssize_t n=recv(c->fd,bytes,sizeof(bytes),0);
        if(n<0&&errno==EINTR) continue;
        if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) break;
        if(n<=0) { remove_connection(c,"TCP transport closed");return; }
        s->stats.received+=(uint64_t)n;c->deadline=now_ms()+s->config.idle_timeout_ms;
        if(s->config.plaintext&&!s->config.plaintext(s->config.owner,c->id,(pc_span){bytes,(size_t)n})) {
            remove_connection(c,"TCP application rejected input");return;
        }
    }
    if(events&(EPOLLERR|EPOLLHUP)) { remove_connection(c,"TCP transport closed");return; }
    if(events&EPOLLRDHUP) {
        c->peer_closed=1;uint8_t byte;ssize_t n=recv(c->fd,&byte,1,MSG_PEEK);
        if(!n) { remove_connection(c,"TCP transport closed");return; }
        if(n<0&&errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR) { remove_connection(c,"TCP transport receive failed");return; }
    }
    if(!pump(c)) remove_connection(c,"TCP requested close");
}
static void service(connection *c,uint32_t events)
{
    if(c->listener->config.plaintext_mode) { service_plain(c,events);return; }
    if(events&EPOLLOUT) {
        for(unsigned budget=0;budget<4;budget++) {
            pc_span out=pc_tls_output(c->tls);if(!out.size) break;
            ssize_t n=send(c->fd,out.data,out.size,MSG_NOSIGNAL);
            if(n<0&&errno==EINTR) continue;
            if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) break;
            if(n<=0) { remove_connection(c,"TLS transport send failed");return; }
            c->listener->stats.sent+=(uint64_t)n;(void)pc_tls_written(c->tls,(size_t)n);
        }
    }
    if(events&(EPOLLIN|EPOLLRDHUP)) {
        uint8_t buffer[8192];
        for(unsigned budget=0;budget<4;budget++) {
            if((c->read_paused&&!c->closing)||pc_tls_status(c->tls)==PC_TLS_WORK||pc_tls_output(c->tls).size>=16384) break;
            ssize_t n=recv(c->fd,buffer,sizeof(buffer),0);
            if(n<0&&errno==EINTR) continue;
            if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) break;
            if(n<=0) { (void)pc_tls_eof(c->tls);remove_connection(c,pc_tls_error(c->tls));return; }
            c->listener->stats.received+=(uint64_t)n;
            if(c->opened&&!c->closing) c->deadline=now_ms()+c->listener->config.idle_timeout_ms;
            if(!append_input(c,buffer,(size_t)n)||!pump(c)) { remove_connection(c,pc_tls_error(c->tls));return; }
        }
    }
    if(events&(EPOLLERR|EPOLLHUP)) { remove_connection(c,"TLS transport closed");return; }
    if(events&EPOLLRDHUP) {
        c->peer_closed=1;
        /* FIN can follow more ciphertext than one read budget. Preserve that
         * data across application/crypto backpressure; EOF is real only once
         * both the kernel and owner ciphertext buffers have drained. */
        uint8_t byte;ssize_t n=recv(c->fd,&byte,1,MSG_PEEK);
        if(!n&&!c->size) { (void)pc_tls_eof(c->tls);remove_connection(c,pc_tls_error(c->tls));return; }
        if(n<0&&errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR) { remove_connection(c,"TLS transport receive failed");return; }
    }
    if(!pump(c)) remove_connection(c,pc_tls_error(c->tls));
}
static void accept_connections(tls_listener *s)
{
    for(unsigned budget=0;budget<16&&s->tokens&&s->stats.handshakes<s->config.max_handshakes&&s->generation<UINT64_C(0xfffffffffffe);budget++) {
        unsigned slot=0;while(slot<s->config.max_connections&&s->connections[slot]) slot++;
        if(slot==s->config.max_connections) break;
        int fd=accept4(s->fd,NULL,NULL,SOCK_NONBLOCK|SOCK_CLOEXEC);
        if(fd<0) {
            if(errno==EINTR) continue;
            if(errno==EMFILE||errno==ENFILE||errno==ENOMEM||errno==ENOBUFS) { s->tokens=0;s->stats.rejected++; }
            break;
        }
        s->tokens--;
        connection *c=calloc(1,sizeof(*c));if(!c) { close(fd);s->stats.rejected++;continue; }
        c->fd=fd;c->listener=s;c->id=(++s->generation<<16)|(slot+1);
        pc_tls_server_config cfg=s->config.tls;cfg.plaintext=plain;cfg.plaintext_owner=c;
        if(!s->config.plaintext_mode) c->tls=pc_tls_server_new(&cfg);
        c->deadline=now_ms()+(s->config.plaintext_mode?s->config.idle_timeout_ms:s->config.handshake_timeout_ms);
        struct epoll_event e={.events=EPOLLIN|EPOLLRDHUP,.data.u64=c->id};
        if((!s->config.plaintext_mode&&(!c->tls||pc_tls_start(c->tls)!=1))||epoll_ctl(s->epoll,EPOLL_CTL_ADD,fd,&e)<0) {
            pc_tls_free(c->tls);free(c);close(fd);s->stats.rejected++;continue;
        }
        s->connections[slot]=c;s->stats.accepted++;s->stats.active++;
        if(s->config.plaintext_mode) {
            c->opened=1;s->stats.opened++;
            if(s->config.event) s->config.event(s->config.owner,c->id,1,"");
        } else s->stats.handshakes++;
        if(s->stats.active>s->stats.active_peak) s->stats.active_peak=s->stats.active;
    }
}
static int listener_interest(tls_listener *s)
{
    int enabled=s->tokens&&s->stats.active<s->config.max_connections&&s->stats.handshakes<s->config.max_handshakes&&s->generation<UINT64_C(0xfffffffffffe);
    if(enabled==s->listen_enabled) return 1;
    struct epoll_event e={.events=enabled?EPOLLIN:0,.data.u64=LISTEN_ID};
    if(epoll_ctl(s->epoll,EPOLL_CTL_MOD,s->fd,&e)<0) return 0;
    s->listen_enabled=enabled;return 1;
}
tls_listener *tls_listener_new(const tls_listener_config *config,char *error,size_t size)
{
    if(error&&size) *error=0;
    if(!config||!config->host||config->port>65535||!config->max_connections||config->max_connections>4096||
       !config->max_handshakes||config->max_handshakes>PLUGIN_WORK_CAPACITY||!config->handshakes_per_second||config->handshakes_per_second>1024||
       config->handshake_timeout_ms<1000||config->handshake_timeout_ms>30000||config->idle_timeout_ms<1000||
       config->memory_budget<sizeof(tls_listener)+config->max_connections*(CONNECTION_CREDIT+sizeof(connection *))+PLUGIN_WORK_CAPACITY*JOB_CREDIT)
        goto invalid;
    if(config->plaintext_mode!=0&&config->plaintext_mode!=1) goto invalid;
    if(!config->plaintext_mode) { pc_tls *check=pc_tls_server_new(&config->tls);if(!check) goto invalid;pc_tls_free(check); }
    tls_listener *s=calloc(1,sizeof(*s));if(!s) goto invalid;
    s->config=*config;s->epoll=s->fd=s->wake=-1;s->tokens=config->handshakes_per_second;s->refill=now_ms()+1000;
    s->connections=calloc(config->max_connections,sizeof(connection *));
    struct addrinfo hints={.ai_family=AF_UNSPEC,.ai_socktype=SOCK_STREAM,.ai_flags=AI_NUMERICHOST|AI_NUMERICSERV},*addresses=NULL;
    char port[6];snprintf(port,sizeof(port),"%u",config->port);
    if(!s->connections||getaddrinfo(config->host,port,&hints,&addresses)) goto failed;
    s->fd=socket(addresses->ai_family,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
    int yes=1;if(s->fd>=0) (void)setsockopt(s->fd,SOL_SOCKET,SO_REUSEADDR,&yes,sizeof(yes));
    int bound=s->fd>=0&&bind(s->fd,addresses->ai_addr,addresses->ai_addrlen)==0;freeaddrinfo(addresses);
    if(!bound||listen(s->fd,128)<0) goto failed;
    struct sockaddr_storage local;socklen_t length=sizeof(local);if(getsockname(s->fd,(struct sockaddr *)&local,&length)<0) goto failed;
    s->port=local.ss_family==AF_INET?ntohs(((struct sockaddr_in *)&local)->sin_port):ntohs(((struct sockaddr_in6 *)&local)->sin6_port);
    s->epoll=epoll_create1(EPOLL_CLOEXEC);s->wake=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
    if(s->epoll<0||s->wake<0) goto failed;
    struct epoll_event e={.events=EPOLLIN,.data.u64=LISTEN_ID};
    if(epoll_ctl(s->epoll,EPOLL_CTL_ADD,s->fd,&e)<0) goto failed;
    e.data.u64=0;if(epoll_ctl(s->epoll,EPOLL_CTL_ADD,s->wake,&e)<0) goto failed;
    s->listen_enabled=1;
    if(!config->plaintext_mode) { s->workers=plugin_work_new(notify,s);if(!s->workers) goto failed; }
    account(s);return s;
failed:
    tls_listener_free(s);
invalid:
    if(error&&size) snprintf(error,size,"TLS listener configuration, credentials, quotas or socket invalid");
    return NULL;
}
unsigned tls_listener_port(const tls_listener *s) { return s?s->port:0; }
int tls_listener_poll(tls_listener *s,unsigned timeout,unsigned budget)
{
    if(!s||!budget||budget>256||timeout>1000) return -1;
    uint64_t now=now_ms();if(now>=s->refill) { s->tokens=s->config.handshakes_per_second;s->refill=now+1000; }
    plugin_work_item *item;
    for(unsigned i=0;i<16&&(item=plugin_work_take(s->workers));i++) {
        s->stats.job_bytes-=pc_tls_job_memory(item->tls);connection *c=lookup(s,item->owner);
        if(!c) s->stats.stale_jobs++;
        else {
            pc_tls_job *job=item->tls;item->tls=NULL;
            if(pc_tls_finish_job(c->tls,job)<0||!pump(c)) remove_connection(c,pc_tls_error(c->tls));
        }
        plugin_work_item_free(item);
    }
    for(unsigned i=0;i<s->config.max_connections;i++) {
        connection *c=s->connections[i];if(!c) continue;
        if(now>=c->deadline) remove_connection(c,c->opened?"TLS connection idle/close timeout":"TLS handshake timeout");
        else if(c->close_requested&&!pump(c)) remove_connection(c,"TLS requested close");
    }
    if(!listener_interest(s)) return -1;
    struct epoll_event events[256];if(timeout>50) timeout=50;
    int count=epoll_wait(s->epoll,events,(int)budget,(int)timeout);
    if(count<0) return errno==EINTR?0:-1;
    for(int i=0;i<count;i++) {
        if(events[i].data.u64==LISTEN_ID) accept_connections(s);
        else if(!events[i].data.u64) { uint64_t value;while(read(s->wake,&value,sizeof(value))>0) {} }
        else { connection *c=lookup(s,events[i].data.u64);if(c) service(c,events[i].events); }
    }
    account(s);return count;
}
int tls_listener_write(tls_listener *s,uint64_t id,pc_span bytes)
{
    connection *c=s?lookup(s,id):NULL;if(!c||c->closing||c->close_requested) return -1;
    if(s->config.plaintext_mode) {
        if((!bytes.data&&bytes.size)||bytes.size>INPUT_LIMIT) return -1;
        size_t pending=c->output_size-c->output_offset;if(bytes.size>INPUT_LIMIT-pending) return 0;
        if(pending&&c->output_offset) memmove(c->output,c->output+c->output_offset,pending);
        c->output_offset=0;c->output_size=pending;
        if(pending+bytes.size>c->output_capacity) {
            size_t capacity=c->output_capacity?c->output_capacity:1024;
            while(capacity<pending+bytes.size) capacity*=2;
            uint8_t *p=realloc(c->output,capacity);if(!p) return -1;c->output=p;c->output_capacity=capacity;
        }
        if(bytes.size) memcpy(c->output+pending,bytes.data,bytes.size);
        c->output_size+=bytes.size;return interest(c)?1:-1;
    }
    int result=pc_tls_write(c->tls,bytes);if(result==1&&!interest(c)) return -1;return result;
}
void tls_listener_close(tls_listener *s,uint64_t id) { connection *c=s?lookup(s,id):NULL;if(c) c->close_requested=1; }
int tls_listener_pause_read(tls_listener *s,uint64_t id,int paused)
{
    connection *c=s?lookup(s,id):NULL;if(!c) return 0;c->read_paused=!!paused;
    if(interest(c)) return 1;
    c->close_requested=1;return 0;
}
tls_listener_stats tls_listener_snapshot(const tls_listener *s) { return s?s->stats:(tls_listener_stats){0}; }
void tls_listener_free(tls_listener *s)
{
    if(!s) return;
    if(s->connections) for(unsigned i=0;i<s->config.max_connections;i++) if(s->connections[i]) remove_connection(s->connections[i],"TLS listener stopped");
    plugin_work_free(s->workers);
    if(s->wake>=0) close(s->wake);
    if(s->fd>=0) close(s->fd);
    if(s->epoll>=0) close(s->epoll);
    free(s->connections);pc_wipe(s,sizeof(*s));free(s);
}
