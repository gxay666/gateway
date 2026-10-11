#!/bin/sh
# 阶段 4 部署：网关 + 视觉进程 + **模拟 Modbus 从站**（板端，需要 sudo）
#
# 与上一版的区别：
#   · /usr/bin/gateway 换成带融合判断的版本（DEVICE_FILE 指向模拟从站）
#   · 新增 gateway-sim-slave.service：模拟从站也要开机自启 ——
#     否则网关开机拿不到数据，连续失败还会触发整机熔断重启
#   · 给 gateway.service 加一个 drop-in：等模拟从站的 PTY 就绪再启动
#
# 用法：sudo bash ~/gw-deploy/deploy-stage4.sh
set -e

SRC="$(cd "$(dirname "$0")" && pwd)"
STAMP=$(date +%Y%m%d-%H%M)

echo "═══ 阶段 4 部署（源码目录 $SRC）═══"

# ── 0. 前置检查：别把半成品装上去 ──
for f in gateway gateway-ai sim_modbus_slave.py gateway-sim-slave.service \
         gateway-service-sim-drop-in.conf; do
    if [ ! -f "$SRC/$f" ]; then
        echo "✗ 缺文件：$SRC/$f" >&2
        exit 1
    fi
done

# ── 1. 停服务 + 备份（可回滚）──
echo "· 停服务"
systemctl stop gateway 2>/dev/null || true
systemctl stop gateway-sim-slave 2>/dev/null || true

if [ -f /usr/bin/gateway ]; then
    cp -a /usr/bin/gateway "$HOME/gw-bak-$STAMP"
    echo "· 已备份旧 gateway -> $HOME/gw-bak-$STAMP"
fi
[ -f /usr/bin/gateway-ai ] && cp -a /usr/bin/gateway-ai "$HOME/gw-ai-bak-$STAMP"

# ── 2. 装二进制与脚本 ──
echo "· 安装 /usr/bin/gateway、/usr/bin/gateway-ai、/usr/local/bin/sim_modbus_slave.py"
install -m 755 "$SRC/gateway" /usr/bin/gateway
install -m 755 "$SRC/gateway-ai" /usr/bin/gateway-ai
install -m 755 "$SRC/sim_modbus_slave.py" /usr/local/bin/sim_modbus_slave.py

# ── 3. 装 unit + drop-in ──
echo "· 安装 systemd 单元"
install -m 644 "$SRC/gateway-sim-slave.service" /etc/systemd/system/gateway-sim-slave.service
mkdir -p /etc/systemd/system/gateway.service.d
install -m 644 "$SRC/gateway-service-sim-drop-in.conf" \
        /etc/systemd/system/gateway.service.d/sim-slave.conf

systemctl daemon-reload
systemctl enable gateway-sim-slave.service >/dev/null 2>&1 || true
systemctl enable gateway >/dev/null 2>&1 || true

# ── 4. 先起模拟从站（等它把 PTY 建出来），再起网关 ──
echo "· 启动模拟从站"
systemctl restart gateway-sim-slave.service
for i in $(seq 1 50); do
    [ -e /run/gateway-sim/ttyGW ] && break
    sleep 0.2
done
if [ ! -e /run/gateway-sim/ttyGW ]; then
    echo "✗ 模拟从站没把 /run/gateway-sim/ttyGW 建出来，先别起网关" >&2
    systemctl status gateway-sim-slave --no-pager | tail -20
    exit 1
fi
echo "  模拟从站就绪：/run/gateway-sim/ttyGW -> $(readlink /run/gateway-sim/ttyGW)"

echo "· 启动网关"
systemctl restart gateway
sleep 5

# ── 5. 结果 ──
echo
echo "═══ 部署结果 ═══"
systemctl is-active gateway-sim-slave | sed 's/^/  gateway-sim-slave: /'
systemctl is-active gateway | sed 's/^/  gateway:           /'
echo "  进程："
ps -eo pid,args | grep -E "/usr/bin/gateway" | grep -v grep | sed 's/^/    /'

echo
echo "── 网关日志（最近 15 行，需要 sudo 读）──"
tail -15 /root/gateway.log 2>/dev/null | sed 's/^/  /' || echo "  （读不到 /root/gateway.log）"

cat <<'TIP'

━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
演示时怎么控制温度（模拟从站）：
    echo 95 | sudo tee /run/gateway-sim/temp     # 拉到 95°C（越限）
    echo 25 | sudo tee /run/gateway-sim/temp     # 回到常温
    sudo rm /run/gateway-sim/temp                # 交回剧本循环（45s 常温/75s 高温）

云端看结论（在 PC 上）：
    make cloud_monitor

回滚：
    sudo systemctl stop gateway gateway-sim-slave
    sudo install -m755 ~/gw-bak-<时间戳> /usr/bin/gateway
    sudo install -m755 ~/gw-ai-bak-<时间戳> /usr/bin/gateway-ai
    sudo rm /etc/systemd/system/gateway.service.d/sim-slave.conf
    sudo systemctl daemon-reload && sudo systemctl start gateway
━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
TIP
