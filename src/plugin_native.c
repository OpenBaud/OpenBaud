/* Built-in protocol dispatcher and explicitly writable Modbus master.
 * Connection state stays on the event owner; MQTT uses the shared work queue. */
#include "plugin_native.h"
#include "plugin_mqtt.h"
#include "plugin_http_client.h"
#include "plugin_broker.h"
#include "plugin_modbus_server.h"
#include "plugin_mc.h"
#include "plugin_s7.h"
#include "plugin_ua.h"
#include "dialin.h"
#include "protocol/proto_modbus.h"
#include "protocol/proto_dlt645.h"
#include <arpa/inet.h>
#include <math.h>

#define POINTS 32
struct plugin_native {
    struct dlt645_master *meter;
    plugin_mc *mc;
    plugin_s7 *s7;
    plugin_ua *ua;
    plugin_mqtt *mqtt;
    plugin_http_client *http;
    plugin_broker *broker;
    plugin_modbus_server *server;
    cJSON *definition, *values;
    plugin_native_io io;
    void *owner;
    unsigned char buffer[520];
    size_t used;
    int tcp, unit, handle, index, end, address, quantity, fc, stage;
    unsigned transaction, poll_ms, timeout_ms, gap_ms;
    int local_io;
    int trial,ready,stopped,write_pending,write_sent,write_cancelling,invalid_value;
    unsigned char write_pdu[134];size_t write_size,write_count;unsigned write_indices[POINTS];
    unsigned char write_frame[137];size_t write_frame_size;
    pc_device_write write;uint64_t written_at,observed[POINTS],stamps[POINTS];cJSON *last;
    /* dial-in (docs/94): the engine polls; these describe the device and its connection */
    int dialin,started,online;unsigned port;uint64_t token,online_at,offline_at,heartbeat_at,data_at;cJSON *config;
    char peer[96],reason[96],port_error[96],status[96],waiting[128];
    union {
        struct { int block_first[DIALIN_BLOCKS],block_end[DIALIN_BLOCKS],block_fc[DIALIN_BLOCKS],block_address[DIALIN_BLOCKS]; };
        /* Direct masters stage times with the read rows until the cycle is published. */
        struct { uint64_t mono,wall; } read_time[POINTS];
    };
};
static int dialin_config(const cJSON *,char *,size_t);
static cJSON *dialin_schema(void);
static void dialin_annotate(plugin_native *,cJSON *);
static const cJSON *get(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o,k); }
static const char *str(const cJSON *o, const char *k) { const cJSON *v=get(o,k); return cJSON_IsString(v)?v->valuestring:""; }
static double number(const cJSON *o, const char *k, double fallback) { const cJSON *v=get(o,k); return cJSON_IsNumber(v)?v->valuedouble:fallback; }
static int fail(char *error, size_t size, const char *message) { snprintf(error,size,"%s",message);return 0; }
static int integer(const cJSON *o,const char *k,int lo,int hi) {
    const cJSON *v=get(o,k); return cJSON_IsNumber(v)&&isfinite(v->valuedouble)&&v->valuedouble>=lo&&v->valuedouble<=hi&&floor(v->valuedouble)==v->valuedouble;
}
#include "plugin_local_io.inc"
#include "plugin_dlt645.inc"
static int width(const char *type) { return !strcmp(type,"int32")||!strcmp(type,"uint32")||!strcmp(type,"float32")?2:1; }
static int native_validate(const cJSON *d,char *error,size_t size,int draft)
{
    if(!strcmp(str(d,"protocol"),"dlt645-2007")) return dlt645_points(get(d,"points"),NULL,error,size);
    if(!strcmp(str(d,"protocol"),"local-io")) return local_validate(d,error,size);
    if(!strcmp(str(d,"protocol"),"opcua-client")||!strcmp(str(d,"protocol"),"opcua-server")) return plugin_ua_validate(d,error,size);
    if(!strcmp(str(d,"protocol"),"siemens-s7")) return plugin_s7_validate(d,error,size);
    if(cJSON_IsObject(d)&&!strcmp(str(d,"protocol"),"melsec-mc")) return plugin_mc_validate(d,error,size);
    if(cJSON_IsObject(d)&&(!strcmp(str(d,"protocol"),"modbus-tcp-server")||!strcmp(str(d,"protocol"),"modbus-rtu-slave"))) return plugin_modbus_server_validate(d,error,size);
    if(cJSON_IsObject(d)&&!strcmp(str(d,"protocol"),"mqtt-broker")) return plugin_broker_validate(d,error,size);
    if(!strcmp(str(d,"protocol"),"http-client")) return plugin_http_validate(d,error,size);
    if (cJSON_IsObject(d)&&!strcmp(str(d,"protocol"),"mqtt-client")) return plugin_mqtt_validate(d,error,size,draft);
    if (!cJSON_IsObject(d)|| (strcmp(str(d,"protocol"),"modbus-rtu")&&strcmp(str(d,"protocol"),"modbus-tcp")&&strcmp(str(d,"protocol"),"modbus-dialin")))
        return fail(error,size,"请选择支持的内置协议");
    const cJSON *points=get(d,"points"),*p;
    if (!cJSON_IsArray(points)||cJSON_GetArraySize(points)<1||cJSON_GetArraySize(points)>POINTS)
        return fail(error,size,"点位数量须为 1–32 个");
    int i=0;
    cJSON_ArrayForEach(p,points) {
        const char *key=str(p,"key"),*type=str(p,"type"),*order=str(p,"byteOrder");
        if (!*key||strlen(key)>48||strspn(key,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")!=strlen(key)||
            !*str(p,"name")||strlen(str(p,"name"))>96||strlen(str(p,"unit"))>32)
            return fail(error,size,"点位需要唯一英文标识和名称，单位最长 32 字节");
        for(int j=0;j<i;j++) if(!strcmp(key,str(cJSON_GetArrayItem(points,j),"key")))
            return fail(error,size,"点位标识不能重复");
        if(!integer(p,"function",1,4)||!integer(p,"address",0,65535)||number(p,"address",0)+width(type)>65536)
            return fail(error,size,"功能码须为 01–04，地址使用从 0 开始的协议地址");
        if(strcmp(type,"bool")&&strcmp(type,"int16")&&strcmp(type,"uint16")&&strcmp(type,"int32")&&strcmp(type,"uint32")&&strcmp(type,"float32"))
            return fail(error,size,"不支持的点位数据类型");
        if(number(p,"function",0)<3&&strcmp(type,"bool")) return fail(error,size,"线圈和离散输入须使用 bool 类型");
        if(width(type)==2) {
            if(strcmp(order,"ABCD")&&strcmp(order,"BADC")&&strcmp(order,"CDAB")&&strcmp(order,"DCBA")) return fail(error,size,"32 位数需指定 ABCD/BADC/CDAB/DCBA 字节序");
        } else if(*order&&strcmp(order,"AB")&&strcmp(order,"BA")) return fail(error,size,"16 位数需使用 AB 或 BA 字节序");
        if(get(p,"bit")&&(!integer(p,"bit",0,15)||strcmp(type,"bool")||number(p,"function",0)<3))
            return fail(error,size,"位提取仅用于寄存器 bool 点位，范围 0–15");
        if(!strcmp(type,"bool")&&number(p,"function",0)>=3&&!get(p,"bit")) return fail(error,size,"寄存器 bool 点位需要指定 bit");
        const char *keys[]={"scale","offset"};
        for(unsigned j=0;j<2;j++) if(get(p,keys[j])&&(!cJSON_IsNumber(get(p,keys[j]))||!isfinite(number(p,keys[j],0))||fabs(number(p,keys[j],0))>1e12))
            return fail(error,size,"倍率和偏移必须为有限数值，绝对值不超过 1e12");
        if(draft&&!strcmp(type,"bool")&&(number(p,"scale",1)!=1||number(p,"offset",0)!=0))
            return fail(error,size,"布尔点位不能设置倍率或偏移");
        if((get(p,"writable")&&!cJSON_IsBool(get(p,"writable")))||
           (cJSON_IsTrue(get(p,"writable"))&&
            ((number(p,"function",0)!=1&&number(p,"function",0)!=3)||get(p,"bit")||
             !number(p,"scale",1)||(!strcmp(type,"bool")&&(number(p,"scale",1)!=1||number(p,"offset",0)!=0)))))
            return fail(error,size,"写入仅支持显式开放的线圈或保持寄存器；位提取只读，可写点倍率不能为零");
        i++;
    }
    return 1;
}
int plugin_native_validate(const cJSON *d,char *error,size_t size)
{ return native_validate(d,error,size,0); }
int plugin_native_validate_draft(const cJSON *d,char *error,size_t size)
{ return native_validate(d,error,size,1); }
int plugin_native_config(const cJSON *d,const cJSON *c,char *error,size_t size)
{
    if(!plugin_native_validate(d,error,size))return 0;
    if(!strcmp(str(d,"protocol"),"local-io")) return local_config(c,error,size);
    if(!strcmp(str(d,"protocol"),"opcua-client")||!strcmp(str(d,"protocol"),"opcua-server")) return plugin_ua_config(d,c,error,size);
    if(!strcmp(str(d,"protocol"),"siemens-s7")) return plugin_s7_config(d,c,error,size);
    if(!strcmp(str(d,"protocol"),"melsec-mc")) return plugin_mc_config(d,c,error,size);
    if((!strcmp(str(d,"protocol"),"modbus-tcp-server")||!strcmp(str(d,"protocol"),"modbus-rtu-slave"))) return plugin_modbus_server_config(str(d,"protocol"),c,error,size);
    if(!strcmp(str(d,"protocol"),"mqtt-broker")) return plugin_broker_config(c,error,size);
    if(!strcmp(str(d,"protocol"),"http-client")) return plugin_http_config(c,error,size);
    if(!strcmp(str(d,"protocol"),"mqtt-client")) return plugin_mqtt_config(c,error,size);
    if(!strcmp(str(d,"protocol"),"modbus-dialin")) return dialin_config(c,error,size);
    int tcp=!strcmp(str(d,"protocol"),"modbus-tcp");
    const cJSON *ch=get(get(c,"channels"),"device");
    double poll=number(c,"pollInterval",-1);
    int meter=!strcmp(str(d,"protocol"),"dlt645-2007");
    if(meter) {
        uint8_t address[6];
        if(!pc_dlt645_address(str(c,"meterAddress"),address))
            return fail(error,size,"请填写 1–12 位十进制电表地址，不能使用广播地址");
        if((get(c,"preambleBytes")&&!integer(c,"preambleBytes",0,4))||
           (get(ch,"rs485")&&!cJSON_IsBool(get(ch,"rs485")))||cJSON_IsTrue(get(ch,"listen")))
            return fail(error,size,"请检查唤醒字节数（0–4）和串口参数");
        if(!isfinite(poll)||poll<0.1||poll>3600||!integer(c,"timeoutMs",200,5000))
            return fail(error,size,"请检查采集周期（0.1–3600 秒）和超时（200–5000 毫秒）");
    } else if(!integer(c,"unitId",tcp?0:1,tcp?255:247)||!isfinite(poll)||poll<0.1||poll>3600||!integer(c,"timeoutMs",200,5000))
        return fail(error,size,"请填写有效站号、采集周期（0.1–3600 秒）和超时（200–5000 毫秒）");
    if(cJSON_IsTrue(get(ch,"listen")))return fail(error,size,"内置 Modbus 仅支持主站客户端");
    if(tcp) {
        struct in_addr address;
        if(strcmp(str(ch,"transport"),"tcp")||inet_pton(AF_INET,str(ch,"host"),&address)!=1||!integer(ch,"port",1,65535))
            return fail(error,size,"请填写 Modbus TCP 设备 IPv4 地址和端口");
    } else {
        int baud=integer(ch,"baud",1200,115200)?(int)number(ch,"baud",0):0;
        const char *parity=str(ch,"parity");
        if(strcmp(str(ch,"transport"),"serial")||!*str(ch,"path")||strlen(str(ch,"path"))>128||
           (baud!=1200&&baud!=2400&&baud!=4800&&baud!=9600&&baud!=19200&&baud!=38400&&baud!=57600&&baud!=115200)||
           !integer(ch,"dataBits",8,8)||!integer(ch,"stopBits",1,2)||
           (strcmp(parity,"none")&&strcmp(parity,"even")&&strcmp(parity,"odd")))
            return fail(error,size,"请检查串口、波特率、8 位数据位、校验和停止位");
    }
    return 1;
}
cJSON *plugin_native_schema(const char *protocol)
{
    if(!strcmp(protocol,"local-io")) return cJSON_Parse("{\"type\":\"object\",\"additionalProperties\":false,\"properties\":{\"pollInterval\":{\"type\":\"number\",\"title\":\"采集周期（秒）\",\"minimum\":0.1,\"maximum\":3600,\"default\":1}}}");
    if(!strcmp(protocol,"opcua-client")||!strcmp(protocol,"opcua-server")) return plugin_ua_schema(protocol);
    if(!strcmp(protocol,"siemens-s7")) return plugin_s7_schema();
    if(!strcmp(protocol,"melsec-mc")) return plugin_mc_schema();
    if((!strcmp(protocol,"modbus-tcp-server")||!strcmp(protocol,"modbus-rtu-slave"))) return plugin_modbus_server_schema(protocol);
    if(!strcmp(protocol,"mqtt-broker")) return plugin_broker_schema();
    if(!strcmp(protocol,"http-client")) return plugin_http_schema();
    if(!strcmp(protocol,"mqtt-client")) return plugin_mqtt_schema();
    if(!strcmp(protocol,"modbus-dialin")) return dialin_schema();
    const char *rtu="{\"type\":\"object\",\"title\":\"串口\",\"required\":[\"transport\",\"path\",\"baud\",\"dataBits\",\"parity\",\"stopBits\"],\"properties\":{\"transport\":{\"type\":\"string\",\"title\":\"传输方式\",\"enum\":[\"serial\"],\"default\":\"serial\"},\"path\":{\"type\":\"string\",\"title\":\"串口\",\"format\":\"serial-port\"},\"baud\":{\"type\":\"integer\",\"title\":\"波特率\",\"enum\":[1200,2400,4800,9600,19200,38400,57600,115200],\"default\":9600},\"dataBits\":{\"type\":\"integer\",\"title\":\"数据位\",\"enum\":[8],\"default\":8},\"parity\":{\"type\":\"string\",\"title\":\"校验\",\"enum\":[\"none\",\"even\",\"odd\"],\"default\":\"none\"},\"stopBits\":{\"type\":\"integer\",\"title\":\"停止位\",\"enum\":[1,2],\"default\":1}}}";
    if(!strcmp(protocol,"dlt645-2007")) return dlt645_schema(cJSON_Parse(rtu));
    cJSON *s=cJSON_Parse("{\"type\":\"object\",\"required\":[\"channels\",\"unitId\",\"pollInterval\",\"timeoutMs\"],\"properties\":{\"unitId\":{\"type\":\"integer\",\"title\":\"站号 / Unit ID\",\"minimum\":1,\"maximum\":247,\"default\":1},\"pollInterval\":{\"type\":\"number\",\"title\":\"采集周期（秒）\",\"minimum\":0.1,\"maximum\":3600,\"default\":10},\"timeoutMs\":{\"type\":\"integer\",\"title\":\"响应超时（毫秒）\",\"minimum\":200,\"maximum\":5000,\"default\":1000},\"channels\":{\"type\":\"object\",\"title\":\"连接设置\",\"required\":[\"device\"],\"properties\":{}}}}");
    const char *tcp="{\"type\":\"object\",\"title\":\"网络\",\"required\":[\"transport\",\"host\",\"port\"],\"properties\":{\"transport\":{\"type\":\"string\",\"title\":\"传输方式\",\"enum\":[\"tcp\"],\"default\":\"tcp\"},\"host\":{\"type\":\"string\",\"title\":\"设备 IPv4 地址\"},\"port\":{\"type\":\"integer\",\"title\":\"端口\",\"minimum\":1,\"maximum\":65535,\"default\":502}}}";
    int is_tcp=!strcmp(protocol,"modbus-tcp");
    cJSON *props=cJSON_GetObjectItem(s,"properties"),*unit=cJSON_GetObjectItem(props,"unitId");
    if(is_tcp){cJSON_SetNumberValue(cJSON_GetObjectItem(unit,"minimum"),0);cJSON_SetNumberValue(cJSON_GetObjectItem(unit,"maximum"),255);}
    cJSON *channels=cJSON_GetObjectItem(props,"channels");
    cJSON_AddItemToObject(cJSON_GetObjectItem(channels,"properties"),"device",cJSON_Parse(is_tcp?tcp:rtu));
    return s;
}
int plugin_native_supported(const char *protocol)
{
    return !strcmp(protocol,"local-io")||!strcmp(protocol,"dlt645-2007")||!strcmp(protocol,"opcua-client")||!strcmp(protocol,"opcua-server")||!strcmp(protocol,"siemens-s7")||!strcmp(protocol,"melsec-mc")||!strcmp(protocol,"modbus-rtu")||!strcmp(protocol,"modbus-tcp")||!strcmp(protocol,"modbus-dialin")||!strcmp(protocol,"mqtt-client")||!strcmp(protocol,"http-client")||!strcmp(protocol,"mqtt-broker")||(!strcmp(protocol,"modbus-tcp-server")||!strcmp(protocol,"modbus-rtu-slave"));
}
cJSON *plugin_native_protocols(void)
{
    cJSON *list=cJSON_CreateArray();
    const char *ids[]={"modbus-rtu","modbus-tcp","modbus-dialin","mqtt-client","mqtt-broker","http-client","modbus-tcp-server","modbus-rtu-slave","melsec-mc","siemens-s7","opcua-client","opcua-server","local-io","dlt645-2007"};
    const char *names[]={"Modbus RTU（串口）","Modbus TCP（网络）","Modbus RTU over TCP","MQTT Client","MQTT Broker","HTTP/HTTPS Client","Modbus TCP Server","Modbus RTU Slave","MELSEC MC（3E TCP）","Siemens S7（经典 TCP）","OPC UA Client","OPC UA Server","本机数字量 I/O","DL/T 645-2007"};
    for(unsigned i=0;i<sizeof(ids)/sizeof(*ids);i++) {
        cJSON *p=cJSON_CreateObject(); cJSON_AddStringToObject(p,"id",ids[i]); cJSON_AddStringToObject(p,"name",names[i]);
        cJSON_AddStringToObject(p,"connection",!strcmp(ids[i],"local-io")?"local":!strcmp(ids[i],"modbus-rtu")||!strcmp(ids[i],"dlt645-2007")||!strcmp(ids[i],"modbus-rtu-slave")?"serial":"network");
        cJSON_AddItemToObject(p,"configSchema",plugin_native_schema(ids[i])); cJSON_AddItemToArray(list,p);
    }
    return list;
}
cJSON *plugin_native_tools(const char *protocol)
{
    cJSON *tools=cJSON_Parse("[{\"name\":\"read_status\",\"description\":\"读取最近协议状态及数据；不触发新请求\",\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}]");
    if(!strcmp(protocol,"modbus-tcp")||!strcmp(protocol,"modbus-rtu")||!strcmp(protocol,"modbus-dialin")) cJSON_AddItemToArray(tools,cJSON_Parse("{\"name\":\"modbus_write\",\"description\":\"向显式可写的同一区域连续完整点位发送一次写命令；value 为工程量，bool 用 0/1。accepted 仅表示排队，须查看 lastWrite 和真实读回；断线或超时不自动重发。\",\"inputSchema\":{\"type\":\"object\",\"required\":[\"values\"],\"properties\":{\"values\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":32,\"items\":{\"type\":\"object\",\"required\":[\"key\",\"value\"],\"properties\":{\"key\":{\"type\":\"string\"},\"value\":{\"type\":\"number\"}}}}}}}"));
    if(!strcmp(protocol,"mqtt-client")) cJSON_AddItemToArray(tools,cJSON_Parse("{\"name\":\"mqtt_publish\",\"description\":\"向已配置发布主题发送消息；accepted 只表示已排队，QoS 1 的确认在运行状态中查看\",\"inputSchema\":{\"type\":\"object\",\"required\":[\"key\",\"payload\"],\"properties\":{\"key\":{\"type\":\"string\",\"maxLength\":48},\"payload\":{\"type\":\"string\",\"maxLength\":10924},\"encoding\":{\"type\":\"string\",\"enum\":[\"utf8\",\"base64\"]}}}}"));
    if(!strcmp(protocol,"mqtt-client")) cJSON_AddItemToArray(tools,cJSON_Parse("{\"name\":\"mqtt_write\",\"description\":\"向可写的 MQTT 消息点位写入：按点位的消息模板发布到它的发布主题；value 为工程量，开关量用 0/1。accepted 只表示已发出；须查看 read_status.lastWrite：device_confirmed 表示设备已在订阅消息里报告了写入值，not_confirmed 表示 Broker 已收到但设备没有确认，uncertain 表示交付结果不确定。不自动重发。\",\"inputSchema\":{\"type\":\"object\",\"required\":[\"values\"],\"properties\":{\"values\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":8,\"items\":{\"type\":\"object\",\"required\":[\"key\",\"value\"],\"properties\":{\"key\":{\"type\":\"string\",\"maxLength\":48},\"value\":{\"type\":\"number\"}}}}}}}"));
    if((!strcmp(protocol,"modbus-tcp-server")||!strcmp(protocol,"modbus-rtu-slave"))) cJSON_AddItemToArray(tools,cJSON_Parse("{\"name\":\"set_values\",\"description\":\"原子更新网关本地点位（包括输入区），bool 使用 0/1；不向下游 PLC 写入，采集来源不可修改\",\"inputSchema\":{\"type\":\"object\",\"required\":[\"values\"],\"properties\":{\"values\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":128,\"items\":{\"type\":\"object\",\"required\":[\"key\",\"value\"],\"properties\":{\"key\":{\"type\":\"string\",\"maxLength\":48},\"value\":{\"type\":\"number\"}}}}}}}"));
    if(!strcmp(protocol,"melsec-mc")) cJSON_AddItemToArray(tools,cJSON_Parse("{\"name\":\"mc_write\",\"description\":\"向显式可写的同一区域连续点位发送一次 MC 写请求；value 为换算后的数值，bool 用 0/1。accepted 仅表示排队；通过 read_status.lastWrite 核对 PLC 确认或不确定结果，超时不自动重发。\",\"inputSchema\":{\"type\":\"object\",\"required\":[\"values\"],\"properties\":{\"values\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":32,\"items\":{\"type\":\"object\",\"required\":[\"key\",\"value\"],\"properties\":{\"key\":{\"type\":\"string\",\"maxLength\":48},\"value\":{\"type\":\"number\"}}}}}}}"));
    if(!strcmp(protocol,"siemens-s7")) cJSON_AddItemToArray(tools,cJSON_Parse("{\"name\":\"s7_write\",\"description\":\"向显式可写的同一区域及 DB 连续字节点位发送一次 S7 写请求；value 为换算后的数值，bool 用 0/1 且每次仅一个位点，I 区只读。accepted 仅表示排队；通过 read_status.lastWrite 核对 PLC 确认或不确定结果，超时不自动重发。\",\"inputSchema\":{\"type\":\"object\",\"required\":[\"values\"],\"properties\":{\"values\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":32,\"items\":{\"type\":\"object\",\"required\":[\"key\",\"value\"],\"properties\":{\"key\":{\"type\":\"string\",\"maxLength\":48},\"value\":{\"type\":\"number\"}}}}}}}"));
    if(!strcmp(protocol,"opcua-client")||!strcmp(protocol,"opcua-server")) { cJSON *t=cJSON_Parse("{\"description\":\"写入显式开放的数值节点，默认只读；accepted 表示排队，须核对 read_status.lastWrite 和真实读回，断线不自动重发\",\"inputSchema\":{\"type\":\"object\",\"required\":[\"values\"],\"properties\":{\"values\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":32,\"items\":{\"type\":\"object\",\"required\":[\"key\",\"value\"],\"properties\":{\"key\":{\"type\":\"string\"},\"value\":{\"type\":\"number\"}}}}}}}");cJSON_AddStringToObject(t,"name",!strcmp(protocol,"opcua-server")?"opcua_set_values":"opcua_write");cJSON_AddItemToArray(tools,t); }
    if(!strcmp(protocol,"opcua-client")) cJSON_AddItemToArray(tools,cJSON_Parse("{\"name\":\"opcua_browse\",\"description\":\"浏览已认证服务器的节点；结果见 read_status.browse，可继续下一页，不写入设备\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"nodeId\":{\"type\":\"string\",\"default\":\"i=85\"},\"next\":{\"type\":\"boolean\",\"default\":false}}}}"));
    if(!strcmp(protocol,"local-io")) cJSON_AddItemToArray(tools,cJSON_Parse("{\"name\":\"local_io_write\",\"description\":\"Set one DO output level and read it back. DI1 and DI2 are read-only. output_verified confirms the GPIO level.\",\"inputSchema\":{\"type\":\"object\",\"required\":[\"values\"],\"properties\":{\"values\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":1,\"items\":{\"type\":\"object\",\"required\":[\"key\",\"value\"],\"properties\":{\"key\":{\"type\":\"string\",\"enum\":[\"DO1\",\"DO2\"]},\"value\":{\"type\":\"integer\",\"enum\":[0,1]}}}}}}}"));
    return tools;
}
static unsigned crc(const unsigned char *b,size_t size)
{
    unsigned c=65535;
    while(size--){c^=*b++;for(int i=0;i<8;i++)c=c&1?(c>>1)^0xa001:c>>1;}
    return c;
}
static void disconnect(plugin_native *n) { if(n->handle>0)n->io.close(n->owner,n->handle);n->handle=0;n->used=0; }
#include "plugin_modbus_master.inc"
/* Rows below n->index were read in this cycle; the rest carry the read failure. */
static void master_observe(plugin_native *n)
{
    if(!n->io.observe) return;
    plugin_observation rows[POINTS];size_t count=0;uint64_t now=(uint64_t)gw_now_ms();
    for(int i=0;i<cJSON_GetArraySize(n->values)&&count<POINTS;i++) {
        const cJSON *row=cJSON_GetArrayItem(n->values,i),*v=get(row,"value");int valid=cJSON_IsNumber(v)||cJSON_IsBool(v);
        rows[count++]=(plugin_observation){.key=str(row,"key"),.has_value=valid,.value=cJSON_IsBool(v)?cJSON_IsTrue(v):valid?v->valuedouble:0,
            .quality=valid&&!strcmp(str(row,"status"),"ok")?PC_VALUE_GOOD:PC_VALUE_BAD,.mono_ms=i<n->index&&n->observed[i]?n->observed[i]:now};
    }
    if(count) n->io.observe(n->owner,rows,count);
}
static void cycle(plugin_native *n,const char *error)
{
    if(n->stage==5||n->stage==6) {
        /* The write transport failed. Invalidate the cache without recording a read. */
        disconnect(n);n->ready=0;
        cJSON *row;
        cJSON_ArrayForEach(row,get(n->last,"channels")) {
            master_property(row,"quality",cJSON_CreateString("stale"));
            master_property(row,"status",cJSON_CreateString(error));
        }
        master_property(n->last,"ok",cJSON_CreateBool(0));
        n->io.status(n->owner,error);
        master_write_failed(n);
        n->stage=0;n->io.timer(n->owner,n->poll_ms);
        return;
    }
    if(!n->values) { n->values=cJSON_CreateArray();n->index=0; }
    if(error) {
        master_write_failed(n);n->ready=0;
        n->io.status(n->owner,error);disconnect(n);
        const cJSON *points=get(n->definition,"points");
        for(int i=n->index;i<cJSON_GetArraySize(points);i++) {
            const cJSON *p=cJSON_GetArrayItem(points,i);cJSON *v=cJSON_CreateObject();
            cJSON_AddStringToObject(v,"key",str(p,"key"));cJSON_AddStringToObject(v,"name",str(p,"name"));
            cJSON_AddNullToObject(v,"value");cJSON_AddStringToObject(v,"unit",str(p,"unit"));cJSON_AddStringToObject(v,"status",error);
            cJSON_AddItemToArray(n->values,v);
        }
    } else n->io.status(n->owner,n->invalid_value?"数值无效":"");
    for(int i=0;i<n->index;i++) {
        n->observed[i]=n->read_time[i].mono;
        n->stamps[i]=n->read_time[i].wall;
    }
    if(n->stage!=0) master_observe(n);  /* idle disconnect is a status update */
    cJSON *sample=cJSON_CreateObject();
    cJSON_AddStringToObject(sample,"protocol",str(n->definition,"protocol"));
    cJSON_AddBoolToObject(sample,"ok",!error&&!n->invalid_value);cJSON_AddNumberToObject(sample,"timestamp",time(NULL));
    cJSON_AddItemToObject(sample,"channels",n->values);n->values=NULL;
    cJSON_Delete(n->last);n->last=sample;if(!error)n->ready=1;
    n->io.publish(n->owner,master_sample(n));n->stage=0;n->io.timer(n->owner,n->write_pending?n->gap_ms:n->poll_ms);
}
static void send_request(plugin_native *n)
{
    const cJSON *points=get(n->definition,"points"),*p=cJSON_GetArrayItem(points,n->index);
    n->fc=(int)number(p,"function",3);n->address=(int)number(p,"address",0);
    n->quantity=n->fc<3?1:width(str(p,"type"));n->end=n->index+1;
    /* Only merge explicitly contiguous points; never probe undocumented gaps. */
    while(n->end<cJSON_GetArraySize(points)) {
        const cJSON *next=cJSON_GetArrayItem(points,n->end);int w=n->fc<3?1:width(str(next,"type"));
        if(number(next,"function",0)!=n->fc||number(next,"address",0)!=n->address+n->quantity||n->quantity+w>(n->fc<3?2000:125))break;
        n->quantity+=w;n->end++;
    }
    unsigned char b[12];size_t off=n->tcp?6:0;
    b[off]=(unsigned char)n->unit;b[off+1]=(unsigned char)n->fc;b[off+2]=(unsigned char)(n->address>>8);b[off+3]=(unsigned char)n->address;
    b[off+4]=(unsigned char)(n->quantity>>8);b[off+5]=(unsigned char)n->quantity;
    size_t size;
    if(n->tcp){n->transaction=(n->transaction+1)&65535;b[0]=n->transaction>>8;b[1]=n->transaction;b[2]=b[3]=b[4]=0;b[5]=6;size=12;}
    else {unsigned c=crc(b,6);b[6]=c;b[7]=c>>8;size=8;}
    n->used=0;n->stage=2;
    if(n->io.send(n->owner,n->handle,b,size))cycle(n,"发送失败");
    else n->io.timer(n->owner,5000);
}
/* One point's engineering value from a read block that starts at base (shared with dial-in). */
static double point_value(const cJSON *p,int fc,int base,const unsigned char *b)
{
    const char *type=str(p,"type"),*order=str(p,"byteOrder");
    int address=(int)number(p,"address",0)-base;double value;
        if(fc<3)value=(b[address/8]>>(address%8))&1;
        else {
            const unsigned char *s=b+address*2;unsigned char v[4]={0};int w=width(type)*2;
            for(int j=0;j<w;j++)v[j]=s[j];
            if(!strcmp(order,"BA")||!strcmp(order,"BADC")||!strcmp(order,"DCBA"))for(int j=0;j<w;j+=2){unsigned char t=v[j];v[j]=v[j+1];v[j+1]=t;}
            if(w==4&&(!strcmp(order,"CDAB")||!strcmp(order,"DCBA"))){unsigned char t=v[0];v[0]=v[2];v[2]=t;t=v[1];v[1]=v[3];v[3]=t;}
            uint32_t bits=(uint32_t)v[0]<<8|v[1];
            if(w==4)bits=bits<<16|(uint32_t)v[2]<<8|v[3];
            if(!strcmp(type,"float32")){float f;memcpy(&f,&bits,4);value=f;}
            else if(!strcmp(type,"int32")){int32_t x;memcpy(&x,&bits,4);value=x;}
            else if(!strcmp(type,"int16"))value=bits&0x8000?(double)bits-65536:bits;
            else if(!strcmp(type,"bool"))value=(bits>>(unsigned)number(p,"bit",0))&1;
            else value=bits;
        }
        if(strcmp(type,"bool"))value=value*number(p,"scale",1)+number(p,"offset",0);
    return value;
}
static void decode(plugin_native *n,const unsigned char *b)
{
    const cJSON *points=get(n->definition,"points");
    uint64_t mono=(uint64_t)gw_now_ms(),wall=gw_wall_ms();
    for(int i=n->index;i<n->end;i++) {
        const cJSON *p=cJSON_GetArrayItem(points,i);const char *type=str(p,"type");
        double value=point_value(p,n->fc,n->address,b);
        cJSON *v=cJSON_CreateObject();cJSON_AddStringToObject(v,"key",str(p,"key"));cJSON_AddStringToObject(v,"name",str(p,"name"));
        if(!isfinite(value)){cJSON_AddNullToObject(v,"value");n->invalid_value=1;}
        else if(!strcmp(type,"bool"))cJSON_AddBoolToObject(v,"value",value!=0);
        else cJSON_AddNumberToObject(v,"value",value);
        cJSON_AddStringToObject(v,"unit",str(p,"unit"));cJSON_AddStringToObject(v,"status",isfinite(value)?"ok":"数值无效");cJSON_AddItemToArray(n->values,v);
        n->read_time[i].mono=mono;n->read_time[i].wall=wall;
    }
    n->index=n->end;
    if(n->index>=cJSON_GetArraySize(points))cycle(n,NULL);
    else {n->stage=4;n->io.timer(n->owner,n->gap_ms);}
}
#include "plugin_dialin.inc"
plugin_native *plugin_native_new(const cJSON *d,const cJSON *c,plugin_native_io io,void *owner,const char *id,int trial)
{
    plugin_native *n=calloc(1,sizeof(*n));if(!n)return NULL;
    if(!strcmp(str(d,"protocol"),"dlt645-2007")) {
        n->io=io;n->owner=owner;n->trial=trial;
        if(!dlt645_init(n,d,c)) { free(n);return NULL; }
        return n;
    }
    if(!strcmp(str(d,"protocol"),"local-io")) {
        n->local_io=1;n->io=io;n->owner=owner;n->trial=trial;
        n->poll_ms=(unsigned)(number(c,"pollInterval",1)*1000);
        return n;
    }
    if(!strcmp(str(d,"protocol"),"opcua-client")||!strcmp(str(d,"protocol"),"opcua-server")) { n->ua=plugin_ua_new(d,c,io,owner,trial);if(!n->ua) { free(n);return NULL; }return n; }
    if(!strcmp(str(d,"protocol"),"melsec-mc")) { n->mc=plugin_mc_new(d,c,io,owner,trial);if(!n->mc) { free(n);return NULL; }return n; }
    if(!strcmp(str(d,"protocol"),"siemens-s7")) { n->s7=plugin_s7_new(d,c,io,owner,trial);if(!n->s7) { free(n);return NULL; }return n; }
    if((!strcmp(str(d,"protocol"),"modbus-tcp-server")||!strcmp(str(d,"protocol"),"modbus-rtu-slave"))) {
        n->server=plugin_modbus_server_new(str(d,"protocol"),c,io,owner,trial);if(!n->server) { free(n);return NULL; }return n;
    }
    if(!strcmp(str(d,"protocol"),"mqtt-broker")) {
        n->broker=plugin_broker_new(c,io,owner,trial);if(!n->broker) { free(n);return NULL; }return n;
    }
    if(!strcmp(str(d,"protocol"),"http-client")) {
        n->http=plugin_http_new(c,io,owner,id,trial);
        if(!n->http){free(n);return NULL;}
        return n;
    }
    if(!strcmp(str(d,"protocol"),"mqtt-client")) {
        n->mqtt=plugin_mqtt_new(d,c,io,owner,id,trial);
        if(!n->mqtt) { free(n); return NULL; } return n;
    }
    n->definition=cJSON_CreateObject();   /* only what the master reads, not the whole manifest per device */
    if(n->definition){cJSON_AddStringToObject(n->definition,"protocol",str(d,"protocol"));cJSON_AddItemToObject(n->definition,"points",cJSON_Duplicate(get(d,"points"),1));}
    n->io=io;n->owner=owner;n->trial=trial;n->tcp=!strcmp(str(d,"protocol"),"modbus-tcp");
    if(!strcmp(str(d,"protocol"),"modbus-dialin")) {
        n->dialin=1;n->token=dialin_token();n->config=cJSON_Duplicate(c,1);n->port=(unsigned)number(get(get(c,"channels"),"device"),"port",1502);
    }
    n->unit=(int)number(c,"unitId",1);n->poll_ms=(unsigned)(number(c,"pollInterval",10)*1000);n->timeout_ms=(unsigned)number(c,"timeoutMs",1000);
    double baud=number(get(get(c,"channels"),"device"),"baud",9600);
    n->gap_ms=n->tcp?1:(unsigned)ceil(38500/baud)+1;
    return n;
}
void plugin_native_free(plugin_native *n) { if(n){if(n->dialin&&n->started&&!n->trial)dialin_detach(n->token);cJSON_Delete(n->config);free(n->meter);plugin_ua_free(n->ua);plugin_s7_free(n->s7);plugin_mc_free(n->mc);plugin_http_free(n->http);plugin_mqtt_free(n->mqtt);plugin_broker_free(n->broker);plugin_modbus_server_free(n->server);cJSON_Delete(n->definition);cJSON_Delete(n->values);cJSON_Delete(n->last);free(n);} }
void plugin_native_complete(plugin_native *n,plugin_work_item *item) { if(n&&n->ua) plugin_ua_complete(n->ua,item);else if(n&&n->mqtt) plugin_mqtt_complete(n->mqtt,item); }
int plugin_native_stop(plugin_native *n) { if(n&&(n->local_io||n->meter)){n->stopped=1;return 0;} if(n&&n->ua) return plugin_ua_stop(n->ua); if(n&&n->s7) return plugin_s7_stop(n->s7); if(n&&n->mc) return plugin_mc_stop(n->mc); if(n&&n->broker) return plugin_broker_stop(n->broker);if(n&&n->definition){master_write_failed(n);n->stopped=1;if(n->dialin&&n->started&&!n->trial){dialin_detach(n->token);n->started=0;}}return n&&n->mqtt?plugin_mqtt_stop(n->mqtt):0; }
void plugin_native_flush(plugin_native *n) { if(n&&n->mqtt) plugin_mqtt_flush(n->mqtt); }
size_t plugin_native_goodbye(plugin_native *n,uint8_t *out,size_t cap,int *handle) { *handle=0; return n&&n->mqtt?plugin_mqtt_goodbye(n->mqtt,out,cap,handle):0; }
int plugin_native_fd(const plugin_native *n) { return n&&n->ua?plugin_ua_fd(n->ua):n&&n->server?plugin_modbus_server_fd(n->server):-1; }
int plugin_native_http_resolve(plugin_native *n,const cJSON *req)
{
    return n&&n->http?plugin_http_resolve(n->http,req):404;
}
int plugin_native_call(plugin_native *n,const char *tool,const cJSON *arguments,cJSON **out) {
    if(n&&n->meter) {
        if(strcmp(tool,"read_status"))return 404;
        *out=n->last?cJSON_Duplicate(n->last,1):cJSON_CreateObject();
        return 0;
    }
    if(n&&n->local_io)return local_call(n,tool,arguments,out);
    if(n&&n->ua) return plugin_ua_call(n->ua,tool,arguments,out);
    if(n&&n->s7) return plugin_s7_call(n->s7,tool,arguments,out);
    if(n&&n->mc) return plugin_mc_call(n->mc,tool,arguments,out);
    if(n&&n->server) return plugin_modbus_server_call(n->server,tool,arguments,out);
    if(n&&n->broker) return plugin_broker_call(n->broker,tool,out);
    if(n&&n->http)return 404; /* read_status is served from the runtime snapshot. */
    if(n&&n->mqtt)return plugin_mqtt_call(n->mqtt,tool,arguments,out);
    return n?master_call(n,tool,arguments,out):404;
}
int plugin_native_write(plugin_native *n,const pc_device_value *values,size_t count,uint64_t *id)
{
    if(!n||n->meter||n->server||n->broker||n->http||!count||count>PC_DEVICE_WRITE_MAX)return 2;
    cJSON *args=cJSON_CreateObject(),*rows=cJSON_AddArrayToObject(args,"values"),*out=NULL;
    for(size_t i=0;i<count;i++) { cJSON *row=cJSON_CreateObject();cJSON_AddStringToObject(row,"key",values[i].key);cJSON_AddNumberToObject(row,"value",values[i].value);if(values[i].float32)cJSON_AddBoolToObject(row,"_float32",1);cJSON_AddItemToArray(rows,row); }
    int code=plugin_native_call(n,n->local_io?"local_io_write":n->mqtt?"mqtt_write":n->mc?"mc_write":n->s7?"s7_write":n->ua?"opcua_write":"modbus_write",args,&out);
    int accepted=(code==0||code==200)&&cJSON_IsTrue(get(out,"accepted"));
    if(accepted)*id=(uint64_t)number(out,"requestId",0);
    cJSON_Delete(args);cJSON_Delete(out);return accepted&&*id?0:code==409||code==429?6:code==404?2:3;
}
int plugin_native_write_status(plugin_native *n,uint64_t id,pc_device_write *out)
{
    if(!n)return 0;
    if(n->mc)return plugin_mc_write_status(n->mc,id,out);
    if(n->s7)return plugin_s7_write_status(n->s7,id,out);
    if(n->ua)return plugin_ua_write_status(n->ua,id,out);
    if(n->mqtt)return plugin_mqtt_write_status(n->mqtt,id,out);
    if((n->local_io||n->definition)&&id&&n->write.id==id){*out=n->write;return 1;}
    return 0;
}
void plugin_native_write_complete(plugin_native *n,uint64_t id,const pc_device_write *out,const plugin_native *source)
{
    if(!n)return;
    /* Only a Modbus master, including dial-in, owns a master point definition. */
    if(n->server)plugin_modbus_server_write_complete(n->server,id,out,source && source->definition);
    else if(n->ua)plugin_ua_write_complete(n->ua,id,out);
    else if(n->mqtt)plugin_mqtt_write_complete(n->mqtt,id,out);
}
void plugin_native_cancel_write(plugin_native *n,uint64_t id)
{
    if(!n)return;
    if(n->mc)plugin_mc_cancel_write(n->mc,id);
    else if(n->s7)plugin_s7_cancel_write(n->s7,id);
    else if(n->ua)plugin_ua_cancel_write(n->ua,id);
    else if(n->mqtt)plugin_mqtt_cancel_write(n->mqtt,id);
    else if(n->definition&&n->write.id==id&&n->write_pending) {
        if(n->dialin) {
            /* The engine alone knows if it can still remove the queued write. */
            if(!n->write_cancelling) n->write_cancelling=dialin_cancel(n->token,id)==0;
        } else if(n->write_sent) cycle(n,"写入已取消，结果不确定");
        else master_write_failed(n);  /* an in-flight read may finish normally */
    }
}
void plugin_native_event(plugin_native *n,int event,const void *data,size_t length)
{
    if(n->meter) { dlt645_event(n,event,data,length);return; }
    if(n->local_io) { if(event==4&&!n->stopped)local_sample(n,1);return; }
    if(n->ua) { plugin_ua_event(n->ua,event);return; }
    if(n->s7) { plugin_s7_event(n->s7,event,data,length);return; }
    if(n->mc) { plugin_mc_event(n->mc,event,data,length);return; }
    if(n->server) { plugin_modbus_server_event(n->server,event);return; }
    if(n->broker) { plugin_broker_event(n->broker,event);return; }
    if(n->http) { if(event==4)plugin_http_tick(n->http);return; }
    if(n->mqtt) { plugin_mqtt_event(n->mqtt,event,data,length); return; }
    if(n->dialin) { if(event==4&&!n->started)dialin_begin(n);return; }
    if(event==4) {
        if(n->stage==4){send_request(n);return;}
        if(n->stage){cycle(n,"设备响应超时");return;}
        if(n->write_pending&&n->handle>0) {
            if(!master_send_write(n))cycle(n,"写请求发送失败");
            return;
        }
        n->index=0;n->invalid_value=0;n->values=cJSON_CreateArray();
        if(n->handle>0)send_request(n);
        else {n->stage=1;n->handle=n->io.open(n->owner);if(n->handle<=0)cycle(n,"连接失败：请检查参数或端口占用");else n->io.timer(n->owner,5000);}
    } else if(event==1&&n->stage==1)send_request(n);
    else if(event==3) {
        n->handle=0;n->used=0;
        cycle(n,"连接已断开");
    } else if(event==5&&(n->stage==2||n->stage==5)){n->stage=n->stage==5?6:3;n->io.timer(n->owner,n->timeout_ms);}
    else if(event==2&&(n->stage==3||n->stage==6)) {
        if(length>sizeof(n->buffer)-n->used){cycle(n,"响应报文过长");return;}
        memcpy(n->buffer+n->used,data,length);n->used+=length;
        while(n->used>=(n->tcp?8u:3u)) {
            unsigned char *b=n->buffer;size_t off=n->tcp?6:0,total;
            if(!n->tcp&&n->stage==6&&n->write_frame_size) {
                size_t echoed=n->used<n->write_frame_size?n->used:n->write_frame_size;
                if(!memcmp(b,n->write_frame,echoed)) {
                    if(echoed<n->write_frame_size)return;
                    n->write_frame_size=0;
                    memmove(b,b+echoed,n->used-echoed);n->used-=echoed;continue;
                }
            }
            if(n->tcp){size_t len=(size_t)b[4]*256+b[5];if(b[2]||b[3]||len<3||len>254){cycle(n,"MBAP 报文无效");return;}total=6+len;}
            else if(b[0]!=n->unit||(b[1]!=(n->stage==6?n->write_pdu[0]:n->fc)&&b[1]!=((n->stage==6?n->write_pdu[0]:n->fc)|128))){memmove(b,b+1,--n->used);continue;}
            else total=(b[1]&128)?5:n->stage==6?8:5u+b[2];
            if(n->used<total)return;
            if(!n->tcp&&crc(b,total)){memmove(b,b+1,--n->used);continue;}
            int match=(!n->tcp||((unsigned)b[0]*256+b[1]==n->transaction))&&b[off]==n->unit;
            if(match){
                if(n->stage==6) {
                    unsigned fc=n->write_pdu[0];
                    if(b[off+1]==(fc|128)&&total==off+3+(n->tcp?0:2))
                        master_write_result(n,PC_DELIVERY_REJECTED,b[off+2]);
                    else if(total==off+6+(n->tcp?0:2)&&!memcmp(b+off+1,n->write_pdu,5))
                        master_write_result(n,PC_DELIVERY_ACKNOWLEDGED,0);
                    else { cycle(n,"写入应答与请求不匹配");return; }
                    n->used=0;n->stage=0;n->io.timer(n->owner,n->gap_ms);return;
                }
                if(b[off+1]==(n->fc|128)){char message[64];snprintf(message,sizeof(message),"Modbus 异常码 %u",b[off+2]);cycle(n,message);return;}
                size_t expected=n->fc<3?(size_t)(n->quantity+7)/8:(size_t)n->quantity*2;
                if(b[off+1]!=n->fc||b[off+2]!=expected||total!=off+3+expected+(n->tcp?0:2)){cycle(n,"响应功能码或长度不匹配");return;}
                decode(n,b+off+3);n->used=0;return;
            }
            memmove(b,b+total,n->used-total);n->used-=total;
        }
    }
}
