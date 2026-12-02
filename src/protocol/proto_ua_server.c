/* Bounded UA-TCP/UA-Binary server with an explicitly configured security mode. */
#include "proto_ua_server.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#define BAD(x) (UINT32_C(x))
#define BAD_DECODING BAD(0x80070000)
#define BAD_SERVICE BAD(0x800b0000)
#define BAD_SESSION BAD(0x80250000)
#define BAD_NOT_ACTIVATED BAD(0x80270000)
#define BAD_IDENTITY BAD(0x80200000)
#define BAD_NODE BAD(0x80340000)
#define BAD_ATTRIBUTE BAD(0x80350000)
#define BAD_RANGE BAD(0x80360000)
#define BAD_WRITE_NOT_SUPPORTED BAD(0x80730000)
#define BAD_NO_SUB BAD(0x80790000)
#define BAD_SUB BAD(0x80280000)
#define BAD_MONITOR BAD(0x80420000)
#define BAD_SEQUENCE BAD(0x807a0000)
typedef struct { int used;uint32_t request,handle;uint64_t deadline;size_t ack_count;uint32_t ack_results[64]; } publish_request;
typedef struct { int used;uint32_t id,handle;unsigned point,mode,trigger,timestamps;double deadband;int pending;ua_sample sample,last; } monitor;
typedef struct { uint32_t sequence;size_t size;uint8_t bytes[2048]; } retained;
struct ua_server {
    ua_server_config cfg;ua_secure *secure;ua_assembly assembly;
    ua_sample samples[UA_POINTS_MAX];double written[UA_POINTS_MAX];uint32_t write_mask;
    uint8_t output[UA_OUTPUT_MAX],body[UA_MESSAGE_MAX];size_t output_size;
    int hello,created,activated,closed;uint32_t channel,token,session,request,handle;
    uint32_t peer_message_limit,peer_chunk_limit;
    uint8_t auth[32],nonce[32],client_nonce[32],server_nonce[32];
    double session_timeout;uint64_t last_service,now,epoch,started;
    int sub,publishing;double interval;unsigned lifetime,keepalive,quiet,unavailable,publish_cursor;
    uint32_t notification_limit;int more_notifications;
    uint64_t next_publish;uint32_t notification_sequence,next_monitor;
    monitor monitors[UA_POINTS_MAX];publish_request publishes[4];retained history[8];
    int continuation;uint8_t continuation_token[16],browse_text[192];ua_node browse_node;uint32_t browse_offset,browse_max;
    int write_pending,write_taken;unsigned write_count,write_size,write_indices[UA_POINTS_MAX];
    double write_values[UA_POINTS_MAX];uint32_t write_codes[UA_POINTS_MAX],write_request,write_handle;
};
static uint32_t random_id(ua_server *s)
{ uint8_t b[4];if(!s->cfg.security.random(s->cfg.security.random_owner,b,4)) return 0;ua_reader r=ua_read((pc_span){b,4});uint32_t n=ua_u32(&r);return n?n:1; }
static void response_header(ua_server *s,ua_writer *w,uint32_t code)
{ ua_put64(w,(uint64_t)ua_datetime(s->epoch));ua_put32(w,s->handle);ua_put32(w,code);ua_put8(w,0);ua_put32(w,0);ua_null_extension(w); }
static void signature(ua_server *s,ua_writer *w,pc_span cert,pc_span nonce)
{
    if(s->cfg.security.policy==UA_NONE) { ua_cstring(w,NULL);ua_cstring(w,NULL);return; }
    pc_sha256 hash;uint8_t digest[32],sig[PC_RSA_BYTES];pc_sha256_init(&hash);
    int ok=pc_sha256_update(&hash,cert.data,cert.size)&&pc_sha256_update(&hash,nonce.data,nonce.size)&&pc_sha256_final(&hash,digest);
    int pss=s->cfg.security.policy==UA_AES256_PSS;
    if(ok) ok=pss?pc_rsa_pss_sign(s->cfg.security.private_key,digest,s->cfg.security.random,s->cfg.security.random_owner,sig,sizeof(sig)):
        pc_rsa_sha256_sign(s->cfg.security.private_key,digest,s->cfg.security.random,s->cfg.security.random_owner,sig,sizeof(sig));
    if(!ok) w->bad=1;
    ua_cstring(w,pss?"http://opcfoundation.org/UA/security/rsa-pss-sha2-256":"http://www.w3.org/2001/04/xmldsig-more#rsa-sha256");
    ua_put_string(w,(pc_span){sig,pc_rsa_private_public(s->cfg.security.private_key)->size});pc_wipe(digest,sizeof(digest));pc_wipe(sig,sizeof(sig));pc_wipe(&hash,sizeof(hash));
}
static int verify_signature(ua_server *s,pc_span alg,pc_span sig)
{
    /* Some clients retain an algorithm URI with an empty None signature. It
     * conveys no identity; the configured None mode still requires no bytes. */
    if(s->cfg.security.policy==UA_NONE) return !sig.size;
    int pss=s->cfg.security.policy==UA_AES256_PSS;
    if(!ua_text_is(alg,pss?"http://opcfoundation.org/UA/security/rsa-pss-sha2-256":"http://www.w3.org/2001/04/xmldsig-more#rsa-sha256")) return 0;
    pc_certificate peer;if(!pc_certificate_parse(s->cfg.security.peer_certificate,&peer,NULL,0)) return 0;
    pc_sha256 hash;uint8_t digest[32];pc_sha256_init(&hash);
    int ok=pc_sha256_update(&hash,s->cfg.security.certificate.data,s->cfg.security.certificate.size)&&pc_sha256_update(&hash,s->nonce,32)&&pc_sha256_final(&hash,digest);
    if(ok) ok=pss?pc_rsa_pss_verify(&peer.key,digest,sig):pc_rsa_sha256_verify(&peer.key,digest,sig);
    pc_wipe(digest,sizeof(digest));pc_wipe(&hash,sizeof(hash));return ok;
}
static void application(ua_server *s,ua_writer *w)
{
    ua_cstring(w,s->cfg.security.application_uri);ua_cstring(w,"urn:gateway-agent:opcua");ua_localized(w,"Gateway OPC UA");
    ua_put32(w,0);ua_cstring(w,NULL);ua_cstring(w,NULL);ua_put32(w,1);ua_cstring(w,s->cfg.endpoint_url);
}
static void endpoint(ua_server *s,ua_writer *w)
{
    ua_cstring(w,s->cfg.endpoint_url);application(s,w);ua_put_string(w,s->cfg.security.certificate);ua_put32(w,ua_config_mode(&s->cfg.security));
    ua_cstring(w,ua_policy_uri(s->cfg.security.policy));ua_put32(w,1);ua_cstring(w,"anonymous");ua_put32(w,0);
    ua_cstring(w,NULL);ua_cstring(w,NULL);ua_cstring(w,NULL);
    ua_cstring(w,"http://opcfoundation.org/UA-Profile/Transport/uatcp-uasc-uabinary");ua_put8(w,255);
}
static int emit(ua_server *s,const char *type,ua_writer *body)
{
    if(body->bad||s->output_size) return 0;
    size_t limit=ua_secure_body_limit(s->secure,type,UA_CHUNK_MAX),at=0;
    if(!limit||(!strcmp(type,"OPN")&&body->at>limit)) return 0;
    if(body->at>s->peer_message_limit||(body->at+limit-1)/limit>s->peer_chunk_limit) {
        ua_writer failure=ua_write(s->body,sizeof(s->body));ua_node_write(&failure,ua_numeric(0,397));response_header(s,&failure,UINT32_C(0x80b90000));
        if(failure.at>s->peer_message_limit||(failure.at+limit-1)/limit>s->peer_chunk_limit) return 0;
        *body=failure;
    }
    while(at<body->at) {
        size_t n=body->at-at;if(n>limit) n=limit;
        size_t size=ua_secure_seal(s->secure,type,at+n==body->at?'F':'C',s->request,(pc_span){body->p+at,n},s->output+s->output_size,sizeof(s->output)-s->output_size,s->now);
        if(!size) return 0;
        s->output_size+=size;at+=n;
    }
    return 1;
}
static int fault(ua_server *s,uint32_t code)
{ ua_writer w=ua_write(s->body,sizeof(s->body));ua_node_write(&w,ua_numeric(0,397));response_header(s,&w,code);return emit(s,"MSG",&w); }
static int finish(ua_reader *r) { return !r->bad&&r->at==r->n; }
static int array_count(ua_reader *r,unsigned max)
{ int32_t n=(int32_t)ua_u32(r);if(n<0||n>(int32_t)max) { r->bad=1;return 0; }return n; }
static ua_node point_node(ua_server *s,unsigned i)
{ return (ua_node){2,3,0,{(const uint8_t *)s->cfg.points[i].key,strlen(s->cfg.points[i].key)}}; }
static int point_index(ua_server *s,ua_node n)
{ for(size_t i=0;i<s->cfg.point_count;i++) if(ua_node_equal(n,point_node(s,(unsigned)i))) return (int)i;return -1; }
static int isnum(ua_node n,unsigned id) { return !n.kind&&!n.ns&&n.number==id; }
static int gateway(ua_node n) { return n.ns==2&&n.kind==3&&ua_text_is(n.text,"Gateway"); }
static const char *node_name(ua_server *s,ua_node n)
{
    int i=point_index(s,n);if(i>=0) return s->cfg.points[i].key;
    if(gateway(n)) return "Gateway";
    if(n.kind||n.ns) return NULL;
    switch(n.number) {
    case 84:return "Root";case 85:return "Objects";case 86:return "Types";case 87:return "Views";case 2253:return "Server";
    case 2254:return "ServerArray";case 2255:return "NamespaceArray";case 2256:return "ServerStatus";
    case 2257:return "StartTime";case 2258:return "CurrentTime";case 2259:return "State";case 2267:return "ServiceLevel";case 2268:return "ServerCapabilities";
    case 2271:return "ServerProfileArray";case 2735:return "MaxBrowseContinuationPoints";case 3704:return "ServerDiagnostics";
    default:return NULL;
    }
}
static unsigned node_class(ua_server *s,ua_node n)
{ return point_index(s,n)>=0||isnum(n,2254)||isnum(n,2255)||isnum(n,2256)||isnum(n,2257)||isnum(n,2258)||isnum(n,2259)||isnum(n,2267)||isnum(n,2271)||isnum(n,2735)?2:1; }
static unsigned node_type(ua_server *s,ua_node n)
{
    int i=point_index(s,n);if(i>=0) return s->cfg.points[i].type;
    if(isnum(n,2254)||isnum(n,2255)||isnum(n,2271)) return 12;
    if(isnum(n,2257)||isnum(n,2258)) return 13;
    if(isnum(n,2259)) return 6;
    if(isnum(n,2267)) return 3;
    if(isnum(n,2735)) return 5;
    return 22;
}
static void dv_error(ua_writer *w,uint32_t status) { ua_put8(w,2);ua_put32(w,status); }
static void attribute(ua_server *s,ua_writer *w,ua_node n,uint32_t attr,pc_span range,unsigned timestamps)
{
    const char *name=node_name(s,n);if(!name) { dv_error(w,BAD_NODE);return; }
    if(range.size) { dv_error(w,BAD_RANGE);return; }
    int i=point_index(s,n);unsigned cls=node_class(s,n),type=node_type(s,n);uint32_t status=0;
    if(attr==13&&(cls!=2||isnum(n,2256))) { dv_error(w,BAD_ATTRIBUTE);return; }
    if(!attr||(attr>=8&&attr<=12)||attr>20||(attr>=14&&cls!=2)) { dv_error(w,BAD_ATTRIBUTE);return; }
    unsigned mask=1;uint64_t source=s->epoch;
    if(attr==13) { if(timestamps==0||timestamps==2) mask|=4;if(timestamps==1||timestamps==2) mask|=8;if(i>=0) { status=s->samples[i].status;source=s->samples[i].source_ms; } }
    if(status) mask|=2;
    ua_put8(w,(uint8_t)mask);
    if(attr==1) { ua_put8(w,17);ua_node_write(w,n); }
    else if(attr==2) { ua_put8(w,6);ua_put32(w,cls); }
    else if(attr==3) { ua_put8(w,20);ua_put16(w,n.ns);ua_cstring(w,name); }
    else if(attr==4||attr==5) { ua_put8(w,21);ua_localized(w,i>=0?s->cfg.points[i].name:name); }
    else if(attr==6||attr==7) { ua_put8(w,7);ua_put32(w,0); }
    else if(attr==13) {
        if(i>=0) { if(status&0x80000000) ua_put8(w,0);else { ua_put8(w,(uint8_t)type);ua_number(w,type,s->samples[i].value); } }
        else if(isnum(n,2254)||isnum(n,2255)||isnum(n,2271)) {
            ua_put8(w,12|128);ua_put32(w,isnum(n,2255)?3:isnum(n,2271)?0:1);
            if(isnum(n,2255)) { ua_cstring(w,"http://opcfoundation.org/UA/");ua_cstring(w,s->cfg.security.application_uri);ua_cstring(w,s->cfg.namespace_uri); }
            else if(!isnum(n,2271)) ua_cstring(w,s->cfg.security.application_uri);
        } else if(isnum(n,2257)||isnum(n,2258)) { ua_put8(w,13);ua_put64(w,(uint64_t)ua_datetime(isnum(n,2257)?s->started:s->epoch)); }
        else if(isnum(n,2259)) { ua_put8(w,6);ua_put32(w,0); }
        else if(isnum(n,2267)) { ua_put8(w,3);ua_put8(w,255); }
        else { ua_put8(w,5);ua_put16(w,1); }
    } else if(attr==14) { ua_put8(w,17);ua_node_write(w,ua_numeric(0,type==22?862:type)); }
    else if(attr==15) { ua_put8(w,6);ua_put32(w,isnum(n,2254)||isnum(n,2255)||isnum(n,2271)?1:UINT32_MAX); }
    else if(attr==16) { ua_put8(w,7|128);ua_put32(w,0); }
    else if(attr==17||attr==18) { ua_put8(w,3);ua_put8(w,(uint8_t)(1+(i>=0&&s->cfg.points[i].writable&&(!s->cfg.points[i].external||s->cfg.defer_writes)&&s->cfg.allow_write?2:0))); }
    else if(attr==19) { ua_put8(w,11);ua_put_double(w,100); }
    else { ua_put8(w,1);ua_put8(w,0); }
    if(mask&2) ua_put32(w,status);
    if(mask&4) ua_put64(w,(uint64_t)ua_datetime(source));
    if(mask&8) ua_put64(w,(uint64_t)ua_datetime(s->epoch));
}
static int read_service(ua_server *s,ua_reader *r)
{
    double age=ua_double(r);unsigned ts=ua_u32(r);int count=array_count(r,32);
    if(!isfinite(age)||age<0||ts>3||!count) return fault(s,BAD(0x802a0000));
    ua_writer w=ua_write(s->body,sizeof(s->body));ua_node_write(&w,ua_numeric(0,634));response_header(s,&w,0);ua_put32(&w,(uint32_t)count);
    for(int i=0;i<count;i++) {
        ua_node n=ua_node_read(r);uint32_t attr=ua_u32(r);pc_span range=ua_string(r);(void)ua_u16(r);pc_span encoding=ua_string(r);
        if(encoding.size) dv_error(&w,BAD(0x80380000));else attribute(s,&w,n,attr,range,ts);
    }
    ua_put32(&w,0);return finish(r)?emit(s,"MSG",&w):fault(s,BAD_DECODING);
}
static int write_service(ua_server *s,ua_reader *r)
{
    int count=array_count(r,32);if(!count) return fault(s,BAD(0x800f0000));
    ua_node nodes[32];uint32_t attrs[32];pc_span ranges[32];ua_data_value values[32];
    for(int i=0;i<count;i++) { nodes[i]=ua_node_read(r);attrs[i]=ua_u32(r);ranges[i]=ua_string(r);values[i]=ua_data_read(r); }
    if(!finish(r)) return fault(s,BAD_DECODING);
    if(s->write_pending)return fault(s,BAD(0x80040000));
    s->write_count=0;s->write_size=(unsigned)count;s->write_request=s->request;s->write_handle=s->handle;s->write_taken=0;
    uint32_t seen=0;
    int local=0,external=0,invalid=0;
    for(int j=0;j<count;j++) {
        int i=point_index(s,nodes[j]);uint32_t code=0;double number=0;
        if(i<0) code=node_name(s,nodes[j])?BAD(0x803b0000):BAD_NODE;
        else if(attrs[j]!=13) code=BAD_ATTRIBUTE;
        else if(!s->cfg.allow_write||!s->cfg.points[i].writable||(s->cfg.points[i].external&&!s->cfg.defer_writes)) code=BAD(0x803b0000);
        else if(ranges[j].size) code=BAD_RANGE;
        else if(!(values[j].mask&1)||(values[j].mask&~7)||values[j].status) code=BAD_WRITE_NOT_SUPPORTED;
        else if(values[j].value.type!=s->cfg.points[i].type||values[j].value.array||!ua_variant_number(values[j].value,0,&number)) code=BAD(0x80740000);
        else if(seen&(UINT32_C(1)<<i)) code=BAD_WRITE_NOT_SUPPORTED;
        else {
            seen|=UINT32_C(1)<<i;
            s->write_indices[j]=(unsigned)i;s->write_values[j]=number;
            if(s->cfg.points[i].external) external++;else local++;
        }
        s->write_codes[j]=code;
        if(code) invalid=1;
    }
    if(invalid||(local&&external)) {
        for(int j=0;j<count;j++) if(!s->write_codes[j]) s->write_codes[j]=BAD_WRITE_NOT_SUPPORTED;
    } else if(external) {
        s->write_count=(unsigned)count;
    } else {
        for(int j=0;j<count;j++) {
            unsigned i=s->write_indices[j];double number=s->write_values[j];
            uint64_t source_ms=values[j].mask&4?ua_epoch_ms(values[j].source_time):s->epoch;
            s->samples[i]=(ua_sample){number,0,source_ms,s->now};
            s->written[i]=number;s->write_mask|=UINT32_C(1)<<i;
        }
    }
    s->write_pending=1;
    if(s->write_count)return 1;
    return ua_server_complete_write(s,0,NULL,0,s->now,s->epoch);
}
size_t ua_server_take_write(ua_server *s,unsigned indices[UA_POINTS_MAX],double values[UA_POINTS_MAX])
{
    if(!s||!s->write_pending||s->write_taken||!s->write_count)return 0;
    s->write_taken=1;memcpy(indices,s->write_indices,s->write_count*sizeof(*indices));memcpy(values,s->write_values,s->write_count*sizeof(*values));return s->write_count;
}
int ua_server_complete_write(ua_server *s,uint32_t fallback,const uint32_t *codes,size_t count,uint64_t now,uint64_t epoch)
{
    if(!s||!s->write_pending||(count&&(!codes||count!=s->write_count))) return 0;
    uint32_t request=s->request,handle=s->handle;s->request=s->write_request;s->handle=s->write_handle;s->now=now;s->epoch=epoch;
    ua_writer w=ua_write(s->body,sizeof(s->body));ua_node_write(&w,ua_numeric(0,676));response_header(s,&w,0);ua_put32(&w,s->write_size);
    for(unsigned i=0;i<s->write_count;i++) s->write_codes[i]=count?codes[i]:fallback;
    for(unsigned i=0;i<s->write_size;i++)ua_put32(&w,s->write_codes[i]);
    ua_put32(&w,0);int ok=emit(s,"MSG",&w);s->request=request;s->handle=handle;s->write_pending=0;s->write_count=0;return ok;
}
static ua_node child(ua_server *s,ua_node parent,unsigned index)
{
    static const unsigned root[]={85,86,87},objects[]={2253},server[]={2254,2255,2256,2267,2268},status[]={2257,2258,2259},caps[]={2271,2735};
    if(gateway(parent)&&index<s->cfg.point_count) return point_node(s,index);
    if(isnum(parent,85)&&index==1) return (ua_node){2,3,0,{(const uint8_t *)"Gateway",7}};
    const unsigned *ids=NULL;size_t n=0;
    if(isnum(parent,84)) { ids=root;n=3; }else if(isnum(parent,85)) { ids=objects;n=1; }
    else if(isnum(parent,2253)) { ids=server;n=5; }else if(isnum(parent,2256)) { ids=status;n=3; }
    else if(isnum(parent,2268)) { ids=caps;n=2; }
    return index<n?ua_numeric(0,ids[index]):ua_numeric(0,0);
}
static void reference(ua_server *s,ua_writer *w,ua_node parent,ua_node target)
{
    ua_node_write(w,ua_numeric(0,isnum(parent,84)||isnum(parent,85)||gateway(parent)?35:47));ua_put8(w,1);ua_node_write(w,target);
    ua_put16(w,target.ns);ua_cstring(w,node_name(s,target));int i=point_index(s,target);
    ua_localized(w,i>=0?s->cfg.points[i].name:node_name(s,target));ua_put32(w,node_class(s,target));
    ua_node_write(w,ua_numeric(0,node_class(s,target)==2?63:gateway(target)||isnum(target,85)||isnum(target,86)||isnum(target,87)?61:isnum(target,2253)?2004:58));
}
static void browse_result(ua_server *s,ua_writer *w,ua_node node,uint32_t max,uint32_t offset)
{
    uint32_t count=0;while(count<max&&child(s,node,offset+count).number+child(s,node,offset+count).kind) count++;
    ua_put32(w,0);ua_node next=child(s,node,offset+count);
    if(next.number||next.kind) {
        s->continuation=1;s->browse_node=node;s->browse_offset=offset+count;s->browse_max=max;
        if(node.kind) { if(node.text.size>sizeof(s->browse_text)) { w->bad=1;return; }memmove(s->browse_text,node.text.data,node.text.size);s->browse_node.text.data=s->browse_text; }
        if(!s->cfg.security.random(s->cfg.security.random_owner,s->continuation_token,16)) w->bad=1;
        ua_put_string(w,(pc_span){s->continuation_token,16});
    } else { s->continuation=0;ua_cstring(w,NULL); }
    ua_put32(w,count);for(uint32_t i=0;i<count;i++) reference(s,w,node,child(s,node,offset+i));
}
static int browse_service(ua_server *s,ua_reader *r,int next)
{
    ua_writer w=ua_write(s->body,sizeof(s->body));ua_node_write(&w,ua_numeric(0,next?536:530));response_header(s,&w,0);
    if(next) {
        unsigned release=ua_u8(r);int count=array_count(r,1);pc_span cp=ua_string(r);
        if(count!=1||!finish(r)) return fault(s,BAD_DECODING);
        ua_put32(&w,1);
        if(!s->continuation||cp.size!=16||!pc_equal(cp.data,s->continuation_token,16)) { ua_put32(&w,BAD(0x804a0000));ua_cstring(&w,NULL);ua_put32(&w,0); }
        else if(release) { s->continuation=0;ua_put32(&w,0);ua_cstring(&w,NULL);ua_put32(&w,0); }
        else browse_result(s,&w,s->browse_node,s->browse_max,s->browse_offset);
    } else {
        ua_node view=ua_node_read(r);uint64_t time=ua_u64(r);uint32_t version=ua_u32(r),max=ua_u32(r);int count=array_count(r,1);
        ua_node node=ua_node_read(r);uint32_t direction=ua_u32(r);ua_node ref=ua_node_read(r);(void)ua_u8(r);uint32_t classes=ua_u32(r);(void)ua_u32(r);
        if(count!=1||!finish(r)) return fault(s,BAD(0x80100000));
        uint32_t code=0;if(view.kind||view.ns||view.number||time||version) code=BAD(0x806b0000);
        else if(!node_name(s,node)) code=BAD_NODE;else if(direction>2) code=BAD(0x804d0000);
        ua_put32(&w,1);
        if(code) { ua_put32(&w,code);ua_cstring(&w,NULL);ua_put32(&w,0); }
        else if(direction==1||(classes&&!(classes&3))||(ref.kind||ref.ns||(ref.number&&ref.number!=31&&ref.number!=33&&ref.number!=34&&ref.number!=35&&ref.number!=46&&ref.number!=47))) {
            ua_put32(&w,0);ua_cstring(&w,NULL);ua_put32(&w,0);
        } else { if(!max||max>32) max=32;browse_result(s,&w,node,max,0); }
    }
    ua_put32(&w,0);return emit(s,"MSG",&w);
}
static void clear_subscription(ua_server *s)
{ s->sub=0;s->more_notifications=0;s->publish_cursor=0;memset(s->monitors,0,sizeof(s->monitors));memset(s->history,0,sizeof(s->history)); }
static void subscription_parameters(ua_server *s,double interval,uint32_t lifetime,uint32_t keepalive)
{
    if(!isfinite(interval)||interval<100) interval=100;
    if(interval>60000) interval=60000;
    if(!keepalive) keepalive=1;
    if(keepalive>1000) keepalive=1000;
    if(lifetime<3*keepalive) lifetime=3*keepalive;
    if(lifetime>10000) lifetime=10000;
    s->interval=interval;s->lifetime=lifetime;s->keepalive=keepalive;s->quiet=s->unavailable=0;s->next_publish=s->now+(uint64_t)interval;
}
static int subscription_service(ua_server *s,ua_reader *r,unsigned service)
{
    ua_writer w=ua_write(s->body,sizeof(s->body));
    if(service==787||service==793) {
        uint32_t id=service==793?ua_u32(r):1;double interval=ua_double(r);uint32_t lifetime=ua_u32(r),keepalive=ua_u32(r),limit=ua_u32(r);
        unsigned enabled=service==787?ua_u8(r):s->publishing;(void)ua_u8(r);
        if(!finish(r)||!isfinite(interval)) return fault(s,BAD_DECODING);
        if((service==787&&s->sub)||(service==793&&(!s->sub||id!=1))) return fault(s,service==787?BAD(0x80770000):BAD_SUB);
        subscription_parameters(s,interval,lifetime,keepalive);s->notification_limit=limit;s->sub=1;s->publishing=enabled!=0;
        ua_node_write(&w,ua_numeric(0,service==787?790:796));response_header(s,&w,0);if(service==787) ua_put32(&w,1);
        ua_put_double(&w,s->interval);ua_put32(&w,s->lifetime);ua_put32(&w,s->keepalive);
    } else {
        unsigned enabled=service==799?ua_u8(r):0;int count=array_count(r,32);uint32_t ids[32];for(int i=0;i<count;i++) ids[i]=ua_u32(r);
        if(!finish(r)) return fault(s,BAD_DECODING);
        ua_node_write(&w,ua_numeric(0,service==799?802:850));response_header(s,&w,0);ua_put32(&w,(uint32_t)count);
        for(int i=0;i<count;i++) { uint32_t code=!s->sub||ids[i]!=1?BAD_SUB:0;ua_put32(&w,code);if(!code) { if(service==799) s->publishing=enabled!=0;else clear_subscription(s); } }
        ua_put32(&w,0);
    }
    return emit(s,"MSG",&w);
}
static int monitoring_service(ua_server *s,ua_reader *r,unsigned service)
{
    uint32_t sub=ua_u32(r),ts=service==751||service==763?ua_u32(r):2,mode=service==769?ua_u32(r):2;
    if(!s->sub||sub!=1) return fault(s,BAD_SUB);
    if(ts>3||mode>2) return fault(s,BAD(0x802a0000));
    int count=array_count(r,32);ua_writer w=ua_write(s->body,sizeof(s->body));ua_node_write(&w,ua_numeric(0,service==751?754:service==763?766:service==769?772:784));response_header(s,&w,0);ua_put32(&w,(uint32_t)count);
    monitor staged[32];memcpy(staged,s->monitors,sizeof(staged));
    for(int i=0;i<count&&!r->bad;i++) {
        uint32_t code=0,id=0,handle=0;int index=-1;unsigned requested_mode=mode,discard=1,trigger=1;double sampling=s->interval,deadband=0;
        if(service==751) {
            ua_node node=ua_node_read(r);uint32_t attr=ua_u32(r);pc_span range=ua_string(r);(void)ua_u16(r);pc_span encoding=ua_string(r);requested_mode=ua_u32(r);
            int point=point_index(s,node);
            if(point<0) code=BAD_NODE;else if(attr!=13) code=BAD_ATTRIBUTE;else if(range.size) code=BAD_RANGE;else if(encoding.size) code=BAD(0x80380000);
            if(requested_mode>2) code=BAD(0x80410000);
            for(unsigned j=0;j<32;j++) if(!staged[j].used) { index=(int)j;break; }
            if(index<0) code=BAD(0x80db0000);
            if(!code) staged[index].point=(unsigned)point;
        } else {
            id=ua_u32(r);for(unsigned j=0;j<32;j++) if(staged[j].used&&staged[j].id==id) index=(int)j;
            if(index<0) code=BAD_MONITOR;
        }
        if(service==751||service==763) {
            handle=ua_u32(r);sampling=ua_double(r);ua_extension filter=ua_extension_read(r);uint32_t queue=ua_u32(r);discard=ua_u8(r);(void)queue;
            if(!isfinite(sampling)||discard>1) code=BAD_DECODING;
            if(filter.encoding) {
                ua_reader f=ua_read(filter.body);trigger=ua_u32(&f);unsigned deadband_type=ua_u32(&f);deadband=ua_double(&f);
                if(filter.id.ns||filter.id.kind||filter.id.number!=724||filter.encoding!=1||!finish(&f)||trigger>2||deadband_type>1||!isfinite(deadband)||deadband<0) code=BAD(0x80440000);
                if(!deadband_type) deadband=0;
            }
            ua_put32(&w,code);
            if(service==751) { if(!code) id=++s->next_monitor;ua_put32(&w,code?0:id); }
            ua_put_double(&w,s->interval);ua_put32(&w,1);ua_null_extension(&w);
            if(!code) { monitor *m=staged+index;m->used=1;m->id=id;m->handle=handle;if(service==751) m->mode=requested_mode;m->trigger=trigger;m->deadband=deadband;m->timestamps=ts;m->pending=1;m->sample=s->samples[m->point]; }
        } else {
            ua_put32(&w,code);if(!code) { if(service==781) memset(staged+index,0,sizeof(*staged));else staged[index].mode=mode; }
        }
    }
    ua_put32(&w,0);if(!finish(r)) return fault(s,BAD_DECODING);memcpy(s->monitors,staged,sizeof(staged));return emit(s,"MSG",&w);
}
static retained *find_notification(ua_server *s,uint32_t sequence)
{ for(unsigned i=0;i<8;i++) if(s->history[i].size&&s->history[i].sequence==sequence) return s->history+i;return NULL; }
static int publish_response(ua_server *s,publish_request *pending,int notify)
{
    s->request=pending->request;s->handle=pending->handle;ua_writer w=ua_write(s->body,sizeof(s->body));
    ua_node_write(&w,ua_numeric(0,829));response_header(s,&w,0);ua_put32(&w,1);
    uint32_t seq=s->notification_sequence?s->notification_sequence:1;unsigned monitors=0;
    for(unsigned i=0;i<32;i++) if(s->monitors[i].used&&s->monitors[i].mode==2&&s->monitors[i].pending) monitors++;
    unsigned send_count=monitors;
    if(s->notification_limit && send_count>s->notification_limit) send_count=s->notification_limit;
    s->more_notifications=notify && send_count<monitors;
    if(notify&&monitors) {
        retained *h=s->history+(seq%8);h->sequence=seq;ua_writer n=ua_write(h->bytes,sizeof(h->bytes));
        ua_put32(&n,seq);ua_put64(&n,(uint64_t)ua_datetime(s->epoch));ua_put32(&n,1);ua_node_write(&n,ua_numeric(0,811));ua_put8(&n,1);size_t length_at=n.at;ua_put32(&n,0);size_t begin=n.at;
        ua_put32(&n,send_count);
        unsigned first=s->publish_cursor;
        for(unsigned step=0;step<UA_POINTS_MAX && send_count;step++) {
            unsigned i=(first+step)%UA_POINTS_MAX;
            monitor *m=s->monitors+i;if(!m->used||m->mode!=2||!m->pending) continue;
            s->publish_cursor=(i+1)%UA_POINTS_MAX;
            send_count--;
            ua_put32(&n,m->handle);ua_sample save=s->samples[m->point];s->samples[m->point]=m->sample;
            attribute(s,&n,point_node(s,m->point),13,(pc_span){NULL,0},m->timestamps);s->samples[m->point]=save;m->pending=0;m->last=m->sample;
        }
        ua_put32(&n,0);ua_writer length=ua_write(n.p+length_at,4);ua_put32(&length,(uint32_t)(n.at-begin));if(n.bad) return 0;
        h->size=n.at;s->notification_sequence=seq==UINT32_MAX?1:seq+1;
    }
    unsigned available=0;for(unsigned i=0;i<8;i++) if(s->history[i].size) available++;
    ua_put32(&w,available);for(unsigned i=0;i<8;i++) if(s->history[i].size) ua_put32(&w,s->history[i].sequence);
    ua_put8(&w,(uint8_t)s->more_notifications);
    if(notify&&monitors) { retained *h=find_notification(s,seq);ua_bytes(&w,h->bytes,h->size); }
    else { ua_put32(&w,seq);ua_put64(&w,(uint64_t)ua_datetime(s->epoch));ua_put32(&w,0); }
    ua_put32(&w,(uint32_t)pending->ack_count);for(size_t i=0;i<pending->ack_count;i++) ua_put32(&w,pending->ack_results[i]);ua_put32(&w,0);
    pending->used=0;s->quiet=s->unavailable=0;return emit(s,"MSG",&w);
}
static int publish_service(ua_server *s,ua_reader *r,uint32_t hint)
{
    if(!s->sub) return fault(s,BAD_NO_SUB);
    int count=array_count(r,64);uint32_t ids[64],sequences[64];
    for(int i=0;i<count;i++) { ids[i]=ua_u32(r);sequences[i]=ua_u32(r); }
    if(!finish(r)) return fault(s,BAD_DECODING);
    publish_request *p=NULL;for(unsigned i=0;i<4;i++) if(!s->publishes[i].used) { p=s->publishes+i;break; }
    if(!p) return fault(s,BAD(0x80780000));
    memset(p,0,sizeof(*p));p->used=1;p->request=s->request;p->handle=s->handle;p->deadline=s->now+(hint?hint:60000);p->ack_count=(size_t)count;
    for(int i=0;i<count;i++) {
        retained *h=find_notification(s,sequences[i]);p->ack_results[i]=ids[i]!=1?BAD_SUB:!h?BAD_SEQUENCE:0;if(!p->ack_results[i]) h->size=0;
    }
    return 1;
}
static int session_service(ua_server *s,ua_reader *r,unsigned service)
{
    ua_writer w=ua_write(s->body,sizeof(s->body));
    if(service==461) {
        if(s->created) return fault(s,BAD(0x80560000));
        pc_span uri=ua_string(r);(void)ua_string(r);ua_skip_localized(r);uint32_t role=ua_u32(r);(void)ua_string(r);(void)ua_string(r);
        int urls=array_count(r,16);for(int i=0;i<urls;i++) (void)ua_string(r);
        (void)ua_string(r);pc_span url=ua_string(r);(void)ua_string(r);pc_span nonce=ua_string(r),cert=ua_string(r);double timeout=ua_double(r);uint32_t max_response=ua_u32(r);
        if(!finish(r)||!isfinite(timeout)) return fault(s,BAD_DECODING);
        if(role==0||!ua_text_is(url,s->cfg.endpoint_url)||nonce.size>128||
           (s->cfg.security.policy!=UA_NONE&&(!ua_text_is(uri,s->cfg.security.peer_uri)||nonce.size<32||
            cert.size!=s->cfg.security.peer_certificate.size||!pc_equal(cert.data,s->cfg.security.peer_certificate.data,cert.size)))) return fault(s,BAD(0x80120000));
        if(max_response&&max_response<s->peer_message_limit) s->peer_message_limit=max_response;
        if(!s->cfg.security.random(s->cfg.security.random_owner,s->auth,32)||!s->cfg.security.random(s->cfg.security.random_owner,s->nonce,32)) return 0;
        s->session=random_id(s);if(!s->session) return 0;s->session_timeout=timeout<10000?10000:timeout>600000?600000:timeout;
        ua_node_write(&w,ua_numeric(0,464));response_header(s,&w,0);ua_node_write(&w,ua_numeric(1,s->session));ua_node_write(&w,(ua_node){1,5,0,{s->auth,32}});
        ua_put_double(&w,s->session_timeout);ua_put_string(&w,(pc_span){s->nonce,32});ua_put_string(&w,s->cfg.security.certificate);
        ua_put32(&w,1);endpoint(s,&w);ua_put32(&w,0);signature(s,&w,cert,nonce);ua_put32(&w,UA_MESSAGE_MAX);
        s->created=1;s->last_service=s->now;
    } else if(service==467) {
        pc_span alg=ua_string(r),sig=ua_string(r);int softwares=array_count(r,4);
        for(int i=0;i<softwares;i++) { (void)ua_string(r);(void)ua_string(r); }
        int locales=array_count(r,16);for(int i=0;i<locales;i++) (void)ua_string(r);
        ua_extension identity=ua_extension_read(r);pc_span user_alg=ua_string(r),user_sig=ua_string(r);ua_reader token=ua_read(identity.body);pc_span policy=ua_string(&token);
        if(!finish(r)) return fault(s,BAD_DECODING);
        if(!verify_signature(s,alg,sig)||identity.id.ns||identity.id.kind||identity.id.number!=321||identity.encoding!=1||!finish(&token)||
           !ua_text_is(policy,"anonymous")||user_alg.size||user_sig.size) return fault(s,BAD_IDENTITY);
        if(!s->cfg.security.random(s->cfg.security.random_owner,s->nonce,32)) return 0;
        ua_node_write(&w,ua_numeric(0,470));response_header(s,&w,0);ua_put_string(&w,(pc_span){s->nonce,32});ua_put32(&w,0);ua_put32(&w,0);s->activated=1;
    } else {
        unsigned remove=ua_u8(r);if(!finish(r)||remove>1) return fault(s,BAD_DECODING);
        ua_node_write(&w,ua_numeric(0,476));response_header(s,&w,0);clear_subscription(s);s->activated=s->created=0;memset(s->publishes,0,sizeof(s->publishes));pc_wipe(s->auth,sizeof(s->auth));
    }
    return emit(s,"MSG",&w);
}
static int open_channel(ua_server *s,ua_reader *r,const ua_message *message,ua_node auth)
{
    uint32_t version=ua_u32(r),renew=ua_u32(r),mode=ua_u32(r);pc_span nonce=ua_string(r);uint32_t lifetime=ua_u32(r);
    /* Some deployed clients attach their current session token to renewal.
     * It grants no channel authority; accept only our existing authenticated
     * session token, after verifying the same pinned application certificate. */
    int null_auth=!auth.kind&&!auth.ns&&!auth.number;
    int current_auth=renew&&s->created&&auth.ns==1&&auth.kind==5&&auth.text.size==32&&pc_equal(auth.text.data,s->auth,32);
    if(!finish(r)||version||renew>1||mode!=(uint32_t)ua_config_mode(&s->cfg.security)||
       (s->cfg.security.policy==UA_NONE?nonce.size>128:nonce.size!=32)||(!null_auth&&!current_auth)||
       (renew?(!s->token||message->channel!=s->channel):(s->token||message->channel))) return 0;
    if(lifetime<1000) lifetime=1000;
    if(lifetime>600000) lifetime=600000;
    uint32_t id=random_id(s);if(!id||id==s->token) return 0;if(!s->channel) s->channel=random_id(s);if(!s->channel) return 0;
    if(!s->cfg.security.random(s->cfg.security.random_owner,s->server_nonce,32)) return 0;
    pc_span server_nonce=s->cfg.security.policy==UA_NONE?(pc_span){NULL,0}:(pc_span){s->server_nonce,32};
    if(!ua_secure_install(s->secure,s->channel,id,nonce,server_nonce,lifetime,s->now)) return 0;
    if(nonce.size>=32) memcpy(s->client_nonce,nonce.data,32);
    s->token=id;
    ua_writer w=ua_write(s->body,sizeof(s->body));ua_node_write(&w,ua_numeric(0,449));response_header(s,&w,0);
    ua_put32(&w,0);ua_put32(&w,s->channel);ua_put32(&w,id);ua_put64(&w,(uint64_t)ua_datetime(s->epoch));ua_put32(&w,lifetime);ua_put_string(&w,server_nonce);
    return emit(s,"OPN",&w);
}
ua_server *ua_server_new(const ua_server_config *cfg,uint64_t now,uint64_t epoch,char *error,size_t size)
{
    if(!cfg||!cfg->security.server||!cfg->endpoint_url||strlen(cfg->endpoint_url)>255||!cfg->namespace_uri||
       !*cfg->namespace_uri||strlen(cfg->namespace_uri)>255||!cfg->points||!cfg->point_count||cfg->point_count>32) return NULL;
    for(size_t i=0;i<cfg->point_count;i++) {
        const ua_server_point *p=cfg->points+i;
        if(!memchr(p->key,0,sizeof(p->key))||!memchr(p->name,0,sizeof(p->name))) return NULL;
        if(!p->key[0]||!p->name[0]||!strcmp(p->key,"Gateway")||!ua_number_valid(p->type,p->initial)||(p->external&&p->writable&&!cfg->defer_writes)) return NULL;
        for(size_t j=0;j<i;j++) if(!strcmp(p->key,cfg->points[j].key)) return NULL;
    }
    ua_server *s=calloc(1,sizeof(*s));if(!s) return NULL;s->cfg=*cfg;s->now=now;s->epoch=s->started=epoch;s->peer_message_limit=UA_MESSAGE_MAX;s->peer_chunk_limit=16;
    s->secure=ua_secure_new(&cfg->security,(int64_t)(epoch/1000),error,size);if(!s->secure) { ua_server_free(s);return NULL; }
    for(size_t i=0;i<cfg->point_count;i++) s->samples[i]=(ua_sample){cfg->points[i].initial,cfg->points[i].external?BAD(0x80320000):0,epoch,now};
    return s;
}
void ua_server_free(ua_server *s) { if(s) { ua_secure_free(s->secure);pc_wipe(s,sizeof(*s));free(s); } }
void ua_server_snapshot(ua_server *s,const ua_sample *samples,size_t count)
{ if(s&&samples&&count==s->cfg.point_count) memcpy(s->samples,samples,count*sizeof(*samples)); }
uint32_t ua_server_writes(ua_server *s,ua_sample out[UA_POINTS_MAX])
{ if(!s||!out) return 0;uint32_t mask=s->write_mask;memcpy(out,s->samples,sizeof(s->samples));s->write_mask=0;return mask; }
int ua_server_active(const ua_server *s) { return s&&s->activated&&!s->closed; }
pc_span ua_server_output(ua_server *s)
{ if(!s) return (pc_span){NULL,0};pc_span out={s->output,s->output_size};s->output_size=0;return out; }
int ua_server_frame(ua_server *s,pc_span frame,uint64_t now,uint64_t epoch)
{ return ua_server_frame_received(s,frame,now,now,epoch); }
int ua_server_frame_received(ua_server *s,pc_span frame,uint64_t received_at,uint64_t now,uint64_t epoch)
{
    if(!s||s->closed||s->output_size||received_at>now||ua_tcp_length(frame.data,frame.size)!=(int)frame.size) return 0;
    s->now=now;s->epoch=epoch;
    if(!memcmp(frame.data,"HEL",3)) {
        if(s->hello) return 0;
        ua_reader r=ua_read((pc_span){frame.data+8,frame.size-8});uint32_t version=ua_u32(&r),receive=ua_u32(&r),send=ua_u32(&r),message=ua_u32(&r),chunks=ua_u32(&r);pc_span url=ua_string(&r);
        if(!finish(&r)||version||receive<8192||send<8192||(message&&message<8192)||(chunks&&chunks<1)||!ua_text_is(url,s->cfg.endpoint_url)) return 0;
        if(message&&message<s->peer_message_limit) s->peer_message_limit=message;
        if(chunks&&chunks<s->peer_chunk_limit) s->peer_chunk_limit=chunks;
        ua_writer w=ua_write(s->output,sizeof(s->output));ua_bytes(&w,"ACKF",4);ua_put32(&w,28);ua_put32(&w,0);ua_put32(&w,UA_CHUNK_MAX);ua_put32(&w,UA_CHUNK_MAX);ua_put32(&w,UA_MESSAGE_MAX);ua_put32(&w,16);s->output_size=w.at;s->hello=1;return 1;
    }
    if(!s->hello) return 0;
    ua_message message;if(!ua_secure_open(s->secure,frame,received_at,(int64_t)(epoch/1000),&message)) return 0;
    pc_span body;int assembled=ua_assemble(&s->assembly,&message,now,&body);if(assembled<0) return assembled==-2;if(!assembled) return 1;
    ua_reader r=ua_read(body);ua_node service=ua_node_read(&r),auth=ua_node_read(&r);(void)ua_u64(&r);s->handle=ua_u32(&r);(void)ua_u32(&r);(void)ua_string(&r);uint32_t hint=ua_u32(&r);(void)ua_extension_read(&r);s->request=message.request;
    if(r.bad||service.ns||service.kind) return 0;
    if(!strcmp(message.type,"OPN")) return service.number==446&&open_channel(s,&r,&message,auth);
    if(!strcmp(message.type,"CLO")) { if(service.number!=452||!finish(&r)) return 0;s->closed=1;return 1; }
    if(!s->token) return 0;
    if(service.number==428||service.number==422) {
        (void)ua_string(&r);int count=array_count(&r,16);for(int i=0;i<count;i++) (void)ua_string(&r);
        if(service.number==428) { count=array_count(&r,16);for(int i=0;i<count;i++) (void)ua_string(&r); }
        else { count=array_count(&r,16);for(int i=0;i<count;i++) (void)ua_string(&r); }
        if(!finish(&r)) return fault(s,BAD_DECODING);
        ua_writer w=ua_write(s->body,sizeof(s->body));ua_node_write(&w,ua_numeric(0,service.number==428?431:425));response_header(s,&w,0);ua_put32(&w,1);
        if(service.number==428) endpoint(s,&w);else application(s,&w);return emit(s,"MSG",&w);
    }
    if(service.number==461) return session_service(s,&r,461);
    if(!s->created||auth.ns!=1||auth.kind!=5||auth.text.size!=32||!pc_equal(auth.text.data,s->auth,32)) return fault(s,BAD_SESSION);
    if(now-s->last_service>(uint64_t)s->session_timeout) { s->created=s->activated=0;return fault(s,BAD_SESSION); }s->last_service=now;
    if(service.number==467||service.number==473) return session_service(s,&r,service.number);
    if(!s->activated) return fault(s,BAD_NOT_ACTIVATED);
    switch(service.number) {
    case 631:return read_service(s,&r);case 673:return write_service(s,&r);
    case 527:return browse_service(s,&r,0);case 533:return browse_service(s,&r,1);
    case 787:case 793:case 799:case 847:return subscription_service(s,&r,service.number);
    case 751:case 763:case 769:case 781:return monitoring_service(s,&r,service.number);
    case 826:return publish_service(s,&r,hint);
    case 832:{ uint32_t id=ua_u32(&r),seq=ua_u32(&r);if(!finish(&r)) return fault(s,BAD_DECODING);retained *h=find_notification(s,seq);
        if(!s->sub||id!=1) return fault(s,BAD_SUB);
        if(!h) return fault(s,BAD(0x807b0000));
        ua_writer w=ua_write(s->body,sizeof(s->body));ua_node_write(&w,ua_numeric(0,835));response_header(s,&w,0);ua_bytes(&w,h->bytes,h->size);return emit(s,"MSG",&w); }
    default:return fault(s,BAD_SERVICE);
    }
}
int ua_server_tick(ua_server *s,uint64_t now,uint64_t epoch)
{
    if(!s||s->closed||s->output_size) return 0;
    s->now=now;s->epoch=epoch;
    if(s->assembly.chunks&&now-s->assembly.started>=5000) return 0;
    if(s->token&&!ua_secure_valid(s->secure,now)) return 0;
    if(s->created&&now-s->last_service>(uint64_t)s->session_timeout) {
        s->created=s->activated=0;clear_subscription(s);memset(s->publishes,0,sizeof(s->publishes));pc_wipe(s->auth,sizeof(s->auth));
    }
    if(!s->sub||!s->activated) return 1;
    publish_request *p=NULL;
    for(unsigned i=0;i<4;i++) if(s->publishes[i].used&&(!p||s->publishes[i].deadline<p->deadline)) p=s->publishes+i;
    if(now<s->next_publish) {
        if(p && s->publishing && s->more_notifications) return publish_response(s,p,1);
        return 1;
    }
    s->next_publish=now+(uint64_t)s->interval;
    /* Monitored items sample even while the client has no Publish request queued. */
    for(unsigned i=0;i<32;i++) {
        monitor *m=s->monitors+i;if(!m->used||!m->mode) continue;ua_sample value=s->samples[m->point];
        const ua_sample *previous=m->pending?&m->sample:&m->last;
        int change=value.status!=previous->status||(m->trigger>=1&&fabs(value.value-previous->value)>m->deadband)||
                   (m->trigger==2&&value.source_ms!=previous->source_ms);
        if(change) { m->sample=value;m->pending=1; }
    }
    if(!p) { if(++s->unavailable>=s->lifetime) clear_subscription(s);return 1; }
    s->unavailable=0;
    int notify=0;for(unsigned i=0;i<32;i++) if(s->monitors[i].used&&s->monitors[i].mode==2&&s->monitors[i].pending) notify=1;
    if(s->publishing&&notify) return publish_response(s,p,1);
    if(++s->quiet>=s->keepalive) return publish_response(s,p,0);
    if(now>=p->deadline) { s->request=p->request;s->handle=p->handle;p->used=0;return fault(s,BAD(0x800a0000)); }
    return 1;
}
