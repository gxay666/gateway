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
OBJS := $(app_common) $(log) $(json) $(app_message) $(app_mqtt) $(app_buffer) \
$(app_pool) $(app_device) $(app_uart) $(app_serial) $(app_runner) \
$(ota_http) $(ota_version) $(daemon_sub_process) $(daemon_runner)

SRCS := main.c $(OBJS)

CFLAGS := -g -O0 -Wall

log_test: Test/log_Test/log_test.c $(log)
	-$(CC) $^ -o $@ -IThirdparty
	-./$@
	##-rm $@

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
app_device_test: Test/app_device_test.c $(app_device) $(log) $(app_buffer) $(app_pool) $(app_message) $(json) $(app_common) $(app_mqtt) $(app_uart) $(app_serial)
	-$(CC) $^ -o $@ -IThirdparty -Iapp -lpaho-mqtt3c
	-./$@
	-rm $@

# 分帧单元测试：不接硬件就能验证半包 / 粘包 / 重同步 / 边界
# 注：这里刻意不加 - 前缀（其他测试目标都加了）——用例失败时让 make 直接报错，
#     否则 "FAIL 1" 很容易被忽略过去
app_uart_test: Test/app_uart_test.c $(app_uart) $(app_serial) $(log)
	$(CC) $(CFLAGS) $^ -o $@ -IThirdparty -Iapp
	./$@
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
	-$(CC) $^ -o $@ $(IPATHS) $(LLIBS)
	./$@ daemon
	-rm $@

# ══════════════════════════════════════════════════════════════
#  部署用构建目标
# ══════════════════════════════════════════════════════════════

# ── 本机编译（x86-64，PC 上自测用）─────────────────────────────
gateway: $(SRCS)
	$(CC) $(CFLAGS) $^ -o $@ $(IPATHS) $(LLIBS)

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
	$(CROSS_CC) $(CROSS_FLAGS) $^ -o gateway-aarch64 $(IPATHS) $(LLIBS) $(CROSS_LD)
	@file gateway-aarch64

.PHONY: cross-compile clean-gateway app_uart_test app_device_test
clean-gateway:
	rm -f gateway gateway-aarch64
	
# gcc -I 选项用于指定包含文件（header files）的搜索路径
# $^: 所有依赖
# $@：目标名
# -l: 链接库