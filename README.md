# 智能网关 · Smart Gateway

**运行在香橙派 3B 上的边缘 AI 网关，将 Modbus RTU 设备数据与 USB 摄像头画面在板端融合，再通过 MQTT 上报判定结果。**

| 模块 | 能力 |
| --- | --- |
| 设备接入 | Modbus RTU 主站、串口分帧与寄存器解码 |
| 端侧视觉 | RK3566 NPU 上的 RKNN / YOLOv5s INT8 推理 |
| 本地判定 | 关联设备状态与视觉检测结果，通过 MQTT 上报告警 |
| 部署与维护 | systemd 部署、进程守护、规则下发、模型和固件 OTA |

### 项目概览

跑在 **香橙派 3B（RK3566 / Armbian / aarch64）** 上的**边缘 AI 网关**：同一台设备既接串口上的
Modbus 从站（物理层按 RS-485 设计），也接 USB 摄像头，**在本地把两路数据关联起来判断**，
上行只送结论 —— 原始帧 27 MB/s，云端每秒只收到几十字节。

它作为 **Modbus RTU 主站**主动轮询下游设备（另保留一套透传式私有协议的接入实现作参考），
同时用**板载 NPU** 跑视觉推理（RKNN / YOLOv5s INT8 量化，端到端 18 fps）；判定规则与推理模型
都能**从云端远程下发**：校验 → 落盘 → 原子生效 → 应用回执，不用跑现场。
配套 OTA 远程升级与进程守护，可在无人值守的现场长期运行。

主程序纯 C（C99 + POSIX），视觉进程用 C++（`-fno-exceptions -fno-rtti`），不使用任何应用框架 —— Modbus 协议栈、线程池、双缓冲、串口分帧器、
OTA 闭环、看门狗、规则与模型的控制面全部手写。当前版本 **3.1.3**。

---

## 1. 解决什么问题

工业与嵌入式领域有大量设备只会通过 RS-232 / RS-485 串口吐数据，本身既没有联网能力，也不懂 MQTT 和 JSON。
本网关充当它们的「协议翻译 + 网络代理」：

```
下游设备 ──串口帧──▶  网 关  ──MQTT/JSON──▶  MQTT Broker  ──▶  远程客户端
（串口）  ◀──串口帧──        ◀──MQTT/JSON──
```

要真正落地，必须解决八件事：

| # | 问题 | 本项目的做法 |
|---|---|---|
| 1 | **协议** —— 下游设备说 Modbus RTU，只有主站问了它才答 | Modbus RTU 主站：轮询表驱动、CRC16 校验、寄存器解码、阈值告警（边沿触发） |
| 2 | **分帧** —— 串口是字节流，没有包的边界 | 主站按**响应长度推导**；透传协议用状态机（半包缓存、粘包切开、错位重同步） |
| 3 | **并发** —— 读串口 / 写串口 / 收 MQTT / 发 MQTT 四条路径节奏不同 | 线程池 + 读写分离的双缓冲，互不阻塞 |
| 4 | **无人值守** —— 现场没人能敲命令重启 | daemon 守护进程保活，异常退出累计 11 次则重启整机（视觉进程除外，见 §2.1） |
| 5 | **远程升级** —— 设备装在现场，拿不到源码也 ssh 不进去 | OTA：版本比对 → 下载 gateway + gateway-ai → SHA1 校验 → 清单换装 → 重启，全自动 |
| 6 | **判断** —— 把原始数据全上云，带宽和响应都不可接受 | 板端 NPU 跑视觉推理，**与串口数据在本地关联判断**，只把结论上云（图像一帧都不出板子） |
| 7 | **可编程** —— 现场规则会变（季节、工位、调试期 vs 上线后），改一次就跑一趟现场 | **云端远程下发判定规则**：校验 → 落盘 → 原子换表 → 应用回执，不用重刷固件（见 §4.7） |
| 8 | **换眼睛** —— 工况变了（新工位、新类别、模型迭代），推理模型也得跟着换 | **推理模型可远程下发**：sha256 校验 → 候选落盘 → **能加载才提交** → 应用回执；旧模型从不搬家，回滚只是把指针写回去（见 §4.8） |

> 第 6 条是这条支线的立足点：**只接摄像头是 AI 摄像机，只接串口是 DTU，
> 两路都在本地关联判断才是边缘 AI 网关**。判据是"融合"不是"推理"——
> 同一个 95°C，画面里有人是"有人作业（提示级）"，没人就是"散热故障（严重告警）"，
> **只看温度分不出这两者**。

---

## 2. 系统架构

### 2.1 进程与线程全景

主业务是个多角色可执行文件 `/usr/bin/gateway`（`argv[1]` 决定扮演
daemon / app / update / ota / version）；**视觉推理是独立的可执行文件
`/usr/bin/gateway-ai`**（理由见本节末）。

整机 **4 个进程、自己创建 12 条线程**（`app` 独占 9 条，另加 libpaho 的收包线程）。
下面这张图**一直展开到线程**——每一行就是一条线程：

```
systemd ─▶ gateway.service ─▶ /usr/bin/gateway daemon --foreground
                                                          │
══ ① gateway daemon ────────────────────────────────────┴──────────────────────────
   main ─ 每 2 秒巡检一轮
          waitpid(WNOHANG)：活着跳过 / 挂了立刻 fork+execve 拉起
          累计失败 11 次 → reboot()     ※ 只对 ② ③ 生效；④ 起不来不计入失败次数
    │
    └─ fork+execve ─┬─ ② gateway app ──────── 线程 9（+ libpaho 收包线程 1）───────
                    │   ├─ main            各模块 init 完 sleep(1)，只收 SIGTERM / SIGINT
                    │   ├─ 读线程          poll(10ms)→read→分帧→up_buffer
                    │   │                  poll 超时 → on_idle → Modbus 主站状态机
                    │   ├─ 线程池 ×5        mq_receive → send_task_func / write_task_func
                    │   ├─ MQTT 重连线程    退避 connect + subscribe ×3，断线自愈
                    │   ├─ 判定线程         200ms tick：融合判定 + 换规则表 + 模型回执
                    │   └─ paho 收包线程    收下行 → 有界邮箱（锁内只 memcpy）
                    │
                    ├─ ③ gateway update ─── 线程 1 ────────────────────────────────
                    │   main              每 2 秒认领模型任务 + 每 24 小时查固件 OTA
                    │                     只读 pending.json、只写 candidate，**永不写 active**
                    │
                    └─ ④ gateway-ai ─────── 线程 1 ────────────────────────────────
                        main              V4L2 取帧 → NPU 推理 → 4 帧去抖 → 发结论
                                          模型加载失败只退避重试，**永不退出**
════════════════════════════════════════════════════════════════════════════════════
gateway-sim-slave.service ── 模拟 Modbus 从站（PTY），**不归守护进程管**
   由 systemd 直接拉起（Before=gateway.service），必须先于网关就绪 ——
   否则 device 打不开，app 起不来会计入熔断，把板子送进重启循环
```

> 板端由原生 systemd 单元 `gateway.service` 以前台模式跑这个守护进程
> （`Type=simple` + `--foreground`，`Restart=always`）。`gateway daemon`
> 不带 `--foreground` 的模式保留为手动调试/非 systemd 环境使用。

**这 12 条线程之间的边**（谁把数据交给谁、以及靠什么保证）——左边是入口，右边是出口：

```
  /dev/ttyS3 ──read──▶ 读线程 ──up_buffer──▶ ┌───────────────────┐
                         │                   │                   │──▶ MQTT 上行 ──▶ broker
                         │ 采集快照           │     线程池 ×5      │
                         │（g_snap_mtx）      │ （唯一的上行出口）  │──▶ 串口下行 ──▶ /dev/ttyS3
                         ▼                   │                   │
                      判定线程 ──up_buffer──▶ │                   │
                         ▲                   └─────────▲─────────┘
                         │                             │ down_buffer
                         │ 有界邮箱                     │
                    paho 收包线程 ────────────────────┘
                         ▲
                         │ MQTT 下行 remote_to_gateway、/rules、/model

    ④ gateway-ai ──AF_UNIX SOCK_SEQPACKET──▶ 判定线程
                   /run/gateway-vision.sock
```

三条边值得单独点出来，它们回答了"为什么这样切线程"：

- **判定线程的全部上行（conn 4/5/6/7）也是拐回「线程池 ×5」出去的** ——
  经 `app_device_sendUpFrame` → `up_buffer` → 线程池 → 同一个 MQTT 连接。
  所以视觉、融合、两种回执和 Modbus 数据**走的是同一条上行链路**，
  不存在"给 AI 单开一条 TCP"的第二套重连/退避逻辑。
- **判定线程读两个数据源**（`g_snap_mtx` 保护的采集快照 + ④ 的视觉状态）在
  **同一段代码里**完成 —— "视觉说有人 + 温度越高"这个关联判断不会被两个线程各判一半而撕裂。
- **读线程和 worker 之间只有两条边**：`up_buffer` 交数据、`Device.bus_lock` 抢总线。
  Modbus 主站状态机住在读线程的 `on_idle` 里，所以它整个模块零锁。

**② gateway app 的 9 条线程** —— 每一条都能回答"谁阻塞在哪、被谁唤醒"：

| 线程 | 创建于 | 干什么 | 阻塞在 | 被谁唤醒 |
|---|---|---|---|---|
| main | [main.c](main.c) → `app_runner_run` | 各模块 init 完就空转，只负责收终止信号 | `sleep(1)` | SIGTERM / SIGINT |
| 读线程 | [app_device.c:560](app/app_device.c#L560) | `poll`→`read`→`post_read` 分帧→`up_buffer`；**poll 超时时回调 `on_idle`，Modbus 主站状态机就住在里面** | `poll(fd, 10ms)` | 串口有数据 / tick 超时 |
| 线程池 ×5 | [app_pool.c:110](app/app_pool.c#L110) | `mq_receive` 取任务执行：`send_task_func`（上行→MQTT）/ `write_task_func`（下行→串口） | `mq_receive` | `/app_pool_mq` 有新任务 |
| MQTT 重连线程 | [app_mqtt.c:436](app/app_mqtt.c#L436) | 退避 `connect` + 订阅 3 个下行主题，断线自愈 | 退避 `sleep` | 退避到期 / `mqtt_stop` |
| 判定线程 | [app_vision.c:631](app/app_vision.c#L631) | 收视觉结论 → 换规则表 → 处理模型命令 → 融合判定 → 上行 conn_type 4/5/6/7 | `poll(200ms)` | 视觉结论到达 / 200ms tick |
| paho 接收线程 | libpaho 内部 | 收 MQTT 包 → 回调里**只 memcpy 进邮箱**，决定留给判定线程做 | `select` | broker 有包 |

③ 和 ④ 之所以都是单线程，和 ② 里"判定线程一个 tick 干完所有决定"是同一条纪律：
**每多开一条线程，就多一处需要论证"谁拥有这份状态"**。

**跨进程的通道只有三条**（完整时序见 §4.7 / §4.8）：

| 通道 | 形式 | 谁 → 谁 | 内容 |
|---|---|---|---|
| `/run/gateway-vision.sock` | `AF_UNIX` `SOCK_SEQPACKET`（② 监听、④ 连接） | ④ → ② 判定线程 | `V1\|HELLO`（模型名+哈希）、`V1\|STATE`（类别/取流状态），单向、只传结论 |
| `/root/models/*` | 文件 + `flock` + 原子写 | ② 写 `pending.json` → ③ 下载写 `candidate` → ④ 验证后写 `active` → ② 读结果回执 | 模型 OTA 的命令 / 候选 / 结果，**唯一能改 `active` 的是 ④** |
| MQTT 1883 | TCP | ② ↔ broker ↔ 云端 | 上行 `gateway_to_remote`；下行 `remote_to_gateway`、`/rules`、`/model` |

**线程之间靠这几把锁隔开**（每一把都对应一处"两个线程真的会同时碰"的地方）：

| 锁 | 保护什么 | 谁持有 |
|---|---|---|
| `Device.bus_lock` | 半双工总线：限流 + `write` + `tcdrain` **整段** | 读线程（Modbus 请求）、worker（下行帧） |
| `g_snap_mtx` | Modbus 采集快照 | 读线程写 / 判定线程读 |
| `mqtt_mtx` | paho client（**它的同步 API 非线程安全**） | 重连线程、worker、判定线程 |
| `g_handlers_mtx` | 主题 → 回调映射 | 启动时注册 / paho 线程查表 |
| `app_buffer` 读写锁 | `up_buffer` / `down_buffer` | 生产者 / 消费者 |
| 日志锁 | 一行日志不被拦腰截断 | 全部线程 |

⇒ 合起来是一条贯穿全项目的纪律：**能靠"只有一个执行者"解决的，就不用锁。**
Modbus 模块整个零锁（`post_read` 和 `on_idle` 都在读线程上跑）、规则换表与融合判定
零锁（都在判定线程上跑）——原子性来自"只有一个执行者"，而不是加锁。

**为什么 AI 必须独立成可执行文件**：`librknnrt.so` 缺失时不能影响 `app` ——
如果做成同一个二进制加个 argv 分支，`-lrknnrt` 就是**链在一起**的，
只隔离了崩溃、没隔离动态依赖。独立文件之后，NPU runtime 出问题最多是视觉没了。
守护进程侧配套：**可选组件起不来不计入失败次数**，否则一个没装的模型能把板子拖进重启循环。

---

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

**视觉与融合路径**（与上面那条并行，两者只在"判定"这一步汇合）：

```
   gateway-ai（独立进程）                        gateway app（数据的拥有者）
  ┌─────────────────────────┐                ┌──────────────────────────────────┐
  │ V4L2 取帧（MJPG 640×480）│                │ 判定线程（200ms 一次 tick）        │
  │   ↓ libjpeg 解码         │  /run/         │   ① 读 Modbus 采集快照（锁保护）   │
  │   ↓ letterbox 补边       │  gateway-     │   ② 读视觉状态 + 新鲜度            │
  │   ↓ RKNN 推理（NPU）     │  vision.sock  │   ③ 3×3 规则表判定                │
  │   ↓ 4 帧去抖 → 边沿结论   │ ──边沿/心跳──▶ │   ④ 按需上行 conn_type 4 / 5       │
  └─────────────────────────┘  Unix socket   └──────────────────────────────────┘
        18 fps，全在板子上（27 MB/s 的原始帧一帧都不出板子）      几 十 字节/秒 上云
```

三条设计约束（都在注释里写了理由）：**判定只有一个执行者**（同一个线程读两个数据源，
不存在"两个线程各自判定"导致的边沿撕裂）；**消息通道用 `SOCK_SEQPACKET`**（保留消息
边界 + 对端死亡有 EOF 通知）；**上游误检不设防、但规则只认人员类别** ——
花瓶、雨伞、自行车这些误检不会让系统报"有人在作业"。

**控制面之一：改判定规则**（云端改判据，不碰串口 —— 详见 §4.7）：

```
   云端 publish remote_to_gateway/rules
        │
        ▼
   paho 接收线程 ──▶ 有界邮箱（锁内只 memcpy）   ← 回调里不做重活
        │
        ▼  判定线程每个 tick 取走（与上面那条共用同一个执行者）
   解析 → 校验 → 版本门 → 落盘 /root/gateway-rules.json → 换表 → 回执 conn_type 6
        └ 先落盘再换表：ok=1 的含义是「已生效且已落盘」
```

**控制面之二：换推理模型**（详见 §4.8）。这一条**跨三个进程**：

```
   云端 publish remote_to_gateway/model（命令里只有 url + sha256 + 80 个标签）
        │
        ▼
   app：解析 → 版本门 → 写候选任务 → 回执 queued（conn_type 7）
        │
        ▼
   update：认领任务（2 秒轮询）→ HTTP 下载 → 边下边算 sha256 → 写候选槽 + 结果文件
        │  └ 下载失败**只记日志**：绝不让 update 非零退出，否则会计入守护进程熔断
        ▼
   gateway-ai：读候选 → rknn_init 真验一遍 → **能加载才改 active 指针** + 结果文件
        │  └ 模型的唯一提交者（只有它链了 librknnrt，才验得了模型）
        ▼
   app：读结果文件 → 回执 downloaded / applied（conn_type 7）
        └ 归因：之后每条结论里的 m= 就是生效模型的哈希（文件名会重，内容哈希不会）
```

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
| | `app_mqtt.c` | MQTT 连接、发布、订阅与收报回调分发（**连接自愈**：后台重连 + 退避 + 重订阅） |
| | `app_vision.c` | 视觉结论接入：Unix socket 服务端 + **唯一的判定线程**（融合判断跑在这里）|
| | `app_fusion.c` | 融合规则表、上报策略（边沿 + 低频心跳 + 失败重试）、上行文本格式（**零依赖纯逻辑，可脱机单测**）|
| | `app_rules.c` | 规则下发的控制面：解析 / 校验 / 版本门 / 落盘 / 回执（**换表只有一个执行者**，见 §4.7）|
| | `app_model.c` | 模型 OTA 的控制面入口：解析模型命令 / 版本门 / 写候选任务 / 归因回执（见 §4.8）|
| | `app_message.c` | 消息编解码：定长头消息 ↔ JSON；上行组帧 |
| | `app_common.c` | 时间戳、十六进制字符串互转等工具 |
| `ai/` | `ai_main.cpp` | 视觉进程入口：取帧循环、去抖、心跳（**独立可执行文件**）|
| | `ai_capture.cpp` | V4L2 取帧 + libjpeg 解码 + letterbox（内部 C++ RAII 管 fd/mmap/解压对象，对外 `extern "C"`）|
| | `ai_engine.cpp` | RKNN 封装：加载 `.rknn`、推理、后处理、**模型内容哈希**（云端归因用）|
| | `ai_link.cpp` | 结论通道客户端：`SOCK_SEQPACKET` + 非阻塞发送 + `MSG_NOSIGNAL` + 退避重连 |
| `OTA/` | `ota_http.c` | libcurl 封装：GET JSON、下载固件（gateway / gateway-ai） |
| | `ota_version.c` | 版本比对、SHA1 校验、`sync()` + `reboot()` |
| | `model_ota.c` | 模型下载侧：认领任务、libcurl 下载、边下边算 sha256、写候选槽（**从不提交**，见 §4.8）|
| | `model_store.c` | 模型槽与提交状态机：`active` 指针、元数据、**proven 缓刑**、回滚（**提交只有 `gateway-ai` 能调**）|
| `daemon/` | `daemon_runner.c` | 守护进程主流程：后台化 / 前台模式、日志重定向、pid 文件、巡查循环 |
| | `daemon_sub_process.c` | 单个子进程的启动 / 巡检 / 终止（看门狗核心） |
| `Init/` | `gateway.service` | 原生 systemd 单元：前台守护进程 + 重启策略 |
| | `gateway-fw-swap.service` / `.sh` | 开机换装：按清单把 gateway / gateway-ai 换到 `/usr/bin` |
| | `deploy.sh` | **通用部署**：备份 / 安装 / 启停 / 验证 / 生成回滚脚本 |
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

| 平面 | 方向 | 主题 | 说明 |
|---|---|---|---|
| 数据面 | 上行 | `gateway_to_remote` | 网关发布，云端订阅 |
| 数据面 | 下行 | `remote_to_gateway` | 网关订阅，云端发布 —— 「把字节写到下游设备去」 |
| **控制面** | 下行 | `remote_to_gateway/rules` | 网关订阅 —— 「改我自己的判定规则」（见 §4.7） |
| **控制面** | 下行 | `remote_to_gateway/model` | 网关订阅 —— 「换我的推理模型」（见 §4.8） |

控制面用**子主题**而不是在数据面主题里加个 `cmd` 字段：MQTT 订阅是精确匹配的，
订了 `remote_to_gateway` 收不到 `remote_to_gateway/rules`，两个平面在 broker 层就分开了
（各自还能单独配 ACL）。用同主题加字段则要先解析 JSON 才知道该不该处理 —— 又回到
「用载荷内容做路由」。`remote_to_gateway/rules` 订阅失败**不作废连接**：规则是配置通道，
一个 ACL 没放行不该把数据面一起拖死。

QoS 1（至少一次）。消息体为 JSON，二进制内容以十六进制字符串承载：

```json
{ "conn_type": 1, "id": "5858", "msg": "61626364" }
```

`conn_type` 区分数据来源：`3` = Modbus 采集、**`4` = 视觉结论**、**`5` = 融合结论**、
**`6` = 规则下发回执**、**`7` = 模型下发回执**。
`id` 对 Modbus 是 `[从站地址][记录下标]`（告警帧下标为 `FE`），对视觉/融合/回执是 `0000`。
`msg` 是**文本再 hex 编码**，云端要 `bytes.fromhex(msg).decode()` 还原：

```
conn_type=3  id=0100   T=95.0,H=60.2                                  逐秒采集值
conn_type=3  id=01FE   ALARM T=95.0>80.0                              Modbus 自己的告警边沿
conn_type=4  id=0000   person:0.58,book:0.26 m=yolov5s-640-640_rk3566@6dd1f012   视觉结论
conn_type=5  id=0000   FUS|sev=2|reason=heat_no_person|T=95.0|H=60.2|vis=ok|hb=0|rule=1|m=6dd1f012|seq=17
                       └ 融合结论：sev 0/1/2 = 无/提示/严重，reason 是机器可读的原因码，
                         rule= 是**产出这条结论的规则版本**（云端据此归因）
conn_type=6  id=0000   RULE|ok=1|res=applied|ver=2                    规则下发回执
                       RULE|ok=1|res=dup|ver=2                        重复投递（幂等）
                       RULE|ok=0|res=rejected|err=stale|cur=2         拒绝 + 原因码 + 当前版本
conn_type=7  id=0000   MODEL|ok=1|res=applied|id=pub9850              模型下发回执（见 §4.8）
                       MODEL|ok=1|res=dup                            当前就是这个模型，**不重新下载 7.6 MB**
                       MODEL|ok=0|res=failed|err=hash                 下完校验不过（**当前模型不受影响**）
```

**回执不另开主题**：上行只有一条连接、一个出口，独立主题要再加一条 publish 路径，
收益只是免了 hex 解码；而云端只订一个主题就能同时看到数据、视觉、融合、回执。

**边沿触发，不是定频**：状态没变不发，另加 1 分钟心跳（`hb=1`）让云端分得清
"一直如此"和"链路断了"。视觉结论只在**类别集合**变化时发（置信度抖动不算变化）——
否则分数在阈值附近抖动时会产出每秒几十条"出现/消失"对，比定频还糟。

每条结论都带 `m=`，那就是**模型的内容哈希**（FNV-1a，8 位十六进制）：`conn_type=4`
（视觉心跳）带完整的 `<模型名>@<哈希>`，`conn_type=5`（融合结论）为了卡住上行文本的长度
只放 8 位哈希。模型换成别的版本，云端数据能归因到具体模型 —— 这是模型 OTA 唯一的意义所在（见 §4.8）。`vis=` 有三个值：`ok` / `nocam`（摄像头不可用）/
`lost`（结论超时失联），**两者都不等于"画面里没人"**（安全侧：看不见时按"未知"处理，
高温 + 未知 = 严重告警，而不是"无人 + 高温"）。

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
  这一条让整套协议逻辑能在 PC 上无硬件跑 107 条断言。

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
③ 下载 gateway / gateway-ai 到 /root/*.part
                              │
                              ▼
④ 逐项比对 SHA1，任何一项失败就整批放弃
                              │
                              ▼
⑤ 写升级清单 /root/gateway.update.manifest（本次升级的唯一提交点）
                              │
                              ▼
⑥ sync() + reboot() ──▶ ⑦ 开机时 gateway-fw-swap.service 按清单替换两个二进制
```

`fileinfo.json` 的最小格式：

```json
{"major":3,"minor":1,"patch":3,
 "sha1":"<gateway 的 40 位 SHA1>",
 "ai_sha1":"<gateway-ai 的 40 位 SHA1>"}
```

`ai_sha1` 可选：老服务端没有这个字段时只升级 `gateway`，保持兼容。两个文件先落到
`.part`，全部校验通过才写清单；清单是原子写入的，新版 `fw-swap` 以清单作为成对换装的
提交点，因此不会出现“gateway 换了、gateway-ai 没换”的半套版本；没有清单时走 legacy
单文件分支。旧版单文件流程（`/root/gateway.update`）仍然兼容，方便手工 scp 调试。

两个文件都校验通过后，**先提交 AI、再提交 gateway**：掉电停在两次 rename 之间时，
gateway 还是旧版本，下一轮 OTA 会重新下载两个文件；反过来先换 gateway，编译期版本号
已经变新，OTA 会认为“已是最新”，AI 就可能永远停在旧版本。

> **已验证**（2026-10-24）：板端 3.1.2 → 3.1.3，一次 OTA 同时换掉 `gateway` 与
> `gateway-ai`；`gateway-fw-swap` 返回 `Result=success`，旧版本保留在
> `/root/gateway.old`、`/root/gateway-ai.old`，清单和 `.part` 全部清理。

两处关键设计：

- **程序无法替换正在运行的自己**（文件被占用），所以下载与替换必须分开：
  OTA 只负责下载到中转文件，真正的替换交给重启后的开机脚本。
- **必须先 `sync()` 再 `reboot()`**：`reboot(2)` 是直接调用内核的重启，不像 `systemctl reboot`
  那样会走完整的关机流程，**不同步文件系统**。少了这一步，新固件还留在 page cache 里没落盘，
  重启后就消失了 —— 症状是"下载成功、校验通过、重启后版本却没变"。

> **模型 OTA 不走这条路**（见 §4.8）：固件是"正在运行的自己"，没法就地替换，只能下载 + 重启 +
> 开机脚本 `mv`；而模型是"进程外的一份数据"，于是可以做到**不重启、不中断服务就换掉**。
> 两条 OTA 的差别全部来自这一个事实。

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

> 板端由 `gateway.service` 以前台模式（`gateway daemon --foreground`）运行这个
> supervisor，systemd 负责在它自己崩溃时拉起。`gateway daemon` 不带
> `--foreground` 的后台模式保留为手动调试/非 systemd 环境使用。

### 4.5 编译策略：板上编译（快速验证）+ PC 交叉编译（日常）

两条路，分工不同：

- **首次上板 / 快速验证 —— 直接在板子上编**：`sudo apt install build-essential
  libpaho-mqtt-dev libcurl4-openssl-dev libssl-dev`，然后 `make gateway`。
  板子的 gcc 编出来天然是 aarch64，**不用搬 sysroot**；主程序约 8900 行（不含 Thirdparty），
  四核 A55 上原生编译即可。
- **日常开发 —— PC 交叉编译**：改代码不用等板子，见下。

```bash
make sysroot              # 首次：从板子拉 sysroot-aarch64/
make cross-compile        # gateway → gateway-aarch64
make gateway-ai-aarch64   # 视觉进程 → gateway-ai-aarch64
make release              # 两个都编 + 生成 OTA 发布目录
```

`sysroot-aarch64/`（从板子 `rsync` 回来的 `/lib`、`/usr/include`、`/usr/lib`）保证头文件与
动态库版本和板子完全一致，避免"PC 上编得过、板子上跑不起来"。`make sysroot` 会排除
用不到的 mesa `dri/`（843M），并补上动态 loader 的符号链接。

板端部署不必手动分两步：`make deploy` 先以当前用户编译 `gateway` / `gateway-ai`，
再调用 `Init/deploy.sh` 安装，全程只在最后要一次 sudo 密码（见 §5.4）。

### 4.6 融合判断：3×3 规则表 + fail-safe

两路输入各取三值，规则表第一匹配即结论（表用 C99 指定初始化器按下标写 ——
"行的顺序和枚举一致"这种默契迟早出事，第一版就把"高温"判成了"正常"）：

| 温度 \ 人 | 有人 | 无人 | **看不见** |
|---|---|---|---|
| **高温** | sev1 `heat_worker` 有人作业 | **sev2 `heat_no_person` 散热故障** | **sev2 `heat_vislost` 无法确认** |
| 正常 | sev0 `ok` | sev0 `ok` | sev0 `vis_lost`（不伪造 clear）|
| **无数据** | sev0 `nodata`（文本写 `T=n/a`） | 同左 | 同左 |

两条刻意的取舍：**高温 + 视觉失效判严重告警**（看不见就不能断言"没人"，fail-safe）；
**温度未知只判 sev0**（缺数据是可用性问题，不是安全性问题 —— 与上一条不同级）。

配套的三条上报纪律，都是项目里踩过的坑：

1. **去重键不含连续量**。键是 `sev|reason|vis|model`，温度/置信度只当文本装饰 ——
   进了键就会"温度每跳 0.1 = 一次边沿"，边沿触发当场退化成定频上报（方案里明确反对的）。
2. **发成功才提交**。上行失败时不提交边沿状态、5 秒后重试 —— 直接移植 Modbus
   告警路径的教训（`check_alarms`），否则一次上行失败 = 这条边沿**永久消失**。
3. **首条失败也要进静默期**。板端实测过：`inited` 只在成功时置位的话，第一条发不出去
   就会每个 tick 重试一次（28 行/秒的日志洪水），还会把上行缓冲区塞满 ——
   连 Modbus 数据帧都被顶掉，而那条是主链路。

**已知失效模式（诚实记下）**：融合只认 `person` 类别，好处是挡住"花瓶/雨伞/自行车"
这类误检；代价是**模型把真人误判成别的类别时，会直接变成 `sev=2` 的误报**
（半出画、遮挡、逆光时确实会发生，实测抓到过 umbrella/suitcase/bicycle）。
缓解方向：人形相关类别的联合判断、跨帧跟踪、或让视觉把"低置信度的非人员类别"
也报上来，融合按"画面上有不明物体"降级处理。

---

### 4.7 规则远程下发：数据面只读，控制面可写

把「下行」拆成两个平面，是本项目对"边缘可编程"的落点：

|  | 数据面（早就有） | 控制面（阶段 4b） |
|---|---|---|
| 消息含义 | 给**下游设备**的字节 | 给**网关自己**的配置 |
| 例子 | Modbus 写请求 | 融合规则表 |
| 去处 | `down_buffer` → 写串口 | 网关自己消化，**一个字节都不出串口** |
| 现状 | 只读 MVP，写请求显式拒绝 | 已实现 |

两者的风险等级完全不同：**写数据面是对物理世界动手**（阀门动了、继电器吸合了，
写错的代价是事故，需要鉴权、失败处理、断电态设计）；**写控制面只改变网关"怎么理解"
数据，不动现场一个螺丝**。所以一个网关完全可以做到"我从不写下游设备，
但云端可以改我的策略" —— 这正是「边缘 AI 网关」区别于「远程控制网关」的地方。

**下发的规则长这样**（`remote_to_gateway/rules`，9 格必须齐全）：

```json
{ "rule_version": 2, "person_class": "person",
  "cells": [ {"t":"high","p":"absent","sev":2,"reason":"heat_no_person"}, … 共 9 条 ] }
```

`t` ∈ `normal|high|unknown`，`p` ∈ `absent|present|unknown`，`sev` ∈ `0|1|2`。
缺格会被**明确拒绝**：漏过去的那格是零值（`sev=0`、`reason=""`），会产出"没有原因码的结论"，
而且编译器和运行期都不会有任何抱怨 —— 正是这张表最初踩过的坑。

四条设计纪律：

1. **换表只有一个执行者**。paho 回调线程只把 payload **拷进一个有界邮箱**（锁内只 memcpy），
   判定线程每个 tick 取走并完成 解析 → 校验 → 版本门 → 落盘 → 换表 → 回执。
   于是「原子替换」**不需要锁、不需要指针交换、不需要 RCU —— 原子性来自"只有一个执行者"**，
   与「Modbus 模块零锁」是同一条纪律。代价是规则生效延迟最多 200ms。
2. **先落盘，再换表**。回执里 `ok=1` 的含义严格是「已生效**且**已落盘」；磁盘写不下去
   就不换表（回 `err=io`）。时序上这是自洽的：若崩在"落盘成功"与"换表"之间，重启后
   文件加载生效，云端没收到回执会重发 → 撞上"同版本同内容 → dup" → 幂等收敛；
   反过来（先换表后落盘）崩溃，就是「云端以为生效、设备实际没生效」的静默分叉。
3. **版本门**：`>` 当前 → 应用；`==` 当前且内容相同 → `dup`（QoS1 至少一次投递的常态，
   幂等应答）；`==` 当前但内容不同 → **拒绝**（QoS1 解释不了"同一版本号两份不同内容"，
   那是云端状态机 bug 或重放，静默回 ok 会把它永久埋掉）；`<` 当前 → `stale`。
4. **回执有界重试**（3 次 × 5 秒）。它恰恰在最需要它的时刻——上行刚断——最容易丢；
   只发一次的话云端只能靠结论文本里的 `rule=N` 去猜。
   （即使回执全丢了，那份 `rule=N` 也是二次证据：结论是按哪版规则产出的，云端看得见。）

落盘直接写**收到的原始字节**，不做序列化器：加载时用同一个 parser 重放校验，
没有"写出去的和读回来的不是同一套代码"的漂移面，文件同时成为可审计的「云端原话」。
文件坏了**不洗掉**（现场证据），记 error 后回退出厂表，云端重发一条即自愈。

**验证**：`make app_rules_test`（69 条，含"落盘失败不换表"）、`make app_vision_ipc_test`
（含端到端：温度不变、镜头不动，只因云端改了一条规则，结论从 `sev=2` 翻成 `sev=1`）。

---

### 4.8 模型 OTA：谁拥有资源，谁才是唯一的提交者

规则下发的纪律（数据面只读、控制面可写）在模型上又走了一遍，但多了一道约束：
**模型的下载者和提交者必须是两个进程。**

|  | 规则下发（4b） | 模型 OTA（阶段 5） |
|---|---|---|
| 下发什么 | 一张判定表（几百字节 JSON） | 一个 7.6 MB 的推理模型 |
| 传输 | MQTT 载荷直达 | **MQTT 只发命令，模型自己走 HTTP 下载** |
| 谁落盘 | 判定线程（唯一执行者） | `update` 进程下载并校验，**但从不提交** |
| 谁提交 | 同上 | **`gateway-ai`**（唯一链了 `librknnrt`、能验证模型的那个） |
| 回执 | `conn_type=6` | `conn_type=7` |

**为什么 `update` 不许提交**：它没能力验证模型。验证要求真的 `rknn_init` 一次，
那就要链 `librknnrt`，而把它链进 `gateway` 会破坏"AI 独立成进程"这条硬约束
（同进程时 `librknnrt.so` 缺失会让所有子命令起不来 → daemon 熔断 → 整机重启循环）。
所以分工是：`update` 只负责把字节完整地弄到磁盘上，`gateway-ai` 负责
"我能加载它，才允许它生效"。**这是 4b"规则表只有判定线程能改"的同一条纪律，换了个资源。**

**提交 = 一次原子的指针写**：模型目录下的 `active` 是一个只存模型名（stem）的小文本文件。
提交就是原子地改写它，而它指向的文件**已经存在、已经校验过 sha256、已经成功 `rknn_init` 过一次**。
于是：没有"新模型配旧名字"这种中间态；回滚就是把指针写回去 —— **旧模型文件从不搬家**；
断电重启的恢复逻辑一行都不用写，指针指向谁谁就是生效的。
（最初的设计是 live/prev/staged 三份 + 两次 rename。被推翻的理由：提交要两次 rename，
崩在中间就得再写一套启动自愈去补。把"提交"压成一次写，就不需要自愈。）

**能加载 ≠ 能用**：量化畸形的模型可能 `rknn_init` 通过、`rknn_run` 时把进程搞死，
而守护进程对 `gateway-ai` 是"可选组件、失败不计熔断" —— 于是每 2 秒拉起、又加载同一个坏模型，
**视觉永久死亡而现场只有一行节流日志**。所以有 `proven` 缓刑，**一上一下两截**：

- **转正**：切换后置 `proven=0`，跑满 60 秒才置 1；
- **退回**：启动时若 `active` 仍是 `proven=0`（= 上次切换后**没跑满就重启了**）、
  且 `previous` 存在 → **自动回滚**，并回执 `MODEL|ok=0|res=auto_rolled_back|err=probation_failed`，
  `id=` 带的是被退回那个模型的命令号 —— 云端立刻知道"你推的那个自己退回来了"。
  **没有 `previous` 就不退回**：宁可继续用可疑的 active，也不能把仅有的一版废掉。

（"可选组件不计熔断"本身是对的 —— 正是它为这道缓刑提供了存在的理由。）

**版本门**（与 4.7 同构，但"相同版本"的判定按**内容**）：`>` 当前 → 下载并验证；
`==` 当前且 sha256 相同 → `dup`，**不下载**（重推同一个 7.6 MB 模型是云端必然会做的动作）；
`==` 当前但 sha 不同 → 拒绝；`<` 当前 → `stale`。

**标签与模型原子配对**：80 个类别标签内联在下发命令里，应用时写进 `<stem>.labels.txt`。
模型、标签、元数据必然同 stem、同一次提交 —— **不存在"新模型 + 旧标签"的窗口**。

**端到端实测**（2026-10-14，RK3566 板上）：

| 动作 | 结果 |
|---|---|
| 推一个新模型（同架构，只换了量化算法） | `queued → downloaded → applied`，8 秒 |
| 归因 | 上行结论里的 `m=` 从 `6dd1f012` 变成 `e850a8ce` |
| 标签确实跟着换了 | 画面里有人时类别名从 `person` 变成 `worker` |
| 故意推一个 sha 对不上的 | `err=hash`，**当前模型全程不受影响** |
| 回滚 | `rolled_back`，`m=` 回到原值 |
| **启动自愈**（缓刑未满就重启） | 冷启动时自动退回上一版 + 回执 `auto_rolled_back`（板端实测 + 脱机单测双验）|
| 进程稳定性 | 四个进程 **PID 全程不变** —— 换模型是进程内重载，不是重启 |

最后一行是这套设计的意义所在：**换一双眼睛不需要重启任何东西**。

---

## 5. 构建与运行

### 5.1 依赖

```bash
# PC（编译机）
sudo apt install gcc build-essential libpaho-mqtt-dev libcurl4-openssl-dev libssl-dev
sudo apt install gcc-aarch64-linux-gnu g++-aarch64-linux-gnu rsync   # 交叉编译用

# 从板子拉一份交叉编译 sysroot（只需一次；换板子 / 升级系统后重做）
# 需要能 ssh 到板子；默认 orangepi@192.168.63.108，可用 SYSROOT_HOST=<user@ip> 覆盖
make sysroot

# 板子（运行时）
sudo apt install libpaho-mqtt3c libcurl4 libssl3

# 板子（如果要在板上直接编译，再加这三个 -dev 包）
sudo apt install build-essential libpaho-mqtt-dev libcurl4-openssl-dev libssl-dev
```

### 5.2 编译

```bash
make gateway              # 本机版（x86-64 自测 / 板子上原生编译）
make cross-compile        # aarch64 版 gateway → gateway-aarch64
make gateway-ai-aarch64   # aarch64 版 gateway-ai（需要 sysroot + cross g++）

# 视觉进程（依赖 libjpeg + librknnrt；板上原生编或上面的交叉编）
make gateway-ai
# 模型的**主路径是模型槽**（/root/models/active，云端可远程更换，见 §4.8）；
# 这个宏只是"槽里还没有模型"时的兜底（干净板子 / 首次迁移前）
make gateway-ai AI_MODEL_DEFAULT='"/root/models/xxx.rknn"'
make gateway DEVICE_FILE=/run/gateway-sim/ttyGW     # 从站是模拟的（演示用）

# 发布 OTA：交叉编译两个二进制 + 生成 fileinfo.json
make release DEVICE_FILE=/run/gateway-sim/ttyGW
#   build/release/fileinfo.json
#   build/release/download/gateway
#   build/release/download/gateway-ai

# 工具与测试（都不需要硬件，PC 上就能跑）
make cloud_monitor        # 「云端视角」：订阅上行并把 hex 解回结论
make rules_pub model_pub  # 下行控制面：发规则 / 发模型命令（见 §4.7、§4.8）
make app_modbus_test app_fusion_test app_rules_test app_vision_ipc_test ai_link_test …
make model_store_test model_ota_test app_model_test
make fw_swap_test         # 换装脚本：成对换装 / SHA1 失败 / legacy / 单 gateway
```

### 5.3 运行模式

```bash
./gateway app                    # 主业务：Modbus 轮询 ↔ MQTT
./gateway daemon                 # 守护进程（自己后台化；手动调试/非 systemd）
./gateway daemon --foreground    # 前台守护（systemd Type=simple 用）
./gateway update                 # OTA 常驻模式：每 24 小时检查一次更新
./gateway ota                    # OTA 单次模式：检查一次（有新版本则下载并重启）
./gateway version                # 打印当前版本号
```

### 5.4 部署到板子

```bash
# 方式一：直接替换（调试用，停机几秒）
sudo systemctl stop gateway
scp gateway-aarch64 root@<板子IP>:/usr/bin/gateway
scp gateway-ai-aarch64 root@<板子IP>:/usr/bin/gateway-ai   # AI 也变了才需要
sudo systemctl start gateway

# 方式二：复用 OTA 的替换路径
#
# 2a. 走真实 OTA（两个二进制一起升）：
make release DEVICE_FILE=/run/gateway-sim/ttyGW
cd build/release && python3 -m http.server 8000
#   目录结构：
#     build/release/fileinfo.json
#     build/release/download/gateway
#     build/release/download/gateway-ai
#   板子上执行 gateway ota（或等 gateway update 的 24h 巡检）→ 下载 → 校验 → 重启 → 换装
#
# 2b. 手工 scp（跳过 HTTP，只用于调试；有几个换几个）：
scp gateway-aarch64 root@<板子IP>:/root/gateway.update
scp gateway-ai-aarch64 root@<板子IP>:/root/gateway-ai.update
ssh root@<板子IP> 'reboot'

# 方式三：板端一键编译 + 部署（推荐）
#
# 在板子的源码树里执行：
cd ~/gw-systemd
make deploy
#
# 它按顺序做三件事：
#   1. 用当前用户编 gateway（默认 DEVICE_FILE=/run/gateway-sim/ttyGW）
#   2. 用当前用户编 gateway-ai（自动带上 ~/jpeg-dev 的头文件和库路径）
#   3. sudo bash Init/deploy.sh 安装、启动、备份
# 编译不以 root 跑，源码树里不会留下 root 属主的产物；全程只在第 3 步
# 要一次 sudo 密码。
#
#   make deploy DEPLOY_DEVICE_FILE=/dev/ttyS3   # 真串口
#   make deploy DEPLOY_ARGS=--archive-log       # 透传 deploy.sh 选项
#
# 等价的分解动作（make deploy 内部就是这三步）：
make -B gateway DEVICE_FILE=/run/gateway-sim/ttyGW
make gateway-ai \
  AI_INC="-I$HOME/jpeg-dev/usr/include -I$HOME/jpeg-dev/usr/include/aarch64-linux-gnu" \
  AI_LIBPATH="-L$HOME/jpeg-dev/usr/lib/aarch64-linux-gnu"
sudo bash Init/deploy.sh
#
# 也可以把 gateway、gateway-ai、sim_modbus_slave.py 和 Init/ 下的 unit/脚本
# 放进一个扁平目录，再 sudo bash <该目录>/deploy.sh。
#
# 常用选项：
#   --archive-log        归档旧 /root/gateway.log（默认保留并追加）
#   --skip-model-backup  不备份 /root/models
#   --force              跳过架构 / 设备路径检查
#   --help
#
# 脚本会把旧二进制/unit/模型备份到 /root/gw-backups/<时间戳>/，
# 并在同目录生成 rollback.sh。待安装的 OTA 暂存（*.update / *.part /
# *.manifest）也会被移到备份目录，避免下次开机把刚部署的二进制换回旧版本。
```

#### OTA 发布清单

1. **改版本号**：`OTA/ota_version.h` 的 `VERSION_PATCH`。不改的话，服务端版本不高于本地，板子直接跳过。
2. **生成发布目录**：`make release DEVICE_FILE=/run/gateway-sim/ttyGW`。
3. **起 HTTP 服务**：把 `build/release/` 作为根目录（`fileinfo.json` +
   `download/gateway` + `download/gateway-ai`），并确保板子能访问 `OTA/ota_http.h`
   里写死的地址（默认 `192.168.63.181:8000`）；不在这个地址就改头文件后重新编译。
4. **触发**：板子上 `sudo /usr/bin/gateway ota`，或等 `gateway update` 的 24 小时巡检。
   下载 + 双 SHA1 校验通过后会自动重启，不需要手动 reboot。
5. **核对**：`gateway version`、`/usr/bin/gateway{,-ai}` 的 BuildID、`/root/*.old`、
   清单和 `.part` 是否清理。
6. **回滚**：停服务 → 把 `/root/gateway.old` / `/root/gateway-ai.old` 换回 `/usr/bin`
   → 起服务；回滚前先停 OTA 服务，否则 24 小时巡检会再升回去。

**从站是模拟的时候，它也得是个服务**：`gateway-sim-slave.service` 建一对 PTY 并
常驻应答（温度按剧本循环，或写 `/run/gateway-sim/temp` 立刻覆盖）。这不是洁癖 ——
网关开机拿不到数据时 `app` 会立刻退出，守护进程每 2 秒重试、**累计 11 次就 reboot 整机**，
一个还没就绪的模拟从站能把板子送进重启循环。所以网关侧的 unit 加了 drop-in：
`After=gateway-sim-slave.service` + `ExecStartPre` 等 PTY 出现。

演示时温度随你控，不用改代码、不用重启：

```bash
echo 95 | sudo tee /run/gateway-sim/temp    # 高温 → 手伸镜头前 = heat_worker，拿开 = heat_no_person
sudo rm /run/gateway-sim/temp               # 交回剧本循环（45s 常温 / 75s 高温）
```

### 5.5 开机自启

板端默认用**原生 systemd**：`gateway.service` 以前台模式跑守护进程，
systemd 负责“守护进程挂了就拉起”，守护进程负责“三个子进程的巡检与熔断”。

```ini
# Init/gateway.service（部署到 /etc/systemd/system/）
[Unit]
Description=Gateway (MQTT <-> Serial)
After=network-online.target gateway-fw-swap.service
Wants=network-online.target gateway-fw-swap.service
StartLimitBurst=11
StartLimitIntervalSec=1h

[Service]
Type=simple
ExecStart=/usr/bin/gateway daemon --foreground
Restart=always
RestartSec=2
TimeoutStopSec=5
WorkingDirectory=/
StandardOutput=append:/root/gateway.log
StandardError=append:/root/gateway.log

[Install]
WantedBy=multi-user.target
```

`--foreground` 不能省：不带它时 `daemon_runner_start()` 会自己 `daemon()` fork 一次，
`Type=simple` 会把“主进程退出”当成服务结束，从而反复重启。前台模式下它不写 pid
文件、不重定向 fd（systemd 已经做了），只保留信号处理和每 2 秒的巡检循环。

固件换装独立成了一个 oneshot unit（改造前这段逻辑在 S99 脚本里）：

```ini
# Init/gateway-fw-swap.service
[Unit]
Description=Gateway firmware swap (OTA staging)
Before=gateway.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/usr/local/sbin/gateway-fw-swap
```

它在 `gateway.service` 启动前按 `/root/gateway.update.manifest` 换装
`gateway` / `gateway-ai`（脚本见 `Init/gateway-fw-swap.sh`）。没有待安装文件时
脚本直接退出，所以不需要 `ConditionPathExists`。用 `Wants=` 而不是 `Requires=`：
换装失败时旧版本还能起来。

部署：

```bash
sudo install -m 644 Init/gateway.service /etc/systemd/system/
sudo install -m 644 Init/gateway-fw-swap.service /etc/systemd/system/
sudo install -m 755 Init/gateway-fw-swap.sh /usr/local/sbin/gateway-fw-swap
sudo systemctl daemon-reload && sudo systemctl enable --now gateway
sudo systemctl status gateway       # 查看状态
journalctl -u gateway -f            # 跟踪 systemd 侧日志
```

> `Init/S99gateway` 已从仓库移除，systemd 是唯一部署路径。`gateway daemon`
> （不带 `--foreground`）仍保留为手动调试模式。从旧部署升级时，
> `Init/deploy.sh` 会把遗留的 `/etc/init.d/S99gateway` 备份到
> `/root/S99gateway.bak-<时间戳>` 并移除 rc 链接，避免 sysv-generator 再拉起一份、
> 和 systemd 抢同一个串口。

### 5.6 修改设备路径与网络地址

`/dev/ttyS3`、MQTT 服务器地址等都是**编译期宏**，改完需要重新编译（两者都用 `#ifndef` 包住，可用 `-D` 覆盖）：

| 配置项 | 位置 | 默认值 |
|---|---|---|
| 设备文件 | `app/app_runner.h` `DEVICE_FILE` | `/dev/ttyS3` |
| 串口参数 | `app/app_serial.c` `SERIAL_BAUD` / `SERIAL_PARITY` | 9600 8N1 |
| **Modbus 轮询表** | `app/app_modbus.c` `g_default_polls` | 1 号从站 / FC03 / 起始 0 / 2 个寄存器 / 1s |
| MQTT 地址 | `app/app_mqtt.h` `ADDRESS` | `tcp://192.168.63.181:1883` |
| 日志文件 | `daemon/daemon_runner.h` `LOG_FILE` | `/root/gateway.log` |
| 固件暂存路径 | `OTA/ota_http.h` `OTA_GW_PART_PATH` / `OTA_AI_PART_PATH` | `/root/gateway.update.part` / `/root/gateway-ai.update.part` |
| 升级清单 | `OTA/ota_http.h` `OTA_MANIFEST_PATH` | `/root/gateway.update.manifest` |

> ⚠️ 轮询表里**从站地址、寄存器地址、字段类型、倍率**四项必须和从站手册一致。
> 猜错了不会报错，只会报出**错误的数值** —— 这是接新设备最容易踩的坑。

> 注意：`daemon/daemon_sub_process.h` 的 `EXE_NAME`、`Init/gateway.service` 的
> `ExecStart`、`Init/gateway-fw-swap.sh` 的 `EXE_PATH` / `AI_EXE_PATH` /
> `MANIFEST` / `GW_PART` / `AI_PART`、以及 `OTA/ota_http.h` 的
> `OTA_GW_PART_PATH` / `OTA_AI_PART_PATH` / `OTA_MANIFEST_PATH` 必须互相对应
> —— OTA 替换的正是守护进程运行的那两个文件。

---

## 6. 运行环境

| 项 | 值 |
|---|---|
| 硬件 | 香橙派 3B（瑞芯微 RK3566，四核 Cortex-A55，aarch64） |
| 系统 | Armbian（Debian 系，systemd） |
| 串口 | `/dev/ttyS3`，UART3（设备树 overlay `uart3-m0`，40pin 引脚 27/28），9600 8N1（波特率按 **RS-485 场景**选定：自动收发模块换向靠 RC 延时，9600 下最稳，见 `app_serial.c` 顶部注释。**当前从站是 PTY 模拟的，未接真设备**） |
| 云侧 | mosquitto MQTT Broker |
| 编译 | 板上 gcc/g++ 原生编译 / aarch64-linux-gnu-gcc、g++ + 板子 sysroot（PC 交叉） |
| 下游设备 | Modbus RTU 从站（轮询表按工业常见的 485 温湿度变送器建模；**从站一直是 PTY 模拟的**，未接真设备。演示时 `DEVICE_FILE` 指向 `/run/gateway-sim/ttyGW`，见 §5.2/§7） |

---

## 7. 已知限制与后续计划

工程上还没收尾的部分，如实记录：

- **OTA 失败熔断未实现**：新流程用 `.part` + 清单 + SHA1 把“半套版本”挡在换装之前，
  但连续下载 / 换装失败仍没有落盘计数，不会自动停止重试。计划引入
  `/root/gateway.ota_state`，连续失败 3 次即停止自动升级、等待人工介入。
- **daemon 的失败计数不复位**：`fail_count` 是累计而非连续计数，长时间运行中偶发崩溃累计 11 次也会触发整机重启。
- **Modbus 只读**：只支持 `0x03` / `0x04` 读寄存器，写寄存器（`0x06` / `0x10`）在 `pre_write` 里显式拒绝。
  下行写是危险操作（写错地址可能改设备配置），按"只读 MVP"的范围暂不开放。
- **轮询表是占位表**：`g_default_polls` 对应一台常见的 485 温湿度变送器，
  **接真从站前必须按厂家手册核对**（地址、功能码、类型、倍率）。本项目从站一直是**模拟**的。
- **单设备**：`Device` 目前是单个全局实例，接多路串口设备需要改造成数组/链表。
- **规则下发无鉴权**：能 publish 到 `remote_to_gateway/rules` 的人就能改判定规则
  （可以把告警静音）。边界要说清楚：**控制面只能改"网关怎么理解数据"，碰不到下游的物理世界**
  （写设备是数据面的事，那个开关从来没打开过）。生产上这里要 TLS + 客户端证书，鉴权归 broker。
- **规则版本号只增不减**：云端发旧版本会被 `stale` 永久拒绝（回执带 `cur=` 可自解释）。
- **模型下发同样无鉴权**：能 publish 到 `remote_to_gateway/model` 的人，就能让板子去下载
  任意 URL 上的模型。缓解是 sha256 必填 + 大小上限 + 磁盘余量预检 + 下载 host 白名单；
  生产上要 TLS + 客户端证书，与 4.7 同一条。
- **模型精度不可在端侧验证**：设备上只能验"能加载 + IO 形状对"，验不了 mAP —— 端侧没有
  带标注的验证集。精度退化的唯一信号是云端看到 `m=` 变了而结论质量不对。
- **换模型可能造成行为突变**：新模型的类别名与生效规则里的 `person_class` 对不上时，
  会变成持续误报（人在画面里也报"没人"）。这是"规则与模型是两个独立控制轴"的必然结果，
  也正是本项目要展示的东西 —— 云端改一格 `person_class`，判定立刻恢复，全程不用碰设备。
- **温度阈值还不能远程下发**：阈值属于 Modbus 侧的设备描述（`g_demo_fields` 里的 `hi`），
  不在融合规则表里。融合只是引用快照里的 `over` 字段（与 `check_alarms` 同源，不会漂移）。
  要让"现场调阈值"也免跑现场，得给 `app_modbus` 加一层运行期可覆盖的阈值（注：当前 4b 不改它）。
- **模型还是 COCO 80 类通用模型**：仪表指示灯、指针读数这类"行业类别"它认不出来
  （方案里那条"指示灯变红"的用例需要换/加模型）。
- **上游误检会一比一变成误报**：融合只认 `person` 类别，好处挡住花瓶/雨伞/自行车这类误检，
  代价是真人被误判成别的类别时会直接报 `sev=2`（半出画、遮挡、逆光时实测出现过）。
- **成像质量直接决定置信度**：同一场景，失焦时 `person` 只有 0.27~0.36（贴着阈值抖），
  合焦后 0.70~0.79。装歪/失焦不是"画质问题"，是**结论稳不稳**的问题。
- **`app_bt.c` 与 `app_uart.c` 为历史 / 参考实现**：蓝牙接入方案已被通用串口取代；
  `AA 55` 透传分帧已退居参考实现（不进主二进制）。两者都保留作参考。

---

## 8. 目录结构

```
gateway/
├── main.c              # 入口：按 argv[1] 分发到 app / daemon / update / ota / version
├── makefile            # 构建：本机编译、交叉编译（sysroot / release）、单元测试目标
├── app/                # 主业务：Modbus 主站、设备抽象、串口、缓冲、线程池、MQTT、
│                       #          视觉接入（app_vision）、融合判断（app_fusion）、
│                       #          规则下发控制面（app_rules）、模型 OTA 控制面（app_model）
├── ai/                 # 视觉进程（独立可执行文件）：V4L2 取帧、JPEG、RKNN 推理、
│                       #          结论通道客户端（内部 C++，对外 extern "C"）、
│                       #          模型槽的加载与**唯一提交者**（model_tick）
├── OTA/                # 固件在线升级（双二进制 + HTTP 下载 + SHA1 校验 + 清单换装）
│                       #   与模型 OTA（model_store：模型槽、active 指针、proven 缓刑、回滚）
├── daemon/             # 守护进程（子进程保活 + 熔断重启 + 可选组件不拖垮整机）
├── Init/               # 部署：gateway.service（原生 systemd 单元）、
│                       #       gateway-fw-swap.service/.sh（开机换装）、
│                       #       deploy.sh（通用部署）、
│                       #       gateway-sim-slave.service（模拟从站）、gateway 的 drop-in
└── Thirdparty/         # 第三方库：log、cJSON、rknpu2/rknn_api.h（随仓库走，保证 ABI 对齐）
```

> 本仓库只收录网关主体代码。`makefile` 中的 `*_test` 目标依赖开发时使用的 `Test/` 目录，
> 该目录未包含在本仓库中，因此从本仓库克隆后这些测试目标不可直接运行；
> `make gateway` 与 `make cross-compile` 不受影响。
