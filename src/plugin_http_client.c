/* HTTP/HTTPS is a host transport. Use the existing system libcurl with
 * verified TLS and the asynchronous resolver. All handles, timers and
 * point lookups are owned by the native runtime, never the web thread. */
#include "plugin_http_client.h"
#include "plugin_spool.h"
#include "curl/curl.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <ifaddrs.h>
#include <limits.h>
#include <math.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RULES 16
#define INPUTS 128
#define OUTPUTS 32
#define BODY_MAX 8192
#define RESPONSE_MAX 65536
#define HEADER_MAX 8192
#define URL_MAX 4096
#define SECRET_MAX 2048
#define HTTP_ACTIVE_MAX 8

static const cJSON *get(const cJSON *o, const char *k) { return cJSON_GetObjectItemCaseSensitive(o,k); }
static const char *str(const cJSON *o, const char *k)
{
    const cJSON *v=get(o,k);
    return cJSON_IsString(v)?v->valuestring:"";
}
static double num(const cJSON *o, const char *k, double def)
{
    const cJSON *v=get(o,k);
    return cJSON_IsNumber(v)?v->valuedouble:def;
}
static int integer(const cJSON *o,const char *k,int min,int max)
{
    double v=num(o,k,NAN);
    return !get(o,k)||(v>=min&&v<=max&&floor(v)==v);
}
static int fail(char *why,size_t size,const char *reason)
{
    snprintf(why,size,"%s",reason);return 0;
}
static int on(const cJSON *o,const char *key) { return cJSON_IsTrue(get(o,key)); }
static int polling(const cJSON *r) {return !strcmp(str(r,"mode"),"poll");}
static const cJSON *named(const cJSON *list,const char *key)
{
    const cJSON *r;
    cJSON_ArrayForEach(r,list) if(!strcmp(str(r,"key"),key))return r;
    return NULL;
}
static uint64_t wall_ms(void)
{
    struct timespec t;clock_gettime(CLOCK_REALTIME,&t);
    return (uint64_t)t.tv_sec*1000+t.tv_nsec/1000000;
}
static int plain(const char *s)
{
    for(;*s;s++) if((unsigned char)*s<32||*s==127)return 0;
    return 1;
}
static int list_ok(const cJSON *v,int max) {return !v||(cJSON_IsArray(v)&&cJSON_GetArraySize(v)<=max);}
static void wipe_free(char *s) { if(s){explicit_bzero(s,strlen(s));free(s);} }

cJSON *plugin_http_schema(void)
{
    return cJSON_Parse("{\"type\":\"object\",\"format\":\"http-client\",\"required\":[\"baseUrl\",\"reports\"],\"properties\":{"
        "\"baseUrl\":{\"type\":\"string\",\"title\":\"平台地址\",\"maxLength\":1024},"
        "\"auth\":{\"type\":\"string\",\"enum\":[\"none\",\"bearer\",\"basic\",\"custom\"],\"default\":\"none\"},"
        "\"username\":{\"type\":\"string\",\"maxLength\":128},"
        "\"password\":{\"type\":\"string\",\"format\":\"password\",\"writeOnly\":true,\"maxLength\":2048},"
        "\"clearPassword\":{\"type\":\"boolean\"},"
        "\"secrets\":{\"type\":\"array\",\"maxItems\":16,\"items\":{\"type\":\"object\"}},"
        "\"headers\":{\"type\":\"array\",\"maxItems\":16,\"items\":{\"type\":\"object\"}},"
        "\"allowPrivate\":{\"type\":\"boolean\",\"default\":false},"
        "\"caCertificate\":{\"type\":\"string\",\"format\":\"certificate-pem\",\"maxLength\":16384},"
        "\"connectTimeoutMs\":{\"type\":\"integer\",\"minimum\":200,\"maximum\":30000,\"default\":5000},"
        "\"timeoutMs\":{\"type\":\"integer\",\"minimum\":200,\"maximum\":120000,\"default\":15000},"
        "\"spoolMb\":{\"type\":\"integer\",\"minimum\":8,\"maximum\":1024,\"default\":64},"
        "\"reports\":{\"type\":\"array\",\"maxItems\":16,\"items\":{\"type\":\"object\"}},"
        "\"mappings\":{\"type\":\"array\",\"maxItems\":32,\"items\":{\"type\":\"object\"}}}}");
}
void plugin_http_defaults(cJSON *c,const cJSON *d)
{
    if(!cJSON_IsObject(c))return;
    if(!get(c,"reports")&&get(d,"operations"))cJSON_AddItemToObject(c,"reports",cJSON_Duplicate(get(d,"operations"),1));
    if(!get(c,"mappings")&&get(d,"points"))cJSON_AddItemToObject(c,"mappings",cJSON_Duplicate(get(d,"points"),1));
}
static void restore_slot(cJSON *slot,const cJSON *old)
{
    if(!on(slot,"clearPassword")&&!*str(slot,"password")&&*str(old,"password")) {
        cJSON_DeleteItemFromObjectCaseSensitive(slot,"password");
        cJSON_AddStringToObject(slot,"password",str(old,"password"));
    }
    if(on(slot,"clearPassword"))cJSON_DeleteItemFromObjectCaseSensitive(slot,"password");
    cJSON_DeleteItemFromObjectCaseSensitive(slot,"passwordSet");
    cJSON_DeleteItemFromObjectCaseSensitive(slot,"clearPassword");
}
void plugin_http_restore(cJSON *c,const cJSON *previous)
{
    if(!cJSON_IsObject(c))return;
    /* Never forward a retained credential to a newly entered origin. */
    if(strcmp(str(c,"baseUrl"),str(previous,"baseUrl"))||
       strcmp(str(c,"caCertificate"),str(previous,"caCertificate"))||
       on(c,"allowPrivate")!=on(previous,"allowPrivate"))previous=NULL;
    restore_slot(c,previous);
    cJSON *s;
    cJSON_ArrayForEach(s,get(c,"secrets"))restore_slot(s,named(get(previous,"secrets"),str(s,"key")));
}

/* Reject ambiguous HTTP JSON before mapping values. The tree is bounded
 * separately from the byte limit so a tiny document cannot exhaust the stack. */
static int json_tree(const cJSON *v)
{
    if(cJSON_IsNumber(v))return isfinite(v->valuedouble);
    int n=0;
    const cJSON *child;
    cJSON_ArrayForEach(child,v) {
        if(++n>1024||!json_tree(child))return 0;
        if(child->string&&get(v,child->string)!=child)return 0;
    }
    return 1;
}
static cJSON *json_data(const char *s)
{
    int quoted=0,depth=0;
    for(const unsigned char *p=(const unsigned char *)s;*p;p++){
        if(*p>=128){
            unsigned n=*p<194?0:*p<224?1:*p<240?2:*p<=244?3:0;
            if(!n||(*p==224&&p[1]<160)||(*p==237&&p[1]>=160)||(*p==240&&p[1]<144)||(*p==244&&p[1]>=144))return NULL;
            while(n--)if((*++p&192)!=128)return NULL;
            continue;
        }
        if(quoted&&*p=='\\'){
            if(!p[1]||!strncmp((const char *)p,"\\u0000",6))return NULL;
            p++;continue;
        }
        if(*p=='"'){quoted=!quoted;continue;}
        if(quoted){if(*p<32)return NULL;continue;}
        if(*p<32&&!strchr("\r\n\t",*p))return NULL;
        if(*p=='['||*p=='{'){if(++depth>16)return NULL;}
        if(*p==']'||*p=='}'){if(--depth<0)return NULL;}
        if(*p=='-'||isdigit(*p)){
            if(*p=='-')p++;
            if(!isdigit(*p)||(*p=='0'&&isdigit(p[1])))return NULL;
            while(isdigit(p[1]))p++;
            if(p[1]=='.'){p++;if(!isdigit(p[1]))return NULL;while(isdigit(p[1]))p++;}
            if(p[1]=='e'||p[1]=='E'){p++;if(p[1]=='+'||p[1]=='-')p++;if(!isdigit(p[1]))return NULL;while(isdigit(p[1]))p++;}
        }
    }
    if(depth||quoted)return NULL;
    cJSON *v=cJSON_ParseWithOpts(s,NULL,1);
    if((!cJSON_IsObject(v)&&!cJSON_IsArray(v))||!json_tree(v)){cJSON_Delete(v);return NULL;}
    return v;
}

typedef struct {
    const cJSON *config,*rule,*values;
    const char *gateway,*id;
    uint64_t stamp;
    int mask;
} view;
typedef struct {
    char url[URL_MAX+1],body[BODY_MAX+1];
    struct curl_slist *headers;
    size_t header_bytes;
} request;
enum context { PATH_VALUE, QUERY_VALUE, HEADER_VALUE, BODY_VALUE };

static int append(char *out,size_t cap,size_t *at,const char *s,size_t len)
{
    if(len>=cap-*at)return 0;
    memcpy(out+*at,s,len);*at+=len;out[*at]=0;
    return 1;
}
static int encode(char *out,size_t cap,size_t *at,const char *value)
{
    for(const unsigned char *p=(const unsigned char *)value;*p;p++) {
        char b[4];
        if(isalnum(*p)||strchr("-_.~",*p)){b[0]=(char)*p;b[1]=0;}
        else snprintf(b,sizeof(b),"%%%02X",*p);
        if(!append(out,cap,at,b,strlen(b)))return 0;
    }
    return 1;
}
static int reserved(const char *s)
{
    return !strcmp(s,"time")||!strcmp(s,"timestamp")||!strcmp(s,"timestampSec")||!strcmp(s,"device")||
           !strcmp(s,"deviceId")||!strcmp(s,"gateway")||!strcmp(s,"messageId")||!strcmp(s,"secret");
}
static int render(const view *v,const char *s,enum context ctx,char *out,size_t cap)
{
    size_t at=0;int quoted=0;out[0]=0;
    while(*s) {
        if(s[0]!='$'||s[1]!='{'){
            if(ctx==BODY_VALUE&&*s=='"')quoted=!quoted;
            size_t n=ctx==BODY_VALUE&&quoted&&s[0]=='\\'&&s[1]?2:1;
            if(!append(out,cap,&at,s,n))return 0;
            s+=n;continue;
        }
        char key[80],buf[64];
        const char *end=strchr(s+2,'}');
        if(!end||end==s+2||end-s-2>=(long)sizeof(key))return 0;
        size_t len=(size_t)(end-s)-2;
        memcpy(key,s+2,len);key[len]=0;s=end+1;
        const char *value=NULL;int scalar=0;
        if(!strcmp(key,"gateway"))value=v->gateway;
        else if(!strcmp(key,"device"))value=str(v->rule,"name");
        else if(!strcmp(key,"deviceId"))value=v->config?str(v->rule,"instanceId"):"device";
        else if(!strcmp(key,"messageId"))value=v->id;
        else if(!strcmp(key,"timestamp")||!strcmp(key,"timestampSec")){
            snprintf(buf,sizeof(buf),"%llu",(unsigned long long)(v->stamp/(!strcmp(key,"timestamp")?1:1000)));value=buf;scalar=1;
        }else if(!strcmp(key,"time")){
            time_t sec=(time_t)(v->stamp/1000);struct tm tm;gmtime_r(&sec,&tm);
            size_t n=strftime(buf,sizeof(buf),"%Y-%m-%dT%H:%M:%S",&tm);
            snprintf(buf+n,sizeof(buf)-n,".%03uZ",(unsigned)(v->stamp%1000));value=buf;
        }else if(!strcmp(key,"secret")||!strncmp(key,"secret.",7)){
            const cJSON *slot=key[6]?named(get(v->config,"secrets"),key+7):v->config;
            if(key[6]&&!pc_value_key(key+7))return 0;
            if(v->config&&(!slot||!*str(slot,"password")))return 0;
            value=v->mask?"***":str(slot,"password");
        }else if(!strncmp(key,"arg.",4)){
            const cJSON *row=named(get(v->rule,"args"),key+4);
            if(!row)return 0;
            value=str(row,"value");
        }else{
            const cJSON *p=get(v->values,key);
            if(!p&&!v->config&&!v->values&&pc_value_key(key)&&!polling(v->rule))value="1";
            else if(!p)return 0;
            else if(cJSON_IsNull(p)) {
                if(ctx!=BODY_VALUE||quoted)return 0;
                value="null";
            }else if(cJSON_IsBool(p))value=cJSON_IsTrue(p)?"true":"false";
            else if(cJSON_IsNumber(p)&&isfinite(p->valuedouble)){
                snprintf(buf,sizeof(buf),"%.15g",p->valuedouble);
                if(strtod(buf,NULL)!=p->valuedouble)snprintf(buf,sizeof(buf),"%.17g",p->valuedouble);
                value=buf;
            }else return 0;
            scalar=1;
        }
        if(ctx==PATH_VALUE) {
            if(!*value||!strcmp(value,".")||!strcmp(value,"..")||!encode(out,cap,&at,value))return 0;
        }else if(ctx==BODY_VALUE&&quoted){
            cJSON *tmp=cJSON_CreateString(value);
            char *q=tmp?cJSON_PrintUnformatted(tmp):NULL;
            int ok=q&&append(out,cap,&at,q+1,strlen(q)-2);
            wipe_free(q);cJSON_Delete(tmp);if(!ok)return 0;
        }else if((ctx==BODY_VALUE&&!scalar)||!append(out,cap,&at,value,strlen(value)))return 0;
    }
    return !quoted;
}
static void request_free(request *r)
{
    for(struct curl_slist *h=r->headers;h;h=h->next)explicit_bzero(h->data,strlen(h->data));
    curl_slist_free_all(r->headers);explicit_bzero(r,sizeof(*r));
}
static int header(request *r,const char *name,const char *value)
{
    char line[HEADER_MAX+1];
    int n=snprintf(line,sizeof(line),*value?"%s: %s":"%s;",name,value);
    if(n<1||r->header_bytes+(size_t)n+2>HEADER_MAX||!plain(value))return 0;
    struct curl_slist *next=curl_slist_append(r->headers,line);
    explicit_bzero(line,sizeof(line));
    if(!next)return 0;
    r->headers=next;r->header_bytes+=(size_t)n+2;return 1;
}
static int has_key(const cJSON *list,const char *name)
{
    const cJSON *row;
    cJSON_ArrayForEach(row,list)if(!strcasecmp(name,str(row,"key")))return 1;
    return 0;
}
/* 1 = add the standard header, 0 = the platform already receives the ID,
 * -1 = a configured standard header would reuse a key across samples. */
static int replay_header(const cJSON *c,const cJSON *r)
{
    if(!on(r,"cache"))return 0;
    const char *id="${messageId}";
    int found=strstr(str(r,"path"),id)||strstr(str(r,"template"),id);
    const cJSON *q;
    cJSON_ArrayForEach(q,get(r,"query"))if(strstr(str(q,"value"),id))found=1;
    for(int phase=0;phase<2;phase++){
        cJSON_ArrayForEach(q,get(phase?r:c,"headers")){
            const char *key=str(q,"key");
            if(!phase&&has_key(get(r,"headers"),key))continue;
            if(strstr(str(q,"value"),id))found=1;
            else if(!strcasecmp(key,"Idempotency-Key"))return -1;
        }
    }
    return !found;
}
static int build_request(request *r,const view *v)
{
    const cJSON *spec=v->rule,*c=v->config,*q;
    char path[URL_MAX+1],value[URL_MAX+1];
    const char *base=str(c,"baseUrl"),*auth=str(c,"auth");
    size_t at=strlen(base);
    while(at&&base[at-1]=='/')at--;
    if(at>1024||!render(v,str(spec,"path"),PATH_VALUE,path,sizeof(path))||!plain(path)||
       *path!='/'||path[1]=='/'||strpbrk(path," ?#\\")||strstr(path,"/..")||strcasestr(path,"%2e"))return 0;
    memcpy(r->url,base,at);
    if(!append(r->url,sizeof(r->url),&at,path,strlen(path)))return 0;
    int first=1;
    cJSON_ArrayForEach(q,get(spec,"query")){
        if(!render(v,str(q,"value"),QUERY_VALUE,value,sizeof(value))||
           !append(r->url,sizeof(r->url),&at,first?"?":"&",1)||!encode(r->url,sizeof(r->url),&at,str(q,"key"))||
           !append(r->url,sizeof(r->url),&at,"=",1)||!encode(r->url,sizeof(r->url),&at,value))return 0;
        first=0;
    }
    if(!header(r,"Accept","application/json"))return 0;
    if(strcmp(str(spec,"method"),"GET")){
        if(!header(r,"Content-Type","application/json")||!render(v,str(spec,"template"),BODY_VALUE,r->body,sizeof(r->body)))return 0;
        cJSON *json=json_data(r->body);if(!json)return 0;cJSON_Delete(json);
    }else if(*str(spec,"template"))return 0;
    if(!strcmp(auth,"bearer")){
        snprintf(value,sizeof(value),"Bearer %s",v->mask?"***":str(c,"password"));
        if(!header(r,"Authorization",value))return 0;
    }
    if(!strcmp(auth,"basic")&&v->mask&&!header(r,"Authorization","Basic ***"))return 0;
    for(int phase=0;phase<2;phase++){
        cJSON_ArrayForEach(q,get(phase?spec:c,"headers")){
            const char *key=str(q,"key");
            if(!phase&&has_key(get(spec,"headers"),key))continue;
            if(!render(v,str(q,"value"),HEADER_VALUE,value,sizeof(value))||!header(r,key,value))return 0;
        }
    }
    explicit_bzero(value,sizeof(value));
    int add=replay_header(c,spec);
    return add==0||(add==1&&header(r,"Idempotency-Key",v->id));
}

#include "plugin_json_path.h"
static int protected_name(const char *name)
{
    return strcasestr(name,"authorization")||strcasestr(name,"token")||strcasestr(name,"api-key")||
           strcasestr(name,"apikey")||strcasestr(name,"api_key")||strcasestr(name,"password")||
           strcasestr(name,"secret")||strcasestr(name,"cookie");
}
static int fields_ok(const cJSON *rows,int headers,int args,const char *auth)
{
    if(!list_ok(rows,16))return 0;
    const cJSON *row;
    cJSON_ArrayForEach(row,rows){
        const char *k=str(row,"key"),*v=str(row,"value");
        if(!*k||!plain(k)||strlen(k)>96||!cJSON_IsString(get(row,"value"))||strlen(v)>2048||!plain(v))return 0;
        if(protected_name(k)&&!strstr(v,"${secret"))return 0;
        if(args&&(!pc_value_key(k)||strstr(v,"${")))return 0;
        if(headers){
            if(strspn(k,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_")!=strlen(k))return 0;
            static const char *const banned[]={"Host","Content-Length","Content-Type","Accept","Accept-Encoding","Connection","Keep-Alive","Expect","TE","Transfer-Encoding","Upgrade","Trailer","Cookie"};
            for(unsigned j=0;j<sizeof(banned)/sizeof(banned[0]);j++)if(!strcasecmp(k,banned[j]))return 0;
            if(!strncasecmp(k,"Proxy-",6)||(!strcasecmp(k,"Authorization")&&strcmp(auth,"custom")))return 0;
        }
        if(headers||args)for(const cJSON *p=row->next;p;p=p->next)if(!strcasecmp(k,str(p,"key")))return 0;
    }
    return 1;
}
static int mappings_ok(const cJSON *list,const cJSON *rules)
{
    if(!list_ok(list,OUTPUTS))return 0;
    const cJSON *p;
    cJSON_ArrayForEach(p,list){
        const char *k=str(p,"key"),*type=str(p,"type"),*path=str(p,"path");
        if(!pc_value_key(k)||named(list,k)!=p||!pc_value_key(str(p,"rule"))||
           (rules&&!polling(named(rules,str(p,"rule"))))||!*path||!path_valid(path)||
           (strcmp(type,"bool")&&strcmp(type,"float64"))||on(p,"writable")||
           strlen(str(p,"name"))>96||strlen(str(p,"unit"))>32||
           (get(p,"scale")&&!isfinite(num(p,"scale",NAN)))||(get(p,"offset")&&!isfinite(num(p,"offset",NAN))))return 0;
    }
    return 1;
}
static int rule_shape(const cJSON *r,const char *auth)
{
    static const char *const flags[]={"manual","enabled","onChange","cache","idempotent","staleAuto"};
    for(size_t i=0;i<sizeof(flags)/sizeof(flags[0]);i++)
        if(get(r,flags[i])&&!cJSON_IsBool(get(r,flags[i])))return 0;
    const char *m=str(r,"method"),*path=str(r,"path"),*mode=str(r,"mode");
    if(get(r,"targetId")&&(!cJSON_IsString(get(r,"targetId"))||strlen(str(r,"targetId"))>96||!plain(str(r,"targetId"))))return 0;
    if(!pc_value_key(str(r,"key"))||strlen(str(r,"name"))>96||(*mode&&strcmp(mode,"push")&&strcmp(mode,"poll")))return 0;
    if(polling(r)?(strcmp(m,"GET")&&strcmp(m,"POST")):(strcmp(m,"POST")&&strcmp(m,"PUT")&&strcmp(m,"PATCH")))return 0;
    if(*path!='/'||path[1]=='/'||!plain(path)||strpbrk(path," ?#\\")||strlen(path)>1024||
       strlen(str(r,"template"))>4096||!fields_ok(get(r,"query"),0,0,auth)||
       !fields_ok(get(r,"args"),0,1,auth)||!fields_ok(get(r,"headers"),1,0,auth))return 0;
    if(!integer(r,"interval",1,86400)||!integer(r,"staleAfter",1,604800)||!integer(r,"status",200,299)||
       !(num(r,"deadband",0)>=0&&isfinite(num(r,"deadband",0)))||!path_valid(str(r,"timePath")))return 0;
    const char *missing=str(r,"missing");
    if(*missing&&strcmp(missing,"skip")&&strcmp(missing,"null"))return 0;
    const cJSON *checks=get(r,"checks"),*check;
    if(!list_ok(checks,8))return 0;
    cJSON_ArrayForEach(check,checks){
        const cJSON *expected=get(check,"equals");
        if(!*str(check,"path")||!path_valid(str(check,"path"))||
           (!cJSON_IsString(expected)&&!cJSON_IsBool(expected)&&!cJSON_IsNumber(expected)))return 0;
    }
    return 1;
}
/* A portable definition has no config, source ID or credentials yet. Run it
 * through the wire renderer with placeholders, then validate actual bindings
 * again when saving or testing the configured device. */
static int check_template(const cJSON *config,const cJSON *r,char *why,size_t size)
{
    const cJSON *keys=get(r,"points"),*key;
    if(replay_header(config,r)<0)return fail(why,size,"补发的 Idempotency-Key 必须包含 ${messageId}");
    if(!list_ok(keys,INPUTS)||(polling(r)&&cJSON_GetArraySize(keys)))
        return fail(why,size,"HTTP 接口定义或只读点位无效");
    cJSON *values=keys?cJSON_CreateObject():NULL;
    cJSON_ArrayForEach(key,keys){
        if(!cJSON_IsString(key)||!pc_value_key(key->valuestring)||reserved(key->valuestring)||get(values,key->valuestring)){
            cJSON_Delete(values);return fail(why,size,"点位标识重复、无效或与内置变量重名");
        }
        cJSON_AddNumberToObject(values,key->valuestring,1);
    }
    request req={0};
    view sample={config,r,values,"gateway","0123456789abcdef0123456789abcdef",wall_ms(),!config};
    int valid=build_request(&req,&sample);
    request_free(&req);cJSON_Delete(values);
    if(!valid)return fail(why,size,"请检查 JSON 模板、变量、凭据引用及报文大小");
    return 1;
}
int plugin_http_validate(const cJSON *d,char *why,size_t size)
{
    const cJSON *rules=get(d,"operations"),*r;
    if(!list_ok(rules,RULES)||!mappings_ok(get(d,"points"),rules))return fail(why,size,"HTTP 接口定义或只读点位无效");
    cJSON_ArrayForEach(r,rules){
        if(!rule_shape(r,"custom")||named(rules,str(r,"key"))!=r||get(r,"instanceId")||get(r,"targetId")||get(r,"password")||get(r,"secrets"))
            return fail(why,size,"请检查 HTTP 接口模板，设备和凭据在实例中配置");
        if(!check_template(NULL,r,why,size))return 0;
    }
    return 1;
}
static int valid_base(const char *s)
{
    if(strlen(s)>1024||!plain(s)||strpbrk(s," @?#$\\")||strstr(s,"/..")||strcasestr(s,"%2e")||
       (strncmp(s,"https://",8)&&strncmp(s,"http://",7)))return 0;
    const char *authority=strstr(s,"://")+3;
    if(!*authority||*authority=='/'||strcspn(authority,"%")<strcspn(authority,"/"))return 0;
    CURLU *url=curl_url();
    int ok=url&&curl_url_set(url,CURLUPART_URL,s,CURLU_DISALLOW_USER)==CURLUE_OK;
    if(url)curl_url_cleanup(url);
    return ok;
}
int plugin_http_config(const cJSON *c,char *why,size_t size)
{
    const char *base=str(c,"baseUrl"),*auth=str(c,"auth"),*pass=str(c,"password");
    const cJSON *rules=get(c,"reports"),*secrets=get(c,"secrets"),*r,*p;
    if(get(c,"allowPrivate")&&!cJSON_IsBool(get(c,"allowPrivate")))return fail(why,size,"内网访问选项无效");
    if(!valid_base(base))return fail(why,size,"请输入有效的 HTTP/HTTPS 平台地址，查询参数请分开填写");
    if(!integer(c,"timeoutMs",200,120000)||!integer(c,"connectTimeoutMs",200,30000)||
       !integer(c,"spoolMb",8,1024)||strlen(str(c,"caCertificate"))>16384)return fail(why,size,"超时、缓存容量或 CA 证书大小超限");
    if(!strncmp(base,"http://",7)&&(*pass||cJSON_GetArraySize(secrets)||(*auth&&strcmp(auth,"none"))||*str(c,"caCertificate")))
        return fail(why,size,"带凭据的请求必须使用 HTTPS");
    if(!list_ok(secrets,16)||!plain(pass)||strlen(pass)>SECRET_MAX||
       (*auth&&strcmp(auth,"none")&&strcmp(auth,"basic")&&strcmp(auth,"bearer")&&strcmp(auth,"custom"))||
       ((!strcmp(auth,"bearer")||!strcmp(auth,"basic"))&&!*pass)||
       (!strcmp(auth,"basic")&&(!*str(c,"username")||strchr(str(c,"username"),':')||!plain(str(c,"username")))))
        return fail(why,size,"请补齐平台认证凭据");
    cJSON_ArrayForEach(p,secrets)if(!pc_value_key(str(p,"key"))||named(secrets,str(p,"key"))!=p||
            !*str(p,"password")||!plain(str(p,"password"))||strlen(str(p,"password"))>SECRET_MAX)return fail(why,size,"请检查命名凭据");
    if(!fields_ok(get(c,"headers"),1,0,auth))return fail(why,size,"公共请求头无效，敏感值请引用凭据");
    if(!list_ok(rules,RULES)||!cJSON_GetArraySize(rules)||!mappings_ok(get(c,"mappings"),rules))
        return fail(why,size,"请设置 1 至 16 条请求规则，并检查轮询点位路径和标识");
    cJSON_ArrayForEach(r,rules){
        const cJSON *points=get(r,"points");
        if(!rule_shape(r,auth)||named(rules,str(r,"key"))!=r||!list_ok(points,INPUTS)||get(r,"model")||
           get(r,"password")||get(r,"secrets")||get(r,"baseUrl"))return fail(why,size,"请检查请求方法、路径、参数、回执和规则标识");
        if(polling(r)){
            int count=0;
            cJSON_ArrayForEach(p,get(c,"mappings"))if(!strcmp(str(r,"key"),str(p,"rule")))count++;
            if(!count||cJSON_GetArraySize(points)||on(r,"cache")||on(r,"onChange"))return fail(why,size,"轮询必须绑定只读点位，不支持缓存和变化发送");
        }else{
            if(cJSON_GetArraySize(points)&&!*str(r,"instanceId"))return fail(why,size,"请选择来源设备");
            if(on(r,"cache")&&(!on(r,"idempotent")||strcmp(str(r,"method"),"POST")))
                return fail(why,size,"仅支持为平台可去重的 POST 上报开启补发");
        }
        if(!check_template(c,r,why,size))return 0;
    }
    return 1;
}

typedef struct {
    const cJSON *spec;
    cJSON *last;
    uint64_t due,checked,at,success,blocked,retry_at,server_until;
    unsigned sent,failed,cached,queued,unknown,ms,retries;
    plugin_spool *spool,*issues;
    int permanent,disk_error,issue_error,checking;
    char legacy_id[33];
    long status;
    char result[32],error[128],fingerprint[65];
} rule;
typedef struct {
    const cJSON *spec;
    uint64_t at,stamp;
    double value;
    int good;
} point;
typedef struct {
    rule *target;
    cJSON *values;
    uint64_t stamp,sequence;
    char id[33];
    int replay,retry;
} message;
struct plugin_http_client {
    cJSON *config;
    plugin_native_io io;
    void *owner;
    int trial,connect_only,preview,count,points,next,ca_fd,active,denied,overflow;
    rule rules[RULES];
    point out[OUTPUTS];
    char gateway[65],ca_path[64];
    CURLM *multi;
    CURL *easy;
    request wire;
    char *response;
    size_t used,header_bytes;
    uint64_t started,last_report;
    message current;
    plugin_spool **queues;
    size_t queue_count;
    char *spool_dir;
    uint64_t capacity,resent,discarded,rescan_at;
    int scan_error;
};
/* All calls into the driver run on the single runtime owner. */
static unsigned active;
static void issue_summary(rule *s,cJSON *row);
static void snapshot(plugin_http_client *n,int ok,const cJSON *preview)
{
    uint64_t now=gw_now_ms(),wall=wall_ms();
    cJSON *root=cJSON_CreateObject(),*list=cJSON_AddArrayToObject(root,"reports");
    int good=ok,waiting=0;
    for(int i=0;i<n->count;i++){
        rule *s=&n->rules[i];
        cJSON *r=cJSON_CreateObject();cJSON_AddItemToArray(list,r);
        cJSON_AddStringToObject(r,"key",str(s->spec,"key"));
        cJSON_AddStringToObject(r,"name",str(s->spec,"name"));
        cJSON_AddStringToObject(r,"method",str(s->spec,"method"));
        cJSON_AddStringToObject(r,"result",*s->result?s->result:"waiting");
        cJSON_AddStringToObject(r,"error",s->error);
        cJSON_AddNumberToObject(r,"lastMs",s->at);
        cJSON_AddNumberToObject(r,"successMs",s->success);
        cJSON_AddNumberToObject(r,"httpStatus",s->status);
        cJSON_AddNumberToObject(r,"elapsedMs",s->ms);
        cJSON_AddNumberToObject(r,"sent",s->sent);
        cJSON_AddNumberToObject(r,"failed",s->failed);
        cJSON_AddNumberToObject(r,"cached",s->cached);
        cJSON_AddNumberToObject(r,"queued",s->queued);
        plugin_spool_stats pending;
        plugin_spool_stats_get(s->spool,&pending);
        cJSON_AddNumberToObject(r,"pending",pending.messages);
        issue_summary(s,r);
        if(s->disk_error||s->issue_error||pending.error)good=0;
        cJSON_AddNumberToObject(r,"unknown",s->unknown);
        uint64_t due=s->blocked>s->due?s->blocked:s->due;
        if(pending.messages&&s->retry_at<due&&s->retry_at>now)due=s->retry_at;
        if(due>now)cJSON_AddNumberToObject(r,"nextMs",wall+due-now);
        if(!n->trial&&*s->error)good=0;
        if(!n->trial&&!*s->result&&!on(s->spec,"manual")&&!cJSON_IsFalse(get(s->spec,"enabled")))waiting=1;
    }
    cJSON *channels=cJSON_AddArrayToObject(root,"channels");
    for(int i=0;i<n->points;i++){
        point *p=&n->out[i];
        const cJSON *spec=p->spec;
        cJSON *row=cJSON_CreateObject();cJSON_AddItemToArray(channels,row);
        cJSON_AddStringToObject(row,"key",str(spec,"key"));
        cJSON_AddStringToObject(row,"name",str(spec,"name"));
        cJSON_AddStringToObject(row,"unit",str(spec,"unit"));
        cJSON_AddStringToObject(row,"type",str(spec,"type"));
        cJSON_AddStringToObject(row,"path",str(spec,"path"));
        const cJSON *r=named(get(n->config,"reports"),str(spec,"rule"));
        uint64_t ttl=(uint64_t)num(r,"staleAfter",num(r,"interval",60)*3)*1000;
        int expired=p->good&&now-p->at>=ttl;
        if(expired)good=0;
        if(!p->good||expired)cJSON_AddNullToObject(row,"value");
        else if(!strcmp(str(spec,"type"),"bool"))cJSON_AddBoolToObject(row,"value",p->value!=0);
        else cJSON_AddNumberToObject(row,"value",p->value);
        cJSON_AddStringToObject(row,"quality",expired?"stale":p->good?"good":"bad");
        cJSON_AddStringToObject(row,"status",expired?"来源数据已过期":p->good?"ok":waiting&&!p->at?"等待首次响应":"无有效数值");
        if(p->at){cJSON_AddNumberToObject(row,"ageMs",now-p->at);cJSON_AddNumberToObject(row,"timestampMs",p->stamp);}
    }
    plugin_spool_stats stats={0},isolated={0};
    for(size_t i=0;i<n->queue_count;i++){
        plugin_spool_stats part;
        plugin_spool_stats_get(n->queues[i],&part);
        plugin_spool_stats *sum=&isolated;
        for(int j=0;j<n->count;j++)if(n->rules[j].spool==n->queues[i]){sum=&stats;break;}
        sum->messages+=part.messages;sum->bytes+=part.bytes;
        if(part.oldest_ms&&(!sum->oldest_ms||part.oldest_ms<sum->oldest_ms))sum->oldest_ms=part.oldest_ms;
        stats.dropped+=part.dropped;stats.full|=part.full;stats.error|=part.error;
    }
    for(int i=0;i<n->count;i++)stats.error|=n->rules[i].disk_error||n->rules[i].issue_error;
    cJSON *q=cJSON_AddObjectToObject(root,"spool");
    cJSON_AddNumberToObject(q,"quarantined",isolated.messages);
    cJSON_AddNumberToObject(q,"quarantinedBytes",isolated.bytes);
    cJSON_AddNumberToObject(q,"messages",stats.messages);
    cJSON_AddNumberToObject(q,"bytes",stats.bytes);
    cJSON_AddNumberToObject(q,"oldestMs",stats.oldest_ms);
    cJSON_AddNumberToObject(q,"capacityBytes",n->capacity);
    cJSON_AddNumberToObject(q,"dropped",stats.dropped+n->discarded);
    cJSON_AddNumberToObject(q,"resent",n->resent);
    cJSON_AddBoolToObject(q,"resending",n->active&&n->current.retry);
    cJSON_AddBoolToObject(q,"full",stats.full);
    if(n->scan_error||stats.error){cJSON_AddStringToObject(q,"error","HTTP 缓存写入失败");good=0;}
    if(isolated.messages)cJSON_AddStringToObject(q,"warning","有隔离缓存，请检查目标或异常消息");
    if(preview)cJSON_AddItemToObject(root,"preview",cJSON_Duplicate(preview,1));
    cJSON_AddStringToObject(root,"protocol","http-client");
    cJSON_AddStringToObject(root,"state",waiting?"waiting":n->active?"requesting":!good?"failed":isolated.messages?"warning":"ready");
    cJSON_AddBoolToObject(root,"ok",good&&!waiting);
    n->io.report(n->owner,root,1);n->last_report=now;
}
static int poll_response(plugin_http_client *n,const cJSON *spec,const cJSON *json)
{
    uint64_t now=gw_now_ms(),wall=wall_ms();
    const char *path=str(spec,"timePath");
    const cJSON *ts=*path?path_get(json,path):NULL;
    int timed=cJSON_IsNumber(ts)&&ts->valuedouble>0&&ts->valuedouble<=9e15&&floor(ts->valuedouble)==ts->valuedouble;
    if(*path&&!timed)json=NULL;
    plugin_observation rows[OUTPUTS];size_t count=0,valid=0;
    for(int i=0;i<n->points;i++){
        point *p=&n->out[i];const cJSON *m=p->spec;
        if(strcmp(str(m,"rule"),str(spec,"key")))continue;
        const cJSON *value=path_get(json,str(m,"path"));
        int boolean=!strcmp(str(m,"type"),"bool");
        p->good=boolean?cJSON_IsBool(value):cJSON_IsNumber(value);
        p->value=p->good?(boolean?(double)cJSON_IsTrue(value):value->valuedouble*num(m,"scale",1)+num(m,"offset",0)):0;
        if(!isfinite(p->value)){p->good=0;p->value=0;}
        p->at=now;p->stamp=timed?(uint64_t)ts->valuedouble:wall;
        rows[count++]=(plugin_observation){.key=str(m,"key"),.has_value=p->good,.value=p->value,
            .quality=p->good?PC_VALUE_GOOD:PC_VALUE_BAD,.mono_ms=now,.has_source=timed,.source_ms=p->stamp};
        if(p->good)valid++;
    }
    if(count&&!n->trial&&n->io.observe)n->io.observe(n->owner,rows,count);
    return valid==count&&count>0?1:valid?-1:0;
}
static int sample(plugin_http_client *n,rule *s,message *m)
{
    const cJSON *r=s->spec,*p;
    m->target=s;m->stamp=wall_ms();m->values=cJSON_CreateObject();
    unsigned char random[16];
    if(!m->values||getrandom(random,sizeof(random),GRND_NONBLOCK)!=(ssize_t)sizeof(random))return 0;
    for(int i=0;i<16;i++)snprintf(m->id+i*2,3,"%02x",random[i]);
    cJSON_ArrayForEach(p,get(r,"points")){
        pc_value v={0};const char *key=p->valuestring;
        if(n->io.value_lookup&&n->io.value_lookup(n->owner,str(r,"instanceId"),key,0,&v)&&
           (v.quality==PC_VALUE_GOOD||v.quality==PC_VALUE_UNCERTAIN)&&isfinite(v.value)){
            if(v.type==PC_VALUE_BOOL)cJSON_AddBoolToObject(m->values,key,v.value!=0);
            else cJSON_AddNumberToObject(m->values,key,v.value);
        }else if(!strcmp(str(r,"missing"),"null")||n->preview)cJSON_AddNullToObject(m->values,key);
        else return 0;
    }
    return 1;
}
static int changed(const rule *s,const cJSON *values)
{
    const cJSON *p;
    cJSON_ArrayForEach(p,values){
        const cJSON *prev=get(s->last,p->string);
        if(!prev||p->type!=prev->type)return 1;
        if(cJSON_IsNumber(p)&&fabs(p->valuedouble-prev->valuedouble)>num(s->spec,"deadband",0))return 1;
    }
    return 0;
}
static int safe_address(const struct sockaddr *a,int allow_private)
{
    if(a->sa_family==AF_INET){
        uint32_t ip=ntohl(((const struct sockaddr_in *)a)->sin_addr.s_addr);
        if(ip>>24==0||ip>>24==127||ip>>16==0xa9fe||ip>>28>=14||ip==0x646464c8)return 0;
        if(ip>>24==10||ip>>20==0xac1||ip>>16==0xc0a8||ip>>22==401)return allow_private;
        return 1;
    }
    if(a->sa_family!=AF_INET6)return 0;
    const struct in6_addr *ip=&((const struct sockaddr_in6 *)a)->sin6_addr;
    if(IN6_IS_ADDR_V4MAPPED(ip)){
        struct sockaddr_in v4={.sin_family=AF_INET};
        memcpy(&v4.sin_addr,ip->s6_addr+12,4);
        return safe_address((struct sockaddr *)&v4,allow_private);
    }
    return (ip->s6_addr[0]&0xfe)==0xfc?allow_private:(ip->s6_addr[0]&0xe0)==0x20;
}
/* Private cloud access does not grant access to the gateway management port. */
static int management_address(const struct sockaddr *a)
{
    const struct sockaddr_in *v4=(const struct sockaddr_in *)a;
    const struct sockaddr_in6 *v6=(const struct sockaddr_in6 *)a;
    int ipv4=a->sa_family==AF_INET;
    if(ntohs(ipv4?v4->sin_port:v6->sin6_port)!=g_port)return 0;
    int mapped=!ipv4&&IN6_IS_ADDR_V4MAPPED(&v6->sin6_addr);
    struct ifaddrs *all;
    if(getifaddrs(&all))return 1;
    int found=0;
    for(struct ifaddrs *it=all;it&&!found;it=it->ifa_next){
        const struct sockaddr *local=it->ifa_addr;
        if(!local)continue;
        if((ipv4||mapped)&&local->sa_family==AF_INET){
            const unsigned char *b=ipv4?(const unsigned char *)&v4->sin_addr:v6->sin6_addr.s6_addr+12;
            found=!memcmp(b,&((const struct sockaddr_in *)local)->sin_addr,4);
        }else if(!ipv4&&local->sa_family==AF_INET6){
            found=IN6_ARE_ADDR_EQUAL(&v6->sin6_addr,&((const struct sockaddr_in6 *)local)->sin6_addr);
        }
    }
    freeifaddrs(all);
    return found;
}
/* Check the concrete address selected by libcurl on every connection. */
static curl_socket_t open_socket(void *owner,curlsocktype kind,struct curl_sockaddr *a)
{
    plugin_http_client *n=owner;
    if(kind!=CURLSOCKTYPE_IPCXN||!safe_address(&a->addr,on(n->config,"allowPrivate"))||management_address(&a->addr)){
        n->denied=1;return CURL_SOCKET_BAD;
    }
    return socket(a->family,a->socktype|SOCK_CLOEXEC,a->protocol);
}
static size_t receive(char *data,size_t size,size_t count,void *owner)
{
    plugin_http_client *n=owner;
    size_t len=size*count;
    if(len>RESPONSE_MAX-n->used||memchr(data,0,len)){n->overflow=1;return 0;}
    if(!append(n->response,RESPONSE_MAX+1,&n->used,data,len))return 0;
    return len;
}
static size_t receive_header(char *data,size_t size,size_t count,void *owner)
{
    (void)data;plugin_http_client *n=owner;
    size_t len=size*count;
    if(len>HEADER_MAX-n->header_bytes){n->overflow=1;return 0;}
    n->header_bytes+=len;return len;
}

/* Bind delivery semantics in a fixed order. Never serialize a credential or
 * the rendered request to the queue. Object order and scheduling are irrelevant. */
static void bind_string(pc_sha256 *h,const char *value)
{
    pc_sha256_update(h,value,strlen(value)+1);
}
static void bind_template(pc_sha256 *h,const plugin_http_client *n,const cJSON *r,const char *text)
{
    bind_string(h,text);
    const char *p=text;
    while((p=strstr(p,"${"))){
        const char *end=strchr(p+2,'}');
        if(!end)break;
        char key[80];
        size_t size=(size_t)(end-p-2);
        if(size>=sizeof(key))break; /* validated by render() before startup */
        memcpy(key,p+2,size);key[size]=0;p=end+1;
        if(!strcmp(key,"secret"))bind_string(h,str(n->config,"password"));
        else if(!strncmp(key,"secret.",7))bind_string(h,str(named(get(n->config,"secrets"),key+7),"password"));
        else if(!strncmp(key,"arg.",4))bind_string(h,str(named(get(r,"args"),key+4),"value"));
        else if(!strcmp(key,"device"))bind_string(h,str(r,"name"));
        else if(!strcmp(key,"gateway"))bind_string(h,n->gateway);
    }
}
static void fingerprint(rule *s,const plugin_http_client *n)
{
    const cJSON *c=n->config,*r=s->spec,*q;
    pc_sha256 h;uint8_t bytes[32];pc_sha256_init(&h);
    const char *parts[]={"http-v2",str(c,"baseUrl"),str(c,"caCertificate"),on(c,"allowPrivate")?"private":"public",
        str(c,"auth"),str(c,"username"),str(r,"key"),str(r,"method"),str(r,"instanceId"),str(r,"targetId")};
    for(size_t i=0;i<sizeof(parts)/sizeof(*parts);i++)bind_string(&h,parts[i]);
    /* A Bearer token may be the only tenant selector. Only an explicit
     * device/tenant binding allows an auth-only token to rotate in place. */
    if(!*str(r,"targetId")&&(!strcmp(str(c,"auth"),"bearer")||!strcmp(str(c,"auth"),"basic")))
        bind_string(&h,str(c,"password"));
    bind_template(&h,n,r,str(r,"path"));
    bind_template(&h,n,r,str(r,"template"));
    cJSON_ArrayForEach(q,get(r,"query")){
        bind_string(&h,str(q,"key"));bind_template(&h,n,r,str(q,"value"));
    }
    bind_string(&h,""); /* keys cannot be empty */
    for(int phase=0;phase<2;phase++){
        cJSON_ArrayForEach(q,get(phase?r:c,"headers")){
            const char *key=str(q,"key");
            if(!phase&&has_key(get(r,"headers"),key))continue;
            bind_string(&h,key);bind_template(&h,n,r,str(q,"value"));
        }
    }
    pc_sha256_final(&h,bytes);explicit_bzero(&h,sizeof(h));
    for(unsigned i=0;i<sizeof(bytes);i++)snprintf(s->fingerprint+2*i,3,"%02x",bytes[i]);
}
static plugin_spool *open_queue(plugin_http_client *n,const char *path,int isolated)
{
    for(size_t i=0;i<n->queue_count;i++)if(plugin_spool_at(n->queues[i],path))return n->queues[i];
    struct stat st;
    if(!lstat(path,&st)&&!S_ISDIR(st.st_mode)){n->scan_error=1;return NULL;}
    plugin_spool *queue=plugin_spool_open(path,n->capacity);
    if(!queue){n->scan_error=1;return NULL;}
    if(isolated&&!plugin_spool_waiting(queue)){
        plugin_spool_stats stats;
        plugin_spool_stats_get(queue,&stats);
        n->scan_error|=stats.error;
        plugin_spool_close_async(queue);return NULL;
    }
    plugin_spool **more=realloc(n->queues,(n->queue_count+1)*sizeof(*more));
    if(!more){plugin_spool_close_async(queue);n->scan_error=1;return NULL;}
    n->queues=more;n->queues[n->queue_count++]=queue;
    return queue;
}
static plugin_spool *partition(plugin_http_client *n,rule *s,int issue)
{
    char path[PATH_MAX];
    if(!n->spool_dir||!*s->fingerprint||
       snprintf(path,sizeof(path),"%s/%c2-%s",n->spool_dir,issue?'e':'h',s->fingerprint)>=(int)sizeof(path))return NULL;
    return open_queue(n,path,0);
}
static int held(const rule *s)
{
    return plugin_spool_held(s->spool)||plugin_spool_held(s->issues);
}
static void disk_result(plugin_http_client *n,rule *s,int issue,int ok)
{
    if(issue)s->issue_error=!ok;
    else s->disk_error=!ok;
    if(!ok){
        if(!n->scan_error)n->rescan_at=gw_now_ms()+3000;
        n->scan_error=1;
    }
}
/* A pending decision always wins over a network retry. Even if the
 * exception directory failed to open, the source holds the decision. */
static void recover_rule(plugin_http_client *n,rule *s)
{
    if(!s->spool)return;
    if(!s->issues&&(plugin_spool_held(s->spool)||s->issue_error))
        s->issues=partition(n,s,1);
    if(held(s)){
        int rejecting=plugin_spool_held(s->spool);
        plugin_spool *from=rejecting?s->spool:s->issues,*to=rejecting?s->issues:s->spool;
        if(!to||!plugin_spool_resume(from,to,gw_now_ms(),n->queues,n->queue_count)){
            disk_result(n,s,rejecting,0);return;
        }
    }
    if(s->disk_error)disk_result(n,s,0,plugin_spool_writable(s->spool));
    if(s->issue_error)disk_result(n,s,1,plugin_spool_writable(s->issues));
    if(s->checking&&s->issues){
        /* http4 could leave its last rejection in both partitions if the
         * process stopped before the asynchronous active checkpoint. */
        char tail[160];
        int rc=plugin_spool_last_topic(s->issues,tail,sizeof(tail));
        if(rc<0){n->scan_error=1;return;}
        if(rc&&strlen(tail)==104&&!memcmp(tail,"e2:",3)&&!memcmp(tail+3,s->fingerprint,64)){
            memcpy(s->legacy_id,tail+68,32);s->legacy_id[32]=0;
        }
        s->checking=0;
    }
}
/* Retry only unavailable partitions. The runtime thread retains ownership
 * of the healthy FIFOs and any outstanding requests during recovery. */
static void scan_queues(plugin_http_client *n)
{
    const char *dir=n->spool_dir;char path[PATH_MAX];
    n->scan_error=0;n->rescan_at=gw_now_ms()+3000;
    if(plugin_spool_make_dirs(dir)){n->scan_error=1;return;}
    for(int i=0;i<n->count;i++){
        rule *s=&n->rules[i];
        if(!*s->fingerprint||s->spool)continue;
        s->spool=partition(n,s,0);
        disk_result(n,s,0,s->spool!=NULL);
    }
    /* Old h1 records lack route bindings. Count them, but never guess their
     * owner. A v2 queue becomes eligible again if its exact target returns. */
    open_queue(n,dir,1);
    DIR *d=opendir(dir);
    if(!d){n->scan_error=1;return;}
    for(;;){
        errno=0;
        struct dirent *e=readdir(d);
        if(!e){if(errno)n->scan_error=1;break;}
        if(!plugin_spool_partition_name(e->d_name))continue;
        rule *current=NULL;
        for(int i=0;i<n->count;i++)if(!strcmp(n->rules[i].fingerprint,e->d_name+3))current=&n->rules[i];
        if(current){
            if(e->d_name[0]=='e'&&!current->issues){
                current->checking=1;
                current->issues=partition(n,current,1);
                if(!current->issues)disk_result(n,current,1,0);
            }
            continue;
        }
        if(snprintf(path,sizeof(path),"%s/%s",dir,e->d_name)>=(int)sizeof(path)){n->scan_error=1;continue;}
        open_queue(n,path,1);
    }
    closedir(d);
    for(int i=0;i<n->count;i++)recover_rule(n,&n->rules[i]);
}
static int open_queues(plugin_http_client *n,const char *id,int cache)
{
    const char *home=getenv("GW_PLUGIN_HOME");char dir[PATH_MAX];
    if(!id||!*id||strchr(id,'/')||strstr(id,"..")||
       snprintf(dir,sizeof(dir),"%s/spool/%s",home&&*home?home:"/usr/local/gw-agent/plugins",id)>=(int)sizeof(dir)-128)return 0;
    if(!cache&&access(dir,F_OK))return 1;
    n->capacity=(uint64_t)num(n->config,"spoolMb",64)<<20;
    n->spool_dir=strdup(dir);if(!n->spool_dir)return 0;
    for(int i=0;i<n->count;i++){
        rule *s=&n->rules[i];
        if(on(s->spec,"cache")&&!on(s->spec,"manual")&&!cJSON_IsFalse(get(s->spec,"enabled")))fingerprint(s,n);
    }
    scan_queues(n);return 1;
}
/* Preserve the original h2 format. New e2 records add a bounded reason
 * code and a fresh decision version, independent of the platform ID. */
static int write_sample(plugin_http_client *n,plugin_spool *q,const message *m,int unsent,const char *issue,int preserve)
{
    if(!q)return 0;
    char name[104];
    if(!issue)snprintf(name,sizeof(name),"h2:%s:%s",m->target->fingerprint,m->id);
    const char *topic=issue?issue:name;
    char *body=cJSON_PrintUnformatted(m->values);
    if(!body)return 0;
    plugin_spool_message record={.topic=topic,.topic_size=strlen(topic),.created_ms=m->stamp,.qos=unsent,
        .payload=(const uint8_t *)body,.payload_size=strlen(body)};
    uint64_t now=gw_now_ms();
    rule *s=m->target;
    int draining=unsent&&!issue&&now>=s->blocked&&!s->retries&&
        ((n->active&&n->current.target==s&&n->current.replay)||
         (s->issues&&plugin_spool_waiting(q)));
    int result=(preserve?plugin_spool_append_if_room:
                draining?plugin_spool_append_draining:plugin_spool_append_shared)(
            q,&record,now,n->queues,n->queue_count);
    free(body);return result==PLUGIN_SPOOL_DEFER?result:result==1;
}
static const char *issue_reason(char kind)
{
    switch(kind){
    case 'L': return "报文渲染失败";
    case 'B': return "业务回执不符合预期";
    case 'J': return "响应不是有效的 JSON 对象或数组";
    case 'S': return "HTTP 状态不符合预期";
    case 'R': return "平台返回重定向，已拒绝跳转";
    case 'O': return "响应过大或含无效字节";
    default: return "";
    }
}
static int reject_sample(plugin_http_client *n,const message *m,long status,char kind)
{
    rule *s=m->target;
    unsigned char nonce[16];char version[33],name[152];
    if(getrandom(nonce,sizeof(nonce),0)!=(ssize_t)sizeof(nonce)){
        /* Even if the random source is temporarily unavailable, the
         * rejection must not revert to an automatic network retry. */
        uint64_t clock=wall_ms(),tick=gw_now_ms();
        memcpy(nonce,&clock,8);memcpy(nonce+8,&tick,8);
    }
    for(int i=0;i<16;i++)snprintf(version+2*i,3,"%02x",nonce[i]);
    snprintf(name,sizeof(name),"e2:%s:%s:%03ld:%c:%s",s->fingerprint,m->id,status,kind,version);
    if(!s->issues)s->issues=partition(n,s,1);
    int ok=m->replay?plugin_spool_move(s->spool,m->sequence,s->issues,name,!status,1,
                gw_now_ms(),n->queues,n->queue_count):write_sample(n,s->issues,m,!status,name,0);
    disk_result(n,s,1,ok);
    if(!ok&&!m->replay)n->discarded++;
    return ok;
}
static int renderable(plugin_http_client *n,const message *m)
{
    request w={0};
    view v={n->config,m->target->spec,m->values,n->gateway,m->id,m->stamp,0};
    int ok=build_request(&w,&v);
    request_free(&w);return ok;
}
static int enqueue(plugin_http_client *n,const message *m,int unsent,int busy)
{
    rule *s=m->target;
    if(unsent&&!renderable(n,m)){
        if(!reject_sample(n,m,0,'L'))return 0;
        return 2;
    }
    int ok=write_sample(n,s->spool,m,unsent,NULL,0);
    if(ok==PLUGIN_SPOOL_DEFER)return ok;
    disk_result(n,s,0,ok);
    if(!ok)n->discarded++;
    else if(busy)s->queued++;
    else s->cached++;
    return ok;
}
static int record_matches(const rule *s,const plugin_spool_message *rec,int issue)
{
    return (issue?(rec->topic_size==104u||(rec->topic_size==139u&&rec->topic[104]==':'&&rec->topic[106]==':')):
                    rec->topic_size==100u)&&!memcmp(rec->topic,issue?"e2:":"h2:",3)&&
        rec->topic[67]==':'&&!memcmp(s->fingerprint,rec->topic+3,64)&&(!issue||rec->topic[100]==':');
}
static int read_sample(message *m,rule *s,const plugin_spool_message *rec,uint64_t seq)
{
    cJSON *values=cJSON_ParseWithLength((const char *)rec->payload,rec->payload_size);
    if(!cJSON_IsObject(values)){cJSON_Delete(values);return 0;}
    *m=(message){.values=values,.target=s,.sequence=seq,.replay=1,.retry=!rec->qos,.stamp=rec->created_ms};
    memcpy(m->id,rec->topic+68,32);return 1;
}
static void issue_summary(rule *s,cJSON *row)
{
    if(held(s)||!plugin_spool_waiting(s->issues))return;
    uint8_t buf[PLUGIN_SPOOL_MESSAGE_MAX];
    plugin_spool_stats stats;
    plugin_spool_stats_get(s->issues,&stats);
    cJSON_AddNumberToObject(row,"rejected",stats.messages);
    plugin_spool_message record;uint64_t seq;
    if(plugin_spool_next(s->issues,&record,&seq,buf,sizeof(buf))!=1)return;
    if(record_matches(s,&record,1)){
        char id[33]={0},code[4]={0};
        memcpy(id,record.topic+68,32);memcpy(code,record.topic+101,3);
        cJSON_AddStringToObject(row,"issueId",id);
        char version[33]={0};
        memcpy(version,record.topic+(record.topic_size==139?107:68),32);
        cJSON_AddStringToObject(row,"issueVersion",version);
        cJSON_AddStringToObject(row,"issueReason",issue_reason(record.topic_size==139?record.topic[105]:atoi(code)?0:'L'));
        cJSON_AddNumberToObject(row,"issueStatus",atoi(code));
        cJSON_AddNumberToObject(row,"issueMs",record.created_ms);
    }
    plugin_spool_unget(s->issues);
}
static int reserve_head(plugin_http_client *n,rule *s,int preserve);
/* Operator decisions are scoped to the displayed head, never to an entire
 * queue. A new destination has no access to the preceding partition. */
int plugin_http_resolve(plugin_http_client *n,const cJSON *req)
{
    const char *action=str(req,"decision"),*id=str(req,"messageId");
    const char *version=str(req,"issueVersion");
    int retry=!strcmp(action,"retry");
    if(!n||n->trial||!on(req,"confirmed")||strlen(id)!=32||(!retry&&strcmp(action,"discard")))return 400;
    for(int i=0;i<n->count;i++){
        rule *s=&n->rules[i];
        if(strcmp(str(s->spec,"key"),str(req,"rule"))||held(s)||!plugin_spool_waiting(s->issues))continue;
        uint8_t buf[PLUGIN_SPOOL_MESSAGE_MAX];plugin_spool_message rec;uint64_t seq;
        if(plugin_spool_next(s->issues,&rec,&seq,buf,sizeof(buf))!=1)return 503;
        if(!record_matches(s,&rec,1)||memcmp(rec.topic+68,id,32)||strlen(version)!=32||
           memcmp(rec.topic+(rec.topic_size==139?107:68),version,32)){
            plugin_spool_unget(s->issues);return 409;
        }
        if(retry){
            message m={0};
            int valid=read_sample(&m,s,&rec,seq)&&renderable(n,&m);
            cJSON_Delete(m.values);
            if(!valid||!s->spool||!reserve_head(n,s,1)){plugin_spool_unget(s->issues);return valid?503:422;}
            char topic[104];
            snprintf(topic,sizeof(topic),"h2:%s:%s",s->fingerprint,id);
            if(!plugin_spool_move(s->issues,seq,s->spool,topic,rec.qos,0,
                                  gw_now_ms(),n->queues,n->queue_count)){
                disk_result(n,s,0,0);return 503;
            }
            /* Only lift the local permanent-error cooldown, never a server
             * deadline or backoff already protecting another message. */
            if(s->permanent){
                s->permanent=0;s->blocked=s->retry_at=s->server_until;
            }
            if(!strcmp(s->legacy_id,id))s->legacy_id[0]=0;
        }else{
            if(!plugin_spool_move(s->issues,seq,NULL,NULL,0,0,gw_now_ms(),n->queues,n->queue_count)){
                disk_result(n,s,1,0);return 503;
            }
            n->discarded++;
        }
        snapshot(n,1,NULL);n->io.timer(n->owner,1);return 0;
    }
    return 409;
}
/* Spill an in-flight live request before saving a later sample of the same
 * rule. It then owns the FIFO head until completion, cancellation or retry. */
static int reserve_head(plugin_http_client *n,rule *s,int preserve)
{
    message *m=&n->current;
    if(!n->active||m->target!=s||m->replay)return 1;
    if(plugin_spool_waiting(s->spool)||!write_sample(n,s->spool,m,0,NULL,preserve)){
        disk_result(n,s,0,0);return 0;
    }
    uint8_t buf[PLUGIN_SPOOL_MESSAGE_MAX];plugin_spool_message rec;
    uint64_t seq;
    if(plugin_spool_next(s->spool,&rec,&seq,buf,sizeof(buf))!=1){
        disk_result(n,s,0,0);return 0;
    }
    if(!record_matches(s,&rec,0)||memcmp(rec.topic+68,m->id,32)||rec.created_ms!=m->stamp){
        plugin_spool_unget(s->spool);disk_result(n,s,0,0);return 0;
    }
    m->sequence=seq;m->replay=1;
    return 1;
}
static int replay(plugin_http_client *n,rule *s)
{
    uint8_t buf[PLUGIN_SPOOL_MESSAGE_MAX];
    plugin_spool_message rec;uint64_t seq;
    if(plugin_spool_next(s->spool,&rec,&seq,buf,sizeof(buf))!=1)return 0;
    if(*s->legacy_id&&record_matches(s,&rec,0)&&!memcmp(rec.topic+68,s->legacy_id,32)){
        if(plugin_spool_move(s->spool,seq,NULL,NULL,0,0,gw_now_ms(),n->queues,n->queue_count))
            s->legacy_id[0]=0;
        else disk_result(n,s,0,0);
        snapshot(n,1,NULL);return 0;
    }
    if(record_matches(s,&rec,0)&&read_sample(&n->current,s,&rec,seq))return 1;
    plugin_spool_done(s->spool,seq);n->discarded++;snapshot(n,0,NULL);
    return 0;
}
static void reset(plugin_http_client *n)
{
    if(n->active){curl_multi_remove_handle(n->multi,n->easy);active--;n->active=0;}
    if(n->easy)curl_easy_reset(n->easy);
    request_free(&n->wire);
    if(n->response){explicit_bzero(n->response,n->used);free(n->response);n->response=NULL;}
    n->used=n->header_bytes=0;n->denied=n->overflow=0;
    cJSON_Delete(n->current.values);memset(&n->current,0,sizeof(n->current));
}
static void finish(plugin_http_client *n,CURLcode code,const char *problem)
{
    uint64_t now=gw_now_ms();
    message *m=&n->current;rule *s=m->target;const cJSON *r=s->spec;
    long http=0,sent=0;curl_off_t retry=0,rx=0,tx=0;
    curl_easy_getinfo(n->easy,CURLINFO_RESPONSE_CODE,&http);
    curl_easy_getinfo(n->easy,CURLINFO_REQUEST_SIZE,&sent);
    curl_easy_getinfo(n->easy,CURLINFO_RETRY_AFTER,&retry);
    curl_easy_getinfo(n->easy,CURLINFO_SIZE_DOWNLOAD_T,&rx);
    curl_easy_getinfo(n->easy,CURLINFO_SIZE_UPLOAD_T,&tx);
    if(n->io.traffic)n->io.traffic(n->owner,rx>0?(uint64_t)rx:0,tx>0?(uint64_t)tx:0);
    int temporary=0,unknown=0,partial=0,local_error=problem&&code==CURLE_OK;
    char reason=local_error?'L':'S';
    cJSON *body=NULL;
    if(!problem&&code!=CURLE_OK){
        if(n->denied)problem="目标地址未获授权";
        else if(n->overflow){reason='O';problem="响应过大或含无效字节";}
        else if(code==CURLE_PEER_FAILED_VERIFICATION||code==CURLE_SSL_CACERT_BADFILE||code==CURLE_SSL_CONNECT_ERROR)
            problem="HTTPS 校验失败，请检查证书、主机名和设备时间";
        else{
            temporary=1;unknown=sent>0||tx>0;
            problem=code==CURLE_OPERATION_TIMEDOUT?"请求超时":code==CURLE_COULDNT_RESOLVE_HOST?"域名解析失败":"网络连接失败";
        }
    }else if(!problem&&!n->connect_only){
        if(http<200||http>=300||(get(r,"status")&&http!=num(r,"status",0))){
            temporary=http==429||http==408||http>=500;
            if(http>=300&&http<400)reason='R';
            problem=http==401||http==403?"身份认证失败":http==429?"平台限流":http>=300&&http<400?"平台返回重定向，已拒绝跳转":"HTTP 状态不符合预期";
        }else{
            if(n->used&&!(body=json_data(n->response))){reason='J';problem="响应不是有效的 JSON 对象或数组";}
            const cJSON *check;
            cJSON_ArrayForEach(check,get(r,"checks")){
                const cJSON *actual=path_get(body,str(check,"path")),*expected=get(check,"equals");
                if(problem)break;
                if(!actual||!cJSON_Compare(actual,expected,1)){reason='B';problem="业务回执不符合预期";}
            }
            if(!problem&&polling(r)&&!body)problem="轮询响应缺少 JSON 数据";
        }
    }
    if(polling(r)&&!n->connect_only){
        int points=poll_response(n,r,problem?NULL:body);
        if(points!=1&&!problem){
            problem="部分轮询点位缺失或类型不匹配";
            partial=points<0;
        }
    }
    cJSON_Delete(body);
    s->status=http;s->at=wall_ms();s->ms=(unsigned)(now-n->started);
    const char *result=http==202?"accepted":n->connect_only?"connected":"success";
    if(!problem){
        s->sent++;s->success=s->at;s->error[0]=0;
        s->retries=0;s->permanent=0;s->blocked=s->server_until=0;
        if(m->retry)n->resent++;
        if(m->replay)s->retry_at=now+250;
    }else{
        s->failed++;if(unknown)s->unknown++;
        result=unknown?"unknown":"failed";
        snprintf(s->error,sizeof(s->error),"%s",problem);
        if(!n->trial&&(partial||local_error)){
            /* A missing point is not a platform rejection. Do not let good
             * points expire, or let one unrenderable sample stall the FIFO. */
            s->permanent=0;s->blocked=s->retry_at=0;s->retries=0;
            if(local_error&&!m->replay&&on(r,"cache"))reject_sample(n,m,0,'L');
        }else if(!n->trial){
            unsigned wait=temporary?2u<<s->retries:60;
            s->server_until=retry>0?now+(uint64_t)(retry>86400?86400:retry)*1000:0;
            if(retry>wait)wait=(unsigned)(retry>86400?86400:retry);
            s->permanent=!temporary;
            s->blocked=now+(uint64_t)wait*1000+(unsigned char)m->id[0];
            s->retry_at=s->blocked;
            if(temporary&&s->retries<6)s->retries++;
            if(http==404)snprintf(s->error,sizeof(s->error),"%s","接口路径不存在，请检查地址，已降低请求频率");
            if(on(r,"cache")&&temporary){
                if(m->replay||enqueue(n,m,0,0))result="cached";
            }
        }
    }
    if(m->replay){
        if(!problem){
            plugin_spool_done(s->spool,m->sequence);
        }else if(!local_error&&(temporary||http==401||http==403||!http)){
            plugin_spool_unget(s->spool);
        }else{
            reject_sample(n,m,local_error?0:http,reason);
        }
    }
    snprintf(s->result,sizeof(s->result),"%s",result);
    n->io.status(n->owner,problem?problem:"");
    reset(n);snapshot(n,!problem,NULL);
}
static int begin(plugin_http_client *n)
{
    message *m=&n->current;
    const cJSON *c=n->config,*r=m->target->spec;
    request *w=&n->wire;
    const char *method=str(r,"method"),*target=str(c,"baseUrl");
    view v={c,r,m->values,n->gateway,m->id,m->stamp,n->preview};
    n->started=gw_now_ms();
    if(!n->connect_only){
        if(!build_request(w,&v)){finish(n,CURLE_OK,"报文渲染失败，请核对变量、凭据和长度");return 0;}
        target=w->url;
    }
    if(n->preview){
        cJSON *p=cJSON_CreateObject(),*headers=cJSON_AddArrayToObject(p,"headers");
        cJSON_AddStringToObject(p,"url",target);cJSON_AddStringToObject(p,"method",method);
        cJSON_AddStringToObject(p,"body",w->body);
        for(struct curl_slist *h=w->headers;h;h=h->next)cJSON_AddItemToArray(headers,cJSON_CreateString(h->data));
        snapshot(n,1,p);cJSON_Delete(p);reset(n);return 0;
    }
    CURL *e=n->easy;
    if(!(n->response=calloc(RESPONSE_MAX+1,1)))goto failed;
#define SET(opt,value) do { if(curl_easy_setopt(e,CURLOPT_##opt,value)!=CURLE_OK)goto failed; }while(0)
    SET(URL,target);SET(PROTOCOLS,(long)(CURLPROTO_HTTP|CURLPROTO_HTTPS));
    SET(HTTP_VERSION,(long)CURL_HTTP_VERSION_1_1);
    SET(NOSIGNAL,1L);SET(PROXY,"");SET(FOLLOWLOCATION,0L);
    SET(SSL_VERIFYPEER,1L);SET(SSL_VERIFYHOST,2L);SET(SSLVERSION,(long)CURL_SSLVERSION_TLSv1_2);
    SET(OPENSOCKETFUNCTION,open_socket);SET(OPENSOCKETDATA,n);
    SET(CONNECTTIMEOUT_MS,(long)num(c,"connectTimeoutMs",5000));
    long timeout=(long)num(c,"timeoutMs",15000);
    SET(TIMEOUT_MS,n->trial&&timeout>14000?14000L:timeout);
    SET(WRITEFUNCTION,receive);SET(WRITEDATA,n);
    SET(HEADERFUNCTION,receive_header);SET(HEADERDATA,n);
    if(n->ca_fd>=0){SET(CAINFO,n->ca_path);SET(CAPATH,NULL);}
    if(n->connect_only){SET(CONNECT_ONLY,1L);SET(FORBID_REUSE,1L);}
    else{
        SET(HTTPHEADER,w->headers);
        if(!strcmp(str(c,"auth"),"basic")){
            SET(HTTPAUTH,(long)CURLAUTH_BASIC);SET(USERNAME,str(c,"username"));SET(PASSWORD,str(c,"password"));
        }
        if(strcmp(method,"GET")){
            SET(POSTFIELDS,w->body);SET(POSTFIELDSIZE,(long)strlen(w->body));SET(CUSTOMREQUEST,method);
            /* libcurl may internally replay a stale reused connection. */
            if(!on(r,"idempotent"))SET(FRESH_CONNECT,1L);
        }
    }
#undef SET
    if(curl_multi_add_handle(n->multi,e)!=CURLM_OK)goto failed;
    if(m->replay&&plugin_spool_attempt(m->target->spool,m->sequence))m->retry=1;
    n->active=1;active++;return 1;
failed:
    finish(n,CURLE_FAILED_INIT,"HTTP 请求初始化失败");return 0;
}

static void drive(plugin_http_client *n)
{
    int running=0,left=0;
    if(curl_multi_perform(n->multi,&running)!=CURLM_OK){finish(n,CURLE_RECV_ERROR,NULL);return;}
    CURLMsg *msg;
    while((msg=curl_multi_info_read(n->multi,&left)))if(msg->msg==CURLMSG_DONE){
        finish(n,msg->data.result,NULL);return;
    }
}
static void schedule(plugin_http_client *n,uint64_t now)
{
    if(n->trial){
        rule *s=&n->rules[n->next];
        if(n->connect_only)n->current.target=s;
        else if(!sample(n,s,&n->current)){
            n->started=now;finish(n,CURLE_OK,"没有有效的来源点位读数");return;
        }
        if(begin(n))drive(n);
        return;
    }
    int busy=n->active||active>=HTTP_ACTIVE_MAX;
    /* Rotate between eligible rules, irrespective of whether their oldest
     * sample is in memory or on disk. A live send cannot bypass its FIFO. */
    for(int k=0;k<n->count;k++){
        int i=(n->next+k)%n->count;
        rule *s=&n->rules[i];const cJSON *r=s->spec;
        if(cJSON_IsFalse(get(r,"enabled"))||on(r,"manual"))continue;
        if(held(s))continue;
        /* A temporarily unreadable FIFO is not an empty FIFO. */
        int unavailable=on(r,"cache")&&(!s->spool||s->checking);
        int backlog=plugin_spool_waiting(s->spool);
        if(!unavailable&&!busy&&backlog&&now>=s->blocked&&now>=s->retry_at&&replay(n,s)){
            n->next=(i+1)%n->count;
            if(begin(n))drive(n);
            return;
        }
        int blocked=unavailable||busy||now<s->blocked||backlog;
        if((blocked&&!on(r,"cache"))||(s->permanent&&now<s->blocked))continue;
        if(n->active&&now-n->started<250&&!backlog&&now>=s->blocked)continue;
        if(now<s->due&&(!on(r,"onChange")||now-s->checked<1000))continue;
        message m={0};s->checked=now;
        int valid=sample(n,s,&m);
        if(now<s->due&&(!valid||!changed(s,m.values))){cJSON_Delete(m.values);continue;}
        uint64_t next_due=now+(uint64_t)num(r,"interval",60)*1000;
        if(!valid){
            s->due=next_due;
            cJSON_Delete(m.values);s->at=wall_ms();s->status=0;s->failed++;
            strcpy(s->result,"skipped");strcpy(s->error,"没有有效的来源点位读数");snapshot(n,0,NULL);continue;
        }
        int saved=0;
        if(blocked){
            if(reserve_head(n,s,0))saved=enqueue(n,&m,1,now>=s->blocked);
            else n->discarded++;
            /* The old head is being drained. Keep the sampling deadline
             * and change baseline until there is room for a fresh value. */
            if(saved==PLUGIN_SPOOL_DEFER){cJSON_Delete(m.values);continue;}
        }
        s->due=next_due;
        cJSON_Delete(s->last);s->last=cJSON_Duplicate(m.values,1);
        if(blocked){
            if(saved==1)strcpy(s->result,"cached");
            else if(saved==2){s->failed++;strcpy(s->result,"skipped");}
            else{strcpy(s->result,"failed");strcpy(s->error,"HTTP 缓存写入失败");}
            cJSON_Delete(m.values);snapshot(n,saved!=0,NULL);continue;
        }
        n->next=(i+1)%n->count;n->current=m;
        if(begin(n))drive(n);
        return;
    }
}
void plugin_http_tick(plugin_http_client *n)
{
    uint64_t now=gw_now_ms();
    if(n->scan_error&&n->spool_dir&&now>=n->rescan_at){
        scan_queues(n);snapshot(n,1,NULL);
    }
    for(size_t i=0;i<n->queue_count;i++)plugin_spool_sync(n->queues[i],now,0);
    if(n->active){drive(n);if(!n->trial)schedule(n,gw_now_ms());}
    else if(!n->trial||active<HTTP_ACTIVE_MAX)schedule(n,now);
    if(n->trial&&!n->active&&n->started)return;
    if(!n->trial&&(!n->last_report||(n->points&&now-n->last_report>=1000)))snapshot(n,1,NULL);
    long ms=n->trial?50:250;
    if(n->active){
        if(curl_multi_timeout(n->multi,&ms)!=CURLM_OK||ms<0||ms>20)ms=20;
        if(ms<1)ms=1;
    }
    n->io.timer(n->owner,(unsigned)ms);
}
plugin_http_client *plugin_http_new(const cJSON *config,plugin_native_io io,void *owner,const char *id,int trial)
{
    plugin_http_client *n=calloc(1,sizeof(*n));if(!n)return NULL;
    n->owner=owner;n->io=io;n->ca_fd=-1;n->trial=trial;
    n->connect_only=trial&&!strcmp(str(config,"httpTest"),"connect");
    n->preview=trial&&!strcmp(str(config,"httpTest"),"preview");
    if(!(n->config=cJSON_Duplicate(config,1)))goto bad;
    const cJSON *r;
    int cache=0;
    cJSON_ArrayForEach(r,get(n->config,"reports")){
        rule *s=&n->rules[n->count];s->spec=r;
        if(trial&&!strcmp(str(config,"httpRule"),str(r,"key")))n->next=n->count;
        if(on(r,"cache"))cache=1;
        n->count++;
    }
    cJSON_ArrayForEach(r,get(n->config,"mappings"))n->out[n->points++].spec=r;
    gethostname(n->gateway,sizeof(n->gateway)-1);
    const curl_version_info_data *version=curl_version_info(CURLVERSION_NOW);
    if(!n->preview&&(!version||!(version->features&CURL_VERSION_ASYNCHDNS)||
       (!strncmp(str(config,"baseUrl"),"https://",8)&&!(version->features&CURL_VERSION_SSL))))goto bad;
    n->multi=curl_multi_init();n->easy=curl_easy_init();
    if(!n->easy||!n->multi)goto bad;
    curl_multi_setopt(n->multi,CURLMOPT_MAXCONNECTS,1L);
    const char *pem=str(config,"caCertificate");
    if(*pem){
        n->ca_fd=memfd_create("http-ca",MFD_CLOEXEC);
        if(n->ca_fd<0||write(n->ca_fd,pem,strlen(pem))!=(ssize_t)strlen(pem))goto bad;
        snprintf(n->ca_path,sizeof(n->ca_path),"/proc/self/fd/%d",n->ca_fd);
    }
    if(!trial&&!open_queues(n,id,cache))goto bad;
    return n;
bad:
    plugin_http_free(n);return NULL;
}
void plugin_http_free(plugin_http_client *n)
{
    if(!n)return;
    if(n->active&&!n->trial&&!n->current.replay&&on(n->current.target->spec,"cache"))enqueue(n,&n->current,0,0);
    reset(n);
    if(n->easy)curl_easy_cleanup(n->easy);
    if(n->multi)curl_multi_cleanup(n->multi);
    if(n->ca_fd>=0)close(n->ca_fd);
    for(size_t i=0;i<n->queue_count;i++)plugin_spool_close_async(n->queues[i]);
    free(n->queues);free(n->spool_dir);
    for(int i=0;i<n->count;i++)cJSON_Delete(n->rules[i].last);
    cJSON_Delete(n->config);free(n);
}
