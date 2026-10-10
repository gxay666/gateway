# 智能网关 · Smart Gateway

跑在 **香橙派 3B（Armbian / aarch64）** 上的 C 语言物联网网关：作为 **Modbus RTU 主站**主动轮询
RS-485 上的下游设备，把寄存器数据解码成带标签的文本发到 MQTT；另保留一套透传式私有协议的接入实现。
配套 **OTA 远程升级** 与 **进程守护**，可在无人值守的现场长期运行。

纯 C（C99 + POSIX），不使用任何应用框架 —— Modbus 协议栈、线程池、双缓冲、串口分帧器、OTA 闭环、
看门狗全部手写。当前版本 **3.1.2**。

---

## 1. 解决什么问题

工业与嵌入式领域有大量设备只会通过 RS-232 / RS-485 串口吐数据，本身既没有联网能力，也不懂 MQTT 和 JSON。
本网关充当它们的「协议翻译 + 网络代理」：

```
下游设备 ──串口帧──▶  网 关  ──MQTT/JSON──▶  MQTT Broker  ──▶  远程客户端
（串口）  ◀──串口帧──        ◀──MQTT/JSON──
```

要真正落地，必须解决五件事：

| # | 问题 | 本项目的做法 |
|---|---|---|
| 1 | **协议** —— 下游设备说 Modbus RTU，只有主站问了它才答 | Modbus RTU 主站：轮询表驱动、CRC16 校验、寄存器解码、阈值告警（边沿触发） |
| 2 | **分帧** —— 串口是字节流，没有包的边界 | 主站按**响应长度推导**；透传协议用状态机（半包缓存、粘包切开、错位重同步） |
| 3 | **并发** —— 读串口 / 写串口 / 收 MQTT / 发 MQTT 四条路径节奏不同 | 线程池 + 读写分离的双缓冲，互不阻塞 |
| 4 | **无人值守** —— 现场没人能敲命令重启 | daemon 守护进程保活，连续异常退出则重启整机 |
| 5 | **远程升级** —— 设备装在现场，拿不到源码也 ssh 不进去 | OTA：版本比对 → 下载 → SHA1 校验 → 替换 → 重启，全自动 |

---

## 2. 系统架构

### 2.1 进程结构

同一个可执行文件 `/usr/bin/gateway` 用不同启动参数切换角色，由守护进程统一拉起：

```
gateway daemon ──fork/exec──┬── gateway app      主业务：Modbus 轮询 ↔ MQTT
   （守护进程）              └── gateway update   OTA 常驻：每 24 小时检查一次更新
      │
      └─ 子进程异常退出 → 立即拉起；累计 11 次 → reboot 整机
```

### 2.2 数据流

```
                        网关进程（gateway app）
  ┌──────────────────────────────────────────────────────────────────────────┐
  │                                                                          │
  │  ┌─ 读线程 read_thread_func ────────────────────────────────┐            │
  │  │   read() ─▶ post_read（分帧）─▶ 上行缓冲区 up_buffer      │            │
  │  └──────────────────────────────────────────────┬───────────┘            │
  │                                                 ▼                        │
  │                                       线程池 send_task_func              │
  │                                       chars→JSON ─▶ MQTT 发布            │
  │                                                 │                        │
  │                              TOPIC_PUSH: gateway_to_remote               │
  │                                                 │                        │
  │  ┌──────────────────────────────────────────────┴───────────┐            │
  │  │   写任务 write_task_func ◀─ 下行缓冲区 down_buffer         │            │
  │  │   pre_write（组帧）─▶ write()（限流 ≥200ms）               │            │
  │  └──────────────────────────────────────────────▲───────────┘            │
  │                                                 │                        │
  │                                     receive_msg_callback                 │
  │                                     MQTT 收报 ─▶ JSON→chars              │
  └──────────────────────────────────────────────────────────────────────────┘
            ▲                                                    ▲
       /dev/ttyS3                                          MQTT Broker
     9600 8N1                                            (mosquitto 1883)
```

上行与下行各有一条独立的缓冲区与线程池任务，串口读线程永不被网络 IO 阻塞 —— 这是弱网环境下不丢数据的关键。

### 2.3 模块划分

| 目录 | 文件 | 职责 |
|---|---|---|
| `app/` | `app_runner.c` | 主业务入口：初始化各模块、注册信号、主循环 |
| | `app_device.c` | 设备抽象：读线程、下行回调、线程池任务的装配，串口与 MQTT 在此对接 |
| | `app_modbus.c` | **Modbus RTU 主站**：轮询调度、长度驱动分帧、CRC16 校验、寄存器解码、阈值告警 |
| | `app_uart.c` | 透传式私有协议分帧器（`AA 55` 帧头 + 长度）：**参考实现，不进主二进制** |
| | `app_serial.c` | termios 配置层：波特率、校验位、停止位、阻塞模式 |
| | `app_buffer.c` | 线程安全双缓冲（读锁 / 写锁分离） |
| | `app_pool.c` | 线程池 + 消息队列，把 IO 操作从读线程卸载到工作线程 |
| | `app_mqtt.c` | MQTT 连接、发布、订阅与收报回调分发 |
| | `app_message.c` | 消息编解码：定长头消息 ↔ JSON |
| | `app_common.c` | 时间戳、十六进制字符串互转等工具 |
| `OTA/` | `ota_http.c` | libcurl 封装：GET JSON、下载固件 |
| | `ota_version.c` | 版本比对、SHA1 校验、`sync()` + `reboot()` |
| `daemon/` | `daemon_runner.c` | 守护进程主流程：后台化、日志重定向、pid 文件、巡查循环 |
| | `daemon_sub_process.c` | 单个子进程的启动 / 巡检 / 终止（看门狗核心） |
| `Init/` | `S99gateway` | 开机自启脚本：先做 OTA 替换，再启动守护进程 |
| `Thirdparty/` | `log/`、`cJSON/` | 日志库、JSON 解析库（第三方，随源码内联） |

---

## 3. 通信协议

### 3.1 下游设备协议：Modbus RTU（主站）

网关是 **Modbus RTU 主站**，按轮询表主动发请求、收响应。一帧 ADU 的组成：

```
┌──────────┬──────────┬────────────┬────────────┐
│ 从站地址 │ 功能码   │ 数据       │ CRC16      │
│ 1 字节   │ 1 字节   │ N 字节     │ 2 字节     │
└──────────┴──────────┴────────────┴────────────┘
```

一次真实的轮询（读 1 号从站、起始地址 0、2 个寄存器）：

```
请求  01 03 00 00 00 02 C4 0B      ← 主站问
响应  01 03 04 01 09 02 5A AA 96   ← 从站答：0x0109=265 → 26.5℃，0x025A=602 → 60.2%
```

- **功能码**：只支持只读的 `0x03`（保持寄存器）/ `0x04`（输入寄存器）；
  下行写请求在 `pre_write` 里**显式拒绝并记日志**（只读 MVP）
- **分帧**：不按规范用 3.5 字符静默间隔，改为**按响应长度推导**（理由见 §4.1）
- **轮询表**：从站地址 / 功能码 / 起始寄存器 / 周期 / 字段（类型 · 倍率 · 单位 · 阈值），
  配置在 `app/app_modbus.c` 顶部的 `g_default_polls` —— **接真设备时必须按从站手册逐项核对**

> 另有一份透传式私有协议（`AA 55` 帧头 + 长度 + 设备 id + 消息体），见 `app/app_uart.c`：
> 已退居参考实现（不进主二进制），供设备层测试与换设备时参考。

### 3.2 网关内部消息格式（定长头）

```
┌──────────┬────────┬─────────┬──────────┬──────────┐
│conn_type │id_len  │msg_len  │   id     │   msg    │
│  1 字节   │ 1 字节 │ 1 字节   │ id_len   │ msg_len  │
└──────────┴────────┴─────────┴──────────┴──────────┘
```

`conn_type` 区分接入方式（1 = 透传私有协议，3 = Modbus）。Modbus 的 `id` 固定 2 字节：
`[从站地址, 轮询表下标]` —— 因为 Modbus 的**响应里没有寄存器地址**，
只有主站自己记得刚问的是哪条记录，云端才能把数据对上号。

### 3.3 MQTT 主题与 JSON

| 方向 | 主题 | 说明 |
|---|---|---|
| 上行 | `gateway_to_remote` | 网关发布，云端订阅 |
| 下行 | `remote_to_gateway` | 网关订阅，云端发布 |

QoS 1（至少一次）。消息体为 JSON，二进制内容以十六进制字符串承载：

```json
{ "conn_type": 1, "id": "5858", "msg": "61626364" }
```

---

## 4. 关键设计

### 4.1 分帧：两条路线

**① Modbus 主站 —— 长度驱动**

主站**知道自己发了什么请求**：FC03/04 的正常响应是 `5 + 2N` 字节（地址 + 功能码 + 字节数 + 2N 数据 + CRC），
异常响应固定 5 字节。长度能算出来，就不必靠时间猜边界。不用规范推荐的 **3.5 字符静默间隔**，理由三条：

- **分辨不了**：t3.5 在 115200 下只有 334µs，普通 Linux 进程的调度精度到不了；
  9600 下"勉强能分辨"反而更糟 —— 台面能跑、现场偶发失败。
- **不需要**：攒够 3 字节后改用响应**自己的字节数字段**，所以从站少回几个寄存器（截短）也能正确切帧。
- **能测**：静默间隔在 PTY 假从站上复现不了，长度推导可以 ——
  这一条让整套协议逻辑能在 PC 上无硬件跑 93 条断言。

静默只用在**响应超时**（300ms 量级），这个 PTY 和真串口表现一致。

**② 透传私有协议 —— 状态机**（`app/app_uart.c`，参考实现）

串口没有"包"的概念，`read()` 返回的可能是半帧、多帧、或从一帧中间开始的错位数据。用一台小状态机解决：

- **半包**：不足一帧时把已读字节留在 1024 字节累积缓冲里，等下一批 `read()` 到达再拼；
- **粘包**：一次调用只返回一帧，由调用方反复调用把缓冲里的完整帧"榨干"（见 `app_device.c` 的 `while (len > 0)` 循环）；
- **错位**：扫描 `AA 55` 重新对齐帧头，丢弃帧头之前的垃圾字节，实现自愈。

⚠️ 两种协议共用一个必须注意的细节：读线程使用 `VMIN=1`（阻塞读），拿完一帧后必须主动把残留缓冲
"榨干"，否则剩余的帧要等下一次 `read()` 才有机会处理 —— 而下游设备在等网关的响应，不会主动再发，
双方就此死锁。接口上体现为 `post_read(buffer, 0)` 这种"不喂新数据、只取残留帧"的调用。

### 4.2 换协议只改一个文件（钩子式解耦）

`app_device.c` 不认识"串口"，它只认 `Device` 结构体里的三个钩子：

```c
int  (*post_read)(char *data, int len);      // 读后处理：字节流 → 消息
int  (*pre_write)(char *data, int len);      // 写前处理：消息 → 字节流
void (*on_idle)(struct Device *device);      // 空闲 tick —— Modbus 状态机的时钟源
```

`app_uart_init()` / `app_modbus_init()` 负责装配这几个钩子。这个解耦有**两次可验证的迁移**：

1. 项目早期接的是蓝牙私有协议（`app_bt.c`），改成通用串口接入时
   **只新增了 `app_uart.c` + `app_serial.c` 两个文件**，`app_device.c` 与业务逻辑一行未改；
2. 后来从串口透传改成 Modbus 主站（`app_modbus.c`，含 `on_idle` 状态机钩子），
   `app_device.c` 与业务逻辑**同样一行未改** —— 协议实现自带轮询、超时、重试、解码与告警。

> 准确地说，"只改一个文件"指的是**设备层与业务层不用改**；切换协议本身要动
> `app_runner.c` 的一行（`app_uart_init` ↔ `app_modbus_init`）和 makefile 里的 `OBJS`。

### 4.3 OTA 升级闭环

```
① 拉取 fileinfo.json ──▶ ② 比对版本号（远程不高于本地则跳过）
                              │
                              ▼
③ 下载固件到 /root/gateway.update ──▶ ④ 本地 SHA1 与远端比对，不一致则删除并终止
                              │
                              ▼
⑤ sync() ──▶ ⑥ reboot() ──▶ ⑦ 开机时 S99gateway 完成替换 —— mv 新文件到 /usr/bin/gateway
```

两处关键设计：

- **程序无法替换正在运行的自己**（文件被占用），所以下载与替换必须分开：
  OTA 只负责下载到中转文件，真正的替换交给重启后的开机脚本。
- **必须先 `sync()` 再 `reboot()`**：`reboot(2)` 是直接调用内核的重启，不像 `systemctl reboot`
  那样会走完整的关机流程，**不同步文件系统**。少了这一步，新固件还留在 page cache 里没落盘，
  重启后就消失了 —— 症状是"下载成功、校验通过、重启后版本却没变"。

### 4.4 守护进程（看门狗）

每 2 秒巡检一次子进程，核心是一次非阻塞 `waitpid`：

```c
if (pid > 0 && waitpid(pid, &status, WNOHANG) == 0) return;   // 还活着
if (status != 0) { if (++fail_count > MAX_FAIL_COUNT) reboot(RB_AUTOBOOT); }
pid = fork(); /* 子进程里 execve("/usr/bin/gateway", {EXE_NAME, cmd_param}) */
```

- `WNOHANG` 不可省：阻塞等待会让看门狗自己卡死；同时它顺带完成了收尸，避免僵尸进程。
- 子进程用 `_exit()` 而非 `exit()`：`_exit` 不刷新 stdio 缓冲，否则会把父进程缓冲的数据重复写一份。
- 累计异常退出超过阈值就 `reboot` 整机 —— 嵌入式现场没有人能来按复位键，重启是最后的自愈手段。

### 4.5 编译策略：板上编译（快速验证）+ PC 交叉编译（日常）

两条路，分工不同：

- **首次上板 / 快速验证 —— 直接在板子上编**：`sudo apt install build-essential
  libpaho-mqtt-dev libcurl4-openssl-dev libssl-dev`，然后 `make gateway`。
  板子的 gcc 编出来天然是 aarch64，**不用搬 sysroot**；三千多行在四核 A55 上十几秒就编完。
- **日常开发 —— PC 交叉编译**：改代码不用等板子，见下。

```bash
make cross-compile        # PC 上用 aarch64-linux-gnu-gcc 产出 gateway-aarch64
```

`sysroot-aarch64/`（从板子 `rsync` 回来的 `/lib`、`/usr/include`、`/usr/lib`）保证头文件与
动态库版本和板子完全一致，避免"PC 上编得过、板子上跑不起来"。

---

## 5. 构建与运行

### 5.1 依赖

```bash
# PC（编译机）
sudo apt install gcc build-essential libpaho-mqtt-dev libcurl4-openssl-dev libssl-dev
sudo apt install gcc-aarch64-linux-gnu        # 交叉编译用

# 板子（运行时）
sudo apt install libpaho-mqtt3c libcurl4 libssl3

# 板子（如果要在板上直接编译，再加这三个 -dev 包）
sudo apt install build-essential libpaho-mqtt-dev libcurl4-openssl-dev libssl-dev
```

### 5.2 编译

```bash
make gateway              # 本机版（x86-64 自测 / 板子上原生编译）
make cross-compile        # aarch64 版 → gateway-aarch64（PC 交叉编译，部署到板子）
```

### 5.3 运行模式

```bash
./gateway app       # 主业务：Modbus 轮询 ↔ MQTT
./gateway daemon    # 守护进程：拉起 app 和 update，崩溃自动重启
./gateway update    # OTA 常驻模式：每 24 小时检查一次更新
./gateway ota       # OTA 单次模式：检查一次（有新版本则下载并重启）
./gateway version   # 打印当前版本号
```

### 5.4 部署到板子

```bash
# 方式一：直接替换（调试用，停机几秒）
sudo systemctl stop gateway
scp gateway-aarch64 root@<板子IP>:/usr/bin/gateway
sudo systemctl start gateway

# 方式二：复用 OTA 的替换路径（走一遍真实升级流程，需重启）
scp gateway-aarch64 root@<板子IP>:/root/gateway.update
ssh root@<板子IP> 'reboot'
```

### 5.5 开机自启

`Init/S99gateway` 是 SysV 风格脚本，在 systemd 系统上用 unit 包装：

```ini
# /etc/systemd/system/gateway.service
[Unit]
Description=Gateway (MQTT <-> Serial)
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/etc/init.d/S99gateway start
ExecStop=/etc/init.d/S99gateway stop

[Install]
WantedBy=multi-user.target
```

```bash
sudo cp Init/S99gateway /etc/init.d/ && sudo chmod +x /etc/init.d/S99gateway
sudo systemctl daemon-reload && sudo systemctl enable --now gateway
sudo systemctl status gateway       # 查看状态
journalctl -u gateway -f            # 跟踪日志
```

### 5.6 修改设备路径与网络地址

`/dev/ttyS3`、MQTT 服务器地址等都是**编译期宏**，改完需要重新编译（两者都用 `#ifndef` 包住，可用 `-D` 覆盖）：

| 配置项 | 位置 | 默认值 |
|---|---|---|
| 设备文件 | `app/app_runner.h` `DEVICE_FILE` | `/dev/ttyS3` |
| 串口参数 | `app/app_serial.c` `SERIAL_BAUD` / `SERIAL_PARITY` | 9600 8N1 |
| **Modbus 轮询表** | `app/app_modbus.c` `g_default_polls` | 1 号从站 / FC03 / 起始 0 / 2 个寄存器 / 1s |
| MQTT 地址 | `app/app_mqtt.h` `ADDRESS` | `tcp://192.168.63.181:1883` |
| 日志文件 | `daemon/daemon_runner.h` `LOG_FILE` | `/root/gateway.log` |
| 固件中转路径 | `OTA/ota_http.h` `OTA_LOCAL_FILE_PATH` | `/root/gateway.update` |

> ⚠️ 轮询表里**从站地址、寄存器地址、字段类型、倍率**四项必须和从站手册一致。
> 猜错了不会报错，只会报出**错误的数值** —— 这是接新设备最容易踩的坑。

> 注意：`daemon/daemon_sub_process.h` 的 `EXE_NAME`、`Init/S99gateway` 的 `EXE_PATH`
> 与 `OTA_PATH` 三处路径必须互相对应 —— OTA 替换的正是守护进程运行的那个文件。

---

## 6. 运行环境

| 项 | 值 |
|---|---|
| 硬件 | 香橙派 3B（瑞芯微 RK3566，四核 Cortex-A55，aarch64） |
| 系统 | Armbian（Debian 系，systemd） |
| 串口 | `/dev/ttyS3`，UART3（设备树 overlay `uart3-m0`，40pin 引脚 27/28），9600 8N1（RS485 自动收发模块的换向延时约束，见 `app_serial.c` 顶部注释） |
| 云侧 | mosquitto MQTT Broker |
| 编译 | 板上 gcc 原生编译 / aarch64-linux-gnu-gcc + 板子 sysroot（PC 交叉） |
| 下游设备 | Modbus RTU 从站（如 485 温湿度变送器），网关作主站轮询 |

---

## 7. 已知限制与后续计划

工程上还没收尾的部分，如实记录：

- **OTA 失败熔断未实现**：固件替换失败会导致「下载 → 重启 → 替换失败 → 再下载」的循环，
  且循环中设备几乎不可用。计划引入落盘的失败计数（`/root/gateway.ota_state`），连续失败 3 次即停止自动升级、等待人工介入。
- **daemon 的失败计数不复位**：`fail_count` 是累计而非连续计数，长时间运行中偶发崩溃累计 11 次也会触发整机重启。
- **日志级别传递不到子进程**：daemon 用 `execve` 拉起子进程，进程映像被完全替换，父进程设置的日志级别随之失效。
  计划给子进程传一个 `quiet` 参数，由子进程自行配置。
- **Modbus 只读**：只支持 `0x03` / `0x04` 读寄存器，写寄存器（`0x06` / `0x10`）在 `pre_write` 里显式拒绝。
  下行写是危险操作（写错地址可能改设备配置），按"只读 MVP"的范围暂不开放。
- **轮询表是占位表**：`g_default_polls` 对应一台常见的 485 温湿度变送器，
  **接真从站前必须按厂家手册核对**（地址、功能码、类型、倍率）。
- **单设备**：`Device` 目前是单个全局实例，接多路串口设备需要改造成数组/链表。
- **`app_bt.c` 与 `app_uart.c` 为历史 / 参考实现**：蓝牙接入方案已被通用串口取代；
  `AA 55` 透传分帧已退居参考实现（不进主二进制）。两者都保留作参考。

---

## 8. 目录结构

```
gateway/
├── main.c              # 入口：按 argv[1] 分发到 app / daemon / update / ota / version
├── makefile            # 构建：本机编译、交叉编译、单元测试目标
├── app/                # 主业务模块（Modbus 主站、设备抽象、串口、缓冲、线程池、MQTT、编解码）
├── OTA/                # 在线升级（HTTP 下载 + 版本比对 + SHA1 校验）
├── daemon/             # 守护进程（子进程保活 + 熔断重启）
├── Init/S99gateway     # 开机自启脚本（OTA 替换 + 启动守护进程）
└── Thirdparty/         # 第三方库：log、cJSON
```

> 本仓库只收录网关主体代码。`makefile` 中的 `*_test` 目标依赖开发时使用的 `Test/` 目录，
> 该目录未包含在本仓库中，因此从本仓库克隆后这些测试目标不可直接运行；
> `make gateway` 与 `make cross-compile` 不受影响。
