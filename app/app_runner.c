#include "app_device.h"
#include "unistd.h"
#include "stdlib.h"
#include "app_uart.h"
#include "app_pool.h"
#include "app_mqtt.h"
#include "log/log.h"
#include "signal.h"
#include "app_runner.h"
static int is_running = 1;
static void runner_exit(int sig)
{
    is_running = 0;
}
int app_runner_run()
{
    // 注册终止信号 //ctrl+c kill
    signal(SIGTERM, runner_exit); // kill
    signal(SIGINT, runner_exit);
    // ctrl+c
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
    // 启动设备
    app_device_start();
    // 只要运行标识为真，一直运行着
    while (is_running)
    {
        sleep(1);
    }
    // 释放资源
    app_device_destroy();
    return 0;
}