#include "proto_rtu.h"
#include <string.h>

uint16_t pc_rtu_crc(const void *data,size_t length)
{
    const unsigned char *p=data;uint16_t c=0xffff;
    for(size_t i=0;i<length;i++) { c^=p[i];for(unsigned b=0;b<8;b++) c=(c>>1)^((c&1)?0xa001:0); }
    return c;
}
void pc_rtu_reset(pc_rtu *r,uint64_t now)
{ r->used=0;r->bad=1;r->active=1;r->last_us=now; }
int pc_rtu_init(pc_rtu *r,unsigned unit,unsigned baud,unsigned bits,uint64_t now)
{
    if(!r||unit<1||unit>247||baud<1200||baud>115200||bits<10||bits>12) return 0;
    memset(r,0,sizeof(*r));r->unit=unit;
    r->t15_us=baud>19200?750:((uint64_t)bits*1500000+baud-1)/baud;
    r->t35_us=baud>19200?1750:((uint64_t)bits*3500000+baud-1)/baud;
    pc_rtu_reset(r,now);return 1;
}
uint64_t pc_rtu_deadline(const pc_rtu *r) { return r->active?r->last_us+r->t35_us:0; }
void pc_rtu_feed(pc_rtu *r,const void *data,size_t size,uint64_t now)
{
    if(!size) return;
    if(r->active&&now-r->last_us>=r->t35_us) {
        /* Owner delayed past a boundary with bytes already queued: discard
         * the previous unprocessed frame, never guess boundaries from CRC. */
        if(r->used) r->invalid_frames++;
        r->used=0;r->bad=0;r->active=0;
    } else if(r->active&&now-r->last_us>r->t15_us) r->bad=1;
    r->last_us=now;r->active=1;
    if(size>sizeof(r->bytes)-r->used) { r->bad=1;r->used=sizeof(r->bytes);return; }
    memcpy(r->bytes+r->used,data,size);r->used+=size;
}
size_t pc_rtu_finish_async(pc_rtu *r,pc_modbus *core,uint64_t now,uint64_t epoch,unsigned char *out,size_t cap,uint64_t *pending)
{
    if(pending)*pending=0;
    if(!r->active||now<pc_rtu_deadline(r)) return 0;
    size_t size=r->used;r->used=0;r->active=0;
    if(r->bad||size<4) { if(size) r->invalid_frames++;r->bad=0;return 0; }
    if(pc_rtu_crc(r->bytes,size)) { r->crc_errors++;return 0; }
    r->frames++;unsigned unit=r->bytes[0],fc=r->bytes[1];
    if(unit!=r->unit&&unit!=0) { r->ignored_units++;return 0; }
    if(!unit) {
        r->broadcasts++;
        if(fc!=5&&fc!=6&&fc!=15&&fc!=16) return 0;
    }
    unsigned char pdu[253];size_t n=pc_modbus_pdu_async(core,r->bytes+1,size-3,pdu,sizeof(pdu),now/1000,epoch,pending);
    if(n==PC_MODBUS_PENDING)return 0;
    if(!unit||!n||cap<n+3) return 0;
    out[0]=(unsigned char)unit;memcpy(out+1,pdu,n);uint16_t crc=pc_rtu_crc(out,n+1);
    out[n+1]=(unsigned char)crc;out[n+2]=(unsigned char)(crc>>8);return n+3;
}
size_t pc_rtu_finish(pc_rtu *r,pc_modbus *core,uint64_t now,uint64_t epoch,unsigned char *out,size_t cap)
{ return pc_rtu_finish_async(r,core,now,epoch,out,cap,NULL); }
