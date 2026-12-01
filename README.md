# OpenBaud

**简体中文** · [English](./README.en.md)

OpenBaud 是为边缘网关设计的物联网系统。把仪表的寄存器表交给智能体，告诉它要读哪个测量值，它会根据资料生成采集配置。你可以在网关上试读一个点位，核对数值和单位，再让它持续采集，用同一份数据做趋势图或看板。

网关负责与设备通信、保存历史读数和运行应用。智能体使用 DeepSeek 模型，由 Codex 执行配置和应用开发任务。

**公开仓库状态** 当前提供项目介绍、演示视频和许可证。网关源码和安装包尚未发布。下面的操作适用于已经部署 OpenBaud 的网关。

## 演示视频

| 点击封面到 B 站播放 | 演示内容 |
| --- | --- |
| [<img src="https://i0.hdslb.com/bfs/archive/c21a0235eb417425f8edeea2ec9b4f5c3b866b1f.jpg@480w_270h_1c.jpg" width="240" alt="播放：在边缘计算网关上使用智能体与 Codex">](https://www.bilibili.com/video/BV1gYWq6UEHv/) | [在边缘计算网关上使用智能体与 Codex](https://www.bilibili.com/video/BV1gYWq6UEHv/)<br>4 分 27 秒 |
| [<img src="https://i2.hdslb.com/bfs/archive/b2787c232ecfff16ab6c066d5f16b95c6a1f80b8.jpg@480w_270h_1c.jpg" width="240" alt="播放：Codex 与网关插件：Modbus、PLC 和 MQTT">](https://www.bilibili.com/video/BV1LDy6ziErJ/) | [Codex 与网关插件：Modbus、PLC 和 MQTT](https://www.bilibili.com/video/BV1LDy6ziErJ/)<br>1 分 42 秒 |
| [<img src="https://i2.hdslb.com/bfs/archive/417898037607611c29cdd6b3c7291694b5060cb8.jpg@480w_270h_1c.jpg" width="240" alt="播放：用 AI 编程智能体在 Linux 命令行部署应用、分析数据">](https://www.bilibili.com/video/BV1xE1MzwECW/) | [用 AI 编程智能体在 Linux 命令行部署应用、分析数据](https://www.bilibili.com/video/BV1xE1MzwECW/)<br>2 分钟 |

## 示例：从温度寄存器到趋势图

假设一台 Modbus TCP 温度仪表的手册给出了以下定义。实际操作时，请换成自己仪表的连接参数和寄存器定义。

| 参数 | 示例值 |
| --- | --- |
| 连接 | 仪表的 IP 地址，TCP 端口 502，站号 1 |
| 温度点位 | 保持寄存器，协议地址 0（从 0 开始计数） |
| 数值格式 | 16 位有符号整数，每个计数代表 0.1 °C |

1. 在网关的「插件」页选择「创建插件」，选中 Modbus TCP。附上寄存器表，填入实际 IP 地址，然后描述需求：

   > 每 10 秒读取一次这台仪表的温度。请按附件里的寄存器定义换算成 °C，先让我试读一次。

2. 核对生成的站号、寄存器地址和换算系数，点击「试读一次」。在这个例子中，如果仪表返回原始值 235，页面应显示 23.5 °C。与仪表读数核对后，选择「保存并运行」。
3. 在该设备上勾选「记录历史」。积累几次采样后，打开「设备历史」，选择温度点位，即可查看这段时间的变化。
4. 在「网关应用」中选择「创建应用」，引用这个温度点位，输入「做一个温度看板，显示最新值和最近一小时的曲线，缺测时留空」。生成的应用可通过只读凭据读取实时值和已记录的历史数据。

## 内置协议

| 你要连接什么 | 网关支持的协议或角色 |
| --- | --- |
| 串口或以太网上的 Modbus 仪表 | Modbus RTU、Modbus TCP、Modbus RTU over TCP |
| 三菱或西门子 PLC | MELSEC MC（3E TCP）、Siemens S7（经典 TCP） |
| 使用 OPC UA 的工业设备或上位机 | OPC UA Client、OPC UA Server |
| 发布或订阅 MQTT 消息的设备与平台 | MQTT Client、MQTT Broker |
| 需要通过 Modbus 读取网关数据的上位机 | Modbus TCP Server、Modbus RTU Slave |

## 许可证

本仓库采用 [Apache License 2.0](LICENSE)。
