/* Test-only arithmetic bridge. No protocol socket or production credentials. */
#include "proto_bignum.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static size_t hex(const char *s,uint8_t out[PC_RSA_BYTES])
{
    size_t size=strlen(s);assert(size&&!(size%2)&&size<=2*PC_RSA_BYTES);
    for(size_t i=0;i<size/2;i++) { unsigned a,b;assert(sscanf(s+2*i,"%1x%1x",&a,&b)==2);out[i]=(uint8_t)(16*a+b); }
    return size/2;
}
static void print_raw(const pc_modulus *m,const uint32_t *normal)
{
    uint8_t bytes[PC_RSA_BYTES];
    assert(pc_bn_less(normal,m->modulus,m->words));pc_bn_store(bytes,m->words*4,normal);
    for(size_t i=0;i<m->words*4;i++) printf("%02x",bytes[i]);
}
static void print(const pc_modulus *m,const uint32_t *a)
{ uint32_t normal[PC_BN_WORDS];pc_mod_out(m,normal,a);print_raw(m,normal); }
int main(void)
{
    char line[4*PC_RSA_BYTES*2],mh[2*PC_RSA_BYTES+1],ah[2*PC_RSA_BYTES+1],bh[2*PC_RSA_BYTES+1];
    while(fgets(line,sizeof(line),stdin)) {
        assert(sscanf(line,"%1024s %1024s %1024s",mh,ah,bh)==3);
        uint8_t bytes[PC_RSA_BYTES];pc_modulus m;size_t size=hex(mh,bytes);assert(pc_modulus_init(&m,bytes,size));
        uint32_t a[PC_BN_WORDS],b[PC_BN_WORDS],x[PC_BN_WORDS],y[PC_BN_WORDS],z[PC_BN_WORDS];
        size=hex(ah,bytes);assert(size<=m.words*4);pc_bn_load(a,m.words,bytes,size);assert(pc_bn_less(a,m.modulus,m.words));
        size=hex(bh,bytes);assert(size<=m.words*4);pc_bn_load(b,m.words,bytes,size);assert(pc_bn_less(b,m.modulus,m.words));
        pc_mod_in(&m,x,a);pc_mod_in(&m,y,b);pc_mod_mul(&m,z,x,y);print(&m,z);putchar(' ');
        pc_mod_mul(&m,x,x,y);print(&m,x);putchar(' ');
        pc_mod_in(&m,x,a);pc_mod_mul(&m,y,x,y);print(&m,y);putchar(' ');
        pc_mod_mul(&m,x,x,x);print(&m,x);putchar(' ');
        pc_mod_in(&m,x,a);print(&m,x);putchar(' ');
        print_raw(&m,m.r2);putchar('\n');
    }
    assert(!ferror(stdin));return 0;
}
