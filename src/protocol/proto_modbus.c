#include "proto_modbus.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct { pc_modbus_point definition;pc_value value;size_t original; } point;
struct pc_modbus { size_t count;point *points;point **by_index;pc_modbus_lookup lookup;pc_modbus_writer writer;void *owner;pc_modbus_stats stats; };
unsigned pc_modbus_width(enum pc_value_type type)
{ return type==PC_VALUE_I32||type==PC_VALUE_U32||type==PC_VALUE_F32?2:1; }
static unsigned be16(const uint8_t *b) { return (unsigned)b[0]*256+b[1]; }
static void put16(uint8_t *b,unsigned v) { b[0]=(uint8_t)(v>>8);b[1]=(uint8_t)v; }
static int order_valid(const pc_modbus_point *p)
{
    if(p->type==PC_VALUE_BOOL) return p->order==PC_MODBUS_AB;
    return pc_modbus_width(p->type)==1?(unsigned)p->order<=PC_MODBUS_BA:p->order>=PC_MODBUS_ABCD&&p->order<=PC_MODBUS_DCBA;
}
static void shuffle(enum pc_modbus_order order,uint8_t *v,unsigned width)
{
    if(order==PC_MODBUS_BA||order==PC_MODBUS_BADC||order==PC_MODBUS_DCBA)
        for(unsigned i=0;i<width;i+=2) { uint8_t t=v[i];v[i]=v[i+1];v[i+1]=t; }
    if(order==PC_MODBUS_CDAB||order==PC_MODBUS_DCBA) {
        uint8_t t=v[0];v[0]=v[2];v[2]=t;t=v[1];v[1]=v[3];v[3]=t;
    }
}
static int encode(const pc_modbus_point *p,double value,uint8_t *out,double *normalized)
{
    if(!isfinite(value)) return 0;
    uint32_t bits=0;
    switch(p->type) {
    case PC_VALUE_BOOL:if(value!=0&&value!=1) return 0;bits=(uint32_t)value;break;
    case PC_VALUE_I16:if(value<INT16_MIN||value>INT16_MAX||floor(value)!=value) return 0;bits=(uint16_t)(int16_t)value;break;
    case PC_VALUE_U16:if(value<0||value>UINT16_MAX||floor(value)!=value) return 0;bits=(uint16_t)value;break;
    case PC_VALUE_I32:if(value<INT32_MIN||value>INT32_MAX||floor(value)!=value) return 0;bits=(uint32_t)(int32_t)value;break;
    case PC_VALUE_U32:if(value<0||value>UINT32_MAX||floor(value)!=value) return 0;bits=(uint32_t)value;break;
    case PC_VALUE_F32:{ if(fabs(value)>FLT_MAX) return 0;float f=(float)value;memcpy(&bits,&f,4);value=f;break; }
    default:return 0;
    }
    unsigned width=pc_modbus_width(p->type)*2;
    if(width==4) { out[0]=(uint8_t)(bits>>24);out[1]=(uint8_t)(bits>>16);out[2]=(uint8_t)(bits>>8);out[3]=(uint8_t)bits; }
    else put16(out,bits);
    shuffle(p->order,out,width);
    if(normalized) *normalized=value;
    return 1;
}
static int decode(const pc_modbus_point *p,const uint8_t *input,double *out)
{
    uint8_t v[4];unsigned width=pc_modbus_width(p->type)*2;memcpy(v,input,width);shuffle(p->order,v,width);
    uint32_t bits=be16(v);if(width==4) bits=bits<<16|be16(v+2);
    if(p->type==PC_VALUE_F32) { float f;memcpy(&f,&bits,4);if(!isfinite(f)) return 0;*out=f; }
    else if(p->type==PC_VALUE_I32) { int32_t n;memcpy(&n,&bits,4);*out=n; }
    else if(p->type==PC_VALUE_I16) *out=bits&0x8000?(double)bits-65536:bits;
    else *out=bits;
    return 1;
}
int pc_modbus_encode(const pc_modbus_point *p,double value,uint8_t out[4])
{ return p&&out&&order_valid(p)&&encode(p,value,out,NULL); }
static int compare(const void *a,const void *b)
{
    const point *x=a,*y=b;
    if(x->definition.area!=y->definition.area) return x->definition.area<y->definition.area?-1:1;
    return x->definition.address<y->definition.address?-1:x->definition.address!=y->definition.address;
}
pc_modbus *pc_modbus_new(const pc_modbus_point *defs,size_t count,pc_modbus_lookup lookup,void *owner,uint64_t now,uint64_t epoch)
{
    if(!defs||!count||count>4096) return NULL;
    pc_modbus *m=calloc(1,sizeof(*m));if(!m) return NULL;
    m->count=count;m->lookup=lookup;m->owner=owner;
    m->points=calloc(count,sizeof(point));m->by_index=calloc(count,sizeof(point *));
    if(!m->points||!m->by_index) { pc_modbus_free(m);return NULL; }
    for(size_t i=0;i<count;i++) {
        const pc_modbus_point *p=defs+i;uint8_t raw[4];double normalized;
        if(!memchr(p->key,0,sizeof(p->key))||!pc_value_key(p->key)||(unsigned)p->area>PC_MODBUS_INPUT||
           (unsigned)p->type>PC_VALUE_F32||p->address>65535||p->address+pc_modbus_width(p->type)>65536||
           (p->area<=PC_MODBUS_DISCRETE)!=(p->type==PC_VALUE_BOOL)||!order_valid(p)||
           (p->writable&&(p->area==PC_MODBUS_DISCRETE||p->area==PC_MODBUS_INPUT))||
           (p->external&&!lookup)||!encode(p,p->initial,raw,&normalized)) { pc_modbus_free(m);return NULL; }
        for(size_t j=0;j<i;j++) if(!strcmp(p->key,defs[j].key)) { pc_modbus_free(m);return NULL; }
        point *v=m->points+i;v->definition=*p;v->original=i;
        v->value=(pc_value){.value=normalized,.type=p->type,.quality=PC_VALUE_GOOD,.access=PC_VALUE_READ|(p->writable?PC_VALUE_WRITE:0),
                            .timestamp_ms=epoch,.observed_ms=now,.revision=1};
    }
    qsort(m->points,count,sizeof(point),compare);
    for(size_t i=0;i<count;i++) {
        point *p=m->points+i;
        if(i&&p->definition.area==m->points[i-1].definition.area&&
           p->definition.address<m->points[i-1].definition.address+pc_modbus_width(m->points[i-1].definition.type)) { pc_modbus_free(m);return NULL; }
        m->by_index[p->original]=p;
    }
    return m;
}
void pc_modbus_free(pc_modbus *m) { if(m) { free(m->points);free(m->by_index);free(m); } }
size_t pc_modbus_count(const pc_modbus *m) { return m?m->count:0; }
const pc_modbus_point *pc_modbus_definition(const pc_modbus *m,size_t i) { return m&&i<m->count?&m->by_index[i]->definition:NULL; }
static point *find(pc_modbus *m,enum pc_modbus_area area,unsigned address)
{
    size_t lo=0,hi=m->count;
    while(lo<hi) { size_t mid=lo+(hi-lo)/2;pc_modbus_point *p=&m->points[mid].definition;
        if(p->area<area||(p->area==area&&p->address<=address)) lo=mid+1;else hi=mid; }
    if(!lo) return NULL;
    point *p=m->points+lo-1;
    return p->definition.area==area&&address<p->definition.address+pc_modbus_width(p->definition.type)?p:NULL;
}
static int value(pc_modbus *m,point *p,pc_value *out)
{
    *out=p->value;
    if(p->definition.external) {
        if(!m->lookup(m->owner,p->original,out)) { memset(out,0,sizeof(*out));out->quality=PC_VALUE_BAD; }
        out->type=p->definition.type;out->access=PC_VALUE_READ;
    }
    uint8_t raw[4];double normalized;
    int usable=out->quality==PC_VALUE_GOOD||out->quality==PC_VALUE_UNCERTAIN;
    if(usable&&!encode(&p->definition,out->value,raw,&normalized)) { out->quality=PC_VALUE_BAD;usable=0; }
    else if(usable) out->value=normalized;
    return usable;
}
int pc_modbus_value(pc_modbus *m,size_t i,pc_value *out)
{ return m&&i<m->count&&out?value(m,m->by_index[i],out):0; }
static void apply(point *p,double n,uint64_t now,uint64_t epoch)
{
    p->value.value=n;p->value.quality=PC_VALUE_GOOD;p->value.observed_ms=now;p->value.timestamp_ms=epoch;
    p->value.written_ms=epoch;p->value.write_result=PC_WRITE_LOCAL;p->value.revision++;
}
int pc_modbus_set(pc_modbus *m,const size_t *indices,const double *values,size_t count,uint64_t now,uint64_t epoch)
{
    if(!m||!indices||!values||!count||count>m->count) return 0;
    for(size_t i=0;i<count;i++) {
        if(indices[i]>=m->count||m->by_index[indices[i]]->definition.external) return 0;
        uint8_t raw[4];if(!encode(&m->by_index[indices[i]]->definition,values[i],raw,NULL)) return 0;
        for(size_t j=0;j<i;j++) if(indices[j]==indices[i]) return 0;
    }
    for(size_t i=0;i<count;i++) {
        point *p=m->by_index[indices[i]];uint8_t raw[4];double normalized=0;
        (void)encode(&p->definition,values[i],raw,&normalized);apply(p,normalized,now,epoch);
    }
    return 1;
}
static size_t exception(pc_modbus *m,uint8_t function,unsigned code,uint8_t *out,size_t capacity)
{
    if(capacity<2) return 0;
    out[0]=function|128;out[1]=(uint8_t)code;m->stats.exceptions++;m->stats.last_exception=code;return 2;
}
static size_t forward_write(pc_modbus *m,uint8_t fc,const size_t *indices,const double *values,size_t count,uint64_t *pending,uint8_t *out,size_t cap)
{
    if(!pending||!m->writer) return exception(m,fc,2,out,cap);
    uint64_t id=0;int code=m->writer(m->owner,indices,values,count,&id);
    if(code||!id) return exception(m,fc,code>0?(unsigned)code:4,out,cap);
    *pending=id;return PC_MODBUS_PENDING;
}
size_t pc_modbus_pdu_async(pc_modbus *m,const uint8_t *in,size_t n,uint8_t *out,size_t cap,uint64_t now,uint64_t epoch,uint64_t *pending)
{
    if(pending)*pending=0;
    if(!m||!in||!out||!n||n>PC_MODBUS_PDU_MAX||cap<2) return 0;
    uint8_t fc=in[0];m->stats.requests++;
    int read=fc>=1&&fc<=4,single=fc==5||fc==6,multiple=fc==15||fc==16;
    if(!read&&!single&&!multiple) return exception(m,fc,1,out,cap);
    if(n<(multiple?6u:5u)||(!multiple&&n!=5)) return exception(m,fc,3,out,cap);
    unsigned address=be16(in+1),quantity=single?1:be16(in+3);
    unsigned limit=read?(fc<3?2000:125):fc==15?1968:123;
    if(!quantity||(!single&&quantity>limit)) return exception(m,fc,3,out,cap);
    if(address+quantity>65536) return exception(m,fc,2,out,cap);
    enum pc_modbus_area area=fc==1||fc==5||fc==15?PC_MODBUS_COIL:fc==2?PC_MODBUS_DISCRETE:fc==4?PC_MODBUS_INPUT:PC_MODBUS_HOLDING;
    size_t bytes=area<=PC_MODBUS_DISCRETE?(quantity+7)/8:quantity*2;
    if(multiple&&(in[5]!=bytes||n!=6+bytes)) return exception(m,fc,3,out,cap);
    if(single&&fc==5&&be16(in+3)!=0&&be16(in+3)!=0xff00) return exception(m,fc,3,out,cap);
    if(cap<(read?2+bytes:5)) return 0;
    if(read) {
        memset(out+2,0,bytes);
        point *previous=NULL;pc_value sample;uint8_t raw[4]={0};
        for(unsigned i=0;i<quantity;i++) {
            point *p=find(m,area,address+i);if(!p) return exception(m,fc,2,out,cap);
            if(p!=previous) {
                if(!value(m,p,&sample)||!encode(&p->definition,sample.value,raw,NULL)) return exception(m,fc,4,out,cap);
                previous=p;
            }
            if(area<=PC_MODBUS_DISCRETE) out[2+i/8]|=(uint8_t)((sample.value!=0)<<(i%8));
            else { unsigned offset=(address+i-p->definition.address)*2;memcpy(out+2+i*2,raw+offset,2); }
        }
        out[0]=fc;out[1]=(uint8_t)bytes;m->stats.reads++;return 2+bytes;
    }
    if(area==PC_MODBUS_COIL) {
        size_t indices[1968];double values[1968];unsigned external=0;
        for(unsigned i=0;i<quantity;i++) { point *p=find(m,area,address+i);
            if(!p||!p->definition.writable) return exception(m,fc,2,out,cap);
            indices[i]=p->original;values[i]=single?be16(in+3)!=0:(in[6+i/8]>>(i%8))&1;external+=p->definition.external!=0;
        }
        if(external) { if(external!=quantity)return exception(m,fc,2,out,cap);return forward_write(m,fc,indices,values,quantity,pending,out,cap); }
        for(unsigned i=0;i<quantity;i++) {
            unsigned bit=single?be16(in+3)!=0:(in[6+i/8]>>(i%8))&1;
            apply(find(m,area,address+i),(double)bit,now,epoch);
        }
    } else {
        point *staged[123];double numbers[123];size_t count=0;
        for(unsigned i=0;i<quantity;) {
            point *p=find(m,area,address+i);
            if(!p||!p->definition.writable) return exception(m,fc,2,out,cap);
            unsigned width=pc_modbus_width(p->definition.type);
            if(p->definition.address!=address+i||i+width>quantity) return exception(m,fc,3,out,cap);
            if(!decode(&p->definition,in+(single?3:6)+i*2,&numbers[count])) return exception(m,fc,3,out,cap);
            staged[count++]=p;i+=width;
        }
        size_t indices[123];unsigned external=0;
        for(size_t i=0;i<count;i++) { indices[i]=staged[i]->original;external+=staged[i]->definition.external!=0; }
        if(external) { if(external!=count)return exception(m,fc,2,out,cap);return forward_write(m,fc,indices,numbers,count,pending,out,cap); }
        for(size_t i=0;i<count;i++) apply(staged[i],numbers[i],now,epoch);
    }
    memcpy(out,in,5);m->stats.writes++;m->stats.last_write_ms=epoch;return 5;
}
size_t pc_modbus_pdu(pc_modbus *m,const uint8_t *in,size_t n,uint8_t *out,size_t cap,uint64_t now,uint64_t epoch)
{ return pc_modbus_pdu_async(m,in,n,out,cap,now,epoch,NULL); }
void pc_modbus_set_writer(pc_modbus *m,pc_modbus_writer writer) { if(m)m->writer=writer; }
void pc_modbus_write_complete(pc_modbus *m,unsigned code,uint64_t epoch)
{ if(m) { if(code){m->stats.exceptions++;m->stats.last_exception=code;}else{m->stats.writes++;m->stats.last_write_ms=epoch;} } }
pc_modbus_stats pc_modbus_snapshot(const pc_modbus *m) { return m?m->stats:(pc_modbus_stats){0}; }
int pc_modbus_tcp_length(const uint8_t *b,size_t n)
{
    if(!b&&n) return -1;
    if(n<6) return 0;
    unsigned length=be16(b+4);
    return b[2]||b[3]||length<2||length>254?-1:(int)(length+6);
}
