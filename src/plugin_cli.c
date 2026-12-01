/* Developer mode of the same gateway executable. Compilers are transient tools;
 * no interpreter, compiler or helper process is needed by running plugins. */
#include "plugin_files.h"
#include "plugin_vm.h"
#include "plugins.h"
#include <curl/curl.h>
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
typedef struct {
    char *data;
    size_t size;
    int overflow;
} response;
static size_t collect(char *data, size_t size, size_t count, void *context)
{
    response *r = context;
    size_t n = size * count;
    if (n > PLUGIN_RESPONSE_MAX - r->size) {
        r->overflow = 1;
        return 0;
    }
    char *next = realloc(r->data, r->size + n + 1);
    if (!next)
        return 0;
    r->data = next;
    memcpy(r->data + r->size, data, n);
    r->size += n;
    r->data[r->size] = 0;
    return n;
}
static int remote_result(cJSON *body, int quiet, cJSON **result_body, int mcp)
{
    const char *url = getenv("GW_PLUGIN_URL"), *token = getenv("GW_TOKEN");
    if (!url)
        url = "http://127.0.0.1:8080/api/plugins";
    char mcp_url[2048];
    if(mcp){size_t n=strlen(url);if(n>sizeof(mcp_url)-6)return 1;snprintf(mcp_url,sizeof(mcp_url),"%.*s/mcp",(int)(n&&url[n-1]=='/'?n-1:n),url);url=mcp_url;}
    CURL *curl = curl_easy_init();
    if (!curl)
        return 1;
    char *json = cJSON_PrintUnformatted(body);
    response r = {0};
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "X-GW-Setup: 1");
    char auth[256];
    if (token && *token && strlen(token) < 96) {
        snprintf(auth, sizeof(auth), "X-GW-Token: %s", token);
        headers = curl_slist_append(headers, auth);
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 35L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &r);
    CURLcode result = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (r.data && !r.overflow) {
        if (result_body)
            *result_body = gw_json_parse(r.data, r.size);
        if (!quiet)
            puts(r.data);
    }
    else
        fprintf(stderr, "Gateway request failed (%d)\n", (int)result);
    free(r.data);
    free(json);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return result != CURLE_OK || code < 200 || code >= 300;
}
static int request_result(cJSON *body,int quiet,cJSON **result_body)
{return remote_result(body,quiet,result_body,0);}
static int request(cJSON *body) { return request_result(body, 0, NULL); }

/* The same bound, publication-only MCP contract through the bundled CLI.
 * Browser review/execute actions are deliberately unavailable here too. */
static int cards_request(const char *json)
{
    cJSON *args=gw_json_parse(json,strlen(json));if(!cJSON_IsObject(args)){cJSON_Delete(args);return 2;}
    cJSON *body=cJSON_CreateObject(),*params=cJSON_CreateObject(),*reply=NULL;
    cJSON_AddStringToObject(body,"jsonrpc","2.0");cJSON_AddNumberToObject(body,"id",1);cJSON_AddStringToObject(body,"method","tools/call");
    cJSON_AddStringToObject(params,"name","gateway_cards");cJSON_AddItemToObject(params,"arguments",args);cJSON_AddItemToObject(body,"params",params);
    int code=remote_result(body,1,&reply,1);cJSON_Delete(body);
    const cJSON *result=cJSON_GetObjectItemCaseSensitive(reply,"result"),*entry=cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(result,"content"),0),*value=cJSON_GetObjectItemCaseSensitive(entry,"text");
    if(cJSON_IsString(value))puts(value->valuestring);
    else if(reply){char *text=cJSON_PrintUnformatted(reply);if(text){puts(text);free(text);}}
    if(!cJSON_IsString(value)||cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(result,"isError")))code=1;
    cJSON_Delete(reply);return code;
}

/* CLI work stays outside the storage thread. The authenticated gateway owns
 * durable progress; a managed build never silently drops its status update. */
static int progress(const char *directory, const char *stage, const char *operation, int success,
                    cJSON **reply)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "action", "task.operation");
    cJSON_AddStringToObject(body, "directory", directory);
    cJSON_AddStringToObject(body, "stage", stage);
    cJSON_AddStringToObject(body, "operation", operation ? operation : "");
    cJSON_AddBoolToObject(body, "success", success);
    int code = request_result(body, 1, reply);
    cJSON_Delete(body);
    return code;
}
static int managed_directory(const char *directory)
{
    char base[PATH_MAX], workspaces[PATH_MAX];
    const char *root = getenv("GW_PLUGIN_HOME");
    if (!root) root = "/usr/local/gw-agent/plugins";
    if (snprintf(workspaces, sizeof(workspaces), "%s/workspaces", root) >= (int)sizeof(workspaces) ||
        !realpath(workspaces, base)) return 0;
    return !strncmp(directory, base, strlen(base)) && directory[strlen(base)] == '/';
}
static int build(const char *directory)
{
    char resolved[PATH_MAX];
    if (!realpath(directory, resolved)) {
        perror("plugin directory");
        return 1;
    }
    char report_path[PATH_MAX + 32];
    snprintf(report_path, sizeof(report_path), "%s/build.json", resolved);
    if (unlink(report_path) && errno != ENOENT) return 1;
    snprintf(report_path, sizeof(report_path), "%s/test-report.json", resolved);
    if (unlink(report_path) && errno != ENOENT) return 1;
    const char *sdk = getenv("GW_PLUGIN_SDK");
    if (!sdk)
        sdk = "/usr/local/gw-agent/plugin-sdk";
    const char *compiler = getenv("GW_PLUGIN_CC");
    if (!compiler)
        compiler = "/usr/bin/clang";
    char include[PATH_MAX + 3], linker[PATH_MAX + 20];
    snprintf(include, sizeof(include), "-I%s", sdk);
    const char *ld = getenv("GW_PLUGIN_LD");
    if (!ld)
        ld = "/usr/bin/wasm-ld-10";
    snprintf(linker, sizeof(linker), "-fuse-ld=%s", ld);
    char *argv[64] = {(char *)compiler,
                      "--target=wasm32",
                      linker,
                      "-nostdlib",
                      "-ffreestanding",
                      "-fno-builtin",
                      "-O2",
                      "-Wall",
                      "-Wextra",
                      include,
                      "-I.",
                      "-Wl,--no-entry",
                      "-Wl,--allow-undefined",
                      "-Wl,--initial-memory=131072",
                      "-Wl,--max-memory=524288",
                      "-Wl,-z,stack-size=32768"};
    unsigned count = 16, first = count;
    DIR *dir = opendir(resolved);
    if (!dir)
        return 1;
    struct dirent *ent;
    while ((ent = readdir(dir))) {
        size_t n = strlen(ent->d_name);
        if (n < 3 || strcmp(ent->d_name + n - 2, ".c"))
            continue;
        if (count >= 46 || ent->d_name[0] == '-' ||
            strspn(ent->d_name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != n) {
            closedir(dir);
            return 1;
        }
        argv[count++] = strdup(ent->d_name);
    }
    closedir(dir);
    if (count == first) {
        fprintf(stderr, "No C source in plugin directory\n");
        return 1;
    }
    unsigned last = count;
    argv[count++] = "-o";
    argv[count++] = "module.wasm.new";
    argv[count] = NULL;
    char *output = NULL;
    int status = pf_run(argv, resolved, &output, 128u * 1024u, 60000, 1);
    for (unsigned i = first; i < last; i++)
        free(argv[i]);
    if (output && *output)
        fputs(output, stderr);
    free(output);
    if (status) {
        fprintf(stderr, "Plugin compilation failed\n");
        return 1;
    }
    char temp[PATH_MAX + 64], path[PATH_MAX + 64], message[192];
    snprintf(temp, sizeof(temp), "%s/module.wasm.new", resolved);
    snprintf(path, sizeof(path), "%s/module.wasm", resolved);
    size_t size;
    unsigned char *bytes = pf_read(temp, PLUGIN_MODULE_MAX, &size);
    if (!bytes)
        return 1;
    if (plugin_vm_init()) {
        free(bytes);
        return 1;
    }
    plugin_vm *vm = plugin_vm_load(bytes, size, NULL, NULL, message, sizeof(message));
    if (!vm) {
        fprintf(stderr, "Module validation failed: %s\n", message);
        free(bytes);
        plugin_vm_shutdown();
        unlink(temp);
        return 1;
    }
    plugin_vm_free(vm);
    plugin_vm_shutdown();
    char hash[65];
    pf_hash(bytes, size, hash);
    free(bytes);
    if (rename(temp, path)) {
        perror("commit module");
        return 1;
    }
    cJSON *report = cJSON_CreateObject();
    cJSON_AddBoolToObject(report, "compiled", 1);
    cJSON_AddBoolToObject(report, "moduleValidated", 1);
    cJSON_AddBoolToObject(report, "deviceVerified", 0);
    cJSON_AddStringToObject(report, "moduleHash", hash);
    cJSON_AddNumberToObject(report, "moduleBytes", (double)size);
    snprintf(path, sizeof(path), "%s/build.json", resolved);
    int failed = pf_save(path, report);
    char *text = cJSON_PrintUnformatted(report);
    puts(text);
    free(text);
    cJSON_Delete(report);
    return failed ? 1 : 0;
}
static int develop(const char *directory, int testing)
{
    char resolved[PATH_MAX], operation[33] = "";
    if (!realpath(directory, resolved)) return 1;
    int managed = managed_directory(resolved);
    const char *stage = testing ? "test" : "build";
    cJSON *reply = NULL;
    if (managed) {
        int failed = progress(resolved, stage, NULL, 0, &reply);
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(reply, "operation");
        if (failed || !cJSON_IsString(id) || strlen(id->valuestring) != 32) {
            cJSON_Delete(reply);
            fprintf(stderr, "Cannot record task progress; check gateway availability or active operation\n");
            return 1;
        }
        snprintf(operation, sizeof(operation), "%s", id->valuestring);
        cJSON_Delete(reply); reply = NULL;
    }
    int code = testing ? plugins_test(resolved) : build(resolved);
    if (managed) {
        int failed = progress(resolved, stage, operation, !code, &reply);
        cJSON_Delete(reply);
        if (failed) {
            fprintf(stderr, "Task completion could not be recorded; inspect task before continuing\n");
            return 1;
        }
    }
    return code;
}
int plugins_cli(int argc, char **argv)
{
    if (argc < 1)
        return 2;
    if(!strcmp(argv[0],"cards")&&argc==2)return cards_request(argv[1]);
    if (!strcmp(argv[0], "build") && argc == 2)
        return develop(argv[1], 0);
    if (!strcmp(argv[0], "test") && argc == 2)
        return develop(argv[1], 1);
    /* Installation worker uses a separate VM process, never the live VM pool. */
    if (!strcmp(argv[0], "verify-test") && argc == 2)
        return plugins_test(argv[1]);
    if (!strcmp(argv[0], "pack") && argc == 3) {
        char source[PATH_MAX], target[PATH_MAX];
        if (!realpath(argv[1], source))
            return 2;
        if (!realpath(argv[2], target)) {
            char parent[PATH_MAX], base[256];
            if (argv[2][0] != '/' || strlen(argv[2]) >= sizeof(parent))
                return 2;
            strcpy(parent, argv[2]);
            char *slash = strrchr(parent, '/');
            if (!slash || strlen(slash + 1) >= sizeof(base))
                return 2;
            strcpy(base, slash + 1);
            *slash = 0;
            if (!*base || !strcmp(base, ".") || !strcmp(base, "..") ||
                !realpath(*parent ? parent : "/", target))
                return 2;
            if (strlen(target) + strlen(base) + 2 >= sizeof(target))
                return 2;
            strcat(target, "/");
            strcat(target, base);
        }
        if (!strncmp(target, source, strlen(source)) && target[strlen(source)] == '/')
            return 2;
        return pf_pack(source, target) ? 1 : 0;
    }
    cJSON *body = NULL;
    if (!strcmp(argv[0], "request") && argc == 2)
        body = gw_json_parse(argv[1], strlen(argv[1]));
    else if (!strcmp(argv[0], "list") && argc == 1) {
        body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "action", "list");
    } else if (!strcmp(argv[0], "task") && argc == 2) {
        body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "action", "task.get");
        cJSON_AddStringToObject(body, "id", argv[1]);
    } else if (!strcmp(argv[0], "task-create") && argc == 2) {
        char id[33];
        if (pf_id(id))
            return 1;
        body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "action", "task.create");
        cJSON_AddStringToObject(body, "goal", argv[1]);
        cJSON_AddStringToObject(body, "requestId", id);
    } else if (!strcmp(argv[0], "install") && argc == 2) {
        char path[PATH_MAX];
        if (!realpath(argv[1], path))
            return 2;
        body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "action", "install");
        cJSON_AddStringToObject(body, "directory", path);
    }
    /* history18: the model reads the summary list unless it asks for view=full or one protocol. */
    if (cJSON_IsObject(body) && cJSON_GetStringValue(cJSON_GetObjectItem(body, "action")) && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(body, "action")), "list") && !cJSON_GetObjectItem(body, "view"))
        cJSON_AddStringToObject(body, "view", "summary");
    if (!cJSON_IsObject(body)) {
        cJSON_Delete(body);
        fprintf(stderr, "usage: gw-agent --plugin list|task ID|task-create GOAL|request JSON|cards JSON|build "
                        "DIR|test DIR|install DIR|pack DIR ARCHIVE\n");
        return 2;
    }
    int code = request(body);
    cJSON_Delete(body);
    return code;
}
