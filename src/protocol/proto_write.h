#ifndef PC_DEVICE_WRITE_H
#define PC_DEVICE_WRITE_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

#define PC_DEVICE_WRITE_MAX 32u
enum pc_delivery { PC_DELIVERY_NONE, PC_DELIVERY_QUEUED, PC_DELIVERY_PENDING,
    PC_DELIVERY_ACKNOWLEDGED, PC_DELIVERY_REJECTED, PC_DELIVERY_UNCERTAIN, PC_DELIVERY_NOT_SENT, PC_DELIVERY_PARTIAL };
typedef struct {
    uint64_t id; enum pc_delivery delivery; unsigned code;
    /* Actual OPC UA operation results in request order. Zero count for other protocols or lost replies. */
    unsigned ua_count;
    uint32_t ua_codes[PC_DEVICE_WRITE_MAX];
} pc_device_write;
typedef struct { const char *instance, *key; double value; unsigned float32; } pc_device_value;
/* A Float32 wire value may be half an ULP away from its engineering value.
 * Snap an integer device value only within that known representation error. */
static inline double pc_write_raw(double value,double scale,double offset,int float32)
{
    double raw=(value-offset)/scale,rounded=nearbyint(raw);
    double tolerance=8*2.2204460492503131e-16*fmax(1,fabs(raw));
    if(float32&&isfinite(value)&&value==(double)(float)value) {
        float f=(float)value;double step=fabs((double)nextafterf(f,INFINITY)-value);
        double below=fabs(value-(double)nextafterf(f,-INFINITY));
        if(!isfinite(step))step=below;
        if(isfinite(below)&&below>step)step=below;
        tolerance+=step/(2*fabs(scale));
    }
    return fabs(raw-rounded)<=tolerance?rounded:raw;
}
static inline enum pc_delivery pc_delivery_parse(const char *s)
{
    if(!strcmp(s,"queued")) return PC_DELIVERY_QUEUED;
    if(!strcmp(s,"pending_response")) return PC_DELIVERY_PENDING;
    if(!strcmp(s,"output_verified")||!strcmp(s,"plc_acknowledged")||!strcmp(s,"server_acknowledged")) return PC_DELIVERY_ACKNOWLEDGED;
    if(!strcmp(s,"plc_rejected")||!strcmp(s,"server_rejected")) return PC_DELIVERY_REJECTED;
    if(!strcmp(s,"partially_applied")) return PC_DELIVERY_PARTIAL;
    if(!strcmp(s,"uncertain")) return PC_DELIVERY_UNCERTAIN;
    if(!strcmp(s,"not_sent")) return PC_DELIVERY_NOT_SENT;
    return PC_DELIVERY_NONE;
}
#endif
