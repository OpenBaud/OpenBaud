/* Temporary Modbus RTU master for a dedicated external test slave. No
 * registry, application channels, retries, arbitrary frames or register writes. */
#include "serial_ports.h"
#include "protocol/proto_rtu.h"
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>

enum { RESPONSE_US = 1000000, RETRY_US = 1000000, READ_GAP_US = 10000 };

static long long now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int wait_port(int fd, short events, long long until)
{
    struct pollfd p = {.fd=fd, .events=events};
    for (;;) {
        long long left = until - now_us();
        if (left <= 0) return 0;
        struct timespec timeout = {left / 1000000, (left % 1000000) * 1000};
        int n = ppoll(&p, 1, &timeout, NULL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n;
        return (p.revents & events) ? 1 : -1;
    }
}

static const char *exchange(int fd, unsigned *value)
{
    /* Only a single unicast read of holding register 0 at station 1. */
    unsigned char request[8] = {1, 3, 0, 0, 0, 1};
    uint16_t crc = pc_rtu_crc(request, 6);
    request[6] = (unsigned char)crc;
    request[7] = (unsigned char)(crc >> 8);
    pc_rtu timing;
    if (!pc_rtu_init(&timing, 1, 9600, 10, now_us())) return "io_error";
    /* Ownership has been checked under TIOCEXCL. Discard only input queued
     * before this test. New traffic during the quiet window blocks TX. */
    if (tcflush(fd, TCIFLUSH)) return "io_error";
    int ready = wait_port(fd, POLLIN, now_us() + 20000);
    if (ready) return ready > 0 ? "busy" : "io_error";
    long long until = now_us() + RESPONSE_US;
    for (size_t sent = 0; sent < sizeof(request);) {
        if (wait_port(fd, POLLOUT, until) <= 0) return "io_error";
        ssize_t n = write(fd, request + sent, sizeof(request) - sent);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) return "io_error";
        sent += (size_t)n;
    }

    /* Some adapters echo the request. Discard at most one exact echo. Wait
     * for a complete frame even if the USB driver returns it in pieces. */
    unsigned char buf[16];
    size_t used = 0;
    int echo = 0;
    long long last = 0;
    for (;;) {
        size_t expected = used >= 2 && buf[1] == 0x83 ? 5 : 7;
        int possible_echo = !echo && used && used < 8 && !memcmp(buf, request, used);
        if (used >= expected && !possible_echo) {
            if (used != expected || buf[0] != 1) return "invalid";
            if (pc_rtu_crc(buf, used)) return "crc";
            ready = wait_port(fd, POLLIN, last + timing.t35_us);
            if (ready) return ready > 0 ? "invalid" : "io_error";
            if (buf[1] == 0x83 && buf[2]) { *value = buf[2]; return "exception"; }
            if (buf[1] != 3 || buf[2] != 2) return "invalid";
            *value = (unsigned)buf[3] * 256 + buf[4];
            return "ok";
        }
        /* read() timestamps describe driver batches, not individual bytes.
         * At 9600 8N1 a complete 7-byte reply takes ~7.3 ms. Allow 10 ms
         * between batches, still subject to the original response deadline. */
        long long limit = used ? last + READ_GAP_US : until;
        if (limit > until) limit = until;
        ready = wait_port(fd, POLLIN, limit);
        if (ready < 0) return "io_error";
        if (!ready) {
            if (!used && echo) return "echo";
            return limit == until ? "timeout" : "invalid";
        }
        ssize_t n = read(fd, buf + used, sizeof(buf) - used);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) return "io_error";
        last = now_us();
        /* ppoll may resume late, even when the first read contains a whole frame. */
        if (last >= until) return "timeout";
        if (used && last > limit) return "invalid";
        used += (size_t)n;
        if (!echo && used >= 8 && !memcmp(buf, request, 8)) {
            echo = 1;
            used -= 8;
            memmove(buf, buf + 8, used);
        }
    }
}

static const char *probe(const char *path, unsigned *value)
{
    struct stat st;
    if (lstat(path, &st) || !S_ISCHR(st.st_mode)) return "unavailable";
    const char *conflict = serial_port_conflict(&st, -1);
    if (conflict) return conflict;
    int fd = open(path, O_RDWR | O_NOFOLLOW | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return errno == EBUSY ? "busy" : "unavailable";

    /* Re-check ownership at the point of use. Do not change another owner's
     * exclusive flag or the driver's RS-485 direction settings. */
    const char *status = "unavailable";
    int exclusive = 0;
    struct termios saved;
    struct stat opened;
    if (fstat(fd, &opened) || opened.st_dev != st.st_dev || opened.st_ino != st.st_ino) {
        status = "unavailable";
    } else if (flock(fd, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) status = "busy";
    } else if (ioctl(fd, TIOCGEXCL, &exclusive)) {
        status = "unavailable";
    } else if (exclusive) {
        status = "busy";
    } else if (!tcgetattr(fd, &saved) && !ioctl(fd, TIOCEXCL)) {
        /* An opener could have appeared between the scan and TIOCEXCL. */
        conflict = serial_port_conflict(&opened, fd);
        if (conflict) { status = conflict; goto release; }
        struct termios raw = saved;
        cfmakeraw(&raw);
        raw.c_iflag &= ~(IXOFF | IXANY);
        raw.c_cflag &= ~(CSIZE | PARENB | PARODD | CSTOPB | CRTSCTS);
        raw.c_cflag |= CLOCAL | CREAD | CS8;
        cfsetispeed(&raw, B9600);
        cfsetospeed(&raw, B9600);
        struct termios applied;
        if (!tcsetattr(fd, TCSANOW, &raw) && !tcgetattr(fd, &applied) &&
            cfgetospeed(&applied) == B9600 && cfgetispeed(&applied) == B9600 &&
            (applied.c_cflag & (CSIZE | PARENB | CSTOPB | CRTSCTS)) == CS8)
            status = exchange(fd, value);
        if (tcsetattr(fd, TCSANOW, &saved)) status = "restore_failed";
release:
        if (ioctl(fd, TIOCNXCL)) status = "restore_failed";
    }
    if (close(fd)) status = "restore_failed";
    return status;
}

int serial_probe_run(const char *port, cJSON **out)
{
    serial_ports_init_once();
    /* No raw Linux device paths, even on installations allowing legacy paths. */
    const char *path = !strncmp(port, "COM", 3) ? serial_ports_resolve(port) : NULL;
    *out = cJSON_CreateObject();
    if (!path) {
        cJSON_AddStringToObject(*out, "error", "无效或受限的串口");
        return 400;
    }
    /* The HTTP worker serializes all checks. Only validated panel labels
     * resolve here. Never open the port or queue a send during the holdoff. */
    static long long retry_at[SERIAL_COM_MAX + 1];
    int number = atoi(port + 3);
    long long remaining = retry_at[number] - now_us();
    unsigned value = 0;
    const char *status = remaining > 0 ? "cooldown" : probe(path, &value);
    /* An echo with no slave reply also consumed the full response timeout. */
    if (!strcmp(status, "timeout") || !strcmp(status, "echo")) {
        remaining = RETRY_US;
        retry_at[number] = now_us() + remaining;
    }
    if (remaining > 0) cJSON_AddNumberToObject(*out, "retryAfterMs", (remaining + 999) / 1000);
    cJSON_AddStringToObject(*out, "port", port);
    cJSON_AddStringToObject(*out, "status", status);
    if (!strcmp(status, "ok")) cJSON_AddNumberToObject(*out, "value", value);
    if (!strcmp(status, "exception")) cJSON_AddNumberToObject(*out, "exception", value);
    cJSON_AddNumberToObject(*out, "sampledAtMs", (double)gw_wall_ms());
    return !strcmp(status, "busy") || !strcmp(status, "cooldown") ? 409 : 200;
}
