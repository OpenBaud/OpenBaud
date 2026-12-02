/* Self-authored classic S7 ANY, RFC1006/COTP and bounded absolute read plan. */
#include "proto_s7.h"
#include <ctype.h>
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
struct pc_s7 { size_t count,batches;pc_s7_point points[PC_S7_POINTS];pc_value values[PC_S7_POINTS];unsigned sorted[PC_S7_POINTS];pc_s7_batch plans[PC_S7_POINTS]; };
static unsigned u16(const unsigned char *p) { return (unsigned)p[0]*256+p[1]; }
static void be16(unsigned char *p,unsigned n) { p[0]=(unsigned char)(n>>8);p[1]=(unsigned char)n; }
static int decimal(const char **s,unsigned maximum,unsigned *value)
{
    const char *p=*s;unsigned n=0;if(*p<'0'||*p>'9') return 0;
    do { unsigned d=(unsigned)(*p++-'0');if(n>(maximum-d)/10||d>maximum) return 0;n=n*10+d; } while(*p>='0'&&*p<='9');
    *s=p;*value=n;return 1;
}
int pc_s7_device_parse(const char *s,pc_s7_device *out)
{
    if(!s||!out||strlen(s)>31) return 0;
    char upper[32];size_t n=strlen(s);for(size_t i=0;i<=n;i++) upper[i]=(char)toupper((unsigned char)s[i]);
    const char *p=upper;unsigned db=0,area,width,address,bit=255;
    if(p[0]=='D'&&p[1]=='B') {
        p+=2;if(!decimal(&p,65535,&db)||!db||strncmp(p,".DB",3)) return 0;p+=3;area=0x84;
    } else { area=*p=='I'?0x81:*p=='Q'?0x82:*p=='M'?0x83:0;if(!area) return 0;p++; }
    if(*p=='B') { width=1;p++; } else if(*p=='W') { width=2;p++; } else if(*p=='D') { width=4;p++; }
    else { width=1;bit=0;if(area==0x84) { if(*p!='X') return 0;p++; } }
    if(!decimal(&p,0x1fffff,&address)||address>0x200000u-width) return 0;
    if(bit!=255) { if(*p++!='.'||!decimal(&p,7,&bit)) return 0; }
    if(*p) return 0;
    *out=(pc_s7_device){.address=address,.db=(uint16_t)db,.area=(uint8_t)area,.width=(uint8_t)width,.bit=(uint8_t)bit};return 1;
}
static int valid(const pc_s7_point *p)
{
    const pc_s7_device *d=&p->device;
    if(!pc_value_key(p->key)||d->area<0x81||d->area>0x84||(d->area==0x84?!d->db:d->db!=0)||
       (p->writable!=0&&p->writable!=1)||(p->writable&&d->area==0x81)||!isfinite(p->scale)||!isfinite(p->offset)||fabs(p->scale)>1e12||fabs(p->offset)>1e12) return 0;
    unsigned width=p->type==PC_VALUE_BOOL||p->type==PC_VALUE_I8||p->type==PC_VALUE_U8?1:p->type==PC_VALUE_I16||p->type==PC_VALUE_U16?2:p->type==PC_VALUE_I32||p->type==PC_VALUE_U32||p->type==PC_VALUE_F32?4:0;
    if(!width||width!=d->width||d->address>0x200000u-width) return 0;
    if(p->type==PC_VALUE_BOOL) return d->bit<8&&p->scale==1&&p->offset==0&&p->order==PC_MODBUS_AB;
    if(d->bit!=255||(p->writable&&p->scale==0)) return 0;
    return width<4?(p->order==PC_MODBUS_AB||p->order==PC_MODBUS_BA):p->order>=PC_MODBUS_ABCD&&p->order<=PC_MODBUS_DCBA;
}
pc_s7 *pc_s7_new(const pc_s7_point *points,size_t n)
{
    if(!points||!n||n>PC_S7_POINTS) return NULL;
    pc_s7 *m=calloc(1,sizeof(*m));if(!m) return NULL;m->count=n;
    for(unsigned i=0;i<n;i++) {
        if(!valid(points+i)) goto bad;
        for(unsigned j=0;j<i;j++) if(!strcmp(points[i].key,points[j].key)) goto bad;
        m->points[i]=points[i];m->values[i]=(pc_value){.type=points[i].type,.quality=PC_VALUE_BAD,.access=PC_VALUE_READ|(points[i].writable?PC_VALUE_WRITE:0)};
        unsigned at=i;
        while(at) {
            const pc_s7_device *a=&points[m->sorted[at-1]].device,*b=&points[i].device;
            if(a->area<b->area||(a->area==b->area&&(a->db<b->db||(a->db==b->db&&a->address<=b->address)))) break;
            m->sorted[at]=m->sorted[at-1];at--;
        }
        m->sorted[at]=i;
    }
    for(unsigned i=0;i<n;i++) {
        const pc_s7_device *d=&m->points[m->sorted[i]].device;pc_s7_batch *b=m->batches?m->plans+m->batches-1:NULL;
        if(!b||b->area!=d->area||b->db!=d->db||d->address>b->address+b->count) {
            b=m->plans+m->batches++;*b=(pc_s7_batch){.address=d->address,.area=d->area,.db=d->db,.first=i};
        }
        unsigned end=d->address+d->width-b->address;if(end>b->count) b->count=end;b->last=i+1;
    }
    return m;
bad:free(m);return NULL;
}
void pc_s7_free(pc_s7 *m) { free(m); }
size_t pc_s7_count(const pc_s7 *m) { return m?m->count:0; }
size_t pc_s7_batches(const pc_s7 *m) { return m?m->batches:0; }
const pc_s7_point *pc_s7_definition(const pc_s7 *m,size_t i) { return m&&i<m->count?m->points+i:NULL; }
const pc_value *pc_s7_value(const pc_s7 *m,size_t i) { return m&&i<m->count?m->values+i:NULL; }
void pc_s7_invalidate(pc_s7 *m) { for(size_t i=0;m&&i<m->count;i++) m->values[i].quality=PC_VALUE_BAD; }
int pc_s7_frame_length(const unsigned char *p,size_t n)
{ if(!p||n<4) return 0;unsigned size=u16(p+2);return p[0]!=3||p[1]||size<7||size>PC_S7_FRAME?-1:(int)size; }
size_t pc_s7_connect(unsigned local,unsigned remote,unsigned char *out,size_t cap)
{
    if(!local||local>65535||!remote||remote>65535||cap<22) return 0;
    const unsigned char request[]={3,0,0,22,17,0xe0,0,0,0,1,0,0xc1,2,0,0,0xc2,2,0,0,0xc0,1,10};
    memcpy(out,request,sizeof(request));be16(out+13,local);be16(out+17,remote);return sizeof(request);
}
int pc_s7_connected(const unsigned char *p,size_t n,unsigned local,unsigned remote,unsigned *tpdu)
{
    if(!p||n<11||pc_s7_frame_length(p,n)!=(int)n||p[4]+5u!=n||p[5]!=0xd0||u16(p+6)!=1||p[10]) return 0;
    unsigned found=0,exponent=0;
    for(size_t i=11;i<n;) {
        if(n-i<2) return 0;
        unsigned code=p[i++],size=p[i++];if(size>n-i) return 0;
        unsigned flag=code==0xc0?1:code==0xc1?2:code==0xc2?4:0;
        if(!flag||(found&flag)) return 0;
        found|=flag;
        if(code==0xc0) { if(size!=1||p[i]<9||p[i]>10) return 0;exponent=p[i]; }
        else if(size!=2||u16(p+i)!=(code==0xc1?local:remote)) return 0;
        i+=size;
    }
    if(!(found&1)) return 0;
    *tpdu=1u<<exponent;return 1;
}
static size_t header(unsigned char *out,size_t cap,unsigned reference,unsigned params,unsigned data)
{
    size_t n=17+params+data;if(!reference||reference>65535||n>cap||n>PC_S7_FRAME) return 0;
    memset(out,0,17);out[0]=3;be16(out+2,(unsigned)n);out[4]=2;out[5]=0xf0;out[6]=0x80;out[7]=0x32;out[8]=1;
    be16(out+11,reference);be16(out+13,params);be16(out+15,data);return n;
}
size_t pc_s7_setup(unsigned reference,unsigned char *out,size_t cap)
{ size_t n=header(out,cap,reference,8,0);if(n) { const unsigned char p[]={0xf0,0,0,1,0,1,1,0xe0};memcpy(out+17,p,8); }return n; }
static int ack(const unsigned char *p,size_t n,unsigned reference,unsigned limit,unsigned *params,unsigned *data,unsigned *error)
{
    if(!p||!error||n<19||pc_s7_frame_length(p,n)!=(int)n||p[4]!=2||p[5]!=0xf0||p[6]!=0x80||p[7]!=0x32||
       (p[8]!=2&&p[8]!=3)||p[9]||p[10]||u16(p+11)!=reference||n-7>limit) return -1;
    *params=u16(p+13);*data=u16(p+15);if(19u+*params+*data!=n) return -1;
    *error=u16(p+17);if(*error) return -2;
    return p[8]==3?1:-1;
}
int pc_s7_negotiated(const unsigned char *p,size_t n,unsigned reference,unsigned *pdu,unsigned *error)
{
    unsigned params,data;int result=ack(p,n,reference,PC_S7_PDU,&params,&data,error);if(result!=1) return result;
    if(params!=8||data||p[19]!=0xf0||p[20]||u16(p+21)!=1||u16(p+23)!=1||u16(p+25)<240||u16(p+25)>PC_S7_PDU) return -1;
    *pdu=u16(p+25);return 1;
}
static size_t request(const pc_s7_batch *b,int bit,unsigned reference,unsigned pdu,const unsigned char *payload,unsigned char *out,size_t cap)
{
    unsigned data=payload?4+(bit?1:b->count):0;
    if(!b->count||b->count>128||pdu<240||pdu>PC_S7_PDU||31u+data>pdu+7u||b->address>0x1fffff) return 0;
    size_t n=header(out,cap,reference,14,data);if(!n) return 0;
    out[17]=payload?5:4;out[18]=1;out[19]=0x12;out[20]=10;out[21]=0x10;out[22]=bit?1:2;
    be16(out+23,bit?1:b->count);be16(out+25,b->db);out[27]=(unsigned char)b->area;
    unsigned address=b->address*8+(bit?((unsigned)bit-1):0);out[28]=(unsigned char)(address>>16);out[29]=(unsigned char)(address>>8);out[30]=(unsigned char)address;
    if(payload) { out[31]=0;out[32]=bit?3:4;be16(out+33,bit?1:8*b->count);memcpy(out+35,payload,bit?1:b->count); }
    return n;
}
size_t pc_s7_read(pc_s7 *m,size_t i,unsigned reference,unsigned pdu,unsigned char *out,size_t cap)
{ return m&&i<m->batches?request(m->plans+i,0,reference,pdu,NULL,out,cap):0; }
static void reorder(unsigned char *p,unsigned size,enum pc_modbus_order order)
{
    if(size>1&&(order==PC_MODBUS_BA||order==PC_MODBUS_BADC||order==PC_MODBUS_DCBA)) for(unsigned i=0;i<size;i+=2) { unsigned char c=p[i];p[i]=p[i+1];p[i+1]=c; }
    if(size==4&&(order==PC_MODBUS_CDAB||order==PC_MODBUS_DCBA)) { unsigned char a=p[0],b=p[1];p[0]=p[2];p[1]=p[3];p[2]=a;p[3]=b; }
}
static double decode(const pc_s7_point *p,const unsigned char *data)
{
    if(p->type==PC_VALUE_BOOL) return (data[0]>>p->device.bit)&1;
    unsigned char bytes[4];unsigned size=p->device.width;memcpy(bytes,data,size);reorder(bytes,size,p->order);
    uint32_t raw=0;for(unsigned i=0;i<size;i++) raw=raw<<8|bytes[i];double value=raw;
    if(p->type==PC_VALUE_I8) value=raw&128?(double)raw-256:raw;
    if(p->type==PC_VALUE_I16) value=raw&32768?(double)raw-65536:raw;
    if(p->type==PC_VALUE_I32) { int32_t v;memcpy(&v,&raw,4);value=v; }
    if(p->type==PC_VALUE_F32) { float v;memcpy(&v,&raw,4);value=v; }
    return value*p->scale+p->offset;
}
int pc_s7_accept(pc_s7 *m,size_t index,int writing,const unsigned char *p,size_t n,unsigned reference,unsigned pdu,uint64_t now,uint64_t epoch,unsigned *error)
{
    unsigned params,data;int result=ack(p,n,reference,pdu,&params,&data,error);if(result!=1) return result;
    if(params!=2||p[19]!=(writing?5:4)||p[20]!=1) return -1;
    const unsigned char *payload=p+21;
    if(writing) { if(data!=1) return -1;if(payload[0]!=255) { *error=0x10000u|payload[0];return -2; }return 1; }
    if(!m||index>=m->batches||data<4) return -1;
    const pc_s7_batch *b=m->plans+index;
    if(payload[0]!=255) {
        if(data!=4||payload[1]||u16(payload+2)) return -1;
        *error=0x10000u|payload[0];
    } else if(payload[1]!=4||u16(payload+2)!=b->count*8||(data!=4+b->count&&!(b->count%2&&data==5+b->count&&payload[data-1]==0))) return -1;
    for(unsigned i=b->first;i<b->last;i++) {
        unsigned point=m->sorted[i];
        const pc_s7_point *p=&m->points[point];
        unsigned offset=p->device.address-b->address;
        double sample=*error?NAN:decode(p,payload+4+offset);
        pc_value_observe_number(&m->values[point],sample,now,epoch);
    }
    return *error?-2:1;
}
static int encode(const pc_s7_point *p,double value,unsigned char *out)
{
    if(!isfinite(value)) return 0;
    if(p->type==PC_VALUE_BOOL) { if(value!=0&&value!=1) return 0;out[0]=(unsigned char)value;return 1; }
    double raw=(value-p->offset)/p->scale;if(!isfinite(raw)) return 0;uint32_t bits;
    if(p->type==PC_VALUE_F32) { if(fabs(raw)>FLT_MAX) return 0;float f=(float)raw;memcpy(&bits,&f,4); }
    else {
        double lo=p->type==PC_VALUE_I8?-128:p->type==PC_VALUE_I16?-32768:p->type==PC_VALUE_I32?-2147483648.0:0;
        double hi=p->type==PC_VALUE_I8?127:p->type==PC_VALUE_U8?255:p->type==PC_VALUE_I16?32767:p->type==PC_VALUE_U16?65535:p->type==PC_VALUE_I32?2147483647.0:4294967295.0;
        double integral=round(raw),tolerance=4*DBL_EPSILON*fmax(1.0,fabs(raw));
        if(integral<lo||integral>hi||fabs(raw-integral)>tolerance) return 0;
        raw=integral;
        bits=raw<0?(uint32_t)(raw+4294967296.0):(uint32_t)raw;
    }
    unsigned size=p->device.width;for(unsigned i=0;i<size;i++) out[size-1-i]=(unsigned char)(bits>>(i*8));reorder(out,size,p->order);return 1;
}
size_t pc_s7_write(pc_s7 *m,const size_t *indices,const double *values,size_t count,unsigned reference,unsigned pdu,unsigned char *out,size_t cap)
{
    if(!m||!indices||!values||!count||count>m->count) return 0;
    size_t sorted[PC_S7_POINTS];
    for(size_t i=0;i<count;i++) {
        if(indices[i]>=m->count||!m->points[indices[i]].writable) return 0;
        for(size_t j=0;j<i;j++) if(indices[j]==indices[i]) return 0;
        size_t at=i;while(at&&m->points[indices[sorted[at-1]]].device.address>m->points[indices[i]].device.address) { sorted[at]=sorted[at-1];at--; }sorted[at]=i;
    }
    const pc_s7_point *first=m->points+indices[sorted[0]];pc_s7_batch batch={.address=first->device.address,.area=first->device.area,.db=first->device.db};unsigned char payload[128];
    if(first->type==PC_VALUE_BOOL) {
        if(count!=1||!encode(first,values[sorted[0]],payload)) return 0;
        batch.count=1;return request(&batch,first->device.bit+1,reference,pdu,payload,out,cap);
    }
    for(size_t i=0;i<count;i++) {
        const pc_s7_point *p=m->points+indices[sorted[i]];
        if(p->type==PC_VALUE_BOOL||p->device.area!=batch.area||p->device.db!=batch.db||p->device.address!=batch.address+batch.count||batch.count+p->device.width>sizeof(payload)||!encode(p,values[sorted[i]],payload+batch.count)) return 0;
        batch.count+=p->device.width;
    }
    return request(&batch,0,reference,pdu,payload,out,cap);
}
void pc_s7_write_state(pc_s7 *m,const size_t *indices,size_t n,enum pc_value_write state,uint64_t epoch)
{
    for(size_t i=0;m&&i<n;i++) if(indices[i]<m->count) {
        pc_value *v=m->values+indices[i];const pc_s7_device *written=&m->points[indices[i]].device;
        v->write_result=state;v->written_ms=epoch;
        if(state==PC_WRITE_NONE) continue; /* A queued write never reached the PLC. */
        for(size_t j=0;j<m->count;j++) {
            const pc_s7_device *alias=&m->points[j].device;
            if(written->bit<8&&alias->bit<8&&written->bit!=alias->bit) continue;
            if(alias->area==written->area&&alias->db==written->db&&alias->address<written->address+written->width&&written->address<alias->address+alias->width)
                m->values[j].quality=PC_VALUE_STALE;
        }
    }
}
