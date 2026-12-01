#include "permissions.h"
#include <fcntl.h>
#include <sys/stat.h>

typedef struct {
    unsigned revision;
    int configured, invalid, network;
    char sandbox[24], approval[16];
} permission_settings;
static permission_settings current;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char path[600];

static const char *str(const cJSON *j, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static permission_settings snapshot(void)
{
    pthread_mutex_lock(&lock); permission_settings s = current; pthread_mutex_unlock(&lock);
    return s;
}
unsigned permissions_revision(void) { return snapshot().revision; }
static int parse(const cJSON *j, permission_settings *s)
{
    const char *sandbox = str(j, "sandbox"), *approval = str(j, "approvalPolicy");
    const cJSON *network = cJSON_GetObjectItemCaseSensitive(j, "networkAccess");
    const cJSON *revision = cJSON_GetObjectItemCaseSensitive(j, "revision");
    if (!cJSON_IsObject(j) || !cJSON_IsBool(network) || !cJSON_IsNumber(revision) ||
        revision->valuedouble < 0 || revision->valuedouble > 2147483646 ||
        (unsigned)revision->valuedouble != revision->valuedouble ||
        (strcmp(sandbox, "read-only") && strcmp(sandbox, "workspace-write") && strcmp(sandbox, "danger-full-access")) ||
        (strcmp(approval, "on-request") && strcmp(approval, "never"))) return -1;
    int net = cJSON_IsTrue(network);
    if ((!strcmp(sandbox, "read-only") && net) ||
        (!strcmp(sandbox, "danger-full-access") && (!net || strcmp(approval, "never")))) return -1;
    *s = (permission_settings){.configured=1, .network=net, .revision=(unsigned)revision->valuedouble};
    snprintf(s->sandbox, sizeof(s->sandbox), "%s", sandbox);
    snprintf(s->approval, sizeof(s->approval), "%s", approval);
    return 0;
}
void permissions_init(void)
{
    permission_settings s = {0};
    const char *override = getenv("GW_PERMISSIONS_PATH"), *settings = getenv("GW_SETTINGS_PATH");
    int n = override ? snprintf(path, sizeof(path), "%s", override) : settings ?
        snprintf(path, sizeof(path), "%s.permissions", settings) :
        snprintf(path, sizeof(path), "/usr/local/gw-agent/permissions.json");
    if (n < 0 || (size_t)n >= sizeof(path)) { path[0] = 0; s.invalid = 1; }
    else {
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) s.invalid = errno != ENOENT;
        else {
            struct stat st; char data[2049]; size_t used = 0;
            s.invalid = 1;
            if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 2048) {
                while (used < (size_t)st.st_size) {
                    ssize_t got = read(fd, data + used, (size_t)st.st_size - used);
                    if (got < 0 && errno == EINTR) continue;
                    if (got <= 0) break;
                    used += (size_t)got;
                }
                if (used == (size_t)st.st_size) {
                    data[used] = 0; cJSON *j = gw_json_parse(data, used);
                    if (parse(j, &s)) s.invalid = 1;
                    cJSON_Delete(j);
                }
            }
            close(fd);
        }
    }
    pthread_mutex_lock(&lock); current = s; pthread_mutex_unlock(&lock);
}
cJSON *permissions_snapshot(void)
{
    permission_settings s = snapshot(); cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "configured", s.configured);
    cJSON_AddBoolToObject(j, "invalid", s.invalid);
    cJSON_AddNumberToObject(j, "revision", s.revision);
    cJSON_AddStringToObject(j, "sandbox", s.sandbox);
    cJSON_AddStringToObject(j, "approvalPolicy", s.approval);
    cJSON_AddBoolToObject(j, "networkAccess", s.network);
    return j;
}
static int error(cJSON **result, int status, const char *message)
{
    *result = cJSON_CreateObject(); cJSON_AddStringToObject(*result, "error", message); return status;
}
int permissions_save(const cJSON *request, cJSON **result)
{
    permission_settings s, old = snapshot();
    if (parse(request, &s)) return error(result, 400, "权限参数无效，请重新选择访问范围和审批方式");
    if (s.revision != old.revision) return error(result, 409, "权限配置已更新，请重新读取后保存");
    if (!strcmp(s.sandbox, "danger-full-access") && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(request, "confirmFullAccess")))
        return error(result, 400, "请确认完全访问允许 Codex 修改设备文件、执行命令和访问网络");
    s.revision++;
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "sandbox", s.sandbox); cJSON_AddStringToObject(j, "approvalPolicy", s.approval);
    cJSON_AddBoolToObject(j, "networkAccess", s.network); cJSON_AddNumberToObject(j, "revision", s.revision);
    char *json = cJSON_PrintUnformatted(j); cJSON_Delete(j);
    int new_visible;
    enum gw_save_result saved = gw_save_private(path, json, &new_visible);
    free(json);
    if (saved == GW_SAVE_UNCERTAIN) {
        pthread_mutex_lock(&lock); current.invalid = 1; pthread_mutex_unlock(&lock);
        return error(result, 507, "权限配置持久化结果不确定，已暂停新任务，请检查存储并重新保存权限");
    }
    if (saved != GW_SAVED)
        return error(result, 507, saved == GW_SAVE_RESTORED ? "权限配置未能持久化，已恢复保存前的权限"
                     : "权限配置写入失败，请检查设备存储空间和权限");
    pthread_mutex_lock(&lock); current = s; pthread_mutex_unlock(&lock);
    *result = permissions_snapshot(); return 0;
}
static void thread_policy(cJSON *params, const char *sandbox, int network)
{
    cJSON_AddStringToObject(params, "sandbox", sandbox);
    cJSON *config = cJSON_GetObjectItemCaseSensitive(params, "config");
    if (!config) config = cJSON_AddObjectToObject(params, "config");
    /* Explicit settings must not retain wider native writable roots. */
    cJSON_AddBoolToObject(config, "sandbox_workspace_write.network_access", network);
    cJSON_AddItemToObject(config, "sandbox_workspace_write.writable_roots", cJSON_CreateArray());
    cJSON_AddBoolToObject(config, "sandbox_workspace_write.exclude_tmpdir_env_var", 0);
    cJSON_AddBoolToObject(config, "sandbox_workspace_write.exclude_slash_tmp", 0);
}
int permissions_apply(cJSON *params, int turn, unsigned child_revision)
{
    permission_settings s = snapshot();
    if (s.invalid) return -1;
    if (s.revision != child_revision) return -2;
    if (!s.configured) return 0;
    cJSON_AddStringToObject(params, "approvalPolicy", s.approval);
    cJSON_AddStringToObject(params, "approvalsReviewer", "user");
    if (!turn) thread_policy(params, s.sandbox, s.network);
    else {
        cJSON *policy = cJSON_CreateObject();
        const char *type = !strcmp(s.sandbox, "read-only") ? "readOnly" : !strcmp(s.sandbox, "workspace-write") ? "workspaceWrite" : "dangerFullAccess";
        cJSON_AddStringToObject(policy, "type", type);
        if (strcmp(type, "dangerFullAccess")) cJSON_AddBoolToObject(policy, "networkAccess", s.network);
        if (!strcmp(type, "workspaceWrite")) {
            cJSON_AddItemToObject(policy, "writableRoots", cJSON_CreateArray());
            cJSON_AddBoolToObject(policy, "excludeTmpdirEnvVar", 0);
            cJSON_AddBoolToObject(policy, "excludeSlashTmp", 0);
        }
        cJSON_AddItemToObject(params, "sandboxPolicy", policy);
    }
    return 0;
}
void permissions_resume(cJSON *resume, const cJSON *turn)
{
    const cJSON *policy = cJSON_GetObjectItemCaseSensitive(turn, "sandboxPolicy");
    if (!policy) return;
    cJSON_AddStringToObject(resume, "approvalPolicy", str(turn, "approvalPolicy"));
    cJSON_AddStringToObject(resume, "approvalsReviewer", "user");
    const char *type = str(policy, "type");
    thread_policy(resume, !strcmp(type, "readOnly") ? "read-only" : !strcmp(type, "workspaceWrite") ? "workspace-write" : "danger-full-access",
                  cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(policy, "networkAccess")));
}
