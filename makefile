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
ota_http:= OTA/ota_http.c OTA/ota_http.h
ota_version:= OTA/ota_version.c OTA/ota_version.h

app_serial:= app/app_serial.c app/app_serial.h
app_runner:= app/app_runner.c app/app_runner.h
daemon_sub_process:= daemon/daemon_sub_process.c daemon/daemon_sub_process.h
daemon_runner:= daemon/daemon_runner.c daemon/daemon_runner.h
IPATHS := -IThirdparty -Iapp -IOTA -Idaemon
# -lpthread / -lrt：老 glibc（<2.34，如 Debian 11、Ubuntu 20.04）里 pthread 和
# 消息队列是独立的库，不显式链接会报 undefined reference to pthread_create / mq_open。
# 新 glibc 已合并进 libc，加上也无害。
LLIBS := -lpaho-mqtt3c -lcurl -lcrypto -lpthread -lrt
# 主构建里的协议实现只有 app_modbus（Modbus RTU 主站）。
# app_uart（AA55 私有分帧）已退居「参考实现」：文件保留、单测仍显式链接它
# （app_uart_test / app_device_pty_test），但不再进主二进制 —— 否则会出现
# 「两个协议实现都被编进来，到底哪个在跑」这种没必要的困惑。
OBJS := $(app_common) $(log) $(json) $(app_message) $(app_mqtt) $(app_buffer) \
$(app_pool) $(app_device) $(app_modbus) $(app_serial) $(app_runner) \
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
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ $(IPATHS) $(LLIBS)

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
	$(CC) $(CFLAGS) -DDEVICE_FILE='"/tmp/ttyGW"' -DADDRESS='"tcp://127.0.0.1:9"' \
	      $(filter %.c,$^) -o $@ $(IPATHS) $(LLIBS)

# ── 交叉编译（香橙派 3B / aarch64）─────────────────────────────
# 依赖：sudo apt install gcc-aarch64-linux-gnu
#      sysroot-aarch64/（从板子上 rsync 下来的 /lib /usr/include /usr/lib）
CROSS_CC    := aarch64-linux-gnu-gcc
CROSS_ROOT  := $(CURDIR)/sysroot-aarch64
CROSS_FLAGS := --sysroot=$(CROSS_ROOT) -g -O0 -Wall
CROSS_LD    := -Wl,-rpath-link=$(CROSS_ROOT)/usr/lib/aarch64-linux-gnu \
               -Wl,-rpath-link=$(CROSS_ROOT)/lib/aarch64-linux-gnu

cross-compile: $(SRCS)
	@test -d $(CROSS_ROOT) || { \
	  echo "✗ 找不到 sysroot: $(CROSS_ROOT)"; \
	  echo "  先在板子上装好依赖，再从 PC 执行 rsync 拉取（见 docs/note.md）"; \
	  exit 1; }
	$(CROSS_CC) $(CROSS_FLAGS) $(filter %.c,$^) -o gateway-aarch64 $(IPATHS) $(LLIBS) $(CROSS_LD)
	@file gateway-aarch64

# 所有测试目标和构建目标都是伪目标：它们要么生成同名文件再删掉，要么压根不生成文件。
# 不列进来后果是——目录里恰好有同名文件时，make 会认为它已是最新、直接跳过。
.PHONY: cross-compile clean-gateway \
        log_test cjson_test app_common_test app_message_test mqtt_test \
        app_mqtt_test app_pool_test app_buffer_test app_device_test \
        app_uart_test app_device_pty_test app_modbus_test app_buffer_edge_test \
        app_pool_edge_test ota_http_test ota_version_test gateway_test
clean-gateway:
	rm -f gateway gateway-aarch64
	
# gcc -I 选项用于指定包含文件（header files）的搜索路径
# $^: 所有依赖
# $@：目标名
# -l: 链接库