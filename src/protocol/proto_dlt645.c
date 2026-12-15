#include "proto_dlt645.h"
#include <string.h>

int pc_dlt645_address(const char *text, uint8_t address[6])
{
    size_t n = text ? strlen(text) : 0;
    if (!address || !n || n > 12 || !strcmp(text, "999999999999")) return 0;
    memset(address, 0, 6);
    for (size_t i = 0; i < n; i++) {
        char c = text[n - 1 - i];
        if (c < '0' || c > '9') return 0;
        address[i / 2] |= (uint8_t)((c - '0') << (4 * (i % 2)));
    }
    return 1;
}

int pc_dlt645_di(const char *text, uint32_t *di)
{
    if (!text || !di || strlen(text) != 8) return 0;
    uint32_t id = 0;
    for (unsigned i = 0; i < 8; i++) {
        char c = text[i];
        id <<= 4;
        if (c >= '0' && c <= '9') id |= c - '0';
        else if (c >= 'A' && c <= 'F') id |= c - 'A' + 10;
        else if (c >= 'a' && c <= 'f') id |= c - 'a' + 10;
        else return 0;
    }
    *di = id;
    return 1;
}

/* Annex A. Only scalar items have an implicit format. Never infer a
 * decimal position from response length, or treat a block as one number. */
int pc_dlt645_standard(uint32_t di, pc_dlt645_format *f)
{
    unsigned group = di >> 24, kind = (di >> 16) & 255;
    unsigned index = (di >> 8) & 255, sub = di & 255;
    if (!f) return 0;
    if (group == 0 && kind <= 0x0a && index <= 0x3f && sub <= 0x0c) {
        *f = (pc_dlt645_format){4, 2, kind == 0 || kind == 3 || kind == 4,
                                 kind <= 2 ? "kWh" : kind <= 8 ? "kvarh" : "kVAh"};
        return 1;
    }
    if (group != 2) return 0;
    if (kind == 0x80 && !index) {
        switch (sub) {
        case 1: *f = (pc_dlt645_format){3, 3, 1, "A"}; break;
        case 2: *f = (pc_dlt645_format){2, 2, 0, "Hz"}; break;
        case 7: *f = (pc_dlt645_format){2, 1, 1, "°C"}; break;
        default: return 0;
        }
        return 1;
    }
    if (sub || index > 3 || (!index && (kind < 3 || kind > 6))) return 0;
    switch (kind) {
    case 1: *f = (pc_dlt645_format){2, 1, 0, "V"}; break;
    case 2: *f = (pc_dlt645_format){3, 3, 1, "A"}; break;
    case 3: *f = (pc_dlt645_format){3, 4, 1, "kW"}; break;
    case 4: *f = (pc_dlt645_format){3, 4, 1, "kvar"}; break;
    case 5: *f = (pc_dlt645_format){3, 4, 1, "kVA"}; break;
    case 6: *f = (pc_dlt645_format){2, 3, 1, ""}; break;
    case 7: *f = (pc_dlt645_format){2, 1, 0, "°"}; break;
    case 8: case 9: *f = (pc_dlt645_format){2, 2, 0, "%"}; break;
    default: return 0;
    }
    return 1;
}

static uint8_t checksum(const uint8_t *p, size_t n)
{
    uint8_t sum = 0;
    for (size_t i = 0; i < n; i++) sum += p[i];
    return sum;
}

size_t pc_dlt645_request(uint8_t *out, size_t cap, const uint8_t address[6],
                         uint32_t di, unsigned preamble)
{
    if (!out || !address || preamble > 4 || cap < preamble + 16) return 0;
    memset(out, 0xfe, preamble);
    uint8_t *p = out + preamble;
    p[0] = p[7] = 0x68;
    memcpy(p + 1, address, 6);
    p[8] = 0x11;
    p[9] = 4;
    for (unsigned i = 0; i < 4; i++) p[10 + i] = (uint8_t)((di >> (8 * i)) + 0x33);
    p[14] = checksum(p, 14);
    p[15] = 0x16;
    return preamble + 16;
}

static enum pc_dlt645_result decode(const uint8_t *p, const pc_dlt645_format *f, double *value)
{
    if (!f->bytes || f->bytes > PC_DLT645_BCD_MAX || f->decimals > f->bytes * 2 ||
        p[9] != 4 + f->bytes) return PC_DLT645_LENGTH;
    uint64_t magnitude = 0, divisor = 1;
    int negative = 0;
    for (unsigned i = f->bytes; i > 0; i--) {
        uint8_t b = (uint8_t)(p[14 + i - 1] - 0x33);
        if (i == f->bytes && f->sign_bit) {
            negative = b & 0x80;
            b &= 0x7f;
        }
        if ((b >> 4) > 9 || (b & 15) > 9) return PC_DLT645_BCD;
        magnitude = magnitude * 100 + (b >> 4) * 10 + (b & 15);
    }
    for (unsigned i = 0; i < f->decimals; i++) divisor *= 10;
    *value = (negative ? -(double)magnitude : (double)magnitude) / (double)divisor;
    return PC_DLT645_VALUE;
}

enum pc_dlt645_result pc_dlt645_feed(pc_dlt645_rx *rx, const void *chunk, size_t len,
    const uint8_t address[6], uint32_t di, const pc_dlt645_format *format,
    double *value, uint8_t *exception)
{
    const uint8_t *bytes = chunk;
    for (size_t pos = 0; pos < len; pos++) {
        if (!rx->used && bytes[pos] != 0x68) continue;
        if (rx->used == sizeof(rx->frame)) {
            size_t skip = 1;
            while (skip < rx->used && rx->frame[skip] != 0x68) skip++;
            rx->used -= skip;
            memmove(rx->frame, rx->frame + skip, rx->used);
        }
        rx->frame[rx->used++] = bytes[pos];
        /* Test complete candidates at each potential terminator. This also
         * recovers from a truncated frame whose length covers a later reply. */
        if (bytes[pos] != 0x16) continue;
        for (size_t start = 0; start + 13 <= rx->used; start++) {
            const uint8_t *p = rx->frame + start;
            size_t total = rx->used - start;
            if (p[0] != 0x68 || p[7] != 0x68 || total != 12u + p[9] ||
                memcmp(p + 1, address, 6)) continue;
            if (p[8] != 0x91 && p[8] != 0xb1 && p[8] != 0xd1) continue;
            if (checksum(p, total - 2) != p[total - 2]) {
                rx->checksum_errors++;
                continue;
            }
            rx->used = 0;
            if (p[8] == 0xd1 && p[9] == 1) {
                *exception = (uint8_t)(p[10] - 0x33);
                return PC_DLT645_EXCEPTION;
            }
            if (p[8] == 0xd1 || p[9] < 4) break;
            uint32_t received = 0;
            for (unsigned i = 0; i < 4; i++)
                received |= (uint32_t)(uint8_t)(p[10 + i] - 0x33) << (8 * i);
            if (received != di) break;
            if (p[8] == 0xb1) return PC_DLT645_MORE;
            return decode(p, format, value);
        }
    }
    return PC_DLT645_WAIT;
}
