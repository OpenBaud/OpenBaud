#ifndef GW_WEB_ASSETS_H
#define GW_WEB_ASSETS_H

#include <stddef.h>

typedef struct {
    const char *name;
    const char *ctype;
    const unsigned char *data;
    size_t len;
    const char *etag; /* SHA-256 computed at build time, no runtime hashing. */
} web_asset;

const web_asset *web_asset_lookup(const char *name);

#endif
