/* Dial-in framing and byte parsing (docs/94 §4.3), against the V1.2 examples. */
#include "dialin.h"
#include <assert.h>

void httpd_broadcast(const char *event, const char *json) { (void)event; (void)json; }

static size_t unhex(const char *s, unsigned char *out)
{
    size_t n = 0;
    while (*s) { unsigned v; if (sscanf(s, "%2x", &v) != 1) break; out[n++] = (unsigned char)v; s += 2; while (*s == ' ') s++; }
    return n;
}
static int frame(const dialin_expect *e, const char *hex, const char *hb, size_t *size)
{
    unsigned char b[300], h[64];
    size_t n = unhex(hex, b), m = hb ? unhex(hb, h) : 0;
    const char *why;
    return dialin_frame(e, b, n, h, m, size, &why);
}
int main(void)
{
    unsigned char out[300];
    size_t size;
    /* CRC vectors from the specification's appendix A */
    unsigned char v1[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x02}, v2[] = {0x52, 0x41, 0x01, 0x00};
    assert(dialin_crc(v1, 6) == 0x0BC4 && dialin_crc(v2, 4) == 0x1841);
    /* registration text and hex */
    assert(dialin_bytes("DEV-0001", out, 256) == 8 && !memcmp(out, "DEV-0001", 8));
    assert(dialin_bytes("hex:44 45 56 2D 30 30 30 31", out, 256) == 8 && !memcmp(out, "DEV-0001", 8));
    assert(dialin_bytes("hex:4445562d", out, 256) == 4 && out[3] == 0x2D);
    assert(dialin_bytes("hex:4 45", out, 256) == -1 && dialin_bytes("hex:zz", out, 256) == -1 && dialin_bytes("hex:", out, 256) == 0);
    assert(dialin_bytes("hex:41 42 43", out, 2) == -1 && dialin_bytes("ABC", out, 2) == -1 && dialin_bytes(NULL, out, 2) == -1);
    /* 0x03 two registers: whole, split, wrong byte count, bad CRC, exception */
    dialin_expect read = {.unit = 1, .fc = 3, .quantity = 2};
    assert(frame(&read, "01 03 04 00 0A 01 02 5A 60", NULL, &size) == DIALIN_RESPONSE && size == 9);
    assert(frame(&read, "01 03 04 00 0A", NULL, &size) == DIALIN_NEED);
    assert(frame(&read, "01", NULL, &size) == DIALIN_NEED && frame(&read, "01 03", NULL, &size) == DIALIN_NEED);
    assert(frame(&read, "01 03 02 00 0A 00 00", NULL, &size) == DIALIN_VIOLATION);
    assert(frame(&read, "01 03 04 00 0A 01 02 5A 61", NULL, &size) == DIALIN_VIOLATION);
    assert(frame(&read, "01 83 02 C0 F1", NULL, &size) == DIALIN_EXCEPTION && size == 5);
    assert(frame(&read, "02 03 04 00 0A 01 02 5A 60", NULL, &size) == DIALIN_VIOLATION);
    assert(frame(&read, "01 04 04 00 0A 01 02 5A 60", NULL, &size) == DIALIN_VIOLATION);
    /* two frames in one read: the first one is taken by its own length */
    assert(frame(&read, "01 03 04 00 0A 01 02 5A 60 01 03", NULL, &size) == DIALIN_RESPONSE && size == 9);
    /* coils and discrete inputs */
    dialin_expect coils = {.unit = 1, .fc = 1, .quantity = 10}, inputs = {.unit = 1, .fc = 2, .quantity = 8};
    assert(frame(&coils, "01 01 02 4D 01 4D 6C", NULL, &size) == DIALIN_RESPONSE && size == 7);
    assert(frame(&inputs, "01 02 01 05 61 8B", NULL, &size) == DIALIN_RESPONSE && size == 6);
    /* writes echo address and value or quantity */
    dialin_expect single = {.unit = 1, .fc = 6, .write = 1, .echo = {0x00, 0x01, 0x00, 0x03}};
    assert(frame(&single, "01 06 00 01 00 03 98 0B", NULL, &size) == DIALIN_RESPONSE && size == 8);
    dialin_expect wrong = {.unit = 1, .fc = 6, .write = 1, .echo = {0x00, 0x01, 0x00, 0x04}};
    assert(frame(&wrong, "01 06 00 01 00 03 98 0B", NULL, &size) == DIALIN_VIOLATION);
    dialin_expect multi = {.unit = 1, .fc = 0x10, .write = 1, .echo = {0x00, 0x10, 0x00, 0x02}};
    assert(frame(&multi, "01 10 00 10 00 02 40 0D", NULL, &size) == DIALIN_RESPONSE);
    dialin_expect coil = {.unit = 1, .fc = 5, .write = 1, .echo = {0x00, 0x03, 0xFF, 0x00}};
    assert(frame(&coil, "01 05 00 03 FF 00 7C 3A", NULL, &size) == DIALIN_RESPONSE);
    /* heartbeats: whole, split, wrong, between frames, and before an answer */
    assert(frame(NULL, "77 77 77", "77 77 77", &size) == DIALIN_FRAME_HEARTBEAT && size == 3);
    assert(frame(NULL, "77 77", "77 77 77", &size) == DIALIN_NEED);
    assert(frame(NULL, "77 78 77", "77 77 77", &size) == DIALIN_VIOLATION);
    assert(frame(&read, "77 77 77 01 03 04", "77 77 77", &size) == DIALIN_FRAME_HEARTBEAT && size == 3);
    assert(frame(&read, "01 03 04 00 0A 01 02 5A 60", "77 77 77", &size) == DIALIN_RESPONSE);
    /* nothing pending: only heartbeats are allowed */
    assert(frame(NULL, "01 03 04 00 0A 01 02 5A 60", "77", &size) == DIALIN_VIOLATION);
    dialin_expect idle = {0};
    assert(frame(&idle, "01", NULL, &size) == DIALIN_VIOLATION);
    /* a unit behind the same DTU */
    dialin_expect five = {.unit = 5, .fc = 4, .quantity = 1};
    unsigned char b[7] = {5, 4, 2, 0x12, 0x34};
    unsigned c = dialin_crc(b, 5);
    b[5] = (unsigned char)c; b[6] = (unsigned char)(c >> 8);
    const char *why;
    assert(dialin_frame(&five, b, 7, NULL, 0, &size, &why) == DIALIN_RESPONSE && size == 7);
    puts("dialin framing ok");
    return 0;
}
