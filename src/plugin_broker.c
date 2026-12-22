/* Configuration/JSON adapter. The Broker domain owns all listener, TLS and MQTT
 * state. Runtime callbacks and JSON run only on the existing runtime owner.
 * Crossing domains uses a mutex-protected typed snapshot and an atomic stop. */
#include "plugin_broker.h"
#include "tls_listener.h"
#include "protocol/proto_broker.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <sys/random.h>
#include <sys/resource.h>

#define ACCOUNTS 64u
#define BROKER_MEMORY (64u*1024u*1024u)
static atomic_flag active_domain=ATOMIC_FLAG_INIT;
typedef struct { char user[129],client[129],publish[257],receive[257];uint8_t digest[32];int all; } account;
struct plugin_broker {
    plugin_native_io io;void *owner;int trial,started,joined,finished;
    pthread_t thread;pthread_mutex_t lock;atomic_int stop;
    struct { pc_broker_stats broker;tls_listener_stats tls;int state;char error[160]; } snapshot;
    pc_broker *broker;tls_listener *listener;tls_listener_config tls_config;pc_broker_config broker_config;
    pc_rsa_private *key;uint8_t *certs[PC_CHAIN_MAX];char address[INET6_ADDRSTRLEN];
    uint64_t *paused;
    account accounts[ACCOUNTS];unsigned account_count;uint8_t pepper[32];
};
static const cJSON *get(const cJSON *o,const char *k) { return cJSON_GetObjectItemCaseSensitive(o,k); }
static const char *text(const cJSON *o,const char *k) { const cJSON *v=get(o,k);return cJSON_IsString(v)?v->valuestring:""; }
static int encrypted(const cJSON *cfg) { return strcmp(text(cfg,"transportSecurity"),"none")!=0; }
static pc_span span(const char *s) { return (pc_span){(const uint8_t *)s,strlen(s)}; }
static int fail(char *error,size_t size,const char *s) { snprintf(error,size,"%s",s);return 0; }
static int number(const cJSON *o,const char *key,int lo,int hi)
{ const cJSON *v=get(o,key);return cJSON_IsNumber(v)&&isfinite(v->valuedouble)&&v->valuedouble>=lo&&v->valuedouble<=hi&&v->valuedouble==floor(v->valuedouble); }
static int entropy(void *unused,uint8_t *out,size_t n)
{
    (void)unused;while(n) { ssize_t used=getrandom(out,n,GRND_NONBLOCK);if(used<0&&errno==EINTR) continue;if(used<=0) return 0;out+=used;n-=(size_t)used; }return 1;
}
static int64_t wall(void *unused) { (void)unused;return (int64_t)time(NULL); }
static int prefix(pc_span value,const char *p) { size_t n=strlen(p);return n&&value.size>=n&&!memcmp(value.data,p,n); }
static int scope(const char *s)
{
    size_t n=strlen(s);return !n||(n<=256&&s[n-1]=='/'&&pc_mqtt_topic(span(s),0));
}
static int load_identity(plugin_broker *b,const cJSON *cfg)
{
    b->key=pc_rsa_private_pem(span(text(cfg,"privateKey")));if(!b->key) return 0;
    pc_span input=span(text(cfg,"certificate"));
    while(input.size) {
        while(input.size&&isspace(*input.data)) { input.data++;input.size--; }
        if(!input.size) break;
        size_t i=b->tls_config.tls.chain_count,n=0,used=0;if(i==PC_CHAIN_MAX) return 0;
        b->certs[i]=malloc(PC_CERT_MAX);if(!b->certs[i]||!pc_certificate_pem(input,b->certs[i],PC_CERT_MAX,&n,&used)) return 0;
        b->tls_config.tls.chain[i]=(pc_span){b->certs[i],n};b->tls_config.tls.chain_count++;input.data+=used;input.size-=used;
    }
    b->tls_config.tls.key=b->key;b->tls_config.tls.wall_time=wall;b->tls_config.tls.random=entropy;
    pc_tls *check=pc_tls_server_new(&b->tls_config.tls);if(!check) return 0;pc_tls_free(check);return 1;
}
static void identity_free(plugin_broker *b)
{ pc_rsa_private_free(b->key);for(unsigned i=0;i<PC_CHAIN_MAX;i++) free(b->certs[i]); }
int plugin_broker_validate(const cJSON *d,char *error,size_t size)
{
    if(!cJSON_IsObject(d)||strcmp(text(d,"protocol"),"mqtt-broker")) return fail(error,size,"请选择 MQTT Broker 内置协议");
    if(get(d,"points")||get(d,"subscriptions")||get(d,"publications")) return fail(error,size,"Broker 的主题权限在服务账号中配置");
    return 1;
}
int plugin_broker_config(const cJSON *cfg,char *error,size_t size)
{
    const cJSON *security=get(cfg,"transportSecurity");
    if(security&&(!cJSON_IsString(security)||(strcmp(security->valuestring,"tls")&&strcmp(security->valuestring,"none"))))
        return fail(error,size,"请选择 TLS 或 TCP 明文通信模式");
    uint8_t ip[16];const char *address=text(cfg,"listenAddress");
    if(!cJSON_IsObject(cfg)||(inet_pton(AF_INET,address,ip)!=1&&inet_pton(AF_INET6,address,ip)!=1)||
       !number(cfg,"port",1,65535)||!number(cfg,"maxConnections",16,4096)) return fail(error,size,"请填写监听 IP、TLS 端口和连接上限（16–4096）");
    const char *cert=text(cfg,"certificate"),*key=text(cfg,"privateKey");
    if(encrypted(cfg)&&(!*cert||strlen(cert)>32768||!*key||strlen(key)>6144)) return fail(error,size,"请导入 PEM 服务器证书链和未加密的 RSA 私钥");
    const cJSON *accounts=get(cfg,"accounts"),*a;int count=cJSON_GetArraySize(accounts),index=0;
    if(!cJSON_IsArray(accounts)||count<1||count>(int)ACCOUNTS) return fail(error,size,"请添加 1–64 个设备账号");
    cJSON_ArrayForEach(a,accounts) {
        const char *user=text(a,"username"),*pass=text(a,"password"),*client=text(a,"clientPrefix");
        if(!*user||strlen(user)>128||!pc_mqtt_utf8(span(user))||strlen(pass)<8||strlen(pass)>256||
           !*client||strlen(client)>128||!pc_mqtt_utf8(span(client))||!scope(text(a,"publishPrefix"))||!scope(text(a,"subscribePrefix"))||
           (get(a,"allTopics")&&!cJSON_IsBool(get(a,"allTopics")))) return fail(error,size,"账号需唯一用户名、至少 8 字节密码和客户端 ID 前缀；主题范围须以 / 结尾，留空禁用");
        for(int i=0;i<index;i++) if(!strcmp(user,text(cJSON_GetArrayItem(accounts,i),"username"))) return fail(error,size,"设备账号用户名不能重复");
        index++;
    }
    if(!encrypted(cfg)) return 1;
    plugin_broker check={0};int valid=load_identity(&check,cfg);identity_free(&check);
    return valid?1:fail(error,size,"证书或私钥无效、不匹配、已过期或算法不支持；当前支持 RSA/SHA-256");
}
cJSON *plugin_broker_schema(void)
{
    cJSON *schema=cJSON_Parse("{\"type\":\"object\",\"required\":[\"listenAddress\",\"port\",\"maxConnections\",\"accounts\"],\"properties\":{"
        "\"transportSecurity\":{\"type\":\"string\",\"title\":\"通信模式\",\"enum\":[\"tls\",\"none\"],\"enumNames\":[\"TLS（加密）\",\"TCP（明文）\"],\"default\":\"none\"},"
        "\"listenAddress\":{\"type\":\"string\",\"title\":\"监听 IP\",\"default\":\"0.0.0.0\",\"maxLength\":45},"
        "\"port\":{\"type\":\"integer\",\"title\":\"端口\",\"default\":1883,\"minimum\":1,\"maximum\":65535},"
        "\"maxConnections\":{\"type\":\"integer\",\"title\":\"连接上限\",\"default\":256,\"minimum\":16,\"maximum\":4096,\"description\":\"容量需结合消息大小、订阅扇出及目标机负载验证。\"},"
        "\"certificate\":{\"type\":\"string\",\"title\":\"服务器证书链\",\"format\":\"certificate-pem\",\"maxLength\":32768},"
        "\"privateKey\":{\"type\":\"string\",\"title\":\"服务器私钥\",\"format\":\"private-key-pem\",\"writeOnly\":true,\"maxLength\":6144},"
        "\"accounts\":{\"type\":\"array\",\"title\":\"设备账号\",\"format\":\"broker-accounts\",\"items\":{\"type\":\"object\",\"required\":[\"username\",\"clientPrefix\"],\"properties\":{"
        "\"username\":{\"type\":\"string\",\"maxLength\":128},\"password\":{\"type\":\"string\",\"writeOnly\":true,\"maxLength\":256},\"clientPrefix\":{\"type\":\"string\",\"maxLength\":128},"
        "\"publishPrefix\":{\"type\":\"string\",\"maxLength\":256},\"subscribePrefix\":{\"type\":\"string\",\"maxLength\":256},\"allTopics\":{\"type\":\"boolean\"}}}}}}");
    cJSON *properties=cJSON_GetObjectItemCaseSensitive(schema,"properties");
    cJSON_AddItemToObject(cJSON_GetObjectItemCaseSensitive(properties,"certificate"),"visibleWhen",cJSON_Parse("{\"key\":\"transportSecurity\",\"values\":[\"tls\"]}"));
    cJSON_AddBoolToObject(cJSON_GetObjectItemCaseSensitive(properties,"certificate"),"requiredWhenVisible",1);
    cJSON_AddItemToObject(cJSON_GetObjectItemCaseSensitive(properties,"privateKey"),"visibleWhen",cJSON_Parse("{\"key\":\"transportSecurity\",\"values\":[\"tls\"]}"));
    cJSON_AddBoolToObject(cJSON_GetObjectItemCaseSensitive(properties,"privateKey"),"requiredWhenVisible",1);
    cJSON_AddBoolToObject(cJSON_GetObjectItemCaseSensitive(properties,"port"),"mqttPort",1);
    return schema;
}
static uint64_t authenticate(void *owner,pc_span client,pc_span user,pc_span password)
{
    plugin_broker *b=owner;uint8_t digest[32];if(!pc_hmac_sha256((pc_span){b->pepper,32},&password,1,digest)) return 0;
    uint64_t result=0;
    for(unsigned i=0;i<b->account_count;i++) {
        account *a=&b->accounts[i];int match=user.size==strlen(a->user)&&pc_equal(user.data,a->user,user.size);
        int secret=pc_equal(digest,a->digest,sizeof(digest));if(match&&secret&&prefix(client,a->client)) result=i+1;
    }
    pc_wipe(digest,sizeof(digest));return result;
}
static int authorize(void *owner,uint64_t id,pc_span name,enum pc_broker_permission op)
{
    plugin_broker *b=owner;if(!id||id>b->account_count) return 0;account *a=&b->accounts[id-1];
    return a->all||prefix(name,op==PC_BROKER_PUBLISH?a->publish:a->receive);
}
static int send_plain(void *owner,uint64_t id,pc_span data) { return tls_listener_write(((plugin_broker *)owner)->listener,id,data); }
static void close_peer(void *owner,uint64_t id) { tls_listener_close(((plugin_broker *)owner)->listener,id); }
static int input(void *owner,uint64_t id,pc_span data)
{
    plugin_broker *b=owner;if(!pc_broker_input(b->broker,id,data)) return 0;
    int pause=pc_broker_pause_read(b->broker,id);b->paused[(id&65535)-1]=pause?id:0;
    return tls_listener_pause_read(b->listener,id,pause);
}
static void connection_event(void *owner,uint64_t id,int open,const char *reason)
{
    plugin_broker *b=owner;(void)reason;
    if(open) { if(!pc_broker_open(b->broker,id,(uint64_t)gw_now_ms())) tls_listener_close(b->listener,id); }
    else { if(b->paused[(id&65535)-1]==id) b->paused[(id&65535)-1]=0;pc_broker_closed(b->broker,id); }
}
static void *domain(void *owner)
{
    plugin_broker *b=owner;char error[160]={0};
    int leased=!atomic_flag_test_and_set(&active_domain);
    if(!leased) snprintf(error,sizeof(error),"已有 MQTT Broker 服务运行，请先停止该服务");
    struct rlimit fds;rlim_t required=(rlim_t)b->tls_config.max_connections+256;
    if(leased&&(getrlimit(RLIMIT_NOFILE,&fds)||(fds.rlim_cur<required&&
        (fds.rlim_max<required||(fds.rlim_cur=required,setrlimit(RLIMIT_NOFILE,&fds))))))
        snprintf(error,sizeof(error),"进程可用文件描述符不足，请降低连接上限");
    if(!*error) {
        b->broker=pc_broker_new(&b->broker_config);
        if(b->broker) b->listener=tls_listener_new(&b->tls_config,error,sizeof(error));
        if(!b->broker) snprintf(error,sizeof(error),"Broker 内存或资源初始化失败");
    }
    pthread_mutex_lock(&b->lock);b->snapshot.state=b->listener?1:3;snprintf(b->snapshot.error,sizeof(b->snapshot.error),"%s",error);pthread_mutex_unlock(&b->lock);
    enum { BUDGET=128 };
    unsigned wait_ms=25;
    while(b->listener&&!atomic_load(&b->stop)) {
        int events=tls_listener_poll(b->listener,wait_ms,BUDGET);
        if(events<0||pc_broker_step(b->broker,(uint64_t)gw_now_ms(),BUDGET)<0) {
            snprintf(error,sizeof(error),"Broker 事件循环失败");break;
        }
        for(unsigned i=0;i<b->tls_config.max_connections;i++) if(b->paused[i]&&!pc_broker_pause_read(b->broker,b->paused[i])) {
            (void)tls_listener_pause_read(b->listener,b->paused[i],0);b->paused[i]=0;
        }
        pc_broker_stats stats=pc_broker_snapshot(b->broker);
        /* epoll wakes on traffic. Keep the original timeout cadence when
         * checking all peers for expiry takes more than one step. */
        wait_ms=events||pc_broker_has_work(b->broker)?0:(stats.connections>BUDGET?5:25);
        pthread_mutex_lock(&b->lock);b->snapshot.broker=stats;b->snapshot.tls=tls_listener_snapshot(b->listener);pthread_mutex_unlock(&b->lock);
    }
    tls_listener_free(b->listener);b->listener=NULL;pc_broker_free(b->broker);b->broker=NULL;
    if(leased) atomic_flag_clear(&active_domain);
    pthread_mutex_lock(&b->lock);b->snapshot.state=error[0]?3:2;snprintf(b->snapshot.error,sizeof(b->snapshot.error),"%s",error);pthread_mutex_unlock(&b->lock);return NULL;
}
plugin_broker *plugin_broker_new(const cJSON *cfg,plugin_native_io io,void *owner,int trial)
{
    plugin_broker *b=calloc(1,sizeof(*b));if(!b) return NULL;b->io=io;b->owner=owner;b->trial=trial;
    pthread_mutex_init(&b->lock,NULL);atomic_init(&b->stop,0);
    if(!entropy(NULL,b->pepper,sizeof(b->pepper))||(encrypted(cfg)&&!load_identity(b,cfg))) { plugin_broker_free(b);return NULL; }
    b->tls_config.plaintext_mode=!encrypted(cfg);
    snprintf(b->address,sizeof(b->address),"%s",text(cfg,"listenAddress"));unsigned max=(unsigned)get(cfg,"maxConnections")->valuedouble;
    b->paused=calloc(max,sizeof(*b->paused));if(!b->paused) { plugin_broker_free(b);return NULL; }
    b->broker_config=(pc_broker_config){.connections=max,.sessions=2*max,.subscriptions=max*8>32768?32768:max*8,.subscriptions_per_session=32,
        .queued_per_session=64,.inflight_per_session=16,.retained=256,.queued_bytes_per_session=262144,.memory_budget=BROKER_MEMORY,
        .connect_timeout_ms=10000,.blocked_timeout_ms=5000,.authenticate=authenticate,.authorize=authorize,.send=send_plain,.close=close_peer,.owner=b};
    b->tls_config.host=b->address;b->tls_config.port=(unsigned)get(cfg,"port")->valuedouble;b->tls_config.max_connections=max;
    b->tls_config.max_handshakes=16;b->tls_config.handshakes_per_second=32;b->tls_config.handshake_timeout_ms=30000;
    /* MQTT keepalive is enforced by the Broker; zero disables it. */
    b->tls_config.idle_timeout_ms=UINT32_MAX;b->tls_config.memory_budget=(size_t)max*196608u+1048576u;
    b->tls_config.plaintext=input;b->tls_config.event=connection_event;b->tls_config.owner=b;
    const cJSON *entry;cJSON_ArrayForEach(entry,get(cfg,"accounts")) {
        account *a=&b->accounts[b->account_count++];snprintf(a->user,sizeof(a->user),"%s",text(entry,"username"));snprintf(a->client,sizeof(a->client),"%s",text(entry,"clientPrefix"));
        snprintf(a->publish,sizeof(a->publish),"%s",text(entry,"publishPrefix"));snprintf(a->receive,sizeof(a->receive),"%s",text(entry,"subscribePrefix"));a->all=cJSON_IsTrue(get(entry,"allTopics"));
        pc_span password=span(text(entry,"password"));if(!pc_hmac_sha256((pc_span){b->pepper,32},&password,1,a->digest)) { plugin_broker_free(b);return NULL; }
    }
    return b;
}
static cJSON *status(plugin_broker *b,int *captured_state,char *captured_error)
{
    pthread_mutex_lock(&b->lock);pc_broker_stats s=b->snapshot.broker;tls_listener_stats t=b->snapshot.tls;int state=b->snapshot.state;
    char error[160];snprintf(error,sizeof(error),"%s",b->snapshot.error);pthread_mutex_unlock(&b->lock);
    if(captured_state) *captured_state=state;
    if(captured_error) memcpy(captured_error,error,sizeof(error));
    cJSON *o=cJSON_CreateObject();cJSON_AddStringToObject(o,"protocol","mqtt-broker");cJSON_AddStringToObject(o,"state",b->trial?"configuration_verified":state==1?"listening":state==2?"stopped":state==3?"failed":"starting");
    cJSON_AddBoolToObject(o,"ok",b->trial||state==1);cJSON_AddBoolToObject(o,"tlsRequired",!b->tls_config.plaintext_mode);cJSON_AddBoolToObject(o,"processPersistent",0);
    cJSON_AddStringToObject(o,"transportSecurity",b->tls_config.plaintext_mode?"none":"tls");
    cJSON_AddStringToObject(o,"listenAddress",b->address);cJSON_AddNumberToObject(o,"port",b->tls_config.port);
    cJSON_AddNumberToObject(o,"maxConnections",b->tls_config.max_connections);cJSON_AddNumberToObject(o,"connections",s.connections);
    cJSON_AddNumberToObject(o,"sessions",s.sessions);cJSON_AddNumberToObject(o,"subscriptions",s.subscriptions);cJSON_AddNumberToObject(o,"retained",s.retained);
    cJSON_AddNumberToObject(o,"queued",s.queued);cJSON_AddNumberToObject(o,"published",(double)s.published);cJSON_AddNumberToObject(o,"delivered",(double)s.delivered);
    cJSON_AddNumberToObject(o,"authRefused",(double)s.auth_refused);cJSON_AddNumberToObject(o,"denied",(double)s.denied);cJSON_AddNumberToObject(o,"blocked",(double)s.blocked);cJSON_AddNumberToObject(o,"willDropped",(double)s.will_dropped);
    cJSON_AddNumberToObject(o,"memoryBytes",(double)s.memory_bytes);cJSON_AddNumberToObject(o,"memoryPeakBytes",(double)s.peak_bytes);
    cJSON_AddNumberToObject(o,"handshakes",t.handshakes);cJSON_AddNumberToObject(o,"tlsFailures",(double)t.failed);cJSON_AddNumberToObject(o,"timestamp",(double)time(NULL));
    if(*error) cJSON_AddStringToObject(o,"error",error);
    return o;
}
void plugin_broker_event(plugin_broker *b,int event)
{
    if(!b||event!=4) return;
    if(b->trial) { b->io.report(b->owner,status(b,NULL,NULL),1);return; }
    if(!b->started) {
        if(pthread_create(&b->thread,NULL,domain,b)) { b->io.status(b->owner,"Broker 线程创建失败");if(b->io.failed) b->io.failed(b->owner,"Broker 线程创建失败");else b->io.finished(b->owner);return; }
        b->started=1;
    }
    int state;char error[160];cJSON *data=status(b,&state,error);
    b->io.status(b->owner,error);b->io.report(b->owner,data,0);
    if(state>=2) {
        if(!b->joined) { pthread_join(b->thread,NULL);b->joined=1; }
        if(!b->finished) { b->finished=1;if(state==3&&b->io.failed) b->io.failed(b->owner,error);else b->io.finished(b->owner); }
    }
    else b->io.timer(b->owner,250);
}
int plugin_broker_stop(plugin_broker *b)
{ if(!b||!b->started) return 0;atomic_store(&b->stop,1);b->io.timer(b->owner,1);return 1; }
int plugin_broker_call(plugin_broker *b,const char *tool,cJSON **out)
{ if(!b||strcmp(tool,"read_status")) return 404;*out=status(b,NULL,NULL);return 0; }
void plugin_broker_free(plugin_broker *b)
{
    if(!b) return;
    atomic_store(&b->stop,1);
    if(b->started&&!b->joined) pthread_join(b->thread,NULL);
    identity_free(b);free(b->paused);pthread_mutex_destroy(&b->lock);pc_wipe(b,sizeof(*b));free(b);
}
