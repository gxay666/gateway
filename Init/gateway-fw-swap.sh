#!/bin/sh
# 固件换装（OTA 的“生效”半步）。
#
# `gateway update` 只负责把新版本下载到 .part 并写清单；真正的替换发生在
# 下一次启动、gateway.service 之前。
#
# 清单 /root/gateway.update.manifest 是唯一提交点：
#   gateway      /root/gateway.update      <sha1>
#   gateway-ai   /root/gateway-ai.update   <sha1>
# 清单里的每一项都先校验 SHA1，全部通过才换；任何一项失败就整批放弃。
# 这样不会出现“gateway 换了、gateway-ai 没换”的半套版本。
#
# 没有清单但存在 /root/gateway.update（或 gateway-ai.update）时，
# 走旧版手工暂存流程，方便调试时直接 scp。
#
# 由 Init/gateway-fw-swap.service 调用。路径必须和 OTA/ota_http.h 保持一致。
set -e

# 默认生产路径；环境变量覆盖只用于本地测试。
EXE_PATH=${EXE_PATH:-/usr/bin/gateway}
AI_EXE_PATH=${AI_EXE_PATH:-/usr/bin/gateway-ai}
OTA_PATH=${OTA_PATH:-/root/gateway.update}
AI_OTA_PATH=${AI_OTA_PATH:-/root/gateway-ai.update}
OLD_PATH=${OLD_PATH:-/root/gateway.old}
AI_OLD_PATH=${AI_OLD_PATH:-/root/gateway-ai.old}
MANIFEST=${MANIFEST:-/root/gateway.update.manifest}
GW_PART=${GW_PART:-/root/gateway.update.part}
AI_PART=${AI_PART:-/root/gateway-ai.update.part}

swap_one() {
    src=$1
    dst=$2
    old=$3
    [ -f "$src" ] || return 1
    if [ -f "$dst" ]; then
        mv -f "$dst" "$old"
    fi
    mv -f "$src" "$dst"
    chmod +x "$dst"
}

cleanup_staged() {
    # 校验失败时连最终暂存文件一起删：否则下一轮开机没有清单，
    # 会走 legacy 分支把刚才没通过校验的文件直接换进去。
    rm -f "$MANIFEST" "$GW_PART" "$AI_PART" "$OTA_PATH" "$AI_OTA_PATH"
}

if [ -f "$MANIFEST" ]; then
    # 第一遍只校验，不改任何东西：避免换了一半才发现另一个文件是坏的。
    while read -r name path sha; do
        case "$name" in
            ''|'#'*) continue ;;
            gateway|gateway-ai) ;;
            *)
                echo "升级清单里有未知条目：$name" >&2
                cleanup_staged
                exit 1
                ;;
        esac
        if [ ! -f "$path" ]; then
            echo "升级文件不存在：$path" >&2
            cleanup_staged
            exit 1
        fi
        got=$(sha1sum "$path" | cut -d' ' -f1)
        if [ "$got" != "$sha" ]; then
            echo "升级文件校验失败：$path" >&2
            cleanup_staged
            exit 1
        fi
    done < "$MANIFEST"

    # 第二遍才换装。
    while read -r name path sha; do
        case "$name" in
            ''|'#'*) continue ;;
            gateway)    swap_one "$path" "$EXE_PATH" "$OLD_PATH" ;;
            gateway-ai) swap_one "$path" "$AI_EXE_PATH" "$AI_OLD_PATH" ;;
        esac
    done < "$MANIFEST"

    cleanup_staged
    sync
else
    # 旧版手工暂存：没有清单，有几个换几个。
    swapped=0
    if [ -f "$OTA_PATH" ]; then
        swap_one "$OTA_PATH" "$EXE_PATH" "$OLD_PATH"
        swapped=1
    fi
    if [ -f "$AI_OTA_PATH" ]; then
        swap_one "$AI_OTA_PATH" "$AI_EXE_PATH" "$AI_OLD_PATH"
        swapped=1
    fi
    if [ "$swapped" -eq 1 ]; then
        sync
    fi
fi
