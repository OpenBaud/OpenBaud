/* Synthetic signing authority: never uses target keys or changes target files. */
#include "lanbridge_config.h"
#include "recovery.h"
#include <assert.h>
#include <openssl/evp.h>
#include <sys/stat.h>

int main(int argc, char **argv)
{
    assert(argc == 2);
    char boot[64];
    assert(!lb_boot_id(boot) && *boot); /* Exercise real procfs, whose st_size is zero. */
    unsigned char seed[32] = {7}, public[32], signature[64], hub[32] = {9};
    size_t size = 32; char pub64[45], hub64[45], sig64[89], path[1024];
    EVP_PKEY *key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, seed, sizeof(seed));
    assert(key && EVP_PKEY_get_raw_public_key(key, public, &size) == 1);
    EVP_EncodeBlock((unsigned char *)pub64, public, 32);
    EVP_EncodeBlock((unsigned char *)hub64, hub, 32);
    char canonical[2048]; snprintf(canonical, sizeof(canonical),
        "lanbridge-provision-v1\ngateway\ntest-site\n42\n100.64.42.2/24\n\n%s\nhub.example:51820\n100.64.0.1\n100.64.0.0/10\n25", hub64);
    EVP_MD_CTX *ctx = EVP_MD_CTX_new(); size = sizeof(signature);
    assert(ctx && EVP_DigestSignInit(ctx, NULL, NULL, NULL, key) == 1 &&
           EVP_DigestSign(ctx, signature, &size, (unsigned char *)canonical, strlen(canonical)) == 1);
    EVP_EncodeBlock((unsigned char *)sig64, signature, 64);
    EVP_MD_CTX_free(ctx);
    cJSON *package = cJSON_CreateObject();
    cJSON_AddStringToObject(package, "role", "gateway"); cJSON_AddStringToObject(package, "site", "test-site");
    cJSON_AddNumberToObject(package, "site_id", 42); cJSON_AddStringToObject(package, "address", "100.64.42.2/24");
    cJSON_AddNullToObject(package, "tap_ip"); cJSON_AddStringToObject(package, "hub_pubkey", hub64);
    cJSON_AddStringToObject(package, "hub_endpoint", "hub.example:51820"); cJSON_AddStringToObject(package, "hub_inner_ip", "100.64.0.1");
    cJSON_AddStringToObject(package, "allowed_ips", "100.64.0.0/10"); cJSON_AddNumberToObject(package, "keepalive", 25);
    cJSON_AddStringToObject(package, "sig", sig64);
    lb_trust trust = {0}; strcpy(trust.hub_key, hub64); strcpy(trust.signing_key, pub64);
    lb_config config = {0}, parsed;
    assert(lb_assignment(package, &trust, &config) == 0 && config.site == 42);
    /* Valid signature over a prefix the native network cannot apply. */
    char *prefix = strstr(canonical, "/24"); assert(prefix);
    memcpy(prefix, "/32", 3);
    ctx = EVP_MD_CTX_new(); size = sizeof(signature);
    assert(ctx && EVP_DigestSignInit(ctx, NULL, NULL, NULL, key) == 1 &&
           EVP_DigestSign(ctx, signature, &size, (unsigned char *)canonical, strlen(canonical)) == 1);
    char other_sig[89]; EVP_EncodeBlock((unsigned char *)other_sig, signature, 64);
    EVP_MD_CTX_free(ctx); EVP_PKEY_free(key);
    cJSON *other = cJSON_Duplicate(package, 1); assert(other);
    cJSON_SetValuestring(cJSON_GetObjectItem(other, "address"), "100.64.42.2/32");
    cJSON_SetValuestring(cJSON_GetObjectItem(other, "sig"), other_sig);
    assert(lb_assignment(other, &trust, &parsed)); cJSON_Delete(other);
    char *text = lb_config_text(&config); assert(text && !lb_config_parse(text, &parsed));
    assert(parsed.site == config.site && !strcmp(parsed.address, "100.64.42.2"));
    char *bad; assert(asprintf(&bad, "%sSITE_ID=43\n", text) > 0);
    assert(lb_config_parse(bad, &parsed)); free(bad);
    cJSON_SetNumberValue(cJSON_GetObjectItem(package, "site_id"), 43);
    assert(lb_assignment(package, &trust, &parsed)); cJSON_SetNumberValue(cJSON_GetObjectItem(package, "site_id"), 42);
    cJSON_AddStringToObject(package, "sig", sig64); assert(lb_assignment(package, &trust, &parsed));
    cJSON_DeleteItemFromObjectCaseSensitive(package, "sig");
    char *padding = malloc(LB_CONFIG_MAX + 1); assert(padding);
    memset(padding, 'x', LB_CONFIG_MAX); padding[LB_CONFIG_MAX] = 0;
    cJSON_AddStringToObject(package, "padding", padding); free(padding);
    assert(lb_assignment(package, &trust, &parsed)); cJSON_DeleteItemFromObjectCaseSensitive(package, "padding");
    cJSON *options = cJSON_Parse("{\"port\":\"eth1;touch /tmp/x\"}");
    assert(lb_config_local(&parsed, options)); cJSON_Delete(options);
    assert(!lb_cidr("127.0.0.1/24") && !lb_cidr("224.0.0.1/24") && !lb_cidr("192.168.2.0/24"));
    assert(lb_cidr("192.168.2.1/24") && lb_cidr("192.168.2.1/32"));
    snprintf(path, sizeof(path), "%s/package.json", argv[1]); char *json = cJSON_PrintUnformatted(package);
    assert(json && !setup_write_file(path, json, strlen(json), 0600)); free(json); cJSON_Delete(package);
    snprintf(path, sizeof(path), "%s/gateway.conf", argv[1]); assert(!setup_write_file(path, text, strlen(text), 0600)); free(text);
    char script[2048]; snprintf(script, sizeof(script),
        "{\"schema\":1,\"hubPublicKey\":\"%s\",\"signingPublicKey\":\"%s\",\"provisionUrl\":\"https://hub.example/provision\"}", hub64, pub64);
    snprintf(path, sizeof(path), "%s/trust.json", argv[1]);
    assert(!setup_write_file(path,"[1,2]",5,0600) && lb_trust_read(path,&trust));
    assert(!setup_write_file(path,"{\"schema\":1,\"schema\":1}",23,0600) && lb_trust_read(path,&trust));
    assert(!setup_write_file(path, script, strlen(script), 0600));
    assert(!lb_trust_read(path, &trust));
    char identity[45], again[45]; assert(!lb_identity(argv[1], 1, identity)); assert(!lb_identity(argv[1], 0, again));
    assert(!strcmp(identity, again));
    snprintf(path, sizeof(path), "%s/wg.key", argv[1]); struct stat st; assert(!stat(path, &st) && (st.st_mode & 0777) == 0600);
    puts("PASS LAN Bridge strict parser, canonical Ed25519 tamper rejection, address validation and stable X25519 identity");
    return 0;
}
