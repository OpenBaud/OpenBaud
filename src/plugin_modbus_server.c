/* Runtime-owned JSON/config adapter. The packet path uses typed values only. */
#include "plugin_modbus_server.h"
#include "modbus_listener.h"
#include "modbus_rtu.h"
#include <arpa/inet.h>
#include <math.h>

#define MAPPINGS 128u
typedef struct { char instance[65],key[49],name[97],unit[33];uint64_t max_age; } binding;
struct plugin_modbus_server {
    plugin_native_io io;void *owner;int trial,started,failed,rtu;
    modbus_rtu *serial;modbus_rtu_config serial_config;char path[129],parity[8];
    pc_modbus *core;modbus_listener *listener;modbus_listener_config config;
    char address[INET_ADDRSTRLEN],error[160];binding bindings[MAPPINGS];
    uint64_t reported_at;
    pc_device_write last_write;
};
static const cJSON *get(const cJSON *o,const char *k) { return cJSON_GetObjectItemCaseSensitive(o,k); }
static const char *text(const cJSON *o,const char *k) { const cJSON *v=get(o,k);return cJSON_IsString(v)?v->valuestring:""; }
static int fail(char *out,size_t size,const char *reason) { snprintf(out,size,"%s",reason);return 0; }
static int integer(const cJSON *o,const char *k,int lo,int hi)
{ const cJSON *v=get(o,k);return cJSON_IsNumber(v)&&isfinite(v->valuedouble)&&v->valuedouble>=lo&&v->valuedouble<=hi&&floor(v->valuedouble)==v->valuedouble; }
static int instance_id(const char *s)
{ size_t n=strlen(s);return n&&n<=64&&strspn(s,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")==n; }
static int type(const char *s)
{ for(int i=PC_VALUE_BOOL;i<=PC_VALUE_F32;i++) if(!strcmp(s,pc_value_type_name((enum pc_value_type)i))) return i;return -1; }
static int area(const char *s)
{ const char *names[]={"coil","discrete","holding","input"};for(int i=0;i<4;i++) if(!strcmp(s,names[i])) return i;return -1; }
static int order(const char *s)
{ const char *names[]={"AB","BA","ABCD","BADC","CDAB","DCBA"};for(int i=0;i<6;i++) if(!strcmp(s,names[i])) return i;return -1; }
static int parse(const cJSON *cfg,int rtu,modbus_rtu_config *serial,modbus_listener_config *network,pc_modbus_point *defs,binding *bindings,char *error,size_t size)
{
    if(!cJSON_IsObject(cfg)||!integer(cfg,"unitId",1,247)) return fail(error,size,"站号须为 1–247");
    if(rtu) {
        if(!integer(cfg,"baud",1200,115200)) return fail(error,size,"请选择支持的波特率");
        const char *parity=text(cfg,"parity");int baud=get(cfg,"baud")->valueint;
        if(!*text(cfg,"path")||strlen(text(cfg,"path"))>128||!integer(cfg,"baud",1200,115200)||
           (baud!=1200&&baud!=2400&&baud!=4800&&baud!=9600&&baud!=19200&&baud!=38400&&baud!=57600&&baud!=115200)||
           (strcmp(parity,"none")&&strcmp(parity,"even")&&strcmp(parity,"odd"))||!integer(cfg,"stopBits",1,2)||!cJSON_IsBool(get(cfg,"rs485")))
            return fail(error,size,"请检查 RTU 串口、波特率、校验、停止位及 RS485 方向控制");
        *serial=(modbus_rtu_config){.path=text(cfg,"path"),.parity=parity,.baud=(unsigned)baud,
            .stop_bits=(unsigned)get(cfg,"stopBits")->valueint,.unit=(unsigned)get(cfg,"unitId")->valueint,.rs485=cJSON_IsTrue(get(cfg,"rs485"))};
    } else {
    struct in_addr address;
    if(!cJSON_IsObject(cfg)||inet_pton(AF_INET,text(cfg,"listenAddress"),&address)!=1||!integer(cfg,"port",1,65535)||
       !integer(cfg,"unitId",1,247)||!integer(cfg,"maxConnections",1,256)||!integer(cfg,"idleTimeoutSec",10,3600))
        return fail(error,size,"请填写有效监听 IPv4、端口、站号、连接上限及空闲超时");
    *network=(modbus_listener_config){.address=text(cfg,"listenAddress"),.port=(unsigned)get(cfg,"port")->valueint,
        .unit=(unsigned)get(cfg,"unitId")->valueint,.max_connections=(unsigned)get(cfg,"maxConnections")->valueint,
        .idle_timeout_ms=(unsigned)get(cfg,"idleTimeoutSec")->valueint*1000};
    const cJSON *allowed=get(cfg,"allowedClients"),*entry;
    if(!cJSON_IsArray(allowed)||cJSON_GetArraySize(allowed)<1||cJSON_GetArraySize(allowed)>16)
        return fail(error,size,"请设置 1–16 个允许访问的客户端 IPv4 或 CIDR 网段");
    cJSON_ArrayForEach(entry,allowed) {
        if(!cJSON_IsString(entry)||!modbus_listener_cidr(entry->valuestring,network->allowed+network->allowed_count))
            return fail(error,size,"客户端范围请使用 IPv4 或 CIDR，例如 192.168.0.0/24");
        network->allowed_count++;
    }
    }
    const cJSON *rows=get(cfg,"mappings");int count=cJSON_GetArraySize(rows);
    if(!cJSON_IsArray(rows)||count<1||count>(int)MAPPINGS) return fail(error,size,"寄存器映射需要 1–128 个点位");
    for(int i=0;i<count;i++) {
        const cJSON *row=cJSON_GetArrayItem(rows,i);pc_modbus_point *p=defs+i;binding *b=bindings+i;
        if(!cJSON_IsObject(row)||!pc_value_key(text(row,"key"))||!*text(row,"name")||strlen(text(row,"name"))>96||strlen(text(row,"unit"))>32)
            return fail(error,size,"映射需要唯一英文标识和名称；名称最多 96 字节、单位最多 32 字节");
        int a=area(text(row,"area")),t=type(text(row,"type")),o=order(text(row,"byteOrder"));
        if(a<0||t<0||o<0||!integer(row,"address",0,65535)||!cJSON_IsBool(get(row,"writable")))
            return fail(error,size,"请检查映射区域、从 0 开始的地址、数据类型、字节序和写入权限");
        if(strcmp(text(row,"source"),"local")&&strcmp(text(row,"source"),"instance"))
            return fail(error,size,"请选择本地点位或已有采集点作为数据来源");
        memset(p,0,sizeof(*p));memset(b,0,sizeof(*b));
        snprintf(p->key,sizeof(p->key),"%s",text(row,"key"));p->area=(enum pc_modbus_area)a;p->type=(enum pc_value_type)t;p->order=(enum pc_modbus_order)o;
        p->address=(unsigned)get(row,"address")->valueint;p->writable=cJSON_IsTrue(get(row,"writable"));p->external=!strcmp(text(row,"source"),"instance");
        snprintf(b->name,sizeof(b->name),"%s",text(row,"name"));snprintf(b->unit,sizeof(b->unit),"%s",text(row,"unit"));
        if(p->external) {
            if(!instance_id(text(row,"sourceInstance"))||!pc_value_key(text(row,"sourceKey"))||!integer(row,"maxAgeMs",100,3600000))
                return fail(error,size,"采集来源需要实例、点位标识和 100–3600000 毫秒有效期");
            snprintf(b->instance,sizeof(b->instance),"%s",text(row,"sourceInstance"));snprintf(b->key,sizeof(b->key),"%s",text(row,"sourceKey"));
            b->max_age=(uint64_t)get(row,"maxAgeMs")->valuedouble;
        } else {
            const cJSON *initial=get(row,"initial");
            if(!cJSON_IsNumber(initial)) return fail(error,size,"本地点位需要有效数字初始值；bool 使用 0 或 1");
            p->initial=initial->valuedouble;
        }
    }
    return count;
}
static int missing(void *owner,size_t i,pc_value *v) { (void)owner;(void)i;(void)v;return 0; }
int plugin_modbus_server_validate(const cJSON *d,char *error,size_t size)
{
    if(!cJSON_IsObject(d)||(strcmp(text(d,"protocol"),"modbus-tcp-server")&&strcmp(text(d,"protocol"),"modbus-rtu-slave"))) return fail(error,size,"请选择 Modbus TCP Server 或 RTU Slave 协议");
    if(get(d,"points")&&(!cJSON_IsArray(get(d,"points"))||cJSON_GetArraySize(get(d,"points"))))
        return fail(error,size,"寄存器映射请在服务配置中填写");
    return 1;
}
int plugin_modbus_server_config(const char *protocol,const cJSON *cfg,char *error,size_t size)
{
    modbus_listener_config network;modbus_rtu_config serial;pc_modbus_point defs[MAPPINGS];binding bindings[MAPPINGS];
    int count=parse(cfg,!strcmp(protocol,"modbus-rtu-slave"),&serial,&network,defs,bindings,error,size);if(!count) return 0;
    pc_modbus *core=pc_modbus_new(defs,(size_t)count,missing,NULL,0,0);
    if(!core) return fail(error,size,"映射有重复标识、地址重叠、类型/字节序不匹配、无效写入权限或初始值越界");
    pc_modbus_free(core);return 1;
}
static cJSON *tcp_schema(void)
{
    return cJSON_Parse("{\"type\":\"object\",\"required\":[\"listenAddress\",\"port\",\"unitId\",\"maxConnections\",\"idleTimeoutSec\",\"allowedClients\",\"mappings\"],\"properties\":{"
        "\"listenAddress\":{\"type\":\"string\",\"title\":\"监听 IPv4\",\"default\":\"127.0.0.1\",\"maxLength\":15},"
        "\"port\":{\"type\":\"integer\",\"title\":\"端口\",\"minimum\":1,\"maximum\":65535,\"default\":502},"
        "\"unitId\":{\"type\":\"integer\",\"title\":\"站号 / Unit ID\",\"minimum\":1,\"maximum\":247,\"default\":1},"
        "\"maxConnections\":{\"type\":\"integer\",\"title\":\"连接上限\",\"minimum\":1,\"maximum\":256,\"default\":64},"
        "\"idleTimeoutSec\":{\"type\":\"integer\",\"title\":\"空闲超时（秒）\",\"minimum\":10,\"maximum\":3600,\"default\":60},"
        "\"allowedClients\":{\"type\":\"array\",\"title\":\"允许访问的客户端\",\"format\":\"cidr-list\",\"minItems\":1,\"maxItems\":16,\"default\":[\"127.0.0.1/32\"],\"items\":{\"type\":\"string\",\"maxLength\":18}},"
        "\"mappings\":{\"type\":\"array\",\"title\":\"寄存器映射\",\"format\":\"modbus-mappings\",\"minItems\":1,\"maxItems\":128,\"items\":{\"type\":\"object\",\"required\":[\"key\",\"name\",\"area\",\"address\",\"type\",\"byteOrder\",\"writable\",\"source\"],\"properties\":{"
        "\"key\":{\"type\":\"string\",\"maxLength\":48},\"name\":{\"type\":\"string\",\"maxLength\":96},\"unit\":{\"type\":\"string\",\"maxLength\":32},"
        "\"area\":{\"type\":\"string\",\"enum\":[\"coil\",\"discrete\",\"holding\",\"input\"]},\"address\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":65535},"
        "\"type\":{\"type\":\"string\",\"enum\":[\"bool\",\"int16\",\"uint16\",\"int32\",\"uint32\",\"float32\"]},"
        "\"byteOrder\":{\"type\":\"string\",\"enum\":[\"AB\",\"BA\",\"ABCD\",\"BADC\",\"CDAB\",\"DCBA\"]},\"writable\":{\"type\":\"boolean\"},"
        "\"source\":{\"type\":\"string\",\"enum\":[\"local\",\"instance\"]},\"initial\":{\"type\":\"number\"},"
        "\"sourceInstance\":{\"type\":\"string\",\"maxLength\":64},\"sourceKey\":{\"type\":\"string\",\"maxLength\":48},\"maxAgeMs\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":3600000}}}}}}");
}
cJSON *plugin_modbus_server_schema(const char *protocol)
{
    cJSON *tcp=tcp_schema();if(strcmp(protocol,"modbus-rtu-slave")) return tcp;
    cJSON *s=cJSON_Parse("{\"type\":\"object\",\"required\":[\"path\",\"baud\",\"parity\",\"stopBits\",\"rs485\",\"unitId\",\"mappings\"],\"properties\":{"
        "\"path\":{\"type\":\"string\",\"title\":\"串口\",\"format\":\"serial-port\",\"maxLength\":128},"
        "\"baud\":{\"type\":\"integer\",\"title\":\"波特率\",\"enum\":[1200,2400,4800,9600,19200,38400,57600,115200],\"default\":9600},"
        "\"parity\":{\"type\":\"string\",\"title\":\"校验\",\"enum\":[\"even\",\"odd\",\"none\"],\"default\":\"even\"},"
        "\"stopBits\":{\"type\":\"integer\",\"title\":\"停止位\",\"enum\":[1,2],\"default\":1},"
        "\"rs485\":{\"type\":\"boolean\",\"title\":\"内核 RS485 方向控制\",\"default\":false}}}");
    cJSON *props=cJSON_GetObjectItem(s,"properties"),*old=cJSON_GetObjectItem(tcp,"properties");
    cJSON_AddItemToObject(props,"unitId",cJSON_DetachItemFromObject(old,"unitId"));
    cJSON_AddItemToObject(props,"mappings",cJSON_DetachItemFromObject(old,"mappings"));cJSON_Delete(tcp);return s;
}
static int lookup(void *owner,size_t index,pc_value *value)
{
    plugin_modbus_server *s=owner;binding *b=s->bindings+index;
    return s->io.value_lookup&&s->io.value_lookup(s->owner,b->instance,b->key,b->max_age,value);
}
static int write_source(void *owner,const size_t *indices,const double *values,size_t count,uint64_t *id)
{
    plugin_modbus_server *s=owner;pc_device_value request[PC_DEVICE_WRITE_MAX];
    if(!s->io.write_begin)return 10;
    if(!count||count>PC_DEVICE_WRITE_MAX)return 3;
    for(size_t i=0;i<count;i++) { binding *b=s->bindings+indices[i];const pc_modbus_point *p=pc_modbus_definition(s->core,indices[i]);request[i]=(pc_device_value){b->instance,b->key,values[i],p->type==PC_VALUE_F32}; }
    int code=s->io.write_begin(s->owner,request,count,id);
    if(!code) s->last_write=(pc_device_write){.id=*id,.delivery=PC_DELIVERY_QUEUED};
    return code;
}
plugin_modbus_server *plugin_modbus_server_new(const char *protocol,const cJSON *cfg,plugin_native_io io,void *owner,int trial)
{
    plugin_modbus_server *s=calloc(1,sizeof(*s));if(!s) return NULL;
    s->io=io;s->owner=owner;s->trial=trial;s->rtu=!strcmp(protocol,"modbus-rtu-slave");pc_modbus_point defs[MAPPINGS];
    int count=parse(cfg,s->rtu,&s->serial_config,&s->config,defs,s->bindings,s->error,sizeof(s->error));
    snprintf(s->address,sizeof(s->address),"%s",text(cfg,"listenAddress"));s->config.address=s->address;
    snprintf(s->path,sizeof(s->path),"%s",text(cfg,"path"));snprintf(s->parity,sizeof(s->parity),"%s",text(cfg,"parity"));
    s->serial_config.path=s->path;s->serial_config.parity=s->parity;
    s->core=count?pc_modbus_new(defs,(size_t)count,lookup,s,(uint64_t)gw_now_ms(),gw_wall_ms()):NULL;
    if(!s->core) { plugin_modbus_server_free(s);return NULL; }
    pc_modbus_set_writer(s->core,write_source);
    return s;
}
static cJSON *status(plugin_modbus_server *s)
{
    modbus_listener_stats net=modbus_listener_snapshot(s->listener);pc_modbus_stats core=pc_modbus_snapshot(s->core);
    cJSON *o=cJSON_CreateObject();cJSON_AddStringToObject(o,"protocol",s->rtu?"modbus-rtu-slave":"modbus-tcp-server");
    int listening=s->listener || s->serial;
    cJSON_AddStringToObject(o,"state",s->failed?"failed":s->trial?"configuration_verified":listening?"listening":"starting");
    cJSON_AddBoolToObject(o,"ok",!s->failed && (s->trial || listening));cJSON_AddBoolToObject(o,"processPersistent",0);
    if(s->rtu) {
        modbus_rtu_stats st=modbus_rtu_snapshot(s->serial);
        cJSON_AddStringToObject(o,"path",s->path);cJSON_AddNumberToObject(o,"baud",s->serial_config.baud);
        cJSON_AddStringToObject(o,"parity",s->parity);cJSON_AddNumberToObject(o,"stopBits",s->serial_config.stop_bits);
        cJSON_AddNumberToObject(o,"unitId",s->serial_config.unit);cJSON_AddBoolToObject(o,"rs485",s->serial_config.rs485);
        cJSON_AddNumberToObject(o,"frames",(double)st.frames);cJSON_AddNumberToObject(o,"crcErrors",(double)st.crc_errors);
        cJSON_AddNumberToObject(o,"invalidFrames",(double)st.invalid_frames);cJSON_AddNumberToObject(o,"ignoredUnits",(double)st.ignored_units);
        cJSON_AddNumberToObject(o,"broadcasts",(double)st.broadcasts);cJSON_AddNumberToObject(o,"rxBytes",(double)st.rx_bytes);cJSON_AddNumberToObject(o,"txBytes",(double)st.tx_bytes);
    } else {
    cJSON_AddStringToObject(o,"listenAddress",s->address);cJSON_AddNumberToObject(o,"port",s->config.port);
    cJSON_AddNumberToObject(o,"unitId",s->config.unit);cJSON_AddNumberToObject(o,"maxConnections",s->config.max_connections);
    cJSON_AddNumberToObject(o,"connections",net.connections);cJSON_AddNumberToObject(o,"peakConnections",net.peak_connections);
    cJSON_AddNumberToObject(o,"accepted",(double)net.accepted);cJSON_AddNumberToObject(o,"denied",(double)net.refused);
    cJSON_AddNumberToObject(o,"invalidFrames",(double)net.invalid_frames);cJSON_AddNumberToObject(o,"ignoredUnits",(double)net.ignored_units);
    cJSON_AddNumberToObject(o,"timeouts",(double)net.timeouts);cJSON_AddNumberToObject(o,"rxBytes",(double)net.rx_bytes);cJSON_AddNumberToObject(o,"txBytes",(double)net.tx_bytes);
    }
    cJSON_AddNumberToObject(o,"requests",(double)core.requests);cJSON_AddNumberToObject(o,"reads",(double)core.reads);cJSON_AddNumberToObject(o,"writes",(double)core.writes);
    cJSON_AddNumberToObject(o,"exceptions",(double)core.exceptions);cJSON_AddNumberToObject(o,"lastException",core.last_exception);cJSON_AddNumberToObject(o,"timestamp",(double)time(NULL));
    if(s->last_write.id) { cJSON *w=cJSON_AddObjectToObject(o,"lastWrite");cJSON_AddNumberToObject(w,"requestId",(double)s->last_write.id);cJSON_AddStringToObject(w,"scope","source");cJSON_AddStringToObject(w,"delivery",s->last_write.delivery==PC_DELIVERY_ACKNOWLEDGED?"device_acknowledged":s->last_write.delivery==PC_DELIVERY_QUEUED?"queued":s->last_write.delivery==PC_DELIVERY_REJECTED?"device_rejected":s->last_write.delivery==PC_DELIVERY_NOT_SENT?"not_sent":s->last_write.delivery==PC_DELIVERY_PARTIAL?"partially_applied":"uncertain");cJSON_AddNumberToObject(w,"exceptionCode",s->last_write.code); }
    if(*s->error) cJSON_AddStringToObject(o,"error",s->error);
    cJSON *channels=cJSON_AddArrayToObject(o,"channels");uint64_t now=(uint64_t)gw_now_ms();
    for(size_t i=0;i<pc_modbus_count(s->core);i++) {
        const pc_modbus_point *p=pc_modbus_definition(s->core,i);binding *b=s->bindings+i;pc_value v={0};int valid=pc_modbus_value(s->core,i,&v);
        cJSON *c=cJSON_CreateObject();cJSON_AddStringToObject(c,"key",p->key);cJSON_AddStringToObject(c,"name",b->name);cJSON_AddStringToObject(c,"unit",b->unit);
        cJSON_AddStringToObject(c,"area",(const char *[]){"coil","discrete","holding","input"}[p->area]);cJSON_AddNumberToObject(c,"address",p->address);
        cJSON_AddStringToObject(c,"type",pc_value_type_name(p->type));
        if(!valid) cJSON_AddNullToObject(c,"value");else if(p->type==PC_VALUE_BOOL) cJSON_AddBoolToObject(c,"value",v.value!=0);else cJSON_AddNumberToObject(c,"value",v.value);
        cJSON_AddStringToObject(c,"quality",valid?(v.quality==PC_VALUE_UNCERTAIN?"uncertain":"good"):v.quality==PC_VALUE_STALE?"stale":"bad");
        cJSON_AddStringToObject(c,"status",valid?(v.quality==PC_VALUE_UNCERTAIN?"已采集，未标注质量":"ok"):v.quality==PC_VALUE_STALE?"来源数据已过期":"无有效来源数据");
        cJSON_AddNumberToObject(c,"timestampMs",(double)v.timestamp_ms);cJSON_AddNumberToObject(c,"ageMs",(double)(p->external&&now>=v.observed_ms?now-v.observed_ms:0));
        cJSON_AddNumberToObject(c,"revision",(double)v.revision);cJSON_AddBoolToObject(c,"writable",p->writable);
        cJSON_AddStringToObject(c,"source",p->external?"instance":"local");
        cJSON_AddStringToObject(c,"writeResult",v.write_result==PC_WRITE_LOCAL?"applied_local":"none");cJSON_AddNumberToObject(c,"writtenAtMs",(double)v.written_ms);
        cJSON_AddItemToArray(channels,c);
    }
    return o;
}
static void report(plugin_modbus_server *s)
{ s->io.report(s->owner,status(s),s->trial);s->reported_at=(uint64_t)gw_now_ms(); }
void plugin_modbus_server_event(plugin_modbus_server *s,int event)
{
    if(!s||(event!=4&&event!=6)) return;
    if(s->trial) { report(s);return; }
    uint64_t now=(uint64_t)gw_now_ms();
    if(!s->started) { s->started=1;if(s->rtu) s->serial=modbus_rtu_new(&s->serial_config,s->core,s->error,sizeof(s->error));
        else s->listener=modbus_listener_new(&s->config,s->core,now,s->error,sizeof(s->error)); }
    if(s->listener) {
        modbus_listener_stats before=modbus_listener_snapshot(s->listener);
        if(modbus_listener_poll(s->listener,now,gw_wall_ms())<0) snprintf(s->error,sizeof(s->error),"Modbus TCP 事件处理失败");
        modbus_listener_stats after=modbus_listener_snapshot(s->listener);
        if(s->io.traffic) s->io.traffic(s->owner,after.rx_bytes-before.rx_bytes,after.tx_bytes-before.tx_bytes);
    }
    if(s->serial) {
        modbus_rtu_stats before=modbus_rtu_snapshot(s->serial);
        (void)modbus_rtu_poll(s->serial,s->error,sizeof(s->error));
        modbus_rtu_stats after=modbus_rtu_snapshot(s->serial);
        if(s->io.traffic) s->io.traffic(s->owner,after.rx_bytes-before.rx_bytes,after.tx_bytes-before.tx_bytes);
    }
    if(*s->error) {
        s->failed=1;report(s);s->io.status(s->owner,s->error);
        if(s->io.failed) s->io.failed(s->owner,s->error);else s->io.finished(s->owner);return;
    }
    if(!s->reported_at||now-s->reported_at>=250) report(s);
    if(event==4) s->io.timer(s->owner,100);
}
int plugin_modbus_server_fd(const plugin_modbus_server *s) { return s?(s->rtu?modbus_rtu_fd(s->serial):modbus_listener_fd(s->listener)):-1; }
int plugin_modbus_server_call(plugin_modbus_server *s,const char *tool,const cJSON *args,cJSON **out)
{
    if(!s) return 404;
    if(!strcmp(tool,"read_status")) { *out=status(s);return 0; }
    if(strcmp(tool,"set_values")) return 404;
    if(s->trial||(!s->listener&&!s->serial)||s->failed) { *out=cJSON_CreateObject();cJSON_AddStringToObject(*out,"error","Modbus 服务尚未就绪");return 409; }
    const cJSON *rows=get(args,"values");int count=cJSON_GetArraySize(rows);size_t indices[MAPPINGS];double values[MAPPINGS];
    if(!cJSON_IsArray(rows)||count<1||count>(int)MAPPINGS) goto invalid;
    for(int i=0;i<count;i++) {
        const cJSON *row=cJSON_GetArrayItem(rows,i),*v=get(row,"value");const char *key=text(row,"key");
        if(!cJSON_IsNumber(v)&&!cJSON_IsBool(v)) goto invalid;
        values[i]=cJSON_IsBool(v)?cJSON_IsTrue(v):v->valuedouble;
        size_t j=0;for(;j<pc_modbus_count(s->core);j++) if(!strcmp(pc_modbus_definition(s->core,j)->key,key)) break;
        if(j==pc_modbus_count(s->core)||(cJSON_IsBool(v)&&pc_modbus_definition(s->core,j)->type!=PC_VALUE_BOOL)) goto invalid;
        indices[i]=j;
    }
    if(!pc_modbus_set(s->core,indices,values,(size_t)count,(uint64_t)gw_now_ms(),gw_wall_ms())) goto invalid;
    report(s);*out=cJSON_CreateObject();cJSON_AddBoolToObject(*out,"applied",1);cJSON_AddStringToObject(*out,"scope","local");cJSON_AddNumberToObject(*out,"updated",count);return 0;
invalid:
    *out=cJSON_CreateObject();cJSON_AddStringToObject(*out,"error","更新失败：仅允许本地点位，标识不能重复，数值需符合映射类型；所有值均未修改");return 400;
}
void plugin_modbus_server_free(plugin_modbus_server *s)
{ if(s) { modbus_listener_free(s->listener);modbus_rtu_free(s->serial);pc_modbus_free(s->core);free(s); } }
void plugin_modbus_server_write_complete(plugin_modbus_server *s,uint64_t id,const pc_device_write *result,int modbus_source)
{
    if(!s||!result)return;
    unsigned code;
    switch(result->delivery) {
    case PC_DELIVERY_ACKNOWLEDGED: code=0; break;
    case PC_DELIVERY_NOT_SENT: code=10; break;
    case PC_DELIVERY_REJECTED:
        /* Other protocols use their own native status codes. */
        code=result->code>0 && result->code<=(modbus_source?UINT8_MAX:4) ? result->code : 4;
        break;
    default: code=11; break;
    }
    s->last_write=*result;s->last_write.id=id;s->last_write.code=code;
    pc_modbus_write_complete(s->core,code,gw_wall_ms());
    modbus_listener_write_complete(s->listener,id,code,(uint64_t)gw_now_ms());modbus_rtu_write_complete(s->serial,id,code);report(s);
}
