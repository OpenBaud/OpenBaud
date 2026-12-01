/* Run as root in a disposable Linux test environment. Exercises actual ownership and modes. */
#include "../src/apps.c"
#include <assert.h>
int main(void)
{
    char path[] = "/tmp/gw-app-owners-XXXXXX";
    assert(mkdtemp(path));
    int root = open(path, O_RDONLY | O_DIRECTORY);
    assert(root >= 0);
    int file = openat(root, "mixed", O_CREAT | O_RDWR, 0640);
    assert(file >= 0 && !fchown(file, 65534, 65534) && !fchmod(file, 0640));
    assert(!symlinkat("mixed", root, "relative"));
    assert(!fchownat(root, "relative", 65533, 65533, AT_SYMLINK_NOFOLLOW));
    struct stat st;
    assert(!fstat(root, &st));
    cJSON *owners = cJSON_CreateObject();
    size_t count = 0;
    assert(!data_owners_walk(root, "data", owners, 0, st.st_dev, 0, &count));
    assert(!fchown(file, 0, 0) && !fchmod(file, 0600));
    assert(!fchownat(root, "relative", 0, 0, AT_SYMLINK_NOFOLLOW));
    count = 0;
    assert(!data_owners_walk(root, "data", owners, 1, st.st_dev, 0, &count));
    assert(!fstat(file, &st) && st.st_uid == 65534 && st.st_gid == 65534 && (st.st_mode & 0777) == 0640);
    assert(!fstatat(root, "relative", &st, AT_SYMLINK_NOFOLLOW) && S_ISLNK(st.st_mode) && st.st_uid == 65533);
    cJSON_Delete(owners);
    close(file);
    assert(!unlinkat(root, "relative", 0) && !unlinkat(root, "mixed", 0));
    close(root);
    assert(!rmdir(path));
    puts("PASS actual per-file ownership, modes and symlink ownership recovery");
    return 0;
}
