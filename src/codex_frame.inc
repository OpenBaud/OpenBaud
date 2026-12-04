/* Oversized NDJSON records only. Compact in place, retaining the RPC envelope
 * even when its id or method follows the output. A fresh marker distinguishes
 * omitted values from application text. Never dispatch a marker as data. */
typedef struct {
    size_t string_start, array_start;
    unsigned arrays;
    int active, quoted, escaped, skip_string, skip_array, unusable;
    char marker[GW_SECURITY_ID_LEN + 1];
} large_frame;

static void omit_value(large_frame *f, char *out, size_t *used, size_t start)
{
    out[start++] = '"';
    memcpy(out + start, f->marker, GW_SECURITY_ID_LEN);
    start += GW_SECURITY_ID_LEN;
    out[start++] = '"';
    *used = start;
}

static void compact_frame(large_frame *f, char *out, size_t *used, const char *input, size_t n)
{
    for (size_t i = 0; i < n && !f->unusable; i++) {
        char c = input[i];
        int in_string = f->quoted;
        if (in_string) {
            if (f->escaped) f->escaped = 0;
            else if (c == '\\') f->escaped = 1;
            else if (c == '"') f->quoted = 0;
        } else if (c == '"') {
            f->quoted = 1;
            f->string_start = *used;
        } else if (c == '[') {
            if (!f->arrays) f->array_start = *used;
            if (++f->arrays > CJSON_NESTING_LIMIT) { f->unusable = 1; break; }
        }
        if (!f->skip_array && !f->skip_string) {
            if (!in_string && (c == ' ' || c == '\t' || c == '\r')) {
                if (!*used || out[*used - 1] == ' ') continue;
                c = ' ';
            }
            if (*used == FRAME_MAX) { f->unusable = 1; break; }
            out[(*used)++] = c;
            if (f->quoted && *used - f->string_start > 16384) {
                omit_value(f, out, used, f->string_start);
                f->skip_string = 1;
            } else if (f->arrays && *used - f->array_start > FRAME_MAX / 2) {
                omit_value(f, out, used, f->array_start);
                f->skip_array = 1;
            }
        }
        if (!f->quoted) f->skip_string = 0;
        if (!in_string && c == ']') {
            if (!f->arrays) { f->unusable = 1; break; }
            if (!--f->arrays) f->skip_array = 0;
        }
    }
}

static int omitted_value(const cJSON *v, const char *marker)
{
    return cJSON_IsString(v) && !strcmp(v->valuestring, marker);
}

static int has_omission(const cJSON *v, const char *marker)
{
    if (!v) return 0;
    if (omitted_value(v, marker) || (v->string && !strcmp(v->string, marker))) return 1;
    const cJSON *child;
    cJSON_ArrayForEach(child, v) if (has_omission(child, marker)) return 1;
    return 0;
}

static void mark_command_output(cJSON *item, const char *marker)
{
    const char *type = jstr(item, "type");
    if (strcmp(type, "commandExecution") && strcmp(type, "commandExecutionError")) return;
    if (omitted_value(cJSON_GetObjectItem(item, "aggregatedOutput"), marker)) {
        cJSON_DeleteItemFromObject(item, "aggregatedOutput");
        cJSON_AddBoolToObject(item, "outputTruncated", 1);
    }
}

static void mark_history_outputs(cJSON *items, const char *marker)
{
    cJSON *entry;
    if (cJSON_IsArray(items)) cJSON_ArrayForEach(entry, items) {
        cJSON *item = cJSON_GetObjectItem(entry, "item");
        mark_command_output(item ? item : entry, marker);
    }
}
