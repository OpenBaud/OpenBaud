#include "device.h"
#include <assert.h>
#include <fcntl.h>

static long long now;
static int data_fd = -1, data_level = 1;

long long gw_now_ms(void) { return now; }
void gw_wake(int fd) { (void)fd; }
int device_gpio_open(unsigned pin, int initial_value)
{
    int fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    assert(fd >= 0 && initial_value == 1);
    if (pin == 109) data_fd = fd;
    return fd;
}
int device_gpio_set(int fd, int level)
{
    if (fd == data_fd) data_level = level;
    return 0;
}

static void pulse(long long start)
{
    now = start;
    led_network_state(1, 1, 1);
    led_dispatch();
    long long end = led_deadline();
    assert(data_level == 0 && end > start && end < start + 500);
    now = end - 1;
    led_dispatch();
    assert(data_level == 0);
    now = end;
    led_dispatch();
    assert(data_level == 1 && !led_deadline());
}

int main(void)
{
    now = 100000;
    led_init(-1);
    led_dispatch();
    assert(data_level == 1);
    pulse(100000);
    pulse(100500);

    now = 101000;
    led_set_turn(1);
    led_network_state(1, 1, 1);
    led_dispatch();
    assert(data_level == 1 && led_deadline() == now + 500);
    led_set_approval(1);
    led_dispatch();
    assert(led_deadline() == now + 125);
    now += 125;
    led_dispatch();
    assert(data_level == 0);
    led_close();
    assert(data_level == 1);
    puts("PASS every isolated activity sample pulses GPIO109; turn and approval retain priority");
}
