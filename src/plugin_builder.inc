/* The local builder is managed by the gateway. Its Codex cache can be pinned
 * to a different version from the source. Keep unrelated marketplaces alone. */
static const unsigned char builder_guide[] = {
#include "../.build/builder_guide.inc"
};
#define BUILDER_ID "gateway-plugin-builder"

static cJSON *builder_manifest(const char *bundle)
{
    char path[2048];
    snprintf(path, sizeof(path), "%s/.codex-plugin/plugin.json", bundle);
    cJSON *manifest = pf_json(path, 64 * 1024);
    if (strcmp(js(manifest, "name"), BUILDER_ID)) {
        cJSON_Delete(manifest);
        return NULL;
    }
    return manifest;
}

static int sync_builder_guide(const char *bundle)
{
    char dir[2048], path[2176], temp[2176];
    snprintf(dir, sizeof(dir), "%s/skills/" BUILDER_ID, bundle);
    snprintf(path, sizeof(path), "%s/SKILL.md", dir);
    struct stat st;
    if (!lstat(path, &st)) {
        if (!S_ISREG(st.st_mode)) return -1;
        if (st.st_size == (off_t)sizeof(builder_guide)) {
            size_t size;
            unsigned char *current = pf_read(path, sizeof(builder_guide), &size);
            int same = current && size == sizeof(builder_guide) && !memcmp(current, builder_guide, size);
            free(current);
            if (same) return 0;
        }
    } else if (errno != ENOENT) return -1;

    if (pf_mkdir(dir)) return -1;
    snprintf(temp, sizeof(temp), "%s/.SKILL.md.XXXXXX", dir);
    int fd = mkstemp(temp);
    if (fd < 0) return -1;
    FILE *stream = fdopen(fd, "wb");
    if (!stream) { close(fd); unlink(temp); return -1; }
    int failed = fwrite(builder_guide, 1, sizeof(builder_guide), stream) != sizeof(builder_guide)
              || fflush(stream) || fchmod(fd, 0644) || fsync(fd);
    if (fclose(stream)) failed = 1;
    if (failed || rename(temp, path)) { unlink(temp); return -1; }
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    failed = fsync(fd);
    close(fd);
    return failed;
}

static void sync_installed_builder(const cJSON *known_installed)
{
    char source[640], catalog_path[640], cache[1024];
    snprintf(source, sizeof(source), "%s/plugins/" BUILDER_ID, user_home);
    cJSON *manifest = builder_manifest(source);
    if (manifest && sync_builder_guide(source))
        gw_log("Unable to update gateway plugin builder source instructions");

    snprintf(catalog_path, sizeof(catalog_path), "%s/.agents/plugins/marketplace.json", user_home);
    cJSON *catalog = pf_json(catalog_path, 1024 * 1024), *entry, *reply = NULL;
    const char *market = js(catalog, "name");
    cJSON_ArrayForEach(entry, field(catalog, "plugins")) {
        const cJSON *src = field(entry, "source");
        if (!strcmp(js(entry, "name"), BUILDER_ID) && !strcmp(js(src, "source"), "local") &&
            !strcmp(js(src, "path"), "./plugins/" BUILDER_ID)) break;
    }
    if (entry && *market && strlen(market) <= 64 &&
        strspn(market, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == strlen(market)) {
        snprintf(cache, sizeof(cache), "%s/plugins/cache/%s/" BUILDER_ID, codex_home, market);
        if (!known_installed && !access(cache, F_OK) && !native("list", NULL, NULL, &reply))
            known_installed = field(reply, "installed");
        const char *version = js(manifest, "version");
        if (cJSON_IsArray(known_installed)) {
            cJSON_ArrayForEach(entry, known_installed)
                if (!strcmp(js(entry, "name"), BUILDER_ID) && !strcmp(js(entry, "marketplaceName"), market)) break;
            version = js(entry, "version");
        }
        if (*version && strlen(version) <= 64 && *version != '.' &&
            strspn(version, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-+") == strlen(version)) {
            char bundle[1200];
            snprintf(bundle, sizeof(bundle), "%s/%s", cache, version);
            cJSON *cached = builder_manifest(bundle);
            if (cached && sync_builder_guide(bundle))
                gw_log("Unable to update active gateway plugin builder cache instructions");
            cJSON_Delete(cached);
        }
    }
    cJSON_Delete(reply);
    cJSON_Delete(catalog);
    cJSON_Delete(manifest);
}
