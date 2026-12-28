/* The MQTT northbound disk queue (src/plugin_spool.c): order, out-of-order confirmation, rewind,
 * restart, capacity, damaged tails and an emptied queue. Private temporary directory only. */
#include "plugin_spool.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <stdarg.h>
#include <sys/syscall.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static uint8_t buffer[PLUGIN_SPOOL_MESSAGE_MAX];

static int put(plugin_spool *s, const char *topic, const char *payload, uint64_t created)
{
    plugin_spool_message m = {created, 1, 0, topic, strlen(topic), (const uint8_t *)payload, strlen(payload)};
    return plugin_spool_append(s, &m, 1000);
}
static int take(plugin_spool *s, uint64_t *sequence, char *payload, size_t size, uint64_t *created)
{
    plugin_spool_message m;
    if (!plugin_spool_next(s, &m, sequence, buffer, sizeof(buffer))) return 0;
    snprintf(payload, size, "%.*s", (int)m.payload_size, (const char *)m.payload);
    if (created) *created = m.created_ms;
    return 1;
}
static unsigned segments(const char *dir)
{
    DIR *d = opendir(dir); unsigned n = 0;
    for (struct dirent *e; d && (e = readdir(d));) if (strstr(e->d_name, ".seg")) n++;
    if (d) closedir(d);
    return n;
}
static void last_segment(const char *dir, char *out, size_t size)
{
    DIR *d = opendir(dir); char best[256] = "";
    for (struct dirent *e; d && (e = readdir(d));) if (strstr(e->d_name, ".seg") && strcmp(e->d_name, best) > 0) snprintf(best, sizeof(best), "%s", e->d_name);
    if (d) closedir(d);
    snprintf(out, size, "%s/%s", dir, best);
}

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int hold_sync, entered;
static unsigned sync_calls;
/* Restrict fault injection to this test thread. The checkpoint worker
 * continues writing normally while the producer sees a partial write. */
static _Thread_local int short_write, read_fault;
int open(const char *path,int flags,...)
{
    if(read_fault==1 && (flags&O_ACCMODE)==O_RDWR && strstr(path,".seg")){
        read_fault=0; errno=EMFILE; return -1;
    }
    int mode=0;
    if(flags&O_CREAT){
        va_list ap; va_start(ap,flags);mode=va_arg(ap,int);va_end(ap);
    }
    return (int)syscall(SYS_openat,AT_FDCWD,path,flags,mode);
}
ssize_t pread(int fd,void *data,size_t size,off_t off)
{
    if(read_fault==2 && size==8 && off>0){
        read_fault=0; errno=EIO; return -1;
    }
    return syscall(SYS_pread64,fd,data,size,off);
}
ssize_t write(int fd, const void *data, size_t size)
{
    if (short_write == 2) { short_write = 0; errno = ENOSPC; return -1; }
    if (short_write == 1) { short_write = 2; size /= 2; }
    return syscall(SYS_write, fd, data, size);
}
int fdatasync(int fd)
{
    pthread_mutex_lock(&gate);
    sync_calls++;
    if (hold_sync) {
        entered = 1;
        pthread_cond_broadcast(&changed);
        while (hold_sync) pthread_cond_wait(&changed, &gate);
    }
    pthread_mutex_unlock(&gate);
    return (int)syscall(SYS_fdatasync, fd);
}

static void async_close(const char *dir)
{
    char text[64];
    uint64_t sequence;
    plugin_spool *s = plugin_spool_open(dir, 8u << 20);
    CHECK(s && put(s, "site/a", "first", 1) == 1);
    pthread_mutex_lock(&gate);
    hold_sync = 1;
    unsigned before = sync_calls;
    pthread_mutex_unlock(&gate);
    alarm(15);
    plugin_spool_sync(s, 5000, 0);
    pthread_mutex_lock(&gate);
    while (!entered) pthread_cond_wait(&changed, &gate);
    pthread_mutex_unlock(&gate);
    for (unsigned i = 1; i <= 32; i++) {
        CHECK(put(s, "site/a", "next", i + 1) == 1);
        plugin_spool_sync(s, (i + 1) * 5000u, 0);
    }
    CHECK(take(s, &sequence, text, sizeof(text), NULL));
    plugin_spool_done(s, sequence);
    plugin_spool_close_async(s);
    s = plugin_spool_open(dir, 8u << 20);
    CHECK(s && take(s, &sequence, text, sizeof(text), NULL) && !strcmp(text, "next"));
    plugin_spool_close_async(s);
    pthread_mutex_lock(&gate);
    hold_sync = 0;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&gate);
    plugin_spool_flush_all();
    alarm(0);
    CHECK(sync_calls == before + 3); /* initial data, coalesced data, final checkpoint */
    s = plugin_spool_open(dir, 8u << 20);
    plugin_spool_stats st;
    plugin_spool_stats_get(s, &st);
    CHECK(st.messages == 32);
    plugin_spool_close(s);
    CHECK(!plugin_spool_remove(dir));
    puts("PASS coalesced sync, asynchronous close and immediate same-directory reopen");
}

int main(void)
{
    char root[] = "/tmp/gw-spool-XXXXXX", dir[256], text[64], path[512];
    if (!mkdtemp(root)) return 2;
    snprintf(dir, sizeof(dir), "%s/spool/device", root);
    plugin_spool_stats st; uint64_t seq[8], created;
    async_close(dir);
    for(int fault=1;fault<=2;fault++){
        plugin_spool *q=plugin_spool_open(dir,8u<<20);
        for(unsigned i=0;i<200;i++) CHECK(put(q,"sample","{}",i+100)==1);
        plugin_spool_close(q);
        read_fault=fault;
        q=plugin_spool_open(dir,8u<<20);
        CHECK(!q && !read_fault); plugin_spool_close(q);
        q=plugin_spool_open(dir,8u<<20);
        plugin_spool_stats_get(q,&st);
        CHECK(st.messages==200 && !st.error && !st.dropped);
        for(unsigned i=0;i<200;i++){
            CHECK(take(q,seq,text,sizeof(text),&created) && created==i+100 && !strcmp(text,"{}"));
            plugin_spool_done(q,*seq);
        }
        plugin_spool_close(q); CHECK(!plugin_spool_remove(dir));
    }
    if(!failures)puts("PASS EMFILE and EIO abort scanning without deleting or truncating 200 intact records");

    /* Order, contents and out-of-order confirmation; rewind hands the unconfirmed ones out again. */
    plugin_spool *s = plugin_spool_open(dir, 8u << 20);
    CHECK(s);
    for (int i = 0; i < 4; i++) { snprintf(text, sizeof(text), "{\"n\": %d}", i); CHECK(put(s, "site/a", text, 100 + (uint64_t)i) == 1); }
    plugin_spool_stats_get(s, &st); CHECK(st.messages == 4 && st.oldest_ms == 100 && st.dropped == 0);
    for (int i = 0; i < 3; i++) { CHECK(take(s, &seq[i], text, sizeof(text), &created)); snprintf(path, sizeof(path), "{\"n\": %d}", i); CHECK(!strcmp(text, path) && created == 100 + (uint64_t)i); }
    plugin_spool_done(s, seq[1]); plugin_spool_stats_get(s, &st); CHECK(st.messages == 4);   /* 0 still open */
    plugin_spool_done(s, seq[0]); plugin_spool_stats_get(s, &st); CHECK(st.messages == 2 && st.oldest_ms == 102);
    plugin_spool_rewind(s);
    CHECK(take(s, &seq[2], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 2}"));
    plugin_spool_unget(s);   /* could not be sent: the same one comes next */
    CHECK(take(s, &seq[2], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 2}"));
    CHECK(take(s, &seq[3], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 3}"));
    plugin_spool_unget(s); plugin_spool_rewind(s);
    /* Restart: the position is kept; what was handed out but not confirmed comes back. */
    plugin_spool_close(s); s = plugin_spool_open(dir, 8u << 20); CHECK(s);
    plugin_spool_stats_get(s, &st); CHECK(st.messages == 2 && st.oldest_ms == 102);
    CHECK(take(s, &seq[0], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 2}"));
    CHECK(take(s, &seq[1], text, sizeof(text), NULL) && !strcmp(text, "{\"n\": 3}"));
    CHECK(!take(s, &seq[2], text, sizeof(text), NULL));
    plugin_spool_done(s, seq[0]); plugin_spool_done(s, seq[1]);
    plugin_spool_stats_get(s, &st); CHECK(st.messages == 0 && st.bytes == 0 && segments(dir) == 0);   /* emptied: files go */
    CHECK(put(s, "site/a", "after", 200) == 1 && take(s, &seq[0], text, sizeof(text), NULL) && !strcmp(text, "after"));
    plugin_spool_done(s, seq[0]); plugin_spool_close(s);

    /* All 32 slots are usable; a full window is not an empty backlog. */
    s = plugin_spool_open(dir, 8u << 20); CHECK(s);
    uint64_t window[33];
    for (unsigned i=0;i<33;i++) CHECK(put(s,"window","payload",300+i)==1);
    for (unsigned i=0;i<32;i++) CHECK(take(s,&window[i],text,sizeof(text),NULL));
    CHECK(!take(s,&window[32],text,sizeof(text),NULL) && plugin_spool_waiting(s));
    plugin_spool_done(s,window[0]);
    CHECK(take(s,&window[32],text,sizeof(text),NULL) && !plugin_spool_waiting(s));
    for (unsigned i=1;i<33;i++) plugin_spool_done(s,window[i]);
    plugin_spool_stats_get(s,&st); CHECK(st.messages==0); plugin_spool_close(s);

    /* Capacity: 8 MiB of 4 KiB messages; the oldest whole segments go, the count says how many. */
    s = plugin_spool_open(dir, 8u << 20); CHECK(s);
    char *big = malloc(4097); memset(big, 'x', 4096); big[4096] = 0;
    unsigned appended = 0;
    for (; appended < 2600; appended++) CHECK(put(s, "site/big", big, 1000 + appended) == 1);
    plugin_spool_stats_get(s, &st);
    CHECK(st.dropped > 0 && st.messages + st.dropped == appended && st.bytes <= 8u << 20 && segments(dir) <= 9);
    CHECK(st.oldest_ms == 1000 + st.dropped);
    /* Outstanding messages in a dropped segment are forgotten; the next one is the oldest kept. */
    CHECK(take(s, &seq[0], text, sizeof(text), &created) && created == 1000 + st.dropped);
    for (unsigned i = 0; i < 300; i++) CHECK(put(s, "site/big", big, 5000 + i) == 1);
    plugin_spool_stats_get(s, &st);
    CHECK(take(s, &seq[1], text, sizeof(text), &created) && created == st.oldest_ms);
    free(big); plugin_spool_close(s); plugin_spool_remove(dir);

    /* A damaged tail (power cut mid-write) is cut off at open; earlier records stay. */
    s = plugin_spool_open(dir, 8u << 20);
    CHECK(put(s, "site/a", "kept", 1) == 1 && put(s, "site/a", "torn", 2) == 1); plugin_spool_close(s);
    last_segment(dir, path, sizeof(path)); struct stat sb; CHECK(!stat(path, &sb) && !truncate(path, sb.st_size - 3));
    s = plugin_spool_open(dir, 8u << 20); plugin_spool_stats_get(s, &st); CHECK(st.messages == 1);
    CHECK(take(s, &seq[0], text, sizeof(text), NULL) && !strcmp(text, "kept"));
    CHECK(put(s, "site/a", "next", 3) == 1 && take(s, &seq[1], text, sizeof(text), NULL) && !strcmp(text, "next"));
    plugin_spool_close(s);
    /* A flipped byte fails the checksum: that record and the rest of the segment are cut. */
    last_segment(dir, path, sizeof(path)); int fd = open(path, O_RDWR); CHECK(fd >= 0 && pwrite(fd, "?", 1, 22) == 1); close(fd);
    s = plugin_spool_open(dir, 8u << 20); plugin_spool_stats_get(s, &st); CHECK(st.messages == 0 && st.bytes == 0); plugin_spool_close(s);
    CHECK(!plugin_spool_remove(dir));

    /* Two isolated HTTP destinations share the same limit; oldest wins eviction.
     * Device deletion waits for both checkpoints and never follows a symlink. */
    char a[640], b[640], link_path[640];
    snprintf(a, sizeof(a), "%s/h2-%064d", dir, 1);
    snprintf(b, sizeof(b), "%s/h2-%064d", dir, 2);
    snprintf(link_path, sizeof(link_path), "%s/h2-%064d", dir, 3);
    plugin_spool *group[] = {plugin_spool_open(a, 50), plugin_spool_open(b, 50)};
    plugin_spool_message msg = {1, 0, 0, "topic", 5, (const uint8_t *)"x", 1};
    CHECK(plugin_spool_append_shared(group[0], &msg, 1000, group, 2) == 1);
    msg.created_ms++;
    CHECK(plugin_spool_append_shared(group[1], &msg, 1000, group, 2) == 1);
    plugin_spool_stats_get(group[0], &st); CHECK(st.dropped == 1 && !st.messages);
    plugin_spool_stats_get(group[1], &st); CHECK(st.messages == 1 && !st.dropped);
    plugin_spool_close_async(group[0]); plugin_spool_close_async(group[1]);
    CHECK(!symlink(root, link_path)); CHECK(!plugin_spool_remove(dir)); CHECK(!access(root, F_OK));
    /* At 8 MiB, the next successful insertion evicts one 1 MiB segment.
     * Failed opens and short writes must leave all 8192 old messages intact. */
    group[0]=plugin_spool_open(a,8u<<20);group[1]=plugin_spool_open(b,8u<<20);
    uint8_t payload[999]={0};
    msg.payload=payload;msg.payload_size=sizeof(payload);
    for(unsigned i=0;i<8192;i++){
        msg.created_ms=100+i;
        CHECK(plugin_spool_append_shared(group[0],&msg,1000,group,2)==1);
    }
    plugin_spool_stats_get(group[0],&st);CHECK(st.bytes==(8u<<20));
    CHECK(!rmdir(b));
    CHECK(plugin_spool_append_shared(group[1],&msg,1100,group,2)==-1);
    CHECK(!mkdir(b,0700));
    short_write=1;
    CHECK(plugin_spool_append_shared(group[1],&msg,1200,group,2)==-1);
    CHECK(!short_write && !segments(b));
    plugin_spool_stats_get(group[0],&st);CHECK(st.messages==8192 && !st.dropped);
    plugin_spool_close(group[0]);plugin_spool_close(group[1]);
    group[0]=plugin_spool_open(a,8u<<20);group[1]=plugin_spool_open(b,8u<<20);
    plugin_spool_stats_get(group[0],&st);CHECK(st.messages==8192 && !st.dropped && st.oldest_ms==100);
    CHECK(plugin_spool_append_shared(group[1],&msg,1300,group,2)==1);
    plugin_spool_stats_get(group[0],&st);CHECK(st.messages==7168 && st.dropped==1024);
    plugin_spool_stats_get(group[1],&st);CHECK(st.messages==1);
    CHECK(take(group[1],seq,text,sizeof(text),NULL));
    CHECK(!plugin_spool_attempt(group[1],seq[0]));
    plugin_spool_unget(group[1]);
    plugin_spool_close(group[0]);plugin_spool_close(group[1]);
    group[1]=plugin_spool_open(b,8u<<20);
    CHECK(take(group[1],seq,text,sizeof(text),NULL));
    CHECK(plugin_spool_attempt(group[1],seq[0]));
    plugin_spool_close(group[1]);
    CHECK(!plugin_spool_remove(dir));
    if(!failures)puts("PASS shared HTTP quota, failed open, partial write, restart, attempt watermark and successful eviction");
    /* Returning the sole exception to the active queue frees its whole
     * segment. An unrelated, older route must not fund a temporary copy. */
    plugin_spool *all[]={plugin_spool_open(a,8u<<20),plugin_spool_open(b,8u<<20),plugin_spool_open(link_path,8u<<20)};
    for(unsigned i=0;i<8192;i++){
        msg.created_ms=i+100;
        CHECK(plugin_spool_append_shared(all[i==8191],&msg,1000,all,3)==1);
    }
    CHECK(take(all[1],seq,text,sizeof(text),NULL));
    CHECK(!plugin_spool_append_if_room(all[2],&msg,1000,all,3));
    CHECK(!plugin_spool_move(all[1],*seq,all[2],"larger",0,0,1000,all,3));
    CHECK(!plugin_spool_held(all[1]));
    CHECK(take(all[1],seq,text,sizeof(text),NULL));
    CHECK(plugin_spool_move(all[1],*seq,all[2],"h",0,0,1000,all,3));
    for(int i=0;i<3;i++){
        plugin_spool_close(all[i]);
        all[i]=plugin_spool_open(i==0?a:i==1?b:link_path,8u<<20);
        plugin_spool_stats_get(all[i],&st);
        CHECK(!st.dropped && st.messages==(i==0?8191u:i==1?0u:1u));
        plugin_spool_close(all[i]);
    }
    CHECK(!plugin_spool_remove(dir));
    if(!failures)puts("PASS 8 MiB cross-queue transfer respects final size and preserves all 8191 unrelated records");
    /* A permanent rejection must free the active head even at exactly
     * 8 MiB, including a pending transfer left by an older process. */
    all[0]=plugin_spool_open(a,8u<<20);
    all[1]=plugin_spool_open(b,8u<<20);
    all[2]=plugin_spool_open(link_path,8u<<20);
    for(unsigned i=0;i<8192;i++){
        msg.created_ms=i+100;
        CHECK(plugin_spool_append_shared(all[i!=0],&msg,1000,all,3)==1);
    }
    CHECK(take(all[1],seq,text,sizeof(text),&created) && created==101);
    CHECK(!plugin_spool_move(all[1],*seq,NULL,"rejected",0,1,1000,all,3));
    CHECK(plugin_spool_held(all[1]));
    plugin_spool_close(all[1]);
    all[1]=plugin_spool_open(b,8u<<20);
    CHECK(plugin_spool_held(all[1]) && plugin_spool_resume(all[1],all[2],1100,all,3));
    CHECK(!plugin_spool_held(all[1]));
    CHECK(plugin_spool_append_draining(all[1],&msg,1200,all,3)==PLUGIN_SPOOL_DEFER);
    for(unsigned i=0;i<2;i++){
        CHECK(take(all[1],seq,text,sizeof(text),&created) && created==102+i);
        plugin_spool_done(all[1],*seq);
    }
    msg.created_ms++;
    CHECK(plugin_spool_append_draining(all[1],&msg,1300,all,3)==1);
    for(int i=0;i<3;i++){
        plugin_spool_close(all[i]);
        all[i]=plugin_spool_open(i==0?a:i==1?b:link_path,8u<<20);
        plugin_spool_stats_get(all[i],&st);
        CHECK(!st.dropped && !st.error && st.messages==(i==1?8189u:1u));
        CHECK(take(all[i],seq,text,sizeof(text),&created) && created==(i==0?100u:i==1?104u:101u));
        plugin_spool_close(all[i]);
    }
    CHECK(!plugin_spool_remove(dir));
    if(!failures)puts("PASS full active FIFO resumes a mandatory rejection without evicting either route");
    char cleanup[600]; snprintf(cleanup, sizeof(cleanup), "rm -rf %s", root); if (system(cleanup)) {}
    if (failures) { fprintf(stderr, "%d spool checks failed\n", failures); return 1; }
    puts("PASS MQTT northbound disk queue: order, out-of-order confirmation, rewind, restart, capacity, damaged tails, emptied queue");
    return 0;
}
