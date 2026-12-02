/* Dial-in devices (docs/94): dialin.c owns sockets, registration and polling for every device; this
 * half turns its results into the same samples, observations and write states as the Modbus master,
 * so cards, history, MQTT reports and platform control treat both alike. Included by plugin_native.c. */
static int dialin_config(const cJSON *c,char *error,size_t size)
{
    const cJSON *ch=get(get(c,"channels"),"device"),*heartbeat=get(ch,"heartbeat");double poll=number(c,"pollInterval",-1);
    unsigned char reg[DIALIN_REG_MAX],hb[DIALIN_HEARTBEAT_MAX];
    if(!integer(c,"unitId",1,247)||!isfinite(poll)||poll<0.1||poll>3600||!integer(c,"timeoutMs",200,10000))
        return fail(error,size,"请填写有效站号（1–247）、采集周期（0.1–3600 秒）和超时（200–10000 毫秒）");
    if(strcmp(str(ch,"transport"),"dialin")||!integer(ch,"port",1,65535)) return fail(error,size,"请填写设备连入的监听端口（1–65535）");
    if(!cJSON_IsString(get(ch,"registration"))||dialin_bytes(str(ch,"registration"),reg,sizeof(reg))<1)
        return fail(error,size,"注册包须为 1–256 字节；十六进制请写成 hex:44 45 56");
    int m=heartbeat?dialin_bytes(cJSON_IsString(heartbeat)?heartbeat->valuestring:NULL,hb,sizeof(hb)):0;
    if(m<0) return fail(error,size,"心跳包最长 64 字节；十六进制请写成 hex:FE");
    if(m>0&&hb[0]==(unsigned char)number(c,"unitId",1)) return fail(error,size,"心跳包的第一个字节不能等于站号，否则无法和设备应答区分");
    return 1;
}
static cJSON *dialin_schema(void)
{
    return cJSON_Parse("{\"type\":\"object\",\"required\":[\"channels\",\"unitId\",\"pollInterval\",\"timeoutMs\"],\"properties\":{"
        "\"unitId\":{\"type\":\"integer\",\"title\":\"站号 / Unit ID\",\"minimum\":1,\"maximum\":247,\"default\":1},"
        "\"pollInterval\":{\"type\":\"number\",\"title\":\"采集周期（秒）\",\"minimum\":0.1,\"maximum\":3600,\"default\":10},"
        "\"timeoutMs\":{\"type\":\"integer\",\"title\":\"响应超时（毫秒）\",\"minimum\":200,\"maximum\":10000,\"default\":3000},"
        "\"channels\":{\"type\":\"object\",\"title\":\"连接设置\",\"required\":[\"device\"],\"properties\":{\"device\":{\"type\":\"object\",\"title\":\"设备连入\","
        "\"required\":[\"transport\",\"port\",\"registration\"],\"properties\":{"
        "\"transport\":{\"type\":\"string\",\"title\":\"传输方式\",\"enum\":[\"dialin\"],\"enumNames\":[\"设备主动连入\"],\"default\":\"dialin\"},"
        "\"port\":{\"type\":\"integer\",\"title\":\"监听端口\",\"minimum\":1,\"maximum\":65535,\"default\":1502},"
        "\"registration\":{\"type\":\"string\",\"title\":\"注册包\",\"format\":\"dialin-bytes\",\"maxLength\":800},"
        "\"heartbeat\":{\"type\":\"string\",\"title\":\"心跳包（可选）\",\"format\":\"dialin-bytes\",\"maxLength\":200}}}}}}}");
}
/* Same merge rule as the master's send_request: only explicitly contiguous points of one function. */
static void dialin_blocks(plugin_native *n,dialin_device *dev)
{
    const cJSON *points=get(n->definition,"points");int count=cJSON_GetArraySize(points);dev->blocks=0;
    for(int i=0;i<count&&dev->blocks<DIALIN_BLOCKS;) {
        const cJSON *p=cJSON_GetArrayItem(points,i);int fc=(int)number(p,"function",3),address=(int)number(p,"address",0),quantity=fc<3?1:width(str(p,"type")),end=i+1;
        while(end<count) {
            const cJSON *next=cJSON_GetArrayItem(points,end);int w=fc<3?1:width(str(next,"type"));
            if(number(next,"function",0)!=fc||number(next,"address",0)!=address+quantity||quantity+w>(fc<3?2000:125))break;
            quantity+=w;end++;
        }
        n->block_first[dev->blocks]=i;n->block_end[dev->blocks]=end;n->block_fc[dev->blocks]=fc;n->block_address[dev->blocks]=address;
        dev->block[dev->blocks++]=(dialin_block){(unsigned char)fc,(unsigned short)address,(unsigned short)quantity};i=end;
    }
}
static void dialin_annotate(plugin_native *n,cJSON *sample)
{
    cJSON *c=cJSON_CreateObject();
    cJSON_AddStringToObject(c,"state",n->online?"online":n->online_at?"offline":"never");
    cJSON_AddNumberToObject(c,"port",n->port);
    cJSON_AddStringToObject(c,"peer",n->online?n->peer:"");
    cJSON_AddNumberToObject(c,"sinceMs",(double)(n->online?n->online_at:n->offline_at));
    cJSON_AddNumberToObject(c,"heartbeatMs",(double)n->heartbeat_at);
    cJSON_AddNumberToObject(c,"dataMs",(double)n->data_at);   /* last reading actually received, 0 = none yet */
    cJSON_AddStringToObject(c,"reason",n->online?"":n->reason);
    cJSON_AddStringToObject(c,"portError",n->port_error);
    master_property(sample,"connection",c);
    if(!get(sample,"protocol")) cJSON_AddStringToObject(sample,"protocol","modbus-dialin");
}
/* The device line: a port problem first, then the last cycle's problem while online, else why it is away. */
static const char *dialin_waiting(plugin_native *n)
{
    if(*n->port_error) return n->port_error;
    if(n->online) return n->status;
    if(n->online_at) snprintf(n->waiting,sizeof(n->waiting),"设备未连入：%s",n->reason);
    else snprintf(n->waiting,sizeof(n->waiting),"等待设备连入（端口 %u）",n->port);
    return n->waiting;
}
/* Rows for every point, value kept, quality "stale": an offline device never looks current. */
static void dialin_rows(plugin_native *n,const char *status,int keep)
{
    const cJSON *points=get(n->definition,"points"),*p;cJSON *rows=cJSON_CreateArray();const cJSON *old=get(n->last,"channels");int i=0;
    cJSON_ArrayForEach(p,points) {
        const cJSON *prior=cJSON_GetArrayItem(old,i++),*v=get(prior,"value");cJSON *row=cJSON_CreateObject();
        cJSON_AddStringToObject(row,"key",str(p,"key"));cJSON_AddStringToObject(row,"name",str(p,"name"));
        if(keep&&(cJSON_IsNumber(v)||cJSON_IsBool(v)))cJSON_AddItemToObject(row,"value",cJSON_Duplicate(v,0));else cJSON_AddNullToObject(row,"value");
        cJSON_AddStringToObject(row,"unit",str(p,"unit"));cJSON_AddStringToObject(row,"status",status);cJSON_AddStringToObject(row,"quality","stale");
        cJSON_AddItemToArray(rows,row);
    }
    cJSON *sample=cJSON_CreateObject();
    cJSON_AddStringToObject(sample,"protocol","modbus-dialin");cJSON_AddBoolToObject(sample,"ok",0);cJSON_AddNumberToObject(sample,"timestamp",time(NULL));
    cJSON_AddItemToObject(sample,"channels",rows);cJSON_Delete(n->last);n->last=sample;n->ready=0;
}
static void dialin_begin(plugin_native *n)
{
    n->started=1;
    if(n->trial) {   /* nothing is bound in a trial: the device connects to the running instance */
        dialin_rows(n,"配置有效；设备连入后开始采集",0);cJSON_ReplaceItemInObjectCaseSensitive(n->last,"ok",cJSON_CreateBool(1));
        n->io.report(n->owner,master_sample(n),1);return;
    }
    const cJSON *ch=get(get(n->config,"channels"),"device");dialin_device dev={0};
    dev.owner=n->owner;dev.token=n->token;dev.port=n->port;dev.unit=(unsigned)n->unit;dev.poll_ms=n->poll_ms;dev.timeout_ms=n->timeout_ms;
    int reg=dialin_bytes(str(ch,"registration"),dev.reg,sizeof(dev.reg)),hb=dialin_bytes(str(ch,"heartbeat"),dev.heartbeat,sizeof(dev.heartbeat));
    dev.reg_len=reg>0?(size_t)reg:0;dev.heartbeat_len=hb>0?(size_t)hb:0;dialin_blocks(n,&dev);
    dialin_rows(n,"等待设备连入",0);
    if(!dev.reg_len||dialin_attach(&dev)) snprintf(n->port_error,sizeof(n->port_error),"设备连入服务未启动");
    cJSON_Delete(n->config);n->config=NULL;
    n->io.status(n->owner,dialin_waiting(n));n->io.report(n->owner,master_sample(n),0);
}
static const char *dialin_exception(unsigned code)
{
    switch(code){case 1:return "非法功能";case 2:return "非法地址";case 3:return "非法数值";case 4:return "设备故障";case 6:return "设备忙";default:return "异常";}
}
static void dialin_cycle(plugin_native *n,const dialin_result *r)
{
    const cJSON *points=get(n->definition,"points");cJSON *rows=cJSON_CreateArray();plugin_observation seen[POINTS];size_t observed=0;
    char message[96];int count=cJSON_GetArraySize(points),failed=0;n->status[0]=0;
    for(size_t b=0;b<r->blocks&&b<DIALIN_BLOCKS;b++) {
        const dialin_block_result *block=&r->block[b];const char *status="ok";
        if(block->state==DIALIN_READ_TIMEOUT) status="设备应答超时";
        else if(block->state==DIALIN_READ_SKIPPED) status="本轮未采集：前一项读取超时";
        else if(block->state==DIALIN_READ_LOST) status="连接已断开";
        else if(block->state==DIALIN_READ_EXCEPTION) { snprintf(message,sizeof(message),"设备异常码 %02X（%s）",block->code,dialin_exception(block->code));status=message; }
        int base=n->block_address[b];
        for(int i=n->block_first[b];i<n->block_end[b]&&i<count;i++) {
            const cJSON *p=cJSON_GetArrayItem(points,i);const char *type=str(p,"type");cJSON *v=cJSON_CreateObject();
            double value=block->state==DIALIN_READ_OK?point_value(p,n->block_fc[b],base,block->data):NAN;int valid=isfinite(value);
            cJSON_AddStringToObject(v,"key",str(p,"key"));cJSON_AddStringToObject(v,"name",str(p,"name"));
            const cJSON *prior=get(cJSON_GetArrayItem(get(n->last,"channels"),i),"value");
            if(block->state==DIALIN_READ_LOST&&(cJSON_IsNumber(prior)||cJSON_IsBool(prior)))cJSON_AddItemToObject(v,"value",cJSON_Duplicate(prior,0));   /* kept, but stale */
            else if(!valid)cJSON_AddNullToObject(v,"value");else if(!strcmp(type,"bool"))cJSON_AddBoolToObject(v,"value",value!=0);else cJSON_AddNumberToObject(v,"value",value);
            const char *row_status=block->state==DIALIN_READ_OK?(valid?"ok":"数值无效"):status;
            cJSON_AddStringToObject(v,"unit",str(p,"unit"));cJSON_AddStringToObject(v,"status",row_status);
            if(block->state==DIALIN_READ_LOST)cJSON_AddStringToObject(v,"quality","stale");
            cJSON_AddItemToArray(rows,v);
            if(strcmp(row_status,"ok")&&!failed){failed=1;snprintf(n->status,sizeof(n->status),"%s",row_status);}
            if(valid){n->observed[i]=block->mono_ms;n->stamps[i]=block->wall_ms;if(block->wall_ms>n->data_at)n->data_at=block->wall_ms;}
            if(observed<POINTS) seen[observed++]=(plugin_observation){.key=str(p,"key"),.has_value=valid,.value=valid?value:0,.quality=valid?PC_VALUE_GOOD:PC_VALUE_BAD,.mono_ms=block->mono_ms?block->mono_ms:(uint64_t)gw_now_ms()};
        }
    }
    if(n->io.observe&&observed) n->io.observe(n->owner,seen,observed);
    cJSON *sample=cJSON_CreateObject();
    cJSON_AddStringToObject(sample,"protocol","modbus-dialin");cJSON_AddBoolToObject(sample,"ok",!failed);cJSON_AddNumberToObject(sample,"timestamp",time(NULL));
    cJSON_AddItemToObject(sample,"channels",rows);cJSON_Delete(n->last);n->last=sample;n->ready=!failed&&n->online;
    n->io.status(n->owner,dialin_waiting(n));n->io.publish(n->owner,master_sample(n));
}
uint64_t plugin_native_dialin_token(const plugin_native *n) { return n&&n->dialin?n->token:0; }
void plugin_native_dialin(plugin_native *n,const dialin_result *r)
{
    if(!n||!n->dialin||r->token!=n->token) return;
    switch(r->kind) {
    case DIALIN_CYCLE: dialin_cycle(n,r);return;
    case DIALIN_ONLINE:
        n->online=1;n->online_at=r->wall_ms;snprintf(n->peer,sizeof(n->peer),"%s",r->text);n->reason[0]=0;n->status[0]=0;
        n->io.status(n->owner,dialin_waiting(n));n->io.report(n->owner,master_sample(n),0);return;
    case DIALIN_OFFLINE:
        n->online=0;n->offline_at=r->wall_ms;snprintf(n->reason,sizeof(n->reason),"%s",r->text);
        dialin_rows(n,"设备未连入",1);n->io.status(n->owner,dialin_waiting(n));n->io.report(n->owner,master_sample(n),0);return;
    case DIALIN_HEARTBEAT_SEEN:
        n->heartbeat_at=r->wall_ms;
        if(n->io.heartbeat) n->io.heartbeat(n->owner,r->wall_ms);
        else master_report(n);
        return;
    case DIALIN_PORT:
        snprintf(n->port_error,sizeof(n->port_error),"%s",r->text);n->io.status(n->owner,dialin_waiting(n));n->io.report(n->owner,master_sample(n),0);return;
    case DIALIN_WRITE_SENT:
        if(n->write_pending&&r->write_id==n->write.id){n->write_sent=1;n->write.delivery=PC_DELIVERY_PENDING;master_stale(n);}
        return;
    case DIALIN_WRITE_DONE:
        if(n->write_pending&&r->write_id==n->write.id) master_write_result(n,(enum pc_delivery)r->delivery,r->code);
        return;
    }
}
