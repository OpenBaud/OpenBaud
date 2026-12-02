#ifndef GW_PLUGIN_SPOOL_H
#define GW_PLUGIN_SPOOL_H
#include <stddef.h>
#include <stdint.h>
/* Messages a device could not send (MQTT northbound, docs/53): kept on disk in the order they were made
 * and handed back oldest first. One directory per device holds 1 MiB segment files and the position of
 * the oldest message not yet confirmed, so a restart resends at most the last few seconds of confirmed
 * messages (at least once, never silently lost). Over capacity the oldest segment goes; below the
 * root partition's free-space floor nothing new is kept. Owned by one thread. */
#define PLUGIN_SPOOL_MESSAGE_MAX 16384u
#define PLUGIN_SPOOL_WINDOW 32u
typedef struct plugin_spool plugin_spool;
typedef struct {
    uint64_t created_ms; unsigned qos, retain;
    const char *topic; size_t topic_size; const uint8_t *payload; size_t payload_size;
} plugin_spool_message;
typedef struct { uint64_t messages, bytes, dropped, oldest_ms, capacity; int full, error; } plugin_spool_stats;
plugin_spool *plugin_spool_open(const char *directory, uint64_t capacity_bytes);
void plugin_spool_close(plugin_spool *);
void plugin_spool_close_async(plugin_spool *); /* transfers pending writes to the spool worker */
void plugin_spool_flush_all(void); /* service shutdown, after stopping the producers */
/* 1 kept; 0 refused (too large or below the free-space floor); -1 the disk failed. */
int plugin_spool_append(plugin_spool *, const plugin_spool_message *, uint64_t now_ms);
/* The next message not yet handed out (at most PLUGIN_SPOOL_WINDOW outstanding); the topic and payload point into buffer. */
int plugin_spool_next(plugin_spool *, plugin_spool_message *, uint64_t *sequence, uint8_t *buffer, size_t size);
void plugin_spool_done(plugin_spool *, uint64_t sequence);   /* acknowledged, or written at QoS 0 */
int plugin_spool_waiting(const plugin_spool *);              /* messages not handed out yet (next may still say 0: window full) */
void plugin_spool_unget(plugin_spool *);                     /* the last one handed out could not be sent */
void plugin_spool_rewind(plugin_spool *);                    /* connection lost: outstanding ones go out again */
/* Data to disk every 5 s, position every 2 s, on a background thread; force (close) waits until it is done. */
void plugin_spool_sync(plugin_spool *, uint64_t now_ms, int force);
void plugin_spool_stats_get(plugin_spool *, plugin_spool_stats *);
int plugin_spool_remove(const char *directory);
int plugin_spool_make_dirs(const char *directory);
#endif
