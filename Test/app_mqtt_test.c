#include "app_mqtt.h"
#include "log/log.h"
#include <unistd.h>
#include <string.h>
int recv_callback(char *json)
{
    log_debug("准备处理接收到的远程数据: %s", json);
}
int main(int argc, char *argv[])
{
    app_mqtt_init();

    app_mqtt_registerRecvCallback(recv_callback);

    app_mqtt_send("{\"name\":\"tom\", \"age\":18}"); // 发送数据
    sleep(50);
    app_mqtt_close();
    return 0;
}