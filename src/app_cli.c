/* gw-agent --app register|update|list (docs/95 §4): the transient CLI Codex uses to register a program it
 * deployed. It talks to the local daemon over loopback with the inherited GW_TOKEN, never printing it. */
#include "apps.h"
#include <curl/curl.h>

typedef struct { char data[256 * 1024]; size_t used; } app_response;
static size_t collect(void *data, size_t size, size_t count, void *arg)
{
    app_response *r = arg;
    if (size && count > SIZE_MAX / size) return 0;
    size_t n = size * count;
    if (n >= sizeof(r->data) - r->used) return 0;
    memcpy(r->data + r->used, data, n);
    r->used += n;
    r->data[r->used] = 0;
    return n;
}
static int usage(void)
{
    fputs("usage: gw-agent --app register --name <name> --dir <directory> --service <unit> [--service <unit>]\n"
          "                    [--port <port>] [--entry </path>] [--data <subdir>] [--extra <file>]\n"
          "                    [--description <text>] [--thread <conversation id>]\n"
          "       gw-agent --app update <app id> [the same options; given lists replace the old ones]\n"
          "       gw-agent --app list\n", stderr);
    return 2;
}
static int send_request(cJSON *body)
{
    const char *base = getenv("GW_AGENT_URL"), *token = getenv("GW_TOKEN");
    if (!base) base = "http://127.0.0.1:8080";
    const char prefix[] = "http://127.0.0.1:";
    char *end = NULL;
    if (strncmp(base, prefix, sizeof(prefix) - 1)) { fputs("GW_AGENT_URL must be the local gateway (http://127.0.0.1:<port>).\n", stderr); return 2; }
    errno = 0;
    long port = strtol(base + sizeof(prefix) - 1, &end, 10);
    if (errno || !end || *end || port < 1 || port > 65535) return 2;
    if (token && (strlen(token) >= 96 || strpbrk(token, "\r\n"))) return 2;
    char url[128], auth[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%ld/api/apps", port);
    char *json = cJSON_PrintUnformatted(body);
    CURL *curl = json ? curl_easy_init() : NULL;
    if (!curl) { free(json); return 1; }
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "X-GW-Setup: 1");
    if (token && *token) {
        snprintf(auth, sizeof(auth), "X-GW-Token: %s", token);
        headers = curl_slist_append(headers, auth);
        explicit_bzero(auth, sizeof(auth));
    }
    app_response *r = calloc(1, sizeof(*r));
    if (!r) { curl_slist_free_all(headers); curl_easy_cleanup(curl); free(json); return 1; }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, r);
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(json);
    int result = 1;
    cJSON *reply = r->used ? gw_json_parse(r->data, r->used) : NULL;
    if (rc != CURLE_OK) fprintf(stderr, "Gateway apps request failed (transport=%d).\n", (int)rc);
    else if (status != 200) {
        const cJSON *e = cJSON_GetObjectItemCaseSensitive(reply, "error"), *id = cJSON_GetObjectItemCaseSensitive(reply, "id");
        fprintf(stderr, "Gateway apps request refused (HTTP %ld): %s\n", status, cJSON_IsString(e) ? e->valuestring : "unknown error");
        if (cJSON_IsString(id)) fprintf(stderr, "Existing app id: %s (use --app update %s)\n", id->valuestring, id->valuestring);
    } else if (reply) {
        char *out = cJSON_Print(reply);
        if (out) { puts(out); free(out); result = 0; }
    }
    cJSON_Delete(reply);
    free(r);
    return result;
}
static int add_list(cJSON *body, const char *key, const char *value)
{
    cJSON *list = cJSON_GetObjectItemCaseSensitive(body, key);
    if (!list) list = cJSON_AddArrayToObject(body, key);
    if (cJSON_GetArraySize(list) >= 8) return -1;
    cJSON_AddItemToArray(list, cJSON_CreateString(value));
    return 0;
}
int app_cli(int argc, char **argv)
{
    if (argc < 1) return usage();
    cJSON *body = cJSON_CreateObject();
    int i = 1, rc;
    if (!strcmp(argv[0], "list")) {
        if (argc != 1) { cJSON_Delete(body); return usage(); }
        cJSON_AddStringToObject(body, "action", "list");
    } else if (!strcmp(argv[0], "register")) {
        cJSON_AddStringToObject(body, "action", "register");
        cJSON_AddStringToObject(body, "source", "cli");
    } else if (!strcmp(argv[0], "update") && argc >= 2 && strlen(argv[1]) == 32) {
        cJSON_AddStringToObject(body, "action", "update");
        cJSON_AddStringToObject(body, "id", argv[1]);
        i = 2;
    } else { cJSON_Delete(body); return usage(); }
    for (; i < argc; i += 2) {
        const char *flag = argv[i], *value = i + 1 < argc ? argv[i + 1] : NULL;
        if (!value) { cJSON_Delete(body); return usage(); }
        const char *text = !strcmp(flag, "--name") ? "name" : !strcmp(flag, "--dir") ? "dir" : !strcmp(flag, "--entry") ? "entry" :
                           !strcmp(flag, "--description") ? "description" : !strcmp(flag, "--thread") ? "thread" : NULL;
        const char *list = !strcmp(flag, "--service") ? "units" : !strcmp(flag, "--data") ? "data" : !strcmp(flag, "--extra") ? "extraFiles" : NULL;
        if (text) {
            cJSON_DeleteItemFromObjectCaseSensitive(body, text);
            cJSON_AddStringToObject(body, text, value);
        } else if (list) {
            if (add_list(body, list, value)) { cJSON_Delete(body); return usage(); }
        } else if (!strcmp(flag, "--port")) {
            char *end = NULL;
            long port = strtol(value, &end, 10);
            if (!*value || *end || port < 0 || port > 65535) { cJSON_Delete(body); return usage(); }
            cJSON_DeleteItemFromObjectCaseSensitive(body, "port");
            if (port) cJSON_AddNumberToObject(body, "port", (double)port);
            else cJSON_AddNullToObject(body, "port");
        } else { cJSON_Delete(body); return usage(); }
    }
    rc = send_request(body);
    cJSON_Delete(body);
    return rc;
}
