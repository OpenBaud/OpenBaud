/* Board wiring belongs to the native driver. A manifest cannot select a GPIO. */
#include <fcntl.h>

static const char *const local_keys[] = {"DI1","DI2","DO1","DO2"};
static const unsigned local_pins[] = {19,18,15,20};

cJSON *plugin_local_io_points(void)
{
    cJSON *points=cJSON_CreateArray();
    for (int i=0;i<4;i++) {
        cJSON *p=cJSON_CreateObject();
        cJSON_AddStringToObject(p,"key",local_keys[i]);
        cJSON_AddStringToObject(p,"name",local_keys[i]);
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

static const char *local_path(const char *env,const char *fallback)
{
    const char *path=getenv(env);
    return path && *path?path:fallback;
}

static int local_token(const char *path,char *buf,size_t cap)
{
    int fd=open(path,O_RDONLY|O_CLOEXEC|O_NONBLOCK);
    if (fd<0) return 0;
    ssize_t n=read(fd,buf,cap-1);
    close(fd);
    if (n<=0 || (size_t)n==cap-1) return 0;
    buf[n]=0;
    buf[strcspn(buf,"\r\n")]=0;
    return 1;
}

static int local_board(void)
{
    char model[64];
    return local_token(local_path("GW_DEVICE_TYPE","/etc/scada/device-type"),model,sizeof(model))
        && !strcmp(model,"M150UB");
}

/* The vendor DI driver owns these input lines. Read the exported kernel
 * snapshot without requesting the lines or changing their direction. */
static void local_inputs(int levels[4])
{
    FILE *f=fopen(local_path("GW_GPIO_DEBUG","/sys/kernel/debug/gpio"),"re");
    if (!f) return;
    char line[512];
    while (fgets(line,sizeof(line),f)) {
        unsigned pin;
        char owner[32],direction[16],level[16];
        char *bar=strchr(line,'|');
        if (!bar || sscanf(line," gpio-%u",&pin)!=1 ||
            sscanf(bar,"| %31[^ )] ) %15s %15s",owner,direction,level)!=3 || strcmp(direction,"in")) continue;
        for (int i=0;i<2;i++)
            if (pin==local_pins[i] && !strcmp(owner,i?"di2":"di1"))
                levels[i]=!strcmp(level,"hi")?1:!strcmp(level,"lo")?0:-1;
    }
    fclose(f);
}

static int local_gpio_path(int i,const char *leaf,char path[512])
{
    int n=snprintf(path,512,"%s/gpio%u/%s",local_path("GW_GPIO_ROOT","/sys/class/gpio"),local_pins[i],leaf);
    return n>0 && n<512;
}

static int local_output(int i)
{
    char path[512],buf[16];
    if (!local_gpio_path(i,"direction",path) || !local_token(path,buf,sizeof(buf)) || strcmp(buf,"out") ||
        !local_gpio_path(i,"active_low",path) || !local_token(path,buf,sizeof(buf)) || strcmp(buf,"0") ||
        !local_gpio_path(i,"value",path) || !local_token(path,buf,sizeof(buf))) return -1;
    return !strcmp(buf,"0")?0:!strcmp(buf,"1")?1:-1;
}

static void local_sample(plugin_native *n,int periodic)
{
    int levels[]={-1,-1,-1,-1},supported=local_board(),ok=1;
    if (supported) {
        local_inputs(levels);
        for (int i=2;i<4;i++) levels[i]=local_output(i);
    }
    uint64_t wall=gw_wall_ms(),mono=(uint64_t)gw_now_ms();
    cJSON *sample=cJSON_CreateObject(),*rows=plugin_local_io_points();
    cJSON_AddItemToObject(sample,"channels",rows);
    cJSON_AddStringToObject(sample,"protocol","local-io");
    plugin_observation observations[4];
    for (int i=0;i<4;i++) {
        cJSON *row=cJSON_GetArrayItem(rows,i);
        int valid=levels[i]>=0;
        if (valid) cJSON_AddBoolToObject(row,"value",levels[i]);
        else { cJSON_AddNullToObject(row,"value");ok=0; }
        cJSON_AddStringToObject(row,"quality",valid?"good":"bad");
        cJSON_AddStringToObject(row,"status",valid?"ok":supported?"GPIO 电平不可读":"当前板型不支持本机 I/O");
        cJSON_AddNumberToObject(row,"timestampMs",(double)wall);
        observations[i]=(plugin_observation){.key=local_keys[i],.has_value=valid,.value=valid?levels[i]:0,
            .quality=valid?PC_VALUE_GOOD:PC_VALUE_BAD,.mono_ms=mono};
    }
    cJSON_AddBoolToObject(sample,"ok",ok);
    if (n->last) cJSON_AddItemToObject(sample,"lastWrite",cJSON_Duplicate(n->last,1));
    n->io.status(n->owner,ok?"":supported?"GPIO 电平不可读":"当前板型不支持本机 I/O");
    if (periodic && n->io.observe) n->io.observe(n->owner,observations,4);
    n->io.report(n->owner,sample,ok);
    if (periodic) {
        if (n->trial && !ok) n->io.failed(n->owner,supported?"GPIO 电平不可读":"当前板型不支持本机 I/O");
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
    int current=local_board()?local_output(i):-1;
    if (current<0) return local_error(out,409,"无法确认板型、输出方向或当前电平");
    enum pc_delivery delivery=PC_DELIVERY_ACKNOWLEDGED;
    if (requested!=current) {
        char path[512];
        if (!local_gpio_path(i,"value",path)) return local_error(out,409,"输出路径无效");
        int fd=open(path,O_WRONLY|O_CLOEXEC|O_NONBLOCK);
        if (fd<0) return local_error(out,409,"无法打开输出点位");
        ssize_t sent=write(fd,requested?"1":"0",1);
        int closed=close(fd);
        if (sent!=1 || closed || local_output(i)!=requested) delivery=PC_DELIVERY_UNCERTAIN;
    }
    n->write=(pc_device_write){.id=n->write.id+1,.delivery=delivery};
    cJSON_Delete(n->last);
    n->last=cJSON_CreateObject();
    cJSON_AddNumberToObject(n->last,"requestId",(double)n->write.id);
    cJSON_AddStringToObject(n->last,"delivery",delivery==PC_DELIVERY_ACKNOWLEDGED?"output_verified":"uncertain");
    cJSON_AddStringToObject(n->last,"key",local_keys[i]);
    cJSON_AddBoolToObject(n->last,"value",requested);
    cJSON_AddNumberToObject(n->last,"timestampMs",(double)gw_wall_ms());
    *out=cJSON_Duplicate(n->last,1);
    cJSON_AddBoolToObject(*out,"accepted",1);
    local_sample(n,0);
    return 0;
}
