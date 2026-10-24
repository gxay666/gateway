#!/bin/sh
# 通用部署脚本：把 gateway + gateway-ai + systemd units 装到本机并启动。
#
# 在板子上以 root 运行：
#   sudo bash Init/deploy.sh [选项]
#
# 支持两种目录布局（脚本会自动识别）：
#   1. 源码树：  <root>/gateway、<root>/gateway-ai、<root>/Init/*、
#                <root>/Test/sim_modbus_slave.py
#   2. 扁平目录：<dir>/gateway、<dir>/gateway-ai、<dir>/*.service|.sh、
#                <dir>/sim_modbus_slave.py
#
# 板端编译（模拟从站）：
#   make -B gateway DEVICE_FILE=/run/gateway-sim/ttyGW
#   make gateway-ai \
#     AI_INC="-I$HOME/jpeg-dev/usr/include -I$HOME/jpeg-dev/usr/include/aarch64-linux-gnu" \
#     AI_LIBPATH="-L$HOME/jpeg-dev/usr/lib/aarch64-linux-gnu"
set -eu

usage() {
    cat <<'USAGE'
用法：sudo bash Init/deploy.sh [选项]

选项：
  --archive-log        把旧的 /root/gateway.log 移到备份目录（默认保留并追加）
  --skip-model-backup  不备份 /root/models（模型目录较大时用）
  --backup-root DIR    备份根目录（默认 /root/gw-backups）
  --model-dir DIR      模型目录（默认 /root/models）
  --force              跳过架构 / 设备路径检查
  -h, --help           显示本帮助

脚本会备份旧二进制/unit/模型，停服务，安装新文件，先起模拟从站再起网关，
最后打印状态、进程树、日志，并在备份目录生成 rollback.sh。
USAGE
}

ARCHIVE_LOG=0
BACKUP_MODELS=1
BACKUP_ROOT=/root/gw-backups
MODEL_DIR=/root/models
FORCE=0

while [ $# -gt 0 ]; do
    case "$1" in
        --archive-log)       ARCHIVE_LOG=1 ;;
        --skip-model-backup) BACKUP_MODELS=0 ;;
        --backup-root)       shift; BACKUP_ROOT=${1:?--backup-root 需要目录} ;;
        --model-dir)         shift; MODEL_DIR=${1:?--model-dir 需要目录} ;;
        --force)             FORCE=1 ;;
        -h|--help)           usage; exit 0 ;;
        *) echo "未知参数：$1（--help 查看用法）" >&2; exit 2 ;;
    esac
    shift
done

die()  { echo "✗ $*" >&2; exit 1; }
warn() { echo "⚠️  $*" >&2; }
say()  { printf '\n== %s ==\n' "$*"; }

[ "$(id -u)" -eq 0 ] || die "需要 root，请用 sudo 运行"
command -v systemctl >/dev/null 2>&1 || die "找不到 systemctl"
[ -d /run/systemd/system ] || die "当前不是 systemd 环境"
case "$MODEL_DIR" in ""|"/") die "MODEL_DIR 不能为空或 /" ;; esac
case "$BACKUP_ROOT" in ""|"/") die "BACKUP_ROOT 不能为空或 /" ;; esac

# ── 定位源码 / unit / 模拟从站脚本 ──────────────────────────────
SELF_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -f "$SELF_DIR/gateway" ] && [ -f "$SELF_DIR/gateway-ai" ]; then
    SRC=$SELF_DIR
elif [ -f "$SELF_DIR/../gateway" ] && [ -f "$SELF_DIR/../gateway-ai" ]; then
    SRC=$(CDPATH= cd -- "$SELF_DIR/.." && pwd)
else
    die "找不到 gateway / gateway-ai（源码树和扁平目录都试过了）"
fi

if [ -f "$SRC/Init/gateway.service" ]; then
    INIT_DIR=$SRC/Init
else
    INIT_DIR=$SRC
fi

if [ -f "$SRC/sim_modbus_slave.py" ]; then
    SIM_PY=$SRC/sim_modbus_slave.py
elif [ -f "$SRC/Test/sim_modbus_slave.py" ]; then
    SIM_PY=$SRC/Test/sim_modbus_slave.py
else
    die "找不到 sim_modbus_slave.py"
fi

for f in gateway gateway-ai; do
    [ -f "$SRC/$f" ] || die "缺少 $SRC/$f"
done
for f in gateway.service gateway-fw-swap.service gateway-fw-swap.sh \
         gateway-sim-slave.service gateway-service-sim-drop-in.conf; do
    [ -f "$INIT_DIR/$f" ] || die "缺少 $INIT_DIR/$f"
done

# ── 架构 / 设备路径检查（防止把 x86 或错路径的二进制装上去）──
if [ "$FORCE" -ne 1 ] && command -v file >/dev/null 2>&1; then
    for b in gateway gateway-ai; do
        DESC=$(file -b "$SRC/$b")
        case "$DESC" in
            *ELF*) ;;
            *) die "$b 不是 ELF：$DESC" ;;
        esac
        case "$DESC" in
            *aarch64*) ;;
            *) die "$b 不是 aarch64：$DESC；确认后再用 --force" ;;
        esac
    done
fi
if [ "$FORCE" -ne 1 ] && command -v strings >/dev/null 2>&1; then
    if ! strings "$SRC/gateway" | grep -q '/run/gateway-sim/ttyGW'; then
        warn "gateway 里没有 /run/gateway-sim/ttyGW；模拟从站场景请确认 DEVICE_FILE 编对了"
    fi
fi

# ── 停服务 ─────────────────────────────────────────────────────
# 先停再备份：模型目录可能正被 gateway-ai / update 写入，
# 运行中 cp 出来的备份可能是不一致的。
say "停止服务"
systemctl stop gateway 2>/dev/null || true
systemctl stop gateway-sim-slave 2>/dev/null || true

# ── 备份 ───────────────────────────────────────────────────────
STAMP=$(date +%Y%m%d-%H%M%S)
BAK=$BACKUP_ROOT/$STAMP
mkdir -p "$BAK"
echo "· 备份目录：$BAK"

backup_file() {
    if [ -e "$1" ]; then
        cp -a "$1" "$BAK/$2"
        echo "  - $1"
    fi
}

backup_file /usr/bin/gateway                                   gateway
backup_file /usr/bin/gateway-ai                                gateway-ai
backup_file /etc/systemd/system/gateway.service                gateway.service
backup_file /etc/systemd/system/gateway-fw-swap.service        gateway-fw-swap.service
backup_file /etc/systemd/system/gateway-sim-slave.service      gateway-sim-slave.service
backup_file /etc/systemd/system/gateway.service.d/sim-slave.conf gateway-service-sim-drop-in.conf
backup_file /etc/init.d/S99gateway                             S99gateway
backup_file /usr/local/sbin/gateway-fw-swap                    gateway-fw-swap

if [ "$BACKUP_MODELS" -eq 1 ] && [ -d "$MODEL_DIR" ]; then
    echo "  - $MODEL_DIR（模型目录）"
    cp -a "$MODEL_DIR" "$BAK/models"
fi

if [ "$ARCHIVE_LOG" -eq 1 ] && [ -f /root/gateway.log ]; then
    mv /root/gateway.log "$BAK/gateway.log"
    echo "  - /root/gateway.log（已归档）"
fi

# ── 清理旧路径 ─────────────────────────────────────────────────
if [ -f /etc/init.d/S99gateway ]; then
    update-rc.d -f S99gateway remove 2>/dev/null || true
    rm -f /etc/init.d/S99gateway
    echo "· 已移除旧的 /etc/init.d/S99gateway（备份在 $BAK/S99gateway）"
fi

# 待安装的 OTA 暂存也要挪走：否则下次开机 fw-swap 会把刚部署的二进制
# 又换回 OTA 暂存的版本（新协议有 gateway / gateway-ai / 清单三组文件）。
for f in gateway.update gateway-ai.update \
         gateway.update.part gateway-ai.update.part \
         gateway.update.manifest gateway.update.manifest.tmp; do
    if [ -e "/root/$f" ]; then
        mv -f "/root/$f" "$BAK/$f"
        echo "· 待安装固件/清单已移到 $BAK/$f（避免覆盖本次部署）"
    fi
done

# ── 安装 ───────────────────────────────────────────────────────
say "安装二进制与 unit"
install -m 755 "$SRC/gateway"                     /usr/bin/gateway
install -m 755 "$SRC/gateway-ai"                  /usr/bin/gateway-ai
install -m 755 "$SIM_PY"                          /usr/local/bin/sim_modbus_slave.py

install -m 644 "$INIT_DIR/gateway.service"         /etc/systemd/system/gateway.service
install -m 644 "$INIT_DIR/gateway-fw-swap.service" /etc/systemd/system/gateway-fw-swap.service
install -m 755 "$INIT_DIR/gateway-fw-swap.sh"      /usr/local/sbin/gateway-fw-swap
install -m 644 "$INIT_DIR/gateway-sim-slave.service" /etc/systemd/system/gateway-sim-slave.service
install -d -m 755 /etc/systemd/system/gateway.service.d
install -m 644 "$INIT_DIR/gateway-service-sim-drop-in.conf" \
        /etc/systemd/system/gateway.service.d/sim-slave.conf
install -d -m 755 "$MODEL_DIR"

systemctl daemon-reload
systemctl enable gateway-sim-slave.service >/dev/null 2>&1 || true
systemctl enable gateway >/dev/null 2>&1 || true

# ── 启动：先模拟从站，再网关 ────────────────────────────────────
say "启动模拟从站"
systemctl restart gateway-sim-slave.service || true
i=0
while [ $i -lt 50 ]; do
    [ -e /run/gateway-sim/ttyGW ] && break
    sleep 0.2
    i=$((i + 1))
done
if [ ! -e /run/gateway-sim/ttyGW ]; then
    systemctl status gateway-sim-slave --no-pager || true
    die "模拟从站没把 /run/gateway-sim/ttyGW 建出来"
fi
echo "· PTY 就绪：/run/gateway-sim/ttyGW -> $(readlink -f /run/gateway-sim/ttyGW 2>/dev/null || echo '?')"

say "启动网关"
systemctl restart gateway || true
i=0
while [ $i -lt 20 ]; do
    systemctl is-active --quiet gateway && break
    sleep 0.5
    i=$((i + 1))
done
if ! systemctl is-active --quiet gateway; then
    systemctl status gateway --no-pager || true
    journalctl -u gateway -n 50 --no-pager || true
    tail -n 40 /root/gateway.log 2>/dev/null || true
    die "gateway 没有进入 active（看上面的状态/日志）"
fi

sleep 1
say "部署结果"
systemctl show gateway -p ActiveState,SubState,MainPID,NRestarts,Type,Restart
printf '  gateway-sim-slave: %s\n' "$(systemctl is-active gateway-sim-slave 2>&1)"
printf '  gateway:           %s\n' "$(systemctl is-active gateway 2>&1)"
printf '  gateway enabled:   %s\n' "$(systemctl is-enabled gateway 2>&1)"
printf '  fw-swap:           %s（ConditionResult=%s）\n' \
       "$(systemctl is-active gateway-fw-swap 2>&1)" \
       "$(systemctl show gateway-fw-swap -p ConditionResult --value 2>/dev/null || echo '?')"
echo "  进程："
ps -eo pid,ppid,etime,args | grep -E '/usr/bin/gateway' | grep -v grep | sed 's/^/    /'

for pat in '^/usr/bin/gateway app$' '^/usr/bin/gateway update$' '^/usr/bin/gateway-ai$'; do
    pgrep -f "$pat" >/dev/null 2>&1 || warn "没有找到进程 $pat"
done

echo
echo "── 网关日志（最近 20 行）──"
tail -n 20 /root/gateway.log 2>/dev/null | sed 's/^/  /' || echo "  （读不了 /root/gateway.log）"

# ── 生成回滚脚本 ───────────────────────────────────────────────
cat > "$BAK/rollback.sh" <<EOF
#!/bin/sh
# 由 Init/deploy.sh 在 $STAMP 自动生成：回滚到本次部署之前。
set -e
systemctl stop gateway gateway-sim-slave 2>/dev/null || true

if [ -f "$BAK/gateway" ]; then
    install -m 755 "$BAK/gateway" /usr/bin/gateway
fi
if [ -f "$BAK/gateway-ai" ]; then
    install -m 755 "$BAK/gateway-ai" /usr/bin/gateway-ai
fi
if [ -f "$BAK/gateway.service" ]; then
    install -m 644 "$BAK/gateway.service" /etc/systemd/system/gateway.service
fi
if [ -f "$BAK/gateway-fw-swap.service" ]; then
    install -m 644 "$BAK/gateway-fw-swap.service" /etc/systemd/system/gateway-fw-swap.service
fi
if [ -f "$BAK/gateway-fw-swap" ]; then
    install -m 755 "$BAK/gateway-fw-swap" /usr/local/sbin/gateway-fw-swap
fi
if [ -f "$BAK/gateway-sim-slave.service" ]; then
    install -m 644 "$BAK/gateway-sim-slave.service" /etc/systemd/system/gateway-sim-slave.service
fi
if [ -f "$BAK/gateway-service-sim-drop-in.conf" ]; then
    install -d -m 755 /etc/systemd/system/gateway.service.d
    install -m 644 "$BAK/gateway-service-sim-drop-in.conf" \\
            /etc/systemd/system/gateway.service.d/sim-slave.conf
fi
if [ -f "$BAK/S99gateway" ]; then
    install -m 755 "$BAK/S99gateway" /etc/init.d/S99gateway
fi

if [ -d "$BAK/models" ]; then
    rm -rf "$MODEL_DIR"
    cp -a "$BAK/models" "$MODEL_DIR"
    echo "已恢复模型目录 $MODEL_DIR"
fi

systemctl daemon-reload
systemctl start gateway-sim-slave 2>/dev/null || true
systemctl start gateway
echo "回滚完成"
EOF
chmod +x "$BAK/rollback.sh"

say "完成"
echo "备份/回滚目录：$BAK"
echo "回滚：sudo bash $BAK/rollback.sh"
