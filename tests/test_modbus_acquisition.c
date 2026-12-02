/* Drive both native master transports without a device. The dial-in engine
 * notifications are delivered explicitly so cancellation races are deterministic. */
#include "plugin_native.h"
#include "dialin.h"
#include <assert.h>

enum { CONNECTED=1, RECEIVED, DISCONNECTED, TIMER, SENT };
typedef struct {
    plugin_native *driver;
    cJSON *snapshot;
    int tcp, closes, reads, batches, good, bad, transient;
    unsigned char request[144];
} fixture;

static uint64_t now_ms=1700000000100ULL;
int __real_clock_gettime(clockid_t,struct timespec *);
int __wrap_clock_gettime(clockid_t clock,struct timespec *out)
{
    if(clock!=CLOCK_REALTIME) return __real_clock_gettime(clock,out);
    out->tv_sec=now_ms/1000;
    out->tv_nsec=(long)(now_ms%1000)*1000000;
    return 0;
}
void httpd_broadcast(const char *event,const char *json) { (void)event;(void)json; }
int __wrap_dialin_attach(const dialin_device *d) { (void)d;return 0; }
void __wrap_dialin_detach(uint64_t token) { (void)token; }
int __wrap_dialin_write(uint64_t token,uint64_t id,const unsigned char *p,size_t len)
{ (void)token;(void)id;(void)p;(void)len;return 0; }
static int cancellations;
int __wrap_dialin_cancel(uint64_t token,uint64_t id)
{ (void)token;(void)id;cancellations++;return 0; }

static int open_channel(void *owner) { (void)owner;return 1; }
static void close_channel(void *owner,int handle) { (void)handle;((fixture *)owner)->closes++; }
static void timer(void *owner,unsigned ms) { (void)owner;(void)ms; }
static void status(void *owner,const char *message) { (void)owner;(void)message; }
static void publish(void *owner,cJSON *data)
{
    fixture *f=owner;
    cJSON_Delete(f->snapshot);
    f->snapshot=data;
}
static void report(void *owner,cJSON *data,int verified) { (void)verified;publish(owner,data); }
static void observe(void *owner,const plugin_observation *rows,size_t count)
{
    fixture *f=owner;
    f->batches++;
    for(size_t i=0;i<count;i++) {
        if(rows[i].quality==PC_VALUE_GOOD&&rows[i].has_value) f->good++;
        if(rows[i].quality==PC_VALUE_BAD&&!rows[i].has_value) f->bad++;
        if(!strcmp(rows[i].key,"a")&&rows[i].has_value&&rows[i].value==42) f->transient++;
    }
}
static int send_request(void *owner,int handle,const void *bytes,size_t count)
{
    fixture *f=owner;
    (void)handle;
    assert(count<=sizeof(f->request));
    memcpy(f->request,bytes,count);
    if(f->request[f->tcp?7:1]==3) f->reads++;
    return 0;
}
static void event(fixture *f,int kind) { plugin_native_event(f->driver,kind,NULL,0); }
static void start(fixture *f,const char *protocol)
{
    *f=(fixture){.tcp=!strcmp(protocol,"modbus-tcp")};
    cJSON *definition=cJSON_Parse("{\"points\":["
        "{\"key\":\"a\",\"name\":\"a\",\"function\":3,\"address\":0,\"type\":\"float32\",\"byteOrder\":\"ABCD\",\"writable\":true},"
        "{\"key\":\"b\",\"name\":\"b\",\"function\":3,\"address\":10,\"type\":\"uint16\",\"writable\":true}]}");
    cJSON_AddStringToObject(definition,"protocol",protocol);
    cJSON *config=cJSON_Parse("{\"unitId\":1,\"pollInterval\":1,\"timeoutMs\":500,\"channels\":{\"device\":{\"registration\":\"METER\"}}}");
    plugin_native_io io={.open=open_channel,.close=close_channel,.timer=timer,.status=status,.send=send_request,
        .publish=publish,.report=report,.observe=observe};
    f->driver=plugin_native_new(definition,config,io,f,"meter",0);
    assert(f->driver);
    cJSON_Delete(definition);
    cJSON_Delete(config);
    event(f,TIMER);
    if(strcmp(protocol,"modbus-dialin")) event(f,CONNECTED);
}
static void finish(fixture *f) { plugin_native_free(f->driver);cJSON_Delete(f->snapshot); }
static const cJSON *field(const cJSON *item,const char *key) { return cJSON_GetObjectItemCaseSensitive(item,key); }
static const cJSON *point(const fixture *f,int index) { return cJSON_GetArrayItem(field(f->snapshot,"channels"),index); }
static void reply(fixture *f,unsigned char fc,const unsigned char *data,size_t count)
{
    unsigned char frame[32]={0};
    size_t used=f->tcp?6:0;
    if(f->tcp) { memcpy(frame,f->request,2);frame[5]=(unsigned char)(2+count); }
    frame[used++]=1;frame[used++]=fc;
    memcpy(frame+used,data,count);used+=count;
    if(!f->tcp) { unsigned crc=dialin_crc(frame,used);frame[used++]=crc;frame[used++]=crc>>8; }
    event(f,SENT);
    plugin_native_event(f->driver,RECEIVED,frame,used);
}
static void answer_point(fixture *f,int address,float value)
{
    const unsigned char *req=f->request+(f->tcp?6:0);
    assert(req[1]==3&&req[2]==0&&req[3]==address);
    if(address==0) {
        uint32_t bits;memcpy(&bits,&value,sizeof(bits));
        unsigned char data[]={4,bits>>24,bits>>16,bits>>8,bits};
        reply(f,3,data,sizeof(data));
    } else {
        unsigned v=(unsigned)value;
        unsigned char data[]={2,v>>8,v};
        reply(f,3,data,sizeof(data));
    }
}
static void read_pair(fixture *f,float first,unsigned second)
{
    answer_point(f,0,first);
    event(f,TIMER);
    answer_point(f,10,(float)second);
}
static uint64_t queue_write(fixture *f)
{
    pc_device_value value={.key="b",.value=21};
    uint64_t id=0;
    assert(plugin_native_write(f->driver,&value,1,&id)==0&&id);
    return id;
}
static enum pc_delivery delivery(fixture *f,uint64_t id)
{
    pc_device_write result;
    assert(plugin_native_write_status(f->driver,id,&result));
    return result.delivery;
}
static void test_partial_quality(const char *protocol)
{
    fixture f;start(&f,protocol);
    read_pair(&f,NAN,20);
    assert(!f.closes&&f.reads==2&&f.bad==1&&f.good==1);
    assert(cJSON_IsFalse(field(f.snapshot,"ok"))&&cJSON_IsNull(field(point(&f,0),"value")));
    assert(!strcmp(field(point(&f,1),"quality")->valuestring,"good"));
    pc_device_value invalid={.key="a",.value=2};uint64_t id=0;
    assert(plugin_native_write(f.driver,&invalid,1,&id)!=0);
    event(&f,TIMER);read_pair(&f,10,21);
    assert(!f.closes&&f.reads==4&&f.bad==1&&f.good==3&&cJSON_IsTrue(field(f.snapshot,"ok")));
    event(&f,TIMER);
    assert(plugin_native_write(f.driver,&invalid,1,&id)==0);
    read_pair(&f,NAN,22);
    event(&f,TIMER);
    assert(delivery(&f,id)==PC_DELIVERY_NOT_SENT&&f.closes==0);
    id=queue_write(&f);  /* the independent good point remains usable */
    event(&f,TIMER);
    assert(delivery(&f,id)==PC_DELIVERY_PENDING);
    finish(&f);
}
static void test_interleaved_write(const char *protocol,int cancel)
{
    fixture f;start(&f,protocol);read_pair(&f,10,20);
    double old_stamp=field(point(&f,0),"timestampMs")->valuedouble;
    now_ms+=120;
    event(&f,TIMER);answer_point(&f,0,42);
    uint64_t id=queue_write(&f);
    assert(field(point(&f,0),"timestampMs")->valuedouble==old_stamp);
    if(cancel) plugin_native_cancel_write(f.driver,id);
    event(&f,TIMER);answer_point(&f,10,20);
    assert(f.transient==1&&f.good==4&&f.reads==4&&f.batches==2);
    assert(field(point(&f,0),"timestampMs")->valuedouble==old_stamp+120);
    if(cancel) assert(delivery(&f,id)==PC_DELIVERY_NOT_SENT);
    else {
        event(&f,TIMER);
        const unsigned char fc=f.request[f.tcp?7:1];assert(fc==(f.tcp?6:16));
        unsigned char busy[]={6};reply(&f,fc|128,busy,sizeof(busy));
        assert(delivery(&f,id)==PC_DELIVERY_REJECTED&&!f.closes);
        assert(f.batches==2&&f.bad==0&&f.reads==4);
        assert(field(point(&f,0),"value")->valuedouble==42);
        assert(!strcmp(field(point(&f,1),"quality")->valuestring,"stale"));
        event(&f,TIMER);read_pair(&f,43,20);
        assert(f.transient==1&&f.good==6&&f.batches==3);
    }
    finish(&f);
}
static void test_write_timeout(const char *protocol)
{
    fixture f;start(&f,protocol);read_pair(&f,10,20);
    uint64_t id=queue_write(&f);event(&f,TIMER);event(&f,SENT);event(&f,TIMER);
    assert(delivery(&f,id)==PC_DELIVERY_UNCERTAIN&&f.closes==1&&f.batches==1&&f.bad==0);
    assert(!strcmp(field(point(&f,0),"quality")->valuestring,"stale"));
    finish(&f);
}
static void test_dialin_cancel(int engine_sent)
{
    fixture f;start(&f,"modbus-dialin");
    dialin_result *r=calloc(1,sizeof(*r)+2*sizeof(dialin_block_result));
    assert(r);
    r->token=plugin_native_dialin_token(f.driver);
    r->kind=DIALIN_ONLINE;plugin_native_dialin(f.driver,r);
    r->kind=DIALIN_CYCLE;r->blocks=2;plugin_native_dialin(f.driver,r);
    uint64_t id=queue_write(&f);int before=cancellations;
    plugin_native_cancel_write(f.driver,id);
    plugin_native_cancel_write(f.driver,id);
    assert(cancellations==before+1&&delivery(&f,id)==PC_DELIVERY_QUEUED);
    r->write_id=id;
    if(engine_sent) {
        r->kind=DIALIN_WRITE_SENT;plugin_native_dialin(f.driver,r);
        assert(delivery(&f,id)==PC_DELIVERY_PENDING);
    }
    enum pc_delivery final=engine_sent?PC_DELIVERY_ACKNOWLEDGED:PC_DELIVERY_NOT_SENT;
    r->kind=DIALIN_WRITE_DONE;r->delivery=final;plugin_native_dialin(f.driver,r);
    assert(delivery(&f,id)==final&&f.batches==1);
    free(r);finish(&f);
}
int main(void)
{
    const char *protocols[]={"modbus-rtu","modbus-tcp"};
    for(size_t i=0;i<2;i++) {
        test_partial_quality(protocols[i]);
        test_interleaved_write(protocols[i],0);
        test_interleaved_write(protocols[i],1);
        test_write_timeout(protocols[i]);
        printf("PASS %s partial quality, sample timing, write scheduling, rejection, cancellation and timeout\n",protocols[i]);
    }
    test_dialin_cancel(0);test_dialin_cancel(1);
    puts("PASS dial-in cancellation before delayed engine receipts");
    return 0;
}
