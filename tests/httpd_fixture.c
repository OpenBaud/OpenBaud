/* Actual HTTP server with a deterministic connector, isolated from the model. */
#include "gw.h"
#include "history.h"
#include "plugins.h"
#include "plugin_runtime.h"
#include <signal.h>
#include <stdatomic.h>
#include <sys/timerfd.h>
#include <sys/eventfd.h>
#include <poll.h>

cJSON *__real_plugin_runtime_snapshot(void);
cJSON *__wrap_plugin_runtime_snapshot(void)
{
    cJSON *snapshot=__real_plugin_runtime_snapshot();const char *flag=getenv("GW_TEST_SNAPSHOT_FLAG");
    if(flag&&!access(flag,F_OK)){
        cJSON *row;cJSON_ArrayForEach(row,snapshot){
            cJSON_DeleteItemFromObjectCaseSensitive(row,"phase");cJSON_AddStringToObject(row,"phase","failed");
            cJSON_DeleteItemFromObjectCaseSensitive(row,"runtimeGeneration");cJSON_AddStringToObject(row,"runtimeGeneration","0:0");
        }
    }
    return snapshot;
}

cx_state_t cx_state_now(void) { return CXS_READY; }
cx_state_t cx_connection_snapshot(char *id, size_t size)
{ if (size) id[0] = '\0'; return CXS_READY; }
cx_state_t cx_turn_snapshot(char *id, size_t size, char *turn_id, size_t turn_capacity)
{ if (turn_capacity) turn_id[0] = '\0'; return cx_connection_snapshot(id, size); }
int cx_cards_context(char *thread,size_t capacity,char *turn,size_t turn_capacity,char *turn_id,size_t turn_id_capacity)
{
    const char *id=getenv("GW_TEST_CARD_THREAD"),*serial=getenv("GW_TEST_CARD_TURN"),*codex=getenv("GW_TEST_CARD_TURN_ID");
    snprintf(thread,capacity,"%s",id?id:"");snprintf(turn,turn_capacity,"%s",serial?serial:"fixture:1");
    if(turn_id_capacity)snprintf(turn_id,turn_id_capacity,"%s",codex?codex:"");
    return id&&*id;
}
int cx_turn_interrupt(const char *id, const char *turn_id) { (void)id; (void)turn_id; return 0; }
int cx_restart(void) { return 0; }
int cx_set_maintenance(cx_maintenance_t mode) { (void)mode; return 0; }
int cx_trial_ready(char *version, size_t size) { if (size) version[0] = '\0'; return 0; }
int cx_hold_ready(void) { return 1; }
cJSON *cx_health_snapshot(void) { return cJSON_CreateObject(); }
int cx_answer_approval(long long id, const char *key, const char *decision, uint64_t cookie)
{ (void)id; (void)key; (void)decision; httpd_complete(cookie, 200, "{\"ok\":true}"); return 0; }
int cx_request(const char *method, const cJSON *params, int timeout, uint64_t cookie)
{
    (void)timeout;
    if(!strcmp(method,"turn/start")&&getenv("GW_TEST_CARD_TURN_LOG")){
        FILE *file=fopen(getenv("GW_TEST_CARD_TURN_LOG"),"wb");char *json=cJSON_PrintUnformatted(params);
        if(!file||!json){if(file)fclose(file);free(json);return CX_REQUEST_UNAVAILABLE;}
        (void)fwrite(json,1,strlen(json),file);fclose(file);free(json);
        const char *result_path = getenv("GW_TEST_CARD_TURN_RESULT");
        FILE *result = result_path ? fopen(result_path, "r") : NULL;
        if (result) {
            int mode = fgetc(result);
            fclose(result);
            if (mode == 'r') {
                httpd_complete(cookie, 502, "{\"error\":\"resume rejected\",\"turnRejected\":true}");
                return 0;
            }
            if (mode == 'a') {
                httpd_complete(cookie, 504, "{\"error\":\"response unknown\"}");
                return 0;
            }
        }
    }
    const cJSON *thread=cJSON_GetObjectItem(params,"threadId");
    if(cJSON_IsString(thread)) {
        if(!strcmp(thread->valuestring,"cx-busy"))return CX_REQUEST_BUSY;
        if(!strcmp(thread->valuestring,"cx-too-large"))return CX_REQUEST_TOO_LARGE;
        if(!strcmp(thread->valuestring,"cx-unavailable"))return CX_REQUEST_UNAVAILABLE;
        if(!strcmp(thread->valuestring,"cx-invalid"))return CX_REQUEST_INVALID;
    }
    const char *json = "{}";
    if (!strcmp(method, "thread/list")) json = getenv("GW_TEST_THREAD_LIST") ? getenv("GW_TEST_THREAD_LIST") : "{\"data\":[]}";   /* review sandboxes */
    if (!strcmp(method, "thread/items/list"))
        /* Real Codex 0.153 shape: turnId on the entry, not inside item. */
        json = "{\"data\":[{\"turnId\":\"turn-1\",\"item\":{\"type\":\"agentMessage\",\"id\":\"answer-1\",\"phase\":\"final_answer\",\"text\":\"history reply\"}}]}";
    if (!strcmp(method, "thread/items/list") && getenv("GW_TEST_HISTORY_PATH")) {
        FILE *file = fopen(getenv("GW_TEST_HISTORY_PATH"), "rb");
        if (!file) { httpd_complete(cookie, 500, "{}"); return 0; }
        char history[32768]; size_t size = fread(history, 1, sizeof(history) - 1, file); fclose(file);
        history[size] = '\0'; httpd_complete(cookie, 200, history); return 0;
    }
    if (!strcmp(method, "thread/start")) json = "{\"thread\":{\"id\":\"fixture\"}}";
    httpd_complete(cookie, 200, json);
    return 0;
}
static atomic_int stopped;
static int wakefd;
static void *broadcast_worker(void *arg)
{
    (void)arg;
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec ts = {.it_value={0,50000000}, .it_interval={0,50000000}};
    timerfd_settime(timer, 0, &ts, NULL);
    struct pollfd fds[] = {{wakefd,POLLIN,0},{timer,POLLIN,0}};
    while (!atomic_load(&stopped)) {
        if (poll(fds,2,-1) < 0) continue;
        if (fds[0].revents) break;
        uint64_t n; if (read(timer, &n, sizeof(n)) != sizeof(n)) break;
        httpd_broadcast("fixture_tick", "{}");
    }
    close(timer);
    return NULL;
}
static int check_history_scope(void)
{
    cJSON *params = cJSON_Parse("{\"action\":\"status\"}"), *result = NULL;
    if (!params) return 1;
    /* No store is running. The route controls dispatch even with unrelated
     * parameters; the owner denies privileged routes before consulting storage. */
    int latest = history_api("latest", 1, params, &result);
    cJSON_Delete(result);
    int exports = history_api("export.list", 1, params, &result);
    cJSON_Delete(result);
    cJSON_Delete(params);
    return latest == 409 && exports == 403 ? 0 : 1;
}
int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--check-history-scope")) return check_history_scope();
    if (argc > 1 && !strcmp(argv[1], "--plugin")) return plugins_cli(argc - 2, argv + 2);
    if (!getenv("GW_LANBRIDGE_ROOT")) setenv("GW_DISABLE_LANBRIDGE", "1", 1);
    setenv("GW_HISTORY_HOME", "", 0);   /* never the gateway's own page-enabled history */
    if (argc != 2) return 2;
    const char *token = getenv("GW_TOKEN");
    snprintf(g_token, sizeof(g_token), "%s", token ? token : "");
    gw_block_signals(); signal(SIGPIPE, SIG_IGN);
    if (httpd_init(atoi(argv[1]), "embedded") != 0) return 1;
    if (getenv("GW_PLUGIN_HOME")) { plugins_init(); if(plugin_runtime_start())return 1; }
    pthread_t worker;
    wakefd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (pthread_create(&worker, NULL, broadcast_worker, NULL)) return 1;
    httpd_run();
    atomic_store(&stopped, 1); gw_wake(wakefd);
    pthread_join(worker, NULL);
    close(wakefd); httpd_destroy();
    plugin_runtime_stop();
    return 0;
}
