#include "plugin_runtime.h"
#include "plugin_vm.h"
#include "dialin.h"
#include <signal.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <dirent.h>
/* Isolated JSON-lines harness. No model, production config, or real hardware. */
void httpd_broadcast(const char *event,const char *json){(void)event;(void)json;}
int main(void)
{
    signal(SIGPIPE,SIG_IGN);
    if(plugin_runtime_start())return 1;
    char *line=NULL;size_t cap=0;
    int held[512],held_count=0;struct rlimit saved_limit={0};
    while(getline(&line,&cap,stdin)>0) {
        cJSON *req=cJSON_Parse(line),*result=NULL;
        const cJSON *a=cJSON_GetObjectItem(req,"action"),*file=cJSON_GetObjectItem(req,"module");
        int status=400;unsigned char *bytes=NULL;size_t size=0;
        if(cJSON_IsString(file)) {
            FILE *f=fopen(file->valuestring,"rb");
            if(f){bytes=malloc(PLUGIN_MODULE_MAX);size=fread(bytes,1,PLUGIN_MODULE_MAX,f);fclose(f);}
        }
        if(cJSON_IsString(a)) {
            if(!strcmp(a->valuestring,"resources")) {
                result=cJSON_CreateObject();const char *paths[]={"/proc/self/task","/proc/self/fd"},*names[]={"threads","fds"};
                cJSON_AddNumberToObject(result,"instanceLimit",plugin_instance_limit());
                struct rlimit limit;if(!getrlimit(RLIMIT_NOFILE,&limit))cJSON_AddNumberToObject(result,"fdSoftLimit",(double)limit.rlim_cur);
                for(unsigned k=0;k<2;k++) { DIR *dir=opendir(paths[k]);unsigned count=0;struct dirent *entry;
                    if(dir) { while((entry=readdir(dir))) if(entry->d_name[0]!='.') count++;closedir(dir); }
                    cJSON_AddNumberToObject(result,names[k],count);
                }
                struct rusage usage;if(!getrusage(RUSAGE_SELF,&usage)) cJSON_AddNumberToObject(result,"maxRssKiB",usage.ru_maxrss);
                status=0;
            } else if(!strcmp(a->valuestring,"hold_fds")) {
                struct rlimit limit;
                if(!held_count&&!getrlimit(RLIMIT_NOFILE,&saved_limit)) {
                    limit=saved_limit;if(limit.rlim_cur>256)limit.rlim_cur=256;
                    if(!setrlimit(RLIMIT_NOFILE,&limit)) {
                        while(held_count<512) { int fd=open("/dev/null",O_RDONLY|O_CLOEXEC);if(fd<0)break;held[held_count++]=fd; }
                        result=cJSON_CreateObject();cJSON_AddNumberToObject(result,"held",held_count);status=0;
                    }
                }
            } else if(!strcmp(a->valuestring,"release_fds")) {
                while(held_count)close(held[--held_count]);
                if(saved_limit.rlim_cur)setrlimit(RLIMIT_NOFILE,&saved_limit);
                result=cJSON_CreateObject();status=0;
            } else if(!strcmp(a->valuestring,"snapshot")){result=plugin_runtime_snapshot();status=0;}
            else if(!strcmp(a->valuestring,"dialin_status")){result=dialin_status(0);status=0;}
            else status=plugin_runtime_request(a->valuestring,req,bytes,size,&result);
        }
        cJSON *out=cJSON_CreateObject();cJSON_AddNumberToObject(out,"status",status);
        cJSON_AddItemToObject(out,"result",result?result:cJSON_CreateNull());
        char *json=cJSON_PrintUnformatted(out);puts(json);fflush(stdout);
        free(bytes);free(json);cJSON_Delete(out);cJSON_Delete(req);
    }
    while(held_count)close(held[--held_count]);
    if(saved_limit.rlim_cur)setrlimit(RLIMIT_NOFILE,&saved_limit);
    free(line);plugin_runtime_stop();return 0;
}
