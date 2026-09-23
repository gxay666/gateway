#include "app_device.h"
#include "app_mqtt.h"
#include "app_pool.h"
#include "app_uart.h"
#include "app_runner.h" /* DEVICE_FILE，别硬编码绝对路径 */
#include "unistd.h"
int main(int argc, char *argv[])
{
    app_mqtt_init();
    app_pool_init(5);
    Device *device = app_device_init(DEVICE_FILE);
    if (device == NULL)
    {
        return -1;
    }
    // 初始化串口
    app_uart_init(device);
    app_device_start();
    sleep(10000);
    return 0;
}