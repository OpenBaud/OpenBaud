#include "device.h"
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

const char *device_path(const char *variable, const char *fallback)
{
    const char *value = getenv(variable);
    return value && *value ? value : fallback;
}
int device_gpio_set(int fd, int value)
{
    if (fd < 0 || lseek(fd, 0, SEEK_SET) < 0) return -1;
    char ch = value ? '1' : '0';
    ssize_t n;
    do { n = write(fd, &ch, 1); } while (n < 0 && errno == EINTR);
    return n == 1 ? 0 : -1;
}
int device_gpio_open(unsigned pin, int initial_value)
{
    char path[600], number[16];
    const char *root = device_path("GW_GPIO_ROOT", "/sys/class/gpio");
    if (strlen(root) > 480) return -1;
    snprintf(path, sizeof(path), "%s/gpio%u/direction", root, pin);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        snprintf(path, sizeof(path), "%s/export", root);
        fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd < 0) return -1;
        int len = snprintf(number, sizeof(number), "%u", pin);
        ssize_t n = write(fd, number, (size_t)len);
        int error = errno; close(fd);
        if (n != len && error != EBUSY) return -1;
        snprintf(path, sizeof(path), "%s/gpio%u/direction", root, pin);
        fd = open(path, O_WRONLY | O_CLOEXEC);
    }
    if (fd < 0) return -1;
    /* Set direction and initial value atomically, without a power/LED glitch. */
    const char *direction = initial_value ? "high" : "low";
    ssize_t n = write(fd, direction, strlen(direction)); close(fd);
    if (n != (ssize_t)strlen(direction)) return -1;
    snprintf(path, sizeof(path), "%s/gpio%u/value", root, pin);
    fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0 && device_gpio_set(fd, initial_value)) { close(fd); return -1; }
    return fd;
}
int device_lock(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd); return -1;
    }
    return fd;
}
