#include "serial_ports.h"
#include <assert.h>
#include <fcntl.h>

static char config[256], model[256];
static void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    assert(f && fwrite(text, 1, strlen(text), f) == strlen(text));
    assert(!fclose(f));
}
static cJSON *load(const char *text)
{
    write_text(config, text);
    serial_ports_init();
    return serial_ports_options();
}
int main(void)
{
    char base[] = "/tmp/gw-com-map-XXXXXX";
    assert(mkdtemp(base));
    snprintf(config, sizeof(config), "%s/config", base);
    snprintf(model, sizeof(model), "%s/model", base);
    setenv("GW_DEVICE_CONFIG", config, 1);
    setenv("GW_DEVICE_TYPE", model, 1);
    unsetenv("GW_PLUGIN_SERIAL_PORTS");
    write_text(model, " M150UB\n");
    const char *valid = "{\"OTHER\":{\"file-map\":{\"COM1\":\"/dev/ttyS99\"}},"
        "\"M150UB\":{\"file-map\":{\"COM4\":\"/dev/ttyS9\",\"COM2\":\"/dev/ttyS3\","
        "\"COM10\":\"/dev/ttyS10\",\"COM1\":\"/dev/ttyS8\",\"COM5\":\"/dev/ttyACM0\","
        "\"LedCom\":\"/sys/class/gpio/gpio109/value\",\"PPPoE\":\"/dev/ttyUSB1\"}}}";
    cJSON *options = load(valid);
    assert(!strcmp(serial_ports_status(), "ready") && cJSON_GetArraySize(options) == 5);
    const char *names[] = {"COM1", "COM2", "COM4", "COM5", "COM10"};
    for (int i = 0; i < 5; i++) {
        cJSON *item = cJSON_GetArrayItem(options, i);
        assert(!strcmp(cJSON_GetObjectItem(item, "name")->valuestring, names[i]));
        assert(cJSON_IsBool(cJSON_GetObjectItem(item, "available")));
        assert(cJSON_IsTrue(cJSON_GetObjectItem(item, "allowed")));
    }
    cJSON_Delete(options);
    assert(!strcmp(serial_ports_resolve("COM1"), "/dev/ttyS8"));
    assert(!strcmp(serial_ports_resolve("COM2"), "/dev/ttyS3"));
    assert(!strcmp(serial_ports_resolve("COM5"), "/dev/ttyACM0"));
    assert(!strcmp(serial_ports_resolve("/dev/ttyS3"), "/dev/ttyS3"));
    assert(!serial_ports_resolve("COM3") && !serial_ports_resolve("/dev/ttyS5"));
    assert(!serial_ports_resolve("PPPoE") && !serial_ports_resolve("/dev/ttyUSB1"));
    assert(!serial_ports_resolve("LedCom") && !serial_ports_resolve("/etc/passwd"));
    /* A metadata edit does not change a running channel's board resolution. */
    write_text(config, "{}");
    assert(!strcmp(serial_ports_resolve("COM2"), "/dev/ttyS3"));
    puts("PASS selected board, numeric COM order, ACM support, legacy paths and immutable lookup");

    setenv("GW_PLUGIN_SERIAL_PORTS", "/dev/ttyS8", 1);
    options = load(valid);
    assert(serial_ports_resolve("COM1") && !serial_ports_resolve("COM2"));
    assert(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(options, 1), "allowed")));
    cJSON_Delete(options);
    unsetenv("GW_PLUGIN_SERIAL_PORTS");
    write_text(model, "UNKNOWN");
    options = load(valid);
    assert(cJSON_GetArraySize(options) == 0 && !serial_ports_resolve("COM1"));
    cJSON_Delete(options);
    write_text(model, "M150UB");
    puts("PASS explicit allow-list applies to COM aliases; unknown board cannot pick another model");

    const char *bad[] = {
        "{", "{} trailing",
        "{\"M150UB\":{\"file-map\":{\"COM1\":\"/dev/ttyS8\",\"COM1\":\"/dev/ttyS3\"}}}",
        "{\"M150UB\":{\"file-map\":{\"COM1\":\"/dev/ttyS8\",\"COM2\":\"/dev/ttyS8\"}}}",
        "{\"M150UB\":{\"file-map\":{\"COM1\":\"/dev/../etc/passwd\"}}}",
        "{\"M150UB\":{\"file-map\":{\"COM1\":\"/dev/ttyS0\"}}}",
        "{\"M150UB\":{\"file-map\":{\"COM01\":\"/dev/ttyS8\"}}}",
        "{\"M150UB\":{\"file-map\":{\"COM1\":7}}}"
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        options = load(bad[i]);
        assert(cJSON_GetArraySize(options) == 0 && !serial_ports_resolve("COM1"));
        assert(!serial_ports_resolve("/dev/ttyS8"));
        cJSON_Delete(options);
    }
    FILE *large = fopen(config, "w"); assert(large);
    for (unsigned i = 0; i < 65537; i++) fputc(' ', large);
    fclose(large); serial_ports_init();
    assert(!serial_ports_resolve("COM1"));
    unlink(config); assert(!symlink(model, config)); serial_ports_init();
    assert(!serial_ports_resolve("COM1") && !serial_ports_resolve("/dev/ttyS8"));
    unlink(config); serial_ports_init();
    assert(!serial_ports_resolve("COM1"));
    assert(serial_ports_resolve("/dev/ttyS8") && !serial_ports_resolve("/dev/ttyS0"));
    options = serial_ports_options(); assert(cJSON_GetArraySize(options) == 0); cJSON_Delete(options);
    puts("PASS malformed/ambiguous/oversize mapping denied; no invented COM fallback");
    unlink(model); assert(!rmdir(base));
    return 0;
}
