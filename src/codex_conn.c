/* codex_conn.c — 单 owner 的异步 JSON-RPC 状态机。
 * mailbox/eventfd、非阻塞 pipe、timerfd、SIGCHLD/signalfd 驱动;
 * 不等待响应、不定期扫队列。HTTP 完成事件按 cookie 投递到主线程。
 */
#include "gw.h"
#include "uploads.h"
#include "file_delivery.h"
#include "apps_context.h"
#include "disk.h"
#include "settings.h"
#include "permissions.h"
#include "recovery.h"
#include <stdatomic.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/signalfd.h>
#include <sys/random.h>
#include <poll.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include "response_style.h"

#define MAX_APPROVALS 4
#define MAX_PENDING 16
#define MAX_MBOX 32
#define APPROVAL_TTL_MS 60000
#define BOOT_TIMEOUT_MS 10000
#define PIPE_TIMEOUT_MS 5000
#define FRAME_MAX (2 * 1024 * 1024)
#define TX_MAX (1024 * 1024)

typedef struct {
    long long req_id;
    int used, answered, permission_request, allow_session;
    char key[GW_SECURITY_ID_LEN + 1];
    char kind[48], threadId[80], turnId[80], itemId[96];
    char command[256], reason[900];
    char details[16385]; /* Exact bounded approval scope; never silently truncate. */
    long long expire_ms;
} approval;

enum { OP_THREAD_LIST = 1, OP_THREAD_NEW, OP_THREAD_READ,
       OP_THREAD_ITEMS, OP_TURN_START, OP_TURN_INT, OP_APPROVAL, OP_THREAD_DELETE };
typedef struct {
    int op;
    uint64_t cookie;
    long long deadline, req_id;
    char threadId[80], turnId[80], text[GW_TEXT_MAX + 1], decision[24];
    char approval_key[GW_SECURITY_ID_LEN + 1];
    char cursor[GW_CURSOR_MAX + 1], search[GW_SEARCH_MAX + 1];
    char cwd[768], developer_instructions[GW_DEVELOPER_INSTRUCTIONS_MAX + 1];
    gw_file files[GW_FILES_MAX];
    int file_count;
    char history[GW_HISTORY_CONTEXT_MAX + 1];  /* resolved device history references, may be empty */
    char devices[GW_DEVICE_CONTEXT_MAX + 1];   /* attached plugin devices, may be empty */
    char apps[GW_APP_CONTEXT_MAX + 1];         /* attached gateway apps (docs/95 §7), may be empty */
} mbox_op;
enum { TURN_DIRECT, TURN_LOOKUP, TURN_RESUMING, TURN_RETRY };
#define MANAGED_PROVIDER_PREFIX "gateway_managed_"
typedef struct {
    long long id, deadline;
    uint64_t cookie;
    int op, used, turn_phase, turn_started, had_frame_gap;
    char deleted_thread[80];
    cJSON *turn_params; /* Bounded by the validated mailbox; one active turn. */
} pending_request;
typedef struct tx_frame {
    struct tx_frame *next;
    size_t len, pos;
    char data[];
} tx_frame;

typedef struct {
    atomic_int stopping;
    atomic_int restart_requested, model_call, spawn_error, held;
    _Atomic cx_maintenance_t maintenance;
    atomic_uint applied_revision, applied_proxy_revision, permission_revision;
    _Atomic cx_state_t state;
    char version[40];
    /* Worker state starts here. Public snapshots can run during startup. */
    pthread_t tid;
    int started, terminating, interrupt_pending;
    pid_t pid;
    int wfd, rfd, wakefd, timerfd, sigfd;
    int attempt;
    long long next_id, boot_id, boot_deadline, retry_at, kill_at, write_deadline;
    char rbuf[FRAME_MAX]; size_t rlen;
    tx_frame *tx_head, *tx_tail; size_t tx_bytes;
    char cur_thread[80], cur_turnId[80];
    char managed_provider[64], applied_model[128];
    char applied_base_url[512];
    int applied_keyless;
    uint64_t card_turn_serial;
    uint64_t sync_turn_serial;
    long long sync_id, sync_until;
    int watch_idle;
    char card_boot_id[33];
    long long pending_turn_id;
    approval appr[MAX_APPROVALS];
    pending_request pending[MAX_PENDING];
    mbox_op mb[MAX_MBOX]; int mb_n, mb_head;

    char codex_bin[128], cwd[96], stderr_log[128];
} connector_state;
static connector_state g;
/* Outlives the connector, including late storage callbacks during shutdown. */
static pthread_mutex_t mailbox_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t version_lock = PTHREAD_MUTEX_INITIALIZER;

static long long now_ms(void) { return gw_now_ms(); }
static void connection_die(void);
static void maybe_interrupt(void);
static const char *model_message(int code)
{
    static const char *const detail[] = {
        "尚未验证模型调用", "最近一次模型调用成功", "最近一次模型调用失败，请检查服务地址和模型配置",
        "模型鉴权失败，请检查 API 密钥和账户权限", "服务限流或额度不足，请检查服务商账户",
        "模型不存在或当前账户无权使用", "模型连接失败或超时，请检查外网、DNS 和服务地址",
        "安全连接失败，请检查设备时间与服务证书"
    };
    return detail[code >= 0 && code < (int)(sizeof(detail) / sizeof(detail[0])) ? code : 2];
}

static int record_model_error(const char *s)
{
    /* Publish a category, never a raw provider message which could echo secrets. */
    int code = 2;
    if (strstr(s, "401") || strstr(s, "403") || strcasestr(s, "api key") || strcasestr(s, "unauthorized")) code = 3;
    else if (strstr(s, "429") || strcasestr(s, "quota") || strcasestr(s, "balance")) code = 4;
    else if (strcasestr(s, "model") && (strcasestr(s, "not found") || strcasestr(s, "not exist"))) code = 5;
    else if (strcasestr(s, "timeout") || strcasestr(s, "timed out") || strcasestr(s, "connect") || strcasestr(s, "dns")) code = 6;
    else if (strcasestr(s, "tls") || strcasestr(s, "certificate")) code = 7;
    atomic_store(&g.model_call, code);
    return code;
}
static const char *jstr(const cJSON *o, const char *k)
{
    const cJSON *v = o ? cJSON_GetObjectItem(o, k) : NULL;
    if (!v || !cJSON_IsString(v) || !v->valuestring) return "";
    return v->valuestring;
}

static double jnum(const cJSON *o, const char *k)
{
    const cJSON *v = o ? cJSON_GetObjectItem(o, k) : NULL;
    return (v && cJSON_IsNumber(v)) ? v->valuedouble : 0.0;
}

#include "codex_frame.inc"
static large_frame oversized;

static int command_delta_method(const char *method)
{
    return !strcmp(method, "item/commandExecution/outputDelta") ||
           !strcmp(method, "item/commandExecution/delta");
}

static void st_set(char *dst, size_t sz, const char *src)
{
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= sz) n = sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void set_turn_id(const char *id)
{
    pthread_mutex_lock(&mailbox_lock);
    st_set(g.cur_turnId, sizeof(g.cur_turnId), id);
    pthread_mutex_unlock(&mailbox_lock);
}

static const char *notification_turn_id(const cJSON *params)
{
    const char *id = jstr(params, "turnId");
    return *id ? id : jstr(cJSON_GetObjectItem(params, "turn"), "id");
}

static void capture_turnId(const cJSON *params)
{
    const char *thread = jstr(params, "threadId");
    if (thread[0] && g.cur_thread[0] && strcmp(thread, g.cur_thread)) return;
    const char *t = notification_turn_id(params);
    if (g.state == CXS_TURN_RUNNING && t[0] && !g.cur_turnId[0]) set_turn_id(t);
    maybe_interrupt();
}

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

static void broadcast(const char *ev, const cJSON *payload)
{
    char *s = payload ? cJSON_PrintUnformatted(payload) : NULL;
    httpd_broadcast(ev, s);
    if (s) cJSON_free(s);
}

static int pauses_child(cx_maintenance_t mode)
{
    return mode == CX_DRAIN || mode == CX_BLOCKED;
}

static int allows_request(cx_maintenance_t mode, int op)
{
    return mode == CX_NORMAL ||
           (mode == CX_DRAIN && (op == OP_THREAD_LIST || op == OP_THREAD_READ || op == OP_THREAD_ITEMS ||
                                 op == OP_TURN_INT || op == OP_APPROVAL));
}

static void broadcast_conn(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", state_str(cx_state_now()));
    cJSON_AddNumberToObject(o, "attempt", g.attempt);
    cJSON_AddStringToObject(o, "threadId", g.cur_thread);
    if (g.state == CXS_TURN_RUNNING) cJSON_AddStringToObject(o, "turnId", g.cur_turnId);
    broadcast("conn_state", o);
    cJSON_Delete(o);
}

static cJSON *triple_json(const char *threadId, const char *turnId, const char *itemId)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "threadId", threadId ? threadId : "");
    cJSON_AddStringToObject(o, "turnId",   turnId   ? turnId   : "");
    cJSON_AddStringToObject(o, "itemId",   itemId   ? itemId   : "");
    return o;
}

static long long next_id(void)
{
    return g.next_id++; /* ID 仅由 owner 线程分配。 */
}


static void complete_request_error(uint64_t cookie, int status, const char *message, int rejected)
{
    if (!cookie) return;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", message);
    if (rejected) cJSON_AddBoolToObject(o, "turnRejected", 1);
    char *s = cJSON_PrintUnformatted(o);
    httpd_complete(cookie, status, s ? s : "{\"error\":\"codex failure\"}");
    free(s); cJSON_Delete(o);
}

static void complete_error(uint64_t cookie, int status, const char *message)
{
    complete_request_error(cookie, status, message, 0);
}

static void pending_clear(pending_request *p)
{
    cJSON_Delete(p->turn_params);
    memset(p, 0, sizeof(*p));
}

static int recovering_turn(const pending_request *p)
{
    return p->op == OP_TURN_START && (p->turn_phase == TURN_LOOKUP || p->turn_phase == TURN_RESUMING);
}

static void fail_all_pending(void)
{
    for (int i = 0; i < MAX_PENDING; i++) {
        pending_request *p = &g.pending[i];
        if (!p->used) continue;
        complete_request_error(p->cookie, 503, "codex 连接已断开", recovering_turn(p));
        pending_clear(p);
    }
}

/* 仅 owner 修改发送队列;遇到 EAGAIN 挂 POLLOUT,不能阻塞审批/超时。 */
static int flush_tx(void)
{
    size_t budget = 256 * 1024;
    while (g.tx_head && budget) {
        tx_frame *f = g.tx_head;
        size_t len = f->len - f->pos;
        if (len > budget) len = budget;
        ssize_t n = write(g.wfd, f->data + f->pos, len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n <= 0) { connection_die(); return -1; }
        f->pos += (size_t)n; budget -= (size_t)n;
        g.write_deadline = now_ms() + PIPE_TIMEOUT_MS;
        if (f->pos == f->len) {
            g.tx_head = f->next; g.tx_bytes -= f->len; free(f);
            if (!g.tx_head) { g.tx_tail = NULL; g.write_deadline = 0; }
        }
    }
    return 0;
}

static int send_raw(const char *s)
{
    if (!s || g.wfd < 0) return -1;
    size_t len = strlen(s) + 1;
    if (len > TX_MAX - g.tx_bytes) { connection_die(); return -1; }
    tx_frame *f = malloc(sizeof(*f) + len);
    if (!f) { connection_die(); return -1; }
    f->next = NULL; f->len = len; f->pos = 0;
    memcpy(f->data, s, len - 1); f->data[len - 1] = '\n';
    if (g.tx_tail) g.tx_tail->next = f;
    else { g.tx_head = f; g.write_deadline = now_ms() + PIPE_TIMEOUT_MS; }
    g.tx_tail = f; g.tx_bytes += len;
    return 0;
}
static int send_request_id(long long id, const char *method, const cJSON *params)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "jsonrpc", "2.0");
    cJSON_AddNumberToObject(m, "id", (double)id);
    cJSON_AddStringToObject(m, "method", method);
    /* codex 0.153 校验 params 字段必须存在,空请求也得带 {} */
    if (params) cJSON_AddItemToObject(m, "params", cJSON_Duplicate(params, 1));
    else { cJSON *e = cJSON_CreateObject(); cJSON_AddItemToObject(m, "params", e); }
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    int ok = send_raw(s);
    cJSON_free(s);
    return ok;
}

static long long send_request(const char *method, const cJSON *params)
{
    long long id = next_id();
    return send_request_id(id, method, params) ? -1 : id;
}

static int thread_not_loaded(const cJSON *error, const char *thread)
{
    const char *msg = jstr(error, "message"), *prefix = "thread not found: ";
    return thread[0] && !strncmp(msg, prefix, strlen(prefix)) &&
           !strcmp(msg + strlen(prefix), thread);
}

/* Only an explicit rejection can retry. Keep the original cookie/deadline/input;
 * new IDs discard late responses. No retry after an ambiguous timeout/write. */
static void managed_model(cJSON *params, int include_provider)
{
    if (!g.applied_model[0]) return;
    cJSON_AddStringToObject(params, "model", g.applied_model);
    if (include_provider) cJSON_AddStringToObject(params, "modelProvider", g.managed_provider);
}

static int current_model_generation(void)
{
    model_settings model; proxy_settings proxy;
    settings_model_copy(&model); proxy_copy(&proxy);
    int current = model.revision == atomic_load(&g.applied_revision) &&
                  proxy.revision == atomic_load(&g.applied_proxy_revision);
    explicit_bzero(&model, sizeof(model)); explicit_bzero(&proxy, sizeof(proxy));
    return current;
}

static void advance_turn(pending_request *p, int phase, const char *method, const cJSON *params)
{
    if (now_ms() >= p->deadline) {
        complete_request_error(p->cookie, 504, "codex 请求超时", 1);
        pending_clear(p);
        connection_die();
        return;
    }
    p->turn_phase = phase;
    p->id = next_id();
    g.pending_turn_id = p->id;
    if (send_request_id(p->id, method, params)) connection_die();
}

static void resume_turn(pending_request *p, const char *provider)
{
    cJSON *resume = cJSON_CreateObject();
    cJSON_AddStringToObject(resume, "threadId", jstr(p->turn_params, "threadId"));
    cJSON_AddBoolToObject(resume, "excludeTurns", 1);
    int legacy = g.applied_model[0] && strcmp(provider, g.managed_provider) &&
        !strncmp(provider, MANAGED_PROVIDER_PREFIX, sizeof(MANAGED_PROVIDER_PREFIX) - 1) &&
        gw_valid_security_id(provider + sizeof(MANAGED_PROVIDER_PREFIX) - 1);
    managed_model(resume, !legacy);
    if (legacy) {
        /* Codex binds a persisted thread to its provider name. Restore the old
         * gateway-owned name for this resume using the current gateway service. */
        cJSON_AddStringToObject(resume, "modelProvider", provider);
        cJSON *config = cJSON_AddObjectToObject(resume, "config");
        cJSON *providers = cJSON_AddObjectToObject(config, "model_providers");
        cJSON *alias = cJSON_AddObjectToObject(providers, provider);
        cJSON_AddStringToObject(alias, "name", "Gateway model");
        cJSON_AddStringToObject(alias, "base_url", g.applied_base_url);
        cJSON_AddStringToObject(alias, "wire_api", "responses");
        cJSON_AddBoolToObject(alias, "requires_openai_auth", 0);
        if (!g.applied_keyless) cJSON_AddStringToObject(alias, "env_key", "GW_MODEL_API_KEY");
    }
    permissions_resume(resume, p->turn_params);
    advance_turn(p, TURN_RESUMING, "thread/resume", resume);
    cJSON_Delete(resume);
}

static void maybe_interrupt(void)
{
    if (!g.interrupt_pending || !g.cur_turnId[0] || g.state != CXS_TURN_RUNNING) return;
    g.interrupt_pending = 0;
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "threadId", g.cur_thread);
    cJSON_AddStringToObject(p, "turnId", g.cur_turnId);
    send_request("turn/interrupt", p);
    cJSON_Delete(p);
}

static int send_notify(const char *method, const cJSON *params)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "jsonrpc", "2.0");
    cJSON_AddStringToObject(m, "method", method);
    if (params) cJSON_AddItemToObject(m, "params", cJSON_Duplicate(params, 1));
    else { cJSON *e = cJSON_CreateObject(); cJSON_AddItemToObject(m, "params", e); }
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    int rc = send_raw(s);
    cJSON_free(s);
    return rc;
}

static int send_respond(long long id, const char *decision)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "jsonrpc", "2.0");
    cJSON_AddNumberToObject(m, "id", (double)id);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "decision", decision);
    cJSON_AddItemToObject(m, "result", r);
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    int rc = send_raw(s);
    cJSON_free(s);
    return rc;
}

static int send_permission_response(long long id, const char *details, int accept)
{
    cJSON *m = cJSON_CreateObject(), *result = cJSON_CreateObject();
    cJSON *scope = details ? cJSON_Parse(details) : NULL;
    const cJSON *permissions = cJSON_GetObjectItemCaseSensitive(scope, "permissions");
    cJSON_AddStringToObject(m, "jsonrpc", "2.0"); cJSON_AddNumberToObject(m, "id", (double)id);
    cJSON_AddItemToObject(result, "permissions", accept && cJSON_IsObject(permissions) ? cJSON_Duplicate(permissions, 1) : cJSON_CreateObject());
    /* A broader session grant is deliberately not offered for a permissions request. */
    cJSON_AddStringToObject(result, "scope", "turn"); cJSON_AddItemToObject(m, "result", result);
    char *s = cJSON_PrintUnformatted(m); int rc = send_raw(s);
    free(s); cJSON_Delete(scope); cJSON_Delete(m); return rc;
}
static int respond_approval(const approval *a, const char *decision)
{
    if (a->permission_request) return send_permission_response(a->req_id, a->details, !strcmp(decision, "accept"));
    if (!a->allow_session && !strcmp(decision, "acceptForSession")) decision = "decline";
    return send_respond(a->req_id, decision);
}

/* ── 审批 ── */

static approval *appr_find(long long req_id)
{
    for (int i = 0; i < MAX_APPROVALS; i++)
        if (g.appr[i].used && g.appr[i].req_id == req_id) return &g.appr[i];
    return NULL;
}

static int appr_any_pending(void)
{
    for (int i = 0; i < MAX_APPROVALS; i++)
        if (g.appr[i].used && !g.appr[i].answered) return 1;
    return 0;
}

static void appr_close_broadcast(const approval *a, const char *by, const char *decision)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", (double)a->req_id);
    cJSON_AddStringToObject(o, "approvalKey", a->key);
    cJSON_AddStringToObject(o, "by", by);
    if (decision) cJSON_AddStringToObject(o, "decision", decision);
    broadcast("approval_closed", o);
    cJSON_Delete(o);
    led_set_approval(appr_any_pending());
}

static void handle_approval_request(const cJSON *m, long long id)
{
    if (appr_find(id)) return; /* 重复请求不占新槽或重置超时时间。 */
    const cJSON *params = cJSON_GetObjectItem(m, "params");
    int permissions = !strcmp(jstr(m, "method"), "item/permissions/requestApproval");
    cJSON *details = cJSON_CreateObject();
    const char *fields[] = {"command", "cwd", "grantRoot", "permissions", "additionalPermissions", "networkApprovalContext", "reason"};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(params, fields[i]);
        if (v && !cJSON_IsNull(v)) cJSON_AddItemToObject(details, fields[i], cJSON_Duplicate(v, 1));
    }
    char *detail = cJSON_PrintUnformatted(details); cJSON_Delete(details);
    approval *a = NULL;
    for (int i = 0; i < MAX_APPROVALS; i++) if (!g.appr[i].used) { a = &g.appr[i]; break; }
    char key[GW_SECURITY_ID_LEN + 1];
    if (!a || !detail || strlen(detail) >= sizeof(a->details) ||
        gw_random_id(key) ||
        (permissions && !cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(params, "permissions")))) {
        /* 槽满:直接 decline,不让模型干等(§7 审批必有应答) */
        gw_log("approval 请求过大、无效或槽满,id=%lld 自动 decline", id);
        if (permissions) send_permission_response(id, NULL, 0); else send_respond(id, "decline");
        free(detail);
        return;
    }
    memset(a, 0, sizeof(*a));
    a->used = 1; a->req_id = id; a->expire_ms = now_ms() + APPROVAL_TTL_MS;
    memcpy(a->key, key, sizeof(key));
    a->permission_request = permissions;
    a->allow_session = !permissions;
    const cJSON *decisions = cJSON_GetObjectItemCaseSensitive(params, "availableDecisions");
    if (cJSON_IsArray(decisions)) {
        a->allow_session = 0;
        const cJSON *d; cJSON_ArrayForEach(d, decisions)
            if (cJSON_IsString(d) && !strcmp(d->valuestring, "acceptForSession") && !permissions) a->allow_session = 1;
    }
    st_set(a->details, sizeof(a->details), detail); free(detail);
    st_set(a->kind, sizeof(a->kind), permissions ? "permissions" : !strcmp(jstr(m, "method"), "item/fileChange/requestApproval") ? "fileChange" : "commandExecution");
    st_set(a->threadId, sizeof(a->threadId), jstr(params, "threadId"));
    st_set(a->turnId,   sizeof(a->turnId),   jstr(params, "turnId"));
    st_set(a->itemId,   sizeof(a->itemId),   jstr(params, "itemId"));
    st_set(a->reason,   sizeof(a->reason),   jstr(params, "reason"));
    const cJSON *cmd = cJSON_GetObjectItem(params, "command");
    if (cmd && cJSON_IsString(cmd) && cmd->valuestring)
        st_set(a->command, sizeof(a->command), cmd->valuestring);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", (double)a->req_id);
    cJSON_AddStringToObject(o, "approvalKey", a->key);
    cJSON_AddStringToObject(o, "kind", a->kind);
    cJSON_AddStringToObject(o, "threadId", a->threadId);
    cJSON_AddStringToObject(o, "turnId", a->turnId);
    cJSON_AddStringToObject(o, "itemId", a->itemId);
    cJSON_AddStringToObject(o, "command", a->command);
    cJSON_AddStringToObject(o, "reason", a->reason);
    cJSON_AddStringToObject(o, "details", a->details);
    cJSON_AddBoolToObject(o, "allowSession", a->allow_session);
    cJSON_AddNumberToObject(o, "ttlSec", APPROVAL_TTL_MS / 1000);
    broadcast("approval_request", o);
    cJSON_Delete(o);
    led_set_approval(1);
    gw_log("approval id=%lld kind=%s", a->req_id, a->kind);
}

static void handle_approval_resolved(const cJSON *params)
{
    const cJSON *rid = params ? cJSON_GetObjectItem(params, "requestId") : NULL;
    long long id = rid ? (long long)rid->valuedouble : -1;
    approval *a = appr_find(id);
    if (a && !a->answered) {
        a->answered = 1;
        a->used = 0;
        appr_close_broadcast(a, "server", NULL);
    }
}

/* ── 读方向:切帧 + 分发(仅 worker) ── */

/* A lost result must never trigger a replay. Query only the active thread;
 * an idle reply establishes that execution ended, not that a command succeeded. */
static void check_turn_after_gap(void)
{
    if (g.state != CXS_TURN_RUNNING || !g.cur_thread[0]) return;
    if (g.sync_id && g.sync_turn_serial == g.card_turn_serial && now_ms() < g.sync_until) return;
    cJSON *p = triple_json(g.cur_thread, g.cur_turnId, NULL);
    broadcast("turn_status_uncertain", p);
    cJSON_Delete(p);
    p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "threadId", g.cur_thread);
    cJSON_AddBoolToObject(p, "includeTurns", 0);
    g.sync_id = send_request("thread/read", p);
    g.sync_turn_serial = g.card_turn_serial;
    g.watch_idle = 1;
    g.sync_until = now_ms() + 5000;
    cJSON_Delete(p);
}

static void finish_uncertain_turn(const cJSON *thread)
{
    if (g.sync_turn_serial != g.card_turn_serial || g.state != CXS_TURN_RUNNING ||
        strcmp(jstr(thread, "id"), g.cur_thread) ||
        strcmp(jstr(cJSON_GetObjectItem(thread, "status"), "type"), "idle")) return;
    cJSON *o = triple_json(g.cur_thread, g.cur_turnId, NULL);
    cJSON_AddStringToObject(o, "message", "本轮已结束，执行结果未确认");
    broadcast("turn_error", o);
    cJSON_Delete(o);
    g.state = CXS_READY;
    set_turn_id(""); led_set_turn(0); g.interrupt_pending = 0;
    broadcast_conn();
}

static void handle_frame(cJSON *m)
{
    if (!cJSON_IsObject(m)) { cJSON_Delete(m); connection_die(); return; }
    cJSON *id   = cJSON_GetObjectItem(m, "id");
    cJSON *meth = cJSON_GetObjectItem(m, "method");
    cJSON *params = cJSON_GetObjectItem(m, "params");
    cJSON *errj = cJSON_GetObjectItem(m, "error");
    if ((id && (!cJSON_IsNumber(id) || id->valuedouble < 0 ||
                id->valuedouble > 9007199254740991.0 ||
                (double)(long long)id->valuedouble != id->valuedouble)) ||
        (meth && !cJSON_IsString(meth))) {
        cJSON_Delete(m); connection_die(); return;
    }

    if (id && meth) {
        /* 服务端 → 本端 请求(审批/Elicitation;id 从 0 起的独立空间,§9-2) */
        const char *mth = meth->valuestring ? meth->valuestring : "";
        if (!strcmp(mth, "item/commandExecution/requestApproval") || !strcmp(mth, "item/fileChange/requestApproval") || !strcmp(mth, "item/permissions/requestApproval")) {
            handle_approval_request(m, (long long)id->valuedouble);
        } else {
            /* Unsupported requests must never look like an approval. */
            cJSON *reply = cJSON_CreateObject(), *error = cJSON_CreateObject();
            cJSON_AddStringToObject(reply, "jsonrpc", "2.0"); cJSON_AddItemToObject(reply, "id", cJSON_Duplicate(id, 1));
            cJSON_AddNumberToObject(error, "code", -32601); cJSON_AddStringToObject(error, "message", "Unsupported server request");
            cJSON_AddItemToObject(reply, "error", error); char *text = cJSON_PrintUnformatted(reply);
            send_raw(text); free(text); cJSON_Delete(reply);
        }
    } else if (id) {
        long long mid = (long long)id->valuedouble;
        const cJSON *res = cJSON_GetObjectItem(m, "result");
        if (mid == g.sync_id && g.sync_id > 0) {
            g.sync_id = 0;
            if (!errj) finish_uncertain_turn(cJSON_GetObjectItem(res, "thread"));
        } else if (mid == g.boot_id && g.state == CXS_INIT) {
            g.boot_id = -1; g.boot_deadline = 0;
            if (errj || !res) { connection_die(); cJSON_Delete(m); return; }
            if (send_notify("initialized", NULL)) { connection_die(); cJSON_Delete(m); return; }
            const char *ua = jstr(res, "userAgent"), *v = strchr(ua, '/');
            pthread_mutex_lock(&version_lock);
            g.version[0] = 0;
            if (v && v[1] >= '0' && v[1] <= '9') {
                size_t length = strcspn(v + 1, " \t\r\n");
                if (length && length < sizeof(g.version)) { memcpy(g.version, v + 1, length); g.version[length] = 0; }
            }
            g.state = CXS_READY;
            pthread_mutex_unlock(&version_lock);
            g.attempt = 0;
            broadcast_conn();
            if (atomic_load(&g.maintenance) == CX_NORMAL)
                httpd_broadcast("thread_status", NULL);
        } else {
            pending_request *p = NULL;
            for (int i = 0; i < MAX_PENDING; i++)
                if (g.pending[i].used && g.pending[i].id == mid) { p = &g.pending[i]; break; }
            if (!p) { cJSON_Delete(m); return; } /* 迟到/重复响应 */
            const char *failure = jstr(errj, "message");
            if (p->op == OP_TURN_START && p->turn_params) {
                const char *thread = jstr(p->turn_params, "threadId");
                if (p->turn_phase == TURN_DIRECT && !p->turn_started &&
                    !g.cur_turnId[0] && thread_not_loaded(errj, thread)) {
                    if (g.applied_model[0]) {
                        cJSON *lookup = cJSON_CreateObject();
                        cJSON_AddStringToObject(lookup, "threadId", thread);
                        cJSON_AddBoolToObject(lookup, "includeTurns", 0);
                        advance_turn(p, TURN_LOOKUP, "thread/read", lookup);
                        cJSON_Delete(lookup);
                    } else resume_turn(p, "");
                    cJSON_Delete(m); return;
                }
                if (p->turn_phase == TURN_LOOKUP) {
                    const cJSON *saved = cJSON_GetObjectItem(res, "thread");
                    resume_turn(p, !errj && !strcmp(jstr(saved, "id"), thread) ? jstr(saved, "modelProvider") : "");
                    cJSON_Delete(m); return;
                }
                if (p->turn_phase == TURN_RESUMING && !errj && res) {
                    if (!strcmp(jstr(cJSON_GetObjectItem(res, "thread"), "id"), thread)) {
                        advance_turn(p, TURN_RETRY, "turn/start", p->turn_params);
                        cJSON_Delete(m); return;
                    }
                    res = NULL; failure = "会话恢复响应无效";
                }
            }
            if (mid == g.pending_turn_id) {
                g.pending_turn_id = -1;
                if (errj || !res) {
                    if (p->turn_phase != TURN_RESUMING &&
                        !thread_not_loaded(errj, jstr(p->turn_params, "threadId")))
                        record_model_error(failure);
                    g.state = CXS_READY; set_turn_id(""); led_set_turn(0);
                    g.interrupt_pending = 0;
                    cJSON *o = triple_json(g.cur_thread, NULL, NULL);
                    cJSON_AddStringToObject(o, "message", failure[0] ? failure : "turn/start failed");
                    broadcast("turn_error", o); cJSON_Delete(o); broadcast_conn();
                } else if (g.state == CXS_TURN_RUNNING) {
                    const char *id = jstr(cJSON_GetObjectItem(res, "turn"), "id");
                    if (*id && !g.cur_turnId[0]) set_turn_id(id);
                    maybe_interrupt();
                }
            }
            if (errj || !res) {
                int rejected = p->op == OP_TURN_START && (p->turn_phase == TURN_RESUMING || (errj && !p->turn_started));
                complete_request_error(p->cookie, 502, failure[0] ? failure : "codex 返回无效响应", rejected);
            } else {
                if(p->op==OP_THREAD_DELETE)disk_thread_deleted(p->deleted_thread);
                char *buf = cJSON_PrintUnformatted(res);
                if (buf) httpd_complete(p->cookie, 200, buf);
                else complete_error(p->cookie, 502, "codex 响应序列化失败");
                free(buf);
            }
            pending_clear(p);
        }
    } else if (meth) {
        /* 通知 → SSE(前端按 threadId 路由) */
        const char *mth = meth->valuestring ? meth->valuestring : "";
        if (!strcmp(mth, "turn/started")) {
            if (!strcmp(jstr(params, "threadId"), g.cur_thread)) {
                for (int i = 0; i < MAX_PENDING; i++)
                    if (g.pending[i].used && g.pending[i].id == g.pending_turn_id)
                        g.pending[i].turn_started = 1;
                g.state = CXS_TURN_RUNNING;
                led_set_turn(1);
                capture_turnId(params);
            }
            cJSON *o = triple_json(jstr(params, "threadId"), notification_turn_id(params), NULL);
            broadcast("turn_started", o); cJSON_Delete(o);
        } else if (!strcmp(mth, "turn/completed")) {
            const char *thread = jstr(params, "threadId"), *turn_id = notification_turn_id(params);
            if (!strcmp(thread, g.cur_thread) && (!*turn_id || !*g.cur_turnId || !strcmp(turn_id, g.cur_turnId))) {
                g.state = CXS_READY;
                led_set_turn(0);
                set_turn_id("");
                g.interrupt_pending = 0;
                broadcast_conn();
            }
            const cJSON *turn = cJSON_GetObjectItem(params, "turn");
            const char *status = jstr(turn, "status");
            cJSON *o = triple_json(thread, turn_id, NULL);
            cJSON_AddStringToObject(o, "status", status);
            if (!strcmp(status, "completed")) atomic_store(&g.model_call, 1);
            else if (!strcmp(status, "failed")) {
                int code = record_model_error(jstr(cJSON_GetObjectItem(turn, "error"), "message"));
                cJSON_AddStringToObject(o, "message", model_message(code));
            }
            broadcast("turn_completed", o); cJSON_Delete(o);
            disk_apps_turn_done(jstr(params, "threadId"), jstr(turn, "id"));   /* change records of attached apps and their cards; look for unregistered programs soon (docs/95, docs/96) */
        } else if (!strcmp(mth, "item/started")) {
            capture_turnId(params);
            const cJSON *item = cJSON_GetObjectItem(params, "item");
            cJSON *o = triple_json(jstr(params, "threadId"), jstr(params, "turnId"),
                                   jstr(item, "id"));
            cJSON_AddStringToObject(o, "type", jstr(item, "type"));
            cJSON_AddStringToObject(o, "command", jstr(item, "command"));
            cJSON_AddStringToObject(o, "phase", jstr(item, "phase"));
            broadcast("item_started", o); cJSON_Delete(o);
        } else if (!strcmp(mth, "item/reasoning/textDelta")) {
            capture_turnId(params);   /* 纯推理流也可能先到,别漏 */
            cJSON *o = triple_json(jstr(params, "threadId"), jstr(params, "turnId"),
                                   jstr(params, "itemId"));
            cJSON_AddStringToObject(o, "delta", jstr(params, "delta"));
            broadcast("reasoning_delta", o); cJSON_Delete(o);
        } else if (!strcmp(mth, "item/agentMessage/delta")) {
            capture_turnId(params);
            cJSON *o = triple_json(jstr(params, "threadId"), jstr(params, "turnId"),
                                   jstr(params, "itemId"));
            cJSON_AddStringToObject(o, "delta", jstr(params, "delta"));
            broadcast("text_delta", o); cJSON_Delete(o);
        } else if (command_delta_method(mth)) {
            capture_turnId(params);
            cJSON *o = triple_json(jstr(params, "threadId"), jstr(params, "turnId"),
                                   jstr(params, "itemId"));
            cJSON_AddStringToObject(o, "delta", jstr(params, "delta"));
            broadcast("cmd_delta", o); cJSON_Delete(o);
        } else if (!strcmp(mth, "item/completed")) {
            capture_turnId(params);
            const cJSON *item = cJSON_GetObjectItem(params, "item");
            if (item) {
                cJSON *wrap = cJSON_CreateObject();
                cJSON_AddStringToObject(wrap, "threadId", jstr(params, "threadId"));
                cJSON_AddStringToObject(wrap, "turnId", jstr(params, "turnId"));
                cJSON_AddItemToObject(wrap, "item", cJSON_Duplicate(item, 1));
                broadcast("item_completed", wrap);
                cJSON_Delete(wrap);
            }
        } else if (!strcmp(mth, "thread/tokenUsage/updated")) {
            /* 0.153 实测键名是 tokenUsage,旧协议写 usage —— 两键都认。
             * 展开成扁平 usage(前端 turnClose 直接读 inputTokens/outputTokens) */
            const cJSON *usage = cJSON_GetObjectItem(params, "tokenUsage");
            if (!usage) usage = cJSON_GetObjectItem(params, "usage");
            if (usage) {
                const cJSON *tot = cJSON_GetObjectItem(usage, "total");
                if (!tot) tot = cJSON_GetObjectItem(usage, "last");
                if (!tot) tot = usage;
                cJSON *wrap = cJSON_CreateObject();
                cJSON_AddStringToObject(wrap, "threadId", jstr(params, "threadId"));
                cJSON_AddStringToObject(wrap, "turnId", jstr(params, "turnId"));
                cJSON *u = cJSON_CreateObject();
                cJSON_AddNumberToObject(u, "inputTokens",          jnum(tot, "inputTokens"));
                cJSON_AddNumberToObject(u, "outputTokens",         jnum(tot, "outputTokens"));
                cJSON_AddNumberToObject(u, "totalTokens",          jnum(tot, "totalTokens"));
                cJSON_AddNumberToObject(u, "cachedInputTokens",    jnum(tot, "cachedInputTokens"));
                cJSON_AddNumberToObject(u, "reasoningOutputTokens",jnum(tot, "reasoningOutputTokens"));
                cJSON_AddItemToObject(wrap, "usage", u);
                broadcast("tokens", wrap);
                cJSON_Delete(wrap);
            }
        } else if (!strcmp(mth, "error")) {
            record_model_error(jstr(cJSON_GetObjectItem(params, "error"), "message"));
        } else if (!strcmp(mth, "serverRequest/resolved")) {
            handle_approval_resolved(params);
        } else if (!strcmp(mth, "thread/deleted")) {
            disk_thread_deleted(jstr(params,"threadId"));
            broadcast("thread_deleted", params);
        } else if (!strcmp(mth, "thread/status/changed")) {
            httpd_broadcast("thread_status", NULL);
            if (g.watch_idle && g.sync_turn_serial == g.card_turn_serial && g.state == CXS_TURN_RUNNING &&
                !strcmp(jstr(params, "threadId"), g.cur_thread) &&
                !strcmp(jstr(cJSON_GetObjectItem(params, "status"), "type"), "idle")) {
                /* A regular turn/completed may already follow this event in the pipe. */
                g.sync_id = 0;
                check_turn_after_gap();
                g.watch_idle = 0;
            }
        }
        /* 其余通知(initialized 等)忽略 */
    }
    cJSON_Delete(m);
}


static void schedule_retry(void)
{
    if (atomic_load(&g.stopping)) return;
    int delay = 1 << (g.attempt < 5 ? g.attempt : 5);
    if (delay > 30) delay = 30;
    g.attempt++;
    g.retry_at = now_ms() + delay * 1000;
    gw_log("codex 退避 %ds 后重启(第 %d 次)", delay, g.attempt);
    broadcast_conn();
}

static void connection_die(void)
{
    if (g.state == CXS_DEAD && g.rfd < 0 && g.wfd < 0) return;
    gw_log("codex 连接终止(pid=%d)", (int)g.pid);
    g.state = CXS_DEAD;
    led_set_turn(0); led_set_approval(0);
    if (g.rfd >= 0) close(g.rfd);
    if (g.wfd >= 0) close(g.wfd);
    g.rfd = g.wfd = -1; g.rlen = 0; g.sync_id = 0;
    oversized = (large_frame){0};
    while (g.tx_head) { tx_frame *f = g.tx_head; g.tx_head = f->next; free(f); }
    g.tx_tail = NULL; g.tx_bytes = 0; g.write_deadline = 0;
    set_turn_id(""); g.pending_turn_id = -1;
    g.interrupt_pending = 0;
    memset(g.appr, 0, sizeof(g.appr));
    g.boot_id = -1; g.boot_deadline = 0;
    fail_all_pending(); broadcast_conn();
    if (g.pid > 0 && !g.terminating) {
        /* 子进程单独进程组,清理自己创建的子树。waitpid 只用 WNOHANG。 */
        kill(-g.pid, SIGTERM);
        g.terminating = 1; g.kill_at = now_ms() + 2000;
    } else if (g.pid <= 0) schedule_retry();
}

static void reap_child(void)
{
    if (g.pid <= 0) return;
    int status;
    pid_t pid = waitpid(g.pid, &status, WNOHANG);
    if (pid == 0 || (pid < 0 && errno != ECHILD)) return;
    if (pid > 0) {
        if (WIFEXITED(status)) gw_log("codex 已回收(exit=%d)", WEXITSTATUS(status));
        else if (WIFSIGNALED(status)) gw_log("codex 已回收(signal=%d)", WTERMSIG(status));
    }
    kill(-g.pid, SIGKILL); /* 已退出 leader 的残留子进程 */
    g.pid = -1; g.terminating = 0; g.kill_at = 0;
    if (g.state != CXS_DEAD) connection_die();
    else schedule_retry();
}

static size_t visible_nulls(const cJSON *object, const char *key)
{
    static const char symbol[] = "\xe2\x90\x80"; /* U+2400, SYMBOL FOR NULL */
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItem(object, key));
    size_t count = 0;
    while (value && (value = strstr(value, symbol))) {
        count++;
        value += sizeof(symbol) - 1;
    }
    return count;
}

static size_t command_item_nulls(const cJSON *item)
{
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(item, "type"));
    if (!type || (strcmp(type, "commandExecution") && strcmp(type, "commandExecutionError"))) return 0;
    return visible_nulls(item, "aggregatedOutput");
}

static size_t command_items_nulls(const cJSON *items)
{
    if (!cJSON_IsArray(items)) return 0;
    size_t count = 0;
    const cJSON *entry;
    cJSON_ArrayForEach(entry, items) {
        const cJSON *item = cJSON_GetObjectItem(entry, "item");
        count += command_item_nulls(cJSON_IsObject(item) ? item : entry);
    }
    return count;
}

static size_t allowed_output_nulls(const cJSON *frame, const char **kind)
{
    const cJSON *method = cJSON_GetObjectItem(frame, "method");
    const cJSON *id = cJSON_GetObjectItem(frame, "id");
    const char *name = cJSON_GetStringValue(method);
    if (name && !id) {
        const cJSON *params = cJSON_GetObjectItem(frame, "params");
        if (command_delta_method(name)) {
            *kind = "command-output-delta";
            return visible_nulls(params, "delta");
        }
        if (!strcmp(name, "item/started") || !strcmp(name, "item/completed")) {
            *kind = "command-output-item";
            return command_item_nulls(cJSON_GetObjectItem(params, "item"));
        }
        if (!strcmp(name, "turn/started") || !strcmp(name, "turn/completed")) {
            *kind = "turn-notification";
            const cJSON *turn = cJSON_GetObjectItem(params, "turn");
            return command_items_nulls(cJSON_GetObjectItem(turn, "items"));
        }
    }
    if (method || !cJSON_IsNumber(id) || id->valuedouble < 0 || id->valuedouble > 9007199254740991.0 ||
        (double)(long long)id->valuedouble != id->valuedouble || cJSON_GetObjectItem(frame, "error")) return 0;
    const cJSON *result = cJSON_GetObjectItem(frame, "result");
    for (int i = 0; i < MAX_PENDING; i++) {
        const pending_request *request = &g.pending[i];
        if (!request->used || (double)request->id != id->valuedouble) continue;
        if (request->op == OP_THREAD_ITEMS) {
            *kind = "thread-items-response";
            return command_items_nulls(cJSON_IsArray(result) ? result : cJSON_GetObjectItem(result, "data"));
        }
        if (request->op == OP_THREAD_READ || (request->op == OP_TURN_START && request->turn_phase == TURN_RESUMING)) {
            *kind = "thread-history-response";
            const cJSON *thread = cJSON_GetObjectItem(result, "thread");
            const cJSON *turns = cJSON_GetObjectItem(thread, "turns");
            size_t count = 0;
            const cJSON *turn;
            if (cJSON_IsArray(turns)) cJSON_ArrayForEach(turn, turns)
                count += command_items_nulls(cJSON_GetObjectItem(turn, "items"));
            return count;
        }
        break;
    }
    return 0;
}

static size_t mask_output_nulls(char *copy, const char *json, size_t length, char variant)
{
    memcpy(copy, json, length);
    size_t count = 0;
    for (size_t i = 0; i + 1 < length; i++) {
        if (json[i] != '\\') continue;
        if (length - i >= 6 && !memcmp(json + i + 1, "u0000", 5)) {
            memcpy(copy + i + 2, "2400", 4);
            copy[i + 5] = variant;
            count++;
            i += 5;
        } else i++; /* An escaped backslash is literal text. */
    }
    return count;
}

static cJSON *parse_codex_frame(const char *json, size_t length, const char **kind, const char **reason)
{
    *kind = "unknown";
    *reason = "invalid-json-or-utf8";
    cJSON *frame = gw_json_parse(json, length);
    if (frame || !memmem(json, length, "\\u0000", 6)) return frame;

    char *copy = malloc(length);
    if (!copy) { *reason = "memory"; return NULL; }
    size_t changed = mask_output_nulls(copy, json, length, '0');
    if (changed) frame = gw_json_parse(copy, length);
    if (!frame) { free(copy); return NULL; }

    /* Parsing with two equal-width replacements makes the difference in the
     * authorized fields count only replaced NULs, even if the original text
     * already contained either symbol. Require every replacement to be there. */
    size_t visible = allowed_output_nulls(frame, kind), original = 0;
    int valid = 0;
    if (visible >= changed) {
        mask_output_nulls(copy, json, length, '1');
        cJSON *shadow = gw_json_parse(copy, length);
        if (shadow) {
            original = allowed_output_nulls(shadow, kind);
            valid = visible >= original && visible - original == changed;
            cJSON_Delete(shadow);
        }
    }
    free(copy);
    if (valid) return frame;
    *reason = "nul-outside-tool-output";
    cJSON_Delete(frame);
    return NULL;
}

static void unknown_frame_gap(void)
{
    for (int i = 0; i < MAX_PENDING; ++i)
        if (g.pending[i].used) g.pending[i].had_frame_gap = 1;
    check_turn_after_gap();
}

static void dispatch_large_frame(cJSON *m, const char *marker)
{
    if (!cJSON_IsObject(m)) { cJSON_Delete(m); unknown_frame_gap(); return; }
    cJSON *id = cJSON_GetObjectItem(m, "id");
    const char *method = jstr(m, "method");
    cJSON *params = cJSON_GetObjectItem(m, "params");
    cJSON *result = cJSON_GetObjectItem(m, "result");
    if (!id && command_delta_method(method) && omitted_value(cJSON_GetObjectItem(params, "delta"), marker)) {
        cJSON_DeleteItemFromObject(params, "delta");
        if (!has_omission(m, marker)) {
            capture_turnId(params);
            cJSON *o = triple_json(jstr(params, "threadId"), jstr(params, "turnId"), jstr(params, "itemId"));
            broadcast("cmd_output_omitted", o);
            cJSON_Delete(o); cJSON_Delete(m); return;
        }
    } else if (!id && (!strcmp(method, "item/completed") || !strcmp(method, "item/started"))) {
        mark_command_output(cJSON_GetObjectItem(params, "item"), marker);
    } else if (!id && (!strcmp(method, "turn/completed") || !strcmp(method, "turn/started"))) {
        /* Lifecycle notifications use turn metadata only. Their embedded history
         * can be longer than the entire receive buffer. */
        cJSON_DeleteItemFromObject(cJSON_GetObjectItem(params, "turn"), "items");
    }
    int valid_id = cJSON_IsNumber(id) && id->valuedouble >= 0 && id->valuedouble <= 9007199254740991.0 &&
                   (double)(long long)id->valuedouble == id->valuedouble;
    pending_request *pending = NULL;
    if (valid_id && !cJSON_GetObjectItem(m, "method")) {
        for (int i = 0; i < MAX_PENDING; i++) {
            if (g.pending[i].used && g.pending[i].id == (long long)id->valuedouble) {
                pending = &g.pending[i]; break;
            }
        }
        if (pending && pending->op == OP_THREAD_ITEMS)
            mark_history_outputs(cJSON_IsArray(result) ? result : cJSON_GetObjectItem(result, "data"), marker);
        if (pending && pending->op == OP_TURN_START)
            cJSON_DeleteItemFromObject(cJSON_GetObjectItem(result, "turn"), "items");
        if ((pending && pending->op == OP_THREAD_READ) || (long long)id->valuedouble == g.sync_id) {
            cJSON *turns = cJSON_GetObjectItem(cJSON_GetObjectItem(result, "thread"), "turns");
            cJSON *turn;
            if (cJSON_IsArray(turns)) cJSON_ArrayForEach(turn, turns)
                mark_history_outputs(cJSON_GetObjectItem(turn, "items"), marker);
        }
    }
    if (!has_omission(m, marker)) { handle_frame(m); return; }
    if (pending) {
        complete_request_error(pending->cookie, 502, "Codex 响应过大，结果未确认", recovering_turn(pending));
        if (pending->id == g.pending_turn_id) g.pending_turn_id = -1;
        int verify = pending->op == OP_TURN_START;
        pending_clear(pending);
        if (verify) check_turn_after_gap();
    } else if (valid_id && *method) {
        long long n = (long long)id->valuedouble;
        if (!strcmp(method, "item/permissions/requestApproval")) send_permission_response(n, NULL, 0);
        else if (!strcmp(method, "item/commandExecution/requestApproval") ||
                 !strcmp(method, "item/fileChange/requestApproval")) send_respond(n, "decline");
        else {
            cJSON *error = cJSON_CreateObject(), *reply = cJSON_CreateObject();
            cJSON_AddNumberToObject(error, "code", -32600);
            cJSON_AddStringToObject(error, "message", "Request too large");
            cJSON_AddItemToObject(reply, "error", error);
            cJSON_AddNumberToObject(reply, "id", (double)n);
            char *s = cJSON_PrintUnformatted(reply); send_raw(s); free(s); cJSON_Delete(reply);
        }
    } else if (!id) check_turn_after_gap();
    cJSON_Delete(m);
}

static void receive_bytes(const char *bytes, size_t n)
{
    if (!oversized.active && n <= sizeof(g.rbuf) - g.rlen) {
        memcpy(g.rbuf + g.rlen, bytes, n);
        g.rlen += n;
        return;
    }
    if (!oversized.active) {
        oversized.active = 1;
        oversized.unusable = gw_random_id(oversized.marker) != 0;
        gw_log("Codex 单帧超过 %d 字节，保留连接并继续接收", FRAME_MAX);
        size_t prefix = g.rlen;
        g.rlen = 0;
        compact_frame(&oversized, g.rbuf, &g.rlen, g.rbuf, prefix);
    }
    compact_frame(&oversized, g.rbuf, &g.rlen, bytes, n);
}

static void read_and_dispatch(void)
{
    char buffer[16384];
    size_t budget = 256 * 1024;
    while (g.rfd >= 0 && budget) {
        ssize_t n = read(g.rfd, buffer, budget < sizeof(buffer) ? budget : sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) { connection_die(); return; }
        budget -= (size_t)n;
        const char *start = buffer, *end = buffer + n;
        while (start < end) {
            const char *newline = memchr(start, '\n', (size_t)(end - start));
            receive_bytes(start, (size_t)((newline ? newline : end) - start));
            if (!newline) break;
            const char *kind = "unknown", *reason = "oversized";
            cJSON *m = oversized.unusable ? NULL : parse_codex_frame(g.rbuf, g.rlen, &kind, &reason);
            if (oversized.active) dispatch_large_frame(m, oversized.marker);
            else if (m) handle_frame(m);
            else {
                gw_log("codex JSON 帧无效(type=%s,bytes=%zu,reason=%s)", kind, g.rlen, reason);
                connection_die(); return;
            }
            oversized = (large_frame){0};
            g.rlen = 0;
            if (g.rfd < 0) return;
            start = newline + 1;
        }
    }
}

static int spawn_codex(void)
{
    int in_pipe[2], out_pipe[2];
    if (pipe2(in_pipe, O_CLOEXEC)) return -1;
    if (pipe2(out_pipe, O_CLOEXEC)) { close(in_pipe[0]); close(in_pipe[1]); return -1; }
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    posix_spawn_file_actions_init(&fa); posix_spawnattr_init(&attr);
    int err = posix_spawn_file_actions_adddup2(&fa, in_pipe[0], STDIN_FILENO);
    if (!err) err = posix_spawn_file_actions_adddup2(&fa, out_pipe[1], STDOUT_FILENO);
    if (!err) err = posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, g.stderr_log, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (!err) err = posix_spawn_file_actions_addchdir_np(&fa, g.cwd);
    sigset_t empty, defaults;
    sigemptyset(&empty); sigemptyset(&defaults); sigaddset(&defaults, SIGPIPE);
    if (!err) err = posix_spawnattr_setsigmask(&attr, &empty);
    if (!err) err = posix_spawnattr_setsigdefault(&attr, &defaults);
    if (!err) err = posix_spawnattr_setpgroup(&attr, 0);
    if (!err) err = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
    model_settings cfg; settings_model_copy(&cfg);
    /* Keep fresh installs and reconnects on the same reasoning default. */
    const char *names[] = {"model", "model_provider", "name", "base_url", "env_key", "wire_api", "requires_openai_auth"};
    enum { PROVIDER_ARGS = sizeof(names) / sizeof(names[0]) };
    char *argv[6 + 2 * (PROVIDER_ARGS + 2) + 1] = {
        g.codex_bin, "app-server", "--listen", "stdio://", "-c", "model_reasoning_effort=\"max\""
    };
    char *overrides[PROVIDER_ARGS] = {0}, *skills_arg = NULL;
    int argc = 6;
    int catalog = err ? -1 : settings_codex_profile(&cfg, &skills_arg);
    if (catalog >= 0) {
        /* Stdio has already been mapped. Pass only the sealed catalog to this
         * child, never the parent's open files or an on-disk config patch. */
        err = posix_spawn_file_actions_adddup2(&fa, catalog, 3);
        argv[argc++] = "-c";
        argv[argc++] = "model_catalog_json=\"/proc/self/fd/3\"";
    }
    if (skills_arg) {
        argv[argc++] = "-c";
        argv[argc++] = skills_arg;
    }
    const char *values[] = {cfg.model, g.managed_provider, "Gateway model", cfg.base_url,
                            "GW_MODEL_API_KEY", "responses", "false"};
    if (cfg.override && !g.managed_provider[0]) {
        char provider_id[GW_SECURITY_ID_LEN + 1];
        if (settings_provider_id(provider_id)) st_set(provider_id, sizeof(provider_id), g.card_boot_id);
        if (!provider_id[0]) err = EIO;
        else snprintf(g.managed_provider, sizeof(g.managed_provider), MANAGED_PROVIDER_PREFIX "%s", provider_id);
    }
    for (int i = 0; cfg.override && !err && i < PROVIDER_ARGS; i++) {
        if (i == 4 && cfg.keyless) continue;
        char key[128];
        if (i < 2) snprintf(key, sizeof(key), "%s", names[i]);
        else snprintf(key, sizeof(key), "model_providers.%s.%s", g.managed_provider, names[i]);
        cJSON *v = i == 6 ? cJSON_CreateFalse() : cJSON_CreateString(values[i]);
        char *quoted = cJSON_PrintUnformatted(v); cJSON_Delete(v);
        if (!quoted || asprintf(&overrides[i], "%s=%s", key, quoted) < 0) err = ENOMEM;
        free(quoted); argv[argc++] = "-c"; argv[argc++] = overrides[i];
    }
    argv[argc] = NULL;
    extern char **environ;
    size_t env_count = 0; while (environ[env_count]) env_count++;
    proxy_settings proxy; proxy_copy(&proxy);
    char proxy_addr[1800]; proxy_url(&proxy, proxy_addr, sizeof(proxy_addr));
    const char *proxy_names[] = {"HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "http_proxy", "https_proxy", "all_proxy", "NO_PROXY", "no_proxy"};
    char proxy_env[8][1850];
    char gateway_token[GW_TOKEN_CAP], gateway_env[sizeof(gateway_token) + sizeof("GW_TOKEN=")];
    gw_token_copy(gateway_token);
    snprintf(gateway_env, sizeof(gateway_env), "GW_TOKEN=%s", gateway_token);
    char **child_env = calloc(env_count + 11, sizeof(char *));
    char secret[sizeof(cfg.key) + 24]; snprintf(secret, sizeof(secret), "GW_MODEL_API_KEY=%s", cfg.key);
    if (!child_env) err = ENOMEM;
    else {
        size_t j = 0;
        for (size_t i = 0; i < env_count; i++) {
            int skip = (cfg.override && !strncmp(environ[i], "GW_MODEL_API_KEY=", 17)) ||
                       (gateway_token[0] && !strncmp(environ[i], "GW_TOKEN=", 9));
            if (proxy.mode) for (int k = 0; k < 8; k++) {
                size_t len = strlen(proxy_names[k]);
                if (!strncmp(environ[i], proxy_names[k], len) && environ[i][len] == '=') skip = 1;
            }
            if (!skip) child_env[j++] = environ[i];
        }
        if (proxy.mode) for (int k = 0; k < 8; k++) {
            snprintf(proxy_env[k], sizeof(proxy_env[k]), "%s=%s", proxy_names[k], k < 6 ? proxy_addr : proxy.no_proxy);
            child_env[j++] = proxy_env[k];
        }
        if (cfg.override && !cfg.keyless) child_env[j++] = secret;
        if (gateway_token[0]) child_env[j++] = gateway_env;
        if (!err) err = posix_spawn(&g.pid, g.codex_bin, &fa, &attr, argv, child_env);
    }
    if (!err) {
        st_set(g.applied_model, sizeof(g.applied_model), cfg.override ? cfg.model : "");
        st_set(g.applied_base_url, sizeof(g.applied_base_url), cfg.override ? cfg.base_url : "");
        g.applied_keyless = cfg.keyless;
        atomic_store(&g.applied_revision, cfg.revision);
        atomic_store(&g.applied_proxy_revision, proxy.revision);
        atomic_store(&g.permission_revision, permissions_revision());
        atomic_store(&g.model_call, 0);
    }
    atomic_store(&g.spawn_error, err);
    free(child_env); explicit_bzero(secret, sizeof(secret)); explicit_bzero(&cfg, sizeof(cfg));
    explicit_bzero(gateway_token, sizeof(gateway_token)); explicit_bzero(gateway_env, sizeof(gateway_env));
    explicit_bzero(&proxy, sizeof(proxy)); explicit_bzero(proxy_addr, sizeof(proxy_addr)); explicit_bzero(proxy_env, sizeof(proxy_env));
    if (catalog >= 0) close(catalog);
    free(skills_arg);
    for (int i = 0; i < PROVIDER_ARGS; i++) free(overrides[i]);
    posix_spawn_file_actions_destroy(&fa); posix_spawnattr_destroy(&attr);
    close(in_pipe[0]); close(out_pipe[1]);
    if (err) { close(in_pipe[1]); close(out_pipe[0]); g.pid = -1; gw_log("codex 启动失败: %s", strerror(err)); return -1; }
    g.wfd = in_pipe[1]; g.rfd = out_pipe[0]; g.state = CXS_INIT;
    if (fcntl(g.wfd, F_SETFL, O_NONBLOCK) < 0 || fcntl(g.rfd, F_SETFL, O_NONBLOCK) < 0) { connection_die(); return 0; }
    cJSON *ci = cJSON_CreateObject(), *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "name", "gw-agent");
    cJSON_AddStringToObject(info, "title", "Gateway Agent");
    cJSON_AddStringToObject(info, "version", GW_VERSION);
    cJSON_AddItemToObject(ci, "clientInfo", info);
    cJSON *capabilities = cJSON_CreateObject();
    cJSON_AddBoolToObject(capabilities, "experimentalApi", 1);
    cJSON_AddItemToObject(ci, "capabilities", capabilities);
    g.boot_id = next_id(); g.boot_deadline = now_ms() + BOOT_TIMEOUT_MS;
    if (send_request_id(g.boot_id, "initialize", ci)) connection_die();
    cJSON_Delete(ci); broadcast_conn();
    return 0;
}

static void mailbox_drain(void)
{
    /* 每次只处理一个有界批次,持续入队不能饿死管道和定时器。 */
    for (int count = 0; count < MAX_MBOX; count++) {
        mbox_op op;
        pthread_mutex_lock(&mailbox_lock);
        if (!g.mb_n) { pthread_mutex_unlock(&mailbox_lock); return; }
        op = g.mb[g.mb_head];
        g.mb_head = (g.mb_head + 1) % MAX_MBOX;
        g.mb_n--;
        pthread_mutex_unlock(&mailbox_lock);
        if (atomic_load(&g.stopping) || g.state < CXS_READY ||
            !allows_request(atomic_load(&g.maintenance), op.op)) {
            complete_request_error(op.cookie, 503, "codex 未就绪", op.op == OP_TURN_START); continue;
        }
        if (op.cookie && now_ms() >= op.deadline) {
            complete_request_error(op.cookie, 504, "请求在队列中超时", op.op == OP_TURN_START); continue;
        }
        if (op.op == OP_APPROVAL) {
            approval *a = appr_find(op.req_id);
            if (!a || strcmp(op.approval_key, a->key) || now_ms() >= a->expire_ms) {
                complete_error(op.cookie, 409, "该审批已失效，请查看当前会话");
                continue;
            }
            if (!a->allow_session && !strcmp(op.decision, "acceptForSession")) {
                complete_error(op.cookie, 400, "该审批不支持会话内允许");
                continue;
            }
            if (respond_approval(a, op.decision)) {
                complete_error(op.cookie, 503, "未能向 Codex 提交审批");
                continue;
            }
            a->answered = 1; a->used = 0;
            appr_close_broadcast(a, "web", op.decision);
            httpd_complete(op.cookie, 200, "{\"ok\":true}");
            continue;
        }
        if (op.op == OP_TURN_INT) {
            if (strcmp(op.threadId, g.cur_thread) || g.state != CXS_TURN_RUNNING ||
                (op.turnId[0] && strcmp(op.turnId, g.cur_turnId))) continue;
            g.interrupt_pending = 1;
            maybe_interrupt(); /* 还没有 turnId 时保留意图,由响应/通知触发发送。 */
            continue;
        }
        if (op.op == OP_TURN_START && g.state != CXS_READY) {
            complete_error(op.cookie, 409, "已有回合正在运行"); continue;
        }
        int deleting = 0;
        for (int i = 0; i < MAX_PENDING; i++)
            deleting |= g.pending[i].used && g.pending[i].op == OP_THREAD_DELETE;
        if ((op.op == OP_THREAD_DELETE && g.state != CXS_READY) ||
            (op.op == OP_TURN_START && deleting)) {
            complete_error(op.cookie, 409, "请等待当前任务或删除操作完成"); continue;
        }
        if ((op.op == OP_TURN_START || op.op == OP_THREAD_NEW) && !current_model_generation()) {
            atomic_store(&g.restart_requested, 1);
            complete_request_error(op.cookie, 409, "模型或代理配置已更新，正在重连 Codex，请稍后重试", op.op == OP_TURN_START);
            continue;
        }
        pending_request *req = NULL;
        for (int i = 0; i < MAX_PENDING; i++) if (!g.pending[i].used) { req = &g.pending[i]; break; }
        if (!req) {
            complete_request_error(op.cookie, 503, "codex 请求队列忙", op.op == OP_TURN_START);
            continue;
        }
        *req = (pending_request){.used=1, .id=next_id(), .cookie=op.cookie, .deadline=op.deadline, .op=op.op};
        cJSON *p = cJSON_CreateObject();
        if (op.op == OP_THREAD_NEW || op.op == OP_TURN_START) {
            /* A save can finish before the HTTP completion queues restart. Check
             * the policy and child generation from the same permission snapshot. */
            int rc = permissions_apply(p, op.op == OP_TURN_START, atomic_load(&g.permission_revision));
            if (rc) {
                if (rc == -2) atomic_store(&g.restart_requested, 1);
                complete_error(op.cookie, 409, rc == -2 ? "权限已更新，正在重连 Codex，请稍后重试" : "权限配置损坏，请在设置中重新保存权限");
                cJSON_Delete(p); pending_clear(req); continue;
            }
        }
        const char *method = "thread/list";
        switch (op.op) {
        case OP_THREAD_LIST:
            /* The default filter is the current provider. Keep earlier managed
             * and native conversations visible when our provider key changes. */
            if (g.applied_model[0]) cJSON_AddItemToObject(p, "modelProviders", cJSON_CreateArray());
            cJSON_AddNumberToObject(p, "limit", 40);
            cJSON_AddStringToObject(p, "sortKey", "updated_at");
            cJSON_AddBoolToObject(p, "useStateDbOnly", 1);
            if (op.cursor[0]) cJSON_AddStringToObject(p, "cursor", op.cursor);
            if (op.search[0]) cJSON_AddStringToObject(p, "searchTerm", op.search);
            break;
        case OP_THREAD_NEW:
            method = "thread/start";
            managed_model(p, 1);
            cJSON_AddStringToObject(p, "cwd", op.cwd[0] ? op.cwd : g.cwd);
            if (op.developer_instructions[0]) cJSON_AddStringToObject(p, "developerInstructions", op.developer_instructions);
            break;
        case OP_THREAD_READ: method = "thread/read"; cJSON_AddStringToObject(p, "threadId", op.threadId); break;
        case OP_THREAD_ITEMS:
            method = "thread/items/list";
            cJSON_AddStringToObject(p, "threadId", op.threadId);
            cJSON_AddNumberToObject(p, "limit", 30);
            cJSON_AddStringToObject(p, "sortDirection", "desc");
            if (op.cursor[0]) cJSON_AddStringToObject(p, "cursor", op.cursor);
            break;
        case OP_THREAD_DELETE:
            st_set(req->deleted_thread,sizeof(req->deleted_thread),op.threadId);
            method = "thread/delete"; cJSON_AddStringToObject(p, "threadId", op.threadId); break;
        case OP_TURN_START: {
            method = "turn/start";
            managed_model(p, 0);
            cJSON_AddStringToObject(p, "threadId", op.threadId);
            cJSON *contexts = cJSON_CreateObject(), *presentation = cJSON_CreateObject();
            cJSON_AddStringToObject(presentation, "kind", "application");
            cJSON_AddStringToObject(presentation, "value", GW_RESPONSE_STYLE);
            cJSON_AddItemToObject(contexts, "gateway.response-presentation", presentation);
            if (delivery_thread_valid(op.threadId)) {   /* once per conversation, not a per-turn input block */
                char instructions[DELIVERY_INSTRUCTIONS_MAX]; delivery_instructions(instructions, sizeof(instructions), op.threadId);
                cJSON *delivery = cJSON_CreateObject();
                cJSON_AddStringToObject(delivery, "kind", "application");
                cJSON_AddStringToObject(delivery, "value", instructions);
                cJSON_AddItemToObject(contexts, "gateway.file-delivery", delivery);
                cJSON *apps = cJSON_CreateObject();   /* register long-running programs (docs/95 §4.3) */
                cJSON_AddStringToObject(apps, "kind", "application");
                cJSON_AddStringToObject(apps, "value", APPS_INSTRUCTIONS);
                cJSON_AddItemToObject(contexts, "gateway.apps", apps);
            }
            cJSON_AddItemToObject(p, "additionalContext", contexts);
            cJSON *input = cJSON_CreateArray(), *text = cJSON_CreateObject();
            cJSON_AddStringToObject(text, "type", "text"); cJSON_AddStringToObject(text, "text", op.text);
            cJSON_AddItemToArray(input, text); cJSON_AddItemToObject(p, "input", input);
            char *context=uploads_context(op.files,op.file_count);
            if(context) {
                cJSON *hint=cJSON_CreateObject();
                cJSON_AddStringToObject(hint,"type","text");cJSON_AddStringToObject(hint,"text",context);
                cJSON_AddItemToArray(input,hint);free(context);
            }
            for(int i=0;i<op.file_count;i++) {
                cJSON *file=cJSON_CreateObject();
                cJSON_AddStringToObject(file,"type",op.files[i].image?"localImage":"mention");
                cJSON_AddStringToObject(file,"path",op.files[i].path);
                if(!op.files[i].image)cJSON_AddStringToObject(file,"name",op.files[i].name);
                cJSON_AddItemToArray(input,file);
            }
            if (op.history[0]) {
                cJSON *refs = cJSON_CreateObject();
                cJSON_AddStringToObject(refs, "type", "text"); cJSON_AddStringToObject(refs, "text", op.history);
                cJSON_AddItemToArray(input, refs);
            }
            if (op.devices[0]) {
                cJSON *refs = cJSON_CreateObject();
                cJSON_AddStringToObject(refs, "type", "text"); cJSON_AddStringToObject(refs, "text", op.devices);
                cJSON_AddItemToArray(input, refs);
            }
            if (op.apps[0]) {
                cJSON *refs = cJSON_CreateObject();
                cJSON_AddStringToObject(refs, "type", "text"); cJSON_AddStringToObject(refs, "text", op.apps);
                cJSON_AddItemToArray(input, refs);
            }
            pthread_mutex_lock(&mailbox_lock);
            st_set(g.cur_thread, sizeof(g.cur_thread), op.threadId);
            g.card_turn_serial++;
            g.cur_turnId[0] = '\0'; g.pending_turn_id = req->id; g.state = CXS_TURN_RUNNING;
            pthread_mutex_unlock(&mailbox_lock);
            g.interrupt_pending = 0;
            req->turn_params = p;
            break;
        }
        }
        if (send_request_id(req->id, method, p)) connection_die();
        if (op.op != OP_TURN_START) cJSON_Delete(p);
    }
    /* 若生产者在本批次内补入了请求,其 eventfd 计数保留到下一轮。 */
}

static void approval_tick(void)
{
    long long t = now_ms();
    for (int i = 0; i < MAX_APPROVALS; i++) {
        approval *a = &g.appr[i];
        if (!a->used || a->answered) continue;
        if (t >= a->expire_ms) {
            gw_log("approval id=%lld 60s 无人应答,自动 decline", a->req_id);
            if (respond_approval(a, "decline")) return;
            a->answered = 1;
            a->used = 0;
            appr_close_broadcast(a, "timeout", "decline");
        }
    }
}


static void timer_dispatch(void)
{
    long long t = now_ms();
    approval_tick();
    for (int i = 0; i < MAX_PENDING; i++) {
        pending_request *p = &g.pending[i];
        if (!p->used || t < p->deadline) continue;
        int op = p->op, gap = p->had_frame_gap;
        complete_request_error(p->cookie, 504, "codex 请求超时", recovering_turn(p));
        if (gap && p->id == g.pending_turn_id) g.pending_turn_id = -1;
        pending_clear(p);
        /* 未确认的写请求不能在 HTTP 超时后偷偷执行;终止连接消除歧义。 */
        if ((!gap && (op == OP_TURN_START || op == OP_THREAD_NEW || op == OP_THREAD_DELETE)) || g.tx_head) { connection_die(); break; }
        if (gap && op == OP_TURN_START) check_turn_after_gap();
    }
    if ((g.boot_deadline && t >= g.boot_deadline) || (g.write_deadline && t >= g.write_deadline)) connection_die();
    if (g.kill_at && t >= g.kill_at) { kill(-g.pid, SIGKILL); g.kill_at = 0; }
    if (g.retry_at && t >= g.retry_at && g.pid <= 0 && !atomic_load(&g.stopping) &&
        !pauses_child(atomic_load(&g.maintenance))) {
        g.retry_at = 0;
        if (spawn_codex()) schedule_retry();
    }
}

static int arm_timer(void)
{
    long long due = 0;
#define EARLIEST(t) do { long long d_ = (t); if (d_ && (!due || d_ < due)) due = d_; } while (0)
    EARLIEST(g.boot_deadline); EARLIEST(g.retry_at); EARLIEST(g.kill_at); EARLIEST(g.write_deadline);
    for (int i = 0; i < MAX_PENDING; i++) if (g.pending[i].used) EARLIEST(g.pending[i].deadline);
    for (int i = 0; i < MAX_APPROVALS; i++) if (g.appr[i].used) EARLIEST(g.appr[i].expire_ms);
#undef EARLIEST
    return gw_timer_at(g.timerfd, due);
}

static void *worker(void *arg)
{
    (void)arg;
    cx_maintenance_t previous_mode = CX_NORMAL;
    for (;;) {
        cx_maintenance_t mode = atomic_load(&g.maintenance);
        if (pauses_child(mode) && g.state != CXS_TURN_RUNNING) {
            if (g.state != CXS_DEAD && !g.terminating) connection_die();
            g.retry_at = 0;
            pthread_mutex_lock(&mailbox_lock);
            if (g.pid <= 0 && pauses_child(atomic_load(&g.maintenance)))
                atomic_store(&g.held, 1);
            pthread_mutex_unlock(&mailbox_lock);
        }
        if (!pauses_child(mode) && atomic_load(&g.restart_requested) &&
            g.state != CXS_TURN_RUNNING && !g.terminating) {
            atomic_store(&g.restart_requested, 0); g.attempt = 0;
            if (g.state != CXS_DEAD) connection_die();
            if (g.pid <= 0) g.retry_at = now_ms() + 1;
        }
        if (atomic_load(&g.stopping)) {
            g.retry_at = 0; connection_die(); mailbox_drain();
            if (g.pid <= 0) break;
        } else if (!pauses_child(mode) && !pauses_child(atomic_load(&g.maintenance)) &&
                   g.pid <= 0 && !g.retry_at) {
            if (spawn_codex()) schedule_retry();
        }
        if (mode != previous_mode) {
            broadcast_conn();
            if (mode == CX_NORMAL && g.state == CXS_READY)
                httpd_broadcast("thread_status", NULL);
            previous_mode = mode;
        }
        if (arm_timer()) {
            gw_log("codex timerfd 设置失败"); atomic_store(&g.stopping, 1); connection_die();
            if (g.pid > 0) kill(-g.pid, SIGKILL); /* 定时器故障时不能再依赖延期清理。 */
        }
        struct pollfd fds[] = {
            {g.wakefd, POLLIN, 0}, {g.timerfd, POLLIN, 0}, {g.sigfd, POLLIN, 0},
            {g.rfd, POLLIN, 0}, {g.tx_head ? g.wfd : -1, POLLOUT, 0}
        };
        int n = poll(fds, 5, -1);
        if (n < 0) { if (errno == EINTR) continue; atomic_store(&g.stopping, 1); connection_die(); continue; }
        if (fds[3].revents) read_and_dispatch();
        if (fds[2].revents) {
            struct signalfd_siginfo si;
            while (read(g.sigfd, &si, sizeof(si)) == sizeof(si)) {}
            reap_child();
        }
        if (fds[0].revents) { gw_drain(g.wakefd); mailbox_drain(); }
        if (fds[1].revents) { gw_drain(g.timerfd); timer_dispatch(); }
        if (g.tx_head && g.wfd >= 0) flush_tx();
    }
    fail_all_pending();
    gw_log("codex worker 退出");
    return NULL;
}

int cx_start(const char *bin, const char *cwd, const char *log, cx_maintenance_t mode)
{
    pthread_mutex_lock(&mailbox_lock);
    memset((char *)&g + offsetof(connector_state, tid), 0, sizeof(g) - offsetof(connector_state, tid));
    atomic_store(&g.stopping, 0);
    atomic_store(&g.restart_requested, 0);
    atomic_store(&g.model_call, 0);
    atomic_store(&g.spawn_error, 0);
    atomic_store(&g.held, 0);
    atomic_store(&g.applied_revision, 0);
    atomic_store(&g.applied_proxy_revision, 0);
    atomic_store(&g.permission_revision, 0);
    atomic_store(&g.state, CXS_DEAD);
    pthread_mutex_lock(&version_lock);
    g.version[0] = 0;
    pthread_mutex_unlock(&version_lock);
    atomic_store(&g.maintenance, mode);
    unsigned char card_random[16];size_t card_n=0;
    while(card_n<sizeof(card_random)){ssize_t n=getrandom(card_random+card_n,sizeof(card_random)-card_n,0);if(n<0&&errno==EINTR)continue;if(n<=0)break;card_n+=(size_t)n;}
    if(card_n==sizeof(card_random))for(size_t i=0;i<card_n;i++)snprintf(g.card_boot_id+i*2,3,"%02x",card_random[i]);
    g.pid = g.rfd = g.wfd = g.boot_id = g.pending_turn_id = -1;
    g.next_id = 100;
    st_set(g.codex_bin, sizeof(g.codex_bin), bin);
    st_set(g.cwd, sizeof(g.cwd), cwd); st_set(g.stderr_log, sizeof(g.stderr_log), log);
    sigset_t mask; sigemptyset(&mask); sigaddset(&mask, SIGCHLD);
    g.wakefd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    g.timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    g.sigfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (g.wakefd < 0 || g.timerfd < 0 || g.sigfd < 0 || pthread_create(&g.tid, NULL, worker, NULL)) {
        if (g.wakefd >= 0) close(g.wakefd);
        if (g.timerfd >= 0) close(g.timerfd);
        if (g.sigfd >= 0) close(g.sigfd);
        pthread_mutex_unlock(&mailbox_lock); return -1;
    }
    g.started = 1; pthread_mutex_unlock(&mailbox_lock); return 0;
}

void cx_stop(void)
{
    pthread_mutex_lock(&mailbox_lock);
    if (!g.started) { pthread_mutex_unlock(&mailbox_lock); return; }
    g.started = 0;
    atomic_store(&g.stopping, 1); gw_wake(g.wakefd);
    pthread_mutex_unlock(&mailbox_lock);
    pthread_join(g.tid, NULL);
    close(g.wakefd); close(g.timerfd); close(g.sigfd);
    g.wakefd = g.timerfd = g.sigfd = -1;
}

cx_state_t cx_state_now(void)
{
    cx_maintenance_t mode = atomic_load(&g.maintenance);
    if (mode == CX_TRIAL) return CXS_INIT;
    if (mode == CX_BLOCKED) return CXS_DEAD;
    return g.state;
}

cx_state_t cx_turn_snapshot(char *thread_id, size_t capacity, char *turn_id, size_t turn_capacity)
{
    pthread_mutex_lock(&mailbox_lock);
    if (!g.started) {
        pthread_mutex_unlock(&mailbox_lock);
        if (capacity) thread_id[0] = '\0';
        if (turn_capacity) turn_id[0] = '\0';
        return cx_state_now();
    }
    cx_state_t state = cx_state_now();
    if (capacity) st_set(thread_id, capacity, state == CXS_TURN_RUNNING ? g.cur_thread : "");
    if (turn_capacity) st_set(turn_id, turn_capacity, state == CXS_TURN_RUNNING ? g.cur_turnId : "");
    pthread_mutex_unlock(&mailbox_lock);
    return state;
}

cx_state_t cx_connection_snapshot(char *thread_id, size_t capacity)
{
    return cx_turn_snapshot(thread_id, capacity, NULL, 0);
}

int cx_cards_context(char *thread,size_t thread_capacity,char *turn,size_t turn_capacity,char *turn_id,size_t turn_id_capacity)
{
    if(thread_capacity)thread[0]=0;
    if(turn_capacity)turn[0]=0;
    if(turn_id_capacity)turn_id[0]=0;
    pthread_mutex_lock(&mailbox_lock);
    if (!g.started) { pthread_mutex_unlock(&mailbox_lock); return 0; }
    int active=g.state==CXS_TURN_RUNNING&&g.cur_thread[0];
    active=active&&*g.card_boot_id;
    if(active){if(thread_capacity)st_set(thread,thread_capacity,g.cur_thread);if(turn_capacity)snprintf(turn,turn_capacity,"%s:%llu",g.card_boot_id,(unsigned long long)g.card_turn_serial);
        if(turn_id_capacity)st_set(turn_id,turn_id_capacity,g.cur_turnId);}
    pthread_mutex_unlock(&mailbox_lock);return active;
}
static int mbox_push(const mbox_op *op)
{
    pthread_mutex_lock(&mailbox_lock);
    if (!g.started || atomic_load(&g.stopping)) { pthread_mutex_unlock(&mailbox_lock); return CX_REQUEST_UNAVAILABLE; }
    if (g.mb_n >= MAX_MBOX) { pthread_mutex_unlock(&mailbox_lock); return CX_REQUEST_BUSY; }
    g.mb[(g.mb_head + g.mb_n) % MAX_MBOX] = *op;
    g.mb_n++;
    gw_wake(g.wakefd);
    pthread_mutex_unlock(&mailbox_lock);
    return 0;
}

int cx_request(const char *method, const cJSON *params, int timeout_ms, uint64_t cookie)
{
    if (!method || !cookie || timeout_ms <= 0) return CX_REQUEST_INVALID;
    pthread_mutex_lock(&mailbox_lock);
    int started = g.started;
    pthread_mutex_unlock(&mailbox_lock);
    if (!started) return CX_REQUEST_UNAVAILABLE;
    if (strlen(jstr(params, "text")) > GW_TEXT_MAX || strlen(jstr(params, "threadId")) >= 80) return CX_REQUEST_TOO_LARGE;
    mbox_op op = {.cookie = cookie, .deadline = now_ms() + timeout_ms};
    if (!strcmp(method, "thread/list")) op.op = OP_THREAD_LIST;
    else if (!strcmp(method, "thread/start")) op.op = OP_THREAD_NEW;
    else if (!strcmp(method, "thread/read")) op.op = OP_THREAD_READ;
    else if (!strcmp(method, "thread/items/list")) op.op = OP_THREAD_ITEMS;
    else if (!strcmp(method, "thread/delete")) op.op = OP_THREAD_DELETE;
    else if (!strcmp(method, "turn/start")) op.op = OP_TURN_START;
    else return CX_REQUEST_INVALID;
    if (!allows_request(atomic_load(&g.maintenance), op.op) ||
        (op.op == OP_TURN_START && atomic_load(&g.restart_requested))) return CX_REQUEST_UNAVAILABLE;
    st_set(op.threadId, sizeof(op.threadId), jstr(params, "threadId"));
    st_set(op.text, sizeof(op.text), jstr(params, "text"));
    if (strlen(jstr(params, "cwd")) >= sizeof(op.cwd) || strlen(jstr(params, "developerInstructions")) > GW_DEVELOPER_INSTRUCTIONS_MAX) return CX_REQUEST_TOO_LARGE;
    st_set(op.cwd, sizeof(op.cwd), jstr(params, "cwd"));
    st_set(op.developer_instructions, sizeof(op.developer_instructions), jstr(params, "developerInstructions"));
    if (strlen(jstr(params, "cursor")) > GW_CURSOR_MAX || strlen(jstr(params, "searchTerm")) > GW_SEARCH_MAX) return CX_REQUEST_TOO_LARGE;
    st_set(op.cursor, sizeof(op.cursor), jstr(params, "cursor"));
    st_set(op.search, sizeof(op.search), jstr(params, "searchTerm"));
    if (strlen(jstr(params, "historyContext")) > GW_HISTORY_CONTEXT_MAX) return CX_REQUEST_TOO_LARGE;
    st_set(op.history, sizeof(op.history), jstr(params, "historyContext"));
    if (strlen(jstr(params, "deviceContext")) > GW_DEVICE_CONTEXT_MAX) return CX_REQUEST_TOO_LARGE;
    st_set(op.devices, sizeof(op.devices), jstr(params, "deviceContext"));
    if (strlen(jstr(params, "appContext")) > GW_APP_CONTEXT_MAX) return CX_REQUEST_TOO_LARGE;
    st_set(op.apps, sizeof(op.apps), jstr(params, "appContext"));
    const cJSON *files=cJSON_GetObjectItem(params,"attachments");
    if(files && !cJSON_IsArray(files))return CX_REQUEST_INVALID;
    op.file_count=cJSON_GetArraySize(files);
    if(op.file_count>GW_FILES_MAX)return CX_REQUEST_TOO_LARGE;
    for(int i=0;i<op.file_count;i++) {
        const cJSON *file=cJSON_GetArrayItem(files,i);
        const char *path=jstr(file,"path"),*name=jstr(file,"name");
        if(path[0]!='/' || !*name)return CX_REQUEST_INVALID;
        if(strlen(path)>=sizeof(op.files[i].path) || strlen(name)>=sizeof(op.files[i].name))return CX_REQUEST_TOO_LARGE;
        st_set(op.files[i].path,sizeof(op.files[i].path),path);st_set(op.files[i].name,sizeof(op.files[i].name),name);
        op.files[i].image=cJSON_IsTrue(cJSON_GetObjectItem(file,"imageInput"));
    }
    return mbox_push(&op);
}

int cx_turn_interrupt(const char *threadId, const char *turnId)
{
    if (!threadId || strlen(threadId) >= 80 || (turnId && strlen(turnId) >= 80) ||
        !allows_request(atomic_load(&g.maintenance), OP_TURN_INT)) return -1;
    mbox_op op = {.op = OP_TURN_INT};
    st_set(op.threadId, sizeof(op.threadId), threadId);
    st_set(op.turnId, sizeof(op.turnId), turnId);
    return mbox_push(&op);
}

int cx_answer_approval(long long req_id, const char *key, const char *decision, uint64_t cookie)
{
    if (!cookie || !gw_valid_security_id(key) || !decision || !*decision ||
        !allows_request(atomic_load(&g.maintenance), OP_APPROVAL)) return -1;
    mbox_op op = {.op = OP_APPROVAL, .req_id = req_id, .cookie = cookie, .deadline = now_ms() + 10000};
    memcpy(op.approval_key, key, sizeof(op.approval_key));
    st_set(op.decision, sizeof(op.decision), decision);
    return mbox_push(&op);
}

int cx_restart(void)
{
    pthread_mutex_lock(&mailbox_lock);
    if (!g.started) { pthread_mutex_unlock(&mailbox_lock); return -1; }
    atomic_store(&g.restart_requested, 1);
    gw_wake(g.wakefd);
    pthread_mutex_unlock(&mailbox_lock);
    return 0;
}
int cx_set_maintenance(cx_maintenance_t mode)
{
    pthread_mutex_lock(&mailbox_lock);
    if (!g.started) { pthread_mutex_unlock(&mailbox_lock); return -1; }
    cx_maintenance_t old = atomic_load(&g.maintenance);
    if (pauses_child(old) != pauses_child(mode))
        atomic_store(&g.held, 0);
    atomic_store(&g.maintenance, mode);
    if (old != mode) gw_wake(g.wakefd);
    pthread_mutex_unlock(&mailbox_lock);
    return 0;
}

int cx_hold_ready(void) { return atomic_load(&g.held); }

int cx_trial_ready(char *version, size_t capacity)
{
    pthread_mutex_lock(&version_lock);
    int ready = atomic_load(&g.maintenance) == CX_TRIAL && g.state == CXS_READY;
    st_set(version, capacity, ready ? g.version : "");
    pthread_mutex_unlock(&version_lock);
    return ready;
}
cJSON *cx_health_snapshot(void)
{
    cJSON *o = cJSON_CreateObject();
    int code = atomic_load(&g.model_call), spawn = atomic_load(&g.spawn_error);
    cJSON_AddStringToObject(o, "modelCall", code == 0 ? "unknown" : code == 1 ? "ok" : "failed");
    cJSON_AddStringToObject(o, "modelMessage", model_message(code));
    cx_maintenance_t mode = atomic_load(&g.maintenance);
    cJSON_AddStringToObject(o, "serviceMessage", mode == CX_BLOCKED ? "Codex 已暂停，等待安装恢复" :
                           mode == CX_TRIAL ? "正在验证 Codex 版本" :
                           spawn == ENOENT ? "Codex 程序未安装或路径无效" : spawn == EACCES ? "Codex 程序没有执行权限" :
                           spawn ? "Codex 启动失败" : g.state == CXS_DEAD ? "Codex 未连接，正在自动重试；设置页仍可使用" : "");
    cJSON_AddBoolToObject(o, "restartPending", atomic_load(&g.restart_requested));
    cJSON_AddBoolToObject(o, "maintenance", mode != CX_NORMAL);
    pthread_mutex_lock(&version_lock); cJSON_AddStringToObject(o, "version", g.version); pthread_mutex_unlock(&version_lock);
    cJSON_AddNumberToObject(o, "appliedRevision", atomic_load(&g.applied_revision));
    cJSON_AddNumberToObject(o, "appliedProxyRevision", atomic_load(&g.applied_proxy_revision));
    return o;
}
