#include "proto_modbus.h"
#include "proto_write.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pc_modbus_point def(const char *key,enum pc_modbus_area area,unsigned address,enum pc_value_type type,double initial,int writable)
{
    pc_modbus_point p={.area=area,.address=address,.type=type,.initial=initial,.writable=(unsigned)writable,
                        .order=pc_modbus_width(type)==2?PC_MODBUS_ABCD:PC_MODBUS_AB};
    snprintf(p.key,sizeof(p.key),"%s",key);return p;
}
static void exchange(pc_modbus *m,const uint8_t *in,size_t n,const uint8_t *expected,size_t size)
{
    uint8_t out[PC_MODBUS_PDU_MAX+2];memset(out,0xa5,sizeof(out));
    size_t got=pc_modbus_pdu(m,in,n,out+1,PC_MODBUS_PDU_MAX,1000,1700000001000ULL);
    assert(got==size&&!memcmp(out+1,expected,size)&&out[0]==0xa5&&out[sizeof(out)-1]==0xa5);
}
#define BYTES(...) __VA_ARGS__
#define X(m,request,response) do { const uint8_t q[]=BYTES request,r[]=BYTES response;exchange(m,q,sizeof(q),r,sizeof(r)); } while(0)
static void cache(void)
{
    pc_values *v=pc_values_new(2);assert(v&&!pc_values_new(0)&&!pc_values_new(4097));
    pc_value a={.value=42,.type=PC_VALUE_U16,.quality=PC_VALUE_GOOD,.access=PC_VALUE_READ,.observed_ms=100,.timestamp_ms=12345};
    assert(pc_values_set(v,"z",&a)&&pc_values_set(v,"a",&a));assert(pc_values_count(v)==2);
    assert(!pc_values_set(v,"third",&a)&&!pc_values_set(v,"bad-key",&a));
    pc_value out;assert(pc_values_get(v,"a",200,100,&out)&&out.value==42&&out.quality==PC_VALUE_GOOD&&out.timestamp_ms==12345);
    assert(pc_values_get(v,"a",201,100,&out)&&out.quality==PC_VALUE_STALE);
    assert(pc_values_get(v,"a",201,0,&out)&&out.quality==PC_VALUE_GOOD);
    a.quality=PC_VALUE_UNCERTAIN;assert(pc_values_set(v,"a",&a)&&pc_values_get(v,"a",200,100,&out)&&out.quality==PC_VALUE_UNCERTAIN);
    assert(pc_values_get(v,"a",201,100,&out)&&out.quality==PC_VALUE_STALE);
    a.value=NAN;assert(pc_values_set(v,"a",&a)&&pc_values_get(v,"a",100,0,&out)&&out.quality==PC_VALUE_BAD);
    a.type=(enum pc_value_type)-1;assert(!pc_values_set(v,"a",&a));
    pc_values_clear(v);assert(!pc_values_count(v)&&!pc_values_get(v,"a",100,0,&out));pc_values_free(v);
    puts("PASS typed cache: bounded/sorted, timestamps, stale/bad quality");
}
static void mapping(void)
{
    pc_modbus_point points[]={def("a",PC_MODBUS_HOLDING,0,PC_VALUE_U32,4294967295.0,1),def("b",PC_MODBUS_INPUT,65535,PC_VALUE_I16,-32768,0)};
    pc_modbus *m=pc_modbus_new(points,2,NULL,NULL,1,2);assert(m);pc_value v;assert(pc_modbus_value(m,0,&v)&&v.value==4294967295.0);pc_modbus_free(m);
    pc_modbus_point saved=points[1];points[1].address=1;points[1].area=PC_MODBUS_HOLDING;assert(!pc_modbus_new(points,2,NULL,NULL,1,2));
    points[1]=saved;strcpy(points[1].key,"a");assert(!pc_modbus_new(points,2,NULL,NULL,1,2));points[1]=saved;
    points[0].address=65535;assert(!pc_modbus_new(points,2,NULL,NULL,1,2));points[0].address=0;
    points[1].writable=1;assert(!pc_modbus_new(points,2,NULL,NULL,1,2));points[1]=saved;
    points[0].order=PC_MODBUS_AB;assert(!pc_modbus_new(points,2,NULL,NULL,1,2));points[0].order=PC_MODBUS_ABCD;
    points[0].initial=4294967296.0;assert(!pc_modbus_new(points,2,NULL,NULL,1,2));points[0].initial=0.5;assert(!pc_modbus_new(points,2,NULL,NULL,1,2));
    points[0].initial=INFINITY;assert(!pc_modbus_new(points,2,NULL,NULL,1,2));
    puts("PASS mappings: ranges, overlap, unique keys, types, permissions");
}
static void functions(void)
{
    pc_modbus_point p[]={def("coil0",PC_MODBUS_COIL,0,PC_VALUE_BOOL,0,1),def("coil1",PC_MODBUS_COIL,1,PC_VALUE_BOOL,1,1),
        def("discrete",PC_MODBUS_DISCRETE,0,PC_VALUE_BOOL,1,0),def("holding",PC_MODBUS_HOLDING,0,PC_VALUE_U16,0x1234,1),
        def("readOnly",PC_MODBUS_HOLDING,1,PC_VALUE_U16,0x5678,0),def("input",PC_MODBUS_INPUT,0,PC_VALUE_I16,-2,0)};
    pc_modbus *m=pc_modbus_new(p,6,NULL,NULL,0,0);assert(m);
    X(m,({1,0,0,0,2}),({1,1,2}));X(m,({2,0,0,0,1}),({2,1,1}));
    X(m,({3,0,0,0,2}),({3,4,0x12,0x34,0x56,0x78}));X(m,({4,0,0,0,1}),({4,2,0xff,0xfe}));
    X(m,({5,0,0,0xff,0}),({5,0,0,0xff,0}));X(m,({1,0,0,0,2}),({1,1,3}));
    X(m,({6,0,0,0xab,0xcd}),({6,0,0,0xab,0xcd}));
    X(m,({15,0,0,0,2,1,2}),({15,0,0,0,2}));X(m,({1,0,0,0,2}),({1,1,2}));
    X(m,({16,0,0,0,1,2,0,99}),({16,0,0,0,1}));X(m,({3,0,0,0,1}),({3,2,0,99}));
    X(m,({6,0,1,0,1}),({0x86,2}));X(m,({5,0,0,1,0}),({0x85,3}));
    X(m,({3,0,0,0,0}),({0x83,3}));X(m,({3,0,0,0,126}),({0x83,3}));
    X(m,({3,0xff,0xff,0,2}),({0x83,2}));X(m,({3,0,2,0,1}),({0x83,2}));
    X(m,({7}),({0x87,1}));X(m,({16,0,0,0,1,1,7}),({0x90,3}));
    X(m,({16,0,0,0,2,4,0,1,0,2}),({0x90,2}));X(m,({3,0,0,0,1}),({3,2,0,99}));
    X(m,({15,0,0,0,3,1,7}),({0x8f,2}));X(m,({1,0,0,0,2}),({1,1,2}));
    uint8_t q[]={6,0,0,0,8},out[4];assert(!pc_modbus_pdu(m,q,sizeof(q),out,sizeof(out),1,2));X(m,({3,0,0,0,1}),({3,2,0,99}));
    pc_value v;assert(pc_modbus_value(m,3,&v)&&v.write_result==PC_WRITE_LOCAL&&v.written_ms==1700000001000ULL);
    size_t indices[]={3,5};double values[]={100,44};assert(pc_modbus_set(m,indices,values,2,222,333));
    X(m,({4,0,0,0,1}),({4,2,0,44}));values[1]=1e20;assert(!pc_modbus_set(m,indices,values,2,222,333));
    X(m,({3,0,0,0,1}),({3,2,0,100}));indices[1]=3;values[1]=1;assert(!pc_modbus_set(m,indices,values,2,222,333));
    assert(pc_modbus_snapshot(m).exceptions>=10);pc_modbus_free(m);
    puts("PASS eight function codes, exceptions and atomic coil/register/tool writes");
}
static void byte_orders(void)
{
    static const uint8_t expected[4][4]={{0x12,0x34,0x56,0x78},{0x34,0x12,0x78,0x56},{0x56,0x78,0x12,0x34},{0x78,0x56,0x34,0x12}};
    for(int o=PC_MODBUS_ABCD;o<=PC_MODBUS_DCBA;o++) {
        pc_modbus_point p=def("v",PC_MODBUS_HOLDING,0,PC_VALUE_U32,305419896,1);p.order=(enum pc_modbus_order)o;
        pc_modbus *m=pc_modbus_new(&p,1,NULL,NULL,0,0);assert(m);
        uint8_t response[6]={3,4};memcpy(response+2,expected[o-PC_MODBUS_ABCD],4);uint8_t read[]={3,0,0,0,2};exchange(m,read,5,response,6);
        uint8_t write[]={16,0,0,0,2,4,0,0,0,0};memcpy(write+6,expected[o-PC_MODBUS_ABCD],4);uint8_t ack[]={16,0,0,0,2};exchange(m,write,sizeof(write),ack,sizeof(ack));
        X(m,({6,0,0,0,1}),({0x86,3}));X(m,({16,0,1,0,1,2,0,1}),({0x90,3}));
        pc_value v;assert(pc_modbus_value(m,0,&v)&&v.value==305419896);pc_modbus_free(m);
    }
    pc_modbus_point p[]={def("x",PC_MODBUS_HOLDING,0,PC_VALUE_U16,0x1234,1),def("y",PC_MODBUS_HOLDING,1,PC_VALUE_F32,1,1)};p[0].order=PC_MODBUS_BA;
    pc_modbus *m=pc_modbus_new(p,2,NULL,NULL,0,0);assert(m);
    X(m,({3,0,0,0,1}),({3,2,0x34,0x12}));
    X(m,({16,0,0,0,3,6,0x78,0x56,0x7f,0x80,0,0}),({0x90,3}));
    X(m,({3,0,0,0,1}),({3,2,0x34,0x12}));X(m,({3,0,2,0,1}),({3,2,0,0}));pc_modbus_free(m);
    puts("PASS byte orders, 32-bit partial reads, complete writes and NaN rejection");
}
static unsigned lookups;static int source_quality;
static int source(void *unused,size_t i,pc_value *v)
{ (void)unused;(void)i;lookups++;*v=(pc_value){.value=123456,.quality=(enum pc_value_quality)source_quality,.timestamp_ms=111,.observed_ms=222};return 1; }
static void sources(void)
{
    pc_modbus_point p=def("source",PC_MODBUS_HOLDING,0,PC_VALUE_U32,0,0);p.external=1;
    assert(!pc_modbus_new(&p,1,NULL,NULL,0,0));pc_modbus *m=pc_modbus_new(&p,1,source,NULL,0,0);assert(m);
    X(m,({3,0,0,0,2}),({3,4,0,1,0xe2,0x40}));assert(lookups==1);
    source_quality=PC_VALUE_UNCERTAIN;X(m,({3,0,0,0,2}),({3,4,0,1,0xe2,0x40}));
    source_quality=PC_VALUE_STALE;X(m,({3,0,0,0,2}),({0x83,4}));
    X(m,({16,0,0,0,2,4,0,0,0,1}),({0x90,2}));pc_modbus_free(m);
    puts("PASS source snapshots, stale-quality failure and read-only source mappings");
}
static void limits_and_mutations(void)
{
    pc_modbus_point *p=calloc(2125,sizeof(*p));assert(p);
    for(unsigned i=0;i<2000;i++) { char key[49];snprintf(key,sizeof(key),"c%u",i);p[i]=def(key,PC_MODBUS_COIL,i,PC_VALUE_BOOL,1,1); }
    for(unsigned i=0;i<125;i++) { char key[49];snprintf(key,sizeof(key),"r%u",i);p[i+2000]=def(key,PC_MODBUS_HOLDING,i,PC_VALUE_U16,i,1); }
    pc_modbus *m=pc_modbus_new(p,2125,NULL,NULL,0,0);assert(m);free(p);
    uint8_t out[253],read[]={1,0,0,7,0xd0};assert(pc_modbus_pdu(m,read,5,out,253,1,2)==252&&out[1]==250);
    for(unsigned i=2;i<252;i++) assert(out[i]==255);
    uint8_t write[252]={15,0,0,7,0xb0,246};assert(pc_modbus_pdu(m,write,sizeof(write),out,253,1,2)==5);
    X(m,({1,7,0xaf,0,2}),({1,1,2}));
    uint8_t rr[]={3,0,0,0,125};assert(pc_modbus_pdu(m,rr,5,out,253,1,2)==252&&out[1]==250);
    uint32_t rng=0x72a31b9;uint8_t b[254],guard[255];
    for(unsigned i=0;i<12000;i++) {
        rng=rng*1664525u+1013904223u;size_t n=rng%sizeof(b);
        for(size_t j=0;j<n;j++) { rng=rng*1664525u+1013904223u;b[j]=(uint8_t)(rng>>24); }
        memset(guard,0x5a,sizeof(guard));size_t got=pc_modbus_pdu(m,b,n,guard+1,253,1,2);
        assert(got<=253&&guard[0]==0x5a&&guard[254]==0x5a);
    }
    uint8_t header[]={0x12,0x34,0,0,0,6};for(size_t n=0;n<6;n++) assert(!pc_modbus_tcp_length(header,n));
    assert(pc_modbus_tcp_length(header,6)==12);header[3]=1;assert(pc_modbus_tcp_length(header,6)==-1);header[3]=0;
    header[5]=1;assert(pc_modbus_tcp_length(header,6)==-1);header[4]=1;header[5]=0;assert(pc_modbus_tcp_length(header,6)==-1);
    pc_modbus_free(m);puts("PASS protocol maxima, 12000 bounded mutations and MBAP validation");
}
static unsigned forwarded;static int forward_error;
static int forward(void *owner,const size_t *indices,const double *numbers,size_t count,uint64_t *id)
{ (void)owner;assert(count==1&&indices[0]==0&&numbers[0]==42);if(forward_error)return forward_error;forwarded++;*id=37;return 0; }
static void asynchronous_writes(void)
{
    pc_modbus_point points[]={def("remote",PC_MODBUS_HOLDING,0,PC_VALUE_U32,0,1),def("local",PC_MODBUS_HOLDING,2,PC_VALUE_U16,11,1)};points[0].external=1;
    pc_modbus *m=pc_modbus_new(points,2,source,NULL,0,0);assert(m);pc_modbus_set_writer(m,forward);
    uint8_t request[]={16,0,0,0,2,4,0,0,0,42},out[253];uint64_t id=0;
    assert(pc_modbus_pdu_async(m,request,sizeof(request),out,sizeof(out),1,2,&id)==PC_MODBUS_PENDING&&id==37&&forwarded==1&&!pc_modbus_snapshot(m).writes);
    pc_modbus_write_complete(m,0,3);assert(pc_modbus_snapshot(m).writes==1);
    X(m,({6,0,0,0,42}),({0x86,3}));X(m,({16,0,0,0,3,6,0,0,0,42,0,55}),({0x90,2}));
    pc_value v;assert(pc_modbus_value(m,1,&v)&&v.value==11&&forwarded==1);
    assert(pc_modbus_pdu(m,request,sizeof(request),out,sizeof(out),1,2)==2&&out[1]==2&&forwarded==1);
    forward_error=6;assert(pc_modbus_pdu_async(m,request,sizeof(request),out,sizeof(out),1,2,&id)==2&&out[1]==6&&!id&&forwarded==1);
    pc_modbus_free(m);
    assert(pc_write_raw((double)(float).7,.1,2,1)==-13);
    assert(pc_write_raw((double)(float).7,.1,2,0)!=-13);
    assert(pc_write_raw((double)(float).75,.1,2,1)==-12.5);
    puts("PASS deferred source writes, no optimistic local mutation and bounded Float32 engineering conversion");
}
int main(void)
{ cache();mapping();functions();byte_orders();sources();limits_and_mutations();asynchronous_writes();puts("{\"ok\":true,\"groups\":7,\"mutations\":12000}");return 0; }
