#include "model_probe.h"
#include "settings.h"
#include "recovery.h"
#include "disk.h"
#include "curl/curl.h"
#include <stdatomic.h>

#define PROBE_MAX 131072
typedef struct {
    int busy, ok;
    unsigned revision, proxy_revision;
    long long checked_at, elapsed_ms;
    char message[256];
} probe_report;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static probe_report report;
static struct {
    probe_report s;
    CURL *easy;
    CURLM *multi;
    struct curl_slist *headers;
    char *body;
    char response[PROBE_MAX + 1], proxy[1800], bypass[512];
    size_t used;
    long long started;
} p;
static atomic_int pending;
static long long next_step;
static const char *str(const cJSON *o, const char *name)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, name);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static int matches(const probe_report *s, const model_settings *m, const proxy_settings *proxy)
{ return s->revision == m->revision && s->proxy_revision == proxy->revision; }

static int current(const probe_report *s)
{
    model_settings m; proxy_settings proxy;
    settings_model_copy(&m); proxy_copy(&proxy);
    int same = matches(s, &m, &proxy);
    explicit_bzero(&m, sizeof(m)); explicit_bzero(&proxy, sizeof(proxy));
    return same;
}

static void publish(void)
{ pthread_mutex_lock(&lock); report = p.s; pthread_mutex_unlock(&lock); }
void model_probe_close(void)
{
    if (p.multi && p.easy) curl_multi_remove_handle(p.multi, p.easy);
    if (p.easy) curl_easy_cleanup(p.easy);
    if (p.multi) curl_multi_cleanup(p.multi);
    for (struct curl_slist *h = p.headers; h; h = h->next) explicit_bzero(h->data, strlen(h->data));
    curl_slist_free_all(p.headers); free(p.body);
    p.easy = NULL; p.multi = NULL; p.headers = NULL; p.body = NULL;
    explicit_bzero(p.proxy, sizeof(p.proxy)); explicit_bzero(p.response, sizeof(p.response)); p.used = 0;
}
cJSON *model_probe_snapshot(void)
{
    pthread_mutex_lock(&lock); probe_report s = report; pthread_mutex_unlock(&lock);
    int stale = (s.busy || s.checked_at) && !current(&s);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "busy", s.busy && !stale);
    cJSON_AddBoolToObject(o, "stale", stale);
    cJSON_AddStringToObject(o, "status", stale ? "unknown" : s.busy ? "running" : !s.checked_at ? "unknown" : s.ok ? "ok" : "failed");
    cJSON_AddStringToObject(o, "message", s.message);
    cJSON_AddNumberToObject(o, "revision", s.revision);
    cJSON_AddNumberToObject(o, "proxyRevision", s.proxy_revision);
    cJSON_AddNumberToObject(o, "checkedAt", (double)s.checked_at);
    cJSON_AddNumberToObject(o, "elapsedMs", (double)s.elapsed_ms);
    return o;
}
static int error(cJSON **out, int code, const char *message)
{ *out = cJSON_CreateObject(); cJSON_AddStringToObject(*out, "error", message); return code; }
static void finish(int ok, const char *message)
{
    p.s.busy = 0; p.s.ok = ok; p.s.checked_at = time(NULL); p.s.elapsed_ms = gw_now_ms() - p.started;
    snprintf(p.s.message, sizeof(p.s.message), "%s", message);
    model_probe_close(); publish();
}
static size_t received(char *data, size_t size, size_t count, void *unused)
{
    (void)unused;
    if (size && count > (PROBE_MAX - p.used) / size) return 0;
    size_t length = size * count;
    memcpy(p.response + p.used, data, length); p.used += length; p.response[p.used] = 0;
    return length;
}
static int append_header(const char *header)
{
    struct curl_slist *list = curl_slist_append(p.headers, header);
    if (!list) return 0;
    p.headers = list;
    return 1;
}

static void erase_options(cJSON *options)
{
    cJSON *group, *item;
    cJSON_ArrayForEach(group, options) {
        cJSON_ArrayForEach(item, group) {
            if (cJSON_IsString(item)) explicit_bzero(item->valuestring, strlen(item->valuestring));
        }
    }
    cJSON_Delete(options);
}

static int append_query(char *url, size_t capacity, const cJSON *query)
{
    size_t used = strlen(url);
    char join = '?';
    const cJSON *entry;
    cJSON_ArrayForEach(entry, query) {
        char *key = curl_easy_escape(p.easy, entry->string, 0);
        char *value = curl_easy_escape(p.easy, entry->valuestring, 0);
        int n = key && value ? snprintf(url + used, capacity - used, "%c%s=%s", join, key, value) : -1;
        if (value) explicit_bzero(value, strlen(value));
        curl_free(key); curl_free(value);
        if (n < 0 || (size_t)n >= capacity - used) return 0;
        used += (size_t)n;
        join = '&';
    }
    return 1;
}

int model_probe_start(const cJSON *request, cJSON **out)
{
    model_settings m; proxy_settings proxy; settings_model_copy(&m); proxy_copy(&proxy);
    const cJSON *revision = cJSON_GetObjectItemCaseSensitive(request, "revision");
    const cJSON *proxy_revision = cJSON_GetObjectItemCaseSensitive(request, "proxyRevision");
    const char *problem = !cJSON_IsNumber(revision) || revision->valuedouble != m.revision ||
        (proxy_revision && (!cJSON_IsNumber(proxy_revision) || proxy_revision->valuedouble != proxy.revision))
        ? "模型或代理配置已更新，请刷新后测试"
        : !m.configured || m.invalid || !m.base_url[0] || (m.override && !m.keyless && !m.key[0])
        ? "请先保存完整的模型服务地址、模型名称和认证配置"
        : p.s.busy && matches(&p.s, &m, &proxy) ? "模型连接测试正在进行，请等待结果" : NULL;
    cJSON *options = NULL;
    if (!problem && !m.override) {
        options = settings_native_probe_options(&m);
        if (!options) problem = "原有 Codex 配置需要由实际会话验证";
    }
    if (problem) { explicit_bzero(&m, sizeof(m)); explicit_bzero(&proxy, sizeof(proxy)); return error(out, 409, problem); }
    model_probe_close();
    p.s = (probe_report){.busy = 1, .revision = m.revision, .proxy_revision = proxy.revision};
    p.started = gw_now_ms(); snprintf(p.s.message, sizeof(p.s.message), "%s", "正在测试模型连接…");
    p.easy = curl_easy_init(); p.multi = curl_multi_init();
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "model", m.model); cJSON_AddStringToObject(body, "input", "Reply with OK.");
    cJSON_AddBoolToObject(body, "stream", 1); cJSON_AddBoolToObject(body, "store", 0);
    cJSON_AddNumberToObject(body, "max_output_tokens", 64);
    p.body = cJSON_PrintUnformatted(body); cJSON_Delete(body);
    char url[4096], header[2200]; size_t n = strlen(m.base_url);
    while (n && m.base_url[n - 1] == '/') n--;
    snprintf(url, sizeof(url), "%.*s/responses", (int)n, m.base_url);
    int ok = p.easy && p.multi && p.body &&
        append_header("Content-Type: application/json") && append_header("Accept: text/event-stream");
    if (ok && m.key[0] && !m.keyless) {
        snprintf(header, sizeof(header), "Authorization: Bearer %s", m.key);
        ok = append_header(header);
    }
    const cJSON *entry;
    cJSON_ArrayForEach(entry, cJSON_GetObjectItemCaseSensitive(options, "headers")) {
        if (!ok) break;
        snprintf(header, sizeof(header), "%s: %s", entry->string, entry->valuestring);
        ok = append_header(header);
    }
    if (ok) ok = append_query(url, sizeof(url), cJSON_GetObjectItemCaseSensitive(options, "query"));
    erase_options(options);
    proxy_url(&proxy, p.proxy, sizeof(p.proxy)); snprintf(p.bypass, sizeof(p.bypass), "%s", proxy.no_proxy);
    int proxy_mode = proxy.mode;
    explicit_bzero(header, sizeof(header)); explicit_bzero(&m, sizeof(m)); explicit_bzero(&proxy, sizeof(proxy));
    if (!ok) {
        explicit_bzero(url, sizeof(url)); finish(0, "无法启动模型连接测试，请稍后重试");
        *out = model_probe_snapshot(); return 0;
    }
    curl_easy_setopt(p.easy, CURLOPT_URL, url);
    explicit_bzero(url, sizeof(url));
    curl_easy_setopt(p.easy, CURLOPT_HTTPHEADER, p.headers);
    curl_easy_setopt(p.easy, CURLOPT_POSTFIELDS, p.body);
    curl_easy_setopt(p.easy, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    /* Never forward a saved bearer token to a redirected endpoint. */
    curl_easy_setopt(p.easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(p.easy, CURLOPT_SSL_VERIFYPEER, 1L); curl_easy_setopt(p.easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(p.easy, CURLOPT_CONNECTTIMEOUT, 10L); curl_easy_setopt(p.easy, CURLOPT_TIMEOUT, 45L);
    curl_easy_setopt(p.easy, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(p.easy, CURLOPT_NOSIGNAL, 1L); curl_easy_setopt(p.easy, CURLOPT_WRITEFUNCTION, received);
    if (proxy_mode) { curl_easy_setopt(p.easy, CURLOPT_PROXY, p.proxy); curl_easy_setopt(p.easy, CURLOPT_NOPROXY, p.bypass); }
    if (curl_multi_add_handle(p.multi, p.easy) != CURLM_OK) finish(0, "无法启动模型连接测试，请稍后重试");
    else publish();
    *out = model_probe_snapshot(); return 0;
}
static int response_has_text(const cJSON *response)
{
    const cJSON *item, *content;
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(response, "output")) {
        if (strcmp(str(item, "type"), "message")) continue;
        cJSON_ArrayForEach(content, cJSON_GetObjectItemCaseSensitive(item, "content"))
            if (!strcmp(str(content, "type"), "output_text") && *str(content, "text")) return 1;
    }
    return 0;
}

static int completed_stream(void)
{
    const char *line = p.response, *limit = p.response + p.used;
    char *event = malloc(p.used + 1);
    if (!event) return 0;
    size_t used = 0;
    int has_text = 0, complete = 0;
    while (line < limit) {
        const char *next = memchr(line, '\n', (size_t)(limit - line));
        if (!next) break;
        size_t length = (size_t)(next - line);
        if (length && line[length - 1] == '\r') length--;
        if (length >= 5 && !memcmp(line, "data:", 5)) {
            const char *value = line + 5;
            size_t bytes = length - 5;
            if (bytes && *value == ' ') { value++; bytes--; }
            memcpy(event + used, value, bytes);
            used += bytes;
            event[used++] = '\n';
        } else if (!length && used) {
            cJSON *item = gw_json_parse(event, used);
            const char *type = str(item, "type");
            if (!strcmp(type, "response.output_text.delta") && *str(item, "delta")) has_text = 1;
            if (!strcmp(type, "response.completed")) {
                const cJSON *response = cJSON_GetObjectItemCaseSensitive(item, "response");
                complete = !strcmp(str(response, "status"), "completed") &&
                    !cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(response, "error")) &&
                    (has_text || response_has_text(response));
                cJSON_Delete(item);
                break;
            }
            if (!strcmp(type, "response.failed") || !strcmp(type, "response.incomplete") || !strcmp(type, "error")) {
                cJSON_Delete(item);
                break;
            }
            cJSON_Delete(item);
            used = 0;
        }
        line = next + 1;
    }
    explicit_bzero(event, p.used + 1); free(event);
    return complete;
}

static void run(disk_job *job)
{
    (void)job;
    if (!p.s.busy) return;
    if (!current(&p.s)) { finish(0, "模型或代理配置已更新，请刷新后测试"); return; }
    if (gw_now_ms() - p.started >= 46000) { finish(0, "模型连接超时，请检查外网、代理和服务地址"); return; }
    int running;
    if (curl_multi_perform(p.multi, &running) != CURLM_OK) { finish(0, "模型连接失败，请检查网络与代理"); return; }
    int remaining; CURLMsg *msg;
    while ((msg = curl_multi_info_read(p.multi, &remaining))) {
        if (msg->msg != CURLMSG_DONE) continue;
        long status = 0; curl_easy_getinfo(p.easy, CURLINFO_RESPONSE_CODE, &status);
        CURLcode code = msg->data.result;
        const char *problem = code == CURLE_OPERATION_TIMEDOUT ? "模型连接超时，请检查外网、代理和服务地址"
            : code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CONNECT_ERROR ? "安全连接失败，请检查设备时间与服务证书"
            : code == CURLE_WRITE_ERROR ? "模型响应过大，无法完成简短连接测试"
            : code != CURLE_OK ? "模型连接失败，请检查外网、DNS、代理和服务地址"
            : status == 401 || status == 403 ? "模型鉴权失败，请检查 API 密钥和账户权限"
            : status == 429 ? "服务限流或额度不足，请检查服务商账户"
            : status == 404 ? "模型或 Responses API 地址不存在，请核对服务配置"
            : status >= 300 && status < 400 ? "服务地址发生重定向，请保存最终 API 地址后重试"
            : status < 200 || status >= 300 ? "模型服务拒绝测试请求，请核对模型名称与 Responses API 支持" : NULL;
        if (!problem) {
            char *type = NULL;
            curl_easy_getinfo(p.easy, CURLINFO_CONTENT_TYPE, &type);
            static const char sse[] = "text/event-stream";
            if (!type || strncasecmp(type, sse, sizeof(sse) - 1) ||
                (type[sizeof(sse) - 1] && type[sizeof(sse) - 1] != ';') || !completed_stream())
                problem = "未收到完整的流式模型响应，请检查 Responses API 支持";
        }
        finish(!problem, problem ? problem : "基础流式连接测试通过，实际对话尚待验证"); return;
    }
}
static void done(disk_job *job) { (void)job; }
static void destroy(disk_job *job) { atomic_store(&pending, 0); free(job); }
long long model_probe_step(void)
{
    pthread_mutex_lock(&lock); int busy = report.busy; pthread_mutex_unlock(&lock);
    if (!busy) return 0;
    long long now = gw_now_ms();
    if (atomic_load(&pending)) return now + 50;
    if (now < next_step) return next_step;
    disk_job *job = calloc(1, sizeof(*job)); if (!job) return now + 1000;
    *job = (disk_job){.deadline=now+5000, .charge=sizeof(*job), .detached=1, .run=run, .complete=done, .destroy=destroy};
    atomic_store(&pending, 1); next_step = now + 50;
    if (disk_submit(job)) destroy(job);
    return next_step;
}
