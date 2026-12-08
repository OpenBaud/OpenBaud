/* Production HTTP + Codex + telemetry, with a local fake JSON-RPC child. */
#include "gw.h"
#include "device.h"
#include "settings.h"
#include "recovery.h"
#include "installer.h"
#include "plugins.h"
#include "plugin_runtime.h"
#include "apps.h"
#include <signal.h>

int main(int argc, char **argv)
{
    if (!getenv("GW_LANBRIDGE_ROOT")) setenv("GW_DISABLE_LANBRIDGE", "1", 1);
    if (argc > 1 && !strcmp(argv[1], "--plugin")) return plugins_cli(argc - 2, argv + 2);
    if (argc != 4) return 2;
    const char *token = getenv("GW_TOKEN");
    snprintf(g_token, sizeof(g_token), "%s", token ? token : "");
    signal(SIGPIPE, SIG_IGN);
    if (getenv("GW_SETTINGS_PATH")) { settings_init(); recovery_init(); }
    cx_maintenance_t codex_mode = getenv("GW_CODEX_BIN") ? installer_init() : CX_NORMAL;
    if (getenv("GW_PLUGIN_HOME")) plugins_init();
    if (getenv("GW_APPS_HOME")) apps_init();
    g_port = atoi(argv[1]);   /* as main.c: app credentials and the embed check name this port */
    if (gw_block_signals() || httpd_init(atoi(argv[1]), "embedded")) return 1;
    if (getenv("GW_PLUGIN_HOME") && plugin_runtime_start()) {httpd_destroy();return 1;}
    if (cx_start(argv[2], argv[3], "/dev/null", codex_mode)) {plugin_runtime_stop();httpd_destroy();return 1;}
    if (telemetry_start(0)) { cx_stop();plugin_runtime_stop();httpd_destroy();return 1; }
    if (getenv("GW_TEST_MANAGERS")) {
        /* Integrated tests must redirect every hardware/config/lock endpoint. */
        if (!getenv("GW_GPIO_ROOT") || !getenv("GW_MODEM_PORT") || !getenv("GW_WAN_CONFIG") ||
            !getenv("GW_RNDIS_CONFIG") || !getenv("GW_RNDIS_LOCK") || !getenv("GW_MANAGER_LOCK")) return 2;
        if (managers_start()) { cx_stop(); telemetry_stop(); httpd_destroy(); return 1; }
        g_reload = managers_reload;
        g_modem_reload = managers_reload_modem;
        g_wan_internet = wan_internet_state;
    }
    httpd_run();
    cx_stop(); managers_stop(); telemetry_stop(); plugin_runtime_stop(); httpd_destroy();
    return 0;
}
