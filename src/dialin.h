#ifndef GW_DIALIN_H
#define GW_DIALIN_H
/* Modbus RTU dial-in engine (docs/94): devices connect to the gateway, send a fixed-length
 * registration packet per port and are then polled with raw RTU frames. One epoll thread owns
 * every listener and connection; devices are attached by their plugin instances and results come
 * back through a queue that the plugin runtime drains. */
#include "gw.h"
#include <stddef.h>
#include <stdint.h>

#define DIALIN_BLOCKS 32
#define DIALIN_REG_MAX 256
#define DIALIN_HEARTBEAT_MAX 64
#define DIALIN_GROUP_MAX 32
#define DIALIN_DATA_MAX 250

typedef struct { unsigned char fc; unsigned short address, quantity; } dialin_block;
typedef struct {
    void *owner; uint64_t token;               /* echoed in every result for this device */
    unsigned port, unit, poll_ms, timeout_ms;
    unsigned char reg[DIALIN_REG_MAX]; size_t reg_len;
    unsigned char heartbeat[DIALIN_HEARTBEAT_MAX]; size_t heartbeat_len;
    size_t blocks; dialin_block block[DIALIN_BLOCKS];
} dialin_device;

enum dialin_kind { DIALIN_CYCLE = 1, DIALIN_ONLINE, DIALIN_OFFLINE, DIALIN_HEARTBEAT_SEEN, DIALIN_WRITE_SENT, DIALIN_WRITE_DONE, DIALIN_PORT };
enum dialin_block_state { DIALIN_READ_OK, DIALIN_READ_TIMEOUT, DIALIN_READ_EXCEPTION, DIALIN_READ_SKIPPED, DIALIN_READ_LOST };
typedef struct {
    unsigned char state, code; unsigned short size;
    uint64_t mono_ms, wall_ms;
    unsigned char data[DIALIN_DATA_MAX];
} dialin_block_result;
typedef struct dialin_result {
    struct dialin_result *next;
    void *owner; uint64_t token;
    int kind;
    char text[96];                             /* ONLINE: peer address; OFFLINE: reason; PORT: error or "" */
    uint64_t wall_ms;
    uint64_t write_id; int delivery; unsigned code;
    size_t blocks; dialin_block_result block[];
} dialin_result;

int dialin_start(int notify);                 /* notify: eventfd woken when results start to wait */
void dialin_stop(void);
uint64_t dialin_token(void);
dialin_result *dialin_take(void);              /* caller frees with free() */
int dialin_attach(const dialin_device *);
void dialin_detach(uint64_t token);
/* pdu = function code + data (no unit, no CRC), at most 134 bytes */
int dialin_write(uint64_t token, uint64_t id, const unsigned char *pdu, size_t size);
int dialin_cancel(uint64_t token, uint64_t id); /* enqueue only; WRITE_DONE carries the outcome */
cJSON *dialin_status(unsigned port);           /* 0 = every port */

/* Pure helpers, exported for tests. */
int dialin_bytes(const char *text, unsigned char *out, size_t cap);   /* "hex:41 42" or UTF-8 text; -1 invalid */
typedef struct { unsigned char unit, fc; unsigned short quantity; int write; unsigned char echo[4]; } dialin_expect;
enum dialin_frame_kind { DIALIN_NEED, DIALIN_FRAME_HEARTBEAT, DIALIN_RESPONSE, DIALIN_EXCEPTION, DIALIN_VIOLATION };
int dialin_frame(const dialin_expect *pending, const unsigned char *b, size_t used,
                 const unsigned char *heartbeat, size_t heartbeat_len, size_t *size, const char **why);
unsigned dialin_crc(const unsigned char *b, size_t size);
#endif
