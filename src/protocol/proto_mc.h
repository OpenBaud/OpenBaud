#ifndef PC_MC_H
#define PC_MC_H
#include "proto_modbus.h"
#define PC_MC_POINTS 32u
#define PC_MC_FRAME 149u
typedef struct { uint32_t address;uint8_t code,bit,base; } pc_mc_device;
typedef struct {
    char key[49];pc_mc_device device;enum pc_value_type type;enum pc_modbus_order order;
    int bit,writable;double scale,offset;
} pc_mc_point;
typedef struct { uint32_t address;unsigned code,bit,count,first,last; } pc_mc_batch;
typedef struct pc_mc pc_mc;
int pc_mc_device_parse(const char *,pc_mc_device *);
unsigned pc_mc_width(const pc_mc_point *);
pc_mc *pc_mc_new(const pc_mc_point *,size_t);
void pc_mc_free(pc_mc *);
size_t pc_mc_count(const pc_mc *);
size_t pc_mc_batches(const pc_mc *);
const pc_mc_point *pc_mc_definition(const pc_mc *,size_t);
const pc_value *pc_mc_value(const pc_mc *,size_t);
void pc_mc_invalidate(pc_mc *);
/* One local-station 3E binary request at a time. 0=incomplete, -1=invalid. */
int pc_mc_response_length(const unsigned char *,size_t);
size_t pc_mc_read(pc_mc *,size_t,unsigned,unsigned char *,size_t);
/* 1=accepted, -1=malformed, -2=PLC end code. Entire read batch is checked
 * before updating values. A read refusal marks the requested batch bad;
 * non-finite readings mark only their own points bad. */
int pc_mc_accept(pc_mc *,size_t,int writing,const unsigned char *,size_t,uint64_t,uint64_t,unsigned *);
size_t pc_mc_write(pc_mc *,const size_t *,const double *,size_t,unsigned,unsigned char *,size_t);
void pc_mc_write_state(pc_mc *,const size_t *,size_t,enum pc_value_write,uint64_t);
#endif
