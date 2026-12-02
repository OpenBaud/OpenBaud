/* Strict data parsing and the existing lanbridge-provision-v1 signature contract.
 * No configuration is sourced as shell code. Private keys never enter JSON. */
#include "lanbridge_config.h"
#include "recovery.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <sys/stat.h>
#include <fcntl.h>
#include "device.h"

static const char *string(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static int copy(char *out, size_t capacity, const char *value)
{
    size_t n = strlen(value);
    if (n >= capacity) return -1;
    memcpy(out, value, n + 1); return 0;
}
static int number(const char *s, unsigned low, unsigned high, unsigned *out)
{
    if (!*s || strspn(s, "0123456789") != strlen(s)) return -1;
    errno = 0; char *end; unsigned long n = strtoul(s, &end, 10);
    if (errno || *end || n < low || n > high) return -1;
    *out = (unsigned)n; return 0;
}
static int base64(const char *s, unsigned char *out, size_t length)
{
    size_t n = strlen(s); unsigned char data[128] = {0};
    if (n != 4 * ((length + 2) / 3) || n >= sizeof(data) ||
        strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") != n) return -1;
    int used = EVP_DecodeBlock(data, (const unsigned char *)s, (int)n);
    if (used < 0) return -1;
    if (n && s[n - 1] == '=') used--;
    if (n > 1 && s[n - 2] == '=') used--;
    char canonical[172]; EVP_EncodeBlock((unsigned char *)canonical, data, (int)length);
    if (used != (int)length || strcmp(canonical, s)) { OPENSSL_cleanse(data, sizeof(data)); return -1; }
    memcpy(out, data, length); OPENSSL_cleanse(data, sizeof(data)); return 0;
}
int lb_ipv4(const char *address)
{
    struct in_addr a;
    if (inet_pton(AF_INET, address, &a) != 1) return 0;
    uint32_t n = ntohl(a.s_addr);
    return (n >> 24) != 0 && (n >> 24) != 127 && (n >> 28) < 14;
}
int lb_cidr(const char *address)
{
    char text[32]; if (copy(text, sizeof(text), address)) return 0;
    char *slash = strchr(text, '/'); unsigned prefix;
    if (!slash) return 0;
    *slash++ = 0;
    if (!lb_ipv4(text) || number(slash, 1, 32, &prefix)) return 0;
    struct in_addr a; inet_pton(AF_INET, text, &a);
    uint32_t host = ntohl(a.s_addr), mask = UINT32_MAX << (32 - prefix);
    return prefix >= 31 || ((host & ~mask) && (host & ~mask) != ~mask);
}
static int private_ip(const char *address)
{
    struct in_addr a; if (inet_pton(AF_INET, address, &a) != 1) return 0;
    uint32_t n = ntohl(a.s_addr);
    return (n >> 24) == 10 || (n >> 20) == 0xac1 || (n >> 16) == 0xc0a8 || (n >> 22) == 0x191;
}
static int endpoint(const char *s)
{
    const char *colon = strrchr(s, ':'); unsigned port;
    if (!colon || colon == s || colon - s > 253 || number(colon + 1, 1, 65535, &port)) return 0;
    if (!isalnum((unsigned char)s[0]) || !isalnum((unsigned char)colon[-1])) return 0;
    for (const char *p = s; p < colon; p++) if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-') return 0;
    return 1;
}
static int port_name(const char *s)
{
    return strlen(s) < 16 && (!*s || isalnum((unsigned char)s[0])) &&
        strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == strlen(s);
}
static int valid(const lb_config *c)
{
    unsigned char key[32];
    return c->site >= 1 && c->site <= 16382 && private_ip(c->address) && private_ip(c->hub_address) &&
        strcmp(c->address, c->hub_address) && endpoint(c->endpoint) && !base64(c->hub_key, key, 32) &&
        c->keepalive <= 3600 && c->listen >= 1 && c->listen <= 65535 && port_name(c->port) &&
        (!*c->lan_address || lb_cidr(c->lan_address)) &&
        (!strcmp(c->implementation, "kernel") || !strcmp(c->implementation, "auto"));
}
static int boolean(const char *s, int *out)
{
    if (strcmp(s, "yes") && strcmp(s, "no")) return -1;
    *out = !strcmp(s, "yes"); return 0;
}
int lb_config_parse(const char *text, lb_config *out)
{
    if (!text || strlen(text) > LB_CONFIG_MAX) return -1;
    lb_config c = {.listen = 51820, .keepalive = 25, .bridge = 1, .dhcp = 1};
    strcpy(c.implementation, "auto");
    char *data = strdup(text); if (!data) return -1;
    unsigned seen = 0; int bad = 0; char *save;
    const char *keys[] = {"SITE_ID", "WG_INNER_IP", "HUB_ENDPOINT", "HUB_PUBKEY", "HUB_WG_INNER",
        "KEEPALIVE", "LAN_BRIDGE", "LAN_IF", "DHCP_ON_BRIDGE", "GW_LAN_IP", "WG_LISTEN_PORT", "WG_IMPL"};
    for (char *line = strtok_r(data, "\n", &save); line && !bad; line = strtok_r(NULL, "\n", &save)) {
        while (*line == ' ' || *line == '\t') line++;
        if (!*line || *line == '#') continue;
        char *equal = strchr(line, '='); if (!equal) { bad = 1; break; }
        *equal++ = 0; char *end = line + strlen(line);
        while (end > line && isspace((unsigned char)end[-1])) *--end = 0;
        while (*equal == ' ' || *equal == '\t') equal++;
        end = equal + strlen(equal); while (end > equal && isspace((unsigned char)end[-1])) *--end = 0;
        if ((*equal == '\'' || *equal == '"') && end > equal + 1 && end[-1] == *equal) { equal++; *--end = 0; }
        unsigned i; for (i = 0; i < sizeof(keys) / sizeof(*keys); i++) if (!strcmp(line, keys[i])) break;
        if (i == sizeof(keys) / sizeof(*keys) || (seen & (1u << i))) { bad = 1; break; }
        seen |= 1u << i;
        switch (i) {
        case 0: bad = number(equal, 1, 16382, &c.site); break;
        case 1: bad = copy(c.address, sizeof(c.address), equal); break;
        case 2: bad = copy(c.endpoint, sizeof(c.endpoint), equal); break;
        case 3: bad = copy(c.hub_key, sizeof(c.hub_key), equal); break;
        case 4: bad = copy(c.hub_address, sizeof(c.hub_address), equal); break;
        case 5: bad = number(equal, 0, 3600, &c.keepalive); break;
        case 6: bad = boolean(equal, &c.bridge); break;
        case 7: bad = copy(c.port, sizeof(c.port), equal); break;
        case 8: bad = boolean(equal, &c.dhcp); break;
        case 9:
            bad = copy(c.lan_address, sizeof(c.lan_address), equal);
            if (!bad && *equal && !strchr(equal, '/') && lb_ipv4(equal))
                snprintf(c.lan_address, sizeof(c.lan_address), "%s/32", equal);
            break;
        case 10: bad = number(equal, 1, 65535, &c.listen); break;
        case 11: bad = copy(c.implementation, sizeof(c.implementation), equal); break;
        }
    }
    free(data); if (bad || !valid(&c)) return -1;
    *out = c; return 0;
}
char *lb_config_text(const lb_config *c)
{
    if (!valid(c)) return NULL;
    char *s = NULL;
    if (asprintf(&s, "# Managed through gw-agent LAN Bridge settings.\nLAN_BRIDGE=%s\nLAN_IF=%s\n"
        "DHCP_ON_BRIDGE=%s\nGW_LAN_IP=%s\nWG_IMPL=kernel\nSITE_ID=%u\nWG_INNER_IP=%s\n"
        "HUB_ENDPOINT=%s\nHUB_PUBKEY=%s\nHUB_WG_INNER=%s\nKEEPALIVE=%u\nWG_LISTEN_PORT=%u\n",
        c->bridge ? "yes" : "no", c->port, c->dhcp ? "yes" : "no", c->lan_address,
        c->site, c->address, c->endpoint, c->hub_key, c->hub_address, c->keepalive, c->listen) < 0) return NULL;
    return s;
}
int lb_config_local(lb_config *c, const cJSON *request)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(request, "port");
    if (v) {
        if (!cJSON_IsString(v) || !port_name(v->valuestring) || copy(c->port, sizeof(c->port), v->valuestring)) return -1;
        c->bridge = !!*c->port;
    }
    v = cJSON_GetObjectItemCaseSensitive(request, "addressMode");
    if (v) {
        if (!cJSON_IsString(v) || (strcmp(v->valuestring, "none") && strcmp(v->valuestring, "static"))) return -1;
        c->dhcp = 0; c->lan_address[0] = 0;
        if (!strcmp(v->valuestring, "static")) {
            const char *address = string(request, "address");
            if (!lb_cidr(address) || copy(c->lan_address, sizeof(c->lan_address), address)) return -1;
        }
    }
    strcpy(c->implementation, "kernel"); return 0;
}
int lb_trust_read(const char *path, lb_trust *out)
{
    char *data = setup_read_file(path, 4096); if (!data) return -1;
    cJSON *o = gw_json_parse(data, strlen(data)); free(data);
    if (!cJSON_IsObject(o)) { cJSON_Delete(o); return -1; }
    lb_trust t = {0}; unsigned char key[32]; int bad = 0;
    const cJSON *a, *b;
    cJSON_ArrayForEach(a, o) for (b = a->next; b; b = b->next)
        if (!strcmp(a->string, b->string)) bad = 1;
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(o, "schema");
    bad |= !cJSON_IsNumber(schema) || schema->valuedouble != 1 || cJSON_GetArraySize(o) != 4;
    bad |= copy(t.hub_key, sizeof(t.hub_key), string(o,"hubPublicKey"));
    bad |= copy(t.signing_key, sizeof(t.signing_key), string(o,"signingPublicKey"));
    bad |= copy(t.url, sizeof(t.url), string(o,"provisionUrl"));
    bad |= base64(t.hub_key,key,32) || base64(t.signing_key,key,32) ||
        (strncmp(t.url,"http://",7) && strncmp(t.url,"https://",8)) || strpbrk(t.url,"\r\n \t\"'#") != NULL;
    cJSON_Delete(o); if (bad) return -1;
    *out=t; return 0;
}
static int scalar(const cJSON *o, const char *key, char *out, size_t size, int nullable)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (cJSON_IsString(v)) return copy(out, size, v->valuestring);
    if (cJSON_IsNumber(v) && v->valuedouble >= 0 && v->valuedouble <= 16777215 && v->valuedouble == v->valueint) {
        snprintf(out, size, "%d", v->valueint); return 0;
    }
    if (nullable && cJSON_IsNull(v)) { *out = 0; return 0; }
    return -1;
}
int lb_assignment(const cJSON *package, const lb_trust *trust, lb_config *config)
{
    if (!cJSON_IsObject(package) || cJSON_GetArraySize(package) > 32) return -1;
    char *encoded = cJSON_PrintUnformatted(package);
    int oversized = !encoded || strlen(encoded) > LB_CONFIG_MAX;
    free(encoded); if (oversized) return -1;
    const cJSON *a, *b;
    cJSON_ArrayForEach(a, package) for (b = a->next; b; b = b->next)
        if (!strcmp(a->string, b->string)) return -1;
    const char *keys[] = {"role", "site", "site_id", "address", "tap_ip", "hub_pubkey", "hub_endpoint", "hub_inner_ip", "allowed_ips", "keepalive"};
    char v[10][512], canonical[6000] = "lanbridge-provision-v1";
    for (int i = 0; i < 10; i++) {
        if (scalar(package, keys[i], v[i], sizeof(v[i]), i == 4) || strpbrk(v[i], "\r\n")) return -1;
        strcat(canonical, "\n"); strcat(canonical, v[i]);
    }
    unsigned char pub[32], sig[64];
    if (strcmp(v[0], "gateway") || strcmp(v[5], trust->hub_key) || *v[4] ||
        strcmp(v[8], "100.64.0.0/10") || base64(trust->signing_key, pub, 32) ||
        base64(string(package, "sig"), sig, 64)) return -1;
    EVP_PKEY *key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, pub, sizeof(pub));
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int verified = ctx && key && EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, key) == 1 &&
        EVP_DigestVerify(ctx, sig, sizeof(sig), (unsigned char *)canonical, strlen(canonical)) == 1;
    EVP_MD_CTX_free(ctx); EVP_PKEY_free(key); if (!verified || !lb_cidr(v[3])) return -1;
    /* The native tunnel and the legacy configuration both use a /24. */
    char *slash = strchr(v[3], '/');
    if (strcmp(slash, "/24")) return -1;
    *slash = 0;
    lb_config c = *config;
    struct in_addr address; if (inet_pton(AF_INET, v[3], &address) != 1 || (ntohl(address.s_addr) >> 22) != 0x191) return -1;
    if (number(v[2], 1, 16382, &c.site) || number(v[9], 0, 3600, &c.keepalive) ||
        copy(c.address, sizeof(c.address), v[3]) || copy(c.hub_key, sizeof(c.hub_key), v[5]) ||
        copy(c.endpoint, sizeof(c.endpoint), v[6]) || copy(c.hub_address, sizeof(c.hub_address), v[7])) return -1;
    if (!c.listen) c.listen = 51820;
    strcpy(c.implementation, "kernel"); if (!valid(&c)) return -1;
    *config = c; return 0;
}
void lb_digest(const char *text, char out[65])
{
    unsigned char hash[32]; SHA256((const unsigned char *)text, strlen(text), hash);
    for (unsigned i = 0; i < sizeof(hash); i++) snprintf(out + i * 2, 3, "%02x", hash[i]);
}
int lb_identity(const char *directory, int create, char public_key[45])
{
    char path[600]; snprintf(path, sizeof(path), "%s/wg.key", directory);
    int lock = -1;
    if (create) {
        snprintf(path,sizeof(path),"%s/gw-identity.lock",directory); lock=device_lock(path);
        if (lock<0) return -1;
        snprintf(path,sizeof(path),"%s/wg.key",directory);
    }
    char *text = setup_read_file(path, 128); unsigned char secret[32] = {0}, pub[32]; int result = -1;
    if (text) {
        text[strcspn(text, "\r\n")] = 0;
        if (base64(text, secret, 32)) goto done;
    } else {
        if (!create || errno != ENOENT || RAND_bytes(secret, sizeof(secret)) != 1) goto done;
        secret[0] &= 248; secret[31] &= 127; secret[31] |= 64;
        char encoded[46]; EVP_EncodeBlock((unsigned char *)encoded, secret, sizeof(secret));
        encoded[44] = '\n'; encoded[45] = 0;
        if (setup_write_file(path, encoded, 45, 0600)) { OPENSSL_cleanse(encoded, sizeof(encoded)); goto done; }
        OPENSSL_cleanse(encoded, sizeof(encoded));
    }
    EVP_PKEY *key = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, secret, sizeof(secret));
    size_t size = sizeof(pub); int ok = key && EVP_PKEY_get_raw_public_key(key, pub, &size) == 1 && size == sizeof(pub);
    EVP_PKEY_free(key); if (!ok) goto done;
    EVP_EncodeBlock((unsigned char *)public_key, pub, sizeof(pub));
    if (create) {
        char encoded[46]; snprintf(encoded, sizeof(encoded), "%s\n", public_key);
        snprintf(path, sizeof(path), "%s/wg.pub", directory);
        if (setup_write_file(path, encoded, strlen(encoded), 0644)) goto done;
    }
    result = 0;
done:
    if (text) { OPENSSL_cleanse(text, strlen(text)); free(text); }
    OPENSSL_cleanse(secret, sizeof(secret)); if (lock>=0) close(lock); return result;
}
int lb_boot_id(char out[64])
{
    const char *path=getenv("GW_LANBRIDGE_BOOT_FILE");
    /* procfs reports st_size=0: the regular configuration reader is unsuitable. */
    int fd=open(path&&*path?path:"/proc/sys/kernel/random/boot_id",O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0) return -1;
    char text[128]; ssize_t n;
    do n=read(fd,text,sizeof(text)-1); while (n<0 && errno==EINTR);
    close(fd);
    if (n<=0 || n==(ssize_t)sizeof(text)-1 || memchr(text,0,(size_t)n)) return -1;
    while (n>0 && (text[n-1]=='\r' || text[n-1]=='\n')) n--;
    text[n]=0;
    if (!n || n>=64 || strspn(text,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")!=(size_t)n) return -1;
    memcpy(out,text,(size_t)n+1); return 0;
}
