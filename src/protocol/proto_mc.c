/* Self-authored Q/L-compatible 3E binary codec and immutable read plan. */
#include "proto_mc.h"
#include "proto_write.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <float.h>
struct pc_mc { size_t count,batches;pc_mc_point points[PC_MC_POINTS];pc_value values[PC_MC_POINTS];unsigned sorted[PC_MC_POINTS];pc_mc_batch plans[PC_MC_POINTS]; };
int pc_mc_device_parse(const char *s,pc_mc_device *out)
{
    static const struct { const char *name;unsigned code,bit,base; } table[]={
        {"SM",0x91,1,10},{"SD",0xa9,0,10},{"SB",0xa1,1,16},{"SW",0xb5,0,16},{"ZR",0xb0,0,16},
        {"D",0xa8,0,10},{"W",0xb4,0,16},{"R",0xaf,0,10},{"M",0x90,1,10},{"X",0x9c,1,16},
        {"Y",0x9d,1,16},{"L",0x92,1,10},{"F",0x93,1,10},{"B",0xa0,1,16}};
    if(!s||!out||strlen(s)>16) return 0;
    char upper[17];for(size_t i=0;i<=strlen(s);i++) upper[i]=(char)toupper((unsigned char)s[i]);
    for(size_t i=0;i<sizeof(table)/sizeof(*table);i++) {
        size_t prefix=strlen(table[i].name);if(strncmp(upper,table[i].name,prefix)) continue;
        const char *p=upper+prefix;if(!*p) return 0;uint32_t address=0;
        for(;*p;p++) {
            unsigned d=*p>='0'&&*p<='9'?(unsigned)(*p-'0'):*p>='A'&&*p<='F'?(unsigned)(*p-'A'+10):99;
            if(d>=table[i].base||address>(0xffffffu-d)/table[i].base) return 0;
            address=address*table[i].base+d;
        }
        *out=(pc_mc_device){.address=address,.code=(uint8_t)table[i].code,.bit=(uint8_t)table[i].bit,.base=(uint8_t)table[i].base};return 1;
    }
    return 0;
}
unsigned pc_mc_width(const pc_mc_point *p) { return p->type>=PC_VALUE_I32?2:1; }
static int valid(const pc_mc_point *p)
{
    if(!pc_value_key(p->key)||(unsigned)p->type>PC_VALUE_F32||!isfinite(p->scale)||!isfinite(p->offset)||fabs(p->scale)>1e12||fabs(p->offset)>1e12||
       (p->writable!=0&&p->writable!=1)||p->device.address>0x1000000u-pc_mc_width(p)) return 0;
    if(p->device.bit) return p->type==PC_VALUE_BOOL&&p->bit==-1&&p->scale==1&&p->offset==0;
    if(p->type==PC_VALUE_BOOL) return p->bit>=0&&p->bit<=15&&!p->writable&&p->order==PC_MODBUS_BA&&p->scale==1&&p->offset==0;
    if(p->bit!=-1||(p->writable&&p->scale==0)) return 0;
    return pc_mc_width(p)==1?(p->order==PC_MODBUS_AB||p->order==PC_MODBUS_BA):p->order>=PC_MODBUS_ABCD&&p->order<=PC_MODBUS_DCBA;
}
pc_mc *pc_mc_new(const pc_mc_point *points,size_t n)
{
    if(!points||!n||n>PC_MC_POINTS) return NULL;
    pc_mc *m=calloc(1,sizeof(*m));if(!m) return NULL;m->count=n;
    for(size_t i=0;i<n;i++) {
        if(!valid(points+i)) goto bad;
        for(size_t j=0;j<i;j++) if(!strcmp(points[i].key,points[j].key)) goto bad;
        m->points[i]=points[i];m->values[i]=(pc_value){.type=points[i].type,.quality=PC_VALUE_BAD,.access=PC_VALUE_READ|(points[i].writable?PC_VALUE_WRITE:0)};
        unsigned at=(unsigned)i;
        while(at) {
            unsigned prev=m->sorted[at-1];
            if(points[prev].device.code<points[i].device.code||(points[prev].device.code==points[i].device.code&&points[prev].device.address<=points[i].device.address)) break;
            m->sorted[at]=prev;at--;
        }
        m->sorted[at]=(unsigned)i;
    }
    for(unsigned i=0;i<n;i++) {
        const pc_mc_point *p=m->points+m->sorted[i];pc_mc_batch *b=m->batches?m->plans+m->batches-1:NULL;
        if(!b||b->code!=p->device.code||p->device.address>b->address+b->count) {
            b=m->plans+m->batches++;*b=(pc_mc_batch){.address=p->device.address,.code=p->device.code,.bit=p->device.bit,.first=i};
        }
        unsigned end=p->device.address+pc_mc_width(p)-b->address;
        if(end>b->count) b->count=end;
        b->last=i+1;
    }
    return m;
bad: free(m);return NULL;
}
void pc_mc_free(pc_mc *m) { free(m); }
size_t pc_mc_count(const pc_mc *m) { return m?m->count:0; }
size_t pc_mc_batches(const pc_mc *m) { return m?m->batches:0; }
const pc_mc_point *pc_mc_definition(const pc_mc *m,size_t i) { return m&&i<m->count?m->points+i:NULL; }
const pc_value *pc_mc_value(const pc_mc *m,size_t i) { return m&&i<m->count?m->values+i:NULL; }
void pc_mc_invalidate(pc_mc *m) { for(size_t i=0;m&&i<m->count;i++) m->values[i].quality=PC_VALUE_BAD; }
static void le16(unsigned char *p,unsigned v) { p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8); }
static unsigned u16(const unsigned char *p) { return (unsigned)p[0]|(unsigned)p[1]<<8; }
static size_t request(const pc_mc_batch *b,unsigned monitor,int writing,const unsigned char *payload,unsigned char *out,size_t cap)
{
    size_t data=writing?(b->bit?(b->count+1)/2:2*b->count):0;
    if(!monitor||monitor>65535||b->count>64||!b->count||cap<21+data) return 0;
    const unsigned char header[]={0x50,0,0,0xff,0xff,3,0};memcpy(out,header,sizeof(header));le16(out+7,(unsigned)(12+data));le16(out+9,monitor);
    le16(out+11,writing?0x1401:0x0401);le16(out+13,b->bit?1:0);
    out[15]=(unsigned char)b->address;out[16]=(unsigned char)(b->address>>8);out[17]=(unsigned char)(b->address>>16);out[18]=(unsigned char)b->code;le16(out+19,b->count);
    if(data) memcpy(out+21,payload,data);
    return 21+data;
}
size_t pc_mc_read(pc_mc *m,size_t i,unsigned monitor,unsigned char *out,size_t cap)
{ return m&&i<m->batches?request(m->plans+i,monitor,0,NULL,out,cap):0; }
int pc_mc_response_length(const unsigned char *p,size_t n)
{
    static const unsigned char header[]={0xd0,0,0,0xff,0xff,3,0};
    if(n<9) return 0;
    unsigned length=u16(p+7);if(memcmp(p,header,sizeof(header))||length<2||length>130) return -1;
    return (int)(9+length);
}
static void reorder(unsigned char *p,unsigned n,enum pc_modbus_order o)
{
    if(o==PC_MODBUS_BA||o==PC_MODBUS_BADC||o==PC_MODBUS_DCBA) for(unsigned i=0;i<n;i+=2) { unsigned char t=p[i];p[i]=p[i+1];p[i+1]=t; }
    if(o==PC_MODBUS_CDAB||o==PC_MODBUS_DCBA) { unsigned char a=p[0],b=p[1];p[0]=p[2];p[1]=p[3];p[2]=a;p[3]=b; }
}
static double decode(const pc_mc_point *p,const unsigned char *data)
{
    if(p->type==PC_VALUE_BOOL) return (u16(data)>>(unsigned)p->bit)&1;
    unsigned size=pc_mc_width(p)*2;unsigned char bytes[4];memcpy(bytes,data,size);reorder(bytes,size,p->order);
    uint32_t raw=0;for(unsigned i=0;i<size;i++) raw=raw<<8|bytes[i];double v=raw;
    if(p->type==PC_VALUE_I16) v=raw&0x8000?(double)raw-65536:raw;
    if(p->type==PC_VALUE_I32) { int32_t x;memcpy(&x,&raw,4);v=x; }
    if(p->type==PC_VALUE_F32) { float x;memcpy(&x,&raw,4);v=x; }
    return v*p->scale+p->offset;
}
int pc_mc_accept(pc_mc *m,size_t index,int writing,const unsigned char *bytes,size_t n,uint64_t now,uint64_t epoch,unsigned *end)
{
    int total=pc_mc_response_length(bytes,n);if(total<=0||(size_t)total!=n) return -1;
    *end=u16(bytes+9);
    if(writing) {
        if(*end) return -2;
        return n==11?1:-1;
    }
    if(!m||index>=m->batches) return -1;
    const pc_mc_batch *b=m->plans+index;const unsigned char *payload=bytes+11;
    size_t expected=b->bit?(b->count+1)/2:b->count*2;
    if(!*end&&n!=11+expected) return -1;
    if(!*end&&b->bit) for(unsigned i=0;i<expected*2;i++) {
        unsigned bit=(payload[i/2]>>(i%2?0:4))&15;if(bit>1||(i==b->count&&bit)) return -1;
    }
    for(unsigned k=b->first;k<b->last;k++) {
        unsigned index=m->sorted[k];
        const pc_mc_point *p=&m->points[index];
        unsigned off=p->device.address-b->address;
        double sample=NAN;
        if(!*end) sample=b->bit?(double)((payload[off/2]>>(off%2?0:4))&1):decode(p,payload+off*2);
        pc_value_observe_number(&m->values[index],sample,now,epoch);
    }
    return *end?-2:1;
}
static int encode(const pc_mc_point *p,double value,unsigned char *out)
{
    if(!isfinite(value)) return 0;
    if(p->device.bit) { if(value!=0&&value!=1) return 0;out[0]=(unsigned char)value;return 1; }
    double raw=p->type==PC_VALUE_F32?(value-p->offset)/p->scale:pc_write_raw(value,p->scale,p->offset,0);
    if(!isfinite(raw)) return 0;
    uint32_t bits;
    if(p->type==PC_VALUE_F32) { if(fabs(raw)>FLT_MAX) return 0;float f=(float)raw;memcpy(&bits,&f,4); }
    else {
        double lo=p->type==PC_VALUE_I16?-32768:p->type==PC_VALUE_I32?-2147483648.0:0;
        double hi=p->type==PC_VALUE_I16?32767:p->type==PC_VALUE_U16?65535:p->type==PC_VALUE_I32?2147483647.0:4294967295.0;
        if(raw<lo||raw>hi||floor(raw)!=raw) return 0;
        bits=raw<0?(uint32_t)(raw+4294967296.0):(uint32_t)raw;
    }
    unsigned size=pc_mc_width(p)*2;for(unsigned i=0;i<size;i++) out[size-1-i]=(unsigned char)(bits>>(i*8));reorder(out,size,p->order);return 1;
}
size_t pc_mc_write(pc_mc *m,const size_t *indices,const double *values,size_t count,unsigned monitor,unsigned char *out,size_t cap)
{
    if(!m||!count||count>m->count) return 0;
    size_t sorted[PC_MC_POINTS];for(size_t i=0;i<count;i++) {
        if(indices[i]>=m->count||!m->points[indices[i]].writable) return 0;
        sorted[i]=i;
        for(size_t j=0;j<i;j++) if(indices[j]==indices[i]) return 0;
        size_t k=i;while(k&&m->points[indices[sorted[k-1]]].device.address>m->points[indices[i]].device.address) { sorted[k]=sorted[k-1];k--; }sorted[k]=i;
    }
    const pc_mc_point *first=m->points+indices[sorted[0]];pc_mc_batch b={.address=first->device.address,.code=first->device.code,.bit=first->device.bit};unsigned char payload[128]={0};
    for(size_t i=0;i<count;i++) {
        const pc_mc_point *p=m->points+indices[sorted[i]];unsigned char encoded[4];
        if(p->device.code!=b.code||p->device.address!=b.address+b.count||!encode(p,values[sorted[i]],encoded)) return 0;
        if(b.bit) payload[b.count/2]|=(unsigned char)(encoded[0]<<(b.count%2?0:4));else memcpy(payload+b.count*2,encoded,pc_mc_width(p)*2);
        b.count+=pc_mc_width(p);
    }
    return request(&b,monitor,1,payload,out,cap);
}
void pc_mc_write_state(pc_mc *m,const size_t *indices,size_t n,enum pc_value_write result,uint64_t epoch)
{
    for(size_t i=0;m&&i<n;i++) if(indices[i]<m->count) {
        pc_value *v=m->values+indices[i];const pc_mc_point *written=m->points+indices[i];
        v->write_result=result;v->written_ms=epoch;
        if(result==PC_WRITE_NONE) continue; /* A queued write never reached the PLC. */
        for(size_t j=0;j<m->count;j++) {
            const pc_mc_point *alias=m->points+j;
            if(alias->device.code==written->device.code&&alias->device.address<written->device.address+pc_mc_width(written)&&written->device.address<alias->device.address+pc_mc_width(alias))
                m->values[j].quality=PC_VALUE_STALE;
        }
    }
}
