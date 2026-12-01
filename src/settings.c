#include "settings.h"
#include "permissions.h"
#include "tomlc17/tomlc17.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <ctype.h>
#include <strings.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static model_settings current;
static char config_path[512];
static const char *str(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static void copy(char *out, size_t size, const char *s)
{ snprintf(out, size, "%s", s ? s : ""); }
static int safe_text(const char *s, size_t limit, int spaces)
{
    if (!*s || strlen(s) >= limit) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < (spaces ? 32 : 33) || *p == 127) return 0;
    return 1;
}
static int valid_url(const char *s)
{
    const char *host = !strncmp(s, "https://", 8) ? s + 8 : !strncmp(s, "http://", 7) ? s + 7 : NULL;
    if (!host || !safe_text(s, 512, 0) || !*host || *host == '/' ||
        strpbrk(host, "@?#\\\"")) return 0;
    return 1;
}
/* Bound both parser input and allocations even for a locally damaged file. */
static char *read_bounded(const char *path, size_t max)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || (size_t)st.st_size > max) {
        close(fd); return NULL;
    }
    size_t size = (size_t)st.st_size, used = 0;
    char *buf = calloc(1, size + 1);
    if (!buf) { close(fd); return NULL; }
    while (used < size) {
        ssize_t n = read(fd, buf + used, size - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(buf); close(fd); return NULL; }
        used += (size_t)n;
    }
    close(fd); return buf;
}
static const char *toml_string(toml_datum_t t, const char *name)
{
    toml_datum_t v = toml_get(t, name);
    return v.type == TOML_STRING ? v.u.s : "";
}
void settings_init(void)
{
    permissions_init();
    model_settings m = {0};
    const char *path = getenv("GW_SETTINGS_PATH");
    copy(config_path, sizeof(config_path), path ? path : "/usr/local/gw-agent/settings.json");
    char *data = read_bounded(config_path, 16384);
    if (data) {
        cJSON *j = gw_json_parse(data, strlen(data));
        if (j && safe_text(str(j, "model"), sizeof(m.model), 0) && valid_url(str(j, "baseUrl")) &&
            (safe_text(str(j, "apiKey"), sizeof(m.key), 0) || cJSON_IsTrue(cJSON_GetObjectItem(j, "keyless")))) {
            copy(m.model, sizeof(m.model), str(j, "model"));
            copy(m.base_url, sizeof(m.base_url), str(j, "baseUrl"));
            copy(m.key, sizeof(m.key), str(j, "apiKey"));
            copy(m.provider, sizeof(m.provider), "gateway_ui");
            m.override = m.configured = 1;
            m.keyless = cJSON_IsTrue(cJSON_GetObjectItem(j, "keyless"));
            const cJSON *rev = cJSON_GetObjectItem(j, "revision");
            m.revision = cJSON_IsNumber(rev) && rev->valuedouble > 0 && rev->valuedouble < 2147483647 ? (unsigned)rev->valuedouble : 1;
        } else m.invalid = 1;
        cJSON_Delete(j); explicit_bzero(data, strlen(data)); free(data);
    } else if (errno != ENOENT) m.invalid = 1;
    if (!m.override) {
        const char *home = getenv("CODEX_HOME");
        char pathbuf[600];
        snprintf(pathbuf, sizeof(pathbuf), "%s/config.toml", home ? home : "/root/.codex");
        data = read_bounded(pathbuf, 128 * 1024);
        if (data) {
            toml_result_t t = toml_parse(data, (int)strlen(data));
            if (t.ok) {
                copy(m.model, sizeof(m.model), toml_string(t.toptab, "model"));
                copy(m.provider, sizeof(m.provider), toml_string(t.toptab, "model_provider"));
                toml_datum_t providers = toml_get(t.toptab, "model_providers");
                toml_datum_t provider = toml_get(providers, m.provider);
                copy(m.base_url, sizeof(m.base_url), toml_string(provider, "base_url"));
                if (m.base_url[0] && !valid_url(m.base_url)) { m.base_url[0] = 0; m.invalid = 1; }
                copy(m.key, sizeof(m.key), toml_string(provider, "experimental_bearer_token"));
                if (!m.key[0]) {
                    const char *env = toml_string(provider, "env_key");
                    if (*env) copy(m.key, sizeof(m.key), getenv(env));
                }
                /* Existing auth profiles can be used by Codex, but their validity
                 * is not inferred from the presence of a file. */
                m.configured = !!m.model[0];
            } else m.invalid = 1;
            toml_free(t); explicit_bzero(data, strlen(data)); free(data);
        } else if (errno != ENOENT) m.invalid = 1;
    }
    pthread_mutex_lock(&lock); current = m; pthread_mutex_unlock(&lock);
    explicit_bzero(&m, sizeof(m));
}
void settings_model_copy(model_settings *out)
{ pthread_mutex_lock(&lock); *out = current; pthread_mutex_unlock(&lock); }

/* A private installation ID keeps the managed provider stable without sharing a
 * predictable name with a native Codex provider table. */
int settings_provider_id(char out[GW_SECURITY_ID_LEN + 1])
{
    char path[sizeof(config_path) + sizeof(".provider")];
    if (!config_path[0]) return -1;
    snprintf(path, sizeof(path), "%s.provider", config_path);
    char *saved = read_bounded(path, GW_SECURITY_ID_LEN);
    if (saved) {
        int valid = gw_valid_security_id(saved);
        if (valid) memcpy(out, saved, GW_SECURITY_ID_LEN + 1);
        free(saved);
        return valid ? 0 : -1;
    }
    if (errno != ENOENT || gw_random_id(out)) return -1;
    int visible;
    return gw_save_private(path, out, &visible) == GW_SAVED ? 0 : -1;
}

cJSON *settings_snapshot(void)
{
    model_settings m; settings_model_copy(&m);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "model", m.model);
    cJSON_AddStringToObject(o, "baseUrl", m.base_url);
    cJSON_AddStringToObject(o, "provider", m.provider);
    cJSON_AddStringToObject(o, "source", m.override ? "gateway" : "codex");
    cJSON_AddBoolToObject(o, "keySet", !!m.key[0]);
    cJSON_AddBoolToObject(o, "keyless", m.keyless);
    cJSON_AddBoolToObject(o, "configured", m.configured);
    cJSON_AddBoolToObject(o, "invalid", m.invalid);
    cJSON_AddNumberToObject(o, "revision", m.revision);
    explicit_bzero(&m, sizeof(m)); return o;
}
static int probe_header_name(const char *name)
{
    const char permitted[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_|~";
    return safe_text(name, 128, 0) && strspn(name, permitted) == strlen(name) &&
           strcasecmp(name, "Authorization") && strcasecmp(name, "Proxy-Authorization") &&
           strcasecmp(name, "Host") && strcasecmp(name, "Content-Length") &&
           strcasecmp(name, "Transfer-Encoding");
}

static int copy_probe_options(cJSON *out, toml_datum_t table, int headers, int from_env)
{
    if (table.type != TOML_TABLE) return 1;
    if (table.u.tab.size > 32) return 0;
    for (int i = 0; i < table.u.tab.size; i++) {
        const char *key = table.u.tab.key[i];
        toml_datum_t value = table.u.tab.value[i];
        if (value.type != TOML_STRING || !(headers ? probe_header_name(key) : safe_text(key, 256, 0)))
            return 0;
        const char *text = from_env ? getenv(value.u.s) : value.u.s;
        if (!text) continue;
        if (*text && !safe_text(text, 2048, 1)) return 0;
        cJSON *item = cJSON_CreateString(text);
        if (!item) return 0;
        int added = headers && cJSON_HasObjectItem(out, key)
            ? cJSON_ReplaceItemInObject(out, key, item) : cJSON_AddItemToObject(out, key, item);
        if (!added) { cJSON_Delete(item); return 0; }
    }
    return 1;
}

static void erase_probe_options(cJSON *options)
{
    cJSON *group, *value;
    cJSON_ArrayForEach(group, options) {
        cJSON_ArrayForEach(value, group) {
            if (cJSON_IsString(value)) explicit_bzero(value->valuestring, strlen(value->valuestring));
        }
    }
    cJSON_Delete(options);
}

cJSON *settings_native_probe_options(const model_settings *m)
{
    char file[600];
    const char *home = getenv("CODEX_HOME");
    snprintf(file, sizeof(file), "%s/config.toml", home ? home : "/root/.codex");
    char *data = read_bounded(file, 128 * 1024);
    if (!data) return NULL;
    toml_result_t parsed = toml_parse(data, (int)strlen(data));
    if (!parsed.ok) { explicit_bzero(data, strlen(data)); free(data); toml_free(parsed); return NULL; }
    toml_datum_t provider = toml_get(toml_get(parsed.toptab, "model_providers"), m->provider);
    toml_datum_t login = toml_get(provider, "requires_openai_auth");
    const char *wire = toml_string(provider, "wire_api");
    /* Account login, auth commands and selected profiles are evaluated by Codex. */
    int compatible = provider.type == TOML_TABLE && !*toml_string(parsed.toptab, "profile") &&
        !(login.type == TOML_BOOLEAN && login.u.boolean) && toml_get(provider, "auth").type != TOML_TABLE &&
        (!*wire || !strcmp(wire, "responses")) &&
        !strcmp(toml_string(parsed.toptab, "model"), m->model) &&
        !strcmp(toml_string(parsed.toptab, "model_provider"), m->provider) &&
        !strcmp(toml_string(provider, "base_url"), m->base_url) &&
        (!*toml_string(provider, "env_key") || m->key[0]) &&
        (!m->key[0] || safe_text(m->key, sizeof(m->key), 0));
    cJSON *out = compatible ? cJSON_CreateObject() : NULL;
    cJSON *headers = out ? cJSON_AddObjectToObject(out, "headers") : NULL;
    cJSON *query = out ? cJSON_AddObjectToObject(out, "query") : NULL;
    if (!headers || !query ||
        !copy_probe_options(headers, toml_get(provider, "http_headers"), 1, 0) ||
        !copy_probe_options(headers, toml_get(provider, "env_http_headers"), 1, 1) ||
        !copy_probe_options(query, toml_get(provider, "query_params"), 0, 0)) {
        erase_probe_options(out);
        out = NULL;
    }
    toml_free(parsed); explicit_bzero(data, strlen(data)); free(data);
    return out;
}

static int result_error(cJSON **result, int code, const char *message)
{
    *result = cJSON_CreateObject(); cJSON_AddStringToObject(*result, "error", message); return code;
}
int settings_save_model(const cJSON *req, cJSON **result)
{
    model_settings m; settings_model_copy(&m);
    const char *model = str(req, "model"), *url = str(req, "baseUrl"), *key = str(req, "apiKey");
    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(req, "revision");
    int code = 0;
    if (!cJSON_IsNumber(rev) || rev->valuedouble != m.revision)
        code = result_error(result, 409, "配置已更新，请重新读取后保存");
    else if (!safe_text(model, sizeof(m.model), 0) || !valid_url(url))
        code = result_error(result, 400, "请填写有效的模型名称和 HTTP/HTTPS API 基础地址，不含密钥、查询参数或片段");
    else if (*key && !safe_text(key, sizeof(m.key), 0))
        code = result_error(result, 400, "API 密钥无效或过长");
    else if (!cJSON_IsTrue(cJSON_GetObjectItem(req, "keyless")) && !*key &&
             (!m.key[0] || strcmp(url, m.base_url)))
        code = result_error(result, 400, "请填写 API 密钥；更换服务地址时须重新填写");
    if (code) { explicit_bzero(&m, sizeof(m)); return code; }
    copy(m.model, sizeof(m.model), model); copy(m.base_url, sizeof(m.base_url), url);
    if (*key) copy(m.key, sizeof(m.key), key);
    m.keyless = cJSON_IsTrue(cJSON_GetObjectItem(req, "keyless"));
    if (m.keyless) explicit_bzero(m.key, sizeof(m.key));
    m.override = m.configured = 1; m.invalid = 0; m.revision++;
    copy(m.provider, sizeof(m.provider), "gateway_ui");
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "model", m.model); cJSON_AddStringToObject(j, "baseUrl", m.base_url);
    cJSON_AddStringToObject(j, "apiKey", m.key); cJSON_AddBoolToObject(j, "keyless", m.keyless);
    cJSON_AddNumberToObject(j, "revision", m.revision);
    char *json = cJSON_PrintUnformatted(j);
    cJSON *secret = cJSON_GetObjectItem(j, "apiKey");
    if (cJSON_IsString(secret)) explicit_bzero(secret->valuestring, strlen(secret->valuestring));
    cJSON_Delete(j);
    int new_visible = 0;
    enum gw_save_result saved = gw_save_private(config_path, json, &new_visible);
    if (json) { explicit_bzero(json, strlen(json)); free(json); }
    if (new_visible) {
        pthread_mutex_lock(&lock); current = m; pthread_mutex_unlock(&lock);
    }
    if (saved == GW_SAVED) *result = settings_snapshot();
    else code = result_error(result, 507, saved == GW_SAVE_RESTORED ? "模型配置未能持久化，已恢复保存前的配置"
        : saved == GW_SAVE_UNCERTAIN ? "模型配置持久化结果不确定，请检查设备存储并重新读取"
        : "配置写入失败，请检查设备存储空间和权限");
    explicit_bzero(&m, sizeof(m)); return code;
}
