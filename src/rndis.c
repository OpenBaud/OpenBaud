/* Quectel RNDIS manager: serial readiness and deadlines, no shell/sleep. */
#include "device.h"
#include <fcntl.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <ctype.h>

enum { AT, USB_MODE, SET_MODE, REBOOT, DEACT, APN, ACT, DIAL_ONE, DIAL_AUTO,
       CPIN, COPS, INFO, CSQ, QCCID, CCID, IMEI, REG, IDLE, POWER_OFF, POWER_BOOT };
typedef struct {
    int available, rssi, rssi_valid, bad, resets;
    char sim[32], registration[32], operator[64], mode[32], band[32], iccid[32], imei[32], phase[32], error[128];
    time_t sampled;
} modem_state;
static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static modem_state published;
static atomic_int active;
static int singleton = -1;
static struct {
    int fd, power, state, resume, config_valid, auth, have_apn_file;
    long long deadline;
    long long dial_retry_at;
    unsigned dial_failed;
    int dial_retry, dial_backoff;
    char tx[320], line[512], response[2048];
    size_t txlen, txpos, linelen, rlen;
    char apn[64], user[64], password[64];
    modem_state status;
} r;
static void command(int state);
static void publish(void)
{
    r.status.sampled = time(NULL);
    pthread_mutex_lock(&state_lock); published = r.status; pthread_mutex_unlock(&state_lock);
    led_modem_state(!strcmp(r.status.registration, "REGISTERED"), !strcmp(r.status.registration, "SEARCHING"));
    telemetry_request();
}
static void close_port(void)
{
    if (r.fd >= 0) { ioctl(r.fd, TIOCNXCL); close(r.fd); }
    r.fd = -1; r.txlen = r.txpos = 0;
}
static void delay(int next, int ms)
{
    r.state = IDLE; r.resume = next; r.deadline = gw_now_ms() + ms;
}
static int config_string(char *out, const char *value)
{
    size_t len = strcspn(value, "\r\n");
    if (len >= 64) return -1;
    for (size_t i = 0; i < len; i++)
        if ((unsigned char)value[i] < 32 || (unsigned char)value[i] == 127 || value[i] == '"' || value[i] == '\\') return -1;
    memcpy(out, value, len); out[len] = 0; return 0;
}
static int load_config(void)
{
    r.apn[0] = r.user[0] = r.password[0] = 0;
    r.auth = -1; r.have_apn_file = 0;
    FILE *f = fopen(device_path("GW_RNDIS_CONFIG", "/etc/rndis_config.ini"), "re");
    if (!f) return errno == ENOENT ? 0 : -1;
    /* Recovery restores absent/legacy automatic settings as an empty file.
     * An existing file is authoritative even when the APN is empty. */
    r.have_apn_file = 1;
    char line[256]; int error = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strchr(line, '\n') && !feof(f)) { error = -1; break; }
        if (!strncmp(line, "APN=", 4)) error = config_string(r.apn, line + 4);
        else if (!strncmp(line, "USER=", 5)) error = config_string(r.user, line + 5);
        else if (!strncmp(line, "PASS=", 5)) error = config_string(r.password, line + 5);
        else if (!strncmp(line, "AUTH=", 5)) {
            if (line[5] < '0' || line[5] > '3' || (line[6] && line[6] != '\r' && line[6] != '\n')) error = -1;
            else r.auth = line[5] - '0';
        }
        if (error) break;
    }
    if (ferror(f)) error = -1;
    fclose(f); if (r.auth < 0) r.auth = r.user[0] ? 2 : 0; return error;
}
static int open_port(void)
{
    const char *override = getenv("GW_MODEM_PORT");
    const char *ports[] = {"/dev/ttyUSB2", "/dev/ttyUSB1", "/dev/ttyUSB3"};
    for (int i = 0; i < (override && *override ? 1 : 3); i++) {
        int fd = open(override && *override ? override : ports[i], O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        struct termios tty;
        if (tcgetattr(fd, &tty) || ioctl(fd, TIOCEXCL)) { close(fd); continue; }
        cfmakeraw(&tty); cfsetispeed(&tty, B115200); cfsetospeed(&tty, B115200);
        tty.c_cflag = (tty.c_cflag & ~(PARENB | CSTOPB | CSIZE | CRTSCTS)) | CS8 | CLOCAL | CREAD;
        tty.c_cc[VMIN] = 0; tty.c_cc[VTIME] = 0;
        if (tcsetattr(fd, TCSANOW, &tty)) { ioctl(fd, TIOCNXCL); close(fd); continue; }
        tcflush(fd, TCIOFLUSH); r.fd = fd; return 0;
    }
    return -1;
}
static void bad_cycle(void)
{
    r.status.bad++;
    if (r.status.bad >= 12) {
        close_port();
        if (r.power < 0) r.power = device_gpio_open(40, 1);
        if (r.power >= 0 && !device_gpio_set(r.power, 0)) {
            r.state = POWER_OFF; r.deadline = gw_now_ms() + 2000;
            r.status.resets++; r.status.bad = 0; r.status.available = 0;
            snprintf(r.status.phase, sizeof(r.status.phase), "power_off");
            publish(); return;
        }
        snprintf(r.status.error, sizeof(r.status.error), "GPIO40 unavailable; power cycle skipped");
    }
    delay(r.fd >= 0 ? CPIN : AT, 5000); publish();
}
static void disconnected(const char *reason)
{
    close_port(); r.status.available = 0;
    snprintf(r.status.registration, sizeof(r.status.registration), "DISCONNECTED");
    snprintf(r.status.error, sizeof(r.status.error), "%s", reason);
    bad_cycle();
}
static void extract_quoted(const char *line, char *out, size_t size)
{
    const char *start = strchr(line, '"');
    const char *end = start ? strchr(start + 1, '"') : NULL;
    if (!end) return;
    size_t n = (size_t)(end - start - 1); if (n >= size) n = size - 1;
    memcpy(out, start + 1, n); out[n] = 0;
}
static void parse_status(int state, const char *response)
{
    const char *p;
    if (state == CPIN) {
        p = strstr(response, "+CPIN:");
        snprintf(r.status.sim, sizeof(r.status.sim), "%s", p && strstr(p, "READY") ? "READY" : p ? "LOCKED" : "ERROR");
    } else if (state == COPS && (p = strstr(response, "+COPS:"))) extract_quoted(p, r.status.operator, sizeof(r.status.operator));
    else if (state == INFO && (p = strstr(response, "+QNWINFO:"))) {
        char carrier[32];
        sscanf(p, "+QNWINFO: \"%31[^\"]\",\"%31[^\"]\",\"%31[^\"]\"", r.status.mode, carrier, r.status.band);
    } else if (state == CSQ && (p = strstr(response, "+CSQ:"))) {
        int strength;
        if (sscanf(p, "+CSQ: %d", &strength) == 1 && strength >= 0 && strength <= 31) {
            r.status.rssi_valid = 1; r.status.rssi = -113 + 2 * strength;
        }
    } else if (state == QCCID || state == CCID) {
        p = strstr(response, state == QCCID ? "+QCCID:" : "+CCID:");
        if (p) {
            p = strchr(p, ':') + 1; while (isspace((unsigned char)*p) || *p == '"') p++;
            size_t n = strspn(p, "0123456789");
            if (n >= 10 && n < sizeof(r.status.iccid)) { memcpy(r.status.iccid, p, n); r.status.iccid[n] = 0; }
        }
    } else if (state == IMEI) {
        for (p = response; *p; p++) if (isdigit((unsigned char)*p)) {
            size_t n = strspn(p, "0123456789");
            if (n == 15) { memcpy(r.status.imei, p, n); r.status.imei[n] = 0; break; }
            p += n - 1;
        }
    } else if (state == REG && (p = strstr(response, "+CGREG:"))) {
        int mode, status;
        if (sscanf(p, "+CGREG: %d,%d", &mode, &status) == 2)
            snprintf(r.status.registration, sizeof(r.status.registration), "%s",
                     status == 1 || status == 5 ? "REGISTERED" : status == 2 ? "SEARCHING" : "UNREGISTERED");
    }
}
static int next_failed_dial(int after)
{
    for (int state = after + 1; state <= DIAL_AUTO; state++)
        if (r.dial_failed & (1u << (state - ACT))) return state;
    return -1;
}
static void finish_dial(void)
{
    r.dial_retry = 0;
    if (r.dial_failed) {
        r.dial_retry_at = gw_now_ms() + r.dial_backoff;
        if (r.dial_backoff < 60000) {
            r.dial_backoff *= 2;
            if (r.dial_backoff > 60000) r.dial_backoff = 60000;
        }
    } else {
        r.dial_retry_at = 0;
        r.dial_backoff = 5000;
    }
    command(CPIN);
}
static void completed(int ok)
{
    int state = r.state;
    if (state >= CPIN && state <= REG) {
        if (ok) parse_status(state, r.response);
        if (state == REG) {
            snprintf(r.status.phase, sizeof(r.status.phase), "monitoring");
            if (!strcmp(r.status.registration, "REGISTERED") || !strcmp(r.status.registration, "SEARCHING")) {
                r.status.bad = 0;
                if (!r.dial_failed) r.status.error[0] = 0;
                if (r.dial_failed && gw_now_ms() >= r.dial_retry_at && !strcmp(r.status.sim, "READY") &&
                    !strcmp(r.status.registration, "REGISTERED")) {
                    /* Retry the rejected commands on the existing AT connection. */
                    r.dial_retry = 1;
                    publish();
                    command(next_failed_dial(ACT - 1));
                } else {
                    delay(CPIN, 5000);
                    publish();
                }
            } else bad_cycle();
        } else if (state == QCCID && r.status.iccid[0]) command(IMEI);
        else command(state + 1);
        return;
    }
    /* ERROR is a modem reply, not loss of the AT port. With no usable SIM,
     * CGACT rejects activation; still enable auto dial and collect diagnostics. */
    if (state >= ACT && state <= DIAL_AUTO) {
        unsigned bit = 1u << (state - ACT);
        if (ok) {
            r.dial_failed &= ~bit;
            /* Accepted auto-dial can activate a PDP context itself. */
            if (state == DIAL_AUTO) r.dial_failed &= ~1u;
        } else {
            r.dial_failed |= bit;
            snprintf(r.status.error, sizeof(r.status.error), "%s",
                     r.dial_failed & 1u ? "PDP activation rejected" : "USB dial rejected");
        }
        if (r.dial_retry) {
            int next = next_failed_dial(state);
            if (next >= 0) command(next); else finish_dial();
            return;
        }
    }
    if (!ok && state != DEACT && state != ACT && state != DIAL_ONE && state != DIAL_AUTO && state != USB_MODE) {
        disconnected("modem command failed or timed out"); return;
    }
    switch (state) {
    case AT: r.status.available = 1; command(USB_MODE); break;
    case USB_MODE: {
        int mode; const char *p = strstr(r.response, "+QCFG:");
        if (ok && p && sscanf(p, "+QCFG: \"usbnet\",%d", &mode) == 1 && mode != 3) command(SET_MODE);
        else command(DEACT); /* Never reboot on a bare OK or a busy/ERROR reply. */
        break;
    }
    case SET_MODE: command(REBOOT); break;
    case REBOOT:
        close_port(); r.status.available = 0;
        snprintf(r.status.registration, sizeof(r.status.registration), "DISCONNECTED");
        delay(AT, 15000); snprintf(r.status.phase, sizeof(r.status.phase), "usb_reboot"); publish(); break;
    case DEACT: command(r.have_apn_file ? APN : ACT); break;
    case APN: command(ACT); break;
    case ACT: command(DIAL_ONE); break;
    case DIAL_ONE: command(DIAL_AUTO); break;
    case DIAL_AUTO: finish_dial(); break;
    }
}
static void command(int state)
{
    if (r.fd < 0 && open_port()) { disconnected("AT port unavailable"); return; }
    static const char *commands[] = {"AT", "AT+QCFG=\"usbnet\"", "AT+QCFG=\"usbnet\",3", "AT+CFUN=1,1",
        "AT+CGACT=0,1", NULL, "AT+CGACT=1,1", "AT+QNETDEVCTL=1,1,1", "AT+QNETDEVCTL=3,1,1",
        "AT+CPIN?", "AT+COPS?", "AT+QNWINFO", "AT+CSQ", "AT+QCCID", "AT+CCID", "AT+CGSN", "AT+CGREG?"};
    if (state == DEACT) {
        r.dial_failed = 0;
        r.dial_retry = 0;
        r.dial_backoff = 5000;
    }
    if (state == CPIN) {
        r.status.available = 1; r.status.rssi_valid = 0;
        r.status.operator[0] = r.status.mode[0] = r.status.band[0] = r.status.iccid[0] = r.status.imei[0] = 0;
        snprintf(r.status.sim, sizeof(r.status.sim), "ERROR");
        snprintf(r.status.registration, sizeof(r.status.registration), "UNREGISTERED");
    }
    if (state == APN) snprintf(r.tx, sizeof(r.tx), "AT+QICSGP=1,1,\"%s\",\"%s\",\"%s\",%d\r",
                              r.apn, r.user, r.password, r.auth);
    else snprintf(r.tx, sizeof(r.tx), "%s\r", commands[state]);
    r.txlen = strlen(r.tx); r.txpos = r.linelen = r.rlen = 0; r.response[0] = 0;
    r.state = state; r.deadline = gw_now_ms() + (state == ACT ? 5000 : 3000);
    snprintf(r.status.phase, sizeof(r.status.phase), "%s", state >= CPIN ? "sampling" : "dialing");
}
static void readable(void)
{
    char buf[1024];
    for (int budget = 0; budget < 8 && r.fd >= 0; budget++) {
        ssize_t n = read(r.fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) disconnected("AT read failed"); return; }
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\r') continue;
            if (buf[i] != '\n') {
                if (r.linelen + 1 >= sizeof(r.line)) { disconnected("AT line exceeds limit"); return; }
                r.line[r.linelen++] = buf[i]; continue;
            }
            r.line[r.linelen] = 0;
            if (r.state >= AT && r.state <= REG) {
                if (!strcmp(r.line, "OK")) { r.linelen = 0; completed(1); }
                else if (!strcmp(r.line, "ERROR") || !strncmp(r.line, "+CME ERROR:", 11)) { r.linelen = 0; completed(0); }
                else if (r.rlen + r.linelen + 2 < sizeof(r.response)) {
                    memcpy(r.response + r.rlen, r.line, r.linelen); r.rlen += r.linelen;
                    r.response[r.rlen++] = '\n'; r.response[r.rlen] = 0;
                } else { disconnected("AT response exceeds limit"); return; }
            }
            r.linelen = 0;
            if (r.fd < 0) return;
        }
    }
}
static void timer_tick(void)
{
    if (gw_now_ms() < r.deadline) return;
    if (r.state == POWER_OFF) {
        if (device_gpio_set(r.power, 1)) {
            snprintf(r.status.error, sizeof(r.status.error), "GPIO40 power restore failed");
            r.deadline = gw_now_ms()+1000; publish(); return;
        }
        r.state = POWER_BOOT; r.deadline = gw_now_ms() + 20000;
        snprintf(r.status.phase, sizeof(r.status.phase), "power_boot"); publish();
    } else if (r.state == POWER_BOOT) delay(AT, 1);
    else if (!r.config_valid) {
        snprintf(r.status.error, sizeof(r.status.error), "invalid APN configuration");
        delay(AT, 5000); publish();
    } else if (r.state == IDLE) command(r.resume);
    else disconnected("AT command timed out");
}
void rndis_prepare(struct pollfd *fd)
{
    *fd = (struct pollfd){r.fd, (short)(POLLIN | (r.txpos < r.txlen ? POLLOUT : 0)), 0};
}
long long rndis_deadline(void) { return r.deadline; }
void rndis_dispatch(const struct pollfd *fd)
{
    if (fd->fd >= 0 && fd->fd == r.fd) {
        if (fd->revents & (POLLERR | POLLHUP | POLLNVAL)) {
            /* USB can disappear before CFUN's final OK after a complete write. */
            if (r.state == REBOOT && r.txlen && r.txpos == r.txlen) completed(1);
            else disconnected("AT port disconnected");
            return;
        }
        if (fd->revents & POLLIN) readable();
        if (r.fd >= 0 && fd->fd == r.fd && r.txpos < r.txlen && (fd->revents & POLLOUT)) {
            ssize_t sent = write(r.fd, r.tx + r.txpos, r.txlen - r.txpos);
            if (sent > 0) r.txpos += (size_t)sent;
            else if (sent < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
                disconnected("AT write failed");
        }
    }
    timer_tick();
}
int rndis_init(void)
{
    singleton = device_lock(device_path("GW_RNDIS_LOCK", "/var/run/rndis_manager.lock"));
    if (singleton < 0) { gw_log("RNDIS 已被其他 manager 占用或无法获取锁"); return -1; }
    memset(&r, 0, sizeof(r)); r.fd = r.power = -1;
    snprintf(r.status.phase, sizeof(r.status.phase), "starting");
    r.config_valid = !load_config();
    r.power = device_gpio_open(40, 1);
    delay(AT, 1);
    pthread_mutex_lock(&state_lock); published = r.status; pthread_mutex_unlock(&state_lock);
    atomic_store(&active, 1);
    return 0;
}
void rndis_close(void)
{
    if (atomic_exchange(&active, 0)) {
        close_port();
        if (r.power >= 0) { device_gpio_set(r.power, 1); close(r.power); r.power = -1; }
    }
    if (singleton >= 0) close(singleton);
    singleton = -1;
}
void rndis_reload(void)
{
    r.config_valid = !load_config();
    if (r.state != POWER_OFF && r.state != POWER_BOOT) { close_port(); delay(AT, 1); }
}
cJSON *rndis_snapshot(void)
{
    if (!atomic_load(&active)) return NULL;
    pthread_mutex_lock(&state_lock); modem_state s = published; pthread_mutex_unlock(&state_lock);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o,"available",s.available); cJSON_AddBoolToObject(o,"hwManaged",1);
    cJSON_AddStringToObject(o,"sim",s.sim); cJSON_AddStringToObject(o,"registration",s.registration);
    cJSON_AddStringToObject(o,"operator",s.operator); cJSON_AddStringToObject(o,"mode",s.mode);
    cJSON_AddStringToObject(o,"band",s.band); cJSON_AddStringToObject(o,"iccid",s.iccid);
    cJSON_AddStringToObject(o,"imei",s.imei); cJSON_AddStringToObject(o,"phase",s.phase);
    cJSON_AddStringToObject(o,"error",s.error); cJSON_AddNumberToObject(o,"badPolls",s.bad);
    cJSON_AddNumberToObject(o,"powerCycles",s.resets); cJSON_AddNumberToObject(o,"mtime",(double)s.sampled);
    if(s.rssi_valid)cJSON_AddNumberToObject(o,"csq",s.rssi);else cJSON_AddNullToObject(o,"csq");
    return o;
}
