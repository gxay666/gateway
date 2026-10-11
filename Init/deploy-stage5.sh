#!/bin/sh
# 阶段 5 部署：带**模型 OTA**的网关（板端，需要 sudo）
#
# 与 stage4 的区别只有三处：
#   · gateway / gateway-ai 都换新版（两个二进制都要 —— 模型槽是它们共用的）
#   · 建 <模型目录> 并做**首次迁移**（把升级前那个裸 .rknn 纳入槽结构）
#   · 打印自检信息（active 指针 / live 元数据 / 磁盘余量）
#
# 用法：sudo bash ~/gw-deploy/deploy-stage5.sh
set -e

SRC="$(cd "$(dirname "$0")" && pwd)"
STAMP=$(date +%Y%m%d-%H%M)
# 与 makefile 的 MODEL_DIR 是同一个默认值。要改一处，两处都改。
MODEL_DIR=/root/models

echo "═══ 阶段 5 部署（源码目录 $SRC）═══"

# ── 0. 前置检查：别把半成品装上去 ──
for f in gateway gateway-ai sim_modbus_slave.py gateway-sim-slave.service \
         gateway-service-sim-drop-in.conf; do
    if [ ! -f "$SRC/$f" ]; then
        echo "✗ 缺文件：$SRC/$f" >&2
        exit 1
    fi
done

# ⚠️ 模型目录**绝对不能**是 /root/gateway.update 或与它同前缀：
#    Init/S99gateway 是无条件的 —— 只要 .update 存在就 mv 成 /usr/bin/gateway。
#    这个判断放在这里，是因为"顺手把模型放进 /root 就当固件装了"是这阶段最容易踩的坑。
case "$MODEL_DIR" in
    /root/gateway.update*)
        echo "✗ 模型目录不能和固件中转路径 /root/gateway.update 沾边（开机脚本会把它当固件装）" >&2
        exit 1
        ;;
esac

# ── 1. 停服务 + 备份（可回滚）──
echo "· 停服务"
systemctl stop gateway 2>/dev/null || true
systemctl stop gateway-sim-slave 2>/dev/null || true

if [ -f /usr/bin/gateway ]; then
    cp -a /usr/bin/gateway "$HOME/gw-bak-$STAMP"
    echo "· 已备份旧 gateway -> $HOME/gw-bak-$STAMP"
fi
[ -f /usr/bin/gateway-ai ] && cp -a /usr/bin/gateway-ai "$HOME/gw-ai-bak-$STAMP"

# 模型目录整份备份（含槽指针）—— 换模型出问题时这是唯一的退路
if [ -d "$MODEL_DIR" ]; then
    cp -a "$MODEL_DIR" "$HOME/models-bak-$STAMP"
    echo "· 已备份模型目录 -> $HOME/models-bak-$STAMP"
fi

# ── 2. 装二进制与脚本 ──
echo "· 安装 /usr/bin/gateway、/usr/bin/gateway-ai、/usr/local/bin/sim_modbus_slave.py"
install -m 755 "$SRC/gateway" /usr/bin/gateway
install -m 755 "$SRC/gateway-ai" /usr/bin/gateway-ai
install -m 755 "$SRC/sim_modbus_slave.py" /usr/local/bin/sim_modbus_slave.py

# ── 2b. 模型目录（模型从哪来：首次迁移见下面的自检输出）──
install -d -m 755 "$MODEL_DIR"
echo "· 模型目录就绪：$MODEL_DIR"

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
if [ -e /run/gateway-sim/ttyGW ]; then
    echo "  模拟从站就绪：/run/gateway-sim/ttyGW -> $(readlink -f /run/gateway-sim/ttyGW)"
else
    echo "  ⚠️ 模拟从站没就绪（网关会按「无数据」跑，不会崩）"
fi

echo "· 启动网关"
systemctl restart gateway

# ── 5. 结果与自检 ──
sleep 3
echo
echo "═══ 部署结果 ═══"
printf "  %-20s %s\n" "gateway-sim-slave:" "$(systemctl is-active gateway-sim-slave 2>&1)"
printf "  %-20s %s\n" "gateway:" "$(systemctl is-active gateway 2>&1)"

echo "  进程："
ps -eo pid,args --no-headers | grep -E "/usr/bin/gateway" | grep -v grep | sed 's/^/    /'

echo
echo "── 模型槽自检 ──"
if [ -f "$MODEL_DIR/active" ]; then
    STEM=$(cat "$MODEL_DIR/active")
    echo "  active = $STEM"
    if [ -f "$MODEL_DIR/$STEM.meta.json" ]; then
        echo "  元数据：$(cat "$MODEL_DIR/$STEM.meta.json")"
    fi
    ls -la "$MODEL_DIR/$STEM.rknn" 2>/dev/null | sed 's/^/  /'
else
    echo "  还没有 active 指针 —— 可能是干净板子（等云端下发），"
    echo "  或者首次迁移没成功（看日志里的「迁移」相关行）"
fi
echo "  目录内容："
ls -la "$MODEL_DIR" | sed 's/^/    /'
echo "  磁盘余量（模型峰值需要 45～60MB，判据是 Avail ≥ 100MB）："
df -h "$MODEL_DIR" | sed 's/^/    /'

echo
echo "── 网关日志（最近 15 行）──"
tail -15 /root/gateway.log 2>/dev/null | sed 's/^/  /' || echo "  （读不了 /root/gateway.log）"

echo
echo "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"
echo "模型 OTA 怎么用（在 PC 上）："
echo "    make model_pub cloud_monitor"
echo "    ./model_pub push <新的.rknn> <url> <名字> <版本> [标签文件]"
echo "    期望回执：res=queued -> downloaded -> applied（conn_type=7）"
echo "    然后看 conn_type=4/5 的 m= 变成新哈希 —— 那就是换成了"
echo
echo "    回滚：./model_pub rollback"
echo
echo "回滚部署："
echo "    sudo systemctl stop gateway gateway-sim-slave"
echo "    sudo rm -rf $MODEL_DIR && sudo cp -a $HOME/models-bak-$STAMP $MODEL_DIR"
echo "    sudo install -m755 $HOME/gw-bak-$STAMP /usr/bin/gateway"
echo "    sudo install -m755 $HOME/gw-ai-bak-$STAMP /usr/bin/gateway-ai"
echo "    sudo systemctl start gateway gateway-sim-slave"
echo "━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━"
