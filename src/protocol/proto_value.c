#include "proto_value.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char key[49]; pc_value value; } entry;
struct pc_values { size_t count, capacity; uint64_t revision; entry values[]; };
void pc_value_observe_number(pc_value *v,double sample,uint64_t observed_ms,uint64_t timestamp_ms)
{
    v->quality=isfinite(sample)?PC_VALUE_GOOD:PC_VALUE_BAD;
    if(v->quality==PC_VALUE_GOOD) v->value=sample;
    v->observed_ms=observed_ms;
    v->timestamp_ms=timestamp_ms;
    v->revision++;
}
int pc_value_key(const char *key)
{
    if(!key) return 0;
    size_t n=strlen(key);
    return n&&n<=48&&strspn(key,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")==n;
}
pc_values *pc_values_new(size_t capacity)
{
    if(!capacity||capacity>4096) return NULL;
    pc_values *v=calloc(1,sizeof(*v)+capacity*sizeof(entry));
    if(v) v->capacity=capacity;
    return v;
}
void pc_values_free(pc_values *v) { free(v); }
void pc_values_clear(pc_values *v) { if(v) v->count=0; }
static size_t position(const pc_values *v,const char *key)
{
    size_t lo=0,hi=v->count;
    while(lo<hi) { size_t mid=lo+(hi-lo)/2;if(strcmp(v->values[mid].key,key)<0) lo=mid+1;else hi=mid; }
    return lo;
}
int pc_values_set(pc_values *v,const char *key,const pc_value *sample)
{
    if(!v||!sample||!pc_value_key(key)||(unsigned)sample->type>PC_VALUE_U8||(unsigned)sample->quality>PC_VALUE_UNCERTAIN) return 0;
    size_t i=position(v,key);
    if(i==v->count||strcmp(v->values[i].key,key)) {
        if(v->count==v->capacity) return 0;
        memmove(v->values+i+1,v->values+i,(v->count-i)*sizeof(entry));v->count++;
        memcpy(v->values[i].key,key,strlen(key)+1);
    }
    v->values[i].value=*sample;
    if(!isfinite(sample->value)) v->values[i].value.quality=PC_VALUE_BAD;
    v->values[i].value.revision=++v->revision;
    return 1;
}
int pc_values_get(const pc_values *v,const char *key,uint64_t now,uint64_t max_age,pc_value *out)
{
    if(!v||!key||!out) return 0;
    size_t i=position(v,key);
    if(i==v->count||strcmp(v->values[i].key,key)) return 0;
    *out=v->values[i].value;
    if((out->quality==PC_VALUE_GOOD||out->quality==PC_VALUE_UNCERTAIN)&&max_age&&now>=out->observed_ms&&now-out->observed_ms>max_age) out->quality=PC_VALUE_STALE;
    return 1;
}
size_t pc_values_count(const pc_values *v) { return v?v->count:0; }
const char *pc_value_type_name(enum pc_value_type t)
{
    static const char *names[]={"bool","int16","uint16","int32","uint32","float32","float64","int8","uint8"};
    return (unsigned)t<sizeof(names)/sizeof(*names)?names[t]:"invalid";
}
