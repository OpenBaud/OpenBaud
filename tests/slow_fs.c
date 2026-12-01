/* Test-only fault injection, never linked into the released binary. */
#define _GNU_SOURCE
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
static ssize_t (*original_write)(int,const void *,size_t);
static ssize_t (*original_pread)(int,void *,size_t,off_t);
static struct dirent *(*original_readdir)(DIR *);
static int (*original_fsync)(int);
static int (*original_rename)(const char *,const char *);
static pthread_once_t once=PTHREAD_ONCE_INIT;
static atomic_int delayed;
static _Thread_local int fail_next_sync;
static void resolve(void)
{
    original_write=dlsym(RTLD_NEXT,"write");original_pread=dlsym(RTLD_NEXT,"pread");
    original_readdir=dlsym(RTLD_NEXT,"readdir");
    original_fsync=dlsym(RTLD_NEXT,"fsync");
    original_rename=dlsym(RTLD_NEXT,"rename");
}
static void stall(int fd,const char *kind)
{
    const char *directory=getenv("GW_UPLOAD_DIR"), *mode=getenv("GW_SLOW_KIND"), *marker=getenv("GW_SLOW_MARKER");
    if(!directory||!mode||!marker||strcmp(mode,kind)||atomic_load(&delayed))return;
    char link[64],path[1024];
    /* Avoid stdio and avoid intercepting unrelated process descriptors. */
    snprintf(link,sizeof(link),"/proc/self/fd/%d",fd);
    ssize_t n=readlink(link,path,sizeof(path)-1);
    if(n<0)return;
    path[n]=0;size_t length=strlen(directory);
    if(strncmp(path,directory,length)||path[length]!='/')return;
    const char *suffix=strrchr(path+length+1,'.');
    if(!suffix||strcmp(suffix,!strcmp(kind,"write")?".part":".data"))return;
    int expected=0;
    if(!atomic_compare_exchange_strong(&delayed,&expected,1))return;
    int mark=open(marker,O_WRONLY|O_CREAT|O_CLOEXEC,0600);if(mark>=0)close(mark);
    struct timespec time={.tv_sec=2};
    while(nanosleep(&time,&time)){}
}
ssize_t write(int fd,const void *data,size_t length)
{ pthread_once(&once,resolve);stall(fd,"write");return original_write(fd,data,length); }
ssize_t pread(int fd,void *data,size_t length,off_t offset)
{ pthread_once(&once,resolve);stall(fd,"read");return original_pread(fd,data,length,offset); }

struct dirent *readdir(DIR *dir)
{
    int saved=errno;
    pthread_once(&once,resolve);
    const char *directory=getenv("GW_UPLOAD_DIR"),*marker=getenv("GW_READDIR_ERROR_MARKER");
    if(directory&&marker&&access(marker,F_OK)==0){
        char link[64],path[1024];
        snprintf(link,sizeof(link),"/proc/self/fd/%d",dirfd(dir));
        ssize_t size=readlink(link,path,sizeof(path)-1);
        if(size>=0){
            path[size]=0;
            if(!strcmp(path,directory)&&!unlink(marker)){errno=EIO;return NULL;}
        }
    }
    errno=saved;
    return original_readdir(dir);
}

/* Markers under the disposable app registry select the exact rename. A skip
 * marker selects the final registry write rather than the pending transition. */
static int app_fault(const char *target, const char *suffix, int consume)
{
    const char *home = getenv("GW_TEST_APP_STORAGE");
    if (!home || !*home) return 0;
    size_t n = strlen(home);
    if (strncmp(target, home, n) || target[n] != '/') return 0;
    char marker[1024];
    if (snprintf(marker, sizeof(marker), "%s.%s", target, suffix) >= (int)sizeof(marker)) return 0;
    return consume ? unlink(marker) == 0 : access(marker, F_OK) == 0;
}
int rename(const char *old, const char *target)
{
    pthread_once(&once,resolve);
    const char *suffix=strrchr(old,'.');
    if (suffix && !strcmp(suffix,".old") && app_fault(target,"fail-restore",1)) { errno=EIO; return -1; }
    if (app_fault(target, "fail-rename", 0)) { errno = EIO; return -1; }
    int rc=original_rename(old,target);
    if (!rc && !app_fault(target, "skip-sync", 1) && app_fault(target, "fail-sync", 1))
        fail_next_sync=1;
    const char *marker=getenv("GW_FAIL_RECOVERY_DIRSYNC");
    const char *policy=getenv("GW_RECOVERY_PATH"),*ntp=getenv("GW_NTP_CONFIG"),*auth=getenv("GW_AUTH_FILE");
    if(!rc && marker && ((policy && !strcmp(target,policy)) || (ntp && !strcmp(target,ntp)) ||
                         (auth && !strcmp(target,auth))) && !unlink(marker))
        fail_next_sync=1;
    return rc;
}

int fsync(int fd)
{
    pthread_once(&once,resolve);
    if(fail_next_sync){
        fail_next_sync=0;
        errno=EIO;
        return -1;
    }
    const char *path=getenv("GW_PERMISSIONS_PATH"),*marker=getenv("GW_FAIL_PERMISSION_DIRSYNC");
    if(path&&marker&&access(marker,F_OK)==0){
        const char *slash=strrchr(path,'/');
        char link[64],actual[1024];
        snprintf(link,sizeof(link),"/proc/self/fd/%d",fd);
        ssize_t size=readlink(link,actual,sizeof(actual));
        if(slash&&size>0&&(size_t)size==(size_t)(slash-path)&&!memcmp(path,actual,(size_t)size)&&!unlink(marker)){
            errno=EIO;return -1;
        }
    }
    return original_fsync(fd);
}
