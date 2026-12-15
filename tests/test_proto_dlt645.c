#include "proto_dlt645.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t address[] = {0x12,0x90,0x78,0x56,0x34,0x12};
static const uint8_t request[] = {0xfe,0xfe,0xfe,0xfe,0x68,0x12,0x90,0x78,0x56,0x34,0x12,0x68,
                                  0x11,4,0x33,0x33,0x34,0x33,0x68,0x16};
static const uint8_t energy[] = {0x68,0x12,0x90,0x78,0x56,0x34,0x12,0x68,
                                 0x91,8,0x33,0x33,0x34,0x33,0xab,0x89,0x67,0x45,0xcc,0x16};
static const uint8_t power[] = {0x68,0x12,0x90,0x78,0x56,0x34,0x12,0x68,
                                0x91,7,0x33,0x33,0x36,0x35,0x89,0x67,0xb5,0x94,0x16};
static const uint8_t error[] = {0x68,0x12,0x90,0x78,0x56,0x34,0x12,0x68,0xd1,1,0x35,0x8d,0x16};

static enum pc_dlt645_result feed(pc_dlt645_rx *rx, const uint8_t *data, size_t len,
                                  uint32_t id, double *value)
{
    pc_dlt645_format f;
    uint8_t code = 0;
    assert(pc_dlt645_standard(id,&f));
    enum pc_dlt645_result r = pc_dlt645_feed(rx,data,len,address,id,&f,value,&code);
    if (r == PC_DLT645_EXCEPTION) assert(code == 2);
    return r;
}

int main(void)
{
    uint8_t b[PC_DLT645_REQUEST_MAX], a[6];
    uint32_t id;
    assert(pc_dlt645_address("123456789012",a) && !memcmp(address,a,6));
    assert(pc_dlt645_address("123",a) && !memcmp(a,"\x23\x01\0\0\0\0",6));
    assert(!pc_dlt645_address("999999999999",a) && !pc_dlt645_address("1234567890123",a));
    assert(!pc_dlt645_address("",a) && !pc_dlt645_address("AAAA01234567",a));
    assert(!pc_dlt645_di("123", &id) && !pc_dlt645_di("0x010000", &id));
    assert(!pc_dlt645_di("000100000", &id) && pc_dlt645_di("f1Aa22dC", &id) && id == 0xf1aa22dc);
    assert(pc_dlt645_di("00010000",&id) && id == 0x10000);
    assert(pc_dlt645_request(b,sizeof(b),address,id,4) == sizeof(request) && !memcmp(b,request,sizeof(b)));
    assert(pc_dlt645_request(b,16,address,id,0) == 16 && !memcmp(b,request+4,16));
    assert(!pc_dlt645_request(b,19,address,id,4) && !pc_dlt645_request(b,sizeof(b),address,id,5));
    assert(pc_dlt645_request(b,sizeof(b),address,0xffeeccdd,0) == 16 && !memcmp(b+10,"\x10\xff\x21\x32",4));
    pc_dlt645_format f;
    assert(!pc_dlt645_standard(0x0201ff00,&f) && !pc_dlt645_standard(0x000100ff,&f));
    assert(pc_dlt645_standard(0x02010100,&f) && f.bytes == 2 && f.decimals == 1 && !f.sign_bit);
    assert(pc_dlt645_standard(0x02020300,&f) && f.bytes == 3 && f.decimals == 3 && f.sign_bit);
    assert(pc_dlt645_standard(0x02060000,&f) && f.bytes == 2 && f.decimals == 3 && f.sign_bit);
    assert(pc_dlt645_standard(0x02800002,&f) && !strcmp(f.unit,"Hz"));

    double value = 0;
    pc_dlt645_rx rx = {0};
    for (size_t i = 0; i < sizeof(energy); i++) {
        assert(feed(&rx,request,sizeof(request),id,&value) == PC_DLT645_WAIT);
        assert(feed(&rx,power,sizeof(power),id,&value) == PC_DLT645_WAIT);
        assert(feed(&rx,energy,i,id,&value) == PC_DLT645_WAIT);
        assert(feed(&rx,energy+i,sizeof(energy)-i,id,&value) == PC_DLT645_VALUE && value == 123456.78);
    }
    assert(feed(&rx,power,sizeof(power),0x02030000,&value) == PC_DLT645_VALUE && value == -2.3456);
    assert(feed(&rx,error,sizeof(error),id,&value) == PC_DLT645_EXCEPTION);
    memcpy(b,energy,sizeof(b));
    b[1]++; b[18]++;
    assert(feed(&rx,b,sizeof(b),id,&value) == PC_DLT645_WAIT);
    b[1]--;
    assert(feed(&rx,b,sizeof(b),id,&value) == PC_DLT645_WAIT && rx.checksum_errors == 1);
    memcpy(b,energy,sizeof(b));
    b[14] += 2; b[18] += 2;
    assert(feed(&rx,b,sizeof(b),id,&value) == PC_DLT645_BCD);
    memcpy(b,energy,sizeof(b));
    b[8] += 0x20; b[18] += 0x20;
    assert(feed(&rx,b,sizeof(b),id,&value) == PC_DLT645_MORE);
    uint8_t code = 0;
    assert(pc_dlt645_feed(&rx,energy,sizeof(energy),address,id,&f,&value,&code) == PC_DLT645_LENGTH);
    /* A corrupt length must not hide the next complete response. */
    memcpy(b,energy,sizeof(b));
    b[9] = 200;
    assert(feed(&rx,b,sizeof(b),id,&value) == PC_DLT645_WAIT);
    assert(feed(&rx,energy,sizeof(energy),id,&value) == PC_DLT645_VALUE);
    uint32_t seed = 42;
    for (int i=0; i<20000; i++) {
        for (size_t k=0; k<sizeof(b); k++) {
            seed = seed * 1664525u + 1013904223u;
            b[k] = (uint8_t)(seed >> 24);
        }
        (void)feed(&rx,b,seed % sizeof(b),id,&value);
        assert(rx.used <= sizeof(rx.frame));
    }
    puts("PASS DL/T 645-2007 address, DI, golden frames, signed BCD, errors and stream recovery");
}
