#!/bin/sh
# 固件换装（OTA 的“生效”半步）。
#
# `gateway update` 只负责把新版本下载到 OTA_PATH 并 sync()+reboot()；
# 真正的替换发生在下一次启动、gateway.service 之前。
#
# 由 Init/gateway-fw-swap.service 调用。路径必须和下面三处保持一致：
#   · daemon/daemon_sub_process.h 的 EXE_NAME
#   · OTA/ota_http.h 的 OTA_LOCAL_FILE_PATH
#   · Init/gateway.service 的 ExecStart
#
# 非 systemd 环境可以自行在启动脚本里调用它；不要在 systemd 板子上重复执行。
set -e

EXE_PATH=/usr/bin/gateway
OTA_PATH=/root/gateway.update
OLD_PATH=/root/gateway.old

# 没有待安装的固件：正常退出（systemd 的 ConditionPathExists 也会先挡一次）
[ -f "$OTA_PATH" ] || exit 0

# 首次安装时 EXE_PATH 可能还不存在，不能直接 mv
if [ -f "$EXE_PATH" ]; then
    mv -f "$EXE_PATH" "$OLD_PATH"
fi

mv -f "$OTA_PATH" "$EXE_PATH"
chmod +x "$EXE_PATH"

# 换装完成立即落盘：板子可能在启动后很快掉电，别让 mv 的元数据留在 page cache
sync
