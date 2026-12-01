/* TP1608P/TP1708P 采集卡 - Modbus RTU 8 通道浮点轮询读取。
 * 请求: [站号] 03 0000 0010 CRC              (读 0x0000-0x000F 共 16 寄存器 = 8 个 float)
 * 响应: [站号] 03 20 <32 字节 ABCD 大端> CRC  (文档中"10"为寄存器个数, Modbus 字节数为 0x20)
 */
#define GW_PLUGIN_IMPLEMENTATION
#include "gw_plugin.h"

#define RXCAP 96

static int ch;                 /* 串口通道句柄, 0 表示未打开 */
static unsigned awaiting;      /* 已发出请求, 等待响应 */
static unsigned station = 1;   /* Modbus 从站地址 */
static unsigned pollms = 10000;
static gw_u8 rx[RXCAP];
static unsigned rxlen;
static unsigned okCount, errCount;

static char latest[600];
static unsigned hasLatest;

/* ---------- Modbus CRC16 ---------- */
static unsigned crc16(const gw_u8 *p, unsigned n)
{
    unsigned crc = 0xFFFF;
    for (unsigned i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 1u)
                crc = (crc >> 1) ^ 0xA001u;
            else
                crc >>= 1;
        }
    }
    return crc & 0xFFFFu;
}

/* ---------- 有界字符串拼接 ---------- */
static void app(char *o, unsigned cap, unsigned *n, const char *s)
{
    while (*s && *n + 1 < cap)
        o[(*n)++] = *s++;
}

static void appu(char *o, unsigned cap, unsigned *n, unsigned v)
{
    char t[12];
    unsigned k = 0;
    if (v == 0) {
        t[k++] = '0';
    } else {
        while (v > 0) {
            t[k++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    while (k > 0 && *n + 1 < cap)
        o[(*n)++] = t[--k];
}

/* float -> JSON 数字, 0.0001 分辨率并去掉多余 0。非有限值输出 null。 */
static void appf(char *o, unsigned cap, unsigned *n, float v)
{
    if (!(v == v) || v > 1.0e9f || v < -1.0e9f) {
        app(o, cap, n, "null");
        return;
    }
    unsigned neg = 0;
    if (v < 0) { neg = 1; v = -v; }
    unsigned long ip = (unsigned long)v;
    float frac = v - (float)ip;
    unsigned long fp = (unsigned long)(frac * 10000.0f + 0.5f);
    if (fp >= 10000u) { fp -= 10000u; ip += 1u; }
    if (neg && (ip != 0 || fp != 0))
        app(o, cap, n, "-");
    appu(o, cap, n, (unsigned)ip);
    if (fp != 0) {
        char d[4];
        for (int i = 3; i >= 0; i--) { d[i] = (char)('0' + (fp % 10u)); fp /= 10u; }
        unsigned last = 4;
        while (last > 0 && d[last - 1] == '0') last--;
        if (*n + 1 < cap) o[(*n)++] = '.';
        for (unsigned i = 0; i < last && *n + 1 < cap; i++) o[(*n)++] = d[i];
    }
}

/* ---------- 发布 8 通道数据 ---------- */
static void publish(const gw_u8 *f)
{
    char o[600];
    unsigned n = 0;
    app(o, sizeof(o), &n, "{\"stationId\":");
    appu(o, sizeof(o), &n, station);
    app(o, sizeof(o), &n, ",\"channels\":[");
    for (unsigned i = 0; i < 8; i++) {
        union { unsigned u; float v; } cv;
        cv.u = ((unsigned)f[i * 4 + 0] << 24) | ((unsigned)f[i * 4 + 1] << 16) |
               ((unsigned)f[i * 4 + 2] << 8) | (unsigned)f[i * 4 + 3];
        if (i) o[n++] = ',';
        appf(o, sizeof(o), &n, cv.v);
    }
    app(o, sizeof(o), &n, "]}");
    o[n] = 0;
    gw_publish(o);
    for (unsigned i = 0; i <= n && i < sizeof(latest); i++)
        latest[i] = o[i];
    hasLatest = 1;
}

/* ---------- 缓冲管理 ---------- */
static void drop1(void)
{
    for (unsigned k = 1; k < rxlen; k++)
        rx[k - 1] = rx[k];
    if (rxlen) rxlen--;
}

static void send_poll(void)
{
    gw_u8 req[8];
    req[0] = (gw_u8)station;
    req[1] = 0x03;
    req[2] = 0x00;
    req[3] = 0x00;
    req[4] = 0x00;
    req[5] = 0x10;
    unsigned c = crc16(req, 6);
    req[6] = (gw_u8)(c & 0xFF);
    req[7] = (gw_u8)(c >> 8);
    if (gw_send(ch, req, 8) >= 0)
        awaiting = 1;
}

static void try_parse(void)
{
    while (rxlen >= 5) {
        if (rx[0] != (gw_u8)station) { drop1(); continue; }
        if (rx[1] == 0x83) {                 /* 异常响应: 站号 83 异常码 CRC */
            unsigned c = crc16(rx, 3);
            if ((c & 0xFF) == rx[3] && (c >> 8) == rx[4]) {
                errCount++;
                gw_log_message("采集卡返回 Modbus 异常码");
                awaiting = 0;
                rxlen = 0;
                return;
            }
            drop1();
            continue;
        }
        if (rx[1] != 0x03) { drop1(); continue; }
        unsigned bc = rx[2];
        if (bc < 4u || bc > 64u || (bc & 3u)) { drop1(); continue; }
        unsigned need = 3u + bc + 2u;
        if (rxlen < need) return;            /* 帧未到齐, 继续等待 */
        unsigned c = crc16(rx, 3u + bc);
        if ((c & 0xFF) != rx[need - 2] || (c >> 8) != rx[need - 1]) {
            drop1();                          /* CRC 错, 滑窗重同步 */
            continue;
        }
        if (bc < 32u) {                       /* 数据不足 8 通道 */
            errCount++;
            gw_log_message("响应数据长度不足 8 通道");
            awaiting = 0;
            rxlen = 0;
            return;
        }
        publish(rx + 3);
        okCount++;
        awaiting = 0;
        rxlen = 0;
        return;
    }
}

static void feed(const gw_u8 *p, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        if (rxlen < RXCAP) {
            rx[rxlen++] = p[i];
        } else {
            drop1();
            rx[rxlen++] = p[i];
        }
        try_parse();
    }
}

/* ---------- 配置 ---------- */
/* SDK configuration is JSON text. Preserve milliseconds rather than using
 * the integer-only gw_number helper for a fractional seconds field. */
static int milliseconds(const char *s, unsigned *out)
{
    unsigned whole = 0, frac = 0, digits = 0, round = 0;
    if (*s < '0' || *s > '9') return -1;
    while (*s >= '0' && *s <= '9') {
        whole = whole * 10u + (unsigned)(*s++ - '0');
        if (whole > 3600u) return -1;
    }
    if (*s == '.') {
        s++;
        if (*s < '0' || *s > '9') return -1;
        while (*s >= '0' && *s <= '9') {
            if (digits < 3) frac = frac * 10u + (unsigned)(*s - '0');
            else if (digits == 3) round = *s >= '5';
            digits++; s++;
        }
    }
    if (*s) return -1;
    while (digits < 3) { frac *= 10u; digits++; }
    unsigned value = whole * 1000u + frac + round;
    if (value < 100u || value > 3600000u) return -1;
    *out = value;
    return 0;
}
static int load_config(void)
{
    char buf[64];
    if (gw_config("stationId", buf, sizeof(buf)) > 0) {
        int v = gw_number(buf);
        if (v >= 1 && v <= 255) station = (unsigned)v;
    }
    if (gw_config("pollSeconds", buf, sizeof(buf)) > 0) {
        if (milliseconds(buf, &pollms)) return -1;
    }
    return 0;
}

static void open_device(void)
{
    ch = gw_open("device");
    if (ch < 0) {
        ch = 0;
        gw_log_message("串口暂不可用，3秒后重试");
        gw_after(3000);
    }
}

/* ---------- 回调 ---------- */
GW_EXPORT("gw_start") int gw_start(void)
{
    if (load_config()) return -1;
    open_device();
    awaiting = 0;
    rxlen = 0;
    return 0;
}

GW_EXPORT("gw_event") int gw_event(int event, int handle, int length)
{
    if (event == GW_CONNECTED) {
        if (handle == ch) {
            gw_log_message("");
            rxlen = 0;
            awaiting = 0;
            send_poll();
            gw_after(pollms);
        }
        return 0;
    }
    if (event == GW_DATA) {
        if (handle == ch)
            feed((const gw_u8 *)gw_input, (unsigned)length);
        return 0;
    }
    if (event == GW_CLOSED) {
        if (handle == ch) {
            ch = 0;
            awaiting = 0;
            rxlen = 0;
            gw_log_message("串口断开, 正在重连");
            gw_after(3000);
        }
        return 0;
    }
    if (event == GW_TIMER) {
        if (ch <= 0) {
            open_device();
            return 0;
        }
        if (awaiting) {
            errCount++;
            gw_log_message("采样超时: 采集卡未响应");
        }
        awaiting = 0;
        rxlen = 0;
        send_poll();
        gw_after(pollms);
        return 0;
    }
    return 0;
}

GW_EXPORT("gw_call") int gw_call(int length)
{
    (void)length;
    if (hasLatest) {
        gw_reply(latest);
    } else {
        char o[128];
        unsigned n = 0;
        app(o, sizeof(o), &n, "{\"hasData\":false,\"errors\":");
        appu(o, sizeof(o), &n, errCount);
        app(o, sizeof(o), &n, ",\"ok\":");
        appu(o, sizeof(o), &n, okCount);
        app(o, sizeof(o), &n, "}");
        o[n] = 0;
        gw_reply(o);
    }
    return 0;
}

GW_EXPORT("gw_stop") int gw_stop(void)
{
    gw_close(ch);
    ch = 0;
    return 0;
}
