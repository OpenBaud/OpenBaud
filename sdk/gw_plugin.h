#ifndef GATEWAY_PLUGIN_SDK_1
#define GATEWAY_PLUGIN_SDK_1
/* SDK 1: freestanding C -> wasm32. All I/O is asynchronous; no guest threads. */
typedef unsigned char gw_u8;
typedef unsigned int gw_u32;
#define GW_EXPORT(name) __attribute__((export_name(name)))
__attribute__((import_module("gw"), import_name("call"))) extern int gw_host(int operation, int a, int b,
                                                                             int c);
extern gw_u8 gw_input[8192];
GW_EXPORT("gw_buffer") int gw_buffer(void);
#ifdef GW_PLUGIN_IMPLEMENTATION
gw_u8 gw_input[8192];
GW_EXPORT("gw_buffer") int gw_buffer(void)
{
    return (int)gw_input;
}
#endif
enum { GW_CONNECTED = 1, GW_DATA = 2, GW_CLOSED = 3, GW_TIMER = 4, GW_SENT = 5 };
static inline unsigned gw_length(const char *s)
{
    unsigned n = 0;
    while (s[n])
        n++;
    return n;
}
static inline int gw_config(const char *key, char *out, unsigned capacity)
{
    return gw_host(1, (int)key, (int)out, (int)capacity);
}
static inline int gw_argument(const char *key, char *out, unsigned capacity)
{
    return gw_host(2, (int)key, (int)out, (int)capacity);
}
static inline int gw_open(const char *channel)
{
    return gw_host(3, (int)channel, 0, 0);
}
static inline int gw_send(int channel, const void *bytes, unsigned length)
{
    return gw_host(4, channel, (int)bytes, (int)length);
}
static inline int gw_close(int channel)
{
    return gw_host(5, channel, 0, 0);
}
static inline int gw_after(unsigned milliseconds)
{
    return gw_host(6, (int)milliseconds, 0, 0);
}
static inline int gw_publish(const char *json)
{
    return gw_host(7, (int)json, (int)gw_length(json), 0);
}
static inline int gw_log_message(const char *message)
{
    return gw_host(8, (int)message, (int)gw_length(message), 0);
}
static inline int gw_reply(const char *json)
{
    return gw_host(9, (int)json, (int)gw_length(json), 0);
}
static inline int gw_number(const char *s)
{
    unsigned n = 0;
    int sign = 1;
    if (*s == '-') {
        sign = -1;
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        unsigned d = (unsigned)(*s++ - '0');
        if (n > (2147483647u - d) / 10u)
            return sign * 2147483647;
        n = n * 10u + d;
    }
    return (int)n * sign;
}
/* Implement all four exports. Return 0 on success. Payload lives in gw_input.
 * gw_call receives {"tool":"name","arguments":{...}}; gw_argument reads args.
 * Return a JSON result using gw_reply, or complete asynchronously from an event. */
GW_EXPORT("gw_start") int gw_start(void);
GW_EXPORT("gw_event") int gw_event(int event, int channel, int length);
GW_EXPORT("gw_call") int gw_call(int length);
GW_EXPORT("gw_stop") int gw_stop(void);
#endif
