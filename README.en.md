# OpenBaud

[简体中文](./README.md) · **English**

OpenBaud is an IoT system for edge gateways. Give the AI agent an instrument’s register map and tell it what you want to measure. It uses the map to configure data collection. You can check a reading against the instrument, start polling, and use the readings to build a dashboard.

The gateway communicates with devices, stores readings, and runs applications locally. The agent uses a DeepSeek model and Codex to configure devices and build apps.

**Project status.** This repository contains the project overview, demos, and license. The gateway source code and installation packages have not been published yet. The walkthrough below assumes you already have a gateway running OpenBaud.

## Video demos

| Watch on YouTube | Demo |
| --- | --- |
| [<img src="https://i.ytimg.com/vi/VWOKTll29BY/hqdefault.jpg" width="240" alt="Watch the edge gateway and Codex demo">](https://youtu.be/VWOKTll29BY) | [Using an AI agent and Codex on an edge gateway](https://youtu.be/VWOKTll29BY)<br>4 min 27 sec |
| [<img src="https://i.ytimg.com/vi/VK8ETOROw8Y/hqdefault.jpg" width="240" alt="Watch the gateway plugin demo">](https://youtu.be/VK8ETOROw8Y) | [Gateway plugins with Codex, Modbus, PLCs, and MQTT](https://youtu.be/VK8ETOROw8Y)<br>1 min 41 sec |
| [<img src="https://i.ytimg.com/vi/RBms6LguyRY/hqdefault.jpg" width="240" alt="Watch the Linux command-line demo">](https://youtu.be/RBms6LguyRY) | [Deploying apps, analyzing data, and building interactive cards from the Linux command line](https://youtu.be/RBms6LguyRY)<br>2 min |

## From a temperature register to a trend chart

This example uses a Modbus TCP temperature instrument. Use the connection settings and register definition from your own instrument’s manual.

| Setting | Example |
| --- | --- |
| Connection | Instrument IP address, TCP port 502, unit ID 1 |
| Temperature register | Holding register at protocol address 0 (zero-based) |
| Data format | Signed 16-bit integer, 0.1 °C per count |

1. Open **Plugins**, choose **Create plugin**, and select **Modbus TCP**. Attach the register map, enter the instrument’s IP address, and describe what you want to read.

   > Read the temperature every 10 seconds. Use the attached register map to convert the raw value to °C. Let me check one reading first.

2. Check the unit ID, register address, and scale factor, then select **Test read once**. With the example settings, a raw value of 235 should appear as **23.5 °C**. Compare it with the instrument’s display before choosing **Save and run**.
3. Enable **Record history** for the device. After a few samples, open its history and select the temperature reading to see how it changes over time.
4. In the gateway’s apps view, choose **Create app** and select the temperature reading as a data source. Try this request:

   > Build a dashboard that shows the latest temperature and a chart for the past hour. Leave gaps wherever samples are missing.

   The dashboard can use a read-only credential to access live readings and recorded history.

## Supported protocols

| What you want to connect | Gateway protocol or role |
| --- | --- |
| Modbus instruments over serial or Ethernet | Modbus RTU, Modbus TCP, Modbus RTU over TCP |
| Mitsubishi or Siemens PLCs | MELSEC MC (3E frames over TCP), Siemens S7 (classic S7 over TCP) |
| Industrial devices or supervisory systems using OPC UA | OPC UA Client, OPC UA Server |
| Devices and platforms that publish or subscribe to MQTT messages | MQTT Client, MQTT Broker |
| Supervisory systems that read gateway data over Modbus | Modbus TCP Server, Modbus RTU Slave |

## License

This repository uses the [Apache License 2.0](./LICENSE).
