/* gw.h — 公共头:日志 / 全局状态 / 各模块公开 API
 *
 * 设计约束(参照文档 §8/§11.7):
 *  - codex 管道只有一个 owner 线程(cx 生命周期线程)读写,其余模块只走 facade
 *  - httpd 不直接碰 pipe;完成事件与 SSE 由线程安全队列转交 HTTP owner
 *  - 硬件管理由独立 owner 线程负责；HTTP 只读快照并接收完成事件
 */
#ifndef GW_H_
#define GW_H_
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>

#include "cJSON.h"

#define GW_CURSOR_MAX 512
#define GW_SEARCH_MAX 240

/* ── cJSON 布尔坑(本地+147 微测试实证) ──
 * 本仓库 vendor 的 cJSON 1.7.18:cJSON_CreateBool 用 `boolean ? cJSON_True
 * : cJSON_False` 判真假,而宏 cJSON_False==(1<<0) 本身是真值!
 * → 传给 AddBoolToObject 的布尔实参一律写普通 0/1,禁传 cJSON_True/cJSON_False。 */

/* ── 全局 ── */
extern volatile int g_stop;      /* 仅 HTTP 主线程写;signalfd 收到退出事件 */
extern int          g_port;
#define GW_TOKEN_CAP 96
extern char         g_token[GW_TOKEN_CAP]; /* Read directly only by the HTTP owner and before startup. */
void gw_token_copy(char out[GW_TOKEN_CAP]);
void gw_token_set(const char *value);
const char *gw_auth_path(void);
extern void       (*g_reload)(void);
extern void       (*g_modem_reload)(void);
extern int        (*g_wan_internet)(void); /* -1 before a WAN result, 0 offline, 1 online */

/* UTF-8 字节数上限;HTTP 校验与 mailbox 必须共用,不允许静默截断。 */
#define GW_TEXT_MAX 16000
/* Shared byte limit for system-generated thread context; never truncate it. */
#define GW_DEVELOPER_INSTRUCTIONS_MAX 4096
/* Device history references attached to a turn (docs/91 §10.2): at most four,
 * resolved by the history owner into one prefixed text item for the model. */
#define GW_HISTORY_REFS_MAX 4
#define GW_HISTORY_CONTEXT_MAX 8192
#define GW_HISTORY_CONTEXT_PREFIX "[GW-AGENT device history v1]\n"
/* Plugin devices attached to a message; they share the GW_HISTORY_REFS_MAX references. */
#define GW_DEVICE_CONTEXT_MAX 8192
#define GW_DEVICE_CONTEXT_PREFIX "[GW-AGENT plugin devices v1]\n"
/* Gateway apps attached to a message (docs/95 §7); they share the GW_HISTORY_REFS_MAX references. */
#define GW_APP_CONTEXT_MAX 6144
#define GW_APP_CONTEXT_PREFIX "[GW-AGENT gateway apps v1]\n"
#define GW_VERSION "0.3.10"
#define GW_BUILD "0.3.10-20261222"

/* ── 日志:一行一条,补时间戳,留 systemd journal ── */
void gw_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ── codex 状态(跨线程只读,worker 写) ── */
typedef enum { CXS_DEAD = 0, CXS_INIT, CXS_READY, CXS_TURN_RUNNING } cx_state_t;
cx_state_t cx_state_now(void);
/* Consistent running-thread identity for status/SSE reconnects. */
cx_state_t cx_connection_snapshot(char *thread_id, size_t capacity);
cx_state_t cx_turn_snapshot(char *thread_id, size_t capacity, char *turn_id, size_t turn_capacity);
/* Trusted binding for generated cards; no model-supplied conversation identity. */
/* The running turn: its thread, the gateway's turn key, and Codex's turn id once turn/start answered
 * (may be empty). Returns 0 when no turn runs. */
int cx_cards_context(char *thread, size_t thread_capacity, char *turn, size_t turn_capacity, char *turn_id, size_t turn_id_capacity);

/* codex facade(生命周期线程实现):
 *  cx_start       启动 worker(自含 boot 握手 + 断线退避重连)
 *  cx_request     复制参数入队,立即返回;完成/失败经 httpd_complete 投递
 *  cx_turn_interrupt: fire-and-forget; approvals complete on their HTTP cookie.
 */
typedef enum {
    CX_NORMAL,       /* conversation traffic enabled */
    CX_DRAIN,        /* keep the existing turn and read requests until it ends */
    CX_TRIAL,        /* start the candidate for handshake only */
    CX_BLOCKED       /* keep the connector stopped until recovery completes */
} cx_maintenance_t;
int   cx_start(const char *codex_bin, const char *cwd, const char *stderr_log, cx_maintenance_t mode);
void  cx_stop(void);
enum {
    CX_REQUEST_BUSY = -1,
    CX_REQUEST_TOO_LARGE = -2,
    CX_REQUEST_UNAVAILABLE = -3,
    CX_REQUEST_INVALID = -4
};
/* 0 means queued; a negative result above means nothing was enqueued. */
int   cx_request(const char *method, const cJSON *params, int timeout_ms, uint64_t cookie);
int   cx_turn_interrupt(const char *threadId, const char *turnId);
int   cx_answer_approval(long long req_id, const char *key, const char *decision, uint64_t cookie);
int   cx_restart(void); /* queued; waits for a running turn to finish */
cJSON *cx_health_snapshot(void);
int cx_set_maintenance(cx_maintenance_t mode);
int cx_hold_ready(void); /* child has been reaped, binary can be replaced */
int cx_trial_ready(char *version, size_t capacity);

/* ── httpd ── */
int  httpd_init(int port, const char *webroot);
void httpd_run(void);                        /* 主循环;g_stop 时返回 */
void httpd_destroy(void);                    /* 所有生产者退出后调用 */
void httpd_broadcast(const char *event, const char *json); /* 线程安全,json 可 NULL */
void httpd_complete(uint64_t cookie, int status, const char *json);

/* Linux 事件工具;先屏蔽信号再创建任何 worker,由各自 signalfd 消费。 */
int       gw_block_signals(void);
long long gw_now_ms(void);
uint64_t  gw_wall_ms(void); /* Unix epoch milliseconds for reported timestamps */
void      gw_wake(int fd);
void      gw_drain(int fd);
int       gw_timer_at(int fd, long long deadline_ms); /* 0=取消 */
cJSON    *gw_json_parse(const char *json, size_t len); /* 拒绝尾随垃圾/NUL */
/* Random lowercase hex IDs for short-lived credentials and request bindings. */
#define GW_SECURITY_ID_LEN 32
int       gw_random_id(char out[GW_SECURITY_ID_LEN + 1]);
int       gw_valid_security_id(const char *id);
enum gw_save_result { GW_SAVED, GW_SAVE_FAILED, GW_SAVE_RESTORED, GW_SAVE_UNCERTAIN };
enum gw_save_result gw_save_private(const char *path, const char *text, int *new_visible);
enum gw_save_result gw_save_text(const char *path, const char *text, unsigned mode, int *new_visible);
int       telemetry_start(int observe_wan);
void      telemetry_stop(void);

/* ── 只读快照 ── */
cJSON *modem_snapshot(void);   /* 托管模式读内存；观察模式兼容旧状态文件 */
cJSON *netman_snapshot(void);  /* 采样线程读取内核状态 + WAN 管理快照 */
cJSON *led_snapshot(void);
void   led_set_turn(int on);       /* 发布内存状态，唤醒 GPIO owner */
void   led_set_approval(int on);

#endif /* GW_H_ */
