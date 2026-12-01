#ifndef PC_RTU_H
#define PC_RTU_H
#include "proto_modbus.h"
/* RTU framing uses monotonic microseconds. One owner; bounded storage. The
 * caller supplies observed receive batches and calls finish after silence. */
typedef struct {
    unsigned char bytes[256];size_t used;unsigned unit;int bad,active;
    uint64_t last_us,t15_us,t35_us;
    uint64_t frames,crc_errors,invalid_frames,ignored_units,broadcasts;
} pc_rtu;
uint16_t pc_rtu_crc(const void *,size_t);
int pc_rtu_init(pc_rtu *,unsigned unit,unsigned baud,unsigned bits_per_char,uint64_t now);
void pc_rtu_feed(pc_rtu *,const void *,size_t,uint64_t now);
void pc_rtu_reset(pc_rtu *,uint64_t now);
uint64_t pc_rtu_deadline(const pc_rtu *);
size_t pc_rtu_finish(pc_rtu *,pc_modbus *,uint64_t now,uint64_t epoch,
                     unsigned char *response,size_t capacity);
size_t pc_rtu_finish_async(pc_rtu *,pc_modbus *,uint64_t,uint64_t,unsigned char *,size_t,uint64_t *);
#endif
