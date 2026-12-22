/* Physical COM labels come from SCADA's selected board, never tty enumeration. */
#include "serial_ports.h"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <linux/serial.h>
#include <termios.h>

void serial_ports_close(int fd)
{ if(fd>=0) { (void)ioctl(fd,TIOCNXCL);close(fd); } }
int serial_ports_open(const char *name,unsigned baud,unsigned bits,const char *parity,unsigned stops,int rs485)
{
    const char *path=serial_ports_resolve(name);speed_t speed=0;
    switch(baud) {
    case 1200:speed=B1200;break;case 2400:speed=B2400;break;case 4800:speed=B4800;break;
    case 9600:speed=B9600;break;case 19200:speed=B19200;break;case 38400:speed=B38400;break;
    case 57600:speed=B57600;break;case 115200:speed=B115200;break;
    }
    if(!path||!speed||(bits!=7&&bits!=8)||(stops!=1&&stops!=2)||
       (strcmp(parity,"none")&&strcmp(parity,"even")&&strcmp(parity,"odd"))) { errno=EINVAL;return -1; }
    int fd=open(path,O_RDWR|O_NOCTTY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);if(fd<0) return -1;
    struct termios term;
    /* Never clear another owner's TIOCEXCL when flock fails. */
    if(flock(fd,LOCK_EX|LOCK_NB)||tcgetattr(fd,&term)||ioctl(fd,TIOCEXCL)) { int saved=errno;close(fd);errno=saved;return -1; }
    cfmakeraw(&term);term.c_cflag|=CLOCAL|CREAD;term.c_cflag&=~(CSIZE|PARENB|PARODD|CSTOPB);
    term.c_cflag|=bits==7?CS7:CS8;
    if(strcmp(parity,"none")) term.c_cflag|=PARENB;
    if(!strcmp(parity,"odd")) term.c_cflag|=PARODD;
    if(stops==2) term.c_cflag|=CSTOPB;
    cfsetispeed(&term,speed);cfsetospeed(&term,speed);
    if(tcsetattr(fd,TCSANOW,&term)) goto bad;
    struct serial_rs485 mode={.flags=rs485?(SER_RS485_ENABLED|SER_RS485_RTS_ON_SEND):0};
    if(ioctl(fd,TIOCSRS485,&mode)&&rs485) goto bad;
    return fd;
bad: {
    int saved=errno;serial_ports_close(fd);errno=saved;return -1;
    }
}

#define SERIAL_PORT_MAX 32
typedef struct {
    char name[16], path[128];
    int number;
} serial_port;
static serial_port ports[SERIAL_PORT_MAX];
static int count, missing;
static const char *status = "unavailable";

static char *read_file(const char *path, size_t max)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0)
        return NULL;
    struct stat st;
    char *bytes = NULL;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size > max)
        goto done;
    size_t size = (size_t)st.st_size, offset = 0;
    bytes = calloc(size + 1, 1);
    if (!bytes)
        goto done;
    while (offset < size) {
        ssize_t n = read(fd, bytes + offset, size - offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            free(bytes);
            bytes = NULL;
            goto done;
        }
        offset += (size_t)n;
    }
    if (strlen(bytes) != size) {
        free(bytes);
        bytes = NULL;
    }
done:
    close(fd);
    return bytes;
}
static int listed(const char *path)
{
    const char *allowed = getenv("GW_PLUGIN_SERIAL_PORTS");
    size_t n = strlen(path);
    if (!allowed)
        return 1;
    for (const char *p = allowed; *p;) {
        const char *end = strchr(p, ':');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (n && len == n && !memcmp(p, path, n))
            return 1;
        if (!end)
            break;
        p = end + 1;
    }
    return 0;
}
static int digits(const char *text)
{
    if (!*text)
        return 0;
    for (; *text; text++)
        if (!isdigit((unsigned char)*text))
            return 0;
    return 1;
}
static int device_path(const char *path)
{
    const char *prefixes[] = {"/dev/ttyS", "/dev/ttyACM", "/dev/ttyUSB"};
    for (unsigned i = 0; i < sizeof(prefixes) / sizeof(*prefixes); i++) {
        size_t n = strlen(prefixes[i]);
        if (!strncmp(path, prefixes[i], n) && digits(path + n))
            return i || strcmp(path + n, "0");
    }
    /* PTYs are only accepted when explicitly allow-listed by a test/deployment. */
    return getenv("GW_PLUGIN_SERIAL_PORTS") && listed(path) &&
           !strncmp(path, "/dev/pts/", 9) && digits(path + 9);
}
static int by_number(const void *a, const void *b)
{
    return ((const serial_port *)a)->number - ((const serial_port *)b)->number;
}
void serial_ports_init(void)
{
    count = 0;
    status = "unavailable";
    const char *config = getenv("GW_DEVICE_CONFIG"), *type = getenv("GW_DEVICE_TYPE");
    if (!config) config = "/etc/scada/device-config";
    if (!type) type = "/etc/scada/device-type";
    struct stat st;
    missing = lstat(config, &st) && errno == ENOENT;
    char *bytes = read_file(config, 65536), *model = read_file(type, 64);
    cJSON *root = bytes ? gw_json_parse(bytes, strlen(bytes)) : NULL;
    if (!root || !model)
        goto done;
    size_t n = strlen(model);
    while (n && isspace((unsigned char)model[n - 1])) model[--n] = 0;
    const char *start = model;
    while (isspace((unsigned char)*start)) start++;
    const cJSON *board = cJSON_GetObjectItemCaseSensitive(root, start);
    const cJSON *map = cJSON_GetObjectItemCaseSensitive(board, "file-map"), *entry;
    if (!cJSON_IsObject(map))
        goto done;
    status = "invalid";
    cJSON_ArrayForEach(entry, map) {
        const char *name = entry->string;
        if (!name || strncmp(name, "COM", 3))
            continue;
        if (strlen(name) >= sizeof(ports[0].name) || name[3] < '1' || name[3] > '9' ||
            !digits(name + 3) || strlen(name + 3) > 3 || atoi(name + 3) > SERIAL_COM_MAX ||
            !cJSON_IsString(entry) || strlen(entry->valuestring) >= sizeof(ports[0].path) ||
            !device_path(entry->valuestring) || count == SERIAL_PORT_MAX)
            goto invalid;
        for (int i = 0; i < count; i++)
            if (!strcmp(ports[i].name, name) || !strcmp(ports[i].path, entry->valuestring))
                goto invalid;
        serial_port *port = &ports[count++];
        snprintf(port->name, sizeof(port->name), "%s", name);
        snprintf(port->path, sizeof(port->path), "%s", entry->valuestring);
        port->number = atoi(name + 3);
    }
    qsort(ports, (size_t)count, sizeof(*ports), by_number);
    status = count ? "ready" : "unavailable";
    goto done;
invalid:
    count = 0;
done:
    cJSON_Delete(root);
    free(bytes);
    free(model);
}
void serial_ports_init_once(void)
{
    /* Settings and the plugin runtime can start independently. */
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, serial_ports_init);
}
const char *serial_ports_status(void) { return status; }

static struct dirent *owner_entry(DIR *dir, int *incomplete)
{
    errno = 0;
    struct dirent *entry = readdir(dir);
    if (!entry && errno && errno != ENOENT && errno != ESRCH) *incomplete = 1;
    return entry;
}

/* A NULL slot is a candidate. A resolved port never needs another lookup.
 * Compare device numbers so a second node for the same tty also counts. */
static void scan_owners(const struct stat *nodes, int nports, const char **states, int skip)
{
    int left = 0;
    for (int i = 0; i < nports; i++) left += !states[i];
    if (!left) return;

    DIR *proc = opendir("/proc");
    int incomplete = !proc;
    long long deadline = gw_now_ms() + 500;
    struct dirent *pid;
    while (proc && left && (pid = owner_entry(proc, &incomplete))) {
        if (!digits(pid->d_name)) continue;
        if (gw_now_ms() >= deadline) { incomplete = 1; break; }
        char dir[64];
        snprintf(dir, sizeof(dir), "/proc/%.16s/fd", pid->d_name);
        DIR *fds = opendir(dir);
        if (!fds) {
            if (errno != ENOENT && errno != ESRCH) incomplete = 1;
            continue;
        }
        int self = atoi(pid->d_name) == getpid();
        struct dirent *file;
        while (left && (file = owner_entry(fds, &incomplete))) {
            if (*file->d_name == '.' || (self && skip >= 0 && atoi(file->d_name) == skip)) continue;
            if (gw_now_ms() >= deadline) { incomplete = 1; break; }
            struct stat fd;
            if (fstatat(dirfd(fds), file->d_name, &fd, 0)) {
                if (errno != ENOENT && errno != ESRCH) incomplete = 1;
                continue;
            }
            if (!S_ISCHR(fd.st_mode)) continue;
            for (int i = 0; i < nports; i++) {
                if (states[i] || nodes[i].st_rdev != fd.st_rdev) continue;
                states[i] = "busy";
                left--;
            }
        }
        closedir(fds);
    }
    if (proc) closedir(proc);
    if (incomplete)
        for (int i = 0; i < nports; i++)
            if (!states[i]) states[i] = "owner_unknown";
}

const char *serial_port_conflict(const struct stat *node, int skip)
{
    const char *state = NULL;
    scan_owners(node, 1, &state, skip);
    return state;
}

cJSON *serial_ports_inspect(void)
{
    cJSON *rows = cJSON_CreateArray();
    struct stat nodes[SERIAL_PORT_MAX];
    const char *states[SERIAL_PORT_MAX] = {0};
    for (int i = 0; i < count; i++) {
        const char *path = ports[i].path;
        if (lstat(path, &nodes[i]))
            states[i] = errno == ENOENT ? "missing" : "unreadable";
        else if (!S_ISCHR(nodes[i].st_mode))
            states[i] = "invalid";
        else if (!listed(path) || access(path, R_OK | W_OK))
            states[i] = "denied";
    }
    scan_owners(nodes, count, states, -1);
    for (int i = 0; i < count; i++) {
        cJSON *row = cJSON_CreateObject();
        cJSON_AddStringToObject(row, "name", ports[i].name);
        cJSON_AddStringToObject(row, "state", states[i] ? states[i] : "detected");
        cJSON_AddItemToArray(rows, row);
    }
    return rows;
}
const char *serial_ports_resolve(const char *port)
{
    for (int i = 0; i < count; i++)
        if (!strcmp(ports[i].name, port) || !strcmp(ports[i].path, port))
            return listed(ports[i].path) ? ports[i].path : NULL;
    if (getenv("GW_PLUGIN_SERIAL_PORTS"))
        return listed(port) && port[0] == '/' ? port : NULL;
    /* Preserve older deployments without SCADA metadata, without inventing COM
     * numbers. An existing but invalid board file does not allow a fallback. */
    if (missing && !strncmp(port, "/dev/ttyS", 9) && port[9] >= '1' &&
        port[9] <= '9' && digits(port + 9))
        return port;
    return NULL;
}
cJSON *serial_ports_options(void)
{
    cJSON *out = cJSON_CreateArray();
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        struct stat st;
        int available = !lstat(ports[i].path, &st) && S_ISCHR(st.st_mode);
        cJSON_AddStringToObject(item, "name", ports[i].name);
        cJSON_AddStringToObject(item, "path", ports[i].path);
        cJSON_AddBoolToObject(item, "available", available);
        cJSON_AddBoolToObject(item, "allowed", listed(ports[i].path));
        cJSON_AddItemToArray(out, item);
    }
    return out;
}
cJSON *serial_ports_paths(void)
{
    cJSON *out = cJSON_CreateArray();
    if (getenv("GW_PLUGIN_SERIAL_PORTS")) {
        char *copy = strdup(getenv("GW_PLUGIN_SERIAL_PORTS")), *saveptr = NULL;
        if (!copy) return out;
        for (char *p = strtok_r(copy, ":", &saveptr); p; p = strtok_r(NULL, ":", &saveptr))
            cJSON_AddItemToArray(out, cJSON_CreateString(p));
        free(copy);
    } else if (count) {
        for (int i = 0; i < count; i++)
            if (!access(ports[i].path, F_OK))
                cJSON_AddItemToArray(out, cJSON_CreateString(ports[i].path));
    } else if (missing) {
        for (int i = 1; i < 16; i++) {
            char path[32];
            snprintf(path, sizeof(path), "/dev/ttyS%d", i);
            if (!access(path, F_OK)) cJSON_AddItemToArray(out, cJSON_CreateString(path));
        }
    }
    return out;
}
