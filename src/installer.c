/* Native bounded updater: HTTPS -> SHA256 -> one ELF from gzip/tar -> atomic swap.
 * All storage and curl handles belong to the existing disk worker; every step
 * yields after 64 KiB transfer or 512 KiB extraction. No shell/package manager. */
#include "installer.h"
#include "curl/curl.h"
#include "disk.h"
#include "recovery.h"
#include <ctype.h>
#include <elf.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/sha.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <zlib.h>

#define ARCHIVE_MAX (128u * 1024u * 1024u)
#define ELF_MAX (512u * 1024u * 1024u)
#define META_MAX (2u * 1024u * 1024u)
enum {
    U_IDLE,
    U_CHECK,
    U_AVAILABLE,
    U_DOWNLOAD,
    U_UPLOAD,
    U_EXTRACT,
    U_WAIT,
    U_SWAP,
    U_VERIFY,
    U_COMMIT,
    U_REVERT,
    U_DONE,
    U_ERROR
};
enum transaction {
    TX_NONE, TX_LEGACY_OLD, TX_LEGACY_NEW, TX_TRIAL_OLD, TX_TRIAL_NEW,
    TX_COMMITTED_OLD, TX_COMMITTED_NEW, TX_INVALID
};
static const char *const transaction_markers[] = {
    [TX_LEGACY_OLD] = "old\n",
    [TX_LEGACY_NEW] = "new\n",
    [TX_TRIAL_OLD] = "trial-old\n",
    [TX_TRIAL_NEW] = "trial-new\n",
    [TX_COMMITTED_OLD] = "committed-old\n",
    [TX_COMMITTED_NEW] = "committed-new\n"
};
typedef struct {
    int phase, installed, backup, busy, rollback, recovery_required;
    unsigned id;
    size_t received, total, extracted;
    char version[40], message[256], arch[24], digest[65];
} install_report;
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static install_report report;
static char metadata[META_MAX + 1]; /* BSS: do not inflate the executable's data section. */
static struct {
    install_report s;
    CURLM *multi;
    CURL *easy;
    gzFile gz;
    int fd, outfd, paused, found, tar_end, header, offline;
    enum transaction transaction;
    const char *revert_reason;
    long long expires, verify_until;
    size_t budget, meta_len, remain, padding, unpacked;
    SHA256_CTX hash;
    char binary[512], archive[560], next[560], previous[560], base[560], marker[560];
    char asset[128], member[128], url[512];
    char proxy_url[1800], no_proxy[512];
} u = {.fd = -1, .outfd = -1};
static int job_busy;
static cx_maintenance_t maintenance;
static long long next_step;
static const char *js(const cJSON *j, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, k);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static void cp(char *d, size_t n, const char *s)
{
    if (n) {
        size_t len = strnlen(s ? s : "", n - 1);
        memcpy(d, s ? s : "", len);
        d[len] = 0;
    }
}
static void publish(void)
{
    pthread_mutex_lock(&lk);
    report = u.s;
    pthread_mutex_unlock(&lk);
}
static void transfer_close(void)
{
    if (u.easy && u.multi)
        curl_multi_remove_handle(u.multi, u.easy);
    if (u.easy)
        curl_easy_cleanup(u.easy);
    if (u.multi)
        curl_multi_cleanup(u.multi);
    u.easy = NULL;
    u.multi = NULL;
    if (u.fd >= 0)
        close(u.fd);
    u.fd = -1;
    explicit_bzero(u.proxy_url, sizeof(u.proxy_url));
}
static void storage_close(void)
{
    if (u.gz)
        gzclose(u.gz);
    u.gz = NULL;
    if (u.outfd >= 0)
        close(u.outfd);
    u.outfd = -1;
}
static void failed(const char *s)
{
    transfer_close();
    storage_close();
    unlink(u.archive);
    if (!u.s.recovery_required)
        unlink(u.next);
    cp(u.s.message, sizeof(u.s.message), s);
    u.s.phase = U_ERROR;
    u.s.busy = 0;
    publish();
}
static int valid_version(const char *v)
{
    unsigned a, b, c;
    char extra;
    return strlen(v) < 40 && sscanf(v, "%u.%u.%u%c", &a, &b, &c, &extra) == 3 &&
           strspn(v, "0123456789.") == strlen(v);
}
static int digest_valid(const char *s)
{
    if (strlen(s) != 64)
        return 0;
    for (int i = 0; i < 64; i++)
        if (!isxdigit((unsigned char)s[i]))
            return 0;
    return 1;
}
static void hex_digest(char *out)
{
    unsigned char bytes[32];
    SHA256_Final(bytes, &u.hash);
    for (int i = 0; i < 32; i++)
        snprintf(out + 2 * i, 3, "%02x", bytes[i]);
}
static int write_all(int fd, const void *data, size_t len)
{
    size_t pos = 0;
    while (pos < len) {
        ssize_t n = write(fd, (const char *)data + pos, len - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        pos += (size_t)n;
    }
    return 0;
}
static int sync_dir(void)
{
    char dir[512];
    cp(dir, sizeof(dir), u.binary);
    char *p = strrchr(dir, '/');
    if (!p)
        return -1;
    *p = 0;
    int fd = open(*dir ? dir : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}
static int enough_space(size_t archive_size)
{
    char dir[512];
    cp(dir, sizeof(dir), u.binary);
    char *slash = strrchr(dir, '/');
    if (!slash)
        return 0;
    *slash = 0;
    struct statvfs st;
    if (statvfs(*dir ? dir : "/", &st))
        return 0;
    return (uint64_t)st.f_bavail * st.f_frsize > archive_size + ELF_MAX + 32u * 1024u * 1024u;
}
static int archive_open(size_t archive_size)
{
    if (!enough_space(archive_size))
        return -1;
    u.fd = open(u.archive, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (u.fd < 0)
        return -1;
    SHA256_Init(&u.hash);
    u.s.received = 0;
    return 0;
}
static size_t received(char *data, size_t size, size_t count, void *arg)
{
    (void)arg;
    size_t length = size * count;
    if (length > u.budget) {
        u.paused = 1;
        return CURL_WRITEFUNC_PAUSE;
    }
    u.budget -= length;
    if (u.s.phase == U_CHECK) {
        if (length > META_MAX - u.meta_len)
            return 0;
        memcpy(metadata + u.meta_len, data, length);
        u.meta_len += length;
        metadata[u.meta_len] = 0;
    } else {
        if (length > u.s.total - u.s.received || write_all(u.fd, data, length))
            return 0;
        SHA256_Update(&u.hash, data, length);
        u.s.received += length;
    }
    return length;
}
static int transfer_start(const char *url)
{
    u.easy = curl_easy_init();
    u.multi = curl_multi_init();
    if (!u.easy || !u.multi)
        return -1;
    curl_easy_setopt(u.easy, CURLOPT_URL, url);
    curl_easy_setopt(u.easy, CURLOPT_USERAGENT, "gw-agent/" GW_VERSION);
    curl_easy_setopt(u.easy, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(u.easy, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(u.easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(u.easy, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(u.easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(u.easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(u.easy, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(u.easy, CURLOPT_TIMEOUT, u.s.phase == U_CHECK ? 45L : 1800L);
    curl_easy_setopt(u.easy, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(u.easy, CURLOPT_LOW_SPEED_TIME, 60L);
    curl_easy_setopt(u.easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(u.easy, CURLOPT_WRITEFUNCTION, received);
    curl_easy_setopt(u.easy, CURLOPT_BUFFERSIZE, 16384L);
    proxy_settings proxy;
    proxy_copy(&proxy);
    proxy_url(&proxy, u.proxy_url, sizeof(u.proxy_url));
    cp(u.no_proxy, sizeof(u.no_proxy), proxy.no_proxy);
    if (proxy.mode) {
        curl_easy_setopt(u.easy, CURLOPT_PROXY, u.proxy_url);
        curl_easy_setopt(u.easy, CURLOPT_NOPROXY, u.no_proxy);
    }
    explicit_bzero(&proxy, sizeof(proxy));
    u.paused = 0;
    return curl_multi_add_handle(u.multi, u.easy) == CURLM_OK ? 0 : -1;
}
static void metadata_done(void)
{
    cJSON *j = gw_json_parse(metadata, u.meta_len);
    const char *tag = js(j, "tag_name");
    int found = 0;
    if (strncmp(tag, "rust-v", 6) || !valid_version(tag + 6) ||
        cJSON_IsTrue(cJSON_GetObjectItem(j, "prerelease")) || cJSON_IsTrue(cJSON_GetObjectItem(j, "draft"))) {
        cJSON_Delete(j);
        failed("未找到正式 Codex 版本，请检查版本号或稍后重试");
        return;
    }
    char expected[512];
    snprintf(expected, sizeof(expected), "https://github.com/openai/codex/releases/download/%s/%s", tag, u.asset);
    cJSON *a = NULL;
    cJSON_ArrayForEach(a, cJSON_GetObjectItem(j, "assets"))
    {
        const char *digest = js(a, "digest");
        const cJSON *size = cJSON_GetObjectItem(a, "size");
        if (strcmp(js(a, "name"), u.asset) || strcmp(js(a, "browser_download_url"), expected) ||
            strncmp(digest, "sha256:", 7) || !digest_valid(digest + 7) || !cJSON_IsNumber(size) ||
            size->valuedouble < 512 || size->valuedouble > ARCHIVE_MAX)
            continue;
        cp(u.s.version, sizeof(u.s.version), tag + 6);
        cp(u.s.digest, sizeof(u.s.digest), digest + 7);
        cp(u.url, sizeof(u.url), expected);
        u.s.total = (size_t)size->valuedouble;
        found = 1;
        break;
    }
    cJSON_Delete(j);
    u.meta_len = 0;
    metadata[0] = 0;
    if (!found) {
        failed("官方版本缺少网关架构的安装包或 SHA-256，无法安装");
        return;
    }
    u.s.phase = U_AVAILABLE;
    u.s.busy = 0;
    cp(u.s.message, sizeof(u.s.message), "已取得官方版本与校验值，可以安装或升级");
    publish();
}
static int finish_archive(void)
{
    char digest[65];
    hex_digest(digest);
    if (strcasecmp(digest, u.s.digest)) {
        failed("安装包 SHA-256 不匹配，原 Codex 未更改");
        return -1;
    }
    if (fsync(u.fd)) {
        failed("安装包写入失败，请检查存储");
        return -1;
    }
    close(u.fd);
    u.fd = -1;
    u.gz = gzopen(u.archive, "rb");
    u.outfd = open(u.next, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (!u.gz || u.outfd < 0) {
        failed("无法准备安装文件，原 Codex 未更改");
        return -1;
    }
    u.remain = u.padding = u.unpacked = 0;
    u.found = u.tar_end = u.header = 0;
    u.s.extracted = 0;
    u.s.phase = U_EXTRACT;
    cp(u.s.message, sizeof(u.s.message), "校验通过，正在分段解包");
    return 0;
}
static void transfer_step(void)
{
    u.budget = 64u * 1024u;
    if (u.paused) {
        u.paused = 0;
        if (curl_easy_pause(u.easy, CURLPAUSE_CONT) != CURLE_OK) {
            failed("下载恢复失败，请重试");
            return;
        }
    }
    int running = 0;
    CURLMcode code = curl_multi_perform(u.multi, &running);
    if (code != CURLM_OK) {
        failed("下载连接失败，请检查网络和代理");
        return;
    }
    int left = 0;
    CURLMsg *m;
    while ((m = curl_multi_info_read(u.multi, &left))) {
        if (m->msg != CURLMSG_DONE)
            continue;
        CURLcode rc = m->data.result;
        long status = 0;
        curl_easy_getinfo(u.easy, CURLINFO_RESPONSE_CODE, &status);
        if (rc != CURLE_OK || status != 200) {
            failed(rc == CURLE_PEER_FAILED_VERIFICATION ? "安全连接验证失败，请先检查设备时间、证书和代理"
                   : status == 403 || status == 429 ? "官方源限制了请求，请稍后重试或离线上传安装包"
                                                    : "下载失败，请检查外网、DNS 和代理；原 Codex 未更改");
            return;
        }
        int phase = u.s.phase;
        /* Archive FD stays open until SHA256/fsync are complete. */
        int fd = u.fd;
        u.fd = -1;
        transfer_close();
        u.fd = fd;
        if (phase == U_CHECK)
            metadata_done();
        else if (u.s.received != u.s.total)
            failed("安装包长度不匹配，原 Codex 未更改");
        else
            finish_archive();
        return;
    }
    publish();
}
static int tar_number(const unsigned char *s, size_t len, size_t *out)
{
    size_t v = 0;
    int seen = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] >= '0' && s[i] <= '7') {
            if (v > ELF_MAX / 8)
                return 0;
            v = v * 8 + s[i] - '0';
            seen = 1;
        } else if (s[i] && s[i] != ' ')
            return 0;
    }
    *out = v;
    return seen;
}
static void extraction_step(void)
{
    unsigned char buf[65536];
    size_t budget = 512u * 1024u;
    while (budget) {
        size_t want = u.remain ? u.remain : u.padding ? u.padding : 512;
        if (want > sizeof(buf))
            want = sizeof(buf);
        if (want > budget)
            want = budget;
        int got = gzread(u.gz, buf, (unsigned)want);
        if (got <= 0) {
            int code = 0;
            gzerror(u.gz, &code);
            if (got < 0 || code != Z_OK || u.remain || u.padding || !u.tar_end || !u.found) {
                failed("压缩包不完整或格式错误，原 Codex 未更改");
                return;
            }
            Elf64_Ehdr elf;
            ssize_t n = pread(u.outfd, &elf, sizeof(elf), 0);
            int arch = !strcmp(u.s.arch, "aarch64") ? EM_AARCH64 : EM_X86_64;
            if (n != sizeof(elf) || memcmp(elf.e_ident, ELFMAG, SELFMAG) || elf.e_ident[EI_CLASS] != ELFCLASS64 ||
                elf.e_ident[EI_DATA] != ELFDATA2LSB || elf.e_machine != arch ||
                (elf.e_type != ET_EXEC && elf.e_type != ET_DYN)) {
                failed("安装文件不是网关架构的 Linux 可执行程序");
                return;
            }
            if (fchmod(u.outfd, 0755) || fsync(u.outfd)) {
                failed("安装文件持久化失败");
                return;
            }
            storage_close();
            unlink(u.archive);
            u.s.phase = U_WAIT;
            cp(u.s.message, sizeof(u.s.message), "安装文件已就绪，当前 Codex 任务结束后替换");
            publish();
            return;
        }
        budget -= (size_t)got;
        u.unpacked += (size_t)got;
        if (u.unpacked > ELF_MAX + 1024u * 1024u) {
            failed("安装包展开后超出大小限制");
            return;
        }
        if (u.remain) {
            if (u.header && write_all(u.outfd, buf, (size_t)got)) {
                failed("安装文件写入失败");
                return;
            }
            if (u.header)
                u.s.extracted += (size_t)got;
            u.remain -= (size_t)got;
            continue;
        }
        if (u.padding) {
            u.padding -= (size_t)got;
            continue;
        }
        if (got != 512) {
            failed("安装包 tar 头不完整");
            return;
        }
        int zero = 1;
        for (int i = 0; i < 512; i++)
            if (buf[i]) {
                zero = 0;
                break;
            }
        if (zero) {
            u.tar_end = 1;
            continue;
        }
        if (u.tar_end) {
            failed("安装包包含异常尾部数据");
            return;
        }
        size_t sum = 0, wanted = 0, length = 0;
        for (int i = 0; i < 512; i++)
            sum += i >= 148 && i < 156 ? ' ' : buf[i];
        if (!tar_number(buf + 148, 8, &wanted) || sum != wanted || !tar_number(buf + 124, 12, &length) ||
            length > ELF_MAX) {
            failed("安装包 tar 校验失败");
            return;
        }
        char name[101];
        memcpy(name, buf, 100);
        name[100] = 0;
        u.header = 0;
        const char *normalized = !strncmp(name, "./", 2) ? name + 2 : name;
        if (!strcmp(normalized, u.member) || !strcmp(normalized, "codex")) {
            if (u.found || (buf[156] && buf[156] != '0') || buf[345] || length < sizeof(Elf64_Ehdr)) {
                failed("安装包包含重复或无效的 Codex 文件");
                return;
            }
            u.found = u.header = 1;
        }
        u.remain = length;
        u.padding = (512 - length % 512) % 512;
    }
    publish();
}
/* POSIX rename is a no-op for two names referring to the same inode.
 * This can occur when replaying a journal step. */
static int move_file(const char *from, const char *to)
{
    if (rename(from, to))
        return -1;
    return unlink(from) && errno != ENOENT ? -1 : 0;
}
static int regular_file(const char *path, struct stat *st)
{
    if (lstat(path, st))
        return errno == ENOENT ? 0 : -1;
    return S_ISREG(st->st_mode) ? 1 : -1;
}

static void refresh_files(void)
{
    struct stat binary, backup;
    u.s.installed = regular_file(u.binary, &binary) == 1;
    u.s.backup = regular_file(u.previous, &backup) == 1 &&
                 (!u.s.installed || binary.st_dev != backup.st_dev || binary.st_ino != backup.st_ino);
}

static int unlink_if_present(const char *path)
{
    return unlink(path) && errno != ENOENT;
}

static int restore_link(const char *from, const char *to)
{
    struct stat st;
    char temp[560];
    snprintf(temp, sizeof(temp), "%s.gw-link", u.binary);
    if (regular_file(from, &st) != 1 || unlink_if_present(temp) || link(from, temp))
        return -1;
    if (move_file(temp, to)) {
        unlink(temp);
        return -1;
    }
    return 0;
}

static enum transaction read_transaction(void)
{
    struct stat st;
    int exists = regular_file(u.marker, &st);
    if (exists <= 0)
        return exists ? TX_INVALID : TX_NONE;
    char *text = setup_read_file(u.marker, 32);
    enum transaction result = TX_INVALID;
    if (text && (size_t)st.st_size == strlen(text)) {
        for (enum transaction step = TX_LEGACY_OLD; step < TX_INVALID; step++) {
            if (!strcmp(text, transaction_markers[step])) {
                result = step;
                break;
            }
        }
    }
    free(text);
    return result;
}

static int write_transaction(enum transaction step)
{
    const char *text = transaction_markers[step];
    return setup_write_file(u.marker, text, strlen(text), 0600);
}

static int clear_transaction(void)
{
    /* The active path and backup must already be durable. Keep the base until
     * removal of the journal is durable, since a replay may still need it. */
    if (unlink_if_present(u.marker) || sync_dir())
        return -1;
    unlink(u.base);
    u.transaction = TX_NONE;
    return 0;
}

static void recovery_failed(const char *message)
{
    u.s.recovery_required = 1;
    refresh_files();
    failed(message);
}

static void start_revert(const char *reason)
{
    u.revert_reason = reason;
    u.s.phase = U_REVERT;
    snprintf(u.s.message, sizeof(u.s.message), "%s，正在自动回退", reason);
}

static void revert(void)
{
    int bad;
    switch (u.transaction) {
    case TX_LEGACY_OLD:
    case TX_TRIAL_OLD:
        bad = restore_link(u.transaction == TX_LEGACY_OLD ? u.previous : u.base, u.binary);
        break;
    case TX_LEGACY_NEW:
    case TX_TRIAL_NEW:
        bad = unlink_if_present(u.binary);
        break;
    default:
        bad = 1;
        break;
    }
    if (bad || sync_dir() || clear_transaction()) {
        recovery_failed("版本回退未完成，Codex 已暂停；请检查设备存储，恢复记录已保留或等待确认");
        return;
    }
    refresh_files();
    char message[sizeof(u.s.message)];
    snprintf(message, sizeof(message), "%s%s", u.revert_reason ? u.revert_reason : "检测到上次安装中断",
             u.s.installed ? "，已恢复安装前的 Codex 程序" : "，已清理未通过核验的 Codex 程序");
    failed(message);
}

static void replacement(void)
{
    struct stat st;
    int old = regular_file(u.binary, &st);
    if (old < 0) {
        failed("无法读取现有 Codex 程序，未执行替换");
        return;
    }
    if (unlink_if_present(u.base) || (old && link(u.binary, u.base))) {
        failed("无法保留旧 Codex，未执行替换");
        return;
    }
    u.transaction = old ? TX_TRIAL_OLD : TX_TRIAL_NEW;
    if (write_transaction(u.transaction) || move_file(u.next, u.binary) || sync_dir()) {
        start_revert("替换未完成");
        return;
    }
    u.s.installed = 1;
    u.s.phase = U_VERIFY;
    u.verify_until = gw_now_ms() + 45000;
    cp(u.s.message, sizeof(u.s.message), "新 Codex 已替换，正在验证本地握手");
}

static void complete_commit(void)
{
    struct stat st;
    if (regular_file(u.binary, &st) != 1 ||
        (u.transaction == TX_COMMITTED_OLD && (restore_link(u.base, u.previous) || sync_dir())) ||
        clear_transaction()) {
        recovery_failed("新版本已核验，但存储提交未完成，Codex 已暂停；请检查设备存储");
        return;
    }
    refresh_files();
    u.s.phase = U_DONE;
    u.s.busy = 0;
    cp(u.s.message, sizeof(u.s.message),
       u.s.rollback ? "已恢复上一个 Codex 版本，并通过本地握手"
                    : "Codex 安装完成，本地握手通过；模型调用仍需新建会话验证");
}

static void commit(void)
{
    enum transaction committed = u.transaction == TX_TRIAL_OLD ? TX_COMMITTED_OLD : TX_COMMITTED_NEW;
    u.s.phase = U_COMMIT;
    cp(u.s.message, sizeof(u.s.message), "新版本已核验，正在保存切换结果");
    publish();
    /* Once durable, the committed journal makes backup rotation replayable.
     * A failed write can already have replaced the journal in memory. Restore
     * the trial journal before attempting to undo the replacement. */
    if (write_transaction(committed)) {
        if (write_transaction(u.transaction)) {
            recovery_failed("版本核验结果无法写入存储，Codex 已暂停；请检查设备存储");
            return;
        }
        start_revert("版本核验结果保存失败");
        return;
    }
    u.transaction = committed;
    complete_commit();
}

cx_maintenance_t installer_init(void)
{
    memset(&u, 0, sizeof(u));
    u.fd = u.outfd = -1;
    struct utsname uts = {0};
    uname(&uts);
    cp(u.s.arch, sizeof(u.s.arch), uts.machine);
    cp(u.binary, sizeof(u.binary), getenv("GW_CODEX_BIN") ? getenv("GW_CODEX_BIN") : "/usr/local/bin/codex");
    snprintf(u.archive, sizeof(u.archive), "%s.gw-download", u.binary);
    snprintf(u.next, sizeof(u.next), "%s.gw-new", u.binary);
    snprintf(u.previous, sizeof(u.previous), "%s.gw-backup", u.binary);
    snprintf(u.base, sizeof(u.base), "%s.gw-base", u.binary);
    snprintf(u.marker, sizeof(u.marker), "%s.gw-pending", u.binary);
    snprintf(u.member, sizeof(u.member), "codex-%s-unknown-linux-musl", u.s.arch);
    snprintf(u.asset, sizeof(u.asset), "codex-%s-unknown-linux-musl.tar.gz", u.s.arch);
    u.transaction = read_transaction();
    switch (u.transaction) {
    case TX_NONE:
        unlink(u.base);
        break;
    case TX_COMMITTED_OLD:
    case TX_COMMITTED_NEW:
        complete_commit();
        break;
    case TX_INVALID:
        recovery_failed("安装恢复记录损坏或无法读取，Codex 已暂停；请检查设备存储");
        break;
    default:
        revert();
        break;
    }
    refresh_files();
    if (!u.s.recovery_required) {
        unlink(u.archive);
        unlink(u.next);
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);
    maintenance = u.s.recovery_required ? CX_BLOCKED : CX_NORMAL;
    publish();
    return maintenance;
}
cJSON *installer_snapshot(void)
{
    pthread_mutex_lock(&lk);
    install_report s = report;
    pthread_mutex_unlock(&lk);
    static const char *phases[] = {"idle",       "checking", "available", "downloading", "uploading",
                                   "extracting", "waiting",  "replacing", "verifying",   "committing",
                                   "rollback",   "done",     "error"};
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "phase", phases[s.phase]);
    cJSON_AddBoolToObject(o, "busy", s.busy);
    cJSON_AddBoolToObject(o, "installed", s.installed);
    cJSON_AddBoolToObject(o, "canRollback", s.backup && !s.recovery_required);
    cJSON_AddBoolToObject(o, "recoveryRequired", s.recovery_required);
    cJSON_AddBoolToObject(o, "canCancel", s.busy && s.phase <= U_WAIT);
    cJSON_AddNumberToObject(o, "actionId", s.id);
    cJSON_AddStringToObject(o, "version", s.version);
    cJSON_AddStringToObject(o, "arch", s.arch);
    cJSON_AddStringToObject(o, "sha256", s.digest);
    cJSON_AddStringToObject(o, "message", s.message);
    cJSON_AddNumberToObject(o, "received", (double)s.received);
    cJSON_AddNumberToObject(o, "total", (double)s.total);
    cJSON_AddNumberToObject(o, "maxArchiveBytes", ARCHIVE_MAX);
    return o;
}
static int err(cJSON **out, int code, const char *s)
{
    *out = cJSON_CreateObject();
    cJSON_AddStringToObject(*out, "error", s);
    return code;
}
static int matches_action(const cJSON *req)
{
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(req, "actionId");
    return u.s.id && cJSON_IsNumber(id) && id->valuedouble == u.s.id;
}

static void new_action(void)
{
    unsigned old = u.s.id, id;
    if (getrandom(&id, sizeof(id), 0) != sizeof(id) || !id || id == old)
        id = old == UINT_MAX ? 1 : old + 1;
    u.s.id = id;
}

static int offline_upload(const cJSON *req, cJSON **out)
{
    const char *version = js(req, "version"), *digest = js(req, "sha256");
    const cJSON *size = cJSON_GetObjectItemCaseSensitive(req, "size");
    if (!valid_version(version) || !digest_valid(digest) || !cJSON_IsNumber(size) || size->valuedouble < 512 ||
        size->valuedouble > ARCHIVE_MAX || size->valuedouble != (size_t)size->valuedouble)
        return err(out, 400, "请提供版本号、官方 tar.gz 安装包及可信来源的 SHA-256");
    size_t total = (size_t)size->valuedouble;
    int resuming = cJSON_GetObjectItemCaseSensitive(req, "actionId") != NULL;
    if (u.s.phase == U_UPLOAD) {
        if ((resuming && !matches_action(req)) || total != u.s.total ||
            strcmp(version, u.s.version) || strcasecmp(digest, u.s.digest))
            return err(out, 409, "请选择正在上传的同一个安装包，或先取消当前上传");
        *out = installer_snapshot();
        return 0;
    }
    if (resuming)
        return err(out, 409, "当前上传已结束，请重新检查安装状态");
    if (u.s.busy)
        return err(out, 409, "已有安装操作进行中，请等待或取消");
    if (archive_open(total))
        return err(out, 507, "存储空间或权限不足，未修改 Codex");
    new_action();
    u.offline = 1;
    u.s.total = total;
    cp(u.s.version, sizeof(u.s.version), version);
    cp(u.s.digest, sizeof(u.s.digest), digest);
    u.s.phase = U_UPLOAD;
    u.s.rollback = 0;
    u.s.busy = 1;
    u.expires = gw_now_ms() + 900000;
    cp(u.s.message, sizeof(u.s.message), "正在接收离线安装包");
    publish();
    *out = installer_snapshot();
    return 0;
}

int installer_action(const char *action, const cJSON *req, cJSON **out)
{
    if (!u.binary[0])
        return err(out, 503, "本地安装管理未初始化");
    if (strcmp(u.s.arch, "aarch64") && strcmp(u.s.arch, "x86_64"))
        return err(out, 400, "目前支持 Linux ARM64 和 x86_64 安装包");
    if (u.s.recovery_required)
        return err(out, 409, u.s.message);
    if (!strcmp(action, "cancel")) {
        if (!matches_action(req) || !u.s.busy || u.s.phase > U_WAIT)
            return err(out, 409, "安装任务已变更、结束或开始切换，请刷新安装状态");
        failed("安装操作已取消，原 Codex 未更改");
        *out = installer_snapshot();
        return 0;
    }
    if (!strcmp(action, "finish")) {
        if (!u.offline || !matches_action(req) || u.s.received != u.s.total)
            return err(out, 409, "安装包尚未完整上传或上传操作已结束");
        if (u.s.phase == U_UPLOAD) {
            finish_archive();
            publish();
        }
        if (u.s.phase == U_ERROR)
            return err(out, 400, u.s.message);
        *out = installer_snapshot();
        return 0;
    }
    if (!strcmp(action, "upload"))
        return offline_upload(req, out);
    if (u.s.busy)
        return err(out, 409, "已有安装操作进行中，请等待或取消");
    if (!strcmp(action, "install")) {
        if (u.s.phase != U_AVAILABLE || !matches_action(req))
            return err(out, 409, "请先检查目标版本，再点击安装");
        if (archive_open(u.s.total))
            return err(out, 507, "存储空间或权限不足；安装需至少额外 650 MB 空间");
        u.s.phase = U_DOWNLOAD;
        u.s.rollback = 0;
        u.s.busy = 1;
        if (transfer_start(u.url)) {
            failed("无法启动 HTTPS 下载");
            return err(out, 503, u.s.message);
        }
        cp(u.s.message, sizeof(u.s.message), "正在从官方源下载 Codex");
    } else if (!strcmp(action, "check")) {
        const char *version = js(req, "version");
        if (*version && strcmp(version, "latest") && !valid_version(version))
            return err(out, 400, "版本格式为 x.y.z，留空检查最新正式版");
        char url[256];
        if (!*version || !strcmp(version, "latest"))
            cp(url, sizeof(url), "https://api.github.com/repos/openai/codex/releases/latest");
        else
            snprintf(url, sizeof(url), "https://api.github.com/repos/openai/codex/releases/tags/rust-v%s",
                     version);
        u.s.phase = U_CHECK;
        u.s.rollback = 0;
        u.s.busy = 1;
        u.s.received = u.s.total = u.meta_len = 0;
        u.s.digest[0] = u.s.version[0] = u.url[0] = 0;
        new_action();
        u.offline = 0;
        if (transfer_start(url)) {
            failed("无法启动版本检查");
            return err(out, 503, u.s.message);
        }
        cp(u.s.message, sizeof(u.s.message), "正在检查官方 Codex 版本");
    } else if (!strcmp(action, "rollback")) {
        struct stat st;
        refresh_files();
        if (!u.s.backup || regular_file(u.previous, &st) != 1)
            return err(out, 404, "没有可恢复的 Codex 版本");
        if (unlink_if_present(u.next) || link(u.previous, u.next))
            return err(out, 507, "无法准备旧版本");
        new_action();
        u.offline = 0;
        u.s.received = u.s.total = 0;
        u.s.version[0] = 0;
        u.s.digest[0] = 0;
        u.s.rollback = 1;
        u.s.phase = U_WAIT;
        u.s.busy = 1;
        cp(u.s.message, sizeof(u.s.message), "等待当前任务结束后恢复上一个 Codex 版本");
    } else
        return err(out, 404, "未知安装操作");
    publish();
    *out = installer_snapshot();
    return 0;
}
int installer_chunk(const char *session, size_t offset, const void *data, size_t length, cJSON **out)
{
    char id[32];
    snprintf(id, sizeof(id), "%u", u.s.id);
    if (u.s.phase != U_UPLOAD || strcmp(id, session) || offset != u.s.received)
        return err(out, 409, "上传操作或偏移已变化，请读取已接收的位置后续传");
    if (!length || length > 65536 || length > u.s.total - u.s.received)
        return err(out, 400, "上传块大小无效");
    if (write_all(u.fd, data, length)) {
        failed("离线安装包写入失败");
        return err(out, 507, u.s.message);
    }
    SHA256_Update(&u.hash, data, length);
    u.s.received += length;
    u.expires = gw_now_ms() + 900000;
    publish();
    *out = installer_snapshot();
    return 0;
}
static void step_run(disk_job *job)
{
    (void)job;
    if (u.s.phase == U_CHECK || u.s.phase == U_DOWNLOAD)
        transfer_step();
    else if (u.s.phase == U_EXTRACT)
        extraction_step();
    else if (u.s.phase == U_UPLOAD && gw_now_ms() > u.expires)
        failed("离线上传超时，原 Codex 未更改");
    else if (u.s.phase == U_WAIT && cx_hold_ready())
        replacement();
    else if (u.s.phase == U_REVERT && cx_hold_ready())
        revert();
    else if (u.s.phase == U_VERIFY) {
        char version[sizeof(u.s.version)];
        if (cx_trial_ready(version, sizeof(version))) {
            if (u.s.version[0] && (!valid_version(version) || strcmp(u.s.version, version)))
                start_revert(version[0] ? "运行版本与安装包声明不一致" : "握手未返回可核验的版本号");
            else
                commit();
        } else if (gw_now_ms() > u.verify_until) {
            start_revert("新版本启动验证超时");
        }
    }
    publish();
}
static void step_done(disk_job *job)
{
    if (job->error)
        next_step = gw_now_ms() + 1000;
}
static void step_destroy(disk_job *job)
{
    job_busy = 0;
    free(job);
}
long long installer_step(void)
{
    pthread_mutex_lock(&lk);
    install_report s = report;
    pthread_mutex_unlock(&lk);
    long long now = gw_now_ms();
    cx_maintenance_t mode = CX_NORMAL;
    if (s.recovery_required || s.phase == U_REVERT)
        mode = CX_BLOCKED;
    else if (s.phase == U_WAIT)
        mode = CX_DRAIN;
    else if (s.phase == U_VERIFY || s.phase == U_COMMIT)
        mode = CX_TRIAL;
    if (mode != maintenance && !cx_set_maintenance(mode))
        maintenance = mode;
    if (!s.busy)
        return 0;
    if (!job_busy && now >= next_step) {
        disk_job *j = calloc(1, sizeof(*j));
        if (j) {
            *j = (disk_job){.detached = 1,
                            .deadline = now + 30000,
                            .charge = sizeof(*j),
                            .run = step_run,
                            .complete = step_done,
                            .destroy = step_destroy};
            if (disk_submit(j))
                free(j);
            else
                job_busy = 1;
        }
        next_step = now + (s.phase == U_CHECK || s.phase == U_DOWNLOAD || s.phase == U_EXTRACT ? 10 : 250);
    }
    return next_step > now ? next_step : now + 100;
}
void installer_close(void)
{
    transfer_close();
    storage_close();
    curl_global_cleanup();
}
