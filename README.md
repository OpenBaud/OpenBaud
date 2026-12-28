# OpenBaud

**简体中文** · [English](./README.en.md)

OpenBaud 是为边缘网关设计的物联网系统。把仪表的寄存器表交给智能体，告诉它要读哪个测量值，它会根据资料生成采集配置。你可以在网关上试读一个点位，核对数值和单位，再让它持续采集，用同一份数据做趋势图或看板。

网关负责与设备通信、保存历史读数和运行应用。智能体使用 DeepSeek 模型，由 Codex 执行配置和应用开发任务。

**当前版本**　[v0.3.11 发布页](https://github.com/OpenBaud/OpenBaud/releases/tag/v0.3.11) 提供 Linux ARM64 程序、SHA-256 校验文件和对应源码。

使用 `deepseek-flash` 时，网关会在启动 Codex 时为缺少同名定义的模型目录补上精简指令，减少新对话的输入量。插件开发和交互卡片技能保持可用。网关优先使用已有的同名模型定义和显式技能设置，保留磁盘上的 `config.toml` 和 `models.json`。使用独立 Codex 配置档或其他模型时，沿用原配置。

## 演示视频

| 点击封面到 B 站播放 | 演示内容 |
| --- | --- |
| [<img src="https://i0.hdslb.com/bfs/archive/c21a0235eb417425f8edeea2ec9b4f5c3b866b1f.jpg@480w_270h_1c.jpg" width="240" alt="播放：在边缘计算网关上使用智能体与 Codex">](https://www.bilibili.com/video/BV1gYWq6UEHv/) | [在边缘计算网关上使用智能体与 Codex](https://www.bilibili.com/video/BV1gYWq6UEHv/)<br>4 分 27 秒 |
| [<img src="https://i2.hdslb.com/bfs/archive/b2787c232ecfff16ab6c066d5f16b95c6a1f80b8.jpg@480w_270h_1c.jpg" width="240" alt="播放：Codex 与网关插件：Modbus、PLC 和 MQTT">](https://www.bilibili.com/video/BV1LDy6ziErJ/) | [Codex 与网关插件：Modbus、PLC 和 MQTT](https://www.bilibili.com/video/BV1LDy6ziErJ/)<br>1 分 42 秒 |
| [<img src="https://i2.hdslb.com/bfs/archive/417898037607611c29cdd6b3c7291694b5060cb8.jpg@480w_270h_1c.jpg" width="240" alt="播放：用 AI 编程智能体在 Linux 命令行部署应用、分析数据">](https://www.bilibili.com/video/BV1xE1MzwECW/) | [用 AI 编程智能体在 Linux 命令行部署应用、分析数据](https://www.bilibili.com/video/BV1xE1MzwECW/)<br>2 分钟 |

## 下载和运行

### 新网关首次安装

适用于使用 systemd 的 AArch64 Linux 网关。处理器需要 ARMv8 Crypto Extensions，系统需要 glibc 2.29 或更高版本、`libcrypto.so.1.1`、`libcurl.so.4`、`libsystemd.so.0`、`libz.so.1`、Bash、Python 3 和 `flock`。安装前确认 TCP 8080 端口空闲。使用其他库版本的系统可以从源码构建。

1. 从 [v0.3.11 发布页](https://github.com/OpenBaud/OpenBaud/releases/tag/v0.3.11) 下载 ARM64 程序包和 `SHA256SUMS`，放到网关同一目录。在此目录执行：

   ```sh
   sha256sum -c SHA256SUMS &&
   tar -xzf openbaud-0.3.11-linux-arm64.tar.gz &&
   cd openbaud-0.3.11-linux-arm64 &&
   sudo ./install.sh
   ```

2. 安装器随机生成控制台口令，安装插件 SDK、Gateway Plugin Builder 和在线升级器，并启动开机自启的 `gw-agent.service`。用 `sudo cat /etc/gw-agent/auth.env` 查看 `GW_TOKEN=` 后面的值，在可信局域网打开 `http://<网关IP>:8080` 并用此值登录。通用服务默认沿用设备原有的联网和硬件管理方式。

   如需自选初始口令，在第 1 步用 `sudo ./install.sh --token-stdin` 替代 `sudo ./install.sh`。按提示输入 8–95 个不含空格的 ASCII 可见字符，登录时输入原口令。重复运行安装器会保留已有口令。

3. 需要 AI 对话时，在设置的「概览」找到「Codex 程序」，点击「安装 Codex」→「检查版本」→ 安装所选版本。网关需要能访问 GitHub。在「模型服务」填写模型和自己的 API Key，保存后验证连接。配置完成前也可使用本地控制台。

   如需在网关上编译自定义 C 插件，安装 Codex 后，在首次安装的解压目录运行 `sudo python3 ./finalize-install.py`。脚本可为 Ubuntu 20.04 ARM64 补装 Clang 和 WebAssembly 链接器，启用 Gateway Plugin Builder，编译并测试 SDK 示例，再检查在线更新。其他系统请先安装编译依赖。新装 M150UB 可加 `--m150ub` 初始化并验证现场互联，默认保持停用。

4. 为业务系统创建独立的只读 API 密钥，详见[从另一台服务器读取网关数据](#从另一台服务器读取网关数据)。

已有网关请使用下方升级流程。初次安装如中断，可从同一个解压目录重新运行 `sudo ./install.sh`。检查服务状态和启动日志可用 `systemctl status gw-agent.service` 和 `journalctl -u gw-agent.service -b`。仅临时试用时，也可在解压目录设置环境变量 `GW_TOKEN`，前台运行 `./gw-agent --port 8080`。运行账号需要能写入状态目录，默认为 `/usr/local/gw-agent`。

**从源码构建**　在 Linux 上准备 C11 编译器、GNU Make、CMake 3.16+、OpenSSL 和 zlib 开发文件，以及 curl 和 systemd 运行库。在本仓库根目录执行 `make -j2` 即可生成 `gw-agent`。

### 一键升级网关

已启用一键升级的 v0.3.1 至 v0.3.10 网关，可以直接在「设备维护」中检查并安装 v0.3.11。

已通过 `gw-agent.service` 运行 v0.3.0 的网关，先校验并解压 v0.3.11 程序包，在解压目录运行一次：

```sh
sudo ./enable-updates.sh
```

脚本使用系统服务的访问口令检查本机状态，从此版本的 GitHub Release 下载并验证程序，安装 v0.3.11。默认端口为 8080，其他端口可作为参数传入，例如 `sudo ./enable-updates.sh 8090`。需要 Python 3、systemd、`/etc/gw-agent/auth.env` 和由服务运行的 `/usr/local/gw-agent/gw-agent`。以终端方式启动的网关需先配置为此服务。

以后在 **设置 → 设备维护 → OpenBaud 在线升级** 点击 **检查网关更新**。发现新版本时可先查看版本说明，再点击 **确认升级网关**。下载时采集继续运行，切换程序时服务会短暂重启。网关核对程序包 SHA-256、架构和版本，重启后验证控制台以及升级前运行的采集实例。验证失败时自动恢复旧程序。升级事务中途断电时，下次启动会先恢复未确认的程序切换。在线升级更新网关主程序和内嵌 Web 界面。重启时，网关会自动同步已安装的 Gateway Plugin Builder 操作说明。SDK、已安装的插件及设备配置保存在原处。

## 示例：从温度寄存器到趋势图

假设一台 Modbus TCP 温度仪表的手册给出了以下定义。实际操作时，请换成自己仪表的连接参数和寄存器定义。

| 参数 | 示例值 |
| --- | --- |
| 连接 | 仪表的 IP 地址，TCP 端口 502，站号 1 |
| 温度点位 | 保持寄存器，协议地址 0（从 0 开始计数） |
| 数值格式 | 16 位有符号整数，每个计数代表 0.1 °C |

1. 在网关的「插件」页选择「添加插件」，选中 Modbus TCP。附上寄存器表，填入实际 IP 地址，然后描述需求：

   > 每 10 秒读取一次这台仪表的温度。请按附件里的寄存器定义换算成 °C，先让我试读一次。

2. 插件创建后会自动安装。在插件详情中选择「添加设备」，填写连接参数并点击「试读一次」。要调整插件的点位定义，选择「添加到对话」。在这个例子中，如果仪表返回原始值 235，页面应显示 23.5 °C。与仪表读数核对后，勾选「保存后启动」并点击「保存配置」。
3. 在该设备上勾选「记录历史」。积累几次采样后，打开「设备历史」，选择温度点位，即可查看这段时间的变化。
4. 在「网关应用」中选择「创建应用」，引用这个温度点位，输入「做一个温度看板，显示最新值和最近一小时的曲线，缺测时留空」。生成的应用可通过只读凭据读取实时值和已记录的历史数据。

## 从另一台服务器读取网关数据

从公开版 `v0.3.3` 起，网关支持为外部业务系统签发只读密钥。报表、看板或其他业务软件可以通过 HTTP 读取设备、点位、实时值和历史数据，无需在网关安装应用。

1. 管理员在 **设置 → 设备维护 → 第三方 API 凭据** 填写系统名称，点击 **创建只读密钥**。密钥仅显示一次，每个系统可以单独撤销。
2. 在业务软件的服务端配置网关地址（默认 `http://<网关IP>:8080`），每次请求通过 `X-GW-Token` 请求头传入该系统的密钥。
3. 在网关打开 `/api-docs.html` 查看接口参数、JSON 响应和业务代码示例。**获取点位历史数据** 对应 `POST /api/history/query`，用点位的历史序列 ID 和起止时间（Unix 毫秒）查询。

## 硬件接口点检

打开 **设置 → 硬件接口** 或点击 **刷新状态** 只读取本机状态，不发送串口报文。M150UB 还显示 DI 输入和 DO 回读电平，不切换输出。无需创建插件或设备。

点检 DO 前请隔离外接负载，确认没有其他程序控制该输出。点击 **DO1** 或 **DO2** 行的 **点检**，核对原电平和目标电平后确认。网关将这一路电平翻转 2 秒，再恢复并回读原电平。关闭页面不会中断恢复。页面显示的是 GPIO 回读结果，端子实际输出仍需在现场确认。若提示无法确认恢复，请立即检查现场输出。

出厂点检由网关服务的点检线程完成。恢复未确认时，页面保留该路提示，读回原电平后自动解除。点检和恢复未确认期间，本机 I/O 插件跳过该路数值和历史记录，其他点位继续采集。服务正常停止会等待点检结束。若服务被强制终止，请现场核对输出。服务启动时只读取当前电平，不保存或重放上次点检。

刷新状态和点检都会检查串口是否已被进程打开。若无法确认占用，网关不会发送报文。请检查进程访问权限并刷新状态。逐口点检时，将空闲串口单独接到临时 Modbus RTU 从站。将从站设为 **9600、8N1、站号 1**，开放一个起始地址为 **0** 的保持寄存器。点击对应 COM 行的 **点检** 并确认。网关取得串口独占权并复核占用后，清除接收缓冲区中的旧数据。接下来 20 毫秒内若有新数据到达，本次不发送。线路空闲时只发一次功能码 03 的读请求，须在 1 秒内读完应答。驱动分批交付同一帧时，允许相邻两批读取间隔最多 10 毫秒。站号、功能码、长度和 CRC 均匹配时，页面显示寄存器值。超时或仅收到本机回显后，该串口需等待 1 秒才能手动重试，以降低迟到应答被误认的风险。网关不会自动重发，其他空闲串口仍可点检。点检结束时网关恢复串口参数并关闭端口，此时可撤下测试从站。串口使用中时请勿接入测试从站。

## 管理会话卡片

在 **设置 → 设备维护 → 会话卡片** 查看已用数量，勾选不再需要的卡片，点击 **删除所选卡片** 并确认。删除会一并清除卡片里的趋势、填写内容和操作记录，保留原会话、设备和设备历史数据。正在编辑或执行操作的卡片暂时无法勾选。

连续 5 分钟没有访问卡片且没有待完成的操作时，网关会在保存更改后释放内存缓存。再次打开会话即可重新加载卡片。释放缓存不会删除卡片，也不会腾出卡片名额。

## 内置协议

| 你要连接什么 | 网关支持的协议或角色 |
| --- | --- |
| RS-485 多功能电能表 | [DL/T 645-2007](sdk/DLT645-2007.md)（纯 C，只读主站） |
| 串口或以太网上的 Modbus 仪表 | Modbus RTU、Modbus TCP、Modbus RTU over TCP |
| 三菱或西门子 PLC | MELSEC MC（3E TCP）、Siemens S7（经典 TCP） |
| 使用 OPC UA 的工业设备或上位机 | OPC UA Client、OPC UA Server |
| 发布或订阅 MQTT 消息的设备与平台 | MQTT Client、MQTT Broker |
| [通过 JSON 接口上报和轮询云平台数据](sdk/HTTP-CLIENT.md) | HTTP/HTTPS Client |
| 需要通过 Modbus 读取网关数据的上位机 | Modbus TCP Server、Modbus RTU Slave |

## 许可证

本仓库采用 [Apache License 2.0](LICENSE)。
