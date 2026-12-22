/* Panel I/O shared by Settings and local I/O collection. */
#include "board_io.h"
#include "device.h"
#include "serial_ports.h"
#include <fcntl.h>

const char *const board_io_keys[4] = {"DI1","DI2","DO1","DO2"};
static const unsigned local_pins[] = {19,18,15,20};
/* Hold the mutex only for short GPIO accesses and state transitions.
 * The HTTP worker owns its output during the two-second wait. */
static pthread_mutex_t output_lock = PTHREAD_MUTEX_INITIALIZER;
static int output_state[2] = {BOARD_READY, BOARD_READY};

static int local_token(const char *path,char *buf,size_t cap)
{
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    if (fd<0) return 0;
    ssize_t n=read(fd,buf,cap-1);
    close(fd);
    if (n<=0 || (size_t)n==cap-1) return 0;
    buf[n]=0;
    buf[strcspn(buf,"\r\n")]=0;
    return 1;
}

static int board_io_supported(void)
{
    char model[64];
    return local_token(device_path("GW_DEVICE_TYPE","/etc/scada/device-type"),model,sizeof(model))
        && !strcmp(model,"M150UB");
}

/* The vendor DI driver owns these input lines. Read the exported kernel
 * snapshot without requesting the lines or changing their direction. */
static void local_inputs(int levels[4])
{
    FILE *f=fopen(device_path("GW_GPIO_DEBUG","/sys/kernel/debug/gpio"),"re");
    if (!f) return;
    char line[512];
    while (fgets(line,sizeof(line),f)) {
        unsigned pin;
        char owner[32],direction[16],level[16];
        char *bar=strchr(line,'|');
        if (!bar || sscanf(line," gpio-%u",&pin)!=1 ||
            sscanf(bar,"| %31[^ )] ) %15s %15s",owner,direction,level)!=3 || strcmp(direction,"in")) continue;
        for (int i=0;i<2;i++)
            if (pin==local_pins[i] && !strcmp(owner,i?"di2":"di1"))
                levels[i]=!strcmp(level,"hi")?1:!strcmp(level,"lo")?0:-1;
    }
    fclose(f);
}

static int local_gpio_path(int i,const char *leaf,char path[512])
{
    int n=snprintf(path,512,"%s/gpio%u/%s",device_path("GW_GPIO_ROOT","/sys/class/gpio"),local_pins[i],leaf);
    return n>0 && n<512;
}

static int board_io_output(int i, char path[512])
{
    char buf[16];
    if (i < 2 || i >= 4) return -1;
    if (!local_gpio_path(i,"direction",path) || !local_token(path,buf,sizeof(buf)) || strcmp(buf,"out") ||
        !local_gpio_path(i,"active_low",path) || !local_token(path,buf,sizeof(buf)) || strcmp(buf,"0") ||
        !local_gpio_path(i,"value",path) || !local_token(path,buf,sizeof(buf))) return -1;
    return !strcmp(buf,"0")?0:!strcmp(buf,"1")?1:-1;
}

enum board_write_result board_io_write(int i, int level)
{
    if (i < 2 || i > 3 || (level != 0 && level != 1)) return BOARD_WRITE_UNAVAILABLE;
    pthread_mutex_lock(&output_lock);
    int *state = &output_state[i-2];
    if (*state == BOARD_TESTING || (*state >= 0 && *state != level)) {
        pthread_mutex_unlock(&output_lock);
        return BOARD_WRITE_BUSY;
    }
    char path[512];
    int current = board_io_supported() ? board_io_output(i, path) : -1;
    enum board_write_result result = BOARD_WRITE_OK;
    if (current < 0) result = BOARD_WRITE_UNAVAILABLE;
    else if (current != level) {
        int fd = open(path, O_WRONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (fd < 0) result = BOARD_WRITE_OPEN_FAILED;
        else {
            int sent = !device_gpio_set(fd, level);
            if (close(fd) || !sent || board_io_output(i, path) != level) result = BOARD_WRITE_UNCERTAIN;
        }
    }
    if (result == BOARD_WRITE_OK) *state = BOARD_READY;
    pthread_mutex_unlock(&output_lock);
    return result;
}

/* The worker owns the complete pulse, even after an HTTP disconnect. Keep the
 * same value fd for restoration. No path lookup is needed to undo a write. */
static const char *pulse(int i, int expected)
{
    char path[512];
    int original = board_io_supported() ? board_io_output(i, path) : -1;
    if (original < 0) return "unavailable";
    if (original != expected) return "changed";
    int fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return "unavailable";
    char level;
    if (pread(fd, &level, 1, 0) != 1 || level != '0' + original) {
        close(fd);
        return "changed";
    }
    struct timespec end;
    int flipped = !device_gpio_set(fd, !original) && !clock_gettime(CLOCK_MONOTONIC, &end) &&
                  board_io_output(i, path) == !original;
    if (flipped) {
        end.tv_sec += 2;
        int rc;
        do rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &end, NULL); while (rc == EINTR);
        flipped = !rc && board_io_output(i, path) == !original;
    }
    /* Even a failed write can have taken effect. On any error go directly
     * to restoration. Only the original level may be retried. */
    int restored = 0;
    for (int n = 0; n < 3 && !restored; n++) {
        if (n) usleep(20000);
        int written = !device_gpio_set(fd, original);
        restored = board_io_output(i, path) == original && written;
    }
    if (close(fd) || !restored) return "restore_failed";
    return flipped ? "ok" : "test_failed";
}

int board_io_probe_run(const char *port, int expected, cJSON **reply)
{
    int i = !strcmp(port, "DO1") ? 2 : !strcmp(port, "DO2") ? 3 : -1;
    *reply = cJSON_CreateObject();
    if (i < 0 || (expected != 0 && expected != 1)) {
        cJSON_AddStringToObject(*reply, "error", "请选择数字输出并确认原电平");
        return 400;
    }
    pthread_mutex_lock(&output_lock);
    int *state = &output_state[i-2];
    const char *status = *state == BOARD_TESTING ? "busy" : "restore_failed";
    if (*state == BOARD_READY) {
        *state = BOARD_TESTING;
        pthread_mutex_unlock(&output_lock);
        status = pulse(i, expected);
        pthread_mutex_lock(&output_lock);
        *state = !strcmp(status, "restore_failed") ? expected : BOARD_READY;
    }
    pthread_mutex_unlock(&output_lock);
    int restored = !strcmp(status, "ok") || !strcmp(status, "test_failed");
    gw_log("DO check %s expected=%d result=%s", port, expected, status);
    cJSON_AddStringToObject(*reply, "port", port);
    cJSON_AddStringToObject(*reply, "status", status);
    if (restored) cJSON_AddBoolToObject(*reply, "level", expected);
    cJSON_AddNumberToObject(*reply, "sampledAtMs", (double)gw_wall_ms());
    return !strcmp(status, "busy") || !strcmp(status, "changed") ? 409 : 200;
}

int board_io_read(int levels[4], int states[4])
{
    for (int i = 0; i < 4; i++) { levels[i] = -1; states[i] = BOARD_READY; }
    /* Keep the in-process restore state even when the board cannot be
     * identified. Only a verified board may supply a matching readback. */
    int supported = board_io_supported();
    if (supported) local_inputs(levels);
    char path[512];
    pthread_mutex_lock(&output_lock);
    for (int i = 2; i < 4; i++) {
        int *state = &output_state[i-2];
        if (supported && *state != BOARD_TESTING) levels[i] = board_io_output(i, path);
        /* A subsequent matching read clears a failed restore without a write. */
        if (*state >= 0 && *state == levels[i]) *state = BOARD_READY;
        states[i] = *state;
    }
    pthread_mutex_unlock(&output_lock);
    return supported;
}

cJSON *board_io_snapshot(void)
{
    serial_ports_init_once();
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "serialMappingStatus", serial_ports_status());
    cJSON_AddItemToObject(result, "serial", serial_ports_inspect());
    cJSON *digital = cJSON_AddArrayToObject(result, "digital");
    int levels[4], states[4];
    if (board_io_read(levels, states) || states[2] != BOARD_READY || states[3] != BOARD_READY) {
        for (int i = 0; i < 4; i++) {
            cJSON *row = cJSON_CreateObject();
            cJSON_AddStringToObject(row, "name", board_io_keys[i]);
            cJSON_AddStringToObject(row, "direction", i < 2 ? "input" : "output");
            if (states[i] == BOARD_TESTING) {
                cJSON_AddTrueToObject(row, "checking");
                cJSON_AddNullToObject(row, "level");
            } else if (levels[i] < 0) cJSON_AddNullToObject(row, "level");
            else cJSON_AddBoolToObject(row, "level", levels[i]);
            if (states[i] >= 0) {
                cJSON_AddTrueToObject(row, "restoreFailed");
                cJSON_AddBoolToObject(row, "original", states[i]);
            }
            cJSON_AddItemToArray(digital, row);
        }
    }
    cJSON_AddNumberToObject(result, "sampledAtMs", (double)gw_wall_ms());
    return result;
}
