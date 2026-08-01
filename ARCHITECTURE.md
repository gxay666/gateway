# Gateway 项目架构文档

## 项目概述

基于 **嵌入式 Linux** 的智能网关，使用 **C 语言**开发，目标硬件为 **全志 V3s**（ARM Cortex-A7）。作用是将不具备联网能力的设备（通过蓝牙或串口连接）经 MQTT 协议与远程云服务器进行双向通信。

---

## 目录结构

```
gateway/
├── main.c                  # 应用入口，调用 app_runner_run()
├── makefile                # GNU Make 构建文件（面向测试）
├── ARCHITECTURE.md         # 本架构文档
├── app/                    # 核心应用模块
│   ├── app_runner.{h,c}    # 应用启动/编排器
│   ├── app_device.{h,c}    # 设备抽象层（核心数据管道）
│   ├── app_buffer.{h,c}    # 线程安全的双缓冲区（TLV帧格式）
│   ├── app_pool.{h,c}      # 固定大小线程池（基于 POSIX mqueue）
│   ├── app_mqtt.{h,c}      # MQTT 客户端（封装 Eclipse Paho）
│   ├── app_bt.{h,c}        # 蓝牙模块（BLE Mesh + AT 命令）
│   ├── app_serial.{h,c}    # 串口配置模块（termios）
│   ├── app_message.{h,c}   # 线协议编解码（二进制 ↔ JSON）
│   └── app_common.{h,c}    # 工具函数（时间戳、hex 转换）
├── Thirdparty/             # 第三方库
│   ├── log/                # rxi/log.c 轻量级多级别日志库
│   └── cJSON/              # cJSON JSON 解析/构建库
├── Test/                   # 测试代码
│   ├── app_*_test.c        # 各模块的单元测试
│   ├── thread/             # 多线程教学示例
│   ├── io/                 # 文件 I/O 教学示例
│   ├── Process/            # 进程管理教学示例
│   └── make_test/          # Makefile 教学示例
├── toolchain/              # Linaro GCC 12.3.1 ARM 交叉编译工具链
├── sysroot/                # 目标系统的最小根文件系统
├── output/                 # 预构建的嵌入式系统镜像
│   ├── u-boot-sunxi-with-spl-flash.bin  # U-Boot (SPI Flash)
│   ├── u-boot-sunxi-with-spl-tf.bin     # U-Boot (TF 卡)
│   ├── zImage                          # Linux 内核镜像
│   ├── sun8i-v3s-atguigupi.dtb         # 设备树
│   ├── rootfs.ext2 / rootfs.squashfs   # 根文件系统
│   ├── flash-image                     # 合并烧录镜像
│   └── flash.sh                        # 烧录脚本（sunxi-fel）
├── daemon/                 # 空目录，预留守护进程模块
├── Init/                   # 空目录，预留启动脚本模块
└── OTA/                    # 空目录，预留 OTA 固件升级模块
```

---

## 核心架构

### 数据流管道

```
上行链路 (设备 → 云端):
  Device File ──read()──> post_read hook ──> up_buffer ──> 线程池 ──> MQTT Publish ──> 云端

下行链路 (云端 → 设备):
  云端 ──> MQTT Subscribe ──> 线程池 ──> down_buffer ──> pre_write hook ──write()──> Device File
```

### 并发模型

| 线程 | 数量 | 职责 |
|------|------|------|
| 读线程 | 1 | 循环从设备文件读取数据，经 `post_read` 处理后写入上游缓冲区 |
| 工作线程 | N（可配置） | 从上游缓冲区取数据发送到 MQTT；从下游缓冲区取数据写入设备文件 |
| MQTT 回调线程 | 由 Paho 库管理 | 接收云端消息，经 `pre_write` 处理后写入下游缓冲区 |

### 缓冲区设计

- 基于 `app_buffer` 模块实现的**双缓冲区（乒乓缓冲区）**
- 两个 `SubBuffer` 交替作为读写缓冲区使用
- 拥有**独立的读/写互斥锁**，生产者和消费者互不阻塞
- 数据以 **TLV 帧**（1 字节长度头 + 数据载荷）存储
- 读缓冲区耗尽时**原子切换**读写缓冲区

---

## 各模块详解

### app_runner — 应用编排器

应用启动入口，负责完整的启动流程：

1. 设备初始化（`app_device_init`）
2. 蓝牙初始化（`app_device_init_bt`）
3. 设备启动（`app_device_start`）
4. 进入信号等待循环，收到 SIGTERM/SIGINT 后退出

### app_device — 设备抽象层（核心模块）

核心数据管道，通过**插件式钩子**支持不同通信协议的接入：

- **`post_read` 函数指针**：将设备原始数据转换为线协议格式（上行）
- **`pre_write` 函数指针**：将线协议格式转换为设备可识别的格式（下行）

管理的数据结构：
- 设备文件描述符（串口/蓝牙虚拟串口等）
- 上游双缓冲区（`up_buffer`）
- 下游双缓冲区（`down_buffer`）
- 读线程句柄
- 任务注册函数指针

### app_buffer — 双缓冲区

线程安全的 TLV 帧缓冲区：

- 读操作和写操作持有不同的锁，互不阻塞
- 1 字节长度头（最大 255 字节/帧）+ 变长数据
- 写满或读完时自动切换缓冲区
- 提供帧级别的 push/pop 操作

### app_pool — 线程池

基于 POSIX 消息队列（`mq_*`）的固定大小线程池：

- N 个工作线程在启动时创建，阻塞在 `mq_receive()` 等待任务
- 任务结构体：`{ void (*func)(void*), void* arg }`
- 生产者通过 `app_pool_registerTask()` 提交任务
- 任务执行模式为 **fire-and-forget**（丢弃返回值）

### app_mqtt — MQTT 客户端

封装 Eclipse Paho MQTT C Client 库（`libpaho-mqtt3c`）：

- 连接/断开管理
- Topic 订阅/取消订阅
- 消息发布
- 接收回调注册

### app_bt — 蓝牙模块

实现 BLE Mesh 通信的 AT 命令处理：

**上行（post_read）**：
- 解析 `f1 dd XX XX ...` 格式的 BLE Mesh 帧
- 去除 AT 命令前缀，提取纯数据
- 转换为二进制线协议格式（调用 `app_message`）

**下行（pre_write）**：
- 将二进制线协议数据编码为 `AT+MESH=XX,<data>` AT 命令格式

**蓝牙配置**：
- 波特率设置（`AT+BAUD`）
- 设备名称（`AT+NAME`）
- 网络 ID（`AT+NETID`）
- MAC 地址（`AT+MAC`）
- 模块复位（`AT+RESET`）

### app_serial — 串口配置

POSIX termios 封装：

- 波特率设置（支持常见速率）
- 校验位（无/奇/偶）
- 停止位（1/2）
- 阻塞/非阻塞模式
- Raw 模式配置（关闭行缓冲/回显等）

### app_message — 线协议编解码

在两种格式之间转换：

**二进制线协议**（紧凑传输）：
```
| conn_type | id_len | msg_len | id... | msg... |
  (1 byte)   (1 byte) (1 byte)  (变长)  (变长)
```

**JSON 格式**（与云端通信）：
```json
{"conn_type": X, "id": "...", "msg": "..."}
```

使用 cJSON 进行 JSON 的解析和构建。

### app_common — 工具函数

- `get_current_millis()` — 获取毫秒级时间戳
- `hex_str_to_chars()` — 十六进制字符串 → 字节数组
- `chars_to_hex_str()` — 字节数组 → 十六进制字符串

---

## 第三方依赖

| 库 | 版本 | 用途 | 许可 |
|----|------|------|------|
| rxi/log.c | v0.1.0 | TRACE/DEBUG/INFO/WARN/ERROR/FATAL 多级别日志 | MIT |
| cJSON | v1.7.17 | JSON 解析与构建 | MIT |
| Eclipse Paho MQTT C | - | MQTT 协议客户端（动态链接 `-lpaho-mqtt3c`） | Eclipse |

---

## 构建系统

### 本地编译

```bash
make <target>
```

- 编译器：`gcc`，选项：`-g -O0 -Wall`
- 目前所有目标均为测试目标（`*_test`）
- 测试流程：编译 → 运行 → 删除二进制

### 交叉编译

- 工具链：**Linaro GCC 12.3.1 (2023.06)**，目标架构 `arm-linux-gnueabihf`
- 交叉编译器：`toolchain/bin/arm-linux-gnueabihf-gcc`
- 系统根目录：`sysroot/`

---

## 开发进度

### 已完成

| 模块 | 说明 |
|------|------|
| 日志 | rxi/log.c 集成 |
| cJSON | JSON 解析/构建 |
| app_common | 时间戳、hex 转换工具函数 |
| app_message | 二进制 ↔ JSON 线协议编解码 |
| app_mqtt | MQTT 客户端（Paho 封装） |
| app_pool | 基于 mqueue 的线程池 |
| app_buffer | 线程安全双缓冲区 |
| app_device | 设备抽象层（插件式钩子） |
| app_serial | 串口 termios 配置 |
| app_bt | BLE Mesh AT 命令处理 |
| app_runner | 应用编排 + 信号处理 |
| main.c | 应用入口 |

### 未完成

| 模块 | 目录 | 说明 |
|------|------|------|
| daemon | `daemon/` | 守护进程化 |
| Init | `Init/` | 系统启动脚本 |
| OTA | `OTA/` | 远程固件升级 |

---

## 已知问题

1. **资源泄漏** — `app_pool_init` 中当 `malloc` 线程数组失败时，`mq_unlink` 前未调用 `mq_close`，导致消息队列描述符泄漏
2. **TOCTOU 竞态条件** — `app_device_start` 中检查 `is_running` 和设置 `is_running = true` 之间非原子操作
3. **未检查返回值** — `app_device_init` 中 `open()` 失败未处理（错误检查已注释）；线程池 `mq_receive` 返回值未检查
