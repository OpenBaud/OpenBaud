#ifndef PC_VALUE_H
#define PC_VALUE_H
#include <stddef.h>
#include <stdint.h>

/* Typed values are independent of JSON and the transport. Times are explicit:
 * timestamp_ms is Unix time; observed_ms is the owner's monotonic clock. */
enum pc_value_type { PC_VALUE_BOOL, PC_VALUE_I16, PC_VALUE_U16, PC_VALUE_I32,
                     PC_VALUE_U32, PC_VALUE_F32, PC_VALUE_F64, PC_VALUE_I8, PC_VALUE_U8 };
enum pc_value_quality { PC_VALUE_GOOD, PC_VALUE_BAD, PC_VALUE_STALE, PC_VALUE_UNCERTAIN };
enum pc_value_access { PC_VALUE_READ = 1, PC_VALUE_WRITE = 2 };
enum pc_value_write { PC_WRITE_NONE, PC_WRITE_LOCAL, PC_WRITE_ACKNOWLEDGED, PC_WRITE_UNCERTAIN, PC_WRITE_REJECTED };
typedef struct {
    double value;
    uint64_t timestamp_ms, observed_ms, revision, written_ms;
    enum pc_value_type type;
    enum pc_value_quality quality;
    unsigned access;
    enum pc_value_write write_result;
} pc_value;
/* Record one PLC observation. A non-finite sample marks this point bad while
 * keeping its last finite value for diagnostics. */
void pc_value_observe_number(pc_value *, double sample, uint64_t observed_ms, uint64_t timestamp_ms);
typedef struct pc_values pc_values;
pc_values *pc_values_new(size_t capacity);
void pc_values_free(pc_values *);
void pc_values_clear(pc_values *);
int pc_values_set(pc_values *, const char *key, const pc_value *);
int pc_values_get(const pc_values *, const char *key, uint64_t now_ms,
                  uint64_t max_age_ms, pc_value *out);
size_t pc_values_count(const pc_values *);
int pc_value_key(const char *);
const char *pc_value_type_name(enum pc_value_type);
#endif
