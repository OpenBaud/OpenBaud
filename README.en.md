# OpenBaud

[简体中文](./README.md) · **English**

OpenBaud is an IoT system for edge gateways. Give the AI agent an instrument’s register map and tell it what you want to measure. It uses the map to configure data collection. You can check a reading against the instrument, start polling, and use the readings to build a dashboard.

The gateway communicates with devices, stores readings, and runs applications locally. The agent uses a DeepSeek model and Codex to configure devices and build apps.

**Current release.** Download the Linux ARM64 program, SHA-256 checksums, or matching source from the [v0.3.11 release](https://github.com/OpenBaud/OpenBaud/releases/tag/v0.3.11).

When you select `deepseek-flash`, the gateway supplies compact instructions at Codex startup if the catalog lacks an entry with that exact name. This reduces input for new conversations and keeps plugin development and interactive cards available. Existing model definitions and explicit skill settings take priority. The gateway leaves `config.toml` and `models.json` unchanged and skips these defaults for other models and named Codex profiles.

## Video demos

| Watch on YouTube | Demo |
| --- | --- |
| [<img src="https://i.ytimg.com/vi/VWOKTll29BY/hqdefault.jpg" width="240" alt="Watch the edge gateway and Codex demo">](https://youtu.be/VWOKTll29BY) | [Using an AI agent and Codex on an edge gateway](https://youtu.be/VWOKTll29BY)<br>4 min 27 sec |
| [<img src="https://i.ytimg.com/vi/VK8ETOROw8Y/hqdefault.jpg" width="240" alt="Watch the gateway plugin demo">](https://youtu.be/VK8ETOROw8Y) | [Gateway plugins with Codex, Modbus, PLCs, and MQTT](https://youtu.be/VK8ETOROw8Y)<br>1 min 41 sec |
| [<img src="https://i.ytimg.com/vi/RBms6LguyRY/hqdefault.jpg" width="240" alt="Watch the Linux command-line demo">](https://youtu.be/RBms6LguyRY) | [Deploying apps, analyzing data, and building interactive cards from the Linux command line](https://youtu.be/RBms6LguyRY)<br>2 min |

## Download and run

### First installation on a new gateway

Use an AArch64 Linux gateway with systemd and ARMv8 Crypto Extensions. The package requires glibc 2.29 or later, `libcrypto.so.1.1`, `libcurl.so.4`, `libsystemd.so.0`, `libz.so.1`, Bash, Python 3 and `flock`. TCP port 8080 must be available. Build from source if your system uses a different library ABI.

1. Download the ARM64 archive and `SHA256SUMS` from the [v0.3.11 release](https://github.com/OpenBaud/OpenBaud/releases/tag/v0.3.11) to the same directory on the gateway. Run:

   ```sh
   sha256sum -c SHA256SUMS &&
   tar -xzf openbaud-0.3.11-linux-arm64.tar.gz &&
   cd openbaud-0.3.11-linux-arm64 &&
   sudo ./install.sh
   ```

2. The installer generates a random console credential, installs the SDK, Gateway Plugin Builder and updater, and enables and starts `gw-agent.service`. Run `sudo cat /etc/gw-agent/auth.env`, then use the value after `GW_TOKEN=` to sign in at `http://<gateway-ip>:8080` on a trusted LAN. The generic service leaves networking and hardware management to the existing system services.

   To choose the initial credential, use `sudo ./install.sh --token-stdin` in step 1. Enter 8–95 printable ASCII characters without spaces. Use the exact value you entered to sign in. Rerunning the installer preserves an existing credential.

3. For AI conversations, open Settings, find Codex on the overview, select **Install Codex**, check for a version and install it. The gateway needs access to GitHub for the download. Configure your model provider and API key under model settings and verify the connection. The local console works before AI setup. Building custom C plugins on the gateway also requires `clang` and `wasm-ld`.

   To compile custom C plugins on a new gateway, install Codex and run `sudo python3 ./finalize-install.py` from the extracted installation directory. On Ubuntu 20.04 ARM64, the script can install Clang and the WebAssembly linker. On other systems install them first. The script enables Gateway Plugin Builder, builds and tests the SDK example and checks for updates. On a new M150UB, add `--m150ub` to initialize and verify field interconnection. It stays disabled by default.

4. Give each business application a separate read-only API key. See [Read gateway data from another server](#read-gateway-data-from-another-server).

For existing installations use the upgrade procedure below. If first installation is interrupted, rerun `sudo ./install.sh` from the same extracted release. Inspect the service with `systemctl status gw-agent.service` and `journalctl -u gw-agent.service -b`. For a foreground trial, set the `GW_TOKEN` environment variable and run `./gw-agent --port 8080` in the extracted directory. The running account needs write access to the state directory, which defaults to `/usr/local/gw-agent`.

**Build from source.** On Linux, install a C11 compiler, GNU Make, CMake 3.16 or later, the OpenSSL and zlib development files, and the curl and systemd runtime libraries. Run `make -j2` in the repository root to produce `gw-agent`.

### One-click gateway updates

If updates are already enabled on v0.3.1 through v0.3.10, check for updates in **Device maintenance** and install v0.3.11 directly.

If v0.3.0 is already running as `gw-agent.service`, verify and unpack the v0.3.11 archive and run the following once from the extracted directory.

```sh
sudo ./enable-updates.sh
```

The bootstrap uses the service credential to check the local gateway, downloads the verified executable from this release, and installs v0.3.11. The default HTTP port is 8080. Pass a different port as an argument, for example `sudo ./enable-updates.sh 8090`. It requires Python 3, systemd, `/etc/gw-agent/auth.env`, and a service running `/usr/local/gw-agent/gw-agent`. Foreground installations must first be configured as this service.

For subsequent releases, open **Settings → Device maintenance → OpenBaud updates** and choose **Check for gateway updates**. Review the release notes and select **Install gateway update**. Collection continues during download and pauses briefly for the service restart. The updater verifies the package digest, architecture and executable version, then checks the console and previously running collection instances. Failed health checks restore the previous executable. After a power interruption, the boot guard restores an unconfirmed switch before starting the service. Online updates replace the gateway program and embedded UI. On startup, the gateway refreshes the instructions for its installed Gateway Plugin Builder. The SDK, installed plugins and device configuration stay in their existing locations.

## From a temperature register to a trend chart

This example uses a Modbus TCP temperature instrument. Use the connection settings and register definition from your own instrument’s manual.

| Setting | Example |
| --- | --- |
| Connection | Instrument IP address, TCP port 502, unit ID 1 |
| Temperature register | Holding register at protocol address 0 (zero-based) |
| Data format | Signed 16-bit integer, 0.1 °C per count |

1. Open **Plugins**, choose **Add plugin**, and select **Modbus TCP**. Attach the register map, enter the instrument’s IP address, and describe what you want to read.

   > Read the temperature every 10 seconds. Use the attached register map to convert the raw value to °C. Let me check one reading first.

2. The completed plugin installs automatically. Open its details, choose **Add device**, enter the connection settings, and select **Test read once**. To edit its point definitions, choose **Add to chat**. With the example settings, a raw value of 235 should appear as **23.5 °C**. Compare it with the instrument’s display before selecting **Start after saving** and **Save configuration**.
3. Enable **Record history** for the device. After a few samples, open its history and select the temperature reading to see how it changes over time.
4. In the gateway’s apps view, choose **Create app** and select the temperature reading as a data source. Try this request:

   > Build a dashboard that shows the latest temperature and a chart for the past hour. Leave gaps wherever samples are missing.

   The dashboard can use a read-only credential to access live readings and recorded history.

## Read gateway data from another server

Starting with release `v0.3.3`, OpenBaud supports read-only keys for external systems. A reporting service or dashboard can use HTTP to read devices, points, current values, and history without installing an app on the gateway.

1. In **Settings → Device maintenance → Third-party API credentials**, an administrator enters the system name and selects **Create read-only key**. The key appears once and can be revoked independently.
2. Configure the gateway address (default `http://<gateway-IP>:8080`) in the external service and send its key in the `X-GW-Token` header on each request.
3. Open `/api-docs.html` on the gateway for parameters, JSON responses, and client code examples. To read a point’s history, call `POST /api/history/query` with its history series ID and a time range in Unix milliseconds.

## Check hardware ports

Open **Settings → Hardware ports** or select **Refresh status** to read local status without sending serial traffic. The M150UB also shows digital inputs and output readback. Outputs stay unchanged. No plugins or devices are required.

Before testing a digital output, isolate its external load and make sure no other program controls it. Select **Check** on the **DO1** or **DO2** row and confirm the original and target levels. The gateway switches that output for two seconds, restores the original level and checks the GPIO readback. Closing the page does not stop restoration. Verify the physical output separately at the terminal. If the gateway cannot confirm restoration, check the output immediately.

The gateway runs each factory check in its hardware worker thread. If restoration is unconfirmed, the warning clears when a later read returns the original level. Until then, the local I/O plugin skips that output in live readings and history. Other points continue sampling. Normal shutdown waits for the check to finish. If the service is forcibly terminated, verify the output at the terminal. On startup, the service reads the current levels without replaying a previous check.

Both status refresh and serial testing check for open serial handles. If ownership cannot be verified, the gateway sends nothing. Check process visibility and refresh the status. The RTU test rejects responses with excessive gaps between received fragments.

Connect an idle port only to a temporary Modbus RTU slave set to **9600 baud, 8N1, unit 1**, with a readable holding register at address **0**. Select **Check** on that COM row and confirm. After obtaining exclusive access and rechecking ownership, the gateway discards old input. If new data arrives during the next 20 milliseconds, the gateway sends nothing. Otherwise it sends one FC03 read and must receive the full response within one second. The driver may deliver a frame in batches up to 10 milliseconds apart. The gateway shows the register value after validating the unit, function, length and CRC of a normal reply. After a timeout or an echo without a slave response, wait one second before manually testing that port again. This reduces the risk of accepting a late reply. There are no automatic retries, and other idle ports remain available. After the gateway restores the serial settings and closes the port, disconnect the test slave. Leave active ports connected to their existing equipment.

## Manage conversation cards

Open **Settings → Device maintenance → Conversation cards** to see how many cards are in use. Select the cards you no longer need, choose **Delete selected cards** and confirm. Deleting a card removes its trends, form entries and operation records. The conversation, devices and device history remain available. Cards being edited or running an operation are temporarily unavailable for selection.

After five minutes without card access, the gateway saves any changes and releases the cache if no operations are pending. Reopening a conversation loads its cards again. Releasing the cache leaves the saved cards and the number of available card slots unchanged.

## Supported protocols

| What you want to connect | Gateway protocol or role |
| --- | --- |
| Electricity meters over RS-485 | [DL/T 645-2007](sdk/DLT645-2007.md) (pure C, read-only master) |
| Modbus instruments over serial or Ethernet | Modbus RTU, Modbus TCP, Modbus RTU over TCP |
| Mitsubishi or Siemens PLCs | MELSEC MC (3E frames over TCP), Siemens S7 (classic S7 over TCP) |
| Industrial devices or supervisory systems using OPC UA | OPC UA Client, OPC UA Server |
| Devices and platforms that publish or subscribe to MQTT messages | MQTT Client, MQTT Broker |
| [Cloud JSON APIs](sdk/HTTP-CLIENT.md) for reporting and polling | HTTP/HTTPS Client |
| Supervisory systems that read gateway data over Modbus | Modbus TCP Server, Modbus RTU Slave |

## License

This repository uses the [Apache License 2.0](./LICENSE).
