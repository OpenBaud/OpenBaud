#include "proto_mqtt.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct { unsigned connected,subscribed,published,messages,refused; uint16_t id; } events;
static int event(void *owner, const pc_mqtt_event *e)
{
    events *counts=owner;
    if (e->type==PC_MQTT_CONNECTED) counts->connected++;
    if (e->type==PC_MQTT_SUBSCRIBED) counts->subscribed++;
    if (e->type==PC_MQTT_PUBLISHED) counts->published++;
    if (e->type==PC_MQTT_MESSAGE) { counts->messages++; counts->id=(uint16_t)e->id; }
    if (e->type==PC_MQTT_REFUSED) counts->refused++;
    return 1;
}
static pc_mqtt *new_client(events *counts, unsigned keep_alive)
{
    pc_mqtt_config cfg={0}; cfg.client_id=(pc_span){(const uint8_t *)"test",4};
    cfg.clean_session=1; cfg.keep_alive=(uint16_t)keep_alive; cfg.timeout_ms=1000;
    cfg.event=event; cfg.owner=counts; pc_mqtt *m=pc_mqtt_new(&cfg); assert(m);
    assert(pc_mqtt_start(m,100)==1);
    pc_span connect=pc_mqtt_output(m);
    static const uint8_t expected[]={0x10,0x10,0,4,'M','Q','T','T',4,2,0,0,0,4,'t','e','s','t'};
    if (!keep_alive) assert(connect.size==sizeof(expected)&&pc_equal(connect.data,expected,sizeof(expected)));
    assert(pc_mqtt_written(m,connect.size)==1); return m;
}
static void online(pc_mqtt *m)
{
    static const uint8_t ack[]={0x20,2,0,0};
    for (size_t i=0; i<sizeof(ack); i++) {
        assert(pc_mqtt_input(m,(pc_span){ack+i,1})==1); assert(pc_mqtt_step(m,101,1)==1);
        assert(pc_mqtt_status(m)==(i+1==sizeof(ack)?PC_MQTT_ONLINE:PC_MQTT_CONNECTING));
    }
}
static void exchange(void)
{
    events counts={0}; pc_mqtt *m=new_client(&counts,0); online(m); assert(counts.connected==1);
    pc_span topic={(const uint8_t *)"a/b",3}; uint16_t id;
    assert(pc_mqtt_subscribe(m,topic,1,&id)==1);
    pc_span out=pc_mqtt_output(m); assert(out.size==10&&out.data[0]==0x82&&out.data[9]==1);
    assert(pc_mqtt_written(m,out.size)==1);
    uint8_t suback[]={0x90,3,(uint8_t)(id>>8),(uint8_t)id,1};
    assert(pc_mqtt_input(m,(pc_span){suback,sizeof(suback)})==1); assert(pc_mqtt_step(m,102,1)==1);
    assert(counts.subscribed==1);
    uint8_t payload[]={0,0xff,0x80,'x'};
    assert(pc_mqtt_publish(m,topic,(pc_span){payload,sizeof(payload)},1,1,&id)==1);
    out=pc_mqtt_output(m); assert(out.data[0]==0x33&&out.size==13); assert(pc_mqtt_written(m,out.size)==1);
    uint8_t ack[]={0x40,2,(uint8_t)(id>>8),(uint8_t)id};
    assert(pc_mqtt_input(m,(pc_span){ack,sizeof(ack)})==1); assert(pc_mqtt_step(m,103,1)==1);
    assert(counts.published==1);
    static const uint8_t receive[]={0x3a,10,0,3,'a','/','b',0x12,0x34,0,0xff,'x'};
    assert(pc_mqtt_input(m,(pc_span){receive,sizeof(receive)})==1); assert(pc_mqtt_step(m,104,1)==1);
    assert(counts.messages==1&&counts.id==0x1234);
    static const uint8_t puback[]={0x40,2,0x12,0x34}; out=pc_mqtt_output(m);
    assert(out.size==sizeof(puback)&&pc_equal(out.data,puback,sizeof(puback)));
    assert(pc_mqtt_written(m,out.size)==1); assert(pc_mqtt_disconnect(m)==1);
    out=pc_mqtt_output(m); assert(out.size==2&&out.data[0]==0xe0&&!out.data[1]); pc_mqtt_free(m);
}
static void limits(void)
{
    events counts={0}; pc_mqtt *m=new_client(&counts,0); online(m);
    for (unsigned i=0; i<PC_MQTT_INFLIGHT; i++)
        assert(pc_mqtt_publish(m,(pc_span){(const uint8_t *)"t",1},(pc_span){NULL,0},1,0,NULL)==1);
    assert(pc_mqtt_publish(m,(pc_span){(const uint8_t *)"t",1},(pc_span){NULL,0},1,0,NULL)==0);
    assert(pc_mqtt_step(m,1102,0)==1);   /* queued, not yet written: nothing is late */
    pc_span queued=pc_mqtt_output(m); assert(pc_mqtt_written(m,queued.size)==1); pc_mqtt_sent(m,1102);
    assert(pc_mqtt_step(m,2101,0)==1); assert(pc_mqtt_step(m,2102,0)<0); pc_mqtt_free(m);
    m=new_client(&counts,0); static const uint8_t malformed[]={0x20,0x80,0};
    assert(pc_mqtt_input(m,(pc_span){malformed,sizeof(malformed)})==1); assert(pc_mqtt_step(m,101,1)<0); pc_mqtt_free(m);
    m=new_client(&counts,0); static const uint8_t too_large[]={0x20,0xff,0xff,0x7f};
    assert(pc_mqtt_input(m,(pc_span){too_large,sizeof(too_large)})==1); assert(pc_mqtt_step(m,101,1)<0); pc_mqtt_free(m);
    m=new_client(&counts,0); static const uint8_t illegal_session[]={0x20,2,1,0};
    assert(pc_mqtt_input(m,(pc_span){illegal_session,sizeof(illegal_session)})==1); assert(pc_mqtt_step(m,101,1)<0); pc_mqtt_free(m);
    m=new_client(&counts,0); static const uint8_t refused[]={0x20,2,0,5};
    assert(pc_mqtt_input(m,(pc_span){refused,sizeof(refused)})==1); assert(pc_mqtt_step(m,101,1)<0); assert(counts.refused==1); pc_mqtt_free(m);
}
static void heartbeat(void)
{
    events counts={0}; pc_mqtt *m=new_client(&counts,1); online(m); pc_mqtt_sent(m,101);
    assert(pc_mqtt_step(m,1100,0)==1); assert(!pc_mqtt_output(m).size);
    assert(pc_mqtt_step(m,1101,0)==1); pc_span out=pc_mqtt_output(m);
    assert(out.size==2&&out.data[0]==0xc0&&!out.data[1]); assert(pc_mqtt_written(m,2)==1);
    static const uint8_t response[]={0xd0,0}; assert(pc_mqtt_input(m,(pc_span){response,2})==1);
    pc_mqtt_sent(m,1101); assert(pc_mqtt_step(m,1102,1)==1);
    assert(pc_mqtt_step(m,2101,0)==1); out=pc_mqtt_output(m); assert(out.size==2&&out.data[0]==0xc0);
    assert(pc_mqtt_step(m,3200,0)==1);   /* the PINGREQ still waits in the queue: no answer is due yet */
    assert(pc_mqtt_written(m,2)==1); pc_mqtt_sent(m,3200); assert(pc_mqtt_step(m,4199,0)==1); assert(pc_mqtt_step(m,4200,0)<0); pc_mqtt_free(m);
}
/* A slow uplink: a QoS 1 PUBLISH waits behind a large queue for longer than the timeout; its deadline only
 * starts once its own bytes are written. */
static void slow_uplink(void)
{
    events counts={0}; pc_mqtt *m=new_client(&counts,0); online(m);
    static uint8_t big[16000]; uint16_t first,second;
    assert(pc_mqtt_publish(m,(pc_span){(const uint8_t *)"t",1},(pc_span){big,sizeof(big)},1,0,&first)==1);
    assert(pc_mqtt_publish(m,(pc_span){(const uint8_t *)"t",1},(pc_span){big,100},1,0,&second)==1);
    pc_span out=pc_mqtt_output(m); size_t total=out.size;
    assert(pc_mqtt_written(m,8000)==1); assert(pc_mqtt_step(m,5000,0)==1);   /* 5 s for the first half */
    pc_mqtt_sent(m,5000);
    assert(pc_mqtt_written(m,total-8000)==1);
    assert(pc_mqtt_step(m,9000,0)==1); /* transport queue still blocked */
    pc_mqtt_sent(m,9000); assert(pc_mqtt_step(m,9999,0)==1);
    uint8_t ack[]={0x40,2,(uint8_t)(first>>8),(uint8_t)first,0x40,2,(uint8_t)(second>>8),(uint8_t)second};
    assert(pc_mqtt_input(m,(pc_span){ack,sizeof(ack)})==1); assert(pc_mqtt_step(m,10000,2)==1); assert(counts.published==2);
    pc_mqtt_free(m);
}
/* Received packets waiting to be worked off: no deadline is checked, but PINGREQ still goes out. */
static void ping_under_load(void)
{
    events counts={0}; pc_mqtt *m=new_client(&counts,1); online(m); pc_mqtt_sent(m,101);
    static const uint8_t message[]={0x30,5,0,1,'a','h','i'};
    for (unsigned i=0; i<4; i++) assert(pc_mqtt_input(m,(pc_span){message,sizeof(message)})==1);
    assert(pc_mqtt_step(m,1101,1)==1); assert(pc_mqtt_has_work(m));
    pc_span out=pc_mqtt_output(m); assert(out.size==2&&out.data[0]==0xc0); pc_mqtt_free(m);
}
/* A topic with a control character is taken, not a reason to drop the connection; a wildcard still is. */
static void received_topics(void)
{
    events counts={0}; pc_mqtt *m=new_client(&counts,0); online(m);
    static const uint8_t tab[]={0x30,6,0,3,'a','\t','b','x'};
    assert(pc_mqtt_input(m,(pc_span){tab,sizeof(tab)})==1); assert(pc_mqtt_step(m,102,1)==1); assert(counts.messages==1);
    static const uint8_t wildcard[]={0x30,6,0,3,'a','/','+','x'};
    assert(pc_mqtt_input(m,(pc_span){wildcard,sizeof(wildcard)})==1); assert(pc_mqtt_step(m,103,1)<0); pc_mqtt_free(m);
    m=new_client(&counts,0); online(m);
    assert(pc_mqtt_publish(m,(pc_span){(const uint8_t *)"t",1},(pc_span){NULL,0},1,0,NULL)==1);
    assert(pc_mqtt_disconnect(m)==0); assert(pc_mqtt_disconnect_now(m)==1);
    pc_span out=pc_mqtt_output(m); assert(out.size>=2&&out.data[out.size-2]==0xe0&&!out.data[out.size-1]);
    assert(pc_mqtt_status(m)==PC_MQTT_STOPPED); pc_mqtt_free(m);
}
static void strings(void)
{
    assert(pc_mqtt_utf8((pc_span){(const uint8_t *)"abc",3}));
    static const uint8_t chinese[]={0xe8,0xae,0xbe,0xe5,0xa4,0x87}; assert(pc_mqtt_utf8((pc_span){chinese,6}));
    static const uint8_t bad[][4]={{0},{0xc0,0x80},{0xed,0xa0,0x80},{0xf4,0x90,0x80,0x80},{0xe2,0x82,0},{0xef,0xbf,0xbf}};
    const unsigned lengths[]={1,2,3,4,2,3};
    for (unsigned i=0; i<6; i++) assert(!pc_mqtt_utf8((pc_span){bad[i],lengths[i]}));
    const char *valid[]={"#","+/x","a/+","a/#","a//b","$SYS/x"};
    const char *invalid[]={"","a#","a/+x","a/#/b","a/x+"};
    for (unsigned i=0; i<6; i++) assert(pc_mqtt_topic((pc_span){(const uint8_t *)valid[i],strlen(valid[i])},1));
    for (unsigned i=0; i<5; i++) assert(!pc_mqtt_topic((pc_span){(const uint8_t *)invalid[i],strlen(invalid[i])},1));
    assert(!pc_mqtt_topic((pc_span){(const uint8_t *)"a/+",3},0));
}
int main(void)
{
    strings(); exchange(); limits(); heartbeat(); slow_uplink(); ping_under_load(); received_topics();
    puts("MQTT wire, fragmentation, limits, heartbeat, slow uplink, received topics and disconnect passed"); return 0;
}
