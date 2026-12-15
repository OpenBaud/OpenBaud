#ifndef PC_DLT645_H
#define PC_DLT645_H
#include <stddef.h>
#include <stdint.h>

/* DL/T 645-2007 single-item reads. Address bytes are in wire order, DI is
 * the numeric value as printed in a meter's DI3..DI0 table. */
#define PC_DLT645_REQUEST_MAX 20
#define PC_DLT645_BCD_MAX 7  /* at most 14 digits, exactly representable */
typedef struct {
    unsigned bytes, decimals;
    int sign_bit;
    const char *unit;
} pc_dlt645_format;
typedef struct {
    uint8_t frame[212]; /* 12 bytes of framing and up to 200 data bytes */
    size_t used;
    unsigned checksum_errors;
} pc_dlt645_rx;
enum pc_dlt645_result {
    PC_DLT645_WAIT, PC_DLT645_VALUE, PC_DLT645_EXCEPTION,
    PC_DLT645_MORE, PC_DLT645_LENGTH, PC_DLT645_BCD
};

int pc_dlt645_address(const char *text, uint8_t address[6]);
int pc_dlt645_di(const char *text, uint32_t *di);
int pc_dlt645_standard(uint32_t di, pc_dlt645_format *format);
size_t pc_dlt645_request(uint8_t *out, size_t cap, const uint8_t address[6],
                         uint32_t di, unsigned preamble);
/* Zero rx before each request. A terminal result consumes the response.
 * Ignore other addresses, echoes and unrelated data until the caller's deadline. */
enum pc_dlt645_result pc_dlt645_feed(pc_dlt645_rx *rx, const void *chunk, size_t len,
    const uint8_t address[6], uint32_t di, const pc_dlt645_format *format,
    double *value, uint8_t *exception);
#endif
