/* main.c — 入口:参数解析 / 信号 / 模块拉起 / 主循环
 *
 * 用法: gw-agent [--port N] [--webroot DIR] [--manage-hardware]
 *       前端资源由构建期内嵌进二进制;--webroot 仅保留兼容旧 service 参数。
 *       HTTP 服务必须设置非空 GW_TOKEN。
 * 看门狗:本版本不接管硬件看门狗(开发期喂狗=整机重启的 bug 源)。
 *         --manage-hardware 接管 RNDIS/WAN/LED；旧服务由 systemd 冲突关系停用。
 */
#include "gw.h"
#include "lanbridge_config.h"
#include <sys/stat.h>
#include "device.h"
#include "buttons.h"
#include "settings.h"
#include "recovery.h"
#include "installer.h"
#include "plugins.h"
#include "plugin_runtime.h"
#include "file_delivery.h"
#include "apps.h"
#include <signal.h>

static void usage(const char *argv0)
{
    fprintf(stderr, "usage: %s [--port N] [--webroot DIR] [--manage-hardware]\n", argv0);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--version")) { puts(GW_VERSION); return 0; }
    const char *entry=strrchr(argv[0],'/'); entry=entry?entry+1:argv[0];
    if ((argc==1 && !strcmp(entry,"lanbridge-setup")) ||
        (argc==2 && !strcmp(argv[1],"--lanbridge-identity"))) {
        const char *root=getenv("GW_LANBRIDGE_ROOT"); if (!root || !*root) root="/etc/lanbridge";
        char public_key[45];
        if ((mkdir(root,0700) && errno!=EEXIST) || lb_identity(root,1,public_key)) {
            fputs("LAN Bridge identity unavailable; existing key retained\n",stderr); return 1;
        }
        puts(public_key); return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--button-fallback")) return buttons_fallback();
    if (argc > 1 && !strcmp(argv[1], "--plugin")) return plugins_cli(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "--file")) return delivery_cli(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "--app")) return app_cli(argc - 2, argv + 2);
    const char *webroot = "./web";
    int port = 8080;
    int hardware = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            char *end;
            errno = 0;
            long value = strtol(argv[++i], &end, 10);
            if (errno || !argv[i][0] || *end || value < 1 || value > 65535) {
                usage(argv[0]); return 2;
            }
            port = (int)value;
        }
        else if (!strcmp(argv[i], "--webroot") && i + 1 < argc) webroot = argv[++i];
        else if (!strcmp(argv[i], "--manage-hardware")) hardware = 1;
        else { usage(argv[0]); return 2; }
    }

    const char *tok = getenv("GW_TOKEN");
    if (!tok || !tok[strspn(tok, " \t\r\n")]) {
        fputs("GW_TOKEN is required to start the gateway HTTP service\n", stderr);
        return 2;
    }
    if (strlen(tok) >= sizeof(g_token)) {
        fprintf(stderr, "GW_TOKEN exceeds %zu bytes\n", sizeof(g_token) - 1);
        return 2;
    }
    memcpy(g_token, tok, strlen(tok) + 1);
    g_port = port;

#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);   /* §9-3:子进程死亡瞬间 write 触发,必须忽略 */
#endif
    if (gw_block_signals()) return 1;
    const char *codex_home = getenv("CODEX_HOME");
    if (!codex_home || !*codex_home) {
        codex_home = "/root/.codex";
        if (setenv("CODEX_HOME", codex_home, 1)) return 1;
    }
    if (mkdir(codex_home, 0700) && errno != EEXIST)
        gw_log("无法创建 Codex 数据目录: %s", strerror(errno));
    settings_init();
    recovery_init();
    cx_maintenance_t codex_mode = installer_init();
    plugins_init();
    apps_init();
    char plugin_url[96];
    snprintf(plugin_url, sizeof(plugin_url), "http://127.0.0.1:%d/api/plugins", port);
    if (!getenv("GW_PLUGIN_URL")) setenv("GW_PLUGIN_URL", plugin_url, 1);
    snprintf(plugin_url, sizeof(plugin_url), "http://127.0.0.1:%d", port);
    if (!getenv("GW_AGENT_URL")) setenv("GW_AGENT_URL", plugin_url, 1);

    gw_log("gw-agent 启动 pid=%d port=%d web=embedded auth=%s",
           (int)getpid(), port, g_token[0] ? "on" : "off");

    if (httpd_init(port, webroot) != 0) {
        gw_log("httpd 初始化失败(端口被占?)");
        httpd_destroy();
        return 1;
    }
    const char *stderr_log = "/tmp/gw-agent-codex.log";
    if (plugin_runtime_start()) gw_log("插件执行线程启动失败，聊天和本地设置继续服务");
    if (cx_start(getenv("GW_CODEX_BIN") ? getenv("GW_CODEX_BIN") : "/usr/local/bin/codex", "/root", stderr_log, codex_mode) != 0) {
        gw_log("codex worker 启动失败，本地设置继续服务");
    }
    if (hardware && managers_start()) {
        gw_log("硬件管理启动失败，本地设置继续服务"); hardware = 0;
    }
    if (telemetry_start(!hardware)) {
        gw_log("telemetry worker 启动失败");
        managers_stop();
        cx_stop(); plugin_runtime_stop(); httpd_destroy();
        return 1;
    }

    if (hardware) {
        g_reload = managers_reload;
        g_modem_reload = managers_reload_modem;
        g_wan_internet = wan_internet_state;
    }
    httpd_run();   /* 主循环;g_stop 置位后返回 */

    cx_stop();
    managers_stop();
    telemetry_stop();
    httpd_destroy();
    plugin_runtime_stop();
    gw_log("gw-agent 退出");
    return 0;
}
