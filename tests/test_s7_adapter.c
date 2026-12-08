#include "plugin_s7.h"
#include <assert.h>
#include <stdio.h>
static long long clock_ms=1000;
long long gw_now_ms(void) { return clock_ms++; }
static uint64_t wall_ms=1700000000123ULL;
uint64_t gw_wall_ms(void) { return wall_ms; }
typedef struct { cJSON *data;unsigned sends,writes,opens,closes,timer,timer_calls,verified;int reject_send;char error[200];unsigned char frame[487];size_t size; } owner;
static int open_io(void *o) { ((owner *)o)->opens++;return 1; }
static void close_io(void *o,int handle) { assert(handle==1);((owner *)o)->closes++; }
static int send_io(void *o,int handle,const void *p,size_t n)
{ owner *s=o;if(s->reject_send) return -1;assert(handle==1&&n<=sizeof(s->frame));memcpy(s->frame,p,n);s->size=n;s->sends++;if(n>17&&s->frame[7]==0x32&&s->frame[17]==5) s->writes++;return 0; }
static void timer_io(void *o,unsigned n) { owner *s=o;s->timer=n;s->timer_calls++; }
static void report_io(void *o,cJSON *data,int verified) { owner *s=o;cJSON_Delete(s->data);s->data=data;s->verified=(unsigned)verified; }
static void status_io(void *o,const char *error) { snprintf(((owner *)o)->error,200,"%s",error); }
static const cJSON *get(const cJSON *o,const char *key) { return cJSON_GetObjectItemCaseSensitive(o,key); }
static const char *str(const cJSON *o,const char *key) { const cJSON *v=get(o,key);return cJSON_IsString(v)?v->valuestring:""; }
static const cJSON *last(owner *s) { return get(s->data,"lastWrite"); }
static const cJSON *channel(owner *s) { return cJSON_GetArrayItem(get(s->data,"channels"),0); }
static size_t reply(owner *s,unsigned char *r,int writing,unsigned value,unsigned error)
{
    size_t n=writing?22:27;memset(r,0,n);r[0]=3;r[3]=(unsigned char)n;r[4]=2;r[5]=0xf0;r[6]=0x80;r[7]=0x32;r[8]=3;r[11]=s->frame[11];r[12]=s->frame[12];r[14]=2;r[16]=writing?1:6;r[19]=writing?5:4;r[20]=1;r[21]=error?(unsigned char)error:255;
    if(!writing) { r[22]=4;r[24]=16;r[25]=(unsigned char)(value>>8);r[26]=(unsigned char)value; }return n;
}
static void read_reply(plugin_s7 *s,owner *o,unsigned value,int segment)
{
    unsigned char r[40];size_t n=reply(o,r,0,value,0);plugin_s7_event(s,5,NULL,0);
    if(segment) {
        unsigned char a[48];memcpy(a,r,7);a[3]=15;a[6]=0;memcpy(a+7,r+7,8);memcpy(a+15,r,7);a[18]=(unsigned char)(n-8);memcpy(a+22,r+15,n-15);
        unsigned timers=o->timer_calls;plugin_s7_event(s,2,a,10);plugin_s7_event(s,2,a+10,n-3);assert(o->timer_calls==timers+1);
    } else { plugin_s7_event(s,2,r,4);unsigned timers=o->timer_calls;plugin_s7_event(s,2,r+4,9);assert(o->timer_calls==timers);plugin_s7_event(s,2,r+13,n-13); }
}
static void connect_s7(plugin_s7 *s,owner *o)
{
    plugin_s7_event(s,4,NULL,0);plugin_s7_event(s,1,NULL,0);assert(o->size==22&&o->frame[5]==0xe0);plugin_s7_event(s,5,NULL,0);
    const unsigned char cc[]={3,0,0,22,17,0xd0,0,1,0,2,0,0xc0,1,10,0xc1,2,1,0,0xc2,2,3,1};
    plugin_s7_event(s,2,cc,8);plugin_s7_event(s,2,cc+8,sizeof(cc)-8);assert(o->size==25&&o->frame[17]==0xf0);plugin_s7_event(s,5,NULL,0);
    unsigned char setup[]={3,0,0,27,2,0xf0,0x80,0x32,3,0,0,0,0,0,8,0,0,0,0,0xf0,0,0,1,0,1,0,240};setup[11]=o->frame[11];setup[12]=o->frame[12];plugin_s7_event(s,2,setup,sizeof(setup));assert(o->size==31&&o->frame[17]==4);
}
static int write_call(plugin_s7 *s,const char *json,cJSON **out)
{ cJSON *a=cJSON_Parse(json);int code=plugin_s7_call(s,"s7_write",a,out);cJSON_Delete(a);return code; }
int main(void)
{
    cJSON *d=cJSON_Parse("{\"protocol\":\"siemens-s7\",\"points\":[{\"key\":\"v\",\"name\":\"Value\",\"device\":\"DB1.DBW0\",\"type\":\"uint16\",\"byteOrder\":\"AB\",\"writable\":true}]}");
    cJSON *c=cJSON_Parse("{\"pollInterval\":0.1,\"timeoutMs\":700,\"rack\":0,\"slot\":1,\"channels\":{\"device\":{\"transport\":\"tcp\",\"host\":\"127.0.0.1\",\"port\":102}}}");
    char error[200];assert(plugin_s7_config(d,c,error,sizeof(error)));cJSON_SetNumberValue((cJSON *)get(c,"slot"),32);assert(!plugin_s7_config(d,c,error,sizeof(error)));cJSON_SetNumberValue((cJSON *)get(c,"slot"),1);
    cJSON *schema=plugin_s7_schema();assert(schema&&get(get(get(schema,"properties"),"remoteTsap"),"advanced"));cJSON_Delete(schema);
    owner o={0};plugin_native_io io={.open=open_io,.close=close_io,.send=send_io,.timer=timer_io,.report=report_io,.status=status_io};plugin_s7 *s=plugin_s7_new(d,c,io,&o,0);assert(s);
    connect_s7(s,&o);read_reply(s,&o,42,1);assert(cJSON_IsTrue(get(o.data,"ok"))&&get(channel(&o),"value")->valuedouble==42&&get(o.data,"negotiatedPdu")->valueint==240);
    assert(get(channel(&o),"timestampMs")->valuedouble==1700000000123.0);
    cJSON *out=NULL;assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":65536}]}",&out)==400);cJSON_Delete(out);assert(o.writes==0);
    plugin_s7_event(s,4,NULL,0);plugin_s7_event(s,5,NULL,0);unsigned sends=o.sends;unsigned char old[40];size_t n=reply(&o,old,0,42,0);unsigned ref=(unsigned)old[11]*256+old[12];
    wall_ms=1700000000245ULL;
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":123}]}",&out)==0);cJSON_Delete(out);assert(o.sends==sends&&!strcmp(str(last(&o),"delivery"),"queued"));
    assert(get(last(&o),"timestampMs")->valuedouble==1700000000245.0);plugin_s7_event(s,2,old,n);
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":1}]}",&out)==409);cJSON_Delete(out);
    wall_ms=1700000000387ULL;
    plugin_s7_event(s,4,NULL,0);assert(o.writes==1&&o.frame[35]==0&&o.frame[36]==123&&((unsigned)o.frame[11]*256+o.frame[12])!=ref);
    assert(get(last(&o),"timestampMs")->valuedouble==1700000000387.0);
    wall_ms=1700000000488ULL;
    assert(!strcmp(str(last(&o),"delivery"),"pending_response")&&cJSON_IsNull(get(channel(&o),"value")));plugin_s7_event(s,5,NULL,0);unsigned char r[40];n=reply(&o,r,1,0,0);plugin_s7_event(s,2,r,n);assert(!strcmp(str(last(&o),"delivery"),"plc_acknowledged")&&cJSON_IsNull(get(channel(&o),"value")));
    assert(get(last(&o),"timestampMs")->valuedouble==1700000000488.0);
    assert(get(channel(&o),"writtenAtMs")->valuedouble==1700000000488.0);
    wall_ms=1700000000599ULL;
    plugin_s7_event(s,4,NULL,0);read_reply(s,&o,123,0);
    assert(get(channel(&o),"timestampMs")->valuedouble==1700000000599.0);assert(get(channel(&o),"value")->valuedouble==123);
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":456}]}",&out)==0);cJSON_Delete(out);plugin_s7_event(s,4,NULL,0);plugin_s7_event(s,5,NULL,0);plugin_s7_event(s,4,NULL,0);assert(!strcmp(str(last(&o),"delivery"),"uncertain")&&o.closes==1&&o.timer==1000);
    connect_s7(s,&o);read_reply(s,&o,456,0);assert(o.writes==2&&!strcmp(str(last(&o),"delivery"),"uncertain"));
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":789}]}",&out)==0);cJSON_Delete(out);plugin_s7_event(s,4,NULL,0);plugin_s7_event(s,5,NULL,0);n=reply(&o,r,1,0,5);plugin_s7_event(s,2,r,n);assert(!strcmp(str(last(&o),"delivery"),"plc_rejected")&&get(last(&o),"plcErrorCode")->valueint==5&&!strcmp(str(last(&o),"plcErrorKind"),"item"));
    connect_s7(s,&o);read_reply(s,&o,456,0);assert(get(last(&o),"plcErrorCode")->valueint==5);
    plugin_s7_event(s,4,NULL,0);plugin_s7_event(s,5,NULL,0);n=reply(&o,r,0,456,0);r[12]^=1;plugin_s7_event(s,2,r,n);assert(o.closes==3&&!cJSON_IsTrue(get(o.data,"ok")));
    connect_s7(s,&o);read_reply(s,&o,456,0);assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":1}]}",&out)==0);cJSON_Delete(out);sends=o.sends;plugin_s7_stop(s);assert(!strcmp(str(last(&o),"delivery"),"not_sent")&&sends==o.sends&&!cJSON_IsTrue(get(o.data,"ok")));plugin_s7_free(s);cJSON_Delete(o.data);memset(&o,0,sizeof(o));
    s=plugin_s7_new(d,c,io,&o,0);assert(s);
    connect_s7(s,&o);read_reply(s,&o,42,0);
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":123}]}",&out)==0);cJSON_Delete(out);
    sends=o.sends;o.reject_send=1;plugin_s7_event(s,4,NULL,0);
    assert(o.sends==sends&&!strcmp(str(last(&o),"delivery"),"not_sent"));
    plugin_s7_free(s);cJSON_Delete(o.data);memset(&o,0,sizeof(o));
    s=plugin_s7_new(d,c,io,&o,1);connect_s7(s,&o);read_reply(s,&o,42,0);assert(o.verified&&write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":1}]}",&out)==409);cJSON_Delete(out);plugin_s7_free(s);cJSON_Delete(o.data);cJSON_Delete(c);cJSON_Delete(d);
    puts("PASS actual S7 adapter: handshake, negotiated PDU, TCP/COTP splits, reference matching, queued writes, real readback, uncertainty, PLC errors, stop and read-only trial");return 0;
}
