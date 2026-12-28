#ifndef GW_PLUGIN_JSON_PATH_H
#define GW_PLUGIN_JSON_PATH_H
#include "cJSON.h"
#include <stdlib.h>
#include <string.h>
/* Field path into a JSON message: "data.temp", "values[0].v", "[2]"; "" is the whole message. */
static int path_valid(const char *path)
{
    const char *s=path;
    if (strlen(path)>128) return 0;
    while (*s) {
        if (*s=='[') { const char *d=s+1;while (*d>='0'&&*d<='9') d++;if (d==s+1||d-s>8||*d!=']') return 0;s=d+1; }
        else { size_t n=strcspn(s,".[]");if (!n) return 0;s+=n; }
        if (*s=='.') { s++;if (!*s||*s=='.'||*s=='[') return 0; }
        else if (*s&&*s!='[') return 0;
    }
    return 1;
}
static const cJSON *path_get(const cJSON *at,const char *path)
{
    char key[129];const char *s=path;
    while (at&&*s) {
        if (*s=='[') { char *end;long i=strtol(s+1,&end,10);at=cJSON_IsArray(at)?cJSON_GetArrayItem(at,(int)i):NULL;s=end+1; }
        else { size_t n=strcspn(s,".[");memcpy(key,s,n);key[n]=0;at=cJSON_IsObject(at)?cJSON_GetObjectItemCaseSensitive(at,key):NULL;s+=n; }
        if (*s=='.') s++;
    }
    return at;
}
#endif
