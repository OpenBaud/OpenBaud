#include "proto_ua_binary.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <limits.h>
#include <stdio.h>

ua_reader ua_read(pc_span s) { return (ua_reader){s.data,s.size,0,(!s.data&&s.size)!=0}; }
ua_writer ua_write(void *p,size_t n) { return (ua_writer){p,n,0,(!p&&n)!=0}; }
pc_span ua_take(ua_reader *r,size_t n)
{
    if(r->bad||n>r->n-r->at) { r->bad=1;return (pc_span){NULL,0}; }
    pc_span s={r->p?r->p+r->at:NULL,n};r->at+=n;return s;
}
void ua_bytes(ua_writer *w,const void *p,size_t n)
{
    if(w->bad||n>w->n-w->at||(!p&&n)) { w->bad=1;return; }
    if(n) memcpy(w->p+w->at,p,n);
    w->at+=n;
}
uint8_t ua_u8(ua_reader *r) { pc_span s=ua_take(r,1);return s.data?s.data[0]:0; }
uint16_t ua_u16(ua_reader *r) { uint16_t n=ua_u8(r);return n|(uint16_t)ua_u8(r)<<8; }
uint32_t ua_u32(ua_reader *r) { uint32_t n=0;for(unsigned i=0;i<4;i++) n|=(uint32_t)ua_u8(r)<<(8*i);return n; }
uint64_t ua_u64(ua_reader *r) { uint64_t n=0;for(unsigned i=0;i<8;i++) n|=(uint64_t)ua_u8(r)<<(8*i);return n; }
double ua_double(ua_reader *r) { uint64_t bits=ua_u64(r);double v;memcpy(&v,&bits,8);return v; }
void ua_put8(ua_writer *w,uint8_t n) { ua_bytes(w,&n,1); }
void ua_put16(ua_writer *w,uint16_t n) { for(unsigned i=0;i<2;i++) ua_put8(w,(uint8_t)(n>>(i*8))); }
void ua_put32(ua_writer *w,uint32_t n) { for(unsigned i=0;i<4;i++) ua_put8(w,(uint8_t)(n>>(i*8))); }
void ua_put64(ua_writer *w,uint64_t n) { for(unsigned i=0;i<8;i++) ua_put8(w,(uint8_t)(n>>(i*8))); }
void ua_put_double(ua_writer *w,double n) { uint64_t bits;memcpy(&bits,&n,8);ua_put64(w,bits); }
pc_span ua_string(ua_reader *r)
{
    int32_t n=(int32_t)ua_u32(r);if(n==-1) return (pc_span){NULL,0};
    if(n<0) { r->bad=1;return (pc_span){NULL,0}; }
    return ua_take(r,(size_t)n);
}
void ua_put_string(ua_writer *w,pc_span s)
{ if(s.size>INT32_MAX) { w->bad=1;return; }ua_put32(w,s.data?(uint32_t)s.size:UINT32_MAX);ua_bytes(w,s.data,s.size); }
void ua_cstring(ua_writer *w,const char *s) { ua_put_string(w,(pc_span){(const uint8_t *)s,s?strlen(s):0}); }
int ua_text_is(pc_span s,const char *text) { return text&&s.size==strlen(text)&&(!s.size||!memcmp(s.data,text,s.size)); }
int ua_utf8(pc_span s)
{
    if(!s.data&&s.size) return 0;
    for(size_t i=0;i<s.size;) {
        uint32_t v=s.data[i++];if(v<128) continue;
        unsigned more=v>=0xc2&&v<=0xdf?1:v>=0xe0&&v<=0xef?2:v>=0xf0&&v<=0xf4?3:0;
        if(!more||more>s.size-i) return 0;
        v&=(1u<<(6-more))-1;
        for(unsigned j=0;j<more;j++) { uint8_t c=s.data[i++];if((c&0xc0)!=0x80) return 0;v=v<<6|(c&63); }
        if(v<(more==1?128u:more==2?2048u:65536u)||v>0x10ffff||(v>=0xd800&&v<=0xdfff)) return 0;
    }
    return 1;
}
ua_node ua_numeric(uint16_t ns,uint32_t n) { return (ua_node){ns,0,n,{NULL,0}}; }
static ua_node node_decode(ua_reader *r,unsigned *flags)
{
    ua_node n={0};uint8_t enc=ua_u8(r);*flags=enc&0xc0;enc&=63;
    switch(enc) {
    case 0:n.number=ua_u8(r);break;
    case 1:n.ns=ua_u8(r);n.number=ua_u16(r);break;
    case 2:n.ns=ua_u16(r);n.number=ua_u32(r);break;
    case 3:case 5:n.ns=ua_u16(r);n.kind=enc;n.text=ua_string(r);if(enc==3&&!ua_utf8(n.text)) r->bad=1;break;
    case 4:n.ns=ua_u16(r);n.kind=4;n.text=ua_take(r,16);break;
    default:r->bad=1;
    }
    return n;
}
ua_node ua_node_read(ua_reader *r)
{ unsigned flags;ua_node n=node_decode(r,&flags);if(flags) r->bad=1;return n; }
ua_node ua_expanded_read(ua_reader *r,pc_span *uri,uint32_t *server)
{
    unsigned flags;ua_node n=node_decode(r,&flags);pc_span text={NULL,0};uint32_t index=0;
    if(flags&128) { text=ua_string(r);if(!ua_utf8(text)) r->bad=1; }
    if(flags&64) index=ua_u32(r);
    if(uri) *uri=text;
    if(server) *server=index;
    return n;
}
int ua_node_format(ua_node n,char *out,size_t cap)
{
    int used=n.kind?snprintf(out,cap,"ns=%u;s=",n.ns):snprintf(out,cap,"ns=%u;i=%u",n.ns,n.number);
    if(used<0||(size_t)used>=cap|| (n.kind&&n.kind!=3)) return 0;
    if(n.kind) { if(n.text.size>=cap-(size_t)used||memchr(n.text.data,0,n.text.size)) return 0;memcpy(out+used,n.text.data,n.text.size);out[used+n.text.size]=0; }
    return 1;
}
void ua_node_write(ua_writer *w,ua_node n)
{
    if(!n.kind) {
        if(!n.ns&&n.number<256) { ua_put8(w,0);ua_put8(w,(uint8_t)n.number); }
        else if(n.ns<256&&n.number<65536) { ua_put8(w,1);ua_put8(w,(uint8_t)n.ns);ua_put16(w,(uint16_t)n.number); }
        else { ua_put8(w,2);ua_put16(w,n.ns);ua_put32(w,n.number); }
    } else if(n.kind==3||n.kind==4||n.kind==5) {
        ua_put8(w,n.kind);ua_put16(w,n.ns);
        if(n.kind==4) { if(n.text.size!=16) w->bad=1;else ua_bytes(w,n.text.data,16); }
        else ua_put_string(w,n.text);
    } else w->bad=1;
}
int ua_node_equal(ua_node a,ua_node b)
{ return a.ns==b.ns&&a.kind==b.kind&&(!a.kind?a.number==b.number:(a.text.size==b.text.size&&(!a.text.size||!memcmp(a.text.data,b.text.data,a.text.size)))); }
int ua_node_parse(const char *s,ua_node *out)
{
    if(!s||!out) return 0;
    unsigned long long ns=0,id=0;char *end;
    if(!strncmp(s,"ns=",3)) { s+=3;if(*s<'0'||*s>'9') return 0;ns=strtoull(s,&end,10);if(ns>65535||*end!=';') return 0;s=end+1; }
    if(!strncmp(s,"i=",2)) { s+=2;if(*s<'0'||*s>'9'||strlen(s)>10) return 0;id=strtoull(s,&end,10);if(*end||id>UINT32_MAX) return 0;*out=ua_numeric((uint16_t)ns,(uint32_t)id);return 1; }
    if(!strncmp(s,"s=",2)&&s[2]&&strlen(s+2)<=192) { *out=(ua_node){(uint16_t)ns,3,0,{(const uint8_t *)s+2,strlen(s+2)}};return ua_utf8(out->text); }
    return 0;
}
ua_extension ua_extension_read(ua_reader *r)
{
    ua_extension e={0};e.id=ua_node_read(r);e.encoding=ua_u8(r);
    if(e.encoding==1||e.encoding==2) e.body=ua_string(r);
    else if(e.encoding) r->bad=1;
    return e;
}
void ua_null_extension(ua_writer *w) { ua_node_write(w,ua_numeric(0,0));ua_put8(w,0); }
void ua_localized(ua_writer *w,const char *s) { ua_put8(w,s?2:0);if(s) ua_cstring(w,s); }
void ua_skip_localized(ua_reader *r)
{ uint8_t mask=ua_u8(r);if(mask&~3) r->bad=1;if(mask&1) (void)ua_string(r);if(mask&2) (void)ua_string(r); }
void ua_skip_diagnostic(ua_reader *r,unsigned depth)
{
    if(depth>8) { r->bad=1;return; }
    unsigned mask=ua_u8(r);if(mask&128) r->bad=1;
    for(unsigned i=0;i<4;i++) if(mask&(1u<<i)) (void)ua_u32(r);
    if(mask&16) (void)ua_string(r);
    if(mask&32) (void)ua_u32(r);
    if(mask&64) ua_skip_diagnostic(r,depth+1);
}
static void skip_scalar(ua_reader *r,unsigned t)
{
    static const unsigned widths[]={0,1,1,1,2,2,4,4,8,8,4,8,0,8,16,0,0,0,0,4};
    if(t==0) return;
    if(t<20&&widths[t]) { pc_span s=ua_take(r,widths[t]);if(t==1&&s.size&&s.data[0]>1) r->bad=1;return; }
    if(t==12||t==15||t==16) { pc_span s=ua_string(r);if(t==12&&!ua_utf8(s)) r->bad=1; }
    else if(t==17) (void)ua_node_read(r);
    else if(t==20) { (void)ua_u16(r);(void)ua_string(r); }
    else if(t==21) ua_skip_localized(r);
    else if(t==22) (void)ua_extension_read(r);
    else r->bad=1; /* Nested Variant/DataValue and ExpandedNodeId not exposed. */
}
ua_variant ua_variant_read(ua_reader *r)
{
    size_t start=r->at;ua_variant v={0};uint8_t m=ua_u8(r);v.type=m&63;v.array=(m&128)!=0;v.count=1;
    if(v.type>25||(!v.array&&(m&64))) r->bad=1;
    if(v.array) { v.count=(int32_t)ua_u32(r);if(v.count< -1||v.count>4096) r->bad=1; }
    for(int32_t i=0;i<v.count&&!r->bad;i++) skip_scalar(r,v.type);
    if(m&64) {
        int32_t n=(int32_t)ua_u32(r);int64_t product=1;
        if(n<1||n>8) r->bad=1;
        for(int32_t i=0;i<n&&!r->bad;i++) { int32_t d=(int32_t)ua_u32(r);if(d<0||d>4096) r->bad=1;else product*=d;if(product>4096) r->bad=1; }
        if(product!=v.count) r->bad=1;
    }
    if(!r->bad) v.encoded=(pc_span){r->p+start,r->at-start};
    return v;
}
ua_data_value ua_data_read(ua_reader *r)
{
    ua_data_value d={0};d.mask=ua_u8(r);if(d.mask&~63) r->bad=1;
    if(d.mask&1) d.value=ua_variant_read(r);
    if(d.mask&2) d.status=ua_u32(r);
    if(d.mask&4) d.source_time=(int64_t)ua_u64(r);
    if(d.mask&8) d.server_time=(int64_t)ua_u64(r);
    if(d.mask&16) { if(!(d.mask&4)||ua_u16(r)>9999) r->bad=1; }
    if(d.mask&32) { if(!(d.mask&8)||ua_u16(r)>9999) r->bad=1; }
    return d;
}
int ua_number_valid(unsigned t,double n)
{
    if(!isfinite(n)) return 0;
    if(t==10) return n>=-3.4028234663852886e38&&n<=3.4028234663852886e38;
    if(t==11) return 1;
    if(floor(n)!=n) return 0;
    switch(t) {
    case 1:return n==0||n==1;case 2:return n>=-128&&n<=127;case 3:return n>=0&&n<=255;
    case 4:return n>=-32768&&n<=32767;case 5:return n>=0&&n<=65535;
    case 6:return n>=INT32_MIN&&n<=INT32_MAX;case 7:return n>=0&&n<=UINT32_MAX;
    case 8:return n>=-9007199254740991.0&&n<=9007199254740991.0;
    case 9:return n>=0&&n<=9007199254740991.0;
    default:return 0;
    }
}
void ua_number(ua_writer *w,unsigned t,double n)
{
    if(!ua_number_valid(t,n)) { w->bad=1;return; }
    if(t<=3) ua_put8(w,(uint8_t)(int)n);
    else if(t<=5) ua_put16(w,(uint16_t)(int)n);
    else if(t==6) ua_put32(w,(uint32_t)(int32_t)n);
    else if(t==7) ua_put32(w,(uint32_t)n);
    else if(t==8) ua_put64(w,(uint64_t)(int64_t)n);
    else if(t==9) ua_put64(w,(uint64_t)n);
    else if(t==10) { float f=(float)n;uint32_t bits;memcpy(&bits,&f,4);ua_put32(w,bits); }
    else ua_put_double(w,n);
}
int ua_variant_number(ua_variant v,size_t index,double *out)
{
    if(!out||v.type<1||v.type>11||v.count<=0||index>=(size_t)v.count||(!v.array&&index)) return 0;
    ua_reader r=ua_read(v.encoded);(void)ua_u8(&r);if(v.array) (void)ua_u32(&r);
    static const size_t sizes[]={0,1,1,1,2,2,4,4,8,8,4,8};(void)ua_take(&r,index*sizes[v.type]);double n=0;
    switch(v.type) {
    case 1:case 3:n=ua_u8(&r);break;case 2:n=(int8_t)ua_u8(&r);break;
    case 4:n=(int16_t)ua_u16(&r);break;case 5:n=ua_u16(&r);break;
    case 6:n=(int32_t)ua_u32(&r);break;case 7:n=ua_u32(&r);break;
    case 8:{int64_t i=(int64_t)ua_u64(&r);if(i< -INT64_C(9007199254740991)||i>INT64_C(9007199254740991)) return 0;n=(double)i;break;}
    case 9:{uint64_t i=ua_u64(&r);if(i>UINT64_C(9007199254740991)) return 0;n=(double)i;break;}
    case 10:{uint32_t bits=ua_u32(&r);float f;memcpy(&f,&bits,4);n=f;break;}
    case 11:n=ua_double(&r);break;
    }
    if(r.bad||!ua_number_valid(v.type,n)) return 0;
    *out=n;return 1;
}
int64_t ua_datetime(uint64_t ms)
{ return ms>(uint64_t)(INT64_MAX-INT64_C(116444736000000000))/10000?0:(int64_t)ms*10000+INT64_C(116444736000000000); }
uint64_t ua_epoch_ms(int64_t t) { return t<INT64_C(116444736000000000)?0:(uint64_t)(t-INT64_C(116444736000000000))/10000; }
