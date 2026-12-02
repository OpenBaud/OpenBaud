/* Nonblocking write half of the bundled master, owned by its existing event loop. */
static void master_put16(unsigned char *p,unsigned n) { p[0]=(unsigned char)(n>>8);p[1]=(unsigned char)n; }
static void master_property(cJSON *o,const char *key,cJSON *v)
{ cJSON_DeleteItemFromObjectCaseSensitive(o,key);cJSON_AddItemToObject(o,key,v); }
static cJSON *master_sample(plugin_native *n)
{
    cJSON *sample=n->last?cJSON_Duplicate(n->last,1):cJSON_CreateObject();
    const char *names[]={"none","queued","pending_response","plc_acknowledged","plc_rejected","uncertain","not_sent"};
    if(n->write.id) {
        cJSON *w=cJSON_AddObjectToObject(sample,"lastWrite");
        cJSON_AddNumberToObject(w,"requestId",(double)n->write.id);cJSON_AddStringToObject(w,"delivery",names[n->write.delivery]);
        cJSON_AddNumberToObject(w,"timestampMs",(double)n->written_at);cJSON_AddNumberToObject(w,"exceptionCode",n->write.code);
    }
    const cJSON *points=get(n->definition,"points");cJSON *rows=cJSON_GetObjectItemCaseSensitive(sample,"channels");
    uint64_t now=(uint64_t)gw_now_ms();
    for(int i=0;i<cJSON_GetArraySize(rows)&&i<POINTS;i++) {
        cJSON *row=cJSON_GetArrayItem(rows,i);const cJSON *p=cJSON_GetArrayItem(points,i);
        master_property(row,"writable",cJSON_CreateBool(cJSON_IsTrue(get(p,"writable"))));
        master_property(row,"address",cJSON_CreateNumber(number(p,"address",0)));
        master_property(row,"area",cJSON_CreateString((const char *[]){"coil","discrete","holding","input"}[(int)number(p,"function",3)-1]));
        master_property(row,"type",cJSON_CreateString(str(p,"type")));
        master_property(row,"timestampMs",cJSON_CreateNumber((double)n->stamps[i]));
        master_property(row,"ageMs",cJSON_CreateNumber(n->observed[i]&&now>=n->observed[i]?(double)(now-n->observed[i]):0));
        if(!get(row,"quality")) cJSON_AddStringToObject(row,"quality",!strcmp(str(row,"status"),"ok")?"good":"bad");
        int affected=0;for(size_t j=0;j<n->write_count;j++) if(n->write_indices[j]==(unsigned)i) affected=1;
        if(affected&&n->write.id) {
            const char *result=n->write.delivery==PC_DELIVERY_ACKNOWLEDGED?"plc_acknowledged":n->write.delivery==PC_DELIVERY_REJECTED?"plc_rejected":n->write.delivery==PC_DELIVERY_UNCERTAIN?"uncertain":"none";
            cJSON_AddStringToObject(row,"writeResult",result);cJSON_AddNumberToObject(row,"writtenAtMs",(double)n->written_at);
        }
    }
    if(n->dialin) dialin_annotate(n,sample);
    return sample;
}
static void master_report(plugin_native *n)
{ n->io.report(n->owner,master_sample(n),0); }
static void master_write_result(plugin_native *n,enum pc_delivery delivery,unsigned code)
{
    n->write.delivery=delivery;n->write.code=code;n->written_at=gw_wall_ms();
    n->write_pending=0;master_report(n);
}
static void master_write_failed(plugin_native *n)
{ if(n->write_pending) master_write_result(n,n->dialin||n->write_sent?PC_DELIVERY_UNCERTAIN:PC_DELIVERY_NOT_SENT,0); }
static void master_stale(plugin_native *n)
{
    cJSON *rows=cJSON_GetObjectItemCaseSensitive(n->last,"channels");const cJSON *points=get(n->definition,"points");
    for(int i=0;i<cJSON_GetArraySize(rows);i++) {
        const cJSON *p=cJSON_GetArrayItem(points,i);unsigned a=(unsigned)number(p,"address",0),w=number(p,"function",0)<3?1u:(unsigned)width(str(p,"type"));
        for(size_t j=0;j<n->write_count;j++) {
            const cJSON *q=cJSON_GetArrayItem(points,(int)n->write_indices[j]);unsigned b=(unsigned)number(q,"address",0),z=number(q,"function",0)<3?1u:(unsigned)width(str(q,"type"));
            if(number(p,"function",0)==number(q,"function",0)&&a<b+z&&b<a+w) {
                cJSON *row=cJSON_GetArrayItem(rows,i);master_property(row,"value",cJSON_CreateNull());
                master_property(row,"quality",cJSON_CreateString("stale"));master_property(row,"status",cJSON_CreateString("等待重新采集"));break;
            }
        }
    }
    n->ready=0;master_report(n);
}
static int master_point_ready(const plugin_native *n,unsigned index)
{
    const cJSON *row=cJSON_GetArrayItem(get(n->last,"channels"),(int)index);
    return !strcmp(str(row,"status"),"ok");
}
static int master_send_write(plugin_native *n)
{
    /* A target that was good at enqueue time may have failed in the intervening poll. */
    for(size_t i=0;i<n->write_count;i++) {
        if(!master_point_ready(n,n->write_indices[i])) {
            master_write_result(n,PC_DELIVERY_NOT_SENT,0);
            n->io.timer(n->owner,n->poll_ms);
            return 1;
        }
    }
    unsigned char packet[144];size_t off=n->tcp?6:0;
    packet[off]=(unsigned char)n->unit;memcpy(packet+off+1,n->write_pdu,n->write_size);size_t size=off+1+n->write_size;
    if(n->tcp) { n->transaction=(n->transaction+1)&65535;master_put16(packet,n->transaction);packet[2]=packet[3]=0;master_put16(packet+4,(unsigned)n->write_size+1); }
    else {
        unsigned sum=crc(packet,size);packet[size++]=(unsigned char)sum;packet[size++]=(unsigned char)(sum>>8);
        memcpy(n->write_frame,packet,size);n->write_frame_size=size;
    }
    n->used=0;n->stage=5;
    if(n->io.send(n->owner,n->handle,packet,size)) return 0;
    n->write_sent=1;n->write.delivery=PC_DELIVERY_PENDING;master_stale(n);n->io.timer(n->owner,5000);return 1;
}
static int master_call(plugin_native *n,const char *tool,const cJSON *args,cJSON **out)
{
    if(!strcmp(tool,"read_status")) { *out=master_sample(n);return 0; }
    if(strcmp(tool,"modbus_write")) return 404;
    *out=cJSON_CreateObject();
    if(n->trial||n->stopped||!n->ready||(n->dialin?!n->online:n->handle<=0)||n->write_pending) {
        cJSON_AddStringToObject(*out,"error","Modbus 连接尚未就绪，或已有写请求；请先查看设备状态");return 409;
    }
    const cJSON *rows=get(args,"values"),*points=get(n->definition,"points");int count=cJSON_GetArraySize(rows);
    unsigned indices[POINTS],address=0,quantity=0,fc=0;unsigned char bytes[128]={0},pdu[134];
    if(!cJSON_IsArray(rows)||count<1||count>POINTS) goto invalid;
    const cJSON *ordered[POINTS];unsigned ordered_indices[POINTS];
    for(int i=0;i<count;i++) {
        const cJSON *row=cJSON_GetArrayItem(rows,i);unsigned j=0;
        for(;j<(unsigned)cJSON_GetArraySize(points);j++)if(!strcmp(str(row,"key"),str(cJSON_GetArrayItem(points,(int)j),"key")))break;
        if(j==(unsigned)cJSON_GetArraySize(points))goto invalid;
        double address=number(cJSON_GetArrayItem(points,(int)j),"address",0);int at=i;
        while(at&&number(cJSON_GetArrayItem(points,(int)ordered_indices[at-1]),"address",0)>address){ordered[at]=ordered[at-1];ordered_indices[at]=ordered_indices[at-1];at--;}
        ordered[at]=row;ordered_indices[at]=j;
    }
    for(int i=0;i<count;i++) {
        const cJSON *row=ordered[i],*v=get(row,"value"),*p=cJSON_GetArrayItem(points,(int)ordered_indices[i]);unsigned j=ordered_indices[i];
        if(!p||!cJSON_IsTrue(get(p,"writable"))||get(p,"bit")||(!cJSON_IsNumber(v)&&!cJSON_IsBool(v))||
           (cJSON_IsBool(v)&&strcmp(str(p,"type"),"bool"))) goto invalid;
        if(!master_point_ready(n,j)) {
            cJSON_AddStringToObject(*out,"error","目标点位尚无有效读数");return 409;
        }
        for(int k=0;k<i;k++) if(indices[k]==j) goto invalid;
        unsigned f=(unsigned)number(p,"function",0),a=(unsigned)number(p,"address",0);
        if(f!=1&&f!=3) goto invalid;
        if(!i) { address=a;fc=f; }else if(f!=fc||a!=address+quantity) goto invalid;
        double value=cJSON_IsBool(v)?cJSON_IsTrue(v):v->valuedouble;
        if(!isfinite(value)) goto invalid;
        if(fc==1) { if(value!=0&&value!=1) goto invalid;bytes[quantity/8]|=(unsigned char)((value!=0)<<(quantity%8));quantity++; }
        else {
            double scale=number(p,"scale",1),raw=(value-number(p,"offset",0))/scale;
            if(!isfinite(raw)||scale==0) goto invalid;
            if(strcmp(str(p,"type"),"float32"))raw=pc_write_raw(value,scale,number(p,"offset",0),cJSON_IsTrue(get(row,"_float32")));
            pc_modbus_point def={.area=PC_MODBUS_HOLDING};int type=-1,order=-1;
            for(int k=PC_VALUE_I16;k<=PC_VALUE_F32;k++) if(!strcmp(str(p,"type"),pc_value_type_name((enum pc_value_type)k))) type=k;
            const char *orders[]={"AB","BA","ABCD","BADC","CDAB","DCBA"};for(int k=0;k<6;k++) if(!strcmp(str(p,"byteOrder"),orders[k])||(!*str(p,"byteOrder")&&k==0)) order=k;
            if(type<0||order<0) goto invalid;
            def.type=(enum pc_value_type)type;def.order=(enum pc_modbus_order)order;
            if(!pc_modbus_encode(&def,raw,bytes+quantity*2)) goto invalid;
            quantity+=pc_modbus_width(def.type);
        }
        indices[i]=j;
    }
    /* On a local RTU line, FC05/06 acknowledgements are indistinguishable from TX echo. */
    int single=quantity==1&&(n->tcp||n->dialin);
    pdu[0]=(unsigned char)(fc==1?(single?5:15):(single?6:16));master_put16(pdu+1,address);
    size_t size=5;
    if(pdu[0]==5) master_put16(pdu+3,bytes[0]&1?0xff00:0);
    else if(pdu[0]==6) memcpy(pdu+3,bytes,2);
    else { master_put16(pdu+3,quantity);size_t len=fc==1?(quantity+7)/8:quantity*2;pdu[5]=(unsigned char)len;memcpy(pdu+6,bytes,len);size=6+len; }
    memcpy(n->write_pdu,pdu,size);n->write_size=size;n->write_count=(size_t)count;memcpy(n->write_indices,indices,(size_t)count*sizeof(*indices));
    n->write=(pc_device_write){.id=n->write.id+1,.delivery=PC_DELIVERY_QUEUED};n->write_pending=1;n->write_sent=0;n->write_cancelling=0;n->written_at=gw_wall_ms();
    master_report(n);
    if(n->dialin) { if(dialin_write(n->token,n->write.id,n->write_pdu,n->write_size)) master_write_result(n,PC_DELIVERY_NOT_SENT,0); }
    else if(n->stage==0) n->io.timer(n->owner,n->gap_ms);
    cJSON_AddBoolToObject(*out,"accepted",1);cJSON_AddStringToObject(*out,"delivery","queued");cJSON_AddNumberToObject(*out,"requestId",(double)n->write.id);return 0;
invalid:
    cJSON_AddStringToObject(*out,"error","写入未排队：点位须显式可写、同一区域地址连续且完整，数值须符合换算和类型；位提取只读");return 400;
}
