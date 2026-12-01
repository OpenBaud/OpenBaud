# Gateway C plugin SDK 1

The gateway executable contains the C WAMR classic interpreter. Separately installed C sources compile to a Wasm module; no new gateway executable, guest OS process or guest thread is needed. The native Codex package manages distribution and Skills/MCP. The gateway adapter manages device instances, code execution, resource ownership and rollback.

## Package and commands

```
package/
  .codex-plugin/plugin.json
  gateway-plugin.json
  main.c                 (other root-level .c/.h files are allowed)
  tests.json
  module.wasm            (build output)
  build.json
  test-report.json
```

Run on the gateway:

```
/usr/local/gw-agent/gw-agent --plugin build /absolute/task/workspace/package
/usr/local/gw-agent/gw-agent --plugin test /absolute/task/workspace/package
/usr/local/gw-agent/gw-agent --plugin install /absolute/task/workspace/package
/usr/local/gw-agent/gw-agent --plugin pack /absolute/task/workspace/package /absolute/export.tar.gz
```

The build uses installed clang + wasm-ld. All root-level C files are compiled together. Define `GW_PLUGIN_IMPLEMENTATION` before including `gw_plugin.h` in exactly one source file. Implement all four callbacks returning 0 for success. A negative result stops the instance. Use fixed bounded memory; implement/copy small C utility functions if needed. The target is freestanding C, not Linux: libc/OS imports fail validation. Header changes that break ABI require a new SDK version.

Each module is <=1 MiB, one linear memory with an explicit maximum <=512 KiB, <=128 table entries, one permitted import (`gw.call`) and no automatic start/constructors. Each callback including stop/buffer has a 300,000-instruction limit. There are <=64 host calls per callback, 4 channels per instance, 1024 saved instances across Wasm and native protocols, and one shared plugin event thread. Disabled and stopped saved instances count toward the limit; deleting an instance releases its slot. Channel output buffers are allocated on first send and released on close. Oversize input, traps and budget exhaustion stop only the affected instance. WAMR's shared loader/interpreter heap remains bounded to 32 MiB, so the number of Wasm instances that can run simultaneously depends on each module's memory use. These limits constrain resources; they are not a claim of perfect isolation against bugs in the embedded runtime.

## Descriptor

`gateway-plugin.json` fields: `id`, `name`, `description`, `version`, `sdkVersion:1`, `module:"module.wasm"`, `configSchema`, `tools`. `id` matches native `plugin.json.name`, lower-case letters/digits/hyphens, <=64 characters. Version is a short semantic version. The native installation copy receives a content-derived `+codex` cache suffix; module version remains the descriptor version.

Schemas support object/properties/required/additionalProperties:false, arrays/items, string/minLength/maxLength/enum, integer/number/minimum/maximum, boolean, title, description and default. Maximum nesting 6, 64 object members/array items and 4096-byte strings. Tools have `name` (lower-case letters/digits/underscores), `description`, `inputSchema` (object). There are at most 32 tools. The local page generates forms from the same schema used for validation.

## Callbacks and host functions

- `gw_start()`: read configuration, open named configured channels, arrange a timer, return immediately.
- `gw_event(type, channel, length)`: `GW_CONNECTED=1`, `GW_DATA=2`, `GW_CLOSED=3`, `GW_TIMER=4`, `GW_SENT=5`. Bytes live in `gw_input` until the next callback. Copy partial frames into bounded state. TCP is a byte stream; UDP preserves datagram boundaries. A close may contain a short reason. Timer has channel 0. TCP listener connections receive their own handles.
- `gw_call(length)`: `gw_input` contains the call JSON (`tool`, `arguments`, `id`, etc). `gw_argument()` reads individual argument values. Dispatch only the declared tools. `gw_reply()` returns immediate JSON; otherwise the API returns `accepted:true`. Later events can publish completion. Do not equate acceptance with device acknowledgement.
- `gw_stop()`: perform bounded in-memory cleanup; host imports are disabled during shutdown. The host closes all owned handles/timers and frees the module regardless of callback errors.
- `gw_config(key,out,capacity)` / `gw_argument`: return string value or compact JSON for another type, NUL terminated. Negative return on missing key/insufficient capacity.
- `gw_open(name)`: opens `config.channels[name]`, returns handle 1..4 or negative error. One owner per serial port. TCP connect completes asynchronously. No OS descriptor is exposed.
- `gw_send(handle,bytes,length)`: copies <=8192 bytes into a bounded queue; returns length on acceptance, -11 if prior data is still queued. `GW_SENT` means the OS accepted the bytes, not that the device executed them. Retry on an event/timer, never in a busy loop. Sends have a 5-second deadline.
- `gw_close(handle)`: closes and cancels pending I/O. Old events are invalidated by generation.
- `gw_after(ms)`: replaces the single instance timer; 0 cancels; positive values are clamped to at least 10 ms, maximum 24 hours.
- `gw_publish(json)`: replaces the instance's latest decoded result, <=8192 bytes. Use names/units useful to the user. Snapshots/SSE are coalesced; this is not a historical time-series database.
- `gw_log_message(text)`: latest short diagnostic, <=160 displayed bytes. Never include secrets.
- `gw_reply(json)`: immediate tool result, <=8192 bytes.

## Channels

```json
{"channels":{"device":{"transport":"serial","path":"COM2","baud":9600,"bits":8,"parity":"none","stopBits":1,"rs485":false}}}
{"channels":{"device":{"transport":"tcp","host":"192.0.2.10","port":502}}}
{"channels":{"device":{"transport":"tcp","host":"0.0.0.0","port":1502,"listen":true}}}
{"channels":{"device":{"transport":"udp","host":"192.0.2.10","port":4001}}}
```

Use physical COM labels when asking the user about wiring, saving task answers and configuring serial channels. `list.serialPortOptions` contains `{name,path,available,allowed}` from the board selected by `/etc/scada/device-type` in `/etc/scada/device-config` → `file-map`; it is numerically ordered by COM number. Never guess a COM label from tty enumeration. `available:false` means the mapped device node is not present, not that its COM mapping disappeared. `allowed:false` means the deployment allow-list excludes it. The older `serialPorts` path array remains for compatibility. If `serialMappingStatus` is not `ready`, ask the user to confirm wiring later; do not invent a mapping.

Declare serial channel `path` as `{"type":"string","format":"serial-port","title":"COM port"}`; do not hardcode a board's ports in the schema. The page renders COM choices and the C host resolves the logical name to the actual path before opening. Existing mapped Linux path configurations remain supported. The mapping is loaded once at gateway startup; restart the gateway after an administrator changes the board mapping. File-map entries for LEDs, PPP or modems do not become plugin ports.

Supported baud:1200/2400/4800/9600/19200/38400/57600/115200; bits7/8; parity none/even/odd; stopBits1/2. `rs485:true` requires the device driver's Linux RS-485 ioctl support; omit for hardware that controls direction automatically. A COM name identifies a connector, not its electrical mode; confirm RS-232/RS-485/UART and wiring separately. `GW_PLUGIN_SERIAL_PORTS` remains an explicit path allow-list and also constrains mapped COM aliases. Without a SCADA configuration file, legacy on-board ttyS paths excluding ttyS0 remain supported by the runtime but are not assigned made-up COM labels. Tests use PTYs only; `GW_DEVICE_CONFIG` and `GW_DEVICE_TYPE` override metadata file locations for isolated tests.

Network is currently IPv4 literal only, no DNS/TLS or UDP server. MQTT without TLS and Modbus TCP are guest protocol implementations over TCP. Do not claim these protocol implementations exist until compiled/tested. No transmission happens until an instance is explicitly started (or a previously enabled instance is restored after restart).

## Deterministic tests

`tests.json` contains 1..32 `cases`. Each case starts a fresh module, calls `gw_start`, supplies <=64 `steps`, calls `gw_stop`, and compares the exact ordered send/publish/reply trace to `expected`. No network or serial device is opened. `config` is available to the guest. Simulated `gw_open` allocates handles sequentially. Steps are `event: connected|data|closed|timer|sent` with `channel` and optional lower-case hex bytes, or `event:call,tool,arguments`. Send expectations have `op:send,channel,hex`; publish/reply expectations have `op:publish|reply,value`. Start failures/traps or mismatches fail the CLI. Add independent protocol vectors, not just self-comparison. See `example/tests.json`.

The CLI automatically records build/test progress for directories under a registered task workspace; the gateway must be available for these managed operations. Concurrent operations are rejected, completion is matched to an operation ID and current module/test hashes, and interrupted operations expire after 120 seconds. Installation links the task to the installed plugin without a manual phase update.

Test cases may set `traceTimers:true` to include `{op:"after",milliseconds:N}` in the expected trace. `openResults:[-5,-5,1]` simulates two failed opens followed by a normal handle allocation; no physical I/O is performed. Use these for first-open recovery and fractional polling intervals.

Installation copies the candidate into a private bounded snapshot, reruns its actual `tests.json` with a separate Wasm simulator process (10-second deadline), and rejects missing/failing tests. It does not trust preexisting reports. The generated report includes SHA-256 for both module and test definitions. Installation validates actual module bytes and stores SHA-256. Runtime always reads the immutable version snapshot and rechecks the module hash. Configuration remains outside versioned packages. Native uninstall is detected within 30 seconds; the gateway uninstall action stops resources immediately. Native-list errors preserve known running state instead of treating errors as an empty registry. A gateway-controlled upgrade that fails startup attempts to restore the previous version; verify reported runtime after a timeout or failed rollback.
