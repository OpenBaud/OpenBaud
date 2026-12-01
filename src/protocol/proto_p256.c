#include "proto_bignum.h"
#include <string.h>

typedef uint32_t field[8];
typedef struct { field x,y,z; } point;
typedef struct { pc_modulus mod; field one,b; } curve;
static const uint8_t prime[32]={
    0xff,0xff,0xff,0xff,0,0,0,1,0,0,0,0,0,0,0,0,
    0,0,0,0,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
};
static const uint8_t order[32]={
    0xff,0xff,0xff,0xff,0,0,0,0,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xbc,0xe6,0xfa,0xad,0xa7,0x17,0x9e,0x84,0xf3,0xb9,0xca,0xc2,0xfc,0x63,0x25,0x51
};
static const uint8_t coefficient[32]={
    0x5a,0xc6,0x35,0xd8,0xaa,0x3a,0x93,0xe7,0xb3,0xeb,0xbd,0x55,0x76,0x98,0x86,0xbc,
    0x65,0x1d,0x06,0xb0,0xcc,0x53,0xb0,0xf6,0x3b,0xce,0x3c,0x3e,0x27,0xd2,0x60,0x4b
};
static const uint8_t generator[65]={
    4,0x6b,0x17,0xd1,0xf2,0xe1,0x2c,0x42,0x47,0xf8,0xbc,0xe6,0xe5,0x63,0xa4,0x40,0xf2,
    0x77,0x03,0x7d,0x81,0x2d,0xeb,0x33,0xa0,0xf4,0xa1,0x39,0x45,0xd8,0x98,0xc2,0x96,
    0x4f,0xe3,0x42,0xe2,0xfe,0x1a,0x7f,0x9b,0x8e,0xe7,0xeb,0x4a,0x7c,0x0f,0x9e,0x16,
    0x2b,0xce,0x33,0x57,0x6b,0x31,0x5e,0xce,0xcb,0xb6,0x40,0x68,0x37,0xbf,0x51,0xf5
};
static void add(const curve *c, field out, const field a, const field b) { pc_mod_add(&c->mod,out,a,b); }
static void sub(const curve *c, field out, const field a, const field b) { pc_mod_sub(&c->mod,out,a,b); }
static void mul(const curve *c, field out, const field a, const field b) { pc_mod_mul(&c->mod,out,a,b); }
static void square(const curve *c, field out, const field a) { mul(c,out,a,a); }
static void curve_init(curve *c)
{
    field normal={1}; (void)pc_modulus_init(&c->mod,prime,32); pc_mod_in(&c->mod,c->one,normal);
    pc_bn_load(normal,8,coefficient,32); pc_mod_in(&c->mod,c->b,normal); pc_wipe(normal,sizeof(normal));
}
static int scalar_ok(const uint8_t scalar[32])
{
    field a,n; pc_bn_load(a,8,scalar,32); pc_bn_load(n,8,order,32);
    int ok=!pc_bn_zero(a,8)&&pc_bn_less(a,n,8); pc_wipe(a,sizeof(a)); pc_wipe(n,sizeof(n)); return ok;
}
static int point_load(const curve *c, point *p, const uint8_t encoded[65])
{
    field x,y,left,right,t;
    if (encoded[0]!=4) return 0;
    pc_bn_load(x,8,encoded+1,32); pc_bn_load(y,8,encoded+33,32);
    if (!pc_bn_less(x,c->mod.modulus,8)||!pc_bn_less(y,c->mod.modulus,8)) return 0;
    pc_mod_in(&c->mod,p->x,x); pc_mod_in(&c->mod,p->y,y); memcpy(p->z,c->one,sizeof(field));
    square(c,left,p->y); square(c,right,p->x); mul(c,right,right,p->x);
    add(c,t,p->x,p->x); add(c,t,t,p->x); sub(c,right,right,t); add(c,right,right,c->b);
    sub(c,t,left,right); return pc_bn_zero(t,8)!=0;
}
static void point_select(point *out, const point *a, const point *b, uint32_t pick)
{
    pc_bn_select(out->x,a->x,b->x,8,pick); pc_bn_select(out->y,a->y,b->y,8,pick);
    pc_bn_select(out->z,a->z,b->z,8,pick);
}
static void point_swap(point *a, point *b, uint32_t bit)
{
    uint32_t mask=0u-bit;
    for (unsigned i=0; i<8; i++) {
        uint32_t t=(a->x[i]^b->x[i])&mask; a->x[i]^=t; b->x[i]^=t;
        t=(a->y[i]^b->y[i])&mask; a->y[i]^=t; b->y[i]^=t;
        t=(a->z[i]^b->z[i])&mask; a->z[i]^=t; b->z[i]^=t;
    }
}
static void point_double(const curve *c, point *out, const point *p)
{
    field ys,zs,s,m,t,u,yyyy; point result;
    square(c,ys,p->y); square(c,zs,p->z); mul(c,s,p->x,ys); add(c,s,s,s); add(c,s,s,s);
    sub(c,t,p->x,zs); add(c,u,p->x,zs); mul(c,m,t,u); add(c,t,m,m); add(c,m,t,m);
    square(c,result.x,m); add(c,t,s,s); sub(c,result.x,result.x,t);
    sub(c,t,s,result.x); mul(c,result.y,m,t); square(c,yyyy,ys);
    add(c,yyyy,yyyy,yyyy); add(c,yyyy,yyyy,yyyy); add(c,yyyy,yyyy,yyyy);
    sub(c,result.y,result.y,yyyy); mul(c,result.z,p->y,p->z); add(c,result.z,result.z,result.z);
    *out=result; pc_wipe(&result,sizeof(result));
    pc_wipe(ys,sizeof(ys)); pc_wipe(zs,sizeof(zs)); pc_wipe(s,sizeof(s)); pc_wipe(m,sizeof(m));
    pc_wipe(t,sizeof(t)); pc_wipe(u,sizeof(u)); pc_wipe(yyyy,sizeof(yyyy));
}
static void point_add(const curve *c, point *out, const point *p, const point *q)
{
    field z1,z2,u1,u2,s1,s2,h,i,j,r,v,t,u; point result,doubled;
    square(c,z1,p->z); square(c,z2,q->z); mul(c,u1,p->x,z2); mul(c,u2,q->x,z1);
    mul(c,t,q->z,z2); mul(c,s1,p->y,t); mul(c,t,p->z,z1); mul(c,s2,q->y,t);
    sub(c,h,u2,u1); sub(c,r,s2,s1); uint32_t equal=pc_bn_zero(h,8)&pc_bn_zero(r,8);
    add(c,i,h,h); square(c,i,i); mul(c,j,h,i); add(c,r,r,r); mul(c,v,u1,i);
    square(c,result.x,r); sub(c,result.x,result.x,j); add(c,t,v,v); sub(c,result.x,result.x,t);
    sub(c,t,v,result.x); mul(c,result.y,r,t); mul(c,u,s1,j); add(c,u,u,u); sub(c,result.y,result.y,u);
    add(c,t,p->z,q->z); square(c,t,t); sub(c,t,t,z1); sub(c,t,t,z2); mul(c,result.z,t,h);
    point_double(c,&doubled,p); point_select(&result,&result,&doubled,equal);
    point_select(&result,&result,p,pc_bn_zero(q->z,8));
    point_select(&result,&result,q,pc_bn_zero(p->z,8)); *out=result;
    pc_wipe(&result,sizeof(result)); pc_wipe(&doubled,sizeof(doubled));
    pc_wipe(z1,sizeof(z1)); pc_wipe(z2,sizeof(z2)); pc_wipe(u1,sizeof(u1)); pc_wipe(u2,sizeof(u2));
    pc_wipe(s1,sizeof(s1)); pc_wipe(s2,sizeof(s2)); pc_wipe(h,sizeof(h)); pc_wipe(i,sizeof(i));
    pc_wipe(j,sizeof(j)); pc_wipe(r,sizeof(r)); pc_wipe(v,sizeof(v)); pc_wipe(t,sizeof(t)); pc_wipe(u,sizeof(u));
}
static void field_inverse(const curve *c, field out, const field input)
{
    uint8_t exponent[32]; field result;
    memcpy(exponent,prime,32); exponent[31]-=2; memcpy(result,c->one,sizeof(result));
    for (unsigned bit=0; bit<256; bit++) {
        square(c,result,result);
        if ((exponent[bit/8]>>(7-bit%8))&1) mul(c,result,result,input);
    }
    memcpy(out,result,sizeof(result)); pc_wipe(result,sizeof(result));
}
static int multiply_point(const uint8_t scalar[32], const uint8_t input[65], uint8_t output[65])
{
    curve c; point a={0},b; field zi,z2,z3,normal; int ok=0;
    if (!scalar_ok(scalar)) return 0;
    curve_init(&c); if (!point_load(&c,&b,input)) goto done;
    memcpy(a.y,c.one,sizeof(field));
    for (unsigned bit=0; bit<256; bit++) {
        uint32_t select=(scalar[bit/8]>>(7-bit%8))&1;
        point_swap(&a,&b,select); point_add(&c,&b,&a,&b); point_double(&c,&a,&a); point_swap(&a,&b,select);
    }
    if (pc_bn_zero(a.z,8)) goto done;
    field_inverse(&c,zi,a.z); square(&c,z2,zi); mul(&c,z3,z2,zi);
    mul(&c,a.x,a.x,z2); mul(&c,a.y,a.y,z3); output[0]=4;
    pc_mod_out(&c.mod,normal,a.x); pc_bn_store(output+1,32,normal);
    pc_mod_out(&c.mod,normal,a.y); pc_bn_store(output+33,32,normal); ok=1;
done:
    pc_wipe(&c,sizeof(c)); pc_wipe(&a,sizeof(a)); pc_wipe(&b,sizeof(b));
    pc_wipe(zi,sizeof(zi)); pc_wipe(z2,sizeof(z2)); pc_wipe(z3,sizeof(z3)); pc_wipe(normal,sizeof(normal));
    return ok;
}
int pc_p256_public(const uint8_t scalar[32], uint8_t encoded[65])
{
    return multiply_point(scalar,generator,encoded);
}
int pc_p256_shared(const uint8_t scalar[32], const uint8_t encoded[65], uint8_t secret[32])
{
    uint8_t point_bytes[65]; int ok=multiply_point(scalar,encoded,point_bytes);
    if (ok) memcpy(secret,point_bytes+1,32);
    pc_wipe(point_bytes,sizeof(point_bytes)); return ok;
}
