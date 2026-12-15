/* Serial meter master. The runtime owns the port, timer and output queue.
 * Exactly one DI is outstanding. Never treat a late response as the next DI. */
typedef struct {
    char key[49], name[97], unit[33], di[9];
    uint32_t id;
    pc_dlt645_format format;
    double scale, offset;
} dlt645_point;

struct dlt645_master {
    uint8_t address[6];
    char label[13];
    unsigned preamble;
    pc_dlt645_rx rx;
    int count, good;
    const char *first_error;
    dlt645_point points[];
};
enum { DLT_IDLE, DLT_OPENING, DLT_SENDING, DLT_WAITING, DLT_GAP };

static int dlt645_points(const cJSON *points, struct dlt645_master *meter, char *error, size_t size)
{
    int count = cJSON_GetArraySize(points);
    if (!cJSON_IsArray(points) || count < 1 || count > POINTS)
        return fail(error, size, "点位数量须为 1–32 个");
    const cJSON *p;
    int i = 0;
    cJSON_ArrayForEach(p, points) {
        const char *key = str(p,"key"), *name = str(p,"name"), *di = str(p,"di");
        if (!pc_value_key(key) || !*name || strlen(name) > 96 ||
            (get(p,"unit") && (!cJSON_IsString(get(p,"unit")) || strlen(str(p,"unit")) > 32)))
            return fail(error, size, "点位需要唯一英文标识和名称，单位最长 32 字节");
        for (int j = 0; j < i; j++)
            if (!strcmp(key, str(cJSON_GetArrayItem(points,j),"key")))
                return fail(error, size, "点位标识不能重复");
        if ((get(p,"writable") && !cJSON_IsFalse(get(p,"writable"))) ||
            (get(p,"type") && strcmp(str(p,"type"),"float64")))
            return fail(error, size, "DL/T 645-2007 只支持只读数值点位（float64）");
        uint32_t id;
        pc_dlt645_format format;
        if (!pc_dlt645_di(di, &id))
            return fail(error, size, "数据标识 DI 须为 8 位十六进制数");
        if (get(p,"bytes") || get(p,"decimals") || get(p,"signed")) {
            if (!integer(p,"bytes",1,PC_DLT645_BCD_MAX) ||
                !integer(p,"decimals",0,2 * (int)number(p,"bytes",0)) ||
                (get(p,"signed") && !cJSON_IsBool(get(p,"signed"))))
                return fail(error, size, "自定义 BCD 需填写 1–7 字节和小数位数，符号位须为布尔值");
            format = (pc_dlt645_format){(unsigned)number(p,"bytes",0), (unsigned)number(p,"decimals",0),
                                        cJSON_IsTrue(get(p,"signed")), ""};
        } else if (!pc_dlt645_standard(id, &format)) {
            return fail(error, size, "此 DI 需要按电表点表指定 BCD 字节数和小数位数");
        }
        double scale = get(p,"scale") ? number(p,"scale",NAN) : 1;
        double offset = get(p,"offset") ? number(p,"offset",NAN) : 0;
        if (!isfinite(scale) || !isfinite(offset) || fabs(scale) > 1e12 || fabs(offset) > 1e12)
            return fail(error, size, "倍率和偏移必须为有限数值，绝对值不超过 1e12");
        if (meter) {
            dlt645_point *point = &meter->points[i];
            strcpy(point->key, key);
            strcpy(point->name, name);
            strcpy(point->unit, get(p,"unit") ? str(p,"unit") : format.unit);
            strcpy(point->di, di);
            point->id = id;
            point->format = format;
            point->scale = scale;
            point->offset = offset;
        }
        i++;
    }
    return 1;
}

/* Store inferred engineering units in the generated definition as well, so
 * history and source discovery know them before the first successful read. */
void plugin_dlt645_defaults(cJSON *points)
{
    cJSON *p;
    cJSON_ArrayForEach(p, points) {
        pc_dlt645_format format;
        uint32_t di;
        if (!get(p,"unit") && !get(p,"bytes") && pc_dlt645_di(str(p,"di"), &di) &&
            pc_dlt645_standard(di, &format) && *format.unit)
            cJSON_AddStringToObject(p, "unit", format.unit);
    }
}

static cJSON *dlt645_schema(cJSON *serial)
{
    cJSON *schema = cJSON_Parse(
        "{\"type\":\"object\",\"additionalProperties\":false,"
        "\"required\":[\"meterAddress\",\"pollInterval\",\"timeoutMs\",\"channels\"],\"properties\":{"
        "\"meterAddress\":{\"type\":\"string\",\"title\":\"电表地址（1–12 位数字）\",\"minLength\":1,\"maxLength\":12},"
        "\"pollInterval\":{\"type\":\"number\",\"title\":\"采集周期（秒）\",\"minimum\":0.1,\"maximum\":3600,\"default\":10},"
        "\"timeoutMs\":{\"type\":\"integer\",\"title\":\"响应超时（毫秒）\",\"minimum\":200,\"maximum\":5000,\"default\":1000},"
        "\"preambleBytes\":{\"type\":\"integer\",\"title\":\"唤醒字节数（FE）\",\"minimum\":0,\"maximum\":4,\"default\":4},"
        "\"channels\":{\"type\":\"object\",\"title\":\"连接设置\",\"required\":[\"device\"],\"properties\":{}}}}");
    cJSON *props = cJSON_GetObjectItem(serial, "properties");
    cJSON_ReplaceItemInObject(cJSON_GetObjectItem(props,"baud"), "default", cJSON_CreateNumber(2400));
    cJSON_ReplaceItemInObject(cJSON_GetObjectItem(props,"parity"), "default", cJSON_CreateString("even"));
    cJSON_AddItemToObject(props, "rs485", cJSON_Parse(
        "{\"type\":\"boolean\",\"title\":\"内核 RS485 方向控制\",\"default\":false}"));
    cJSON *channels = cJSON_GetObjectItem(cJSON_GetObjectItem(schema,"properties"), "channels");
    cJSON_AddItemToObject(cJSON_GetObjectItem(channels,"properties"), "device", serial);
    return schema;
}

static int dlt645_init(plugin_native *n, const cJSON *d, const cJSON *c)
{
    int count = cJSON_GetArraySize(get(d,"points"));
    if (count < 1 || count > POINTS) return 0;
    struct dlt645_master *m = calloc(1, sizeof(*m) + (size_t)count * sizeof(dlt645_point));
    if (!m) return 0;
    const char *address = str(c,"meterAddress");
    if (!pc_dlt645_address(address, m->address) || !dlt645_points(get(d,"points"), m, NULL, 0)) {
        free(m);
        return 0;
    }
    strcpy(m->label, address);
    m->count = count;
    m->preamble = (unsigned)number(c,"preambleBytes",4);
    n->meter = m;
    n->poll_ms = (unsigned)(number(c,"pollInterval",10) * 1000);
    n->timeout_ms = (unsigned)number(c,"timeoutMs",1000);
    return 1;
}

static void dlt645_row(plugin_native *n, const char *error, double value, int exception, int attempted)
{
    struct dlt645_master *m = n->meter;
    const dlt645_point *p = &m->points[n->index];
    uint64_t now = (uint64_t)gw_now_ms();
    cJSON *row = cJSON_CreateObject();
    cJSON_AddStringToObject(row,"key",p->key);
    cJSON_AddStringToObject(row,"name",p->name);
    cJSON_AddStringToObject(row,"di",p->di);
    cJSON_AddStringToObject(row,"unit",p->unit);
    cJSON_AddStringToObject(row,"type","float64");
    cJSON_AddBoolToObject(row,"writable",0);
    cJSON_AddStringToObject(row,"quality",error ? "bad" : "good");
    cJSON_AddStringToObject(row,"status",error ? error : "ok");
    if (exception >= 0) cJSON_AddNumberToObject(row,"exceptionCode",exception);
    if (error) {
        cJSON_AddNullToObject(row,"value");
        if (!m->first_error) m->first_error = error;
    } else {
        value = value * p->scale + p->offset;
        cJSON_AddNumberToObject(row,"value",value);
        m->good++;
    }
    if (attempted) {
        n->observed[n->index] = now;
        cJSON_AddNumberToObject(row,"timestampMs",(double)gw_wall_ms());
        if (n->io.observe && !n->trial) {
            plugin_observation obs = {.key=p->key, .has_value=!error, .value=value,
                .quality=error ? PC_VALUE_BAD : PC_VALUE_GOOD, .mono_ms=now};
            n->io.observe(n->owner, &obs, 1);
        }
    } else n->observed[n->index] = 0;
    cJSON_AddItemToArray(n->values, row);
    n->index++;
}

static void dlt645_publish(plugin_native *n)
{
    struct dlt645_master *m = n->meter;
    cJSON *sample = cJSON_CreateObject(), *row;
    cJSON_AddStringToObject(sample,"protocol","dlt645-2007");
    cJSON_AddStringToObject(sample,"meterAddress",m->label);
    cJSON_AddBoolToObject(sample,"ok",m->good == m->count);
    cJSON_AddNumberToObject(sample,"timestamp",(double)time(NULL));
    uint64_t now = (uint64_t)gw_now_ms();
    int i = 0;
    cJSON_ArrayForEach(row, n->values) {
        if (n->observed[i]) cJSON_AddNumberToObject(row,"ageMs",(double)(now - n->observed[i]));
        i++;
    }
    cJSON_AddItemToObject(sample,"channels",n->values);
    n->values = NULL;
    cJSON_Delete(n->last);
    n->last = sample;
    n->io.status(n->owner, m->good ? "" : m->first_error);
    n->io.publish(n->owner, cJSON_Duplicate(sample,1));
    n->stage = DLT_IDLE;
    n->index = m->good = 0;
    m->first_error = NULL;
    if (!n->trial) n->io.timer(n->owner,n->poll_ms);
}

static void dlt645_link_error(plugin_native *n, const char *reason)
{
    if (n->handle > 0) n->io.close(n->owner, n->handle);
    n->handle = 0;
    if (!n->values) n->values = cJSON_CreateArray();
    /* Invalidate unpolled points without inventing history samples. */
    if (n->stage == DLT_WAITING) dlt645_row(n,reason,0,-1,1);
    while (n->index < n->meter->count) dlt645_row(n,reason,0,-1,0);
    dlt645_publish(n);
}

static void dlt645_send(plugin_native *n)
{
    struct dlt645_master *m = n->meter;
    uint8_t request[PC_DLT645_REQUEST_MAX];
    size_t len = pc_dlt645_request(request,sizeof(request),m->address,m->points[n->index].id,m->preamble);
    m->rx = (pc_dlt645_rx){0};
    n->stage = DLT_SENDING;
    if (!len || n->io.send(n->owner,n->handle,request,len)) dlt645_link_error(n,"发送失败");
    else n->io.timer(n->owner,5000);
}

static void dlt645_next(plugin_native *n, const char *error, double value, int exception)
{
    dlt645_row(n,error,value,exception,1);
    if (n->index == n->meter->count) dlt645_publish(n);
    else {
        n->stage = DLT_GAP;
        n->io.timer(n->owner,30);
    }
}

static void dlt645_event(plugin_native *n, int event, const void *data, size_t length)
{
    struct dlt645_master *m = n->meter;
    if (n->stopped) return;
    if (event == 4) {
        if (n->stage == DLT_IDLE) {
            n->values = cJSON_CreateArray();
            if (n->handle > 0) dlt645_send(n);
            else {
                n->stage = DLT_OPENING;
                n->handle = n->io.open(n->owner);
                if (n->handle <= 0) dlt645_link_error(n,"连接失败：请检查参数或端口占用");
                else n->io.timer(n->owner,5000);
            }
        } else if (n->stage == DLT_GAP) dlt645_send(n);
        else if (n->stage == DLT_WAITING)
            dlt645_next(n,m->rx.checksum_errors ? "电表响应校验失败" : "设备响应超时",0,-1);
        else dlt645_link_error(n,"串口操作超时");
    } else if (event == 1 && n->stage == DLT_OPENING) dlt645_send(n);
    else if (event == 3) {
        n->handle = 0;
        dlt645_link_error(n,"连接已断开");
    } else if (event == 5 && n->stage == DLT_SENDING) {
        n->stage = DLT_WAITING;
        n->io.timer(n->owner,n->timeout_ms);
    } else if (event == 2 && n->stage == DLT_WAITING) {
        const dlt645_point *p = &m->points[n->index];
        double value = 0;
        uint8_t exception = 0;
        switch (pc_dlt645_feed(&m->rx,data,length,m->address,p->id,&p->format,&value,&exception)) {
        case PC_DLT645_WAIT: break;
        case PC_DLT645_VALUE: dlt645_next(n,NULL,value,-1); break;
        case PC_DLT645_EXCEPTION: dlt645_next(n,"电表异常应答",0,exception); break;
        case PC_DLT645_MORE: dlt645_next(n,"不支持多帧数据",0,-1); break;
        case PC_DLT645_LENGTH: dlt645_next(n,"电表数据长度不匹配",0,-1); break;
        case PC_DLT645_BCD: dlt645_next(n,"电表 BCD 数据无效",0,-1); break;
        }
    }
}
