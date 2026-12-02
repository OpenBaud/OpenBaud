/* Nonblocking serial/half-duplex owner. Kernel RS485 controls direction; no
 * tcdrain, blocking read, per-port thread or packet-path JSON. */
#include "modbus_rtu.h"
#include "serial_ports.h"
#include <linux/serial.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/timerfd.h>
#include <termios.h>

struct modbus_rtu {
    int serial,epoll,timer,mark,transmitting,empty_seen;
    pc_rtu frame;pc_modbus *core;modbus_rtu_stats stats;
    unsigned char output[256];size_t length,offset;
    uint64_t char_us,wire_until,drained_at,tx_deadline;
    uint64_t write_id;unsigned char write_request[6];
};
static uint64_t micros(void)
{ struct timespec ts;clock_gettime(CLOCK_MONOTONIC,&ts);return (uint64_t)ts.tv_sec*1000000+(uint64_t)ts.tv_nsec/1000; }
static int fail(char *error,size_t size,const char *reason)
{ snprintf(error,size,"%s: %s",reason,strerror(errno));return -1; }
static int arm(modbus_rtu *s,uint64_t now)
{
    uint64_t at=s->transmitting?now+1000:pc_rtu_deadline(&s->frame);
    struct itimerspec timer={0};timer.it_value.tv_sec=(time_t)(at/1000000);timer.it_value.tv_nsec=(long)(at%1000000)*1000;
    return timerfd_settime(s->timer,TFD_TIMER_ABSTIME,&timer,NULL);
}
static int interest(modbus_rtu *s)
{ struct epoll_event e={.events=EPOLLIN|(s->length?EPOLLOUT:0),.data.u32=1};return epoll_ctl(s->epoll,EPOLL_CTL_MOD,s->serial,&e); }
modbus_rtu *modbus_rtu_new(const modbus_rtu_config *c,pc_modbus *core,char *error,size_t size)
{
    modbus_rtu *s=calloc(1,sizeof(*s));if(!s) return NULL;
    s->serial=s->timer=s->epoll=-1;s->core=core;
    s->serial=serial_ports_open(c->path,c->baud,8,c->parity,c->stop_bits,c->rs485);
    if(s->serial<0) { fail(error,size,"无法独占打开串口，请检查端口占用、串口映射及 RS485 支持");goto bad; }
    /* PARMRK exposes parity/framing errors without silently changing bytes. */
    struct termios term;
    if(tcgetattr(s->serial,&term)) goto bad;
    term.c_iflag&=~(IGNPAR|ISTRIP|IGNBRK|BRKINT);term.c_iflag|=INPCK|PARMRK;
    if(tcsetattr(s->serial,TCSANOW,&term)||tcflush(s->serial,TCIOFLUSH)) goto bad;
    unsigned bits=1+8+c->stop_bits+(strcmp(c->parity,"none")!=0);
    s->char_us=((uint64_t)bits*1000000+c->baud-1)/c->baud;
    pc_rtu_init(&s->frame,c->unit,c->baud,bits,micros());
    s->epoll=epoll_create1(EPOLL_CLOEXEC);s->timer=timerfd_create(CLOCK_MONOTONIC,TFD_NONBLOCK|TFD_CLOEXEC);
    if(s->epoll<0||s->timer<0) goto bad;
    struct epoll_event ev={.events=EPOLLIN,.data.u32=1};
    if(epoll_ctl(s->epoll,EPOLL_CTL_ADD,s->serial,&ev)) goto bad;
    ev.data.u32=2;if(epoll_ctl(s->epoll,EPOLL_CTL_ADD,s->timer,&ev)||arm(s,micros())) goto bad;
    return s;
bad:
    if(!*error) fail(error,size,"Modbus RTU 串口初始化失败");
    modbus_rtu_free(s);return NULL;
}
static void receive(modbus_rtu *s,const unsigned char *p,size_t n,uint64_t now)
{
    s->stats.rx_bytes+=n;
    if(s->transmitting||s->write_id) { s->mark=0;return; } /* Includes local echo. */
    unsigned char clean[512];size_t used=0;int bad=0;
    for(size_t i=0;i<n;i++) {
        unsigned char b=p[i];
        if(!s->mark) { if(b==255) s->mark=1;else clean[used++]=b; }
        else if(s->mark==1) { if(b==255) { clean[used++]=255;s->mark=0; } else { s->mark=2;bad=1; } }
        else { s->mark=0;bad=1; }
    }
    if(used) pc_rtu_feed(&s->frame,clean,used,now);
    /* An incomplete marker must also wait for a boundary and be rejected. */
    if(s->mark||bad) { s->frame.active=1;s->frame.last_us=now; }
    if(bad) s->frame.bad=1;
}
int modbus_rtu_poll(modbus_rtu *s,char *error,size_t size)
{
    struct epoll_event events[2];int n=epoll_wait(s->epoll,events,2,0);
    if(n<0&&errno!=EINTR) return fail(error,size,"RTU 事件处理失败");
    int ready=0;
    for(int i=0;i<n;i++) {
        if(events[i].data.u32==1) ready|=events[i].events;
        else { uint64_t count;ssize_t got=read(s->timer,&count,sizeof(count));(void)got; }
    }
    if(ready&(EPOLLERR|EPOLLHUP)) { errno=EIO;return fail(error,size,"串口已断开"); }
    if(ready&EPOLLIN) {
        /* Drain at most 1024 bytes per turn, including parity markers. */
        for(unsigned i=0;i<2;i++) {
            unsigned char data[512];ssize_t got=read(s->serial,data,sizeof(data));
            if(got>0) receive(s,data,(size_t)got,micros());
            else if(!got) { errno=EIO;return fail(error,size,"串口已断开"); }
            else if(errno==EINTR) continue;
            else if(errno==EAGAIN) break;
            else return fail(error,size,"串口接收失败");
        }
    }
    uint64_t now=micros();
    if(s->transmitting) {
        if(now>=s->tx_deadline) { errno=ETIMEDOUT;return fail(error,size,"串口发送超时"); }
        if(s->length) {
            ssize_t sent=write(s->serial,s->output+s->offset,s->length-s->offset);
            if(sent>0) {
                s->offset+=(size_t)sent;s->stats.tx_bytes+=(uint64_t)sent;
                s->wire_until=(s->wire_until>now?s->wire_until:now)+(uint64_t)sent*s->char_us;
                if(s->offset==s->length) { s->length=s->offset=0;if(interest(s)) return fail(error,size,"串口事件更新失败"); }
            } else if(sent<0&&errno!=EAGAIN&&errno!=EINTR) return fail(error,size,"串口发送失败");
        } else {
            int queued=0;if(ioctl(s->serial,TIOCOUTQ,&queued)) return fail(error,size,"串口发送队列查询失败");
            if(queued==0&&now>=s->wire_until) {
                int line=0;int empty=ioctl(s->serial,TIOCSERGETLSR,&line)==0?(line&TIOCSER_TEMT)!=0:1;
                if(empty) {
                    if(!s->empty_seen) { s->empty_seen=1;s->drained_at=now; }
                    if(now>=s->drained_at+s->char_us) {
                        s->transmitting=0;s->mark=0;pc_rtu_reset(&s->frame,now);
                    }
                }
            }
        }
    } else {
        uint64_t deadline=pc_rtu_deadline(&s->frame);
        if(deadline&&now>=deadline) {
            if(s->mark) { s->frame.bad=1;s->mark=0; }
            uint64_t pending=0;s->length=pc_rtu_finish_async(&s->frame,s->core,now,gw_wall_ms(),s->output,sizeof(s->output),&pending);
            /* Only a unicast reserves the serial bus for a deferred reply. */
            if(pending && s->frame.bytes[0]!=0) {
                s->write_id=pending;
                memcpy(s->write_request,s->frame.bytes,sizeof(s->write_request));
            }
            if(s->length) { s->transmitting=1;s->empty_seen=0;s->wire_until=now;s->tx_deadline=now+5000000;if(interest(s)) return fail(error,size,"串口事件更新失败"); }
        }
    }
    if(arm(s,now)) return fail(error,size,"串口定时器更新失败");
    return 0;
}
int modbus_rtu_fd(const modbus_rtu *s) { return s?s->epoll:-1; }
modbus_rtu_stats modbus_rtu_snapshot(const modbus_rtu *s)
{
    modbus_rtu_stats st={0};if(!s) return st;st=s->stats;
    st.frames=s->frame.frames;st.crc_errors=s->frame.crc_errors;st.invalid_frames=s->frame.invalid_frames;
    st.ignored_units=s->frame.ignored_units;st.broadcasts=s->frame.broadcasts;return st;
}
void modbus_rtu_free(modbus_rtu *s)
{ if(s) { serial_ports_close(s->serial);if(s->timer>=0) close(s->timer);if(s->epoll>=0) close(s->epoll);free(s); } }
void modbus_rtu_write_complete(modbus_rtu *s,uint64_t id,unsigned code)
{
    if(!s||s->write_id!=id||!id)return;
    s->write_id=0;uint64_t now=micros();pc_rtu_reset(&s->frame,now);
    size_t len=code?3:6;memcpy(s->output,s->write_request,len);
    if(code){s->output[1]|=128;s->output[2]=(unsigned char)code;}
    uint16_t crc=pc_rtu_crc(s->output,len);s->output[len++]=(unsigned char)crc;s->output[len++]=(unsigned char)(crc>>8);
    s->length=len;s->offset=0;s->transmitting=1;s->empty_seen=0;s->wire_until=now;s->tx_deadline=now+5000000;
    (void)interest(s);(void)arm(s,now);
}
