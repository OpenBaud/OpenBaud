#include "device.h"
#include <assert.h>
#include <sys/stat.h>
#include <fcntl.h>
static long long clock_ms=10000;
static long long fake_now(void){return clock_ms;}
void telemetry_request(void){}
#define gw_now_ms fake_now
#include "../src/rndis.c"
#undef gw_now_ms
static int value(const char *path)
{
    int fd=open(path,O_RDONLY);assert(fd>=0);char c=0;assert(read(fd,&c,1)==1);close(fd);return c-'0';
}
int main(void)
{
    char root[]="/tmp/gw-power-XXXXXX";assert(mkdtemp(root));
    assert(setenv("GW_GPIO_ROOT",root,1)==0);
    char directory[256],path[256];
    snprintf(directory,sizeof(directory),"%s/gpio40",root);assert(!mkdir(directory,0700));
    snprintf(path,sizeof(path),"%s/gpio40/direction",root);
    int fd=open(path,O_WRONLY|O_CREAT,0600);assert(fd>=0);close(fd);
    snprintf(path,sizeof(path),"%s/gpio40/value",root);
    fd=open(path,O_WRONLY|O_CREAT,0600);assert(fd>=0);assert(write(fd,"1",1)==1);close(fd);
    memset(&r,0,sizeof(r));r.fd=-1;r.power=-1;r.config_valid=1;
    for(int i=0;i<11;i++)bad_cycle();
    assert(r.status.bad==11 && r.status.resets==0 && value(path)==1);
    bad_cycle();
    assert(r.state==POWER_OFF && r.deadline==12000 && r.status.resets==1 && value(path)==0);
    clock_ms=11999;timer_tick();assert(r.state==POWER_OFF && value(path)==0);
    clock_ms=12000;timer_tick();assert(r.state==POWER_BOOT && r.deadline==32000 && value(path)==1);
    clock_ms=31999;timer_tick();assert(r.state==POWER_BOOT);
    clock_ms=32000;timer_tick();assert(r.state==IDLE && r.resume==AT);
    r.state=REG;strcpy(r.response,"+CGREG: 0,2\n");r.status.bad=11;
    completed(1);assert(r.status.bad==0 && r.status.resets==1 && r.resume==CPIN);
    close(r.power);unlink(path);
    snprintf(path,sizeof(path),"%s/gpio40/direction",root);unlink(path);rmdir(directory);rmdir(root);
    puts("PASS 12-BAD threshold, exact 2s power-off/20s boot deadlines and SEARCHING resets failure streak");
    return 0;
}
