/* UA client: exact peer certificate/URI identity, no security downgrade. */
#include "proto_ua_client.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

struct ua_client {
    ua_client_config cfg;ua_secure *secure;ua_assembly assembly;enum ua_client_phase phase;
    ua_sample samples[32];ua_node nodes[32],auth;uint8_t auth_bytes[256];
    /* A Publish response allows 32 notification bodies of 32 values each. */
    ua_client_observation observations[32 * 32];size_t observation_count;
    uint8_t output[UA_OUTPUT_MAX],body[UA_MESSAGE_MAX];size_t output_size;
    uint8_t channel_nonce[32],session_nonce[32],server_nonce[128];size_t server_nonce_size;
    char anonymous_policy[129];uint16_t namespace_index;
    ua_browse_result browse;char browse_node[224];uint8_t continuation[256];size_t continuation_size;int browse_next;
    double session_timeout;uint64_t session_refresh_at;
    uint64_t now,epoch,deadline,renew_at,read_at,revision,publish_deadline;unsigned publish_timeout;
    uint32_t next_request,pending,pending_service,publish_request,acknowledge,subscription,last_notification,error;
    uint32_t peer_message_limit,peer_chunk_limit;
    uint64_t monitor_retry_at;
    uint32_t missing_monitors,monitor_errors[32],needs_readback;ua_write_status write;unsigned write_points[32];double write_values[32];int reread,initialized,renewing;
};
static int fail_client(ua_client *c,uint32_t code)
{
    c->phase=UA_CLIENT_FAILED;c->error=code?code:UINT32_C(0x80070000);
    for(size_t i=0;i<c->cfg.point_count;i++) c->samples[i].status=UINT32_C(0x80310000);
    if(c->write.result==UA_WRITE_PENDING) { c->write.result=UA_WRITE_UNCERTAIN;c->write.at=c->epoch; }
    else if(c->write.result==UA_WRITE_QUEUED) { c->write.result=UA_WRITE_NOT_SENT;c->write.at=c->epoch; }
    c->revision++;return 0;
}
static uint32_t request_id(ua_client *c) { if(!++c->next_request) c->next_request=1;return c->next_request; }
static ua_writer request(ua_client *c,unsigned service,int session,uint32_t id)
{
    ua_writer w=ua_write(c->body,sizeof(c->body));ua_node_write(&w,ua_numeric(0,service));ua_node_write(&w,session?c->auth:ua_numeric(0,0));
    ua_put64(&w,(uint64_t)ua_datetime(c->epoch));ua_put32(&w,id);ua_put32(&w,0);ua_cstring(&w,NULL);
    ua_put32(&w,service==826?c->publish_timeout:c->cfg.timeout_ms);ua_null_extension(&w);return w;
}
static int send_request(ua_client *c,const char *type,unsigned service,uint32_t id,ua_writer *body)
{
    if(c->output_size||body->bad) return fail_client(c,0);
    size_t at=0,limit=ua_secure_body_limit(c->secure,type,8192);if(!limit||(!strcmp(type,"OPN")&&body->at>limit)) return fail_client(c,0);
    if(body->at>c->peer_message_limit||(body->at+limit-1)/limit>c->peer_chunk_limit) return fail_client(c,UINT32_C(0x80b80000));
    while(at<body->at) {
        size_t n=body->at-at;if(n>limit) n=limit;size_t size=ua_secure_seal(c->secure,type,at+n==body->at?'F':'C',id,(pc_span){body->p+at,n},c->output+c->output_size,sizeof(c->output)-c->output_size,c->now);
        if(!size) return fail_client(c,0);
        c->output_size+=size;at+=n;
    }
    if(service==826) { c->publish_request=id;c->publish_deadline=c->now+c->publish_timeout+c->cfg.timeout_ms; }
    else { c->pending=id;c->pending_service=service;c->deadline=c->now+c->cfg.timeout_ms; }
    if(service!=446&&c->session_timeout>=1000) c->session_refresh_at=c->now+(uint64_t)(c->session_timeout/2);
    return 1;
}
static int open_request(ua_client *c,int renew)
{
    if(!c->cfg.security.random(c->cfg.security.random_owner,c->channel_nonce,32)) return fail_client(c,UINT32_C(0x80020000));
    uint32_t id=request_id(c);ua_writer w=request(c,446,0,id);ua_put32(&w,0);ua_put32(&w,(unsigned)renew);ua_put32(&w,ua_config_mode(&c->cfg.security));
    ua_put_string(&w,c->cfg.security.policy==UA_NONE?(pc_span){NULL,0}:(pc_span){c->channel_nonce,32});ua_put32(&w,c->cfg.channel_lifetime_ms);c->renewing=renew;if(!renew) c->phase=UA_WAIT_OPEN;return send_request(c,"OPN",446,id,&w);
}
static int create_request(ua_client *c)
{
    if(!c->cfg.security.random(c->cfg.security.random_owner,c->session_nonce,32)) return fail_client(c,0);
    uint32_t id=request_id(c);ua_writer w=request(c,461,0,id);
    ua_cstring(&w,c->cfg.security.application_uri);ua_cstring(&w,"urn:gateway-agent:opcua");ua_localized(&w,"Gateway OPC UA Client");
    ua_put32(&w,1);ua_cstring(&w,NULL);ua_cstring(&w,NULL);ua_put32(&w,0);ua_cstring(&w,c->cfg.security.peer_uri);
    ua_cstring(&w,c->cfg.endpoint_url);ua_cstring(&w,"Gateway");ua_put_string(&w,(pc_span){c->session_nonce,32});ua_put_string(&w,c->cfg.security.certificate);
    ua_put_double(&w,fmax(60000,4.0*c->cfg.interval_ms+c->cfg.timeout_ms));ua_put32(&w,UA_MESSAGE_MAX);c->phase=UA_WAIT_CREATE;return send_request(c,"MSG",461,id,&w);
}
static int count(ua_reader *r,unsigned max)
{ int32_t n=(int32_t)ua_u32(r);if(n<0||n>(int32_t)max) { r->bad=1;return 0; }return n; }
static int complete(ua_reader *r) { return !r->bad&&r->at==r->n; }
static int copy_text(char *out,size_t cap,pc_span s)
{ if(s.size>=cap||!ua_utf8(s)||(s.size&&memchr(s.data,0,s.size))) return 0;
    if(s.size) memcpy(out,s.data,s.size);
    out[s.size]=0;return 1; }
static int session_signature(ua_client *c,pc_span alg,pc_span sig)
{
    if(c->cfg.security.policy==UA_NONE) return !alg.size&&!sig.size;
    int pss=c->cfg.security.policy==UA_AES256_PSS;
    if(!ua_text_is(alg,pss?"http://opcfoundation.org/UA/security/rsa-pss-sha2-256":"http://www.w3.org/2001/04/xmldsig-more#rsa-sha256")) return 0;
    pc_certificate cert;if(!pc_certificate_parse(c->cfg.security.peer_certificate,&cert,NULL,0)) return 0;
    pc_sha256 hash;uint8_t digest[32];pc_sha256_init(&hash);
    int ok=pc_sha256_update(&hash,c->cfg.security.certificate.data,c->cfg.security.certificate.size)&&pc_sha256_update(&hash,c->session_nonce,32)&&pc_sha256_final(&hash,digest);
    if(ok) ok=pss?pc_rsa_pss_verify(&cert.key,digest,sig):pc_rsa_sha256_verify(&cert.key,digest,sig);
    pc_wipe(&hash,sizeof(hash));pc_wipe(digest,sizeof(digest));return ok;
}
static int activate_request(ua_client *c)
{
    uint32_t id=request_id(c);ua_writer w=request(c,467,1,id);uint8_t signature[PC_RSA_BYTES],digest[32];pc_sha256 hash;pc_sha256_init(&hash);
    if(c->cfg.security.policy==UA_NONE) { ua_cstring(&w,NULL);ua_cstring(&w,NULL); }
    else {
    int ok=pc_sha256_update(&hash,c->cfg.security.peer_certificate.data,c->cfg.security.peer_certificate.size)&&pc_sha256_update(&hash,c->server_nonce,c->server_nonce_size)&&pc_sha256_final(&hash,digest);
    int pss=c->cfg.security.policy==UA_AES256_PSS;
    if(ok) ok=pss?pc_rsa_pss_sign(c->cfg.security.private_key,digest,c->cfg.security.random,c->cfg.security.random_owner,signature,sizeof(signature)):
        pc_rsa_sha256_sign(c->cfg.security.private_key,digest,c->cfg.security.random,c->cfg.security.random_owner,signature,sizeof(signature));
    if(!ok) return fail_client(c,0);
    ua_cstring(&w,pss?"http://opcfoundation.org/UA/security/rsa-pss-sha2-256":"http://www.w3.org/2001/04/xmldsig-more#rsa-sha256");
    ua_put_string(&w,(pc_span){signature,pc_rsa_private_public(c->cfg.security.private_key)->size});
    }
    ua_put32(&w,0);ua_put32(&w,0);
    ua_node_write(&w,ua_numeric(0,321));ua_put8(&w,1);size_t length=w.at;ua_put32(&w,0);size_t start=w.at;ua_cstring(&w,c->anonymous_policy);
    ua_writer l=ua_write(w.p+length,4);ua_put32(&l,(uint32_t)(w.at-start));ua_cstring(&w,NULL);ua_cstring(&w,NULL);
    pc_wipe(signature,sizeof(signature));pc_wipe(digest,sizeof(digest));pc_wipe(&hash,sizeof(hash));c->phase=UA_WAIT_ACTIVATE;return send_request(c,"MSG",467,id,&w);
}
static int read_request(ua_client *c,int namespaces)
{
    uint32_t id=request_id(c);ua_writer w=request(c,631,1,id);ua_put_double(&w,0);ua_put32(&w,2);ua_put32(&w,namespaces?1:(uint32_t)c->cfg.point_count);
    for(size_t i=0;i<(namespaces?1:c->cfg.point_count);i++) {
        ua_node_write(&w,namespaces?ua_numeric(0,2255):c->nodes[i]);ua_put32(&w,13);ua_cstring(&w,NULL);ua_put16(&w,0);ua_cstring(&w,NULL);
    }
    if(!c->initialized) c->phase=namespaces?UA_WAIT_NAMESPACE:UA_WAIT_READ;
    return send_request(c,"MSG",631,id,&w);
}
static int subscription_request(ua_client *c)
{
    uint32_t id=request_id(c);ua_writer w=request(c,787,1,id);ua_put_double(&w,c->cfg.interval_ms);ua_put32(&w,60);ua_put32(&w,c->cfg.interval_ms>3000?1:5);
    ua_put32(&w,32);ua_put8(&w,1);ua_put8(&w,0);c->phase=UA_WAIT_SUB;return send_request(c,"MSG",787,id,&w);
}
static int monitors_request(ua_client *c)
{
    uint32_t id=request_id(c);ua_writer w=request(c,751,1,id);ua_put32(&w,c->subscription);ua_put32(&w,2);
    unsigned missing=0;
    for(size_t i=0;i<c->cfg.point_count;i++) if(c->missing_monitors&(UINT32_C(1)<<i)) missing++;
    ua_put32(&w,missing);
    for(size_t i=0;i<c->cfg.point_count;i++) {
        if(!(c->missing_monitors&(UINT32_C(1)<<i))) continue;
        ua_node_write(&w,c->nodes[i]);ua_put32(&w,13);ua_cstring(&w,NULL);ua_put16(&w,0);ua_cstring(&w,NULL);ua_put32(&w,2);
        ua_put32(&w,(uint32_t)i+1);ua_put_double(&w,c->cfg.interval_ms);ua_null_extension(&w);ua_put32(&w,1);ua_put8(&w,1);
    }
    if(!c->initialized) c->phase=UA_WAIT_MONITORS;
    return send_request(c,"MSG",751,id,&w);
}
static int publish_request_send(ua_client *c)
{
    uint32_t id=request_id(c);ua_writer w=request(c,826,1,id);ua_put32(&w,c->acknowledge?1:0);
    if(c->acknowledge) { ua_put32(&w,c->subscription);ua_put32(&w,c->acknowledge);c->acknowledge=0; }
    return send_request(c,"MSG",826,id,&w);
}
static int endpoint_description(ua_client *c,ua_reader *r)
{
    (void)ua_string(r);pc_span uri=ua_string(r);(void)ua_string(r);ua_skip_localized(r);(void)ua_u32(r);(void)ua_string(r);(void)ua_string(r);
    int urls=count(r,16);for(int i=0;i<urls;i++) (void)ua_string(r);
    pc_span cert=ua_string(r);uint32_t mode=ua_u32(r);pc_span policy=ua_string(r);
    int match=mode==(uint32_t)ua_config_mode(&c->cfg.security)&&ua_text_is(policy,ua_policy_uri(c->cfg.security.policy));
    if(c->cfg.security.policy!=UA_NONE) match=match&&ua_text_is(uri,c->cfg.security.peer_uri)&&
        cert.size==c->cfg.security.peer_certificate.size&&pc_equal(cert.data,c->cfg.security.peer_certificate.data,cert.size);
    int tokens=count(r,16);int found=0;
    for(int i=0;i<tokens;i++) {
        pc_span name=ua_string(r);uint32_t type=ua_u32(r);(void)ua_string(r);(void)ua_string(r);pc_span tokenpolicy=ua_string(r);
        if(match&&!type&&name.size&&(!tokenpolicy.size||ua_text_is(tokenpolicy,ua_policy_uri(c->cfg.security.policy))||ua_text_is(tokenpolicy,"http://opcfoundation.org/UA/SecurityPolicy#None"))) {
            if(copy_text(c->anonymous_policy,sizeof(c->anonymous_policy),name)) found=1;
        }
    }
    pc_span transport=ua_string(r);(void)ua_u8(r);
    return found&&ua_text_is(transport,"http://opcfoundation.org/UA-Profile/Transport/uatcp-uasc-uabinary");
}
static void update_value(ua_client *c,size_t i,ua_data_value d,int from_read,uint64_t received_at)
{
    const ua_client_point *p=c->cfg.points+i;double number=0;uint32_t status=d.status;
    if(from_read&&c->write.result!=UA_WRITE_PENDING) c->needs_readback&=~(UINT32_C(1)<<i);
    uint64_t source_ms=d.mask&4?ua_epoch_ms(d.source_time):c->epoch;
    if(!(status&UINT32_C(0x80000000))) {
        if(!(d.mask&1)||d.value.type!=p->type||(p->array_index<0?d.value.array:!d.value.array)||
           !ua_variant_number(d.value,p->array_index<0?0:(size_t)p->array_index,&number)) status=UINT32_C(0x80740000);
        number=number*p->scale+p->offset;if(!isfinite(number)) status=UINT32_C(0x803c0000);
        if(!(status&UINT32_C(0xc0000000))&&(c->needs_readback&(UINT32_C(1)<<i))) status=UINT32_C(0x40920000);
    }
    c->samples[i]=(ua_sample){number,status,source_ms,received_at};c->revision++;
    c->observations[c->observation_count++]=(ua_client_observation){.value=number,.mono_ms=received_at,.status=status,.point=(unsigned)i,
        .has_source=(d.mask&4)&&d.source_time>=ua_datetime(0),.source_ms=source_ms,.notification=!from_read};
}
static int read_response(ua_client *c,ua_reader *r,uint64_t received_at)
{
    int n=count(r,32);
    if(c->phase==UA_WAIT_NAMESPACE) {
        if(n!=1) return fail_client(c,0);
        ua_data_value d=ua_data_read(r);
        if(d.status||d.value.type!=12||!d.value.array||d.value.count<1) return fail_client(c,UINT32_C(0x80340000));
        ua_reader v=ua_read(d.value.encoded);(void)ua_u8(&v);int strings=count(&v,4096);int found=-1;
        for(int i=0;i<strings;i++) if(ua_text_is(ua_string(&v),c->cfg.namespace_uri)) found=i;
        if(found<0||found>65535||v.bad) return fail_client(c,UINT32_C(0x80340000));
        c->namespace_index=(uint16_t)found;for(size_t i=0;i<c->cfg.point_count;i++) if(c->nodes[i].ns) c->nodes[i].ns=c->namespace_index;
    } else {
        if(n!=(int)c->cfg.point_count) return fail_client(c,0);
        ua_data_value values[32];for(int i=0;i<n;i++) values[i]=ua_data_read(r);
        if(r->bad) return fail_client(c,0);
        for(int i=0;i<n;i++) {
            if(c->monitor_errors[i]) values[i]=(ua_data_value){.status=c->monitor_errors[i]};
            update_value(c,(size_t)i,values[i],1,received_at);
        }
        c->reread=0;
    }
    int diagnostics=count(r,32);for(int i=0;i<diagnostics;i++) ua_skip_diagnostic(r,0);if(!complete(r)) return fail_client(c,0);
    if(c->phase==UA_WAIT_NAMESPACE) return read_request(c,0);
    if(!c->initialized&&c->cfg.subscribe) return subscription_request(c);
    c->initialized=1;c->phase=UA_READY;c->read_at=c->now+c->cfg.interval_ms;return 1;
}
static int monitors_response(ua_client *c,ua_reader *r)
{
    int n=count(r,32),used=0;
    uint32_t results[32]={0},requested=c->missing_monitors;
    for(size_t i=0;i<c->cfg.point_count;i++) {
        if(!(requested&(UINT32_C(1)<<i))) continue;
        if(used++>=n) return fail_client(c,0);
        uint32_t status=ua_u32(r),id=ua_u32(r);
        double sampling=ua_double(r);
        uint32_t queue=ua_u32(r);
        (void)ua_extension_read(r);
        if(status&UINT32_C(0x80000000)) results[i]=status;
        else if(!id||!isfinite(sampling)||sampling<0||!queue) return fail_client(c,0);
    }
    int diagnostics=count(r,32);
    for(int i=0;i<diagnostics;i++) ua_skip_diagnostic(r,0);
    if(used!=n||!complete(r)) return fail_client(c,0);
    for(size_t i=0;i<c->cfg.point_count;i++) {
        uint32_t bit=UINT32_C(1)<<i;
        if(!(requested&bit)) continue;
        if(!results[i]) c->missing_monitors&=~bit;
        else if(c->samples[i].status!=results[i]) {
            c->samples[i].status=results[i];
            c->revision++;
        }
        c->monitor_errors[i]=results[i];
    }
    c->monitor_retry_at=c->now+(c->cfg.interval_ms<1000?1000:c->cfg.interval_ms);
    c->initialized=1;
    c->phase=UA_READY;
    return 1;
}
static int publish_response_read(ua_client *c,ua_reader *r,uint64_t received_at)
{
    uint32_t sub=ua_u32(r);int available=count(r,64);for(int i=0;i<available;i++) (void)ua_u32(r);unsigned more=ua_u8(r);
    uint32_t sequence=ua_u32(r);(void)ua_u64(r);int notifications=count(r,32);
    if(sub!=c->subscription||more>1||!sequence) return fail_client(c,0);
    int gap=notifications&&c->last_notification&&sequence!=(c->last_notification==UINT32_MAX?1:c->last_notification+1);
    for(int i=0;i<notifications&&!r->bad;i++) {
        ua_extension ext=ua_extension_read(r);if(ext.encoding!=1||ext.id.ns||ext.id.kind) return fail_client(c,0);
        ua_reader data=ua_read(ext.body);
        if(ext.id.number==811) {
            int n=count(&data,32);ua_data_value values[32];uint32_t handles[32];
            for(int j=0;j<n;j++) { handles[j]=ua_u32(&data);values[j]=ua_data_read(&data);if(!handles[j]||handles[j]>c->cfg.point_count) data.bad=1; }
            int diagnostics=count(&data,32);for(int j=0;j<diagnostics;j++) ua_skip_diagnostic(&data,0);
            if(!complete(&data)) return fail_client(c,0);
            for(int j=0;j<n;j++) update_value(c,handles[j]-1,values[j],0,received_at);
        } else if(ext.id.number==820) return fail_client(c,UINT32_C(0x800a0000));
        else return fail_client(c,UINT32_C(0x800b0000));
    }
    int results=count(r,64);for(int i=0;i<results;i++) (void)ua_u32(r);int diagnostics=count(r,64);for(int i=0;i<diagnostics;i++) ua_skip_diagnostic(r,0);
    if(!complete(r)) return fail_client(c,0);
    if(notifications) { c->last_notification=sequence;c->acknowledge=sequence; }
    if(gap) { c->reread=1;for(size_t i=0;i<c->cfg.point_count;i++) { c->samples[i].status=UINT32_C(0x40920000);c->needs_readback|=UINT32_C(1)<<i; }c->revision++; }
    c->publish_request=0;return 1;
}
ua_client *ua_client_new(const ua_client_config *cfg,uint64_t now,uint64_t epoch,char *error,size_t size)
{
    if(!cfg||cfg->security.server||!cfg->endpoint_url||strlen(cfg->endpoint_url)>255||!cfg->points||!cfg->point_count||cfg->point_count>32||
       cfg->interval_ms<100||cfg->interval_ms>60000||cfg->timeout_ms<1000||cfg->timeout_ms>60000||cfg->channel_lifetime_ms<1000||cfg->channel_lifetime_ms>600000) return NULL;
    ua_client *c=calloc(1,sizeof(*c));if(!c) return NULL;
    c->cfg=*cfg;c->now=now;c->epoch=epoch;c->phase=UA_WAIT_ACK;c->peer_message_limit=UA_MESSAGE_MAX;c->peer_chunk_limit=16;
    for(size_t i=0;i<cfg->point_count;i++) {
        const ua_client_point *p=cfg->points+i;
        if(!memchr(p->key,0,sizeof(p->key))||!memchr(p->name,0,sizeof(p->name))||!memchr(p->node,0,sizeof(p->node))) { ua_client_free(c);return NULL; }
        if(!p->key[0]||!ua_node_parse(p->node,c->nodes+i)||p->type<1||p->type>11||p->array_index< -1||p->array_index>4095||
           (p->array_index>=0&&p->writable)||!isfinite(p->scale)||!isfinite(p->offset)||(p->writable&&!p->scale)) { ua_client_free(c);return NULL; }
        for(size_t j=0;j<i;j++) if(!strcmp(p->key,cfg->points[j].key)) { ua_client_free(c);return NULL; }
        c->samples[i].status=UINT32_C(0x80320000);
    }
    c->secure=ua_secure_new(&cfg->security,(int64_t)(epoch/1000),error,size);if(!c->secure) { ua_client_free(c);return NULL; }
    ua_writer w=ua_write(c->output,sizeof(c->output));ua_bytes(&w,"HELF",4);ua_put32(&w,0);ua_put32(&w,0);ua_put32(&w,8192);ua_put32(&w,8192);ua_put32(&w,65536);ua_put32(&w,16);ua_cstring(&w,cfg->endpoint_url);
    ua_writer length=ua_write(w.p+4,4);ua_put32(&length,(uint32_t)w.at);c->output_size=w.at;c->deadline=now+cfg->timeout_ms;return c;
}
void ua_client_free(ua_client *c) { if(c) { ua_secure_free(c->secure);pc_wipe(c,sizeof(*c));free(c); } }
enum ua_client_phase ua_client_state(const ua_client *c) { return c?c->phase:UA_CLIENT_FAILED; }
const ua_sample *ua_client_values(const ua_client *c) { return c?c->samples:NULL; }
size_t ua_client_take_observations(ua_client *c,const ua_client_observation **out)
{
    size_t count=c->phase==UA_CLIENT_FAILED?0:c->observation_count;
    c->observation_count=0;
    *out=c->observations;
    return count;
}
uint64_t ua_client_revision(const ua_client *c) { return c?c->revision:0; }
uint32_t ua_client_error(const ua_client *c) { return c?c->error:UINT32_C(0x80020000); }
pc_span ua_client_output(ua_client *c) { if(!c) return (pc_span){NULL,0};
pc_span s={c->output,c->output_size};c->output_size=0;return s; }
ua_write_status ua_client_last_write(const ua_client *c) { return c?c->write:(ua_write_status){0}; }
const ua_browse_result *ua_client_browse_result(const ua_client *c) { return c?&c->browse:NULL; }
int ua_client_queue_browse(ua_client *c,const char *node,int next,uint64_t id)
{
    ua_node parsed;
    if(!c||c->phase!=UA_READY||c->browse.pending||!id||(!next&&(!node||strlen(node)>=sizeof(c->browse_node)||!ua_node_parse(node,&parsed)))||
       (next&&!c->continuation_size)) return 0;
    c->browse=(ua_browse_result){.id=id,.pending=1};c->browse_next=next;
    if(!next) strcpy(c->browse_node,node);
    return 1;
}
static int browse_request_send(ua_client *c)
{
    unsigned service=c->browse_next?533:527;uint32_t id=request_id(c);ua_writer w=request(c,service,1,id);
    if(c->browse_next) { ua_put8(&w,0);ua_put32(&w,1);ua_put_string(&w,(pc_span){c->continuation,c->continuation_size}); }
    else { ua_node node;if(!ua_node_parse(c->browse_node,&node)) return fail_client(c,0);ua_node_write(&w,ua_numeric(0,0));ua_put64(&w,0);ua_put32(&w,0);ua_put32(&w,32);ua_put32(&w,1);ua_node_write(&w,node);ua_put32(&w,0);ua_node_write(&w,ua_numeric(0,33));ua_put8(&w,1);ua_put32(&w,0);ua_put32(&w,63); }
    c->browse.pending=2;return send_request(c,"MSG",service,id,&w);
}
static int browse_response_read(ua_client *c,ua_reader *r)
{
    if(count(r,1)!=1) return fail_client(c,0);
    uint32_t status=ua_u32(r);pc_span continuation=ua_string(r);int n=count(r,32);ua_browse_result result={.id=c->browse.id,.status=status};
    if(continuation.size>sizeof(c->continuation)) return fail_client(c,0);
    uint8_t saved_continuation[256];if(continuation.size) memcpy(saved_continuation,continuation.data,continuation.size);
    for(int i=0;i<n&&!r->bad;i++) {
        (void)ua_node_read(r);(void)ua_u8(r);pc_span uri;uint32_t server;ua_node node=ua_expanded_read(r,&uri,&server);
        (void)ua_u16(r);pc_span name=ua_string(r);unsigned localized=ua_u8(r);if(localized&~3) r->bad=1;if(localized&1) (void)ua_string(r);pc_span display=localized&2?ua_string(r):(pc_span){NULL,0};
        uint32_t cls=ua_u32(r);(void)ua_expanded_read(r,NULL,NULL);
        ua_browse_entry *e=result.entries+result.count;
        if(!server&&!uri.size&&ua_node_format(node,e->node_id,sizeof(e->node_id))&&copy_text(e->browse_name,sizeof(e->browse_name),name)&&copy_text(e->display_name,sizeof(e->display_name),display)) { e->node_class=cls;result.count++; }
    }
    int diagnostics=count(r,32);for(int i=0;i<diagnostics;i++) ua_skip_diagnostic(r,0);if(!complete(r)) return fail_client(c,0);
    c->continuation_size=continuation.size;if(continuation.size) memcpy(c->continuation,saved_continuation,continuation.size);result.has_more=continuation.size!=0;c->browse=result;c->revision++;return 1;
}
void ua_client_disconnect(ua_client *c,uint64_t epoch) { if(c) { c->epoch=epoch;(void)fail_client(c,UINT32_C(0x80860000)); } }
int ua_client_frame(ua_client *c,pc_span frame,uint64_t now,uint64_t epoch)
{ return ua_client_frame_received(c,frame,now,now,epoch); }
int ua_client_frame_received(ua_client *c,pc_span frame,uint64_t received_at,uint64_t now,uint64_t epoch)
{
    if(c) c->observation_count=0;
    if(!c||c->phase==UA_CLIENT_FAILED||c->output_size||received_at>now||ua_tcp_length(frame.data,frame.size)!=(int)frame.size) return 0;
    c->now=now;c->epoch=epoch;
    if(c->phase==UA_WAIT_ACK) {
        if(frame.size!=28||memcmp(frame.data,"ACKF",4)) return fail_client(c,0);
        ua_reader r=ua_read((pc_span){frame.data+8,20});
        uint32_t version=ua_u32(&r),receive=ua_u32(&r),send=ua_u32(&r),message=ua_u32(&r),chunks=ua_u32(&r);
        if(version||receive<8192||send<8192||(message&&message<8192)||(chunks&&chunks<1)) return fail_client(c,0);
        if(message&&message<c->peer_message_limit) c->peer_message_limit=message;
        if(chunks&&chunks<c->peer_chunk_limit) c->peer_chunk_limit=chunks;
        return open_request(c,0);
    }
    ua_message m;if(!ua_secure_open(c->secure,frame,received_at,(int64_t)(epoch/1000),&m)) return fail_client(c,0);
    if(strcmp(m.type,"OPN")&&strcmp(m.type,"MSG")) return fail_client(c,0);
    pc_span body;int assembled=ua_assemble(&c->assembly,&m,now,&body);if(assembled<0) return fail_client(c,0);
    if(!assembled) return 1;
    ua_reader r=ua_read(body);ua_node service=ua_node_read(&r);(void)ua_u64(&r);uint32_t handle=ua_u32(&r),code=ua_u32(&r);ua_skip_diagnostic(&r,0);
    int table=count(&r,64);for(int i=0;i<table;i++) (void)ua_string(&r);(void)ua_extension_read(&r);
    int publish=m.request==c->publish_request&&c->publish_request;
    if(r.bad||service.kind||service.ns||handle!=m.request||(!publish&&m.request!=c->pending)||
       (!strcmp(m.type,"OPN")!=(c->pending_service==446&&!publish))) return fail_client(c,0);
    if(code&&(c->pending_service==527||c->pending_service==533)&&!publish) { c->browse.status=code;c->browse.pending=0;c->pending=c->pending_service=0;c->revision++;return 1; }
    if(code&&c->pending_service==673&&!publish&&service.number==397&&complete(&r)) {
        c->write.result=UA_WRITE_REJECTED;c->write.has_codes=1;c->write.at=epoch;for(unsigned i=0;i<c->write.count;i++) c->write.codes[i]=code;
        c->pending=c->pending_service=0;c->reread=1;c->revision++;return 1;
    }
    if(code) return fail_client(c,code);
    if(service.number==397) return fail_client(c,0);
    if(publish) return service.number==829?publish_response_read(c,&r,received_at):fail_client(c,0);
    unsigned pending=c->pending_service;c->pending=0;c->pending_service=0;
    if(pending==446) {
        if(service.number!=449) return fail_client(c,0);
        uint32_t version=ua_u32(&r),channel=ua_u32(&r),token=ua_u32(&r);(void)ua_u64(&r);uint32_t lifetime=ua_u32(&r);pc_span nonce=ua_string(&r);
        if(!complete(&r)||version||channel!=m.channel||!ua_secure_install(c->secure,channel,token,(pc_span){c->channel_nonce,32},nonce,lifetime,now)) return fail_client(c,0);
        c->renew_at=now+lifetime*3/4;if(c->renewing) { c->renewing=0;return 1; }return create_request(c);
    }
    if(pending==461) {
        if(service.number!=464) return fail_client(c,0);
        (void)ua_node_read(&r);ua_node auth=ua_node_read(&r);double timeout=ua_double(&r);pc_span nonce=ua_string(&r),cert=ua_string(&r);
        if(auth.text.size>sizeof(c->auth_bytes)||!isfinite(timeout)||timeout<1000||nonce.size>128||
           (c->cfg.security.policy!=UA_NONE&&(nonce.size<32||cert.size!=c->cfg.security.peer_certificate.size||
            !pc_equal(cert.data,c->cfg.security.peer_certificate.data,cert.size)))) return fail_client(c,0);
        c->auth=auth;c->session_timeout=timeout;if(auth.kind) { memcpy(c->auth_bytes,auth.text.data,auth.text.size);c->auth.text.data=c->auth_bytes; }
        if(nonce.size) memcpy(c->server_nonce,nonce.data,nonce.size);
        c->server_nonce_size=nonce.size;
        int endpoints=count(&r,16),found=0;for(int i=0;i<endpoints&&!r.bad;i++) found|=endpoint_description(c,&r);
        int softwares=count(&r,4);for(int i=0;i<softwares;i++) { (void)ua_string(&r);(void)ua_string(&r); }
        pc_span alg=ua_string(&r),sig=ua_string(&r);uint32_t max=ua_u32(&r);
        if(!complete(&r)||!found||(max&&max<8192)||!session_signature(c,alg,sig)) return fail_client(c,0);
        return activate_request(c);
    }
    if(pending==467) {
        if(service.number!=470) return fail_client(c,0);
        pc_span nonce=ua_string(&r);if(nonce.size>128||(c->cfg.security.policy!=UA_NONE&&(nonce.size<32||pc_equal(nonce.data,c->server_nonce,nonce.size)))) return fail_client(c,0);
        if(nonce.size) memcpy(c->server_nonce,nonce.data,nonce.size);
        c->server_nonce_size=nonce.size;int results=count(&r,16);for(int i=0;i<results;i++) if(ua_u32(&r)) r.bad=1;
        int diagnostics=count(&r,16);for(int i=0;i<diagnostics;i++) ua_skip_diagnostic(&r,0);if(!complete(&r)) return fail_client(c,0);
        return read_request(c,c->cfg.namespace_uri&&*c->cfg.namespace_uri);
    }
    if(pending==631) return service.number==634?read_response(c,&r,received_at):fail_client(c,0);
    if(pending==527||pending==533) return service.number==(pending==527?530u:536u)?browse_response_read(c,&r):fail_client(c,0);
    if(pending==787) {
        if(service.number!=790) return fail_client(c,0);
        c->subscription=ua_u32(&r);double interval=ua_double(&r);uint32_t lifetime=ua_u32(&r),keepalive=ua_u32(&r);
        if(!complete(&r)||!c->subscription||!isfinite(interval)||interval<1||interval>60000||!keepalive||lifetime/3<keepalive) return fail_client(c,0);
        double wait=interval*keepalive*2+c->cfg.timeout_ms;if(wait>600000) return fail_client(c,UINT32_C(0x800a0000));
        c->publish_timeout=(unsigned)fmax(10000,wait);
        c->missing_monitors=UINT32_MAX>>(32-c->cfg.point_count);
        return monitors_request(c);
    }
    if(pending==751) return service.number==754?monitors_response(c,&r):fail_client(c,0);
    if(pending==673) {
        if(service.number!=676) return fail_client(c,0);
        int n=count(&r,32);if(n!=(int)c->write.count) return fail_client(c,0);
        unsigned good=0,bad=0;
        for(int i=0;i<n;i++) {
            uint32_t code=ua_u32(&r);c->write.codes[i]=code;
            if(code&UINT32_C(0x80000000)) bad++;
            else if(!(code&UINT32_C(0x40000000))) good++;
        }
        int diagnostics=count(&r,32);for(int i=0;i<diagnostics;i++) ua_skip_diagnostic(&r,0);if(!complete(&r)) return fail_client(c,0);
        c->write.has_codes=1;
        if(bad==(unsigned)n) c->write.result=UA_WRITE_REJECTED;
        else if(good==(unsigned)n) c->write.result=UA_WRITE_ACKNOWLEDGED;
        else if(good&&bad) c->write.result=UA_WRITE_PARTIAL;
        else c->write.result=UA_WRITE_UNCERTAIN;
        c->write.at=epoch;c->reread=1;c->revision++;return 1;
    }
    return fail_client(c,0);
}
unsigned ua_client_node_index(const ua_client *c,unsigned point)
{
    for(unsigned i=0;i<point;i++)
        if(ua_node_equal(c->nodes[i],c->nodes[point])) return i;
    return point;
}
int ua_client_queue_write(ua_client *c,const unsigned *points,const double *values,size_t count_write,uint64_t id,uint64_t epoch)
{
    if(!c||c->phase!=UA_READY||!points||!values||!count_write||count_write>32||!id||c->write.result==UA_WRITE_QUEUED||c->write.result==UA_WRITE_PENDING) return 0;
    double raw[32];uint32_t targets=0;
    for(size_t i=0;i<count_write;i++) {
        if(points[i]>=c->cfg.point_count) return 0;
        const ua_client_point *p=c->cfg.points+points[i];
        if(!p->writable||!isfinite(values[i])) return 0;
        raw[i]=(values[i]-p->offset)/p->scale;
        if(p->type<10) { double rounded=nearbyint(raw[i]);if(fabs(raw[i]-rounded)<=8*2.2204460492503131e-16*fmax(1,fabs(raw[i]))) raw[i]=rounded; }
        if(!ua_number_valid(p->type,raw[i])) return 0;
        uint32_t bit=UINT32_C(1)<<ua_client_node_index(c,points[i]);
        if(targets&bit) return 0;
        targets|=bit;
    }
    c->write=(ua_write_status){.result=UA_WRITE_QUEUED,.id=id,.at=epoch,.count=(unsigned)count_write};
    memcpy(c->write_points,points,count_write*sizeof(*points));memcpy(c->write_values,raw,count_write*sizeof(*raw));c->revision++;return 1;
}
static int write_request(ua_client *c)
{
    uint32_t id=request_id(c);ua_writer w=request(c,673,1,id);ua_put32(&w,c->write.count);
    for(unsigned i=0;i<c->write.count;i++) {
        unsigned index=c->write_points[i];ua_node_write(&w,c->nodes[index]);ua_put32(&w,13);ua_cstring(&w,NULL);ua_put8(&w,1);ua_put8(&w,(uint8_t)c->cfg.points[index].type);ua_number(&w,c->cfg.points[index].type,c->write_values[i]);
    }
    if(!send_request(c,"MSG",673,id,&w)) return 0;
    c->write.result=UA_WRITE_PENDING;c->write.at=c->epoch;
    for(unsigned i=0;i<c->write.count;i++) for(size_t j=0;j<c->cfg.point_count;j++) if(ua_node_equal(c->nodes[c->write_points[i]],c->nodes[j])) { c->samples[j].status=UINT32_C(0x40920000);c->needs_readback|=UINT32_C(1)<<j; }
    c->revision++;return 1;
}
int ua_client_tick(ua_client *c,uint64_t now,uint64_t epoch)
{
    if(!c||c->phase==UA_CLIENT_FAILED||c->output_size) return 0;
    c->now=now;c->epoch=epoch;
    if((c->pending||c->phase==UA_WAIT_ACK)&&now>=c->deadline) return fail_client(c,UINT32_C(0x800a0000));
    if(c->publish_request&&now>=c->publish_deadline) return fail_client(c,UINT32_C(0x800a0000));
    if(c->assembly.chunks&&now-c->assembly.started>=5000) return fail_client(c,UINT32_C(0x800a0000));
    if(c->phase!=UA_READY) return 1;
    if(!c->pending&&now>=c->renew_at) return open_request(c,1);
    if(!c->pending&&c->write.result==UA_WRITE_QUEUED) return write_request(c);
    if(!c->pending&&c->browse.pending==1) return browse_request_send(c);
    if(!c->pending&&(c->reread||now>=c->session_refresh_at||(!c->cfg.subscribe&&now>=c->read_at))) return read_request(c,0);
    if(!c->pending&&c->missing_monitors&&now>=c->monitor_retry_at) return monitors_request(c);
    if(c->cfg.subscribe&&!c->publish_request) return publish_request_send(c);
    return 1;
}
