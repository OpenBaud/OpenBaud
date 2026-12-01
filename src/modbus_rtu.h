#ifndef GW_MODBUS_RTU_H
#define GW_MODBUS_RTU_H
#include "protocol/proto_rtu.h"
typedef struct modbus_rtu modbus_rtu;
typedef struct { const char *path,*parity;unsigned baud,stop_bits,unit;int rs485; } modbus_rtu_config;
typedef struct { uint64_t rx_bytes,tx_bytes,crc_errors,invalid_frames,ignored_units,broadcasts,frames; } modbus_rtu_stats;
modbus_rtu *modbus_rtu_new(const modbus_rtu_config *,pc_modbus *,char *,size_t);
int modbus_rtu_poll(modbus_rtu *,char *,size_t);
int modbus_rtu_fd(const modbus_rtu *);
modbus_rtu_stats modbus_rtu_snapshot(const modbus_rtu *);
void modbus_rtu_free(modbus_rtu *);
void modbus_rtu_write_complete(modbus_rtu *,uint64_t,unsigned);
#endif
