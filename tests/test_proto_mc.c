#include "proto_mc.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
static pc_mc_point point(const char *key,const char *device,enum pc_value_type type)
{ pc_mc_point p={.type=type,.order=type>=PC_VALUE_I32?PC_MODBUS_DCBA:PC_MODBUS_BA,.bit=-1,.writable=1,.scale=1};snprintf(p.key,sizeof(p.key),"%s",key);assert(pc_mc_device_parse(device,&p.device));return p; }
static size_t response(unsigned char *out,const unsigned char *data,size_t n,unsigned end)
{ const unsigned char header[]={0xd0,0,0,0xff,0xff,3,0};memcpy(out,header,7);out[7]=(unsigned char)(n+2);out[8]=(unsigned char)((n+2)>>8);out[9]=(unsigned char)end;out[10]=(unsigned char)(end>>8);memcpy(out+11,data,n);return 11+n; }
int main(void)
{
    pc_mc_device d;assert(pc_mc_device_parse("D1234",&d)&&d.address==1234&&d.code==0xa8&&!d.bit);
    assert(pc_mc_device_parse("x1a",&d)&&d.address==26&&d.code==0x9c&&d.bit);assert(pc_mc_device_parse("ZR100",&d)&&d.address==256);
    const char *bad[]={"","D-1","D1A","D16777216","X1000000","Q0","D0x10","D 10"," M10","M","SM","D100.3"};
    for(size_t i=0;i<sizeof(bad)/sizeof(*bad);i++) assert(!pc_mc_device_parse(bad[i],&d));
    pc_mc_point p[]={point("wide","D100",PC_VALUE_U32),point("next","D102",PC_VALUE_I16),point("bit","M10",PC_VALUE_BOOL),point("other","M12",PC_VALUE_BOOL)};
    pc_mc *m=pc_mc_new(p,4);assert(m&&pc_mc_batches(m)==3);unsigned char packet[PC_MC_FRAME],out[PC_MC_FRAME];
    assert(pc_mc_read(m,2,16,packet,sizeof(packet))==21);const unsigned char known[]={0x50,0,0,0xff,0xff,3,0,12,0,16,0,1,4,0,0,100,0,0,0xa8,3,0};assert(!memcmp(packet,known,21));
    unsigned char data[]={0x78,0x56,0x34,0x12,0xff,0xff};unsigned end;
    size_t n=response(out,data,sizeof(data),0);for(size_t split=0;split<9;split++) assert(pc_mc_response_length(out,split)==0);
    assert(pc_mc_accept(m,2,0,out,n,10,20,&end)==1&&pc_mc_value(m,0)->value==0x12345678&&pc_mc_value(m,1)->value==-1);
    unsigned char nibble[]={0x10};n=response(out,nibble,1,0);assert(pc_mc_accept(m,0,0,out,n,30,40,&end)==1&&pc_mc_value(m,2)->value==1);
    nibble[0]=0x11;n=response(out,nibble,1,0);assert(pc_mc_accept(m,0,0,out,n,50,60,&end)==-1&&pc_mc_value(m,2)->timestamp_ms==40);
    n=response(out,data,0,0xc051);assert(pc_mc_accept(m,2,0,out,n,0,0,&end)==-2&&end==0xc051);
    size_t indices[]={1,0};double values[]={-123,0xfedcba98};n=pc_mc_write(m,indices,values,2,10,packet,sizeof(packet));assert(n==27&&packet[11]==1&&packet[12]==0x14&&packet[19]==3);assert(!memcmp(packet+21,"\x98\xba\xdc\xfe\x85\xff",6));
    double invalid[]={1e9,3};assert(!pc_mc_write(m,indices,invalid,2,10,packet,sizeof(packet)));assert(pc_mc_value(m,0)->value==0x12345678);
    size_t duplicate[]={0,0};assert(!pc_mc_write(m,duplicate,values,2,10,packet,sizeof(packet)));
    size_t hole[]={2,3};double bools[]={1,0};assert(!pc_mc_write(m,hole,bools,2,10,packet,sizeof(packet)));
    pc_mc_write_state(m,indices,2,PC_WRITE_ACKNOWLEDGED,999);assert(pc_mc_value(m,0)->quality==PC_VALUE_STALE&&pc_mc_value(m,0)->value==0x12345678&&pc_mc_value(m,0)->write_result==PC_WRITE_ACKNOWLEDGED);
    pc_mc_invalidate(m);assert(pc_mc_value(m,0)->quality==PC_VALUE_BAD);pc_mc_free(m);
    /* Maximum dense plan, payload sizes, scaled integer writes, float bounds. */
    pc_mc_point many[32];for(unsigned i=0;i<32;i++) { char key[16],address[16];snprintf(key,sizeof(key),"p%u",i);snprintf(address,sizeof(address),"D%u",i*2);many[i]=point(key,address,PC_VALUE_F32); }
    m=pc_mc_new(many,32);assert(m&&pc_mc_batches(m)==1);size_t all[32];double floats[32];for(size_t i=0;i<32;i++) { all[i]=i;floats[i]=(double)i+.5; }
    assert(pc_mc_write(m,all,floats,32,1,packet,sizeof(packet))==149);n=response(out,packet+21,128,0);assert(n==139&&pc_mc_accept(m,0,0,out,n,1,2,&end)==1);
    for(size_t i=0;i<32;i++) assert(pc_mc_value(m,i)->value==floats[i]);
    floats[0]=1e100;assert(!pc_mc_write(m,all,floats,32,1,packet,sizeof(packet)));pc_mc_free(m);
    pc_mc_point scaled=point("scaled","D0",PC_VALUE_I16);scaled.scale=.1;scaled.offset=2;m=pc_mc_new(&scaled,1);assert(m);size_t zero=0;double engineering=14.5;assert(pc_mc_write(m,&zero,&engineering,1,1,packet,sizeof(packet))==23&&packet[21]==125);pc_mc_free(m);
    pc_mc_point over=point("over","D16777215",PC_VALUE_U32);assert(!pc_mc_new(&over,1));
    /* Deterministic malformed response corpus; only exact frames may change values. */
    m=pc_mc_new(p,4);unsigned seed=17;
    for(unsigned i=0;i<20000;i++) { size_t len=i%sizeof(out);for(size_t j=0;j<len;j++) { seed=seed*1664525u+1013904223u;out[j]=(unsigned char)(seed>>24); }(void)pc_mc_accept(m,2,0,out,len,0,0,&end); }
    pc_mc_free(m);
    pc_mc_point aliases[]={point("wide","D0",PC_VALUE_U32),point("same","D1",PC_VALUE_U16),point("other","D2",PC_VALUE_U16)};m=pc_mc_new(aliases,3);assert(m);unsigned char alias_data[]={1,0,2,0,3,0};n=response(out,alias_data,6,0);assert(pc_mc_accept(m,0,0,out,n,1,2,&end)==1);size_t alias_index=1;
    pc_mc_write_state(m,&alias_index,1,PC_WRITE_UNCERTAIN,3);assert(pc_mc_value(m,0)->quality==PC_VALUE_STALE&&pc_mc_value(m,0)->write_result==PC_WRITE_NONE&&pc_mc_value(m,1)->write_result==PC_WRITE_UNCERTAIN&&pc_mc_value(m,2)->quality==PC_VALUE_GOOD);pc_mc_free(m);
    puts("PASS MC devices, official 3E vector, batched word/bit decode, write permissions/conversion, overlapping aliases, max frames and 20000 mutations");return 0;
}
