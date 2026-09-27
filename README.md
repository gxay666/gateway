# 智能网关 · Smart Gateway

跑在 **香橙派 3B（Armbian / aarch64）** 上的 C 语言物联网网关：把只能串口通信的下游设备接入 MQTT，
实现「本地设备 ↔ 远程云端」的双向透传，并配套 **OTA 远程升级** 与 **进程守护**，可在无人值守的现场长期运行。

纯 C（C99 + POSIX），不使用任何应用框架 —— 线程池、双缓冲、串口分帧器、OTA 闭环、看门狗全部手写。
当前版本 **3.1.2**。

---

## 1. 解决什么问题

工业与嵌入式领域有大量设备只会通过 RS-232 / RS-485 串口吐数据，本身既没有联网能力，也不懂 MQTT 和 JSON。
本网关充当它们的「协议翻译 + 网络代理」：

```
下游设备 ──串口帧──▶  网 关  ──MQTT/JSON──▶  MQTT Broker  ──▶  远程客户端
（串口）  ◀──串口帧──        ◀──MQTT/JSON──
```

要真正落地，必须解决四件事：

| # | 问题 | 本项目的做法 |
|---|---|---|
| 1 | **分帧** —— 串口是字节流，没有包的边界 | 状态机式分帧器：半包缓存、粘包切开、错位重同步帧头 |
| 2 | **并发** —— 读串口 / 写串口 / 收 MQTT / 发 MQTT 四条路径节奏不同 | 线程池 + 读写分离的双缓冲，互不阻塞 |
| 3 | **无人值守** —— 现场没人能敲命令重启 | daemon 守护进程保活，连续异常退出则重启整机 |
| 4 | **远程升级** —— 设备装在现场，拿不到源码也 ssh 不进去 | OTA：版本比对 → 下载 → SHA1 校验 → 替换 → 重启，全自动 |

---

## 2. 系统架构

### 2.1 进程结构

同一个可执行文件 `/usr/bin/gateway` 用不同启动参数切换角色，由守护进程统一拉起：

```
gateway daemon ──fork/exec──┬── gateway app      主业务：串口 ↔ MQTT 双向透传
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
     115200 8N1                                          (mosquitto 1883)
```

上行与下行各有一条独立的缓冲区与线程池任务，串口读线程永不被网络 IO 阻塞 —— 这是弱网环境下不丢数据的关键。

### 2.3 模块划分

| 目录 | 文件 | 职责 |
|---|---|---|
| `app/` | `app_runner.c` | 主业务入口：初始化各模块、注册信号、主循环 |
| | `app_device.c` | 设备抽象：读线程、下行回调、线程池任务的装配，串口与 MQTT 在此对接 |
| | `app_uart.c` | **串口分帧器**：字节流 ↔ 定长头消息（`postRead` / `preWrite` 钩子） |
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

### 3.1 串口帧格式（下游设备侧）

```
┌────────┬────────┬──────────┬──────────┬─────────────┐
│ 帧头    │ 长度    │ 设备 id   │ 消息体    │             │
│ AA 55  │ 1 字节  │ 2 字节    │ n 字节    │             │
└────────┴────────┴──────────┴──────────┴─────────────┘
           长度字段 = 整帧长度 - 3
```

### 3.2 网关内部消息格式（定长头）

```
┌──────────┬────────┬─────────┬──────────┬──────────┐
│conn_type │id_len  │msg_len  │   id     │   msg    │
│  1 字节   │ 1 字节 │ 1 字节   │ id_len   │ msg_len  │
└──────────┴────────┴─────────┴──────────┴──────────┘
```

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

### 4.1 串口分帧：字节流 → 消息

串口没有"包"的概念，`read()` 返回的可能是半帧、多帧、或从一帧中间开始的错位数据。分帧器用一台小状态机解决：

- **半包**：不足一帧时把已读字节留在 1024 字节累积缓冲里，等下一批 `read()` 到达再拼；
- **粘包**：一次调用只返回一帧，由调用方反复调用把缓冲里的完整帧"榨干"（见 `app_device.c` 的 `while (len > 0)` 循环）；
- **错位**：扫描 `AA 55` 重新对齐帧头，丢弃帧头之前的垃圾字节，实现自愈。

⚠️ 一个必须注意的细节：读线程使用 `VMIN=1`（阻塞读），如果拿完一帧后不主动把残留缓冲里的帧榨干，
剩余的帧要等下一次 `read()` 才有机会处理 —— 而下游设备在等网关的回包，不会主动再发数据，双方就此死锁。
接口上体现为 `post_read(buffer, 0)` 这种"不喂新数据、只取残留帧"的调用。

### 4.2 换协议只改一个文件（钩子式解耦）

`app_device.c` 不认识"串口"，它只认 `Device` 结构体里的两个函数指针：

```c
int (*post_read)(char *data, int len);   // 读后处理：字节流 → 消息
int (*pre_write)(char *data, int len);   // 写前处理：消息 → 字节流
```

`app_uart_init()` 负责装配这两个钩子。项目早期接的是蓝牙私有协议（`app_bt.c`），
后来改为通用串口接入时，**只新增了 `app_uart.c` + `app_serial.c` 两个文件**，
`app_device.c` 与业务逻辑一行未改。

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

### 4.5 交叉编译，板子上不装工具链

香橙派 3B 编译 C 项目又慢又要装一堆 `-dev` 包，因此采用 PC 交叉编译：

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
```

### 5.2 编译

```bash
make gateway              # x86-64 本机版，PC 上跑通逻辑用
make cross-compile        # aarch64 版 → gateway-aarch64（部署到板子）
```

### 5.3 运行模式

```bash
./gateway app       # 主业务：串口 ↔ MQTT 双向透传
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
| MQTT 地址 | `app/app_mqtt.h` `ADDRESS` | `tcp://192.168.63.181:1883` |
| 日志文件 | `daemon/daemon_runner.h` `LOG_FILE` | `/root/gateway.log` |
| 固件中转路径 | `OTA/ota_http.h` `OTA_LOCAL_FILE_PATH` | `/root/gateway.update` |

> 注意：`daemon/daemon_sub_process.h` 的 `EXE_NAME`、`Init/S99gateway` 的 `EXE_PATH`
> 与 `OTA_PATH` 三处路径必须互相对应 —— OTA 替换的正是守护进程运行的那个文件。

---

## 6. 运行环境

| 项 | 值 |
|---|---|
| 硬件 | 香橙派 3B（瑞芯微 RK3566，四核 Cortex-A55，aarch64） |
| 系统 | Armbian（Debian 系，systemd） |
| 串口 | `/dev/ttyS3`，UART3（设备树 overlay `uart3-m0`，40pin 引脚 27/28），115200 8N1 |
| 云侧 | mosquitto MQTT Broker |
| 编译 | gcc（本机）/ aarch64-linux-gnu-gcc + 板子 sysroot（交叉） |

---

## 7. 已知限制与后续计划

工程上还没收尾的部分，如实记录：

- **OTA 失败熔断未实现**：固件替换失败会导致「下载 → 重启 → 替换失败 → 再下载」的循环，
  且循环中设备几乎不可用。计划引入落盘的失败计数（`/root/gateway.ota_state`），连续失败 3 次即停止自动升级、等待人工介入。
- **daemon 的失败计数不复位**：`fail_count` 是累计而非连续计数，长时间运行中偶发崩溃累计 11 次也会触发整机重启。
- **日志级别传递不到子进程**：daemon 用 `execve` 拉起子进程，进程映像被完全替换，父进程设置的日志级别随之失效。
  计划给子进程传一个 `quiet` 参数，由子进程自行配置。
- **单设备**：`Device` 目前是单个全局实例，接多路串口设备需要改造成数组/链表。
- **`app_bt.c` 为历史遗留**：蓝牙接入方案已被通用串口方案取代，文件保留作参考。

---

## 8. 目录结构

```
gateway/
├── main.c              # 入口：按 argv[1] 分发到 app / daemon / update / ota / version
├── makefile            # 构建：本机编译、交叉编译、单元测试目标
├── app/                # 主业务模块（设备、串口、缓冲、线程池、MQTT、消息编解码）
├── OTA/                # 在线升级（HTTP 下载 + 版本比对 + SHA1 校验）
├── daemon/             # 守护进程（子进程保活 + 熔断重启）
├── Init/S99gateway     # 开机自启脚本（OTA 替换 + 启动守护进程）
└── Thirdparty/         # 第三方库：log、cJSON
```

> 本仓库只收录网关主体代码。`makefile` 中的 `*_test` 目标依赖开发时使用的 `Test/` 目录，
> 该目录未包含在本仓库中，因此从本仓库克隆后这些测试目标不可直接运行；
> `make gateway` 与 `make cross-compile` 不受影响。
