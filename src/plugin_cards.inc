/* Conversation cards are declarative data, owned by the existing storage worker.
 * Tool publication cannot execute an action. Device commands need a reviewed,
 * expiring nonce, a browser confirmation and a durable idempotency receipt. */
#define CARD_BYTES (4u*1024u*1024u)
#define CARD_SPEC_BYTES (16u*1024u)
#define CARD_INPUT_BYTES (12u*1024u)
#define CARD_COUNT 64
#define CARD_PER_THREAD 16
#define CARD_POINTS 8
#define CARD_SAMPLES 120
#define CARD_IDLE_MS (5 * 60 * 1000)
static cJSON *cards_state;
static int cards_loaded, cards_recovered, cards_dirty;
static char cards_path[768];
static long long cards_saved_at,cards_next_tick;
static atomic_llong cards_idle_at;
static atomic_int cards_pending,cards_scanning;
static int cards_saved_valid(const cJSON *value);
static cJSON *cards_input_defaults(const cJSON *spec);
static int cards_event_pending(const cJSON *event);
static int cards_refresh_events(cJSON *card,const cJSON *snapshot);
static int cards_action_block(const cJSON *block,const cJSON *spec);
static cJSON *cards_targets(const cJSON *spec);
static int cards_pending_state(const cJSON *op)
{const char *s=js(op,"delivery");return !strcmp(s,"dispatching")||!strcmp(s,"queued")||!strcmp(s,"pending_response");}
static int cards_id(const char *s,size_t max)
{return *s&&strlen(s)<=max&&strspn(s,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.:")==strlen(s);}
static int cards_keys(const cJSON *o,const char *allowed)
{
    if(!cJSON_IsObject(o))return 0;
    for(const cJSON *p=o->child;p;p=p->next){
        char key[96];if(!p->string||strlen(p->string)>80)return 0;snprintf(key,sizeof(key)," %s ",p->string);
        if(!strstr(allowed,key))return 0;
        for(const cJSON *q=p->next;q;q=q->next)if(q->string&&!strcmp(p->string,q->string))return 0;
    }return 1;
}
static int cards_string(const cJSON *o,const char *key,size_t max,int required)
{const cJSON *v=field(o,key);return !v?!required:cJSON_IsString(v)&&strlen(v->valuestring)<=max&&(!required||*v->valuestring);}
static int cards_number(const cJSON *o,const char *key,double lo,double hi)
{const cJSON *v=field(o,key);return cJSON_IsNumber(v)&&isfinite(v->valuedouble)&&v->valuedouble>=lo&&v->valuedouble<=hi;}
static int cards_save(int notify)
{
    char *encoded=cJSON_PrintUnformatted(cards_state);size_t n=encoded?strlen(encoded):0;
    int status=encoded&&n<=CARD_BYTES?pf_replace(cards_path,encoded,n):-1;
    free(encoded);
    cards_dirty=status!=0;
    if(!status||status==PF_REPLACED_UNSYNCED)cards_recovered=1;
    if(!status){cards_saved_at=gw_now_ms();if(notify)httpd_broadcast("cards_changed","{}");}
    return status;
}
static void cards_flush_samples(int changed)
{
    if(changed||(cards_dirty&&gw_now_ms()-cards_saved_at>=5000))(void)cards_save(changed);
}
static void cards_pending_refresh(void)
{
    int n=0;const cJSON *card,*op;cJSON_ArrayForEach(card,field(cards_state,"cards")){
        cJSON_ArrayForEach(op,field(card,"operations"))if(cards_pending_state(op))n++;
        cJSON_ArrayForEach(op,field(card,"events"))if(cards_event_pending(op))n++;
    }
    atomic_store(&cards_pending,n);
}
static int cards_init(void)
{
    if(cards_loaded){atomic_store(&cards_idle_at,gw_now_ms()+CARD_IDLE_MS);return 1;}
    snprintf(cards_path,sizeof(cards_path),"%s/conversation-cards/cards.json",root);
    /* Only a never-created store may start empty. An unreadable or missing
     * existing file is retried on the next request, never overwritten. */
    struct stat st;
    int fresh=!cards_recovered&&lstat(cards_path,&st)<0&&errno==ENOENT;
    if(fresh){
        cards_state=cJSON_CreateObject();put(cards_state,"version",cJSON_CreateNumber(1));put(cards_state,"cards",cJSON_CreateArray());
    }else cards_state=pf_json(cards_path,CARD_BYTES);
    if(!cards_state||!cards_saved_valid(cards_state))goto unavailable;
    int changed=0;cJSON *card,*op;
    /* Reloading an idle cache is not a gateway restart. */
    if(!cards_recovered)cJSON_ArrayForEach(card,field(cards_state,"cards")){
        if(field(card,"review")){cJSON_DeleteItemFromObjectCaseSensitive(card,"review");changed=1;}
        if(field(card,"actionReview")){cJSON_DeleteItemFromObjectCaseSensitive(card,"actionReview");changed=1;}
        cJSON_ArrayForEach(op,field(card,"operations"))if(cards_pending_state(op)){text(op,"delivery","uncertain");text(op,"error","网关已重启，请核对设备实际状态；不会自动重发");changed=1;}
        cJSON_ArrayForEach(op,field(card,"events"))if(cards_event_pending(op)){text(op,"status","uncertain");text(op,"error","网关已重启，请核对实际状态；不会自动重发");changed=1;}
    }
    if(changed&&cards_save(0))goto unavailable;
    cards_pending_refresh();
    if(!fresh)cards_recovered=1;
    cards_loaded=1;
    atomic_store(&cards_idle_at,gw_now_ms()+CARD_IDLE_MS);return 1;
unavailable:
    cJSON_Delete(cards_state);cards_state=NULL;cards_dirty=0;
    return 0;
}
static int cards_saved_valid(const cJSON *value)
{
    if(!cards_number(value,"version",1,1)||!cJSON_IsArray(field(value,"cards"))||cJSON_GetArraySize(field(value,"cards"))>CARD_COUNT)return 0;
    const cJSON *card,*op,*entry,*row;
    cJSON_ArrayForEach(card,field(value,"cards")){
        if(!cards_id(js(card,"id"),32)||!cards_id(js(card,"threadId"),79)||!cards_id(js(card,"turnKey"),79)||!cards_id(js(card,"key"),64)||!cards_number(card,"revision",1,1000000000)||!cards_number(card,"createdAt",0,1e12)||!cJSON_IsObject(field(card,"spec"))||!bounded_json(field(card,"spec"),CARD_SPEC_BYTES)||!cJSON_IsObject(field(card,"bindings"))||cJSON_GetArraySize(field(card,"bindings"))>CARD_POINTS||!cJSON_IsObject(field(card,"history"))||!cJSON_IsArray(field(card,"operations"))||cJSON_GetArraySize(field(card,"operations"))>32)return 0;
        cJSON_ArrayForEach(entry,field(card,"bindings"))if(!entry->string||strlen(entry->string)>114||!strchr(entry->string,':')||!cJSON_IsString(entry)||strlen(entry->valuestring)!=64)return 0;
        const cJSON *metadata=field(card,"pointMeta");
        if(metadata&&(!cJSON_IsObject(metadata)||cJSON_GetArraySize(metadata)>CARD_POINTS))return 0;
        cJSON_ArrayForEach(entry,metadata)if(!entry->string||!field(field(card,"bindings"),entry->string)||!cards_keys(entry," sourceName  name  type  unit ")||!cards_string(entry,"sourceName",160,0)||!cards_string(entry,"name",160,0)||!cards_string(entry,"type",16,0)||!cards_string(entry,"unit",32,0))return 0;
        cJSON_ArrayForEach(entry,field(card,"history")){
            if(!entry->string||!field(field(card,"bindings"),entry->string)||!cJSON_IsArray(entry)||cJSON_GetArraySize(entry)>CARD_SAMPLES)return 0;
            cJSON_ArrayForEach(row,entry){const cJSON *stamp=cJSON_GetArrayItem(row,0),*v=cJSON_GetArrayItem(row,1),*q=cJSON_GetArrayItem(row,2);if(!cJSON_IsArray(row)||cJSON_GetArraySize(row)!=3||!cJSON_IsNumber(stamp)||!isfinite(stamp->valuedouble)||(!cJSON_IsNull(v)&&!cJSON_IsBool(v)&&!(cJSON_IsNumber(v)&&isfinite(v->valuedouble)))||!cJSON_IsString(q)||strlen(q->valuestring)>32)return 0;}
        }
        cJSON_ArrayForEach(op,field(card,"operations"))if(!cards_id(js(op,"requestId"),64)||!cards_id(js(op,"nonce"),32)||!cards_id(js(op,"instanceId"),64)||!cards_number(op,"createdAt",0,1e12)||!cards_number(op,"deviceRequestId",0,9007199254740991.0)||!cards_string(op,"delivery",32,1)||!cJSON_IsArray(field(op,"values")))return 0;
        const cJSON *inputs=field(card,"inputs");
        if(inputs&&!cJSON_IsObject(inputs))return 0;
        if(inputs&&!bounded_json(inputs,CARD_INPUT_BYTES)){
            /* Older publishers copied defaults from a valid 16 KiB spec
             * without checking the smaller submission budget. */
            cJSON *defaults=cards_input_defaults(field(card,"spec"));
            int legacy=cJSON_Compare(inputs,defaults,1);
            cJSON_Delete(defaults);
            if(!legacy)return 0;
        }
        if(field(card,"stateVersion")&&!cards_number(card,"stateVersion",0,1000000000))return 0;
        if(field(card,"stepIndex")&&!cards_number(card,"stepIndex",0,5))return 0;
        if(field(card,"events")&&(!cJSON_IsArray(field(card,"events"))||cJSON_GetArraySize(field(card,"events"))>32))return 0;
        cJSON_ArrayForEach(op,field(card,"events"))if(!cards_id(js(op,"requestId"),64)||!cards_id(js(op,"blockId"),48)||!cards_id(js(op,"actionId"),48)||!cards_number(op,"createdAt",0,1e12)||!cards_number(op,"cardRevision",1,1000000000)||!cards_string(op,"kind",16,1)||!cards_string(op,"status",32,1)||!cards_string(op,"feedbackState",16,1)||!bounded_json(op,28000))return 0;
    }return 1;
}
static cJSON *cards_find(const char *id)
{cJSON *card;cJSON_ArrayForEach(card,field(cards_state,"cards"))if(!strcmp(js(card,"id"),id))return card;return NULL;}
static const cJSON *cards_runtime(const cJSON *snapshot,const char *id)
{const cJSON *r;cJSON_ArrayForEach(r,snapshot)if(!strcmp(js(r,"id"),id))return r;return NULL;}
static void cards_ref(char out[120],const char *instance,const char *key)
{snprintf(out,120,"%s:%s",instance,key);}
static int cards_digest(const char *instance,char digest[65])
{
    const cJSON *in=find("instances",instance);if(!in||!source_available(in))return 0;
    cJSON *v=cJSON_CreateArray();cJSON_AddItemToArray(v,cJSON_Duplicate(field(find("plugins",js(in,"plugin")),"manifest"),1));cJSON_AddItemToArray(v,cJSON_Duplicate(field(in,"config"),1));
    char *json=cJSON_PrintUnformatted(v);int valid=json!=NULL;if(json)pf_hash(json,strlen(json),digest);free(json);cJSON_Delete(v);return valid;
}
static const char *cards_write_tool(const char *instance)
{
    const cJSON *in=find("instances",instance),*m=field(find("plugins",js(in,"plugin")),"manifest");if(strcmp(js(m,"runtime"),"native"))return "";
    const char *p=js(m,"protocol");return !strcmp(p,"local-io")?"local_io_write":!strcmp(p,"modbus-tcp")||!strcmp(p,"modbus-rtu")?"modbus_write":!strcmp(p,"melsec-mc")?"mc_write":!strcmp(p,"siemens-s7")?"s7_write":!strcmp(p,"opcua-client")?"opcua_write":!strcmp(p,"mqtt-client")?"mqtt_write":"";
}
static int cards_bind(cJSON *bindings,const char *instance,const char *key,int writable,const cJSON *snapshot)
{
    if(!cards_id(instance,64)||!pc_value_key(key))return 0;
    const cJSON *in=find("instances",instance);cJSON *points=in?source_points(in,snapshot):NULL;const cJSON *point=source_point(points,key);
    int valid=point&&(!writable||cJSON_IsTrue(field(point,"writable")));cJSON_Delete(points);
    char digest[65],ref[120];if(!valid||!cards_digest(instance,digest))return 0;cards_ref(ref,instance,key);
    if(!field(bindings,ref)&&cJSON_GetArraySize(bindings)>=CARD_POINTS)return 0;
    text(bindings,ref,digest);return 1;
}
#include "plugin_card_inputs.inc"
static int cards_validate(cJSON *spec,const char *thread,cJSON *bindings,const cJSON *snapshot)
{
    if(!cards_keys(spec," schemaVersion  title  description  blocks  steps ")||!cards_number(spec,"schemaVersion",1,1)||!cards_string(spec,"title",160,1)||!cards_string(spec,"description",1024,0)||!bounded_json(spec,CARD_SPEC_BYTES)||!cards_steps_valid(spec))return 0;
    cJSON *blocks=field(spec,"blocks"),*block;int n=cJSON_GetArraySize(blocks);if(!cJSON_IsArray(blocks)||n<1||n>16)return 0;
    cJSON_ArrayForEach(block,blocks){
        const char *type=js(block,"type"),*id=js(block,"id");if(!cards_input_id(id)||!cards_string(block,"title",160,0))return 0;
        for(const cJSON *p=block->next;p;p=p->next)if(!strcmp(js(p,"id"),id))return 0;
        if(!strcmp(type,"text")){if(!cards_keys(block," type  id  title  text ")||!cards_string(block,"text",4096,1))return 0;}
        else if(!strcmp(type,"table")){
            if(!cards_keys(block," type  id  title  columns  rows "))return 0;
            const cJSON *columns=field(block,"columns"),*rows=field(block,"rows"),*v,*row;int cols=cJSON_GetArraySize(columns);
            if(!cJSON_IsArray(columns)||cols<1||cols>8||!cJSON_IsArray(rows)||cJSON_GetArraySize(rows)>64)return 0;
            cJSON_ArrayForEach(v,columns)if(!cJSON_IsString(v)||strlen(v->valuestring)>80)return 0;
            cJSON_ArrayForEach(row,rows){if(!cJSON_IsArray(row)||cJSON_GetArraySize(row)!=cols)return 0;cJSON_ArrayForEach(v,row)if(!(cJSON_IsNull(v)||cJSON_IsBool(v)||(cJSON_IsNumber(v)&&isfinite(v->valuedouble))||(cJSON_IsString(v)&&strlen(v->valuestring)<=512)))return 0;}
        }else if(!strcmp(type,"form")||!strcmp(type,"editor")){
            if(!cards_input_block(block,snapshot))return 0;
        }else if(!strcmp(type,"actions")){
            if(!cards_action_block(block,spec))return 0;
        }else if(!strcmp(type,"service")){
            const cJSON *task=find("tasks",js(block,"taskId"));
            if(!cards_keys(block," type  id  title  taskId ")||!task||strcmp(js(task,"threadId"),thread)||!field(task,"nativeDraft"))return 0;
            const char *p=js(task,"protocol");if(strcmp(p,"modbus-tcp-server")&&strcmp(p,"modbus-rtu-slave")&&strcmp(p,"opcua-server")&&strcmp(p,"mqtt-broker"))return 0;
        }else if(!strcmp(type,"history")){
            /* Stored device history (docs/91 §10.2): only the query definition is kept;
             * the browser reads it through the history API. Relative range or fixed span. */
            const cJSON *ids=field(block,"seriesIds");const char *range=js(block,"range");int fixed=field(block,"fromMs")||field(block,"toMs");
            if(!cards_keys(block," type  id  title  datasetId  seriesIds  range  fromMs  toMs ")||!cJSON_IsArray(ids)||cJSON_GetArraySize(ids)<1||cJSON_GetArraySize(ids)>7)return 0;
            if(fixed?(field(block,"range")||!cards_number(block,"fromMs",0,9e15)||!cards_number(block,"toMs",1,9e15)||field(block,"toMs")->valuedouble<=field(block,"fromMs")->valuedouble)
                    :(strcmp(range,"1h")&&strcmp(range,"24h")&&strcmp(range,"7d")&&strcmp(range,"30d")))return 0;
            if(!history_reference_valid(js(block,"datasetId"),ids))return 0;
        }else if(!strcmp(type,"metrics")||!strcmp(type,"trend")||!strcmp(type,"write")){
            int write=!strcmp(type,"write");
            if(!cards_keys(block,write?" type  id  title  instanceId  points ":" type  id  title  points  maxAgeMs "))return 0;
            if(field(block,"maxAgeMs")&&!cards_number(block,"maxAgeMs",100,3600000))return 0;
            const cJSON *points=field(block,"points"),*p;if(!cJSON_IsArray(points)||cJSON_GetArraySize(points)<1||cJSON_GetArraySize(points)>CARD_POINTS)return 0;
            cJSON_ArrayForEach(p,points){
                const char *instance=write?js(block,"instanceId"):js(p,"instanceId");
                if(!cards_keys(p,write?" key  value ":" instanceId  key  label ")||(!write&&!cards_string(p,"label",160,0)))return 0;
                if(write){const cJSON *v=field(p,"value");if(!cJSON_IsBool(v)&&!(cJSON_IsNumber(v)&&isfinite(v->valuedouble)))return 0;for(const cJSON *q=p->next;q;q=q->next)if(!strcmp(js(p,"key"),js(q,"key")))return 0;}
                if(!cards_bind(bindings,instance,js(p,"key"),write,snapshot))return 0;
            }
            if(write&&!*cards_write_tool(js(block,"instanceId")))return 0;
        }else return 0;
    }return 1;
}
static int cards_refresh_operations(cJSON *card,const cJSON *snapshot)
{
    int changed=cards_refresh_events(card,snapshot);cJSON *op;cJSON_ArrayForEach(op,field(card,"operations"))if(cards_pending_state(op)){
        const cJSON *r=cards_runtime(snapshot,js(op,"instanceId")),*last=field(field(r,"data"),"lastWrite");
        const char *delivery="uncertain";cJSON *cancelled=NULL;
        int same_runtime=!strcmp(js(r,"phase"),"running")&&!strcmp(js(r,"runtimeGeneration"),js(op,"runtimeGeneration"));
        double expected=field(op,"deviceRequestId")->valuedouble;
        cJSON *receipt=expected>0&&expected<9007199254740992.0?plugin_runtime_write_receipt(js(op,"runtimeGeneration"),(uint64_t)expected):NULL;
        if(receipt)last=receipt;
        /* The owner publishes snapshots asynchronously. An older receipt is
         * not evidence that the newly accepted command has failed. */
        if(same_runtime&&expected>0&&(!cJSON_IsNumber(field(last,"requestId"))||field(last,"requestId")->valuedouble<expected)&&time(NULL)-field(op,"createdAt")->valuedouble<20)continue;
        if(receipt||(same_runtime&&cJSON_IsNumber(field(last,"requestId"))&&field(last,"requestId")->valuedouble==expected)){
            delivery=js(last,"delivery");
            /* MQTT: waiting for the broker or for the device's readback is pending; readback confirms. */
            if(!strcmp(delivery,"pending_puback")||!strcmp(delivery,"awaiting_readback"))delivery="pending_response";
            else if(!strcmp(delivery,"device_confirmed"))delivery="plc_acknowledged";
            if((!strcmp(delivery,"queued")||!strcmp(delivery,"pending_response"))&&time(NULL)-field(op,"createdAt")->valuedouble>=20){
                cJSON *req=cJSON_CreateObject();text(req,"id",js(op,"instanceId"));text(req,"runtimeGeneration",js(op,"runtimeGeneration"));put(req,"requestId",cJSON_Duplicate(field(op,"deviceRequestId"),1));
                if(!plugin_runtime_request("cancel_write",req,NULL,0,&cancelled))delivery=js(cancelled,"delivery");else delivery="uncertain";cJSON_Delete(req);
            }
            if(field(last,"exceptionCode"))put(op,"exceptionCode",cJSON_Duplicate(field(last,"exceptionCode"),1));
            if(field(last,"statusCodes"))put(op,"statusCodes",cJSON_Duplicate(field(last,"statusCodes"),1));
        }
        if(!strcmp(delivery,"output_verified")||!strcmp(delivery,"plc_acknowledged")||!strcmp(delivery,"server_acknowledged"))delivery="acknowledged";
        else if(!strcmp(delivery,"plc_rejected")||!strcmp(delivery,"server_rejected"))delivery="rejected";
        else if(strcmp(delivery,"queued")&&strcmp(delivery,"pending_response")&&strcmp(delivery,"not_sent"))delivery="uncertain";
        if(strcmp(js(op,"delivery"),delivery)){text(op,"delivery",delivery);put(op,"updatedAt",cJSON_CreateNumber((double)time(NULL)));changed=1;}
        cJSON_Delete(cancelled);
        cJSON_Delete(receipt);
    }return changed;
}
static cJSON *cards_point(cJSON *card,const char *ref,const cJSON *snapshot)
{
    char instance[65],key[49],digest[65];const char *colon=strchr(ref,':');if(!colon||(size_t)(colon-ref)>64)return NULL;
    memcpy(instance,ref,(size_t)(colon-ref));instance[colon-ref]=0;snprintf(key,sizeof(key),"%s",colon+1);
    const cJSON *in=find("instances",instance),*r=cards_runtime(snapshot,instance);cJSON *rows=in?source_points(in,snapshot):NULL,*p=source_point(rows,key);
    int found=p!=NULL;cJSON *result=p?cJSON_Duplicate(p,1):cJSON_CreateObject();cJSON_Delete(rows);
    text(result,"instanceId",instance);text(result,"key",key);text(result,"sourceName",js(in,"name"));
    int available=found&&cards_digest(instance,digest)&&!strcmp(digest,js(field(card,"bindings"),ref));flag(result,"available",available);
    const char *meta_keys[]={"sourceName","name","type","unit"};cJSON *metadata=field(card,"pointMeta"),*saved=field(metadata,ref);
    if(!metadata){metadata=cJSON_CreateObject();put(card,"pointMeta",metadata);cards_dirty=1;}
    if(available&&!saved){saved=cJSON_CreateObject();for(size_t i=0;i<sizeof(meta_keys)/sizeof(*meta_keys);i++)text(saved,meta_keys[i],js(result,meta_keys[i]));put(metadata,ref,saved);cards_dirty=1;}
    if(!available){
        /* Historical numbers keep their original units and point labels after
         * a source is removed or reconfigured under the same instance ID. */
        for(size_t i=0;i<sizeof(meta_keys)/sizeof(*meta_keys);i++)text(result,meta_keys[i],saved?js(saved,meta_keys[i]):!strcmp(meta_keys[i],"name")?key:!strcmp(meta_keys[i],"sourceName")?instance:"");
    }
    int running=cJSON_IsTrue(field(in,"enabled"))&&!strcmp(js(r,"phase"),"running");flag(result,"running",running);
    const char *quality=!available?"source_changed":!running?"unavailable":js(result,"quality");
    double stamp=field(result,"timestampMs")?field(result,"timestampMs")->valuedouble:field(r,"publishedAt")?field(r,"publishedAt")->valuedouble*1000:0;
    if(!isfinite(stamp)||stamp<0||stamp>(double)time(NULL)*1000+60000)stamp=0;
    double max_age=5000;const cJSON *block,*point;cJSON_ArrayForEach(block,field(field(card,"spec"),"blocks"))cJSON_ArrayForEach(point,field(block,"points")){
        char target[120];cards_ref(target,!strcmp(js(block,"type"),"write")?js(block,"instanceId"):js(point,"instanceId"),js(point,"key"));
        if(!strcmp(target,ref)&&field(block,"maxAgeMs"))max_age=field(block,"maxAgeMs")->valuedouble;
    }
    if(available&&stamp&&((double)time(NULL)*1000-stamp>max_age))quality="stale";
    int valid=available&&running&&stamp>0&&cJSON_IsTrue(field(result,"hasValue"))&&(!strcmp(quality,"good")||!strcmp(quality,"ok")||!strcmp(quality,"unknown"));
    text(result,"quality",quality);flag(result,"hasValue",valid);put(result,"timestampMs",cJSON_CreateNumber(stamp));if(!valid)put(result,"value",cJSON_CreateNull());
    return result;
}
static cJSON *cards_public(cJSON *card,const cJSON *snapshot,int sample)
{
    cJSON *out=cJSON_CreateObject();const char *keys[]={"id","key","threadId","turnKey","turnId","revision","createdAt","updatedAt","spec"};
    for(size_t i=0;i<sizeof(keys)/sizeof(*keys);i++)put(out,keys[i],cJSON_Duplicate(field(card,keys[i]),1));
    put(out,"stateVersion",cJSON_CreateNumber(field(card,"stateVersion")?field(card,"stateVersion")->valuedouble:0));
    put(out,"stepIndex",cJSON_CreateNumber(field(card,"stepIndex")?field(card,"stepIndex")->valuedouble:0));flag(out,"complete",cJSON_IsTrue(field(card,"complete")));
    put(out,"inputs",field(card,"inputs")?cJSON_Duplicate(field(card,"inputs"),1):cards_input_defaults(field(card,"spec")));
    cJSON *events=cJSON_AddArrayToObject(out,"events");const cJSON *event;
    cJSON_ArrayForEach(event,field(card,"events")){cJSON *copy=cJSON_Duplicate(event,1);for(const char **k=(const char *[]){"nonce","targetDigest","runtimeGeneration","observedGeneration","submitted",NULL};*k;k++)cJSON_DeleteItemFromObjectCaseSensitive(copy,*k);cJSON_AddItemToArray(events,copy);}
    cJSON *targets=cJSON_AddArrayToObject(out,"targets");const cJSON *target;
    cJSON_ArrayForEach(target,field(card,"targets")){char hash[65];cJSON *copy=cJSON_CreateObject();text(copy,"instanceId",target->string);flag(copy,"available",cards_digest(target->string,hash)&&!strcmp(hash,target->valuestring));cJSON_AddItemToArray(targets,copy);}
    cJSON *operations=cJSON_AddArrayToObject(out,"operations");const cJSON *op;
    cJSON_ArrayForEach(op,field(card,"operations")){cJSON *copy=cJSON_Duplicate(op,1);for(const char **p=(const char *[]){"nonce","runtimeGeneration",NULL};*p;p++)cJSON_DeleteItemFromObjectCaseSensitive(copy,*p);cJSON_AddItemToArray(operations,copy);}
    cJSON *points=cJSON_AddArrayToObject(out,"points"),*bindings=field(card,"bindings"),*binding;
    cJSON_ArrayForEach(binding,bindings){
        cJSON *point=cards_point(card,binding->string,snapshot);if(!point)continue;
        cJSON *history=field(field(card,"history"),binding->string);
        if(!history){history=cJSON_CreateArray();put(field(card,"history"),binding->string,history);cards_dirty=1;}
        if(sample){
            double stamp=cJSON_IsTrue(field(point,"hasValue"))?field(point,"timestampMs")->valuedouble:(double)time(NULL)*1000;
            cJSON *last=cJSON_GetArrayItem(history,cJSON_GetArraySize(history)-1);
            int same_stamp=last&&cJSON_GetArrayItem(last,0)->valuedouble==stamp;
            if(!same_stamp||!cJSON_Compare(cJSON_GetArrayItem(last,1),field(point,"value"),1)||strcmp(js(point,"quality"),cJSON_GetStringValue(cJSON_GetArrayItem(last,2)))){
                cJSON *row=cJSON_CreateArray();cJSON_AddItemToArray(row,cJSON_CreateNumber(stamp));cJSON_AddItemToArray(row,field(point,"value")?cJSON_Duplicate(field(point,"value"),1):cJSON_CreateNull());cJSON_AddItemToArray(row,cJSON_CreateString(js(point,"quality")));cJSON_AddItemToArray(history,row);
                /* Some drivers timestamp to the second. Keep the latest real
                 * observation for that timestamp instead of a stale value. */
                if(same_stamp)cJSON_DeleteItemFromArray(history,cJSON_GetArraySize(history)-2);
                if(cJSON_GetArraySize(history)>CARD_SAMPLES)cJSON_DeleteItemFromArray(history,0);
                cards_dirty=1;
            }
        }
        put(point,"history",cJSON_Duplicate(history,1));cJSON_AddItemToArray(points,point);
    }
    return out;
}
cJSON *plugins_conversation_cards(const char *thread)
{
    if(initialized!=1||!cards_id(thread,79))return cJSON_CreateArray();
    if(!cards_init())return NULL;
    cJSON *out=cJSON_CreateArray();
    cJSON *snapshot=plugin_runtime_snapshot(),*card;int changed=0;
    cJSON_ArrayForEach(card,field(cards_state,"cards"))if(!strcmp(js(card,"threadId"),thread)){changed|=cards_refresh_operations(card,snapshot);cJSON_AddItemToArray(out,cards_public(card,snapshot,1));}
    cards_flush_samples(changed);
    cards_pending_refresh();cJSON_Delete(snapshot);return out;
}
int plugins_cards_release_thread(const char *thread)
{
    if(!initialized)return 0;
    if(initialized!=1||!cards_init())return 503;
    int changed=0;cJSON *list=field(cards_state,"cards");
    for(int i=cJSON_GetArraySize(list)-1;i>=0;i--)if(!strcmp(js(cJSON_GetArrayItem(list,i),"threadId"),thread)){cJSON_DeleteItemFromArray(list,i);changed=1;}
    cards_pending_refresh();return changed&&cards_save(1)?503:0;
}
/* Codex's id of the running turn, as the agent's card action started (docs/90-style cards in the flow):
 * the page shows a card under the reply of the turn that last published it. */
static char cards_turn_id[80];
static int cards_publish(const cJSON *req,const char *thread,const char *turn,cJSON **out)
{
    if(!cards_id(js(req,"key"),64))return error(out,400,"卡片标识无效");
    cJSON *card=*js(req,"id")?cards_find(js(req,"id")):NULL,*list=field(cards_state,"cards");int count=0;
    cJSON *existing;cJSON_ArrayForEach(existing,list)if(!strcmp(js(existing,"threadId"),thread)){
        count++;if(!card&&!strcmp(js(existing,"turnKey"),turn)&&!strcmp(js(existing,"key"),js(req,"key")))card=existing;
    }
    if(*js(req,"id")&&(!card||strcmp(js(card,"threadId"),thread)))return error(out,404,"卡片不存在");
    if(card&&strcmp(js(card,"key"),js(req,"key")))return error(out,409,"更新时请沿用原卡片标识");
    if(card&&*js(req,"id")&&(!cards_number(req,"revision",1,1000000000)||field(req,"revision")->valuedouble!=field(card,"revision")->valuedouble))return error(out,409,"卡片已更新，请重新读取");
    if(!card&&(count>=CARD_PER_THREAD||cJSON_GetArraySize(list)>=CARD_COUNT))return error(out,429,"卡片数量已达上限，请更新已有卡片");
    const cJSON *op;cJSON_ArrayForEach(op,field(card,"operations"))if(cards_pending_state(op))return error(out,409,"请等待设备写入结果后更新卡片");
    cJSON_ArrayForEach(op,field(card,"events"))if(cards_event_pending(op))return error(out,409,"请等待当前操作完成后更新卡片");
    cJSON *spec=cJSON_Duplicate(field(req,"card"),1),*bindings=cJSON_CreateObject(),*snapshot=plugin_runtime_snapshot();
    if(!cards_validate(spec,thread,bindings,snapshot)){cJSON_Delete(spec);cJSON_Delete(bindings);cJSON_Delete(snapshot);return error(out,400,"卡片组件、来源、权限或内容大小无效");}
    cJSON *defaults=cards_input_defaults(spec);
    if(!defaults||!bounded_json(defaults,CARD_INPUT_BYTES)){
        cJSON_Delete(defaults);cJSON_Delete(spec);cJSON_Delete(bindings);cJSON_Delete(snapshot);
        return error(out,400,"卡片默认填写内容超过 12 KiB，请减少默认值或拆分卡片");
    }
    cJSON *before=cJSON_Duplicate(cards_state,1);
    if(!card){char id[33];if(pf_id(id)){cJSON_Delete(defaults);cJSON_Delete(spec);cJSON_Delete(bindings);cJSON_Delete(snapshot);cJSON_Delete(before);return error(out,503,"无法生成卡片标识");}card=cJSON_CreateObject();text(card,"id",id);text(card,"threadId",thread);text(card,"turnKey",turn);text(card,"key",js(req,"key"));put(card,"revision",cJSON_CreateNumber(0));put(card,"createdAt",cJSON_CreateNumber((double)time(NULL)));put(card,"operations",cJSON_CreateArray());cJSON_AddItemToArray(list,card);}
    cJSON *targets=cards_targets(spec);int same=cJSON_Compare(field(card,"spec"),spec,1)&&cJSON_Compare(field(card,"bindings"),bindings,1)&&cJSON_Compare(field(card,"targets"),targets,1);
    if(!same){put(card,"revision",cJSON_CreateNumber(field(card,"revision")->valuedouble+1));put(card,"history",cJSON_CreateObject());cJSON_DeleteItemFromObjectCaseSensitive(card,"pointMeta");put(card,"inputs",defaults);put(card,"stateVersion",cJSON_CreateNumber(0));put(card,"stepIndex",cJSON_CreateNumber(0));flag(card,"complete",0);cJSON_DeleteItemFromObjectCaseSensitive(card,"review");cJSON_DeleteItemFromObjectCaseSensitive(card,"actionReview");}
    else cJSON_Delete(defaults);
    put(card,"targets",targets);
    if(*cards_turn_id&&strlen(cards_turn_id)<80)text(card,"turnId",cards_turn_id);   /* the latest publish places it */
    put(card,"spec",spec);put(card,"bindings",bindings);put(card,"updatedAt",cJSON_CreateNumber((double)time(NULL)));*out=cards_public(card,snapshot,1);cJSON_Delete(snapshot);
    if(cards_save(1)){cJSON_Delete(cards_state);cards_state=before;cJSON_Delete(*out);*out=NULL;return error(out,503,"卡片保存失败");}cJSON_Delete(before);return 0;
}
static cJSON *cards_block(cJSON *card,const char *id)
{cJSON *b;cJSON_ArrayForEach(b,field(field(card,"spec"),"blocks"))if(!strcmp(js(b,"id"),id))return b;return NULL;}
static int cards_values(cJSON *card,const cJSON *block,const cJSON *values,const cJSON *snapshot)
{
    if(!cJSON_IsArray(values)||cJSON_GetArraySize(values)!=cJSON_GetArraySize(field(block,"points")))return 0;
    char digest[65],ref[120];const char *instance=js(block,"instanceId");const cJSON *r=cards_runtime(snapshot,instance);
    if(!cJSON_IsTrue(field(find("instances",instance),"enabled"))||strcmp(js(r,"phase"),"running")||!*js(r,"runtimeGeneration")||!cards_digest(instance,digest))return 0;
    const cJSON *p;cJSON_ArrayForEach(p,field(block,"points")){
        cards_ref(ref,instance,js(p,"key"));if(strcmp(digest,js(field(card,"bindings"),ref)))return 0;
        const cJSON *v=NULL,*entry;cJSON_ArrayForEach(entry,values)if(!strcmp(js(entry,"key"),js(p,"key"))){if(v)return 0;v=entry;}
        if(!v||!cards_keys(v," key  value ")||(!cJSON_IsBool(field(v,"value"))&&!(cJSON_IsNumber(field(v,"value"))&&isfinite(field(v,"value")->valuedouble))))return 0;
        cJSON *rows=source_points(find("instances",instance),snapshot);const cJSON *point=source_point(rows,js(p,"key"));int writable=point&&cJSON_IsTrue(field(point,"writable"));cJSON_Delete(rows);if(!writable)return 0;
    }return 1;
}
static int cards_review(cJSON *card,const cJSON *req,cJSON **out)
{
    cJSON *block=cards_block(card,js(req,"blockId")),*snapshot=plugin_runtime_snapshot();
    if(!block||strcmp(js(block,"type"),"write")||!cards_values(card,block,field(req,"values"),snapshot)){cJSON_Delete(snapshot);return error(out,409,"来源、点位或写权限已变化，请重新生成并核对");}
    const cJSON *op;cJSON_ArrayForEach(op,field(card,"operations"))if(cards_pending_state(op)){cJSON_Delete(snapshot);return error(out,409,"请等待当前写入结果");}
    char nonce[33];if(pf_id(nonce)){cJSON_Delete(snapshot);return error(out,503,"无法准备确认");}
    cJSON *review=cJSON_CreateObject();text(review,"nonce",nonce);text(review,"blockId",js(block,"id"));put(review,"values",cJSON_Duplicate(field(req,"values"),1));put(review,"expiresAt",cJSON_CreateNumber((double)time(NULL)+120));text(review,"runtimeGeneration",js(cards_runtime(snapshot,js(block,"instanceId")),"runtimeGeneration"));put(card,"review",review);
    *out=cJSON_CreateObject();text(*out,"nonce",nonce);put(*out,"expiresAt",cJSON_Duplicate(field(review,"expiresAt"),1));put(*out,"values",cJSON_Duplicate(field(req,"values"),1));put(*out,"card",cards_public(card,snapshot,0));cJSON_Delete(snapshot);
    if(cards_save(0)){cJSON_DeleteItemFromObjectCaseSensitive(card,"review");cJSON_Delete(*out);*out=NULL;return error(out,503,"无法保存确认状态，未发送写命令");}return 0;
}
static int cards_execute(cJSON *card,const cJSON *req,cJSON **out)
{
    if(!cJSON_IsTrue(field(req,"confirm"))||!cards_id(js(req,"requestId"),64))return error(out,400,"请明确确认本次写入");
    cJSON *op;cJSON_ArrayForEach(op,field(card,"operations"))if(!strcmp(js(op,"requestId"),js(req,"requestId"))){
        if(strcmp(js(op,"nonce"),js(req,"nonce")))return error(out,409,"请求标识已用于其他操作");
        cJSON *snapshot=plugin_runtime_snapshot();int changed=cards_refresh_operations(card,snapshot);*out=cards_public(card,snapshot,0);cJSON_Delete(snapshot);cards_pending_refresh();if(changed)(void)cards_save(1);return 0;
    }
    cJSON *review=field(card,"review"),*block=cards_block(card,js(review,"blockId")),*snapshot=plugin_runtime_snapshot();
    if(!review||strcmp(js(review,"nonce"),js(req,"nonce"))||field(review,"expiresAt")->valuedouble<(double)time(NULL)||!block||strcmp(js(cards_runtime(snapshot,js(block,"instanceId")),"runtimeGeneration"),js(review,"runtimeGeneration"))||!cards_values(card,block,field(review,"values"),snapshot)){cJSON_Delete(snapshot);return error(out,409,"确认已过期或来源发生变化，请重新核对");}
    cJSON_ArrayForEach(op,field(card,"operations"))if(cards_pending_state(op)){cJSON_Delete(snapshot);return error(out,409,"请等待当前写入结果");}
    if(cJSON_GetArraySize(field(card,"operations"))>=32||atomic_load(&cards_pending)>=16){cJSON_Delete(snapshot);return error(out,429,"写入记录或在途请求已达上限");}
    op=cJSON_CreateObject();text(op,"requestId",js(req,"requestId"));text(op,"nonce",js(review,"nonce"));text(op,"blockId",js(block,"id"));text(op,"instanceId",js(block,"instanceId"));text(op,"sourceName",js(find("instances",js(block,"instanceId")),"name"));put(op,"cardRevision",cJSON_Duplicate(field(card,"revision"),1));text(op,"runtimeGeneration",js(review,"runtimeGeneration"));put(op,"values",cJSON_Duplicate(field(review,"values"),1));put(op,"createdAt",cJSON_CreateNumber((double)time(NULL)));put(op,"deviceRequestId",cJSON_CreateNumber(0));text(op,"delivery","dispatching");cJSON_AddItemToArray(field(card,"operations"),op);cJSON_DeleteItemFromObjectCaseSensitive(card,"review");
    if(cards_save(0)){cJSON_Delete(snapshot);text(op,"delivery","not_sent");return error(out,503,"无法保存操作记录，未发送写命令");}
    cJSON *call=cJSON_CreateObject(),*args=cJSON_CreateObject(),*result=NULL;text(call,"action","call");text(call,"id",js(op,"instanceId"));text(call,"tool",cards_write_tool(js(op,"instanceId")));text(call,"expectedGeneration",js(op,"runtimeGeneration"));put(args,"values",cJSON_Duplicate(field(op,"values"),1));put(call,"arguments",args);
    /* Native command schemas represent boolean engineering values as 0/1.
     * Preserve the reviewed boolean in the receipt and normalize only the
     * driver request, which must never take replacement values from req. */
    cJSON *value;cJSON_ArrayForEach(value,field(args,"values"))if(cJSON_IsBool(field(value,"value")))put(value,"value",cJSON_CreateNumber(cJSON_IsTrue(field(value,"value"))?1:0));
    int code=plugins_action(call,&result);cJSON_Delete(call);
    if(code==200)code=0;
    if(!code&&cJSON_IsNumber(field(result,"requestId"))&&field(result,"requestId")->valuedouble>0){put(op,"deviceRequestId",cJSON_Duplicate(field(result,"requestId"),1));text(op,"delivery","queued");}
    else {text(op,"delivery",code==504||!code?"uncertain":"not_sent");if(*js(result,"error"))text(op,"error",js(result,"error"));}
    cJSON_Delete(result);cards_pending_refresh();if(cards_save(1)){text(op,"delivery","uncertain");text(op,"error","回执保存未确认，请核对设备实际状态；不会自动重发");}
    *out=cards_public(card,snapshot,0);cJSON_Delete(snapshot);return 0;
}
static void service_request_id(const char *thread,const char *turn,const char *key,char digest[65])
{
    char identity[256];snprintf(identity,sizeof(identity),"%s/%s/%s",thread,turn,key);
    pf_hash(identity,strlen(identity),digest);
}
static int legacy_service_setup(const cJSON *task)
{
    const char *nonce=js(task,"requestId");
    if(strlen(nonce)!=64||strspn(nonce,"0123456789abcdef")!=64||!cards_init())return 0;
    const cJSON *card;
    cJSON_ArrayForEach(card,field(cards_state,"cards"))if(!strcmp(js(card,"threadId"),js(task,"threadId"))){
        char digest[65];service_request_id(js(card,"threadId"),js(card,"turnKey"),js(card,"key"),digest);
        if(!strcmp(nonce,digest))return 1;
    }
    return 0;
}
static int cards_prepare_service(const cJSON *req,const char *thread,const char *turn,cJSON **out)
{
    const char *protocol=js(req,"protocol");if(strcmp(protocol,"modbus-tcp-server")&&strcmp(protocol,"modbus-rtu-slave")&&strcmp(protocol,"opcua-server")&&strcmp(protocol,"mqtt-broker"))return error(out,400,"请选择有效的服务协议");
    if(!cards_id(js(req,"key"),64)||!cards_string(req,"goal",16000,1))return error(out,400,"请提供服务需求和稳定标识");
    cJSON *task=find("tasks",js(req,"taskId")),*result=NULL,*request=cJSON_CreateObject();int code=0;
    if(*js(req,"taskId")&&(!task||strcmp(js(task,"threadId"),thread)||strcmp(js(task,"protocol"),protocol))){cJSON_Delete(request);return error(out,404,"本会话中没有该服务任务");}
    char task_id[65];
    if (!task) {
        char digest[65];service_request_id(thread,turn,js(req,"key"),digest);
        text(request,"action","task.create");text(request,"requestId",digest);
        text(request,"protocol",protocol);text(request,"goal",js(req,"goal"));flag(request,"conversationOnly",1);
        code=plugins_action(request,&result);
        if(code){cJSON_Delete(request);*out=result;return code;}
        snprintf(task_id,sizeof(task_id),"%s",js(result,"id"));
        cJSON_Delete(result);result=NULL;
    } else snprintf(task_id,sizeof(task_id),"%s",js(task,"id"));
    if (!task || !*js(task,"threadId")) {
        code=bind_conversation(task_id,thread,1,&result);
        if(code){cJSON_Delete(request);*out=result;return code;}
        cJSON_Delete(result);result=NULL;task=find("tasks",task_id);
    }
    if(!code&&task){
        cJSON_Delete(request);request=cJSON_CreateObject();text(request,"action","native.prepare");text(request,"taskId",task_id);put(request,"definition",cJSON_Duplicate(field(req,"definition"),1));if(field(req,"config"))put(request,"config",cJSON_Duplicate(field(req,"config"),1));code=plugins_action(request,&result);if(code){cJSON_Delete(request);*out=result;return code;}cJSON_Delete(result);result=NULL;task=find("tasks",task_id);
    }
    cJSON_Delete(request);if(code||!task)return error(out,code?code:503,"服务草稿未就绪，请检查配置和来源后重试");
    cJSON *publish=cJSON_CreateObject(),*spec=cJSON_CreateObject(),*blocks=cJSON_CreateArray(),*block=cJSON_CreateObject();text(publish,"key",js(req,"key"));put(spec,"schemaVersion",cJSON_CreateNumber(1));text(spec,"title",js(field(task,"nativeDraft"),"name"));text(block,"id","service");text(block,"type","service");text(block,"taskId",js(task,"id"));cJSON_AddItemToArray(blocks,block);put(spec,"blocks",blocks);put(publish,"card",spec);
    code=cards_publish(publish,thread,turn,out);cJSON_Delete(publish);return code;
}
#include "plugin_card_actions.inc"
static int cards_busy(const cJSON *card)
{
    const cJSON *op;
    cJSON_ArrayForEach(op,field(card,"operations"))if(cards_pending_state(op))return 1;
    cJSON_ArrayForEach(op,field(card,"events"))if(cards_event_pending(op))return 1;
    double now=(double)time(NULL);
    return cJSON_GetNumberValue(field(field(card,"review"),"expiresAt"))>=now ||
           cJSON_GetNumberValue(field(field(card,"actionReview"),"expiresAt"))>=now;
}
/* Settings needs only an inventory. Listing it must not sample devices or
 * expose form values, review tokens or operation details. */
static int cards_inventory(cJSON **out)
{
    *out=cJSON_CreateObject();
    cJSON_AddNumberToObject(*out,"limit",CARD_COUNT);
    cJSON *items=cJSON_AddArrayToObject(*out,"cards"),*card;
    cJSON_ArrayForEach(card,field(cards_state,"cards")){
        cJSON *item=cJSON_CreateObject();
        text(item,"id",js(card,"id"));text(item,"threadId",js(card,"threadId"));
        text(item,"title",js(field(card,"spec"),"title"));
        put(item,"createdAt",cJSON_Duplicate(field(card,"createdAt"),1));
        put(item,"revision",cJSON_Duplicate(field(card,"revision"),1));
        cJSON_AddNumberToObject(item,"stateVersion",field(card,"stateVersion")?field(card,"stateVersion")->valuedouble:0);
        cJSON_AddNumberToObject(item,"receipts",cJSON_GetArraySize(field(card,"operations"))+cJSON_GetArraySize(field(card,"events")));
        flag(item,"busy",cards_busy(card));
        cJSON_AddItemToArray(items,item);
    }
    return 0;
}
static int cards_remove(const cJSON *req,cJSON **out)
{
    const cJSON *items=field(req,"cards"),*item;
    cJSON *list=field(cards_state,"cards"),*selected[CARD_COUNT]={0};
    int n=cJSON_GetArraySize(list);
    if(!cJSON_IsTrue(field(req,"confirm"))||!cJSON_IsArray(items)||
       !cJSON_GetArraySize(items)||cJSON_GetArraySize(items)>CARD_COUNT)
        return error(out,400,"请选择卡片并确认删除");
    cJSON_ArrayForEach(item,items){
        int i=0;cJSON *card;
        cJSON_ArrayForEach(card,list){
            if(!strcmp(js(card,"id"),js(item,"id")))break;
            i++;
        }
        if(!card||i>=CARD_COUNT||selected[i]||strcmp(js(card,"threadId"),js(item,"threadId"))||
           cJSON_GetNumberValue(field(item,"revision"))!=cJSON_GetNumberValue(field(card,"revision"))||
           !cards_state_revision(card,item)||
           cJSON_GetNumberValue(field(item,"receipts"))!=cJSON_GetArraySize(field(card,"operations"))+cJSON_GetArraySize(field(card,"events")))
            return error(out,409,"卡片已变化，请刷新列表后重新选择");
        if(cards_busy(card))return error(out,409,"卡片正在等待确认或执行结果，请稍后再试");
        selected[i]=card;
    }
    /* Keep the detached nodes for rollback instead of copying all trends. */
    int was_dirty=cards_dirty;
    for(int i=n-1;i>=0;i--)if(selected[i])cJSON_DetachItemViaPointer(list,selected[i]);
    int status=cards_save(0);
    if(status&&status!=PF_REPLACED_UNSYNCED){
        for(int i=0;i<n;i++)if(selected[i])cJSON_InsertItemInArray(list,i,selected[i]);
        cards_dirty=was_dirty;
        return error(out,503,"卡片删除未保存，请稍后重试");
    }
    for(int i=0;i<n;i++)cJSON_Delete(selected[i]);
    httpd_broadcast("cards_changed","{}");
    malloc_trim(0);
    cards_inventory(out);
    /* After rename readers already see the deletion. Keep the same tree
     * dirty so the next flush retries durability, never the deletion. */
    if(status==PF_REPLACED_UNSYNCED)flag(*out,"syncPending",1);
    return 0;
}
static int cards_action(const cJSON *req,cJSON **out,int agent)
{
    if(!cards_init())return error(out,503,"卡片存储不可用");
    if(!agent&&!strcmp(js(req,"action"),"card.manage"))return cards_inventory(out);
    if(!agent&&!strcmp(js(req,"action"),"card.remove"))return cards_remove(req,out);
    char current[80],turn[80];int active=cx_cards_context(current,sizeof(current),turn,sizeof(turn),cards_turn_id,sizeof(cards_turn_id));
    const char *action=js(req,"action"),*thread=agent?current:js(req,"threadId");
    if(agent&&!active)return error(out,409,"没有正在运行的网关对话");
    if(!cards_id(thread,79))return error(out,400,"会话标识无效");
    if(agent&&!strcmp(action,"card.context")){*out=cJSON_CreateObject();text(*out,"threadId",thread);text(*out,"turnKey",turn);put(*out,"cards",plugins_conversation_cards(thread));return 0;}
    if(!strcmp(action,"card.list")){*out=cJSON_CreateObject();put(*out,"cards",plugins_conversation_cards(thread));return 0;}
    if(agent&&!strcmp(action,"card.publish"))return cards_publish(req,thread,turn,out);
    if(agent&&!strcmp(action,"card.prepare_service"))return cards_prepare_service(req,thread,turn,out);
    cJSON *card=cards_find(js(req,"id"));if(!card||strcmp(js(card,"threadId"),thread))return error(out,404,"卡片不存在");
    if(!strcmp(action,"card.get")){cJSON *snapshot=plugin_runtime_snapshot();int changed=cards_refresh_operations(card,snapshot);*out=cards_public(card,snapshot,1);cJSON_Delete(snapshot);cards_pending_refresh();cards_flush_samples(changed);return 0;}
    if(agent)return error(out,403,"操作必须由用户在卡片中确认");
    if(!cards_number(req,"revision",1,1000000000)||field(req,"revision")->valuedouble!=field(card,"revision")->valuedouble)return error(out,409,"卡片已更新，请重新载入并核对");
    if(!strcmp(action,"card.cancel_review")){
        /* Cancel only the review opened by this browser. A newer review
         * from another tab and any already submitted writes stay intact. */
        const char *nonce=js(req,"nonce");
        if(!*nonce)return error(out,400,"卡片操作不可用");
        const char *key=!strcmp(js(field(card,"review"),"nonce"),nonce)?"review":"actionReview";
        if(!strcmp(js(field(card,key),"nonce"),nonce)){
            cJSON_DeleteItemFromObjectCaseSensitive(card,key);
            if(cards_save(0))return error(out,503,"卡片保存失败");
        }
        *out=cJSON_CreateObject();return 0;
    }
    if(!strcmp(action,"card.options")){
        const cJSON *b=cards_block(card,js(req,"blockId")),*f=cards_field(field(b,!strcmp(js(b,"type"),"form")?"fields":"columns"),js(req,"fieldId"));
        if(!f||!*js(f,"optionsFrom")||!cards_string(req,"query",160,0)||(field(req,"selected")&&(!cJSON_IsArray(field(req,"selected"))||cJSON_GetArraySize(field(req,"selected"))>64))||(field(req,"offset")&&(!cards_number(req,"offset",0,1000000)||floor(field(req,"offset")->valuedouble)!=field(req,"offset")->valuedouble)))return error(out,400,"卡片选项字段无效");
        cJSON *snapshot=plugin_runtime_snapshot(),*options=cards_options(f,js(req,"instanceId"),snapshot);*out=cJSON_CreateObject();cJSON *page=cJSON_AddArrayToObject(*out,"options"),*selected=cJSON_AddArrayToObject(*out,"selectedOptions");
        int offset=field(req,"offset")?field(req,"offset")->valueint:0,total=0;const cJSON *o,*v;const char *query=js(req,"query");
        cJSON_ArrayForEach(o,options){
            cJSON_ArrayForEach(v,field(req,"selected"))if(cJSON_IsString(v)&&!strcmp(v->valuestring,js(o,"value"))){cJSON_AddItemToArray(selected,cJSON_Duplicate(o,1));break;}
            if(*query&&!strcasestr(js(o,"label"),query)&&!strcasestr(js(o,"value"),query))continue;
            if(total>=offset&&total-offset<128)cJSON_AddItemToArray(page,cJSON_Duplicate(o,1));
            total++;
        }
        put(*out,"total",cJSON_CreateNumber(total));put(*out,"nextOffset",total>offset+128?cJSON_CreateNumber(offset+128):cJSON_CreateNull());cJSON_Delete(options);cJSON_Delete(snapshot);return 0;
    }
    if(!strcmp(action,"card.input"))return cards_input_action(card,req,out);
    if(!strcmp(action,"card.submit"))return cards_submit(card,req,out);
    if(!strcmp(action,"card.feedback")){
        cJSON *event;cJSON_ArrayForEach(event,field(card,"events"))if(!strcmp(js(event,"requestId"),js(req,"requestId"))&&cJSON_IsTrue(field(event,"continue"))&&!strcmp(js(event,"feedbackState"),"ready")&&!cards_event_pending(event)&&field(event,"cardRevision")->valuedouble==field(card,"revision")->valuedouble){*out=cards_event_response(card,event);return 0;}
        return error(out,409,"本次提交已请求继续对话或卡片已有更新，请查看会话进展");
    }
    if(!strcmp(action,"card.action_review"))return cards_control_review(card,req,out);
    if(!strcmp(action,"card.action_execute"))return cards_control_execute(card,req,out);
    if(!strcmp(action,"card.review"))return cards_review(card,req,out);
    if(!strcmp(action,"card.execute"))return cards_execute(card,req,out);
    return error(out,403,"卡片操作不可用");
}
typedef struct {disk_job job;} cards_scan_job;
static void cards_scan_run(disk_job *job)
{
    (void)job;
    if(cards_loaded!=1)return;
    cJSON *card;
    if(atomic_load(&cards_pending)){
        cJSON *snapshot=plugin_runtime_snapshot();int changed=0;
        cJSON_ArrayForEach(card,field(cards_state,"cards"))changed|=cards_refresh_operations(card,snapshot);
        if(changed)(void)cards_save(1);
        cards_pending_refresh();cJSON_Delete(snapshot);
    }
    /* Only the storage worker owns the tree. Recheck the deadline here:
     * another request may have used it since the scan was queued. */
    if(atomic_load(&cards_pending)||gw_now_ms()<atomic_load(&cards_idle_at))return;
    cJSON_ArrayForEach(card,field(cards_state,"cards"))if(cards_busy(card))return;
    if(cards_dirty&&cards_save(0)){
        atomic_store(&cards_idle_at,gw_now_ms()+CARD_IDLE_MS);
        return;
    }
    atomic_store(&cards_idle_at,0);
    cJSON_Delete(cards_state);cards_state=NULL;cards_loaded=0;
    malloc_trim(0);
}
static void cards_scan_destroy(disk_job *job){atomic_store(&cards_scanning,0);free(job);}
static void cards_scan_complete(disk_job *job){(void)job;}
static void plugins_cards_tick(void)
{
    long long idle=atomic_load(&cards_idle_at);
    if(!idle||atomic_load(&cards_scanning))return;
    long long now=gw_now_ms();
    if(now<cards_next_tick||(!atomic_load(&cards_pending)&&now<idle))return;
    cards_next_tick=now+1000;
    cards_scan_job *job=calloc(1,sizeof(*job));if(!job)return;job->job=(disk_job){.deadline=gw_now_ms()+10000,.detached=1,.charge=sizeof(*job),.run=cards_scan_run,.complete=cards_scan_complete,.destroy=cards_scan_destroy};atomic_store(&cards_scanning,1);if(disk_submit(&job->job))cards_scan_destroy(&job->job);
}
