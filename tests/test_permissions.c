#include "permissions.h"
#include <assert.h>
#include <fcntl.h>
#include <sys/stat.h>

int main(void)
{
    char dir[] = "/tmp/gw-permissions-XXXXXX", path[256]; assert(mkdtemp(dir));
    snprintf(path, sizeof(path), "%s/permissions.json", dir); setenv("GW_PERMISSIONS_PATH", path, 1);
    permissions_init(); cJSON *p = cJSON_CreateObject(); assert(!permissions_apply(p, 1, permissions_revision()));
    assert(!cJSON_GetObjectItem(p, "sandboxPolicy")); cJSON_Delete(p);
    cJSON *r = NULL, *req = cJSON_Parse("{\"revision\":0,\"sandbox\":\"workspace-write\",\"approvalPolicy\":\"on-request\",\"networkAccess\":false}");
    assert(permissions_save(req, &r) == 0); cJSON_Delete(r);
    struct stat st; assert(!stat(path, &st) && (st.st_mode & 0777) == 0600);
    assert(permissions_save(req, &r) == 409); cJSON_Delete(r); cJSON_Delete(req);
    permissions_init();
    p = cJSON_CreateObject(); assert(permissions_apply(p, 1, 0) == -2); cJSON_Delete(p);
    p = cJSON_CreateObject(); assert(!permissions_apply(p, 1, permissions_revision()));
    cJSON *policy = cJSON_GetObjectItem(p, "sandboxPolicy");
    assert(!strcmp(cJSON_GetObjectItem(policy, "type")->valuestring, "workspaceWrite"));
    assert(cJSON_IsFalse(cJSON_GetObjectItem(policy, "networkAccess")));
    cJSON *resume = cJSON_Parse("{\"config\":{\"model_providers\":{\"historical\":{\"name\":\"Gateway\"}}}}");
    cJSON *resume_config = cJSON_GetObjectItemCaseSensitive(resume, "config");
    permissions_resume(resume, p);
    assert(!strcmp(cJSON_GetObjectItem(resume, "sandbox")->valuestring, "workspace-write"));
    assert(!strcmp(cJSON_GetObjectItem(resume, "approvalPolicy")->valuestring, "on-request"));
    assert(cJSON_GetObjectItemCaseSensitive(resume, "config") == resume_config);
    assert(cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(resume_config, "model_providers")));
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(resume_config, "sandbox_workspace_write.network_access")));
    assert(cJSON_GetArraySize(resume) == 4);  /* config, sandbox and the two approval fields */
    cJSON_Delete(p); cJSON_Delete(resume);
    req = cJSON_Parse("{\"revision\":1,\"sandbox\":\"danger-full-access\",\"approvalPolicy\":\"never\",\"networkAccess\":true}");
    assert(permissions_save(req, &r) == 400); cJSON_Delete(r);
    cJSON_AddBoolToObject(req, "confirmFullAccess", 1);
    assert(!permissions_save(req, &r)); cJSON_Delete(r); cJSON_Delete(req);
    req = cJSON_Parse("{\"revision\":2,\"sandbox\":\"read-only\",\"approvalPolicy\":\"never\",\"networkAccess\":true}");
    assert(permissions_save(req, &r) == 400); cJSON_Delete(r); cJSON_Delete(req);
    /* Damage must not silently restore native defaults, including a symlink/FIFO. */
    int fd = open(path, O_TRUNC|O_WRONLY); assert(fd >= 0); assert(write(fd, "broken", 6) == 6); close(fd);
    permissions_init(); p = cJSON_CreateObject(); assert(permissions_apply(p, 1, permissions_revision()) < 0); cJSON_Delete(p);
    assert(!unlink(path)); assert(!symlink("/dev/null", path)); permissions_init();
    p = cJSON_CreateObject(); assert(permissions_apply(p, 0, permissions_revision()) < 0); cJSON_Delete(p);
    assert(!unlink(path)); assert(!mkfifo(path, 0600)); permissions_init();
    p = cJSON_CreateObject(); assert(permissions_apply(p, 1, permissions_revision()) < 0); cJSON_Delete(p);
    req = cJSON_Parse("{\"revision\":0,\"sandbox\":\"read-only\",\"approvalPolicy\":\"never\",\"networkAccess\":false}");
    assert(!permissions_save(req, &r)); cJSON_Delete(r); cJSON_Delete(req);
    assert(!stat(path, &st) && S_ISREG(st.st_mode)); permissions_init();
    p = permissions_snapshot(); assert(!cJSON_IsTrue(cJSON_GetObjectItem(p, "invalid"))); cJSON_Delete(p);
    unlink(path); rmdir(dir);
    puts("PASS permission persistence, 0600 atomic save, conflicts, wire policy, explicit full-access confirmation and fail-closed recovery");
    return 0;
}
