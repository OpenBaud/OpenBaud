#include "api_keys.h"
#include <fcntl.h>
#include <limits.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <sys/stat.h>

#define KEY_LIMIT 128
#define NAME_BYTES 96
#define TOKEN_LEN (4 + 2 * GW_SECURITY_ID_LEN)

static char path[PATH_MAX];
static cJSON *registry; /* immutable until replaced by the single storage owner */
static pthread_mutex_t guard = PTHREAD_MUTEX_INITIALIZER;

static const char *str_field(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}

static int valid_name(const char *s)
{
    size_t n = strlen(s);
    if (!n || n > NAME_BYTES || s[0] == ' ' || s[n-1] == ' ') return 0;
    for (; *s; ++s) if ((unsigned char)*s < 32 || *s == 127) return 0;
    return 1;
}

static int token_digest(const char *token, size_t length, char out[65])
{
    static const char digits[] = "0123456789abcdef";
    unsigned char bytes[32];
    unsigned n = 0;
    if (!EVP_Digest(token, length, bytes, &n, EVP_sha256(), NULL) || n != 32) return -1;
    for (unsigned i = 0; i < n; ++i) {
        out[i*2] = digits[bytes[i] >> 4];
        out[i*2+1] = digits[bytes[i] & 15];
    }
    out[64] = 0;
    return 0;
}

static void replace_registry(cJSON *next)
{
    pthread_mutex_lock(&guard);
    cJSON *old = registry;
    registry = next;
    pthread_mutex_unlock(&guard);
    cJSON_Delete(old);
}

static cJSON *load_registry(int fd)
{
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (st.st_mode & 077) ||
        st.st_size < 2 || st.st_size > 65536) return NULL;
    size_t size = (size_t)st.st_size, used = 0;
    char *data = malloc(size);
    if (!data) return NULL;
    while (used < size) {
        ssize_t n = read(fd, data + used, size - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
    }
    cJSON *items = used == size ? gw_json_parse(data, size) : NULL;
    free(data);
    if (cJSON_IsArray(items) && cJSON_GetArraySize(items) <= KEY_LIMIT) {
        const cJSON *row;
        cJSON_ArrayForEach(row, items) {
            const char *hash = str_field(row, "digest");
            if (strlen(hash) != 64 || strspn(hash, "0123456789abcdef") != 64 ||
                !gw_valid_security_id(str_field(row, "id")) || !valid_name(str_field(row, "name")) ||
                !cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(row, "createdAt"))) goto invalid;
        }
        return items;
    }
invalid:
    cJSON_Delete(items);
    return NULL;
}

void api_keys_init(void)
{
    const char *auth = gw_auth_path(), *slash = strrchr(auth, '/');
    size_t prefix = slash ? (size_t)(slash - auth + 1) : 0;
    static const char file[] = "third-party-keys.json";
    cJSON *items = NULL;
    if (prefix + sizeof(file) <= sizeof(path)) {
        memcpy(path, auth, prefix);
        memcpy(path + prefix, file, sizeof(file));
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0) { items = load_registry(fd); close(fd); }
        else if (errno == ENOENT) items = cJSON_CreateArray();
    }
    if (!items) gw_log("第三方 API 凭据文件无法读取");
    replace_registry(items);
}

int api_key_matches(const char *token, size_t length)
{
    char digest[65];
    if (length != TOKEN_LEN || memcmp(token, "obk_", 4) || token_digest(token, length, digest)) return 0;
    int found = 0;
    pthread_mutex_lock(&guard);
    const cJSON *row;
    cJSON_ArrayForEach(row, registry) found |= !CRYPTO_memcmp(digest, str_field(row, "digest"), 64);
    pthread_mutex_unlock(&guard);
    return found;
}

static int fail(cJSON **out, int code, const char *message)
{
    cJSON_Delete(*out);
    *out = cJSON_CreateObject();
    if (*out) cJSON_AddStringToObject(*out, "error", message);
    return code;
}

static cJSON *metadata(const char *id, const char *name, double created)
{
    cJSON *row = cJSON_CreateObject();
    if (row && cJSON_AddStringToObject(row,"id",id) && cJSON_AddStringToObject(row,"name",name) &&
        cJSON_AddNumberToObject(row,"createdAt",created)) return row;
    cJSON_Delete(row);
    return NULL;
}

static int create_key(cJSON *items, const cJSON *req, cJSON *out)
{
    const char *name = str_field(req, "name");
    if (!valid_name(name)) return 400;
    const cJSON *existing;
    cJSON_ArrayForEach(existing, items) if (!strcmp(name,str_field(existing,"name"))) return 409;
    if (cJSON_GetArraySize(items) >= KEY_LIMIT) return 429;
    char token[TOKEN_LEN+1] = "obk_", id[GW_SECURITY_ID_LEN+1], digest[65];
    int rc = 503;
    if (gw_random_id(id) || gw_random_id(token+4) || gw_random_id(token+4+GW_SECURITY_ID_LEN) ||
        token_digest(token,TOKEN_LEN,digest)) goto done;
    double now = (double)gw_wall_ms();
    cJSON *row = metadata(id,name,now);
    if (!row || !cJSON_AddStringToObject(row,"digest",digest) || !cJSON_AddItemToArray(items,row)) {
        cJSON_Delete(row); goto done;
    }
    if (cJSON_AddStringToObject(out,"id",id) && cJSON_AddStringToObject(out,"token",token)) rc = 0;
done:
    explicit_bzero(token,sizeof(token));
    return rc;
}

int api_keys_action(const char *action, const cJSON *request, cJSON **out)
{
    *out = cJSON_CreateObject();
    if (!*out || !registry) return fail(out,503,"第三方凭据存储不可用");
    if (!strcmp(action,"list")) {
        cJSON *items = cJSON_AddArrayToObject(*out,"items");
        if (!items) return fail(out,503,"第三方凭据存储不可用");
        const cJSON *row;
        cJSON_ArrayForEach(row,registry) {
            cJSON *info = metadata(str_field(row,"id"),str_field(row,"name"),
                                   cJSON_GetObjectItemCaseSensitive(row,"createdAt")->valuedouble);
            if (!info || !cJSON_AddItemToArray(items,info)) {
                cJSON_Delete(info); return fail(out,503,"第三方凭据存储不可用");
            }
        }
        return 0;
    }
    if (!cJSON_IsObject(request)) return fail(out,400,"请求参数无效");
    cJSON *next = cJSON_Duplicate(registry,1);
    if (!next) return fail(out,503,"第三方凭据存储不可用");
    int rc = 0;
    if (!strcmp(action,"create")) {
        rc = create_key(next,request,*out);
    } else if (!strcmp(action,"revoke")) {
        const char *id = str_field(request,"id");
        if (!gw_valid_security_id(id)) rc = 400;
        else {
            cJSON *row;
            cJSON_ArrayForEach(row,next) if (!strcmp(str_field(row,"id"),id)) break;
            if (!row) rc = 404;
            else cJSON_Delete(cJSON_DetachItemViaPointer(next,row));
        }
    } else rc = 400;
    if (!rc) {
        char *text = cJSON_PrintUnformatted(next);
        int visible = 0;
        enum gw_save_result saved = text ? gw_save_private(path,text,&visible) : GW_SAVE_FAILED;
        free(text);
        if (saved == GW_SAVED) { replace_registry(next); return 0; }
        if (saved == GW_SAVE_UNCERTAIN) replace_registry(NULL);
        rc = 503;
    }
    cJSON_Delete(next);
    return fail(out,rc,rc == 400 ? "第三方凭据参数无效" : rc == 404 ? "凭据不存在或已撤销" :
                        rc == 409 ? "该系统名称已有凭据" : rc == 429 ? "第三方凭据数量已达上限" : "第三方凭据存储不可用");
}
