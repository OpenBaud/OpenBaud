#ifndef PC_S7_H
#define PC_S7_H
#include "proto_modbus.h"
#define PC_S7_POINTS 32u
#define PC_S7_PDU 480u
#define PC_S7_FRAME (PC_S7_PDU+7u)
typedef struct { uint32_t address;uint16_t db;uint8_t area,width,bit; } pc_s7_device;
typedef struct {
    char key[49];pc_s7_device device;enum pc_value_type type;enum pc_modbus_order order;
    int writable;double scale,offset;
} pc_s7_point;
typedef struct { uint32_t address;unsigned db,area,count,first,last; } pc_s7_batch;
typedef struct pc_s7 pc_s7;
int pc_s7_device_parse(const char *,pc_s7_device *);
pc_s7 *pc_s7_new(const pc_s7_point *,size_t);
void pc_s7_free(pc_s7 *);
size_t pc_s7_count(const pc_s7 *);
size_t pc_s7_batches(const pc_s7 *);
const pc_s7_point *pc_s7_definition(const pc_s7 *,size_t);
const pc_value *pc_s7_value(const pc_s7 *,size_t);
void pc_s7_invalidate(pc_s7 *);
/* Bounded TPKT framing. 0=incomplete header, -1=invalid. */
int pc_s7_frame_length(const unsigned char *,size_t);
size_t pc_s7_connect(unsigned,unsigned,unsigned char *,size_t);
/* Validate CC reference, class, optional TSAPs and negotiated TPDU size. */
int pc_s7_connected(const unsigned char *,size_t,unsigned,unsigned,unsigned *);
size_t pc_s7_setup(unsigned,unsigned char *,size_t);
int pc_s7_negotiated(const unsigned char *,size_t,unsigned,unsigned *,unsigned *);
size_t pc_s7_read(pc_s7 *,size_t,unsigned,unsigned,unsigned char *,size_t);
size_t pc_s7_write(pc_s7 *,const size_t *,const double *,size_t,unsigned,unsigned,unsigned char *,size_t);
/* Complete normalized COTP DT packet; error=16-bit header error or
 * 0x10000|item-return-code. A valid item refusal marks its batch bad;
 * a non-finite reading marks only its point bad. */
int pc_s7_accept(pc_s7 *,size_t,int,const unsigned char *,size_t,unsigned,unsigned,uint64_t,uint64_t,unsigned *);
void pc_s7_write_state(pc_s7 *,const size_t *,size_t,enum pc_value_write,uint64_t);
#endif
