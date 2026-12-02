#ifndef GW_API_KEYS_H
#define GW_API_KEYS_H
#include "gw.h"

/* Load before the HTTP and disk workers start. Only the disk owner mutates keys. */
void api_keys_init(void);
int api_key_matches(const char *token, size_t length);
int api_keys_action(const char *action, const cJSON *request, cJSON **result);
#endif
