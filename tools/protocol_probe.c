/* Development/interop probe. Its protocol core links only libc; POSIX owns I/O.
 * No production configuration is read or modified by this executable. */
#include "proto_tls.h"
#include "proto_mqtt.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pc_tls_job *next,*done;
    int wake[2],stop,started;
} worker;
typedef struct {
    pc_tls *tls;
    pc_mqtt *mqtt;
    pc_span topic,payload;
    uint16_t publish_id;
    int authenticated,connected,subscribed,published,received;
    size_t received_bytes,application_bytes,tls_memory,mqtt_memory;
} probe;
static uint64_t monotonic(void)
{
    struct timespec time; (void)clock_gettime(CLOCK_MONOTONIC,&time);
    return (uint64_t)time.tv_sec*1000+(uint64_t)time.tv_nsec/1000000;
}
static int64_t wall_time(void *unused)
{
    (void)unused; struct timespec time;
    if (clock_gettime(CLOCK_REALTIME,&time)<0) return -1;
    return (int64_t)time.tv_sec;
}
static int random_bytes(void *unused, uint8_t *out, size_t size)
{
    (void)unused;
    while (size) {
        ssize_t n=getrandom(out,size,GRND_NONBLOCK);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return 0;
        out+=n; size-=(size_t)n;
    }
    return 1;
}
static void *work(void *argument)
{
    worker *w=argument;
    for (;;) {
        pthread_mutex_lock(&w->lock);
        while (!w->next&&!w->stop) pthread_cond_wait(&w->changed,&w->lock);
        if (w->stop) { pthread_mutex_unlock(&w->lock); break; }
        pc_tls_job *job=w->next; w->next=NULL; pthread_mutex_unlock(&w->lock);
        pc_tls_execute_job(job);
        pthread_mutex_lock(&w->lock); w->done=job; pthread_mutex_unlock(&w->lock);
        uint8_t byte=1; ssize_t notified;
        do { notified=write(w->wake[1],&byte,1); } while (notified<0&&errno==EINTR);
        /* The owner also checks done before every poll, so a full wake pipe
         * cannot lose the completion or make the worker block. */
        if (notified<0&&errno!=EAGAIN) {
            pthread_mutex_lock(&w->lock); w->stop=1; pthread_mutex_unlock(&w->lock);
        }
    }
    return NULL;
}
static int worker_start(worker *w)
{
    memset(w,0,sizeof(*w)); w->wake[0]=w->wake[1]=-1;
    if (pthread_mutex_init(&w->lock,NULL)) return 0;
    if (pthread_cond_init(&w->changed,NULL)) { pthread_mutex_destroy(&w->lock); return 0; }
    if (pipe2(w->wake,O_CLOEXEC|O_NONBLOCK)<0) goto bad;
    if (pthread_create(&w->thread,NULL,work,w)) { close(w->wake[0]); close(w->wake[1]); goto bad; }
    w->started=1; return 1;
bad:
    pthread_cond_destroy(&w->changed); pthread_mutex_destroy(&w->lock); return 0;
}
static int worker_submit(worker *w, pc_tls_job *job)
{
    pthread_mutex_lock(&w->lock);
    int accepted=!w->next&&!w->done&&!w->stop;
    if (accepted) { w->next=job; pthread_cond_signal(&w->changed); }
    pthread_mutex_unlock(&w->lock); return accepted;
}
static pc_tls_job *worker_result(worker *w)
{
    pthread_mutex_lock(&w->lock); pc_tls_job *job=w->done; w->done=NULL;
    pthread_mutex_unlock(&w->lock); return job;
}
static void worker_stop(worker *w)
{
    if (!w->started) return;
    pthread_mutex_lock(&w->lock); w->stop=1; pthread_cond_signal(&w->changed); pthread_mutex_unlock(&w->lock);
    pthread_join(w->thread,NULL); pc_tls_free_job(w->next); pc_tls_free_job(w->done);
    close(w->wake[0]); close(w->wake[1]); pthread_cond_destroy(&w->changed); pthread_mutex_destroy(&w->lock);
}
static int event(void *owner, const pc_mqtt_event *e)
{
    probe *p=owner;
    if (e->type==PC_MQTT_CONNECTED) {
        p->connected=1; return pc_mqtt_subscribe(p->mqtt,p->topic,1,NULL)==1;
    }
    if (e->type==PC_MQTT_SUBSCRIBED) {
        if (e->code==0x80) return 0;
        p->subscribed=1; return pc_mqtt_publish(p->mqtt,p->topic,p->payload,1,0,&p->publish_id)==1;
    }
    if (e->type==PC_MQTT_PUBLISHED && e->id==p->publish_id) p->published=1;
    if (e->type==PC_MQTT_MESSAGE) {
        if (e->topic.size==p->topic.size&&pc_equal(e->topic.data,p->topic.data,p->topic.size)&&
            e->payload.size==p->payload.size&&pc_equal(e->payload.data,p->payload.data,p->payload.size)) {
            p->received=1; p->received_bytes=e->payload.size;
        }
    }
    return 1;
}
static int plaintext(void *owner, pc_span data)
{
    probe *p=owner; return pc_mqtt_input(p->mqtt,data)==1;
}
static int file_bytes(const char *path, size_t maximum, uint8_t **bytes, size_t *size)
{
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW); if (fd<0) return 0;
    struct stat stat;
    if (fstat(fd,&stat)<0||!S_ISREG(stat.st_mode)||stat.st_size<0||(uint64_t)stat.st_size>maximum) { close(fd); return 0; }
    *size=(size_t)stat.st_size; *bytes=malloc(*size?*size:1);
    if (!*bytes) { close(fd); return 0; }
    size_t used=0;
    while (used<*size) {
        ssize_t n=read(fd,*bytes+used,*size-used);
        if (n<0&&errno==EINTR) continue;
        if (n<=0) { pc_wipe(*bytes,*size); free(*bytes); *bytes=NULL; close(fd); return 0; }
        used+=(size_t)n;
    }
    close(fd); return 1;
}
static int address(const char *host, const char *port, int *connecting)
{
    struct addrinfo hints={0},*addresses=NULL;
    hints.ai_family=AF_UNSPEC; hints.ai_socktype=SOCK_STREAM; hints.ai_flags=AI_NUMERICHOST|AI_NUMERICSERV;
    if (getaddrinfo(host,port,&hints,&addresses)) return -1;
    int fd=-1;
    for (struct addrinfo *a=addresses; a; a=a->ai_next) {
        fd=socket(a->ai_family,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0); if (fd<0) continue;
        if (connect(fd,a->ai_addr,a->ai_addrlen)==0) { *connecting=0; break; }
        if (errno==EINPROGRESS) { *connecting=1; break; }
        close(fd); fd=-1;
    }
    freeaddrinfo(addresses); return fd;
}
static int number(const char *text, unsigned minimum, unsigned maximum, unsigned *out)
{
    char *end; errno=0; unsigned long value=strtoul(text,&end,10);
    if (errno||!*text||*end||value<minimum||value>maximum) return 0;
    *out=(unsigned)value; return 1;
}
static int whitespace(pc_span input)
{
    for (size_t i=0; i<input.size; i++)
        if (input.data[i]!=' '&&input.data[i]!='\t'&&input.data[i]!='\r'&&input.data[i]!='\n') return 0;
    return 1;
}
static int trust_load(pc_span pem, pc_tls_config *cfg, uint8_t *certificates[PC_TRUST_MAX])
{
    size_t offset=0;
    while (offset<pem.size) {
        pc_span remaining={pem.data+offset,pem.size-offset};
        if (whitespace(remaining)) break;
        if (cfg->trust_count==PC_TRUST_MAX) return 0;
        uint8_t *der=malloc(PC_CERT_MAX); size_t size,used;
        if (!der) return 0;
        if (!pc_certificate_pem(remaining,der,PC_CERT_MAX,&size,&used)) { free(der); return 0; }
        certificates[cfg->trust_count]=der; cfg->trust[cfg->trust_count++]=(pc_span){der,size}; offset+=used;
    }
    return cfg->trust_count!=0;
}
static int run(probe *p, worker *w, int fd, int connecting, unsigned chunk, unsigned timeout, unsigned idle)
{
    uint64_t deadline=monotonic()+timeout*1000,ready_at=0; int started=0,authenticated=0;
    for (;;) {
        uint64_t now=monotonic();
        if (now>=deadline) { fprintf(stderr,"probe deadline exceeded\n"); return 5; }
        pc_tls_job *result=worker_result(w);
        if (result && pc_tls_finish_job(p->tls,result)<0) goto tls_bad;
        pc_tls_job *job=pc_tls_take_job(p->tls);
        if (job&&!worker_submit(w,job)) { pc_tls_free_job(job); fprintf(stderr,"handshake work queue full\n"); return 6; }
        if (!connecting&&!started) { if (pc_tls_start(p->tls)!=1) goto tls_bad; started=1; }
        if (pc_tls_status(p->tls)==PC_TLS_OPEN&&!authenticated) {
            authenticated=p->authenticated=1; if (pc_mqtt_start(p->mqtt,now)!=1) goto mqtt_bad;
        }
        if (authenticated && pc_mqtt_step(p->mqtt,now,32)<0) goto mqtt_bad;
        if (p->published&&p->received&&!ready_at) ready_at=now;
        if (ready_at&&now-ready_at>=idle*1000 && pc_mqtt_status(p->mqtt)==PC_MQTT_ONLINE&&!pc_mqtt_has_work(p->mqtt))
            if (pc_mqtt_disconnect(p->mqtt)<0) goto mqtt_bad;
        if (pc_tls_status(p->tls)==PC_TLS_OPEN&&!pc_tls_output(p->tls).size) {
            for (unsigned budget=0; budget<4; budget++) {
                pc_span out=pc_mqtt_output(p->mqtt); if (!out.size) break;
                if (out.size>16384) out.size=16384;
                int accepted=pc_tls_write(p->tls,out); if (accepted<0) goto tls_bad; if (!accepted) break;
                p->application_bytes+=out.size; (void)pc_mqtt_written(p->mqtt,out.size);
            }
            if (pc_mqtt_status(p->mqtt)==PC_MQTT_STOPPED&&!pc_mqtt_output(p->mqtt).size)
                if (pc_tls_close(p->tls)<0) goto tls_bad;
        }
        if (pc_tls_memory(p->tls)>p->tls_memory) p->tls_memory=pc_tls_memory(p->tls);
        if (pc_mqtt_memory(p->mqtt)>p->mqtt_memory) p->mqtt_memory=pc_mqtt_memory(p->mqtt);
        if (pc_tls_status(p->tls)==PC_TLS_CLOSED&&!pc_tls_output(p->tls).size)
            return p->published&&p->received?0:7;
        if (pc_tls_status(p->tls)==PC_TLS_FAILED) goto tls_bad;
        struct pollfd fds[2]={{fd,(short)(POLLIN|((connecting||pc_tls_output(p->tls).size)?POLLOUT:0)),0},
                              {w->wake[0],POLLIN,0}};
        int result_poll=poll(fds,2,pc_mqtt_has_work(p->mqtt)?0:25);
        if (result_poll<0) { if (errno==EINTR) continue; perror("poll"); return 8; }
        if (fds[1].revents&POLLIN) { uint8_t bytes[32]; while (read(w->wake[0],bytes,sizeof(bytes))>0) { } }
        if (connecting && fds[0].revents&(POLLOUT|POLLERR|POLLHUP)) {
            int error=0; socklen_t size=sizeof(error);
            if (getsockopt(fd,SOL_SOCKET,SO_ERROR,&error,&size)<0||error) { fprintf(stderr,"connect failed\n"); return 9; }
            connecting=0; continue;
        }
        if (connecting) continue;
        if (fds[0].revents&POLLOUT) {
            for (unsigned budget=0; budget<16; budget++) {
                pc_span output=pc_tls_output(p->tls); if (!output.size) break;
                if (output.size>chunk) output.size=chunk;
                ssize_t n=send(fd,output.data,output.size,MSG_NOSIGNAL);
                if (n<0 && (errno==EAGAIN||errno==EWOULDBLOCK)) break;
                if (n<0 && errno==EINTR) continue;
                if (n<=0) { perror("send"); return 10; }
                (void)pc_tls_written(p->tls,(size_t)n);
                if (authenticated&&!pc_tls_output(p->tls).size) pc_mqtt_sent(p->mqtt,monotonic());
            }
        }
        if (fds[0].revents&(POLLIN|POLLHUP|POLLERR)) {
            uint8_t bytes[4096]; ssize_t n=recv(fd,bytes,sizeof(bytes),0);
            if (!n) {
                if (pc_tls_eof(p->tls)<0) goto tls_bad;
                return p->published&&p->received?0:7;
            }
            if (n<0) {
                if (errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR) continue;
                perror("recv"); return 11;
            }
            size_t offset=0;
            while (offset<(size_t)n) {
                size_t used=0;
                if (pc_tls_input(p->tls,(pc_span){bytes+offset,(size_t)n-offset},&used)<0) goto tls_bad;
                if (!used) { fprintf(stderr,"TLS input made no progress\n"); return 12; }
                offset+=used;
            }
        }
    }
tls_bad:
    fprintf(stderr,"TLS: %s\n",pc_tls_error(p->tls)); return 3;
mqtt_bad:
    fprintf(stderr,"MQTT: %s\n",pc_mqtt_error(p->mqtt)); return 4;
}
int main(int argc, char **argv)
{
    const char *host=NULL,*port="8883",*name=NULL,*ca=NULL,*topic="gateway/protocol-probe",
               *payload_file=NULL,*payload_text="pure-c-secure-probe",*username=NULL,*password_file=NULL,
               *client_id="gateway-pure-c-probe";
    unsigned chunk=16384,timeout=20,idle=0; int usage=0;
    for (int i=1; i<argc; i++) {
        const char *arg=argv[i]; if (i+1==argc) { usage=1; break; } const char *value=argv[++i];
        if (!strcmp(arg,"--host")) host=value; else if (!strcmp(arg,"--port")) port=value;
        else if (!strcmp(arg,"--server-name")) name=value; else if (!strcmp(arg,"--ca")) ca=value;
        else if (!strcmp(arg,"--topic")) topic=value; else if (!strcmp(arg,"--payload-file")) payload_file=value;
        else if (!strcmp(arg,"--payload")) payload_text=value; else if (!strcmp(arg,"--username")) username=value;
        else if (!strcmp(arg,"--password-file")) password_file=value; else if (!strcmp(arg,"--client-id")) client_id=value;
        else if (!strcmp(arg,"--write-chunk")) { if (!number(value,1,16384,&chunk)) usage=1; }
        else if (!strcmp(arg,"--timeout")) { if (!number(value,1,60,&timeout)) usage=1; }
        else if (!strcmp(arg,"--idle")) { if (!number(value,0,30,&idle)) usage=1; }
        else { usage=1; break; }
    }
    unsigned port_number;
    if (usage||!host||!name||!ca||!number(port,1,65535,&port_number)||(password_file&&!username)) {
        fprintf(stderr,"usage: protocol_probe --host numeric-IP --server-name identity --ca PEM [--port n] [--topic t] [--payload-file f] [--username u --password-file f]\n");
        return 2;
    }
    uint8_t *pem=NULL,*password=NULL,*payload=NULL,*certificates[PC_TRUST_MAX]={0};
    size_t pem_size=0,password_size=0,payload_size=0; pc_tls_config tls_cfg={0}; int status=2,fd=-1,connecting=0;
    worker w={0}; probe p={0};
    if (!file_bytes(ca,131072,&pem,&pem_size)||!trust_load((pc_span){pem,pem_size},&tls_cfg,certificates)) {
        fprintf(stderr,"trust PEM invalid or exceeds limits\n"); goto done;
    }
    if (password_file&&!file_bytes(password_file,1024,&password,&password_size)) { fprintf(stderr,"password file invalid\n"); goto done; }
    if (payload_file&&!file_bytes(payload_file,PC_MQTT_PACKET_MAX,&payload,&payload_size)) { fprintf(stderr,"payload file invalid\n"); goto done; }
    p.topic=(pc_span){(const uint8_t *)topic,strlen(topic)};
    p.payload=payload_file?(pc_span){payload,payload_size}:(pc_span){(const uint8_t *)payload_text,strlen(payload_text)};
    pc_mqtt_config mq_cfg={0}; mq_cfg.client_id=(pc_span){(const uint8_t *)client_id,strlen(client_id)};
    mq_cfg.username=(pc_span){(const uint8_t *)username,username?strlen(username):0};
    mq_cfg.password=(pc_span){password,password_size}; mq_cfg.clean_session=1; mq_cfg.keep_alive=2;
    mq_cfg.timeout_ms=5000; mq_cfg.event=event; mq_cfg.owner=&p; p.mqtt=pc_mqtt_new(&mq_cfg);
    tls_cfg.server_name=name; tls_cfg.wall_time=wall_time; tls_cfg.random=random_bytes;
    tls_cfg.plaintext=plaintext; tls_cfg.plaintext_owner=&p; p.tls=pc_tls_new(&tls_cfg);
    if (!p.tls||!p.mqtt) { fprintf(stderr,"protocol configuration invalid\n"); goto done; }
    fd=address(host,port,&connecting); if (fd<0) { fprintf(stderr,"numeric endpoint connection failed\n"); goto done; }
    if (!worker_start(&w)) { fprintf(stderr,"handshake worker start failed\n"); goto done; }
    status=run(&p,&w,fd,connecting,chunk,timeout,idle);
    printf("{\"status\":%d,\"tls_authenticated\":%s,\"mqtt_connected\":%s,\"subscribed\":%s,\"puback\":%s,\"received\":%s,\"payload_bytes\":%zu,\"application_bytes\":%zu,\"tls_owner_peak_bytes\":%zu,\"mqtt_peak_bytes\":%zu,\"aes\":\"%s\"}\n",
           status,p.authenticated?"true":"false",p.connected?"true":"false",p.subscribed?"true":"false",
           p.published?"true":"false",p.received?"true":"false",p.received_bytes,p.application_bytes,
           p.tls_memory,p.mqtt_memory,pc_aes_backend());
done:
    worker_stop(&w); if (fd>=0) close(fd); pc_tls_free(p.tls); pc_mqtt_free(p.mqtt);
    for (size_t i=0; i<PC_TRUST_MAX; i++) free(certificates[i]);
    free(pem); if (password) { pc_wipe(password,password_size); free(password); }
    if (payload) { pc_wipe(payload,payload_size); free(payload); } return status;
}
