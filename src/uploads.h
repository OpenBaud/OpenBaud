#ifndef GW_UPLOADS_H
#define GW_UPLOADS_H
#include "gw.h"
#define GW_FILE_MAX (10u * 1024u * 1024u)
#define GW_FILES_TOTAL_MAX (20u * 1024u * 1024u)
#define GW_FILE_CHUNK (48u * 1024u)
#define GW_FILES_MAX 5
typedef struct {
    char id[33], name[256], mime[64], path[512];
    char data_id[33], sha256[65];
    size_t size;
    int image;
} gw_file;
/* All upload storage belongs to the disk worker; no user-provided filesystem paths. */
int uploads_create(const cJSON *request, cJSON **result);
int uploads_chunk(const char *id, size_t offset, const void *bytes, size_t length, cJSON **result);
int uploads_finish(const char *id, cJSON **result);
int uploads_remove(const char *id);
int uploads_get(const char *id, gw_file *file);
int uploads_pin(const char *id);
int uploads_open(const char *id, gw_file *file);
int uploads_from_path(const char *path, gw_file *file);
cJSON *uploads_json(const gw_file *file);
cJSON *uploads_limits(void);
char *uploads_context(const gw_file *files, int count);
char *uploads_title(const char *preview);
int uploads_image_input(void);
void uploads_tick(void);
void uploads_destroy(void);
const char *uploads_error(int status);
/* Generated results: bounded persistent catalog, storage-worker owned. */
int uploads_results(const char *thread, cJSON **result);
int uploads_publish(const char *thread, const cJSON *request, cJSON **result);
/* Shared library and durable usage records; storage owner only. */
int uploads_library(const cJSON *request, cJSON **result);
int uploads_reference(const char *id, const char *kind, const char *owner, const char *title);
int uploads_add_thread_reference(const char *id, const char *thread, int *added);
int uploads_remove_thread_reference(const char *id, const char *thread);
int uploads_release_owner(const char *kind, const char *owner);
/* Confirmed conversation deletion receipts, all on the disk owner. */
int uploads_record_thread_delete(const char *thread);
int uploads_prepare_thread_delete(void);
int uploads_release_thread(const char *thread);
void uploads_retry_thread_cleanup(void);
void uploads_thread_cleanup_related(int (*release)(const char *));
/* Resolve current task usage without turning historical references into leases. */
void uploads_task_usage(int (*in_use)(const char *owner));
int uploads_import_material(const char *path, const char *name, const char *mime, gw_file *file);
#endif
