/* Board wiring is fixed. A manifest cannot select a GPIO. */
#include "board_io.h"

cJSON *plugin_local_io_points(void)
{
    cJSON *points=cJSON_CreateArray();
    for (int i=0;i<4;i++) {
        cJSON *p=cJSON_CreateObject();
        cJSON_AddStringToObject(p,"key",board_io_keys[i]);
        cJSON_AddStringToObject(p,"name",board_io_keys[i]);
        cJSON_AddStringToObject(p,"type","bool");
        cJSON_AddBoolToObject(p,"writable",i>=2);
        cJSON_AddItemToArray(points,p);
    }
    return points;
}

static int local_validate(const cJSON *d,char *error,size_t size)
{
    cJSON *expected=plugin_local_io_points();
    int ok=expected && cJSON_Compare(expected,get(d,"points"),1);
    cJSON_Delete(expected);
    return ok || fail(error,size,"本机 I/O 固定为 DI1、DI2（只读）和 DO1、DO2（可写）");
}

static int local_config(const cJSON *c,char *error,size_t size)
{
    const cJSON *v;
    if (!cJSON_IsObject(c)) return fail(error,size,"需要本机 I/O 采集配置");
    cJSON_ArrayForEach(v,c) {
        if (strcmp(v->string,"pollInterval") || !cJSON_IsNumber(v) ||
            !isfinite(v->valuedouble) || v->valuedouble<0.1 || v->valuedouble>3600)
            return fail(error,size,"仅可配置采集周期（0.1–3600 秒）");
    }
    return 1;
}

static void local_sample(plugin_native *n,int periodic)
{
    int levels[4],states[4],supported=board_io_read(levels,states);
    const char *unreadable=supported?"GPIO 电平不可读":"当前板型不支持本机 I/O";
    const char *error=NULL;
    uint64_t wall=gw_wall_ms(),mono=(uint64_t)gw_now_ms();
    cJSON *sample=cJSON_CreateObject(),*rows=plugin_local_io_points();
    cJSON_AddItemToObject(sample,"channels",rows);
    cJSON_AddStringToObject(sample,"protocol","local-io");
    plugin_observation observations[4];
    size_t count=0;
    for (int i=0;i<4;i++) {
        cJSON *row=cJSON_GetArrayItem(rows,i);
        cJSON_AddNumberToObject(row,"timestampMs",(double)wall);
        if (states[i]!=BOARD_READY) {
            /* Publish no usable business value and omit only this point from
             * history until the original level is observed again. */
            int active=states[i]==BOARD_TESTING;
            cJSON_AddNullToObject(row,"value");
            cJSON_AddStringToObject(row,"quality",active?"uncertain":"bad");
            cJSON_AddStringToObject(row,"status",active?"正在点检":"输出恢复未确认");
            cJSON_AddTrueToObject(row,active?"checking":"restoreFailed");
            /* A normal poll can skip a point. A trial needs all four readings. */
            if (!active) error="输出恢复未确认";
            else if (n->trial && !error) error="正在点检，请稍后试读";
            continue;
        }
        int valid=levels[i]>=0;
        if (valid) cJSON_AddBoolToObject(row,"value",levels[i]);
        else { cJSON_AddNullToObject(row,"value"); if (!error) error=unreadable; }
        cJSON_AddStringToObject(row,"quality",valid?"good":"bad");
        cJSON_AddStringToObject(row,"status",valid?"ok":unreadable);
        observations[count++]=(plugin_observation){.key=board_io_keys[i],.has_value=valid,.value=valid?levels[i]:0,
            .quality=valid?PC_VALUE_GOOD:PC_VALUE_BAD,.mono_ms=mono};
    }
    cJSON_AddBoolToObject(sample,"ok",!error);
    if (n->last) cJSON_AddItemToObject(sample,"lastWrite",cJSON_Duplicate(n->last,1));
    n->io.status(n->owner,error?error:"");
    if (periodic && n->io.observe) n->io.observe(n->owner,observations,count);
    n->io.report(n->owner,sample,!error);
    if (periodic) {
        if (n->trial && error) n->io.failed(n->owner,error);
        else n->io.timer(n->owner,n->poll_ms);
    }
}

static int local_error(cJSON **out,int code,const char *message)
{
    *out=cJSON_CreateObject();
    cJSON_AddStringToObject(*out,"error",message);
    return code;
}

static int local_call(plugin_native *n,const char *tool,const cJSON *args,cJSON **out)
{
    if (strcmp(tool,"local_io_write")) return local_error(out,404,"未知本机 I/O 操作");
    if (n->trial || n->stopped) return local_error(out,409,"只有运行中的实例可以设置输出");
    const cJSON *values=get(args,"values"),*row=cJSON_GetArrayItem(values,0),*v=get(row,"value");
    const char *key=str(row,"key");
    int i=!strcmp(key,"DO1")?2:!strcmp(key,"DO2")?3:-1;
    if (!cJSON_IsArray(values) || cJSON_GetArraySize(values)!=1 || i<0 ||
        !(cJSON_IsBool(v) || integer(row,"value",0,1))) return local_error(out,400,"请选择一个 DO 点位并指定 0 或 1");
    int requested=cJSON_IsBool(v)?!!cJSON_IsTrue(v):v->valueint;
    enum board_write_result result=board_io_write(i,requested);
    if (result==BOARD_WRITE_BUSY) return local_error(out,409,"该数字输出正在点检或尚未恢复");
    if (result==BOARD_WRITE_UNAVAILABLE) return local_error(out,409,"无法确认板型、输出方向或当前电平");
    if (result==BOARD_WRITE_OPEN_FAILED) return local_error(out,409,"无法打开输出点位");
    enum pc_delivery delivery=result==BOARD_WRITE_OK?PC_DELIVERY_ACKNOWLEDGED:PC_DELIVERY_UNCERTAIN;
    n->write=(pc_device_write){.id=n->write.id+1,.delivery=delivery};
    cJSON_Delete(n->last);
    n->last=cJSON_CreateObject();
    cJSON_AddNumberToObject(n->last,"requestId",(double)n->write.id);
    cJSON_AddStringToObject(n->last,"delivery",delivery==PC_DELIVERY_ACKNOWLEDGED?"output_verified":"uncertain");
    cJSON_AddStringToObject(n->last,"key",board_io_keys[i]);
    cJSON_AddBoolToObject(n->last,"value",requested);
    cJSON_AddNumberToObject(n->last,"timestampMs",(double)gw_wall_ms());
    *out=cJSON_Duplicate(n->last,1);
    cJSON_AddBoolToObject(*out,"accepted",1);
    local_sample(n,0);
    return 0;
}
