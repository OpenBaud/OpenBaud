/* Storage-worker helpers for the task -> configured device handoff. */
static const cJSON *setup_definition(const cJSON *task)
{
    const cJSON *pkg=find("plugins",js(task,"plugin"));
    if(!strcmp(js(task,"phase"),"installed")){
        if(cJSON_IsTrue(field(pkg,"installed")))return field(pkg,"manifest");
        if(cJSON_IsTrue(field(task,"createOnly")))return NULL;
    }
    return field(task,"nativeDraft");
}
static cJSON *setup_instance(const cJSON *task)
{
    if(*js(task,"setupInstance"))return find("instances",js(task,"setupInstance"));
    if(cJSON_IsTrue(field(task,"createOnly")))return NULL;
    cJSON *in,*found=NULL;
    cJSON_ArrayForEach(in,field(state,"instances"))if(*js(task,"plugin")&&!strcmp(js(in,"plugin"),js(task,"plugin"))) {
        if(found)return NULL;
        found=in;
    }
    return found;
}
static cJSON *setup_defaults(const cJSON *schema,unsigned depth)
{
    if(depth>12)return NULL;
    if(field(schema,"default"))return cJSON_Duplicate(field(schema,"default"),1);
    if(strcmp(js(schema,"type"),"object"))return NULL;
    cJSON *value=cJSON_CreateObject();const cJSON *spec;
    cJSON_ArrayForEach(spec,field(schema,"properties")) {
        cJSON *child=setup_defaults(spec,depth+1);
        if(child)put(value,spec->string,child);
    }
    return value;
}
static void setup_merge(cJSON *to,const cJSON *from,unsigned depth)
{
    if(depth>12||!cJSON_IsObject(to)||!cJSON_IsObject(from))return;
    const cJSON *value;
    cJSON_ArrayForEach(value,from) {
        if(cJSON_IsObject(value)&&cJSON_IsObject(field(to,value->string)))setup_merge(field(to,value->string),value,depth+1);
        else put(to,value->string,cJSON_Duplicate(value,1));
    }
}
static const char *setup_separator(const char *p)
{
    for(;;) {
        if(*p&&strchr(" \t,;/",*p)){p++;continue;}
        if(!strncmp(p,"，",3)||!strncmp(p,"；",3)){p+=3;continue;}
        return p;
    }
}
static int setup_serial(cJSON *channel,const char *parameters)
{
    const char *p=setup_separator(parameters);char *end;
    long baud=strtol(p,&end,10);if(p==end)return 0;p=setup_separator(end);
    if(*p!='8')return 0;
    p=setup_separator(p+1);
    char parity=*p;if(!parity||!strchr("nNeEoO",parity))return 0;p=setup_separator(p+1);
    if(*p!='1'&&*p!='2')return 0;
    int stop=*p-'0';p=setup_separator(p+1);if(*p)return 0;
    put(channel,"baud",cJSON_CreateNumber((double)baud));put(channel,"dataBits",cJSON_CreateNumber(8));
    put(channel,"stopBits",cJSON_CreateNumber(stop));text(channel,"parity",parity=='n'||parity=='N'?"none":parity=='e'||parity=='E'?"even":"odd");return 1;
}
static void setup_address(cJSON *channel,const char *address)
{
    char copy[513];size_t length=strlen(address);if(!length||length>=sizeof(copy))return;
    memcpy(copy,address,length+1);char *host=copy;while(*host==' '||*host=='\t')host++;
    char *tail=host+strlen(host);while(tail>host&&(tail[-1]==' '||tail[-1]=='\t'))*--tail=0;
    char *port=NULL;
    if(*host=='[') {char *close=strchr(host,']');if(!close)return;if(close[1]==':')port=close+2;else if(close[1])return;*close=0;host++;}
    else {char *colon=strrchr(host,':');if(colon&&strchr(host,':')==colon){*colon=0;port=colon+1;}}
    if(port){char *end;long number=strtol(port,&end,10);if(!*port||*end||number<1||number>65535)return;put(channel,"port",cJSON_CreateNumber((double)number));}
    if(*host)text(channel,"host",host);
}
static double setup_poll_hint(const char *goal)
{
    const char *p=strstr(goal,"每");
    if(p)p+=strlen("每");
    else if((p=strstr(goal,"every ")))p+=6;
    else return 0;
    char *end;double seconds=strtod(p,&end);while(*end==' ')end++;
    if(!strncmp(end,"毫秒",6))seconds/=1000;
    else if(!strncmp(end,"分钟",6)||!strncmp(end,"minute",6))seconds*=60;
    else if(strncmp(end,"秒",3)&&strncmp(end,"second",6))return 0;
    return isfinite(seconds)&&seconds>=.1&&seconds<=3600?seconds:0;
}
static cJSON *setup_config(const cJSON *task,const cJSON *definition)
{
    const cJSON *previous=field(task,"nativeConfig"),*answers=field(task,"answers");
    const cJSON *in=setup_instance(task);if(in)previous=field(in,"config");
    cJSON *schema=!strcmp(js(definition,"runtime"),"native")?plugin_native_schema(js(definition,"protocol")):cJSON_Duplicate(field(definition,"configSchema"),1);
    cJSON *config=setup_defaults(schema,0);cJSON_Delete(schema);
    if(!cJSON_IsObject(config)){cJSON_Delete(config);config=cJSON_CreateObject();}
    cJSON *confirmed=cJSON_Duplicate(previous,1);select_config_security(confirmed,previous,js(definition,"protocol"));
    setup_merge(config,confirmed,0);cJSON_Delete(confirmed);
    if(!strcmp(js(definition,"protocol"),"http-client")){
        const char *url=js(answers,"address");
        if(!field(previous,"baseUrl")&&(!strncmp(url,"https://",8)||!strncmp(url,"http://",7))&&!strpbrk(url,"?#@"))
            text(config,"baseUrl",url);
        plugin_http_defaults(config,definition);
    }
    cJSON *channel=field(field(config,"channels"),"device");
    const cJSON *prior_channel=field(field(previous,"channels"),"device");
    if(cJSON_IsObject(channel)) {
        if(!strcmp(js(channel,"transport"),"serial")) {
            if(!field(prior_channel,"path")&&*js(answers,"port"))text(channel,"path",js(answers,"port"));
            if(!field(prior_channel,"baud")&&*js(answers,"parameters")&&!setup_serial(channel,js(answers,"parameters"))) {
                for(unsigned i=0;i<4;i++)cJSON_DeleteItemFromObjectCaseSensitive(channel,((const char*[]){"baud","dataBits","parity","stopBits"})[i]);
            }
        } else if(!strcmp(js(channel,"transport"),"tcp")&&!field(prior_channel,"host")&&*js(answers,"address"))setup_address(channel,js(answers,"address"));
    }
    if(!strcmp(js(definition,"protocol"),"dlt645-2007")&&!field(previous,"meterAddress")&&*js(answers,"meterAddress"))
        text(config,"meterAddress",js(answers,"meterAddress"));
    if(!strcmp(js(definition,"protocol"),"modbus-rtu-slave")) {
        if(!field(previous,"path")&&*js(answers,"port"))text(config,"path",js(answers,"port"));
        if(!field(previous,"baud")&&*js(answers,"parameters")) {
            cJSON *serial=cJSON_CreateObject();int valid=setup_serial(serial,js(answers,"parameters"));
            for(unsigned i=0;i<3;i++) {
                const char *key=((const char*[]){"baud","parity","stopBits"})[i];
                if(!field(previous,key)){if(valid)put(config,key,cJSON_Duplicate(field(serial,key),1));else cJSON_DeleteItemFromObjectCaseSensitive(config,key);}
            }
            cJSON_Delete(serial);
        }
    }
    if((!strcmp(js(definition,"protocol"),"modbus-tcp-server")||!strcmp(js(definition,"protocol"),"mqtt-broker"))&&*js(answers,"address")) {
        cJSON *address=cJSON_CreateObject();setup_address(address,js(answers,"address"));
        if(!field(previous,"listenAddress")&&field(address,"host"))text(config,"listenAddress",js(address,"host"));
        if(!field(previous,"port")&&field(address,"port"))put(config,"port",cJSON_Duplicate(field(address,"port"),1));
        cJSON_Delete(address);
    }
    if(!field(previous,"endpointUrl")&&field(field(field(definition,"configSchema"),"properties"),"endpointUrl")&&*js(answers,"address"))text(config,"endpointUrl",js(answers,"address"));
    if(!field(previous,"pollInterval")&&field(config,"pollInterval")) {
        const cJSON *hint=field(task,"pollHint");
        double seconds=hint?cJSON_GetNumberValue(hint):setup_poll_hint(js(task,"goal"));
        if(seconds>0)put(config,"pollInterval",cJSON_CreateNumber(seconds));
    }
    return config;
}
static int setup_valid(const cJSON *definition,const cJSON *config,char *why,size_t size)
{
    if(!protocol_schema_valid(definition,field(definition,"configSchema"),config)) {snprintf(why,size,"请补齐或修正设备连接配置");return 0;}
    if(!strcmp(js(definition,"runtime"),"native"))return plugin_native_config(definition,config,why,size);
    return 1;
}
static int setup_credentials_only(const cJSON *definition,const cJSON *config)
{
    int http=!strcmp(js(definition,"protocol"),"http-client");
    if(!http&&strcmp(js(definition,"protocol"),"mqtt-broker"))return 0;
    cJSON *probe=cJSON_Duplicate(config,1),*account;unsigned missing=0;char why[192];
    if(http&&*js(probe,"auth")&&strcmp(js(probe,"auth"),"none")&&!*js(probe,"password")){
        text(probe,"password","validation-only-not-a-credential");missing++;
    }
    cJSON_ArrayForEach(account,field(probe,http?"secrets":"accounts"))if(!*js(account,"password")){text(account,"password","validation-only-not-a-credential");missing++;}
    int valid=missing&&setup_valid(definition,probe,why,sizeof(why));cJSON_Delete(probe);return valid;
}
static void setup_revision(const cJSON *task,const cJSON *definition,const cJSON *config,char revision[65])
{
    cJSON *value=cJSON_CreateObject();put(value,"definition",cJSON_Duplicate(definition,1));put(value,"config",cJSON_Duplicate(config,1));
    text(value,"phase",js(task,"phase"));const cJSON *in=setup_instance(task);text(value,"instance",js(in,"id"));flag(value,"enabled",cJSON_IsTrue(field(in,"enabled")));
    if(in)text(value,"name",js(in,"name"));
    char *json=cJSON_PrintUnformatted(value);
    if (json) pf_hash(json,strlen(json),revision); else revision[0]=0;
    free(json);cJSON_Delete(value);
}
/* An upgrade applies a package to its existing fleet. Instance configuration
 * has a separate owner and requires an explicitly selected instance. */
static const cJSON *upgrade_target(const cJSON *task)
{
    if(cJSON_IsTrue(field(task,"createOnly")))return NULL;
    const cJSON *draft=field(task,"nativeDraft");
    const cJSON *pkg=find("plugins",js(draft,"id"));
    if (field(task,"definitionBase")) return draft?draft:field(find("plugins",js(task,"plugin")),"manifest");
    if (draft && cJSON_IsTrue(field(pkg,"installed")) && !*js(task,"plugin") &&
        !*js(task,"setupInstance") && strcmp(js(task,"phase"),"installed")) return draft;
    return NULL;
}
static cJSON *upgrade_setup(const cJSON *task,const cJSON *draft)
{
    const cJSON *pkg=find("plugins",js(draft,"id"));
    char revision[65];
    cJSON *snapshot=cJSON_CreateArray();
    cJSON_AddItemToArray(snapshot,cJSON_Duplicate(draft,1));
    cJSON_AddItemToArray(snapshot,cJSON_CreateString(js(pkg,"packageHash")));
    char *json=cJSON_PrintUnformatted(snapshot);revision[0]=0;
    if(json)pf_hash(json,strlen(json),revision);
    free(json);cJSON_Delete(snapshot);
    cJSON *setup=cJSON_CreateObject();
    text(setup,"plugin",draft?js(draft,"id"):js(task,"plugin"));
    text(setup,"version",*js(task,"definitionVersion")?js(task,"definitionVersion"):js(draft,"version"));
    flag(setup,"definitionOnly",1);flag(setup,"ready",1);
    text(setup,"revision",revision);text(setup,"name",*js(task,"definitionName")?js(task,"definitionName"):js(draft,"name"));
    text(setup,"state",!strcmp(js(task,"phase"),"installed")?"updated":"review");
    return setup;
}
static cJSON *task_setup(const cJSON *task)
{
    const cJSON *upgrade=upgrade_target(task);
    if(upgrade||field(task,"definitionBase"))return upgrade_setup(task,upgrade);
    const cJSON *definition=setup_definition(task);if(!cJSON_IsObject(definition))return NULL;
    cJSON *config=setup_config(task,definition),*setup=cJSON_CreateObject();char why[192]="",revision[65];
    int ready=setup_valid(definition,config,why,sizeof(why));setup_revision(task,definition,config,revision);
    const cJSON *in=setup_instance(task);unsigned count=0;const cJSON *item;
    cJSON_ArrayForEach(item,field(state,"instances"))if(*js(task,"plugin")&&!strcmp(js(item,"plugin"),js(task,"plugin")))count++;
    flag(setup,"ready",ready);flag(setup,"chooseInstance",!cJSON_IsTrue(field(task,"createOnly"))&&!in&&count>1);text(setup,"revision",revision);
    text(setup,"instanceId",js(in,"id"));text(setup,"name",*js(in,"name")?js(in,"name"):js(definition,"name"));
    flag(setup,"enabled",cJSON_IsTrue(field(in,"enabled")));text(setup,"error",js(task,"setupError"));
    text(setup,"state",!ready?"needs_input":in?(cJSON_IsTrue(field(in,"enabled"))?"active":"saved"):"review");
    int credentials=!ready&&setup_credentials_only(definition,config);flag(setup,"credentialsOnly",credentials);
    if(!ready)text(setup,"reason",credentials?"请为接入账号设置密码，其他服务配置已生成":why);
    redact_passwords(config);put(setup,"config",config);return setup;
}
static int task_activate(cJSON *task,const cJSON *req,cJSON **out)
{
    if(field(task,"operation"))return error(out,409,"请等待当前构建或测试完成");
    if(!strcmp(js(task,"phase"),"working"))return error(out,409,"正在生成配置，请等待完成");
    const cJSON *upgrade=upgrade_target(task);
    if (!upgrade && field(task,"definitionBase"))return error(out,409,"目标插件已卸载，请重新选择插件");
    if (upgrade) {
        const cJSON *pkg=find("plugins",js(upgrade,"id"));
        if (!strcmp(js(task,"phase"),"installed")) {
            if(field(task,"unsaved")&&task_save(task))return error(out,503,"无法保存对话配置");
            *out=task_response(task);return 0;
        }
        cJSON *setup=upgrade_setup(task,upgrade);
        if(cJSON_IsTrue(field(pkg,"installed")) && cJSON_Compare(upgrade,field(pkg,"manifest"),1)){
            cJSON_Delete(setup);
            if(task_phase(task,"installed","插件已更新",js(pkg,"id")))return error(out,503,"无法保存对话配置");
            *out=task_response(task);return 0;
        }
        int stale=strcmp(js(req,"revision"),js(setup,"revision")) ||
            !cJSON_IsTrue(field(pkg,"installed")) ||
            (field(task,"definitionBase") && strcmp(js(task,"definitionBase"),js(pkg,"packageHash")));
        cJSON_Delete(setup);
        if(stale)return error(out,409,"目标插件已更新，请重新生成确认卡");
        cJSON *install=cJSON_CreateObject(),*saved=NULL;
        text(install,"action","native.save");text(install,"taskId",js(task,"id"));
        text(install,"baseHash",js(pkg,"packageHash"));
        put(install,"definition",cJSON_Duplicate(upgrade,1));
        if(!field(task,"definitionBase"))text(task,"definitionBase",js(pkg,"packageHash"));
        int code=plugins_action(install,&saved);cJSON_Delete(install);
        if(code){*out=saved;return code;}
        cJSON_Delete(saved);*out=task_response(task);return 0;
    }
    const cJSON *definition=setup_definition(task);if(!definition)return error(out,409,"请先完成插件配置生成或安装");
    cJSON *old=setup_instance(task),*current=setup_config(task,definition),*config=cJSON_Duplicate(field(req,"config"),1);
    if((old&&strcmp(js(old,"plugin"),js(task,"plugin")))||(!old&&cJSON_GetArraySize(field(state,"instances"))>=(int)plugin_instance_limit())) {
        cJSON_Delete(current);cJSON_Delete(config);return error(out,409,"设备关联冲突或设备数量已达上限，请核对设备列表");
    }
    if(!cJSON_IsObject(config)||!bounded_json(config,config_limit(js(definition,"protocol")))) {cJSON_Delete(current);cJSON_Delete(config);return error(out,400,"请提供有效设备配置");}
    select_config_security(config,field(old,"config"),js(definition,"protocol"));restore_config_secrets(config,field(old,"config"),js(definition,"protocol"));
    char why[192]="",revision[65];setup_revision(task,definition,current,revision);cJSON_Delete(current);
    if(!setup_valid(definition,config,why,sizeof(why))){cJSON_Delete(config);return error(out,400,why);}
    int start=cJSON_IsTrue(field(req,"start"));
    const char *name=js(req,"name");
    if(!*name)name=old?js(old,"name"):js(definition,"name");
    int same_config=old&&!strcmp(js(task,"phase"),"installed")&&cJSON_Compare(config,field(old,"config"),1);
    int same_settings=same_config&&!strcmp(name,js(old,"name"));
    int repeated=same_settings&&start==cJSON_IsTrue(field(old,"enabled"));
    int retry=same_settings&&*js(task,"setupError")&&!strcmp(js(req,"revision"),js(task,"setupAttemptRevision"))&&!strcmp(revision,js(task,"setupFailureRevision"));
    if(strcmp(js(req,"revision"),revision)&&!repeated&&!retry){cJSON_Delete(config);return error(out,409,"配置已更新，请重新载入并核对后再确认");}
    if(repeated&&!*js(task,"setupError")){cJSON_Delete(config);*out=task_response(task);return 0;}
    cJSON *setup=task_setup(task);int ambiguous=cJSON_IsTrue(field(setup,"chooseInstance"));cJSON_Delete(setup);
    if(ambiguous){cJSON_Delete(config);return error(out,409,"已有多台设备，请在设备列表中选择");}
    const cJSON *pkg=find("plugins",js(task,"plugin"));int code=0;
    if(strcmp(js(task,"phase"),"installed")||!cJSON_IsTrue(field(pkg,"installed"))) {
        cJSON *install=cJSON_CreateObject(),*saved=NULL;text(install,"action","native.save");text(install,"taskId",js(task,"id"));put(install,"definition",cJSON_Duplicate(definition,1));
        code=plugins_action(install,&saved);cJSON_Delete(install);
        if(code){cJSON_Delete(config);*out=saved;return code;}cJSON_Delete(saved);
    }
    old=setup_instance(task);char identity[33];snprintf(identity,sizeof(identity),"%s",old?js(old,"id"):js(task,"id"));
    if(strlen(identity)!=32||strspn(identity,"0123456789abcdef")!=32){cJSON_Delete(config);return error(out,409,"设备关联无效，请刷新任务后重试");}
    text(task,"setupInstance",identity);cJSON_DeleteItemFromObjectCaseSensitive(task,"setupError");
    cJSON_DeleteItemFromObjectCaseSensitive(task,"setupAttemptRevision");cJSON_DeleteItemFromObjectCaseSensitive(task,"setupFailureRevision");
    if(task_phase(task,js(task,"phase"),"正在保存设备配置",NULL)){cJSON_Delete(config);return error(out,503,"设备关联保存失败，请重试");}
    cJSON *save_req=cJSON_CreateObject(),*saved=NULL;text(save_req,"action","instance.save");text(save_req,"id",identity);text(save_req,"taskId",js(task,"id"));
    text(save_req,"plugin",js(task,"plugin"));text(save_req,"name",name);put(save_req,"config",config);flag(save_req,"enabled",start);
    code=plugins_action(save_req,&saved);cJSON_Delete(save_req);
    if(code) {
        text(task,"setupError",*js(saved,"error")?js(saved,"error"):"设备启动未完成，请检查配置后重试");
        const cJSON *failed_definition=setup_definition(task);cJSON *failed_config=setup_config(task,failed_definition);
        char failed_revision[65];setup_revision(task,failed_definition,failed_config,failed_revision);cJSON_Delete(failed_config);
        text(task,"setupAttemptRevision",js(req,"revision"));text(task,"setupFailureRevision",failed_revision);
        (void)task_phase(task,js(task,"phase"),"设备配置未能应用，请检查后重试",NULL);*out=saved;return code;
    }
    cJSON_Delete(saved);
    if(task_phase(task,js(task,"phase"),start?"设备已启动，连接和有效数据请查看当前状态":"设备配置已保存，尚未启动",NULL))return error(out,503,"设备已保存，任务状态待同步，请刷新核对");
    *out=task_response(task);return 0;
}
