/* Transient CLI mode of the same C binary. The native Codex command sandbox
 * opens the source; HTTP never accepts a host filesystem path. */
#include "file_delivery.h"
#include "uploads.h"
#include <curl/curl.h>
#include <fcntl.h>
#include <sys/stat.h>

typedef struct { char data[16384]; size_t used; } file_response;
static size_t collect(void *data,size_t size,size_t count,void *arg)
{
    file_response *r=arg;
    if(size && count>SIZE_MAX/size)return 0;
    size_t n=size*count;
    if(n>=sizeof(r->data)-r->used)return 0;
    memcpy(r->data+r->used,data,n);r->used+=n;r->data[r->used]=0;return n;
}
static cJSON *request(const char *base,const char *path,const void *data,size_t size)
{
    char url[256],auth[128];const char *token=getenv("GW_TOKEN");
    snprintf(url,sizeof(url),"%s%s",base,path);
    if(token && (strlen(token)>=96 || strpbrk(token,"\r\n")))return NULL;
    CURL *curl=curl_easy_init();if(!curl)return NULL;
    struct curl_slist *headers=NULL;
    headers=curl_slist_append(headers,"Content-Type: application/octet-stream");
    headers=curl_slist_append(headers,"X-GW-Setup: 1");
    headers=curl_slist_append(headers,"Expect:");
    if(token && *token) {
        snprintf(auth,sizeof(auth),"X-GW-Token: %s",token);
        headers=curl_slist_append(headers,auth);explicit_bzero(auth,sizeof(auth));
    }
    file_response r={0};
    curl_easy_setopt(curl,CURLOPT_URL,url);
    curl_easy_setopt(curl,CURLOPT_HTTPHEADER,headers);
    curl_easy_setopt(curl,CURLOPT_POSTFIELDS,data);
    curl_easy_setopt(curl,CURLOPT_POSTFIELDSIZE_LARGE,(curl_off_t)size);
    curl_easy_setopt(curl,CURLOPT_CONNECTTIMEOUT,3L);
    curl_easy_setopt(curl,CURLOPT_TIMEOUT,35L);
    curl_easy_setopt(curl,CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(curl,CURLOPT_PROXY,"");
    curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,collect);
    curl_easy_setopt(curl,CURLOPT_WRITEDATA,&r);
    CURLcode rc=curl_easy_perform(curl);long status=0;
    curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    curl_slist_free_all(headers);curl_easy_cleanup(curl);
    if(rc!=CURLE_OK || status!=200) {
        fprintf(stderr,"File delivery request failed (transport=%d, HTTP=%ld).\n",(int)rc,status);return NULL;
    }
    return gw_json_parse(r.data,r.used);
}
static cJSON *json_request(const char *base,const char *path,cJSON *body)
{
    char *data=cJSON_PrintUnformatted(body);if(!data)return NULL;
    cJSON *reply=request(base,path,data,strlen(data));free(data);return reply;
}
int delivery_cli(int argc,char **argv)
{
    if(argc!=4 || strcmp(argv[0],"publish") || strcmp(argv[2],"--thread") || !delivery_thread_valid(argv[3])) {
        fprintf(stderr,"usage: gw-agent --file publish <file> --thread <thread-id>\n");return 2;
    }
    const char *base=getenv("GW_AGENT_URL");if(!base)base="http://127.0.0.1:8080";
    const char prefix[]="http://127.0.0.1:";char *end=NULL;
    if(strncmp(base,prefix,sizeof(prefix)-1))return 2;
    errno=0;long port=strtol(base+sizeof(prefix)-1,&end,10);
    if(errno || !end || *end || port<1 || port>65535)return 2;
    const char *name=strrchr(argv[1],'/');name=name ? name+1 : argv[1];
    int fd=open(argv[1],O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);struct stat before,after;
    if(fd<0 || fstat(fd,&before) || !S_ISREG(before.st_mode) || before.st_size<1 || before.st_size>GW_FILE_MAX) {
        if(fd>=0)close(fd);
        fprintf(stderr,"Source must be a regular file of 1 byte to 10 MiB.\n");return 1;
    }
    cJSON *body=cJSON_CreateObject();
    cJSON_AddStringToObject(body,"name",name);cJSON_AddNumberToObject(body,"size",(double)before.st_size);
    cJSON *reply=json_request(base,"/api/uploads",body);cJSON_Delete(body);
    const cJSON *id=reply ? cJSON_GetObjectItem(reply,"id") : NULL;
    char file[33]={0},path[192];int rc=1,registering=0;
    if(!cJSON_IsString(id) || strlen(id->valuestring)!=32 || strspn(id->valuestring,"0123456789abcdef")!=32)goto done;
    memcpy(file,id->valuestring,33);cJSON_Delete(reply);reply=NULL;
    unsigned char chunk[GW_FILE_CHUNK];size_t offset=0;
    while(offset<(size_t)before.st_size) {
        size_t wanted=(size_t)before.st_size-offset;if(wanted>sizeof(chunk))wanted=sizeof(chunk);
        ssize_t n=read(fd,chunk,wanted);
        if(n<0 && errno==EINTR)continue;
        if(n<=0)goto done;
        snprintf(path,sizeof(path),"/api/uploads/%s/%zu",file,offset);
        reply=request(base,path,chunk,(size_t)n);
        const cJSON *next=cJSON_GetObjectItem(reply,"offset");
        if(!cJSON_IsNumber(next) || next->valuedouble!=(double)(offset+(size_t)n))goto done;
        cJSON_Delete(reply);reply=NULL;offset+=(size_t)n;
    }
    if(fstat(fd,&after) || before.st_size!=after.st_size ||
       before.st_mtim.tv_sec!=after.st_mtim.tv_sec || before.st_mtim.tv_nsec!=after.st_mtim.tv_nsec ||
       before.st_ctim.tv_sec!=after.st_ctim.tv_sec || before.st_ctim.tv_nsec!=after.st_ctim.tv_nsec)goto done;
    snprintf(path,sizeof(path),"/api/uploads/%s/complete",file);
    reply=request(base,path,"{}",2);if(!reply)goto done;
    cJSON_Delete(reply);reply=NULL;
    body=cJSON_CreateObject();cJSON_AddStringToObject(body,"id",file);
    snprintf(path,sizeof(path),"/api/threads/%s/files",argv[3]);registering=1;
    reply=json_request(base,path,body);cJSON_Delete(body);
    if(reply) {
        char *json=cJSON_PrintUnformatted(reply);
        if(json){puts(json);free(json);rc=0;}
    } else fprintf(stderr,"Publication was not confirmed. Recheck the conversation files; retry registration with upload ID %s.\n",file);
done:
    close(fd);cJSON_Delete(reply);
    if(rc && file[0] && !registering) {
        snprintf(path,sizeof(path),"/api/uploads/%s/delete",file);
        cJSON_Delete(request(base,path,"{}",2));
    }
    return rc;
}
