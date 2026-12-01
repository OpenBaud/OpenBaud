/* netman.c — 系统/网络状态快照(只读)
 *
 * 只用 /proc + /sys 只读文件 + getifaddrs(不落配置):
 *  - /proc/uptime /proc/loadavg /proc/meminfo
 *  - /sys/class/thermal/thermal_zone0/temp (退化 zone1)
 *  - /sys/class/net/<if>/operstate + /proc/net/dev 流量计数
 *  - getifaddrs 的 IPv4 地址
 * 此文件只采样。wan.c 管理指定 WAN 默认路由，不修改 lanbridge 隧道。
 */
#include "gw.h"
#include "device.h"
#include <sys/types.h>
#include <ifaddrs.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/statvfs.h>

#define MAX_IF 32
/* 固定输出顺序:已知口在前,未知口按收集顺序排尾 */
static const char *KNOWN[] = { "eth0", "eth1", "usb0", "usb1", "wlan0", "p2p0", "br0", "wg0", "vxlan-lb" };
#define KNOWN_N (sizeof(KNOWN) / sizeof(KNOWN[0]))

typedef struct {
    char name[IFNAMSIZ], ip[INET_ADDRSTRLEN];
    unsigned int flags;
    unsigned long long rx, tx;
    int counters_valid;
} ifent;

static int rd_num(const char *path, double *out)
{
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    double v = 0;
    if (fscanf(f, "%lf", &v) != 1) { fclose(f); return -1; }
    fclose(f);
    *out = v;
    return 0;
}

static void rd_file(const char *path, char *buf, size_t sz)
{
    buf[0] = '\0';
    FILE *f = fopen(path, "re");
    if (!f) return;
    size_t n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = '\0';
    while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r')) buf[--n] = '\0';
}

/* 每次采样只枚举一次地址、读一次流量表,避免每张网卡重复 netlink 查询。 */
static int list_ifs(ifent *ifs, int max)
{
    int n = 0;
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa)) return -1;
    for (const struct ifaddrs *p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_name || strlen(p->ifa_name) >= IFNAMSIZ) continue;
        int i;
        for (i = 0; i < n; i++) if (!strcmp(ifs[i].name, p->ifa_name)) break;
        if (i == n) {
            if (n == max) continue;
            memset(&ifs[n], 0, sizeof(ifs[n]));
            snprintf(ifs[n++].name, IFNAMSIZ, "%s", p->ifa_name);
        }
        ifs[i].flags = p->ifa_flags;
        if (!ifs[i].ip[0] && p->ifa_addr && p->ifa_addr->sa_family == AF_INET) {
            struct sockaddr_in *addr = (struct sockaddr_in *)p->ifa_addr;
            if (addr->sin_addr.s_addr != INADDR_ANY)
                inet_ntop(AF_INET, &addr->sin_addr, ifs[i].ip, sizeof(ifs[i].ip));
        }
    }
    freeifaddrs(ifa);
    return n;
}

static void read_counters(ifent *ifs, int count)
{
    FILE *f = fopen("/proc/net/dev", "re");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        char name[IFNAMSIZ];
        if (sscanf(line, " %15s", name) != 1) continue;
        unsigned long long v[9];
        if (sscanf(colon + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]) != 9) continue;
        for (int i = 0; i < count; i++) if (!strcmp(name, ifs[i].name)) {
            ifs[i].rx = v[0]; ifs[i].tx = v[8]; ifs[i].counters_valid = 1; break;
        }
    }
    fclose(f);
}

static cJSON *if_json(const ifent *iface)
{
    cJSON *it = cJSON_CreateObject();
    cJSON_AddStringToObject(it, "name", iface->name);
    char state[32], path[96];
    snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", iface->name);
    rd_file(path, state, sizeof(state));
    if (!state[0]) snprintf(state, sizeof(state), "unknown");
    /* 软件接口 operstate=unknown 时,只根据内核标志判断 admin up。 */
    else if (!strcmp(state, "unknown"))
        snprintf(state, sizeof(state), "%s", (iface->flags & IFF_UP) ? "up" : "down");
    cJSON_AddStringToObject(it, "state", state);
    cJSON_AddStringToObject(it, "ip", iface->ip);
    if (iface->counters_valid) {
        cJSON_AddNumberToObject(it, "rxB", (double)iface->rx);
        cJSON_AddNumberToObject(it, "txB", (double)iface->tx);
    } else {
        cJSON_AddNullToObject(it, "rxB"); cJSON_AddNullToObject(it, "txB");
    }
    return it;
}

cJSON *netman_snapshot(void)
{
    cJSON *o = cJSON_CreateObject();
    double v;

    if (rd_num("/proc/uptime", &v) == 0) cJSON_AddNumberToObject(o, "uptime", v);
    if (rd_num("/proc/loadavg", &v) == 0) cJSON_AddNumberToObject(o, "load1", v);

    double total = 0, avail = 0;
    FILE *mi = fopen("/proc/meminfo", "re");
    if (mi) {
        char line[256];
        while (fgets(line, sizeof(line), mi)) {
            if (sscanf(line, "MemTotal: %lf", &v) == 1) total = v;
            else if (sscanf(line, "MemAvailable: %lf", &v) == 1) avail = v;
        }
        fclose(mi);
    }
    cJSON *mem = cJSON_CreateObject();
    cJSON_AddNumberToObject(mem, "totalKb", total);
    cJSON_AddNumberToObject(mem, "availKb", avail);
    cJSON_AddItemToObject(o, "mem", mem);

    const char *upload_dir = getenv("GW_UPLOAD_DIR");
    if (!upload_dir || !*upload_dir) upload_dir = "/usr/local/gw-agent/uploads";
    struct statvfs disk;
    if (statvfs(upload_dir, &disk) == 0) {
        cJSON *space = cJSON_CreateObject();
        cJSON_AddNumberToObject(space, "totalBytes", (double)disk.f_blocks * disk.f_frsize);
        cJSON_AddNumberToObject(space, "availBytes", (double)disk.f_bavail * disk.f_frsize);
        cJSON_AddItemToObject(o, "storage", space);
    }

    for (int z = 0; z < 2; z++) {
        char p[96];
        snprintf(p, sizeof(p), "/sys/class/thermal/thermal_zone%d/temp", z);
        if (rd_num(p, &v) == 0) { cJSON_AddNumberToObject(o, "tempC", v / 1000.0); break; }
    }

    char hn[96];
    rd_file("/etc/hostname", hn, sizeof(hn));
    cJSON_AddStringToObject(o, "host", hn[0] ? hn : "unknown");

    ifent ifs[MAX_IF];
    int n = list_ifs(ifs, MAX_IF);
    cJSON_AddBoolToObject(o, "available", n >= 0);
    if (n < 0) n = 0;
    read_counters(ifs, n);
    int link_online = 0;
    for (int i = 0; i < n; i++)
        if ((ifs[i].flags & IFF_UP) && (ifs[i].flags & IFF_RUNNING) &&
            !(ifs[i].flags & IFF_LOOPBACK) && ifs[i].ip[0]) link_online = 1;
    cJSON_AddBoolToObject(o, "linkOnline", link_online); /* 有链路和 IPv4,不表示互联网可达 */
    cJSON_AddItemToObject(o, "wan", wan_snapshot());
    int done[MAX_IF];
    memset(done, 0, sizeof(done));

    cJSON *arr = cJSON_CreateArray();
    /* 先按已知序,再补未知 */
    for (size_t k = 0; k < KNOWN_N; k++) {
        for (int i = 0; i < n; i++) {
            if (!done[i] && !strcmp(ifs[i].name, KNOWN[k])) {
                done[i] = 1;
                cJSON_AddItemToArray(arr, if_json(&ifs[i]));
                break;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        if (!done[i]) cJSON_AddItemToArray(arr, if_json(&ifs[i]));
    }
    cJSON_AddItemToObject(o, "ifs", arr);
    return o;
}
