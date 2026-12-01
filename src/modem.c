/* Managed mode reads the RNDIS owner's snapshot; observe mode supports legacy files. */
#include "gw.h"
#include "device.h"
#include <sys/stat.h>
#include <fcntl.h>
#include <ctype.h>
#include <math.h>

#ifndef STATUS_PATH
#define STATUS_PATH "/tmp/4g_status.json"
#endif

static const char *jstr(const cJSON *o, const char *k)
{
    const cJSON *v = o ? cJSON_GetObjectItem(o, k) : NULL;
    if (!v || !cJSON_IsString(v) || !v->valuestring) return "";
    return v->valuestring;
}

cJSON *modem_snapshot(void)
{
    cJSON *managed = rndis_snapshot();
    if (managed) return managed;
    cJSON *o = cJSON_CreateObject();
    struct stat st;
    int fd = open(STATUS_PATH, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 1 || st.st_size > 65536) {
        if (fd >= 0) close(fd);
        cJSON_AddBoolToObject(o, "available", 0);
        return o;
    }
    /* 对同一 fd 校验并读取,避免 stat/open 间被替换为 FIFO 而卡住退出。 */
    char *buf = malloc(65537);
    if (!buf) { close(fd); cJSON_AddBoolToObject(o, "available", 0); return o; }
    size_t n = 0;
    int failed = 0;
    while (n < 65536) {
        ssize_t got = read(fd, buf + n, 65536 - n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { failed = got < 0; break; }
        if ((size_t)got > 65536 - n) { failed = 1; break; }
        n += (size_t)got;
    }
    char extra;
    if (n == 65536 && read(fd, &extra, 1) != 0) failed = 1;
    close(fd);
    buf[n] = '\0';
    cJSON *raw = failed ? NULL : gw_json_parse(buf, n);
    free(buf);
    if (!cJSON_IsObject(raw)) {
        cJSON_Delete(raw);
        cJSON_AddBoolToObject(o, "available", 0);
        cJSON_AddStringToObject(o, "note", "invalid status file"); return o;
    }
    cJSON_AddBoolToObject(o, "available", 1);

    /* 字段名跟随旧版 rndis_manager 的输出(/tmp/4g_status.json 实测):
     * sim_state / reg_status / operator / iccid / signal_strength / mode / band */
    cJSON_AddStringToObject(o, "sim",          jstr(raw, "sim_state"));
    cJSON_AddStringToObject(o, "registration", jstr(raw, "reg_status"));
    cJSON_AddStringToObject(o, "operator",     jstr(raw, "operator"));
    cJSON_AddStringToObject(o, "imei",         jstr(raw, "imei"));
    cJSON_AddStringToObject(o, "iccid",        jstr(raw, "iccid"));
    cJSON_AddStringToObject(o, "mode",         jstr(raw, "mode"));
    cJSON_AddStringToObject(o, "band",         jstr(raw, "band"));
    const cJSON *csq = cJSON_GetObjectItem(raw, "signal_strength");
    double csq_v = 0;
    int csq_valid = 0;
    if (csq) {
        if (cJSON_IsNumber(csq)) { csq_v = csq->valuedouble; csq_valid = isfinite(csq_v); }
        else if (cJSON_IsString(csq) && csq->valuestring) {
            char *end;
            errno = 0; csq_v = strtod(csq->valuestring, &end);
            if (end != csq->valuestring && !errno && isfinite(csq_v)) {
                while (isspace((unsigned char)*end)) end++;
                csq_valid = !*end || !strcasecmp(end, "dBm");
            }
        }
    }
    if (csq_valid) cJSON_AddNumberToObject(o, "csq", csq_v);
    else cJSON_AddNullToObject(o, "csq");
    cJSON_AddNumberToObject(o, "mtime", (double)st.st_mtime);
    cJSON_Delete(raw);
    return o;
}
