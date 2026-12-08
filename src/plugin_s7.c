/* Single runtime owner, one in-flight S7 transaction, one bounded write slot. */
#include "plugin_s7.h"
#include "protocol/proto_s7.h"
#include <math.h>
enum { IDLE,CONNECTING,SEND_COTP,WAIT_COTP,SEND_SETUP,WAIT_SETUP,SEND_READ,WAIT_READ,DELAY_READ,SEND_WRITE,WAIT_WRITE };
struct plugin_s7 {
    pc_s7 *core;plugin_native_io io;void *owner;int trial,handle,stage,ready,stopped,write_pending;
    unsigned poll_ms,timeout,failures,end_code,write_end_code,tpdu,pdu,reference,expected,local_tsap,remote_tsap;
    size_t batch,used,assembled,write_size,write_count;
    unsigned char input[PC_S7_FRAME],reassembled[PC_S7_FRAME],write_packet[PC_S7_FRAME];size_t write_indices[PC_S7_POINTS];
    char names[PC_S7_POINTS][97],units[PC_S7_POINTS][33],devices[PC_S7_POINTS][32],error[160],delivery[32];
    unsigned cycle_code, bad_points;
    uint32_t observed_this_cycle;
    uint64_t reads,writes,errors,cycles,request_id,written_at,reported_at,seen[PC_S7_POINTS];
};
static const cJSON *get(const cJSON *o,const char *k) { return cJSON_GetObjectItemCaseSensitive(o,k); }
static const char *text(const cJSON *o,const char *k) { const cJSON *v=get(o,k);return cJSON_IsString(v)?v->valuestring:""; }
static double num(const cJSON *o,const char *k,double d) { const cJSON *v=get(o,k);return cJSON_IsNumber(v)?v->valuedouble:d; }
static int integer(const cJSON *o,const char *k,int lo,int hi)
{ double n=num(o,k,NAN);return isfinite(n)&&n>=lo&&n<=hi&&floor(n)==n; }
static int fail(char *e,size_t n,const char *why) { snprintf(e,n,"%s",why);return 0; }
static int ipv4(const char *s)
{
    for(unsigned part=0;part<4;part++) {
        unsigned value=0,digits=0;const char *first=s;
        while(*s>='0'&&*s<='9') { value=value*10+(unsigned)(*s++-'0');if(++digits>3||value>255) return 0; }
        if(!digits||(digits>1&&*first=='0')) return 0;
        if(part==3) return !*s;
        if(*s++!='.') return 0;
    }
    return 0;
}
static int parse(const cJSON *d,pc_s7_point *p,char *error,size_t size)
{
    if(!cJSON_IsObject(d)||strcmp(text(d,"protocol"),"siemens-s7")) return fail(error,size,"请选择 MELSEC S7 协议");
    const cJSON *rows=get(d,"points");int count=cJSON_GetArraySize(rows);
    if(!cJSON_IsArray(rows)||count<1||count>(int)PC_S7_POINTS) return fail(error,size,"点位数量须为 1–32 个");
    for(int i=0;i<count;i++) {
        const cJSON *row=cJSON_GetArrayItem(rows,i);pc_s7_point *v=p+i;memset(v,0,sizeof(*v));
        if(!pc_value_key(text(row,"key"))||!*text(row,"name")||strlen(text(row,"name"))>96||strlen(text(row,"unit"))>32||!pc_s7_device_parse(text(row,"device"),&v->device))
            return fail(error,size,"请检查点位标识、名称及软元件地址，例如 DB1.DBW0、M0.0、IW2；所有地址均使用十进制");
        int type=-1,order=-1;for(int t=PC_VALUE_BOOL;t<=PC_VALUE_U8;t++) if(!strcmp(text(row,"type"),pc_value_type_name((enum pc_value_type)t))) type=t;
        const char *orders[]={"AB","BA","ABCD","BADC","CDAB","DCBA"};for(int o=0;o<6;o++) if(!strcmp(text(row,"byteOrder"),orders[o])) order=o;
        if(type<0||order<0||(get(row,"writable")&&!cJSON_IsBool(get(row,"writable")))||
           get(row,"bit")||
           (get(row,"scale")&&!cJSON_IsNumber(get(row,"scale")))||(get(row,"offset")&&!cJSON_IsNumber(get(row,"offset"))))
            return fail(error,size,"请检查 S7 点位的数据类型、字节序、换算、位提取及写入权限");
        snprintf(v->key,sizeof(v->key),"%s",text(row,"key"));v->type=(enum pc_value_type)type;v->order=(enum pc_modbus_order)order;
        v->scale=num(row,"scale",1);v->offset=num(row,"offset",0);v->writable=cJSON_IsTrue(get(row,"writable"));
    }
    return count;
}
int plugin_s7_validate(const cJSON *d,char *error,size_t size)
{
    pc_s7_point points[PC_S7_POINTS];int n=parse(d,points,error,size);if(!n) return 0;
    pc_s7 *core=pc_s7_new(points,(size_t)n);if(!core) return fail(error,size,"S7 点位有重复标识、地址越界、类型/字节序错误；地址宽度须匹配类型，I 区只读，写入倍率不能为零");
    pc_s7_free(core);return 1;
}
int plugin_s7_config(const cJSON *d,const cJSON *c,char *error,size_t size)
{
    if(!plugin_s7_validate(d,error,size)) return 0;
    const cJSON *ch=get(get(c,"channels"),"device");double poll=num(c,"pollInterval",NAN);
    if(!cJSON_IsObject(c)||!isfinite(poll)||poll<0.1||poll>3600||!integer(c,"timeoutMs",500,5000)||
       !integer(c,"rack",0,7)||!integer(c,"slot",0,31)||
       (get(c,"localTsap")&&!integer(c,"localTsap",0,65535))||(get(c,"remoteTsap")&&!integer(c,"remoteTsap",0,65535))||
       strcmp(text(ch,"transport"),"tcp")||!ipv4(text(ch,"host"))||!integer(ch,"port",1,65535)||cJSON_IsTrue(get(ch,"listen")))
        return fail(error,size,"请填写 S7 设备 IPv4、TCP 端口、机架 0–7、插槽 0–31、0.1–3600 秒采集周期及 500–5000 毫秒响应超时");
    return 1;
}
cJSON *plugin_s7_schema(void)
{
    cJSON *schema=cJSON_Parse("{\"type\":\"object\",\"required\":[\"channels\",\"rack\",\"slot\",\"pollInterval\",\"timeoutMs\"],\"properties\":{"
        "\"rack\":{\"type\":\"integer\",\"title\":\"机架号\",\"minimum\":0,\"maximum\":7,\"default\":0},"
        "\"slot\":{\"type\":\"integer\",\"title\":\"插槽号\",\"minimum\":0,\"maximum\":31,\"default\":1},"
        "\"localTsap\":{\"type\":\"integer\",\"title\":\"本地 TSAP（0 使用默认值）\",\"minimum\":0,\"maximum\":65535,\"default\":0,\"advanced\":true},"
        "\"remoteTsap\":{\"type\":\"integer\",\"title\":\"远端 TSAP（0 使用 S7 数据通信，按机架和插槽计算）\",\"minimum\":0,\"maximum\":65535,\"default\":0,\"advanced\":true},"
        "\"pollInterval\":{\"type\":\"number\",\"title\":\"采集周期（秒）\",\"minimum\":0.1,\"maximum\":3600,\"default\":10},"
        "\"timeoutMs\":{\"type\":\"integer\",\"title\":\"响应超时（毫秒）\",\"minimum\":500,\"maximum\":5000,\"default\":3000},"
        "\"channels\":{\"type\":\"object\",\"title\":\"连接设置\",\"required\":[\"device\"],\"properties\":{\"device\":{\"type\":\"object\",\"title\":\"网络\",\"required\":[\"transport\",\"host\",\"port\"],\"properties\":{"
        "\"transport\":{\"type\":\"string\",\"enum\":[\"tcp\"],\"default\":\"tcp\",\"title\":\"传输方式\"},"
        "\"host\":{\"type\":\"string\",\"title\":\"设备 IPv4 地址\",\"maxLength\":15},"
        "\"port\":{\"type\":\"integer\",\"title\":\"端口\",\"minimum\":1,\"maximum\":65535,\"default\":102}}}}}}}");
    return schema;
}
static cJSON *status(plugin_s7 *s)
{
    uint64_t now=(uint64_t)gw_now_ms();cJSON *o=cJSON_CreateObject();
    cJSON_AddStringToObject(o,"protocol","siemens-s7");cJSON_AddBoolToObject(o,"ok",s->ready&&!s->error[0]);
    cJSON_AddStringToObject(o,"state",s->stopped?"stopped":s->ready?"connected":s->error[0]?"reconnecting":"connecting");
    cJSON_AddNumberToObject(o,"timestamp",(double)time(NULL));cJSON_AddNumberToObject(o,"readRequests",(double)s->reads);cJSON_AddNumberToObject(o,"writeRequests",(double)s->writes);
    cJSON_AddNumberToObject(o,"errors",(double)s->errors);cJSON_AddNumberToObject(o,"cycles",(double)s->cycles);cJSON_AddNumberToObject(o,"readBatches",(double)pc_s7_batches(s->core));cJSON_AddNumberToObject(o,"plcErrorCode",s->end_code&65535);cJSON_AddStringToObject(o,"plcErrorKind",s->end_code>65535?"item":"header");cJSON_AddNumberToObject(o,"negotiatedPdu",s->pdu);
    if(*s->error) cJSON_AddStringToObject(o,"error",s->error);
    if(s->request_id) { cJSON *w=cJSON_AddObjectToObject(o,"lastWrite");cJSON_AddNumberToObject(w,"requestId",(double)s->request_id);cJSON_AddStringToObject(w,"delivery",s->delivery);cJSON_AddNumberToObject(w,"points",(double)s->write_count);cJSON_AddNumberToObject(w,"timestampMs",(double)s->written_at);cJSON_AddNumberToObject(w,"plcErrorCode",s->write_end_code&65535);cJSON_AddStringToObject(w,"plcErrorKind",s->write_end_code>65535?"item":"header"); }
    cJSON *rows=cJSON_AddArrayToObject(o,"channels");
    for(size_t i=0;i<pc_s7_count(s->core);i++) {
        const pc_s7_point *p=pc_s7_definition(s->core,i);const pc_value *v=pc_s7_value(s->core,i);cJSON *r=cJSON_CreateObject();int good=v->quality==PC_VALUE_GOOD;
        cJSON_AddStringToObject(r,"key",p->key);cJSON_AddStringToObject(r,"name",s->names[i]);cJSON_AddStringToObject(r,"unit",s->units[i]);cJSON_AddStringToObject(r,"device",s->devices[i]);cJSON_AddStringToObject(r,"type",pc_value_type_name(p->type));
        if(!good) cJSON_AddNullToObject(r,"value");else if(p->type==PC_VALUE_BOOL) cJSON_AddBoolToObject(r,"value",v->value!=0);else cJSON_AddNumberToObject(r,"value",v->value);
        cJSON_AddStringToObject(r,"quality",good?"good":v->quality==PC_VALUE_STALE?"stale":"bad");cJSON_AddStringToObject(r,"status",good?"ok":s->error[0]?s->error:"等待采集");
        cJSON_AddNumberToObject(r,"timestampMs",(double)v->timestamp_ms);cJSON_AddNumberToObject(r,"ageMs",(double)(now>=v->observed_ms?now-v->observed_ms:0));cJSON_AddNumberToObject(r,"revision",(double)v->revision);cJSON_AddBoolToObject(r,"writable",p->writable);
        const char *results[]={"none","applied_local","plc_acknowledged","uncertain","plc_rejected"};cJSON_AddStringToObject(r,"writeResult",results[v->write_result]);cJSON_AddNumberToObject(r,"writtenAtMs",(double)v->written_ms);cJSON_AddItemToArray(rows,r);
    }
    return o;
}
static void report(plugin_s7 *s) { s->io.report(s->owner,status(s),s->trial);s->reported_at=(uint64_t)gw_now_ms(); }
static void disconnect(plugin_s7 *s) { if(s->handle>0) s->io.close(s->owner,s->handle);s->handle=0;s->used=0;s->assembled=0;s->pdu=0; }
static void write_state(plugin_s7 *s,const char *delivery,enum pc_value_write result)
{ snprintf(s->delivery,sizeof(s->delivery),"%s",delivery);s->written_at=gw_wall_ms();pc_s7_write_state(s->core,s->write_indices,s->write_count,result,s->written_at); }
/* Report each accepted batch immediately. A later failure affects the remaining points. */
static void observe(plugin_s7 *s,int failed)
{
    if(!s->io.observe) return;
    plugin_observation rows[PC_S7_POINTS];size_t count=0;uint64_t now=(uint64_t)gw_now_ms();
    for(size_t i=0;i<pc_s7_count(s->core);i++) {
        uint32_t bit=UINT32_C(1)<<i;
        const pc_s7_point *p=pc_s7_definition(s->core,i);
        const pc_value *v=pc_s7_value(s->core,i);
        if(s->observed_this_cycle&bit) continue;
        if(failed) rows[count++]=(plugin_observation){.key=p->key,.quality=PC_VALUE_BAD,.mono_ms=now};
        else if(v->revision!=s->seen[i]) {
            rows[count++]=(plugin_observation){.key=p->key,.has_value=v->quality==PC_VALUE_GOOD,.value=v->value,
                                               .quality=v->quality,.mono_ms=v->observed_ms};
            s->observed_this_cycle|=bit;
        }
        s->seen[i]=v->revision;
    }
    if(count) s->io.observe(s->owner,rows,count);
}
static int write_target_bad(plugin_s7 *s,const size_t *indices,size_t count)
{
    for(size_t i=0;i<count;i++)
        if(pc_s7_value(s->core,indices[i])->quality==PC_VALUE_BAD) return 1;
    return 0;
}
static void finish_batch(plugin_s7 *s,unsigned code)
{
    if(code && !s->cycle_code) s->cycle_code=code;
    observe(s,0);
    if(++s->batch < pc_s7_batches(s->core)) {
        s->stage=DELAY_READ;
        s->io.timer(s->owner,1);
        return;
    }
    s->bad_points=0;
    for(size_t i=0;i<pc_s7_count(s->core);i++)
        if(pc_s7_value(s->core,i)->quality==PC_VALUE_BAD) s->bad_points++;
    s->end_code=s->cycle_code;
    if(s->end_code)
        snprintf(s->error,sizeof(s->error),"S7 本轮有 %u 个无效点位，PLC 返回错误码 0x%04X",s->bad_points,s->end_code&65535);
    else if(s->bad_points)
        snprintf(s->error,sizeof(s->error),"S7 本轮有 %u 个点位的采样值无效",s->bad_points);
    else s->error[0]=0;
    if(s->bad_points) {
        s->errors++;
        if(s->write_pending && write_target_bad(s,s->write_indices,s->write_count)) {
            write_state(s,"not_sent",PC_WRITE_NONE);
            s->write_pending=0;
        }
    }
    s->cycles++;
    s->ready=1;
    s->failures=0;
    s->observed_this_cycle=0;
    s->stage=IDLE;
    s->io.status(s->owner,s->error);
    report(s);
    s->io.timer(s->owner,s->write_pending?1:s->poll_ms);
}
static void problem(plugin_s7 *s,const char *why)
{
    int reading=s->stage!=SEND_WRITE&&s->stage!=WAIT_WRITE;
    snprintf(s->error,sizeof(s->error),"%s",why);s->errors++;
    if(s->write_pending) {
        int sent=s->stage==SEND_WRITE||s->stage==WAIT_WRITE;
        write_state(s,sent?"uncertain":"not_sent",sent?PC_WRITE_UNCERTAIN:PC_WRITE_NONE);s->write_pending=0;
    }
    pc_s7_invalidate(s->core);if(reading) observe(s,1);s->observed_this_cycle=0;s->ready=0;s->stage=IDLE;disconnect(s);s->io.status(s->owner,s->error);report(s);
    unsigned shift=s->failures<5?s->failures:5;s->failures++;
    s->io.timer(s->owner,shift==5?30000:1000u<<shift);
}
static unsigned reference(plugin_s7 *s) { s->reference=(s->reference+1)&65535;if(!s->reference) s->reference=1;return s->expected=s->reference; }
static void send_packet(plugin_s7 *s,int stage,const unsigned char *p,size_t n)
{
    s->used=s->assembled=0;s->stage=stage;
    if(!n||s->io.send(s->owner,s->handle,p,n)) { problem(s,"S7 请求发送失败，请检查连接");return; }
    s->io.timer(s->owner,s->timeout);
}
static void send_read(plugin_s7 *s)
{
    unsigned char request[PC_S7_FRAME];size_t n=pc_s7_read(s->core,s->batch,reference(s),s->pdu,request,sizeof(request));
    send_packet(s,SEND_READ,request,n);if(s->stage==SEND_READ) s->reads++;
}
static void receive_frame(plugin_s7 *s)
{
    unsigned char *p=s->input;size_t n=s->used;s->used=0;
    if(s->stage==WAIT_COTP) {
        if(!pc_s7_connected(p,n,s->local_tsap,s->remote_tsap,&s->tpdu)) { problem(s,"S7 COTP 确认无效，请核对 TSAP、机架和插槽");return; }
        unsigned char packet[32];size_t count=pc_s7_setup(reference(s),packet,sizeof(packet));send_packet(s,SEND_SETUP,packet,count);return;
    }
    if((s->stage!=WAIT_SETUP&&s->stage!=WAIT_READ&&s->stage!=WAIT_WRITE)||n<8||n-4>s->tpdu||p[4]!=2||p[5]!=0xf0||(p[6]&127)||n-7>PC_S7_PDU-s->assembled) {
        problem(s,"S7 COTP 分段或接收状态无效");return;
    }
    memcpy(s->reassembled+7+s->assembled,p+7,n-7);s->assembled+=n-7;
    if(!(p[6]&128)) return;
    n=s->assembled+7;p=s->reassembled;s->assembled=0;p[0]=3;p[1]=0;p[2]=(unsigned char)(n>>8);p[3]=(unsigned char)n;p[4]=2;p[5]=0xf0;p[6]=0x80;
    unsigned error=0;int writing=s->stage==WAIT_WRITE;
    int accepted=s->stage==WAIT_SETUP?pc_s7_negotiated(p,n,s->expected,&s->pdu,&error):pc_s7_accept(s->core,s->batch,writing,p,n,s->expected,s->pdu,(uint64_t)gw_now_ms(),gw_wall_ms(),&error);
    if(s->stage==WAIT_READ && (accepted==1 || (accepted==-2 && error>65535))) {
        finish_batch(s,error);
        return;
    }
    if(accepted!=1) s->end_code=error;
    if(accepted==-2) {
        if(writing) { s->write_end_code=error;write_state(s,"plc_rejected",PC_WRITE_REJECTED);s->write_pending=0; }
        char why[160];snprintf(why,sizeof(why),"S7 PLC 返回%s错误 0x%04X，请核对绝对地址、PUT/GET 权限及 DB 访问设置",error>65535?"项目":"头部",error&65535);problem(s,why);return;
    }
    if(accepted!=1) { problem(s,"S7 应答编号、功能、长度或数据无效");return; }
    if(s->stage==WAIT_SETUP) { s->batch=0;send_read(s);return; }
    write_state(s,"plc_acknowledged",PC_WRITE_ACKNOWLEDGED);s->write_pending=0;s->stage=IDLE;report(s);s->io.timer(s->owner,1);
}
plugin_s7 *plugin_s7_new(const cJSON *d,const cJSON *c,plugin_native_io io,void *owner,int trial)
{
    plugin_s7 *s=calloc(1,sizeof(*s));if(!s) return NULL;
    pc_s7_point points[PC_S7_POINTS];int count=parse(d,points,s->error,sizeof(s->error));s->core=count?pc_s7_new(points,(size_t)count):NULL;
    if(!s->core) { free(s);return NULL; }
    s->io=io;s->owner=owner;s->trial=trial;s->poll_ms=(unsigned)(num(c,"pollInterval",10)*1000);s->timeout=(unsigned)num(c,"timeoutMs",3000);s->local_tsap=(unsigned)num(c,"localTsap",0);if(!s->local_tsap) s->local_tsap=0x0100;
    s->remote_tsap=(unsigned)num(c,"remoteTsap",0);
    if(!s->remote_tsap) {
        unsigned rack=(unsigned)num(c,"rack",0);
        unsigned slot=(unsigned)num(c,"slot",1);
        s->remote_tsap=0x0300|(rack<<5)|slot;
    }
    for(int i=0;i<count;i++) { const cJSON *p=cJSON_GetArrayItem(get(d,"points"),i);snprintf(s->names[i],sizeof(s->names[i]),"%s",text(p,"name"));snprintf(s->units[i],sizeof(s->units[i]),"%s",text(p,"unit"));snprintf(s->devices[i],sizeof(s->devices[i]),"%s",text(p,"device")); }
    return s;
}
void plugin_s7_event(plugin_s7 *s,int event,const void *data,size_t length)
{
    if(!s||s->stopped) return;
    if(event==4) {
        if(s->stage==DELAY_READ) { send_read(s);return; }
        if(s->stage!=IDLE) { problem(s,"S7 连接或响应超时");return; }
        if(s->write_pending) {
            reference(s);s->write_packet[11]=(unsigned char)(s->expected>>8);s->write_packet[12]=(unsigned char)s->expected;
            if(s->io.send(s->owner,s->handle,s->write_packet,s->write_size)) { problem(s,"S7 写入请求未能入队");return; }
            s->stage=SEND_WRITE;s->used=s->assembled=0;write_state(s,"pending_response",PC_WRITE_UNCERTAIN);
            s->writes++;report(s);s->io.timer(s->owner,s->timeout);return;
        }
        s->batch=0;s->used=s->assembled=0;s->end_code=s->cycle_code=0;
        if(s->handle>0) send_read(s);
        else { s->stage=CONNECTING;s->handle=s->io.open(s->owner);if(s->handle<=0) problem(s,"S7 TCP 连接失败，请检查 IP、端口及 PLC 连接资源");else s->io.timer(s->owner,s->timeout); }
    } else if(event==1&&s->stage==CONNECTING) {
        unsigned char packet[32];size_t n=pc_s7_connect(s->local_tsap,s->remote_tsap,packet,sizeof(packet));send_packet(s,SEND_COTP,packet,n);
    } else if(event==3) problem(s,"S7 连接已断开");
    else if(event==5) {
        if(s->stage==SEND_COTP) s->stage=WAIT_COTP;
        else if(s->stage==SEND_SETUP) s->stage=WAIT_SETUP;
        else if(s->stage==SEND_READ) s->stage=WAIT_READ;
        else if(s->stage==SEND_WRITE) s->stage=WAIT_WRITE;
        else return;
        s->io.timer(s->owner,s->timeout);
    } else if(event==2) {
        const unsigned char *p=data;
        while(length) {
            if(s->stage!=WAIT_COTP&&s->stage!=WAIT_SETUP&&s->stage!=WAIT_READ&&s->stage!=WAIT_WRITE) { problem(s,"S7 收到非预期响应，已关闭连接");return; }
            size_t want=s->used<4?4:s->used;int total=pc_s7_frame_length(s->input,s->used);
            if(total<0) { problem(s,"S7 TPKT 版本或长度无效");return; }
            if(total>0) want=(size_t)total;
            size_t take=want-s->used;if(take>length) take=length;
            memcpy(s->input+s->used,p,take);s->used+=take;p+=take;length-=take;
            total=pc_s7_frame_length(s->input,s->used);
            if(total<0) { problem(s,"S7 TPKT 版本或长度无效");return; }
            if(total>0&&s->used==(size_t)total) { receive_frame(s);if(s->handle<=0) return; }
        }
    }
}
int plugin_s7_call(plugin_s7 *s,const char *tool,const cJSON *args,cJSON **out)
{
    if(!strcmp(tool,"read_status")) { *out=status(s);return 0; }
    if(strcmp(tool,"s7_write")) return 404;
    *out=cJSON_CreateObject();
    if(s->trial||!s->ready||s->bad_points==pc_s7_count(s->core)||s->handle<=0||s->write_pending||s->stopped) { cJSON_AddStringToObject(*out,"error","S7 连接尚未就绪，或已有写请求；请先查看设备状态");return 409; }
    const cJSON *rows=get(args,"values");int count=cJSON_GetArraySize(rows);size_t indices[PC_S7_POINTS];double values[PC_S7_POINTS];unsigned char packet[PC_S7_FRAME];
    if(!cJSON_IsArray(rows)||count<1||count>(int)PC_S7_POINTS) goto invalid;
    for(int i=0;i<count;i++) {
        const cJSON *r=cJSON_GetArrayItem(rows,i),*v=get(r,"value");size_t k=0;
        for(;k<pc_s7_count(s->core);k++) if(!strcmp(text(r,"key"),pc_s7_definition(s->core,k)->key)) break;
        if(k==pc_s7_count(s->core)||(!cJSON_IsNumber(v)&&!cJSON_IsBool(v))||(cJSON_IsBool(v)&&pc_s7_definition(s->core,k)->type!=PC_VALUE_BOOL)) goto invalid;
        indices[i]=k;values[i]=cJSON_IsBool(v)?cJSON_IsTrue(v):v->valuedouble;
        const pc_s7_point *p=pc_s7_definition(s->core,k);
        if(cJSON_IsTrue(get(r,"_float32"))&&p->type!=PC_VALUE_F32&&p->type!=PC_VALUE_BOOL)values[i]=pc_write_raw(values[i],p->scale,p->offset,1)*p->scale+p->offset;
    }
    size_t n=pc_s7_write(s->core,indices,values,(size_t)count,1,s->pdu,packet,sizeof(packet));if(!n) goto invalid;
    if(write_target_bad(s,indices,(size_t)count)) {
        cJSON_AddStringToObject(*out,"error","目标点位采集无效，请在恢复后重试");
        return 409;
    }
    memcpy(s->write_indices,indices,(size_t)count*sizeof(*indices));memcpy(s->write_packet,packet,n);s->write_size=n;s->write_count=(size_t)count;s->request_id++;s->write_pending=1;s->written_at=gw_wall_ms();
    s->write_end_code=0;snprintf(s->delivery,sizeof(s->delivery),"queued");report(s);if(s->stage==IDLE) s->io.timer(s->owner,1);
    cJSON_AddBoolToObject(*out,"accepted",1);cJSON_AddStringToObject(*out,"delivery","queued");cJSON_AddNumberToObject(*out,"requestId",(double)s->request_id);return 0;
invalid:
    cJSON_AddStringToObject(*out,"error","写入未排队：点位须显式可写、同一区域及 DB 的字节地址连续且不重叠，数值须符合换算和类型；bool 每次只允许一个点，I 区只读");return 400;
}
int plugin_s7_stop(plugin_s7 *s)
{
    if(s) { if(s->write_pending) { int sent=s->stage==SEND_WRITE||s->stage==WAIT_WRITE;write_state(s,sent?"uncertain":"not_sent",sent?PC_WRITE_UNCERTAIN:PC_WRITE_NONE);s->write_pending=0; }s->stopped=1;s->ready=0;report(s); }
    return 0;
}
void plugin_s7_free(plugin_s7 *s) { if(s) { disconnect(s);pc_s7_free(s->core);free(s); } }
int plugin_s7_write_status(plugin_s7 *s,uint64_t id,pc_device_write *out)
{ if(!s||!id||s->request_id!=id)return 0;*out=(pc_device_write){.id=id,.delivery=pc_delivery_parse(s->delivery),.code=s->write_end_code};return 1; }
void plugin_s7_cancel_write(plugin_s7 *s,uint64_t id)
{ if(s&&s->request_id==id&&s->write_pending)problem(s,"设备写回已取消或超时"); }
