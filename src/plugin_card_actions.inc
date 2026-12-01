/* Registered card actions. Browser review and durable receipts precede control
 * changes. Publication, model calls and restored history never dispatch them. */
static int cards_event_pending(const cJSON *event)
{return !strcmp(js(event,"status"),"running");}
static int cards_action_block(const cJSON *b,const cJSON *spec)
{
    if(!cards_keys(b," type  id  title  items ")||!cJSON_IsArray(field(b,"items"))||cJSON_GetArraySize(field(b,"items"))<1||cJSON_GetArraySize(field(b,"items"))>8)return 0;
    const cJSON *a;cJSON_ArrayForEach(a,field(b,"items")){
        const char *kind=js(a,"kind");
        if(!cards_keys(a," id  label  kind  instanceId  continue ")||!cards_input_id(js(a,"id"))||!cards_string(a,"label",160,1)||!cards_optional_bool(a,"continue"))return 0;
        for(const cJSON *p=a->next;p;p=p->next)if(!strcmp(js(p,"id"),js(a,"id")))return 0;
        if(!strcmp(kind,"submit")){if(field(a,"instanceId"))return 0;}
        else if(!strcmp(kind,"inspect")||!strcmp(kind,"start")||!strcmp(kind,"stop")){char digest[65];if(!cards_id(js(a,"instanceId"),64)||!cards_digest(js(a,"instanceId"),digest))return 0;}
        else return 0;
    }
    (void)spec;return 1;
}
static cJSON *cards_targets(const cJSON *spec)
{
    cJSON *out=cJSON_CreateObject();const cJSON *b,*a;cJSON_ArrayForEach(b,field(spec,"blocks"))if(!strcmp(js(b,"type"),"actions"))cJSON_ArrayForEach(a,field(b,"items"))if(*js(a,"instanceId")){char hash[65];if(cards_digest(js(a,"instanceId"),hash))text(out,js(a,"instanceId"),hash);}
    return out;
}
static const cJSON *cards_registered(cJSON *card,const cJSON *req)
{
    const cJSON *b=cards_block(card,js(req,"blockId"));if(!b||strcmp(js(b,"type"),"actions"))return NULL;
    if(!cards_step_has(card,js(b,"id"),field(card,"stepIndex")?field(card,"stepIndex")->valueint:0))return NULL;
    return cards_field(field(b,"items"),js(req,"actionId"));
}
static cJSON *cards_observed(const char *id,const cJSON *snapshot)
{
    const cJSON *in=find("instances",id),*r=cards_runtime(snapshot,id),*data=field(r,"data");cJSON *out=cJSON_CreateObject();
    flag(out,"enabled",cJSON_IsTrue(field(in,"enabled")));text(out,"phase",*js(r,"phase")?js(r,"phase"):"stopped");
    if(cJSON_IsBool(field(data,"ok")))put(out,"ok",cJSON_Duplicate(field(data,"ok"),1));
    if(cJSON_IsNumber(field(r,"publishedAt")))put(out,"publishedAt",cJSON_Duplicate(field(r,"publishedAt"),1));
    if(*js(data,"error")){char why[513];snprintf(why,sizeof(why),"%s",js(data,"error"));text(out,"error",why);}
    return out;
}
static int cards_owner_snapshot(const char *id,cJSON *snapshot)
{
    cJSON *request=cJSON_CreateObject(),*fresh=NULL;text(request,"id",id);int code=plugin_runtime_request("inspect",request,NULL,0,&fresh);cJSON_Delete(request);
    if(code&&code!=404){cJSON_Delete(fresh);return code;}
    for(int i=cJSON_GetArraySize(snapshot)-1;i>=0;i--)if(!strcmp(js(cJSON_GetArrayItem(snapshot,i),"id"),id))cJSON_DeleteItemFromArray(snapshot,i);
    if(!code)cJSON_AddItemToArray(snapshot,fresh);else cJSON_Delete(fresh);return 0;
}
static int cards_generation_at_least(const char *current,const char *minimum)
{
    if(!*minimum)return 1;
    long current_pid,minimum_pid;unsigned long long current_generation,minimum_generation;char extra;
    return sscanf(current,"%ld:%llu%c",&current_pid,&current_generation,&extra)==2&&sscanf(minimum,"%ld:%llu%c",&minimum_pid,&minimum_generation,&extra)==2&&current_pid==minimum_pid&&current_generation>=minimum_generation;
}
static int cards_refresh_events(cJSON *card,const cJSON *snapshot)
{
    cJSON *e;int changed=0;cJSON_ArrayForEach(e,field(card,"events"))if(cards_event_pending(e)){
        const char *id=js(e,"instanceId"),*kind=js(e,"kind");char hash[65];const cJSON *in=find("instances",id),*r=cards_runtime(snapshot,id);const char *phase=js(r,"phase"),*status=NULL;
        if(!cards_digest(id,hash)||strcmp(hash,js(e,"targetDigest")))status="uncertain";
        else if(!cards_generation_at_least(js(r,"runtimeGeneration"),js(e,"observedGeneration"))){if(time(NULL)-field(e,"createdAt")->valuedouble>=20)status="uncertain";else continue;}
        else if(!strcmp(kind,"start")&&cJSON_IsTrue(field(in,"enabled"))&&!strcmp(phase,"running"))status="succeeded";
        else if(!strcmp(kind,"stop")&&!cJSON_IsTrue(field(in,"enabled"))&&(!r||!strcmp(phase,"stopped")||!strcmp(phase,"idle")))status="succeeded";
        else if(!strcmp(phase,"failed"))status="failed";
        else if(time(NULL)-field(e,"createdAt")->valuedouble>=20)status="uncertain";
        if(status){text(e,"status",status);put(e,"observed",cards_observed(id,snapshot));put(e,"updatedAt",cJSON_CreateNumber((double)time(NULL)));changed=1;}
    }return changed;
}
static int cards_state_revision(const cJSON *card,const cJSON *req)
{return cards_number(req,"stateVersion",0,1000000000)&&floor(field(req,"stateVersion")->valuedouble)==field(req,"stateVersion")->valuedouble&&field(req,"stateVersion")->valuedouble==(field(card,"stateVersion")?field(card,"stateVersion")->valuedouble:0);}
static int cards_input_action(cJSON *card,const cJSON *req,cJSON **out)
{
    if(!cards_state_revision(card,req))return error(out,409,"卡片输入已在其他页面更新，请载入最新内容");
    const char *mode=js(req,"mode");int index=field(card,"stepIndex")?field(card,"stepIndex")->valueint:0,steps=cJSON_GetArraySize(field(field(card,"spec"),"steps"));
    if(strcmp(mode,"save")&&strcmp(mode,"next")&&strcmp(mode,"back"))return error(out,400,"卡片步骤操作无效");
    if((!strcmp(mode,"next")&&(!steps||index>=steps-1))||(!strcmp(mode,"back")&&index<=0))return error(out,409,"请按卡片步骤继续");
    cJSON *snapshot=plugin_runtime_snapshot(),*inputs=cards_inputs(card,field(req,"values"),!strcmp(mode,"next"),index,snapshot);cJSON_Delete(snapshot);
    if(!inputs)return error(out,400,"请检查必填项、选项和表格内容；设备或点位可能已变化");
    cJSON *before=cJSON_Duplicate(cards_state,1);put(card,"inputs",inputs);put(card,"stateVersion",cJSON_CreateNumber((field(card,"stateVersion")?field(card,"stateVersion")->valuedouble:0)+1));
    put(card,"stepIndex",cJSON_CreateNumber(index+(!strcmp(mode,"next")?1:!strcmp(mode,"back")?-1:0)));flag(card,"complete",0);cJSON_DeleteItemFromObjectCaseSensitive(card,"actionReview");
    if(cards_save(1)){cJSON_Delete(cards_state);cards_state=before;return error(out,503,"输入保存失败，当前内容尚未提交");}cJSON_Delete(before);
    snapshot=plugin_runtime_snapshot();*out=cards_public(card,snapshot,0);cJSON_Delete(snapshot);return 0;
}
static char *cards_event_message(const cJSON *card,const cJSON *event)
{
    cJSON *context=cJSON_CreateObject();text(context,"cardId",js(card,"id"));text(context,"requestId",js(event,"requestId"));text(context,"title",js(card,"key"));text(context,"action",js(event,"label"));text(context,"kind",js(event,"kind"));text(context,"status",js(event,"status"));
    for(const char **k=(const char *[]){"values","instanceId","observed","error",NULL};*k;k++)if(field(event,*k))put(context,*k,cJSON_Duplicate(field(event,*k),1));
    char *json=cJSON_PrintUnformatted(context);cJSON_Delete(context);if(!json)return NULL;
    const char *prefix=!strcmp(js(event,"locale"),"en")?"I submitted the following in this conversation card. Continue the original task using these values and the latest card state. Configuration and device controls still require card confirmation.\n":"我已在对话卡片中提交以下内容，请结合卡片最新状态继续处理。配置和设备控制仍须通过卡片确认。\n";
    size_t size=strlen(prefix)+strlen(json)+1;char *message=size<=GW_TEXT_MAX+1?malloc(size):NULL;if(message)snprintf(message,size,"%s%s",prefix,json);free(json);return message;
}
static cJSON *cards_event_response(cJSON *card,cJSON *event)
{
    cJSON *snapshot=plugin_runtime_snapshot(),*out=cJSON_CreateObject();put(out,"card",cards_public(card,snapshot,0));text(out,"requestId",js(event,"requestId"));
    if(cJSON_IsTrue(field(event,"continue"))){char *message=cards_event_message(card,event);if(message){text(out,"message",message);free(message);}}
    cJSON_Delete(snapshot);return out;
}
static int cards_submit(cJSON *card,const cJSON *req,cJSON **out)
{
    if(!cards_id(js(req,"requestId"),64))return error(out,400,"卡片提交标识无效");
    const cJSON *a=cards_registered(card,req);if(!a||(strcmp(js(a,"kind"),"submit")&&strcmp(js(a,"kind"),"inspect")))return error(out,403,"该操作需要先核对并确认");
    cJSON *e;cJSON_ArrayForEach(e,field(card,"events"))if(!strcmp(js(e,"requestId"),js(req,"requestId"))){
        if(strcmp(js(e,"blockId"),js(req,"blockId"))||strcmp(js(e,"actionId"),js(req,"actionId"))||!cJSON_Compare(field(e,"submitted"),field(req,"values"),1))return error(out,409,"提交标识已用于其他内容");
        *out=cards_event_response(card,e);return 0;
    }
    if(!cards_state_revision(card,req))return error(out,409,"卡片输入已在其他页面更新，请载入最新内容");
    if(cJSON_GetArraySize(field(card,"events"))>=32)return error(out,429,"卡片提交记录已达上限，请创建新卡片");
    int submit=!strcmp(js(a,"kind"),"submit"),steps=cJSON_GetArraySize(field(field(card,"spec"),"steps")),index=field(card,"stepIndex")?field(card,"stepIndex")->valueint:0;
    if(submit&&steps&&index!=steps-1)return error(out,409,"请先完成前面的配置步骤");
    cJSON *snapshot=plugin_runtime_snapshot(),*values=cards_inputs(card,field(req,"values"),submit,-1,snapshot);
    if(!values){cJSON_Delete(snapshot);return error(out,400,"请检查必填项、选项和表格内容；设备或点位可能已变化");}
    if(!submit){char hash[65];if(!cards_digest(js(a,"instanceId"),hash)||strcmp(hash,js(field(card,"targets"),js(a,"instanceId")))){cJSON_Delete(values);cJSON_Delete(snapshot);return error(out,409,"目标设备已变化，请重新生成卡片");}}
    cJSON *before=cJSON_Duplicate(cards_state,1);if(!field(card,"events"))put(card,"events",cJSON_CreateArray());e=cJSON_CreateObject();
    text(e,"requestId",js(req,"requestId"));text(e,"blockId",js(req,"blockId"));text(e,"actionId",js(req,"actionId"));text(e,"label",js(a,"label"));text(e,"kind",js(a,"kind"));text(e,"status","succeeded");put(e,"cardRevision",cJSON_Duplicate(field(card,"revision"),1));put(e,"createdAt",cJSON_CreateNumber((double)time(NULL)));put(e,"submitted",cJSON_Duplicate(field(req,"values"),1));
    flag(e,"continue",field(a,"continue")?cJSON_IsTrue(field(a,"continue")):submit);text(e,"feedbackState","ready");
    text(e,"locale",!strcmp(js(req,"locale"),"en")?"en":"zh-CN");
    if(submit){put(e,"values",cJSON_Duplicate(values,1));put(card,"inputs",values);put(card,"stateVersion",cJSON_CreateNumber((field(card,"stateVersion")?field(card,"stateVersion")->valuedouble:0)+1));flag(card,"complete",1);cJSON_DeleteItemFromObjectCaseSensitive(card,"actionReview");}
    else{cJSON_Delete(values);text(e,"instanceId",js(a,"instanceId"));text(e,"targetName",js(find("instances",js(a,"instanceId")),"name"));put(e,"observed",cards_observed(js(a,"instanceId"),snapshot));}
    cJSON_AddItemToArray(field(card,"events"),e);cJSON_Delete(snapshot);
    char *message=cards_event_message(card,e);int failed=!message||cards_save(1);free(message);
    if(failed){cJSON_Delete(cards_state);cards_state=before;return error(out,503,"卡片提交保存失败，内容仍保留在输入框");}cJSON_Delete(before);*out=cards_event_response(card,e);return 0;
}
static int cards_control_review(cJSON *card,const cJSON *req,cJSON **out)
{
    const cJSON *a=cards_registered(card,req);if(!a||(strcmp(js(a,"kind"),"start")&&strcmp(js(a,"kind"),"stop")))return error(out,403,"卡片操作不可用");
    cJSON *e;cJSON_ArrayForEach(e,field(card,"events"))if(cards_event_pending(e))return error(out,409,"请等待当前操作完成");
    char hash[65],nonce[33];const char *id=js(a,"instanceId");
    if(!cards_digest(id,hash)||strcmp(hash,js(field(card,"targets"),id)))return error(out,409,"目标设备已变化，请重新生成卡片");
    if(pf_id(nonce))return error(out,503,"无法准备确认");
    cJSON *snapshot=plugin_runtime_snapshot();if(cards_owner_snapshot(id,snapshot)){cJSON_Delete(snapshot);return error(out,503,"无法读取目标运行状态，请稍后核对");}
    cJSON *review=cJSON_CreateObject();text(review,"nonce",nonce);text(review,"blockId",js(req,"blockId"));text(review,"actionId",js(req,"actionId"));text(review,"kind",js(a,"kind"));text(review,"instanceId",id);text(review,"targetName",js(find("instances",id),"name"));text(review,"targetDigest",hash);text(review,"runtimeGeneration",js(cards_runtime(snapshot,id),"runtimeGeneration"));put(review,"observed",cards_observed(id,snapshot));put(review,"expiresAt",cJSON_CreateNumber((double)time(NULL)+120));put(card,"actionReview",review);
    text(review,"locale",!strcmp(js(req,"locale"),"en")?"en":"zh-CN");
    *out=cJSON_Duplicate(review,1);cJSON_DeleteItemFromObjectCaseSensitive(*out,"targetDigest");cJSON_DeleteItemFromObjectCaseSensitive(*out,"runtimeGeneration");cJSON_Delete(snapshot);
    if(cards_save(0)){cJSON_DeleteItemFromObjectCaseSensitive(card,"actionReview");cJSON_Delete(*out);*out=NULL;return error(out,503,"确认状态保存失败，未执行操作");}return 0;
}
static int cards_control_execute(cJSON *card,const cJSON *req,cJSON **out)
{
    if(!cJSON_IsTrue(field(req,"confirm"))||!cards_id(js(req,"requestId"),64))return error(out,400,"请明确确认本次操作");
    cJSON *e;cJSON_ArrayForEach(e,field(card,"events"))if(!strcmp(js(e,"requestId"),js(req,"requestId"))){
        if(strcmp(js(e,"nonce"),js(req,"nonce")))return error(out,409,"操作标识已用于其他请求");
        *out=cards_event_response(card,e);return 0;
    }
    cJSON *review=field(card,"actionReview"),*snapshot=plugin_runtime_snapshot();const cJSON *a=review?cards_registered(card,review):NULL;const char *id=js(review,"instanceId");char hash[65];
    if(a&&cards_owner_snapshot(id,snapshot)){cJSON_Delete(snapshot);return error(out,503,"无法读取目标运行状态，请稍后核对");}
    if(!a||strcmp(js(review,"nonce"),js(req,"nonce"))||field(review,"expiresAt")->valuedouble<time(NULL)||!cards_digest(id,hash)||strcmp(hash,js(review,"targetDigest"))||strcmp(js(cards_runtime(snapshot,id),"runtimeGeneration"),js(review,"runtimeGeneration"))||cJSON_IsTrue(field(find("instances",id),"enabled"))!=cJSON_IsTrue(field(field(review,"observed"),"enabled"))){
        cJSON_Delete(snapshot);return error(out,409,"确认已过期或设备状态已变化，请重新核对");
    }
    cJSON_ArrayForEach(e,field(card,"events"))if(cards_event_pending(e)){cJSON_Delete(snapshot);return error(out,409,"请等待当前操作完成");}
    if(cJSON_GetArraySize(field(card,"events"))>=32||atomic_load(&cards_pending)>=16){cJSON_Delete(snapshot);return error(out,429,"操作记录或在途请求已达上限");}
    if(!field(card,"events"))put(card,"events",cJSON_CreateArray());
    e=cJSON_Duplicate(review,1);text(e,"requestId",js(req,"requestId"));text(e,"label",js(a,"label"));text(e,"status","running");put(e,"createdAt",cJSON_CreateNumber((double)time(NULL)));put(e,"cardRevision",cJSON_Duplicate(field(card,"revision"),1));flag(e,"continue",cJSON_IsTrue(field(a,"continue")));text(e,"feedbackState","ready");cJSON_AddItemToArray(field(card,"events"),e);cJSON_DeleteItemFromObjectCaseSensitive(card,"actionReview");
    if(cards_save(0)){text(e,"status","not_sent");cJSON_Delete(snapshot);return error(out,503,"操作记录保存失败，未执行操作");}
    const cJSON *current=cards_runtime(snapshot,js(e,"instanceId"));int start=!strcmp(js(e,"kind"),"start"),enabled=cJSON_IsTrue(field(find("instances",js(e,"instanceId")),"enabled"));
    int already=start?enabled&&!strcmp(js(current,"phase"),"running"):!enabled&&(!current||!strcmp(js(current,"phase"),"stopped"));
    cJSON *result=NULL;int code=0;
    if(already)flag(e,"noChange",1);
    else{cJSON *call=cJSON_CreateObject();char action[40];snprintf(action,sizeof(action),"instance.%s",js(e,"kind"));text(call,"action",action);text(call,"id",js(e,"instanceId"));code=plugins_action(call,&result);cJSON_Delete(call);}
    if(code){text(e,"status",code==504?"uncertain":"failed");if(*js(result,"error"))text(e,"error",js(result,"error"));}
    int inspection=cards_owner_snapshot(js(e,"instanceId"),snapshot);
    if(inspection&&!code){text(e,"status","uncertain");text(e,"error","无法读取目标运行状态，请稍后核对");}
    else if(!inspection){text(e,"observedGeneration",js(cards_runtime(snapshot,js(e,"instanceId")),"runtimeGeneration"));put(e,"observed",cards_observed(js(e,"instanceId"),snapshot));if(!code)(void)cards_refresh_events(card,snapshot);}
    cJSON_Delete(result);cJSON_Delete(snapshot);cards_pending_refresh();
    if(cards_save(1)){text(e,"status","uncertain");text(e,"error","操作回执保存未确认，请核对实际状态");}
    *out=cards_event_response(card,e);return 0;
}
int plugins_cards_feedback(const char *thread,const cJSON *reference,char **message)
{
    *message=NULL;if(!cards_init()||!cards_keys(reference," id  requestId "))return 400;
    cJSON *card=cards_find(js(reference,"id"));if(!card||strcmp(js(card,"threadId"),thread))return 404;
    cJSON *e;cJSON_ArrayForEach(e,field(card,"events"))if(!strcmp(js(e,"requestId"),js(reference,"requestId"))){
        if(!cJSON_IsTrue(field(e,"continue"))||strcmp(js(e,"feedbackState"),"ready")||cards_event_pending(e)||field(e,"cardRevision")->valuedouble!=field(card,"revision")->valuedouble)return 409;
        if(cx_state_now()!=CXS_READY)return 409;
        *message=cards_event_message(card,e);if(!*message)return 503;
        text(e,"feedbackState","requested");put(e,"feedbackAt",cJSON_CreateNumber((double)time(NULL)));
        if(cards_save(1)){text(e,"feedbackState","ready");free(*message);*message=NULL;return 503;}return 0;
    }return 404;
}

int plugins_cards_feedback_rejected(const char *thread, const char *id, const char *request_id)
{
    if (!cards_init()) return 503;
    cJSON *card = cards_find(id);
    if (!card || strcmp(js(card,"threadId"),thread)) return 0;
    cJSON *event;
    cJSON_ArrayForEach(event,field(card,"events")) {
        if (strcmp(js(event,"requestId"),request_id) || strcmp(js(event,"feedbackState"),"requested")) continue;
        cJSON *at = cJSON_DetachItemFromObjectCaseSensitive(event,"feedbackAt");
        text(event,"feedbackState","ready");
        if (!cards_save(1)) { cJSON_Delete(at); return 0; }
        text(event,"feedbackState","requested");
        if (at) put(event,"feedbackAt",at);
        return 503;
    }
    return 0;
}
