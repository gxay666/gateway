#include "app_device.h"
#include "unistd.h"
#include "stdlib.h"
#include "app_uart.h"
#include "app_pool.h"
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

/** 心跳日志的最小间隔（毫秒） */
#define HEARTBEAT_INTERVAL_MS 10000

/** 上次打心跳日志的时间 */
static long heartbeat_last_log_ms = 0;

/**
 * 空闲钩子：证明读线程还活着，并报告距上次收到数据过了多久
 *
 * 两个作用：
 *   ① 让 poll + on_idle 这条新路径在本次改造中就被真实跑起来，不至于
 *      变成「没人走的新代码」，等 Modbus 阶段才发现问题是坏的
 *   ② 485 现场「对端沉默」和「读线程死了」是两种完全不同的故障，
 *      没有心跳分不出来
 *
 * ⚠️ 它每个 poll 周期（10ms）都会被调用一次，日志必须做时间节流，
 *    否则一秒上百行，把真正有用的信息全冲掉
 */
static void uart_heartbeat(Device *device)
{
    long now = app_common_getCurrentTime();
    // 时钟回拨时 now - last 会变负，当成「刚打过」处理
    if (now >= heartbeat_last_log_ms &&
        now - heartbeat_last_log_ms < HEARTBEAT_INTERVAL_MS)
    {
        return;
    }
    heartbeat_last_log_ms = now;
    if (device->last_rx_time == 0)
    {
        log_debug("读线程存活：本次运行尚未收到任何数据");
    }
    else
    {
        log_debug("读线程存活：距上次收到数据 %ld ms",
                  now - device->last_rx_time);
    }
}

int app_runner_run()
{
    // 注册终止信号 //ctrl+c kill
    signal(SIGTERM, runner_exit); // kill
    signal(SIGINT, runner_exit);  // ctrl+c
    // 日志上锁（必须在起线程之前）
    log_set_lock(log_lock_cb, &log_lock);
    // 初始化设备, 初始化线程池和 mqtt
    app_mqtt_init();
    app_pool_init(5);
    Device *device = app_device_init(DEVICE_FILE);
    if (device == NULL)
    {
        log_error("设备初始化失败: %s", DEVICE_FILE);
        return -1;
    }
    // 初始化串口：配 termios + 装配 post_read / pre_write 钩子
    if (app_uart_init(device) != 0)
    {
        log_error("串口初始化失败: %s", DEVICE_FILE);
        return -1;
    }
    // 装心跳钩子。有没有钩子决定了读线程的行为：
    // 装了 → poll 按 poll_timeout_ms 醒来；没装 → 永久阻塞（改造前的老行为）
    device->on_idle = uart_heartbeat;
    device->poll_timeout_ms = 10;
    // 启动设备
    if (app_device_start() != 0)
    {
        log_error("设备启动失败: %s", DEVICE_FILE);
        return -1;
    }
    // 只要运行标识为真，一直运行着
    while (is_running)
    {
        sleep(1);
    }
    // 释放资源
    app_device_destroy();
    return 0;
}
