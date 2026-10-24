CC  := gcc
CXX := g++

log         := Thirdparty/log/log.h Thirdparty/log/log.c
json        := Thirdparty/cJSON/cJSON.h Thirdparty/cJSON/cJSON.c
app_common  := app/app_common.c app/app_common.h
app_message := app/app_message.c app/app_message.h
app_mqtt    := app/app_mqtt.c app/app_mqtt.h
app_pool    := app/app_pool.h app/app_pool.c
app_buffer  := app/app_buffer.h app/app_buffer.c
app_device  := app/app_device.h app/app_device.c
app_uart    := app/app_uart.h app/app_uart.c
app_modbus  := app/app_modbus.h app/app_modbus.c
app_fusion  := app/app_fusion.h app/app_fusion.c
app_vision  := app/app_vision.h app/app_vision.c
app_rules   := app/app_rules.h app/app_rules.c
app_model   := app/app_model.h app/app_model.c
model_store := OTA/model_store.h OTA/model_store.c
model_ota   := OTA/model_ota.h OTA/model_ota.c
ota_http    := OTA/ota_http.c OTA/ota_http.h
ota_version := OTA/ota_version.c OTA/ota_version.h

app_serial         := app/app_serial.c app/app_serial.h
app_runner         := app/app_runner.c app/app_runner.h
daemon_sub_process := daemon/daemon_sub_process.c daemon/daemon_sub_process.h
daemon_runner      := daemon/daemon_runner.c daemon/daemon_runner.h

# ---------- 视觉推理进程 ----------
# ai_letterbox.cpp 不依赖 libjpeg / V4L2 / rknn，其单测可直接在 PC 上运行。
ai_src := ai/ai_main.cpp ai/ai_capture.cpp ai/ai_letterbox.cpp ai/ai_engine.cpp ai/ai_link.cpp
ai_hdr := ai/ai_capture.h ai/ai_engine.h

# -O2 与 gateway 的 -O0 不同：letterbox 和后处理是计算密集循环，-O0 下慢 2~5 倍。
# -fno-exceptions -fno-rtti：嵌入式 C++ 约束，错误用返回值传递。
AI_FLAGS := -O2 -g -Wall -Wextra -fno-exceptions -fno-rtti
AI_LIBS  := -ljpeg -lrknnrt -lm -lpthread

# libjpeg 装在非标准路径时覆盖，例如：
#   make gateway-ai \
#     AI_INC="-I$$HOME/jpeg-dev/usr/include -I$$HOME/jpeg-dev/usr/include/aarch64-linux-gnu" \
#     AI_LIBPATH="-L$$HOME/jpeg-dev/usr/lib/aarch64-linux-gnu"
AI_INC     :=
AI_LIBPATH :=

IPATHS := -IThirdparty -Iapp -IOTA -Idaemon -Iai

# 路径宏统一在此生成，gateway 与 gateway-ai 使用同一份，避免两侧默认值不一致。
# 可用命令行覆盖，例如：
#   make VISION_SOCK=/tmp/vision.sock DEVICE_FILE=/dev/pts/3 gateway
VISION_SOCK ?= /run/gateway-vision.sock
VISION_DEF  := -DGATEWAY_VISION_SOCK='"$(VISION_SOCK)"'

DEVICE_FILE ?= /dev/ttyS3
DEVICE_DEF  := -DDEVICE_FILE='"$(DEVICE_FILE)"'

RULES_FILE ?= /root/gateway-rules.json
RULES_DEF  := -DGATEWAY_RULES_FILE='"$(RULES_FILE)"'

# PC 版默认写到 /tmp：非 root 无法写 /root，落盘失败会导致规则下发一直被拒。
RULES_FILE_PC ?= /tmp/gateway-rules.json
RULES_DEF_PC  := -DGATEWAY_RULES_FILE='"$(RULES_FILE_PC)"'

MODEL_DIR   ?= /root/models
MODEL_HOSTS ?= 192.168.63.181
MODEL_DEF      := -DMODEL_STORE_DIR='"$(MODEL_DIR)"'
MODEL_HOST_DEF := -DMODEL_OTA_HOSTS='"$(MODEL_HOSTS)"'

# 兜底模型路径：仅在模型槽为空时生效。默认值在 ai/ai_main.cpp 的 #if !defined 中，
# 此处只在命令行显式指定时才加 -D。
AI_MODEL_DEF := $(if $(AI_MODEL_DEFAULT),-DAI_MODEL_DEFAULT='"$(AI_MODEL_DEFAULT)"') \
                $(if $(AI_LABELS_DEFAULT),-DAI_LABELS_DEFAULT='"$(AI_LABELS_DEFAULT)"')

# -lpthread -lrt：glibc < 2.34（Debian 11 / Ubuntu 20.04）需显式链接 pthread 与 mq。
LLIBS := -lpaho-mqtt3c -lcurl -lcrypto -lpthread -lrt

# app_uart（AA55 私有分帧）仅作参考实现保留：不进主二进制，由相关单测链接。
OBJS := $(app_common) $(log) $(json) $(app_message) $(app_mqtt) $(app_buffer) \
$(app_pool) $(app_device) $(app_modbus) $(app_fusion) $(app_vision) $(app_rules) $(app_model) \
$(model_store) $(model_ota) $(app_serial) $(app_runner) \
$(ota_http) $(ota_version) $(daemon_sub_process) $(daemon_runner)

SRCS := main.c $(OBJS)

CFLAGS := -g -O0 -Wall

# ---------- 单元测试 ----------
# 早期测试目标带 - 前缀（失败不中断），后续目标失败即报错。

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

# 自带最小 MQTT 3.1.1 假 broker（本地回环），不需要 mosquitto、板子或网络。
# 覆盖：连不上时 init 返回 0、网络后到自动连上、断线重连并重新订阅。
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

# 超长帧必须被丢弃并前进；只返回 -1 而不消费会让帧卡在队首，上行链路永久阻塞。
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

# 分帧单测：半包 / 粘包 / 重同步 / 边界，不接硬件。
app_uart_test: Test/app_uart_test.c $(app_uart) $(app_serial) $(log)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp
	./$@
	-rm $@

# 设备层线程测试：PTY 假从站，覆盖 poll 超时 / 空闲钩子 / 总线互斥 / 限流 / 读错误退避。
# 不链接 app_mqtt.c 和 paho，测试内提供桩。
app_device_pty_test: Test/app_device_pty_test.c $(app_device) $(app_serial) \
                     $(app_uart) $(app_buffer) $(app_pool) $(app_message) \
                     $(app_common) $(log) $(json)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp -lpthread -lrt
	./$@
	-rm $@

# Modbus 协议单测：无串口、无线程、零等待（时钟可注入）。
# 不链接 app_device.c，测试内提供发送和写帧两个桩。
app_modbus_test: Test/app_modbus_test.c $(app_modbus) $(app_serial) $(app_common) $(log)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp
	./$@
	-rm $@

# letterbox 脱机单测：不需要板子和摄像头。
# 补边或 scale 出错时检测框会整体偏移，但画面看起来正常，因此必须单独覆盖。
# 只编译 ai_letterbox.cpp，本机没有 libjpeg / V4L2 / rknn 也能跑。
ai_letterbox_test: Test/ai_letterbox_test.cpp ai/ai_letterbox.cpp ai/ai_capture.h makefile
	$(CXX) -O2 -g -Wall -Wextra -Iai -D_GNU_SOURCE $(filter %.cpp,$^) -o $@
	./$@
	-rm $@

# 子进程管理单测，重点覆盖可执行文件不存在的路径。
# 保护失效时 execve 失败会累计触发 reboot()，一个可选组件缺失即可让板子进入重启循环。
daemon_sub_process_test: Test/daemon_sub_process_test.c $(daemon_sub_process) $(log)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Idaemon
	./$@
	-rm $@

# 前台模式冒烟测试：Type=simple 的前提是“不 fork、不写 pid”。
# EXE_NAME 覆盖成 /bin/true，三个子进程起来就正常退出，不碰板子路径。
daemon_runner_fg_test: Test/daemon_runner_fg_test.c $(daemon_runner) $(daemon_sub_process) $(log) makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Idaemon \
	      -DEXE_NAME='"/bin/true"' -DAI_EXE_NAME='"/bin/true"' \
	      -DPID_FILE='"/tmp/gateway-fg-test.pid"' \
	      -DPID_FILE_FOR_TEST='"/tmp/gateway-fg-test.pid"'
	./$@
	-rm $@

# 线程池边界测试：进程异常退出后，内核消息队列中残留的 Task 持有旧进程的野函数指针。
app_pool_edge_test: Test/app_pool_edge_test.c $(app_pool) $(log)
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp -lpthread -lrt
	./$@
	-rm $@

# ---------- 部署构建 ----------

# 用 filter %.c 过滤掉 .h：把 .h 交给 gcc 会多花约 35% 编译时间，产物不变。
# 依赖 makefile：变量或 CFLAGS 改动时强制重建（make 默认不跟踪 makefile 自身）。
gateway: $(SRCS) makefile
	$(CC) $(CFLAGS) $(VISION_DEF) $(DEVICE_DEF) $(RULES_DEF) $(MODEL_DEF) $(MODEL_HOST_DEF) \
	      $(filter %.c,$^) -o $@ $(IPATHS) $(LLIBS)

# PC 自测版：PTY 从端 + 假从站，不接 485 硬件。
# ADDRESS 指向本地必然拒绝的端口，使 MQTT 连接立即 ECONNREFUSED；
# 默认地址在不可达网段时会阻塞到 TCP 超时，表现为进程无日志。
gateway-pc: $(SRCS) makefile
	$(CC) $(CFLAGS) $(VISION_DEF) $(RULES_DEF_PC) $(MODEL_DEF) $(MODEL_HOST_DEF) \
	      -DDEVICE_FILE='"/tmp/ttyGW"' -DADDRESS='"tcp://127.0.0.1:9"' \
	      $(filter %.c,$^) -o $@ $(IPATHS) $(LLIBS)

# 交叉编译（香橙派 3B / aarch64）
# 依赖 gcc-aarch64-linux-gnu、g++-aarch64-linux-gnu 与 sysroot-aarch64/。
# sysroot 用 make sysroot 从板子拉取（只需要一次）。
CROSS_CC    := aarch64-linux-gnu-gcc
CROSS_CXX   := aarch64-linux-gnu-g++
CROSS_ROOT  := $(CURDIR)/sysroot-aarch64
SYSROOT_HOST     ?= orangepi@192.168.63.108
JPEG_DEV_REMOTE  ?= /home/orangepi/jpeg-dev
CROSS_FLAGS := --sysroot=$(CROSS_ROOT) -g -O0 -Wall
# -L：头文件/库在 sysroot 里的位置；-rpath-link：让链接器能顺着
# libcurl → libssl/libssh/libnghttp2… 找到间接依赖，否则报 undefined reference。
CROSS_LD    := -L$(CROSS_ROOT)/usr/lib/aarch64-linux-gnu \
               -L$(CROSS_ROOT)/lib/aarch64-linux-gnu \
               -L$(CROSS_ROOT)/usr/lib \
               -L$(CROSS_ROOT)/lib \
               -Wl,-rpath-link=$(CROSS_ROOT)/usr/lib/aarch64-linux-gnu \
               -Wl,-rpath-link=$(CROSS_ROOT)/lib/aarch64-linux-gnu

# 从板子拉一份交叉编译用的 sysroot（只需在换板子/升级系统后重做）。
# 排除 mesa 的 dri/（843M，链接完全用不到）；补动态 loader 的符号链接，
# 否则加 -L sysroot/lib 后链接器会找不到 /lib/ld-linux-aarch64.so.1。
sysroot:
	@test ! -e $(CROSS_ROOT) || { \
	  echo "✗ $(CROSS_ROOT) 已存在；要重建先 rm -rf $(CROSS_ROOT)"; exit 1; }
	@command -v rsync >/dev/null 2>&1 || { echo "✗ 需要 rsync"; exit 1; }
	mkdir -p $(CROSS_ROOT)/usr/include $(CROSS_ROOT)/usr/lib/aarch64-linux-gnu
	rsync -a $(SYSROOT_HOST):/usr/include/ $(CROSS_ROOT)/usr/include/
	rsync -a --exclude '/dri/' $(SYSROOT_HOST):/usr/lib/aarch64-linux-gnu/ \
	         $(CROSS_ROOT)/usr/lib/aarch64-linux-gnu/
	rsync -a $(SYSROOT_HOST):/usr/lib/gcc/ $(CROSS_ROOT)/usr/lib/gcc/
	rsync -a $(SYSROOT_HOST):/usr/lib/librknnrt.so $(CROSS_ROOT)/usr/lib/
	rsync -a $(SYSROOT_HOST):$(JPEG_DEV_REMOTE)/usr/include/ $(CROSS_ROOT)/usr/include/
	rsync -a $(SYSROOT_HOST):$(JPEG_DEV_REMOTE)/usr/lib/aarch64-linux-gnu/ \
	         $(CROSS_ROOT)/usr/lib/aarch64-linux-gnu/
	ln -sfn usr/lib $(CROSS_ROOT)/lib
	ln -sfn aarch64-linux-gnu/ld-linux-aarch64.so.1 \
	         $(CROSS_ROOT)/usr/lib/ld-linux-aarch64.so.1
	@echo "sysroot 就绪：$(CROSS_ROOT)"

cross-compile: $(SRCS)
	@test -d $(CROSS_ROOT) || { \
	  echo "找不到 sysroot: $(CROSS_ROOT)"; \
	  echo "先执行 make sysroot（需要能 ssh 到板子）"; \
	  exit 1; }
	@command -v $(firstword $(CROSS_CC)) >/dev/null 2>&1 || { \
	  echo "✗ 缺少 $(CROSS_CC)：sudo apt install gcc-aarch64-linux-gnu"; \
	  exit 1; }
	$(CROSS_CC) $(CROSS_FLAGS) $(VISION_DEF) $(DEVICE_DEF) $(RULES_DEF) $(MODEL_DEF) $(MODEL_HOST_DEF) $(filter %.c,$^) -o gateway-aarch64 $(IPATHS) $(LLIBS) $(CROSS_LD)
	@file gateway-aarch64

# ---------- 视觉推理进程 ----------
# 独立可执行文件，不链接进 gateway：librknnrt.so 缺失时只影响本进程，
# 不影响 app / ota / version 等子命令。
# 注意 $(filter %.c %.cpp,$^) 只保留需要的源文件；漏写 %.cpp 会让 .cpp 被静默丢弃。
AI_BUILD := build
ai_log_o := $(AI_BUILD)/ai_log.o

# log.c 是 C 代码，用 CC 单独编译：g++ 不允许 void* 到 FILE* 的隐式转换。
$(ai_log_o): Thirdparty/log/log.c Thirdparty/log/log.h makefile
	@mkdir -p $(AI_BUILD)
	$(CC) -O2 -g -Wall -c $< -o $@ -IThirdparty

# model_store.c 与 cJSON 同理，也是 C 代码。
model_store_o := $(AI_BUILD)/model_store.o
cjson_o       := $(AI_BUILD)/cjson.o

# model_store.o 必须拿到与 gateway 相同的 $(MODEL_DEF)，否则 AI 进程和 app 使用不同的模型目录。
# MODEL_DIR 是命令行变量而非文件依赖，修改后需手动删除该 .o 才会重编。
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

# 结论通道客户端单测：自带假 app（Unix socket 监听端），不需要板子、摄像头或 rknn。
ai_link_test: Test/ai_link_test.cpp ai/ai_link.cpp ai/ai_link.h $(ai_log_o) makefile
	$(CXX) $(AI_FLAGS) $(filter %.cpp,$^) $(ai_log_o) -o $@ $(IPATHS) -lpthread
	./$@
	-rm $@

# 视觉进程交叉编译，sysroot 检查同 cross-compile。
# log.c / model_store.c / cJSON.c 是 C 代码，用 CROSS_CC 编；
# 漏掉 model_store/cJSON 会在链接阶段报一堆 undefined reference。
gateway-ai-aarch64: $(ai_src) $(ai_hdr) \
                    OTA/model_store.c OTA/model_store.h \
                    Thirdparty/cJSON/cJSON.c Thirdparty/cJSON/cJSON.h makefile
	@test -d $(CROSS_ROOT) || { \
	  echo "找不到 sysroot: $(CROSS_ROOT)"; \
	  echo "先执行 make sysroot（需要能 ssh 到板子）"; \
	  exit 1; }
	@command -v $(firstword $(CROSS_CXX)) >/dev/null 2>&1 || { \
	  echo "✗ 缺少 $(firstword $(CROSS_CXX))：sudo apt install g++-aarch64-linux-gnu"; \
	  exit 1; }
	@mkdir -p $(AI_BUILD)
	$(CROSS_CC) --sysroot=$(CROSS_ROOT) -O2 -g -Wall -c Thirdparty/log/log.c \
	            -o $(AI_BUILD)/ai_log_aarch64.o -IThirdparty
	$(CROSS_CC) --sysroot=$(CROSS_ROOT) -O2 -g -Wall -c OTA/model_store.c \
	            -o $(AI_BUILD)/model_store_aarch64.o -IThirdparty -IOTA $(MODEL_DEF)
	$(CROSS_CC) --sysroot=$(CROSS_ROOT) -O2 -g -Wall -c Thirdparty/cJSON/cJSON.c \
	            -o $(AI_BUILD)/cjson_aarch64.o -IThirdparty
	$(CROSS_CXX) --sysroot=$(CROSS_ROOT) $(AI_FLAGS) $(AI_INC) $(VISION_DEF) \
	             $(MODEL_DEF) $(AI_MODEL_DEF) \
	             $(filter %.cpp,$^) $(AI_BUILD)/ai_log_aarch64.o \
	             $(AI_BUILD)/model_store_aarch64.o $(AI_BUILD)/cjson_aarch64.o \
	             -o $@ $(IPATHS) $(AI_LIBS) $(CROSS_LD) $(AI_LIBPATH) -lcrypto
	@file $@

# ---------- 发布包 ----------
# 交叉编译两个二进制，并生成 OTA 服务端需要的目录结构：
#   build/release/fileinfo.json
#   build/release/download/gateway
#   build/release/download/gateway-ai
# 用法：make release DEVICE_FILE=/run/gateway-sim/ttyGW
RELEASE_DIR   ?= build/release
VERSION_MAJOR := $(shell awk '/^#define VERSION_MAJOR/{print $$3}' OTA/ota_version.h)
VERSION_MINOR := $(shell awk '/^#define VERSION_MINOR/{print $$3}' OTA/ota_version.h)
VERSION_PATCH := $(shell awk '/^#define VERSION_PATCH/{print $$3}' OTA/ota_version.h)

release:
	@echo "== 发布 $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_PATCH)，DEVICE_FILE=$(DEVICE_FILE) =="
	$(MAKE) -B cross-compile DEVICE_FILE="$(DEVICE_FILE)"
	$(MAKE) -B gateway-ai-aarch64
	@mkdir -p $(RELEASE_DIR)/download
	cp gateway-aarch64 $(RELEASE_DIR)/download/gateway
	cp gateway-ai-aarch64 $(RELEASE_DIR)/download/gateway-ai
	@gw_sha=$$(sha1sum $(RELEASE_DIR)/download/gateway | cut -d' ' -f1); \
	 ai_sha=$$(sha1sum $(RELEASE_DIR)/download/gateway-ai | cut -d' ' -f1); \
	 printf '{"major":%s,"minor":%s,"patch":%s,"sha1":"%s","ai_sha1":"%s"}\n' \
	        '$(VERSION_MAJOR)' '$(VERSION_MINOR)' '$(VERSION_PATCH)' \
	        "$$gw_sha" "$$ai_sha" > $(RELEASE_DIR)/fileinfo.json
	@echo "发布目录：$(RELEASE_DIR)"
	@cat $(RELEASE_DIR)/fileinfo.json
	@echo "把 $(RELEASE_DIR) 作为 HTTP 根目录：python3 -m http.server 8000"

# ---------- 板端一键编译 + 部署 ----------
# 在板子的源码树里执行（PC 上会被架构检查挡掉）：
#   make deploy
#
# 编译用当前用户身份跑，只有最后的安装步骤才 sudo —— 源码树里不会留下
# root 属主的 .o / 二进制，整条命令也只需要输入一次密码。
#
# 可覆盖的变量：
#   DEPLOY_DEVICE_FILE  设备路径（默认模拟从站；真串口用 /dev/ttyS3）
#   DEPLOY_ARGS         透传给 Init/deploy.sh，例如 --archive-log
#   JPEG_DEV            libjpeg 头文件根目录（默认 $(HOME)/jpeg-dev）
JPEG_DEV           ?= $(HOME)/jpeg-dev
DEPLOY_DEVICE_FILE ?= /run/gateway-sim/ttyGW
DEPLOY_ARGS        ?=
DEPLOY_AI_INC      := $(if $(wildcard $(JPEG_DEV)/usr/include/jpeglib.h),-I$(JPEG_DEV)/usr/include -I$(JPEG_DEV)/usr/include/aarch64-linux-gnu)
DEPLOY_AI_LIBPATH  := $(if $(wildcard $(JPEG_DEV)/usr/lib/aarch64-linux-gnu),-L$(JPEG_DEV)/usr/lib/aarch64-linux-gnu)

deploy:
	@test "$$(uname -m)" = aarch64 || { \
	  echo "✗ make deploy 只用于板端原生编译（当前 $$(uname -m)）"; \
	  echo "  PC 上请用 make cross-compile / gateway-ai-aarch64 再部署"; \
	  exit 1; }
	@test -f Init/deploy.sh || { echo "✗ 找不到 Init/deploy.sh（要在源码树根目录执行）"; exit 1; }
	@test -f /usr/include/jpeglib.h || test -f "$(JPEG_DEV)/usr/include/jpeglib.h" || { \
	  echo "✗ 缺少 jpeglib.h：装 libjpeg-dev，或把 jpeg 头文件放到 $(JPEG_DEV)"; exit 1; }
	@echo "== [1/3] 编译 gateway（DEVICE_FILE=$(DEPLOY_DEVICE_FILE)）=="
	$(MAKE) -B gateway DEVICE_FILE="$(DEPLOY_DEVICE_FILE)"
	@echo "== [2/3] 编译 gateway-ai =="
	$(MAKE) -B gateway-ai AI_INC="$(DEPLOY_AI_INC)" AI_LIBPATH="$(DEPLOY_AI_LIBPATH)"
	@echo "== [3/3] 安装并启动（需要 sudo 密码）=="
	sudo bash Init/deploy.sh $(DEPLOY_ARGS)

# 所有测试和构建目标均声明为伪目标，避免同名文件导致 make 跳过。
.PHONY: cross-compile sysroot release deploy clean-gateway \
        log_test cjson_test app_common_test app_message_test mqtt_test \
        app_mqtt_test app_mqtt_retry_test app_pool_test app_buffer_test app_device_test \
        app_uart_test app_device_pty_test app_modbus_test app_buffer_edge_test \
        app_pool_edge_test ota_http_test ota_version_test gateway_test \
        ai_letterbox_test daemon_sub_process_test daemon_runner_fg_test ai_link_test app_fusion_test app_rules_test app_vision_ipc_test cloud_monitor rules_pub model_pub model_store_test model_ota_test app_model_test fw_swap_test
clean-gateway:
	rm -f gateway gateway-aarch64 gateway-ai gateway-ai-aarch64

# 固件换装脚本逻辑测试：用环境变量把路径指到临时目录，不需要 root。
fw_swap_test: Init/gateway-fw-swap.sh Test/fw-swap-test.sh makefile
	sh Test/fw-swap-test.sh

# 融合判断单测：app_fusion.c 零依赖（不碰 socket / pthread，时钟由调用方注入）。
app_fusion_test: Test/app_fusion_test.c app/app_fusion.c app/app_fusion.h $(log) makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -Iapp
	./$@
	-rm $@

# 模型槽单测：模型校验通过注入的回调完成，提交 / 拒绝 / 回滚分支均可在 PC 上运行。
# -DMODEL_STORE_DIR 指到 /tmp：用例要真的读写文件（原子写是其中一半）。
model_store_test: Test/model_store_test.c $(model_store) $(json) $(log) makefile
	$(CC) $(CFLAGS) -DMODEL_STORE_DIR='"/tmp/gwmodel-test"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -Iapp -IOTA -lcrypto
	./$@
	-rm $@

# 模型 OTA 下载单测：自带线程内假 HTTP 服务器，覆盖截断 / 404 / 超过大小上限，
# 每条失败用例都断言当前生效模型未变。白名单放行本地假服务器。
model_ota_test: Test/model_ota_test.c $(model_ota) $(model_store) $(json) $(log) makefile
	$(CC) $(CFLAGS) -DMODEL_STORE_DIR='"/tmp/gwmodel-ota-test"' \
	      -DMODEL_OTA_HOSTS='"127.0.0.1"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -IOTA -lcurl -lcrypto -lpthread
	./$@
	-rm $@

# 模型 OTA 控制面单测：桩掉上行出口与 topic 注册，
# 覆盖解析校验 / 版本门 / 在途互斥 / 邮箱 / 回执重试 / 结果转上行。
app_model_test: Test/app_model_test.c $(app_model) $(model_ota) $(model_store) app/app_mqtt.h $(json) $(log) makefile
	$(CC) $(CFLAGS) -DMODEL_STORE_DIR='"/tmp/gwmodel-app-test"' \
	      -DMODEL_OTA_HOSTS='"127.0.0.1"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -Iapp -IOTA -lcurl -lcrypto -lpthread
	./$@
	-rm $@

# 规则下发单测：app_rules.c 不碰 socket / pthread，桩掉上行出口与 topic 注册后，
# 解析 / 校验 / 版本门 / 落盘 / 换表 / 回执重试均可在 PC 上运行，不需要 broker。
app_rules_test: Test/app_rules_test.c $(app_rules) $(app_fusion) $(json) $(log) makefile
	$(CC) $(CFLAGS) -DGATEWAY_RULES_FILE='"/tmp/gwrules-test.json"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -Iapp
	./$@
	-rm $@

# 视觉接入与融合判定集成测试：假 ai（真实 Unix socket）+ 桩上行 / 桩快照 / 注入时钟。
# 不链接 app_device / app_modbus / app_mqtt，避免拖入串口、线程池和网络。
# -DVISION_TICK_MS=20 压缩判定周期；socket 与文件路径指到 /tmp。
app_vision_ipc_test: Test/app_vision_ipc_test.c $(app_vision) $(app_fusion) $(app_rules) $(app_model) $(model_store) $(model_ota) $(json) $(log) makefile
	$(CC) $(CFLAGS) -DVISION_TICK_MS=20 \
	      -DGATEWAY_VISION_SOCK='"/tmp/gwvision-test.sock"' \
	      -DGATEWAY_RULES_FILE='"/tmp/gwrules-ipc-test.json"' \
	      -DMODEL_STORE_DIR='"/tmp/gwmodel-ipc-test"' \
	      $(filter %.c,$^) -o $@ -IThirdparty -Iapp -IOTA -lpthread -lcurl -lcrypto
	./$@
	-rm $@

# 云端视角（上行）：订阅主题并解析结论，演示 / 验收用。
cloud_monitor: Test/cloud_monitor.c $(json) makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -lpaho-mqtt3c

# 云端视角（下行）：发一条模型更新命令。sha256 从文件现算，避免手敲出错。
model_pub: Test/model_pub.c $(json) makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -lpaho-mqtt3c -lcrypto

# 云端视角（下行）：发一条规则到 remote_to_gateway/rules，便于反复验证失败路径。
rules_pub: Test/rules_pub.c makefile
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -IThirdparty -lpaho-mqtt3c
