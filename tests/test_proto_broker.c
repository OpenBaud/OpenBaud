#include "proto_broker.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
typedef struct { unsigned closes,sends,publications[128];int full; } owner;
static uint64_t auth(void *p,pc_span c,pc_span u,pc_span pass) { (void)p;(void)c;(void)u;(void)pass;return 7; }
static int allow(void *p,uint64_t a,pc_span s,enum pc_broker_permission op) { (void)p;(void)a;(void)s;(void)op;return 1; }
static int send_bytes(void *p,uint64_t id,pc_span bytes) { owner *o=p;assert(id>>16);assert(bytes.size<=16384);o->sends++;if(bytes.size&&(bytes.data[0]>>4)==3&&!o->full) o->publications[(id&65535)-1]++;return !o->full; }
static void close_peer(void *p,uint64_t id) { owner *o=p;assert(id>>16);o->closes++; }
static pc_broker_config config(owner *o)
{
    return (pc_broker_config){.connections=8,.sessions=16,.subscriptions=32,.subscriptions_per_session=8,
        .queued_per_session=8,.inflight_per_session=4,.retained=8,.queued_bytes_per_session=32768,.memory_budget=262144,
        .connect_timeout_ms=1000,.blocked_timeout_ms=1000,.authenticate=auth,.authorize=allow,.send=send_bytes,.close=close_peer,.owner=o};
}
static const uint8_t connect_clean[]={0x10,13,0,4,'M','Q','T','T',4,2,0,30,0,1,'x'};
static const uint8_t subscribe[]={0x82,8,0,1,0,3,'a','/','#',2};
static const uint8_t publish2[]={0x34,9,0,3,'a','/','b',0,9,'o','k'};
static void feed(pc_broker *b,uint64_t id,const uint8_t *p,size_t n,uint64_t now)
{
    if(pc_broker_input(b,id,(pc_span){p,n})) assert(pc_broker_step(b,now,64)>=0);
}
static void scheduling(void)
{
    owner o={0};pc_broker_config c=config(&o);c.retained=24;
    pc_broker *b=pc_broker_new(&c);uint64_t id=65537;
    assert(b&&!pc_broker_has_work(b)&&pc_broker_open(b,id,1000));
    feed(b,id,connect_clean,sizeof(connect_clean),1000);
    /* Only the last retained topic matches, beyond two replay batches. */
    for(unsigned i=0;i<17;i++) {
        uint8_t pub[]={0x31,6,0,3,i==16?'a':'b','/',(uint8_t)('A'+i),'v'};
        feed(b,id,pub,sizeof(pub),1001+i);
    }
    feed(b,id,subscribe,sizeof(subscribe),1020);
    for(unsigned i=0;i<8&&pc_broker_has_work(b);i++) assert(pc_broker_step(b,1021+i,64)==0);
    assert(o.publications[0]==1&&!pc_broker_has_work(b));
    /* Neither a partial frame nor a full transport can advance on its own. */
    const uint8_t ping[]={0xc0,0};
    feed(b,id,ping,1,1030);assert(!pc_broker_has_work(b));
    o.full=1;feed(b,id,ping+1,1,1031);
    assert(pc_broker_step(b,1032,64)==0&&!pc_broker_has_work(b));
    o.full=0;assert(pc_broker_step(b,1033,64)==0);
    assert(pc_broker_step(b,1034,64)==0&&!pc_broker_has_work(b));
    pc_broker_free(b);

    /* A one-peer budget must reach the second socket before going idle. */
    b=pc_broker_new(&c);assert(b&&pc_broker_open(b,id,1000)&&pc_broker_open(b,id+1,1000));
    assert(pc_broker_input(b,id+1,(pc_span){connect_clean,sizeof(connect_clean)}));
    assert(pc_broker_step(b,1001,1)==0&&pc_broker_has_work(b));
    assert(pc_broker_step(b,1002,1)==1);
    for(unsigned i=0;i<4&&pc_broker_has_work(b);i++) assert(pc_broker_step(b,1003+i,1)==0);
    assert(!pc_broker_has_work(b));pc_broker_free(b);
    puts("PASS bounded follow-up for replay and rotating peers, idle on incomplete or blocked I/O");
}
int main(void)
{
    scheduling();
    owner o={0};pc_broker_config c=config(&o);pc_broker *b=pc_broker_new(&c);assert(b);size_t baseline=pc_broker_snapshot(b).memory_bytes;
    uint64_t id=UINT64_C(65537);assert(!pc_broker_open(b,1,1000));assert(pc_broker_open(b,id,1000));assert(!pc_broker_open(b,id+65536,1000));
    feed(b,id,connect_clean,sizeof(connect_clean),1000);feed(b,id,subscribe,sizeof(subscribe),1001);feed(b,id,publish2,sizeof(publish2),1002);
    assert(pc_broker_snapshot(b).inbound_qos2==1);uint8_t rel[]={0x62,2,0,9};feed(b,id,rel,sizeof(rel),1003);
    assert(pc_broker_snapshot(b).inbound_qos2==0&&pc_broker_snapshot(b).queued==1);
    assert(pc_broker_forget(b,(pc_span){(const uint8_t *)"x",1}));
    pc_broker_stats s=pc_broker_snapshot(b);assert(!s.connections&&!s.sessions&&!s.subscriptions&&!s.queued&&s.memory_bytes==baseline);
    assert(!pc_broker_input(b,id,(pc_span){connect_clean,sizeof(connect_clean)}));assert(pc_broker_open(b,id+65536,1004));pc_broker_closed(b,id);
    assert(pc_broker_snapshot(b).connections==1);assert(pc_broker_step(b,2005,8)==0);assert(!pc_broker_snapshot(b).connections);pc_broker_free(b);
    puts("PASS session removal releases trie/queues, generation IDs and CONNECT timeout");
    /* Authenticated plaintext may already contain DISCONNECT when TLS reports
     * EOF. Process it before deciding whether an accepted Will is emitted. */
    b=pc_broker_new(&c);assert(b);assert(pc_broker_open(b,id,1000));
    uint8_t connect_will[]={0x10,21,0,4,'M','Q','T','T',4,6,0,30,0,1,'x',0,3,'a','/','b',0,1,'w'};
    feed(b,id,connect_will,sizeof(connect_will),1000);
    const uint8_t end[]={0xc0,0,0xe0,0};assert(pc_broker_input(b,id,(pc_span){end,sizeof(end)}));pc_broker_closed(b,id);
    assert(pc_broker_step(b,1001,8)==1);assert(pc_broker_step(b,1002,8)==1);
    s=pc_broker_snapshot(b);assert(!s.connections&&!s.published&&!s.will_dropped);pc_broker_free(b);
    puts("PASS buffered DISCONNECT suppresses Will even after transport EOF");
    /* Allocation failures, short/fractured packets and seeded packet mutations
     * exercise ownership on the failure paths under ASAN/UBSAN. */
    for(size_t limit=512;limit<8192;limit+=31) { c.memory_budget=limit;b=pc_broker_new(&c);if(b) { assert(pc_broker_open(b,id,1000)||pc_broker_snapshot(b).memory_bytes<=limit);pc_broker_free(b); } }
    c=config(&o);unsigned mutations=0;const uint8_t *seeds[]={connect_clean,subscribe,publish2};size_t sizes[]={sizeof(connect_clean),sizeof(subscribe),sizeof(publish2)};
    for(unsigned seed=0;seed<3;seed++) for(size_t pos=0;pos<sizes[seed];pos++) for(unsigned bit=0;bit<8;bit++) {
        b=pc_broker_new(&c);assert(b);assert(pc_broker_open(b,id,1000));
        if(seed) { feed(b,id,connect_clean,sizeof(connect_clean),1000);feed(b,id,subscribe,sizeof(subscribe),1001); }
        uint8_t packet[64];memcpy(packet,seeds[seed],sizes[seed]);packet[pos]^=(uint8_t)(1u<<bit);
        for(size_t i=0;i<sizes[seed];i++) feed(b,id,packet+i,1,1002+i);
        pc_broker_closed(b,id);for(unsigned i=0;i<20;i++) assert(pc_broker_step(b,2000+i,8)>=0);
        assert(pc_broker_snapshot(b).memory_bytes<=c.memory_budget);pc_broker_free(b);mutations++;
    }
    printf("PASS %u stateful packet mutations and allocation quota failures\n",mutations);
    /* Queue two large deliveries before draining the wire. Transport records
     * stay <=16 KiB, and partial TX consumption preserves packet boundaries. */
    b=pc_broker_new(&c);assert(b);assert(pc_broker_open(b,id,1000));feed(b,id,connect_clean,sizeof(connect_clean),1000);feed(b,id,subscribe,sizeof(subscribe),1001);
    uint8_t large[16000];memset(large,'z',sizeof(large));large[0]=0x30;large[1]=0xfd;large[2]=0x7c;large[3]=0;large[4]=3;large[5]='a';large[6]='/';large[7]='b';
    o.full=1;for(unsigned i=0;i<3;i++) feed(b,id,large,sizeof(large),1100+i);
    o.full=0;for(unsigned i=0;i<40;i++) assert(pc_broker_step(b,1200+i,8)>=0);
    assert(pc_broker_snapshot(b).connections==1);pc_broker_free(b);puts("PASS large queued messages obey the TLS record limit");
    c=config(&o);c.connections=128;c.sessions=256;c.subscriptions=128;c.memory_budget=2097152;b=pc_broker_new(&c);assert(b);
    for(unsigned i=0;i<128;i++) {
        uint64_t peer=65537+i;assert(pc_broker_open(b,peer,1000));
        uint8_t hello[]={0x10,16,0,4,'M','Q','T','T',4,2,0,30,0,4,'s',0,0,0};
        hello[15]=(uint8_t)('0'+i/100);hello[16]=(uint8_t)('0'+(i/10)%10);hello[17]=(uint8_t)('0'+i%10);
        feed(b,peer,hello,sizeof(hello),1000+2*i);
        const uint8_t filter[]={0x82,11,0,1,0,6,'f','a','i','r','/','#',0};
        if(i<127) feed(b,peer,filter,sizeof(filter),1001+2*i);
    }
    for(unsigned i=0;i<8;i++) assert(pc_broker_step(b,1500+i,128)>=0);
    assert(pc_broker_snapshot(b).subscriptions==127);
    memset(o.publications,0,sizeof(o.publications));const uint8_t broadcast[]={0x30,9,0,6,'f','a','i','r','/','a','v'};
    for(unsigned i=0;i<8;i++) {
        assert(pc_broker_input(b,65664,(pc_span){broadcast,sizeof(broadcast)}));
        assert(pc_broker_step(b,2000+i,128)>=0);
    }
    for(unsigned i=0;i<127;i++) assert(o.publications[i]);
    pc_broker_free(b);puts("PASS sustained fanout rotates past exhausted output budgets without starving later peers");
    puts("{\"ok\":true,\"groups\":6}");return 0;
}
