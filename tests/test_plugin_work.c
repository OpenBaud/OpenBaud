#include "plugin_work.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static atomic_uint notifications;
static atomic_uint active,release_jobs;
static void notify(void *unused) { (void)unused; atomic_fetch_add(&notifications,1); }
static void hold(void *unused)
{
    (void)unused;atomic_fetch_add(&active,1);
    while(!atomic_load(&release_jobs)) { struct timespec delay={0,1000000};nanosleep(&delay,NULL); }
    atomic_fetch_sub(&active,1);
}
int main(void)
{
    plugin_work *pool=plugin_work_new(notify,NULL); assert(pool);
    for(unsigned i=0;i<PLUGIN_WORK_CAPACITY;i++) {
        plugin_work_item *item=calloc(1,sizeof(*item)); assert(item);
        item->kind=PLUGIN_WORK_DNS; item->owner=i+1; strcpy(item->host,"localhost");
        assert(plugin_work_submit(pool,item));
    }
    plugin_work_item *extra=calloc(1,sizeof(*extra)); assert(extra); extra->kind=PLUGIN_WORK_DNS; strcpy(extra->host,"localhost");
    assert(!plugin_work_submit(pool,extra)); plugin_work_item_free(extra);
    unsigned seen=0,count=0;
    for(unsigned tries=0;tries<500&&count<PLUGIN_WORK_CAPACITY;tries++) {
        plugin_work_item *item=plugin_work_take(pool);
        if(!item) { struct timespec delay={0,10000000}; nanosleep(&delay,NULL); continue; }
        assert(item->owner>=1&&item->owner<=PLUGIN_WORK_CAPACITY);
        unsigned bit=1u<<(item->owner-1); assert(!(seen&bit)); seen|=bit;
        assert(!item->error&&item->address_count&&item->address_count<=PLUGIN_WORK_ADDRESSES);
        plugin_work_item_free(item); count++;
    }
    assert(count==PLUGIN_WORK_CAPACITY);
    plugin_work_free(pool);
    assert(atomic_load(&notifications)==count);
    pool=plugin_work_new(notify,NULL); assert(pool);
    for(unsigned i=0;i<PLUGIN_WORK_CAPACITY;i++) {
        plugin_work_item *item=calloc(1,sizeof(*item)); assert(item);
        item->kind=PLUGIN_WORK_DNS; strcpy(item->host,"localhost"); assert(plugin_work_submit(pool,item));
    }
    plugin_work_free(pool);
    assert(!plugin_work_new_with_workers(notify,NULL,0));
    assert(!plugin_work_new_with_workers(notify,NULL,PLUGIN_WORK_MAX_WORKERS+1));
    pool=plugin_work_new_with_workers(notify,NULL,3);assert(pool);
    for(unsigned i=0;i<PLUGIN_WORK_CAPACITY;i++) {
        plugin_work_item *item=calloc(1,sizeof(*item));assert(item);
        item->kind=PLUGIN_WORK_UA;item->payload=malloc(1);assert(item->payload);item->execute=hold;item->destroy=free;
        assert(plugin_work_submit(pool,item));
    }
    for(unsigned tries=0;tries<500&&atomic_load(&active)!=3;tries++) { struct timespec delay={0,1000000};nanosleep(&delay,NULL); }
    assert(atomic_load(&active)==3);
    extra=calloc(1,sizeof(*extra));assert(extra);extra->kind=PLUGIN_WORK_DNS;strcpy(extra->host,"localhost");
    assert(!plugin_work_submit(pool,extra));plugin_work_item_free(extra);atomic_store(&release_jobs,1);count=0;
    for(unsigned tries=0;tries<500&&count<PLUGIN_WORK_CAPACITY;tries++) {
        plugin_work_item *item=plugin_work_take(pool);
        if(item) { plugin_work_item_free(item);count++; }
        else { struct timespec delay={0,1000000};nanosleep(&delay,NULL); }
    }
    assert(count==PLUGIN_WORK_CAPACITY&&!atomic_load(&active));plugin_work_free(pool);
    puts("PASS bounded shared worker capacity, completion ownership and pending shutdown"); return 0;
}
