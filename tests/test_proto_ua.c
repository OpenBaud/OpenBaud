#include "proto_ua_secure.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
static unsigned entropy_count;
/* Deterministic test entropy, never used by production. */
static int entropy(void *unused,uint8_t *out,size_t n)
{ (void)unused;while(n) { uint8_t digest[32];unsigned counter=++entropy_count;assert(pc_sha256_hash(&counter,sizeof(counter),digest));size_t take=n<32?n:32;memcpy(out,digest,take);out+=take;n-=take; }return 1; }
static pc_span load(const char *name,uint8_t *out,size_t cap)
{ FILE *f=fopen(name,"rb");assert(f);size_t n=fread(out,1,cap,f);assert(!ferror(f)&&fgetc(f)==EOF);fclose(f);return (pc_span){out,n}; }
static void binary(void)
{
    uint8_t bytes[256];ua_writer w=ua_write(bytes,sizeof(bytes));ua_put8(&w,0x42);ua_put16(&w,0x1234);ua_put32(&w,0x89abcdef);ua_put64(&w,UINT64_C(0x0123456789abcdef));
    assert(!memcmp(bytes,"\x42\x34\x12\xef\xcd\xab\x89\xef\xcd\xab\x89\x67\x45\x23\x01",15));
    ua_reader r=ua_read((pc_span){bytes,w.at});assert(ua_u8(&r)==0x42&&ua_u16(&r)==0x1234&&ua_u32(&r)==0x89abcdef&&ua_u64(&r)==UINT64_C(0x0123456789abcdef)&&!r.bad);
    ua_node n;assert(ua_node_parse("ns=65535;i=4294967295",&n));assert(!ua_node_parse("ns=2;i=9999999999",&n));assert(!ua_node_parse("ns=65536;s=x",&n));
    assert(ua_node_parse("ns=2;s=温度",&n));w=ua_write(bytes,sizeof(bytes));ua_node_write(&w,n);r=ua_read((pc_span){bytes,w.at});assert(ua_node_equal(n,ua_node_read(&r))&&!r.bad);
    assert(!ua_utf8((pc_span){(const uint8_t *)"\xc0\x80",2}));assert(!ua_utf8((pc_span){(const uint8_t *)"\xed\xa0\x80",3}));
    for(unsigned type=1;type<=11;type++) {
        w=ua_write(bytes,sizeof(bytes));ua_put8(&w,(uint8_t)(128|type));ua_put32(&w,2);ua_number(&w,type,0);ua_number(&w,type,1);assert(!w.bad);
        r=ua_read((pc_span){bytes,w.at});ua_variant v=ua_variant_read(&r);double number=-1;assert(!r.bad&&ua_variant_number(v,1,&number)&&number==1&&!ua_variant_number(v,2,&number));
    }
    w=ua_write(bytes,sizeof(bytes));ua_put8(&w,15);ua_put8(&w,11);ua_put_double(&w,1.25);ua_put32(&w,0x40920000);ua_put64(&w,123);ua_put64(&w,456);
    r=ua_read((pc_span){bytes,w.at});ua_data_value d=ua_data_read(&r);assert(d.mask==15&&d.status==0x40920000&&d.source_time==123&&d.server_time==456&&!r.bad);
    assert(!ua_number_valid(8,9007199254740992.0)&&!ua_number_valid(9,-1)&&!ua_number_valid(1,2)&&!ua_number_valid(10,INFINITY));
    for(size_t i=0;i<w.at;i++) { r=ua_read((pc_span){bytes,i});(void)ua_data_read(&r);assert(r.bad); }
    uint32_t random=12345;
    for(unsigned attempt=0;attempt<20000;attempt++) {
        for(size_t i=0;i<sizeof(bytes);i++) { random=random*1664525u+1013904223u;bytes[i]=(uint8_t)(random>>24); }
        size_t nbytes=random%sizeof(bytes);r=ua_read((pc_span){bytes,nbytes});(void)ua_data_read(&r);
        r=ua_read((pc_span){bytes,nbytes});(void)ua_node_read(&r);r=ua_read((pc_span){bytes,nbytes});(void)ua_extension_read(&r);
        (void)ua_tcp_length(bytes,nbytes);
    }
}
static void channels(ua_secure_config client,ua_secure_config server,int64_t epoch)
{
    char error[160];ua_secure *c=ua_secure_new(&client,epoch,error,sizeof(error)),*s=ua_secure_new(&server,epoch,error,sizeof(error));assert(c&&s);
    uint8_t wire[8192],other[8192],body[7000],cn[32],sn[32],cn2[32],sn2[32];memset(body,0x5a,sizeof(body));
    ua_message m;size_t n=ua_secure_seal(c,"OPN",'F',1,(pc_span){body,100},wire,sizeof(wire),10);assert(n&&ua_secure_open(s,(pc_span){wire,n},10,epoch,&m));assert(m.body.size==100&&!memcmp(m.body.data,body,100));
    assert(!ua_secure_open(s,(pc_span){wire,n},10,epoch,&m));
    n=ua_secure_seal(c,"OPN",'F',2,(pc_span){body,100},wire,sizeof(wire),10);assert(n);wire[n-1]^=1;assert(!ua_secure_open(s,(pc_span){wire,n},10,epoch,&m));wire[n-1]^=1;assert(ua_secure_open(s,(pc_span){wire,n},10,epoch,&m));
    entropy(NULL,cn,32);entropy(NULL,sn,32);entropy(NULL,cn2,32);entropy(NULL,sn2,32);
    assert(ua_secure_install(c,42,1,(pc_span){cn,32},(pc_span){sn,32},1000,10));assert(ua_secure_install(s,42,1,(pc_span){cn,32},(pc_span){sn,32},1000,10));
    n=ua_secure_seal(s,"OPN",'F',2,(pc_span){body,100},wire,sizeof(wire),10);assert(n&&ua_secure_open(c,(pc_span){wire,n},10,epoch,&m));
    size_t sizes[]={0,1,15,16,17,23,100,7000};
    for(unsigned i=0;i<sizeof(sizes)/sizeof(*sizes);i++) {
        n=ua_secure_seal(c,"MSG",'F',i+3,(pc_span){body,sizes[i]},wire,sizeof(wire),11);assert(n);memcpy(other,wire,n);other[12]^=1;
        assert(!ua_secure_open(s,(pc_span){other,n},11,epoch,&m));wire[n-1]^=1;assert(!ua_secure_open(s,(pc_span){wire,n},11,epoch,&m));wire[n-1]^=1;
        assert(ua_secure_open(s,(pc_span){wire,n},11,epoch,&m)&&m.body.size==sizes[i]&&(!sizes[i]||!memcmp(m.body.data,body,sizes[i])));
        if(ua_config_mode(&client)==UA_SECURITY_SIGN&&sizes[i]) assert(!memcmp(wire+24,body,sizes[i]));
    }
    n=ua_secure_seal(c,"MSG",'F',30,(pc_span){body,100},wire,sizeof(wire),11);assert(n);
    assert(ua_secure_install(s,42,2,(pc_span){cn2,32},(pc_span){sn2,32},1000,20));
    /* The peer has not installed the renewal yet: the server must still use
     * the valid old token rather than sending a prematurely switched MSG. */
    size_t reply=ua_secure_seal(s,"MSG",'F',29,(pc_span){body,100},other,sizeof(other),21);
    assert(reply&&ua_secure_open(c,(pc_span){other,reply},21,epoch,&m)&&m.token==1);
    assert(ua_secure_install(c,42,2,(pc_span){cn2,32},(pc_span){sn2,32},1000,20));
    assert(ua_secure_open(s,(pc_span){wire,n},21,epoch,&m));
    n=ua_secure_seal(c,"MSG",'F',31,(pc_span){body,100},wire,sizeof(wire),21);assert(n&&ua_secure_open(s,(pc_span){wire,n},21,epoch,&m));
    reply=ua_secure_seal(s,"MSG",'F',31,(pc_span){body,100},other,sizeof(other),21);
    assert(reply&&ua_secure_open(c,(pc_span){other,reply},21,epoch,&m)&&m.token==2);
    assert(!ua_secure_install(c,42,3,(pc_span){cn2,32},(pc_span){sn,32},1000,22));
    assert(!ua_secure_install(c,43,3,(pc_span){cn,32},(pc_span){sn,32},1000,22));
    assert(!ua_secure_seal(c,"MSG",'F',32,(pc_span){body,1},wire,sizeof(wire),1020));
    assert(!ua_secure_open(s,(pc_span){wire,n},1020,epoch,&m));
    ua_secure_free(c);ua_secure_free(s);
    client.peer_uri="urn:wrong";assert(!ua_secure_new(&client,epoch,error,sizeof(error)));client.peer_uri=server.application_uri;
    assert(!ua_secure_new(&client,INT64_MAX,error,sizeof(error)));
}
static void assembly(void)
{
    ua_assembly *a=calloc(1,sizeof(*a));assert(a);uint8_t body[4096];memset(body,1,sizeof(body));pc_span out;
    ua_message m={.type="MSG",.final='C',.request=1,.body={body,sizeof(body)}};
    for(unsigned i=0;i<15;i++) assert(!ua_assemble(a,&m,100,&out));
    m.final='F';assert(ua_assemble(a,&m,101,&out)==1&&out.size==65536);
    m.final='C';assert(!ua_assemble(a,&m,100,&out));m.request=2;assert(ua_assemble(a,&m,101,&out)==-1);m.request=1;assert(ua_assemble(a,&m,5100,&out)==-1);
    free(a);
}
static void no_security(int64_t epoch)
{
    char error[160];ua_secure_config cfg={.policy=UA_NONE,.mode=UA_SECURITY_NONE,.application_uri="urn:test:none",.random=entropy};
    ua_secure *c=ua_secure_new(&cfg,epoch,error,sizeof(error));cfg.server=1;ua_secure *s=ua_secure_new(&cfg,epoch,error,sizeof(error));assert(c&&s);
    uint8_t wire[8192],body[8192];memset(body,0x5a,sizeof(body));ua_message message;
    size_t limit=ua_secure_body_limit(c,"OPN",8192),n=ua_secure_seal(c,"OPN",'F',1,(pc_span){body,limit},wire,sizeof(wire),10);
    assert(n==8192&&ua_secure_open(s,(pc_span){wire,n},10,epoch,&message)&&message.body.size==limit);
    assert(!ua_secure_open(s,(pc_span){wire,n},10,epoch,&message));
    assert(ua_secure_install(c,42,1,(pc_span){NULL,0},(pc_span){NULL,0},1000,10));
    assert(ua_secure_install(s,42,1,(pc_span){NULL,0},(pc_span){NULL,0},1000,10));
    limit=ua_secure_body_limit(c,"MSG",8192);n=ua_secure_seal(c,"MSG",'F',2,(pc_span){body,limit},wire,sizeof(wire),11);
    assert(n==8192&&!memcmp(wire+24,body,limit)&&ua_secure_open(s,(pc_span){wire,n},11,epoch,&message));
    assert(!ua_secure_seal(c,"MSG",'F',3,(pc_span){body,limit+1},wire,sizeof(wire),11));
    assert(!ua_secure_open(s,(pc_span){wire,n},1010,epoch,&message));
    assert(!ua_secure_seal(c,"MSG",'F',3,(pc_span){body,1},wire,sizeof(wire),1010));
    ua_secure_free(c);ua_secure_free(s);
    cfg.mode=0;assert(!ua_secure_new(&cfg,epoch,error,sizeof(error)));
    cfg.policy=UA_BASIC256;cfg.mode=UA_SECURITY_NONE;assert(!ua_secure_new(&cfg,epoch,error,sizeof(error)));
}
int main(int argc,char **argv)
{
    assert(argc==6);binary();assembly();uint8_t cd[4096],sd[4096],ck[6144],sk[6144];
    pc_span client_der=load(argv[1],cd,sizeof(cd)),server_der=load(argv[3],sd,sizeof(sd));pc_rsa_private *client_key=pc_rsa_private_pem(load(argv[2],ck,sizeof(ck))),*server_key=pc_rsa_private_pem(load(argv[4],sk,sizeof(sk)));assert(client_key&&server_key);
    ua_secure_config c={.certificate=client_der,.peer_certificate=server_der,.private_key=client_key,.application_uri="urn:gateway:test:client",.peer_uri="urn:gateway:test:server",.random=entropy};
    ua_secure_config s={.certificate=server_der,.peer_certificate=client_der,.private_key=server_key,.application_uri=c.peer_uri,.peer_uri=c.application_uri,.server=1,.random=entropy};
    int64_t epoch=(int64_t)strtoull(argv[5],NULL,10);no_security(epoch);
    for(int i=1;i<=2;i++) for(int mode=2;mode<=3;mode++) { c.policy=s.policy=(enum ua_policy)i;c.mode=s.mode=(enum ua_security_mode)mode;channels(c,s,epoch); }
    pc_rsa_private_free(client_key);pc_rsa_private_free(server_key);pc_wipe(ck,sizeof(ck));pc_wipe(sk,sizeof(sk));puts("UA binary, 20000 malformed inputs, asymmetric/symmetric chunks, replay/tamper, renewal/expiry/identity and assembly passed");return 0;
}
