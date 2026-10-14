CC := gcc
log := Thirdparty/log/log.h Thirdparty/log/log.c
json:= Thirdparty/cJSON/cJSON.h Thirdparty/cJSON/cJSON.c
app_common := app/app_common.c app/app_common.h
app_message := app/app_message.c app/app_message.h
app_mqtt := app/app_mqtt.c app/app_mqtt.h
app_pool:=app/app_pool.h app/app_pool.c
app_buffer := app/app_buffer.h app/app_buffer.c
app_device := app/app_device.h app/app_device.c
app_uart := app/app_uart.h app/app_uart.c
app_modbus := app/app_modbus.h app/app_modbus.c
app_fusion := app/app_fusion.h app/app_fusion.c
app_vision := app/app_vision.h app/app_vision.c
app_rules := app/app_rules.h app/app_rules.c
app_model := app/app_model.h app/app_model.c
model_store := OTA/model_store.h OTA/model_store.c
model_ota := OTA/model_ota.h OTA/model_ota.c
ota_http:= OTA/ota_http.c OTA/ota_http.h
ota_version:= OTA/ota_version.c OTA/ota_version.h

app_serial:= app/app_serial.c app/app_serial.h
app_runner:= app/app_runner.c app/app_runner.h
daemon_sub_process:= daemon/daemon_sub_process.c daemon/daemon_sub_process.h
daemon_runner:= daemon/daemon_runner.c daemon/daemon_runner.h

# ── 视觉支线（项目里第一段 C++）────────────────────────────────
# 注意 ai_letterbox.cpp **刻意不依赖任何东西**（没有 libjpeg、没有 V4L2、没有 rknn），
# 所以它的单测在 PC 上就能编能跑，不需要板子和摄像头。
# ai_capture.cpp 依赖 libjpeg + V4L2；ai_engine.cpp 依赖 librknnrt。
CXX      := g++
ai_src   := ai/ai_main.cpp ai/ai_capture.cpp ai/ai_letterbox.cpp ai/ai_engine.cpp ai/ai_link.cpp
ai_hdr   := ai/ai_capture.h ai/ai_engine.h
# ⚠️ -O2 是**有意和 gateway 的 -g -O0 不同**的：letterbox 和后处理是纯计算循环，
#    -O0 下慢 2~5 倍（实测 letterbox 23ms → 0.93ms 里有一半是这个原因）。
#    阶段 3a 的所有性能数字都是 -O2 测的，两套数字混用会在面试时被抓住。
# -fno-exceptions -fno-rtti：嵌入式 C++ 的常规约束（方案 §五），
#    意味着构造函数不能靠抛异常报错，全部用返回值。
AI_FLAGS := -O2 -g -Wall -Wextra -fno-exceptions -fno-rtti
AI_LIBS  := -ljpeg -lrknnrt -lm -lpthread

# libjpeg 装在非标准路径时用这两个变量覆盖。
# 典型场景：板子的 sudo 要密码，用 `apt-get download` + `dpkg-deb -x` 把
# libjpeg-turbo8-dev 解到自己的目录（做法见 docs/note.md「阶段 3a」）——
# 那时头文件和 libjpeg.so 都不在系统路径里：
#
#   make gateway-ai \
#     AI_INC="-I$$HOME/jpeg-dev/usr/include -I$$HOME/jpeg-dev/usr/include/aarch64-linux-gnu" \
#     AI_LIBPATH="-L$$HOME/jpeg-dev/usr/lib/aarch64-linux-gnu"
#
# 走 sudo apt install libjpeg-turbo8-dev 的话这两个留空即可。
AI_INC     :=
AI_LIBPATH :=

IPATHS := -IThirdparty -Iapp -IOTA -Idaemon -Iai

# ── 视觉结论通道的 socket 路径：**单一来源** ──────────────────────
# 同一个 -D 同时喂给 gateway（app_vision 一侧）和 gateway-ai（ai_link 一侧）。
# 两边各留一份默认值迟早会不一致，那时的现场是「ai 连不上，但 app 说自己在监听」，
# 查起来要命。板端部署用默认的 /run；不用 root 的端到端验证时：
#     make VISION_SOCK=/home/orangepi/stage4/vision.sock gateway gateway-ai
VISION_SOCK ?= /run/gateway-vision.sock
VISION_DEF  := -DGATEWAY_VISION_SOCK='"$(VISION_SOCK)"'

# ── 串口设备路径：同理，单一来源 ──────────────────────────────────
# 默认是真 UART。演示/部署时从站是**模拟**的（PTY 软链），这时：
#     make gateway DEVICE_FILE=/run/gateway-sim/ttyGW
# 接真从站就不带这个参数（默认 /dev/ttyS3）。
DEVICE_FILE ?= /dev/ttyS3
DEVICE_DEF  := -DDEVICE_FILE='"$(DEVICE_FILE)"'

# ── 规则持久化文件路径：同理，单一来源 ────────────────────────────
# 默认 /root（持久数据在 SD 卡上；/var/log 是 zram 不能放高频写）。
# 板端不用 root 做端到端验证、或 PC 上跑 gateway-pc 时覆盖掉：
#     make gateway-pc RULES_FILE=/tmp/gateway-rules.json
# ── 模型槽目录 + 允许下模型的 host 白名单：同理，单一来源 ──────────
# 这一个 -D 必须同时喂给 gateway（app / update 都在里面）和 gateway-ai ——
# 两边各留一份默认值的话，现场会是"AI 从空目录加载、update 往另一个目录下"。
# 非 root 端到端验证：make MODEL_DIR=/home/orangepi/stage5 gateway gateway-ai
MODEL_DIR      ?= /root/models
MODEL_HOSTS    ?= 192.168.63.181
MODEL_DEF      := -DMODEL_STORE_DIR='"$(MODEL_DIR)"'
MODEL_HOST_DEF := -DMODEL_OTA_HOSTS='"$(MODEL_HOSTS)"'

# ── 视觉进程的**兜底**模型 / 标签路径 ─────────────────────────────
# ⚠️ 这不是"换模型的手段" —— 换模型走模型槽（云端下发，见 §4.8）。
#    它只在"槽里还没有模型"时生效：干净板子、首次迁移之前。
#    默认值留在 ai/ai_main.cpp 的 `#if !defined` 里（单一来源），
#    所以这里**只有命令行显式给了才 -D**：
#        make gateway-ai AI_MODEL_DEFAULT=/root/models/xxx.rknn
#    （以前这里不接这个变量，于是照文档写的那条命令是**静默无效**的。）
AI_MODEL_DEF := $(if $(AI_MODEL_DEFAULT),-DAI_MODEL_DEFAULT='"$(AI_MODEL_DEFAULT)"') \
                $(if $(AI_LABELS_DEFAULT),-DAI_LABELS_DEFAULT='"$(AI_LABELS_DEFAULT)"')

RULES_FILE ?= /root/gateway-rules.json
RULES_DEF  := -DGATEWAY_RULES_FILE='"$(RULES_FILE)"'
# PC 自测版另给一个默认：PC 上通常不是 root，写 /root 会失败 ——
# 而"落盘失败就不换表"是这套设计的有意行为，于是现场表现是
# 「规则下发永远被拒」，看起来像功能坏了。指到 /tmp 才是可跑的默认。
RULES_FILE_PC ?= /tmp/gateway-rules.json
RULES_DEF_PC  := -DGATEWAY_RULES_FILE='"$(RULES_FILE_PC)"'
# -lpthread / -lrt：老 glibc（<2.34，如 Debian 11、Ubuntu 20.04）里 pthread 和
# 消息队列是独立的库，不显式链接会报 undefined reference to pthread_create / mq_open。
# 新 glibc 已合并进 libc，加上也无害。
LLIBS := -lpaho-mqtt3c -lcurl -lcrypto -lpthread -lrt
# 主构建里的协议实现只有 app_modbus（Modbus RTU 主站）。
# app_uart（AA55 私有分帧）已退居「参考实现」：文件保留、单测仍显式链接它
# （app_uart_test / app_device_pty_test），但不再进主二进制 —— 否则会出现
# 「两个协议实现都被编进来，到底哪个在跑」这种没必要的困惑。
OBJS := $(app_common) $(log) $(json) $(app_message) $(app_mqtt) $(app_buffer) \
$(app_pool) $(app_device) $(app_modbus) $(app_fusion) $(app_vision) $(app_rules) $(app_model) \
$(model_store) $(model_ota) $(app_serial) $(app_runner) \
$(ota_http) $(ota_version) $(daemon_sub_process) $(daemon_runner)

SRCS := main.c $(OBJS)

CFLAGS := -g -O0 -Wall

log_test: Test/log_Test/log_test.c $(log)
	-$(CC) $^ -o $@ -IThirdparty
	-./$@
	-rm $@

cjson_test: Test/cJSON_test/cjson_test.c $(json) $(log)
	-$(CC) $^ -o $@ -IThirdparty
	-./$@
	-rm $@

app_common_test: Test/app_common_test.c $(app_common) $(log)
	-$(CC) $^ -o $@ -I app -I Thirdparty
	-./$@
	-rm $@
app_message_test: Test/app_message_test.c $(app_message) $(app_common) $(log) $(json)
	-$(CC) $^ -o $@ -I app -I Thirdparty
	-./$@
	-rm $@
mqtt_test: Test/mqtt_test.c
	-$(CC) $^ -o $@ -lpaho-mqtt3c
	-./$@
	-rm $@
app_mqtt_test: Test/app_mqtt_test.c $(app_mqtt) $(log)
	-$(CC) $^ -o $@ -I app -I Thirdparty -lpaho-mqtt3c
	-./$@
	-rm $@

# ── MQTT 连接自愈回归测试（2026-10-10 那次「开机全程离线」）───────────────
# 自带一个**最小 MQTT 3.1.1 假 broker**（本地回环、运行期绑端口），
# 所以不需要 mosquitto、不需要板子、不需要网络。假 broker 能被控制生死：
#   先绑定不监听（= 开机时 wlan0 还没就绪）→ 上线 → 掐断连接 → 再回来
# 钉住三条**旧代码必然失败**的语义：
#   ① 连不上时 init 仍返回 0   ② 网络后到能自动连上   ③ 断线重连并重新订阅
# 同样刻意不加 - 前缀：失败要让 make 直接报错。
app_mqtt_retry_test: Test/app_mqtt_retry_test.c $(app_mqtt) $(log) makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp -lpaho-mqtt3c -lpthread
	./$@
	-rm $@
app_pool_test: Test/app_pool_test.c $(app_pool) $(log)
	-$(CC) $^ -o $@ -I app -I Thirdparty
	-./$@
	-rm $@
app_buffer_test: Test/app_buffer_test.c $(app_buffer) $(log)
	-$(CC) $^ -o $@ -IThirdparty -Iapp
	-./$@
	-rm $@

# 缓冲区边界与回归测试：重点钉住「超长帧必须被丢弃并前进」——
# 读方容器不够时若只 return -1 而不消费，那一帧会永久卡在队首，
# swap 永不触发、写缓冲单调累积到满，整条上行链路永久死亡。
# 同样刻意不加 - 前缀，失败要让 make 报错
app_buffer_edge_test: Test/app_buffer_edge_test.c $(app_buffer) $(log)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp
	./$@
	-rm $@
app_device_test: Test/app_device_test.c $(app_device) $(log) $(app_buffer) $(app_pool) $(app_message) $(json) $(app_common) $(app_mqtt) $(app_uart) $(app_serial)
	-$(CC) $^ -o $@ -IThirdparty -Iapp -lpaho-mqtt3c
	-./$@
	-rm $@

ota_http_test: Test/ota_http_test.c $(ota_http) $(log)
	-$(CC) $^ -o $@ -Iapp -IOTA -IThirdparty -lcurl
	-./$@
	-rm $@
ota_version_test: Test/ota_version_test.c $(ota_version) $(json) $(ota_http) $(log)
	-$(CC) $^ -o $@ -Iapp -IOTA -I Thirdparty -lcurl -lcrypto
	-./$@
	-rm $@
gateway_test: Test/gateway_test.c $(OBJS)
	-$(CC) $(filter %.c,$^) -o $@ $(IPATHS) $(LLIBS)
	./$@ daemon
	-rm $@

# 分帧单元测试：不接硬件就能验证半包 / 粘包 / 重同步 / 边界
# 注：这里刻意不加 - 前缀（其他测试目标都加了）——用例失败时让 make 直接报错，
#     否则 "FAIL 1" 很容易被忽略过去
app_uart_test: Test/app_uart_test.c $(app_uart) $(app_serial) $(log)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp
	./$@
	-rm $@

# 设备层线程级测试：PTY 假从站，验证 poll 超时 / 空闲钩子 / 总线互斥 / 限流 /
# 读错误退避 —— 不接 485 硬件就能跑。同样刻意不加 - 前缀。
# 链接里**故意不含** app_mqtt.c 和 -lpaho-mqtt3c：测试自己提供这两个桩。
# -lpthread -lrt 对老 glibc（<2.34）是必须的：pthread 和 POSIX 消息队列
# 那时还是独立的库，不显式链接会 undefined reference（见 LLIBS 的注释）
app_device_pty_test: Test/app_device_pty_test.c $(app_device) $(app_serial) \
                     $(app_uart) $(app_buffer) $(app_pool) $(app_message) \
                     $(app_common) $(log) $(json)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp -lpthread -lrt
	./$@
	-rm $@

# Modbus 纯协议逻辑单测：无串口硬件、无线程、零真实等待（时钟可注入）
# 链接里**故意不含** app_device.c —— 测试自己提供 app_device_sendUp 与
# app_device_writeFrame 两个桩，断言就看这两个记录器
app_modbus_test: Test/app_modbus_test.c $(app_modbus) $(app_serial) $(app_common) $(log)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp
	./$@
	-rm $@

# letterbox 的脱机单测 —— **不需要板子、不需要摄像头**，本机 PC 就能跑。
# 取帧链路里唯一一段「纯数学」就是它，也是最容易写错而看不出来的地方：
# 补边差一行、scale 差一点，检测框就整体偏，**但画面看着完全正常**。
#
# 这条经验项目里已经有过一次：阶段 1/2 的 cv2.resize(img,(640,640)) 因为
# bus.jpg 本来就是 640×640 而从来没被验证过，直到阶段 3 接真摄像头才发现
# 那一步是空转。所以纯逻辑要单独测，不能只靠端到端跑一遍。
#
# 和 app_uart_test 等一样**刻意不加 - 前缀**：用例失败要让 make 直接报错。
# 这个目标只编 ai_letterbox.cpp —— 它刻意不依赖 libjpeg/V4L2/rknn，
# 所以本机没有那些库也能跑。
ai_letterbox_test: Test/ai_letterbox_test.cpp ai/ai_letterbox.cpp ai/ai_capture.h makefile
	$(CXX) -O2 -g -Wall -Wextra -Iai -D_GNU_SOURCE $(filter %.cpp,$^) -o $@
	./$@
	-rm $@

# 守护进程子进程管理的单测 —— 重点钉住「可执行文件不存在」那条路径。
# 保护失效的话，execve 失败会让主循环每 2 秒记一次失败，11 次后 reboot() ——
# 一个可选组件没装就能把板子送进重启循环。不需要 root，本机就能跑。
# 同样刻意不加 - 前缀。
daemon_sub_process_test: Test/daemon_sub_process_test.c $(daemon_sub_process) $(log)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Idaemon
	./$@
	-rm $@

# 线程池边界与回归测试：重点钉住「残留消息队列里的野函数指针」——
# 进程异常退出后队列留在内核里，里面的 Task 是上个进程镜像的地址，
# 新进程取出来就是跳到野地址 → 崩溃 → daemon 重启 → 再崩 → 整机 reboot
app_pool_edge_test: Test/app_pool_edge_test.c $(app_pool) $(log)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp -lpthread -lrt
	./$@
	-rm $@

# ══════════════════════════════════════════════════════════════
#  部署用构建目标
# ══════════════════════════════════════════════════════════════

# ── 本机编译（x86-64，PC 上自测用）─────────────────────────────
# 注意用 $(filter %.c,$^) 而不是 $^：$^ 会把 SRCS 里的 15 个 .h 也喂给 gcc，
# 而 gcc 会把它们当预编译头编译一遍再扔掉 —— 实测白白多花 35% 的编译时间，
# 产物字节完全一样。依赖关系不受影响（头文件改了照样触发重编）。
# 依赖里显式带上 makefile：make 默认**不会**因为 makefile 自身改动而重建目标。
# 少了这一条，改了下面这些 -D 宏或 CFLAGS 之后 make 会说「已是最新」，
# 你跑的还是旧二进制 —— 而且新加的宏在 strings 里查不到，极难往这上面想。
gateway: $(SRCS) makefile
	$(CC) $(CFLAGS) $(VISION_DEF) $(DEVICE_DEF) $(RULES_DEF) $(MODEL_DEF) $(MODEL_HOST_DEF) \
	      $(filter %.c,$^) -o $@ $(IPATHS) $(LLIBS)

# ── PC 自测版：设备路径指到一对 PTY 的从端，用假从站跑通全链路 ──
# 不接 485 硬件、不接真从站，就能看到主站发请求 / 重试 / 解码 / 上报。
#
# ADDRESS 覆盖成 127.0.0.1:9 是必须的：默认地址指向手机热点网段，
# 不在那个网里时 MQTTClient_connect 会**阻塞到 TCP 超时**（分钟级），
# 而它跑在 app_device_init 之前 —— 表现为「进程活着但一行日志都没有」。
# 指到本地必然拒绝的端口就会立刻 ECONNREFUSED，流程继续往下走。
# 上行随后会报「发送消息到 MQTT 服务器失败」—— 那恰好证明帧已经走到了
# app_mqtt_send，正是我们要看的。
gateway-pc: $(SRCS) makefile
	$(CC) $(CFLAGS) $(VISION_DEF) $(RULES_DEF_PC) $(MODEL_DEF) $(MODEL_HOST_DEF) \
	      -DDEVICE_FILE='"/tmp/ttyGW"' -DADDRESS='"tcp://127.0.0.1:9"' \
	      $(filter %.c,$^) -o $@ $(IPATHS) $(LLIBS)

# ── 交叉编译（香橙派 3B / aarch64）─────────────────────────────
# 依赖：sudo apt install gcc-aarch64-linux-gnu
#      sysroot-aarch64/（从板子上 rsync 下来的 /lib /usr/include /usr/lib）
CROSS_CC    := aarch64-linux-gnu-gcc
CROSS_CXX   := aarch64-linux-gnu-g++
CROSS_ROOT  := $(CURDIR)/sysroot-aarch64
CROSS_FLAGS := --sysroot=$(CROSS_ROOT) -g -O0 -Wall
CROSS_LD    := -Wl,-rpath-link=$(CROSS_ROOT)/usr/lib/aarch64-linux-gnu \
               -Wl,-rpath-link=$(CROSS_ROOT)/lib/aarch64-linux-gnu

cross-compile: $(SRCS)
	@test -d $(CROSS_ROOT) || { \
	  echo "✗ 找不到 sysroot: $(CROSS_ROOT)"; \
	  echo "  先在板子上装好依赖，再从 PC 执行 rsync 拉取（见 docs/note.md）"; \
	  exit 1; }
	$(CROSS_CC) $(CROSS_FLAGS) $(VISION_DEF) $(DEVICE_DEF) $(RULES_DEF) $(MODEL_DEF) $(MODEL_HOST_DEF) $(filter %.c,$^) -o gateway-aarch64 $(IPATHS) $(LLIBS) $(CROSS_LD)
	@file gateway-aarch64

# ── 视觉推理进程（**独立可执行文件，不链进 gateway**）────────────────
# 为什么单独一个二进制：方案里「AI 独立成进程」的理由是「librknnrt.so 缺失时
# 不影响 app/ota/version 等子命令」。但如果做成同一个 /usr/bin/gateway 再加个
# argv 分支，-lrknnrt 就是**链在一起**的 —— 动态依赖问题原样存在，
# 只解决了崩溃 / OOM 隔离。独立文件之后，.so 缺失只影响本进程自己。
#
# ⚠️ 依赖 libjpeg 头文件 + librknnrt.so，所以：
#    · 板子上原生编最省事（board 上两个都有 / 能装）
#    · PC 上编要用 gateway-ai-aarch64，且需要 sysroot-aarch64/
#
# ⚠️ 注意 $(filter %.c %.cpp,$^) —— 只写 %.c 的话 .cpp 会被**静默丢掉**，
#    然后报一堆 undefined reference，极容易往「头文件不对」上想。
# ⚠️ Thirdparty/log/log.c 是 **C 代码，不能用 g++ 直接编**：
#    C++ 不允许 void* → FILE* 的隐式转换（log.c:72,79），会直接编不过。
#    所以单独用 $(CC) 编成 .o 再链 —— 这是项目里第一条 .o 规则，
#    因为在此之前所有目标要么是纯 C、要么不掺第三方 C 源码。
AI_BUILD  := build
ai_log_o  := $(AI_BUILD)/ai_log.o

$(ai_log_o): Thirdparty/log/log.c Thirdparty/log/log.h makefile
	@mkdir -p $(AI_BUILD)
	$(CC) -O2 -g -Wall -c $< -o $@ -IThirdparty

# gateway-ai 要读模型槽（路径解析 / 验证后提交），所以得链 model_store.c ——
# 它是 C，连同它依赖的 cJSON 都只能用 $(CC) 编成 .o 再链（理由同 ai_log.o：
# C++ 不允许 void* → FILE* 的隐式转换，g++ 直接编 C 会报错）。
# -lcrypto：model_store 里算 sha256 用 OpenSSL EVP。
model_store_o := $(AI_BUILD)/model_store.o
cjson_o       := $(AI_BUILD)/cjson.o

# ⚠️ 这个 .o 必须和 gateway-ai 拿到**同一个** $(MODEL_DEF)：模型目录是在
#    model_store.c 里编译进去的，少给它就等于 AI 进程去默认目录找模型、
#    而 app 那边用的是覆盖后的目录 —— 现场是"路径解析全空、加载一直失败"，
#    且 `make gateway-ai MODEL_DIR=...` 看起来完全正常（2026-10-14 实测踩到）。
# ⚠️ 另外 MODEL_DIR 是命令行变量、不是文件依赖：改了它 make **不会**重编 .o，
#    要手动 `rm -f build/model_store.o`（同"覆盖头不是 make 依赖"那个坑）。
$(model_store_o): OTA/model_store.c OTA/model_store.h makefile
	@mkdir -p $(AI_BUILD)
	$(CC) -O2 -g -Wall -c $< -o $@ -IThirdparty -IOTA $(MODEL_DEF)

$(cjson_o): Thirdparty/cJSON/cJSON.c Thirdparty/cJSON/cJSON.h makefile
	@mkdir -p $(AI_BUILD)
	$(CC) -O2 -g -Wall -c $< -o $@ -IThirdparty

gateway-ai: $(ai_src) $(ai_hdr) $(ai_log_o) $(model_store_o) $(cjson_o) makefile
	$(CXX) $(AI_FLAGS) $(AI_INC) $(VISION_DEF) $(MODEL_DEF) $(AI_MODEL_DEF) $(filter %.cpp,$^) \
	       $(ai_log_o) $(model_store_o) $(cjson_o) -o $@ \
	       $(IPATHS) $(AI_LIBS) $(AI_LIBPATH) -lcrypto

# ── 结论通道客户端单测（阶段 4）────────────────────────────────
# 自带一个假 app（Unix socket 监听端），不需要板子、摄像头、rknn。
# **刻意不加 - 前缀**：失败要让 make 直接报错。
ai_link_test: Test/ai_link_test.cpp ai/ai_link.cpp ai/ai_link.h $(ai_log_o) makefile
	$(CXX) $(AI_FLAGS) $(filter %.cpp,$^) $(ai_log_o) -o $@ $(IPATHS) -lpthread
	./$@
	-rm $@

gateway-ai-aarch64: $(ai_src) $(ai_hdr) makefile
	@test -d $(CROSS_ROOT) || { \
	  echo "✗ 找不到 sysroot: $(CROSS_ROOT)"; \
	  echo "  先在板子上装好依赖，再从 PC 执行 rsync 拉取（见 docs/note.md）"; \
	  exit 1; }
	$(CROSS_CC) --sysroot=$(CROSS_ROOT) -O2 -g -Wall -c Thirdparty/log/log.c \
	            -o $(AI_BUILD)/ai_log_aarch64.o -IThirdparty
	$(CROSS_CXX) --sysroot=$(CROSS_ROOT) $(AI_FLAGS) $(AI_INC) $(VISION_DEF) \
	             $(MODEL_DEF) $(AI_MODEL_DEF) \
	             $(filter %.cpp,$^) $(AI_BUILD)/ai_log_aarch64.o -o $@ \
	             $(IPATHS) $(AI_LIBS) $(CROSS_LD) $(AI_LIBPATH)
	@file $@

# 所有测试目标和构建目标都是伪目标：它们要么生成同名文件再删掉，要么压根不生成文件。
# 不列进来后果是——目录里恰好有同名文件时，make 会认为它已是最新、直接跳过。
.PHONY: cross-compile clean-gateway \
        log_test cjson_test app_common_test app_message_test mqtt_test \
        app_mqtt_test app_mqtt_retry_test app_pool_test app_buffer_test app_device_test \
        app_uart_test app_device_pty_test app_modbus_test app_buffer_edge_test \
        app_pool_edge_test ota_http_test ota_version_test gateway_test \
        ai_letterbox_test daemon_sub_process_test ai_link_test app_fusion_test app_rules_test app_vision_ipc_test cloud_monitor rules_pub model_pub model_store_test model_ota_test app_model_test
clean-gateway:
	rm -f gateway gateway-aarch64 gateway-ai gateway-ai-aarch64
	
# gcc -I 选项用于指定包含文件（header files）的搜索路径
# $^: 所有依赖
# $@：目标名
# -l: 链接库
# ── 融合判断的脱机单测（阶段 4）────────────────────────────────
# app_fusion.c **零依赖**（不碰 socket/pthread，时钟由调用方注入），
# 所以这个目标只需要它自己 + 日志，PC 上毫秒级跑完。
# 刻意不加 - 前缀：失败要让 make 直接报错。
app_fusion_test: Test/app_fusion_test.c app/app_fusion.c app/app_fusion.h $(log) makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp
	./$@
	-rm $@

# ── 模型槽的脱机单测（阶段 5）──────────────────────────────────
# model_store.c 把"验证模型能不能用"抽成了注入的回调，所以提交/拒绝/回滚的
# 全部分支都能在 PC 上跑 —— 不需要板子、NPU、摄像头，也不需要真模型文件。
# -DMODEL_STORE_DIR 指到 /tmp：这些用例要真的读写文件（原子写是它的一半）。
# -lcrypto：sha256；cJSON：元数据解析。
model_store_test: Test/model_store_test.c $(model_store) $(json) $(log) makefile
	$(CC) $(CFLAGS) -DMODEL_STORE_DIR='"/tmp/gwmodel-test"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -Iapp -IOTA -lcrypto
	./$@
	-rm $@

# ── 模型 OTA 下载侧的脱机单测（阶段 5）──────────────────────────
# 自带假 HTTP 服务器（线程内），因为这里最该测的是"下载不顺利"：
# 截断 / 404 / 超过大小上限。每条失败用例都要断言"当前生效模型一点没变"。
# -DMODEL_OTA_HOSTS=127.0.0.1：用例的假服务器在本地，白名单要放行它。
model_ota_test: Test/model_ota_test.c $(model_ota) $(model_store) $(json) $(log) makefile
	$(CC) $(CFLAGS) -DMODEL_STORE_DIR='"/tmp/gwmodel-ota-test"' \
	      -DMODEL_OTA_HOSTS='"127.0.0.1"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -IOTA -lcurl -lcrypto -lpthread
	./$@
	-rm $@

# ── 模型 OTA 控制面入口的脱机单测（阶段 5）──────────────────────
# 桩掉上行出口与 topic 注册，整条控制面就能在 PC 上跑：
# 解析校验 / 版本门 / 在途互斥 / 邮箱 / 回执重试 / 结果转上行。
app_model_test: Test/app_model_test.c $(app_model) $(model_ota) $(model_store) app/app_mqtt.h $(json) $(log) makefile
	$(CC) $(CFLAGS) -DMODEL_STORE_DIR='"/tmp/gwmodel-app-test"' \
	      -DMODEL_OTA_HOSTS='"127.0.0.1"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -Iapp -IOTA -lcurl -lcrypto -lpthread
	./$@
	-rm $@

# ── 规则远程下发的脱机单测（阶段 4b）────────────────────────────
# app_rules.c 自己不碰 socket/pthread（MQTT 只把字节递进来），
# 所以桩掉「上行出口」和「topic 注册」就能把整条控制面跑一遍：
# 解析/校验/版本门/落盘/换表/回执重试，全在 PC 上，不需要 broker。
# -DGATEWAY_RULES_FILE 指到 /tmp：用例要真的读写文件（持久化是它的一半）。
app_rules_test: Test/app_rules_test.c $(app_rules) $(app_fusion) $(json) $(log) makefile
	$(CC) $(CFLAGS) -DGATEWAY_RULES_FILE='"/tmp/gwrules-test.json"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -Iapp
	./$@
	-rm $@

# ── 视觉接入 + 融合判定的集成测试（阶段 4）───────────────────────
# 假 ai（真实 Unix socket 通信）+ 桩上行/桩快照/注入时钟，
# 不链接真实的 app_device/app_modbus/app_mqtt（那会拖进串口、线程池、网络）。
# -DVISION_TICK_MS=20 把判定周期压到 20ms，整个用例集秒级跑完；
# -DGATEWAY_VISION_SOCK 指到 /tmp，别去动 /run（那是板端部署路径）。
app_vision_ipc_test: Test/app_vision_ipc_test.c $(app_vision) $(app_fusion) $(app_rules) $(app_model) $(model_store) $(model_ota) $(json) $(log) makefile
	$(CC) $(CFLAGS) -DVISION_TICK_MS=20 \
	      -DGATEWAY_VISION_SOCK='"/tmp/gwvision-test.sock"' \
	      -DGATEWAY_RULES_FILE='"/tmp/gwrules-ipc-test.json"' \
	      -DMODEL_STORE_DIR='"/tmp/gwmodel-ipc-test"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -Iapp -IOTA -lpthread -lcurl -lcrypto
	./$@
	-rm $@

# ── 云端视角：订阅上行并把 hex 解回结论（演示/验收用）──────────────
# 回答"真正工作时是什么样"：云端订一个主题，只收到结论。
cloud_monitor: Test/cloud_monitor.c $(json) makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -lpaho-mqtt3c

# ── 云端视角（下行）：发一条模型更新命令（阶段 5）────────────────
# rules_pub 的姊妹。模型这条命令里有 64 位 sha256 和 80 个标签 ——
# 手敲不现实，敲错了还分不清是"命令发错了"还是"网关处理错了"。
# sha256 从文件**现算**，这是最不容易错的做法。
model_pub: Test/model_pub.c $(json) makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -lpaho-mqtt3c -lcrypto

# ── 云端视角（下行）：发一条规则到 remote_to_gateway/rules（阶段 4b）──────
# cloud_monitor 的镜像。规则 JSON 有 9 格，手敲既慢又容易改错地方 ——
# 而验收时要试的失败路径有五六种，每次手敲一个变体实在不现实。
rules_pub: Test/rules_pub.c makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -lpaho-mqtt3c
