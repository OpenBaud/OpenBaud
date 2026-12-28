/* Read-only, paginated discovery of the keys the runtime can actually bind. */
static cJSON *source_point(cJSON *points,const char *key)
{
    cJSON *point;cJSON_ArrayForEach(point,points)if(!strcmp(js(point,"key"),key))return point;
    return NULL;
}
static void source_label(cJSON *point,const char *key,const char *value,size_t max)
{
    if(*value&&strlen(value)<=max)text(point,key,value);
}
static int source_available(const cJSON *in)
{
    return cJSON_IsTrue(field(find("plugins",js(in,"plugin")),"installed"));
}
static cJSON *source_points(const cJSON *in,const cJSON *snapshot)
{
    const cJSON *pkg=find("plugins",js(in,"plugin")),*manifest=field(pkg,"manifest"),*rows=field(manifest,"points"),*row;
    if(!cJSON_IsArray(rows)||!strcmp(js(manifest,"protocol"),"http-client"))rows=field(field(in,"config"),"mappings");
    cJSON *points=cJSON_CreateArray();unsigned count=0;
    if(!source_available(in))return points;
    cJSON_ArrayForEach(row,rows) {
        const char *key=js(row,"key");if(!pc_value_key(key)||source_point(points,key)||count++>=128)continue;
        cJSON *point=cJSON_CreateObject();text(point,"key",key);text(point,"name",key);
        source_label(point,"name",js(row,"name"),96);source_label(point,"unit",js(row,"unit"),32);
        text(point,"type","float64");source_label(point,"type",js(row,"type"),16);flag(point,"hasValue",0);
        const char *protocol=js(manifest,"protocol");
        int writer=!strcmp(protocol,"local-io")||!strcmp(protocol,"modbus-tcp")||!strcmp(protocol,"modbus-rtu")||!strcmp(protocol,"melsec-mc")||!strcmp(protocol,"siemens-s7")||!strcmp(protocol,"opcua-client")||!strcmp(protocol,"mqtt-client");
        flag(point,"writable",!strcmp(js(manifest,"runtime"),"native")&&writer&&cJSON_IsTrue(field(row,"writable")));
        if((cJSON_IsNumber(field(row,"scale"))&&field(row,"scale")->valuedouble!=1)||
           (cJSON_IsNumber(field(row,"offset"))&&field(row,"offset")->valuedouble!=0))text(point,"type","float64");
        cJSON_AddItemToArray(points,point);
    }
    const cJSON *runtime=NULL,*entry;cJSON_ArrayForEach(entry,snapshot)if(!strcmp(js(entry,"id"),js(in,"id"))){runtime=entry;break;}
    rows=field(field(runtime,"data"),"channels");unsigned index=0;
    cJSON_ArrayForEach(row,rows) {
        if(index>=128)break;
        char generated[24];snprintf(generated,sizeof(generated),"channel_%u",++index);
        const char *key=*js(row,"key")?js(row,"key"):generated;if(!pc_value_key(key))continue;
        cJSON *point=source_point(points,key);
        if(!point){if(cJSON_GetArraySize(points)>=128)continue;point=cJSON_CreateObject();text(point,"key",key);text(point,"name",key);cJSON_AddItemToArray(points,point);}
        source_label(point,"name",js(row,"name"),96);source_label(point,"unit",js(row,"unit"),32);
        const cJSON *value=field(row,"value");int scalar=!strcmp(js(runtime,"phase"),"running")&&(cJSON_IsBool(value)||(cJSON_IsNumber(value)&&isfinite(value->valuedouble)));
        if(!*js(point,"type"))text(point,"type",cJSON_IsBool(value)?"bool":"float64");
        flag(point,"hasValue",scalar);if(scalar)put(point,"value",cJSON_Duplicate(value,1));
        text(point,"quality",scalar?"unknown":"unavailable");if(scalar)source_label(point,"quality",*js(row,"quality")?js(row,"quality"):js(row,"status"),32);
        if(cJSON_IsNumber(field(row,"timestampMs")))put(point,"timestampMs",cJSON_Duplicate(field(row,"timestampMs"),1));
    }
    return points;
}
static int sources_action(const cJSON *req,cJSON **out)
{
    const cJSON *off=field(req,"offset"),*lim=field(req,"limit"),*selected=field(req,"instanceId");
    if((off&&(!cJSON_IsNumber(off)||!isfinite(off->valuedouble)||off->valuedouble<0||off->valuedouble>1000000||floor(off->valuedouble)!=off->valuedouble))||
       (lim&&(!cJSON_IsNumber(lim)||!isfinite(lim->valuedouble)||lim->valuedouble<1||lim->valuedouble>128||floor(lim->valuedouble)!=lim->valuedouble))||
       (selected&&(!cJSON_IsString(selected)||!*js(req,"instanceId")||strlen(js(req,"instanceId"))>64)))return error(out,400,"采集点查询参数无效");
    cJSON *in=selected?find("instances",js(req,"instanceId")):NULL;if(selected&&!in)return error(out,404,"来源实例不存在");
    if(in&&!source_available(in))return error(out,404,"来源插件未安装或已卸载");
    cJSON *snapshot=plugin_runtime_snapshot(),*items=cJSON_CreateArray();
    if(in){cJSON_Delete(items);items=source_points(in,snapshot);}
    else cJSON_ArrayForEach(in,field(state,"instances")) {
        cJSON *points=source_points(in,snapshot);int n=cJSON_GetArraySize(points);cJSON_Delete(points);if(!n)continue;
        cJSON *item=cJSON_CreateObject();text(item,"id",js(in,"id"));text(item,"name",js(in,"name"));
        text(item,"protocol",js(field(find("plugins",js(in,"plugin")),"manifest"),"protocol"));flag(item,"enabled",cJSON_IsTrue(field(in,"enabled")));
        int running=0;const cJSON *runtime;cJSON_ArrayForEach(runtime,snapshot)if(!strcmp(js(runtime,"id"),js(in,"id")))running=!strcmp(js(runtime,"phase"),"running");
        flag(item,"running",running);cJSON_AddNumberToObject(item,"pointCount",n);cJSON_AddItemToArray(items,item);
    }
    unsigned offset=off?(unsigned)off->valueint:0,limit=lim?(unsigned)lim->valueint:64,total=(unsigned)cJSON_GetArraySize(items);
    *out=cJSON_CreateObject();cJSON *page=cJSON_AddArrayToObject(*out,selected?"points":"sources");
    for(unsigned i=offset;i<total&&i-offset<limit;i++)cJSON_AddItemToArray(page,cJSON_Duplicate(cJSON_GetArrayItem(items,(int)i),1));
    cJSON_AddNumberToObject(*out,"total",total);if(offset<total&&total-offset>limit)cJSON_AddNumberToObject(*out,"nextOffset",offset+limit);else put(*out,"nextOffset",cJSON_CreateNull());
    if(selected)text(*out,"instanceId",js(req,"instanceId"));
    cJSON_Delete(items);cJSON_Delete(snapshot);return 0;
}
/* Devices the user attached to a message from the composer's "+" (docs/91 §10.2 pattern): what the
 * gateway knows of each at send time, with at most cap points each (fewer when it would not fit). */
static cJSON *device_context(const cJSON *refs,const cJSON *snapshot,int cap,int *status)
{
    cJSON *root=cJSON_CreateObject(),*devices=cJSON_AddArrayToObject(root,"devices");const cJSON *r;
    cJSON *packages=cJSON_AddArrayToObject(root,"plugins");
    text(root,"kind","plugin-devices");cJSON_AddNumberToObject(root,"version",1);
    text(root,"note","Devices or services the user attached to this message from the gateway's plugins; the user means these. "
        "Readings are the latest the gateway held when the message was sent. For fresh readings call gateway_plugins "
        "action=variables with instanceId; for a device tool call action=call with id=instanceId, tool and arguments. "
        "Writes follow the gateway's write rules and the user's confirmation. Never invent readings. "
        "An attached pluginId identifies an installed package. To edit its definition, read gateway_plugins "
        "plugin.get with that id. For native plugins use native.save with the same id, a new version and "
        "the returned baseHash. For custom plugins build a private temporary copy following the builder skill, then install it with id and baseHash. "
        "Keep device configuration separate. Neither edit needs a creation task.");
    cJSON_ArrayForEach(r,refs) {
        if(!strcmp(js(r,"kind"),"plugin")){
            const char *id=js(r,"id");const cJSON *pkg=find("plugins",id);
            if(!pf_name(id)||lookup(packages,"pluginId",id)){*status=400;break;}
            if(!cJSON_IsTrue(field(pkg,"installed"))){*status=404;break;}
            const cJSON *manifest=field(pkg,"manifest");
            cJSON *p=cJSON_CreateObject();text(p,"pluginId",id);text(p,"name",js(manifest,"name"));
            text(p,"version",js(manifest,"version"));text(p,"protocol",js(manifest,"protocol"));
            cJSON_AddItemToArray(packages,p);continue;
        }
        const char *id=js(r,"instanceId");cJSON *in=strcmp(js(r,"kind"),"device")||!*id||strlen(id)>64?NULL:find("instances",id);
        if(!in){*status=strcmp(js(r,"kind"),"device")||!*id||strlen(id)>64?400:404;break;}
        const cJSON *seen;int again=0;cJSON_ArrayForEach(seen,devices)if(!strcmp(js(seen,"instanceId"),id))again=1;
        if(again){*status=400;break;}
        const cJSON *pkg=find("plugins",js(in,"plugin")),*manifest=field(pkg,"manifest"),*runtime=NULL,*entry,*tool;
        cJSON_ArrayForEach(entry,snapshot)if(!strcmp(js(entry,"id"),id)){runtime=entry;break;}
        cJSON *d=cJSON_CreateObject();cJSON_AddItemToArray(devices,d);
        cJSON_AddNumberToObject(d,"ref",cJSON_GetArraySize(devices));text(d,"instanceId",id);text(d,"name",js(in,"name"));
        text(d,"pluginId",js(in,"plugin"));text(d,"plugin",*js(pkg,"name")?js(pkg,"name"):js(in,"plugin"));text(d,"protocol",js(manifest,"protocol"));
        flag(d,"enabled",cJSON_IsTrue(field(in,"enabled")));text(d,"phase",runtime?js(runtime,"phase"):"stopped");
        if(*js(runtime,"error"))text(d,"error",js(runtime,"error"));
        if(*js(field(runtime,"data"),"state"))text(d,"state",js(field(runtime,"data"),"state"));
        const cJSON *at=field(runtime,"receivedAt");if(!cJSON_IsNumber(at))at=field(runtime,"publishedAt");
        if(cJSON_IsNumber(at)&&at->valuedouble>0)cJSON_AddNumberToObject(d,"lastPacketMs",at->valuedouble);
        const char *protocol=js(manifest,"protocol");
        if(!strcmp(protocol,"dlt645-2007")||!strcmp(protocol,"local-io")||!strcmp(protocol,"modbus-tcp")||!strcmp(protocol,"modbus-rtu")||!strcmp(protocol,"melsec-mc")||!strcmp(protocol,"siemens-s7")||
           (!strcmp(protocol,"http-client")&&cJSON_GetArraySize(field(field(in,"config"),"mappings")))||
           (!strcmp(protocol,"mqtt-client")&&cJSON_GetArraySize(field(manifest,"points"))))
            flag(d,"recordsHistory",!cJSON_IsFalse(field(in,"history")));
        cJSON *tools=cJSON_AddArrayToObject(d,"tools");
        cJSON_ArrayForEach(tool,field(manifest,"tools"))if(*js(tool,"name"))cJSON_AddItemToArray(tools,cJSON_CreateString(js(tool,"name")));
        cJSON *points=source_points(in,snapshot),*list=cJSON_AddArrayToObject(d,"points"),*point;int n=0;
        cJSON_AddNumberToObject(d,"pointCount",cJSON_GetArraySize(points));
        cJSON_ArrayForEach(point,points) {
            if(n++>=cap)break;
            cJSON *o=cJSON_CreateObject();text(o,"key",js(point,"key"));
            if(strcmp(js(point,"name"),js(point,"key")))text(o,"name",js(point,"name"));
            if(*js(point,"unit"))text(o,"unit",js(point,"unit"));
            if(cJSON_IsTrue(field(point,"writable")))flag(o,"writable",1);
            if(cJSON_IsTrue(field(point,"hasValue"))){put(o,"value",cJSON_Duplicate(field(point,"value"),1));text(o,"quality",js(point,"quality"));
                if(cJSON_IsNumber(field(point,"timestampMs")))put(o,"atMs",cJSON_Duplicate(field(point,"timestampMs"),1));}
            cJSON_AddItemToArray(list,o);
        }
        if(cJSON_GetArraySize(points)>cap)cJSON_AddNumberToObject(d,"pointsOmitted",cJSON_GetArraySize(points)-cap);
        cJSON_Delete(points);
    }
    return root;
}
int plugins_turn_context(const cJSON *refs,char **out)
{
    *out=NULL;
    if(initialized!=1)return 503;
    if(!cJSON_IsArray(refs)||cJSON_GetArraySize(refs)<1||cJSON_GetArraySize(refs)>GW_HISTORY_REFS_MAX)return 400;
    cJSON *snapshot=plugin_runtime_snapshot();int status=0;char *json=NULL;size_t len=0;
    static const int caps[]={32,16,8,0};   /* fewer points until it fits */
    for(size_t i=0;i<sizeof(caps)/sizeof(*caps);i++) {
        cJSON *root=device_context(refs,snapshot,caps[i],&status);
        free(json);json=status?NULL:cJSON_PrintUnformatted(root);cJSON_Delete(root);
        if(status)break;
        if(!json){status=503;break;}
        len=strlen(GW_DEVICE_CONTEXT_PREFIX)+strlen(json);
        if(len<=GW_DEVICE_CONTEXT_MAX)break;
        if(i+1==sizeof(caps)/sizeof(*caps))status=413;
    }
    cJSON_Delete(snapshot);
    if(status){free(json);return status;}
    *out=malloc(len+1);
    if(!*out){free(json);return 503;}
    snprintf(*out,len+1,"%s%s",GW_DEVICE_CONTEXT_PREFIX,json);free(json);
    return 0;
}
/* MQTT northbound reports (docs/53): each names an installed device other than this one and points it has. */
/* A model-wide rule (docs/94 §15): the model is an installed plugin with that point (writable, for control). */
static const cJSON *model_point(const char *model,const char *key)
{
    const cJSON *pkg=find("plugins",model),*p;
    if(!pkg||!cJSON_IsTrue(field(pkg,"installed"))) return NULL;
    cJSON_ArrayForEach(p,field(field(pkg,"manifest"),"points")) if(!strcmp(js(p,"key"),key)) return p;
    return NULL;
}
static int report_sources_valid(const char *self,const cJSON *config,int http,char *why,size_t size)
{
    const cJSON *row,*key;cJSON *snapshot=NULL;int valid=1;
    cJSON_ArrayForEach(row,field(config,"reports")) {
        if(http&&!cJSON_GetArraySize(field(row,"points")))continue;
        const char *model=js(row,"model");
        if(*model) {
            const cJSON *pkg=find("plugins",model);
            if(!pkg||!cJSON_IsTrue(field(pkg,"installed"))){snprintf(why,size,"上报的型号不存在或已卸载");valid=0;break;}
            cJSON_ArrayForEach(key,field(row,"points"))if(!model_point(model,cJSON_IsString(key)?key->valuestring:"")){
                snprintf(why,size,"型号“%.60s”没有点位 %.48s",js(pkg,"name"),cJSON_IsString(key)?key->valuestring:"");valid=0;break;
            }
            if(!valid)break;
            continue;
        }
        const char *id=js(row,"instanceId");const cJSON *in=find("instances",id);
        if(!in||!strcmp(id,self)){snprintf(why,size,"上报的设备不存在，或者是当前设备本身");valid=0;break;}
        if(!source_available(in)){snprintf(why,size,"上报设备的插件未安装或已卸载");valid=0;break;}
        if(!snapshot)snapshot=plugin_runtime_snapshot();
        cJSON *points=source_points(in,snapshot);
        cJSON_ArrayForEach(key,field(row,"points"))if(!source_point(points,cJSON_IsString(key)?key->valuestring:"")){
            snprintf(why,size,"设备“%.60s”没有点位 %.48s",js(in,"name"),cJSON_IsString(key)?key->valuestring:"");valid=0;break;
        }
        cJSON_Delete(points);if(!valid)break;
    }
    /* Platform control: only points opened for writing at their source can be written from the platform. */
    if(valid)cJSON_ArrayForEach(row,field(config,"controls")) {
        const char *model=js(row,"model");
        if(*model) {
            const cJSON *pkg=find("plugins",model),*point=model_point(model,js(row,"point"));
            if(!pkg||!cJSON_IsTrue(field(pkg,"installed"))){snprintf(why,size,"控制的型号不存在或已卸载");valid=0;break;}
            if(!point||!cJSON_IsTrue(field(point,"writable"))){snprintf(why,size,"型号“%.60s”的点位 %.48s 没有开放写入，平台不能控制",js(pkg,"name"),js(row,"point"));valid=0;break;}
            continue;
        }
        const char *id=js(row,"instanceId");const cJSON *in=find("instances",id);
        if(!in||!strcmp(id,self)){snprintf(why,size,"控制的设备不存在，或者是这台 MQTT 设备本身");valid=0;break;}
        if(!source_available(in)){snprintf(why,size,"控制设备的插件未安装或已卸载");valid=0;break;}
        if(!snapshot)snapshot=plugin_runtime_snapshot();
        cJSON *points=source_points(in,snapshot);const cJSON *point=source_point(points,js(row,"point"));
        if(!point||!cJSON_IsTrue(field(point,"writable"))){
            snprintf(why,size,"设备“%.60s”的点位 %.48s 没有开放写入，平台不能控制",js(in,"name"),js(row,"point"));valid=0;
        }
        cJSON_Delete(points);if(!valid)break;
    }
    cJSON_Delete(snapshot);return valid;
}
static int service_sources_valid(const cJSON *task,const cJSON *config,char *why,size_t size)
{
    const cJSON *row;cJSON *snapshot=NULL;int valid=1;
    cJSON_ArrayForEach(row,field(config,"mappings"))if(!strcmp(js(row,"source"),"instance")) {
        const char *id=js(row,"sourceInstance"),*key=js(row,"sourceKey");const cJSON *in=find("instances",id);
        if(in&&!source_available(in)){snprintf(why,size,"来源插件未安装或已卸载");valid=0;break;}
        if(!snapshot)snapshot=plugin_runtime_snapshot();
        cJSON *points=in?source_points(in,snapshot):NULL;
        cJSON *point=points?source_point(points,key):NULL;int found=point!=NULL;
        if(cJSON_IsTrue(field(row,"writable"))&&(!point||!cJSON_IsTrue(field(point,"writable")))){cJSON_Delete(points);snprintf(why,size,"来源点位未开放设备写权限，请先配置采集点并确认设备支持写入");valid=0;break;}
        cJSON_Delete(points);
        if(!found||!strcmp(id,js(task,"id"))||!strcmp(id,js(task,"setupInstance"))) {
            snprintf(why,size,"来源采集点不存在或引用自身，请先查询 variables 确认实例和点位");valid=0;break;
        }
    }
    cJSON_Delete(snapshot);return valid;
}
