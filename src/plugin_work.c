#include "plugin_work.h"
#include <arpa/inet.h>
#include <netdb.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct plugin_work {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_t threads[PLUGIN_WORK_MAX_WORKERS];
    plugin_work_item *pending[PLUGIN_WORK_CAPACITY], *done[PLUGIN_WORK_CAPACITY];
    unsigned head, count, done_head, done_count, outstanding, started;
    int stop;
    void (*notify)(void *);
    void *owner;
};
void plugin_work_item_free(plugin_work_item *item)
{
    if (!item) return;
    pc_tls_free_job(item->tls);
    if(item->destroy) item->destroy(item->payload);
    pc_wipe(item,sizeof(*item)); free(item);
}
static void resolve(plugin_work_item *item)
{
    struct addrinfo hints={.ai_family=AF_UNSPEC,.ai_socktype=SOCK_STREAM}, *list=NULL;
    item->error=getaddrinfo(item->host,NULL,&hints,&list);
    if (item->error) return;
    for (struct addrinfo *p=list; p && item->address_count<PLUGIN_WORK_ADDRESSES; p=p->ai_next) {
        char text[46]; const void *address=NULL;
        if (p->ai_family==AF_INET) address=&((struct sockaddr_in *)p->ai_addr)->sin_addr;
        else if (p->ai_family==AF_INET6) address=&((struct sockaddr_in6 *)p->ai_addr)->sin6_addr;
        if (!address || !inet_ntop(p->ai_family,address,text,sizeof(text))) continue;
        unsigned i=0;
        for (; i<item->address_count; i++) if (!strcmp(item->addresses[i],text)) break;
        if (i==item->address_count) strcpy(item->addresses[item->address_count++],text);
    }
    freeaddrinfo(list);
    if (!item->address_count) item->error=EAI_NONAME;
}
static void *run(void *context)
{
    plugin_work *pool=context;
    for (;;) {
        pthread_mutex_lock(&pool->lock);
        while (!pool->count && !pool->stop) pthread_cond_wait(&pool->changed,&pool->lock);
        if (pool->stop) { pthread_mutex_unlock(&pool->lock); return NULL; }
        plugin_work_item *item=pool->pending[pool->head];
        pool->head=(pool->head+1)%PLUGIN_WORK_CAPACITY; pool->count--;
        pthread_mutex_unlock(&pool->lock);
        if (item->kind==PLUGIN_WORK_TLS) pc_tls_execute_job(item->tls);
        else if(item->kind==PLUGIN_WORK_DNS) resolve(item);
        else if(item->kind==PLUGIN_WORK_UA&&item->execute) item->execute(item->payload);
        pthread_mutex_lock(&pool->lock);
        pool->done[(pool->done_head+pool->done_count)%PLUGIN_WORK_CAPACITY]=item;
        pool->done_count++;
        pthread_mutex_unlock(&pool->lock);
        pool->notify(pool->owner);
    }
}
plugin_work *plugin_work_new(void (*notify)(void *), void *owner)
{ return plugin_work_new_with_workers(notify,owner,2); }
plugin_work *plugin_work_new_with_workers(void (*notify)(void *),void *owner,unsigned workers)
{
    if (!notify||!workers||workers>PLUGIN_WORK_MAX_WORKERS) return NULL;
    plugin_work *pool=calloc(1,sizeof(*pool)); if (!pool) return NULL;
    pool->notify=notify; pool->owner=owner;
    if (pthread_mutex_init(&pool->lock,NULL)) { free(pool); return NULL; }
    if (pthread_cond_init(&pool->changed,NULL)) { pthread_mutex_destroy(&pool->lock); free(pool); return NULL; }
    for (; pool->started<workers; pool->started++) {
        if (pthread_create(&pool->threads[pool->started],NULL,run,pool)) { plugin_work_free(pool); return NULL; }
    }
    return pool;
}
int plugin_work_submit(plugin_work *pool, plugin_work_item *item)
{
    if (!pool || !item||item->kind<PLUGIN_WORK_TLS||item->kind>PLUGIN_WORK_UA||
        (item->kind==PLUGIN_WORK_UA&&(!item->payload||!item->execute||!item->destroy))) return 0;
    pthread_mutex_lock(&pool->lock);
    int accepted=!pool->stop && pool->outstanding<PLUGIN_WORK_CAPACITY;
    if (accepted) {
        pool->pending[(pool->head+pool->count)%PLUGIN_WORK_CAPACITY]=item;
        pool->count++; pool->outstanding++; pthread_cond_signal(&pool->changed);
    }
    pthread_mutex_unlock(&pool->lock); return accepted;
}
plugin_work_item *plugin_work_take(plugin_work *pool)
{
    if (!pool) return NULL;
    pthread_mutex_lock(&pool->lock);
    plugin_work_item *item=NULL;
    if (pool->done_count) {
        item=pool->done[pool->done_head]; pool->done_head=(pool->done_head+1)%PLUGIN_WORK_CAPACITY;
        pool->done_count--; pool->outstanding--;
    }
    pthread_mutex_unlock(&pool->lock); return item;
}
plugin_work_item *plugin_work_cancel(plugin_work *pool,uint64_t owner)
{
    if(!pool) return NULL;
    pthread_mutex_lock(&pool->lock);plugin_work_item *item=NULL;
    for(unsigned kind=0;kind<2&&!item;kind++) {
        plugin_work_item **queue=kind?pool->done:pool->pending;
        unsigned head=kind?pool->done_head:pool->head,*count=kind?&pool->done_count:&pool->count;
        for(unsigned i=0;i<*count;i++) {
            unsigned index=(head+i)%PLUGIN_WORK_CAPACITY;
            if(queue[index]->owner!=owner) continue;
            item=queue[index];
            for(unsigned j=i;j+1<*count;j++) queue[(head+j)%PLUGIN_WORK_CAPACITY]=queue[(head+j+1)%PLUGIN_WORK_CAPACITY];
            queue[(head+*count-1)%PLUGIN_WORK_CAPACITY]=NULL;(*count)--;pool->outstanding--;break;
        }
    }
    pthread_mutex_unlock(&pool->lock);return item;
}
void plugin_work_free(plugin_work *pool)
{
    if (!pool) return;
    pthread_mutex_lock(&pool->lock); pool->stop=1; pthread_cond_broadcast(&pool->changed); pthread_mutex_unlock(&pool->lock);
    for (unsigned i=0; i<pool->started; i++) pthread_join(pool->threads[i],NULL);
    while (pool->count) {
        plugin_work_item_free(pool->pending[pool->head]); pool->head=(pool->head+1)%PLUGIN_WORK_CAPACITY; pool->count--;
    }
    plugin_work_item *item; while ((item=plugin_work_take(pool))) plugin_work_item_free(item);
    pthread_cond_destroy(&pool->changed); pthread_mutex_destroy(&pool->lock); free(pool);
}
