#include "proto_ua_secure.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef struct {
    uint32_t id;uint64_t until;uint8_t tx[80],rx[80];
    /* One immutable schedule per direction and token. All callers already
     * own this secure state exclusively; CBC uses per-message IV copies. */
    pc_aes tx_aes,rx_aes;int valid;
} token_keys;
struct ua_secure {
    ua_secure_config config;uint8_t certificate[UA_CERT_MAX],peer_certificate[UA_CERT_MAX];
    char application_uri[256],peer_uri[256],peer_dns[254];uint8_t peer_ip[16];
    pc_rsa_private *key;pc_rsa peer;uint8_t thumb[20],peer_thumb[20];
    uint32_t channel,tx_sequence,rx_sequence;int have_rx;
    token_keys current,previous;uint8_t last_client[32],last_server[32];
    uint8_t plain[UA_CHUNK_MAX];
};
const char *ua_policy_uri(enum ua_policy p) { return p==UA_BASIC256?UA_POLICY_BASIC:p==UA_AES256_PSS?UA_POLICY_PSS:p==UA_NONE?UA_POLICY_NONE:NULL; }
enum ua_security_mode ua_config_mode(const ua_secure_config *cfg)
{ return cfg&&cfg->mode?cfg->mode:UA_SECURITY_SIGN_ENCRYPT; }
static int reason(char *out,size_t n,const char *s) { if(out&&n) snprintf(out,n,"%s",s);return 0; }
static int certificate(const ua_secure *s,int own,int64_t now,pc_rsa *pub,char *error,size_t size)
{
    pc_span der=own?s->config.certificate:s->config.peer_certificate;
    pc_identity identity={.application_uri=own?s->application_uri:s->peer_uri,
        .eku=(own?s->config.server:!s->config.server)?PC_EKU_SERVER:PC_EKU_CLIENT};
    if(!own&&!s->config.server) {
        identity.dns=s->config.peer_dns;identity.ip=s->config.peer_ip;identity.ip_size=s->config.peer_ip_size;
    }
    pc_certificate c;
    if(!pc_certificate_parse(der,&c,error,size)||!c.has_key_usage||(c.key_usage&0xf0)!=0xf0||
       !c.has_eku||!(c.eku&identity.eku)) return reason(error,size,"UA certificate requires RSA signing/encryption usage and application EKU");
    return pc_certificate_chain(&der,1,&der,1,&identity,now,pub,error,size);
}
ua_secure *ua_secure_new(const ua_secure_config *cfg,int64_t now,char *error,size_t size)
{
    enum ua_security_mode mode=ua_config_mode(cfg);
    if(!cfg||mode<UA_SECURITY_NONE||mode>UA_SECURITY_SIGN_ENCRYPT||
       ((mode==UA_SECURITY_NONE)!=(cfg->policy==UA_NONE))) {
        reason(error,size,"Invalid UA security mode/policy combination");return NULL;
    }
    if(mode==UA_SECURITY_NONE) {
        if(!cfg->random||!cfg->application_uri||!*cfg->application_uri||strlen(cfg->application_uri)>255||
           (cfg->peer_uri&&strlen(cfg->peer_uri)>255)) { reason(error,size,"Invalid UA application URI or random source");return NULL; }
        ua_secure *s=calloc(1,sizeof(*s));if(!s) return NULL;s->config=*cfg;
        s->config.certificate=s->config.peer_certificate=(pc_span){NULL,0};s->config.private_key=NULL;
        strcpy(s->application_uri,cfg->application_uri);s->config.application_uri=s->application_uri;
        if(cfg->peer_uri) strcpy(s->peer_uri,cfg->peer_uri);
        s->config.peer_uri=s->peer_uri;return s;
    }
    if(!cfg||!ua_policy_uri(cfg->policy)||!cfg->random||!cfg->private_key||!cfg->certificate.data||
       !cfg->peer_certificate.data||cfg->certificate.size>UA_CERT_MAX||cfg->peer_certificate.size>UA_CERT_MAX||
       !cfg->application_uri||!*cfg->application_uri||strlen(cfg->application_uri)>255||!cfg->peer_uri||
       !*cfg->peer_uri||strlen(cfg->peer_uri)>255||(cfg->peer_dns&&strlen(cfg->peer_dns)>253)||
       (cfg->peer_ip_size&&(!cfg->peer_ip||(cfg->peer_ip_size!=4&&cfg->peer_ip_size!=16)))) {
        reason(error,size,"Invalid UA credentials or policy");return NULL;
    }
    ua_secure *s=calloc(1,sizeof(*s));if(!s) return NULL;s->config=*cfg;
    memcpy(s->certificate,cfg->certificate.data,cfg->certificate.size);memcpy(s->peer_certificate,cfg->peer_certificate.data,cfg->peer_certificate.size);
    s->config.certificate.data=s->certificate;s->config.peer_certificate.data=s->peer_certificate;
    strcpy(s->application_uri,cfg->application_uri);strcpy(s->peer_uri,cfg->peer_uri);
    s->config.application_uri=s->application_uri;s->config.peer_uri=s->peer_uri;
    if(cfg->peer_dns) { strcpy(s->peer_dns,cfg->peer_dns);s->config.peer_dns=s->peer_dns; }
    if(cfg->peer_ip_size) { memcpy(s->peer_ip,cfg->peer_ip,cfg->peer_ip_size);s->config.peer_ip=s->peer_ip; }
    pc_rsa own;const pc_rsa *pub=pc_rsa_private_public(cfg->private_key);
    if(!certificate(s,1,now,&own,error,size)||!certificate(s,0,now,&s->peer,error,size)||
       own.size!=pub->size||own.exponent!=pub->exponent||!pc_equal(own.modulus,pub->modulus,own.size)) {
        ua_secure_free(s);return NULL;
    }
    s->key=pc_rsa_private_clone(cfg->private_key);if(!s->key) { ua_secure_free(s);return NULL; }
    s->config.private_key=s->key;
    (void)pc_sha1_hash(s->certificate,cfg->certificate.size,s->thumb);
    (void)pc_sha1_hash(s->peer_certificate,cfg->peer_certificate.size,s->peer_thumb);return s;
}
void ua_secure_free(ua_secure *s) { if(s) { pc_rsa_private_free(s->key);pc_wipe(s,sizeof(*s));free(s); } }
uint32_t ua_secure_channel(const ua_secure *s) { return s?s->channel:0; }
uint32_t ua_secure_token(const ua_secure *s) { return s?s->current.id:0; }
static const token_keys *outgoing_keys(const ua_secure *s,uint64_t now)
{
    /* Part 4, 5.6.2.1: a server continues sending with the old token until it
     * expires or an authenticated message proves the peer has the new one. */
    return s->config.server&&s->previous.valid&&now<s->previous.until?&s->previous:&s->current;
}
int ua_secure_valid(const ua_secure *s,uint64_t now)
{ if(!s) return 0;const token_keys *keys=outgoing_keys(s,now);return keys->valid&&now<keys->until; }
int ua_secure_install(ua_secure *s,uint32_t channel,uint32_t id,pc_span client,pc_span server,uint32_t lifetime,uint64_t now)
{
    if(!s||!channel||!id||!lifetime||lifetime>3600000||now>UINT64_MAX-lifetime||
       (s->channel&&s->channel!=channel)||(s->current.valid&&id==s->current.id)) return 0;
    if(ua_config_mode(&s->config)==UA_SECURITY_NONE) {
        if(client.size>128||server.size>128||(!client.data&&client.size)||(!server.data&&server.size)) return 0;
        s->previous=s->current;s->current=(token_keys){.id=id,.until=now+lifetime,.valid=1};s->channel=channel;return 1;
    }
    if(client.size!=32||server.size!=32||!client.data||!server.data||pc_equal(client.data,server.data,32)||
       (s->current.valid&&(
        pc_equal(client.data,s->last_client,32)||pc_equal(server.data,s->last_server,32)))) return 0;
    uint8_t client_keys[80],server_keys[80];token_keys next={.id=id,.until=now+lifetime,.valid=1};
    int ok=pc_p_sha256(server,&client,1,client_keys,80)&&pc_p_sha256(client,&server,1,server_keys,80);
    if(ok) {
        memcpy(next.tx,s->config.server?server_keys:client_keys,80);memcpy(next.rx,s->config.server?client_keys:server_keys,80);
        ok=pc_aes_init(&next.tx_aes,next.tx+32,32)&&pc_aes_init(&next.rx_aes,next.rx+32,32);
    }
    if(!ok) {
        pc_wipe(&next,sizeof(next));pc_wipe(client_keys,sizeof(client_keys));pc_wipe(server_keys,sizeof(server_keys));return 0;
    }
    pc_wipe(&s->previous,sizeof(s->previous));s->previous=s->current;s->current=next;s->channel=channel;
    memcpy(s->last_client,client.data,32);memcpy(s->last_server,server.data,32);
    pc_wipe(&next,sizeof(next));pc_wipe(client_keys,sizeof(client_keys));pc_wipe(server_keys,sizeof(server_keys));return 1;
}
static size_t security_header(const ua_secure *s,int asymmetric)
{ return asymmetric?4+strlen(ua_policy_uri(s->config.policy))+4+s->config.certificate.size+4+(s->config.policy==UA_NONE?0:20):4; }
size_t ua_secure_body_limit(const ua_secure *s,const char *type,size_t chunk)
{
    if(!s||!type||chunk<8192||chunk>UA_CHUNK_MAX) return 0;
    int asym=!strcmp(type,"OPN");size_t head=12+security_header(s,asym);
    if(s->config.policy==UA_NONE) return chunk>head+8?chunk-head-8:0;
    if(!asym&&ua_config_mode(&s->config)==UA_SECURITY_SIGN) return chunk>head+40?chunk-head-40:0;
    size_t sig=asym?pc_rsa_private_public(s->key)->size:32;
    size_t cb=asym?s->peer.size:16,pb=asym?cb-(s->config.policy==UA_AES256_PSS?66:42):16,extra=asym&&cb>256;
    /* Reserve one byte beyond the size field so the specified full-block
     * padding at an aligned boundary still fits in the advertised chunk. */
    if(chunk<head||((chunk-head)/cb)*pb<=sig+8+2+extra) return 0;
    return ((chunk-head)/cb)*pb-sig-8-2-extra;
}
static uint32_t next_sequence(uint32_t n) { return n==UINT32_MAX?1:n+1; }
size_t ua_secure_seal(ua_secure *s,const char *type,char final,uint32_t request,pc_span body,uint8_t *out,size_t cap,uint64_t now)
{
    if(!s||!type||!out||!request||(!body.data&&body.size)||
       (strcmp(type,"OPN")&&strcmp(type,"MSG")&&strcmp(type,"CLO"))||
       (final!='F'&&(strcmp(type,"MSG")||(final!='C'&&final!='A')))) return 0;
    int asym=!strcmp(type,"OPN");const token_keys *keys=outgoing_keys(s,now);
    if(!asym&&(!keys->valid||now>=keys->until)) return 0;
    size_t limit=ua_secure_body_limit(s,type,UA_CHUNK_MAX);if(body.size>limit) return 0;
    uint8_t plain[UA_CHUNK_MAX],cipher[UA_CHUNK_MAX];ua_writer w=ua_write(plain,sizeof(plain));
    ua_bytes(&w,type,3);ua_put8(&w,(uint8_t)final);ua_put32(&w,0);ua_put32(&w,s->channel);
    if(asym) { ua_cstring(&w,ua_policy_uri(s->config.policy));ua_put_string(&w,s->config.certificate);ua_put_string(&w,s->config.policy==UA_NONE?(pc_span){NULL,0}:(pc_span){s->peer_thumb,20}); }
    else ua_put32(&w,keys->id);
    size_t head=w.at;uint32_t seq=next_sequence(s->tx_sequence);ua_put32(&w,seq);ua_put32(&w,request);ua_bytes(&w,body.data,body.size);
    if(s->config.policy==UA_NONE||(!asym&&ua_config_mode(&s->config)==UA_SECURITY_SIGN)) {
        size_t sig=s->config.policy==UA_NONE?0:32,total=w.at+sig;
        if(w.bad||total>cap||total>UA_CHUNK_MAX) { pc_wipe(plain,sizeof(plain));return 0; }
        ua_writer length=ua_write(plain+4,4);ua_put32(&length,(uint32_t)total);
        pc_span signed_bytes={plain,w.at};int ok=!sig||pc_hmac_sha256((pc_span){keys->tx,32},&signed_bytes,1,plain+w.at);
        if(ok) { memcpy(out,plain,total);s->tx_sequence=seq; }
        pc_wipe(plain,sizeof(plain));return ok?total:0;
    }
    size_t sig=asym?pc_rsa_private_public(s->key)->size:32,cb=asym?s->peer.size:16;
    size_t pb=asym?cb-(s->config.policy==UA_AES256_PSS?66:42):16,extra=asym&&cb>256;
    size_t pad=pb-((w.at-head+sig+1+extra)%pb);
    for(size_t i=0;i<=pad;i++) ua_put8(&w,(uint8_t)pad);
    if(extra) ua_put8(&w,(uint8_t)(pad>>8));
    size_t plain_end=w.at,encrypted=(plain_end-head+sig)/pb*cb,total=head+encrypted;
    if(w.bad||total>cap||total>UA_CHUNK_MAX) { pc_wipe(plain,sizeof(plain));return 0; }
    ua_writer length=ua_write(plain+4,4);ua_put32(&length,(uint32_t)total);uint8_t digest[32];int ok=1;
    if(asym) {
        ok=pc_sha256_hash(plain,plain_end,digest)&&(s->config.policy==UA_AES256_PSS?
            pc_rsa_pss_sign(s->key,digest,s->config.random,s->config.random_owner,plain+plain_end,sizeof(plain)-plain_end):
            pc_rsa_sha256_sign(s->key,digest,s->config.random,s->config.random_owner,plain+plain_end,sizeof(plain)-plain_end));
        for(size_t at=0;ok&&at<plain_end-head+sig;at+=pb)
            ok=pc_rsa_oaep_seal(&s->peer,s->config.policy==UA_AES256_PSS,(pc_span){plain+head+at,pb},s->config.random,s->config.random_owner,cipher+at/pb*cb,sizeof(cipher)-at/pb*cb);
    } else {
        pc_span data={plain,plain_end};
        ok=pc_hmac_sha256((pc_span){keys->tx,32},&data,1,plain+plain_end)&&
            pc_aes_cbc(&keys->tx_aes,keys->tx+64,plain+head,cipher,encrypted,1);
    }
    if(ok) { memcpy(out,plain,head);memcpy(out+head,cipher,encrypted);s->tx_sequence=seq; }
    pc_wipe(digest,sizeof(digest));pc_wipe(plain,sizeof(plain));pc_wipe(cipher,sizeof(cipher));return ok?total:0;
}
int ua_tcp_length(const uint8_t *p,size_t n)
{
    if(!p&&n) return -1;
    if(n<8) return 0;
    if(memcmp(p,"HEL",3)&&memcmp(p,"ACK",3)&&memcmp(p,"ERR",3)&&memcmp(p,"OPN",3)&&memcmp(p,"MSG",3)&&memcmp(p,"CLO",3)) return -1;
    if(p[3]!='F'&&(memcmp(p,"MSG",3)||(p[3]!='C'&&p[3]!='A'))) return -1;
    ua_reader r=ua_read((pc_span){p+4,4});uint32_t total=ua_u32(&r);if(total<8||total>UA_CHUNK_MAX) return -1;return (int)total;
}
int ua_secure_open(ua_secure *s,pc_span frame,uint64_t now,int64_t epoch,ua_message *out)
{
    if(!s||!out||frame.size<12||ua_tcp_length(frame.data,frame.size)!=(int)frame.size||
       (memcmp(frame.data,"OPN",3)&&memcmp(frame.data,"MSG",3)&&memcmp(frame.data,"CLO",3))) return 0;
    int asym=!memcmp(frame.data,"OPN",3);ua_reader r=ua_read(frame);pc_span type=ua_take(&r,3);char final=(char)ua_u8(&r);(void)ua_u32(&r);uint32_t channel=ua_u32(&r),id=0;
    token_keys *keys=NULL;
    if(asym) {
        pc_span policy=ua_string(&r),cert=ua_string(&r),thumb=ua_string(&r);
        if(r.bad||!ua_text_is(policy,ua_policy_uri(s->config.policy))) return 0;
        if(s->config.policy==UA_NONE) { if(cert.size||thumb.size) return 0; }
        else if(cert.size!=s->config.peer_certificate.size||!pc_equal(cert.data,s->peer_certificate,cert.size)||
           thumb.size!=20||!pc_equal(thumb.data,s->thumb,20)||!certificate(s,0,epoch,NULL,NULL,0)) return 0;
        if(s->channel?channel!=s->channel:(s->config.server?channel!=0:channel==0)) return 0;
    } else {
        if(!s->channel||channel!=s->channel) return 0;
        id=ua_u32(&r);
        if(s->current.valid&&id==s->current.id&&now<s->current.until) keys=&s->current;
        else if(s->previous.valid&&id==s->previous.id&&now<s->previous.until) keys=&s->previous;
        if(!keys) return 0;
    }
    size_t head=r.at;
    if(s->config.policy==UA_NONE||(!asym&&ua_config_mode(&s->config)==UA_SECURITY_SIGN)) {
        size_t sig=s->config.policy==UA_NONE?0:32;
        if(r.bad||frame.size<head+8+sig) return 0;
        size_t signed_end=frame.size-sig;
        if(sig) {
            uint8_t digest[32];pc_span signed_bytes={frame.data,signed_end};
            int ok=pc_hmac_sha256((pc_span){keys->rx,32},&signed_bytes,1,digest)&&pc_equal(digest,frame.data+signed_end,32);
            pc_wipe(digest,sizeof(digest));if(!ok) return 0;
        }
        ua_reader sequence=ua_read((pc_span){frame.data+head,8});uint32_t seq=ua_u32(&sequence),request=ua_u32(&sequence);
        if(!request||!seq||(s->have_rx&&seq!=next_sequence(s->rx_sequence)&&!(s->rx_sequence>UINT32_C(4294966271)&&seq<1024))) return 0;
        s->rx_sequence=seq;s->have_rx=1;if(keys==&s->current) pc_wipe(&s->previous,sizeof(s->previous));
        memcpy(s->plain,frame.data,frame.size);memset(out,0,sizeof(*out));memcpy(out->type,type.data,3);
        out->final=final;out->channel=channel;out->token=id;out->sequence=seq;out->request=request;
        out->body=(pc_span){s->plain+head+8,signed_end-head-8};return 1;
    }
    size_t cb=asym?pc_rsa_private_public(s->key)->size:16,sig=asym?s->peer.size:32;
    if(r.bad||frame.size<=head||(frame.size-head)%cb) return 0;
    memcpy(s->plain,frame.data,head);size_t end=head;int ok=1;
    if(asym) {
        size_t expected=cb-(s->config.policy==UA_AES256_PSS?66:42);
        for(size_t at=head;ok&&at<frame.size;at+=cb) {
            size_t n=0;ok=pc_rsa_oaep_open(s->key,s->config.policy==UA_AES256_PSS,(pc_span){frame.data+at,cb},s->config.random,s->config.random_owner,s->plain+end,sizeof(s->plain)-end,&n)&&n==expected;end+=n;
        }
    } else {
        ok=pc_aes_cbc(&keys->rx_aes,keys->rx+64,frame.data+head,s->plain+head,frame.size-head,0);
        end=frame.size;
    }
    if(!ok||end<head+8+sig+1) return 0;
    size_t signed_end=end-sig;uint8_t digest[32];
    if(asym) ok=pc_sha256_hash(s->plain,signed_end,digest)&&(s->config.policy==UA_AES256_PSS?
        pc_rsa_pss_verify(&s->peer,digest,(pc_span){s->plain+signed_end,sig}):pc_rsa_sha256_verify(&s->peer,digest,(pc_span){s->plain+signed_end,sig}));
    else { pc_span data={s->plain,signed_end};ok=pc_hmac_sha256((pc_span){keys->rx,32},&data,1,digest)&&pc_equal(digest,s->plain+signed_end,32); }
    pc_wipe(digest,sizeof(digest));if(!ok) return 0;
    size_t extra=asym&&cb>256;if(signed_end<head+8+1+extra) return 0;
    size_t pad=s->plain[signed_end-1-extra]+(extra?(size_t)s->plain[signed_end-1]*256:0),padding=pad+1+extra;
    if(padding>signed_end-head-8) return 0;
    unsigned bad=0;for(size_t i=signed_end-padding;i<signed_end-extra;i++) bad|=s->plain[i]^(uint8_t)pad;
    if(bad) return 0;
    ua_reader sequence=ua_read((pc_span){s->plain+head,8});uint32_t seq=ua_u32(&sequence),request=ua_u32(&sequence);
    if(!request||!seq||(s->have_rx&&seq!=next_sequence(s->rx_sequence)&&
       !(s->rx_sequence>UINT32_C(4294966271)&&seq<1024))) return 0;
    s->rx_sequence=seq;s->have_rx=1;if(keys==&s->current) pc_wipe(&s->previous,sizeof(s->previous));
    memset(out,0,sizeof(*out));memcpy(out->type,type.data,3);out->final=final;out->channel=channel;out->token=id;out->sequence=seq;out->request=request;
    out->body=(pc_span){s->plain+head+8,signed_end-padding-head-8};return 1;
}
int ua_assemble(ua_assembly *a,const ua_message *m,uint64_t now,pc_span *out)
{
    if(!a||!m||!out||(!m->body.data&&m->body.size)) return -1;
    if(a->chunks&&(a->request!=m->request||strcmp(a->type,m->type)||now-a->started>=5000)) return -1;
    if(m->final=='A') { ua_reader r=ua_read(m->body);(void)ua_u32(&r);(void)ua_string(&r);if(r.bad||r.at!=r.n) return -1;pc_wipe(a,sizeof(*a));return -2; }
    if((m->final!='F'&&m->final!='C')||(m->final=='C'&&strcmp(m->type,"MSG"))||!m->body.size||
       a->chunks>=16||m->body.size>sizeof(a->bytes)-a->used) return -1;
    if(!a->chunks) { a->started=now;a->request=m->request;memcpy(a->type,m->type,4); }
    memcpy(a->bytes+a->used,m->body.data,m->body.size);a->used+=m->body.size;a->chunks++;
    if(m->final=='C') return 0;
    *out=(pc_span){a->bytes,a->used};a->chunks=0;a->used=0;return 1;
}
