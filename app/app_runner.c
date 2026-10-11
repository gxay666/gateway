#include "app_device.h"
#include "unistd.h"
#include "stdlib.h"
#include "app_modbus.h"
#include "app_pool.h"
#include "app_rules.h"
#include "app_model.h"
#include "app_vision.h"
#include "app_mqtt.h"
#include "log/log.h"
#include "signal.h"
#include "app_runner.h"
#include "app_common.h"
static int is_running = 1;
static void runner_exit(int sig)
{
    is_running = 0;
}

/**
 * 日志锁
 *
 * rxi/log 的 L.lock 默认为 NULL，且 log_set_lock() 全项目此前从未被调用 ——
 * 结果是读线程和 5 个 worker 的日志互相穿插成半行。485 上板调试要逐帧对
 * 时序，串行日志会让整场调试白费。必须在起任何线程之前注册。
 */
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

static void log_lock_cb(bool lock, void *udata)
{
    pthread_mutex_t *m = (pthread_mutex_t *)udata;
    if (lock)
    {
        pthread_mutex_lock(m);
    }
    else
    {
        pthread_mutex_unlock(m);
    }
}

/*
 * 注意：这里原来装过一个「读线程心跳」钩子（每 10 秒打一条「读线程存活」）。
 * 现在不能再装了 —— Device 只有 on_idle 一个槽位，Modbus 的状态机就住在里面，
 * 再装一次会把它整个覆盖掉，主站从此不再轮询。
 *
 * 心跳当初要解决的两个问题，现在由 Modbus 自己的日志覆盖：
 *   「对端沉默」→ 超时/重试/判离线都有 log
 *   「读线程死了」→ 请求不再出现，一眼可见
 */

int app_runner_run()
{
    // 注册终止信号 //ctrl+c kill
    signal(SIGTERM, runner_exit); // kill
    signal(SIGINT, runner_exit);  // ctrl+c
    // 日志上锁（必须在起线程之前）
    log_set_lock(log_lock_cb, &log_lock);
    /*
     * 初始化设备, 初始化线程池和 mqtt
     *
     * MQTT 失败**不再致命**：它现在只做「创建客户端 + 起后台连接线程」，
     * 那一刻网络没就绪由后台线程退避重试。所以这里记一条 ERROR 但继续往下走 ——
     * 串口采集才是主链路，不能因为上行不通就不采了。
     * 返回值以前是直接丢掉的，丢掉的后果就是 2026-10-10 那次「开机全程离线
     * 但日志里一句话都没有」。
     */
    if (app_mqtt_init() != 0)
    {
        log_error("MQTT 初始化失败：本次运行上行不可用（不影响串口采集）");
    }
    app_pool_init(5);
    Device *device = app_device_init(DEVICE_FILE);
    if (device == NULL)
    {
        log_error("设备初始化失败: %s", DEVICE_FILE);
        return -1;
    }
    // 初始化 Modbus 主站：配串口 + 校验轮询表 + 装配钩子
    if (app_modbus_init(device) != 0)
    {
        log_error("Modbus 主站初始化失败: %s", DEVICE_FILE);
        return -1;
    }
    // 启动设备
    if (app_device_start() != 0)
    {
        log_error("设备启动失败: %s", DEVICE_FILE);
        return -1;
    }
    /*
     * 控制面：加载持久化规则 + 注册规则主题的处理器（阶段 4b）。
     *
     * 位置有讲究 —— **必须在 app_vision_start() 之前**：
     *   1. 此刻判定线程还不存在，这次换表因此没有任何并发（见 app_rules.h 的线程模型）
     *   2. 规则在第一条融合结论产出之前就已就位，重启后不会先按出厂表误报一条
     * 放在 app_device_start() 之后是因为那时数据面处理器已经注册好，
     * 两个下行主题各自有人管，顺序读起来也更顺。
     */
    if (app_rules_init() != 0)
    {
        log_error("规则主题注册失败：云端下发不了规则（判定按出厂表走）");
    }
    /*
     * 模型 OTA 的控制面入口（阶段 5）。与 app_rules 同理放在这里：
     * 判定线程还没起，注册无并发；命令的排空归判定线程。
     */
    if (app_model_init() != 0)
    {
        log_error("模型主题注册失败：云端下发不了模型（视觉按当前模型继续跑）");
    }

    /*
     * 视觉结论接入 + 融合判断（阶段 4）。
     *
     * 失败**只记日志**：串口采集是网关存在的理由，视觉/融合是加分项 ——
     * socket 建不起来（比如 /run 不可写、路径被占）不该让整个 app 起不来。
     * 而且这种情况下融合判断会按"视觉不可用"处理，仍然如实上报，
     * 不会假装画面里没人（见 app_fusion 的 fail-safe）。
     */
    if (app_vision_start() != 0)
    {
        log_error("视觉/融合通道启动失败：只影响融合结论，串口采集照常");
    }
    // 只要运行标识为真，一直运行着
    while (is_running)
    {
        sleep(1);
    }
    /*
     * ⚠️ 顺序：先停判定线程，再拆上行链路。
     * 判定线程还在跑的时候把 up_buffer / mqtt client 拆掉就是 use-after-free
     * （app_device_destroy 的注释里已经踩过一次同类顺序问题）。
     */
    app_vision_stop();
    // 释放资源
    app_device_destroy();
    /*
     * 主动关闭 MQTT：让 broker 立刻收到 DISCONNECT，而不是等 keepalive
     * 超时才判定我们掉线（守护进程 SIGTERM 重启子进程时，这个差别是
     * 上行数据里一个几十秒的盲区）。顺带把连接管理线程 join 掉。
     */
    app_mqtt_close();
    return 0;
}
