#include "proto_s7.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
static pc_s7_point point(const char *key,const char *device,enum pc_value_type type,int writable)
{
    pc_s7_point p={.type=type,.scale=1,.writable=writable};snprintf(p.key,sizeof(p.key),"%s",key);assert(pc_s7_device_parse(device,&p.device));p.order=p.device.width==4?PC_MODBUS_ABCD:PC_MODBUS_AB;return p;
}
static void be16(unsigned char *p,unsigned n) { p[0]=(unsigned char)(n>>8);p[1]=(unsigned char)n; }
static size_t reply(unsigned char *p,unsigned reference,unsigned count,const unsigned char *values)
{
    size_t n=25+count;memset(p,0,n);p[0]=3;be16(p+2,(unsigned)n);p[4]=2;p[5]=0xf0;p[6]=0x80;p[7]=0x32;p[8]=3;be16(p+11,reference);be16(p+13,2);be16(p+15,4+count);p[19]=4;p[20]=1;p[21]=255;p[22]=4;be16(p+23,count*8);memcpy(p+25,values,count);return n;
}
int main(void)
{
    pc_s7_device d;
    const char *good[]={"DB1.DBX0.7","db65535.dbd2097148","DB1.DBB0","DB2.DBW100","M0.0","I1.7","Q2.3","MB10","QW2","ID4"};
    const char *bad[]={"","DB0.DBW0","DB65536.DBW0","DB1.DBX0.8","DB1.DBX0","DB1.DBW2097151","MD2097150","MX1.0","I0","DB1.DBW-1","DB1.DBW0x10"," DB1.DBW0","DB1.DBW0 ","DB1.DBW42949672960","DB1.DBX0.00x"};
    for(size_t i=0;i<sizeof(good)/sizeof(*good);i++) assert(pc_s7_device_parse(good[i],&d));
    for(size_t i=0;i<sizeof(bad)/sizeof(*bad);i++) assert(!pc_s7_device_parse(bad[i],&d));
    assert(!pc_s7_device_parse(NULL,&d));
    pc_s7_point defs[]={point("w","DB1.DBW0",PC_VALUE_U16,1),point("byte","DB1.DBB2",PC_VALUE_I8,1),point("flag","DB1.DBX2.7",PC_VALUE_BOOL,1),point("f","DB1.DBD3",PC_VALUE_F32,1),point("input","IW0",PC_VALUE_U16,0)};
    pc_s7 *m=pc_s7_new(defs,5);assert(m&&pc_s7_batches(m)==2&&pc_s7_count(m)==5);
    pc_s7_point invalid=point("bad","IW0",PC_VALUE_U16,1);assert(!pc_s7_new(&invalid,1));invalid=point("bad","DB1.DBW0",PC_VALUE_F32,0);assert(!pc_s7_new(&invalid,1));
    unsigned char packet[PC_S7_FRAME],response[PC_S7_FRAME];unsigned error=0,pdu=0,tpdu=0;
    static const unsigned char connect[]={3,0,0,22,17,0xe0,0,0,0,1,0,0xc1,2,1,0,0xc2,2,1,2,0xc0,1,10};
    assert(pc_s7_connect(0x100,0x102,packet,sizeof(packet))==sizeof(connect)&&!memcmp(packet,connect,sizeof(connect)));
    unsigned char cc[]={3,0,0,22,17,0xd0,0,1,0,2,0,0xc0,1,10,0xc1,2,1,0,0xc2,2,1,2};
    assert(pc_s7_connected(cc,sizeof(cc),256,258,&tpdu)&&tpdu==1024);cc[7]=2;assert(!pc_s7_connected(cc,sizeof(cc),256,258,&tpdu));cc[7]=1;cc[13]=8;assert(!pc_s7_connected(cc,sizeof(cc),256,258,&tpdu));cc[13]=10;
    static const unsigned char setup[]={3,0,0,25,2,0xf0,0x80,0x32,1,0,0,0,1,0,8,0,0,0xf0,0,0,1,0,1,1,0xe0};
    assert(pc_s7_setup(1,packet,sizeof(packet))==sizeof(setup)&&!memcmp(packet,setup,sizeof(setup)));
    unsigned char negotiated[]={3,0,0,27,2,0xf0,0x80,0x32,3,0,0,0,1,0,8,0,0,0,0,0xf0,0,0,1,0,1,0,240};
    assert(pc_s7_negotiated(negotiated,sizeof(negotiated),1,&pdu,&error)==1&&pdu==240);
    negotiated[26]=239;assert(pc_s7_negotiated(negotiated,sizeof(negotiated),1,&pdu,&error)==-1);negotiated[26]=240;negotiated[24]=2;assert(pc_s7_negotiated(negotiated,sizeof(negotiated),1,&pdu,&error)==-1);negotiated[24]=1;
    assert(pc_s7_negotiated(negotiated,sizeof(negotiated),2,&pdu,&error)==-1);
    assert(pc_s7_read(m,1,2,pdu,packet,sizeof(packet))==31&&packet[24]==7&&packet[26]==1&&packet[27]==0x84);
    const unsigned char values[]={0x12,0x34,0xff,0x40,0x20,0,0};size_t size=reply(response,2,7,values);
    assert(pc_s7_accept(m,1,0,response,size,2,pdu,100,200,&error)==1);
    assert(pc_s7_value(m,0)->value==0x1234&&pc_s7_value(m,1)->value==-1&&pc_s7_value(m,2)->value==1&&pc_s7_value(m,3)->value==2.5);
    assert(pc_s7_value(m,1)->type==PC_VALUE_I8&&pc_s7_value(m,0)->observed_ms==100&&pc_s7_value(m,0)->timestamp_ms==200);
    response[12]=3;assert(pc_s7_accept(m,1,0,response,size,2,pdu,101,201,&error)==-1&&pc_s7_value(m,0)->revision==1);response[12]=2;
    response[22]=7;assert(pc_s7_accept(m,1,0,response,size,2,pdu,101,201,&error)==-1);response[22]=4;
    response[28]=0x7f;response[29]=0x80;assert(pc_s7_accept(m,1,0,response,size,2,pdu,101,201,&error)==1);
    assert(pc_s7_value(m,3)->quality==PC_VALUE_BAD&&pc_s7_value(m,3)->revision==2&&pc_s7_value(m,3)->timestamp_ms==201);
    assert(pc_s7_value(m,0)->quality==PC_VALUE_GOOD&&pc_s7_value(m,0)->revision==2&&pc_s7_value(m,0)->value==0x1234);
    size=reply(response,2,0,values);response[21]=5;response[22]=0;assert(pc_s7_accept(m,1,0,response,size,2,pdu,0,0,&error)==-2&&error==0x10005);
    assert(pc_s7_value(m,0)->quality==PC_VALUE_BAD&&pc_s7_value(m,0)->revision==3);
    assert(pc_s7_value(m,4)->revision==0);
    response[17]=0x81;response[18]=4;assert(pc_s7_accept(m,1,0,response,size,2,pdu,0,0,&error)==-2&&error==0x8104);
    assert(pc_s7_value(m,0)->revision==3);
    size=reply(response,2,7,values);
    assert(pc_s7_accept(m,1,0,response,size,2,pdu,102,202,&error)==1&&pc_s7_value(m,3)->quality==PC_VALUE_GOOD);
    size_t indices[]={1,0};double writes[]={-2,65535};
    size=pc_s7_write(m,indices,writes,2,3,pdu,packet,sizeof(packet));assert(size==38&&packet[22]==2&&packet[24]==3&&packet[32]==4&&packet[34]==24&&!memcmp(packet+35,"\xff\xff\xfe",3));
    writes[0]=-129;assert(!pc_s7_write(m,indices,writes,2,3,pdu,packet,sizeof(packet)));writes[0]=-2;indices[1]=1;assert(!pc_s7_write(m,indices,writes,2,3,pdu,packet,sizeof(packet)));
    size_t boolean=2;double one=1;size=pc_s7_write(m,&boolean,&one,1,4,pdu,packet,sizeof(packet));assert(size==36&&packet[22]==1&&packet[24]==1&&packet[30]==23&&packet[32]==3&&packet[34]==1&&packet[35]==1);
    size_t overlap[]={1,2};double overlap_values[]={0,0};assert(!pc_s7_write(m,overlap,overlap_values,2,4,pdu,packet,sizeof(packet)));
    pc_s7_write_state(m,&boolean,1,PC_WRITE_UNCERTAIN,300);assert(pc_s7_value(m,2)->quality==PC_VALUE_STALE&&pc_s7_value(m,2)->value==1);
    assert(pc_s7_value(m,1)->quality==PC_VALUE_STALE&&pc_s7_value(m,1)->write_result==PC_WRITE_NONE&&pc_s7_value(m,0)->quality==PC_VALUE_GOOD);
    pc_s7_invalidate(m);assert(pc_s7_value(m,0)->quality==PC_VALUE_BAD);
    pc_values *cache=pc_values_new(2);pc_value v={.type=PC_VALUE_U8,.value=255,.quality=PC_VALUE_GOOD};assert(pc_values_set(cache,"byte",&v));pc_values_free(cache);pc_s7_free(m);
    pc_s7_point wide[32];for(unsigned i=0;i<32;i++) { char key[24],device[32];snprintf(key,sizeof(key),"p%u",i);snprintf(device,sizeof(device),"DB1.DBD%u",i*4);wide[i]=point(key,device,PC_VALUE_F32,1); }
    m=pc_s7_new(wide,32);assert(m&&pc_s7_batches(m)==1);size_t ix[32];double vv[32];for(unsigned i=0;i<32;i++) { ix[i]=i;vv[i]=i+.5; }
    assert(pc_s7_write(m,ix,vv,32,1,240,packet,sizeof(packet))==163);assert(!pc_s7_write(m,ix,vv,32,0,240,packet,sizeof(packet)));
    unsigned seed=0x12345678;for(unsigned i=0;i<20000;i++) { size_t n=i%sizeof(response);for(size_t j=0;j<n;j++) { seed=seed*1664525u+1013904223u;response[j]=(unsigned char)(seed>>24); }(void)pc_s7_frame_length(response,n);(void)pc_s7_connected(response,n,256,258,&tpdu);(void)pc_s7_negotiated(response,n,1,&pdu,&error);(void)pc_s7_accept(m,0,i&1,response,n,1,240,0,0,&error); }
    pc_s7_free(m);pc_s7_point scaled=point("scaled","DB1.DBW0",PC_VALUE_U16,1);scaled.scale=.1;m=pc_s7_new(&scaled,1);size_t zero=0;double scaled_value=.3;
    assert(pc_s7_write(m,&zero,&scaled_value,1,1,240,packet,sizeof(packet))==37&&packet[35]==0&&packet[36]==3);scaled_value=.31;assert(!pc_s7_write(m,&zero,&scaled_value,1,1,240,packet,sizeof(packet)));pc_s7_free(m);
    puts("PASS S7 core: address/type bounds, COTP, setup negotiation, request references, atomic decode, bit/byte writes, scaled integer precision, 32-point frames and 20000 mutations");return 0;
}
