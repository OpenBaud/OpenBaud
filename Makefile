# gw-agent — 纯 C11 + pthread + 内嵌 cJSON / Web；动态链接 systemd、curl、crypto、zlib
# 目标机 147 aarch64 原生编译: gcc 9.4.0 + build-essential, make clean && make 零警告为验收线

CC      ?= cc
CFLAGS  ?= -O2 -g -std=c11 -Wall -Wextra -pthread -D_GNU_SOURCE
CPPFLAGS += -Isrc -Ivendor -Ivendor/wamr/core/iwasm/include
LDLIBS += -l:libsystemd.so.0 -l:libcurl.so.4 -lcrypto -lz -lm
PROTOCOL_SRC = src/protocol/proto_sha256.c src/protocol/proto_aes.c src/protocol/proto_bignum.c src/protocol/proto_rsa.c src/protocol/proto_p256.c src/protocol/proto_x509.c src/protocol/proto_tls.c src/protocol/proto_mqtt.c
UA_SRC = src/protocol/proto_ua_crypto.c src/protocol/proto_ua_binary.c src/protocol/proto_ua_secure.c src/protocol/proto_ua_server.c src/protocol/proto_ua_client.c
PROTOCOL_ARCH_FLAGS ?=
MODBUS_SRC = src/protocol/proto_value.c src/protocol/proto_modbus.c src/protocol/proto_rtu.c
# The protocol owner hands accepted observations to device history (docs/91 §8).
HISTORY_SRC = src/history.c src/history_store.c

SRC = src/main.c src/gw.c src/codex_conn.c src/settings.c src/permissions.c src/recovery.c src/platform_setup.c src/installer.c src/net_setup.c src/httpd.c src/api_keys.c src/disk.c src/uploads.c src/telemetry.c src/modem.c src/netman.c src/led.c src/device.c src/managers.c src/rndis.c src/wan.c src/web_assets.c vendor/cJSON.c vendor/tomlc17/tomlc17.c
PLUGIN_SRC = src/plugins.c src/plugin_cli.c src/plugin_files.c src/plugin_runtime.c src/plugin_native.c src/protocol/proto_dlt645.c src/plugin_ua.c $(UA_SRC) src/plugin_mc.c src/protocol/proto_mc.c src/plugin_s7.c src/protocol/proto_s7.c src/plugin_mqtt.c src/plugin_http_client.c src/plugin_spool.c src/dialin.c src/plugin_broker.c src/plugin_modbus_server.c src/modbus_listener.c src/modbus_rtu.c src/tls_listener.c src/protocol/proto_broker.c src/plugin_work.c src/plugin_vm.c src/plugin_test.c src/serial_ports.c $(HISTORY_SRC)
PLUGIN_SRC += src/board_io.c src/serial_probe.c
SRC += $(PLUGIN_SRC)
SRC += $(PROTOCOL_SRC)
SRC += $(MODBUS_SRC)
SRC += src/lanbridge.c src/lanbridge_config.c src/net_guard.c src/lanbridge_kernel.c src/lanbridge_bus.c
SRC += src/file_delivery.c
SRC += src/apps.c src/app_cli.c
SRC += src/model_probe.c
SRC += src/buttons.c

PLUGIN_OBJ = $(PLUGIN_SRC:.c=.o) $(PROTOCOL_SRC:.c=.o) $(MODBUS_SRC:.c=.o)
NATIVE_OBJ = src/plugin_ua.o $(UA_SRC:.c=.o) src/plugin_native.o src/protocol/proto_dlt645.o src/plugin_mc.o src/protocol/proto_mc.o src/plugin_s7.o src/protocol/proto_s7.o src/plugin_mqtt.o src/plugin_http_client.o src/plugin_spool.o src/dialin.o src/plugin_broker.o src/plugin_modbus_server.o src/modbus_listener.o src/modbus_rtu.o src/tls_listener.o src/protocol/proto_broker.o src/plugin_work.o $(PROTOCOL_SRC:.c=.o) $(MODBUS_SRC:.c=.o) $(HISTORY_SRC:.c=.o)
NATIVE_OBJ += src/board_io.o src/device.o
WAMR = .build/wamr/libgateway_wamr.a
LDLIBS := $(WAMR) $(LDLIBS) -ldl
OBJ = $(SRC:.c=.o)
DEP = $(OBJ:.o=.d)

all: gw-agent

gw-agent: $(OBJ) $(WAMR)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

BUILDER_GUIDE := plugins/gateway-plugin-builder/skills/gateway-plugin-builder/SKILL.md
.build/builder_guide.inc: $(BUILDER_GUIDE)
	mkdir -p .build
	od -An -v -tu1 $< > $@.bytes
	awk '{ for (i=1; i<=NF; i++) printf "%s,", $$i; print "" }' $@.bytes > $@.tmp
	mv $@.tmp $@
	rm -f $@.bytes

src/plugins.o .build/cards-plugins.san.o: .build/builder_guide.inc src/plugin_builder.inc

WEB_ASSETS := $(shell cat web/assets.list)
src/web_assets.c: web/assets.list $(addprefix web/,$(WEB_ASSETS)) tools/gen_web_assets.sh src/web_assets.h
	sh tools/gen_web_assets.sh $@ $(foreach name,$(WEB_ASSETS),$(name):web/$(name))

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -MMD -MP -c -o $@ $<

$(PROTOCOL_SRC:.c=.o): override CFLAGS += $(PROTOCOL_ARCH_FLAGS)

WAMR_INPUTS := $(shell find vendor/wamr -type f)
$(WAMR): tools/wamr/CMakeLists.txt $(WAMR_INPUTS)
	cmake -S tools/wamr -B .build/wamr -DCMAKE_BUILD_TYPE=Release
	cmake --build .build/wamr --parallel 2

tests/test_codex tests/httpd_fixture tests/event_fixture tests/installer_child tests/platform_fixture: $(WAMR)
tests/httpd_fixture: $(PLUGIN_OBJ) src/lanbridge.o src/lanbridge_config.o src/net_guard.o src/lanbridge_kernel.o src/lanbridge_bus.o src/model_probe.o src/buttons.o

clean:
	rm -f $(OBJ) $(DEP) src/web_assets.c .build/builder_guide.inc gw-agent
	rm -f tests/test_codex tests/httpd_fixture
	rm -f tests/event_fixture
	rm -f tests/test_status tests/test_led
	rm -f tests/device_fixture tests/slow_fs.so tests/drop_route_ack.so tests/test_power tests/button_fixture
	rm -f tests/installer_child tests/platform_fixture
	rm -f tests/test_catalog_budget tests/test_resource_limits tests/test_plugin_spool tests/test_dialin tests/bench_mqtt_spool_seed
	rm -f tests/plugin_runtime_fixture tests/test_modbus_acquisition tests/plugin_*.wasm
	rm -f tests/test_serial_ports tests/test_proto_dlt645 tests/test_proto_dlt645.san
	rm -f tests/test_permissions
	rm -f tests/test_history_store tests/test_history_owner tests/history_review_seed
	rm -f tests/test_proto_ua tests/test_proto_ua.san tests/ua_crypto_oracle tools/ua_service_probe tools/ua_client_probe
	rm -f tests/test_proto_crypto tests/test_proto_mqtt tests/test_proto_x509 tests/test_proto_rsa tests/test_proto_oracle tests/bench_proto_crypto tools/protocol_probe tools/tls_server_probe tools/mqtt_broker_probe tests/test_proto_broker
	rm -f tests/bignum_oracle tests/bignum_oracle.san tests/ua_crypto_oracle.san
	rm -f tests/test_ua_fairness tests/test_ua_fairness.san

tests/test_codex: tests/test_codex.c src/codex_conn.c src/codex_frame.inc src/uploads.h src/gw.h src/gw.o src/uploads.o src/led.o src/device.o vendor/cJSON.o src/settings.o src/permissions.o src/recovery.o src/disk.o $(HISTORY_SRC:.c=.o) vendor/tomlc17/tomlc17.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/test_codex.c src/gw.o src/uploads.o src/led.o src/device.o vendor/cJSON.o src/settings.o src/permissions.o src/recovery.o src/disk.o $(HISTORY_SRC:.c=.o) vendor/tomlc17/tomlc17.o $(LDLIBS)

tests/httpd_fixture: tests/httpd_fixture.c src/gw.h src/httpd.o src/api_keys.o src/disk.o src/uploads.o src/web_assets.o src/gw.o src/led.o src/device.o vendor/cJSON.o src/settings.o src/permissions.o src/recovery.o src/platform_setup.o src/installer.o src/net_setup.o vendor/tomlc17/tomlc17.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -Wl,--wrap=plugin_runtime_snapshot -o $@ tests/httpd_fixture.c src/httpd.o src/api_keys.o src/disk.o src/uploads.o src/web_assets.o src/gw.o src/led.o src/device.o vendor/cJSON.o src/settings.o src/permissions.o src/recovery.o src/platform_setup.o src/installer.o src/net_setup.o vendor/tomlc17/tomlc17.o $(PLUGIN_OBJ) src/lanbridge.o src/lanbridge_config.o src/net_guard.o src/lanbridge_kernel.o src/lanbridge_bus.o src/model_probe.o src/buttons.o $(LDLIBS)

tests/event_fixture: tests/event_fixture.c $(filter-out src/main.o,$(OBJ)) src/gw.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/event_fixture.c $(filter-out src/main.o,$(OBJ)) $(LDLIBS)

tests/test_status: tests/test_status.c src/modem.c src/netman.c src/gw.o src/led.o src/device.o src/rndis.o src/wan.o src/gw.h vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/test_status.c src/gw.o src/led.o src/device.o src/rndis.o src/wan.o vendor/cJSON.o

tests/device_fixture: tests/device_fixture.c src/device.h src/gw.o src/device.o src/managers.o src/rndis.o src/wan.o src/led.o src/buttons.o vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/device_fixture.c src/gw.o src/device.o src/managers.o src/rndis.o src/wan.o src/led.o src/buttons.o vendor/cJSON.o

tests/button_fixture: tests/button_fixture.c src/buttons.h src/buttons.o src/gw.o src/device.o vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -Wl,--wrap=posix_spawn -o $@ tests/button_fixture.c src/buttons.o src/gw.o src/device.o vendor/cJSON.o

test-buttons: tests/button_fixture
	python3 tests/test_buttons.py

.PHONY: test-buttons

tests/slow_fs.so: tests/slow_fs.c
	$(CC) -O2 -Wall -Wextra -fPIC -shared -pthread -o $@ $< -ldl

tests/drop_route_ack.so: tests/drop_route_ack.c
	$(CC) -O2 -Wall -Wextra -fPIC -shared -o $@ $< -ldl

tests/test_power: tests/test_power.c src/rndis.c src/device.h src/gw.o src/device.o src/led.o vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/test_power.c src/gw.o src/device.o src/led.o vendor/cJSON.o

tests/test_led: tests/test_led.c src/device.h src/led.o vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/test_led.c src/led.o vendor/cJSON.o

tests/test_permissions: tests/test_permissions.c src/permissions.o src/gw.o vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $^

tests/test_history_store: tests/test_history_store.c src/history_store.c src/history_store.h vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/test_history_store.c src/history_store.c vendor/cJSON.o -lz -lm

tests/test_history_owner: tests/test_history_owner.c src/history.c src/history.h $(wildcard src/history*.inc) src/history_store.o src/gw.o vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ $< src/history_store.o src/gw.o vendor/cJSON.o -lz -lm

# Review fixture only (tests/history_review_sandbox.py); not part of gw-agent or make test.
tests/history_review_seed: tests/history_review_seed.c src/history_store.c src/history_store.h vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/history_review_seed.c src/history_store.c vendor/cJSON.o -lz -lm

test: gw-agent tests/test_codex tests/test_permissions tests/httpd_fixture tests/event_fixture tests/test_status tests/device_fixture tests/slow_fs.so tests/test_power tests/test_led tests/test_history_store tests/test_history_owner
	./tests/test_codex
	python3 tests/test_codex_profile.py
	./tests/test_permissions
	./tests/test_history_store
	./tests/test_history_owner
	./tests/test_status
	./tests/test_power
	./tests/test_led
	python3 tests/test_http.py
	python3 tests/test_hardware.py
	python3 tests/test_third_party_keys.py
	python3 tests/test_plugin_thread.py
	python3 tests/test_plugin_conversations.py
	python3 tests/test_plugin_task_delete.py
	python3 tests/test_uploads.py
	python3 tests/test_library.py
	python3 tests/test_apps.py
	python3 tests/test_history_api.py
	python3 tests/test_events.py
	python3 tests/test_devices.py
	python3 tests/test_disk_events.py

# Requires CAP_SYS_ADMIN/NET_ADMIN in the test host. All route mutations are in a fresh namespace.
test-network: tests/device_fixture tests/drop_route_ack.so
	unshare -n env GW_NETWORK_TEST_ISOLATED=1 python3 tests/test_wan.py

# Requires python3-dbus/python3-gi and dbus-daemon only for the private test bus.
test-setup: tests/event_fixture
	python3 tests/test_setup.py
	python3 tests/test_model_probe.py

tests/installer_child: tests/installer_child.c vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $^ $(LDLIBS)

tests/platform_fixture: tests/platform_fixture.c src/platform_setup.o src/recovery.o src/gw.o src/disk.o $(HISTORY_SRC:.c=.o) src/uploads.o vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $^ $(LDLIBS)

test-recovery: tests/event_fixture tests/installer_child tests/platform_fixture
	python3 tests/test_recovery.py

tests/plugin_runtime_fixture: tests/plugin_runtime_fixture.c src/plugin_runtime.o $(NATIVE_OBJ) src/plugin_vm.o src/serial_ports.o src/gw.o vendor/cJSON.o $(WAMR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/plugin_runtime_fixture.c src/plugin_runtime.o $(NATIVE_OBJ) src/plugin_vm.o src/serial_ports.o src/gw.o vendor/cJSON.o $(WAMR) -lz -lm -ldl -l:libcurl.so.4

tests/test_modbus_acquisition: tests/test_modbus_acquisition.c src/plugin_runtime.o $(NATIVE_OBJ) src/plugin_vm.o src/serial_ports.o src/gw.o vendor/cJSON.o $(WAMR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -Wl,--wrap=dialin_attach,--wrap=dialin_detach,--wrap=dialin_write,--wrap=dialin_cancel,--wrap=clock_gettime -o $@ $^ -lz -lm -ldl -l:libcurl.so.4

tests/plugin_%.wasm: tests/plugin_%.c sdk/gw_plugin.h
	clang --target=wasm32 -fuse-ld=/usr/bin/wasm-ld-10 -nostdlib -ffreestanding -O2 -Isdk -Wl,--no-entry -Wl,--allow-undefined -Wl,--initial-memory=131072 -Wl,--max-memory=524288 -Wl,-z,stack-size=32768 $< -o $@

tests/test_serial_ports: tests/test_serial_ports.c src/serial_ports.o src/gw.o vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -Wl,--wrap=opendir -o $@ $^

test-plugins: gw-agent tests/httpd_fixture tests/test_serial_ports tests/test_proto_dlt645 tests/plugin_runtime_fixture tests/test_modbus_acquisition tests/plugin_echo.wasm tests/plugin_trap.wasm tests/plugin_oob.wasm tests/plugin_constructor.wasm
	./tests/test_serial_ports
	python3 tests/test_plugin_context.py
	python3 tests/test_plugin_setup.py
	python3 tests/test_plugin_lifecycle.py
	python3 tests/test_plugin_services.py
	python3 tests/test_cards.py
	python3 tests/test_card_controls.py
	python3 tests/test_plugin_runtime.py
	python3 tests/test_plugin_native.py
	./tests/test_proto_dlt645
	python3 tests/test_plugin_dlt645.py
	python3 tests/test_dlt645_history.py
	./tests/test_modbus_acquisition
	python3 tests/test_plugin_modbus_write.py
	python3 tests/test_plugins.py
	python3 tests/test_plugin_creation.py --json .build/plugin-creation.json
	python3 tests/test_plugin_ua_validation.py --json .build/plugin-ua-validation.json
	python3 tests/test_tp1608.py

.PHONY: all clean test test-network test-setup test-recovery test-plugins

# Independent asyncua is a test-only dependency for the cross-protocol oracle.
test-plugin-writeback: tests/plugin_runtime_fixture
	python3 tests/test_plugin_writeback.py

.PHONY: test-plugin-writeback

# Shared typed values and transport-independent Modbus PDU core.
tests/test_proto_modbus: tests/test_proto_modbus.c $(MODBUS_SRC) src/protocol/proto_value.h src/protocol/proto_modbus.h src/protocol/proto_write.h
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Werror -Isrc/protocol -o $@ tests/test_proto_modbus.c $(MODBUS_SRC) -lm

tests/test_proto_modbus.san: tests/test_proto_modbus.c $(MODBUS_SRC) src/protocol/proto_value.h src/protocol/proto_modbus.h src/protocol/proto_write.h
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -Isrc/protocol -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ tests/test_proto_modbus.c $(MODBUS_SRC) -lm

tests/plugin_runtime_fixture.san: tests/plugin_runtime_fixture.c $(NATIVE_OBJ:.o=.c) src/plugin_runtime.c src/plugin_vm.c src/serial_ports.c src/gw.c vendor/cJSON.c $(wildcard src/*.h src/*.inc src/protocol/*.h) vendor/cJSON.h $(WAMR)
	$(CC) $(CPPFLAGS) -O1 -g -std=c11 -Wall -Wextra -Werror -pthread -D_GNU_SOURCE $(PROTOCOL_ARCH_FLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ tests/plugin_runtime_fixture.c src/plugin_runtime.c $(NATIVE_OBJ:.o=.c) src/plugin_vm.c src/serial_ports.c src/gw.c vendor/cJSON.c $(WAMR) -lz -lm -ldl -l:libcurl.so.4

test-modbus-core: tests/test_proto_modbus
	./tests/test_proto_modbus

test-modbus-core-sanitize: tests/test_proto_modbus.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./tests/test_proto_modbus.san

.PHONY: test-modbus-core test-modbus-core-sanitize

tests/test_lanbridge_config: tests/test_lanbridge_config.c $(filter-out src/main.o,$(OBJ)) $(WAMR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ tests/test_lanbridge_config.c $(filter-out src/main.o,$(OBJ)) $(LDLIBS)

test-lanbridge: tests/test_lanbridge_config tests/httpd_fixture
	unshare -n python3 tests/test_lanbridge.py
	unshare -n python3 tests/test_lanbridge_adopt.py

test-lanbridge-adopt: tests/test_lanbridge_config tests/httpd_fixture
	unshare -n python3 tests/test_lanbridge_adopt.py

.PHONY: test-lanbridge

# Instrument every native-controller/parser allocation and retain the same HTTP
# fixture and real Linux namespace scenarios used by the release build.
LB_SAN_SRC = src/lanbridge.c src/lanbridge_config.c src/lanbridge_kernel.c src/lanbridge_bus.c src/device.c vendor/cJSON.c
LB_SAN_OBJ = $(patsubst %.c,.build/lanbridge-sanitize/%.o,$(LB_SAN_SRC))
LB_SAN_FLAGS = -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
LB_HTTP_OBJ = $(PLUGIN_OBJ) src/httpd.o src/api_keys.o src/disk.o src/uploads.o src/web_assets.o src/gw.o src/led.o src/device.o vendor/cJSON.o src/settings.o src/permissions.o src/recovery.o src/platform_setup.o src/installer.o src/net_setup.o vendor/tomlc17/tomlc17.o src/lanbridge.o src/lanbridge_config.o src/net_guard.o src/lanbridge_kernel.o src/lanbridge_bus.o src/model_probe.o src/buttons.o

# Exercise card storage/dispatch ownership under sanitizers with the actual
# HTTP fixture and independent loopback peers, without field device access.
.build/cards-plugins.san.o: src/plugins.c src/plugin_cards.inc src/plugin_card_inputs.inc src/plugin_card_actions.inc src/plugin_sources.inc src/plugin_setup.inc src/plugin_conversations.inc
	mkdir -p .build
	$(CC) $(CFLAGS) $(CPPFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -c -o $@ $<

tests/httpd_fixture.san: tests/httpd_fixture.c $(LB_HTTP_OBJ) .build/cards-plugins.san.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -Wl,--wrap=plugin_runtime_snapshot -o $@ $< $(filter-out src/plugins.o,$(LB_HTTP_OBJ)) .build/cards-plugins.san.o $(LDLIBS)

test-cards-sanitize: tests/httpd_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_cards.py --fixture tests/httpd_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_card_controls.py --fixture tests/httpd_fixture.san

.PHONY: test-cards-sanitize

.build/lanbridge-sanitize/%.o: %.c
	mkdir -p $(@D)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LB_SAN_FLAGS) -MMD -MP -c -o $@ $<

.build/lanbridge-sanitize/httpd_fixture: tests/httpd_fixture.c $(LB_SAN_OBJ) $(LB_HTTP_OBJ) $(WAMR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LB_SAN_FLAGS) -o $@ $< $(LB_SAN_OBJ) $(filter-out $(LB_SAN_SRC:.c=.o),$(LB_HTTP_OBJ)) $(LDLIBS)

.build/lanbridge-sanitize/test_lanbridge_config: tests/test_lanbridge_config.c $(LB_SAN_OBJ) $(filter-out src/main.o,$(OBJ)) $(WAMR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(LB_SAN_FLAGS) -o $@ $< $(LB_SAN_OBJ) $(filter-out src/main.o $(LB_SAN_SRC:.c=.o),$(OBJ)) $(LDLIBS)

test-lanbridge-sanitize: .build/lanbridge-sanitize/httpd_fixture .build/lanbridge-sanitize/test_lanbridge_config
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 GW_TEST_EXIT_TIMEOUT=15 GW_TEST_LANBRIDGE_FAST=1 GW_TEST_LB_HTTP=$(CURDIR)/.build/lanbridge-sanitize/httpd_fixture GW_TEST_LB_CONFIG=$(CURDIR)/.build/lanbridge-sanitize/test_lanbridge_config unshare -n python3 tests/test_lanbridge.py

-include $(LB_SAN_OBJ:.o=.d)
.PHONY: test-lanbridge-sanitize

test-lanbridge-adopt-sanitize: .build/lanbridge-sanitize/httpd_fixture .build/lanbridge-sanitize/test_lanbridge_config
	ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 GW_TEST_LB_HTTP=$(CURDIR)/.build/lanbridge-sanitize/httpd_fixture GW_TEST_LB_CONFIG=$(CURDIR)/.build/lanbridge-sanitize/test_lanbridge_config unshare -n python3 tests/test_lanbridge_adopt.py

.PHONY: test-lanbridge-adopt test-lanbridge-adopt-sanitize

# Standalone self-authored protocol core. Deliberately does not use LDLIBS,
# gateway headers, cJSON, libcrypto, libssl, or a third-party protocol stack.
PROTOCOL_FLAGS = -O2 -g -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -Isrc/protocol
PROTOCOL_SAN_FLAGS = -O1 -g -std=c11 -Wall -Wextra -Werror -D_GNU_SOURCE -Isrc/protocol -fsanitize=address,undefined -fno-omit-frame-pointer

tools/protocol_probe: tools/protocol_probe.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -pthread -o $@ tools/protocol_probe.c $(PROTOCOL_SRC)

tests/test_proto_crypto: tests/test_proto_crypto.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_crypto.c $(PROTOCOL_SRC)

tests/test_proto_rsa: tests/test_proto_rsa.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -DPC_RSA_TEST_FAULT -o $@ tests/test_proto_rsa.c $(PROTOCOL_SRC)

tools/tls_server_probe: tools/tls_server_probe.c src/tls_listener.c src/tls_listener.h src/plugin_work.c src/plugin_work.h $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -pthread -o $@ tools/tls_server_probe.c src/tls_listener.c src/plugin_work.c $(PROTOCOL_SRC)

tests/test_proto_mqtt: tests/test_proto_mqtt.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_mqtt.c $(PROTOCOL_SRC)

tests/test_proto_x509: tests/test_proto_x509.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_x509.c $(PROTOCOL_SRC)

tests/bench_proto_crypto: tests/bench_proto_crypto.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/bench_proto_crypto.c $(PROTOCOL_SRC)

# Optional independent test oracle. This dependency belongs to this test only.
tests/test_proto_oracle: tests/test_proto_oracle.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_oracle.c $(PROTOCOL_SRC) -lcrypto

test-protocol: tests/test_proto_crypto tests/test_proto_mqtt tests/test_proto_x509 tools/protocol_probe
	./tests/test_proto_crypto
	./tests/test_proto_mqtt
	python3 tests/test_secure_mqtt.py

test-protocol-oracle: tests/test_proto_oracle
	./tests/test_proto_oracle

.build/protocol-sanitize/tests/test_proto_oracle: tests/test_proto_oracle.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	mkdir -p $(@D)
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_oracle.c $(PROTOCOL_SRC) -lcrypto

.build/protocol-sanitize/tools/protocol_probe: tools/protocol_probe.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	mkdir -p .build/protocol-sanitize/tools
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -pthread -o $@ tools/protocol_probe.c $(PROTOCOL_SRC)

.build/protocol-sanitize/tests/test_proto_crypto: tests/test_proto_crypto.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	mkdir -p .build/protocol-sanitize/tests
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_crypto.c $(PROTOCOL_SRC)

.build/protocol-sanitize/tests/test_proto_mqtt: tests/test_proto_mqtt.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	mkdir -p .build/protocol-sanitize/tests
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_mqtt.c $(PROTOCOL_SRC)

.build/protocol-sanitize/tests/test_proto_x509: tests/test_proto_x509.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	mkdir -p .build/protocol-sanitize/tests
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_x509.c $(PROTOCOL_SRC)

test-protocol-sanitize: .build/protocol-sanitize/tools/protocol_probe .build/protocol-sanitize/tests/test_proto_crypto .build/protocol-sanitize/tests/test_proto_mqtt .build/protocol-sanitize/tests/test_proto_x509
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 ./.build/protocol-sanitize/tests/test_proto_crypto
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 ./.build/protocol-sanitize/tests/test_proto_mqtt
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 python3 tests/test_secure_mqtt.py --probe .build/protocol-sanitize/tools/protocol_probe

.PHONY: test-protocol test-protocol-oracle test-protocol-sanitize

tests/test_plugin_work: tests/test_plugin_work.c src/plugin_work.c $(PROTOCOL_SRC) src/plugin_work.h
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -pthread -o $@ tests/test_plugin_work.c src/plugin_work.c $(PROTOCOL_SRC)

# The MQTT northbound disk queue on its own (docs/53).
tests/test_plugin_spool: tests/test_plugin_spool.c src/plugin_spool.c src/plugin_spool.h
	$(CC) $(CFLAGS) -Isrc -o $@ tests/test_plugin_spool.c src/plugin_spool.c -lz

.PHONY: test-plugin-http-client
test-plugin-http-client: tests/plugin_runtime_fixture tests/httpd_fixture
	python3 -u tests/test_plugin_http_client.py
	python3 -u tests/test_plugin_http_api.py

test-plugin-mqtt: tests/plugin_runtime_fixture tests/test_plugin_work tests/test_plugin_spool tools/mqtt_broker_probe tests/bench_mqtt_spool_seed
	./tests/test_plugin_work
	./tests/test_plugin_spool
	python3 tests/test_plugin_mqtt.py
	python3 tests/test_mqtt_recovery.py
	python3 tests/test_plugin_mqtt_will.py
	python3 tests/test_plugin_mqtt_drain.py

.build/plugin-mqtt-sanitize/plugin_runtime_fixture: tests/plugin_runtime_fixture.san
	mkdir -p .build/plugin-mqtt-sanitize
	cp $< $@

.build/plugin-mqtt-sanitize/test_plugin_work: tests/test_plugin_work.c src/plugin_work.c $(PROTOCOL_SRC) src/plugin_work.h
	mkdir -p .build/plugin-mqtt-sanitize
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -pthread -o $@ tests/test_plugin_work.c src/plugin_work.c $(PROTOCOL_SRC)

.build/plugin-mqtt-sanitize/test_plugin_spool: tests/test_plugin_spool.c src/plugin_spool.c src/plugin_spool.h
	mkdir -p .build/plugin-mqtt-sanitize
	$(CC) $(CFLAGS) -Isrc -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ tests/test_plugin_spool.c src/plugin_spool.c -lz

test-plugin-mqtt-sanitize: .build/plugin-mqtt-sanitize/plugin_runtime_fixture .build/plugin-mqtt-sanitize/test_plugin_work .build/plugin-mqtt-sanitize/test_plugin_spool
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 ./.build/plugin-mqtt-sanitize/test_plugin_work
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./.build/plugin-mqtt-sanitize/test_plugin_spool
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 python3 tests/test_plugin_mqtt.py --fixture .build/plugin-mqtt-sanitize/plugin_runtime_fixture
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plugin_mqtt_will.py --fixture .build/plugin-mqtt-sanitize/plugin_runtime_fixture
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plugin_mqtt_drain.py --fixture .build/plugin-mqtt-sanitize/plugin_runtime_fixture

tests/bench_mqtt_spool_seed: tests/bench_mqtt_spool_seed.c src/plugin_spool.c src/plugin_spool.h
	$(CC) $(CFLAGS) -Isrc -o $@ tests/bench_mqtt_spool_seed.c src/plugin_spool.c -lz

bench-mqtt-spool: tests/bench_mqtt_spool_seed tests/plugin_runtime_fixture
	python3 tests/bench_mqtt_spool.py

test-plugin-mqtt-drain: tests/plugin_runtime_fixture
	python3 tests/test_plugin_mqtt_drain.py

.PHONY: bench-mqtt-spool test-plugin-mqtt-drain

.PHONY: test-plugin-mqtt test-plugin-mqtt-sanitize

# Modbus RTU dial-in (docs/94): framing on its own, then real instances against fake DTUs.
tests/test_dialin: tests/test_dialin.c src/dialin.c src/dialin.h src/gw.o vendor/cJSON.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc -o $@ tests/test_dialin.c src/dialin.c src/gw.o vendor/cJSON.o -pthread

test-dialin: tests/test_dialin tests/plugin_runtime_fixture
	./tests/test_dialin
	python3 tests/test_plugin_dialin.py
	python3 tests/test_plugin_model_mqtt.py

.build/dialin-sanitize/test_dialin: tests/test_dialin.c src/dialin.c src/dialin.h src/gw.c vendor/cJSON.c
	mkdir -p .build/dialin-sanitize
	$(CC) $(CPPFLAGS) -O1 -g -std=c11 -Wall -Wextra -Werror -pthread -D_GNU_SOURCE -Isrc -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ tests/test_dialin.c src/dialin.c src/gw.c vendor/cJSON.c

test-dialin-sanitize: .build/dialin-sanitize/test_dialin tests/plugin_runtime_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./.build/dialin-sanitize/test_dialin
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plugin_dialin.py --fixture tests/plugin_runtime_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plugin_model_mqtt.py --fixture tests/plugin_runtime_fixture.san

.PHONY: test-dialin test-dialin-sanitize

test-tls-server: tools/tls_server_probe tests/test_proto_rsa
	python3 tests/test_tls_server.py

.build/tls-server-sanitize/tls_server_probe: tools/tls_server_probe.c src/tls_listener.c src/tls_listener.h src/plugin_work.c src/plugin_work.h $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	mkdir -p .build/tls-server-sanitize
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -pthread -o $@ tools/tls_server_probe.c src/tls_listener.c src/plugin_work.c $(PROTOCOL_SRC)

.build/tls-server-sanitize/test_proto_rsa: tests/test_proto_rsa.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	mkdir -p .build/tls-server-sanitize
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -DPC_RSA_TEST_FAULT -o $@ tests/test_proto_rsa.c $(PROTOCOL_SRC)

test-tls-server-sanitize: .build/tls-server-sanitize/tls_server_probe .build/tls-server-sanitize/test_proto_rsa
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 python3 tests/test_tls_server.py --server .build/tls-server-sanitize/tls_server_probe --rsa .build/tls-server-sanitize/test_proto_rsa

.PHONY: test-tls-server test-tls-server-sanitize

BROKER_SRC = src/protocol/proto_broker.c src/tls_listener.c src/plugin_work.c $(PROTOCOL_SRC)
tools/mqtt_broker_probe: tools/mqtt_broker_probe.c $(BROKER_SRC) $(wildcard src/protocol/*.h) src/tls_listener.h src/plugin_work.h
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -pthread -o $@ tools/mqtt_broker_probe.c $(BROKER_SRC)

.build/broker-sanitize/mqtt_broker_probe: tools/mqtt_broker_probe.c $(BROKER_SRC) $(wildcard src/protocol/*.h) src/tls_listener.h src/plugin_work.h
	mkdir -p .build/broker-sanitize
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -pthread -o $@ tools/mqtt_broker_probe.c $(BROKER_SRC)

tests/test_proto_broker: tests/test_proto_broker.c src/protocol/proto_broker.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_broker.c src/protocol/proto_broker.c $(PROTOCOL_SRC)

.build/broker-sanitize/test_proto_broker: tests/test_proto_broker.c src/protocol/proto_broker.c $(PROTOCOL_SRC) $(wildcard src/protocol/*.h)
	mkdir -p .build/broker-sanitize
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ tests/test_proto_broker.c src/protocol/proto_broker.c $(PROTOCOL_SRC)

test-broker: tests/test_proto_broker tools/mqtt_broker_probe
	./tests/test_proto_broker
	python3 tests/test_mqtt_broker.py

test-broker-sanitize: .build/broker-sanitize/test_proto_broker .build/broker-sanitize/mqtt_broker_probe
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 ./.build/broker-sanitize/test_proto_broker
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 python3 tests/test_mqtt_broker.py --probe .build/broker-sanitize/mqtt_broker_probe

.PHONY: test-broker test-broker-sanitize

# Explicit capacity/soak entry, never included in the quick regression suite.
# OpenSSL clients share the test host CPU; no physical device is contacted.
BROKER_LOAD_ARGS ?= --clients 512,1024,4096 --seconds 120 --reconnect --slow-consumer
test-plugin-broker-load: tests/plugin_runtime_fixture
	mkdir -p .build
	python3 tests/test_plugin_broker_load.py --json .build/broker-load.json $(BROKER_LOAD_ARGS)

test-native-security-modes: gw-agent tests/httpd_fixture tests/plugin_runtime_fixture
	python3 tests/test_plugin_security_modes.py
	python3 tests/test_plugin_security_api.py

.PHONY: test-native-security-modes

tests/test_resource_limits: tests/test_resource_limits.c src/history.c $(wildcard src/history*.inc) src/plugin_runtime.o $(NATIVE_OBJ) src/plugin_vm.o src/serial_ports.o src/gw.o vendor/cJSON.o $(WAMR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections,--wrap=malloc -o $@ tests/test_resource_limits.c src/plugin_runtime.o $(filter-out src/history.o,$(NATIVE_OBJ)) src/plugin_vm.o src/serial_ports.o src/gw.o vendor/cJSON.o $(WAMR) -lz -lm -ldl -l:libcurl.so.4

tests/test_catalog_budget: tests/test_catalog_budget.c src/httpd.c $(filter-out src/main.o src/httpd.o,$(OBJ)) $(WAMR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -Wl,--wrap=cJSON_BeginScratch -o $@ tests/test_catalog_budget.c $(filter-out src/main.o src/httpd.o,$(OBJ)) $(LDLIBS)

test-plugin-capacity: gw-agent tests/httpd_fixture tests/plugin_runtime_fixture tests/test_resource_limits tests/test_catalog_budget
	./tests/test_catalog_budget
	./tests/test_resource_limits
	python3 tests/test_plugin_capacity.py

test-plugin-capacity-sanitize: tests/plugin_runtime_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plugin_capacity.py --fixture tests/plugin_runtime_fixture.san --runtime-only

.PHONY: test-plugin-capacity test-plugin-capacity-sanitize

tests/bignum_oracle: tests/bignum_oracle.c src/protocol/proto_bignum.c src/protocol/proto_sha256.c $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ $(filter %.c,$^)

tests/bignum_oracle.san: tests/bignum_oracle.c src/protocol/proto_bignum.c src/protocol/proto_sha256.c $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ $(filter %.c,$^)

test-bignum: tests/bignum_oracle
	python3 tests/test_bignum_math.py tests/bignum_oracle

test-bignum-sanitize: tests/bignum_oracle.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_bignum_math.py tests/bignum_oracle.san

.PHONY: test-plugin-broker-load test-bignum test-bignum-sanitize

-include $(DEP)

tests/test_proto_rtu: tests/test_proto_rtu.c $(MODBUS_SRC) src/protocol/proto_rtu.h
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Werror -Isrc/protocol -o $@ tests/test_proto_rtu.c $(MODBUS_SRC) -lm

tests/test_proto_rtu.san: tests/test_proto_rtu.c $(MODBUS_SRC) src/protocol/proto_rtu.h
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -Isrc/protocol -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ tests/test_proto_rtu.c $(MODBUS_SRC) -lm

test-rtu: tests/test_proto_rtu tests/plugin_runtime_fixture
	./tests/test_proto_rtu
	python3 tests/test_plugin_rtu_slave.py

test-rtu-sanitize: tests/test_proto_rtu.san tests/plugin_runtime_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./tests/test_proto_rtu.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plugin_rtu_slave.py --fixture tests/plugin_runtime_fixture.san

.PHONY: test-rtu test-rtu-sanitize

tests/test_proto_dlt645: tests/test_proto_dlt645.c src/protocol/proto_dlt645.c src/protocol/proto_dlt645.h
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Werror -Isrc/protocol -o $@ $(filter %.c,$^)

tests/test_proto_dlt645.san: tests/test_proto_dlt645.c src/protocol/proto_dlt645.c src/protocol/proto_dlt645.h
	$(CC) $(PROTOCOL_SAN_FLAGS) -o $@ $(filter %.c,$^)

test-dlt645: tests/test_proto_dlt645 tests/plugin_runtime_fixture tests/httpd_fixture
	./tests/test_proto_dlt645
	python3 tests/test_plugin_dlt645.py
	python3 tests/test_dlt645_history.py

test-dlt645-sanitize: tests/test_proto_dlt645.san tests/plugin_runtime_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./tests/test_proto_dlt645.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plugin_dlt645.py --fixture tests/plugin_runtime_fixture.san

.PHONY: test-dlt645 test-dlt645-sanitize

tests/test_proto_mc: tests/test_proto_mc.c src/protocol/proto_mc.c src/protocol/proto_mc.h src/protocol/proto_value.c src/protocol/proto_write.h
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Werror -Isrc/protocol -o $@ tests/test_proto_mc.c src/protocol/proto_mc.c src/protocol/proto_value.c -lm

tests/test_proto_mc.san: tests/test_proto_mc.c src/protocol/proto_mc.c src/protocol/proto_mc.h src/protocol/proto_value.c src/protocol/proto_write.h
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -Isrc/protocol -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ tests/test_proto_mc.c src/protocol/proto_mc.c src/protocol/proto_value.c -lm

test-mc: tests/test_proto_mc tests/test_mc_adapter tests/plugin_runtime_fixture
	./tests/test_proto_mc
	./tests/test_mc_adapter
	python3 tests/test_plugin_mc.py
	python3 tests/test_plc_quality.py mc

test-mc-sanitize: tests/test_proto_mc.san tests/test_mc_adapter.san tests/plugin_runtime_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./tests/test_proto_mc.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./tests/test_mc_adapter.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plugin_mc.py --fixture tests/plugin_runtime_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plc_quality.py mc --fixture tests/plugin_runtime_fixture.san

.PHONY: test-mc test-mc-sanitize

tests/test_mc_adapter: tests/test_mc_adapter.c src/plugin_mc.c src/plugin_mc.h src/protocol/proto_mc.c src/protocol/proto_mc.h src/protocol/proto_value.c src/protocol/proto_write.h src/plugin_native.h src/gw.h vendor/cJSON.c
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Werror -pthread -Isrc -Ivendor -o $@ $(filter %.c,$^) -lm

tests/test_mc_adapter.san: tests/test_mc_adapter.c src/plugin_mc.c src/plugin_mc.h src/protocol/proto_mc.c src/protocol/proto_mc.h src/protocol/proto_value.c src/protocol/proto_write.h src/plugin_native.h src/gw.h vendor/cJSON.c
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -pthread -Isrc -Ivendor -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ $(filter %.c,$^) -lm

tests/test_proto_s7: tests/test_proto_s7.c src/protocol/proto_s7.c src/protocol/proto_s7.h src/protocol/proto_value.c
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Werror -Isrc/protocol -o $@ $(filter %.c,$^) -lm

tests/test_proto_s7.san: tests/test_proto_s7.c src/protocol/proto_s7.c src/protocol/proto_s7.h src/protocol/proto_value.c
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -Isrc/protocol -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ $(filter %.c,$^) -lm

tests/test_s7_adapter: tests/test_s7_adapter.c src/plugin_s7.c src/plugin_s7.h src/protocol/proto_s7.c src/protocol/proto_s7.h src/protocol/proto_value.c src/protocol/proto_write.h src/plugin_native.h src/gw.h vendor/cJSON.c
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Werror -pthread -Isrc -Ivendor -o $@ $(filter %.c,$^) -lm

tests/test_s7_adapter.san: tests/test_s7_adapter.c src/plugin_s7.c src/plugin_s7.h src/protocol/proto_s7.c src/protocol/proto_s7.h src/protocol/proto_value.c src/protocol/proto_write.h src/plugin_native.h src/gw.h vendor/cJSON.c
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -pthread -Isrc -Ivendor -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ $(filter %.c,$^) -lm

test-s7: tests/test_proto_s7 tests/test_s7_adapter tests/plugin_runtime_fixture
	./tests/test_proto_s7
	./tests/test_s7_adapter
	python3 tests/test_plugin_s7.py
	python3 tests/test_plc_quality.py s7

test-s7-sanitize: tests/test_proto_s7.san tests/test_s7_adapter.san tests/plugin_runtime_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./tests/test_proto_s7.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 ./tests/test_s7_adapter.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plugin_s7.py --fixture tests/plugin_runtime_fixture.san
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 python3 tests/test_plc_quality.py s7 --fixture tests/plugin_runtime_fixture.san

.PHONY: test-s7 test-s7-sanitize

# Pure C OPC UA core and independent stdio peers; external stacks are test-only.
.PHONY: test-ua-regressions
test-ua-regressions: tests/plugin_runtime_fixture
	python3 tests/test_plugin_ua_regressions.py

UA_CORE_SRC = $(UA_SRC) $(PROTOCOL_SRC)
tools/ua_service_probe: tools/ua_service_probe.c $(UA_CORE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -o $@ $< $(UA_CORE_SRC) -lm
tools/ua_client_probe: tools/ua_client_probe.c $(UA_CORE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -o $@ $< $(UA_CORE_SRC) -lm
tests/test_proto_ua: tests/test_proto_ua.c $(UA_CORE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ $< $(UA_CORE_SRC) -lm
tests/ua_crypto_oracle: tests/ua_crypto_oracle.c $(UA_CORE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ $< $(UA_CORE_SRC) -lm
tests/ua_crypto_oracle.san: tests/ua_crypto_oracle.c $(UA_CORE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ $< $(UA_CORE_SRC) -lm
tests/test_proto_ua.san: tests/test_proto_ua.c $(UA_CORE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -o $@ $< $(UA_CORE_SRC) -lm

UA_BACKPRESSURE_SRC = src/plugin_ua.c src/plugin_work.c src/modbus_listener.c src/protocol/proto_value.c src/protocol/proto_modbus.c $(UA_CORE_SRC) vendor/cJSON.c
tests/test_ua_backpressure: tests/test_ua_backpressure.c $(UA_BACKPRESSURE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -Ivendor -pthread -o $@ $< $(UA_BACKPRESSURE_SRC) -lm

tests/test_ua_backpressure.san: tests/test_ua_backpressure.c $(UA_BACKPRESSURE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -Ivendor -pthread -o $@ $< $(UA_BACKPRESSURE_SRC) -lm

tests/test_ua_renewal_queue: tests/test_ua_renewal_queue.c $(UA_BACKPRESSURE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -Ivendor -pthread -o $@ $< $(UA_BACKPRESSURE_SRC) -lm

tests/test_ua_renewal_queue.san: tests/test_ua_renewal_queue.c $(UA_BACKPRESSURE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -Ivendor -pthread -o $@ $< $(UA_BACKPRESSURE_SRC) -lm

tests/test_ua_fairness: tests/test_ua_fairness.c $(UA_BACKPRESSURE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -Ivendor -pthread -o $@ $< $(UA_BACKPRESSURE_SRC) -lm

tests/test_ua_fairness.san: tests/test_ua_fairness.c $(UA_BACKPRESSURE_SRC) $(wildcard src/protocol/*.h)
	$(CC) $(PROTOCOL_SAN_FLAGS) $(PROTOCOL_ARCH_FLAGS) -Isrc -Ivendor -pthread -o $@ $< $(UA_BACKPRESSURE_SRC) -lm

# Run in a disposable Linux environment as root to check real uid/gid recovery.
test-apps-owners:
	$(CC) $(CFLAGS) $(CPPFLAGS) -ffunction-sections -fdata-sections tests/test_apps_owners.c vendor/cJSON.c -Wl,--gc-sections -lcrypto -lz -o /tmp/gw-test-apps-owners
	/tmp/gw-test-apps-owners
	python3 tests/test_gateway_auth.py
	python3 tests/test_isolation_verify.py

.PHONY: test-apps-owners
