/* httpd.c — 受限 HTTP server + SSE(参照文档 §8.2-§8.4)
 *
 * 红线(§8.3)逐条落实:
 *  - 路由白名单: /、app.js、style.css 与 api 下固定路径,前端资源构建期内嵌,无 CGI/动态路径/目录列表
 *  - 请求头/体各上限 64KB,URL < 192B,超限 431/413/414
 *  - SSE 每浏览器 IP 限 8 条;慢消费者缓冲 >1MB 直接踢
 *  - API uses X-GW-Token. Native EventSource uses a short-lived stream ticket.
 * 实现要点(§8.4):单线程 epoll + 非阻塞 IO;非 SSE 连接应答后即关(Connection: close);
 * SSE 连接挂事件表,epollout 驱动;15s keepalive 注释帧;广播经有界队列 + eventfd 转交主线程。
 * 本模块不碰 codex 管道 —— 一切经 cx_* facade 与 cx_state_now()(模块边界)。
 */
#include "gw.h"
#include "buttons.h"
#include "board_io.h"
#include "serial_ports.h"
#include "plugins.h"
#include "plugin_files.h"
#include "web_assets.h"
#include "api_keys.h"
#include "uploads.h"
#include "file_delivery.h"
#include "disk.h"
#include "settings.h"
#include "model_probe.h"
#include "lanbridge.h"
#include "permissions.h"
#include "net_setup.h"
#include "recovery.h"
#include "platform_setup.h"
#include "installer.h"
#include "history.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/signalfd.h>
#include <signal.h>
#include <stdatomic.h>
#include <ctype.h>
#include <limits.h>
#include <openssl/crypto.h>

#define MAX_CLIENTS 64
#define HEAD_MAX   (64 * 1024)
#define BODY_MAX   (64 * 1024)
#define IN_MAX     (HEAD_MAX + BODY_MAX)
#define OUT_MAX    (1 << 21)     /* 2MB 响应上限(历史 items) */
#define SSE_BUF_MAX (1 << 20)    /* SSE 每连接缓冲上限,超过即踢 */
#define SSE_PER_IP 8
#define URL_MAX    192
#define TARGET_MAX 2048 /* Bounded percent-encoded pagination cursors. */
#define KEEPALIVE_SEC 15

enum { CST_HEAD = 0, CST_BODY, CST_SSE, CST_WAIT, CST_RESP, CST_FILE, CST_DISK };
enum { P_LIST = 1, P_ITEMS, P_NEW, P_TURN, P_DELETE, P_APPROVAL, P_PLUGIN_NEW, P_HARDWARE_CHECK };
enum { IO_GET, IO_READ, IO_CREATE, IO_CHUNK, IO_FINISH, IO_DELETE, IO_TURN, IO_HISTORY, IO_RESULTS, IO_PREPARE_DELETE, IO_HARDWARE, IO_MODEL, IO_PERMISSIONS, IO_RECOVERY, IO_INSTALL, IO_INSTALL_CHUNK, IO_PLUGIN, IO_PLUGIN_THREAD, IO_PLUGIN_MCP, IO_LANBRIDGE, IO_PUBLISH, IO_LIBRARY, IO_RELEASE_FILES, IO_HIST, IO_APPS, IO_AUTH, IO_GATEWAY_UPDATE, IO_API_KEYS };

typedef struct {
    int fd;
    int state;
    int pending, read_closed;
    size_t headlen, bodylen;
    uint64_t cookie;
    long long deadline;
    int kick;               /* SSE 慢消费者,主循环收尸 */
    char ip[64];
    char in[IN_MAX]; size_t inlen;
    char *out; size_t outlen, outpos, outcap, out_limit;
    char *catalog_body;
    size_t catalog_size, catalog_pos;
    int io_pending;
    char file_id[URL_MAX];
    size_t file_offset;
    size_t file_size;
    char pending_thread[80];
    int app_scope;          /* this request carries an app's read-only credential (docs/95 §6) */
} client;
static void queue_io(client *, int, const char *, const void *, size_t, size_t);

static client CL[MAX_CLIENTS];
/* The storage thread reserves space for one maximum wire result before building
 * a catalog, then keeps only the actual bytes until the HTTP owner releases it. */
#define CATALOG_WIRE_BUDGET (PLUGIN_RESPONSE_MAX + 32u * 1024u * 1024u)
static pthread_mutex_t catalog_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t catalog_bytes;
static size_t output_bytes; /* epoll owner, general output buffers */
static int catalog_reserve(void)
{
    pthread_mutex_lock(&catalog_lock);
    int room = PLUGIN_RESPONSE_MAX <= CATALOG_WIRE_BUDGET - catalog_bytes;
    if (room) catalog_bytes += PLUGIN_RESPONSE_MAX;
    pthread_mutex_unlock(&catalog_lock);
    return room;
}
static void catalog_release(size_t bytes)
{
    if (!bytes) return;
    pthread_mutex_lock(&catalog_lock);
    catalog_bytes -= bytes;
    pthread_mutex_unlock(&catalog_lock);
}
static int epfd = -1, lfd = -1, wfd = -1;  /* eventfd:广播线程写,主循环读 */
static int timer_fd = -1, signal_fd = -1;
static long long heartbeat_at;
static uint64_t next_cookie = 100;
static cJSON *telemetry_cache;
/* Attachment references and a card claim belong to the submission until Codex
 * acknowledges or rejects it, even if the browser socket has closed. */
static struct {
    uint64_t cookie;
    long long rpc_deadline, retry_at;
    char thread[80], added[GW_FILES_MAX][33], message[1024];
    char card_id[65], card_request[65];
    int count, status;
    disk_job rollback;
} turn_submission;
/* HTTP-thread-owned replay cache; connector has at most four pending approvals. */
static struct { cJSON *data; long long deadline; } approval_cache[4];
/* Owned by the HTTP thread. Each ticket opens only one event stream. */
#define SSE_TICKET_TTL_MS 30000
static struct { char key[GW_SECURITY_ID_LEN + 1]; long long expires; } sse_tickets[MAX_CLIENTS];
static int auth_change_pending;

/* 生产者仅投递消息,所有 socket/客户端缓冲都归 HTTP 线程。
 * 溢出显式终止受影响请求/流,不会让已受理的 RPC 永远悬挂。 */
#define BUS_MAX_BYTES (8 * 1024 * 1024)
#define BUS_MAX_COUNT 256
typedef struct bus_message {
    struct bus_message *next;
    uint64_t cookie;
    int status;
    char event[64];
    char json[];
} bus_message;
static struct {
    pthread_mutex_t lock;
    bus_message *head, *tail;
    size_t bytes;
    int count, overflow, closed;
} bus = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void bus_post(uint64_t cookie, int status, const char *event, const char *json)
{
    if (!json) json = "{}";
    size_t len = strlen(json) + 1;
    pthread_mutex_lock(&bus.lock);
    if (bus.closed) { pthread_mutex_unlock(&bus.lock); return; }
    if (len > OUT_MAX || bus.count >= BUS_MAX_COUNT || len > BUS_MAX_BYTES - bus.bytes) {
        bus.overflow = 1;
    } else {
        bus_message *m = malloc(sizeof(*m) + len);
        if (!m) bus.overflow = 1;
        else {
            m->next = NULL; m->cookie = cookie; m->status = status;
            snprintf(m->event, sizeof(m->event), "%s", event ? event : "");
            memcpy(m->json, json, len);
            if (bus.tail) bus.tail->next = m; else bus.head = m;
            bus.tail = m; bus.count++; bus.bytes += len;
        }
    }
    if (wfd >= 0) gw_wake(wfd);
    pthread_mutex_unlock(&bus.lock);
}

void httpd_broadcast(const char *event, const char *json)
{
    bus_post(0, 0, event, json);
}

void httpd_complete(uint64_t cookie, int status, const char *json)
{
    bus_post(cookie, status, NULL, json);
}

/* ── 小工具 ── */

static const char *state_str(cx_state_t s)
{
    switch (s) {
    case CXS_DEAD:         return "dead";
    case CXS_INIT:         return "init";
    case CXS_READY:        return "ready";
    case CXS_TURN_RUNNING: return "turn_running";
    }
    return "unknown";
}

/* ── 客户端生命周期 ── */

static void cl_free(client *c)
{
    disk_watch((size_t)(c - CL), 0);
    if (c->fd >= 0) { epoll_ctl(epfd, EPOLL_CTL_DEL, c->fd, NULL); close(c->fd); }
    output_bytes -= c->outcap;
    free(c->out);
    if (c->catalog_body) {
        free(c->catalog_body);
        catalog_release(c->catalog_size + 1);
    }
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static int sse_count_for_ip(const char *ip)
{
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (CL[i].fd >= 0 && !CL[i].kick && CL[i].state == CST_SSE && !strcmp(CL[i].ip, ip)) n++;
    return n;
}

/* out 缓冲追加(失败=-1 表示超限) */
static int cl_append(client *c, const void *buf, size_t n)
{
    if (c->outpos) {
        memmove(c->out, c->out + c->outpos, c->outlen - c->outpos);
        c->outlen -= c->outpos; c->outpos = 0;
    }
    size_t limit=c->out_limit?c->out_limit:OUT_MAX;
    if (c->outlen>limit||n>limit-c->outlen) return -1;
    if (!n) return 0;
    if (c->outlen + n > c->outcap) {
        size_t cap = c->outcap ? c->outcap : 4096;
        while (cap < c->outlen + n) cap *= 2;
        /* Keep a small reply available per client even when bulk output is full. */
        if (cap > 4096 && output_bytes + cap - c->outcap > PLUGIN_RESPONSE_MAX) return -1;
        char *grown = realloc(c->out, cap);
        if (!grown) return -1;
        output_bytes += cap - c->outcap;
        c->out = grown; c->outcap = cap;
    }
    memcpy(c->out + c->outlen, buf, n);
    c->outlen += n;
    return 0;
}

static int cl_interest(client *c, int writing)
{
    struct epoll_event ev = {.data.u64 = c->cookie};
    if (!c->read_closed) ev.events |= EPOLLIN | EPOLLRDHUP;
    if (writing) ev.events |= EPOLLOUT;
    return epoll_ctl(epfd, EPOLL_CTL_MOD, c->fd, &ev);
}

static int cl_flush(client *c)
{
    size_t budget = 256 * 1024;
    while ((c->outpos < c->outlen || c->catalog_pos < c->catalog_size) && budget) {
        int header = c->outpos < c->outlen;
        const char *buf = header ? c->out : c->catalog_body;
        size_t *pos = header ? &c->outpos : &c->catalog_pos;
        size_t len = (header ? c->outlen : c->catalog_size) - *pos;
        if (len > budget) len = budget;
        ssize_t n = send(c->fd, buf + *pos, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) { *pos += (size_t)n; budget -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return cl_interest(c, 1);
        return -1;
    }
    if (c->outpos < c->outlen || c->catalog_pos < c->catalog_size) return cl_interest(c, 1);
    c->outlen = c->outpos = 0;
    if (c->state == CST_FILE) {
        if (c->file_offset < c->file_size) {
            if (!c->io_pending) queue_io(c, IO_READ, c->file_id, NULL, 0, c->file_offset);
            return cl_interest(c, 0);
        }
    }
    if (c->state != CST_SSE) c->kick = 1;
    return cl_interest(c, 0);
}

/* 下列函数仅 HTTP owner 调用。 */
static void sse_raw(const char *s)
{
    size_t n = strlen(s);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client *c = &CL[i];
        if (c->fd < 0 || c->state != CST_SSE || c->kick) continue;
        if (c->outlen - c->outpos + n > SSE_BUF_MAX || cl_append(c, s, n)) c->kick = 1;
    }
}

static void sse_event(const char *event, const char *json)
{
    size_t len = strlen(event) + strlen(json) + 20;
    char *frame = malloc(len);
    if (!frame) { for (int i = 0; i < MAX_CLIENTS; i++) if (CL[i].state == CST_SSE) CL[i].kick = 1; return; }
    snprintf(frame, len, "event: %s\ndata: %s\n\n", event, json);
    sse_raw(frame); free(frame);
}

/* ── 应答构造 ── */

static int respond_head(client *c, int code, const char *ctype, size_t blen)
{
    char head[512];
    const char *reason = "OK";
    switch (code) {
    case 400: reason = "Bad Request"; break;
    case 401: reason = "Unauthorized"; break;
    case 404: reason = "Not Found"; break;
    case 405: reason = "Method Not Allowed"; break;
    case 409: reason = "Conflict"; break;
    case 413: reason = "Payload Too Large"; break;
    case 414: reason = "URI Too Long"; break;
    case 429: reason = "Too Many Requests"; break;
    case 431: reason = "Request Header Fields Too Large"; break;
    case 500: reason = "Internal Server Error"; break;
    case 408: reason = "Request Timeout"; break;
    case 502: reason = "Bad Gateway"; break;
    case 504: reason = "Gateway Timeout"; break;
    case 503: reason = "Service Unavailable"; break;
    }
    int hn = snprintf(head, sizeof(head),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Connection: close\r\nCache-Control: no-store\r\n%s\r\n",
        code, reason, ctype, blen,
        !strncmp(ctype, "text/html", 9) ? "Content-Security-Policy: frame-ancestors 'none'\r\nX-Frame-Options: DENY\r\n" : "");
    c->state = CST_RESP;
    c->deadline = gw_now_ms() + 30000;
    size_t limit=c->out_limit?c->out_limit:OUT_MAX;
    return blen > limit - (size_t)hn || cl_append(c, head, (size_t)hn);
}
static void respond(client *c, int code, const char *ctype, const void *body, size_t blen)
{
    if (respond_head(c, code, ctype, blen) || (blen && cl_append(c, body, blen))) c->kick = 1;
}

static void respond_json_str(client *c, int code, const char *json)
{
    respond(c, code, "application/json; charset=utf-8", json, strlen(json));
}

static void respond_json(client *c, int code, cJSON *obj)
{
    char *s = cJSON_PrintUnformatted(obj);
    respond_json_str(c, code, s ? s : "{}");
    if (s) cJSON_free(s);
}

static void respond_error(client *c, int code, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", msg);
    respond_json(c, code, o);
    cJSON_Delete(o);
}

static void respond_turn_rejected(client *c, int status, const char *message)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "error", message);
    cJSON_AddBoolToObject(body, "turnRejected", 1);
    respond_json(c, status, body);
    cJSON_Delete(body);
}

/* ── 内嵌静态资源 ── */

/* GET uses weak comparison, including lists and quoted tags containing commas.
 * Work is bounded by HEAD_MAX; request bytes need not be NUL terminated. */
static int asset_not_modified(const client *c, const char *etag)
{
    const char *line = c->in, *limit = c->in + c->headlen;
    size_t etag_len = strlen(etag);
    while (line < limit) {
        const char *end = memchr(line, '\n', (size_t)(limit - line));
        if (!end) break;
        const char *next = end + 1;
        if (end > line && end[-1] == '\r') end--;
        if (end - line >= 14 && !strncasecmp(line, "If-None-Match:", 14)) {
            const char *p = line + 14;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
            while (end > p && (end[-1] == ' ' || end[-1] == '\t')) end--;
            if (end - p == 1 && *p == '*') return 1;
            int matched = 0;
            while (p < end) {
                while (p < end && (*p == ' ' || *p == '\t' || *p == ',')) p++;
                if (p == end) break;
                if (end - p >= 2 && p[0] == 'W' && p[1] == '/') p += 2;
                if (p == end || *p++ != '"') { matched = 0; break; }
                const char *tag = p;
                while (p < end && *p != '"') p++;
                if (p == end) { matched = 0; break; }
                int same = (size_t)(p - tag) == etag_len && !memcmp(tag, etag, etag_len);
                p++;
                while (p < end && (*p == ' ' || *p == '\t')) p++;
                if (p < end && *p != ',') { matched = 0; break; }
                matched |= same;
            }
            if (matched) return 1;
        }
        line = next;
    }
    return 0;
}

static void serve_static(client *c, const char *fname, const char *ctype)
{
    (void)ctype;
    const web_asset *asset = web_asset_lookup(fname);
    if (!asset) {
        respond_error(c, 404, "file not found");
        return;
    }
    if (!strcmp(fname, "index.html")) {
        respond(c, 200, asset->ctype, asset->data, asset->len);
        return;
    }
    char date[64], head[512];
    time_t now = time(NULL);
    struct tm utc;
    if (!gmtime_r(&now, &utc) ||
        !strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &utc)) {
        respond(c, 200, asset->ctype, asset->data, asset->len);
        return;
    }
    int unchanged = asset_not_modified(c, asset->etag);
    int hn = snprintf(head, sizeof(head),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: public, no-cache\r\nETag: \"%s\"\r\nDate: %s\r\n"
        "Connection: close\r\n\r\n",
        unchanged ? "304 Not Modified" : "200 OK", asset->ctype, asset->len,
        asset->etag, date);
    c->state = CST_RESP;
    c->deadline = gw_now_ms() + 30000;
    /* A 304 carries no body; Content-Length describes the 200 representation. */
    if (hn < 0 || (size_t)hn >= sizeof(head) ||
        (!unchanged && asset->len > OUT_MAX - (size_t)hn) ||
        cl_append(c, head, (size_t)hn) ||
        (!unchanged && cl_append(c, asset->data, asset->len))) c->kick = 1;
}

/* ── API 路径解析 ──
 * seg[0]=/  seg[1]=api  seg[2..]=成员;最多 4 个成员 */

static int split_path(const char *path, char out[5][URL_MAX])
{
    for (int i = 0; i < 5; i++) out[i][0] = '\0';
    char tmp[URL_MAX];
    size_t length = strlen(path);
    if (length >= sizeof(tmp)) return -1;
    memcpy(tmp, path, length + 1);
    int n = 0;
    char *save = NULL, *tok = strtok_r(tmp, "/", &save);
    while (tok && n < 5) {
        /* 安全:禁止 .. 与隐藏段 */
        if (!strcmp(tok, "..")) return -1;
        snprintf(out[n++], URL_MAX, "%s", tok);
        tok = strtok_r(NULL, "/", &save);
    }
    return n;
}

/* Decode one bounded query value. Reject duplicates, malformed escapes and NUL. */
static int query_value(const char *qs, const char *key, char *out, size_t cap)
{
    size_t keylen = strlen(key); int found = 0; out[0] = 0;
    for (const char *p = qs; p && *p;) {
        const char *end = strchr(p, '&'); if (!end) end = p + strlen(p);
        if ((size_t)(end-p) > keylen && !strncmp(p, key, keylen) && p[keylen] == '=') {
            if (found++) return -1;
            size_t n = 0;
            for (const char *v = p + keylen + 1; v < end; v++) {
                unsigned char ch = (unsigned char)*v;
                if (ch == '%') {
                    if (end-v < 3 || !isxdigit((unsigned char)v[1]) || !isxdigit((unsigned char)v[2])) return -1;
                    char hex[3] = {v[1], v[2], 0}; ch = (unsigned char)strtoul(hex, NULL, 16); v += 2;
                } else if (ch == '+') ch = ' ';
                if (ch < 32 || ch == 127 || n+1 >= cap) return -1;
                out[n++] = (char)ch;
            }
            out[n] = 0;
        }
        p = *end ? end+1 : NULL;
    }
    return found;
}

static int use_sse_ticket(const char *qs)
{
    char key[GW_SECURITY_ID_LEN + 1];
    if (query_value(qs, "ticket", key, sizeof(key)) != 1 || !gw_valid_security_id(key)) return 0;
    long long now = gw_now_ms();
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        if (sse_tickets[i].expires <= now || strcmp(sse_tickets[i].key, key)) continue;
        sse_tickets[i].expires = 0;
        return 1;
    }
    return 0;
}

static void create_sse_ticket(client *c)
{
    size_t slot = 0;
    long long now = gw_now_ms();
    while (slot < MAX_CLIENTS && sse_tickets[slot].expires > now) slot++;
    if (slot == MAX_CLIENTS || gw_random_id(sse_tickets[slot].key)) {
        respond_error(c, 503, "事件连接暂时不可用，请稍后重试");
        return;
    }
    cJSON *result = cJSON_CreateObject();
    if (!result || !cJSON_AddStringToObject(result, "ticket", sse_tickets[slot].key)) {
        cJSON_Delete(result);
        respond_error(c, 503, "事件连接暂时不可用，请稍后重试");
        return;
    }
    sse_tickets[slot].expires = now + SSE_TICKET_TTL_MS;
    respond_json(c, 200, result);
    cJSON_Delete(result);
}

static cJSON *page_params(const char *qs)
{
    char cursor[GW_CURSOR_MAX+1], search[GW_SEARCH_MAX+1];
    if (query_value(qs, "cursor", cursor, sizeof(cursor)) < 0 ||
        query_value(qs, "search", search, sizeof(search)) < 0) return NULL;
    cJSON *p = cJSON_CreateObject();
    if (cursor[0]) cJSON_AddStringToObject(p, "cursor", cursor);
    if (search[0]) cJSON_AddStringToObject(p, "searchTerm", search);
    return p;
}

static int copy_cursor(cJSON *dst, const cJSON *src)
{
    const cJSON *cursor = cJSON_GetObjectItem(src, "nextCursor");
    if (cursor && !cJSON_IsNull(cursor) && (!cJSON_IsString(cursor) || strlen(cursor->valuestring) > GW_CURSOR_MAX)) return -1;
    if (cJSON_IsString(cursor) && cursor->valuestring[0]) cJSON_AddStringToObject(dst, "nextCursor", cursor->valuestring);
    else cJSON_AddNullToObject(dst, "nextCursor");
    return 0;
}

/* header 里查 X-GW-Token */
static int header_has_token(const char *head, size_t headlen)
{
    if (!g_token[0]) return 1;
    const char *p = head, *end = head + headlen;
    while (p + 12 <= end) {
        p = memchr(p, '\n', (size_t)(end - p));
        if (!p) break;
        p++;
        if (p + 12 > end) break;
        if (!strncasecmp(p, "x-gw-token:", 11)) {
            const char *v = p + 11;
            while (v < end && (*v == ' ' || *v == '\t')) v++;
            size_t tl = strlen(g_token);
            return (size_t)(end - v) >= tl && !CRYPTO_memcmp(v, g_token, tl) &&
                   (v + tl >= end || v[tl] == '\r' || v[tl] == '\n');
        }
    }
    return 0;
}

/* An app's read-only credential in X-GW-Token (header only, never the SSE query). */
static int header_readonly_token(const char *head, size_t headlen)
{
    const char *p = head, *end = head + headlen;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) break;
        p = nl + 1;
        if (end - p < 11 || strncasecmp(p, "x-gw-token:", 11)) continue;
        const char *v = p + 11, *e;
        while (v < end && (*v == ' ' || *v == '\t')) v++;
        for (e = v; e < end && *e != '\r' && *e != '\n'; e++) {}
        size_t length = (size_t)(e - v);
        return api_key_matches(v, length) || (disk_apps && disk_apps->token(v, length));
    }
    return 0;
}
/* What an app credential may do: read device values (plugins "variables", checked with the body) and
 * device history. Everything else - conversations, settings, writes, exports, /api/apps - is refused. */
static int app_route_allowed(const char *method, int segn, char seg[5][URL_MAX])
{
    if (segn < 2 || strcmp(seg[0], "api")) return 0;
    if (!strcmp(method, "GET"))
        return (segn == 3 && !strcmp(seg[1], "history") && (!strcmp(seg[2], "status") || !strcmp(seg[2], "datasets"))) ||
               (segn == 5 && !strcmp(seg[1], "history") && !strcmp(seg[2], "datasets") && !strcmp(seg[4], "series"));
    if (!strcmp(method, "POST"))
        return (segn == 3 && !strcmp(seg[1], "history") && (!strcmp(seg[2], "latest") || !strcmp(seg[2], "query"))) ||
               (segn == 2 && !strcmp(seg[1], "plugins"));
    return 0;
}

/* ── API 处理:请求入队后立即返回事件循环 ── */

static const char *jstr_of(const cJSON *o, const char *k)
{
    const cJSON *it = cJSON_GetObjectItem(o, k);
    if (!it || !cJSON_IsString(it)) return "";
    return it->valuestring;
}

static const char *body_str(client *c, size_t *len)
{
    if (!c->headlen || c->inlen < c->headlen + c->bodylen) return NULL;
    *len = c->bodylen;
    return c->in + c->headlen;
}

/* 0.153 thread/items/list 的 item 是 camelCase,与本程序直播 SSE 的
 * snake_case 不一致。历史渲染(前端 historyRow)只认 snake_case,
 * 故在出口处归一化。字段映射(147 实测):
 *   userMessage{content:[{text}]}        → user_message{input:[{text}]}
 *   agentMessage{text}                   → agent_message{text}
 *   reasoning{content:[字符串,…]}        → reasoning{content:[{text}]}   ← 纯字符串也要包成对象,前端 textBlocks 才读得到
 *   commandExecution{command,status,     → command_execution{command,status,output:[{text:aggregatedOutput}]}
 *                    aggregatedOutput}
 */
/* Attached plugin devices come back as references too: id, name and plugin. */
static void device_resources(const char *json, cJSON *out)
{
    cJSON *root = cJSON_Parse(json); const cJSON *d;
    cJSON_ArrayForEach(d, cJSON_GetObjectItemCaseSensitive(root, "devices")) {
        if (cJSON_GetArraySize(out) >= GW_HISTORY_REFS_MAX) break;
        cJSON *o = cJSON_CreateObject(); const cJSON *n = cJSON_GetObjectItemCaseSensitive(d, "pointCount");
        cJSON_AddStringToObject(o, "kind", "device"); cJSON_AddStringToObject(o, "instanceId", jstr_of(d, "instanceId"));
        cJSON_AddStringToObject(o, "name", jstr_of(d, "name")); cJSON_AddStringToObject(o, "plugin", jstr_of(d, "plugin"));
        cJSON_AddNumberToObject(o, "pointCount", cJSON_IsNumber(n) ? n->valuedouble : 0);
        cJSON_AddItemToArray(out, o);
    }
    cJSON_ArrayForEach(d, cJSON_GetObjectItemCaseSensitive(root, "plugins")) {
        if (cJSON_GetArraySize(out) >= GW_HISTORY_REFS_MAX) break;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "kind", "plugin"); cJSON_AddStringToObject(o, "id", jstr_of(d, "pluginId"));
        cJSON_AddStringToObject(o, "name", jstr_of(d, "name")); cJSON_AddStringToObject(o, "version", jstr_of(d, "version"));
        cJSON_AddItemToArray(out, o);
    }
    cJSON_Delete(root);
}
/* Attached gateway apps come back as references: id, name and directory (docs/95 §7). */
static void app_resources(const char *json, cJSON *out)
{
    cJSON *root = cJSON_Parse(json); const cJSON *a;
    cJSON_ArrayForEach(a, cJSON_GetObjectItemCaseSensitive(root, "apps")) {
        if (cJSON_GetArraySize(out) >= GW_HISTORY_REFS_MAX) break;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "kind", "app"); cJSON_AddStringToObject(o, "id", jstr_of(a, "id"));
        cJSON_AddStringToObject(o, "name", jstr_of(a, "name")); cJSON_AddStringToObject(o, "dir", jstr_of(a, "dir"));
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(a, "savedVersion");
        if (cJSON_IsNumber(v)) cJSON_AddNumberToObject(o, "savedVersion", v->valuedouble);
        cJSON_AddItemToArray(out, o);
    }
    cJSON_Delete(root);
}
/* The browser shows attached device history as references, not as the summary text. */
static void history_resources(const char *json, cJSON *out)
{
    cJSON *root = cJSON_Parse(json); const cJSON *r, *s;
    cJSON_ArrayForEach(r, cJSON_GetObjectItemCaseSensitive(root, "references")) {
        if (cJSON_GetArraySize(out) >= GW_HISTORY_REFS_MAX) break;
        cJSON *o = cJSON_CreateObject(), *ids = cJSON_CreateArray(), *names = cJSON_CreateArray();
        cJSON_AddStringToObject(o, "kind", "history");
        cJSON_AddStringToObject(o, "datasetId", jstr_of(r, "datasetId")); cJSON_AddStringToObject(o, "name", jstr_of(r, "device"));
        const cJSON *from = cJSON_GetObjectItemCaseSensitive(r, "fromMs"), *to = cJSON_GetObjectItemCaseSensitive(r, "toMs");
        cJSON_AddNumberToObject(o, "fromMs", cJSON_IsNumber(from) ? from->valuedouble : 0);
        cJSON_AddNumberToObject(o, "toMs", cJSON_IsNumber(to) ? to->valuedouble : 0);
        cJSON_ArrayForEach(s, cJSON_GetObjectItemCaseSensitive(r, "series")) {
            cJSON_AddItemToArray(ids, cJSON_CreateString(jstr_of(s, "seriesId")));
            cJSON *one = cJSON_CreateObject();
            cJSON_AddStringToObject(one, "name", jstr_of(s, "name")); cJSON_AddStringToObject(one, "unit", jstr_of(s, "unit"));
            cJSON_AddItemToArray(names, one);
        }
        cJSON_AddItemToObject(o, "seriesIds", ids); cJSON_AddItemToObject(o, "series", names);
        cJSON_AddItemToArray(out, o);
    }
    cJSON_Delete(root);
}
static cJSON *normalize_history_content(const cJSON *it)
{
    const char *t = jstr_of(it, "type");
    if (!strcmp(t, "userMessage")) {
        cJSON *n = cJSON_CreateObject();
        cJSON_AddStringToObject(n, "type", "user_message");
        cJSON *inp = cJSON_CreateArray();
        cJSON *files = cJSON_CreateArray(), *resources = cJSON_CreateArray();
        gw_file attached[GW_FILES_MAX];int attached_count=0;
        const cJSON *c = cJSON_GetObjectItem(it, "content");
        if (c && cJSON_IsArray(c)) {
            int cnt = cJSON_GetArraySize(c);
            for(int i=0;i<cnt && attached_count<GW_FILES_MAX;i++) {
                const cJSON *x=cJSON_GetArrayItem(c,i);
                if(!strcmp(jstr_of(x,"type"),"localImage") || !strcmp(jstr_of(x,"type"),"mention")) {
                    if(!uploads_from_path(jstr_of(x,"path"),&attached[attached_count])) {
                        cJSON_AddItemToArray(files,uploads_json(&attached[attached_count++]));
                    }
                }
            }
            char *context=uploads_context(attached,attached_count);
            for (int i = 0; i < cnt; i++) {
                const cJSON *x = cJSON_GetArrayItem(c, i);
                const char *txt = cJSON_IsString(x) ? x->valuestring
                    : (cJSON_IsObject(x) ? jstr_of(x, "text") : "");
                if (!txt[0]) continue;
                if (i > 0 && delivery_context_matches(txt)) continue;
                if(context && !strcmp(context,txt))continue;
                if (!strncmp(txt, GW_HISTORY_CONTEXT_PREFIX, strlen(GW_HISTORY_CONTEXT_PREFIX))) {
                    history_resources(txt + strlen(GW_HISTORY_CONTEXT_PREFIX), resources); continue;
                }
                if (!strncmp(txt, GW_DEVICE_CONTEXT_PREFIX, strlen(GW_DEVICE_CONTEXT_PREFIX))) {
                    device_resources(txt + strlen(GW_DEVICE_CONTEXT_PREFIX), resources); continue;
                }
                if (!strncmp(txt, GW_APP_CONTEXT_PREFIX, strlen(GW_APP_CONTEXT_PREFIX))) {
                    app_resources(txt + strlen(GW_APP_CONTEXT_PREFIX), resources); continue;
                }
                cJSON *one = cJSON_CreateObject();
                cJSON_AddStringToObject(one, "text", txt);
                cJSON_AddItemToArray(inp, one);
            }
            free(context);
        }
        cJSON_AddItemToObject(n, "input", inp);
        cJSON_AddItemToObject(n, "attachments", files);
        cJSON_AddItemToObject(n, "resources", resources);
        return n;
    }
    if (!strcmp(t, "reasoning")) {
        cJSON *n = cJSON_CreateObject();
        cJSON_AddStringToObject(n, "type", "reasoning");
        cJSON *cont = cJSON_CreateArray();
        const cJSON *c = cJSON_GetObjectItem(it, "content");
        if (c && cJSON_IsArray(c)) {
            int cnt = cJSON_GetArraySize(c);
            for (int i = 0; i < cnt; i++) {
                const cJSON *x = cJSON_GetArrayItem(c, i);
                const char *txt = cJSON_IsString(x) ? x->valuestring
                    : (cJSON_IsObject(x) ? jstr_of(x, "text") : "");
                if (!txt[0]) continue;
                cJSON *one = cJSON_CreateObject();
                cJSON_AddStringToObject(one, "text", txt);
                cJSON_AddItemToArray(cont, one);
            }
        }
        cJSON_AddItemToObject(n, "content", cont);
        return n;
    }
    if (!strcmp(t, "commandExecution") || !strcmp(t, "commandExecutionError")) {
        cJSON *n = cJSON_CreateObject();
        cJSON_AddStringToObject(n, "type", "command_execution");
        const char *cmd = jstr_of(it, "command");
        cJSON_AddStringToObject(n, "command", cmd[0] ? cmd : jstr_of(it, "scriptPath"));
        cJSON_AddStringToObject(n, "status", jstr_of(it, "status"));
        const char *ao = jstr_of(it, "aggregatedOutput");
        if (cJSON_IsTrue(cJSON_GetObjectItem(it, "outputTruncated")))
            cJSON_AddBoolToObject(n, "outputTruncated", 1);
        if (ao[0]) {
            cJSON *out = cJSON_CreateArray();
            cJSON *one = cJSON_CreateObject();
            cJSON_AddStringToObject(one, "text", ao);
            cJSON_AddItemToArray(out, one);
            cJSON_AddItemToObject(n, "output", out);
        }
        return n;
    }
    if (!strcmp(t, "agentMessage")) {
        cJSON *n = cJSON_CreateObject();
        cJSON_AddStringToObject(n, "type", "agent_message");
        cJSON_AddStringToObject(n, "text", jstr_of(it, "text"));
        return n;
    }
    /* 未知类型原样透传,前端认不得就自然忽略 */
    return cJSON_Duplicate(it, 1);
}

static cJSON *normalize_history_item(const cJSON *it)
{
    cJSON *item = normalize_history_content(it);
    /* Keep protocol identity/phase through the camelCase compatibility adapter. */
    const char *fields[] = {"id", "turnId", "phase"};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(it, fields[i]);
        if (cJSON_IsString(value) && !cJSON_GetObjectItemCaseSensitive(item, fields[i]))
            cJSON_AddStringToObject(item, fields[i], value->valuestring);
    }
    return item;
}


static void turn_reply_error(int status, const char *message)
{
    for (size_t i = 0; i < MAX_CLIENTS; i++) {
        client *c = &CL[i];
        if (c->fd >= 0 && !c->kick && c->state == CST_WAIT && c->pending == P_TURN &&
            c->cookie == turn_submission.cookie) {
            respond_turn_rejected(c, status, message);
            break;
        }
    }
}

static void turn_rollback_run(disk_job *job)
{
    for (int i = 0; i < turn_submission.count; i++) {
        int error = uploads_remove_thread_reference(turn_submission.added[i], turn_submission.thread);
        if (error) job->error = error;
    }
    if (turn_submission.card_id[0]) {
        int error = plugins_cards_feedback_rejected(turn_submission.thread, turn_submission.card_id,
                                                    turn_submission.card_request);
        if (error) {
            gw_log("Rejected turn card feedback cleanup failed (%d)", error);
            job->error = error;
        }
    }
}

static void turn_rollback_complete(disk_job *job)
{
    if (job->error && !turn_submission.card_id[0]) gw_log("Rejected turn attachment cleanup failed (%d)", job->error);
    turn_reply_error(turn_submission.status, turn_submission.message);
}

static void turn_rollback_destroy(disk_job *job)
{
    (void)job;
    memset(&turn_submission, 0, sizeof(turn_submission));
}

static void submit_turn_rollback(long long now)
{
    turn_submission.rollback = (disk_job){.detached=1, .deadline=now+30000,
        .charge=sizeof(turn_submission.rollback), .run=turn_rollback_run,
        .complete=turn_rollback_complete, .destroy=turn_rollback_destroy};
    turn_submission.retry_at = disk_submit(&turn_submission.rollback) ? now+50 : 0;
}

static void reject_turn_submission(int status, const char *message)
{
    turn_submission.rpc_deadline = 0;
    if (!turn_submission.count && !turn_submission.card_id[0]) {
        turn_reply_error(status, message);
        memset(&turn_submission, 0, sizeof(turn_submission));
        return;
    }
    turn_submission.status = status;
    size_t length = strnlen(message, sizeof(turn_submission.message) - 1);
    while (length && ((unsigned char)message[length] & 0xc0) == 0x80) length--;
    memcpy(turn_submission.message, message, length);
    turn_submission.message[length] = '\0';
    submit_turn_rollback(gw_now_ms());
}

static void start_rpc(client *c, int pending, const char *method, const cJSON *params)
{
    c->state = CST_WAIT; c->pending = pending;
    c->deadline = gw_now_ms() + 11000; /* 完成队列异常的最终兜底 */
    int result = cx_request(method, params, 10000, c->cookie);
    if (!result) {
        if (pending == P_TURN) turn_submission.rpc_deadline = c->deadline;
        return;
    }
    int status = 503;
    const char *message = "codex 请求队列忙";
    if (result == CX_REQUEST_TOO_LARGE) { status = 413; message = "codex 请求参数超过长度限制"; }
    else if (result == CX_REQUEST_INVALID) { status = 400; message = "codex 请求参数无效"; }
    else if (result == CX_REQUEST_UNAVAILABLE) message = "codex 未就绪";
    if (pending == P_TURN) reject_turn_submission(status, message);
    else respond_error(c, status, message);
}

/* A connector start can outlive the tab that requested it. All tabs opening
 * the same setup share one start. Bind on the storage worker before a tab is
 * allowed to send the first message. */
typedef struct {
    disk_job job;
    char id[33];
    cJSON *peer, *result;
} plugin_open;
static plugin_open plugin_opens[MAX_CLIENTS];

static int plugin_waiter(const client *c,const plugin_open *opening)
{
    return c->fd>=0 && !c->kick && c->state==CST_WAIT && c->pending==P_PLUGIN_NEW &&
        !strcmp(c->pending_thread,opening->id);
}
static void plugin_open_run(disk_job *job)
{
    plugin_open *opening=(plugin_open *)job;
    job->error=plugins_thread_started(opening->id,opening->peer,&opening->result);
}
static void plugin_open_complete(disk_job *job)
{
    plugin_open *opening=(plugin_open *)job;
    client *first=NULL;
    for(size_t i=0;i<MAX_CLIENTS;i++)if(plugin_waiter(&CL[i],opening)){
        if(!first||CL[i].cookie==job->cookie)first=&CL[i];
    }
    if(!first)return;
    if(opening->result){
        respond_json(first,job->error?job->error:200,opening->result);
        cJSON *bound=cJSON_DetachItemFromObjectCaseSensitive(opening->result,"boundPluginTask");
        if(bound)cJSON_AddItemToObject(opening->result,"pluginTask",bound);
    }else respond_error(first,503,"暂时无法打开插件对话");
    for(size_t i=0;i<MAX_CLIENTS;i++)if(plugin_waiter(&CL[i],opening)){
        if(opening->result)respond_json(&CL[i],job->error?job->error:200,opening->result);
        else respond_error(&CL[i],503,"暂时无法打开插件对话");
    }
}
static void plugin_open_destroy(disk_job *job)
{
    plugin_open *opening=(plugin_open *)job;
    cJSON_Delete(opening->peer);cJSON_Delete(opening->result);
    memset(opening,0,sizeof(*opening));
}
static void start_plugin_rpc(client *c,const char *id,cJSON *params)
{
    plugin_open *slot=NULL;
    long long now=gw_now_ms();
    snprintf(c->pending_thread,sizeof(c->pending_thread),"%s",id);
    for(size_t i=0;i<MAX_CLIENTS;i++){
        plugin_open *o=&plugin_opens[i];
        if(o->id[0]&&!o->peer&&o->job.deadline<=now)plugin_open_destroy(&o->job);
        if(!strcmp(o->id,id)){
            c->pending=P_PLUGIN_NEW;c->state=CST_WAIT;c->deadline=o->job.deadline;
            return;
        }
        if(!o->id[0]&&!slot)slot=o;
    }
    if(!slot){respond_error(c,503,"请稍后再打开插件对话");return;}
    snprintf(slot->id,sizeof(slot->id),"%.32s",id);
    slot->job=(disk_job){.cookie=c->cookie,.detached=1,.deadline=now+11000,
        .run=plugin_open_run,.complete=plugin_open_complete,.destroy=plugin_open_destroy};
    start_rpc(c,P_PLUGIN_NEW,"thread/start",params);
    if(c->state!=CST_WAIT)plugin_open_destroy(&slot->job);
}
static int plugin_open_reply(uint64_t cookie,int status,const char *json)
{
    for(size_t i=0;i<MAX_CLIENTS;i++){
        plugin_open *o=&plugin_opens[i];
        if(o->job.cookie!=cookie||o->peer)continue;
        if(status==200 && (o->peer=cJSON_Parse(json))){
            o->job.deadline=gw_now_ms()+30000;o->job.charge=sizeof(*o)+2*strlen(json);
            for(size_t j=0;j<MAX_CLIENTS;j++)if(plugin_waiter(&CL[j],o))CL[j].deadline=o->job.deadline;
            if(!disk_submit(&o->job))return 1;
        }
        for(size_t j=0;j<MAX_CLIENTS;j++)if(plugin_waiter(&CL[j],o)){
            if(status!=200)respond_json_str(&CL[j],status,json);
            else respond_error(&CL[j],503,"无法保存插件对话，请重试");
        }
        plugin_open_destroy(&o->job);return 1;
    }
    return 0;
}

static void complete_rpc(client *c, int status, const char *json)
{
    if (status != 200) { respond_json_str(c, status, json); return; }
    if (c->pending == P_ITEMS) { queue_io(c, IO_HISTORY, c->pending_thread, json, strlen(json), 0); return; }
    cJSON *data = cJSON_Parse(json);
    if (!data) { respond_error(c, 502, "codex 返回无效 JSON"); return; }
    switch (c->pending) {
    case P_LIST: {
            /* 0.153 实测: {"data":[...]};老版本 "threads"/根数组都认 */
            const cJSON *src = NULL;
            if (data && cJSON_IsArray(data)) src = data;
            else if (data && cJSON_IsObject(data)) {
                src = cJSON_GetObjectItem(data, "data");
                if (!src || !cJSON_IsArray(src)) src = cJSON_GetObjectItem(data, "threads");
            }
            cJSON *o = cJSON_CreateObject();
            cJSON *arr = cJSON_CreateArray();
            cJSON_AddItemToObject(o, "threads", arr);
            cJSON_AddStringToObject(o, "connState", state_str(cx_state_now()));
            if (copy_cursor(o, data)) {
                cJSON_Delete(data); cJSON_Delete(o); respond_error(c, 502, "会话分页游标无效"); return;
            }
            if (src && cJSON_IsArray(src)) {
                const cJSON *e;
                cJSON_ArrayForEach(e, src) {
                    const char *id = jstr_of(e, "id");
                    if (!id[0]) continue;
                    /* 归一化:只吐 {id,title},标题取 name→preview→title→id */
                    const char *t = jstr_of(e, "name");
                    if (!t[0]) t = jstr_of(e, "preview");
                    if (!t[0]) t = jstr_of(e, "title");
                    cJSON *one = cJSON_CreateObject();
                    cJSON_AddStringToObject(one, "id", id);
                    char *title=uploads_title(t);
                    cJSON_AddStringToObject(one, "title", title ? title : t[0] ? t : id);
                    const char *model = jstr_of(e, "model");
                    const char *provider = jstr_of(e, "modelProvider");
                    if (model[0] && strlen(model) < 128) cJSON_AddStringToObject(one, "model", model);
                    if (provider[0] && strlen(provider) < 128) cJSON_AddStringToObject(one, "modelProvider", provider);
                    free(title);
                    cJSON_AddItemToArray(arr, one);
                }
            }
            if (data) cJSON_Delete(data);
            respond_json(c, 200, o);
            cJSON_Delete(o);

        break;
    }
    case P_NEW: {
        cJSON *o = cJSON_CreateObject();
        const cJSON *th = data ? cJSON_GetObjectItem(data, "thread") : NULL;
        if (th) cJSON_AddItemToObject(o, "thread", cJSON_Duplicate(th, 1));
        else cJSON_AddNullToObject(o, "thread");
        cJSON_AddBoolToObject(o, "ok", 1);
        if (data) cJSON_Delete(data);
        respond_json(c, 200, o);
        cJSON_Delete(o);

        break;
    }
    case P_DELETE:
        cJSON_Delete(data);queue_io(c,IO_RELEASE_FILES,c->pending_thread,NULL,0,0);break;
    case P_TURN: {
        cJSON *out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "ok", 1);
        const char *id = jstr_of(cJSON_GetObjectItem(data, "turn"), "id");
        if (*id) cJSON_AddStringToObject(cJSON_AddObjectToObject(out, "turn"), "id", id);
        respond_json(c, 200, out);
        cJSON_Delete(out);
        cJSON_Delete(data);
        break;
    }
    default:
        cJSON_Delete(data); respond_json_str(c, 200, "{\"ok\":true}"); break;
    }
}

/* These work items contain copies, never pointers into the live client table. */
typedef struct {
    disk_job job;
    int op;
    int app_read_only, catalog;
    char *wire;
    size_t wire_charge;
    int reload_modem, recovery_visible;
    char id[URL_MAX];
    char *input;
    char replacement_token[GW_TOKEN_CAP];
    size_t length, offset, got;
    gw_file file;
    cJSON *result;
    char added_refs[GW_FILES_MAX][33];
    char card_id[65], card_request[65];
    const char *turn_error;
    int added_count, refs_transferred;
    unsigned char chunk[DISK_CHUNK];
} http_io;

static void quote_token(char out[2 * GW_TOKEN_CAP + 2], const char *value)
{
    *out++ = '"';
    for (; *value; value++) {
        if (*value == '\\' || *value == '"') *out++ = '\\';
        *out++ = *value;
    }
    *out++ = '"';
    *out = 0;
}

/* Locate the one active assignment and leave other entries and comments intact.
 * Refuse multiline values so quoted data cannot look like an assignment. */
static int token_assignment(const char *data, const char *token, size_t *start, size_t *end)
{
    char quoted[2 * GW_TOKEN_CAP + 2];
    quote_token(quoted, token);
    int found = 0;
    for (const char *line = data; *line;) {
        const char *next = strchr(line, '\n');
        const char *last = next ? next : line + strlen(line);
        next = next ? next + 1 : last;
        const char *first = line;
        while (first < last && (*first == ' ' || *first == '\t')) first++;
        while (last > first && (last[-1] == ' ' || last[-1] == '\t' || last[-1] == '\r')) last--;
        if (first < last && *first != '#' && *first != ';') {
            const char *equal = memchr(first, '=', (size_t)(last - first));
            if (!equal) break;
            const char *keyend = equal, *value = equal + 1;
            while (keyend > first && (keyend[-1] == ' ' || keyend[-1] == '\t')) keyend--;
            while (value < last && (*value == ' ' || *value == '\t')) value++;
            if (value < last && (*value == '"' || *value == '\'')) {
                const char *close = value + 1;
                while (close < last && *close != *value) {
                    if (*value == '"' && *close == '\\' && close + 1 < last) close++;
                    close++;
                }
                if (close == last || close + 1 != last) break;
            } else if (value < last && last[-1] == '\\') break;
            if (keyend - first == 8 && !memcmp(first, "GW_TOKEN", 8)) {
                size_t n = (size_t)(last - value), length = strlen(token);
                int matches = (n == strlen(quoted) && !CRYPTO_memcmp(value, quoted, n)) ||
                              (n == length && !memchr(value, '\\', n) && !CRYPTO_memcmp(value, token, n)) ||
                              (n == length + 2 && value[0] == '\'' && value[n - 1] == '\'' &&
                               !strchr(token, '\'') && !CRYPTO_memcmp(value + 1, token, length));
                if (found || !matches) break;
                *start = (size_t)(line - data);
                *end = (size_t)(next - data);
                found = 1;
            }
        }
        line = next;
        if (!*line) {
            explicit_bzero(quoted, sizeof(quoted));
            return found;
        }
    }
    explicit_bzero(quoted, sizeof(quoted));
    return 0;
}

static char *read_auth_file(const char *path)
{
    char dir[PATH_MAX];
    const char *slash = strrchr(path, '/');
    if (path[0] != '/' || !slash || slash == path || (size_t)(slash - path) >= sizeof(dir))
        return NULL;
    snprintf(dir, sizeof(dir), "%.*s", (int)(slash - path), path);
    struct stat parent, file;
    if (lstat(dir, &parent) || !S_ISDIR(parent.st_mode) || parent.st_uid != geteuid() || (parent.st_mode & 022) ||
        lstat(path, &file) || !S_ISREG(file.st_mode) || file.st_uid != geteuid() || (file.st_mode & 077))
        return NULL;
    char *data = setup_read_file(path, 16384);
    if (data && strlen(data) != (size_t)file.st_size) {
        explicit_bzero(data, strlen(data));
        free(data);
        return NULL;
    }
    return data;
}

static int change_access_token(http_io *io, const cJSON *req)
{
    const cJSON *old_value = cJSON_GetObjectItemCaseSensitive(req, "currentToken");
    const cJSON *new_value = cJSON_GetObjectItemCaseSensitive(req, "newToken");
    const char *current = cJSON_IsString(old_value) ? old_value->valuestring : "";
    const char *next = cJSON_IsString(new_value) ? new_value->valuestring : "";
    size_t length = strlen(next);
    char live[GW_TOKEN_CAP];
    gw_token_copy(live);
    int rc = 403;
    const char *message = "当前访问口令不正确";
    io->result = cJSON_CreateObject();
    if (!live[0] || strlen(current) != strlen(live) || CRYPTO_memcmp(current, live, strlen(live)))
        goto done;
    rc = 400;
    message = "新口令须为 8–95 个半角可见字符，不能包含空格";
    if (length < 8 || length >= sizeof(live)) goto done;
    for (const unsigned char *p = (const unsigned char *)next; *p; p++)
        if (*p < '!' || *p > '~') goto done;
    if (!strcmp(current, next)) {
        message = "新口令必须与当前口令不同";
        goto done;
    }
    const char *path = gw_auth_path();
    char *data = read_auth_file(path);
    size_t start, end;
    if (!data || !token_assignment(data, live, &start, &end)) {
        rc = 409;
        message = "私有口令文件不可用或与当前口令不一致，请检查设备配置";
    } else {
        char quoted[2 * GW_TOKEN_CAP + 2];
        quote_token(quoted, next);
        char *updated = NULL;
        int visible = 0;
        enum gw_save_result saved = GW_SAVE_FAILED;
        if (asprintf(&updated, "%.*sGW_TOKEN=%s\n%s", (int)start, data, quoted, data + end) >= 0) {
            saved = gw_save_private(path, updated, &visible);
            explicit_bzero(updated, strlen(updated));
            free(updated);
        }
        explicit_bzero(quoted, sizeof(quoted));
        if (visible) memcpy(io->replacement_token, next, length + 1);
        cJSON_AddBoolToObject(io->result, "changed", visible);
        rc = saved == GW_SAVED ? 0 : 507;
        message = saved == GW_SAVE_UNCERTAIN ?
            "访问口令持久化结果不确定，请重新核对" : "访问口令保存失败，原口令仍可使用";
    }
    if (data) { explicit_bzero(data, strlen(data)); free(data); }
done:
    explicit_bzero(live, sizeof(live));
    if (rc) cJSON_AddStringToObject(io->result, "error", message);
    return rc;
}

static int prepare_turn(http_io *io, const cJSON *req)
{
    const cJSON *card_event=cJSON_GetObjectItemCaseSensitive(req,"cardEvent");
    const cJSON *ids = cJSON_GetObjectItem(req, "attachments"), *refs = cJSON_GetObjectItem(req, "resources");
    int count = cJSON_IsArray(ids) ? cJSON_GetArraySize(ids) : 0, nrefs = cJSON_IsArray(refs) ? cJSON_GetArraySize(refs) : 0;
    const char *text = jstr_of(req, "text");
    if (!req || (!*text && !count && !nrefs) || strlen(text) > GW_TEXT_MAX ||
        (ids && !cJSON_IsArray(ids)) || count > GW_FILES_MAX || (refs && !cJSON_IsArray(refs)) || nrefs > GW_HISTORY_REFS_MAX ||
        (card_event && (count || nrefs))) return 400;
    const cJSON *zone = cJSON_GetObjectItem(req, "timeZone");   /* the browser's zone, for history times */
    if (zone) {
        const cJSON *offset = cJSON_GetObjectItem(zone, "offsetMinutes"); const char *name = jstr_of(zone, "name");
        if (!cJSON_IsObject(zone) || !cJSON_IsNumber(offset) || !(offset->valuedouble >= -840 && offset->valuedouble <= 840) ||
            offset->valuedouble != (int)offset->valuedouble || strlen(name) > 47 || strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_+-/") != strlen(name))
            return 400;
        history_turn_zone(io->id, name, (int)offset->valuedouble);
    }
    cJSON *p = cJSON_CreateObject(), *files = cJSON_CreateArray();
    if (!p || !files) { cJSON_Delete(p); cJSON_Delete(files); return 503; }
    io->result = p;
    cJSON_AddStringToObject(p, "threadId", io->id);
    cJSON_AddStringToObject(p, "text", text);
    cJSON_AddItemToObject(p, "attachments", files);
    gw_file attached[GW_FILES_MAX]; size_t total = 0;
    for (int i = 0; i < count; i++) {
        const cJSON *id = cJSON_GetArrayItem(ids, i);
        int fd = cJSON_IsString(id) ? uploads_open(id->valuestring, &attached[i]) : -400;
        if (fd < 0) return -fd;
        close(fd);
        for (int j = 0; j < i; j++) if (!strcmp(attached[i].id, attached[j].id)) return 400;
        if (attached[i].size > GW_FILES_TOTAL_MAX - total) return 400;
        total += attached[i].size;
        cJSON *f = uploads_json(&attached[i]);
        cJSON_AddStringToObject(f, "path", attached[i].path);
        cJSON_AddBoolToObject(f, "imageInput", attached[i].image && uploads_image_input());
        cJSON_AddItemToArray(files, f);
    }
    if (nrefs) {   /* typed references: device history (history owner), plugin devices and gateway apps, all on this thread */
        cJSON *history = cJSON_CreateArray(), *devices = cJSON_CreateArray(), *apps = cJSON_CreateArray(); const cJSON *r; int error = 0; char *context = NULL;
        if (!history || !devices || !apps) { cJSON_Delete(history); cJSON_Delete(devices); cJSON_Delete(apps); return 503; }
        cJSON_ArrayForEach(r, refs) {
            const char *kind = jstr_of(r, "kind");
            cJSON_AddItemReferenceToArray((!strcmp(kind, "device") || !strcmp(kind, "plugin")) ? devices : !strcmp(kind, "app") ? apps : history, (cJSON *)r);
        }
        if (cJSON_GetArraySize(history) && !(error = history_turn_context(io->id, history, &context))) cJSON_AddStringToObject(p, "historyContext", context);
        free(context); context = NULL;
        if (!error && cJSON_GetArraySize(devices) && !(error = plugins_turn_context(devices, &context))) cJSON_AddStringToObject(p, "deviceContext", context);
        free(context); context = NULL;
        /* Last: the app versions saved here are only worth keeping once the other references resolved. */
        if (!error && cJSON_GetArraySize(apps) && !(error = disk_apps ? disk_apps->turn(io->id, apps, &context) : 404)) cJSON_AddStringToObject(p, "appContext", context);
        free(context); cJSON_Delete(history); cJSON_Delete(devices); cJSON_Delete(apps);
        if (error) return error;
    }
    for (int i = 0; i < count; i++) {
        int added;
        int error = uploads_add_thread_reference(attached[i].id,io->id,&added);
        if (added) memcpy(io->added_refs[io->added_count++],attached[i].id,sizeof(attached[i].id));
        if (error) return error;
    }
    if(card_event){
        char *message=NULL;int status=plugins_cards_feedback(io->id,card_event,&message);
        if (status) {
            io->turn_error = status == 404 ? "找不到这条卡片提交记录" :
                status == 409 ? "卡片版本或接续状态已变化，请查看卡片记录" :
                status == 503 ? "暂时无法读取或保存卡片接续状态" : "卡片提交参数无效";
            return status;
        }
        snprintf(io->card_id, sizeof(io->card_id), "%s", jstr_of(card_event,"id"));
        snprintf(io->card_request, sizeof(io->card_request), "%s", jstr_of(card_event,"requestId"));
        cJSON_ReplaceItemInObjectCaseSensitive(p,"text",cJSON_CreateString(message));free(message);
    }
    return 0;
}
/* Runs on the disk queue. Network downloads and service restarts run in an
 * independent systemd unit so the gateway can restart during a transaction. */
static int gateway_update(const char *action, const cJSON *req, cJSON **out)
{
    char helper[] = "/usr/local/libexec/openbaud-update";
    if (!strcmp(action, "status")) {
        *out = pf_json("/var/lib/openbaud-update/state.json", 16384);
        if (!cJSON_IsObject(*out)) {
            cJSON_Delete(*out);
            *out = cJSON_CreateObject();
            cJSON_AddStringToObject(*out, "phase", "idle");
        }
        cJSON_AddBoolToObject(*out, "configured", access(helper, X_OK) == 0);
        cJSON_AddStringToObject(*out, "installedVersion", GW_VERSION);
        return 0;
    }
    *out = cJSON_CreateObject();
    if (access(helper, X_OK)) {
        cJSON_AddStringToObject(*out, "error", "Install the OpenBaud update helper first");
        return 503;
    }
    char port[16];
    snprintf(port, sizeof(port), "%d", g_port);
    char *argv[] = {helper, (char *)action, "v" GW_VERSION, port, NULL, NULL, NULL};
    if (!strcmp(action, "install")) {
        const cJSON *tag = cJSON_GetObjectItemCaseSensitive(req, "tag");
        const cJSON *digest = cJSON_GetObjectItemCaseSensitive(req, "digest");
        if (!cJSON_IsString(tag) || strlen(tag->valuestring) > 32 ||
            !cJSON_IsString(digest) || strlen(digest->valuestring) != 64 ||
            strspn(digest->valuestring, "abcdef0123456789") != 64) {
            cJSON_AddStringToObject(*out, "error", "Invalid release confirmation");
            return 400;
        }
        argv[4] = tag->valuestring;
        argv[5] = digest->valuestring;
    }
    char *json = NULL;
    int rc = pf_run(argv, NULL, &json, 16384, 11000, 0);
    cJSON *response = json ? cJSON_Parse(json) : NULL;
    free(json);
    if (!cJSON_IsObject(response)) {
        cJSON_Delete(response);
        cJSON_AddStringToObject(*out, "error", "OpenBaud update helper unavailable");
        return 503;
    }
    cJSON_Delete(*out);
    *out = response;
    return rc == 0 ? 0 : 409;
}

static void io_run(disk_job *job)
{
    http_io *io = (http_io *)job;
    cJSON *req = NULL;
    if (io->op == IO_CREATE || io->op == IO_TURN || io->op == IO_HISTORY || io->op == IO_MODEL || io->op == IO_PERMISSIONS || io->op == IO_RECOVERY || io->op == IO_INSTALL || io->op >= IO_PLUGIN)
        req = gw_json_parse(io->input, io->length);
    int mcp = io->op == IO_PLUGIN_MCP;
    if ((io->op == IO_PLUGIN || mcp) && plugins_is_catalog(req, mcp)) {
        io->catalog = 1;
        job->error = 503;
        if (catalog_reserve()) {
            job->error = plugins_catalog_json(req, mcp, &io->wire);
            if (io->wire) io->wire_charge = strlen(io->wire) + 1;
            catalog_release(PLUGIN_RESPONSE_MAX - io->wire_charge);
        }
        cJSON_Delete(req);
        return;
    }
    switch (io->op) {
    case IO_HARDWARE:
        io->result = board_io_snapshot();
        if (!io->result) job->error = 503;
        break;
    case IO_API_KEYS:
        job->error = api_keys_action(io->id, req, &io->result); break;
    case IO_GATEWAY_UPDATE:
        job->error = gateway_update(io->id, req, &io->result); break;
    case IO_AUTH: {
        job->error = change_access_token(io, req);
        cJSON *current = cJSON_GetObjectItemCaseSensitive(req, "currentToken");
        cJSON *next = cJSON_GetObjectItemCaseSensitive(req, "newToken");
        if (cJSON_IsString(current)) explicit_bzero(current->valuestring, strlen(current->valuestring));
        if (cJSON_IsString(next)) explicit_bzero(next->valuestring, strlen(next->valuestring));
        break;
    }
    case IO_LIBRARY:
        job->error = plugins_library(req,&io->result);
        break;
    case IO_APPS:
        job->error = disk_apps ? disk_apps->action(req, &io->result) : 404;
        break;
    case IO_HIST: {
        int status = history_api(io->id, io->app_read_only, req, &io->result);
        job->error = status == 200 ? 0 : status;
        break;
    }
    case IO_PREPARE_DELETE:
        job->error = uploads_prepare_thread_delete();
        break;
    case IO_RELEASE_FILES:
        job->error=uploads_release_thread(io->id);
        if(!job->error){io->result=cJSON_CreateObject();cJSON_AddBoolToObject(io->result,"ok",1);}
        break;
    case IO_RESULTS: job->error = uploads_results(io->id, &io->result); break;
    case IO_PUBLISH: job->error = uploads_publish(io->id, req, &io->result); break;
    case IO_PERMISSIONS: job->error = permissions_save(req, &io->result); break;
    case IO_LANBRIDGE: job->error = lanbridge_action(req, &io->result); break;
    case IO_PLUGIN: job->error = plugins_action(req, &io->result); break;
    case IO_PLUGIN_THREAD: job->error = plugins_thread(req, &io->result); break;
    case IO_PLUGIN_MCP: job->error = plugins_mcp(req, &io->result); break;
    case IO_RECOVERY:
        job->error = recovery_save(io->id, req, &io->result, &io->reload_modem, &io->recovery_visible); break;
    case IO_INSTALL:
        job->error = installer_action(io->id, req, &io->result); break;
    case IO_INSTALL_CHUNK:
        job->error = installer_chunk(io->id, io->offset, io->input, io->length, &io->result); break;
    case IO_MODEL:
        job->error = !strcmp(io->id, "test") ? model_probe_start(req, &io->result) : settings_save_model(req, &io->result);
        break;
    case IO_GET:
        job->error = uploads_get(io->id, &io->file);
        if (!job->error) io->result = uploads_json(&io->file);
        break;
    case IO_READ: {
        ssize_t n = disk_read(job->cookie, io->id, io->offset, io->chunk, sizeof(io->chunk), &io->file);
        if (n < 0) job->error = (int)-n; else io->got = (size_t)n;
        break;
    }
    case IO_CREATE: job->error = uploads_create(req, &io->result); break;
    case IO_CHUNK: job->error = uploads_chunk(io->id, io->offset, io->input, io->length, &io->result); break;
    case IO_FINISH: job->error = uploads_finish(io->id, &io->result); break;
    case IO_DELETE: job->error = uploads_remove(io->id); break;
    case IO_TURN: job->error = prepare_turn(io, req); break;
    case IO_HISTORY: {
        if (!req) { job->error = 502; break; }
        const cJSON *src = cJSON_IsArray(req) ? req : cJSON_GetObjectItem(req, "data");
        io->result = cJSON_CreateObject();
        cJSON *items = cJSON_CreateArray();
        cJSON_AddItemToObject(io->result, "items", items);
        if (copy_cursor(io->result, req)) { job->error = 502; break; }
        cJSON_AddStringToObject(io->result, "order", "desc");
        const cJSON *e;
        cJSON_ArrayForEach(e, src) {
            const cJSON *it = cJSON_GetObjectItem(e, "item");
            if (!cJSON_IsObject(it)) it = e;
            if (!cJSON_IsObject(it)) continue;
            cJSON *one = normalize_history_item(it);
            /* Codex 0.153 puts turnId on the entry ({turnId, item}), not inside item. Without it the page
             * cannot place a card under its turn's reply and every card falls to the end (docs/89). */
            const cJSON *turn = cJSON_GetObjectItemCaseSensitive(e, "turnId");
            if (it != e && cJSON_IsString(turn) && turn->valuestring[0] && !cJSON_GetObjectItemCaseSensitive(one, "turnId"))
                cJSON_AddStringToObject(one, "turnId", turn->valuestring);
            cJSON_AddItemToArray(items, one);
        }
        if (!*jstr_of(io->result, "nextCursor")) plugins_history_context(io->id, items);
        cJSON *task=plugins_conversation_task(io->id);
        if(task)cJSON_AddItemToObject(io->result,"pluginTask",task);
        cJSON *cards=plugins_conversation_cards(io->id);
        if(!cards)cJSON_AddBoolToObject(io->result,"cardsUnavailable",1);
        else if(cJSON_GetArraySize(cards))cJSON_AddItemToObject(io->result,"cards",cards);else cJSON_Delete(cards);
        cJSON_AddBoolToObject(io->result, "ok", 1);
        break;
    }
    }
    cJSON_Delete(req);
}
static void transfer_turn_references(http_io *io)
{
    io->refs_transferred = 1;
    turn_submission.count = io->added_count;
    snprintf(turn_submission.thread, sizeof(turn_submission.thread), "%.79s", io->id);
    memcpy(turn_submission.added, io->added_refs, sizeof(turn_submission.added));
    memcpy(turn_submission.card_id, io->card_id, sizeof(turn_submission.card_id));
    memcpy(turn_submission.card_request, io->card_request, sizeof(turn_submission.card_request));
}

static void io_complete(disk_job *job)
{
    http_io *io = (http_io *)job;
    if (io->op == IO_PUBLISH && !job->error && io->result) {
        char *json = cJSON_PrintUnformatted(io->result);
        if (json) { httpd_broadcast("file_ready", json); free(json); }
    }
    /* Apply a committed setting even if its browser disconnected during fsync.
     * This callback is HTTP-owned, so it cannot race connector shutdown. */
    if (((io->op == IO_MODEL && strcmp(io->id, "test")) || io->op == IO_PERMISSIONS) && !job->error && io->result)
        cJSON_AddBoolToObject(io->result, "restartQueued", cx_restart() == 0);
    if (io->op == IO_RECOVERY && io->reload_modem && g_modem_reload) g_modem_reload();
    if (io->op == IO_RECOVERY && io->recovery_visible) {
        if (!strcmp(io->id, "proxy")) cx_restart();
        if (!strcmp(io->id, "ntp")) platform_ntp_saved();
    }
    if (io->op == IO_AUTH && io->replacement_token[0]) {
        gw_token_set(io->replacement_token);
        memset(sse_tickets, 0, sizeof(sse_tickets));
        for (size_t i = 0; i < MAX_CLIENTS; i++)
            if (CL[i].state == CST_SSE) CL[i].kick = 1;
        cx_restart();
    }
    client *c = NULL;
    for (size_t i = 0; i < MAX_CLIENTS; i++)
        if (CL[i].fd >= 0 && !CL[i].kick && CL[i].cookie == job->cookie) { c = &CL[i]; break; }
    if (!c || !c->io_pending || (c->state != CST_DISK && c->state != CST_FILE)) return;
    c->io_pending = 0;
    if (io->catalog) {
        if (!io->wire) { respond_error(c, 503, "插件目录暂时无法生成，请稍后重试或分页查询"); return; }
        size_t len = io->wire_charge - 1;
        if (respond_head(c, job->error ? job->error : 200, "application/json; charset=utf-8", len)) {
            respond_error(c, 503, "插件目录过大，请分页查询");
            return;
        }
        c->catalog_body = io->wire;
        c->catalog_size = len;
        io->wire = NULL;
        io->wire_charge = 0;
        return;
    }
    if (io->op == IO_TURN) {
        transfer_turn_references(io);
        c->state = CST_WAIT; c->pending = P_TURN;
        if (job->error)
            reject_turn_submission(job->error, io->turn_error ? io->turn_error : job->error == 400 ?
                "消息或附件参数无效、附件重复或总大小超过限制" : uploads_error(job->error));
        else if (cx_state_now() != CXS_READY) reject_turn_submission(409, "agent 未就绪");
        else start_rpc(c, P_TURN, "turn/start", io->result);
        return;
    }
    if (job->error) {
        if (c->state == CST_FILE) c->kick = 1;
        else if (io->op >= IO_MODEL && io->result) respond_json(c, job->error, io->result);
        else if (io->op == IO_READ && !strncmp(io->id, "plugin-package:", 15))
            respond_error(c, job->error, job->error == 404 ? "插件不存在或未安装" : "插件包暂时无法生成，请稍后重试");
        else if (io->op == IO_READ && !strncmp(io->id, "app-package:", 12))
            respond_error(c, job->error, job->error == 404 ? "应用不存在" : job->error == 413 ? "应用目录超过 64 MiB 或 4096 个文件，无法导出" :
                          job->error == 409 ? "无法安全导出应用。请检查应用文件及服务配置，移除其中保存的网关口令或应用凭据" : "应用包暂时无法生成，请稍后重试");
        else respond_error(c, job->error, uploads_error(job->error));
        return;
    }
    if (io->op == IO_PREPARE_DELETE) {
        if (cx_state_now() != CXS_READY || turn_submission.cookie) {
            respond_error(c, 409, "请等待当前任务结束后删除");
        } else {
            cJSON *params = cJSON_CreateObject();
            if (!params || !cJSON_AddStringToObject(params, "threadId", io->id))
                respond_error(c, 503, "暂时无法删除会话");
            else start_rpc(c, P_DELETE, "thread/delete", params);
            cJSON_Delete(params);
        }
    } else if (io->op == IO_PLUGIN_THREAD) {
        if (cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(io->result, "thread")))
            respond_json(c, 200, io->result);
        else {
            cJSON *pending=cJSON_DetachItemFromObjectCaseSensitive(io->result,"pendingPluginId");
            if(cJSON_IsString(pending))start_plugin_rpc(c,pending->valuestring,io->result);
            else start_rpc(c,P_NEW,"thread/start",io->result);
            cJSON_Delete(pending);
        }
    } else if (io->op == IO_PLUGIN_MCP && !cJSON_GetObjectItem(io->result, "id")) {
        respond_json_str(c, 202, "");
    } else if (io->op == IO_READ) {
        if (!io->offset) {
            char header[512];
            int n = snprintf(header, sizeof(header),
                "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                "Content-Disposition: %s\r\nX-Content-Type-Options: nosniff\r\n"
                "Cache-Control: private, no-store\r\nConnection: close\r\n\r\n",
                io->file.image ? io->file.mime : "application/octet-stream", io->file.size,
                io->file.image ? "inline" : "attachment");
            if (cl_append(c, header, (size_t)n)) c->kick = 1;
            memcpy(c->file_id, io->id, sizeof(c->file_id));
            c->file_size = io->file.size;
            c->state = CST_FILE;
        }
        if (cl_append(c, io->chunk, io->got)) c->kick = 1;
        c->file_offset = io->offset + io->got;
    } else {
        if (!io->result) io->result = cJSON_CreateObject();
        respond_json(c, 200, io->result);
    }
}
static void io_destroy(disk_job *job)
{
    http_io *io = (http_io *)job;
    if (io->op == IO_AUTH) {
        auth_change_pending = 0;
        explicit_bzero(io->replacement_token, sizeof(io->replacement_token));
    }
    if (io->op == IO_TURN && !io->refs_transferred && job->cookie == turn_submission.cookie) {
        transfer_turn_references(io);
        reject_turn_submission(499, "请求已关闭");
    }
    if (io->op >= IO_MODEL && io->input) explicit_bzero(io->input, io->length);
    free(io->wire); catalog_release(io->wire_charge);
    free(io->input); cJSON_Delete(io->result); free(io);
}
static void queue_io(client *c, int op, const char *id, const void *input, size_t length, size_t offset)
{
    /* Full plugin catalogs include configuration plus runtime for up to 1024
     * instances. Other endpoints and SSE retain their existing limits. */
    c->out_limit=(op==IO_PLUGIN||op==IO_PLUGIN_MCP)?PLUGIN_RESPONSE_MAX:OUT_MAX;
    http_io *io = calloc(1, sizeof(*io));
    if (!io) { if (c->state == CST_FILE) c->kick = 1; else respond_error(c, 503, "存储队列繁忙"); return; }
    io->op = op; io->offset = offset; io->length = length;
    io->app_read_only = c->app_scope;
    if (id) snprintf(io->id, sizeof(io->id), "%s", id);
    if (length) {
        io->input = malloc(length + 1);
        if (!io->input) { free(io); if (c->state == CST_FILE) c->kick = 1; else respond_error(c, 503, "存储队列繁忙"); return; }
        memcpy(io->input, input, length); io->input[length] = 0;
    }
    if (c->state != CST_FILE) c->deadline = gw_now_ms() + (op == IO_READ ? 60000 : 30000);
    io->job = (disk_job){.cookie=c->cookie, .deadline=c->deadline,
        .apps=op == IO_APPS || (op == IO_READ && !strncmp(io->id, "app-package:", 12)),
        .detached=op >= IO_MODEL && op != IO_HIST,  /* history reads are dropped once their browser left */
        .charge=sizeof(*io) + 2 * length, .run=io_run, .complete=io_complete, .destroy=io_destroy};
    if (disk_submit(&io->job)) {
        io_destroy(&io->job);
        if (c->state == CST_FILE) c->kick = 1; else respond_error(c, 503, "存储队列繁忙");
        return;
    }
    if (c->state != CST_FILE) c->state = CST_DISK;
    c->io_pending = 1;
}

static void approval_cache_update(const char *event, const char *json)
{
    int requested = !strcmp(event, "approval_request");
    int closed = !strcmp(event, "approval_closed");
    if (!requested && !closed && strcmp(event, "conn_state")) return;
    cJSON *data = cJSON_Parse(json);
    if (!data) return;
    if (!strcmp(event, "conn_state") && !strcmp(jstr_of(data, "state"), "dead")) {
        for (size_t i = 0; i < 4; i++) {
            cJSON_Delete(approval_cache[i].data); approval_cache[i].data = NULL;
        }
    }
    const char *key = jstr_of(data, "approvalKey");
    if ((requested || closed) && gw_valid_security_id(key)) {
        int slot = -1;
        for (int i = 0; i < 4; i++) {
            if (!strcmp(jstr_of(approval_cache[i].data, "approvalKey"), key)) {
                cJSON_Delete(approval_cache[i].data); approval_cache[i].data = NULL;
                slot = i; break;
            }
        }
        if (requested) {
            if (slot < 0) for (int i = 0; i < 4; i++) if (!approval_cache[i].data) { slot = i; break; }
            const cJSON *ttl = cJSON_GetObjectItem(data, "ttlSec");
            if (slot >= 0 && cJSON_IsNumber(ttl) && ttl->valuedouble > 0 && ttl->valuedouble <= 60) {
                approval_cache[slot].data = data;
                approval_cache[slot].deadline = gw_now_ms() + (long long)(ttl->valuedouble * 1000);
                data = NULL;
            }
        }
    }
    cJSON_Delete(data);
}

static void replay_approvals(client *c)
{
    for (size_t i = 0; i < 4; i++) {
        if (!approval_cache[i].data) continue;
        long long remaining = approval_cache[i].deadline - gw_now_ms();
        if (remaining <= 0) {
            cJSON_Delete(approval_cache[i].data); approval_cache[i].data = NULL; continue;
        }
        cJSON *data = cJSON_Duplicate(approval_cache[i].data, 1);
        if (!data) continue;
        cJSON_ReplaceItemInObject(data, "ttlSec", cJSON_CreateNumber((remaining + 999) / 1000));
        char *json = cJSON_PrintUnformatted(data);
        cJSON_Delete(data);
        if (!json) continue;
        cl_append(c, "event: approval_request\ndata: ", 30);
        cl_append(c, json, strlen(json)); cl_append(c, "\n\n", 2); free(json);
    }
}

/* Never queue a physical action for later. The worker owns the entire test,
 * including DO restoration even when the requesting browser disconnects. */
static struct {
    pthread_t thread;
    atomic_int done;
    uint64_t cookie;
    char port[16];
    int expected;  /* -1 for a serial check, otherwise the confirmed DO level */
    int status;
    cJSON *reply;
} hardware_check;

static void *run_hardware_check(void *unused)
{
    (void)unused;
    hardware_check.status = hardware_check.expected < 0
        ? serial_probe_run(hardware_check.port, &hardware_check.reply)
        : board_io_probe_run(hardware_check.port, hardware_check.expected, &hardware_check.reply);
    atomic_store(&hardware_check.done, 1);
    gw_wake(wfd);
    return NULL;
}

static void finish_hardware_check(int shutdown)
{
    if (!hardware_check.cookie || (!shutdown && !atomic_load(&hardware_check.done))) return;
    pthread_join(hardware_check.thread, NULL);
    if (!shutdown) {
        for (int i = 0; i < MAX_CLIENTS; i++) {
            client *c = &CL[i];
            if (c->fd >= 0 && !c->kick && c->cookie == hardware_check.cookie &&
                c->state == CST_WAIT && c->pending == P_HARDWARE_CHECK) {
                respond_json(c, hardware_check.status, hardware_check.reply);
                break;
            }
        }
    }
    cJSON_Delete(hardware_check.reply);
    hardware_check.reply = NULL;
    hardware_check.cookie = 0;
}

static void start_hardware_check(client *c, const char *action, const char *body, size_t length)
{
    int output = strcmp(action, "serial") != 0;
    if (!g_token[0] || c->app_scope) { respond_error(c, 403, "需要网关管理员口令"); return; }
    if (length > 128) { respond_error(c, 413, "请求参数过大"); return; }
    cJSON *request = gw_json_parse(body, length);
    const cJSON *selected = cJSON_GetObjectItemCaseSensitive(request, "port");
    const char *port = cJSON_IsString(selected) ? selected->valuestring : "";
    const cJSON *expected = cJSON_GetObjectItemCaseSensitive(request, "expected");
    int valid = output ? (cJSON_IsBool(expected) && (!strcmp(port,"DO1") || !strcmp(port,"DO2")))
                       : !strncmp(port, "COM", 3);
    if (!cJSON_IsObject(request) || cJSON_GetArraySize(request) != (output ? 2 : 1) ||
        !valid || strlen(port) >= sizeof(hardware_check.port)) {
        cJSON_Delete(request);
        respond_error(c, 400, output ? "请选择数字输出并确认原电平" : "请选择一个面板串口");
        return;
    }
    if (hardware_check.cookie) {
        cJSON_Delete(request);
        respond_json_str(c, 409, "{\"status\":\"checking\"}");
        return;
    }
    hardware_check.expected = output ? !!cJSON_IsTrue(expected) : -1;
    snprintf(hardware_check.port, sizeof(hardware_check.port), "%s", port);
    cJSON_Delete(request);
    atomic_store(&hardware_check.done, 0);
    if (pthread_create(&hardware_check.thread, NULL, run_hardware_check, NULL)) {
        respond_error(c, 503, "无法启动接口点检");
        return;
    }
    hardware_check.cookie = c->cookie;
    c->state = CST_WAIT;
    c->pending = P_HARDWARE_CHECK;
    c->deadline = gw_now_ms() + 4000;
}

static void bus_drain(void)
{
    finish_hardware_check(0);
    pthread_mutex_lock(&bus.lock);
    bus_message *m = bus.head;
    int overflow = bus.overflow;
    bus.head = bus.tail = NULL; bus.bytes = 0; bus.count = 0; bus.overflow = 0;
    pthread_mutex_unlock(&bus.lock);
    if (overflow) {
        gw_log("HTTP 事件队列溢出,关闭不完整的流并失败化等待请求");
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (CL[i].fd < 0) continue;
            if (CL[i].state == CST_SSE) CL[i].kick = 1;
            if (CL[i].state == CST_WAIT) respond_error(&CL[i], 503, "事件队列繁忙,请重试");
        }
    }
    while (m) {
        bus_message *next = m->next;
        if (m->cookie) {
            if(plugin_open_reply(m->cookie,m->status,m->json)){free(m);m=next;continue;}
            if (m->cookie == turn_submission.cookie && turn_submission.rpc_deadline) {
                cJSON *error = m->status == 200 ? NULL : cJSON_Parse(m->json);
                if (m->status == 409 || cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(error, "turnRejected"))) {
                    const char *message = jstr_of(error, "error");
                    reject_turn_submission(m->status, *message ? message : "回合请求被拒绝");
                    cJSON_Delete(error);
                    free(m); m = next;
                    continue;
                }
                cJSON_Delete(error);
                memset(&turn_submission, 0, sizeof(turn_submission));
            }
            for (int i = 0; i < MAX_CLIENTS; i++) {
                client *c = &CL[i];
                if (c->fd >= 0 && !c->kick && c->state == CST_WAIT && c->cookie == m->cookie) {
                    complete_rpc(c, m->status, m->json); break;
                }
            }
        } else {
            approval_cache_update(m->event, m->json);
            if (!strcmp(m->event, "telemetry")) {
                cJSON *snapshot = cJSON_Parse(m->json);
                if (snapshot) { cJSON_Delete(telemetry_cache); telemetry_cache = snapshot; }
            }
            sse_event(m->event, m->json);
        }
        free(m); m = next;
    }
}

/* /api/history/...: every action runs on the storage owner (docs/91 §11). */
static void queue_history(client *c, const char *action, cJSON *req)
{
    char *json = req ? cJSON_PrintUnformatted(req) : NULL;
    cJSON_Delete(req);
    if (!json) { respond_error(c, 503, "设备历史暂时不可用"); return; }
    queue_io(c, IO_HIST, action, json, strlen(json), 0); free(json);
}
static int query_number(const char *qs, const char *key, cJSON *req)
{
    char text[16]; char *end;
    if (query_value(qs, key, text, sizeof(text)) < 0) return -1;
    if (!text[0]) return 0;
    long v = strtol(text, &end, 10);
    if (*end || v < 0 || v > (1L << 30)) return -1;
    cJSON_AddNumberToObject(req, key, (double)v); return 0;
}
static void route_history_get(client *c, int segn, char seg[5][URL_MAX], const char *qs)
{
    cJSON *req = cJSON_CreateObject();
    if (!req) { respond_error(c, 503, "设备历史暂时不可用"); return; }
    const char *action;
    if (segn == 3 && !strcmp(seg[2], "status")) action = "status";
    else if (segn == 3 && !strcmp(seg[2], "datasets")) {
        char search[GW_SEARCH_MAX + 1], sort[16];
        if (query_value(qs, "search", search, sizeof(search)) < 0 || query_value(qs, "sort", sort, sizeof(sort)) < 0 ||
            query_number(qs, "offset", req) || query_number(qs, "limit", req)) {
            cJSON_Delete(req); respond_error(c, 400, "资料列表参数无效"); return;
        }
        action = "datasets";
        if (search[0]) cJSON_AddStringToObject(req, "search", search);
        if (sort[0]) cJSON_AddStringToObject(req, "sort", sort);
    } else if (segn == 3 && !strcmp(seg[2], "exports")) {
        char dataset[40];
        if (query_value(qs, "datasetId", dataset, sizeof(dataset)) < 0) { cJSON_Delete(req); respond_error(c, 400, "参数无效"); return; }
        action = "export.list";
        if (dataset[0]) cJSON_AddStringToObject(req, "datasetId", dataset);
    } else if (segn == 4 && !strcmp(seg[2], "jobs")) {
        action = "export.get"; cJSON_AddStringToObject(req, "id", seg[3]);
    } else if (segn == 5 && !strcmp(seg[2], "exports") && !strcmp(seg[4], "content")) {
        char id[URL_MAX];
        cJSON_Delete(req); snprintf(id, sizeof(id), "history-export:%.32s", seg[3]);
        queue_io(c, IO_READ, id, NULL, 0, 0); return;
    } else if (segn == 5 && !strcmp(seg[2], "datasets") && !strcmp(seg[4], "series")) {
        char flag[8];
        if (query_value(qs, "includeRetired", flag, sizeof(flag)) < 0) { cJSON_Delete(req); respond_error(c, 400, "参数无效"); return; }
        action = "series"; cJSON_AddStringToObject(req, "datasetId", seg[3]);
        if (!strcmp(flag, "1") || !strcmp(flag, "true")) cJSON_AddBoolToObject(req, "includeRetired", 1);
    } else { cJSON_Delete(req); respond_error(c, 404, "not found"); return; }
    queue_history(c, action, req);
}
/* 主路由:GET 侧。路径切段后 seg[0]="api":
 *   /api/status               → segn==2, seg[1]=="status"
 *   /api/threads              → segn==2, seg[1]=="threads"
 *   /api/threads/{id}/items   → segn==4, seg[1]=="threads", seg[3]=="items"
 *   /api/events               → segn==2, seg[1]=="events"  (SSE,不发应答头)
 */
static void route_get(client *c, int segn, char seg[5][URL_MAX], const char *qs)
{
    if (segn == 3 && !strcmp(seg[0], "api") && !strcmp(seg[1], "settings") && !strcmp(seg[2], "api-keys")) {
        if (!g_token[0] || c->app_scope) respond_error(c, 403, "需要网关管理员口令");
        else queue_io(c, IO_API_KEYS, "list", NULL, 0, 0);
        return;
    }
    if (segn >= 3 && !strcmp(seg[0], "api") && !strcmp(seg[1], "history")) { route_history_get(c, segn, seg, qs); return; }
    if(segn==2&&!strcmp(seg[0],"api")&&!strcmp(seg[1],"library")){
        cJSON *params=page_params(qs);
        if(!params){respond_error(c,400,"资料查询参数无效");return;}
        cJSON_AddStringToObject(params,"action","list");char *json=cJSON_PrintUnformatted(params);cJSON_Delete(params);
        if(!json){respond_error(c,503,"资料库暂时不可用");return;}
        queue_io(c,IO_LIBRARY,NULL,json,strlen(json),0);free(json);return;
    }
    if (segn == 3 && !strcmp(seg[0],"api") && !strcmp(seg[1],"plugins") && !strcmp(seg[2],"mcp")) {
        respond_error(c,405,"MCP uses stateless POST requests");return;
    }
    if (segn == 4 && !strcmp(seg[0], "api") && !strcmp(seg[1], "plugins") && !strcmp(seg[3], "package")) {
        /* Export: the installed package of one plugin, the same tar.gz that import accepts. Ids are at
         * most 64 characters; a longer one is refused here rather than truncated into another plugin. */
        char id[URL_MAX];
        if (strlen(seg[2]) > 64) { respond_error(c, 404, "插件不存在或未安装"); return; }
        snprintf(id, sizeof(id), "plugin-package:%s", seg[2]);
        queue_io(c, IO_READ, id, NULL, 0, 0); return;
    }
    if (segn >= 2 && segn <= 4 && !strcmp(seg[0], "api") && !strcmp(seg[1], "apps")) {   /* gateway apps (docs/95) */
        if (segn == 4 && !strcmp(seg[3], "package")) {
            char id[URL_MAX];
            if (strlen(seg[2]) != 32 || strspn(seg[2], "0123456789abcdef") != 32) { respond_error(c, 404, "应用不存在"); return; }
            snprintf(id, sizeof(id), "app-package:%s", seg[2]);
            queue_io(c, IO_READ, id, NULL, 0, 0); return;
        }
        if (segn == 4 && !strcmp(seg[2], "turn-cards")) {   /* conversation cards of apps (docs/96), read-only */
            char request[160];
            size_t len = strlen(seg[3]);
            if (!len || len > 79 || strspn(seg[3], "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != len) { respond_error(c, 400, "对话 id 无效"); return; }
            int n = snprintf(request, sizeof(request), "{\"action\":\"turn-cards\",\"thread\":\"%s\"}", seg[3]);
            queue_io(c, IO_APPS, NULL, request, (size_t)n, 0); return;
        }
        if (segn == 4) { respond_error(c, 404, "not found"); return; }
        char request[96];
        if (segn == 3 && (strlen(seg[2]) != 32 || strspn(seg[2], "0123456789abcdef") != 32)) { respond_error(c, 404, "应用不存在"); return; }
        int n = segn == 3 ? snprintf(request, sizeof(request), "{\"action\":\"detail\",\"id\":\"%s\"}", seg[2])
                          : snprintf(request, sizeof(request), "{\"action\":\"list\"}");
        queue_io(c, IO_APPS, NULL, request, (size_t)n, 0); return;
    }
    if (segn == 2 && !strcmp(seg[0], "api") && !strcmp(seg[1], "plugins")) {
        const char request[] = "{\"action\":\"list\",\"view\":\"catalog\"}";
        queue_io(c, IO_PLUGIN, NULL, request, sizeof(request) - 1, 0); return;
    }
    if (segn >= 2 && !strcmp(seg[0], "api")) {
        if (segn == 3 && !strcmp(seg[1], "settings") && !strcmp(seg[2], "hardware")) {
            queue_io(c, IO_HARDWARE, NULL, NULL, 0, 0); return;
        }
        if (segn == 3 && !strcmp(seg[1], "settings") && !strcmp(seg[2], "gateway-update")) {
            queue_io(c, IO_GATEWAY_UPDATE, "status", NULL, 0, 0); return;
        }
        if (segn == 3 && !strcmp(seg[1], "settings") && !strcmp(seg[2], "lanbridge")) {
            cJSON *o = lanbridge_snapshot(); lanbridge_refresh();
            respond_json(c, 200, o); cJSON_Delete(o); return;
        }
        if (segn == 2 && !strcmp(seg[1], "settings")) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddItemToObject(o, "model", settings_snapshot());
            cJSON_AddItemToObject(o, "permissions", permissions_snapshot());
            cJSON_AddItemToObject(o, "codex", cx_health_snapshot());
            cJSON_AddItemToObject(o, "network", net_setup_snapshot());
            cJSON_AddItemToObject(o, "recovery", recovery_snapshot());
            cJSON_AddItemToObject(o, "platform", platform_setup_snapshot());
            cJSON_AddItemToObject(o, "installer", installer_snapshot());
            cJSON_AddItemToObject(o, "modelTest", model_probe_snapshot());
            cJSON_AddItemToObject(o, "lanbridge", lanbridge_snapshot());
            lanbridge_refresh();
            respond_json(c, 200, o); cJSON_Delete(o); return;
        }
        if (!strcmp(seg[1],"uploads") && (segn==3 || (segn==4 && !strcmp(seg[3],"content")))) {
            queue_io(c, segn == 3 ? IO_GET : IO_READ, seg[2], NULL, 0, 0);
            return;
        }

        if (segn == 4 && !strcmp(seg[1], "threads") && !strcmp(seg[3], "files")) {
            queue_io(c, IO_RESULTS, seg[2], NULL, 0, 0); return;
        }
        if (segn == 2 && !strcmp(seg[1], "status")) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "app", "gw-agent");
            cJSON_AddStringToObject(o, "version", GW_VERSION);
            cJSON_AddStringToObject(o, "build", GW_BUILD);
            cJSON_AddBoolToObject(o, "auth", g_token[0] ? 1 : 0); /* 见 gw.h cJSON 布尔坑 */
            cJSON_AddItemToObject(o,"uploads",uploads_limits());
            cJSON *conn = cJSON_CreateObject();
            char thread_id[80], turn_id[80];
            cx_state_t state = cx_turn_snapshot(thread_id, sizeof(thread_id), turn_id, sizeof(turn_id));
            cJSON_AddStringToObject(conn, "state", state_str(state));
            cJSON_AddStringToObject(conn, "threadId", thread_id);
            if (*turn_id) cJSON_AddStringToObject(conn, "turnId", turn_id);
            cJSON_AddItemToObject(o, "conn", conn);
            cJSON_AddItemToObject(o, "model", settings_snapshot());
            cJSON_AddItemToObject(o, "codex", cx_health_snapshot());
            const cJSON *m = cJSON_GetObjectItem(telemetry_cache, "modem");
            const cJSON *n = cJSON_GetObjectItem(telemetry_cache, "net");
            const cJSON *sampled = cJSON_GetObjectItem(telemetry_cache, "sampledAt");
            cJSON_AddItemToObject(o, "modem", m ? cJSON_Duplicate(m, 1) : cJSON_CreateObject());
            cJSON_AddItemToObject(o, "net", n ? cJSON_Duplicate(n, 1) : cJSON_CreateObject());
            if (cJSON_IsNumber(sampled)) cJSON_AddNumberToObject(o, "sampledAt", sampled->valuedouble);
            cJSON_AddBoolToObject(o, "sampling", telemetry_cache ? 0 : 1);
            cJSON_AddItemToObject(o, "led", led_snapshot());
            cJSON_AddItemToObject(o, "buttons", buttons_snapshot());
            respond_json(c, 200, o);
            cJSON_Delete(o);
            return;
        }
        if (segn == 2 && !strcmp(seg[1], "threads")) {
            cJSON *p = page_params(qs);
            if (!p) { respond_error(c, 400, "无效分页参数"); return; }
            start_rpc(c, P_LIST, "thread/list", p); cJSON_Delete(p);
            return;
        }
        if (segn == 4 && !strcmp(seg[1], "threads") && !strcmp(seg[3], "items")) {
            if (strlen(seg[2]) >= sizeof(c->pending_thread)) { respond_error(c, 400, "无效会话标识"); return; }
            /* 历史按页只读；发送时由 Codex owner 按需 thread/resume，
             * 不在浏览历史时加载完整运行上下文。
             * 返回 {data:[{turnId, item}]},item 是 camelCase → 归一化成直播同款。 */
            cJSON *p = page_params(qs);
            if (!p) { respond_error(c, 400, "无效分页参数"); return; }
            cJSON_AddStringToObject(p, "threadId", seg[2]);
            snprintf(c->pending_thread, sizeof(c->pending_thread), "%s", seg[2]);
            start_rpc(c, P_ITEMS, "thread/items/list", p);
            cJSON_Delete(p);
            return;
        }
        if (segn == 2 && !strcmp(seg[1], "events")) {
            if (sse_count_for_ip(c->ip) >= SSE_PER_IP) {
                respond_error(c, 429, "SSE: connection limit per IP reached");
                return;
            }
            static const char *sse_head =
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                "Cache-Control: no-store\r\nConnection: keep-alive\r\n"
                "X-Accel-Buffering: no\r\n\r\n";
            cl_append(c, sse_head, strlen(sse_head));
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "version", GW_VERSION);
            cJSON_AddStringToObject(o, "build", GW_BUILD);
            char *s = cJSON_PrintUnformatted(o);
            cJSON_Delete(o);
            char frame[256];
            snprintf(frame, sizeof(frame), "event: hello\ndata: %s\n\n", s ? s : "{}");
            if (s) cJSON_free(s);
            cl_append(c, frame, strlen(frame));
            /* 附当前连接状态快照 */
            cJSON *cs = cJSON_CreateObject();
            char thread_id[80], turn_id[80];
            cx_state_t state = cx_turn_snapshot(thread_id, sizeof(thread_id), turn_id, sizeof(turn_id));
            cJSON_AddStringToObject(cs, "state", state_str(state));
            cJSON_AddStringToObject(cs, "threadId", thread_id);
            if (*turn_id) cJSON_AddStringToObject(cs, "turnId", turn_id);
            s = cJSON_PrintUnformatted(cs);
            cJSON_Delete(cs);
            static const char conn_event[] = "event: conn_state\ndata: ";
            cl_append(c, conn_event, sizeof(conn_event) - 1);
            cl_append(c, s ? s : "{}", s ? strlen(s) : 2);
            cl_append(c, "\n\n", 2);
            if (s) cJSON_free(s);
            c->state = CST_SSE;
            c->deadline = 0;
            replay_approvals(c);
            if (telemetry_cache) {
                char *snapshot = cJSON_PrintUnformatted(telemetry_cache);
                if (snapshot) {
                    cl_append(c, "event: telemetry\ndata: ", 23);
                    cl_append(c, snapshot, strlen(snapshot));
                    cl_append(c, "\n\n", 2); free(snapshot);
                }
            }
            return;  /* 挂进事件表,靠 flush 推出去 */
        }
        respond_error(c, 404, "no such api");
        return;
    }
    respond_error(c, 404, "not found");
}

static void route_post(client *c, int segn, char seg[5][URL_MAX])
{
    if (segn < 2 || strcmp(seg[0], "api")) { respond_error(c, 404, "not found"); return; }
    if (segn == 3 && !strcmp(seg[1], "events") && !strcmp(seg[2], "ticket")) {
        create_sse_ticket(c);
        return;
    }
    size_t blen = 0;
    const char *body = body_str(c, &blen);
    if (!body) { respond_error(c, 400, "bad request"); return; }
    int export_create = segn == 3 && !strcmp(seg[1], "history") && !strcmp(seg[2], "exports");
    if (segn == 3 && !strcmp(seg[1], "history") && (!strcmp(seg[2], "latest") || !strcmp(seg[2], "query") || export_create)) {
        if (blen > 8192) { respond_error(c, 413, "历史查询参数过大"); return; }
        cJSON *req = gw_json_parse(body, blen);
        if (!cJSON_IsObject(req)) { cJSON_Delete(req); respond_error(c, 400, "历史查询参数无效"); return; }
        queue_history(c, export_create ? "export.create" : seg[2], req); return;
    }
    if (segn == 3 && !strcmp(seg[1], "history") && !strcmp(seg[2], "manage")) {   /* page settings (docs/91 §10.1) */
        if (blen > 1024) { respond_error(c, 413, "历史设置参数过大"); return; }
        cJSON *req = gw_json_parse(body, blen); const cJSON *a = cJSON_GetObjectItemCaseSensitive(req, "action");
        const char *verb = cJSON_IsString(a) && a->valuestring ? a->valuestring : "";
        if (!cJSON_IsObject(req) || (strcmp(verb, "enable") && strcmp(verb, "quota") && strcmp(verb, "stop") && strcmp(verb, "resume") && strcmp(verb, "delete"))) {
            cJSON_Delete(req); respond_error(c, 400, "历史设置参数无效"); return;
        }
        char action[24]; snprintf(action, sizeof(action), "manage.%s", verb);
        queue_history(c, action, req); return;
    }
    if (segn == 5 && !strcmp(seg[1], "history") && !strcmp(seg[2], "jobs") && !strcmp(seg[4], "cancel")) {
        cJSON *req = cJSON_CreateObject();
        if (!req) { respond_error(c, 503, "设备历史暂时不可用"); return; }
        cJSON_AddStringToObject(req, "id", seg[3]);
        queue_history(c, "export.cancel", req); return;
    }
    if(segn==2&&!strcmp(seg[1],"library")){
        if(blen>2048){respond_error(c,413,"资料操作参数过大");return;}
        queue_io(c,IO_LIBRARY,NULL,body,blen,0);return;
    }
    if (segn == 2 && !strcmp(seg[1], "apps")) {
        if (blen > 8192) { respond_error(c, 413, "应用操作参数过大"); return; }
        queue_io(c, IO_APPS, NULL, body, blen, 0); return;
    }
    if (!strcmp(seg[1], "plugins") && (segn == 2 || (segn == 3 && !strcmp(seg[2], "mcp")))) {
        if (blen > 65536) { respond_error(c, 413, "插件请求过大"); return; }
        if (c->app_scope) {   /* app credentials read device values only */
            cJSON *req = gw_json_parse(body, blen); const cJSON *a = cJSON_GetObjectItemCaseSensitive(req, "action");
            int ok = segn == 2 && cJSON_IsString(a) && !strcmp(a->valuestring, "variables");
            cJSON_Delete(req);
            if (!ok) { respond_error(c, 403, "应用凭据只能读取设备数据和设备历史"); return; }
        }
        queue_io(c, segn == 3 ? IO_PLUGIN_MCP : IO_PLUGIN, NULL, body, blen, 0); return;
    }
    if (!strcmp(seg[1], "settings")) {
        if (segn == 4 && !strcmp(seg[2], "hardware") &&
            (!strcmp(seg[3], "serial") || !strcmp(seg[3], "do"))) {
            start_hardware_check(c, seg[3], body, blen);
            return;
        }
        if (segn == 4 && !strcmp(seg[2], "api-keys") &&
            (!strcmp(seg[3], "create") || !strcmp(seg[3], "revoke"))) {
            if (!g_token[0] || c->app_scope) respond_error(c, 403, "需要网关管理员口令");
            else if (blen > 1024) respond_error(c, 413, "请求参数过大");
            else queue_io(c, IO_API_KEYS, seg[3], body, blen, 0);
            return;
        }
        if (segn == 4 && !strcmp(seg[2], "gateway-update") &&
            (!strcmp(seg[3], "check") || !strcmp(seg[3], "install"))) {
            if (blen > 512) { respond_error(c, 413, "Request too large"); return; }
            queue_io(c, IO_GATEWAY_UPDATE, seg[3], body, blen, 0); return;
        }
        if (segn == 4 && !strcmp(seg[2], "model") && !strcmp(seg[3], "test")) {
            if (blen > 1024) { respond_error(c, 413, "测试请求过大"); return; }
            queue_io(c, IO_MODEL, "test", body, blen, 0); return;
        }
        if (segn == 3 && !strcmp(seg[2], "lanbridge")) {
            if (blen > 32768) { respond_error(c, 413, "配置过大"); return; }
            queue_io(c, IO_LANBRIDGE, NULL, body, blen, 0); return;
        }
        if (segn >= 4 && !strcmp(seg[2], "codex")) {
            if (segn == 5) {
                char *end; errno = 0; unsigned long long offset = strtoull(seg[4], &end, 10);
                if (errno || !seg[4][0] || *end || strspn(seg[4], "0123456789") != strlen(seg[4]) || offset > 128u * 1024u * 1024u ||
                    !seg[3][0] || strlen(seg[3]) > 10 || strspn(seg[3], "0123456789") != strlen(seg[3])) {
                    respond_error(c, 400, "无效上传位置"); return;
                }
                queue_io(c, IO_INSTALL_CHUNK, seg[3], body, blen, (size_t)offset); return;
            }
            if (blen > 8192) { respond_error(c, 413, "配置过大"); return; }
            queue_io(c, IO_INSTALL, seg[3], body, blen, 0); return;
        }
        if ((segn == 3 && (!strcmp(seg[2], "proxy") || !strcmp(seg[2], "rescue") || !strcmp(seg[2], "ntp"))) ||
            (segn == 4 && !strcmp(seg[2], "apn"))) {
            if (blen > 8192) { respond_error(c, 413, "配置过大"); return; }
            if (!strcmp(seg[2], "rescue")) {
                cJSON *req = gw_json_parse(body, blen); int valid = req && platform_rescue_valid(req); cJSON_Delete(req);
                if (!valid) { respond_error(c, 400, "请选择设备已有且绑定接口的加密热点配置"); return; }
            }
            char action[32]; if (segn == 4) snprintf(action, sizeof(action), "apn/%.20s", seg[3]); else snprintf(action, sizeof(action), "%.31s", seg[2]);
            queue_io(c, IO_RECOVERY, action, body, blen, 0); return;
        }
        if (segn == 4 && (!strcmp(seg[2], "time") || !strcmp(seg[2], "hotspot"))) {
            cJSON *req = gw_json_parse(body, blen), *result = NULL;
            if (!req || blen > 4096) { cJSON_Delete(req); respond_error(c, 400, "无效恢复操作"); return; }
            char action[32]; snprintf(action, sizeof(action), "%.12s/%.18s", seg[2], seg[3]);
            int code = platform_setup_action(action, req, &result); cJSON_Delete(req);
            respond_json(c, code ? code : 200, result); cJSON_Delete(result); return;
        }
        if (segn == 3 && !strcmp(seg[2], "model")) {
            if (blen > 8192) { respond_error(c, 413, "配置过大"); return; }
            queue_io(c, IO_MODEL, NULL, body, blen, 0); return;
        }
        if (segn == 3 && !strcmp(seg[2], "permissions")) {
            if (blen > 2048) { respond_error(c, 413, "配置过大"); return; }
            queue_io(c, IO_PERMISSIONS, NULL, body, blen, 0); return;
        }
        if (segn == 3 && !strcmp(seg[2], "access-token")) {
            if (blen > 2048) respond_error(c, 413, "配置过大");
            else if (!g_token[0]) respond_error(c, 403, "缺少当前访问口令");
            else if (auth_change_pending) respond_error(c, 409, "正在保存访问口令，请稍后重试");
            else {
                queue_io(c, IO_AUTH, NULL, body, blen, 0);
                auth_change_pending = c->io_pending;
            }
            explicit_bzero(c->in + c->headlen, blen);
            return;
        }
        if (segn == 3 && !strcmp(seg[2], "restart-codex")) {
            if (cx_restart()) respond_error(c, 503, "无法请求 Codex 重连，请重启网关服务");
            else respond_json_str(c, 200, "{\"ok\":true,\"message\":\"已请求重连 Codex，当前任务结束后执行\"}");
            return;
        }
        if (segn == 4 && !strcmp(seg[2], "network")) {
            cJSON *req = gw_json_parse(body, blen), *result = NULL;
            if (!req || blen > 4096) { cJSON_Delete(req); respond_error(c, 400, "无效网络配置"); return; }
            int error = net_setup_action(seg[3], req, &result);
            cJSON_Delete(req); respond_json(c, error ? error : 200, result); cJSON_Delete(result); return;
        }
        respond_error(c, 404, "no such settings action"); return;
    }
    if (!strcmp(seg[1],"uploads")) {
        int op = -1;
        size_t offset = 0;
        if (segn == 2) op = IO_CREATE;
        else if (segn == 4 && !strcmp(seg[3], "complete")) op = IO_FINISH;
        else if (segn == 4 && !strcmp(seg[3], "delete")) op = IO_DELETE;
        else if (segn == 4) {
            char *end; errno = 0;
            unsigned long long value = strtoull(seg[3], &end, 10);
            if (errno || !seg[3][0] || *end || seg[3][0] == '-' || seg[3][0] == '+' || value > GW_FILE_MAX) {
                respond_error(c, 400, uploads_error(400)); return;
            }
            offset = (size_t)value; op = IO_CHUNK;
        }
        if (op < 0) respond_error(c, 404, "no such api");
        else queue_io(c, op, segn > 2 ? seg[2] : NULL, body, blen, offset);
        return;
    }
    if (segn == 4 && !strcmp(seg[1], "threads") && !strcmp(seg[3], "files")) {
        if (blen > 128) { respond_error(c, 400, "无效文件登记参数"); return; }
        queue_io(c, IO_PUBLISH, seg[2], body, blen, 0); return;
    }

    if (segn == 2 && !strcmp(seg[1], "threads")) {
        cJSON *request = blen <= 256 ? gw_json_parse(body, blen) : NULL;
        const cJSON *task = cJSON_GetObjectItemCaseSensitive(request, "pluginTaskId");
        int plugin_task = cJSON_IsString(task);
        cJSON_Delete(request);
        if (plugin_task) { queue_io(c, IO_PLUGIN_THREAD, NULL, body, blen, 0); return; }
        start_rpc(c, P_NEW, "thread/start", NULL);
        return;
    }
    if (segn == 4 && !strcmp(seg[1], "threads") && !strcmp(seg[3], "delete")) {
        cJSON *req = blen <= 128 ? gw_json_parse(body, blen) : NULL;
        int confirmed = req && cJSON_IsTrue(cJSON_GetObjectItem(req, "confirm"));
        cJSON_Delete(req);
        if (!confirmed || !seg[2][0] || strlen(seg[2]) >= 80) { respond_error(c, 400, "请明确确认删除会话"); return; }
        if (cx_state_now() != CXS_READY || turn_submission.cookie) { respond_error(c, 409, "请等待当前任务结束后删除"); return; }
        snprintf(c->pending_thread,sizeof(c->pending_thread),"%s",seg[2]);
        queue_io(c, IO_PREPARE_DELETE, seg[2], NULL, 0, 0);
        return;
    }
    if (segn == 4 && !strcmp(seg[1], "threads") && !strcmp(seg[3], "turns")) {
        if (!seg[2][0] || strlen(seg[2]) >= sizeof(turn_submission.thread)) { respond_turn_rejected(c, 400, "无效会话标识"); return; }
        if (cx_state_now() != CXS_READY || turn_submission.cookie) { respond_turn_rejected(c, 409, "agent 未就绪"); return; }
        turn_submission.cookie = c->cookie;
        queue_io(c, IO_TURN, seg[2], body, blen, 0);
        if (c->state != CST_DISK) turn_submission.cookie = 0;
        return;
    }

    if (segn == 4 && !strcmp(seg[1], "threads") && !strcmp(seg[3], "interrupt")) {
        cJSON *req = blen ? gw_json_parse(body, blen) : NULL;
        const cJSON *turn = cJSON_GetObjectItemCaseSensitive(req, "turnId");
        if (blen && (!cJSON_IsObject(req) || (turn && (!cJSON_IsString(turn) || strlen(turn->valuestring) >= 80)))) {
            cJSON_Delete(req); respond_error(c, 400, "无效回合标识"); return;
        }
        int result = cx_turn_interrupt(seg[2], turn ? turn->valuestring : NULL);
        cJSON_Delete(req);
        if (result) { respond_error(c, 503, "队列忙"); return; }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        respond_json(c, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (segn == 3 && !strcmp(seg[1], "approvals")) {
        cJSON *req = gw_json_parse(body, blen);
        const char *d = req ? jstr_of(req, "decision") : NULL;
        char *end;
        errno = 0;
        long long id = strtoll(seg[2], &end, 10);
        if (errno || !seg[2][0] || *end || id < 0 || id > 9007199254740991LL) {
            cJSON_Delete(req); respond_error(c, 400, "approval id 非法"); return;
        }                    /* 路径 /api/approvals/{id} 优先 */
        const cJSON *idj = req ? cJSON_GetObjectItem(req, "id") : NULL;
        if (idj && (!cJSON_IsNumber(idj) || idj->valuedouble != (double)id)) {
            cJSON_Delete(req); respond_error(c, 400, "approval id 不一致"); return;
        }
        if (!req || !d || !d[0]) {
            if (req) cJSON_Delete(req);
            respond_error(c, 400, "decision 必填");
            return;
        }
        if (strcmp(d, "accept") && strcmp(d, "decline") &&
            strcmp(d, "acceptForSession") && strcmp(d, "cancel")) {
            cJSON_Delete(req);
            respond_error(c, 400, "decision 枚举非法");
            return;
        }
        const char *key = jstr_of(req, "approvalKey");
        if (!gw_valid_security_id(key)) {
            cJSON_Delete(req); respond_error(c, 400, "审批标识无效，请刷新会话"); return;
        }
        int queued = cx_answer_approval(id, key, d, c->cookie);
        cJSON_Delete(req);
        if (queued) { respond_error(c, 503, "Codex 暂时无法处理审批，请重试"); return; }
        c->state = CST_WAIT;
        c->pending = P_APPROVAL;
        c->deadline = gw_now_ms() + 11000;
        return;
    }
    respond_error(c, 404, "no such api");
}

/* ── 请求处理入口 ── */

static void process_request(client *c, char *head)
{
    char method[8], path[TARGET_MAX], qs[TARGET_MAX] = "";
    char *endline = strstr(head, "\r\n"), *space = strchr(head, ' ');
    if (!endline || !space || space >= endline || space == head || (size_t)(space - head) >= sizeof(method)) {
        respond_error(c, 400, "bad request line"); return;
    }
    char *target = space + 1, *endtarget = memchr(target, ' ', (size_t)(endline - target));
    if (!endtarget || endtarget == target) { respond_error(c, 400, "bad request line"); return; }
    size_t pathlen = (size_t)(endtarget - target), methodlen = (size_t)(space - head);
    if (pathlen >= sizeof(path)) { respond_error(c, 414, "URI too long"); return; }
    memcpy(method, head, methodlen); method[methodlen] = '\0';
    memcpy(path, target, pathlen); path[pathlen] = '\0';
    const char *proto = endtarget + 1;
    *endline = '\0';
    size_t headlen = c->headlen;
    char *qmark = strchr(path, '?');
    if (qmark) { *qmark = '\0'; snprintf(qs, sizeof(qs), "%s", qmark + 1); }
    if (strlen(path) >= URL_MAX) { respond_error(c, 414, "URI too long"); return; }
    if (path[0] != '/' || strstr(path, "..")) { respond_error(c, 400, "bad path"); return; }
    char seg[5][URL_MAX];
    int segn = split_path(path, seg);
    if (segn < 0) { respond_error(c, 400, "bad path"); return; }
    if (strcmp(proto, "HTTP/1.1") && strcmp(proto, "HTTP/1.0")) {
        respond_error(c, 400, "bad protocol"); return;
    }

    /* 鉴权与分发使用同一组解析后的路径段,覆盖 //api/... 等等价路径。 */
    int need_auth = g_token[0] && segn > 0 && !strcmp(seg[0], "api");
    c->app_scope = 0;
    int stream = segn == 2 && !strcmp(seg[0], "api") && !strcmp(seg[1], "events") && !strcmp(method, "GET");
    int ticket = segn == 3 && !strcmp(seg[0], "api") && !strcmp(seg[1], "events") && !strcmp(seg[2], "ticket");
    int admin = header_has_token(head, headlen);
    if (need_auth) {
        int ok = admin || (stream && use_sse_ticket(qs));
        if (!ok && header_readonly_token(head, headlen)) ok = c->app_scope = 1;
        if (!ok) { respond_error(c, 401, "unauthorized"); return; }
        if (c->app_scope && !app_route_allowed(method, segn, seg)) { respond_error(c, 403, "应用凭据只能读取设备数据和设备历史"); return; }
    }

    if (!strcmp(method, "GET")) {
        if (segn == 0) serve_static(c, "index.html", "text/html; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "api-docs.html")) serve_static(c, "api-docs.html", "text/html; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "markdown-it.min.js")) serve_static(c, "markdown-it.min.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "app.js")) serve_static(c, "app.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "setup.js")) serve_static(c, "setup.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "lanbridge.js")) serve_static(c, "lanbridge.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "speech.js")) serve_static(c, "speech.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "language.en.js")) serve_static(c, "language.en.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "style.css")) serve_static(c, "style.css", "text/css; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "plugins.js")) serve_static(c, "plugins.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "plugins.css")) serve_static(c, "plugins.css", "text/css; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "library.js")) serve_static(c, "library.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "cards.js")) serve_static(c, "cards.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "cards.css")) serve_static(c, "cards.css", "text/css; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "library.css")) serve_static(c, "library.css", "text/css; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "history.js")) serve_static(c, "history.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "history.css")) serve_static(c, "history.css", "text/css; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "apps.js")) serve_static(c, "apps.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "apps.css")) serve_static(c, "apps.css", "text/css; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "tp1608-preview.jpg")) serve_static(c, "tp1608-preview.jpg", "image/jpeg");
        else if (segn == 1 && !strcmp(seg[0], "app_cards.js")) serve_static(c, "app_cards.js", "application/javascript; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "app_cards.css")) serve_static(c, "app_cards.css", "text/css; charset=utf-8");
        else if (segn == 1 && !strcmp(seg[0], "style.darkteal.css")) serve_static(c, "style.darkteal.css", "text/css; charset=utf-8");
        else route_get(c, segn, seg, qs);
        return;
    }
    if (!strcmp(method, "POST")) {
        /* History exports and settings write files; queries and readings stay plain reads. */
        int history_write = segn >= 3 && !strcmp(seg[0], "api") && !strcmp(seg[1], "history") &&
                            (!strcmp(seg[2], "exports") || !strcmp(seg[2], "jobs") || !strcmp(seg[2], "manage"));
        if (ticket || history_write || (segn >= 2 && !strcmp(seg[0], "api") && (!strcmp(seg[1], "settings") || !strcmp(seg[1], "plugins") || !strcmp(seg[1],"library") || !strcmp(seg[1], "apps") ||
            (segn == 4 && !strcmp(seg[1], "threads") && (!strcmp(seg[3], "delete") || !strcmp(seg[3], "files")))))) {
            /* Custom header forces a CORS preflight on foreign pages; this server
             * neither accepts OPTIONS nor grants cross-origin access. */
            int setup_header = 0;
            const char *p = head, *limit = head + headlen;
            while (p < limit) {
                const char *nl = memchr(p, '\n', (size_t)(limit - p)); if (!nl) break;
                if (nl - p >= 13 && !strncasecmp(p, "X-GW-Setup:", 11)) {
                    const char *v = p + 11; while (v < nl && (*v == ' ' || *v == '\t')) v++;
                    if (nl - v == 2 && v[0] == '1' && v[1] == '\r') setup_header = 1;
                }
                p = nl + 1;
            }
            if (!setup_header || (!admin && !c->app_scope)) {
                respond_error(c, 403, "设置操作需要本地页面请求头与登录口令"); return;
            }
        }
        route_post(c, segn, seg);
        return;
    }
    respond_error(c, 405, "method not allowed");
}

/* 头只解析一次;Content-Length 必须是完整数字,不支持 chunked。 */
static void parse_available(client *c)
{
    if (!c->headlen) {
        char *marker = memmem(c->in, c->inlen, "\r\n\r\n", 4);
        if (!marker) {
            if (c->inlen >= HEAD_MAX) respond_error(c, 431, "head too large");
            return;
        }
        size_t len = (size_t)(marker - c->in) + 4;
        if (len > HEAD_MAX) { respond_error(c, 431, "head too large"); return; }
        if (memchr(c->in, '\0', len)) { respond_error(c, 400, "NUL in request head"); return; }
        const char *line = memmem(c->in, len, "\r\n", 2);
        if (!line) { respond_error(c, 400, "bad request line"); return; }
        line += 2;
        int seen_length = 0;
        size_t body = 0;
        while (line < marker) {
            const char *end = memmem(line, (size_t)(marker + 2 - line), "\r\n", 2);
            if (!end) { respond_error(c, 400, "bad header"); return; }
            const char *colon = memchr(line, ':', (size_t)(end - line));
            if (!colon || colon == line) { respond_error(c, 400, "bad header"); return; }
            for (const char *p = line; p < colon; p++)
                if (!isalnum((unsigned char)*p) && !strchr("!#$%&'*+-.^_`|~", *p)) {
                    respond_error(c, 400, "bad header name"); return;
                }
            for (const char *p = colon + 1; p < end; p++)
                if (((unsigned char)*p < 32 && *p != '\t') || *p == 127) {
                    respond_error(c, 400, "bad header value"); return;
                }
            size_t name_len = (size_t)(colon - line);
            if (name_len == 17 && !strncasecmp(line, "Transfer-Encoding", 17)) {
                respond_error(c, 400, "Transfer-Encoding unsupported"); return;
            }
            if (name_len == 14 && !strncasecmp(line, "Content-Length", 14)) {
                if (seen_length++) { respond_error(c, 400, "duplicate Content-Length"); return; }
                const char *v = colon + 1;
                while (v < end && (*v == ' ' || *v == '\t')) v++;
                const char *last = end;
                while (last > v && (last[-1] == ' ' || last[-1] == '\t')) last--;
                if (v == last) { respond_error(c, 400, "empty Content-Length"); return; }
                for (; v < last; v++) {
                    if (*v < '0' || *v > '9') { respond_error(c, 400, "invalid Content-Length"); return; }
                    if (body > (BODY_MAX - (size_t)(*v - '0')) / 10) {
                        respond_error(c, 413, "body too large"); return;
                    }
                    body = body * 10 + (size_t)(*v - '0');
                }
            }
            line = end + 2;
        }
        c->headlen = len; c->bodylen = body; c->state = CST_BODY;
    }
    if (c->inlen < c->headlen + c->bodylen) return;
    static _Thread_local char head[HEAD_MAX + 1];
    memcpy(head, c->in, c->headlen); head[c->headlen] = '\0';
    process_request(c, head);
}

static void cl_on_readable(client *c)
{
    if (c->state == CST_DISK || c->state == CST_WAIT || c->state == CST_RESP || c->state == CST_SSE || c->state == CST_FILE) {
        char discard[1024];
        ssize_t n = recv(c->fd, discard, sizeof(discard), 0);
        if (n == 0) { c->read_closed = 1; if (cl_interest(c, c->outlen > c->outpos || c->catalog_pos < c->catalog_size)) c->kick = 1; }
        else if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) c->kick = 1;
        return;
    }
    while (c->inlen < IN_MAX) {
        ssize_t n = recv(c->fd, c->in + c->inlen, IN_MAX - c->inlen, 0);
        if (n > 0) {
            c->inlen += (size_t)n;
            parse_available(c);
            if (c->kick || c->state == CST_DISK || c->state == CST_WAIT || c->state == CST_RESP || c->state == CST_SSE || c->state==CST_FILE) return;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        c->kick = 1; return; /* 不完整请求 EOF */
    }
    respond_error(c, 413, "request too large");
}

/* ── 初始化 ── */

static int release_thread_related(const char *thread)
{
    int error=plugins_release_thread(thread);
    return error?error:plugins_cards_release_thread(thread);
}
int httpd_init(int port, const char *webroot)
{
    (void)webroot;
    api_keys_init();
    /* CL is zero-initialized. Only touch the input buffers of accepted clients. */
    for (int i = 0; i < MAX_CLIENTS; i++) CL[i].fd = -1;

    lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (lfd < 0) { gw_log("socket: %s", strerror(errno)); return -1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(g_token[0] ? INADDR_ANY : INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)port);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        gw_log("bind :%d 失败: %s", port, strerror(errno));
        close(lfd); lfd = -1;
        return -1;
    }
    if (listen(lfd, 16) != 0) {
        gw_log("listen: %s", strerror(errno));
        close(lfd); lfd = -1;
        return -1;
    }
    fcntl(lfd, F_SETFL, fcntl(lfd, F_GETFL, 0) | O_NONBLOCK);

    epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) { gw_log("epoll_create1: %s", strerror(errno)); return -1; }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = 1;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, lfd, &ev) != 0) {
        gw_log("epoll_ctl: %s", strerror(errno));
        return -1;
    }
    wfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wfd < 0) {
        gw_log("eventfd: %s", strerror(errno));
        return -1;
    }
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = 2;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, wfd, &ev) != 0) {
        gw_log("epoll_ctl(wake): %s", strerror(errno));
        return -1;
    }

    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    sigset_t mask; sigemptyset(&mask); sigaddset(&mask, SIGTERM); sigaddset(&mask, SIGINT); sigaddset(&mask, SIGHUP);
    signal_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (timer_fd < 0 || signal_fd < 0) return -1;
    ev.events = EPOLLIN; ev.data.u64 = 3;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, timer_fd, &ev)) return -1;
    ev.data.u64 = 4;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, signal_fd, &ev)) return -1;
    uploads_thread_cleanup_related(release_thread_related);
    if (disk_start()) return -1;
    ev.events = EPOLLIN; ev.data.u64 = 5;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, disk_event_fd(), &ev)) return -1;
    heartbeat_at = gw_now_ms() + KEEPALIVE_SEC * 1000;
    bus.closed = 0;
    net_setup_init(epfd);
    lanbridge_init();
    platform_setup_init(epfd);
    gw_log("httpd 监听 %s:%d webroot=%s", g_token[0] ? "0.0.0.0" : "127.0.0.1", port, webroot);
    return 0;
}

static void accept_one(void)
{
    for (int budget = 0; budget < MAX_CLIENTS; budget++) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int fd = accept4(lfd, (struct sockaddr *)&peer, &plen, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            return;
        }
        int slot = -1;
        for (int i = 0; i < MAX_CLIENTS; i++) if (CL[i].fd < 0) { slot = i; break; }
        if (slot < 0) { close(fd); continue; }   /* 满员:直接拒 */
        client *c = &CL[slot];
        memset(c, 0, sizeof(*c));
        c->fd = fd;
        c->cookie = next_cookie++;
        disk_watch((size_t)slot, c->cookie);
        c->deadline = gw_now_ms() + 30000;
        c->state = CST_HEAD;
        inet_ntop(AF_INET, &peer.sin_addr, c->ip, sizeof(c->ip));
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | EPOLLRDHUP;
        ev.data.u64 = c->cookie;
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) != 0) { close(fd); c->fd = -1; }
    }
}

/* ── 主循环 ── */

static void flush_sweep(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client *c = &CL[i];
        if (c->fd < 0) continue;
        if (!c->kick && (c->outlen > c->outpos || c->catalog_pos < c->catalog_size) && cl_flush(c)) c->kick = 1;
        if (c->kick) cl_free(c);
    }
}

static void timer_dispatch(void)
{
    long long now = gw_now_ms();
    if (turn_submission.retry_at && now >= turn_submission.retry_at) submit_turn_rollback(now);
    if (turn_submission.rpc_deadline && now >= turn_submission.rpc_deadline)
        memset(&turn_submission, 0, sizeof(turn_submission)); /* Outcome unknown: preserve references. */
    if (now >= heartbeat_at) { sse_raw(": keepalive\n\n"); heartbeat_at = now + KEEPALIVE_SEC * 1000; }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client *c = &CL[i];
        if (c->fd < 0 || !c->deadline || now < c->deadline) continue;
        if (c->state == CST_RESP || c->state==CST_FILE) c->kick = 1;
        else {
            disk_watch((size_t)i, 0);
            c->io_pending = 0;
            respond_error(c, c->state == CST_WAIT || c->state == CST_DISK ? 504 : 408, "请求超时");
        }
    }
}

void httpd_run(void)
{
    struct epoll_event evs[64];
    while (!g_stop) {
        long long deadline = heartbeat_at;
        if (turn_submission.retry_at && turn_submission.retry_at < deadline) deadline = turn_submission.retry_at;
        if (turn_submission.rpc_deadline && turn_submission.rpc_deadline < deadline) deadline = turn_submission.rpc_deadline;
        long long network_due = net_setup_step();
        if (network_due && network_due < deadline) deadline = network_due;
        int internet = g_wan_internet ? g_wan_internet() : -1;
        long long due = platform_setup_step(internet);
        if (due && due < deadline) deadline = due;
        due = recovery_step(); if (due && due < deadline) deadline = due;
        due = installer_step(); if (due && due < deadline) deadline = due;
        due = lanbridge_step(); if (due && due < deadline) deadline = due;
        due = model_probe_step(); if (due && due < deadline) deadline = due;
        plugins_tick();
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (CL[i].fd >= 0 && CL[i].deadline && CL[i].deadline < deadline) deadline = CL[i].deadline;
        if (gw_timer_at(timer_fd, deadline)) { gw_log("HTTP timerfd 设置失败"); break; }
        int n = epoll_wait(epfd, evs, 64, -1);
        if (n < 0) { if (errno == EINTR) continue; gw_log("epoll_wait: %s", strerror(errno)); break; }
        for (int i = 0; i < n; i++) {
            uint64_t key = evs[i].data.u64;
            if (key == 1) { accept_one(); continue; }
            if (key == 2) { gw_drain(wfd); bus_drain(); continue; }
            if (key == 3) { gw_drain(timer_fd); timer_dispatch(); continue; }
            if (key == 5) { disk_dispatch(); continue; }
            if (key == 6 || key == 7) { continue; } /* bounded sd-bus dispatch at loop top */
            if (key == 4) {
                struct signalfd_siginfo si;
                while (read(signal_fd, &si, sizeof(si)) == sizeof(si)) {
                    if (si.ssi_signo == SIGHUP) { if (g_reload) g_reload(); }
                    else g_stop = 1;
                }
                continue;
            }
            client *c = NULL;
            for (int j = 0; j < MAX_CLIENTS; j++)
                if (CL[j].fd >= 0 && CL[j].cookie == key) { c = &CL[j]; break; }
            if (!c) continue;
            if (evs[i].events & (EPOLLERR | EPOLLHUP)) { cl_free(c); continue; }
            if (evs[i].events & (EPOLLIN | EPOLLRDHUP)) cl_on_readable(c);
            if (c->fd >= 0 && !c->kick && (evs[i].events & EPOLLOUT) && cl_flush(c)) c->kick = 1;
        }
        flush_sweep();
    }
}

void httpd_destroy(void)
{
    finish_hardware_check(1);
    net_setup_close();
    platform_setup_close();
    disk_stop();
    lanbridge_close();
    model_probe_close();
    installer_close();
    pthread_mutex_lock(&bus.lock);
    bus.closed = 1;
    while (bus.head) { bus_message *m = bus.head; bus.head = m->next; free(m); }
    bus.tail = NULL; bus.count = 0; bus.bytes = 0;
    if (wfd >= 0) { close(wfd); wfd = -1; }
    pthread_mutex_unlock(&bus.lock);
    for (int i = 0; i < MAX_CLIENTS; i++) if (CL[i].fd >= 0) cl_free(&CL[i]);
    if (lfd >= 0) { close(lfd); lfd = -1; }
    if (timer_fd >= 0) { close(timer_fd); timer_fd = -1; }
    if (signal_fd >= 0) { close(signal_fd); signal_fd = -1; }
    if (epfd >= 0) { close(epfd); epfd = -1; }
    cJSON_Delete(telemetry_cache); telemetry_cache = NULL;
    memset(sse_tickets, 0, sizeof(sse_tickets));
    for (size_t i = 0; i < 4; i++) {
        cJSON_Delete(approval_cache[i].data); approval_cache[i].data = NULL;
    }
}
