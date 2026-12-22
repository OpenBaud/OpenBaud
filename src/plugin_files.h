#ifndef GW_PLUGIN_FILES_H
#define GW_PLUGIN_FILES_H
#include "gw.h"
int pf_name(const char *);
int pf_mkdir(const char *);
unsigned char *pf_read(const char *, size_t, size_t *);
cJSON *pf_json(const char *, size_t);
/* rename succeeded, but durability of the directory entry is unconfirmed. */
enum { PF_REPLACED_UNSYNCED = -2 };
int pf_replace(const char *, const void *, size_t);
int pf_write(const char *, const void *, size_t);
int pf_save(const char *, const cJSON *);
int pf_copy_tree(const char *, const char *);
int pf_remove_tree(const char *); /* private staging directories only; no symlink traversal */
int pf_extract(const char *, const char *);
int pf_pack(const char *, const char *);
int pf_run(char *const[], const char *, char **, size_t, int, int);
void pf_hash(const void *, size_t, char[65]);
int pf_id(char[33]);
#endif
