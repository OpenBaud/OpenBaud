#include "proto_rtu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static size_t frame(unsigned char *out,unsigned unit,const unsigned char *p,size_t n)
{ out[0]=(unsigned char)unit;memcpy(out+1,p,n);uint16_t c=pc_rtu_crc(out,n+1);out[n+1]=(unsigned char)c;out[n+2]=(unsigned char)(c>>8);return n+3; }
int main(void)
{
    pc_modbus_point p={.key="v",.area=PC_MODBUS_HOLDING,.type=PC_VALUE_U16,.order=PC_MODBUS_AB,.writable=1,.initial=9};
    pc_modbus *m=pc_modbus_new(&p,1,NULL,NULL,0,0);assert(m);
    pc_rtu r;assert(pc_rtu_init(&r,1,9600,11,0));assert(r.t15_us==1719&&r.t35_us==4011);
    unsigned char b[300],out[256];const unsigned char read[]={3,0,0,0,1},write[]={6,0,0,0,42};
    assert(pc_rtu_crc("123456789",9)==0x4b37);assert(pc_rtu_init(&r,1,115200,11,0));assert(r.t15_us==750&&r.t35_us==1750);
    assert(!pc_rtu_finish(&r,m,1750,0,out,sizeof(out)));
    size_t n=frame(b,1,read,sizeof(read));pc_rtu_feed(&r,b,n,2000);assert(!pc_rtu_finish(&r,m,3749,0,out,sizeof(out)));
    assert(pc_rtu_finish(&r,m,3750,0,out,sizeof(out))==7&&out[4]==9&&!pc_rtu_crc(out,7));
    /* Every byte split and exact timing limits. */
    for(size_t i=1;i<n;i++) {
        pc_rtu_feed(&r,b,i,10000);pc_rtu_feed(&r,b+i,n-i,10750);
        assert(pc_rtu_finish(&r,m,12500,0,out,sizeof(out))==7);
    }
    pc_rtu_feed(&r,b,3,20000);pc_rtu_feed(&r,b+3,n-3,20751);assert(!pc_rtu_finish(&r,m,22501,0,out,sizeof(out)));
    pc_rtu_feed(&r,b,3,30000);pc_rtu_feed(&r,b,n,31750);assert(pc_rtu_finish(&r,m,33500,0,out,sizeof(out))==7);
    b[n-1]^=1;pc_rtu_feed(&r,b,n,40000);assert(!pc_rtu_finish(&r,m,41750,0,out,sizeof(out)));assert(r.crc_errors==1);
    for(unsigned unit=0;unit<256;unit++) {
        n=frame(b,unit,write,sizeof(write));pc_rtu_feed(&r,b,n,50000+unit*4000);
        size_t got=pc_rtu_finish(&r,m,51750+unit*4000,0,out,sizeof(out));assert(got==(unit==1?8:0));
    }
    pc_value v;assert(pc_modbus_value(m,0,&v)&&v.value==42);assert(r.broadcasts==1&&r.ignored_units==254);
    pc_modbus_stats before=pc_modbus_snapshot(m);n=frame(b,0,read,sizeof(read));pc_rtu_feed(&r,b,n,2000000);
    assert(!pc_rtu_finish(&r,m,2001750,0,out,sizeof(out)));assert(pc_modbus_snapshot(m).requests==before.requests);
    memset(b,0,sizeof(b));pc_rtu_feed(&r,b,sizeof(b),2100000);assert(!pc_rtu_finish(&r,m,2101750,0,out,sizeof(out)));
    /* Deterministic bounded mutation corpus and recovery after each boundary. */
    unsigned seed=17;
    for(unsigned i=0;i<20000;i++) {
        size_t len=i%300;for(size_t j=0;j<len;j++) { seed=seed*1664525u+1013904223u;b[j]=(unsigned char)(seed>>24); }
        pc_rtu_feed(&r,b,len,3000000+(uint64_t)i*4000);
        size_t got=pc_rtu_finish(&r,m,3001750+(uint64_t)i*4000,0,out,sizeof(out));assert(got<=256);
    }
    n=frame(b,1,read,sizeof(read));pc_rtu_feed(&r,b,n,90000000);assert(pc_rtu_finish(&r,m,90001750,0,out,sizeof(out))==7&&out[4]==42);
    pc_modbus_free(m);puts("PASS RTU CRC, timing, splits, all units, broadcast, overflow and 20000 mutations");return 0;
}
