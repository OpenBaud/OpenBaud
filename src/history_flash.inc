/* Flash wear (docs/91 §9.3), included by history.c and run on the disk thread.
 * The disk under the history directory: a loop device is followed to its backing file,
 * a partition to its whole disk. Sectors written since boot (/sys/block/<disk>/stat,
 * field 7) are sampled every 10 minutes into a 24-hour ring for the daily rate. The eMMC
 * life_time and pre_eol_info estimates are read when the device reports them, and each
 * new value is dated in <history dir>/flash.json. pre_eol_info 0x02 lengthens the commit
 * interval to 30 s; 0x03 keeps latest readings only (full history stops, with the reason
 * shown). GW_HISTORY_FLASH_SYS names the disk's sysfs directory and
 * GW_HISTORY_FLASH_STEP_MS the sampling step, for tests. */
#define FLASH_SLOTS 145
#define FLASH_SEEN 16
#define FLASH_LONG_COMMIT_MS 30000u
enum { FLASH_NORMAL, FLASH_LONGER_COMMITS = 2, FLASH_LATEST_ONLY = 3 };
typedef struct { long long at; char a[8], b[8], eol[8]; } flash_seen;
static struct {
    int probed, policy; char sys[256], disk[48];
    long long step, next, at[FLASH_SLOTS]; uint64_t sec[FLASH_SLOTS]; size_t head, n;
    char a[8], b[8], eol[8];
    flash_seen seen[FLASH_SEEN]; size_t nseen;
    unsigned base_commit_ms;
} flash;

static int read_small(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1); close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    while (n && isspace((unsigned char)buf[n - 1])) buf[--n] = 0;
    return 0;
}
/* The whole disk that finally holds files on device dev. */
static int flash_disk_of(dev_t dev, char *out, size_t cap)
{
    for (int depth = 0; depth < 4; depth++) {
        char link[64], real[PATH_MAX], probe[PATH_MAX + 32], backing[PATH_MAX];
        snprintf(link, sizeof(link), "/sys/dev/block/%u:%u", major(dev), minor(dev));
        if (!realpath(link, real)) return -1;
        snprintf(probe, sizeof(probe), "%s/loop/backing_file", real);
        struct stat st;
        if (!read_small(probe, backing, sizeof(backing))) {
            if (stat(backing, &st)) return -1;
            dev = st.st_dev; continue;
        }
        snprintf(probe, sizeof(probe), "%s/partition", real);
        if (!access(probe, F_OK)) { char *slash = strrchr(real, '/'); if (slash) *slash = 0; }
        return snprintf(out, cap, "%s", real) < (int)cap ? 0 : -1;
    }
    return -1;
}
static void flash_probe(void)
{
    flash.probed = 1;
    flash.step = env_unsigned("GW_HISTORY_FLASH_STEP_MS", 600000, 1000, 3600000);
    const char *env = getenv("GW_HISTORY_FLASH_SYS"); struct stat st;
    if (env && *env) snprintf(flash.sys, sizeof(flash.sys), "%s", env);
    else if (stat(*own.root ? own.root : "/", &st) || flash_disk_of(st.st_dev, flash.sys, sizeof(flash.sys))) return;
    const char *base = strrchr(flash.sys, '/');
    if (snprintf(flash.disk, sizeof(flash.disk), "%s", base ? base + 1 : flash.sys) >= (int)sizeof(flash.disk)) *flash.sys = 0;
}
static int flash_sectors(uint64_t *out)
{
    char path[300], buf[512]; unsigned long long f[7];
    snprintf(path, sizeof(path), "%s/stat", flash.sys);
    if (read_small(path, buf, sizeof(buf)) ||
        sscanf(buf, "%llu %llu %llu %llu %llu %llu %llu", &f[0], &f[1], &f[2], &f[3], &f[4], &f[5], &f[6]) != 7) return -1;
    *out = f[6]; return 0;
}
static void flash_estimates(char *a, char *b, char *eol)
{
    char path[300], buf[64]; *a = *b = *eol = 0;
    snprintf(path, sizeof(path), "%s/device/life_time", flash.sys);
    if (!read_small(path, buf, sizeof(buf))) sscanf(buf, "%7s %7s", a, b);
    snprintf(path, sizeof(path), "%s/device/pre_eol_info", flash.sys);
    if (!read_small(path, buf, sizeof(buf))) sscanf(buf, "%7s", eol);
}
static const char *text_of(const cJSON *o, const char *key)
{
    const char *v = cJSON_GetStringValue(cJSON_GetObjectItem(o, key));
    return v ? v : "";
}
static void flash_path(char *out, size_t cap) { snprintf(out, cap, "%s/flash.json", own.root); }
static void flash_load(void)
{
    char path[300], buf[4096]; flash_path(path, sizeof(path));
    flash.nseen = 0;
    if (read_small(path, buf, sizeof(buf))) return;
    cJSON *j = cJSON_Parse(buf), *e;
    cJSON_ArrayForEach(e, cJSON_GetObjectItem(j, "lifeHistory")) {
        if (flash.nseen == FLASH_SEEN) break;
        flash_seen *s = &flash.seen[flash.nseen++];
        const cJSON *at = cJSON_GetObjectItem(e, "at");
        s->at = cJSON_IsNumber(at) ? (long long)at->valuedouble : 0;
        snprintf(s->a, sizeof(s->a), "%s", text_of(e, "lifeTimeA"));
        snprintf(s->b, sizeof(s->b), "%s", text_of(e, "lifeTimeB"));
        snprintf(s->eol, sizeof(s->eol), "%s", text_of(e, "preEol"));
    }
    cJSON_Delete(j);
}
static cJSON *flash_history_json(void)
{
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; i < flash.nseen; i++) {
        cJSON *e = cJSON_CreateObject(); flash_seen *s = &flash.seen[i];
        cJSON_AddNumberToObject(e, "at", (double)s->at); cJSON_AddStringToObject(e, "lifeTimeA", s->a);
        cJSON_AddStringToObject(e, "lifeTimeB", s->b); cJSON_AddStringToObject(e, "preEol", s->eol);
        cJSON_AddItemToArray(a, e);
    }
    return a;
}
static void flash_save(void)
{
    char path[300], tmp[310]; flash_path(path, sizeof(path)); snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    cJSON *o = cJSON_CreateObject(); cJSON_AddStringToObject(o, "disk", flash.disk);
    cJSON_AddItemToObject(o, "lifeHistory", flash_history_json());
    char *text = cJSON_PrintUnformatted(o); cJSON_Delete(o);
    int fd = text ? open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1, bad = fd < 0;
    if (!bad) { size_t n = strlen(text); bad = write(fd, text, n) != (ssize_t)n || fsync(fd); close(fd); }
    if (!bad && rename(tmp, path)) bad = 1;
    if (!bad) { int d = open(own.root, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (d >= 0) { fsync(d); close(d); } }
    if (bad) { unlink(tmp); gw_log("设备历史：闪存寿命记录写入失败：%s", strerror(errno)); }
    free(text);
}
static void flash_apply(void)
{
    long eol = *flash.eol ? strtol(flash.eol, NULL, 16) : 0;
    int policy = eol >= 3 ? FLASH_LATEST_ONLY : eol == 2 ? FLASH_LONGER_COMMITS : FLASH_NORMAL;
    if (policy == flash.policy || own.state != ST_READY) return;
    if (!flash.base_commit_ms) flash.base_commit_ms = own.commit_ms;
    own.commit_ms = policy >= FLASH_LONGER_COMMITS && flash.base_commit_ms < FLASH_LONG_COMMIT_MS ? FLASH_LONG_COMMIT_MS : flash.base_commit_ms;
    hs_set_commit_ms(own.store, own.commit_ms);
    hs_hold(own.store, policy == FLASH_LATEST_ONLY);
    gw_log("设备历史：eMMC 寿命预警 pre_eol_info=%s，%s", flash.eol,
           policy == FLASH_LATEST_ONLY ? "已停止完整历史，只保留最后读数" : policy ? "提交间隔延长到 30 秒" : "恢复正常记录");
    flash.policy = policy;
}
static void flash_tick(long long now)
{
    if (!flash.probed) flash_probe();
    if (!*flash.sys || now < flash.next) return;
    flash.next = now + flash.step;
    uint64_t sec;
    if (!flash_sectors(&sec)) {
        if (flash.n == FLASH_SLOTS) { flash.head = (flash.head + 1) % FLASH_SLOTS; flash.n--; }
        size_t i = (flash.head + flash.n++) % FLASH_SLOTS; flash.at[i] = now; flash.sec[i] = sec;
    }
    char a[8], b[8], eol[8]; flash_estimates(a, b, eol);
    if (*a || *eol) {
        snprintf(flash.a, sizeof(flash.a), "%s", a); snprintf(flash.b, sizeof(flash.b), "%s", b); snprintf(flash.eol, sizeof(flash.eol), "%s", eol);
        flash_seen *last = flash.nseen ? &flash.seen[flash.nseen - 1] : NULL;
        if (own.state == ST_READY && (!last || strcmp(last->a, a) || strcmp(last->b, b) || strcmp(last->eol, eol))) {
            if (flash.nseen == FLASH_SEEN) { memmove(flash.seen + 1, flash.seen + 2, (FLASH_SEEN - 2) * sizeof(*flash.seen)); flash.nseen--; }
            flash_seen *s = &flash.seen[flash.nseen++];  /* the first record is kept: it dates the start */
            s->at = wall_ms(); snprintf(s->a, sizeof(s->a), "%s", a); snprintf(s->b, sizeof(s->b), "%s", b); snprintf(s->eol, sizeof(s->eol), "%s", eol);
            flash_save();
        }
        flash_apply();
    }
}
static void flash_json(cJSON *o)
{
    if (!flash.probed) flash_probe();
    cJSON *f = cJSON_AddObjectToObject(o, "flash");
    uint64_t sec; long long now = gw_now_ms();
    if (!*flash.sys || flash_sectors(&sec)) { cJSON_AddBoolToObject(f, "available", 0); return; }
    cJSON_AddBoolToObject(f, "available", 1); cJSON_AddStringToObject(f, "disk", flash.disk);
    {
        cJSON_AddNumberToObject(f, "writtenBytesSinceBoot", (double)sec * 512);
        long long span = flash.n ? now - flash.at[flash.head] : 0;
        if (flash.n && span >= flash.step && sec >= flash.sec[flash.head]) {
            cJSON_AddNumberToObject(f, "bytesPerDay", (double)(sec - flash.sec[flash.head]) * 512 * 86400000.0 / (double)span);
            cJSON_AddNumberToObject(f, "windowHours", span / 360000 / 10.0);
        } else cJSON_AddNullToObject(f, "bytesPerDay");
    }
    if (*flash.a) { cJSON_AddStringToObject(f, "lifeTimeA", flash.a); cJSON_AddStringToObject(f, "lifeTimeB", flash.b); }
    if (*flash.eol) cJSON_AddStringToObject(f, "preEol", flash.eol);
    const char *policies[] = {"normal", "", "longer-commits", "latest-only"};
    cJSON_AddStringToObject(f, "policy", policies[flash.policy]);
    cJSON_AddItemToObject(f, "lifeHistory", flash_history_json());
}
