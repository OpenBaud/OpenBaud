/* Bounded plugin file operations. Storage worker / build CLI only. */
#include "plugin_files.h"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/sha.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <zlib.h>
extern char **environ;
#define PACKAGE_MAX (8u * 1024u * 1024u)
int pf_name(const char *name)
{
    size_t n = name ? strlen(name) : 0;
    if (!n || n > 64 || name[0] == '-' || name[0] == '.')
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9') || name[i] == '-'))
            return 0;
    return 1;
}
int pf_id(char out[33])
{
    unsigned char bytes[16];
    if (getrandom(bytes, sizeof(bytes), 0) != (ssize_t)sizeof(bytes))
        return -1;
    for (unsigned i = 0; i < 16; i++)
        snprintf(out + i * 2, 3, "%02x", bytes[i]);
    return 0;
}
void pf_hash(const void *data, size_t size, char out[65])
{
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(data, size, digest);
    for (unsigned i = 0; i < sizeof(digest); i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
}
int pf_mkdir(const char *path)
{
    char copy[PATH_MAX];
    size_t n = strlen(path);
    if (!n || n >= sizeof(copy))
        return -1;
    memcpy(copy, path, n + 1);
    for (char *p = copy + 1;; p++)
        if (*p == '/' || !*p) {
            char ch = *p;
            *p = 0;
            if (mkdir(copy, 0700) && errno != EEXIST)
                return -1;
            struct stat st;
            if (lstat(copy, &st) || !S_ISDIR(st.st_mode))
                return -1;
            *p = ch;
            if (!ch)
                break;
        }
    return 0;
}
unsigned char *pf_read(const char *path, size_t maximum, size_t *length)
{
    *length = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > maximum) {
        close(fd);
        return NULL;
    }
    size_t size = (size_t)st.st_size;
    unsigned char *data = malloc(size + 1);
    if (!data) {
        close(fd);
        return NULL;
    }
    size_t at = 0;
    while (at < size) {
        ssize_t n = read(fd, data + at, size - at);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            free(data);
            close(fd);
            return NULL;
        }
        at += (size_t)n;
    }
    close(fd);
    data[size] = 0;
    *length = size;
    return data;
}
cJSON *pf_json(const char *path, size_t max)
{
    size_t size;
    unsigned char *data = pf_read(path, max, &size);
    if (!data)
        return NULL;
    cJSON *result = gw_json_parse((char *)data, size);
    free(data);
    return result;
}
int pf_replace(const char *path, const void *bytes, size_t size)
{
    char temp[PATH_MAX], parent[PATH_MAX];
    if (snprintf(temp, sizeof(temp), "%s.tmp", path) >= (int)sizeof(temp) || strlen(path) >= sizeof(parent))
        return -1;
    strcpy(parent, path);
    char *slash = strrchr(parent, '/');
    if (!slash)
        return -1;
    *slash = 0;
    if (pf_mkdir(parent))
        return -1;
    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;
    size_t at = 0;
    while (at < size) {
        ssize_t n = write(fd, (const char *)bytes + at, size - at);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            unlink(temp);
            return -1;
        }
        at += (size_t)n;
    }
    int error = fsync(fd);
    if (close(fd))
        error = -1;
    if (error || rename(temp, path)) {
        unlink(temp);
        return -1;
    }
    fd = open(parent, O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return PF_REPLACED_UNSYNCED;
    error = fsync(fd);
    close(fd);
    return error ? PF_REPLACED_UNSYNCED : 0;
}
int pf_write(const char *path, const void *bytes, size_t size)
{
    return pf_replace(path, bytes, size) ? -1 : 0;
}
int pf_save(const char *path, const cJSON *value)
{
    char *text = cJSON_PrintUnformatted(value);
    if (!text)
        return -1;
    int error = pf_write(path, text, strlen(text));
    free(text);
    return error;
}
static int relative(const char *path)
{
    if (!*path || *path == '/' || strlen(path) > 220 || strchr(path, '\\'))
        return 0;
    for (const char *p = path; *p;) {
        const char *e = strchr(p, '/');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (!n || (n == 1 && *p == '.') || (n == 2 && !memcmp(p, "..", 2)))
            return 0;
        for (size_t i = 0; i < n; i++)
            if ((unsigned char)p[i] < 32 || p[i] == ':')
                return 0;
        if (!e)
            break;
        p = e + 1;
    }
    return 1;
}
static int remove_tree(const char *path, unsigned depth)
{
    if (depth > 8)
        return -1;
    struct stat st;
    if (lstat(path, &st))
        return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(path);
    DIR *dir = opendir(path);
    if (!dir)
        return -1;
    int result = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        char child[PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) >= (int)sizeof(child) ||
            remove_tree(child, depth + 1))
            result = -1;
    }
    closedir(dir);
    return result ? result : rmdir(path);
}
int pf_remove_tree(const char *path)
{
    return remove_tree(path, 0);
}
static int walk_copy(const char *src, const char *dst, unsigned depth, unsigned *count, size_t *total,
                     gzFile output)
{
    if (depth > 6)
        return -1;
    DIR *dir = opendir(src);
    if (!dir)
        return -1;
    struct dirent *ent;
    int error = 0;
    while ((ent = readdir(dir))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        if (!strcmp(ent->d_name, ".git") || !strcmp(ent->d_name, "node_modules"))
            continue;
        char from[PATH_MAX], to[PATH_MAX];
        if (snprintf(from, sizeof(from), "%s/%s", src, ent->d_name) >= (int)sizeof(from) ||
            snprintf(to, sizeof(to), "%s%s%s", dst, *dst ? "/" : "", ent->d_name) >= (int)sizeof(to)) {
            error = -1;
            break;
        }
        struct stat st;
        if (lstat(from, &st)) {
            error = -1;
            break;
        }
        if (S_ISDIR(st.st_mode)) {
            if ((!output && pf_mkdir(to)) || walk_copy(from, to, depth + 1, count, total, output)) {
                error = -1;
                break;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (++*count > 128 || st.st_size < 0 || (uint64_t)st.st_size > PACKAGE_MAX - *total) {
                error = -1;
                break;
            }
            size_t size;
            unsigned char *data = pf_read(from, PACKAGE_MAX - *total, &size);
            if (!data) {
                error = -1;
                break;
            }
            *total += size;
            if (output) {
                char header[512] = {0};
                size_t name = strlen(to);
                if (name >= 100 || !relative(to)) {
                    free(data);
                    error = -1;
                    break;
                }
                memcpy(header, to, name);
                snprintf(header + 100, 8, "%07o", 0600);
                snprintf(header + 108, 8, "%07o", 0);
                snprintf(header + 116, 8, "%07o", 0);
                snprintf(header + 124, 12, "%011lo", (unsigned long)size);
                snprintf(header + 136, 12, "%011o", 0);
                memset(header + 148, ' ', 8);
                header[156] = '0';
                memcpy(header + 257, "ustar", 5);
                memcpy(header + 263, "00", 2);
                unsigned checksum = 0;
                for (unsigned i = 0; i < 512; i++)
                    checksum += (unsigned char)header[i];
                snprintf(header + 148, 7, "%06o", checksum);
                header[155] = ' ';
                char pad[512] = {0};
                unsigned padding = (unsigned)((512 - size % 512) % 512);
                if (gzwrite(output, header, 512) != 512 ||
                    gzwrite(output, data, (unsigned)size) != (int)size ||
                    (padding && gzwrite(output, pad, padding) != (int)padding))
                    error = -1;
            } else if (pf_write(to, data, size))
                error = -1;
            free(data);
            if (error)
                break;
        } else {
            error = -1;
            break;
        }
    }
    closedir(dir);
    return error;
}
int pf_copy_tree(const char *from, const char *to)
{
    unsigned count = 0;
    size_t total = 0;
    if (pf_mkdir(to))
        return -1;
    return walk_copy(from, to, 0, &count, &total, NULL);
}
int pf_pack(const char *directory, const char *archive)
{
    gzFile out = gzopen(archive, "wb6");
    if (!out)
        return -1;
    unsigned count = 0;
    size_t total = 0;
    int error = walk_copy(directory, "", 0, &count, &total, out);
    char zero[1024] = {0};
    if (!error && gzwrite(out, zero, sizeof(zero)) != (int)sizeof(zero))
        error = -1;
    if (gzclose(out) != Z_OK)
        error = -1;
    if (error)
        unlink(archive);
    return error;
}
static int octal(const char *s, size_t n, size_t *out)
{
    *out = 0;
    int ended = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = s[i];
        if (ch == 0 || ch == ' ') {
            if (*out)
                ended = 1;
            continue;
        }
        if (ended || ch < '0' || ch > '7' || *out > PACKAGE_MAX)
            return -1;
        *out = *out * 8 + (ch - '0');
    }
    return 0;
}
int pf_extract(const char *archive, const char *directory)
{
    if (pf_mkdir(directory))
        return -1;
    gzFile in = gzopen(archive, "rb");
    if (!in)
        return -1;
    size_t total = 0;
    unsigned count = 0;
    int error = -1;
    char header[512];
    while (gzread(in, header, 512) == 512) {
        if (!header[0]) {
            char tail[512];
            if (gzread(in, tail, 512) == 512) {
                int zero = 1;
                for (unsigned i = 0; i < 512; i++)
                    if (header[i] || tail[i])
                        zero = 0;
                /* GNU/Python tar writers pad the final record with zero blocks. */
                for (unsigned blocks = 0; zero && blocks < 128; blocks++) {
                    int n = gzread(in, tail, sizeof(tail));
                    if (n == 0) {
                        error = 0;
                        break;
                    }
                    if (n < 0)
                        break;
                    for (int i = 0; i < n; i++)
                        if (tail[i])
                            zero = 0;
                }
            }
            break;
        }
        size_t size, expected;
        unsigned actual = 0;
        if (++count > 128 || !memchr(header, 0, 100) || header[345] || octal(header + 124, 12, &size) ||
            size > PACKAGE_MAX - total || octal(header + 148, 8, &expected))
            break;
        for (unsigned i = 0; i < 512; i++)
            actual += (i >= 148 && i < 156) ? ' ' : (unsigned char)header[i];
        if (actual != expected)
            break;
        char *name = header;
        while (!strncmp(name, "./", 2))
            name += 2;
        size_t n = strlen(name);
        while (n && name[n - 1] == '/')
            name[--n] = 0;
        if (!n && header[156] == '5')
            continue;
        if (!relative(name))
            break;
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%s", directory, name) >= (int)sizeof(path))
            break;
        if (header[156] == '5') {
            if (size || pf_mkdir(path))
                break;
            continue;
        }
        if (header[156] && header[156] != '0')
            break;
        struct stat st;
        if (!lstat(path, &st))
            break;
        size_t padded = (size + 511) & ~(size_t)511;
        unsigned char *data = malloc(padded ? padded : 1);
        if (!data)
            break;
        if ((padded && gzread(in, data, (unsigned)padded) != (int)padded) || pf_write(path, data, size)) {
            free(data);
            break;
        }
        free(data);
        total += size;
    }
    if (gzclose(in) != Z_OK)
        error = -1;
    return error;
}
int pf_run(char *const argv[], const char *cwd, char **output, size_t limit, int timeout_ms, int merge_stderr)
{
    *output = NULL;
    int p[2];
    if (pipe2(p, O_CLOEXEC))
        return -1;
    if (fcntl(p[0], F_SETFL, O_NONBLOCK)) {
        close(p[0]);
        close(p[1]);
        return -1;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, p[1], STDOUT_FILENO);
    if (merge_stderr)
        posix_spawn_file_actions_adddup2(&actions, p[1], STDERR_FILENO);
    else
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addclose(&actions, p[0]);
    posix_spawn_file_actions_addclose(&actions, p[1]);
    if (cwd)
        posix_spawn_file_actions_addchdir_np(&actions, cwd);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t empty;
    sigemptyset(&empty);
    posix_spawnattr_setsigmask(&attr, &empty);
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP);
    pid_t pid;
    int status = posix_spawnp(&pid, argv[0], &actions, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(p[1]);
    if (status) {
        close(p[0]);
        return -1;
    }
    char *buf = malloc(limit + 1);
    size_t used = 0;
    long long deadline = gw_now_ms() + timeout_ms;
    int done = 0, error = 0;
    if (!buf)
        error = 1;
    while (!error && !done) {
        long long left = deadline - gw_now_ms();
        if (left <= 0) {
            error = 1;
            break;
        }
        struct pollfd fd = {p[0], POLLIN, 0};
        int wait = (int)(left > 100 ? 100 : left);
        if (poll(&fd, 1, wait) < 0 && errno != EINTR) {
            error = 1;
            break;
        }
        for (unsigned budget = 0; budget < 16; budget++) {
            if (used == limit) {
                error = 1;
                break;
            }
            ssize_t n = read(p[0], buf + used, limit - used);
            if (n > 0)
                used += (size_t)n;
            else if (n == 0) {
                done = 1;
                break;
            } else if (errno != EINTR)
                break;
        }
    }
    close(p[0]);
    int child_status = 0;
    pid_t reaped = waitpid(pid, &child_status, WNOHANG);
    while (reaped == 0 && !error && gw_now_ms() < deadline) {
        struct pollfd none = {-1, 0, 0};
        poll(&none, 0, 10);
        reaped = waitpid(pid, &child_status, WNOHANG);
    }
    if (reaped == 0) {
        kill(-pid, SIGKILL);
        while (waitpid(pid, &child_status, 0) < 0 && errno == EINTR) {
        }
        error = 1;
    }
    if (!buf)
        return -1;
    buf[used] = 0;
    *output = buf;
    return error || reaped < 0 || !WIFEXITED(child_status) ? -1 : WEXITSTATUS(child_status);
}
