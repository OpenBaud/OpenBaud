#ifndef GW_PROTO_MQTT_H
#define GW_PROTO_MQTT_H
#include "proto_crypto.h"
#define PC_MQTT_PACKET_MAX 16384u
#define PC_MQTT_INFLIGHT 128u   /* 32 live and 32 resent reports, control replies, subscriptions (docs/94 §15) */
typedef struct pc_mqtt pc_mqtt;
enum pc_mqtt_event_type {
    PC_MQTT_CONNECTED, PC_MQTT_SUBSCRIBED, PC_MQTT_UNSUBSCRIBED,
    PC_MQTT_PUBLISHED, PC_MQTT_MESSAGE, PC_MQTT_REFUSED
};
typedef struct {
    enum pc_mqtt_event_type type;
    unsigned id,qos,retain,duplicate,session_present,code;
    pc_span topic,payload;
} pc_mqtt_event;
/* Event spans are borrowed for the callback only. No blocking work in callbacks.
 * Returning zero rejects processing and closes the MQTT connection. */
typedef int (*pc_mqtt_event_fn)(void *owner, const pc_mqtt_event *event);
typedef struct {
    pc_span client_id,username,password,will_topic,will_payload;
    uint16_t keep_alive;
    unsigned clean_session,will_qos,will_retain;
    uint32_t timeout_ms;
    pc_mqtt_event_fn event;
    void *owner;
} pc_mqtt_config;
enum pc_mqtt_state { PC_MQTT_INITIAL, PC_MQTT_CONNECTING, PC_MQTT_ONLINE, PC_MQTT_STOPPED, PC_MQTT_FAILED };
pc_mqtt *pc_mqtt_new(const pc_mqtt_config *config);
void pc_mqtt_free(pc_mqtt *mqtt);
int pc_mqtt_start(pc_mqtt *mqtt, uint64_t now_ms);
/* Copies bounded TLS plaintext. Processing is scheduled separately with a budget. */
int pc_mqtt_input(pc_mqtt *mqtt, pc_span input);
size_t pc_mqtt_input_room(const pc_mqtt *mqtt);   /* bytes pc_mqtt_input takes now; pc_mqtt_step frees more */
int pc_mqtt_step(pc_mqtt *mqtt, uint64_t now_ms, unsigned packet_budget);
int pc_mqtt_has_work(const pc_mqtt *mqtt);
pc_span pc_mqtt_output(const pc_mqtt *mqtt);
/* written consumes bytes handed to transport. sent confirms ALL consumed bytes reached
 * the socket; callers must not consume the next batch before confirming this one. */
int pc_mqtt_written(pc_mqtt *mqtt, size_t size);
void pc_mqtt_sent(pc_mqtt *mqtt, uint64_t now_ms);
/* 1 queued, 0 backpressure/inflight limit, -1 invalid or failed. */
int pc_mqtt_subscribe(pc_mqtt *mqtt, pc_span filter, unsigned qos, uint16_t *id);
int pc_mqtt_unsubscribe(pc_mqtt *mqtt, pc_span filter, uint16_t *id);
int pc_mqtt_publish(pc_mqtt *mqtt, pc_span topic, pc_span payload,
                     unsigned qos, unsigned retain, uint16_t *id);
/* Begins graceful draining: response timeouts yield to the caller's close deadline.
 * Retry until 1, or use disconnect_now when that bounded deadline expires. */
int pc_mqtt_disconnect(pc_mqtt *mqtt);
/* DISCONNECT behind everything queued, acknowledgements outstanding or not: the device is going away and the
 * broker must not publish the will. 1 queued, 0 no room, -1 not online. */
int pc_mqtt_disconnect_now(pc_mqtt *mqtt);
enum pc_mqtt_state pc_mqtt_status(const pc_mqtt *mqtt);
const char *pc_mqtt_error(const pc_mqtt *mqtt);
int pc_mqtt_utf8(pc_span text);
int pc_mqtt_topic(pc_span text, int filter);
size_t pc_mqtt_memory(const pc_mqtt *mqtt);
#endif
