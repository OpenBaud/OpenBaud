#include "proto_mqtt.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define MQTT_QUEUE_MAX (2u*PC_MQTT_PACKET_MAX)
/* end: the byte count of everything queued once this packet was; its deadline starts when that much is written. */
typedef struct { uint16_t id; uint8_t type,qos; uint64_t deadline,end; } pending;
struct pc_mqtt {
    pc_mqtt_config config;
    enum pc_mqtt_state state;
    char error[128];
    uint8_t *rx,*tx;
    size_t rx_capacity,rx_size,tx_capacity,tx_size,tx_offset;
    uint16_t next_id;
    pending requests[PC_MQTT_INFLIGHT];
    uint64_t now,last_sent,connect_deadline,ping_deadline,ping_end;
    uint64_t queued_total,written_total;   /* bytes ever queued and handed to the transport */
    int ping, draining;
};
static int bad(pc_mqtt *m, const char *message)
{
    if (m->state!=PC_MQTT_FAILED) (void)snprintf(m->error,sizeof(m->error),"%s",message);
    m->state=PC_MQTT_FAILED;
    if (m->tx) pc_wipe(m->tx,m->tx_size);
    m->tx_offset=m->tx_size=0; return -1;
}
static int room(uint8_t **data, size_t *capacity, size_t want)
{
    if (want>MQTT_QUEUE_MAX) return 0;
    if (want<=*capacity) return 1;
    size_t n=*capacity?*capacity:256;
    while (n<want) n*=2;
    uint8_t *p=malloc(n); if (!p) return 0;
    if (*data) { memcpy(p,*data,*capacity); pc_wipe(*data,*capacity); free(*data); }
    *data=p; *capacity=n; return 1;
}
/* strict: also no control characters or noncharacters (what we send). Received topics are only held to
 * what MQTT 3.1.1 requires of a receiver: well-formed UTF-8 without U+0000. */
static int utf8_check(pc_span text, int strict)
{
    if ((!text.data&&text.size)||text.size>65535) return 0;
    for (size_t i=0; i<text.size;) {
        uint32_t value=text.data[i++]; unsigned continuation=0; uint32_t minimum=0;
        if (value<0x80) { }
        else if (value>=0xc2&&value<=0xdf) { value&=0x1f; continuation=1; minimum=0x80; }
        else if (value>=0xe0&&value<=0xef) { value&=0x0f; continuation=2; minimum=0x800; }
        else if (value>=0xf0&&value<=0xf4) { value&=7; continuation=3; minimum=0x10000; }
        else return 0;
        if (continuation>text.size-i) return 0;
        for (unsigned n=0; n<continuation; n++) {
            uint8_t c=text.data[i++]; if ((c&0xc0)!=0x80) return 0;
            value=(value<<6)|(c&0x3f);
        }
        if (value<minimum||value>0x10ffff||!value||(value>=0xd800&&value<=0xdfff)) return 0;
        if (strict&&(value<0x20||(value>=0x7f&&value<=0x9f)||(value>=0xfdd0&&value<=0xfdef)||
            (value&0xffff)==0xfffe||(value&0xffff)==0xffff)) return 0;
    }
    return 1;
}
int pc_mqtt_utf8(pc_span text) { return utf8_check(text,1); }
static int received_topic(pc_span text)
{
    if (!text.size||!utf8_check(text,0)) return 0;
    for (size_t i=0; i<text.size; i++) if (text.data[i]=='+'||text.data[i]=='#') return 0;
    return 1;
}
int pc_mqtt_topic(pc_span text, int filter)
{
    if (!text.size||!pc_mqtt_utf8(text)) return 0;
    for (size_t i=0; i<text.size; i++) {
        uint8_t c=text.data[i];
        if (c=='#') {
            if (!filter||i+1!=text.size||(i&&text.data[i-1]!='/')) return 0;
        } else if (c=='+') {
            if (!filter||(i&&text.data[i-1]!='/')||(i+1<text.size&&text.data[i+1]!='/')) return 0;
        }
    }
    return 1;
}
static size_t length_bytes(uint32_t n, uint8_t out[4])
{
    size_t used=0;
    do { uint8_t byte=(uint8_t)(n%128); n/=128; out[used++]=(uint8_t)(byte|(n?0x80:0)); } while (n);
    return used;
}
static int enqueue(pc_mqtt *m, uint8_t header, const pc_span *parts, size_t count)
{
    size_t size=0;
    for (size_t i=0; i<count; i++) {
        if (parts[i].size>PC_MQTT_PACKET_MAX-size||(!parts[i].data&&parts[i].size)) return -1;
        size+=parts[i].size;
    }
    uint8_t encoded[4]; size_t n=length_bytes((uint32_t)size,encoded),total=1+n+size;
    if (total>PC_MQTT_PACKET_MAX) return -1;
    size_t queued=m->tx_size-m->tx_offset;
    if (total>MQTT_QUEUE_MAX-queued) return 0;
    if (m->tx_offset) { memmove(m->tx,m->tx+m->tx_offset,queued); m->tx_size=queued; m->tx_offset=0; }
    if (!room(&m->tx,&m->tx_capacity,queued+total)) return 0;
    uint8_t *p=m->tx+m->tx_size; *p++=header; memcpy(p,encoded,n); p+=n;
    for (size_t i=0; i<count; i++) { if (parts[i].size) memcpy(p,parts[i].data,parts[i].size); p+=parts[i].size; }
    m->tx_size+=total; m->queued_total+=total; return 1;
}
static void put16(uint8_t out[2], size_t n) { out[0]=(uint8_t)(n>>8); out[1]=(uint8_t)n; }
static int emit(pc_mqtt *m, pc_mqtt_event *event)
{
    if (m->config.event&&!m->config.event(m->config.owner,event)) return bad(m,"MQTT application rejected event");
    return 1;
}
pc_mqtt *pc_mqtt_new(const pc_mqtt_config *config)
{
    if (!config||!config->client_id.size||!pc_mqtt_utf8(config->client_id)||
        config->client_id.size>128||config->clean_session>1||config->will_qos>1||config->will_retain>1||
        config->username.size>1024||!pc_mqtt_utf8(config->username)||config->password.size>1024||
        (!config->password.data&&config->password.size)||(config->password.data&&!config->username.data)||
        (config->will_topic.size&&!pc_mqtt_topic(config->will_topic,0))||
        (!config->will_topic.size&&(config->will_payload.size||config->will_qos||config->will_retain))||
        config->will_payload.size>PC_MQTT_PACKET_MAX||(!config->will_payload.data&&config->will_payload.size)||
        config->timeout_ms>60000) return NULL;
    pc_mqtt *m=calloc(1,sizeof(*m)); if (!m) return NULL;
    m->config=*config; if (!m->config.timeout_ms) m->config.timeout_ms=10000; m->next_id=1; return m;
}
void pc_mqtt_free(pc_mqtt *m)
{
    if (!m) return;
    if (m->rx) { pc_wipe(m->rx,m->rx_capacity); free(m->rx); }
    if (m->tx) { pc_wipe(m->tx,m->tx_capacity); free(m->tx); }
    pc_wipe(m,sizeof(*m)); free(m);
}
int pc_mqtt_start(pc_mqtt *m, uint64_t now)
{
    if (!m||m->state!=PC_MQTT_INITIAL) return -1;
    uint8_t fixed[10]={0,4,'M','Q','T','T',4,0,0,0},lengths[5][2]; pc_span parts[11]; size_t count=0;
    unsigned flags=m->config.clean_session?2:0;
    if (m->config.will_topic.size) flags|=4|(m->config.will_qos<<3)|(m->config.will_retain<<5);
    if (m->config.username.data) flags|=0x80;
    if (m->config.password.data) flags|=0x40;
    fixed[7]=(uint8_t)flags; put16(fixed+8,m->config.keep_alive); parts[count++]=(pc_span){fixed,10};
    pc_span values[5]={m->config.client_id,m->config.will_topic,m->config.will_payload,m->config.username,m->config.password};
    for (unsigned i=0; i<5; i++) {
        if ((i==1||i==2)&&!m->config.will_topic.size) continue;
        if (i==3&&!m->config.username.data) continue;
        if (i==4&&!m->config.password.data) continue;
        put16(lengths[i],values[i].size); parts[count++]=(pc_span){lengths[i],2}; parts[count++]=values[i];
    }
    int result=enqueue(m,0x10,parts,count);
    if (result!=1) return bad(m,"MQTT CONNECT exceeds queue or packet limit");
    m->now=m->last_sent=now; m->connect_deadline=now+m->config.timeout_ms; m->state=PC_MQTT_CONNECTING; return 1;
}
static pending *request(pc_mqtt *m, uint8_t type, unsigned qos)
{
    pending *slot=NULL;
    for (unsigned i=0; i<PC_MQTT_INFLIGHT; i++) if (!m->requests[i].id) { slot=m->requests+i; break; }
    if (!slot) return NULL;
    for (unsigned attempt=0; attempt<=PC_MQTT_INFLIGHT; attempt++) {
        uint16_t id=m->next_id++; if (!m->next_id) m->next_id=1; int used=0;
        for (unsigned i=0; i<PC_MQTT_INFLIGHT; i++) if (m->requests[i].id==id) used=1;
        if (!used) { *slot=(pending){id,type,(uint8_t)qos,0,0}; return slot; }   /* the deadline starts once written */
    }
    return NULL;
}
static pending *find_request(pc_mqtt *m, unsigned id, unsigned type)
{
    for (unsigned i=0; i<PC_MQTT_INFLIGHT; i++)
        if (m->requests[i].id==id&&m->requests[i].type==type) return m->requests+i;
    return NULL;
}
int pc_mqtt_subscribe(pc_mqtt *m, pc_span filter, unsigned qos, uint16_t *id)
{
    if (!m||m->state!=PC_MQTT_ONLINE||qos>1||!pc_mqtt_topic(filter,1)) return -1;
    pending *slot=request(m,8,qos); if (!slot) return 0;
    uint8_t header[4],level=(uint8_t)qos; put16(header,slot->id); put16(header+2,filter.size);
    pc_span parts[3]={{header,4},filter,{&level,1}}; int result=enqueue(m,0x82,parts,3);
    if (result!=1) { slot->id=0; return result; }
    slot->end=m->queued_total;
    if (id) *id=slot->id;
    return 1;
}
int pc_mqtt_unsubscribe(pc_mqtt *m, pc_span filter, uint16_t *id)
{
    if (!m||m->state!=PC_MQTT_ONLINE||!pc_mqtt_topic(filter,1)) return -1;
    pending *slot=request(m,10,0); if (!slot) return 0;
    uint8_t header[4]; put16(header,slot->id); put16(header+2,filter.size);
    pc_span parts[2]={{header,4},filter}; int result=enqueue(m,0xa2,parts,2);
    if (result!=1) { slot->id=0; return result; }
    slot->end=m->queued_total;
    if (id) *id=slot->id;
    return 1;
}
int pc_mqtt_publish(pc_mqtt *m, pc_span topic, pc_span payload, unsigned qos, unsigned retain, uint16_t *id)
{
    if (!m||m->state!=PC_MQTT_ONLINE||qos>1||retain>1||!pc_mqtt_topic(topic,0)||(!payload.data&&payload.size)) return -1;
    pending *slot=qos?request(m,3,qos):NULL; if (qos&&!slot) return 0;
    uint8_t length[2],identifier[2]; put16(length,topic.size); put16(identifier,slot?slot->id:0);
    pc_span parts[4]={{length,2},topic,{identifier,qos?2:0},payload};
    int result=enqueue(m,(uint8_t)(0x30|(qos<<1)|retain),parts,4);
    if (result!=1) { if (slot) slot->id=0; return result; }
    if (slot) slot->end=m->queued_total;
    if (id) *id=slot?slot->id:0;
    if (!qos) { pc_mqtt_event event={0}; event.type=PC_MQTT_PUBLISHED; return emit(m,&event); }
    return 1;
}
static int packet(pc_mqtt *m, uint8_t header, pc_span body)
{
    unsigned type=header>>4,flags=header&15; pc_mqtt_event event={0};
    if (type!=3&&flags) return bad(m,"MQTT control packet flags invalid");
    if (m->state==PC_MQTT_CONNECTING) {
        if (type!=2||body.size!=2||(body.data[0]&0xfe)||body.data[1]>5||
            (body.data[1]&&body.data[0])||(m->config.clean_session&&body.data[0]))
            return bad(m,"MQTT CONNACK invalid");
        event.session_present=body.data[0]; event.code=body.data[1];
        if (event.code) { event.type=PC_MQTT_REFUSED; (void)emit(m,&event); return bad(m,"MQTT connection refused"); }
        m->state=PC_MQTT_ONLINE; event.type=PC_MQTT_CONNECTED; return emit(m,&event);
    }
    if (m->state!=PC_MQTT_ONLINE) return bad(m,"MQTT packet outside online state");
    if (type==3) {
        unsigned qos=(flags>>1)&3;
        if (qos>1||(!qos&&(flags&8))||body.size<2) return bad(m,"MQTT PUBLISH flags or QoS unsupported");
        size_t n=(size_t)body.data[0]<<8|body.data[1];
        if (n>body.size-2) return bad(m,"MQTT PUBLISH topic length invalid");
        event.topic=(pc_span){body.data+2,n}; if (!received_topic(event.topic)) return bad(m,"MQTT PUBLISH topic invalid");
        size_t offset=2+n;
        if (qos) {
            if (body.size-offset<2) return bad(m,"MQTT PUBLISH identifier missing");
            event.id=(unsigned)body.data[offset]<<8|body.data[offset+1]; offset+=2;
            if (!event.id) return bad(m,"MQTT PUBLISH identifier is zero");
        }
        event.type=PC_MQTT_MESSAGE; event.qos=qos; event.retain=flags&1; event.duplicate=(flags>>3)&1;
        event.payload=(pc_span){body.data+offset,body.size-offset};
        if (emit(m,&event)<0) return -1;
        if (qos) {
            uint8_t identifier[2]; put16(identifier,event.id); pc_span part={identifier,2};
            if (enqueue(m,0x40,&part,1)!=1) return bad(m,"MQTT PUBACK queue full");
        }
        return 1;
    }
    if (type==4||type==9||type==11) {
        if (body.size!=(type==9?3u:2u)) return bad(m,"MQTT acknowledgement length invalid");
        unsigned id=(unsigned)body.data[0]<<8|body.data[1];
        pending *slot=find_request(m,id,type==4?3:type==9?8:10);
        if (!id||!slot) return bad(m,"MQTT acknowledgement identifier invalid");
        event.id=id; event.qos=slot->qos;
        if (type==9) {
            unsigned code=body.data[2];
            if (code!=0x80 && code>slot->qos) return bad(m,"MQTT SUBACK QoS invalid");
            event.code=code; event.type=PC_MQTT_SUBSCRIBED;
        } else event.type=type==4?PC_MQTT_PUBLISHED:PC_MQTT_UNSUBSCRIBED;
        slot->id=0; return emit(m,&event);
    }
    if (type==13) {
        if (body.size||!m->ping) return bad(m,"MQTT unexpected PINGRESP");
        m->ping=0; return 1;
    }
    return bad(m,"MQTT server packet unsupported or unexpected");
}
/* Returns 1 complete, 0 incomplete, -1 malformed. */
static int frame(const pc_mqtt *m, size_t *header_size, size_t *body_size)
{
    if (m->rx_size<2) return 0;
    uint32_t value=0,multiplier=1;
    for (size_t i=1; i<=4; i++) {
        if (i>=m->rx_size) return 0;
        uint8_t byte=m->rx[i]; value+=(byte&127)*multiplier;
        if (!(byte&128)) {
            if ((i>1&&!(byte&127))||value>PC_MQTT_PACKET_MAX-(i+1)) return -1;
            *header_size=i+1; *body_size=value; return m->rx_size>=i+1+value?1:0;
        }
        multiplier*=128;
    }
    return -1;
}
int pc_mqtt_input(pc_mqtt *m, pc_span input)
{
    if (!m||m->state==PC_MQTT_FAILED||(!input.data&&input.size)) return -1;
    if (input.size>MQTT_QUEUE_MAX-m->rx_size||!room(&m->rx,&m->rx_capacity,m->rx_size+input.size))
        return bad(m,"MQTT receive queue limit");
    if (input.size) memcpy(m->rx+m->rx_size,input.data,input.size);
    m->rx_size+=input.size; return 1;
}
size_t pc_mqtt_input_room(const pc_mqtt *m) { return m&&m->state!=PC_MQTT_FAILED?MQTT_QUEUE_MAX-m->rx_size:0; }
int pc_mqtt_has_work(const pc_mqtt *m)
{
    size_t header,body;
    return m&&m->state!=PC_MQTT_FAILED&&frame(m,&header,&body)!=0;
}
int pc_mqtt_step(pc_mqtt *m, uint64_t now, unsigned budget)
{
    if (!m||m->state==PC_MQTT_FAILED||now<m->now) return -1;
    m->now=now;
    while (budget--) {
        size_t header,body; int result=frame(m,&header,&body);
        if (!result) break;
        if (result<0) return bad(m,"MQTT remaining length malformed or exceeds limit");
        if (packet(m,m->rx[0],(pc_span){m->rx+header,body})<0) return -1;
        m->rx_size-=header+body; memmove(m->rx,m->rx+header+body,m->rx_size);
        pc_wipe(m->rx+m->rx_size,header+body);
    }
    if (m->state==PC_MQTT_CONNECTING && now>=m->connect_deadline) return bad(m,"MQTT CONNACK timeout");
    size_t header,body; int backlog=frame(m,&header,&body)==1;   /* answers already received are not late */
    if (m->state==PC_MQTT_ONLINE&&!backlog&&!m->draining) {
        for (unsigned i=0; i<PC_MQTT_INFLIGHT; i++)
            if (m->requests[i].id&&m->requests[i].deadline&&now>=m->requests[i].deadline) return bad(m,"MQTT acknowledgement timeout; delivery may be uncertain");
        if (m->ping&&m->ping_deadline&&now>=m->ping_deadline) return bad(m,"MQTT PINGRESP timeout");
    }
    if (m->state==PC_MQTT_ONLINE&&m->config.keep_alive&&!m->ping&&now-m->last_sent>=(uint64_t)m->config.keep_alive*1000) {
        int result=enqueue(m,0xc0,NULL,0);   /* also while received packets wait: the broker needs to hear from us */
        if (result==1) { m->ping=1; m->ping_end=m->queued_total; m->ping_deadline=0; }
        else if (result<0) return bad(m,"MQTT PINGREQ encoding failed");
    }
    return 1;
}
pc_span pc_mqtt_output(const pc_mqtt *m)
{
    if (!m||m->state==PC_MQTT_FAILED||m->tx_offset==m->tx_size) return (pc_span){NULL,0};
    return (pc_span){m->tx+m->tx_offset,m->tx_size-m->tx_offset};
}
int pc_mqtt_written(pc_mqtt *m, size_t size)
{
    if (!m||size>m->tx_size-m->tx_offset) return -1;
    if (size) pc_wipe(m->tx+m->tx_offset,size);
    m->tx_offset+=size; if (m->tx_offset==m->tx_size) m->tx_offset=m->tx_size=0;
    m->written_total+=size;   /* consumed by transport; sent() starts the response deadline */
    return 1;
}
void pc_mqtt_sent(pc_mqtt *m, uint64_t now)
{
    if (!m || now<m->last_sent) return;
    m->last_sent=now;
    for (unsigned i=0; i<PC_MQTT_INFLIGHT; i++)
        if (m->requests[i].id&&!m->requests[i].deadline&&m->requests[i].end<=m->written_total) m->requests[i].deadline=now+m->config.timeout_ms;
    if (m->ping&&!m->ping_deadline&&m->ping_end<=m->written_total) m->ping_deadline=now+m->config.timeout_ms;
}
int pc_mqtt_disconnect(pc_mqtt *m)
{
    if (!m||m->state!=PC_MQTT_ONLINE) return -1;
    m->draining=1;   /* caller owns the bounded graceful-close deadline */
    for (unsigned i=0; i<PC_MQTT_INFLIGHT; i++) if (m->requests[i].id) return 0;
    int result=enqueue(m,0xe0,NULL,0); if (result==1) m->state=PC_MQTT_STOPPED; return result;
}
int pc_mqtt_disconnect_now(pc_mqtt *m)
{
    if (!m||m->state!=PC_MQTT_ONLINE) return -1;
    int result=enqueue(m,0xe0,NULL,0); if (result==1) m->state=PC_MQTT_STOPPED; return result;
}
enum pc_mqtt_state pc_mqtt_status(const pc_mqtt *m) { return m?m->state:PC_MQTT_FAILED; }
const char *pc_mqtt_error(const pc_mqtt *m) { return m?m->error:"MQTT configuration invalid"; }
size_t pc_mqtt_memory(const pc_mqtt *m) { return m?sizeof(*m)+m->rx_capacity+m->tx_capacity:0; }
