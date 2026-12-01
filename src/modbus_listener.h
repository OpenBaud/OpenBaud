#ifndef GW_MODBUS_LISTENER_H
#define GW_MODBUS_LISTENER_H
#include "protocol/proto_modbus.h"

typedef struct { uint32_t network, mask; } modbus_cidr;
typedef struct {
    const char *address;
    unsigned port, unit, max_connections, idle_timeout_ms;
    modbus_cidr allowed[16];size_t allowed_count;
} modbus_listener_config;
typedef struct {
    unsigned connections, peak_connections;
    uint64_t accepted, closed, refused, invalid_frames, ignored_units, timeouts, rx_bytes, tx_bytes;
} modbus_listener_stats;
typedef struct modbus_listener modbus_listener;
/* All calls, including creation/destruction, belong to one network event owner.
 * The returned epoll fd can be polled by that owner without creating a thread. */
int modbus_listener_cidr(const char *, modbus_cidr *);
modbus_listener *modbus_listener_new(const modbus_listener_config *, pc_modbus *,
                                     uint64_t now_ms, char *error, size_t error_size);
int modbus_listener_fd(const modbus_listener *);
int modbus_listener_poll(modbus_listener *, uint64_t now_ms, uint64_t epoch_ms);
modbus_listener_stats modbus_listener_snapshot(const modbus_listener *);
void modbus_listener_free(modbus_listener *);
void modbus_listener_write_complete(modbus_listener *,uint64_t,unsigned,uint64_t);
#endif
