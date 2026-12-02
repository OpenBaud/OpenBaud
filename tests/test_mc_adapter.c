/* Portable state-machine checks against the real C adapter and independent
 * literal PLC responses. No socket/runtime implementation is substituted. */
#include "plugin_mc.h"
#include <assert.h>
#include <stdio.h>
static long long clock_ms=1000;
long long gw_now_ms(void) { return clock_ms++; }
static uint64_t wall_ms=1700000000123ULL;
uint64_t gw_wall_ms(void) { return wall_ms; }
typedef struct { cJSON *data;unsigned sends,writes,opens,closes,timer,verified;int reject_send;char error[200];unsigned char frame[149];size_t length; } owner;
static int open_io(void *o) { ((owner *)o)->opens++;return 1; }
static void close_io(void *o,int handle) { assert(handle==1);((owner *)o)->closes++; }
static int send_io(void *o,int handle,const void *p,size_t n)
{ owner *s=o;if(s->reject_send) return -1;assert(handle==1&&n<=sizeof(s->frame));memcpy(s->frame,p,n);s->length=n;s->sends++;if(s->frame[12]==0x14)s->writes++;return 0; }
static void timer_io(void *o,unsigned n) { ((owner *)o)->timer=n; }
static void report_io(void *o,cJSON *data,int verified) { owner *s=o;cJSON_Delete(s->data);s->data=data;s->verified=(unsigned)verified; }
static void status_io(void *o,const char *error) { snprintf(((owner *)o)->error,200,"%s",error); }
static const char *str(const cJSON *o,const char *key) { const cJSON *v=cJSON_GetObjectItemCaseSensitive(o,key);return cJSON_IsString(v)?v->valuestring:""; }
static const cJSON *last(owner *s) { return cJSON_GetObjectItemCaseSensitive(s->data,"lastWrite"); }
static const cJSON *channel(owner *s) { return cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(s->data,"channels"),0); }
static void read_reply(plugin_mc *s,unsigned value)
{
    unsigned char r[]={0xd0,0,0,255,255,3,0,4,0,0,0,0,0};r[11]=(unsigned char)value;r[12]=(unsigned char)(value>>8);
    plugin_mc_event(s,5,NULL,0);plugin_mc_event(s,2,r,8);plugin_mc_event(s,2,r+8,5);
}
static int write_call(plugin_mc *s,const char *json,cJSON **out)
{ cJSON *a=cJSON_Parse(json);int result=plugin_mc_call(s,"mc_write",a,out);cJSON_Delete(a);return result; }
int main(void)
{
    cJSON *d=cJSON_Parse("{\"protocol\":\"melsec-mc\",\"points\":[{\"key\":\"v\",\"name\":\"Value\",\"device\":\"D100\",\"type\":\"uint16\",\"byteOrder\":\"BA\",\"writable\":true}]}");
    cJSON *c=cJSON_Parse("{\"pollInterval\":0.1,\"timeoutMs\":700,\"channels\":{\"device\":{\"transport\":\"tcp\",\"host\":\"127.0.0.1\",\"port\":5000}}}");
    char error[200]={0};assert(plugin_mc_validate(d,error,sizeof(error))&&plugin_mc_config(d,c,error,sizeof(error)));
    cJSON *host=cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(c,"channels"),"device"),"host");
    cJSON_SetValuestring(host,"127.00.0.1");assert(!plugin_mc_config(d,c,error,sizeof(error)));cJSON_SetValuestring(host,"127.0.0.1");
    owner o={0};plugin_native_io io={.open=open_io,.close=close_io,.send=send_io,.timer=timer_io,.report=report_io,.status=status_io};
    plugin_mc *s=plugin_mc_new(d,c,io,&o,0);assert(s);plugin_mc_event(s,4,NULL,0);assert(o.opens==1&&!o.sends);plugin_mc_event(s,1,NULL,0);assert(o.sends==1&&o.frame[11]==1&&o.frame[12]==4);read_reply(s,42);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(o.data,"ok"))&&cJSON_GetObjectItem(channel(&o),"value")->valuedouble==42);
    assert(cJSON_GetObjectItem(channel(&o),"timestampMs")->valuedouble==1700000000123.0);
    cJSON *out=NULL;assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":70000}]}",&out)==400);cJSON_Delete(out);assert(o.writes==0);
    wall_ms=1700000000245ULL;
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":123}]}",&out)==0);cJSON_Delete(out);assert(!strcmp(str(last(&o),"delivery"),"queued")&&!o.writes);
    assert(cJSON_GetObjectItem(last(&o),"timestampMs")->valuedouble==1700000000245.0);
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":222}]}",&out)==409);cJSON_Delete(out);
    wall_ms=1700000000387ULL;
    plugin_mc_event(s,4,NULL,0);assert(o.writes==1&&o.frame[21]==123&&!strcmp(str(last(&o),"delivery"),"pending_response")&&cJSON_IsNull(cJSON_GetObjectItem(channel(&o),"value")));plugin_mc_event(s,5,NULL,0);
    assert(cJSON_GetObjectItem(last(&o),"timestampMs")->valuedouble==1700000000387.0);
    wall_ms=1700000000488ULL;
    const unsigned char ack[]={0xd0,0,0,255,255,3,0,2,0,0,0};plugin_mc_event(s,2,ack,sizeof(ack));
    assert(!strcmp(str(last(&o),"delivery"),"plc_acknowledged")&&cJSON_IsNull(cJSON_GetObjectItem(channel(&o),"value")));
    assert(cJSON_GetObjectItem(last(&o),"timestampMs")->valuedouble==1700000000488.0);
    assert(cJSON_GetObjectItem(channel(&o),"writtenAtMs")->valuedouble==1700000000488.0);
    wall_ms=1700000000599ULL;
    plugin_mc_event(s,4,NULL,0);read_reply(s,123);
    assert(cJSON_GetObjectItem(channel(&o),"timestampMs")->valuedouble==1700000000599.0);assert(cJSON_GetObjectItem(channel(&o),"value")->valuedouble==123&&!strcmp(str(channel(&o),"writeResult"),"plc_acknowledged"));
    /* Queue during a read without changing the read deadline or sending a
     * second transaction. Losing the subsequent write reply is uncertain. */
    plugin_mc_event(s,4,NULL,0);plugin_mc_event(s,5,NULL,0);unsigned sends=o.sends;
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":456}]}",&out)==0);cJSON_Delete(out);assert(o.sends==sends&&o.timer==700);
    unsigned char read[]={0xd0,0,0,255,255,3,0,4,0,0,0,123,0};plugin_mc_event(s,2,read,sizeof(read));plugin_mc_event(s,4,NULL,0);plugin_mc_event(s,5,NULL,0);plugin_mc_event(s,4,NULL,0);
    assert(!strcmp(str(last(&o),"delivery"),"uncertain")&&o.writes==2&&o.closes==1&&o.timer==1000);
    plugin_mc_event(s,4,NULL,0);plugin_mc_event(s,1,NULL,0);read_reply(s,456);assert(o.writes==2&&!strcmp(str(last(&o),"delivery"),"uncertain"));
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":789}]}",&out)==0);cJSON_Delete(out);plugin_mc_event(s,4,NULL,0);plugin_mc_event(s,5,NULL,0);
    const unsigned char rejected[]={0xd0,0,0,255,255,3,0,2,0,0x51,0xc0};plugin_mc_event(s,2,rejected,sizeof(rejected));assert(!strcmp(str(last(&o),"delivery"),"plc_rejected")&&cJSON_GetObjectItem(last(&o),"endCode")->valueint==0xc051);
    plugin_mc_event(s,4,NULL,0);plugin_mc_event(s,1,NULL,0);read_reply(s,456);assert(cJSON_GetObjectItem(last(&o),"endCode")->valueint==0xc051);
    plugin_mc_event(s,4,NULL,0);plugin_mc_event(s,5,NULL,0);assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":1}]}",&out)==0);cJSON_Delete(out);sends=o.sends;
    assert(!plugin_mc_stop(s)&&!strcmp(str(last(&o),"delivery"),"not_sent")&&!strcmp(str(o.data,"state"),"stopped"));assert(o.sends==sends);plugin_mc_free(s);cJSON_Delete(o.data);memset(&o,0,sizeof(o));
    s=plugin_mc_new(d,c,io,&o,0);assert(s);
    plugin_mc_event(s,4,NULL,0);plugin_mc_event(s,1,NULL,0);read_reply(s,42);
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":123}]}",&out)==0);cJSON_Delete(out);
    sends=o.sends;o.reject_send=1;plugin_mc_event(s,4,NULL,0);
    assert(o.sends==sends&&!strcmp(str(last(&o),"delivery"),"not_sent"));
    plugin_mc_free(s);cJSON_Delete(o.data);memset(&o,0,sizeof(o));
    s=plugin_mc_new(d,c,io,&o,1);plugin_mc_event(s,4,NULL,0);plugin_mc_event(s,1,NULL,0);read_reply(s,42);assert(o.verified==1);
    assert(write_call(s,"{\"values\":[{\"key\":\"v\",\"value\":1}]}",&out)==409);cJSON_Delete(out);plugin_mc_free(s);cJSON_Delete(o.data);cJSON_Delete(d);cJSON_Delete(c);
    puts("PASS actual MC adapter: schema/IP validation, fragmented reads, bounded write slot, acknowledged readback, timeout uncertainty, no replay, PLC end codes, stop and read-only trial");return 0;
}
