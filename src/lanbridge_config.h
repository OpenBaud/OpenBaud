#ifndef GW_LANBRIDGE_CONFIG_H
#define GW_LANBRIDGE_CONFIG_H
#include "gw.h"
#define LB_CONFIG_MAX 16384
typedef struct {
    unsigned site, keepalive, listen;
    int bridge, dhcp;
    char address[16], hub_address[16], endpoint[256], hub_key[45];
    char port[16], lan_address[20], implementation[8];
} lb_config;
typedef struct { char hub_key[45], signing_key[45], url[512]; } lb_trust;
int lb_config_parse(const char *text, lb_config *out);
char *lb_config_text(const lb_config *config);
int lb_config_local(lb_config *config, const cJSON *request);
int lb_trust_read(const char *script, lb_trust *out);
int lb_assignment(const cJSON *package, const lb_trust *trust, lb_config *config);
int lb_identity(const char *directory, int create, char public_key[45]);
int lb_ipv4(const char *address);
int lb_cidr(const char *address);
void lb_digest(const char *text, char out[65]);
int lb_boot_id(char out[64]);
#endif
