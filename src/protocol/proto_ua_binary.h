#ifndef GW_PROTO_UA_BINARY_H
#define GW_PROTO_UA_BINARY_H
#include "proto_crypto.h"
/* Bounded UA Binary cursors. Readers return spans into caller-owned messages.
 * All failures latch. No allocation, alignment assumptions or host endianness. */
typedef struct { const uint8_t *p;size_t n,at;int bad; } ua_reader;
typedef struct { uint8_t *p;size_t n,at;int bad; } ua_writer;
typedef struct { uint16_t ns;uint8_t kind;uint32_t number;pc_span text; } ua_node;
typedef struct { ua_node id;uint8_t encoding;pc_span body; } ua_extension;
typedef struct { uint8_t type,array;int32_t count;pc_span encoded; } ua_variant;
typedef struct { ua_variant value;uint32_t status;int64_t source_time,server_time;uint8_t mask; } ua_data_value;
ua_reader ua_read(pc_span);
ua_writer ua_write(void *,size_t);
pc_span ua_take(ua_reader *,size_t);
void ua_bytes(ua_writer *,const void *,size_t);
uint8_t ua_u8(ua_reader *);
uint16_t ua_u16(ua_reader *);
uint32_t ua_u32(ua_reader *);
uint64_t ua_u64(ua_reader *);
double ua_double(ua_reader *);
void ua_put8(ua_writer *,uint8_t);
void ua_put16(ua_writer *,uint16_t);
void ua_put32(ua_writer *,uint32_t);
void ua_put64(ua_writer *,uint64_t);
void ua_put_double(ua_writer *,double);
pc_span ua_string(ua_reader *);
void ua_put_string(ua_writer *,pc_span);
void ua_cstring(ua_writer *,const char *);
int ua_utf8(pc_span);
int ua_text_is(pc_span,const char *);
ua_node ua_node_read(ua_reader *);
ua_node ua_expanded_read(ua_reader *,pc_span *namespace_uri,uint32_t *server_index);
int ua_node_format(ua_node,char *,size_t);
void ua_node_write(ua_writer *,ua_node);
ua_node ua_numeric(uint16_t,uint32_t);
int ua_node_equal(ua_node,ua_node);
int ua_node_parse(const char *,ua_node *);
ua_extension ua_extension_read(ua_reader *);
void ua_null_extension(ua_writer *);
void ua_localized(ua_writer *,const char *);
void ua_skip_localized(ua_reader *);
void ua_skip_diagnostic(ua_reader *,unsigned);
ua_variant ua_variant_read(ua_reader *);
ua_data_value ua_data_read(ua_reader *);
/* Numeric scalars and numeric arrays, exact conversion range enforced. */
int ua_variant_number(ua_variant,size_t,double *);
int ua_number_valid(unsigned,double);
void ua_number(ua_writer *,unsigned,double);
int64_t ua_datetime(uint64_t epoch_ms);
uint64_t ua_epoch_ms(int64_t);
#endif
