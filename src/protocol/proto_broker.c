#include "proto_broker.h"
#include <stdlib.h>
#include <string.h>

#define TOPIC_MAX 512u
#define LEVEL_MAX 16u
#define BUFFER_MAX (2u*PC_MQTT_PACKET_MAX)
#define INPUT_MAX (4u*PC_MQTT_PACKET_MAX)
#define NONE ((unsigned)-1)
typedef struct message message;
typedef struct delivery delivery;
typedef struct subscription subscription;
typedef struct topic_node topic_node;
typedef struct session session;
typedef struct peer peer;
typedef struct incoming incoming;
struct message { unsigned refs,qos,retain;size_t topic_size,payload_size;uint8_t data[]; };
struct delivery { delivery *next;message *msg;uint16_t id;uint8_t qos,retain,phase,sent,duplicate; };
struct incoming { incoming *next;message *msg;uint16_t id; };
struct topic_node { topic_node *hash_next,*parent;subscription *sub;unsigned children;size_t size;uint8_t *level; };
struct subscription { subscription *session_next,*node_next;session *owner;topic_node *node;unsigned qos,replay; };
struct session {
    session *hash_next;peer *connection;subscription *subs;delivery *head,*tail;incoming *incoming;
    unsigned slot,clean,sub_count,queue_count,in_count;size_t queued_bytes;
    uint64_t account;uint16_t next_id;size_t client_size;uint8_t client[];
};
struct peer {
    uint64_t id,opened,last_packet,blocked;session *session;message *will;
    uint8_t *rx,*tx;size_t rx_size,rx_capacity,tx_size,tx_offset,tx_capacity;
    unsigned keepalive,closing,replay,transport_closed;
};
struct pc_broker {
    pc_broker_config cfg;pc_broker_stats stats;
    peer **peers;session **sessions,**session_hash;topic_node **nodes;
    message **retained,**wills;topic_node root;
    unsigned buckets,session_buckets,cursor,will_count,will_cursor;uint64_t now;
    unsigned scan_left;  /* slots left to visit since the last input or progress */
    unsigned *targets;uint8_t *target_qos;size_t target_count;
};
static void *allocate(pc_broker *b,size_t n)
{
    if(n>SIZE_MAX-sizeof(size_t)||n+sizeof(size_t)>b->cfg.memory_budget-b->stats.memory_bytes) return NULL;
    size_t *p=calloc(1,n+sizeof(size_t));if(!p) return NULL;
    *p=n+sizeof(size_t);b->stats.memory_bytes+=*p;
    if(b->stats.memory_bytes>b->stats.peak_bytes) b->stats.peak_bytes=b->stats.memory_bytes;
    return p+1;
}
static void release(pc_broker *b,void *v)
{
    if(!v) return;
    size_t *p=(size_t *)v-1,n=*p;b->stats.memory_bytes-=n;pc_wipe(p,n);free(p);
}
static pc_span topic(const message *m) { return (pc_span){m->data,m->topic_size}; }
static size_t message_size(const message *m) { return m->topic_size+m->payload_size; }
static void message_free(pc_broker *b,message *m) { if(m&&!--m->refs) release(b,m); }
static message *message_new(pc_broker *b,pc_span name,pc_span payload,unsigned qos,unsigned retain)
{
    message *m=allocate(b,sizeof(*m)+name.size+payload.size);if(!m) return NULL;
    m->refs=1;m->qos=qos;m->retain=retain;m->topic_size=name.size;m->payload_size=payload.size;
    memcpy(m->data,name.data,name.size);if(payload.size) memcpy(m->data+name.size,payload.data,payload.size);return m;
}
static uint32_t hash(pc_span s) { uint32_t h=2166136261u;for(size_t i=0;i<s.size;i++) h=(h^s.data[i])*16777619u;return h; }
static peer *lookup(pc_broker *b,uint64_t id)
{
    unsigned slot=(unsigned)(id&65535);if(!slot||slot>b->cfg.connections) return NULL;
    peer *c=b->peers[slot-1];return c&&c->id==id?c:NULL;
}
static session *find_session(pc_broker *b,pc_span name)
{
    for(session *s=b->session_hash[hash(name)&(b->session_buckets-1)];s;s=s->hash_next)
        if(s->client_size==name.size&&pc_equal(s->client,name.data,name.size)) return s;
    return NULL;
}
static int permit(pc_broker *b,session *s,pc_span name,enum pc_broker_permission op)
{ return b->cfg.authorize(b->cfg.owner,s->account,name,op); }
static int split(pc_span name,pc_span parts[LEVEL_MAX])
{
    if(!name.size||name.size>TOPIC_MAX) return 0;
    unsigned count=0;size_t begin=0;
    for(size_t i=0;i<=name.size;i++) if(i==name.size||name.data[i]=='/') {
        if(count==LEVEL_MAX) return 0;
        parts[count++]=(pc_span){name.data+begin,i-begin};begin=i+1;
    }
    return (int)count;
}
static int valid_topic(pc_span name,int filter)
{ pc_span parts[LEVEL_MAX];return split(name,parts)&&pc_mqtt_topic(name,filter); }
static unsigned node_bucket(pc_broker *b,topic_node *parent,pc_span level)
{ return (hash(level)^(uint32_t)((uintptr_t)parent>>4))&(b->buckets-1); }
static topic_node *node_find(pc_broker *b,topic_node *parent,pc_span level)
{
    for(topic_node *n=b->nodes[node_bucket(b,parent,level)];n;n=n->hash_next)
        if(n->parent==parent&&n->size==level.size&&!memcmp(n->level,level.data,level.size)) return n;
    return NULL;
}
static topic_node *node_add(pc_broker *b,topic_node *parent,pc_span level)
{
    topic_node *n=node_find(b,parent,level);if(n) return n;
    n=allocate(b,sizeof(*n)+level.size);if(!n) return NULL;
    n->parent=parent;n->size=level.size;n->level=(uint8_t *)(n+1);if(level.size) memcpy(n->level,level.data,level.size);
    unsigned slot=node_bucket(b,parent,level);n->hash_next=b->nodes[slot];b->nodes[slot]=n;parent->children++;return n;
}
static void node_prune(pc_broker *b,topic_node *n)
{
    while(n!=&b->root&&!n->children&&!n->sub) {
        unsigned bucket=node_bucket(b,n->parent,(pc_span){n->level,n->size});topic_node **link=&b->nodes[bucket];
        while(*link!=n) link=&(*link)->hash_next;
        *link=n->hash_next;topic_node *parent=n->parent;parent->children--;release(b,n);n=parent;
    }
}
static void sub_free(pc_broker *b,subscription *sub)
{
    subscription **link=&sub->node->sub;while(*link!=sub) link=&(*link)->node_next;*link=sub->node_next;
    link=&sub->owner->subs;while(*link!=sub) link=&(*link)->session_next;*link=sub->session_next;
    sub->owner->sub_count--;b->stats.subscriptions--;node_prune(b,sub->node);release(b,sub);
}
static void delivery_free(pc_broker *b,session *s,delivery *d)
{
    s->queue_count--;b->stats.queued--;s->queued_bytes-=message_size(d->msg);message_free(b,d->msg);release(b,d);
}
static void incoming_free(pc_broker *b,session *s,incoming *in)
{ s->in_count--;b->stats.inbound_qos2--;message_free(b,in->msg);release(b,in); }
static void session_free(pc_broker *b,session *s)
{
    while(s->subs) sub_free(b,s->subs);
    while(s->head) { delivery *next=s->head->next;delivery_free(b,s,s->head);s->head=next; }
    while(s->incoming) { incoming *next=s->incoming->next;incoming_free(b,s,s->incoming);s->incoming=next; }
    unsigned slot=hash((pc_span){s->client,s->client_size})&(b->session_buckets-1);session **link=&b->session_hash[slot];
    while(*link!=s) link=&(*link)->hash_next;
    *link=s->hash_next;
    b->sessions[s->slot]=NULL;b->stats.sessions--;release(b,s);
}
static int room(pc_broker *b,uint8_t **bytes,size_t *capacity,size_t want)
{
    if(want>INPUT_MAX) return 0;
    if(want<=*capacity) return 1;
    size_t n=*capacity?*capacity:256;while(n<want) n*=2;
    uint8_t *p=allocate(b,n);if(!p) return 0;if(*capacity) memcpy(p,*bytes,*capacity);
    release(b,*bytes);*bytes=p;*capacity=n;return 1;
}
static int enqueue(pc_broker *b,peer *c,uint8_t type,const uint8_t *data,size_t size)
{
    uint8_t encoded[4];size_t used=0,n=size;do { encoded[used++]=(uint8_t)((n%128)|(n>=128?128:0));n/=128; } while(n);
    size_t queued=c->tx_size-c->tx_offset,total=1+used+size;
    if(total>BUFFER_MAX-queued) return 0;
    if(c->tx_offset) { memmove(c->tx,c->tx+c->tx_offset,queued);c->tx_size=queued;c->tx_offset=0; }
    if(!room(b,&c->tx,&c->tx_capacity,queued+total)) return 0;
    uint8_t *p=c->tx+queued;*p++=type;memcpy(p,encoded,used);p+=used;if(size) memcpy(p,data,size);c->tx_size+=total;return 1;
}
static int ack(pc_broker *b,peer *c,uint8_t type,uint16_t id)
{ uint8_t bytes[2]={(uint8_t)(id>>8),(uint8_t)id};return enqueue(b,c,type,bytes,2); }
static void collect(pc_broker *b,topic_node *node,unsigned qos_unused)
{
    (void)qos_unused;
    for(subscription *sub=node?node->sub:NULL;sub;sub=sub->node_next) {
        unsigned slot=sub->owner->slot;
        if(!b->target_qos[slot]) b->targets[b->target_count++]=slot;
        if(sub->qos+1>b->target_qos[slot]) b->target_qos[slot]=(uint8_t)(sub->qos+1);
    }
}
static void match(pc_broker *b,topic_node *node,const pc_span *levels,unsigned count,unsigned depth,int dollar)
{
    if(!node) return;
    static const uint8_t plus='+',number='#';
    if(depth||!dollar) collect(b,node_find(b,node,(pc_span){&number,1}),0);
    if(depth==count) { collect(b,node,0);return; }
    match(b,node_find(b,node,levels[depth]),levels,count,depth+1,dollar);
    if(depth||!dollar) match(b,node_find(b,node,(pc_span){&plus,1}),levels,count,depth+1,dollar);
}
static int queue_room(pc_broker *b,session *s,message *m)
{ return s->queue_count<b->cfg.queued_per_session&&message_size(m)<=b->cfg.queued_bytes_per_session-s->queued_bytes; }
static void queue_append(pc_broker *b,session *s,delivery *d)
{
    if(s->tail) s->tail->next=d;else s->head=d;s->tail=d;s->queue_count++;s->queued_bytes+=message_size(d->msg);b->stats.queued++;
}
/* Reserve all recipients before committing anything. A QoS1 publisher never
 * receives PUBACK for a partially committed fanout, including quota failures. */
static int publish(pc_broker *b,message *m)
{
    pc_span levels[LEVEL_MAX];unsigned count=(unsigned)split(topic(m),levels);
    b->target_count=0;match(b,&b->root,levels,count,0,m->data[0]=='$');
    delivery *pending=NULL;int result=1;unsigned retained_slot=NONE,empty=NONE;
    if(m->retain) {
        for(unsigned i=0;i<b->cfg.retained;i++) {
            message *old=b->retained[i];if(!old) { if(empty==NONE) empty=i;continue; }
            if(old->topic_size==m->topic_size&&pc_equal(old->data,m->data,m->topic_size)) { retained_slot=i;break; }
        }
        if(retained_slot==NONE) retained_slot=empty;
        if(m->payload_size&&retained_slot==NONE) { result=0;goto done; }
    }
    for(size_t i=0;i<b->target_count;i++) {
        unsigned slot=b->targets[i];session *s=b->sessions[slot];unsigned qos=b->target_qos[slot]-1;
        if(qos>m->qos) qos=m->qos;
        if((!qos&&!s->connection)||!permit(b,s,topic(m),PC_BROKER_RECEIVE)) continue;
        if(!queue_room(b,s,m)) { result=0;goto done; }
        delivery *d=allocate(b,sizeof(*d));if(!d) { result=-1;goto done; }
        d->msg=m;d->qos=(uint8_t)qos;d->id=(uint16_t)slot;d->next=pending;pending=d; /* temporary slot, not packet ID */
    }
    while(pending) {
        delivery *d=pending;pending=d->next;d->next=NULL;unsigned slot=d->id;d->id=0;m->refs++;queue_append(b,b->sessions[slot],d);
    }
    if(m->retain&&retained_slot!=NONE) {
        message *old=b->retained[retained_slot];if(old) { b->stats.retained--;message_free(b,old); }
        b->retained[retained_slot]=m->payload_size?m:NULL;
        if(m->payload_size) { m->refs++;b->stats.retained++; }
    }
    b->stats.published++;
done:
    while(pending) { delivery *next=pending->next;release(b,pending);pending=next; }
    for(size_t i=0;i<b->target_count;i++) b->target_qos[b->targets[i]]=0;
    return result;
}
static void drop(pc_broker *b,peer *c,int graceful,int notify)
{
    uint64_t id=c->id;b->peers[(id&65535)-1]=NULL;b->stats.connections--;b->stats.disconnected++;
    session *s=c->session;
    if(s) s->connection=NULL;
    if(c->will&&!graceful) {
        if(publish(b,c->will)!=1) {
            if(b->will_count<b->cfg.connections) { b->wills[b->will_count++]=c->will;c->will=NULL; }
            else b->stats.will_dropped++;
        }
    }
    message_free(b,c->will);if(s&&s->clean) session_free(b,s);
    release(b,c->rx);release(b,c->tx);release(b,c);if(notify) b->cfg.close(b->cfg.owner,id);
}
static int bytes16(pc_span *input,pc_span *out)
{
    if(input->size<2) return 0;
    size_t n=(size_t)input->data[0]*256+input->data[1];if(n>input->size-2) return 0;
    *out=(pc_span){input->data+2,n};input->data+=2+n;input->size-=2+n;return 1;
}
static uint16_t get16(const uint8_t *p) { return (uint16_t)((unsigned)p[0]*256+p[1]); }
static int refuse(pc_broker *b,peer *c,unsigned code)
{ uint8_t v[2]={0,(uint8_t)code};if(!enqueue(b,c,0x20,v,2)) return -1;c->closing=1;b->stats.auth_refused++;return 1; }
static int connect_packet(pc_broker *b,peer *c,pc_span data)
{
    static const uint8_t name[6]={0,4,'M','Q','T','T'};
    if(c->session||data.size<10||memcmp(data.data,name,6)) return -1;
    if(data.data[6]!=4) return refuse(b,c,1);
    unsigned flags=data.data[7],will_qos=(flags>>3)&3,clean=(flags>>1)&1;
    if((flags&1)||will_qos==3||(!(flags&4)&&(flags&56))||((flags&64)&&!(flags&128))) return -1;
    unsigned keepalive=get16(data.data+8);data.data+=10;data.size-=10;
    pc_span client,user={0},password={0},will_topic={0},will_payload={0};
    if(!bytes16(&data,&client)||!pc_mqtt_utf8(client)) return -1;
    if(!client.size||client.size>128) return refuse(b,c,2);
    if((flags&4)&&(!bytes16(&data,&will_topic)||!valid_topic(will_topic,0)||!bytes16(&data,&will_payload))) return -1;
    if((flags&128)&&(!bytes16(&data,&user)||user.size>256||!pc_mqtt_utf8(user))) return -1;
    if((flags&64)&&(!bytes16(&data,&password)||password.size>256)) return -1;
    if(data.size) return -1;
    uint64_t account=b->cfg.authenticate(b->cfg.owner,client,user,password);if(!account) return refuse(b,c,4);
    session temporary={.account=account};
    if(will_topic.size&&!permit(b,&temporary,will_topic,PC_BROKER_PUBLISH)) { b->stats.denied++;return refuse(b,c,5); }
    session *s=find_session(b,client);if(s&&s->account!=account) return refuse(b,c,5);
    message *will=will_topic.size?message_new(b,will_topic,will_payload,will_qos,(flags>>5)&1):NULL;
    if(will_topic.size&&!will) return refuse(b,c,3);
    if(s&&s->connection) { drop(b,s->connection,0,1);s=find_session(b,client); }
    unsigned present=s&&!clean;
    if(s&&clean) { session_free(b,s);s=NULL; }
    if(!s) {
        unsigned slot=0;while(slot<b->cfg.sessions&&b->sessions[slot]) slot++;
        if(slot==b->cfg.sessions||(s=allocate(b,sizeof(*s)+client.size))==NULL) { message_free(b,will);return refuse(b,c,3); }
        s->slot=slot;s->clean=clean;s->account=account;s->next_id=1;s->client_size=client.size;memcpy(s->client,client.data,client.size);
        unsigned bucket=hash(client)&(b->session_buckets-1);s->hash_next=b->session_hash[bucket];b->session_hash[bucket]=s;b->sessions[slot]=s;b->stats.sessions++;
    }
    c->session=s;s->connection=c;c->will=will;c->keepalive=keepalive;
    for(subscription *sub=s->subs;sub;sub=sub->session_next)
        if(sub->replay&&(!c->replay||sub->replay<c->replay)) c->replay=sub->replay;
    for(delivery *d=s->head;d;d=d->next) { if(d->phase) d->duplicate=1;d->sent=0; }
    uint8_t response[2]={(uint8_t)present,0};if(!enqueue(b,c,0x20,response,2)) return -1;
    b->stats.authenticated++;return 1;
}
static int subscription_packet(pc_broker *b,peer *c,uint8_t header,pc_span data)
{
    if(data.size<5||!get16(data.data)) return -1;
    uint16_t id=get16(data.data);data.data+=2;data.size-=2;
    pc_span filters[16];unsigned qos[16],count=0;
    while(data.size) {
        if(count==16||!bytes16(&data,&filters[count])||!valid_topic(filters[count],1)) return -1;
        if(header==0x82) { if(!data.size||data.data[0]>2) return -1;qos[count]=data.data[0];data.data++;data.size--; }
        count++;
    }
    session *s=c->session;uint8_t codes[18]={(uint8_t)(id>>8),(uint8_t)id};
    for(unsigned i=0;i<count;i++) {
        pc_span parts[LEVEL_MAX];unsigned depth=(unsigned)split(filters[i],parts);topic_node *n=&b->root;
        for(unsigned j=0;j<depth&&n;j++) n=node_find(b,n,parts[j]);
        subscription *sub=n?n->sub:NULL;while(sub&&sub->owner!=s) sub=sub->node_next;
        if(header==0xa2) { if(sub) sub_free(b,sub);continue; }
        codes[2+i]=0x80;
        if(!permit(b,s,filters[i],PC_BROKER_SUBSCRIBE)) { b->stats.denied++;continue; }
        if(!sub) {
            if(s->sub_count==b->cfg.subscriptions_per_session||b->stats.subscriptions==b->cfg.subscriptions) continue;
            n=&b->root;
            for(unsigned j=0;j<depth;j++) { topic_node *next=node_add(b,n,parts[j]);if(!next) { node_prune(b,n);n=NULL;break; }n=next; }
            if(!n) continue;
            sub=allocate(b,sizeof(*sub));if(!sub) { node_prune(b,n);continue; }
            sub->owner=s;sub->node=n;sub->node_next=n->sub;n->sub=sub;sub->session_next=s->subs;s->subs=sub;s->sub_count++;b->stats.subscriptions++;
        }
        sub->qos=qos[i];codes[2+i]=(uint8_t)qos[i];
        if(b->cfg.retained) sub->replay=c->replay=1;
    }
    return header==0x82?enqueue(b,c,0x90,codes,2+count):ack(b,c,0xb0,id);
}
static int publish_packet(pc_broker *b,peer *c,uint8_t header,pc_span data)
{
    unsigned qos=(header>>1)&3;if(qos==3||(!qos&&(header&8))) return -1;
    pc_span name;if(!bytes16(&data,&name)||!valid_topic(name,0)) return -1;
    uint16_t id=0;if(qos) { if(data.size<2||!(id=get16(data.data))) return -1;data.data+=2;data.size-=2; }
    session *s=c->session;
    if(!permit(b,s,name,PC_BROKER_PUBLISH)) { b->stats.denied++;return -1; }
    if(qos==2) for(incoming *in=s->incoming;in;in=in->next) if(in->id==id) {
        message *m=in->msg;
        if(m->topic_size!=name.size||m->payload_size!=data.size||m->retain!=(header&1)||
           !pc_equal(m->data,name.data,name.size)||!pc_equal(m->data+name.size,data.data,data.size)) return -1;
        return ack(b,c,0x50,id);
    }
    message *m=message_new(b,name,data,qos,header&1);if(!m) return -1;
    if(qos==2) {
        if(s->in_count==b->cfg.inflight_per_session) { message_free(b,m);return -1; }
        incoming *in=allocate(b,sizeof(*in));if(!in) { message_free(b,m);return -1; }
        in->msg=m;in->id=id;in->next=s->incoming;s->incoming=in;s->in_count++;b->stats.inbound_qos2++;
        return ack(b,c,0x50,id)?1:-1;
    }
    int result=publish(b,m);message_free(b,m);if(result!=1) return result;
    return qos?(ack(b,c,0x40,id)?1:-1):1;
}
static int acknowledgement(pc_broker *b,peer *c,uint8_t header,pc_span data)
{
    if(data.size!=2||!get16(data.data)) return -1;
    uint16_t id=get16(data.data);session *s=c->session;
    if(header==0x62) {
        incoming **link=&s->incoming;while(*link&&(*link)->id!=id) link=&(*link)->next;
        if(*link) { incoming *in=*link;int result=publish(b,in->msg);if(result!=1) return result;*link=in->next;incoming_free(b,s,in); }
        return ack(b,c,0x70,id)?1:-1;
    }
    delivery **link=&s->head,*previous=NULL;
    while(*link&&(*link)->id!=id) { previous=*link;link=&(*link)->next; }
    delivery *d=*link;if(!d) return 1;
    if(header==0x50&&(d->phase==2||d->phase==3)) { d->phase=3;d->sent=0;return 1; }
    if((header==0x40&&d->phase==1)||(header==0x70&&d->phase==3)) {
        *link=d->next;if(s->tail==d) s->tail=previous;delivery_free(b,s,d);return 1;
    }
    return -1;
}
static int handle(pc_broker *b,peer *c,uint8_t header,pc_span data)
{
    if(header==0x10) return connect_packet(b,c,data);
    if(!c->session) return -1;
    if((header>>4)==3) return publish_packet(b,c,header,data);
    switch(header) {
    case 0x82:case 0xa2:return subscription_packet(b,c,header,data)>0?1:-1;
    case 0x40:case 0x50:case 0x62:case 0x70:return acknowledgement(b,c,header,data);
    case 0xc0:return data.size?-1:(enqueue(b,c,0xd0,NULL,0)?1:-1);
    case 0xe0:if(data.size) return -1;message_free(b,c->will);c->will=NULL;c->closing=1;return 1;
    default:return -1;
    }
}
static int flush(pc_broker *b,peer *c,size_t *byte_budget)
{
    if(c->tx_size==c->tx_offset) return 1;
    size_t n=c->tx_size-c->tx_offset;if(n>16384) n=16384;if(n>*byte_budget) n=*byte_budget;
    if(!n) return 0;
    int result=b->cfg.send(b->cfg.owner,c->id,(pc_span){c->tx+c->tx_offset,n});
    if(result==1) { pc_wipe(c->tx+c->tx_offset,n);c->tx_offset+=n;*byte_budget-=n;if(c->tx_offset==c->tx_size) c->tx_size=c->tx_offset=0; }return result;
}
static int next_id(session *s,uint16_t *out)
{
    for(unsigned attempts=0;attempts<65535;attempts++) {
        uint16_t id=s->next_id++;if(!s->next_id) s->next_id=1;int used=0;
        for(delivery *d=s->head;d;d=d->next) if(d->id==id) { used=1;break; }
        if(!used) { *out=id;return 1; }
    }
    return 0;
}
static int outgoing(pc_broker *b,peer *c,unsigned *delivery_budget)
{
    session *s=c->session;if(!s||c->closing) return 1;
    unsigned active=0,budget=8;for(delivery *d=s->head;d;d=d->next) if(d->phase) active++;
    delivery **link=&s->head,*previous=NULL;
    while(*link&&budget&&*delivery_budget) {
        delivery *d=*link;if(d->sent) { previous=d;link=&d->next;continue; }
        if(!d->phase&&d->qos&&active>=b->cfg.inflight_per_session) break;
        if(!permit(b,s,topic(d->msg),PC_BROKER_RECEIVE)) { *link=d->next;if(s->tail==d) s->tail=previous;delivery_free(b,s,d);continue; }
        if(d->phase==3) { if(!ack(b,c,0x62,d->id)) break;d->sent=1;budget--;(*delivery_budget)--;previous=d;link=&d->next;continue; }
        if(d->qos&&!d->id&&!next_id(s,&d->id)) return -1;
        uint8_t payload[PC_MQTT_PACKET_MAX];message *m=d->msg;size_t n=2+m->topic_size+(d->qos?2:0)+m->payload_size;
        if(n>sizeof(payload)-4) return -1;
        payload[0]=(uint8_t)(m->topic_size>>8);payload[1]=(uint8_t)m->topic_size;memcpy(payload+2,m->data,m->topic_size);
        size_t pos=2+m->topic_size;if(d->qos) { payload[pos++]=(uint8_t)(d->id>>8);payload[pos++]=(uint8_t)d->id; }
        if(m->payload_size) memcpy(payload+pos,m->data+m->topic_size,m->payload_size);
        int result=enqueue(b,c,(uint8_t)(0x30|(d->qos<<1)|d->retain|(d->duplicate?8:0)),payload,n);pc_wipe(payload,n);
        if(!result) break;
        budget--;(*delivery_budget)--;b->stats.delivered++;d->sent=1;
        if(!d->qos) { *link=d->next;if(s->tail==d) s->tail=previous;delivery_free(b,s,d);continue; }
        if(!d->phase) { d->phase=d->qos==1?1:2;active++; }previous=d;link=&d->next;
    }
    return 1;
}
/* Compare a retained topic against an indexed filter without allocating it. */
static int filter_matches(topic_node *node,const pc_span *parts,unsigned count)
{
    topic_node *path[LEVEL_MAX];unsigned depth=0;while(node->parent) { path[depth++]=node;node=node->parent; }
    if(!depth||!count) return 0;
    if(parts[0].size&&parts[0].data[0]=='$'&&(path[depth-1]->size==1)&&(path[depth-1]->level[0]=='+'||path[depth-1]->level[0]=='#')) return 0;
    unsigned i=0;
    for(unsigned j=depth;j;j--) {
        topic_node *n=path[j-1];if(n->size==1&&n->level[0]=='#') return 1;
        if(i==count) return 0;
        if(!(n->size==1&&n->level[0]=='+')&&(n->size!=parts[i].size||memcmp(n->level,parts[i].data,n->size))) return 0;
        i++;
    }
    return i==count;
}
static void replay(pc_broker *b,peer *c)
{
    if(!c->replay||!c->session||c->closing) return;
    session *s=c->session;unsigned budget=8;
    /* A new filter starts at the first retained slot. Existing filters keep
     * their place, so inbound subscription and acknowledgement traffic can
     * progress even when replay is waiting for outgoing queue space. */
    while(c->replay&&budget--) {
        unsigned slot=c->replay,qos=NONE;
        message *m=b->retained[slot-1];
        if(m) {
            pc_span parts[LEVEL_MAX];unsigned count=(unsigned)split(topic(m),parts);
            for(subscription *sub=s->subs;sub;sub=sub->session_next)
                if(sub->replay==slot&&filter_matches(sub->node,parts,count)&&(qos==NONE||sub->qos>qos)) qos=sub->qos;
        }
        if(qos!=NONE&&permit(b,s,topic(m),PC_BROKER_RECEIVE)) {
            if(!queue_room(b,s,m)) return;
            delivery *d=allocate(b,sizeof(*d));if(!d) return;
            d->msg=m;m->refs++;d->qos=(uint8_t)(qos<m->qos?qos:m->qos);d->retain=1;queue_append(b,s,d);
        }
        c->replay=0;
        for(subscription *sub=s->subs;sub;sub=sub->session_next) {
            if(sub->replay==slot) sub->replay=slot<b->cfg.retained?slot+1:0;
            if(sub->replay&&(!c->replay||sub->replay<c->replay)) c->replay=sub->replay;
        }
    }
}
static int packet(pc_broker *b,peer *c)
{
    if(c->closing||c->rx_size<2) return 0;
    size_t length=0,multiplier=1,head=1;
    for(unsigned i=0;i<4;i++) {
        if(head==c->rx_size) return 0;
        uint8_t v=c->rx[head++];length+=(v&127)*multiplier;
        if(!(v&128)) { if(i&&!(v&127)) return -1;break; }
        if(i==3) return -1;
        multiplier*=128;
    }
    if(length+head>PC_MQTT_PACKET_MAX-4) return -1;
    if(length>c->rx_size-head) return 0;
    /* Reserve acknowledgement space before any packet changes business state. */
    if(c->tx_size-c->tx_offset>BUFFER_MAX-64) return 0;
    if(c->tx_offset) { size_t queued=c->tx_size-c->tx_offset;memmove(c->tx,c->tx+c->tx_offset,queued);pc_wipe(c->tx+queued,c->tx_size-queued);c->tx_size=queued;c->tx_offset=0; }
    if(!room(b,&c->tx,&c->tx_capacity,c->tx_size+64)) return -1;
    int result=handle(b,c,c->rx[0],(pc_span){c->rx+head,length});
    if(result>0) { size_t n=head+length;c->rx_size-=n;memmove(c->rx,c->rx+n,c->rx_size);pc_wipe(c->rx+c->rx_size,n);c->last_packet=b->now;c->blocked=0; }
    else if(!result&&!c->blocked) { c->blocked=b->now;b->stats.blocked++; }
    return result;
}
pc_broker *pc_broker_new(const pc_broker_config *cfg)
{
    if(!cfg||!cfg->connections||cfg->connections>4096||cfg->sessions<cfg->connections||cfg->sessions>8192||
       !cfg->subscriptions||cfg->subscriptions>32768||!cfg->subscriptions_per_session||cfg->subscriptions_per_session>128||
       !cfg->queued_per_session||cfg->queued_per_session>1024||!cfg->inflight_per_session||cfg->inflight_per_session>64||
       cfg->inflight_per_session>cfg->queued_per_session||cfg->retained>4096||cfg->queued_bytes_per_session<PC_MQTT_PACKET_MAX||
       cfg->memory_budget<sizeof(pc_broker)||cfg->connect_timeout_ms<1000||cfg->connect_timeout_ms>60000||
       cfg->blocked_timeout_ms<1000||cfg->blocked_timeout_ms>60000||!cfg->authenticate||!cfg->authorize||!cfg->send||!cfg->close) return NULL;
    pc_broker *b=calloc(1,sizeof(*b));if(!b) return NULL;b->cfg=*cfg;b->stats.memory_bytes=b->stats.peak_bytes=sizeof(*b);
    b->buckets=b->session_buckets=16;while(b->buckets<cfg->subscriptions*2) b->buckets*=2;while(b->session_buckets<cfg->sessions*2) b->session_buckets*=2;
    b->peers=allocate(b,cfg->connections*sizeof(peer *));b->sessions=allocate(b,cfg->sessions*sizeof(session *));
    b->session_hash=allocate(b,b->session_buckets*sizeof(session *));b->nodes=allocate(b,b->buckets*sizeof(topic_node *));
    b->retained=allocate(b,cfg->retained*sizeof(message *));b->wills=allocate(b,cfg->connections*sizeof(message *));
    b->targets=allocate(b,cfg->sessions*sizeof(unsigned));b->target_qos=allocate(b,cfg->sessions);
    if(!b->peers||!b->sessions||!b->session_hash||!b->nodes||!b->retained||!b->wills||!b->targets||!b->target_qos) { pc_broker_free(b);return NULL; }
    return b;
}
void pc_broker_free(pc_broker *b)
{
    if(!b) return;
    if(b->peers) for(unsigned i=0;i<b->cfg.connections;i++) if(b->peers[i]) drop(b,b->peers[i],1,0);
    if(b->sessions) for(unsigned i=0;i<b->cfg.sessions;i++) if(b->sessions[i]) session_free(b,b->sessions[i]);
    if(b->retained) for(unsigned i=0;i<b->cfg.retained;i++) message_free(b,b->retained[i]);
    if(b->wills) for(unsigned i=0;i<b->will_count;i++) message_free(b,b->wills[i]);
    release(b,b->peers);release(b,b->sessions);release(b,b->session_hash);release(b,b->nodes);release(b,b->retained);release(b,b->wills);
    release(b,b->targets);release(b,b->target_qos);pc_wipe(b,sizeof(*b));free(b);
}
int pc_broker_open(pc_broker *b,uint64_t id,uint64_t now)
{
    unsigned slot=(unsigned)(id&65535);if(!b||!(id>>16)||!slot||slot>b->cfg.connections||b->peers[slot-1]) return 0;
    peer *c=allocate(b,sizeof(*c));if(!c) return 0;c->id=id;c->opened=c->last_packet=now;b->peers[slot-1]=c;b->stats.connections++;b->stats.connected++;return 1;
}
int pc_broker_input(pc_broker *b,uint64_t id,pc_span input)
{
    peer *c=b?lookup(b,id):NULL;if(!c||c->closing||(!input.data&&input.size)||input.size>INPUT_MAX-c->rx_size) return 0;
    if(!room(b,&c->rx,&c->rx_capacity,c->rx_size+input.size)) return 0;
    if(input.size) {
        memcpy(c->rx+c->rx_size,input.data,input.size);
        b->scan_left=b->cfg.connections;
    }
    c->rx_size+=input.size;return 1;
}
int pc_broker_pause_read(pc_broker *b,uint64_t id)
{
    peer *c=b?lookup(b,id):NULL;if(!c||c->closing||c->transport_closed||c->rx_size<8192) return 0;
    size_t length=0,multiplier=1,head=1;
    for(unsigned i=0;i<4;i++) {
        if(head==c->rx_size) return 0;
        uint8_t v=c->rx[head++];length+=(v&127)*multiplier;
        if(!(v&128)) return length+head>PC_MQTT_PACKET_MAX-4||length<=c->rx_size-head;
        if(i==3) return 1;
        multiplier*=128;
    }
    return 1;
}
void pc_broker_closed(pc_broker *b,uint64_t id)
{
    peer *c=b?lookup(b,id):NULL;
    /* Drain already authenticated plaintext before deciding whether a Will
     * applies. In particular DISCONNECT and TCP EOF may arrive in one poll. */
    if(c) { c->transport_closed=1;b->scan_left=b->cfg.connections; }
}
int pc_broker_step(pc_broker *b,uint64_t now,unsigned budget)
{
    if(!b||!budget||budget>1024||now<b->now) return -1;
    enum { DELIVERIES=64, BYTES=262144 };
    b->now=now;unsigned processed=0,checked=0,visited=0,delivery_budget=DELIVERIES;size_t byte_budget=BYTES;
    uint64_t published=b->stats.published;int replay_advanced=0;
    /* Rotate packet service; high fanout never creates threads per client. */
    while(checked<b->cfg.connections&&visited<budget&&delivery_budget&&byte_budget) {
        unsigned slot=b->cursor++;if(b->cursor==b->cfg.connections) b->cursor=0;checked++;peer *c=b->peers[slot];if(!c) continue;
        visited++;
        if(c->transport_closed) {
            int result=packet(b,c);processed+=(unsigned)(result>0);
            if(result>0&&c->rx_size&&!c->closing) continue;
            drop(b,c,c->closing,0);continue;
        }
        if((!c->session&&now-c->opened>=b->cfg.connect_timeout_ms)||
           (c->session&&c->keepalive&&now-c->last_packet>=(uint64_t)c->keepalive*1500)||
           (c->blocked&&now-c->blocked>=b->cfg.blocked_timeout_ms)) { drop(b,c,0,1);continue; }
        if(flush(b,c,&byte_budget)<0||outgoing(b,c,&delivery_budget)<0) { drop(b,c,0,1);continue; }
        unsigned previous=c->replay;
        replay(b,c);replay_advanced|=previous!=c->replay;
        int result=packet(b,c);
        if(result<0) { drop(b,c,0,1);continue; }processed+=(unsigned)(result>0);
        if(flush(b,c,&byte_budget)<0) { drop(b,c,0,1);continue; }
        if(c->closing&&c->tx_size==c->tx_offset) drop(b,c,1,1);
    }
    for(unsigned attempts=0;b->will_count&&attempts<4;attempts++) {
        if(b->will_cursor>=b->will_count) b->will_cursor=0;
        unsigned i=b->will_cursor++;
        if(publish(b,b->wills[i])==1) { message_free(b,b->wills[i]);b->wills[i]=b->wills[--b->will_count]; }
    }
    /* A publish can queue work for an earlier slot. Scan one full rotation
     * after progress, even when a single step cannot visit all peers. */
    if(processed||replay_advanced||published!=b->stats.published||delivery_budget<DELIVERIES||byte_budget<BYTES)
        b->scan_left=b->cfg.connections;
    else b->scan_left=b->scan_left>checked?b->scan_left-checked:0;
    return (int)processed;
}
int pc_broker_has_work(const pc_broker *b) { return b&&b->scan_left!=0; }
pc_broker_stats pc_broker_snapshot(const pc_broker *b) { return b?b->stats:(pc_broker_stats){0}; }
int pc_broker_forget(pc_broker *b,pc_span name)
{
    if(!b||(!name.data&&name.size)) return 0;
    session *s=find_session(b,name);if(!s) return 0;
    if(s->connection) { drop(b,s->connection,1,1);s=find_session(b,name); }
    if(s) session_free(b,s);
    return 1;
}
