#include "proto_tls.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define TLS_RECORD 16384u
#define TLS_RX_LIMIT (TLS_RECORD+2048u)
#define TLS_TX_LIMIT 32768u
#define TLS_HANDSHAKE_LIMIT 32768u
#define TLS_RECORD_LIMIT UINT64_C(16777216)

typedef struct { const uint8_t *data; size_t size; } cursor;
typedef struct { uint8_t *data; size_t size,capacity; int failed; } builder;
struct pc_tls_job {
    unsigned kind;
    pc_rsa_private *private_key;
    uint8_t scalar[32];
    int64_t not_before,not_after;
    pc_span chain[PC_CHAIN_MAX],trust[PC_TRUST_MAX];
    size_t chain_count,trust_count,cert_size,trust_size;
    uint8_t *cert_bytes,*trust_bytes;
    uint8_t parameters[69],signature[PC_RSA_BYTES],client_random[32],server_random[32];
    size_t signature_size;
    uint8_t public_point[65],premaster[32],ip[16];
    char name[254],error[160];
    size_t ip_size;
    pc_wall_time_fn wall_time;
    void *time_owner;
    pc_random_fn random;
    void *random_owner;
    int ready,executed,success;
};
struct pc_tls {
    pc_tls_config config;
    pc_tls_server_config server;
    int is_server;
    uint8_t scalar[32];
    char name[254],error[160];
    enum pc_tls_state state;
    uint8_t client_random[32],server_random[32],master[48],client_iv[4],server_iv[4];
    uint8_t record_header[5];
    size_t header_used,record_used,record_want;
    uint8_t *record,*tx,*handshake;
    size_t record_capacity,tx_capacity,tx_size,tx_offset,handshake_capacity,handshake_size;
    pc_aes client_key,server_key;
    uint64_t tx_sequence,rx_sequence;
    pc_sha256 transcript;
    pc_tls_job *job;
    pc_tls_job *external_job;
    int tx_cipher,rx_cipher,extensions_ok,fatal_output;
};
static int output_record(pc_tls *tls,uint8_t type,pc_span body);
static int bad(pc_tls *tls, const char *message)
{
    if(tls->state==PC_TLS_FAILED) return -1;
    (void)snprintf(tls->error,sizeof(tls->error),"%s",message);tls->state=PC_TLS_FAILED;
    /* No pending handshake/application bytes are released after a failure. */
    if (tls->tx) pc_wipe(tls->tx,tls->tx_size);
    tls->tx_size=tls->tx_offset=0;
    if(tls->is_server&&strcmp(message,"TLS peer sent an alert")&&tls->tx_sequence<TLS_RECORD_LIMIT) {
        uint8_t alert[2]={2,40};
        if(strstr(message,"record authentication")) alert[1]=20;
        else if(strstr(message,"Finished authentication")) alert[1]=51;
        else if(strstr(message,"unexpected")) alert[1]=10;
        else if(strstr(message,"length")||strstr(message,"structure")||strstr(message,"invalid")) alert[1]=50;
        tls->fatal_output=output_record(tls,21,(pc_span){alert,2})==1;
    }
    pc_wipe(tls->master,sizeof(tls->master));pc_wipe(tls->scalar,sizeof(tls->scalar));
    pc_wipe(&tls->client_key,sizeof(tls->client_key));pc_wipe(&tls->server_key,sizeof(tls->server_key));return -1;
}
static int reserve(uint8_t **bytes, size_t *capacity, size_t required, size_t limit)
{
    if (required>limit) return 0;
    if (required<=*capacity) return 1;
    size_t n=*capacity?*capacity:512;
    while (n<required) { if (n>limit/2) { n=limit; break; } n*=2; }
    uint8_t *p=realloc(*bytes,n); if (!p) return 0;
    *bytes=p; *capacity=n; return 1;
}
static int bytes(cursor *c, size_t n, pc_span *span)
{
    if (n>c->size) return 0;
    *span=(pc_span){c->data,n}; c->data+=n; c->size-=n; return 1;
}
static int u8(cursor *c, unsigned *value)
{
    if (!c->size) return 0;
    *value=*c->data++; c->size--; return 1;
}
static int u16(cursor *c, unsigned *value)
{
    if (c->size<2) return 0;
    *value=(unsigned)c->data[0]<<8|c->data[1]; c->data+=2; c->size-=2; return 1;
}
static int u24(cursor *c, unsigned *value)
{
    if (c->size<3) return 0;
    *value=(unsigned)c->data[0]<<16|(unsigned)c->data[1]<<8|c->data[2]; c->data+=3; c->size-=3; return 1;
}
static void append(builder *b, const void *data, size_t size)
{
    if (b->failed || size>b->capacity-b->size) { b->failed=1; return; }
    if (size) memcpy(b->data+b->size,data,size);
    b->size+=size;
}
static void put8(builder *b, unsigned n) { uint8_t v=(uint8_t)n; append(b,&v,1); }
static void put16(builder *b, unsigned n) { uint8_t v[2]={(uint8_t)(n>>8),(uint8_t)n}; append(b,v,2); }
static void sequence(uint8_t out[8], uint64_t value)
{
    for (unsigned i=0; i<8; i++) out[7-i]=(uint8_t)(value>>(8*i));
}
static int tx_room(pc_tls *tls, size_t size)
{
    size_t pending=tls->tx_size-tls->tx_offset;
    if (size>TLS_TX_LIMIT-pending) return 0;
    if (tls->tx_offset) {
        memmove(tls->tx,tls->tx+tls->tx_offset,pending); tls->tx_size=pending; tls->tx_offset=0;
    }
    return reserve(&tls->tx,&tls->tx_capacity,pending+size,TLS_TX_LIMIT);
}
static int output_record(pc_tls *tls, uint8_t type, pc_span body)
{
    size_t wire_size=body.size+(tls->tx_cipher?24:0);
    if (body.size>TLS_RECORD || !tx_room(tls,5+wire_size)) return 0;
    if (tls->tx_cipher && tls->tx_sequence>=TLS_RECORD_LIMIT) return bad(tls,"TLS key record limit reached");
    uint8_t *out=tls->tx+tls->tx_size; out[0]=type; out[1]=3; out[2]=3;
    out[3]=(uint8_t)(wire_size>>8); out[4]=(uint8_t)wire_size;
    if (tls->tx_cipher) {
        uint8_t nonce[12],aad[13]; sequence(out+5,tls->tx_sequence);
        memcpy(nonce,tls->is_server?tls->server_iv:tls->client_iv,4); memcpy(nonce+4,out+5,8); sequence(aad,tls->tx_sequence);
        aad[8]=type; aad[9]=3; aad[10]=3; aad[11]=(uint8_t)(body.size>>8); aad[12]=(uint8_t)body.size;
        if (!pc_gcm_seal(tls->is_server?&tls->server_key:&tls->client_key,nonce,(pc_span){aad,13},body.data,out+13,body.size,out+13+body.size))
            return bad(tls,"TLS record encryption failed");
        tls->tx_sequence++;
    } else if (body.size) memcpy(out+5,body.data,body.size);
    tls->tx_size+=5+wire_size; return 1;
}
static int output_handshake(pc_tls *tls, uint8_t type, pc_span body)
{
    if (body.size>TLS_HANDSHAKE_LIMIT-4) return bad(tls,"TLS local handshake limit");
    size_t size=body.size+4,records=(size+TLS_RECORD-1)/TLS_RECORD;
    if (!tx_room(tls,size+records*(tls->tx_cipher?29u:5u))) return 0;
    uint8_t *buffer=malloc(size); if(!buffer) return bad(tls,"TLS handshake output allocation failed");
    buffer[0]=type; buffer[1]=(uint8_t)(body.size>>16); buffer[2]=(uint8_t)(body.size>>8); buffer[3]=(uint8_t)body.size;
    if (body.size) memcpy(buffer+4,body.data,body.size);
    int result=1;
    for(size_t offset=0;offset<size&&result==1;) {
        size_t n=size-offset;if(n>TLS_RECORD) n=TLS_RECORD;
        result=output_record(tls,22,(pc_span){buffer+offset,n});offset+=n;
    }
    if (result==1) (void)pc_sha256_update(&tls->transcript,buffer,size);
    pc_wipe(buffer,size);free(buffer);return result;
}
static int ipv4(const char *name, uint8_t out[4])
{
    const char *p=name;
    for (unsigned i=0; i<4; i++) {
        unsigned value=0,digits=0;
        while (*p>='0'&&*p<='9') {
            if (++digits>3) return 0;
            value=value*10+(unsigned)(*p++-'0');
        }
        if (!digits||value>255||(*p!=(i==3?'\0':'.'))) return 0;
        out[i]=(uint8_t)value; if (i<3) p++;
    }
    return 1;
}
static size_t ip_address(const char *name, uint8_t out[16])
{
    if (ipv4(name,out)) return 4;
    if (!strchr(name,':')) return 0;
    uint16_t groups[8]={0}; unsigned count=0; int gap=-1; const char *p=name;
    if (*p==':') { if (p[1]!=':') return 0; gap=0; p+=2; }
    while (*p) {
        if (count==8) return 0;
        const char *start=p; unsigned value=0,digits=0;
        while (*p && *p!=':' && *p!='.') {
            unsigned char ch=(unsigned char)*p; unsigned n;
            if (ch>='0'&&ch<='9') n=ch-'0';
            else if (ch>='a'&&ch<='f') n=ch-'a'+10;
            else if (ch>='A'&&ch<='F') n=ch-'A'+10;
            else return 0;
            if (++digits>4) return 0;
            value=(value<<4)|n; p++;
        }
        if (*p=='.') {
            uint8_t tail[4]; if (count>6||!ipv4(start,tail)) return 0;
            groups[count++]=(uint16_t)((unsigned)tail[0]<<8|tail[1]);
            groups[count++]=(uint16_t)((unsigned)tail[2]<<8|tail[3]); p+=strlen(p); break;
        }
        if (!digits) return 0;
        groups[count++]=(uint16_t)value;
        if (*p==':') {
            p++; if (*p==':') { if (gap>=0) return 0; gap=(int)count; p++; }
            else if (!*p) return 0;
        }
    }
    if (gap<0) { if (count!=8) return 0; }
    else {
        if (count>=8) return 0;
        unsigned missing=8-count;
        for (unsigned i=count; i>(unsigned)gap; i--) groups[i+missing-1]=groups[i-1];
        for (unsigned i=(unsigned)gap; i<(unsigned)gap+missing; i++) groups[i]=0;
    }
    for (unsigned i=0; i<8; i++) { out[2*i]=(uint8_t)(groups[i]>>8); out[2*i+1]=(uint8_t)groups[i]; }
    return 16;
}
static int name_valid(const char *name)
{
    size_t n=name?strlen(name):0; if (!n || n>253) return 0;
    uint8_t ip[16];
    if (ip_address(name,ip)) return 1;
    if (strchr(name,':')) return 0;
    size_t label=0;
    for (size_t i=0; i<n; i++) {
        unsigned char c=(unsigned char)name[i];
        if (c=='.') { if (!label||name[i-1]=='-') return 0; label=0; continue; }
        if (!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-')||(!label&&c=='-')) return 0;
        if (++label>63) return 0;
    }
    return label && name[n-1]!='-';
}
pc_tls *pc_tls_new(const pc_tls_config *config)
{
    if (!config||!name_valid(config->server_name)||!config->random||!config->wall_time||
        !config->trust_count||config->trust_count>PC_TRUST_MAX)
        return NULL;
    for (size_t i=0; i<config->trust_count; i++)
        if (!config->trust[i].data||!config->trust[i].size||config->trust[i].size>PC_CERT_MAX) return NULL;
    pc_tls *tls=calloc(1,sizeof(*tls)); if (!tls) return NULL;
    tls->config=*config; strcpy(tls->name,config->server_name); tls->config.server_name=tls->name;
    pc_sha256_init(&tls->transcript); return tls;
}
pc_tls *pc_tls_server_new(const pc_tls_server_config *config)
{
    if(!config||!config->random||!config->wall_time||!config->key||
       !config->chain_count||config->chain_count>PC_CHAIN_MAX) return NULL;
    const pc_rsa *key=pc_rsa_private_public(config->key);pc_certificate leaf,cert;
    char error[160];size_t total=0;
    for(size_t i=0;i<config->chain_count;i++) {
        pc_span der=config->chain[i];
        if(!der.data||!der.size||der.size>PC_CERT_MAX||total+der.size>24576||
           !pc_certificate_parse(der,&cert,error,sizeof(error))) return NULL;
        if(!i) leaf=cert;
        total+=der.size;
    }
    int64_t now=config->wall_time(config->time_owner);
    if(leaf.ca||now<=0||now<leaf.not_before||now>leaf.not_after||
       (leaf.has_key_usage&&!(leaf.key_usage&0x80))||(leaf.has_eku&&!(leaf.eku&PC_EKU_SERVER))||
       key->size!=leaf.key.size||key->exponent!=leaf.key.exponent||!pc_equal(key->modulus,leaf.key.modulus,key->size)) return NULL;
    pc_tls *tls=calloc(1,sizeof(*tls));if(!tls) return NULL;
    tls->is_server=1;tls->server=*config;
    tls->config.random=config->random;tls->config.random_owner=config->random_owner;
    tls->config.wall_time=config->wall_time;tls->config.time_owner=config->time_owner;
    tls->config.plaintext=config->plaintext;tls->config.plaintext_owner=config->plaintext_owner;
    pc_sha256_init(&tls->transcript);return tls;
}
void pc_tls_free_job(pc_tls_job *job)
{
    if (!job) return;
    if (job->cert_bytes) { pc_wipe(job->cert_bytes,job->cert_size); free(job->cert_bytes); }
    if (job->trust_bytes) { pc_wipe(job->trust_bytes,job->trust_size); free(job->trust_bytes); }
    pc_rsa_private_free(job->private_key);
    pc_wipe(job,sizeof(*job)); free(job);
}
void pc_tls_free(pc_tls *tls)
{
    if (!tls) return;
    pc_tls_free_job(tls->job);
    if (tls->record) { pc_wipe(tls->record,tls->record_capacity); free(tls->record); }
    if (tls->tx) { pc_wipe(tls->tx,tls->tx_capacity); free(tls->tx); }
    if (tls->handshake) { pc_wipe(tls->handshake,tls->handshake_capacity); free(tls->handshake); }
    pc_wipe(tls,sizeof(*tls)); free(tls);
}
int pc_tls_start(pc_tls *tls)
{
    if (!tls||tls->state!=PC_TLS_INITIAL) return -1;
    if(tls->is_server) { tls->state=PC_TLS_CLIENT_HELLO;return 1; }
    if (!tls->config.random(tls->config.random_owner,tls->client_random,32)) return bad(tls,"TLS entropy unavailable");
    uint8_t hello[512],extensions[384],ip[16]; builder b={hello,0,sizeof(hello),0},e={extensions,0,sizeof(extensions),0};
    put16(&b,0x0303); append(&b,tls->client_random,32); put8(&b,0);
    put16(&b,2); put16(&b,0xc02f); put8(&b,1); put8(&b,0);
    if (!ip_address(tls->name,ip)) {
        size_t n=strlen(tls->name); put16(&e,0); put16(&e,(unsigned)n+5);
        put16(&e,(unsigned)n+3); put8(&e,0); put16(&e,(unsigned)n); append(&e,tls->name,n);
    }
    put16(&e,0x000a); put16(&e,4); put16(&e,2); put16(&e,23); /* secp256r1 */
    put16(&e,0x000b); put16(&e,2); put8(&e,1); put8(&e,0); /* uncompressed */
    put16(&e,0x000d); put16(&e,4); put16(&e,2); put16(&e,0x0401); /* sha256/rsa */
    put16(&e,0x0017); put16(&e,0); /* extended_master_secret */
    put16(&e,0xff01); put16(&e,1); put8(&e,0); /* secure renegotiation indication */
    put16(&b,(unsigned)e.size); append(&b,e.data,e.size);
    if (b.failed||e.failed||output_handshake(tls,1,(pc_span){b.data,b.size})!=1) return bad(tls,"TLS ClientHello output failed");
    tls->state=PC_TLS_SERVER_HELLO; return 1;
}
static int server_hello(pc_tls *tls, pc_span message)
{
    cursor c={message.data,message.size}; unsigned version,length,suite,compression,total;
    pc_span random,session,extensions;
    if (!u16(&c,&version)||version!=0x0303||!bytes(&c,32,&random)||!u8(&c,&length)||length>32||
        !bytes(&c,length,&session)||!u16(&c,&suite)||suite!=0xc02f||!u8(&c,&compression)||compression||
        !u16(&c,&total)||!bytes(&c,total,&extensions)||c.size)
        return bad(tls,"TLS ServerHello version, suite or structure invalid");
    memcpy(tls->server_random,random.data,32); c=(cursor){extensions.data,extensions.size};
    int ems=0,renegotiation=0; unsigned seen[16],count=0;
    while (c.size) {
        unsigned type,n; pc_span content;
        if (count==16||!u16(&c,&type)||!u16(&c,&n)||!bytes(&c,n,&content)) return bad(tls,"TLS ServerHello extension invalid");
        for (unsigned i=0; i<count; i++) if (seen[i]==type) return bad(tls,"TLS duplicate ServerHello extension");
        seen[count++]=type;
        if (type==0x0017 && !n) ems=1;
        else if (type==0xff01 && n==1 && !content.data[0]) renegotiation=1;
        else if (type==0 && !n) { /* SNI acknowledgement */ }
        else if (type==0x000b) {
            if (!n||content.data[0]!=n-1||!memchr(content.data+1,0,n-1)) return bad(tls,"TLS point format invalid");
        } else return bad(tls,"TLS unexpected or unsupported server extension");
    }
    if (!ems || !renegotiation) return bad(tls,"TLS requires extended master secret and secure renegotiation indication");
    tls->extensions_ok=1; tls->state=PC_TLS_CERTIFICATE; return 1;
}
static int certificates(pc_tls *tls, pc_span message)
{
    cursor c={message.data,message.size}; unsigned total,n; pc_span body;
    if (!u24(&c,&total)||!total||total!=c.size||total>TLS_HANDSHAKE_LIMIT-4) return bad(tls,"TLS certificate list length invalid");
    pc_tls_job *job=calloc(1,sizeof(*job)); if (!job) return bad(tls,"TLS certificate job allocation failed");
    job->cert_bytes=malloc(total); job->cert_size=total;
    if (!job->cert_bytes) { pc_tls_free_job(job); return bad(tls,"TLS certificate allocation failed"); }
    memcpy(job->cert_bytes,c.data,total); c=(cursor){job->cert_bytes,total};
    while (c.size) {
        if (job->chain_count==PC_CHAIN_MAX||!u24(&c,&n)||!n||n>PC_CERT_MAX||!bytes(&c,n,&body)) {
            pc_tls_free_job(job); return bad(tls,"TLS certificate list exceeds limits or is invalid");
        }
        job->chain[job->chain_count++]=body;
    }
    job->trust_count=tls->config.trust_count;
    for (size_t i=0; i<job->trust_count; i++) job->trust_size+=tls->config.trust[i].size;
    job->trust_bytes=malloc(job->trust_size);
    if (!job->trust_bytes) { pc_tls_free_job(job); return bad(tls,"TLS trust allocation failed"); }
    size_t offset=0;
    for (size_t i=0; i<job->trust_count; i++) {
        pc_span source=tls->config.trust[i]; memcpy(job->trust_bytes+offset,source.data,source.size);
        job->trust[i]=(pc_span){job->trust_bytes+offset,source.size}; offset+=source.size;
    }
    memcpy(job->client_random,tls->client_random,32); memcpy(job->server_random,tls->server_random,32);
    strcpy(job->name,tls->name); job->wall_time=tls->config.wall_time; job->time_owner=tls->config.time_owner;
    job->random=tls->config.random;
    job->random_owner=tls->config.random_owner;
    job->ip_size=ip_address(job->name,job->ip);
    tls->job=job; tls->state=PC_TLS_KEY_EXCHANGE; return 1;
}
static int server_key(pc_tls *tls, pc_span message)
{
    cursor c={message.data,message.size}; unsigned curve_type,curve_id,point_size,algorithm,n;
    pc_span point,sig;
    if (!u8(&c,&curve_type)||curve_type!=3||!u16(&c,&curve_id)||curve_id!=23||
        !u8(&c,&point_size)||point_size!=65||!bytes(&c,point_size,&point)||point.data[0]!=4||
        !u16(&c,&algorithm)||algorithm!=0x0401||!u16(&c,&n)||n>PC_RSA_BYTES||n<256||
        !bytes(&c,n,&sig)||c.size) return bad(tls,"TLS ServerKeyExchange parameters unsupported or invalid");
    memcpy(tls->job->parameters,message.data,69); memcpy(tls->job->signature,sig.data,n);
    tls->job->signature_size=n; tls->state=PC_TLS_HELLO_DONE; return 1;
}
static int finished(pc_tls *tls, pc_span message)
{
    uint8_t digest[32],verify[12]; pc_sha256 copy=tls->transcript;
    if (message.size!=12) return bad(tls,"TLS Finished length invalid");
    (void)pc_sha256_final(&copy,digest);
    pc_span seed[2]={{(const uint8_t *)(tls->is_server?"client finished":"server finished"),15},{digest,32}};
    (void)pc_p_sha256((pc_span){tls->master,48},seed,2,verify,12);
    int ok=pc_equal(verify,message.data,12); pc_wipe(digest,32); pc_wipe(verify,12);
    if (!ok) return bad(tls,"TLS Finished authentication failed");
    tls->state=tls->is_server?PC_TLS_SERVER_FINALIZE:PC_TLS_OPEN;
    if(!tls->is_server) pc_wipe(tls->master,sizeof(tls->master));
    return 1;
}
static int client_hello(pc_tls *tls,pc_span message)
{
    cursor c={message.data,message.size};pc_span random,session,suites,compression,extensions;
    unsigned version,n,total;int suite=0,renegotiation=0,ems=0,curve=1,format=1,signature=0;
    if(!u16(&c,&version)||version<0x0303||!bytes(&c,32,&random)||!u8(&c,&n)||n>32||!bytes(&c,n,&session)||
       !u16(&c,&n)||n<2||(n&1)||!bytes(&c,n,&suites)||!u8(&c,&n)||!n||!bytes(&c,n,&compression)||
       !memchr(compression.data,0,compression.size)||!u16(&c,&total)||!bytes(&c,total,&extensions)||c.size)
        return bad(tls,"TLS ClientHello structure invalid");
    for(size_t i=0;i<suites.size;i+=2) {
        unsigned value=(unsigned)suites.data[i]<<8|suites.data[i+1];
        suite|=value==0xc02f;renegotiation|=value==0x00ff;
    }
    unsigned seen[64],count=0;c=(cursor){extensions.data,extensions.size};
    while(c.size) {
        unsigned type,length;pc_span data;
        if(count==64||!u16(&c,&type)||!u16(&c,&length)||!bytes(&c,length,&data)) return bad(tls,"TLS ClientHello extension invalid");
        for(unsigned i=0;i<count;i++) if(seen[i]==type) return bad(tls,"TLS duplicate ClientHello extension");
        seen[count++]=type;
        if(type==0x0017) { if(length) return bad(tls,"TLS EMS extension invalid");ems=1; }
        else if(type==0xff01) { if(length!=1||data.data[0]) return bad(tls,"TLS renegotiation extension invalid");renegotiation=1; }
        else if(type==0x000a||type==0x000d) {
            cursor list={data.data,data.size};pc_span values;unsigned bytes_count;
            if(!u16(&list,&bytes_count)||!bytes_count||(bytes_count&1)||!bytes(&list,bytes_count,&values)||list.size) return bad(tls,"TLS algorithm list invalid");
            int found=0;for(size_t i=0;i<values.size;i+=2) if(((unsigned)values.data[i]<<8|values.data[i+1])==(type==0x000a?23u:0x0401u)) found=1;
            if(type==0x000a) curve=found;else signature=found;
        } else if(type==0x000b) {
            if(length<2||data.data[0]!=length-1) return bad(tls,"TLS point format list invalid");
            format=memchr(data.data+1,0,length-1)!=NULL;
        } else if(type==0) {
            cursor names={data.data,data.size};unsigned names_size;pc_span list;
            if(!u16(&names,&names_size)||!names_size||!bytes(&names,names_size,&list)||names.size) return bad(tls,"TLS SNI list invalid");
            names=(cursor){list.data,list.size};int host_seen=0;
            while(names.size) {
                unsigned name_type,size;pc_span name;
                if(!u8(&names,&name_type)||!u16(&names,&size)||!size||!bytes(&names,size,&name)) return bad(tls,"TLS SNI name invalid");
                if(!name_type) {
                    if(host_seen++||size>253||memchr(name.data,0,size)) return bad(tls,"TLS SNI hostname invalid");
                    char host[254];uint8_t ip[16];memcpy(host,name.data,size);host[size]=0;
                    if(!name_valid(host)||ip_address(host,ip)) return bad(tls,"TLS SNI hostname invalid");
                }
            }
        }
        /* Unknown extensions are ignored, never echoed. No resumption/ALPN. */
    }
    if(!suite||!ems||!renegotiation||!curve||!format||!signature) return bad(tls,"TLS client lacks required suite, EMS, secure renegotiation or algorithms");
    memcpy(tls->client_random,random.data,32);
    if(!tls->config.random(tls->config.random_owner,tls->server_random,32)) return bad(tls,"TLS entropy unavailable");
    pc_tls_job *job=calloc(1,sizeof(*job));if(!job) return bad(tls,"TLS server job allocation failed");
    job->kind=1;job->private_key=pc_rsa_private_clone(tls->server.key);
    if(!job->private_key) { pc_tls_free_job(job);return bad(tls,"TLS signing key allocation failed"); }
    pc_certificate leaf;char error[160];
    if(!pc_certificate_parse(tls->server.chain[0],&leaf,error,sizeof(error))) { pc_tls_free_job(job);return bad(tls,"TLS local certificate invalid"); }
    job->not_before=leaf.not_before;job->not_after=leaf.not_after;
    memcpy(job->client_random,tls->client_random,32);memcpy(job->server_random,tls->server_random,32);
    job->random=tls->config.random;job->random_owner=tls->config.random_owner;
    job->wall_time=tls->config.wall_time;job->time_owner=tls->config.time_owner;
    job->ready=1;tls->job=job;tls->state=PC_TLS_WORK;return 1;
}
static int client_key(pc_tls *tls,pc_span message)
{
    if(message.size!=66||message.data[0]!=65||message.data[1]!=4) return bad(tls,"TLS ClientKeyExchange point encoding invalid");
    pc_tls_job *job=calloc(1,sizeof(*job));if(!job) return bad(tls,"TLS shared-secret job allocation failed");
    job->kind=2;job->ready=1;memcpy(job->scalar,tls->scalar,32);pc_wipe(tls->scalar,32);
    memcpy(job->public_point,message.data+1,65);
    memcpy(job->client_random,tls->client_random,32);memcpy(job->server_random,tls->server_random,32);
    tls->job=job;tls->state=PC_TLS_WORK;return 1;
}
static int server_finished(pc_tls *tls)
{
    uint8_t ccs=1,digest[32],verify[12];pc_sha256 copy=tls->transcript;
    (void)pc_sha256_final(&copy,digest);pc_span seed[2]={{(const uint8_t *)"server finished",15},{digest,32}};
    (void)pc_p_sha256((pc_span){tls->master,48},seed,2,verify,12);
    int result=output_record(tls,20,(pc_span){&ccs,1});tls->tx_cipher=1;
    if(result==1) result=output_handshake(tls,20,(pc_span){verify,12});
    pc_wipe(digest,sizeof(digest));pc_wipe(verify,sizeof(verify));pc_wipe(tls->master,sizeof(tls->master));
    if(result!=1) return bad(tls,"TLS server Finished output failed");
    tls->state=PC_TLS_OPEN;return 1;
}
static int handshake_message(pc_tls *tls, uint8_t type, pc_span message)
{
    if(tls->is_server) {
        if(tls->state==PC_TLS_CLIENT_HELLO&&type==1) return client_hello(tls,message);
        if(tls->state==PC_TLS_CLIENT_KEY_EXCHANGE&&type==16) return client_key(tls,message);
        if(tls->state==PC_TLS_CLIENT_FINISHED&&type==20) return finished(tls,message);
        return bad(tls,"TLS unexpected client handshake message");
    }
    if (tls->state==PC_TLS_SERVER_HELLO && type==2) return server_hello(tls,message);
    if (tls->state==PC_TLS_CERTIFICATE && type==11) return certificates(tls,message);
    if (tls->state==PC_TLS_KEY_EXCHANGE && type==12) return server_key(tls,message);
    if (tls->state==PC_TLS_HELLO_DONE && type==14 && !message.size) {
        tls->job->ready=1; tls->state=PC_TLS_WORK; return 1;
    }
    if (tls->state==PC_TLS_SERVER_FINISHED && type==20) return finished(tls,message);
    if (type==13) return bad(tls,"TLS client-certificate authentication is not implemented in this client profile");
    return bad(tls,"TLS unexpected handshake message");
}
static int handshake_input(pc_tls *tls, pc_span input)
{
    if (input.size>TLS_HANDSHAKE_LIMIT-tls->handshake_size ||
        !reserve(&tls->handshake,&tls->handshake_capacity,tls->handshake_size+input.size,TLS_HANDSHAKE_LIMIT))
        return bad(tls,"TLS handshake buffer limit");
    if (input.size) memcpy(tls->handshake+tls->handshake_size,input.data,input.size);
    tls->handshake_size+=input.size;
    while (tls->handshake_size>=4) {
        uint8_t *p=tls->handshake; size_t n=(size_t)p[1]<<16|(size_t)p[2]<<8|p[3];
        if (n>TLS_HANDSHAKE_LIMIT-4) return bad(tls,"TLS handshake message too large");
        if (tls->handshake_size<n+4) break;
        if (handshake_message(tls,p[0],(pc_span){p+4,n})<0) return -1;
        (void)pc_sha256_update(&tls->transcript,p,n+4);
        tls->handshake_size-=n+4; memmove(p,p+n+4,tls->handshake_size);
        if(tls->state==PC_TLS_SERVER_FINALIZE&&server_finished(tls)<0) return -1;
        if(tls->state==PC_TLS_WORK&&tls->is_server) {
            if(tls->handshake_size) return bad(tls,"TLS unexpected handshake data during server work");
            break;
        }
    }
    if (tls->state==PC_TLS_OPEN) {
        if (tls->handshake_size) return bad(tls,"TLS trailing handshake data");
        pc_wipe(tls->handshake,tls->handshake_capacity); free(tls->handshake);
        tls->handshake=NULL; tls->handshake_capacity=0; pc_wipe(&tls->transcript,sizeof(tls->transcript));
    }
    return 1;
}
pc_tls_job *pc_tls_take_job(pc_tls *tls)
{
    if (!tls || tls->state!=PC_TLS_WORK || !tls->job || !tls->job->ready) return NULL;
    pc_tls_job *job=tls->job; tls->job=NULL; tls->external_job=job; return job;
}
void pc_tls_execute_job(pc_tls_job *job)
{
    if (!job||job->executed) return;
    if(job->kind) {
        if(job->kind==2) {
            job->success=pc_p256_shared(job->scalar,job->public_point,job->premaster);
            if(!job->success) strcpy(job->error,"TLS client curve point invalid");
        } else {
            int64_t now=job->wall_time(job->time_owner);
            if(now<=0||now<job->not_before||now>job->not_after) strcpy(job->error,"TLS server certificate outside validity period");
            else {
                for(unsigned attempt=0;attempt<8;attempt++) {
                    if(!job->random(job->random_owner,job->scalar,32)) break;
                    if(pc_p256_public(job->scalar,job->public_point)) {
                        uint8_t digest[32];pc_sha256 hash;
                        job->parameters[0]=3;job->parameters[1]=0;job->parameters[2]=23;job->parameters[3]=65;
                        memcpy(job->parameters+4,job->public_point,65);
                        pc_sha256_init(&hash);(void)pc_sha256_update(&hash,job->client_random,32);
                        (void)pc_sha256_update(&hash,job->server_random,32);(void)pc_sha256_update(&hash,job->parameters,69);
                        (void)pc_sha256_final(&hash,digest);
                        job->signature_size=pc_rsa_private_public(job->private_key)->size;
                        job->success=pc_rsa_sha256_sign(job->private_key,digest,job->random,job->random_owner,job->signature,sizeof(job->signature));
                        pc_wipe(digest,sizeof(digest));break;
                    }
                }
                if(!job->success) strcpy(job->error,"TLS server entropy or signature failed");
            }
        }
        if(job->kind==2) pc_wipe(job->scalar,32);
        job->executed=1;return;
    }
    pc_rsa peer; uint8_t digest[32],scalar[32]; pc_identity identity={0}; pc_sha256 hash;
    identity.dns=job->ip_size?NULL:job->name; identity.ip=job->ip_size?job->ip:NULL;
    identity.ip_size=job->ip_size; identity.eku=PC_EKU_SERVER;
    int64_t now=job->wall_time(job->time_owner);
    if (now<=0) { strcpy(job->error,"TLS wall clock unavailable"); goto done; }
    if (!pc_certificate_chain(job->chain,job->chain_count,job->trust,job->trust_count,&identity,
                              now,&peer,job->error,sizeof(job->error))) goto done;
    pc_sha256_init(&hash); (void)pc_sha256_update(&hash,job->client_random,32);
    (void)pc_sha256_update(&hash,job->server_random,32); (void)pc_sha256_update(&hash,job->parameters,69);
    (void)pc_sha256_final(&hash,digest);
    if (!pc_rsa_sha256_verify(&peer,digest,(pc_span){job->signature,job->signature_size})) {
        strcpy(job->error,"TLS ServerKeyExchange signature invalid"); goto done;
    }
    for (unsigned attempt=0; attempt<8; attempt++) {
        if (!job->random(job->random_owner,scalar,32)) { strcpy(job->error,"TLS entropy unavailable"); goto done; }
        if (pc_p256_public(scalar,job->public_point)) {
            if (!pc_p256_shared(scalar,job->parameters+4,job->premaster)) {
                strcpy(job->error,"TLS peer curve point invalid"); goto done;
            }
            job->success=1; goto done;
        }
    }
    strcpy(job->error,"TLS random scalar rejected");
done:
    job->executed=1; pc_wipe(&peer,sizeof(peer)); pc_wipe(digest,sizeof(digest)); pc_wipe(scalar,sizeof(scalar));
}
int pc_tls_finish_job(pc_tls *tls, pc_tls_job *job)
{
    if (!job) return -1;
    if (!tls || tls->state!=PC_TLS_WORK || !job->executed || tls->external_job!=job ||
        !pc_equal(job->client_random,tls->client_random,32)||!pc_equal(job->server_random,tls->server_random,32)) {
        pc_tls_free_job(job); return tls?bad(tls,"TLS stale or unfinished handshake result"):-1;
    }
    tls->external_job=NULL;
    if (!job->success) {
        int result=bad(tls,*job->error?job->error:"TLS handshake work failed"); pc_tls_free_job(job); return result;
    }
    if(tls->is_server&&job->kind==1) {
        uint8_t hello[64],exchange[73+PC_RSA_BYTES];builder h={hello,0,sizeof(hello),0},e={exchange,0,sizeof(exchange),0};
        put16(&h,0x0303);append(&h,tls->server_random,32);put8(&h,0);put16(&h,0xc02f);put8(&h,0);
        put16(&h,9);put16(&h,0x0017);put16(&h,0);put16(&h,0xff01);put16(&h,1);put8(&h,0);
        size_t size=3;for(size_t i=0;i<tls->server.chain_count;i++) size+=3+tls->server.chain[i].size;
        uint8_t *cert=malloc(size);if(!cert) { pc_tls_free_job(job);return bad(tls,"TLS server chain output allocation failed"); }
        size_t list=size-3;cert[0]=(uint8_t)(list>>16);cert[1]=(uint8_t)(list>>8);cert[2]=(uint8_t)list;
        size_t offset=3;for(size_t i=0;i<tls->server.chain_count;i++) {
            pc_span d=tls->server.chain[i];cert[offset++]=(uint8_t)(d.size>>16);cert[offset++]=(uint8_t)(d.size>>8);cert[offset++]=(uint8_t)d.size;
            memcpy(cert+offset,d.data,d.size);offset+=d.size;
        }
        append(&e,job->parameters,69);put16(&e,0x0401);put16(&e,(unsigned)job->signature_size);append(&e,job->signature,job->signature_size);
        memcpy(tls->scalar,job->scalar,32);
        int result=output_handshake(tls,2,(pc_span){h.data,h.size});
        if(result==1) result=output_handshake(tls,11,(pc_span){cert,size});
        if(result==1) result=output_handshake(tls,12,(pc_span){e.data,e.size});
        if(result==1) result=output_handshake(tls,14,(pc_span){NULL,0});
        pc_wipe(cert,size);free(cert);pc_wipe(exchange,sizeof(exchange));pc_wipe(hello,sizeof(hello));pc_tls_free_job(job);
        if(result!=1) return bad(tls,"TLS server flight output failed");
        tls->state=PC_TLS_CLIENT_KEY_EXCHANGE;return 1;
    }
    if(tls->is_server&&job->kind==2) {
        uint8_t digest[32],keys[40];pc_sha256 copy=tls->transcript;(void)pc_sha256_final(&copy,digest);
        pc_span ems[2]={{(const uint8_t *)"extended master secret",22},{digest,32}};
        (void)pc_p_sha256((pc_span){job->premaster,32},ems,2,tls->master,48);
        pc_span expansion[3]={{(const uint8_t *)"key expansion",13},{tls->server_random,32},{tls->client_random,32}};
        (void)pc_p_sha256((pc_span){tls->master,48},expansion,3,keys,40);
        (void)pc_aes_init(&tls->client_key,keys,16);(void)pc_aes_init(&tls->server_key,keys+16,16);
        memcpy(tls->client_iv,keys+32,4);memcpy(tls->server_iv,keys+36,4);
        pc_wipe(digest,sizeof(digest));pc_wipe(keys,sizeof(keys));pc_tls_free_job(job);
        tls->state=PC_TLS_CLIENT_CCS;return 1;
    }
    uint8_t exchange[66],digest[32],keys[40],verify[12],ccs=1; pc_sha256 copy;
    exchange[0]=65; memcpy(exchange+1,job->public_point,65);
    if (output_handshake(tls,16,(pc_span){exchange,66})!=1) {
        pc_tls_free_job(job); return bad(tls,"TLS ClientKeyExchange output failed");
    }
    copy=tls->transcript; (void)pc_sha256_final(&copy,digest);
    pc_span ems[2]={{(const uint8_t *)"extended master secret",22},{digest,32}};
    (void)pc_p_sha256((pc_span){job->premaster,32},ems,2,tls->master,48);
    pc_span expansion[3]={{(const uint8_t *)"key expansion",13},{tls->server_random,32},{tls->client_random,32}};
    (void)pc_p_sha256((pc_span){tls->master,48},expansion,3,keys,40);
    (void)pc_aes_init(&tls->client_key,keys,16); (void)pc_aes_init(&tls->server_key,keys+16,16);
    memcpy(tls->client_iv,keys+32,4); memcpy(tls->server_iv,keys+36,4);
    int result=output_record(tls,20,(pc_span){&ccs,1}); tls->tx_cipher=1;
    pc_span seed[2]={{(const uint8_t *)"client finished",15},{digest,32}};
    (void)pc_p_sha256((pc_span){tls->master,48},seed,2,verify,12);
    if (result==1) result=output_handshake(tls,20,(pc_span){verify,12});
    pc_wipe(exchange,sizeof(exchange)); pc_wipe(digest,32); pc_wipe(keys,40); pc_wipe(verify,12);
    pc_tls_free_job(job);
    if (result!=1) return bad(tls,"TLS Finished output failed");
    tls->state=PC_TLS_SERVER_CCS; return 1;
}
static int record_input(pc_tls *tls)
{
    uint8_t type=tls->record_header[0]; size_t n=tls->record_want; uint8_t *body=tls->record;
    if (tls->rx_cipher) {
        if (n<24 || n>24+TLS_RECORD || tls->rx_sequence>=TLS_RECORD_LIMIT) return bad(tls,"TLS encrypted record length or key limit invalid");
        uint8_t nonce[12],aad[13]; memcpy(nonce,tls->is_server?tls->client_iv:tls->server_iv,4); memcpy(nonce+4,body,8);
        sequence(aad,tls->rx_sequence); aad[8]=type; aad[9]=tls->record_header[1]; aad[10]=tls->record_header[2];
        aad[11]=(uint8_t)((n-24)>>8); aad[12]=(uint8_t)(n-24);
        if (!pc_gcm_open(tls->is_server?&tls->client_key:&tls->server_key,nonce,(pc_span){aad,13},body+8,body+8,n-24,body+n-16))
            return bad(tls,"TLS record authentication failed");
        body+=8; n-=24; tls->rx_sequence++;
    } else if (n>TLS_RECORD) return bad(tls,"TLS plaintext record exceeds limit");
    if (type==20) {
        if (tls->state!=(tls->is_server?PC_TLS_CLIENT_CCS:PC_TLS_SERVER_CCS) || tls->rx_cipher || n!=1 || body[0]!=1 || tls->handshake_size)
            return bad(tls,"TLS unexpected ChangeCipherSpec");
        tls->rx_cipher=1; tls->state=tls->is_server?PC_TLS_CLIENT_FINISHED:PC_TLS_SERVER_FINISHED; return 1;
    }
    if (type==22) {
        if (tls->state==PC_TLS_OPEN||tls->state>=PC_TLS_CLOSING) return bad(tls,"TLS renegotiation is disabled");
        return handshake_input(tls,(pc_span){body,n});
    }
    if (type==23) {
        if (tls->state!=PC_TLS_OPEN) return bad(tls,"TLS application data before authentication");
        if (tls->config.plaintext && !tls->config.plaintext(tls->config.plaintext_owner,(pc_span){body,n}))
            return bad(tls,"TLS application rejected plaintext");
        return 1;
    }
    if (type==21) {
        if (n!=2 || (body[0]!=1 && body[0]!=2)) return bad(tls,"TLS alert invalid");
        if (body[0]==1 && body[1]==0 && tls->rx_cipher &&
            (tls->state==PC_TLS_OPEN||tls->state==PC_TLS_CLOSING)) {
            if (tls->state==PC_TLS_OPEN) { uint8_t close[2]={1,0}; if (output_record(tls,21,(pc_span){close,2})!=1) return bad(tls,"TLS close output failed"); }
            tls->state=PC_TLS_CLOSED; return 1;
        }
        return bad(tls,"TLS peer sent an alert");
    }
    return bad(tls,"TLS record type unsupported");
}
int pc_tls_input(pc_tls *tls, pc_span input, size_t *consumed)
{
    if (consumed) *consumed=0;
    if (!tls||!consumed||(!input.data&&input.size)||tls->state==PC_TLS_FAILED) return -1;
    unsigned budget=16;
    while (input.size && budget) {
        if(tls->is_server&&tls->state==PC_TLS_WORK) break;
        if (tls->state==PC_TLS_CLOSED) return bad(tls,"TLS data after close_notify");
        if (tls->header_used<5) {
            size_t n=5-tls->header_used; if (n>input.size) n=input.size;
            memcpy(tls->record_header+tls->header_used,input.data,n); tls->header_used+=n;
            input.data+=n; input.size-=n; *consumed+=n;
            if (tls->header_used<5) break;
            uint8_t *h=tls->record_header;
            int legacy_hello=tls->is_server&&tls->state==PC_TLS_CLIENT_HELLO&&h[0]==22&&h[2]>=1&&h[2]<=3;
            if (h[1]!=3 || (!legacy_hello&&h[2]!=3) || h[0]<20 || h[0]>23) return bad(tls,"TLS record header invalid");
            tls->record_want=(size_t)h[3]<<8|h[4]; tls->record_used=0;
            if (tls->record_want>TLS_RX_LIMIT || !reserve(&tls->record,&tls->record_capacity,tls->record_want?tls->record_want:1,TLS_RX_LIMIT))
                return bad(tls,"TLS receive record limit");
        }
        size_t n=tls->record_want-tls->record_used; if (n>input.size) n=input.size;
        if (n) memcpy(tls->record+tls->record_used,input.data,n);
        tls->record_used+=n; input.data+=n; input.size-=n; *consumed+=n;
        if (tls->record_used<tls->record_want) break;
        if (record_input(tls)<0) return -1;
        if (tls->record) pc_wipe(tls->record,tls->record_want);
        tls->header_used=tls->record_used=tls->record_want=0; budget--;
    }
    return 1;
}
pc_span pc_tls_output(const pc_tls *tls)
{
    if (!tls||(tls->state==PC_TLS_FAILED&&!tls->fatal_output)||tls->tx_size==tls->tx_offset) return (pc_span){NULL,0};
    return (pc_span){tls->tx+tls->tx_offset,tls->tx_size-tls->tx_offset};
}
int pc_tls_written(pc_tls *tls, size_t size)
{
    if (!tls||size>tls->tx_size-tls->tx_offset) return -1;
    tls->tx_offset+=size; if (tls->tx_offset==tls->tx_size) tls->tx_offset=tls->tx_size=0; return 1;
}
int pc_tls_write(pc_tls *tls, pc_span plaintext)
{
    if (!tls||tls->state!=PC_TLS_OPEN) return -1;
    if (plaintext.size>TLS_RECORD||(!plaintext.data&&plaintext.size)) return bad(tls,"TLS application record limit invalid");
    return output_record(tls,23,plaintext);
}
int pc_tls_close(pc_tls *tls)
{
    uint8_t close[2]={1,0}; if (!tls||tls->state!=PC_TLS_OPEN) return -1;
    int result=output_record(tls,21,(pc_span){close,2}); if (result==1) tls->state=PC_TLS_CLOSING; return result;
}
int pc_tls_eof(pc_tls *tls)
{
    if (!tls) return -1;
    if (tls->state==PC_TLS_CLOSED) return 1;
    return bad(tls,"TLS transport truncated without close_notify");
}
enum pc_tls_state pc_tls_status(const pc_tls *tls) { return tls?tls->state:PC_TLS_FAILED; }
const char *pc_tls_error(const pc_tls *tls) { return tls?tls->error:"TLS configuration invalid"; }
size_t pc_tls_memory(const pc_tls *tls)
{
    if (!tls) return 0;
    return sizeof(*tls)+tls->record_capacity+tls->tx_capacity+tls->handshake_capacity+
           pc_tls_job_memory(tls->job);
}
size_t pc_tls_job_memory(const pc_tls_job *job)
{
    return job?sizeof(*job)+job->cert_size+job->trust_size+pc_rsa_private_memory(job->private_key):0;
}
