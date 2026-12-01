#ifndef PC_MODBUS_H
#define PC_MODBUS_H
#include "proto_value.h"

#define PC_MODBUS_PDU_MAX 253u
#define PC_MODBUS_ADU_MAX 260u
enum pc_modbus_area { PC_MODBUS_COIL, PC_MODBUS_DISCRETE, PC_MODBUS_HOLDING, PC_MODBUS_INPUT };
enum pc_modbus_order { PC_MODBUS_AB, PC_MODBUS_BA, PC_MODBUS_ABCD,
                       PC_MODBUS_BADC, PC_MODBUS_CDAB, PC_MODBUS_DCBA };
typedef struct {
    char key[49];
    enum pc_modbus_area area;
    enum pc_value_type type;
    enum pc_modbus_order order;
    unsigned address, writable, external;
    double initial;
} pc_modbus_point;
typedef struct {
    uint64_t requests, reads, writes, exceptions, last_write_ms;
    unsigned last_exception;
} pc_modbus_stats;
typedef struct pc_modbus pc_modbus;
typedef int (*pc_modbus_lookup)(void *, size_t point_index, pc_value *);
typedef int (*pc_modbus_writer)(void *,const size_t *,const double *,size_t,uint64_t *);
#define PC_MODBUS_PENDING ((size_t)-1)
/* Immutable mappings; all access is on a single event owner. No sockets/JSON. */
pc_modbus *pc_modbus_new(const pc_modbus_point *, size_t count,
                         pc_modbus_lookup, void *, uint64_t now_ms, uint64_t epoch_ms);
void pc_modbus_free(pc_modbus *);
size_t pc_modbus_count(const pc_modbus *);
const pc_modbus_point *pc_modbus_definition(const pc_modbus *, size_t);
int pc_modbus_value(pc_modbus *, size_t, pc_value *);
/* Internal application updates may set local read-only wire inputs as well.
 * A batch is validated completely before any value changes. */
int pc_modbus_set(pc_modbus *, const size_t *indices, const double *values, size_t count,
                   uint64_t now_ms, uint64_t epoch_ms);
size_t pc_modbus_pdu(pc_modbus *, const uint8_t *, size_t,
                     uint8_t *, size_t capacity, uint64_t now_ms, uint64_t epoch_ms);
void pc_modbus_set_writer(pc_modbus *,pc_modbus_writer);
size_t pc_modbus_pdu_async(pc_modbus *,const uint8_t *,size_t,uint8_t *,size_t,uint64_t,uint64_t,uint64_t *);
void pc_modbus_write_complete(pc_modbus *,unsigned exception,uint64_t epoch_ms);
pc_modbus_stats pc_modbus_snapshot(const pc_modbus *);
unsigned pc_modbus_width(enum pc_value_type);
int pc_modbus_encode(const pc_modbus_point *,double,uint8_t[4]);
/* MBAP: 0=incomplete, -1=invalid, positive=whole ADU length (may need more input). */
int pc_modbus_tcp_length(const uint8_t *, size_t);
#endif
