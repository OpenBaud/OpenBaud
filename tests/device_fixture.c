/* No HTTP or Codex needed. Python supplies pseudo-TTY/GPIO and an isolated WAN. */
#include "device.h"
#include "buttons.h"
#include <signal.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <poll.h>

void telemetry_request(void) {}
int main(int argc, char **argv)
{
    if (argc != 2 || gw_block_signals()) return 2;
    if (!strcmp(argv[1], "observe")) {
        wan_observe();
        cJSON *snapshot = wan_snapshot();
        char *json = cJSON_PrintUnformatted(snapshot);
        if (json) puts(json);
        free(json); cJSON_Delete(snapshot);
        return 0;
    }
    int network = !strcmp(argv[1], "wan"), all = !strcmp(argv[1], "all");
    unsigned components = all ? DEVICE_ALL : network ? DEVICE_WAN : DEVICE_RNDIS|DEVICE_LED;
    if (managers_start_components(components)) return 1;
    sigset_t mask;sigemptyset(&mask);sigaddset(&mask,SIGTERM);sigaddset(&mask,SIGHUP);
    int signal_fd=signalfd(-1,&mask,SFD_CLOEXEC|SFD_NONBLOCK);
    int timer=timerfd_create(CLOCK_MONOTONIC,TFD_CLOEXEC|TFD_NONBLOCK);
    struct pollfd fds[]={{signal_fd,POLLIN,0},{timer,POLLIN,0}};
    int stop=0;
    while(!stop) {
        gw_timer_at(timer,gw_now_ms()+50);
        if(poll(fds,2,-1)<0)break;
        if(fds[0].revents) {
            struct signalfd_siginfo info;
            while(read(signal_fd,&info,sizeof(info))==sizeof(info)) {
                if(info.ssi_signo==SIGHUP)managers_reload();
                else stop=1;
            }
        }
        if(fds[1].revents) {
            gw_drain(timer);
            cJSON *o=network?wan_snapshot():rndis_snapshot();
            if(!network)cJSON_AddItemToObject(o,"led",led_snapshot());
            if(all) {
                cJSON_AddItemToObject(o,"wan",wan_snapshot());
                cJSON_AddItemToObject(o,"buttons",buttons_snapshot());
            }
            char *text=cJSON_PrintUnformatted(o);
            if(text){puts(text);fflush(stdout);free(text);}
            cJSON_Delete(o);
        }
    }
    managers_stop();close(timer);close(signal_fd);
    return 0;
}
