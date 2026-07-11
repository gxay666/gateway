#include "app_device.h"
#include "app_mqtt.h"
#include "app_pool.h"
#include "unistd.h"
int main(int argc, char *argv[])
{
    app_mqtt_init();
    app_pool_init(5);
    app_device_init("/home/gxay/桌面/gateway/test_dev_file");
    app_device_start();
    sleep(10000);
    app_device_destroy();
    return 0;
}