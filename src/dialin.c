/* Modbus RTU dial-in engine (docs/94). One thread owns every listener and connection: epoll for
 * sockets, one timerfd driven by an intrusive min-heap, one eventfd for commands. Each wakeup costs
 * only what is ready or due, never a scan of all connections. Results go to the plugin runtime
 * through a queue; nothing here touches instances or JSON samples. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "dialin.h"
#include "protocol/proto_write.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdatomic.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

#define PENDING_MAX 512          /* connections that have not registered yet */
#define BUFFER 512
#define REJECTED 50
#define BUCKETS 4096
#define REG_TIMEOUT_MS 5000
#define QUIET_MS 500
#define QUIET_CAP_MS 3000
#define GAP_MS 10
#define RETRY_MS 5000
#define PAUSE_MS 1000            /* out of file descriptors: the listener rests this long */
#define READS_PER_EVENT 16
#define NOTIFY_MS 100            /* the runtime takes results in batches, at most 10 times a second */

typedef struct { long long at; int index, kind; void *owner; } timer;   /* index -1: not queued */
enum { T_CONN = 1, T_GROUP, T_PORT };
enum { TAG_PORT = 1, TAG_CONN };
enum { C_REG = 1, C_IDLE, C_BUSY, C_QUIET, C_GAP };
enum { W_NONE, W_QUEUED, W_SENT };

typedef struct { uint64_t at; char peer[64], reason[48]; unsigned char bytes[64], len; } rejection;
typedef struct port port;
typedef struct group group;
typedef struct conn conn;
typedef struct device device;
struct device {
    dialin_device cfg;
    group *group;
    device *next_in_group, *next_hash;
    long long due, started;
    size_t block;
    int cycling;
    dialin_result *cycle;
    uint64_t write_id;
    unsigned char pdu[134];
    size_t pdu_size;
    int write;
};
struct group {
    port *port;
    unsigned char reg[DIALIN_REG_MAX], heartbeat[DIALIN_HEARTBEAT_MAX];
    size_t reg_len, heartbeat_len;
    group *next_hash, *next_in_port;
    device *devices;
    unsigned count;
    conn *conn;
    timer timer;
    long long heartbeat_posted;
};
struct conn {
    int tag, fd, state, busy_write;
    port *port;
    group *group;
    timer timer;
    long long quiet_cap;
    unsigned char rx[BUFFER], tx[300];
    size_t used, tx_len, tx_off, busy_block;
    char peer[64];
    device *busy;
    dialin_expect expect;
    conn *prev, *next;
};
struct port {
    int tag, fd, listening, paused;
    unsigned number;
    size_t reg_len;
    char error[96];
    timer timer;
    group *groups;
    unsigned devices, online, pending;
    uint64_t accepted, rejected_total, dropped;
    rejection rejected[REJECTED];
    unsigned rejected_head, rejected_count;
    port *next;
};
typedef struct command {
    struct command *next;
    int kind;
    uint64_t token, id;
    dialin_device device;
    unsigned char pdu[134];
    size_t size;
} command;
enum { CMD_ATTACH = 1, CMD_DETACH, CMD_WRITE, CMD_CANCEL };

static int WAKE_TAG, TICK_TAG;
static struct {
    pthread_t thread;
    int enabled, started, epoll, wake, timerfd, results_fd, notify_pending;
    long long notified;
    atomic_int stop;
    atomic_ullong tokens;
    pthread_mutex_t lock;        /* commands and results */
    command *commands, *commands_tail;
    dialin_result *results, *results_tail;
    pthread_mutex_t stats;       /* the port list and every port field that dialin_status reads */
    port *ports, *dead_ports;
    conn *conns, *dead_conns;
    unsigned pending;
    group *groups[BUCKETS];
    device *devices[BUCKETS];
    timer **heap;
    size_t heap_count, heap_cap;
} E = {.lock = PTHREAD_MUTEX_INITIALIZER, .stats = PTHREAD_MUTEX_INITIALIZER, .epoll = -1, .wake = -1, .timerfd = -1, .results_fd = -1};

/* ---- pure helpers -------------------------------------------------------------------------- */
unsigned dialin_crc(const unsigned char *b, size_t size)
{
    unsigned c = 0xffff;
    while (size--) { c ^= *b++; for (int i = 0; i < 8; i++) c = c & 1 ? (c >> 1) ^ 0xa001 : c >> 1; }
    return c;
}
static int hex(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
int dialin_bytes(const char *text, unsigned char *out, size_t cap)
{
    if (!text) return -1;
    if (strncmp(text, "hex:", 4)) { size_t n = strlen(text); if (n > cap) return -1; memcpy(out, text, n); return (int)n; }
    size_t n = 0;
    for (const char *s = text + 4;;) {
        while (*s == ' ') s++;
        if (!*s) return (int)n;
        int hi = hex(s[0]), lo = hi < 0 ? -1 : hex(s[1]);
        if (lo < 0 || n == cap) return -1;
        out[n++] = (unsigned char)(hi << 4 | lo);
        s += 2;
    }
}
/* V1.2 §5 framing against the one pending request; heartbeats per the V1.3 notes: they start with a
 * byte that is no unit of the connection (checked on save), so the first byte decides. */
int dialin_frame(const dialin_expect *e, const unsigned char *b, size_t used, const unsigned char *hb, size_t hb_len,
                 size_t *size, const char **why)
{
    static const char *const none = "";
    *size = 0; *why = none;
    if (!used) return DIALIN_NEED;
    if (hb_len && b[0] == hb[0]) {
        size_t n = used < hb_len ? used : hb_len;
        if (memcmp(b, hb, n)) { *why = "收到无法识别的数据"; return DIALIN_VIOLATION; }
        if (used < hb_len) return DIALIN_NEED;
        *size = hb_len; return DIALIN_FRAME_HEARTBEAT;
    }
    if (!e || !e->fc) { *why = "没有请求时收到数据"; return DIALIN_VIOLATION; }
    if (b[0] != e->unit) { *why = "应答站号与请求不符"; return DIALIN_VIOLATION; }
    if (used < 2) return DIALIN_NEED;
    size_t total;
    if (b[1] == (e->fc | 0x80)) total = 5;
    else if (b[1] != e->fc) { *why = "应答功能码与请求不符"; return DIALIN_VIOLATION; }
    else if (e->write) total = 8;
    else {
        if (used < 3) return DIALIN_NEED;
        size_t expected = e->fc < 3 ? ((size_t)e->quantity + 7) / 8 : (size_t)e->quantity * 2;
        if (b[2] != expected) { *why = "应答字节数与请求不符"; return DIALIN_VIOLATION; }
        total = 5 + expected;
    }
    if (used < total) return DIALIN_NEED;
    unsigned c = dialin_crc(b, total - 2);
    if (b[total - 2] != (c & 0xff) || b[total - 1] != c >> 8) { *why = "应答 CRC 校验错误"; return DIALIN_VIOLATION; }
    *size = total;
    if (total == 5 && b[1] & 0x80) return DIALIN_EXCEPTION;
    if (e->write && memcmp(b + 2, e->echo, 4)) { *why = "写入应答与请求不符"; return DIALIN_VIOLATION; }
    return DIALIN_RESPONSE;
}

/* ---- timers --------------------------------------------------------------------------------- */
static int earlier(size_t a, size_t b) { return E.heap[a]->at < E.heap[b]->at; }
static void heap_swap(size_t a, size_t b)
{ timer *t = E.heap[a]; E.heap[a] = E.heap[b]; E.heap[b] = t; E.heap[a]->index = (int)a; E.heap[b]->index = (int)b; }
static void heap_up(size_t i) { while (i && earlier(i, (i - 1) / 2)) { heap_swap(i, (i - 1) / 2); i = (i - 1) / 2; } }
static void heap_down(size_t i)
{
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < E.heap_count && earlier(l, m)) m = l;
        if (r < E.heap_count && earlier(r, m)) m = r;
        if (m == i) return;
        heap_swap(i, m); i = m;
    }
}
static void timer_clear(timer *t)
{
    if (t->index < 0) return;
    size_t i = (size_t)t->index, last = --E.heap_count;
    t->index = -1;
    if (i == last) return;
    timer *moved = E.heap[last];
    E.heap[i] = moved; moved->index = (int)i;
    heap_up(i); heap_down((size_t)moved->index);
}
static void timer_set(timer *t, long long at)
{
    if (t->index >= 0) { t->at = at; heap_up((size_t)t->index); heap_down((size_t)t->index); return; }
    if (E.heap_count == E.heap_cap) {
        size_t cap = E.heap_cap ? E.heap_cap * 2 : 256;
        timer **grown = realloc(E.heap, cap * sizeof(*grown));
        if (!grown) return;   /* the owner then waits for socket activity; never seen in practice */
        E.heap = grown; E.heap_cap = cap;
    }
    t->at = at; t->index = (int)E.heap_count; E.heap[E.heap_count++] = t; heap_up((size_t)t->index);
}

/* ---- results and lookups ------------------------------------------------------------------- */
static uint64_t wall_ms(void) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000; }
static dialin_result *result_new(const device *d, int kind, size_t blocks)
{
    dialin_result *r = calloc(1, sizeof(*r) + blocks * sizeof(dialin_block_result));
    if (!r) return NULL;
    r->owner = d->cfg.owner; r->token = d->cfg.token; r->kind = kind; r->wall_ms = wall_ms(); r->blocks = blocks;
    return r;
}
static void post(dialin_result *r)
{
    if (!r) return;
    pthread_mutex_lock(&E.lock);
    if (E.results_tail) E.results_tail->next = r; else E.results = r;
    E.results_tail = r;
    pthread_mutex_unlock(&E.lock);
    E.notify_pending = 1;   /* the run loop wakes the runtime, at most every NOTIFY_MS */
}
static void post_text(const device *d, int kind, const char *text)
{
    dialin_result *r = result_new(d, kind, 0);
    if (r && text) snprintf(r->text, sizeof(r->text), "%s", text);
    post(r);
}
static void post_write(const device *d, uint64_t id, int kind, int delivery, unsigned code)
{
    dialin_result *r = result_new(d, kind, 0);
    if (r) { r->write_id = id; r->delivery = delivery; r->code = code; }
    post(r);
}
static unsigned hash(unsigned port, const unsigned char *b, size_t n)
{
    uint32_t h = 2166136261u ^ port;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h % BUCKETS;
}
static group *group_find(unsigned port, const unsigned char *reg, size_t len)
{
    for (group *g = E.groups[hash(port, reg, len)]; g; g = g->next_hash)
        if (g->port->number == port && g->reg_len == len && !memcmp(g->reg, reg, len)) return g;
    return NULL;
}
static device *device_find(uint64_t token)
{
    for (device *d = E.devices[token % BUCKETS]; d; d = d->next_hash) if (d->cfg.token == token) return d;
    return NULL;
}

/* ---- connections ---------------------------------------------------------------------------- */
static void reject(port *p, const conn *c, const char *reason)
{
    pthread_mutex_lock(&E.stats);
    rejection *r = &p->rejected[p->rejected_head];
    p->rejected_head = (p->rejected_head + 1) % REJECTED;
    if (p->rejected_count < REJECTED) p->rejected_count++;
    r->at = wall_ms();
    snprintf(r->peer, sizeof(r->peer), "%s", c->peer);
    snprintf(r->reason, sizeof(r->reason), "%s", reason);
    r->len = (unsigned char)(c->used < sizeof(r->bytes) ? c->used : sizeof(r->bytes));
    memcpy(r->bytes, c->rx, r->len);
    p->rejected_total++;
    pthread_mutex_unlock(&E.stats);
}
static void write_done(device *d, int delivery, unsigned code)
{
    uint64_t id = d->write_id;
    d->write = W_NONE; d->write_id = 0;
    post_write(d, id, DIALIN_WRITE_DONE, delivery, code);
}
static void cycle_done(device *d, long long now)
{
    post(d->cycle);
    d->cycle = NULL; d->cycling = 0; d->block = 0;
    d->due = d->started + d->cfg.poll_ms;
    if (d->due < now) d->due = now;
}
static void cycle_abort(device *d, int state, long long now)
{
    if (!d->cycling) return;
    for (size_t j = d->block; j < d->cfg.blocks; j++) {
        d->cycle->block[j].state = (unsigned char)state;
        d->cycle->block[j].mono_ms = (uint64_t)now; d->cycle->block[j].wall_ms = wall_ms();
    }
    d->block = d->cfg.blocks;
    cycle_done(d, now);
}
static void conn_close(conn *c, const char *why)
{
    if (c->fd < 0) return;
    long long now = gw_now_ms();
    epoll_ctl(E.epoll, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd); c->fd = -1;
    timer_clear(&c->timer);
    if (c->state == C_REG) { E.pending--; pthread_mutex_lock(&E.stats); c->port->pending--; pthread_mutex_unlock(&E.stats); }
    group *g = c->group;
    if (g && g->conn == c) {
        g->conn = NULL;
        timer_clear(&g->timer);
        for (device *d = g->devices; d; d = d->next_in_group) {
            if (d->write == W_SENT) write_done(d, PC_DELIVERY_UNCERTAIN, 0);
            else if (d->write == W_QUEUED) write_done(d, PC_DELIVERY_NOT_SENT, 0);
            cycle_abort(d, DIALIN_READ_LOST, now);
            post_text(d, DIALIN_OFFLINE, why && *why ? why : "连接已断开");
        }
        pthread_mutex_lock(&E.stats); c->port->online -= g->count; pthread_mutex_unlock(&E.stats);
    }
    c->group = NULL; c->busy = NULL;
    if (c->prev) c->prev->next = c->next; else E.conns = c->next;
    if (c->next) c->next->prev = c->prev;
    c->next = E.dead_conns; c->prev = NULL; E.dead_conns = c;
}
static int flush(conn *c)
{
    while (c->tx_off < c->tx_len) {
        ssize_t n = send(c->fd, c->tx + c->tx_off, c->tx_len - c->tx_off, MSG_NOSIGNAL);
        if (n > 0) { c->tx_off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct epoll_event ev = {.events = EPOLLIN | EPOLLOUT, .data.ptr = c};
            epoll_ctl(E.epoll, EPOLL_CTL_MOD, c->fd, &ev);
            return 1;
        }
        conn_close(c, "发送失败");
        return 0;
    }
    if (c->tx_len) {
        c->tx_len = c->tx_off = 0;
        struct epoll_event ev = {.events = EPOLLIN, .data.ptr = c};
        epoll_ctl(E.epoll, EPOLL_CTL_MOD, c->fd, &ev);
    }
    return 1;
}
static int send_frame(conn *c, const unsigned char *b, size_t size)
{
    if (c->tx_len + size > sizeof(c->tx)) { conn_close(c, "发送缓冲已满"); return 0; }
    memcpy(c->tx + c->tx_len, b, size); c->tx_len += size;
    return flush(c);
}
static void send_read(conn *c, device *d, long long now)
{
    const dialin_block *b = &d->cfg.block[d->block];
    unsigned char f[8] = {(unsigned char)d->cfg.unit, b->fc, (unsigned char)(b->address >> 8), (unsigned char)b->address,
                          (unsigned char)(b->quantity >> 8), (unsigned char)b->quantity};
    unsigned crc = dialin_crc(f, 6);
    f[6] = (unsigned char)crc; f[7] = (unsigned char)(crc >> 8);
    c->expect = (dialin_expect){.unit = (unsigned char)d->cfg.unit, .fc = b->fc, .quantity = b->quantity};
    c->busy = d; c->busy_write = 0; c->busy_block = d->block; c->state = C_BUSY;
    if (send_frame(c, f, 8)) timer_set(&c->timer, now + d->cfg.timeout_ms);
}
static void send_write(conn *c, device *d, long long now)
{
    unsigned char f[140];
    f[0] = (unsigned char)d->cfg.unit;
    memcpy(f + 1, d->pdu, d->pdu_size);
    unsigned crc = dialin_crc(f, d->pdu_size + 1);
    f[d->pdu_size + 1] = (unsigned char)crc; f[d->pdu_size + 2] = (unsigned char)(crc >> 8);
    c->expect = (dialin_expect){.unit = (unsigned char)d->cfg.unit, .fc = d->pdu[0], .write = 1};
    memcpy(c->expect.echo, d->pdu + 1, 4);
    c->busy = d; c->busy_write = 1; c->state = C_BUSY;
    d->write = W_SENT;
    post_write(d, d->write_id, DIALIN_WRITE_SENT, PC_DELIVERY_PENDING, 0);
    if (send_frame(c, f, d->pdu_size + 3)) timer_set(&c->timer, now + d->cfg.timeout_ms);
}
/* Finish a device's active cycle before writing to it so its pre-write samples
 * are published before the write invalidates them. Other writes keep priority. */
static void group_kick(group *g, long long now)
{
    conn *c = g->conn;
    if (!c || c->state != C_IDLE) return;
    timer_clear(&g->timer);
    device *d, *next = NULL;
    long long soonest = 0;
    for (d = g->devices; d; d = d->next_in_group) if (d->write == W_QUEUED && !d->cycling) { send_write(c, d, now); return; }
    for (d = g->devices; d; d = d->next_in_group) if (d->cycling) { send_read(c, d, now); return; }
    for (d = g->devices; d; d = d->next_in_group) {
        if (!d->cfg.blocks) continue;
        if (d->due <= now && (!next || d->due < next->due)) next = d;
        if (!soonest || d->due < soonest) soonest = d->due;
    }
    if (next) {
        next->cycle = result_new(next, DIALIN_CYCLE, next->cfg.blocks);
        if (!next->cycle) { next->due = now + next->cfg.poll_ms; timer_set(&g->timer, next->due); return; }
        next->cycling = 1; next->block = 0; next->started = now;
        send_read(c, next, now);
        return;
    }
    if (soonest) timer_set(&g->timer, soonest);
}
static void response(conn *c, int kind, const unsigned char *frame, long long now)
{
    device *d = c->busy;
    timer_clear(&c->timer);
    if (c->busy_write) {
        if (d && d->write == W_SENT) write_done(d, kind == DIALIN_RESPONSE ? PC_DELIVERY_ACKNOWLEDGED : PC_DELIVERY_REJECTED, kind == DIALIN_EXCEPTION ? frame[2] : 0);
    } else if (d && d->cycling && c->busy_block == d->block) {
        dialin_block_result *b = &d->cycle->block[d->block];
        b->mono_ms = (uint64_t)now; b->wall_ms = wall_ms();
        if (kind == DIALIN_EXCEPTION) { b->state = DIALIN_READ_EXCEPTION; b->code = frame[2]; }
        else { b->state = DIALIN_READ_OK; b->size = frame[2]; memcpy(b->data, frame + 3, frame[2]); }
        if (++d->block >= d->cfg.blocks) cycle_done(d, now);
    }
    c->busy = NULL; c->expect.fc = 0; c->state = C_GAP;
    timer_set(&c->timer, now + GAP_MS);
}
static void heartbeat_seen(group *g, long long now)
{
    if (now - g->heartbeat_posted < 1000) return;
    g->heartbeat_posted = now;
    for (device *d = g->devices; d; d = d->next_in_group) post_text(d, DIALIN_HEARTBEAT_SEEN, NULL);
}
static void consume(conn *c, size_t size) { memmove(c->rx, c->rx + size, c->used - size); c->used -= size; }
static int registration(conn *c, long long now)
{
    port *p = c->port;
    size_t len = p->reg_len;
    if (!len || c->used < len) return 1;
    group *g = group_find(p->number, c->rx, len);
    if (!g) { reject(p, c, "不认识的注册包"); conn_close(c, NULL); return 0; }
    size_t off = len;
    while (off < c->used) {   /* only whole heartbeats may follow the packet (V1.2 §3.3 item 5) */
        size_t size; const char *why;
        int k = dialin_frame(NULL, c->rx + off, c->used - off, g->heartbeat, g->heartbeat_len, &size, &why);
        if (k == DIALIN_NEED) break;
        if (k != DIALIN_FRAME_HEARTBEAT) { reject(p, c, "注册包后有多余数据"); conn_close(c, NULL); return 0; }
        off += size;
    }
    consume(c, off);
    E.pending--;
    pthread_mutex_lock(&E.stats); p->pending--; pthread_mutex_unlock(&E.stats);
    c->state = C_IDLE;
    timer_clear(&c->timer);
    if (g->conn) conn_close(g->conn, "设备重新连入，旧连接已关闭");
    static const unsigned char ack[6] = {0x52, 0x41, 0x01, 0x00, 0x41, 0x18};
    if (!send_frame(c, ack, sizeof(ack))) return 0;
    c->group = g; g->conn = c;
    pthread_mutex_lock(&E.stats); p->online += g->count; pthread_mutex_unlock(&E.stats);
    for (device *d = g->devices; d; d = d->next_in_group) { post_text(d, DIALIN_ONLINE, c->peer); d->due = now; }
    group_kick(g, now);
    return 1;
}
static int process(conn *c)
{
    long long now = gw_now_ms();
    if (c->state == C_REG) return registration(c, now);
    if (c->state == C_QUIET) {
        c->used = 0;
        if (now >= c->quiet_cap) { conn_close(c, "超时后仍持续收到数据，已断开等待设备重连"); return 0; }
        timer_set(&c->timer, now + QUIET_MS);
        return 1;
    }
    group *g = c->group;
    while (c->used && c->fd >= 0) {
        size_t size; const char *why;
        int k = dialin_frame(c->state == C_BUSY ? &c->expect : NULL, c->rx, c->used, g->heartbeat, g->heartbeat_len, &size, &why);
        if (k == DIALIN_NEED) return 1;
        if (k == DIALIN_VIOLATION) { conn_close(c, why); return 0; }
        if (k == DIALIN_FRAME_HEARTBEAT) heartbeat_seen(g, now);
        else response(c, k, c->rx, now);
        consume(c, size);
    }
    return c->fd >= 0;
}
static void receive(conn *c)
{
    for (int i = 0; i < READS_PER_EVENT && c->fd >= 0; i++) {
        if (c->used == BUFFER) { conn_close(c, "接收缓冲溢出"); return; }
        ssize_t n = read(c->fd, c->rx + c->used, BUFFER - c->used);
        if (n > 0) { c->used += (size_t)n; if (!process(c)) return; continue; }
        if (n == 0) { conn_close(c, "设备断开了连接"); return; }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) conn_close(c, "连接出错");
        return;
    }
}
static void conn_timeout(conn *c)
{
    long long now = gw_now_ms();
    if (c->state == C_REG) { reject(c->port, c, "注册超时"); conn_close(c, NULL); return; }
    if (c->state == C_BUSY) {
        device *d = c->busy;
        if (c->busy_write) { if (d && d->write == W_SENT) write_done(d, PC_DELIVERY_UNCERTAIN, 0); }
        else if (d && d->cycling && c->busy_block == d->block) {
            d->cycle->block[d->block].state = DIALIN_READ_TIMEOUT;
            d->cycle->block[d->block].mono_ms = (uint64_t)now; d->cycle->block[d->block].wall_ms = wall_ms();
            d->block++;
            cycle_abort(d, DIALIN_READ_SKIPPED, now);   /* a dead meter must not hold up its neighbours */
        }
        c->busy = NULL; c->expect.fc = 0; c->used = 0;
        c->state = C_QUIET; c->quiet_cap = now + QUIET_CAP_MS;
        timer_set(&c->timer, now + QUIET_MS);
        return;
    }
    c->state = C_IDLE;
    if (c->group) group_kick(c->group, now);
}

/* ---- ports ---------------------------------------------------------------------------------- */
static void port_notify(port *p)
{
    for (group *g = p->groups; g; g = g->next_in_port)
        for (device *d = g->devices; d; d = d->next_in_group) post_text(d, DIALIN_PORT, p->error);
}
static void port_listen(port *p)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), on = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)p->number), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct epoll_event ev = {.events = EPOLLIN, .data.ptr = p};
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 1024) || epoll_ctl(E.epoll, EPOLL_CTL_ADD, fd, &ev)) {
        char why[96];
        snprintf(why, sizeof(why), "端口 %u 无法监听：%s", p->number, errno == EADDRINUSE ? "已被占用" : strerror(errno));
        if (fd >= 0) close(fd);
        int changed = strcmp(why, p->error) != 0;
        pthread_mutex_lock(&E.stats); snprintf(p->error, sizeof(p->error), "%s", why); pthread_mutex_unlock(&E.stats);
        if (changed) port_notify(p);
        timer_set(&p->timer, gw_now_ms() + RETRY_MS);
        return;
    }
    int had_error = p->error[0] != 0;
    pthread_mutex_lock(&E.stats); p->fd = fd; p->listening = 1; p->error[0] = 0; pthread_mutex_unlock(&E.stats);
    if (had_error) port_notify(p);
}
static port *port_get(unsigned number)
{
    for (port *p = E.ports; p; p = p->next) if (p->number == number) return p;
    port *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->tag = TAG_PORT; p->fd = -1; p->number = number;
    p->timer = (timer){0, -1, T_PORT, p};
    pthread_mutex_lock(&E.stats); p->next = E.ports; E.ports = p; pthread_mutex_unlock(&E.stats);
    port_listen(p);
    return p;
}
static void port_close(port *p)
{
    timer_clear(&p->timer);
    if (p->fd >= 0) { if (!p->paused) epoll_ctl(E.epoll, EPOLL_CTL_DEL, p->fd, NULL); close(p->fd); }
    for (conn *c = E.conns, *next; c; c = next) { next = c->next; if (c->port == p) conn_close(c, NULL); }
    pthread_mutex_lock(&E.stats);
    p->fd = -1; p->listening = 0;
    for (port **at = &E.ports; *at; at = &(*at)->next) if (*at == p) { *at = p->next; break; }
    pthread_mutex_unlock(&E.stats);
    p->next = E.dead_ports; E.dead_ports = p;
}
/* All places for unregistered connections taken: the one waiting longest goes. A real DTU sends its packet
 * right after connecting, so idle connections cannot keep it out (docs/94 §16). */
static int evict_oldest_pending(void)
{
    conn *oldest = NULL;
    for (conn *c = E.conns; c; c = c->next)
        if (c->fd >= 0 && c->state == C_REG && (!oldest || c->timer.at < oldest->timer.at)) oldest = c;
    if (!oldest) return 0;
    reject(oldest->port, oldest, "等待注册的连接已满，关闭了等待最久的一条");
    conn_close(oldest, NULL);
    return 1;
}
static void port_accept(port *p)
{
    for (int i = 0; i < 64 && p->fd >= 0; i++) {
        struct sockaddr_storage sa;
        socklen_t len = sizeof(sa);
        int fd = accept4(p->fd, (struct sockaddr *)&sa, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {   /* would wake us at once again */
                epoll_ctl(E.epoll, EPOLL_CTL_DEL, p->fd, NULL); p->paused = 1;
                pthread_mutex_lock(&E.stats); p->dropped++; pthread_mutex_unlock(&E.stats);
                timer_set(&p->timer, gw_now_ms() + PAUSE_MS);
            }
            return;
        }
        if (E.pending >= PENDING_MAX) evict_oldest_pending();
        conn *c = E.pending < PENDING_MAX ? calloc(1, sizeof(*c)) : NULL;
        if (!c) { close(fd); pthread_mutex_lock(&E.stats); p->dropped++; pthread_mutex_unlock(&E.stats); continue; }
        c->tag = TAG_CONN; c->fd = fd; c->port = p; c->state = C_REG;
        c->timer = (timer){0, -1, T_CONN, c};
        char host[INET6_ADDRSTRLEN] = "";
        unsigned peer_port = 0;
        if (sa.ss_family == AF_INET) { struct sockaddr_in *s = (struct sockaddr_in *)&sa; inet_ntop(AF_INET, &s->sin_addr, host, sizeof(host)); peer_port = ntohs(s->sin_port); }
        else if (sa.ss_family == AF_INET6) { struct sockaddr_in6 *s = (struct sockaddr_in6 *)&sa; inet_ntop(AF_INET6, &s->sin6_addr, host, sizeof(host)); peer_port = ntohs(s->sin6_port); }
        snprintf(c->peer, sizeof(c->peer), "%s:%u", host, peer_port);
        int on = 1, idle = 60, interval = 10, count = 3;
        unsigned user_timeout = 30000;
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
        setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout, sizeof(user_timeout));
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
        struct epoll_event ev = {.events = EPOLLIN, .data.ptr = c};
        if (epoll_ctl(E.epoll, EPOLL_CTL_ADD, fd, &ev)) { close(fd); free(c); continue; }
        c->next = E.conns; if (E.conns) E.conns->prev = c; E.conns = c;
        E.pending++;
        pthread_mutex_lock(&E.stats); p->pending++; p->accepted++; pthread_mutex_unlock(&E.stats);
        timer_set(&c->timer, gw_now_ms() + REG_TIMEOUT_MS);
    }
}

/* ---- commands ------------------------------------------------------------------------------- */
static void attach(const dialin_device *cfg)
{
    if (device_find(cfg->token) || !cfg->reg_len || cfg->reg_len > DIALIN_REG_MAX || cfg->blocks > DIALIN_BLOCKS) return;
    device *d = calloc(1, sizeof(*d));
    port *p = d ? port_get(cfg->port) : NULL;
    if (!p) { free(d); return; }
    group *g = group_find(cfg->port, cfg->reg, cfg->reg_len);
    if (!g) {
        if (!(g = calloc(1, sizeof(*g)))) { free(d); if (!p->groups) port_close(p); return; }
        g->port = p; g->reg_len = cfg->reg_len; memcpy(g->reg, cfg->reg, cfg->reg_len);
        g->heartbeat_len = cfg->heartbeat_len; memcpy(g->heartbeat, cfg->heartbeat, cfg->heartbeat_len);
        g->timer = (timer){0, -1, T_GROUP, g};
        unsigned h = hash(cfg->port, cfg->reg, cfg->reg_len);
        g->next_hash = E.groups[h]; E.groups[h] = g;
        g->next_in_port = p->groups; p->groups = g;
        pthread_mutex_lock(&E.stats); if (!p->reg_len) p->reg_len = cfg->reg_len; pthread_mutex_unlock(&E.stats);
    }
    d->cfg = *cfg; d->group = g;
    device **tail = &g->devices;   /* append: neighbours keep their order */
    while (*tail) tail = &(*tail)->next_in_group;
    *tail = d; g->count++;
    d->next_hash = E.devices[cfg->token % BUCKETS]; E.devices[cfg->token % BUCKETS] = d;
    pthread_mutex_lock(&E.stats); p->devices++; if (g->conn) p->online++; pthread_mutex_unlock(&E.stats);
    if (p->error[0]) post_text(d, DIALIN_PORT, p->error);
    if (g->conn) { long long now = gw_now_ms(); post_text(d, DIALIN_ONLINE, g->conn->peer); d->due = now; group_kick(g, now); }
}
static void detach(uint64_t token)
{
    device *d = device_find(token);
    if (!d) return;
    group *g = d->group;
    port *p = g->port;
    for (device **at = &E.devices[token % BUCKETS]; *at; at = &(*at)->next_hash) if (*at == d) { *at = d->next_hash; break; }
    for (device **at = &g->devices; *at; at = &(*at)->next_in_group) if (*at == d) { *at = d->next_in_group; break; }
    g->count--;
    if (g->conn && g->conn->busy == d) g->conn->busy = NULL;   /* its answer is consumed and dropped */
    pthread_mutex_lock(&E.stats); p->devices--; if (g->conn) p->online--; pthread_mutex_unlock(&E.stats);
    free(d->cycle); free(d);
    if (g->count) return;
    if (g->conn) conn_close(g->conn, NULL);
    timer_clear(&g->timer);
    unsigned h = hash(p->number, g->reg, g->reg_len);
    for (group **at = &E.groups[h]; *at; at = &(*at)->next_hash) if (*at == g) { *at = g->next_hash; break; }
    for (group **at = &p->groups; *at; at = &(*at)->next_in_port) if (*at == g) { *at = g->next_in_port; break; }
    free(g);
    if (!p->groups) port_close(p);
    else { pthread_mutex_lock(&E.stats); p->reg_len = p->groups->reg_len; pthread_mutex_unlock(&E.stats); }
}
static void write_command(uint64_t token, uint64_t id, const unsigned char *pdu, size_t size)
{
    device *d = device_find(token);
    if (!d) return;
    if (d->write != W_NONE || !d->group->conn || size < 5 || size > sizeof(d->pdu)) { post_write(d, id, DIALIN_WRITE_DONE, PC_DELIVERY_NOT_SENT, 0); return; }
    d->write = W_QUEUED; d->write_id = id; d->pdu_size = size; memcpy(d->pdu, pdu, size);
    group_kick(d->group, gw_now_ms());
}
static void cancel_command(uint64_t token, uint64_t id)
{
    device *d = device_find(token);
    if (d && d->write == W_QUEUED && d->write_id == id) write_done(d, PC_DELIVERY_NOT_SENT, 0);
}
static void commands(void)
{
    pthread_mutex_lock(&E.lock);
    command *c = E.commands;
    E.commands = E.commands_tail = NULL;
    pthread_mutex_unlock(&E.lock);
    while (c) {
        command *next = c->next;
        if (c->kind == CMD_ATTACH) attach(&c->device);
        else if (c->kind == CMD_DETACH) detach(c->token);
        else if (c->kind == CMD_WRITE) write_command(c->token, c->id, c->pdu, c->size);
        else if (c->kind == CMD_CANCEL) cancel_command(c->token, c->id);
        free(c);
        c = next;
    }
}
static int engine_up(void);
static int enqueue(command *c)
{
    if (!c) return -1;
    pthread_mutex_lock(&E.lock);
    if (!E.enabled || (!E.started && engine_up())) { pthread_mutex_unlock(&E.lock); free(c); return -1; }
    if (E.commands_tail) E.commands_tail->next = c; else E.commands = c;
    E.commands_tail = c;
    pthread_mutex_unlock(&E.lock);
    gw_wake(E.wake);
    return 0;
}

/* ---- thread --------------------------------------------------------------------------------- */
static void reap(void)
{
    while (E.dead_conns) { conn *c = E.dead_conns; E.dead_conns = c->next; free(c); }
    while (E.dead_ports) { port *p = E.dead_ports; E.dead_ports = p->next; free(p); }
}
static void expire(long long now)
{
    while (E.heap_count && E.heap[0]->at <= now) {
        timer *t = E.heap[0];
        timer_clear(t);
        if (t->kind == T_CONN) { conn *c = t->owner; if (c->fd >= 0) conn_timeout(c); }
        else if (t->kind == T_GROUP) group_kick(t->owner, now);
        else if (t->kind == T_PORT) {
            port *p = t->owner;
            if (p->fd < 0) port_listen(p);
            else if (p->paused) {   /* rested after running out of descriptors: listen again */
                struct epoll_event ev = {.events = EPOLLIN, .data.ptr = p};
                if (!epoll_ctl(E.epoll, EPOLL_CTL_ADD, p->fd, &ev)) p->paused = 0; else timer_set(&p->timer, now + PAUSE_MS);
            }
        }
    }
}
static void *run(void *unused)
{
    (void)unused;
    struct epoll_event ev[64];
    while (!atomic_load(&E.stop)) {
        long long due = E.heap_count ? E.heap[0]->at : 0;
        if (E.notify_pending && (!due || E.notified + NOTIFY_MS < due)) due = E.notified + NOTIFY_MS;
        gw_timer_at(E.timerfd, due);
        int n = epoll_wait(E.epoll, ev, 64, -1);
        if (n < 0 && errno != EINTR) break;
        for (int i = 0; i < n; i++) {
            void *tag = ev[i].data.ptr;
            if (tag == &WAKE_TAG) { gw_drain(E.wake); commands(); }
            else if (tag == &TICK_TAG) gw_drain(E.timerfd);
            else if (*(int *)tag == TAG_PORT) port_accept(tag);
            else {
                conn *c = tag;
                if (c->fd >= 0 && (ev[i].events & EPOLLOUT)) flush(c);
                if (c->fd >= 0 && (ev[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP))) receive(c);
            }
        }
        long long now = gw_now_ms();
        expire(now);
        if (E.notify_pending && now - E.notified >= NOTIFY_MS) { E.notify_pending = 0; E.notified = now; gw_wake(E.results_fd); }
        reap();
    }
    while (E.ports) {   /* a group always has a device; the last detach of a port closes it */
        port *p = E.ports;
        if (p->groups) detach(p->groups->devices->cfg.token);
        else port_close(p);
    }
    reap();
    return NULL;
}
/* The thread starts with the first dial-in device, so gateways without one run no extra thread. */
int dialin_start(int notify)
{
    pthread_mutex_lock(&E.lock);
    E.results_fd = notify; E.enabled = notify >= 0;
    pthread_mutex_unlock(&E.lock);
    return notify >= 0 ? 0 : -1;
}
static int engine_up(void)   /* E.lock held */
{
    E.epoll = epoll_create1(EPOLL_CLOEXEC);
    E.wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    E.timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    struct epoll_event wake = {.events = EPOLLIN, .data.ptr = &WAKE_TAG}, tick = {.events = EPOLLIN, .data.ptr = &TICK_TAG};
    atomic_store(&E.stop, 0);
    if (E.epoll < 0 || E.wake < 0 || E.timerfd < 0 ||
        epoll_ctl(E.epoll, EPOLL_CTL_ADD, E.wake, &wake) || epoll_ctl(E.epoll, EPOLL_CTL_ADD, E.timerfd, &tick) ||
        pthread_create(&E.thread, NULL, run, NULL)) {
        int *fds[] = {&E.epoll, &E.wake, &E.timerfd};
        for (unsigned i = 0; i < 3; i++) if (*fds[i] >= 0) { close(*fds[i]); *fds[i] = -1; }
        return -1;
    }
    E.started = 1;
    return 0;
}
void dialin_stop(void)
{
    pthread_mutex_lock(&E.lock);
    int started = E.started;
    E.started = 0; E.enabled = 0;
    pthread_mutex_unlock(&E.lock);
    if (!started) return;
    atomic_store(&E.stop, 1);
    gw_wake(E.wake);
    pthread_join(E.thread, NULL);
    pthread_mutex_lock(&E.lock);
    while (E.commands) { command *c = E.commands; E.commands = c->next; free(c); }
    while (E.results) { dialin_result *r = E.results; E.results = r->next; free(r); }
    E.commands_tail = NULL; E.results_tail = NULL;
    pthread_mutex_unlock(&E.lock);
    close(E.epoll); close(E.wake); close(E.timerfd);
    E.epoll = E.wake = E.timerfd = E.results_fd = -1;
    free(E.heap); E.heap = NULL; E.heap_count = E.heap_cap = 0;
    E.pending = 0;
}
uint64_t dialin_token(void) { return atomic_fetch_add(&E.tokens, 1) + 1; }
dialin_result *dialin_take(void)
{
    pthread_mutex_lock(&E.lock);
    dialin_result *r = E.results;
    if (r) { E.results = r->next; if (!E.results) E.results_tail = NULL; r->next = NULL; }
    pthread_mutex_unlock(&E.lock);
    return r;
}
int dialin_attach(const dialin_device *d)
{
    command *c = calloc(1, sizeof(*c));
    if (c) { c->kind = CMD_ATTACH; c->device = *d; c->token = d->token; }
    return enqueue(c);
}
void dialin_detach(uint64_t token)
{
    command *c = calloc(1, sizeof(*c));
    if (c) { c->kind = CMD_DETACH; c->token = token; }
    enqueue(c);
}
int dialin_write(uint64_t token, uint64_t id, const unsigned char *pdu, size_t size)
{
    if (size > sizeof(((command *)0)->pdu)) return -1;
    command *c = calloc(1, sizeof(*c));
    if (c) { c->kind = CMD_WRITE; c->token = token; c->id = id; c->size = size; memcpy(c->pdu, pdu, size); }
    return enqueue(c);
}
int dialin_cancel(uint64_t token, uint64_t id)
{
    command *c = calloc(1, sizeof(*c));
    if (c) { c->kind = CMD_CANCEL; c->token = token; c->id = id; }
    return enqueue(c);
}
cJSON *dialin_status(unsigned number)
{
    cJSON *list = cJSON_CreateArray();
    pthread_mutex_lock(&E.stats);
    for (port *p = E.ports; p; p = p->next) {
        if (number && p->number != number) continue;
        cJSON *o = cJSON_CreateObject(), *rejected;
        cJSON_AddNumberToObject(o, "port", p->number);
        cJSON_AddBoolToObject(o, "listening", p->listening);
        cJSON_AddStringToObject(o, "error", p->error);
        cJSON_AddNumberToObject(o, "registrationLength", (double)p->reg_len);
        cJSON_AddNumberToObject(o, "devices", p->devices);
        cJSON_AddNumberToObject(o, "online", p->online);
        cJSON_AddNumberToObject(o, "registering", p->pending);
        cJSON_AddNumberToObject(o, "accepted", (double)p->accepted);
        cJSON_AddNumberToObject(o, "rejectedTotal", (double)p->rejected_total);
        cJSON_AddNumberToObject(o, "dropped", (double)p->dropped);
        rejected = cJSON_AddArrayToObject(o, "rejected");
        for (unsigned i = 0; i < p->rejected_count; i++) {   /* newest first */
            const rejection *r = &p->rejected[(p->rejected_head + REJECTED - 1 - i) % REJECTED];
            char hexed[64 * 3 + 1] = "", text[65] = "";
            for (unsigned j = 0; j < r->len; j++) {
                snprintf(hexed + j * 3, 4, j + 1 < r->len ? "%02X " : "%02X", r->bytes[j]);
                text[j] = r->bytes[j] >= 0x20 && r->bytes[j] < 0x7f ? (char)r->bytes[j] : '.';
            }
            cJSON *e = cJSON_CreateObject();
            cJSON_AddNumberToObject(e, "at", (double)r->at);
            cJSON_AddStringToObject(e, "peer", r->peer);
            cJSON_AddStringToObject(e, "hex", hexed);
            cJSON_AddStringToObject(e, "text", text);
            cJSON_AddNumberToObject(e, "length", r->len);
            cJSON_AddStringToObject(e, "reason", r->reason);
            cJSON_AddItemToArray(rejected, e);
        }
        cJSON_AddItemToArray(list, o);
    }
    pthread_mutex_unlock(&E.stats);
    return list;
}
