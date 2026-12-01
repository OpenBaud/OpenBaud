/* Included by the serialized LAN Bridge storage owner, after file helpers. */
enum { LC_KERNEL=1, LC_LOCAL, LC_FETCH, LC_PROBE };
static void read_files(void);
static void complete_command(int code);
static int native_valid(const cJSON *o)
{
    if (!cJSON_IsObject(o) || cJSON_GetArraySize(o)!=5) return 0;
    const cJSON *a,*b;
    cJSON_ArrayForEach(a,o) for (b=a->next;b;b=b->next) if (!strcmp(a->string,b->string)) return 0;
    const cJSON *schema=cJSON_GetObjectItemCaseSensitive(o,"schema"),*adopt=cJSON_GetObjectItemCaseSensitive(o,"adopt");
    if (!cJSON_IsObject(adopt) || cJSON_GetArraySize(adopt)>3) return 0;
    cJSON_ArrayForEach(a,adopt) {
        if ((strcmp(a->string,"wg0") && strcmp(a->string,"vxlan-lb") && strcmp(a->string,"br0")) ||
            !cJSON_IsNumber(a) || a->valuedouble<0 || a->valuedouble>INT_MAX || a->valuedouble!=a->valueint) return 0;
        for (b=a->next;b;b=b->next) if (!strcmp(a->string,b->string)) return 0;
    }
    return cJSON_IsNumber(schema) && schema->valuedouble==1 &&
        cJSON_IsBool(cJSON_GetObjectItemCaseSensitive(o,"enabled")) &&
        cJSON_IsBool(cJSON_GetObjectItemCaseSensitive(o,"autostart")) &&
        *str(o,"bootId") && strlen(str(o,"bootId"))<64 &&
        strspn(str(o,"bootId"),"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")==strlen(str(o,"bootId"));
}
static void set_bool(cJSON *o,const char *name,int value)
{
    cJSON *v=cJSON_CreateBool(value);
    if (cJSON_GetObjectItemCaseSensitive(o,name)) cJSON_ReplaceItemInObjectCaseSensitive(o,name,v);
    else cJSON_AddItemToObject(o,name,v);
}
static void set_string(cJSON *o,const char *name,const char *value)
{
    cJSON *v=cJSON_CreateString(value);
    if (cJSON_GetObjectItemCaseSensitive(o,name)) cJSON_ReplaceItemInObjectCaseSensitive(o,name,v);
    else cJSON_AddItemToObject(o,name,v);
}
static char *native_text(int enabled,int autostart)
{
    char boot[64]; if (lb_boot_id(boot)) return NULL;
    cJSON *o=l.native_state?cJSON_Duplicate(l.native_state,1):cJSON_CreateObject();
    if (!o) return NULL;
    if (!l.native_state) { cJSON_AddNumberToObject(o,"schema",1); cJSON_AddItemToObject(o,"adopt",cJSON_CreateObject()); }
    if (strcmp(str(o,"bootId"),boot)) cJSON_ReplaceItemInObjectCaseSensitive(o,"adopt",cJSON_CreateObject());
    set_bool(o,"enabled",enabled); set_bool(o,"autostart",autostart); set_string(o,"bootId",boot);
    char *text=native_valid(o)?cJSON_PrintUnformatted(o):NULL; cJSON_Delete(o); return text;
}
static char *native_read(void)
{
    char *text=read_json_text(l.native_file);
    cJSON_Delete(l.native_state); l.native_state=text?gw_json_parse(text,strlen(text)):NULL;
    l.native_valid=native_valid(l.native_state); l.native_enabled=0;
    if (!l.native_valid) return text;
    l.autostart=cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(l.native_state,"autostart"));
    l.native_enabled=cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(l.native_state,"enabled"));
    char boot[64];
    if (lb_boot_id(boot)) { l.native_valid=0; return text; }
    if (strcmp(str(l.native_state,"bootId"),boot) && !l.pending) {
        /* OS boot follows autostart; a process restart honors the prior stop. */
        char *updated=native_text(l.autostart,l.autostart);
        if (updated && !setup_write_file(l.native_file,updated,strlen(updated),0600)) {
            free(text); text=updated;
            cJSON_Delete(l.native_state); l.native_state=gw_json_parse(text,strlen(text));
            l.native_enabled=l.autostart;
        } else { free(updated); l.native_valid=0; }
    }
    return text;
}
static int native_unchanged(int candidate_only)
{
    const cJSON *before=cJSON_GetObjectItemCaseSensitive(l.transaction,"nativeState"),
                *candidate=cJSON_GetObjectItemCaseSensitive(l.transaction,"candidateNativeState");
    if (!before && !candidate) return 1; /* receipts written by older releases */
    char *text=NULL; if (read_optional(l.native_file,&text)) return 0;
    const char *actual=text?text:"";
    int same=(!candidate_only && cJSON_IsString(before) && !strcmp(actual,before->valuestring)) ||
             (cJSON_IsString(candidate) && !strcmp(actual,candidate->valuestring));
    free(text); return same;
}
static cJSON *transaction_native(const cJSON *tx)
{
    const char *text=str(tx,"nativeState");
    cJSON *state=*text?gw_json_parse(text,strlen(text)):NULL;
    if (native_valid(state)) return state;
    cJSON_Delete(state);
    return NULL;
}
static int transaction_enabled(const cJSON *tx)
{
    cJSON *state=transaction_native(tx);
    int enabled=state?cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(state,"enabled")):
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(tx,"active"));
    cJSON_Delete(state);
    return enabled;
}
static int rollback_runtime(int *active)
{
    *active=cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(l.transaction,"active"));
    if (!cJSON_GetObjectItemCaseSensitive(l.transaction,"nativeState")) return 0;
    cJSON *state=transaction_native(l.transaction);
    char boot[64];
    int bad=!state || lb_boot_id(boot);
    /* Let normal startup follow autostart after the pending record is cleared. */
    if (!bad && strcmp(str(state,"bootId"),boot)) *active=0;
    cJSON_Delete(state);
    return bad?-1:0;
}
static void native_cleanup_io(void)
{
    if (l.multi && l.easy) curl_multi_remove_handle(l.multi,l.easy);
    if (l.easy) curl_easy_cleanup(l.easy);
    if (l.multi) curl_multi_cleanup(l.multi);
    l.easy=NULL; l.multi=NULL; free(l.fetch_url); l.fetch_url=NULL;
    if (l.probe_fd>=0) close(l.probe_fd);
    l.probe_fd=-1; l.command=0;
}
static int native_begin(int stage,int action)
{
    if (l.command || !l.controller_open) return -1;
    read_files();
    if (lb_kernel_begin(action,&l.conf,l.configured)) return -1;
    l.stage=stage; l.command=LC_KERNEL; l.command_timed_out=0; return 0;
}
static int inspect_service(int stage) { return native_begin(stage,LBK_SCAN); }
static int service(int stage,const char *verb)
{
    if (stage==BOOT || stage==RB_BOOT) {
        const cJSON *v=cJSON_GetObjectItemCaseSensitive(l.transaction,stage==BOOT?"candidateNativeState":"nativeState");
        char *fallback=NULL;
        if (!cJSON_IsString(v)) fallback=native_text(stage==BOOT?l.desired_active:
            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(l.transaction,"active")),!strcmp(verb,"enable"));
        const char *text=cJSON_IsString(v)?v->valuestring:fallback;
        int bad=!text || setup_write_file(l.native_file,text,strlen(text),0600);
        free(fallback); if (bad) return -1;
        free(native_read()); l.stage=stage; l.command=LC_LOCAL; return 0;
    }
    return native_begin(stage,!strcmp(verb,"stop")?LBK_DOWN:LBK_UP);
}
static void native_output(void)
{
    const lb_kernel_status *s=lb_kernel_snapshot();
    l.wireguard=s->wireguard; l.vxlan=s->vxlan; l.bridge=s->bridge;
    l.handshake=s->handshake; l.received=s->received; l.sent=s->sent;
    snprintf(l.output,sizeof(l.output),"ActiveState=%s\nUnitFileState=%s\nLoadState=loaded\nResult=%s\n",
             s->active?"active":"inactive",l.autostart?"enabled":"disabled",s->error?"ownership-conflict":"success");
    l.used=strlen(l.output);
}
static size_t fetched(char *data,size_t size,size_t count,void *userdata)
{
    (void)userdata;
    if (size && count>SIZE_MAX/size) return 0;
    size_t n=size*count; if (n>LB_CONFIG_MAX-l.used) return 0;
    memcpy(l.output+l.used,data,n); l.used+=n; l.output[l.used]=0; return n;
}
static int begin_fetch(void)
{
    l.easy=curl_easy_init(); l.multi=curl_multi_init();
    if (!l.easy || !l.multi) { native_cleanup_io(); return -1; }
    char *public_key=curl_easy_escape(l.easy,l.public_key,0);
    if (!public_key || asprintf(&l.fetch_url,"%s%cpubkey=%s",l.trust.url,strchr(l.trust.url,'?')?'&':'?',public_key)<0) {
        curl_free(public_key); native_cleanup_io(); return -1;
    }
    curl_free(public_key); l.used=0; l.output[0]=0;
    curl_easy_setopt(l.easy,CURLOPT_URL,l.fetch_url);
    curl_easy_setopt(l.easy,CURLOPT_PROTOCOLS,(long)(CURLPROTO_HTTP|CURLPROTO_HTTPS));
    curl_easy_setopt(l.easy,CURLOPT_FOLLOWLOCATION,0L);
    curl_easy_setopt(l.easy,CURLOPT_SSL_VERIFYPEER,1L); curl_easy_setopt(l.easy,CURLOPT_SSL_VERIFYHOST,2L);
    curl_easy_setopt(l.easy,CURLOPT_PROXY,""); curl_easy_setopt(l.easy,CURLOPT_NOPROXY,"*");
    curl_easy_setopt(l.easy,CURLOPT_CONNECTTIMEOUT,8L); curl_easy_setopt(l.easy,CURLOPT_TIMEOUT,25L);
    curl_easy_setopt(l.easy,CURLOPT_NOSIGNAL,1L); curl_easy_setopt(l.easy,CURLOPT_WRITEFUNCTION,fetched);
    if (curl_multi_add_handle(l.multi,l.easy)!=CURLM_OK) { native_cleanup_io(); return -1; }
    l.stage=FETCH; l.command=LC_FETCH; l.command_timed_out=0; return 0;
}
static unsigned short probe_checksum(const void *data,size_t size)
{
    const unsigned char *p=data; unsigned sum=0;
    while (size>1) { sum+=(unsigned)((p[0]<<8)|p[1]); p+=2; size-=2; }
    if (size) sum+=(unsigned)p[0]<<8;
    while (sum>>16) sum=(sum&65535)+(sum>>16);
    return htons((unsigned short)~sum);
}
static int begin_probe(const char *iface)
{
    const char *fake=setting("GW_LANBRIDGE_PROBE_SOCKET","");
    if (*fake) {
        struct sockaddr_un local={.sun_family=AF_UNIX},peer={.sun_family=AF_UNIX};
        if (strlen(fake)>=sizeof(peer.sun_path)) return -1;
        cp(peer.sun_path,sizeof(peer.sun_path),fake);
        l.probe_fd=socket(AF_UNIX,SOCK_DGRAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
        if (l.probe_fd<0 || bind(l.probe_fd,(struct sockaddr *)&local,sizeof(sa_family_t)) ||
            connect(l.probe_fd,(struct sockaddr *)&peer,sizeof(peer))) { native_cleanup_io(); return -1; }
    } else {
        l.probe_fd=socket(AF_INET,SOCK_RAW|SOCK_NONBLOCK|SOCK_CLOEXEC,IPPROTO_ICMP);
        if (l.probe_fd<0 || setsockopt(l.probe_fd,SOL_SOCKET,SO_BINDTODEVICE,iface,(socklen_t)strlen(iface)+1)) {
            native_cleanup_io(); return -1;
        }
    }
    if (getrandom(&l.probe_nonce,sizeof(l.probe_nonce),0)!=(ssize_t)sizeof(l.probe_nonce)) { native_cleanup_io(); return -1; }
    l.probe_sequence=0; l.probe_due=gw_now_ms(); l.probe_until=l.probe_due+4200;
    l.stage=PROBE; l.command=LC_PROBE; l.command_timed_out=0; return 0;
}
static void probe_step(void)
{
    struct { struct icmphdr h; uint64_t nonce; } packet={.nonce=l.probe_nonce};
    long long now=gw_now_ms();
    if (l.probe_sequence<2 && now>=l.probe_due) {
        packet.h.type=ICMP_ECHO; packet.h.un.echo.id=(unsigned short)(l.probe_nonce&65535);
        packet.h.un.echo.sequence=htons((unsigned short)++l.probe_sequence);
        packet.h.checksum=probe_checksum(&packet,sizeof(packet));
        const char *fake=setting("GW_LANBRIDGE_PROBE_SOCKET","");
        if (*fake) send(l.probe_fd,&packet,sizeof(packet),MSG_DONTWAIT|MSG_NOSIGNAL);
        else {
            struct sockaddr_in target={.sin_family=AF_INET}; inet_pton(AF_INET,l.probe_target,&target.sin_addr);
            sendto(l.probe_fd,&packet,sizeof(packet),MSG_DONTWAIT|MSG_NOSIGNAL,(struct sockaddr *)&target,sizeof(target));
        }
        l.probe_due=now+1000;
    }
    for (int count=0;count<16;count++) {
        unsigned char buffer[2048]; ssize_t n=recv(l.probe_fd,buffer,sizeof(buffer),MSG_DONTWAIT);
        if (n<0) { if (errno==EINTR) continue; break; }
        if (n<20 || (buffer[0]>>4)!=4) continue;
        size_t offset=(size_t)(buffer[0]&15)*4; struct in_addr target; inet_pton(AF_INET,l.probe_target,&target);
        if (offset<20 || offset+sizeof(packet)!=(size_t)n || memcmp(buffer+12,&target,4)) continue;
        memcpy(&packet,buffer+offset,sizeof(packet));
        unsigned seq=ntohs(packet.h.un.echo.sequence);
        if (packet.h.type!=ICMP_ECHOREPLY || packet.h.code || packet.h.un.echo.id!=(unsigned short)(l.probe_nonce&65535) ||
            !seq || seq>(unsigned)l.probe_sequence || packet.nonce!=l.probe_nonce || probe_checksum(&packet,sizeof(packet))) continue;
        native_cleanup_io(); complete_command(0); return;
    }
    if (now>=l.probe_until) { native_cleanup_io(); complete_command(1); }
}
static void child_step(void)
{
    if (l.command==LC_LOCAL) { l.command=0; complete_command(0); return; }
    if (l.command==LC_PROBE) { probe_step(); return; }
    if (l.command==LC_KERNEL) {
        int result=lb_kernel_step(); if (!result) return;
        l.command=0; l.command_timed_out=lb_kernel_snapshot()->error==ETIMEDOUT;
        native_output(); complete_command(result<0?1:0); return;
    }
    if (l.command==LC_FETCH) {
        int running=0;
        if (curl_multi_perform(l.multi,&running)!=CURLM_OK) { native_cleanup_io(); complete_command(1); return; }
        int remaining; CURLMsg *m;
        while ((m=curl_multi_info_read(l.multi,&remaining))) if (m->msg==CURLMSG_DONE) {
            long status=0; curl_easy_getinfo(l.easy,CURLINFO_RESPONSE_CODE,&status);
            int bad=m->data.result!=CURLE_OK;
            l.used+=(size_t)snprintf(l.output+l.used,sizeof(l.output)-l.used,"\n%ld",status);
            native_cleanup_io(); complete_command(bad); return;
        }
    }
}
