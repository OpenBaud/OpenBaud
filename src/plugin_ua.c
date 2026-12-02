/* One event owner for sockets/JSON/cache; exclusive UA state moves through the
 * existing bounded work queue. Workers own no socket or gateway instance. */
#include "plugin_ua.h"
#include "modbus_listener.h"
#include "protocol/proto_ua_client.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <sys/epoll.h>
#include <sys/random.h>
#include <netinet/tcp.h>
#include <unistd.h>

#define UA_PEERS 32u
#define UA_TRUST 8u
#define UA_RX_FRAMES 32u
typedef struct { uint8_t der[UA_CERT_MAX];size_t size;char uri[256];int write; } trusted;
typedef struct { char instance[65],key[49],unit[33];uint64_t max_age; } binding;
typedef struct {
    atomic_uint refs;int server;enum ua_policy policy;enum ua_security_mode mode;unsigned max_connections,interval,timeout,port;int subscribe;
    char endpoint[256],host[16],listen[16],application_uri[256],namespace_uri[256];uint8_t ip[4];
    pc_rsa_private *key;uint8_t certificate[UA_CERT_MAX];size_t certificate_size;
    trusted peers[UA_TRUST];size_t peer_count;
    ua_server_point server_points[32];ua_client_point client_points[32];binding bindings[32];size_t count;
    modbus_cidr allowed[16];size_t allowed_count;
} ua_config;
typedef struct ua_job {
    ua_config *cfg;unsigned trusted_index;ua_server *server;ua_client *client;
    uint8_t frame[UA_CHUNK_MAX],hello[512];size_t frame_size,hello_size;
    uint8_t output[UA_OUTPUT_MAX];size_t output_size;
    uint64_t now,epoch,received_at;int initialize,ok,finished;
    ua_sample snapshot[32];unsigned write_points[32];double write_values[32];size_t write_count;uint64_t write_id;
    int browse_requested,browse_next;char browse_node[224];uint64_t browse_id;
    int write_reply;pc_device_write reply;
} ua_job;
typedef struct {
    int fd,connecting,busy,ready,write_output,closing;uint64_t generation,created,packet_at,output_at,tick_at;
    uint8_t input[UA_CHUNK_MAX],output[UA_OUTPUT_MAX],hello[512];size_t used,framed,length,offset,hello_size;
    uint64_t received_at[UA_RX_FRAMES];unsigned receive_head,receive_count;
    ua_job *state;
    uint64_t source_write;int write_reply;pc_device_write reply;
} ua_peer;
struct plugin_ua {
    ua_config *cfg;plugin_native_io io;void *owner;int epoll,listen,started,stopped,trial;
    ua_peer *peers[UA_PEERS];uint64_t generations[UA_PEERS];
    unsigned node_indices[32];ua_sample values[32];ua_write_status write;unsigned write_points[32];double write_values[32];size_t write_count;uint64_t next_write;
    ua_browse_result browse;int browse_requested,browse_next;char browse_node[224];uint64_t next_browse;
    int command_sent,client_ready;uint64_t reconnect_at,reported_at,reported_rx,reported_tx;unsigned failures,jobs,cursor,schedule_cursor;
    int write_remote;
    uint64_t accepted,closed,refused,rx,tx,errors,handshake_window;unsigned handshake_count;
    char error[192];
};
static unsigned reserved_connections;
static const cJSON *get(const cJSON *o,const char *k) { return cJSON_GetObjectItemCaseSensitive(o,k); }
static const char *text(const cJSON *o,const char *k) { const cJSON *v=get(o,k);return cJSON_IsString(v)?v->valuestring:""; }
static double number(const cJSON *o,const char *k,double d) { const cJSON *v=get(o,k);return cJSON_IsNumber(v)?v->valuedouble:d; }
static int integer(const cJSON *o,const char *k,int lo,int hi) { double v=number(o,k,NAN);return isfinite(v)&&floor(v)==v&&v>=lo&&v<=hi; }
static int fail(char *e,size_t n,const char *s) { if(e&&n) snprintf(e,n,"%s",s);return 0; }
static pc_span span(const char *s) { return (pc_span){(const uint8_t *)s,strlen(s)}; }
static int entropy(void *unused,uint8_t *p,size_t n)
{ (void)unused;while(n) { ssize_t got=getrandom(p,n,GRND_NONBLOCK);if(got<0&&errno==EINTR) continue;if(got<=0) return 0;p+=got;n-=(size_t)got; }return 1; }
static void config_release(ua_config *c)
{ if(c&&atomic_fetch_sub(&c->refs,1)==1) { pc_rsa_private_free(c->key);pc_wipe(c,sizeof(*c));free(c); } }
static void config_retain(ua_config *c) { (void)atomic_fetch_add(&c->refs,1); }
static unsigned type_id(const char *s)
{ const char *names[]={"","bool","int8","uint8","int16","uint16","int32","uint32","int64","uint64","float32","float64"};for(unsigned i=1;i<=11;i++) if(!strcmp(s,names[i])) return i;return 0; }
static const char *type_name(unsigned id)
{ static const char *n[]={"invalid","bool","int8","uint8","int16","uint16","int32","uint32","int64","uint64","float32","float64"};return id<=11?n[id]:n[0]; }
static int endpoint_url(const char *url,char host[16],unsigned *port)
{
    if(!url||strlen(url)>255||strncmp(url,"opc.tcp://",10)) return 0;
    const char *p=url+10,*colon=strchr(p,':');if(!colon||colon-p<1||colon-p>15) return 0;
    memcpy(host,p,(size_t)(colon-p));host[colon-p]=0;struct in_addr address;if(inet_pton(AF_INET,host,&address)!=1||!address.s_addr) return 0;
    p=colon+1;if(*p<'0'||*p>'9') return 0;char *end;unsigned long n=strtoul(p,&end,10);
    if(n<1||n>65535||(*end&&*end!='/')) return 0;
    for(p=end;*p;p++) if((unsigned char)*p<33||(unsigned char)*p>126||*p=='#'||*p=='?') return 0;
    *port=(unsigned)n;return 1;
}
static int pem_certificate(const char *pem,uint8_t *der,size_t *n,char uri[256])
{
    if(!pem||!*pem||strlen(pem)>6144) return 0;
    pc_span input=span(pem);size_t used=0;pc_certificate cert;
    if(!pc_certificate_pem(input,der,UA_CERT_MAX,n,&used)||!pc_certificate_parse((pc_span){der,*n},&cert,NULL,0)||cert.uri_count!=1||
       !cert.uris[0].size||cert.uris[0].size>255||memchr(cert.uris[0].data,0,cert.uris[0].size)) return 0;
    for(size_t i=used;i<input.size;i++) if(!isspace(input.data[i])) return 0;
    memcpy(uri,cert.uris[0].data,cert.uris[0].size);uri[cert.uris[0].size]=0;return 1;
}
static int client_points(const cJSON *d,ua_client_point *points,binding *bindings,char *error,size_t size)
{
    const cJSON *rows=get(d,"points");int count=cJSON_GetArraySize(rows);
    if(!cJSON_IsArray(rows)||count<1||count>32) return fail(error,size,"OPC UA Client 需要 1–32 个点位");
    for(int i=0;i<count;i++) {
        const cJSON *r=cJSON_GetArrayItem(rows,i);ua_client_point *p=points+i;memset(p,0,sizeof(*p));ua_node node;
        if(!pc_value_key(text(r,"key"))||!*text(r,"name")||strlen(text(r,"name"))>96||strlen(text(r,"unit"))>32||
           strlen(text(r,"nodeId"))>=sizeof(p->node)||!ua_node_parse(text(r,"nodeId"),&node)||!type_id(text(r,"type")))
            return fail(error,size,"请填写唯一点位标识、名称、数值类型和 NodeId，例如 ns=2;s=Temperature 或 ns=2;i=1001");
        snprintf(p->key,sizeof(p->key),"%s",text(r,"key"));snprintf(p->name,sizeof(p->name),"%s",text(r,"name"));snprintf(p->node,sizeof(p->node),"%s",text(r,"nodeId"));
        if(get(r,"arrayIndex")&&!integer(r,"arrayIndex",-1,4095)) return fail(error,size,"数组下标须为 -1（标量）或 0–4095");
        p->type=type_id(text(r,"type"));p->scale=number(r,"scale",1);p->offset=number(r,"offset",0);p->array_index=(int)number(r,"arrayIndex",-1);p->writable=cJSON_IsTrue(get(r,"writable"));
        if((get(r,"scale")&&!cJSON_IsNumber(get(r,"scale")))||(get(r,"offset")&&!cJSON_IsNumber(get(r,"offset")))||
           !isfinite(p->scale)||!isfinite(p->offset)||(p->writable&&!p->scale)||(get(r,"arrayIndex")&&!integer(r,"arrayIndex",-1,4095))||
           (get(r,"writable")&&!cJSON_IsBool(get(r,"writable")))||(p->array_index>=0&&p->writable)) return fail(error,size,"换算须为有限数值；可写点倍率不能为零，数组元素仅支持读取");
        for(int j=0;j<i;j++) if(!strcmp(p->key,points[j].key)) return fail(error,size,"点位标识不能重复");
        if(bindings) snprintf(bindings[i].unit,sizeof(bindings[i].unit),"%s",text(r,"unit"));
    }
    return count;
}
int plugin_ua_validate(const cJSON *d,char *error,size_t size)
{
    const char *protocol=text(d,"protocol");
    if(!strcmp(protocol,"opcua-client")) { ua_client_point p[32];return client_points(d,p,NULL,error,size)>0; }
    if(strcmp(protocol,"opcua-server")) return fail(error,size,"请选择 OPC UA Client 或 Server");
    if(get(d,"points")&&(!cJSON_IsArray(get(d,"points"))||cJSON_GetArraySize(get(d,"points")))) return fail(error,size,"Server 节点和数据来源请在服务配置中设置");
    return 1;
}
static int server_points(ua_config *c,const cJSON *cfg,char *error,size_t size)
{
    const cJSON *rows=get(cfg,"mappings");int count=cJSON_GetArraySize(rows);
    if(!cJSON_IsArray(rows)||count<1||count>32) return fail(error,size,"OPC UA Server 需要 1–32 个业务节点");
    for(int i=0;i<count;i++) {
        const cJSON *r=cJSON_GetArrayItem(rows,i);ua_server_point *p=c->server_points+i;binding *b=c->bindings+i;
        if(!pc_value_key(text(r,"key"))||!strcmp(text(r,"key"),"Gateway")||!*text(r,"name")||strlen(text(r,"name"))>96||strlen(text(r,"unit"))>32||!type_id(text(r,"type"))||
           !cJSON_IsBool(get(r,"writable"))||(strcmp(text(r,"source"),"local")&&strcmp(text(r,"source"),"instance"))) return fail(error,size,"节点需要唯一标识、名称、类型、数据来源及写入权限");
        snprintf(p->key,sizeof(p->key),"%s",text(r,"key"));snprintf(p->name,sizeof(p->name),"%s",text(r,"name"));snprintf(b->unit,sizeof(b->unit),"%s",text(r,"unit"));p->type=type_id(text(r,"type"));p->writable=cJSON_IsTrue(get(r,"writable"));p->external=!strcmp(text(r,"source"),"instance");
        if(p->external) {
            const char *id=text(r,"sourceInstance");size_t n=strlen(id);
            if(!n||n>64||strspn(id,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")!=n||!pc_value_key(text(r,"sourceKey"))||!integer(r,"maxAgeMs",100,3600000))
                return fail(error,size,"采集来源需要实例、点位标识和 100–3600000 毫秒有效期");
            snprintf(b->instance,sizeof(b->instance),"%s",id);snprintf(b->key,sizeof(b->key),"%s",text(r,"sourceKey"));b->max_age=(uint64_t)number(r,"maxAgeMs",0);
        } else {
            p->initial=number(r,"initial",NAN);if(!ua_number_valid(p->type,p->initial)) return fail(error,size,"节点初值须符合所选类型；64 位整数仅接受可精确表示的 ±(2^53−1) 范围");
        }
        for(int j=0;j<i;j++) if(!strcmp(p->key,c->server_points[j].key)) return fail(error,size,"节点标识不能重复");
    }
    return count;
}
static ua_secure_config security_config(ua_config *c,unsigned index)
{
    trusted *p=c->peers+index;
    return (ua_secure_config){.certificate={c->certificate,c->certificate_size},.peer_certificate={p->der,p->size},.private_key=c->key,
        .application_uri=c->application_uri,.peer_uri=p->uri,.peer_ip=c->server?NULL:c->ip,.peer_ip_size=c->server?0:4,
        .policy=c->policy,.server=c->server,.mode=c->mode,.random=entropy};
}
static ua_config *parse_config(const cJSON *d,const cJSON *cfg,char *error,size_t size)
{
    if(!plugin_ua_validate(d,error,size)||!cJSON_IsObject(cfg)) return NULL;
    ua_config *c=calloc(1,sizeof(*c));if(!c) return NULL;atomic_init(&c->refs,1);c->server=!strcmp(text(d,"protocol"),"opcua-server");
    const cJSON *mode=get(cfg,"securityMode");
    c->mode=!mode||!strcmp(text(cfg,"securityMode"),"SignAndEncrypt")?UA_SECURITY_SIGN_ENCRYPT:
        !strcmp(text(cfg,"securityMode"),"Sign")?UA_SECURITY_SIGN:!strcmp(text(cfg,"securityMode"),"None")?UA_SECURITY_NONE:0;
    c->policy=c->mode==UA_SECURITY_NONE&&(!get(cfg,"securityPolicy")||!strcmp(text(cfg,"securityPolicy"),"None"))?UA_NONE:
        !strcmp(text(cfg,"securityPolicy"),"Basic256Sha256")?UA_BASIC256:!strcmp(text(cfg,"securityPolicy"),"Aes256_Sha256_RsaPss")?UA_AES256_PSS:0;
    if(!c->mode||!c->policy||((c->mode==UA_SECURITY_NONE)!=(c->policy==UA_NONE))||!endpoint_url(text(cfg,"endpointUrl"),c->host,&c->port)) {
        fail(error,size,"请填写带 IPv4、端口的 opc.tcp:// 地址，并选择匹配的安全模式与策略");goto invalid;
    }
    strcpy(c->endpoint,text(cfg,"endpointUrl"));(void)inet_pton(AF_INET,c->host,c->ip);
    if(c->mode==UA_SECURITY_NONE) {
        const char *uri=text(cfg,"applicationUri");if(!*uri) uri=c->server?"urn:gateway-agent:opcua:server":"urn:gateway-agent:opcua:client";
        if(strlen(uri)>255||!strchr(uri,':')||strpbrk(uri," \t\r\n")||!ua_utf8(span(uri))||
           (get(cfg,"applicationUri")&&!cJSON_IsString(get(cfg,"applicationUri")))) { fail(error,size,"请填写有效的应用 URI，例如 urn:gateway-agent:opcua:server");goto invalid; }
        strcpy(c->application_uri,uri);
        if(get(cfg,"allowWrite")&&!cJSON_IsBool(get(cfg,"allowWrite"))) { fail(error,size,"请明确非加密连接的写入权限");goto invalid; }
        c->peers[0].write=cJSON_IsTrue(get(cfg,"allowWrite"));c->peer_count=1;
    } else if(!pem_certificate(text(cfg,"certificate"),c->certificate,&c->certificate_size,c->application_uri)||
       !(c->key=pc_rsa_private_pem(span(text(cfg,"privateKey"))))) { fail(error,size,"请导入 RSA 应用证书和未加密私钥；证书必须包含唯一 Application URI");goto invalid; }
    if(c->server) {
        struct in_addr address;
        if(inet_pton(AF_INET,text(cfg,"listenAddress"),&address)!=1||!integer(cfg,"maxConnections",1,32)||
           !*text(cfg,"namespaceUri")||strlen(text(cfg,"namespaceUri"))>255) { fail(error,size,"请检查监听 IPv4、1–32 个连接上限及业务命名空间 URI");goto invalid; }
        strcpy(c->listen,text(cfg,"listenAddress"));strcpy(c->namespace_uri,text(cfg,"namespaceUri"));c->max_connections=(unsigned)number(cfg,"maxConnections",0);
        const cJSON *allowed=get(cfg,"allowedClients"),*entry;if(!cJSON_IsArray(allowed)||cJSON_GetArraySize(allowed)<1||cJSON_GetArraySize(allowed)>16) { fail(error,size,"请设置允许访问的 IPv4 或 CIDR 范围");goto invalid; }
        cJSON_ArrayForEach(entry,allowed) { if(!cJSON_IsString(entry)||!modbus_listener_cidr(entry->valuestring,c->allowed+c->allowed_count)) { fail(error,size,"客户端范围须为 IPv4 或 CIDR");goto invalid; }c->allowed_count++; }
        if(c->mode!=UA_SECURITY_NONE) {
        const cJSON *peers=get(cfg,"trustedPeers");int peers_n=cJSON_GetArraySize(peers);
        if(!cJSON_IsArray(peers)||peers_n<1||peers_n>(int)UA_TRUST) { fail(error,size,"请导入 1–8 张受信任客户端应用证书");goto invalid; }
        for(int i=0;i<peers_n;i++) {
            const cJSON *p=cJSON_GetArrayItem(peers,i);trusted *t=c->peers+i;
            if(!pem_certificate(text(p,"certificate"),t->der,&t->size,t->uri)||!cJSON_IsBool(get(p,"allowWrite"))) { fail(error,size,"客户端证书须包含唯一 Application URI，并明确写入权限");goto invalid; }
            t->write=cJSON_IsTrue(get(p,"allowWrite"));for(int j=0;j<i;j++) if(t->size==c->peers[j].size&&pc_equal(t->der,c->peers[j].der,t->size)) { fail(error,size,"受信任证书不能重复");goto invalid; }c->peer_count++;
        }
        }
        int n=server_points(c,cfg,error,size);if(!n) goto invalid;c->count=(size_t)n;
    } else {
        if(!integer(cfg,"intervalMs",100,60000)||!integer(cfg,"timeoutMs",1000,60000)||!cJSON_IsBool(get(cfg,"subscribe"))||strlen(text(cfg,"namespaceUri"))>255) { fail(error,size,"请选择订阅或轮询，并设置 100–60000 毫秒更新周期和 1000–60000 毫秒响应超时");goto invalid; }
        c->interval=(unsigned)number(cfg,"intervalMs",0);c->timeout=(unsigned)number(cfg,"timeoutMs",0);c->subscribe=cJSON_IsTrue(get(cfg,"subscribe"));c->max_connections=1;strcpy(c->namespace_uri,text(cfg,"namespaceUri"));
        if(c->mode!=UA_SECURITY_NONE&&!pem_certificate(text(cfg,"peerCertificate"),c->peers[0].der,&c->peers[0].size,c->peers[0].uri)) { fail(error,size,"请导入受信任服务器应用证书，连接会核对证书、Application URI 和目标 IPv4");goto invalid; }
        c->peer_count=1;int n=client_points(d,c->client_points,c->bindings,error,size);if(!n) goto invalid;c->count=(size_t)n;
    }
    for(size_t i=0;i<c->peer_count;i++) {
        ua_secure_config sc=security_config(c,(unsigned)i);ua_secure *check=ua_secure_new(&sc,(int64_t)time(NULL),error,size);
        if(!check) goto invalid;
        ua_secure_free(check);
    }
    return c;
invalid:config_release(c);return NULL;
}
int plugin_ua_config(const cJSON *d,const cJSON *cfg,char *error,size_t size)
{ ua_config *c=parse_config(d,cfg,error,size);if(!c) return 0;config_release(c);return 1; }

cJSON *plugin_ua_schema(const char *protocol)
{
    int server=!strcmp(protocol,"opcua-server");
    cJSON *s=cJSON_Parse("{\"type\":\"object\",\"required\":[\"endpointUrl\"],\"properties\":{"
        "\"endpointUrl\":{\"type\":\"string\",\"title\":\"端点地址\",\"maxLength\":255,\"description\":\"例如 opc.tcp://192.168.0.159:4840/gateway；使用签名模式时，IPv4 地址需包含在对端证书中。\"},"
        "\"securityMode\":{\"type\":\"string\",\"title\":\"安全模式\",\"enum\":[\"SignAndEncrypt\",\"Sign\",\"None\"],\"enumNames\":[\"签名并加密\",\"仅签名\",\"无签名与加密\"],\"default\":\"None\"},"
        "\"securityPolicy\":{\"type\":\"string\",\"title\":\"安全策略\",\"enum\":[\"Aes256_Sha256_RsaPss\",\"Basic256Sha256\",\"None\"],\"default\":\"Aes256_Sha256_RsaPss\"},"
        "\"applicationUri\":{\"type\":\"string\",\"title\":\"应用 URI\",\"maxLength\":255},"
        "\"certificate\":{\"type\":\"string\",\"title\":\"本机应用证书\",\"format\":\"certificate-pem\",\"maxLength\":6144},"
        "\"privateKey\":{\"type\":\"string\",\"title\":\"本机应用私钥\",\"format\":\"private-key-pem\",\"writeOnly\":true,\"maxLength\":6144},"
        "\"namespaceUri\":{\"type\":\"string\",\"title\":\"业务命名空间 URI\",\"maxLength\":255}}}");
    cJSON *p=cJSON_GetObjectItemCaseSensitive(s,"properties"),*required=cJSON_GetObjectItemCaseSensitive(s,"required");
    cJSON_AddStringToObject(cJSON_GetObjectItemCaseSensitive(p,"securityPolicy"),"hiddenValue","None");
    cJSON_AddStringToObject(cJSON_GetObjectItemCaseSensitive(p,"applicationUri"),"default",server?"urn:gateway-agent:opcua:server":"urn:gateway-agent:opcua:client");
    cJSON_AddItemToObject(cJSON_GetObjectItemCaseSensitive(p,"applicationUri"),"visibleWhen",cJSON_Parse("{\"key\":\"securityMode\",\"values\":[\"None\"]}"));
    if(server) {
        cJSON_AddStringToObject(cJSON_GetObjectItemCaseSensitive(p,"namespaceUri"),"default","urn:gateway-agent:values");
        cJSON_AddItemToObject(p,"listenAddress",cJSON_Parse("{\"type\":\"string\",\"title\":\"监听 IPv4\",\"default\":\"127.0.0.1\",\"maxLength\":15}"));
        cJSON_AddItemToObject(p,"maxConnections",cJSON_Parse("{\"type\":\"integer\",\"title\":\"连接上限\",\"minimum\":1,\"maximum\":32,\"default\":8}"));
        cJSON_AddItemToObject(p,"allowedClients",cJSON_Parse("{\"type\":\"array\",\"title\":\"允许访问的客户端\",\"format\":\"cidr-list\",\"minItems\":1,\"maxItems\":16,\"items\":{\"type\":\"string\",\"maxLength\":18},\"default\":[\"127.0.0.1/32\"]}"));
        cJSON_AddItemToObject(p,"trustedPeers",cJSON_Parse("{\"type\":\"array\",\"title\":\"受信任客户端\",\"format\":\"ua-trust\",\"minItems\":1,\"maxItems\":8,\"items\":{\"type\":\"object\",\"required\":[\"certificate\",\"allowWrite\"],\"properties\":{\"certificate\":{\"type\":\"string\",\"maxLength\":6144},\"allowWrite\":{\"type\":\"boolean\",\"default\":false}}}}"));
        cJSON_AddItemToObject(p,"mappings",cJSON_Parse("{\"type\":\"array\",\"title\":\"业务节点\",\"format\":\"ua-mappings\",\"minItems\":1,\"maxItems\":32,\"items\":{\"type\":\"object\",\"required\":[\"key\",\"name\",\"type\",\"source\"],\"properties\":{\"key\":{\"type\":\"string\",\"maxLength\":48},\"name\":{\"type\":\"string\",\"maxLength\":96},\"type\":{\"type\":\"string\",\"enum\":[\"bool\",\"int8\",\"uint8\",\"int16\",\"uint16\",\"int32\",\"uint32\",\"int64\",\"uint64\",\"float32\",\"float64\"]},\"unit\":{\"type\":\"string\",\"maxLength\":32},\"source\":{\"type\":\"string\",\"enum\":[\"local\",\"instance\"]},\"initial\":{\"type\":\"number\"},\"writable\":{\"type\":\"boolean\",\"default\":false},\"sourceInstance\":{\"type\":\"string\",\"maxLength\":64},\"sourceKey\":{\"type\":\"string\",\"maxLength\":48},\"maxAgeMs\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":3600000}}}}"));
        cJSON_AddItemToObject(p,"allowWrite",cJSON_Parse("{\"type\":\"boolean\",\"title\":\"允许非加密连接写入节点\",\"default\":false,\"visibleWhen\":{\"key\":\"securityMode\",\"values\":[\"None\"]}}"));
        const char *keys[]={"listenAddress","maxConnections","allowedClients","mappings","namespaceUri"};for(size_t i=0;i<5;i++) cJSON_AddItemToArray(required,cJSON_CreateString(keys[i]));
    } else {
        cJSON_AddItemToObject(p,"peerCertificate",cJSON_Parse("{\"type\":\"string\",\"title\":\"受信任服务器应用证书\",\"format\":\"certificate-pem\",\"maxLength\":6144}"));
        cJSON_AddItemToObject(p,"intervalMs",cJSON_Parse("{\"type\":\"integer\",\"title\":\"更新周期（毫秒）\",\"minimum\":100,\"maximum\":60000,\"default\":1000}"));
        cJSON_AddItemToObject(p,"timeoutMs",cJSON_Parse("{\"type\":\"integer\",\"title\":\"响应超时（毫秒）\",\"minimum\":1000,\"maximum\":60000,\"default\":10000}"));
        cJSON_AddItemToObject(p,"subscribe",cJSON_Parse("{\"type\":\"boolean\",\"title\":\"使用数据变化订阅\",\"default\":true}"));
        const char *keys[]={"intervalMs","timeoutMs","subscribe"};for(size_t i=0;i<3;i++) cJSON_AddItemToArray(required,cJSON_CreateString(keys[i]));
    }
    const char *secured[]={"securityPolicy","certificate","privateKey",server?"trustedPeers":"peerCertificate"};
    for(unsigned i=0;i<4;i++) {
        cJSON *entry=cJSON_GetObjectItemCaseSensitive(p,secured[i]);
        cJSON_AddItemToObject(entry,"visibleWhen",cJSON_Parse("{\"key\":\"securityMode\",\"values\":[\"Sign\",\"SignAndEncrypt\"]}"));
        cJSON_AddBoolToObject(entry,"requiredWhenVisible",1);
    }
    return s;
}

static void job_free(void *value)
{
    ua_job *j=value;if(!j) return;
    ua_server_free(j->server);ua_client_free(j->client);config_release(j->cfg);pc_wipe(j,sizeof(*j));free(j);
}
static void execute_job(void *value)
{
    ua_job *j=value;ua_config *cfg=j->cfg;int initialized=j->initialize;j->ok=1;j->output_size=0;
    /* Queue time must not backdate new tokens or outgoing service timers.
     * Complete input keeps its independently captured receive timestamp. */
    struct timespec wall;
    if(clock_gettime(CLOCK_REALTIME,&wall)) { j->ok=0;return; }
    j->now=(uint64_t)gw_now_ms();j->epoch=(uint64_t)wall.tv_sec*1000+(uint64_t)wall.tv_nsec/1000000;
    if(initialized) {
        char error[160];ua_secure_config security=security_config(cfg,j->trusted_index);
        if(cfg->server) {
            ua_server_config c={.security=security,.endpoint_url=cfg->endpoint,.namespace_uri=cfg->namespace_uri,.points=cfg->server_points,.point_count=cfg->count,.allow_write=cfg->peers[j->trusted_index].write,.defer_writes=1};
            j->server=ua_server_new(&c,j->now,j->epoch,error,sizeof(error));
            if(!j->server||!ua_server_frame(j->server,(pc_span){j->hello,j->hello_size},j->now,j->epoch)) { j->ok=0;return; }
            (void)ua_server_output(j->server);
        } else {
            ua_client_config c={.security=security,.endpoint_url=cfg->endpoint,.namespace_uri=cfg->namespace_uri,.points=cfg->client_points,.point_count=cfg->count,
                .interval_ms=cfg->interval,.timeout_ms=cfg->timeout,.channel_lifetime_ms=600000,.subscribe=cfg->subscribe};
            j->client=ua_client_new(&c,j->now,j->epoch,error,sizeof(error));if(!j->client) { j->ok=0;return; }
        }
        j->initialize=0;
    }
    if(cfg->server) {
        ua_server_snapshot(j->server,j->snapshot,cfg->count);
        j->ok=j->write_reply?ua_server_complete_write(j->server,j->reply.code,j->reply.ua_codes,j->reply.ua_count,j->now,j->epoch):j->frame_size?ua_server_frame_received(j->server,(pc_span){j->frame,j->frame_size},j->received_at,j->now,j->epoch):ua_server_tick(j->server,j->now,j->epoch);
        j->write_reply=0;
        if(j->ok&&j->frame_size>=3&&!memcmp(j->frame,"CLO",3)) j->finished=1;
    } else if(!initialized) {
        j->ok=j->frame_size?ua_client_frame_received(j->client,(pc_span){j->frame,j->frame_size},j->received_at,j->now,j->epoch):ua_client_tick(j->client,j->now,j->epoch);
    }
    if(j->ok&&!cfg->server&&j->write_count) {
        j->ok=ua_client_queue_write(j->client,j->write_points,j->write_values,j->write_count,j->write_id,j->epoch);j->write_count=0;
    }
    if(j->ok&&!cfg->server&&j->browse_requested) {
        j->ok=ua_client_queue_browse(j->client,j->browse_node,j->browse_next,j->browse_id);j->browse_requested=0;
    }
    pc_span out=cfg->server?ua_server_output(j->server):ua_client_output(j->client);
    if(j->ok&&!cfg->server&&!out.size&&ua_client_state(j->client)==UA_READY) {
        j->ok=ua_client_tick(j->client,j->now,j->epoch);out=ua_client_output(j->client);
    }
    if(out.size>sizeof(j->output)) j->ok=0;
    else { if(out.size) memcpy(j->output,out.data,out.size);j->output_size=out.size; }
    j->frame_size=0;
}
static uint64_t peer_token(unsigned slot,uint64_t generation) { return generation<<16|(uint64_t)(slot+2); }
static void consume_input(ua_peer *p,size_t length)
{
    memmove(p->input,p->input+length,p->used-length);p->used-=length;p->framed-=length;
    p->receive_head=(p->receive_head+1)%UA_RX_FRAMES;p->receive_count--;
    if(p->used==p->framed) p->packet_at=0;
}
static int peer_events(plugin_ua *n,unsigned slot)
{
    ua_peer *p=n->peers[slot];struct epoll_event e={.data.u64=peer_token(slot,p->generation)};
    if(p->connecting||p->offset<p->length) e.events|=EPOLLOUT;
    /* Existing byte buffer plus bounded timestamps for pipelined chunks.
     * No socket or parser state is shared with an active worker. */
    if(!p->closing&&!p->connecting&&p->used<sizeof(p->input)&&p->receive_count<UA_RX_FRAMES) e.events|=EPOLLIN|EPOLLRDHUP;
    return epoll_ctl(n->epoll,EPOLL_CTL_MOD,p->fd,&e)==0;
}
static void client_lost(plugin_ua *n)
{
    n->client_ready=0;
    for(size_t i=0;i<n->cfg->count;i++) n->values[i].status=UINT32_C(0x80310000);
    if(n->write.result==UA_WRITE_PENDING||n->write.result==UA_WRITE_QUEUED) {
        n->write.result=n->command_sent?UA_WRITE_UNCERTAIN:UA_WRITE_NOT_SENT;n->write.at=gw_wall_ms();
    }
    n->write_count=0;
    n->browse_requested=0;if(n->browse.pending) { n->browse.pending=0;n->browse.status=UINT32_C(0x80860000);n->browse.has_more=0; }
    if(!n->error[0]) snprintf(n->error,sizeof(n->error),"OPC UA 连接已断开，正在退避重连；请检查端点和对端运行状态");
    unsigned shift=n->failures<5?n->failures:5;unsigned delay=1000u<<shift;if(delay>30000) delay=30000;
    n->failures++;n->reconnect_at=(uint64_t)gw_now_ms()+delay;
}
static void close_peer(plugin_ua *n,unsigned slot)
{
    ua_peer *p=n->peers[slot];if(!p) return;
    epoll_ctl(n->epoll,EPOLL_CTL_DEL,p->fd,NULL);close(p->fd);job_free(p->state);pc_wipe(p,sizeof(*p));free(p);n->peers[slot]=NULL;n->closed++;
    if(!n->cfg->server) client_lost(n);
}
static int flush_peer(plugin_ua *n,unsigned slot,uint64_t now)
{
    ua_peer *p=n->peers[slot];size_t budget=32768;
    while(p->offset<p->length&&budget) {
        size_t bytes=p->length-p->offset;if(bytes>budget) bytes=budget;
        ssize_t sent=send(p->fd,p->output+p->offset,bytes,MSG_NOSIGNAL);
        if(sent<0&&errno==EINTR) continue;
        if(sent<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) break;
        if(sent<=0) return 0;
        p->offset+=(size_t)sent;budget-=(size_t)sent;n->tx+=(uint64_t)sent;
        if(p->write_output) n->command_sent=1;
    }
    if(p->offset==p->length) { p->offset=p->length=0;p->output_at=0;p->write_output=0; }
    if(p->length&&now-p->output_at>=5000) return 0;
    return peer_events(n,slot);
}
static int reject_peer(plugin_ua *n,unsigned slot,uint64_t now)
{
    ua_peer *p=n->peers[slot];p->closing=1;p->length=p->offset=0;
    ua_writer w=ua_write(p->output,sizeof(p->output));ua_bytes(&w,"ERRF",4);ua_put32(&w,0);ua_put32(&w,UINT32_C(0x80130000));ua_cstring(&w,"UA message rejected");
    ua_writer length=ua_write(w.p+4,4);ua_put32(&length,(uint32_t)w.at);p->length=w.at;p->output_at=now;return flush_peer(n,slot,now);
}
static void snapshot_sources(plugin_ua *n,uint64_t epoch)
{
    for(size_t i=0;i<n->cfg->count;i++) {
        binding *b=n->cfg->bindings+i;if(!n->cfg->server_points[i].external) continue;
        pc_value value;int found=n->io.value_lookup&&n->io.value_lookup(n->owner,b->instance,b->key,b->max_age,&value);
        if(!found) n->values[i]=(ua_sample){.status=UINT32_C(0x80320000),.source_ms=epoch};
        else if(value.quality!=PC_VALUE_GOOD||!ua_number_valid(n->cfg->server_points[i].type,value.value))
            n->values[i]=(ua_sample){0,value.quality==PC_VALUE_STALE?UINT32_C(0x80310000):UINT32_C(0x80320000),value.timestamp_ms,value.observed_ms};
        else n->values[i]=(ua_sample){value.value,0,value.timestamp_ms,value.observed_ms};
    }
}
static int submit_peer(plugin_ua *n,unsigned slot,uint64_t now)
{
    ua_peer *p=n->peers[slot];if(!p||p->closing||p->busy||p->connecting||p->offset<p->length||n->jobs>=4) return 1;
    int length=ua_tcp_length(p->input,p->used);if(length<0) return 0;
    int complete_frame=p->receive_count!=0&&!p->source_write&&!p->write_reply;
    if(!complete_frame&&!p->write_reply&&now<p->tick_at) return 1;
    if(n->cfg->server&&!p->state&&!complete_frame) return 1;
    if(n->cfg->server&&!p->state&&!p->hello_size) {
        if(length<28||memcmp(p->input,"HELF",4)||(size_t)length>sizeof(p->hello)) return 0;
        ua_reader r=ua_read((pc_span){p->input+8,(size_t)length-8});uint32_t version=ua_u32(&r),receive=ua_u32(&r),send=ua_u32(&r),message=ua_u32(&r),chunks=ua_u32(&r);pc_span url=ua_string(&r);
        if(r.bad||r.at!=r.n||version||receive<8192||send<8192||(message&&message<8192)||(chunks&&chunks<1)||!ua_text_is(url,n->cfg->endpoint)) return 0;
        memcpy(p->hello,p->input,(size_t)length);p->hello_size=(size_t)length;consume_input(p,(size_t)length);
        ua_writer w=ua_write(p->output,sizeof(p->output));ua_bytes(&w,"ACKF",4);ua_put32(&w,28);ua_put32(&w,0);ua_put32(&w,8192);ua_put32(&w,8192);ua_put32(&w,65536);ua_put32(&w,16);p->length=w.at;p->output_at=now;return flush_peer(n,slot,now);
    }
    if(!p->state) {
        unsigned trust=0;
        if(n->cfg->server) {
            if(memcmp(p->input,"OPNF",4)||length<20) return 0;
            ua_reader r=ua_read((pc_span){p->input+12,(size_t)length-12});pc_span policy=ua_string(&r),cert=ua_string(&r);int found=0;
            if(r.bad||!ua_text_is(policy,ua_policy_uri(n->cfg->policy))) return reject_peer(n,slot,now);
            if(n->cfg->mode==UA_SECURITY_NONE) found=!cert.size;
            else for(size_t i=0;i<n->cfg->peer_count;i++) if(cert.size==n->cfg->peers[i].size&&pc_equal(cert.data,n->cfg->peers[i].der,cert.size)) { trust=(unsigned)i;found=1;break; }
            if(!found) { n->refused++;return reject_peer(n,slot,now); }
        }
        p->state=calloc(1,sizeof(*p->state));if(!p->state) return 0;config_retain(n->cfg);p->state->cfg=n->cfg;p->state->trusted_index=trust;p->state->initialize=1;
        if(n->cfg->server) { memcpy(p->state->hello,p->hello,p->hello_size);p->state->hello_size=p->hello_size; }
    }
    ua_job *j=p->state;j->now=now;j->epoch=gw_wall_ms();j->frame_size=complete_frame?(size_t)length:0;j->received_at=complete_frame?p->received_at[p->receive_head]:now;
    if(j->frame_size) memcpy(j->frame,p->input,j->frame_size);
    j->write_reply=p->write_reply;if(p->write_reply) j->reply=p->reply;
    if(n->cfg->server) { snapshot_sources(n,j->epoch);memcpy(j->snapshot,n->values,n->cfg->count*sizeof(*n->values)); }
    else if(n->write_count) {
        j->write_count=n->write_count;j->write_id=n->write.id;memcpy(j->write_points,n->write_points,j->write_count*sizeof(*j->write_points));memcpy(j->write_values,n->write_values,j->write_count*sizeof(*j->write_values));
    }
    if(!n->cfg->server&&n->browse_requested) { j->browse_requested=1;j->browse_next=n->browse_next;j->browse_id=n->browse.id;strcpy(j->browse_node,n->browse_node); }
    plugin_work_item *item=calloc(1,sizeof(*item));if(!item) return 0;
    item->kind=PLUGIN_WORK_UA;item->connection=peer_token(slot,p->generation);item->payload=j;item->execute=execute_job;item->destroy=job_free;
    if(!n->io.work(n->owner,item)) { item->payload=NULL;plugin_work_item_free(item);p->tick_at=now+20;return 1; }
    n->write_count=0;n->browse_requested=0;n->jobs++;p->busy=1;p->state=NULL;p->write_reply=0;p->tick_at=now+(n->cfg->server?50:20);
    if(complete_frame) consume_input(p,(size_t)length);
    return peer_events(n,slot)?2:0;
}
static int add_peer(plugin_ua *n,int fd,int connecting,uint64_t now)
{
    unsigned slot=0;while(slot<n->cfg->max_connections&&n->peers[slot]) slot++;
    if(slot==n->cfg->max_connections) { close(fd);return 0; }
    ua_peer *p=calloc(1,sizeof(*p));if(!p) { close(fd);return 0; }p->fd=fd;p->connecting=connecting;p->generation=++n->generations[slot];p->created=now;
    int one=1;setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&one,sizeof(one));struct epoll_event event={.events=EPOLLIN|EPOLLOUT|EPOLLRDHUP,.data.u64=peer_token(slot,p->generation)};
    if(epoll_ctl(n->epoll,EPOLL_CTL_ADD,fd,&event)) { close(fd);free(p);return 0; }n->peers[slot]=p;n->accepted++;return 1;
}
static void accept_peers(plugin_ua *n,uint64_t now)
{
    if(now-n->handshake_window>=1000) { n->handshake_window=now;n->handshake_count=0; }
    for(unsigned budget=0;budget<8;budget++) {
        struct sockaddr_in address;socklen_t size=sizeof(address);int fd=accept4(n->listen,(struct sockaddr *)&address,&size,SOCK_NONBLOCK|SOCK_CLOEXEC);
        if(fd<0) { if(errno==EINTR) { budget--;continue; }break; }
        int allow=0;uint32_t ip=ntohl(address.sin_addr.s_addr);
        for(size_t i=0;i<n->cfg->allowed_count;i++) if((ip&n->cfg->allowed[i].mask)==n->cfg->allowed[i].network) allow=1;
        if(!allow||n->handshake_count>=4) { n->refused++;close(fd);continue; }
        n->handshake_count++;if(!add_peer(n,fd,0,now)) n->refused++;
    }
}
static int start_listener(plugin_ua *n)
{
    n->listen=socket(AF_INET,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);if(n->listen<0) return 0;
    int one=1;setsockopt(n->listen,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons((uint16_t)n->cfg->port)};
    (void)inet_pton(AF_INET,n->cfg->listen,&address.sin_addr);
    if(bind(n->listen,(struct sockaddr *)&address,sizeof(address))||listen(n->listen,32)) return 0;
    struct epoll_event e={.events=EPOLLIN,.data.u64=1};return epoll_ctl(n->epoll,EPOLL_CTL_ADD,n->listen,&e)==0;
}
static void connect_client(plugin_ua *n,uint64_t now)
{
    int fd=socket(AF_INET,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);if(fd<0) { client_lost(n);return; }
    struct sockaddr_in address={.sin_family=AF_INET,.sin_port=htons((uint16_t)n->cfg->port)};memcpy(&address.sin_addr,n->cfg->ip,4);
    int result=connect(fd,(struct sockaddr *)&address,sizeof(address));if(result&&errno!=EINPROGRESS) { close(fd);client_lost(n);return; }
    if(!add_peer(n,fd,result!=0,now)) client_lost(n);
}
static cJSON *status(plugin_ua *n)
{
    int server=n->cfg->server;unsigned connections=0,active=0;for(unsigned i=0;i<UA_PEERS;i++) if(n->peers[i]) { connections++;active+=(unsigned)n->peers[i]->ready; }
    cJSON *o=cJSON_CreateObject();cJSON_AddStringToObject(o,"protocol",server?"opcua-server":"opcua-client");
    int good=server?n->started&&!n->stopped&&!n->error[0]:n->client_ready&&!n->stopped;
    if(!(server&&n->trial)) for(size_t i=0;i<n->cfg->count;i++) if(n->values[i].status&UINT32_C(0xc0000000)) good=0;
    cJSON_AddBoolToObject(o,"ok",good);cJSON_AddStringToObject(o,"state",n->stopped?"stopped":server&&n->trial?"configuration_verified":server?n->started?"listening":"starting":n->client_ready?"connected":"reconnecting");
    cJSON_AddStringToObject(o,"securityMode",n->cfg->mode==UA_SECURITY_NONE?"None":n->cfg->mode==UA_SECURITY_SIGN?"Sign":"SignAndEncrypt");cJSON_AddStringToObject(o,"securityPolicy",ua_policy_uri(n->cfg->policy));cJSON_AddStringToObject(o,"endpointUrl",n->cfg->endpoint);
    cJSON_AddStringToObject(o,"applicationUri",n->cfg->application_uri);cJSON_AddNumberToObject(o,"connections",connections);cJSON_AddNumberToObject(o,"sessions",active);cJSON_AddNumberToObject(o,"maxConnections",n->cfg->max_connections);
    cJSON_AddNumberToObject(o,"rxBytes",(double)n->rx);cJSON_AddNumberToObject(o,"txBytes",(double)n->tx);cJSON_AddNumberToObject(o,"rejectedConnections",(double)n->refused);cJSON_AddNumberToObject(o,"errors",(double)n->errors);
    cJSON_AddNumberToObject(o,"timestamp",(double)time(NULL));if(n->error[0]) cJSON_AddStringToObject(o,"error",n->error);
    if(n->write.id) {
        const char *names[]={"none","queued","pending_response","server_acknowledged","server_rejected","uncertain","not_sent","partially_applied"};cJSON *w=cJSON_AddObjectToObject(o,"lastWrite");
        cJSON_AddNumberToObject(w,"requestId",(double)n->write.id);cJSON_AddStringToObject(w,"delivery",names[n->write.result]);cJSON_AddNumberToObject(w,"timestampMs",(double)n->write.at);cJSON_AddNumberToObject(w,"points",n->write.count);
        cJSON_AddStringToObject(w,"scope",n->write_remote?"source":n->cfg->server?"local":"device");
        cJSON *codes=cJSON_AddArrayToObject(w,"statusCodes");for(unsigned i=0;n->write.has_codes&&i<n->write.count;i++) cJSON_AddItemToArray(codes,cJSON_CreateNumber(n->write.codes[i]));
    }
    if(n->browse.id) {
        cJSON *b=cJSON_AddObjectToObject(o,"browse");cJSON_AddNumberToObject(b,"requestId",(double)n->browse.id);cJSON_AddBoolToObject(b,"pending",n->browse.pending!=0);
        cJSON_AddNumberToObject(b,"statusCode",n->browse.status);cJSON_AddBoolToObject(b,"hasMore",n->browse.has_more);cJSON *nodes=cJSON_AddArrayToObject(b,"nodes");
        for(size_t i=0;i<n->browse.count;i++) { const ua_browse_entry *e=n->browse.entries+i;cJSON *row=cJSON_CreateObject();cJSON_AddStringToObject(row,"nodeId",e->node_id);cJSON_AddStringToObject(row,"browseName",e->browse_name);cJSON_AddStringToObject(row,"displayName",e->display_name);cJSON_AddNumberToObject(row,"nodeClass",e->node_class);cJSON_AddItemToArray(nodes,row); }
    }
    uint64_t now=(uint64_t)gw_now_ms();
    cJSON *rows=cJSON_AddArrayToObject(o,"channels");
    for(size_t i=0;i<n->cfg->count;i++) {
        const ua_client_point *cp=n->cfg->client_points+i;const ua_server_point *sp=n->cfg->server_points+i;ua_sample v=n->values[i];cJSON *r=cJSON_CreateObject();
        cJSON_AddStringToObject(r,"key",server?sp->key:cp->key);cJSON_AddStringToObject(r,"name",server?sp->name:cp->name);cJSON_AddStringToObject(r,"unit",n->cfg->bindings[i].unit);
        if(server) { char id[80];snprintf(id,sizeof(id),"ns=2;s=%s",sp->key);cJSON_AddStringToObject(r,"nodeId",id); }else cJSON_AddStringToObject(r,"nodeId",cp->node);
        cJSON_AddStringToObject(r,"type",type_name(server?sp->type:cp->type));cJSON_AddBoolToObject(r,"writable",server?sp->writable:cp->writable);
        const char *quality=v.status&UINT32_C(0x80000000)?"bad":v.status==UINT32_C(0x40920000)?"stale":v.status&UINT32_C(0x40000000)?"uncertain":"good";
        cJSON_AddStringToObject(r,"quality",quality);cJSON_AddStringToObject(r,"status",!strcmp(quality,"good")||!strcmp(quality,"uncertain")?"ok":"OPC UA 数据暂不可用");cJSON_AddNumberToObject(r,"statusCode",v.status);
        uint64_t age=(!server||sp->external)&&now>=v.observed_ms?now-v.observed_ms:0;
        cJSON_AddNumberToObject(r,"timestampMs",(double)v.source_ms);
        cJSON_AddNumberToObject(r,"observedMs",(double)v.observed_ms);cJSON_AddNumberToObject(r,"ageMs",(double)age);
        if(!strcmp(quality,"good")||!strcmp(quality,"uncertain")) cJSON_AddNumberToObject(r,"value",v.value);else cJSON_AddNullToObject(r,"value");cJSON_AddItemToArray(rows,r);
    }
    return o;
}
static void report(plugin_ua *n)
{
    if(n->io.report) n->io.report(n->owner,status(n),n->cfg->server?n->started:n->client_ready);
    else n->io.publish(n->owner,status(n));
    n->reported_at=(uint64_t)gw_now_ms();
}
plugin_ua *plugin_ua_new(const cJSON *d,const cJSON *cfg,plugin_native_io io,void *owner,int trial)
{
    char error[192];ua_config *c=parse_config(d,cfg,error,sizeof(error));if(!c||!io.work) { config_release(c);return NULL; }
    if(reserved_connections+c->max_connections>128) { config_release(c);return NULL; }
    plugin_ua *n=calloc(1,sizeof(*n));if(!n) { config_release(c);return NULL; }n->cfg=c;n->io=io;n->owner=owner;n->trial=trial;n->epoll=n->listen=-1;
    n->epoll=epoll_create1(EPOLL_CLOEXEC);if(n->epoll<0) { config_release(c);free(n);return NULL; }reserved_connections+=c->max_connections;
    uint64_t epoch=gw_wall_ms(),now=(uint64_t)gw_now_ms();
    for(size_t i=0;i<c->count;i++) { n->values[i]=(ua_sample){c->server_points[i].initial,c->server&&!c->server_points[i].external?0:UINT32_C(0x80320000),epoch,now};if(trial&&!c->server) c->client_points[i].writable=0; }
    return n;
}
static void observe_client(plugin_ua *n,ua_client *client)
{
    const ua_client_observation *samples;
    size_t count=ua_client_take_observations(client,&samples);
    if(n->trial||!n->io.observe) return;
    while(count) {
        plugin_observation rows[32];size_t batch=count<32?count:32;
        for(size_t i=0;i<batch;i++) {
            const ua_client_observation *sample=&samples[i];uint32_t status=sample->status;
            enum pc_value_quality quality=status&UINT32_C(0x80000000)?PC_VALUE_BAD:
                status==UINT32_C(0x40920000)?PC_VALUE_STALE:status&UINT32_C(0x40000000)?PC_VALUE_UNCERTAIN:PC_VALUE_GOOD;
            rows[i]=(plugin_observation){.key=n->cfg->client_points[sample->point].key,
                .has_value=quality==PC_VALUE_GOOD||quality==PC_VALUE_UNCERTAIN,.value=sample->value,
                .quality=quality,.mono_ms=sample->mono_ms,.has_source=sample->has_source,
                .source_ms=sample->source_ms,.notification=sample->notification};
        }
        n->io.observe(n->owner,rows,batch);
        samples+=batch;count-=batch;
    }
}
void plugin_ua_complete(plugin_ua *n,plugin_work_item *item)
{
    if(!n||!item||item->kind!=PLUGIN_WORK_UA) return;
    if(n->jobs) n->jobs--;
    unsigned slot=(unsigned)(item->connection&65535)-2;if(slot>=UA_PEERS) return;
    ua_peer *p=n->peers[slot];if(!p||!p->busy||p->generation!=(item->connection>>16)) return;
    ua_job *j=item->payload;if(!j) return;p->busy=0;p->state=j;item->payload=NULL;uint64_t now=(uint64_t)gw_now_ms();
    if(j->finished) { close_peer(n,slot);report(n);return; }
    if(!j->ok) {
        if(!n->cfg->server) snprintf(n->error,sizeof(n->error),"OPC UA 安全通道或服务失败（0x%08X），请核对证书、URI、节点及对端设置",ua_client_error(j->client));
        n->errors++;if(!n->cfg->server||!reject_peer(n,slot,now)) close_peer(n,slot);report(n);return;
    }
    if(n->cfg->server) {
        p->ready=ua_server_active(j->server);ua_sample values[32];uint32_t writes=ua_server_writes(j->server,values);
        for(size_t i=0;i<n->cfg->count;i++) if(writes&(UINT32_C(1)<<i)) n->values[i]=values[i];
        if(writes) n->reported_at=0;
        unsigned indices[32];double numbers[32];size_t count=ua_server_take_write(j->server,indices,numbers);
        if(count) {
            pc_device_value request[32];for(size_t i=0;i<count;i++){binding *b=n->cfg->bindings+indices[i];request[i]=(pc_device_value){b->instance,b->key,numbers[i],n->cfg->server_points[indices[i]].type==10};}
            int code=n->io.write_begin?n->io.write_begin(n->owner,request,count,&p->source_write):10;
            if(code){p->write_reply=1;p->reply=(pc_device_write){.code=code==2?UINT32_C(0x803b0000):code==3?UINT32_C(0x80740000):code==6?UINT32_C(0x80040000):UINT32_C(0x80050000)};}
            else{n->write=(ua_write_status){.id=p->source_write,.result=UA_WRITE_QUEUED,.at=gw_wall_ms(),.count=(unsigned)count};n->write_remote=1;n->reported_at=0;}
        }
    } else {
        observe_client(n,j->client);
        p->ready=ua_client_state(j->client)==UA_READY;
        if(p->ready && !n->client_ready)
            for(unsigned i=0;i<n->cfg->count;i++) n->node_indices[i]=ua_client_node_index(j->client,i);
        n->client_ready=p->ready;
        memcpy(n->values,ua_client_values(j->client),n->cfg->count*sizeof(*n->values));ua_write_status write=ua_client_last_write(j->client);
        if(write.id&&(!n->write.id||write.id==n->write.id)) { n->write=write;n->reported_at=0; }
        const ua_browse_result *browse=ua_client_browse_result(j->client);if(browse&&browse->id&&(!n->browse.id||browse->id==n->browse.id)) n->browse=*browse;
        if(p->ready) { n->error[0]=0;n->failures=0; }
    }
    if(j->output_size) { memcpy(p->output,j->output,j->output_size);p->length=j->output_size;p->offset=0;p->output_at=now;p->write_output=!n->cfg->server&&n->write.result==UA_WRITE_PENDING; }
    /* A completion must return its slot to the round-robin scheduler. An
     * immediate resubmit lets busy peers retain all four slots indefinitely. */
    if(!flush_peer(n,slot,now)) close_peer(n,slot);
    if(!n->reported_at||now-n->reported_at>=250||n->trial) report(n);
    n->io.timer(n->owner,10);
}
void plugin_ua_event(plugin_ua *n,int event)
{
    (void)event;if(!n||n->stopped) return;uint64_t now=(uint64_t)gw_now_ms();
    if(!n->started) {
        n->started=1;
        if(n->cfg->server&&n->trial) { report(n);n->io.finished(n->owner);return; }
        if(n->cfg->server&&!start_listener(n)) { snprintf(n->error,sizeof(n->error),"OPC UA 监听失败：%s",strerror(errno));n->io.failed(n->owner,n->error);return; }
    }
    if(!n->cfg->server&&!n->peers[0]&&now>=n->reconnect_at) connect_client(n,now);
    struct epoll_event events[16];int count=epoll_wait(n->epoll,events,16,0);
    for(int i=0;i<count;i++) {
        uint64_t token=events[i].data.u64;if(token==1) { accept_peers(n,now);continue; }
        unsigned slot=(unsigned)(token&65535)-2;if(slot>=UA_PEERS) continue;ua_peer *p=n->peers[slot];if(!p||p->generation!=(token>>16)) continue;
        if(events[i].events&(EPOLLERR|EPOLLHUP)) { close_peer(n,slot);continue; }
        if(p->connecting) {
            int error=0;socklen_t size=sizeof(error);if(getsockopt(p->fd,SOL_SOCKET,SO_ERROR,&error,&size)||error) { close_peer(n,slot);continue; }p->connecting=0;
        }
        if(!flush_peer(n,slot,now)) { close_peer(n,slot);continue; }
        if(!p->closing&&(events[i].events&(EPOLLIN|EPOLLRDHUP))) {
            while(p->used<sizeof(p->input)&&p->receive_count<UA_RX_FRAMES) {
                size_t available=p->used-p->framed;
                int size=ua_tcp_length(p->input+p->framed,available);
                if(size<0) { close_peer(n,slot);break; }
                /* Finish one chunk at a time, then continue within the same
                 * fixed byte/metadata limits. Each gets its own final-byte
                 * timestamp even when a previous chunk is in a worker. */
                size_t wanted=available<8?8-available:(size_t)size-available;
                if(wanted>sizeof(p->input)-p->used) wanted=sizeof(p->input)-p->used;
                ssize_t received=recv(p->fd,p->input+p->used,wanted,0);
                if(received<0&&errno==EINTR) continue;
                if(received<0&&(errno==EAGAIN||errno==EWOULDBLOCK)) break;
                if(received<=0) { close_peer(n,slot);break; }
                uint64_t received_at=(uint64_t)gw_now_ms();
                if(available&&p->packet_at&&received_at-p->packet_at>=5000) { close_peer(n,slot);break; }
                if(!available) p->packet_at=received_at;
                p->used+=(size_t)received;n->rx+=(uint64_t)received;
                int complete=ua_tcp_length(p->input+p->framed,p->used-p->framed);
                if(complete<0) { close_peer(n,slot);break; }
                if(complete>0&&p->used-p->framed==(size_t)complete) {
                    unsigned tail=(p->receive_head+p->receive_count)%UA_RX_FRAMES;
                    p->received_at[tail]=received_at;p->receive_count++;p->framed+=(size_t)complete;p->packet_at=0;
                }
            }
        }
    }
    now=(uint64_t)gw_now_ms();unsigned budget=8;
    for(unsigned visited=0;visited<UA_PEERS&&budget;visited++) {
        unsigned i=n->cursor;n->cursor=(n->cursor+1)%UA_PEERS;
        ua_peer *p=n->peers[i];if(!p) continue;budget--;
        if(p->closing&&p->offset==p->length) { close_peer(n,i);continue; }
        /* Complete queued chunks have no assembly timer. packet_at belongs
         * only to an incomplete tail, including behind complete chunks. */
        if((!p->ready&&now-p->created>=30000)||(p->packet_at&&now-p->packet_at>=5000)||(p->output_at&&now-p->output_at>=5000)) { close_peer(n,i);continue; }
        if(!flush_peer(n,i,now)) { close_peer(n,i);continue; }
    }
    /* Timeout/output visits continue even while the crypto queue is full.
     * Admission has its own cursor and returns a completed peer's slot to
     * the next connection, including when only a few slots are populated. */
    budget=8;unsigned start=n->schedule_cursor;
    for(unsigned visited=0;visited<UA_PEERS&&budget&&n->jobs<4;visited++) {
        unsigned i=(start+visited)%UA_PEERS;ua_peer *p=n->peers[i];
        if(!p||p->closing||p->busy||p->connecting) continue;
        budget--;
        if((!p->ready&&now-p->created>=30000)||(p->packet_at&&now-p->packet_at>=5000)||(p->output_at&&now-p->output_at>=5000)) { close_peer(n,i);continue; }
        int submitted=submit_peer(n,i,now);
        if(!submitted) close_peer(n,i);
        else if(submitted==2) n->schedule_cursor=(i+1)%UA_PEERS;
    }
    if(n->io.traffic) n->io.traffic(n->owner,n->rx-n->reported_rx,n->tx-n->reported_tx);
    n->reported_rx=n->rx;n->reported_tx=n->tx;
    if(now-n->reported_at>=1000) { if(n->cfg->server) snapshot_sources(n,gw_wall_ms());report(n); }
    n->io.timer(n->owner,10);
}
int plugin_ua_fd(const plugin_ua *n) { return n&&!n->stopped?n->epoll:-1; }
int plugin_ua_stop(plugin_ua *n)
{ if(!n||n->stopped) return 0;n->stopped=1;for(unsigned i=0;i<UA_PEERS;i++) close_peer(n,i);report(n);return 0; }
void plugin_ua_free(plugin_ua *n)
{
    if(!n) return;
    for(unsigned i=0;i<UA_PEERS;i++) close_peer(n,i);
    if(n->listen>=0) close(n->listen);
    if(n->epoll>=0) close(n->epoll);
    reserved_connections-=n->cfg->max_connections;config_release(n->cfg);pc_wipe(n,sizeof(*n));free(n);
}
int plugin_ua_call(plugin_ua *n,const char *tool,const cJSON *args,cJSON **out)
{
    if(!strcmp(tool,"read_status")) { *out=status(n);return 200; }
    if(!strcmp(tool,"opcua_browse")&&!n->cfg->server) {
        int next=cJSON_IsTrue(get(args,"next"));const char *node=text(args,"nodeId");if(!*node) node="i=85";ua_node parsed;
        if(!ua_node_parse(node,&parsed)||strlen(node)>=sizeof(n->browse_node)) { *out=cJSON_Parse("{\"error\":\"请填写有效 NodeId\"}");return 400; }
        if(n->stopped||!n->client_ready||n->browse.pending||(next&&!n->browse.has_more)) { *out=cJSON_Parse("{\"error\":\"当前状态无法浏览节点\"}");return 409; }
        n->browse=(ua_browse_result){.id=++n->next_browse,.pending=1};n->browse_requested=1;n->browse_next=next;strcpy(n->browse_node,node);
        *out=cJSON_CreateObject();cJSON_AddBoolToObject(*out,"accepted",1);cJSON_AddNumberToObject(*out,"requestId",(double)n->browse.id);n->io.timer(n->owner,1);return 200;
    }
    if(strcmp(tool,n->cfg->server?"opcua_set_values":"opcua_write")) return 404;
    if(n->trial||n->stopped||(!n->cfg->server&&!n->client_ready)||n->write.result==UA_WRITE_PENDING||n->write.result==UA_WRITE_QUEUED) { *out=cJSON_Parse("{\"error\":\"当前状态无法接受写请求\"}");return 409; }
    const cJSON *rows=get(args,"values");int count=cJSON_GetArraySize(rows);unsigned indices[32];double values[32];uint32_t targets=0;
    if(!cJSON_IsArray(rows)||count<1||count>32) goto invalid;
    for(int i=0;i<count;i++) {
        const cJSON *r=cJSON_GetArrayItem(rows,i);int index=-1;const char *key=text(r,"key");double v=number(r,"value",NAN);
        for(size_t j=0;j<n->cfg->count;j++) if(!strcmp(key,n->cfg->server?n->cfg->server_points[j].key:n->cfg->client_points[j].key)) index=(int)j;
        if(index<0||!isfinite(v)) goto invalid;
        if(n->cfg->server) { ua_server_point *p=n->cfg->server_points+index;if(!p->writable||p->external||!ua_number_valid(p->type,v)) goto invalid; }
        else { ua_client_point *p=n->cfg->client_points+index;double raw=(v-p->offset)/p->scale;
            if(p->type<10)raw=pc_write_raw(v,p->scale,p->offset,cJSON_IsTrue(get(r,"_float32")));
            if(!p->writable||!ua_number_valid(p->type,raw)) goto invalid;
            if(cJSON_IsTrue(get(r,"_float32"))&&p->type<10)v=raw*p->scale+p->offset;
        }
        uint32_t bit=UINT32_C(1)<<(n->cfg->server?(unsigned)index:n->node_indices[index]);
        if(targets&bit) goto invalid;
        targets|=bit;
        indices[i]=(unsigned)index;values[i]=v;
    }
    n->write=(ua_write_status){.result=UA_WRITE_QUEUED,.id=++n->next_write,.at=gw_wall_ms(),.count=(unsigned)count};n->command_sent=0;n->write_remote=0;
    if(n->cfg->server) { uint64_t now=(uint64_t)gw_now_ms();for(int i=0;i<count;i++) n->values[indices[i]]=(ua_sample){values[i],0,n->write.at,now};n->write.result=UA_WRITE_ACKNOWLEDGED;n->write.has_codes=1; }
    else { n->write_count=(size_t)count;memcpy(n->write_points,indices,(size_t)count*sizeof(*indices));memcpy(n->write_values,values,(size_t)count*sizeof(*values)); }
    *out=cJSON_CreateObject();cJSON_AddBoolToObject(*out,"accepted",1);cJSON_AddNumberToObject(*out,"requestId",(double)n->write.id);report(n);n->io.timer(n->owner,1);return 200;
invalid:*out=cJSON_Parse("{\"error\":\"点位、写权限、数据类型、范围或换算无效；请求未发送\"}");return 400;
}
int plugin_ua_write_status(plugin_ua *n,uint64_t id,pc_device_write *out)
{
    if(!n||n->cfg->server||!id||n->write.id!=id)return 0;
    static const enum pc_delivery map[]={PC_DELIVERY_NONE,PC_DELIVERY_QUEUED,PC_DELIVERY_PENDING,PC_DELIVERY_ACKNOWLEDGED,PC_DELIVERY_REJECTED,PC_DELIVERY_UNCERTAIN,PC_DELIVERY_NOT_SENT,PC_DELIVERY_PARTIAL};
    *out=(pc_device_write){.id=id,.delivery=map[n->write.result]};
    if(n->write.has_codes) {
        out->ua_count=n->write.count;
        memcpy(out->ua_codes,n->write.codes,out->ua_count*sizeof(out->ua_codes[0]));
        for(unsigned i=0;i<out->ua_count;i++) {
            uint32_t code=out->ua_codes[i];
            if(code&UINT32_C(0x80000000)) { out->code=code;break; }
            if(code&UINT32_C(0x40000000)) out->code=code;
        }
    }
    return 1;
}
void plugin_ua_cancel_write(plugin_ua *n,uint64_t id)
{ if(n&&!n->cfg->server&&n->write.id==id&&(n->write.result==UA_WRITE_QUEUED||n->write.result==UA_WRITE_PENDING)){if(n->peers[0])close_peer(n,0);else client_lost(n);} }
void plugin_ua_write_complete(plugin_ua *n,uint64_t id,const pc_device_write *result)
{
    if(!n||!n->cfg->server||!result)return;
    /* A client may disconnect while the source is completing its write. */
    if(n->write_remote && n->write.id==id) {
        n->write.at=gw_wall_ms();
        switch(result->delivery) {
        case PC_DELIVERY_ACKNOWLEDGED: n->write.result=UA_WRITE_ACKNOWLEDGED;break;
        case PC_DELIVERY_PARTIAL: n->write.result=UA_WRITE_PARTIAL;break;
        case PC_DELIVERY_REJECTED: n->write.result=UA_WRITE_REJECTED;break;
        case PC_DELIVERY_NOT_SENT: n->write.result=UA_WRITE_NOT_SENT;break;
        default: n->write.result=UA_WRITE_UNCERTAIN;break;
        }
        if(result->ua_count==n->write.count) {
            memcpy(n->write.codes,result->ua_codes,result->ua_count*sizeof(result->ua_codes[0]));
            n->write.has_codes=1;
        }
        n->reported_at=0;
    }
    for(unsigned i=0;i<UA_PEERS;i++) {
        ua_peer *p=n->peers[i];
        if(!p||p->source_write!=id) continue;
        p->source_write=0;
        p->write_reply=1;
        p->reply=*result;
        p->reply.code=result->delivery==PC_DELIVERY_ACKNOWLEDGED?0:UINT32_C(0x80050000);
        p->tick_at=0;
        n->io.timer(n->owner,1);
        return;
    }
}
