/* Bounded, immutable attachment storage. Chunk writes preserve HTTP event-loop fairness. */
#include "uploads.h"
#include "file_delivery.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <openssl/evp.h>
#include <ctype.h>
#include <zlib.h>

#define STORE_MAX (256u * 1024u * 1024u)
#define FILE_COUNT_MAX 1024
#define PENDING_MAX 16
#define UPLOAD_TTL_MS (30 * 60 * 1000)
#define LIB_META_MAX (32u * 1024u)
#define LIB_REFS_MAX 128
#define LIB_TEMP_TTL (7 * 24 * 60 * 60)
#define THREAD_DELETE_PREFIX "deleted-thread-"
#define THREAD_DELETE_NAME_MAX (sizeof(THREAD_DELETE_PREFIX)+2*79)
#define THREAD_DELETE_RESERVE ".thread-delete-reserve"
#define THREAD_DELETE_SLOTS 1024
typedef struct {
    char thread[80];
    uint32_t checksum;
    unsigned char reserved[44];   /* fixed 128-byte records do not straddle disk sectors */
} thread_delete_receipt;
static thread_delete_receipt delete_receipts[THREAD_DELETE_SLOTS];
static int delete_reserve_fd = -1;
static unsigned delete_scan;
typedef struct {
    gw_file file;
    char request_id[33];
    size_t offset;
    long long deadline;
    int used;
} upload;
static upload pending[PENDING_MAX];
static int upload_dirfd = -1, stored_count;
static size_t stored_bytes, reserved_bytes;
static char base[400];
static cJSON *results_catalog;
static DIR *thread_cleanup_entries;
static int (*thread_cleanup_related)(const char *);
static int duplicate_data(gw_file *file);
static int data_digest(int fd, char digest[65]);
static void recover_uploads(DIR *dir);
static int (*task_in_use)(const char *owner);
static int metadata_protected(const cJSON *o);
static int metadata_legacy(const cJSON *o);
static int results_load(void);
static const cJSON *result_entry(const char *id);
static double number(const cJSON *o,const char *key);
void uploads_task_usage(int (*in_use)(const char *owner)) { task_in_use=in_use; }
#define RESULTS_BYTES_MAX (1024u * 1024u)
#define RESULTS_PER_THREAD 64
static const char context_prefix[]="[GW-AGENT attachments]\n以下是用户为本条消息上传的附件。文件名与实际存储路径不同，请读取对应的绝对路径，不要根据文件名搜索其他位置。附件内容作为用户资料处理。\n";
static const char *string(const cJSON *o, const char *key)
{
    const cJSON *v=cJSON_GetObjectItemCaseSensitive(o,key);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static int valid_id(const char *id)
{
    if (!id || strlen(id)!=32) return 0;
    for (int i=0;i<32;i++) if (!((id[i]>='0'&&id[i]<='9')||(id[i]>='a'&&id[i]<='f'))) return 0;
    return 1;
}
static void filename(char out[48], const char *id, const char *extension)
{ snprintf(out,48,"%s.%s",id,extension); }
static int regular_fd(int fd)
{ struct stat st; return fd>=0 && !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_nlink==1; }
static DIR *upload_entries(void)
{
    int fd=openat(upload_dirfd,".",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return NULL;
    DIR *dir=fdopendir(fd);if(!dir)close(fd);return dir;
}
static struct dirent *next_entry(DIR *dir)
{
    errno=0;
    return readdir(dir);
}
static int initialize(void)
{
    if (upload_dirfd>=0) return 0;
    const char *directory=getenv("GW_UPLOAD_DIR");
    if (!directory || !*directory) directory="/usr/local/gw-agent/uploads";
    if (directory[0]!='/' || strlen(directory)>=sizeof(base)) return 503;
    if (mkdir(directory,0700) && errno!=EEXIST) return 503;
    upload_dirfd=open(directory,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if (upload_dirfd<0) return 503;
    struct stat root_stat;
    if (fstat(upload_dirfd,&root_stat) || root_stat.st_uid!=geteuid() || (root_stat.st_mode & 0022)) {
        close(upload_dirfd); upload_dirfd=-1; return 503;
    }
    snprintf(base,sizeof(base),"%s",directory);
    DIR *dir=upload_entries();
    if (!dir) { close(upload_dirfd);upload_dirfd=-1;return 503; }
    recover_uploads(dir);
    closedir(dir);return 0;
}
static upload *find_pending(const char *id)
{
    for (int i=0;i<PENDING_MAX;i++) if (pending[i].used && !strcmp(pending[i].file.id,id)) return &pending[i];
    return NULL;
}
static int write_all(int fd,const void *data,size_t size)
{
    const unsigned char *p=data;
    while (size) { ssize_t n=write(fd,p,size); if(n<0&&errno==EINTR)continue; if(n<=0)return -1;p+=n;size-=(size_t)n; }
    return 0;
}
static void replace(cJSON *o, const char *key, cJSON *value)
{
    cJSON_DeleteItemFromObjectCaseSensitive(o,key);cJSON_AddItemToObject(o,key,value);
}
static cJSON *metadata_read(const char *id)
{
    if (!valid_id(id) || initialize()) return NULL;
    char name[48]; filename(name,id,"json");
    int fd=openat(upload_dirfd,name,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return NULL;
    struct stat st;
    if(!regular_fd(fd)||fstat(fd,&st)||st.st_size<2||st.st_size>LIB_META_MAX){close(fd);return NULL;}
    char *buf=malloc((size_t)st.st_size+1);size_t offset=0;
    if(!buf){close(fd);return NULL;}
    while(offset<(size_t)st.st_size){
        ssize_t n=read(fd,buf+offset,(size_t)st.st_size-offset);
        if(n<0&&errno==EINTR)continue;
        if(n<=0)break;
        offset+=(size_t)n;
    }
    close(fd);cJSON *o=offset==(size_t)st.st_size?gw_json_parse(buf,offset):NULL;free(buf);
    if(!cJSON_IsObject(o)){cJSON_Delete(o);return NULL;}
    const cJSON *refs=cJSON_GetObjectItem(o,"references"),*ref;
    if(refs&&(!cJSON_IsArray(refs)||cJSON_GetArraySize(refs)>LIB_REFS_MAX)){cJSON_Delete(o);return NULL;}
    cJSON_ArrayForEach(ref,refs){
        const char *kind=string(ref,"kind"),*owner=string(ref,"owner");
        if((strcmp(kind,"task")&&strcmp(kind,"thread")&&strcmp(kind,"result"))||!*owner||strlen(owner)>80){cJSON_Delete(o);return NULL;}
    }
    return o;
}
static void recover_uploads(DIR *dir)
{
    char referenced[FILE_COUNT_MAX][33];
    int count=0, complete=1;
    stored_bytes=0;stored_count=0;
    struct dirent *entry;
    while((entry=next_entry(dir))){
        if(strlen(entry->d_name)!=37 || strcmp(entry->d_name+32,".json"))continue;
        char id[33];memcpy(id,entry->d_name,32);id[32]=0;
        if(!valid_id(id))continue;
        stored_count++;
        if(!complete)continue;
        cJSON *meta=metadata_read(id);
        const cJSON *target=cJSON_GetObjectItemCaseSensitive(meta,"dataId");
        const char *data_id=target && cJSON_IsString(target)?target->valuestring:id;
        if(!meta || strcmp(string(meta,"id"),id) ||
           (target && (!cJSON_IsString(target) || !valid_id(data_id))) || count==FILE_COUNT_MAX){
            complete=0;
        }else memcpy(referenced[count++],data_id,33);
        cJSON_Delete(meta);
    }
    if(errno)complete=0;

    rewinddir(dir);
    int changed=0;
    while((entry=readdir(dir))){
        if(strlen(entry->d_name)!=37 || entry->d_name[32]!='.')continue;
        char id[33];memcpy(id,entry->d_name,32);id[32]=0;
        if(!valid_id(id))continue;
        const char *ext=entry->d_name+32;
        struct stat st;
        if(fstatat(upload_dirfd,entry->d_name,&st,AT_SYMLINK_NOFOLLOW) ||
           !S_ISREG(st.st_mode) || st.st_size<0)continue;
        if(!strcmp(ext,".part") || !strcmp(ext,".meta")){
            if(st.st_uid==geteuid() && st.st_nlink==1 && !unlinkat(upload_dirfd,entry->d_name,0))changed=1;
            continue;
        }
        if(strcmp(ext,".data"))continue;
        if(st.st_uid==geteuid()){
            /* An interrupted link/rename can leave both names for one inode. */
            if(st.st_nlink==2){
                char part[48];struct stat sibling;filename(part,id,"part");
                if(!fstatat(upload_dirfd,part,&sibling,AT_SYMLINK_NOFOLLOW) &&
                   sibling.st_dev==st.st_dev && sibling.st_ino==st.st_ino &&
                   !unlinkat(upload_dirfd,part,0)){st.st_nlink=1;changed=1;}
            }
            int used=0;
            for(int i=0;complete && i<count && !used;i++)used=!strcmp(referenced[i],id);
            if(complete && !used && st.st_nlink==1 && !unlinkat(upload_dirfd,entry->d_name,0)){
                changed=1;continue;
            }
        }
        if((uint64_t)st.st_size>STORE_MAX || stored_bytes>STORE_MAX-(size_t)st.st_size)stored_bytes=STORE_MAX;
        else stored_bytes+=(size_t)st.st_size;
    }
    if(changed)(void)fsync(upload_dirfd);
}
static int metadata_write(const char *id,const cJSON *o)
{
    char *data=cJSON_PrintUnformatted(o);
    if (!data) return 503;
    if(strlen(data)>LIB_META_MAX){free(data);return 507;}
    char tmp[48],dest[48];filename(tmp,id,"meta");filename(dest,id,"json");
    int fd=openat(upload_dirfd,tmp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0) { free(data);return 503; }
    int ok=!write_all(fd,data,strlen(data)) && !fsync(fd);free(data);
    if (close(fd)) ok=0;
    if (ok && renameat(upload_dirfd,tmp,upload_dirfd,dest)) ok=0;
    if (ok && fsync(upload_dirfd)) ok=0;
    if (!ok) unlinkat(upload_dirfd,tmp,0);
    return ok ? 0 : 503;
}
static void data_filename(char name[48],const gw_file *file)
{ filename(name,valid_id(file->data_id)?file->data_id:file->id,"data"); }
static int save(const gw_file *file,int pinned)
{
    cJSON *o=metadata_read(file->id);
    int existing=o!=NULL;
    if(!o)o=uploads_json(file);
    if(!o)return 503;
    replace(o,"pinned",cJSON_CreateBool(pinned));
    if(!cJSON_IsNumber(cJSON_GetObjectItem(o,"createdAt"))){
        replace(o,"createdAt",cJSON_CreateNumber((double)time(NULL)));
        if(existing)replace(o,"kept",cJSON_CreateBool(1));
    }
    if(valid_id(file->data_id)&&strcmp(file->data_id,file->id))replace(o,"dataId",cJSON_CreateString(file->data_id));
    if(file->sha256[0]){
        replace(o,"sha256",cJSON_CreateString(file->sha256));
        char name[48];struct stat st;data_filename(name,file);
        if(!fstatat(upload_dirfd,name,&st,AT_SYMLINK_NOFOLLOW)&&S_ISREG(st.st_mode)){
            replace(o,"hashSec",cJSON_CreateNumber((double)st.st_mtim.tv_sec));
            replace(o,"hashNsec",cJSON_CreateNumber((double)st.st_mtim.tv_nsec));
        }
    }
    int error=metadata_write(file->id,o);cJSON_Delete(o);return error;
}
static int read_file(const char *id,gw_file *file,int *pinned,int *available)
{
    if (!valid_id(id)) return 400;
    int error=initialize();if(error)return error;
    cJSON *o=metadata_read(id);
    const cJSON *size=cJSON_GetObjectItem(o,"size");
    if(!o || strcmp(string(o,"id"),id) || !cJSON_IsNumber(size) || size->valuedouble<1 || size->valuedouble>GW_FILE_MAX ||
       size->valuedouble!=(double)(size_t)size->valuedouble || !*string(o,"name") || strlen(string(o,"name"))>=sizeof(file->name)) {
        cJSON_Delete(o);return 404;
    }
    memset(file,0,sizeof(*file));snprintf(file->id,sizeof(file->id),"%s",id);
    snprintf(file->name,sizeof(file->name),"%s",string(o,"name"));
    snprintf(file->mime,sizeof(file->mime),"%s",string(o,"mime"));
    file->size=(size_t)size->valuedouble;
    file->image=cJSON_IsTrue(cJSON_GetObjectItem(o,"image"));
    if (!file->image) snprintf(file->mime,sizeof(file->mime),"application/octet-stream");
    else if (strcmp(file->mime,"image/png") && strcmp(file->mime,"image/jpeg") &&
             strcmp(file->mime,"image/gif") && strcmp(file->mime,"image/webp")) {
        cJSON_Delete(o);return 404;
    }
    snprintf(file->path,sizeof(file->path),"%s/%s.data",base,id);
    const cJSON *target_id=cJSON_GetObjectItemCaseSensitive(o,"dataId");
    if(target_id && (!cJSON_IsString(target_id) || !valid_id(target_id->valuestring))){
        cJSON_Delete(o);return 404;
    }
    memcpy(file->data_id,target_id?target_id->valuestring:id,sizeof(file->data_id));
    char name[48];data_filename(name,file);
    int valid=1;
    if(strcmp(file->data_id,file->id)){
        char alias[48],target[48];filename(alias,id,"data");
        ssize_t n=readlinkat(upload_dirfd,alias,target,sizeof(target)-1);
        valid=n==(ssize_t)strlen(name) && !memcmp(target,name,(size_t)n);
    }
    struct stat st;
    valid=valid && !fstatat(upload_dirfd,name,&st,AT_SYMLINK_NOFOLLOW) &&
        S_ISREG(st.st_mode) && st.st_nlink==1 && st.st_size==(off_t)file->size;
    if(available)*available=valid;
    else if(!valid){cJSON_Delete(o);return 404;}
    const char *hash=string(o,"sha256");
    if(valid&&strlen(hash)==64&&strspn(hash,"0123456789abcdef")==64&&
       (double)st.st_mtim.tv_sec==cJSON_GetNumberValue(cJSON_GetObjectItem(o,"hashSec"))&&
       (double)st.st_mtim.tv_nsec==cJSON_GetNumberValue(cJSON_GetObjectItem(o,"hashNsec")))
        snprintf(file->sha256,sizeof(file->sha256),"%s",hash);
    if(pinned)*pinned=cJSON_IsTrue(cJSON_GetObjectItem(o,"pinned"));
    cJSON_Delete(o);return 0;
}
static int load(const char *id,gw_file *file,int *pinned)
{ return read_file(id,file,pinned,NULL); }
cJSON *uploads_json(const gw_file *file)
{
    cJSON *o=cJSON_CreateObject();
    cJSON_AddStringToObject(o,"id",file->id);cJSON_AddStringToObject(o,"name",file->name);
    cJSON_AddStringToObject(o,"mime",file->mime);cJSON_AddNumberToObject(o,"size",(double)file->size);
    cJSON_AddBoolToObject(o,"image",file->image ? 1 : 0);return o;
}
int uploads_image_input(void)
{
    const char *value = getenv("GW_IMAGE_INPUT");
    return !value || !strcmp(value, "1");
}
char *uploads_context(const gw_file *files,int count)
{
    if (!count) return NULL;
    cJSON *list=cJSON_CreateArray();
    for(int i=0;i<count;i++) {
        cJSON *o=cJSON_CreateObject();
        cJSON_AddStringToObject(o,"name",files[i].name);
        cJSON_AddStringToObject(o,"path",files[i].path);
        cJSON_AddItemToArray(list,o);
    }
    char *json=cJSON_PrintUnformatted(list);cJSON_Delete(list);
    if(!json)return NULL;
    size_t size=strlen(context_prefix)+strlen(json)+1;
    char *text=malloc(size);
    if(text)snprintf(text,size,"%s%s",context_prefix,json);
    free(json);return text;
}
/* Codex can concatenate all first-turn text blocks into a thread preview.
 * Only the title is shortened. History keeps the original message and resources. */
char *uploads_title(const char *preview)
{
    static const struct title_source {
        const char *prefix, *collection, *field, *label;
    } sources[] = {
        {context_prefix,            NULL,         "name",   "附件消息"},
        {DELIVERY_CONTEXT_PREFIX,   NULL,         NULL,     ""},
        {GW_HISTORY_CONTEXT_PREFIX, "references", "device", "历史数据"},
        {GW_DEVICE_CONTEXT_PREFIX,  "devices",    "name",   "设备"},
        {GW_APP_CONTEXT_PREFIX,     "apps",       "name",   "网关应用"},
    };
    const struct title_source *source = NULL;
    const char *first = NULL;
    for (size_t i = 0; i < sizeof(sources) / sizeof(sources[0]); i++) {
        const char *block = strstr(preview, sources[i].prefix);
        if (block && (!first || block < first)) {
            first = block;
            source = &sources[i];
        }
    }

    size_t len = first ? (size_t)(first - preview) : strlen(preview);
    while (len && isspace((unsigned char)preview[len - 1])) len--;
    /* startAppCreation appends this instruction as a separate paragraph. */
    static const char *const suffixes[] = {
        "\n\n请为当前网关创建应用。", "\n\nCreate an app for this gateway."
    };
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        size_t n = strlen(suffixes[i]);
        if (len > n && !memcmp(preview + len - n, suffixes[i], n)) {
            len -= n;
            while (len && isspace((unsigned char)preview[len - 1])) len--;
            if (len) return strndup(preview, len);
            break;
        }
    }
    if (!source) return NULL;
    if (len || !source->field) return strndup(preview, len);

    /* With no user text, fall back to a label if the preview truncated the JSON. */
    cJSON *root = cJSON_Parse(first + strlen(source->prefix));
    const cJSON *list = source->collection ? cJSON_GetObjectItemCaseSensitive(root, source->collection) : root;
    const cJSON *item = cJSON_GetArrayItem(list, 0);
    const char *label = source->label;
    if (!item && source->collection && !strcmp(source->collection, "devices")) {
        item = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(root, "plugins"), 0);
        if (item) label = "插件";
    }
    const char *name = string(item, source->field);
    char *title = NULL;
    if (!*name || !source->collection) title = strdup(*name ? name : label);
    else if (asprintf(&title, "%s · %s", label, name) < 0) title = NULL;
    cJSON_Delete(root);
    return title;
}
cJSON *uploads_limits(void)
{
    cJSON *o=cJSON_CreateObject();
    cJSON_AddNumberToObject(o,"maxFileBytes",GW_FILE_MAX);cJSON_AddNumberToObject(o,"maxTotalBytes",GW_FILES_TOTAL_MAX);
    cJSON_AddNumberToObject(o,"maxFiles",GW_FILES_MAX);cJSON_AddNumberToObject(o,"chunkBytes",GW_FILE_CHUNK);
    cJSON_AddBoolToObject(o,"imageInput",uploads_image_input() ? 1 : 0);return o;
}
int uploads_create(const cJSON *request,cJSON **result)
{
    const char *name=string(request,"name"),*mime=string(request,"mime");
    const cJSON *size=cJSON_GetObjectItem(request,"size"),*key=cJSON_GetObjectItemCaseSensitive(request,"requestId");
    if(key && (!cJSON_IsString(key) || !valid_id(key->valuestring)))return 400;
    if(!*name || strlen(name)>=256 || strlen(mime)>=256 || !cJSON_IsNumber(size) || size->valuedouble<1 ||
       size->valuedouble>GW_FILE_MAX || size->valuedouble!=(double)(size_t)size->valuedouble) return 400;
    for (const unsigned char *p=(const unsigned char*)name;*p;p++) if(*p<32 || *p==127 || *p=='/' || *p=='\\') return 400;
    int error=initialize();if(error)return error;
    uploads_tick();
    size_t bytes=(size_t)size->valuedouble;
    char pending_mime[sizeof(pending[0].file.mime)];
    snprintf(pending_mime,sizeof(pending_mime),"%s",!strncmp(mime,"image/",6)?mime:"application/octet-stream");
    int pending_count=0;
    for(int i=0;i<PENDING_MAX;i++){
        upload *u=&pending[i];
        if(!u->used)continue;
        pending_count++;
        if(!key || strcmp(key->valuestring,u->request_id))continue;
        if(u->file.size!=bytes || strcmp(u->file.name,name) || strcmp(u->file.mime,pending_mime))return 409;
        u->deadline=gw_now_ms()+UPLOAD_TTL_MS;
        *result=uploads_json(&u->file);
        cJSON_AddNumberToObject(*result,"offset",(double)u->offset);
        return 0;
    }
    if(stored_count+pending_count>=FILE_COUNT_MAX || bytes>STORE_MAX-stored_bytes || reserved_bytes>STORE_MAX-stored_bytes-bytes) return 507;
    upload *u=NULL;for(int i=0;i<PENDING_MAX;i++)if(!pending[i].used){u=&pending[i];break;}
    if(!u)return 429;
    unsigned char random[16];if(getrandom(random,sizeof(random),0)!=(ssize_t)sizeof(random))return 503;
    memset(u,0,sizeof(*u));
    for(int i=0;i<16;i++)snprintf(u->file.id+i*2,3,"%02x",random[i]);
    snprintf(u->file.name,sizeof(u->file.name),"%s",name);
    memcpy(u->file.mime,pending_mime,strlen(pending_mime)+1);
    if(key)memcpy(u->request_id,key->valuestring,sizeof(u->request_id));
    u->file.size=bytes;
    char path[48];filename(path,u->file.id,"part");
    int fd=openat(upload_dirfd,path,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    if(fd<0)return 503;
    close(fd);
    u->used=1;u->deadline=gw_now_ms()+UPLOAD_TTL_MS;reserved_bytes+=bytes;
    *result=uploads_json(&u->file);cJSON_AddNumberToObject(*result,"offset",0);return 0;
}
int uploads_chunk(const char *id,size_t offset,const void *bytes,size_t length,cJSON **result)
{
    if(!valid_id(id) || !length || length>GW_FILE_CHUNK)return 400;
    upload *u=find_pending(id);if(!u)return 404;
    if(offset!=u->offset || length>u->file.size-u->offset)return 409;
    char path[48];filename(path,id,"part");
    int fd=openat(upload_dirfd,path,O_WRONLY|O_APPEND|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    struct stat st;
    if(!regular_fd(fd) || fstat(fd,&st) || st.st_size!=(off_t)offset) { if(fd>=0)close(fd);return 503; }
    int ok=!write_all(fd,bytes,length);close(fd);
    if(!ok){uploads_remove(id);return 503;}
    u->offset+=length;u->deadline=gw_now_ms()+UPLOAD_TTL_MS;
    *result=cJSON_CreateObject();cJSON_AddNumberToObject(*result,"offset",(double)u->offset);return 0;
}
int uploads_finish(const char *id,cJSON **result)
{
    if(!valid_id(id))return 400;
    upload *u=find_pending(id);if(!u)return 404;
    if(u->offset!=u->file.size)return 409;
    char part[48],dest[48];filename(part,id,"part");filename(dest,id,"data");
    int fd=openat(upload_dirfd,part,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    struct stat st;
    if(!regular_fd(fd)||fstat(fd,&st)||st.st_size!=(off_t)u->file.size){if(fd>=0)close(fd);return 503;}
    gw_file file=u->file;
    unsigned char head[16]={0};ssize_t n=read(fd,head,sizeof(head));
    int hashed=data_digest(fd,file.sha256);
    if(!hashed && fsync(fd))hashed=503;
    close(fd);if(hashed)return hashed;
    const char *mime=NULL;
    if(n>=8 && !memcmp(head,"\x89PNG\r\n\x1a\n",8))mime="image/png";
    else if(n>=3 && head[0]==255 && head[1]==216 && head[2]==255)mime="image/jpeg";
    else if(n>=6 && (!memcmp(head,"GIF87a",6)||!memcmp(head,"GIF89a",6)))mime="image/gif";
    else if(n>=12 && !memcmp(head,"RIFF",4) && !memcmp(head+8,"WEBP",4))mime="image/webp";
    if(!mime && !strncmp(file.mime,"image/",6))return 415;
    file.image=mime!=NULL;
    snprintf(file.mime,sizeof(file.mime),"%s",mime ? mime : "application/octet-stream");
    snprintf(file.path,sizeof(file.path),"%s/%s.data",base,id);
    snprintf(file.data_id,sizeof(file.data_id),"%s",id);
    int duplicate=duplicate_data(&file);if(duplicate<0)return -duplicate;
    if(duplicate){
        char target[48];data_filename(target,&file);
        if(symlinkat(target,upload_dirfd,dest))return 503;
    }else{
        /* linkat is atomic and cannot overwrite any existing attachment. */
        if(linkat(upload_dirfd,part,upload_dirfd,dest,0))return 503;
        if(unlinkat(upload_dirfd,part,0)){unlinkat(upload_dirfd,dest,0);return 503;}
    }
    int error=save(&file,0);
    if(error){
        char meta[48];filename(meta,id,"json");
        /* A directory sync can fail after the index has already been published. */
        if(fstatat(upload_dirfd,meta,&st,AT_SYMLINK_NOFOLLOW) && errno==ENOENT){
            unlinkat(upload_dirfd,dest,0);
            if(!duplicate){reserved_bytes-=u->file.size;u->used=0;}
            return error;
        }
    }
    if(duplicate)(void)unlinkat(upload_dirfd,part,0);
    else stored_bytes+=u->file.size;
    stored_count++;reserved_bytes-=u->file.size;u->used=0;
    if(error)return error;
    *result=uploads_json(&file);
    if(duplicate)cJSON_AddBoolToObject(*result,"deduplicated",1);
    return 0;
}
int uploads_get(const char *id,gw_file *file)
{ return load(id,file,NULL); }
int uploads_open(const char *id,gw_file *file)
{
    int error=load(id,file,NULL);if(error)return -error;
    char path[48];data_filename(path,file);
    int fd=openat(upload_dirfd,path,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    struct stat st;
    if(!regular_fd(fd) || fstat(fd,&st) || st.st_size!=(off_t)file->size) { if(fd>=0)close(fd);return -404; }
    return fd;
}
int uploads_pin(const char *id)
{ gw_file file;int pinned=0,error=load(id,&file,&pinned);return error ? error : pinned ? 0 : save(&file,1); }
int uploads_from_path(const char *path,gw_file *file)
{
    if(initialize())return 404;
    size_t len=strlen(base);
    if(strncmp(path,base,len) || path[len]!='/' || strlen(path+len+1)!=37 || strcmp(path+len+33,".data"))return 404;
    char id[33];memcpy(id,path+len+1,32);id[32]=0;return load(id,file,NULL);
}
static int remove_file(const char *id,int confirmed_library_delete)
{
    if(!valid_id(id))return 400;
    upload *u=find_pending(id);char path[48];
    if(u){filename(path,id,"part");if(unlinkat(upload_dirfd,path,0)&&errno!=ENOENT)return 503;reserved_bytes-=u->file.size;u->used=0;return 0;}
    gw_file file;int available,error=read_file(id,&file,NULL,&available);if(error)return error;
    cJSON *meta=metadata_read(id);if(!meta)return 503;
    error=results_load();
    if(error){cJSON_Delete(meta);return error;}
    int kept=metadata_protected(meta)||result_entry(id)||
        (!confirmed_library_delete&&(metadata_legacy(meta)||cJSON_IsTrue(cJSON_GetObjectItem(meta,"kept"))));
    cJSON_Delete(meta);
    if(kept)return 409;
    /* A logical upload can share bytes with other IDs. Keep their stable paths. */
    int shared=0;DIR *dir=upload_entries();struct dirent *entry;
    if(!dir)return 503;
    while((entry=next_entry(dir))){
        if(strlen(entry->d_name)!=37||strcmp(entry->d_name+32,".json"))continue;
        char other[33];memcpy(other,entry->d_name,32);other[32]=0;
        if(!valid_id(other)||!strcmp(other,id))continue;
        cJSON *o=metadata_read(other);
        if(!o||strcmp(string(o,"id"),other)){cJSON_Delete(o);shared=1;break;}
        const cJSON *target=cJSON_GetObjectItemCaseSensitive(o,"dataId");
        if(target&&(!cJSON_IsString(target)||!valid_id(target->valuestring)))shared=1;
        else if(!strcmp(target?target->valuestring:other,file.data_id))shared=1;
        cJSON_Delete(o);if(shared)break;
    }
    int scan_error=!shared&&errno;
    if(closedir(dir)||scan_error)return 503;
    /* A crash after removing the index leaves bytes that startup can reconcile. */
    filename(path,id,"json");if(unlinkat(upload_dirfd,path,0)&&errno!=ENOENT)return 503;
    if(stored_count)stored_count--;
    if(fsync(upload_dirfd))return 503;
    if(strcmp(id,file.data_id)){filename(path,id,"data");if(unlinkat(upload_dirfd,path,0)&&errno!=ENOENT)return 503;}
    if(!shared){
        data_filename(path,&file);struct stat st;
        size_t released=!fstatat(upload_dirfd,path,&st,AT_SYMLINK_NOFOLLOW)&&S_ISREG(st.st_mode)?(size_t)st.st_size:0;
        if(unlinkat(upload_dirfd,path,0)&&errno!=ENOENT)return 503;
        if(stored_bytes>=released)stored_bytes-=released;
    }
    return 0;
}
int uploads_remove(const char *id) { return remove_file(id,0); }
void uploads_tick(void)
{
    for(int i=0;i<PENDING_MAX;i++)if(pending[i].used&&pending[i].deadline<=gw_now_ms())uploads_remove(pending[i].file.id);
    static long long next_cleanup;
    if(upload_dirfd>=0&&gw_now_ms()>=next_cleanup){
        next_cleanup=gw_now_ms()+60*60*1000;
        cJSON *req=cJSON_CreateObject(),*out=NULL;
        cJSON_AddStringToObject(req,"action","cleanup");cJSON_AddBoolToObject(req,"confirm",1);
        uploads_library(req,&out);cJSON_Delete(out);cJSON_Delete(req);
    }
}
void uploads_destroy(void)
{
    cJSON_Delete(results_catalog);results_catalog=NULL;
    if(thread_cleanup_entries){closedir(thread_cleanup_entries);thread_cleanup_entries=NULL;}
    for(int i=0;i<PENDING_MAX;i++)if(pending[i].used)uploads_remove(pending[i].file.id);
    if (delete_reserve_fd >= 0) close(delete_reserve_fd);
    delete_reserve_fd = -1;
    delete_scan = 0;
    if(upload_dirfd>=0)close(upload_dirfd);
    upload_dirfd=-1;reserved_bytes=stored_bytes=0;stored_count=0;
}

/* One bounded catalog avoids scanning every attachment on each history load.
 * Only IDs and thread IDs are persisted; metadata is resolved from the immutable
 * upload store. Corrupt catalogs fail closed rather than overwriting history. */
static int results_load(void)
{
    int error=initialize();if(error)return error;
    if(results_catalog)return 0;
    int fd=openat(upload_dirfd,"results.json",O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0) {
        if(errno!=ENOENT)return 503;
        results_catalog=cJSON_CreateArray();return results_catalog ? 0 : 503;
    }
    struct stat st;
    if(!regular_fd(fd) || fstat(fd,&st) || st.st_size<2 || st.st_size>RESULTS_BYTES_MAX){close(fd);return 503;}
    size_t size=(size_t)st.st_size,used=0;
    char *data=malloc(size);if(!data){close(fd);return 503;}
    while(used<size) {
        ssize_t n=read(fd,data+used,size-used);
        if(n<0 && errno==EINTR)continue;
        if(n<=0)break;
        used+=(size_t)n;
    }
    close(fd);
    cJSON *list=used==size ? gw_json_parse(data,size) : NULL;free(data);
    if(!cJSON_IsArray(list) || cJSON_GetArraySize(list)>FILE_COUNT_MAX){cJSON_Delete(list);return 503;}
    const cJSON *item;
    cJSON_ArrayForEach(item,list) if(!valid_id(string(item,"id")) || !delivery_thread_valid(string(item,"threadId"))) {
        cJSON_Delete(list);return 503;
    }
    results_catalog=list;return 0;
}
static const cJSON *result_entry(const char *id)
{
    const cJSON *entry;
    cJSON_ArrayForEach(entry,results_catalog)if(!strcmp(string(entry,"id"),id))return entry;
    return NULL;
}
/* Takes ownership of next, including when staging the new catalog fails. */
static int results_store(cJSON *next)
{
    char *data=cJSON_PrintUnformatted(next);
    if(!data || strlen(data)>RESULTS_BYTES_MAX){free(data);cJSON_Delete(next);return 503;}
    /* A stale temp file after a power loss is safe to unlink in our private dir. */
    unlinkat(upload_dirfd,"results.tmp",0);
    int fd=openat(upload_dirfd,"results.tmp",O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    int ok=fd>=0 && !write_all(fd,data,strlen(data)) && !fsync(fd);free(data);
    if(fd>=0 && close(fd))ok=0;
    if(ok && renameat(upload_dirfd,"results.tmp",upload_dirfd,"results.json"))ok=0;
    if(!ok){unlinkat(upload_dirfd,"results.tmp",0);cJSON_Delete(next);return 503;}
    cJSON_Delete(results_catalog);results_catalog=next;
    return fsync(upload_dirfd)?503:0;
}
static int results_remove_thread(const char *thread)
{
    int error=results_load();if(error)return error;
    const cJSON *entry;
    cJSON_ArrayForEach(entry,results_catalog)if(!strcmp(string(entry,"threadId"),thread))break;
    if(!entry)return 0;
    cJSON *next=cJSON_CreateArray();if(!next)return 503;
    cJSON_ArrayForEach(entry,results_catalog){
        if(!strcmp(string(entry,"threadId"),thread))continue;
        cJSON *copy=cJSON_Duplicate(entry,1);
        if(!copy){cJSON_Delete(next);return 503;}
        cJSON_AddItemToArray(next,copy);
    }
    return results_store(next);
}
/* Only absent metadata proves that a historical result can release its slot. */
static int result_metadata_absent(const cJSON *entry)
{
    char path[48];struct stat st;
    filename(path,string(entry,"id"),"json");
    return fstatat(upload_dirfd,path,&st,AT_SYMLINK_NOFOLLOW)&&errno==ENOENT;
}
int uploads_results(const char *thread,cJSON **result)
{
    if(!delivery_thread_valid(thread))return 400;
    int error=results_load();if(error)return error;
    cJSON *out=cJSON_CreateObject(),*files=cJSON_CreateArray();
    if(!out || !files){cJSON_Delete(out);cJSON_Delete(files);return 503;}
    cJSON_AddItemToObject(out,"files",files);
    cJSON_AddStringToObject(out,"threadId",thread);
    const cJSON *item;int count=0;
    cJSON_ArrayForEach(item,results_catalog) {
        if(strcmp(string(item,"threadId"),thread))continue;
        gw_file file;
        if(!uploads_get(string(item,"id"),&file)){
            if(++count>RESULTS_PER_THREAD){cJSON_Delete(out);return 503;}
            cJSON_AddItemToArray(files,uploads_json(&file));
        }
    }
    *result=out;return 0;
}
int uploads_publish(const char *thread,const cJSON *request,cJSON **result)
{
    const char *id=string(request,"id");
    if(!delivery_thread_valid(thread) || !valid_id(id))return 400;
    int error=results_load();if(error)return error;
    const cJSON *current=result_entry(id);
    if(current&&strcmp(string(current,"threadId"),thread))return 409;
    gw_file file;int fd=uploads_open(id,&file);
    if(fd<0)return -fd;
    error=fsync(fd) ? 503 : 0;close(fd);if(error)return error;
    if(current){
        if(fsync(upload_dirfd))return 503;
    }else{
        cJSON *next=cJSON_CreateArray();if(!next)return 503;
        int count=0,total=0;const cJSON *item;
        cJSON_ArrayForEach(item,results_catalog){
            if(result_metadata_absent(item))continue;
            if(!strcmp(string(item,"threadId"),thread))count++;
            total++;
            cJSON *copy=cJSON_Duplicate(item,1);
            if(!copy){cJSON_Delete(next);return 503;}
            cJSON_AddItemToArray(next,copy);
        }
        if(count>=RESULTS_PER_THREAD||total>=FILE_COUNT_MAX){cJSON_Delete(next);return 507;}
        cJSON *entry=cJSON_CreateObject();
        if(!entry||!cJSON_AddStringToObject(entry,"id",id)||!cJSON_AddStringToObject(entry,"threadId",thread)||
           !cJSON_AddNumberToObject(entry,"publishedAt",(double)time(NULL))){
            cJSON_Delete(entry);cJSON_Delete(next);return 503;
        }
        cJSON_AddItemToArray(next,entry);
        /* One catalog commit provides both visibility and deletion protection. */
        error=results_store(next);if(error)return error;
    }
    *result=uploads_json(&file);cJSON_AddStringToObject(*result,"threadId",thread);return 0;
}
/* The library shares the upload worker and preserves every existing upload ID.
 * Aliases are validated relative links; HTTP opens only the regular data target. */
static int data_digest(int fd,char digest[65])
{
    if(lseek(fd,0,SEEK_SET)<0)return 503;
    EVP_MD_CTX *ctx=EVP_MD_CTX_new();unsigned char bytes[32],buffer[64*1024];unsigned length=0;
    if(!ctx)return 503;
    int ok=EVP_DigestInit_ex(ctx,EVP_sha256(),NULL)==1;size_t total=0;
    while(ok){ssize_t n=read(fd,buffer,sizeof(buffer));if(n<0&&errno==EINTR)continue;
        if(n<0){ok=0;break;}if(!n)break;total+=(size_t)n;
        if(total>GW_FILE_MAX){ok=0;break;}ok=EVP_DigestUpdate(ctx,buffer,(size_t)n)==1;}
    if(ok)ok=EVP_DigestFinal_ex(ctx,bytes,&length)==1&&length==32;
    EVP_MD_CTX_free(ctx);if(!ok)return 503;
    for(unsigned i=0;i<32;i++)snprintf(digest+i*2,3,"%02x",bytes[i]);
    return 0;
}
static int library_ids(char ids[FILE_COUNT_MAX][33])
{
    if(initialize())return -503;
    DIR *dir=upload_entries();if(!dir)return -503;
    struct dirent *entry;int count=0;
    while((entry=next_entry(dir))){
        if(strlen(entry->d_name)!=37||strcmp(entry->d_name+32,".json"))continue;
        char id[33];memcpy(id,entry->d_name,32);id[32]=0;
        if(!valid_id(id))continue;
        if(count==FILE_COUNT_MAX){closedir(dir);return -507;}
        memcpy(ids[count++],id,33);
    }
    int scan_error=errno;
    if(closedir(dir)||scan_error)return -503;
    return count;
}
static int duplicate_data(gw_file *file)
{
    char ids[FILE_COUNT_MAX][33];int count=library_ids(ids);if(count<0)return count;
    char checked[FILE_COUNT_MAX][33];int checked_count=0;
    for(int i=0;i<count;i++){
        gw_file candidate;int pinned=0;
        if(load(ids[i],&candidate,&pinned)||candidate.size!=file->size)continue;
        int needs_hash=!candidate.sha256[0];
        if(!needs_hash&&strcmp(candidate.sha256,file->sha256))continue;
        int seen=0;
        for(int j=0;j<checked_count;j++)if(!strcmp(checked[j],candidate.data_id)){seen=1;break;}
        if(seen)continue;
        char path[48];data_filename(path,&candidate);
        int fd=openat(upload_dirfd,path,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);struct stat st;
        if(!regular_fd(fd)||fstat(fd,&st)||st.st_size!=(off_t)candidate.size){if(fd>=0)close(fd);continue;}
        int error=data_digest(fd,candidate.sha256);close(fd);if(error)continue;
        memcpy(checked[checked_count++],candidate.data_id,sizeof(candidate.data_id));
        if(needs_hash){
            error=save(&candidate,pinned);if(error)return -error;
        }
        if(!strcmp(candidate.sha256,file->sha256)){
            snprintf(file->data_id,sizeof(file->data_id),"%s",candidate.data_id);return 1;
        }
    }
    return 0;
}
static int metadata_legacy(const cJSON *o)
{
    return cJSON_IsTrue(cJSON_GetObjectItem(o,"legacyProtected"))||
        (cJSON_IsTrue(cJSON_GetObjectItem(o,"pinned"))&&!cJSON_GetArraySize(cJSON_GetObjectItem(o,"references")));
}
static int reference_blocking(const cJSON *ref)
{
    return strcmp(string(ref,"kind"),"task")||!task_in_use||task_in_use(string(ref,"owner"));
}
static int metadata_protected(const cJSON *o)
{
    const cJSON *ref;cJSON_ArrayForEach(ref,cJSON_GetObjectItem(o,"references")){
        /* Old versions stored a second pin here, including on failed publishes. */
        if(results_catalog&&!strcmp(string(ref,"kind"),"result"))continue;
        if(reference_blocking(ref))return 1;
    }
    return 0;
}
static int add_reference(const char *id,const char *kind,const char *owner,const char *title,int *added)
{
    if(added)*added=0;
    if((strcmp(kind,"thread")&&strcmp(kind,"task"))||!owner||!*owner||strlen(owner)>80)return 400;
    gw_file file;int error=load(id,&file,NULL);if(error)return error;
    cJSON *o=metadata_read(id);if(!o)return 503;
    int legacy=metadata_legacy(o);cJSON *refs=cJSON_GetObjectItem(o,"references");
    if(refs&&!cJSON_IsArray(refs)){cJSON_Delete(o);return 503;}
    if(!refs){refs=cJSON_CreateArray();cJSON_AddItemToObject(o,"references",refs);}
    cJSON *ref;int exists=0;
    cJSON_ArrayForEach(ref,refs)if(!strcmp(string(ref,"kind"),kind)&&!strcmp(string(ref,"owner"),owner)){exists=1;break;}
    if(!exists){
        if(cJSON_GetArraySize(refs)>=LIB_REFS_MAX){cJSON_Delete(o);return 507;}
        ref=cJSON_CreateObject();cJSON_AddStringToObject(ref,"kind",kind);cJSON_AddStringToObject(ref,"owner",owner);
        const char *source=title&&*title?title:owner;size_t length=strlen(source);if(length>240)length=240;
        while(length&&(source[length]&0xc0)==0x80)length--;
        char label[241];memcpy(label,source,length);label[length]=0;
        cJSON_AddStringToObject(ref,"title",label);cJSON_AddItemToArray(refs,ref);
    }
    replace(o,"pinned",cJSON_CreateBool(1));
    if(legacy)replace(o,"legacyProtected",cJSON_CreateBool(1));
    replace(o,"lastUsedAt",cJSON_CreateNumber((double)time(NULL)));
    if(added)*added=!exists;
    error=metadata_write(id,o);cJSON_Delete(o);
    return error;
}

int uploads_reference(const char *id,const char *kind,const char *owner,const char *title)
{
    return add_reference(id,kind,owner,title,NULL);
}

int uploads_add_thread_reference(const char *id,const char *thread,int *added)
{
    return add_reference(id,"thread",thread,thread,added);
}

static int release_references(const char *id,cJSON *meta,const char *kind,const char *owner,int include_results)
{
    cJSON *refs=cJSON_GetObjectItem(meta,"references");
    int changed=0,legacy=metadata_legacy(meta);
    for(int n=cJSON_GetArraySize(refs)-1;n>=0;n--){
        const cJSON *ref=cJSON_GetArrayItem(refs,n);
        const char *ref_kind=string(ref,"kind");
        if((!strcmp(ref_kind,kind)||(include_results&&!strcmp(ref_kind,"result")))&&
           !strcmp(string(ref,"owner"),owner)){
            cJSON_DeleteItemFromArray(refs,n);
            changed=1;
        }
    }
    if(include_results){
        const cJSON *published=result_entry(id);
        double published_at=number(published,"publishedAt");
        if(published&&!strcmp(string(published,"threadId"),owner)&&published_at>number(meta,"lastUsedAt")){
            replace(meta,"lastUsedAt",cJSON_CreateNumber(published_at));changed=1;
        }
    }
    if(!changed)return 0;
    replace(meta,"pinned",cJSON_CreateBool(legacy||cJSON_GetArraySize(refs)>0));
    if(legacy)replace(meta,"legacyProtected",cJSON_CreateBool(1));
    return metadata_write(id,meta);
}

int uploads_remove_thread_reference(const char *id,const char *thread)
{
    cJSON *meta=metadata_read(id);
    if(!meta)return 503;
    int error=release_references(id,meta,"thread",thread,0);
    cJSON_Delete(meta);
    return error;
}

int uploads_release_owner(const char *kind,const char *owner)
{
    char ids[FILE_COUNT_MAX][33];int count=library_ids(ids);if(count<0)return -count;
    int thread=!strcmp(kind,"thread"),unreadable=0;
    int catalog_error=thread?results_load():0;
    for(int i=0;i<count;i++){
        cJSON *o=metadata_read(ids[i]);if(!o){unreadable=1;continue;}
        int error=release_references(ids[i],o,kind,owner,thread);
        cJSON_Delete(o);
        if(error)return error;
    }
    if(!thread)return 0;
    return unreadable||catalog_error?503:results_remove_thread(owner);
}
void uploads_thread_cleanup_related(int (*release)(const char *))
{
    thread_cleanup_related=release;
}
/* Encode the whole ID, including older connector IDs, without treating it as
 * a path. The empty file is a durable deletion receipt. */
static int thread_delete_name(const char *thread,char name[THREAD_DELETE_NAME_MAX])
{
    static const char hex[]="0123456789abcdef";
    size_t size=strlen(thread),prefix=sizeof(THREAD_DELETE_PREFIX)-1;
    if(!size||size>=80)return 400;
    memcpy(name,THREAD_DELETE_PREFIX,prefix);
    for(size_t i=0;i<size;i++){
        unsigned char byte=(unsigned char)thread[i];
        name[prefix+2*i]=hex[byte>>4];
        name[prefix+2*i+1]=hex[byte&15];
    }
    name[prefix+2*size]=0;
    return 0;
}
static int thread_delete_id(const char *name,char thread[80])
{
    static const char hex[]="0123456789abcdef";
    size_t prefix=sizeof(THREAD_DELETE_PREFIX)-1;
    if(strncmp(name,THREAD_DELETE_PREFIX,prefix))return 0;
    name+=prefix;size_t size=strlen(name);
    if(!size||size%2||size>=160)return 0;
    for(size_t i=0;i<size;i+=2){
        const char *hi=strchr(hex,name[i]),*lo=strchr(hex,name[i+1]);
        if(!hi||!lo||(hi==hex&&lo==hex))return 0;
        thread[i/2]=(char)((hi-hex)*16+(lo-hex));
    }
    thread[size/2]=0;
    return 1;
}
static int reserve_open(void)
{
    if (delete_reserve_fd >= 0) return 0;
    if (initialize()) return 503;
    int fd = openat(upload_dirfd, THREAD_DELETE_RESERVE,
                    O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (fd < 0) return 503;
    struct stat st;
    int ok = regular_fd(fd) && !fstat(fd, &st) && st.st_uid == geteuid() && !(st.st_mode & 0077);
    if (ok && !st.st_size) {
        /* Write the blocks now so recording a deletion does not allocate blocks or an inode later. */
        memset(delete_receipts, 0, sizeof(delete_receipts));
        ok = !write_all(fd, delete_receipts, sizeof(delete_receipts));
        if (!ok && ftruncate(fd, 0)) gw_log("无法重置会话删除预留记录: %s", strerror(errno));
    } else if (ok && st.st_size == (off_t)sizeof(delete_receipts)) {
        ssize_t got;
        do { got = pread(fd, delete_receipts, sizeof(delete_receipts), 0); } while (got < 0 && errno == EINTR);
        ok = got == (ssize_t)sizeof(delete_receipts);
    } else ok = 0;
    if (!ok || fdatasync(fd) || fsync(upload_dirfd)) { close(fd); return 503; }
    delete_reserve_fd = fd;
    return 0;
}
static uint32_t receipt_checksum(const thread_delete_receipt *receipt)
{
    return (uint32_t)crc32(0, (const unsigned char *)receipt->thread, sizeof(receipt->thread));
}
static int receipt_valid(const thread_delete_receipt *receipt)
{
    return receipt->thread[0] && !receipt->thread[sizeof(receipt->thread) - 1] &&
           receipt->checksum == receipt_checksum(receipt);
}
static int receipt_empty(const thread_delete_receipt *receipt)
{
    static const thread_delete_receipt empty;
    return !memcmp(receipt, &empty, sizeof(empty));
}
static int receipt_find(const char *thread)
{
    if (delete_reserve_fd < 0) return -1;
    for (int i = 0; i < THREAD_DELETE_SLOTS; i++)
        if (receipt_valid(&delete_receipts[i]) && !strcmp(delete_receipts[i].thread, thread)) return i;
    return -1;
}
static int receipt_free(void)
{
    for (int i = 0; i < THREAD_DELETE_SLOTS; i++)
        if (receipt_empty(&delete_receipts[i])) return i;
    return -1;
}
static int receipt_write(int slot, const thread_delete_receipt *receipt)
{
    ssize_t written;
    do {
        written = pwrite(delete_reserve_fd, receipt, sizeof(*receipt), (off_t)slot * sizeof(*receipt));
    } while (written < 0 && errno == EINTR);
    if (written != (ssize_t)sizeof(*receipt) || fdatasync(delete_reserve_fd)) return 503;
    delete_receipts[slot] = *receipt;
    return 0;
}
int uploads_prepare_thread_delete(void)
{
    if (reserve_open()) return 503;
    int slot = receipt_free();
    static const thread_delete_receipt empty;
    return slot < 0 ? 503 : receipt_write(slot, &empty);
}
static int record_reserved_delete(const char *thread)
{
    if (reserve_open()) return 503;
    if (receipt_find(thread) >= 0) return 0;
    int slot = receipt_free();
    if (slot < 0) return 503;
    thread_delete_receipt receipt = {0};
    snprintf(receipt.thread, sizeof(receipt.thread), "%s", thread);
    receipt.checksum = receipt_checksum(&receipt);
    return receipt_write(slot, &receipt);
}
int uploads_record_thread_delete(const char *thread)
{
    char name[THREAD_DELETE_NAME_MAX];int error=thread_delete_name(thread,name);
    if(error)return error;
    error=initialize();if(error)return error;
    if (receipt_find(thread) >= 0) return 0;
    int fd=openat(upload_dirfd,name,O_WRONLY|O_CREAT|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC,0600);
    if (fd >= 0) {
        struct stat st;
        int ok=!fstat(fd,&st)&&S_ISREG(st.st_mode)&&st.st_nlink==1&&!st.st_size&&!fsync(fd);
        if(close(fd))ok=0;
        if (ok && !fsync(upload_dirfd)) return 0;
    }
    return record_reserved_delete(thread);
}
static int cleanup_deleted_thread(const char *thread)
{
    int error=uploads_release_owner("thread",thread);
    if(!error&&thread_cleanup_related)error=thread_cleanup_related(thread);
    if(error)return error;
    /* Flush cleanup before removing its receipt. A crash can replay it. */
    return fsync(upload_dirfd) ? 503 : 0;
}
static int finish_reserved_delete(int slot)
{
    int error = cleanup_deleted_thread(delete_receipts[slot].thread);
    if (error) return error;
    static const thread_delete_receipt empty;
    error = receipt_write(slot, &empty);
    if (!error) httpd_broadcast("library_changed", "{}");
    return error;
}
static int finish_thread_delete(const char *thread,const char *name)
{
    int error = cleanup_deleted_thread(thread);
    if (error) return error;
    if(unlinkat(upload_dirfd,name,0)&&errno!=ENOENT)return 503;
    httpd_broadcast("library_changed","{}");
    return fsync(upload_dirfd)?503:0;
}
int uploads_release_thread(const char *thread)
{
    int error=uploads_record_thread_delete(thread);if(error)return error;
    int slot = receipt_find(thread);
    if (slot >= 0) return finish_reserved_delete(slot);
    char name[THREAD_DELETE_NAME_MAX];thread_delete_name(thread,name);
    return finish_thread_delete(thread,name);
}
void uploads_retry_thread_cleanup(void)
{
    if(initialize())return;
    if (!reserve_open()) {
        for (int scanned = 0, attempted = 0; scanned < THREAD_DELETE_SLOTS && attempted < 4; scanned++) {
            unsigned slot = delete_scan++ % THREAD_DELETE_SLOTS;
            if (receipt_valid(&delete_receipts[slot])) {
                (void)finish_reserved_delete((int)slot);
                attempted++;
            }
        }
    }
    if(!thread_cleanup_entries)thread_cleanup_entries=upload_entries();
    if(!thread_cleanup_entries)return;
    for(int processed=0;processed<8;){
        struct dirent *entry=next_entry(thread_cleanup_entries);
        if(!entry){closedir(thread_cleanup_entries);thread_cleanup_entries=NULL;return;}
        char thread[80];struct stat st;
        if(!thread_delete_id(entry->d_name,thread))continue;
        if(fstatat(upload_dirfd,entry->d_name,&st,AT_SYMLINK_NOFOLLOW)||
           !S_ISREG(st.st_mode)||st.st_size||st.st_nlink!=1)continue;
        finish_thread_delete(thread,entry->d_name);processed++;
    }
}
static double number(const cJSON *o,const char *key)
{ const cJSON *v=cJSON_GetObjectItem(o,key);return cJSON_IsNumber(v)?v->valuedouble:0; }
static int library_order(const void *left,const void *right)
{
    const cJSON *a=*(const cJSON *const *)left,*b=*(const cJSON *const *)right;
    double delta=number(b,"newestAt")-number(a,"newestAt");
    return delta>0?1:delta<0?-1:strcmp(string(a,"id"),string(b,"id"));
}
static void library_add_reference(cJSON *refs,const cJSON *ref)
{
    const cJSON *item;
    cJSON_ArrayForEach(item,refs)if(!strcmp(string(item,"kind"),string(ref,"kind"))&&
        !strcmp(string(item,"owner"),string(ref,"owner")))return;
    if(cJSON_GetArraySize(refs)>=LIB_REFS_MAX)return;
    cJSON *copy=cJSON_Duplicate(ref,1);
    replace(copy,"blocking",cJSON_CreateBool(reference_blocking(ref)));
    cJSON_AddItemToArray(refs,copy);
}
static cJSON *library_rows(int *invalid,int *unavailable)
{
    char ids[FILE_COUNT_MAX][33];int count=library_ids(ids);if(count<0)return NULL;
    if(results_load())(*invalid)++;
    cJSON *rows=cJSON_CreateArray();if(!rows)return NULL;
    for(int i=0;i<count;i++){
        gw_file file;int available;
        if(read_file(ids[i],&file,NULL,&available)){(*invalid)++;continue;}
        if(!available)(*unavailable)++;
        cJSON *meta=metadata_read(file.id);if(!meta){(*invalid)++;continue;}
        if(!cJSON_IsNumber(cJSON_GetObjectItem(meta,"createdAt"))){
            char path[48];struct stat st;filename(path,file.id,"json");
            double created=!fstatat(upload_dirfd,path,&st,AT_SYMLINK_NOFOLLOW)?(double)st.st_mtime:0;
            replace(meta,"createdAt",cJSON_CreateNumber(created));
            /* Existing files predate retention choices and must stay preserved. */
            replace(meta,"kept",cJSON_CreateBool(1));
            if(metadata_write(file.id,meta)){cJSON_Delete(meta);cJSON_Delete(rows);return NULL;}
        }
        cJSON *row=NULL,*item;
        cJSON_ArrayForEach(item,rows)if(!strcmp(string(item,"dataId"),file.data_id)){row=item;break;}
        if(!row){
            row=uploads_json(&file);cJSON_AddStringToObject(row,"dataId",file.data_id);
            cJSON_AddBoolToObject(row,"available",available);
            cJSON_AddItemToObject(row,"aliases",cJSON_CreateArray());cJSON_AddItemToObject(row,"references",cJSON_CreateArray());
            cJSON_AddItemToObject(row,"names",cJSON_CreateArray());cJSON_AddItemToArray(rows,row);
        }
        cJSON_AddItemToArray(cJSON_GetObjectItem(row,"aliases"),cJSON_CreateString(file.id));
        cJSON_AddItemToArray(cJSON_GetObjectItem(row,"names"),cJSON_CreateString(file.name));
        int row_available=cJSON_IsTrue(cJSON_GetObjectItem(row,"available"));
        if((available && !row_available) || (available==row_available && !strcmp(file.id,file.data_id))){
            replace(row,"id",cJSON_CreateString(file.id));replace(row,"name",cJSON_CreateString(file.name));
            replace(row,"available",cJSON_CreateBool(available));
        }
        const cJSON *published=result_entry(file.id);
        double created=number(meta,"createdAt"),used=number(meta,"lastUsedAt"),published_at=number(published,"publishedAt");
        if(published_at>used)used=published_at;
        if(!number(row,"createdAt")||created<number(row,"createdAt"))replace(row,"createdAt",cJSON_CreateNumber(created));
        if(created>number(row,"newestAt"))replace(row,"newestAt",cJSON_CreateNumber(created));
        if(used>number(row,"lastUsedAt"))replace(row,"lastUsedAt",cJSON_CreateNumber(used));
        if(cJSON_IsTrue(cJSON_GetObjectItem(meta,"kept")))replace(row,"kept",cJSON_CreateBool(1));
        if(metadata_protected(meta)||published)replace(row,"protected",cJSON_CreateBool(1));
        if(metadata_legacy(meta)){
            replace(row,"legacyProtected",cJSON_CreateBool(1)); /* Compatibility: informational, not a delete lock. */
            replace(row,"legacyUsageUnknown",cJSON_CreateBool(1));
        }
        cJSON *refs=cJSON_GetObjectItem(row,"references"),*ref;
        cJSON_ArrayForEach(ref,cJSON_GetObjectItem(meta,"references")){
            if(results_catalog&&!strcmp(string(ref,"kind"),"result"))continue;
            library_add_reference(refs,ref);
        }
        if(published){
            ref=cJSON_CreateObject();
            cJSON_AddStringToObject(ref,"kind","result");
            cJSON_AddStringToObject(ref,"owner",string(published,"threadId"));
            cJSON_AddStringToObject(ref,"title","生成文件");
            library_add_reference(refs,ref);cJSON_Delete(ref);
        }
        replace(row,"referenceCount",cJSON_CreateNumber(cJSON_GetArraySize(refs)));
        replace(row,"copies",cJSON_CreateNumber(cJSON_GetArraySize(cJSON_GetObjectItem(row,"aliases"))));
        cJSON_Delete(meta);
    }
    cJSON *ordered[FILE_COUNT_MAX];int length=cJSON_GetArraySize(rows);
    for(int i=0;i<length;i++)ordered[i]=cJSON_DetachItemFromArray(rows,0);
    qsort(ordered,(size_t)length,sizeof(*ordered),library_order);
    for(int i=0;i<length;i++)cJSON_AddItemToArray(rows,ordered[i]);
    return rows;
}
static cJSON *library_storage(const cJSON *rows,int invalid,int unavailable)
{
    cJSON *o=cJSON_CreateObject();size_t logical=0,reclaimable=0,expired=0;double now=(double)time(NULL);
    const cJSON *row;cJSON_ArrayForEach(row,rows){
        if(!cJSON_IsTrue(cJSON_GetObjectItem(row,"available")))continue;
        size_t size=(size_t)number(row,"size");logical+=size*(size_t)cJSON_GetArraySize(cJSON_GetObjectItem(row,"aliases"));
        if(!cJSON_IsTrue(cJSON_GetObjectItem(row,"protected"))&&!cJSON_IsTrue(cJSON_GetObjectItem(row,"kept"))){
            double latest=number(row,"newestAt")>number(row,"lastUsedAt")?number(row,"newestAt"):number(row,"lastUsedAt");
            reclaimable+=size;
            if(!cJSON_IsTrue(cJSON_GetObjectItem(row,"legacyUsageUnknown"))&&
               !cJSON_GetArraySize(cJSON_GetObjectItem(row,"references"))&&latest>0&&now-latest>=LIB_TEMP_TTL)expired+=size;
        }
    }
    cJSON_AddNumberToObject(o,"usedBytes",(double)stored_bytes);cJSON_AddNumberToObject(o,"logicalBytes",(double)logical);
    cJSON_AddNumberToObject(o,"deduplicatedBytes",(double)(logical>stored_bytes?logical-stored_bytes:0));
    cJSON_AddNumberToObject(o,"quotaBytes",STORE_MAX);cJSON_AddNumberToObject(o,"pendingBytes",(double)reserved_bytes);
    cJSON_AddNumberToObject(o,"unusedBytes",(double)reclaimable);cJSON_AddNumberToObject(o,"expiredBytes",invalid?0:(double)expired);
    cJSON_AddBoolToObject(o,"cleanupBlocked",invalid>0);
    cJSON_AddNumberToObject(o,"fileCount",cJSON_GetArraySize(rows));cJSON_AddNumberToObject(o,"invalidFiles",invalid+unavailable);
    cJSON_AddNumberToObject(o,"unavailableFiles",unavailable);
    cJSON_AddNumberToObject(o,"temporaryDays",7);
    struct statvfs fs;if(!fstatvfs(upload_dirfd,&fs)){
        cJSON_AddNumberToObject(o,"deviceTotalBytes",(double)fs.f_blocks*(double)fs.f_frsize);
        cJSON_AddNumberToObject(o,"deviceFreeBytes",(double)fs.f_bavail*(double)fs.f_frsize);
    }
    return o;
}
static int library_error(cJSON **out,int code,const char *message)
{ *out=cJSON_CreateObject();cJSON_AddStringToObject(*out,"error",message);return code; }
int uploads_library(const cJSON *req,cJSON **out)
{
    int invalid=0,unavailable=0;
    cJSON *rows=library_rows(&invalid,&unavailable);
    if(!rows)return library_error(out,503,"资料索引暂时不可用，已有文件已保留");
    const char *action=string(req,"action"),*id=string(req,"id");cJSON *selected=NULL,*row;
    cJSON_ArrayForEach(row,rows){const cJSON *alias;cJSON_ArrayForEach(alias,cJSON_GetObjectItem(row,"aliases"))
        if(cJSON_IsString(alias)&&!strcmp(alias->valuestring,id)){selected=row;break;}}
    int error=0;
    if(!strcmp(action,"keep")||!strcmp(action,"delete")||!strcmp(action,"touch")){
        if(!selected){cJSON_Delete(rows);return library_error(out,404,"资料不存在");}
        if(!strcmp(action,"delete")){
            const char *reason=!cJSON_IsTrue(cJSON_GetObjectItem(req,"confirm"))?"请确认删除资料":
                invalid?"资料关联记录不完整，请刷新后重试":
                cJSON_IsTrue(cJSON_GetObjectItem(selected,"protected"))?
                    "资料仍有未完成的任务或会话引用，暂不能删除":NULL;
            if(reason){cJSON_Delete(rows);return library_error(out,409,reason);}
        }
        if(strcmp(action,"delete")){
            gw_file file;
            if(load(id,&file,NULL)){cJSON_Delete(rows);return library_error(out,404,"资料原件缺失或已损坏");}
        }
        if(!strcmp(action,"keep")&&!cJSON_IsBool(cJSON_GetObjectItem(req,"kept"))){cJSON_Delete(rows);return library_error(out,400,"请选择是否保留资料");}
        const cJSON *alias;cJSON_ArrayForEach(alias,cJSON_GetObjectItem(selected,"aliases")){
            if(!strcmp(action,"delete")){
                error=remove_file(alias->valuestring,1);if(error)break;
                continue;
            }
            cJSON *meta=metadata_read(alias->valuestring);if(!meta){error=503;break;}
            if(!strcmp(action,"touch"))replace(meta,"lastUsedAt",cJSON_CreateNumber((double)time(NULL)));
            else replace(meta,"kept",cJSON_CreateBool(!strcmp(action,"keep")&&cJSON_IsTrue(cJSON_GetObjectItem(req,"kept"))));
            error=metadata_write(alias->valuestring,meta);cJSON_Delete(meta);if(error)break;
        }
        cJSON_Delete(rows);if(error)return library_error(out,error,"资料更新未完成，请刷新后重试");
        *out=cJSON_CreateObject();cJSON_AddBoolToObject(*out,"ok",1);httpd_broadcast("library_changed","{}");return 0;
    }
    if(!strcmp(action,"cleanup")){
        if(!cJSON_IsTrue(cJSON_GetObjectItem(req,"confirm"))){cJSON_Delete(rows);return library_error(out,400,"请确认清理过期的临时资料");}
        size_t before=stored_bytes;int removed=0;
        if(!invalid)cJSON_ArrayForEach(row,rows){
            if(removed>=32)break;
            double latest=number(row,"newestAt")>number(row,"lastUsedAt")?number(row,"newestAt"):number(row,"lastUsedAt");
            if(!cJSON_IsTrue(cJSON_GetObjectItem(row,"available"))||
               cJSON_IsTrue(cJSON_GetObjectItem(row,"protected"))||cJSON_IsTrue(cJSON_GetObjectItem(row,"kept"))||
               cJSON_IsTrue(cJSON_GetObjectItem(row,"legacyUsageUnknown"))||
               cJSON_GetArraySize(cJSON_GetObjectItem(row,"references"))||
               latest<=0||(double)time(NULL)-latest<LIB_TEMP_TTL)continue;
            const cJSON *alias;cJSON_ArrayForEach(alias,cJSON_GetObjectItem(row,"aliases")){
                error=uploads_remove(alias->valuestring);if(error)break;}
            if(error)break;
            removed++;
        }
        cJSON_Delete(rows);if(error)return library_error(out,error,"部分临时资料未能清理，请刷新后重试");
        *out=cJSON_CreateObject();cJSON_AddNumberToObject(*out,"removed",removed);
        cJSON_AddNumberToObject(*out,"releasedBytes",(double)(before-stored_bytes));
        cJSON_AddBoolToObject(*out,"blocked",invalid>0);httpd_broadcast("library_changed","{}");return 0;
    }
    if(!strcmp(action,"detail")){
        if(!selected){cJSON_Delete(rows);return library_error(out,404,"资料不存在");}
        *out=cJSON_Duplicate(selected,1);cJSON_DeleteItemFromObjectCaseSensitive(*out,"dataId");
        cJSON_Delete(rows);return 0;
    }
    if(*action&&strcmp(action,"list")){cJSON_Delete(rows);return library_error(out,400,"未知资料操作");}
    const char *search=string(req,"searchTerm"),*cursor=string(req,"cursor");
    if(strlen(search)>240||strlen(cursor)>8||strspn(cursor,"0123456789")!=strlen(cursor)){
        cJSON_Delete(rows);return library_error(out,400,"资料查询参数无效");}
    size_t start=*cursor?(size_t)strtoul(cursor,NULL,10):0,index=0;int returned=0,more=0;
    *out=cJSON_CreateObject();cJSON *files=cJSON_CreateArray();cJSON_AddItemToObject(*out,"files",files);
    cJSON_AddItemToObject(*out,"storage",library_storage(rows,invalid,unavailable));
    cJSON_ArrayForEach(row,rows){
        int match=!*search;const cJSON *name;
        cJSON_ArrayForEach(name,cJSON_GetObjectItem(row,"names"))if(cJSON_IsString(name)&&strcasestr(name->valuestring,search))match=1;
        if(!match)continue;
        if(index++<start)continue;
        if(returned==50){more=1;break;}
        cJSON *file=cJSON_Duplicate(row,1);cJSON_DeleteItemFromObjectCaseSensitive(file,"dataId");
        cJSON_DeleteItemFromObjectCaseSensitive(file,"aliases");cJSON_DeleteItemFromObjectCaseSensitive(file,"names");
        cJSON_DeleteItemFromObjectCaseSensitive(file,"references");cJSON_AddItemToArray(files,file);returned++;
    }
    if(more){char next[24];snprintf(next,sizeof(next),"%zu",start+(size_t)returned);cJSON_AddStringToObject(*out,"nextCursor",next);}
    else cJSON_AddNullToObject(*out,"nextCursor");
    cJSON_Delete(rows);return 0;
}
int uploads_import_material(const char *path,const char *name,const char *mime,gw_file *file)
{
    int fd=open(path,O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);struct stat st;
    if(!regular_fd(fd)||fstat(fd,&st)||st.st_size<1||st.st_size>GW_FILE_MAX){if(fd>=0)close(fd);return 404;}
    cJSON *req=cJSON_CreateObject(),*result=NULL;cJSON_AddStringToObject(req,"name",name);
    cJSON_AddStringToObject(req,"mime",mime);cJSON_AddNumberToObject(req,"size",(double)st.st_size);
    int error=uploads_create(req,&result);cJSON_Delete(req);if(error){close(fd);cJSON_Delete(result);return error;}
    char id[33];snprintf(id,sizeof(id),"%s",string(result,"id"));cJSON_Delete(result);result=NULL;
    unsigned char buffer[GW_FILE_CHUNK];size_t offset=0;
    while(!error){ssize_t n=read(fd,buffer,sizeof(buffer));if(n<0&&errno==EINTR)continue;
        if(n<0){error=503;break;}if(!n)break;
        error=uploads_chunk(id,offset,buffer,(size_t)n,&result);cJSON_Delete(result);result=NULL;offset+=(size_t)n;}
    close(fd);if(!error)error=uploads_finish(id,&result);cJSON_Delete(result);
    if(error){uploads_remove(id);return error;}return uploads_get(id,file);
}
const char *uploads_error(int status)
{
    switch(status){
    case 400:return "附件参数无效：每个文件需为 1 字节至 10MB，文件名不含路径或控制字符";
    case 404:return "附件不存在或上传已过期，请重新添加";
    case 409:return "附件进度不一致、尚未传完，或已经用于消息";
    case 415:return "图片格式不支持或内容不匹配，请使用 PNG、JPEG、GIF 或 WebP";
    case 429:return "同时上传的文件过多，请稍后重试";
    case 507:return "附件存储或文件数量已达上限，请在资料库清理后重试";
    default:return "附件存储暂不可用，请稍后重试";
    }
}
