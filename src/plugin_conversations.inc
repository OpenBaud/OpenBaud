/* Plugin confirmation data belongs to the conversation, alongside its cards.
 * The transcript owns the user's text. Keep only a digest to identify the
 * original message on history reload. Workspaces contain build artifacts. */
#define CONTEXT_BYTES (4u * 1024u * 1024u)
static char contexts_dir[640];
static cJSON *conversation_setups,*unreadable_contexts;
static int context_scan_incomplete;

static int workspace_id(const char *id)
{
    return strlen(id)==32 && strspn(id,"0123456789abcdef")==32;
}
static cJSON *lookup(cJSON *list,const char *key,const char *value)
{
    cJSON *item;
    cJSON_ArrayForEach(item,list) if(!strcmp(js(item,key),value))return item;
    return NULL;
}
static void context_filename(const char *thread,char name[70])
{
    char hash[65];pf_hash(thread,strlen(thread),hash);
    snprintf(name,70,"%s.json",hash);
}
static cJSON *context_item(const cJSON *setup)
{
    static const char *const keys[]={
        "id","requestId","goalHash","createOnly","creationHash","pendingCreationInstall","protocol","phase","documentsOnly","submission","references",
        "questions","message","nativeConfig","plugin","setupInstance","definitionBase","definitionVersion","definitionName","operation",
        "buildEvidence","testEvidence","setupError","setupAttemptRevision","setupFailureRevision",
        "createdAt","updatedAt","replacementThread","serviceCard","pollHint"
    };
    cJSON *item=cJSON_CreateObject();
    if(!item)return NULL;
    for(size_t i=0;i<sizeof(keys)/sizeof(keys[0]);i++){
        const cJSON *v=field(setup,keys[i]);
        if(v && !cJSON_AddItemToObject(item,keys[i],cJSON_Duplicate(v,1)))goto fail;
    }
    if(!strcmp(js(setup,"phase"),"installed")&&(*js(setup,"setupInstance")||field(setup,"definitionBase")))
        cJSON_DeleteItemFromObjectCaseSensitive(item,"nativeConfig");
    const cJSON *answers=field(setup,"answers"),*draft=field(setup,"nativeDraft");
    if(answers && !cJSON_Compare(answers,field(field(setup,"submission"),"answers"),1) &&
       !cJSON_AddItemToObject(item,"answers",cJSON_Duplicate(answers,1)))goto fail;
    if(draft && strcmp(js(setup,"phase"),"installed") &&
       !cJSON_AddItemToObject(item,"nativeDraft",cJSON_Duplicate(draft,1)))goto fail;
    return item;
fail:
    cJSON_Delete(item);return NULL;
}
static int write_context(const char *thread)
{
    char name[70],path[768];context_filename(thread,name);
    if(context_scan_incomplete||field(unreadable_contexts,name))return -1;
    snprintf(path,sizeof(path),"%s/%s",contexts_dir,name);
    cJSON *doc=cJSON_CreateObject(),*items=cJSON_AddArrayToObject(doc,"setups");
    int failed=!items||!cJSON_AddStringToObject(doc,"threadId",thread);
    const cJSON *setup;
    cJSON_ArrayForEach(setup,conversation_setups){
        if(failed||strcmp(js(setup,"threadId"),thread))continue;
        cJSON *item=context_item(setup);
        if(!item||!cJSON_AddItemToArray(items,item)){cJSON_Delete(item);failed=1;}
    }
    if(!failed) {
        char *encoded=cJSON_PrintUnformatted(doc);
        failed=!encoded||strlen(encoded)>CONTEXT_BYTES||pf_write(path,encoded,strlen(encoded));
        free(encoded);
    }
    cJSON_Delete(doc);return failed?-1:0;
}
static int remove_context(const char *thread)
{
    char name[70];context_filename(thread,name);
    int fd=open(contexts_dir,O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return errno==ENOENT?0:-1;
    int code=unlinkat(fd,name,0);
    if(code && errno==ENOENT)code=0;
    if(!code)code=fsync(fd);
    close(fd);if(!code)cJSON_DeleteItemFromObjectCaseSensitive(unreadable_contexts,name);
    return code;
}
static int read_context(const char *name)
{
    char path[768],expected[70];
    snprintf(path,sizeof(path),"%s/%s",contexts_dir,name);
    cJSON *doc=pf_json(path,CONTEXT_BYTES);
    const char *thread=js(doc,"threadId");
    context_filename(thread,expected);
    cJSON *items=field(doc,"setups");
    int valid=*thread && strlen(thread)<80 && !strcmp(name,expected) && cJSON_IsArray(items);
    cJSON *entry;
    cJSON_ArrayForEach(entry,items){
        const char *id=js(entry,"id");
        if(!workspace_id(id)||lookup(conversation_setups,"id",id)||lookup(items,"id",id)!=entry){valid=0;break;}
    }
    while(valid && items->child){
        cJSON *item=cJSON_DetachItemFromArray(items,0);
        const char *id=js(item,"id");
        char workspace[768];snprintf(workspace,sizeof(workspace),"%s/workspaces/%s",root,id);
        text(item,"workspace",workspace);text(item,"threadId",thread);flag(item,"conversationOnly",1);
        if(!field(item,"answers")&&field(field(item,"submission"),"answers"))
            put(item,"answers",cJSON_Duplicate(field(field(item,"submission"),"answers"),1));
        if(!cJSON_AddItemToArray(conversation_setups,item)){cJSON_Delete(item);valid=0;}
    }
    cJSON_Delete(doc);return valid?0:-1;
}
static int load_contexts(void)
{
    conversation_setups=cJSON_CreateArray();
    unreadable_contexts=cJSON_CreateObject();
    if(!conversation_setups||!unreadable_contexts)return -1;
    snprintf(contexts_dir,sizeof(contexts_dir),"%s/conversation-cards/plugin-setup",root);
    DIR *dir=opendir(contexts_dir);
    if(!dir){
        if(errno!=ENOENT){context_scan_incomplete=1;gw_log("Cannot read plugin conversation configurations");}
        return 0;
    }
    struct dirent *entry;
    while((entry=readdir(dir))){
        const char *name=entry->d_name;
        if(strlen(name)==69&&strspn(name,"0123456789abcdef")==64&&!strcmp(name+64,".json")&&read_context(name)){
            gw_log("Cannot load conversation setup %s",name);flag(unreadable_contexts,name,1);
        }
    }
    closedir(dir);return 0;
}
static int persist_context(cJSON *old,const cJSON *next)
{
    cJSON *entry=cJSON_Duplicate(next,1);
    if(!entry)return -1;
    /* Detach the previous object without freeing it until the atomic write commits. */
    if(old)cJSON_DetachItemViaPointer(conversation_setups,old);
    cJSON_AddItemToArray(conversation_setups,entry);
    if(write_context(js(next,"threadId"))){
        cJSON_Delete(cJSON_DetachItemViaPointer(conversation_setups,entry));
        if(old)cJSON_AddItemToArray(conversation_setups,old);
        return -1;
    }
    cJSON_Delete(old);
    httpd_broadcast("plugins_changed","{}");return 0;
}
