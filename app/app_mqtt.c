#include "app_mqtt.h"
#include "MQTTClient.h"
#include "log/log.h"
#include <string.h>

static MQTTClient_message pubmsg = MQTTClient_message_initializer;

static MQTTClient client;
static MQTTClient_connectOptions conn_opts = MQTTClient_connectOptions_initializer;

static int (*recv_callback)(char *json) = NULL;
static void delivered(void *context, MQTTClient_deliveryToken dt)
{
    log_debug("消息已送达");
}
// 返回0表示消息处理失败，返回1表示消息处理成功
static int msgarrvd(void *context, char *topicName, int topicLen,
                    MQTTClient_message *message)
{
    int res = 0;
    if (recv_callback != NULL)
    {
        res = recv_callback((char *)message->payload) == 0 ? 1 : 0; // recv_callback返回0表示消息处理成功，返回1表示消息处理失败
    }
    MQTTClient_freeMessage(&message);
    MQTTClient_free(topicName);
    return res;
}
static void connlost(void *context, char *cause)
{
    printf("\nConnection lost\n");
    printf("cause: %s\n", cause);
}

int app_mqtt_init()
{
    // 初始化MQTT客户端
    if (MQTTClient_create(&client, ADDRESS, CLIENTID, MQTTCLIENT_PERSISTENCE_NONE, NULL) != MQTTCLIENT_SUCCESS)
    {
        log_error("创建MQTT客户端失败");
        return -1;
    }
    // 设置回调函数
    if (MQTTClient_setCallbacks(client, NULL, connlost, msgarrvd, delivered) != MQTTCLIENT_SUCCESS)
    {
        log_error("设置回调函数失败");
        MQTTClient_destroy(&client);
        return -1;
    }
    // 连接服务器
    if (MQTTClient_connect(client, &conn_opts) != MQTTCLIENT_SUCCESS)
    {
        log_error("连接MQTT服务器失败");
        MQTTClient_destroy(&client);
        return -1;
    }
    // 订阅主题
    if (MQTTClient_subscribe(client, TOPIC_PULL, QOS) != MQTTCLIENT_SUCCESS)
    {
        log_error("订阅主题失败");
        MQTTClient_disconnect(client, TIMEOUT);
        MQTTClient_destroy(&client);
        return -1;
    }
    log_debug("MQTT初始化成功");
    return 0;
}

void app_mqtt_close()
{
    // 断开连接
    if (MQTTClient_disconnect(client, TIMEOUT) != MQTTCLIENT_SUCCESS)
    {
        log_error("断开MQTT连接失败");
    }
    // 销毁客户端
    MQTTClient_destroy(&client);
    log_debug("MQTT关闭成功");
}

int app_mqtt_send(char *json)
{
    // 发布消息
    pubmsg.payload = json;
    pubmsg.payloadlen = strlen(json);
    pubmsg.qos = QOS;
    pubmsg.retained = 0;
    if (MQTTClient_publishMessage(client, TOPIC_PUSH, &pubmsg, NULL) != MQTTCLIENT_SUCCESS)
    {
        log_error("发布消息失败");
        return -1;
    }
    log_debug("MQTT发布消息成功: %s", json);
    return 0;
}

void app_mqtt_registerRecvCallback(int (*callback)(char *json))
{
    // 注册接收回调函数
    recv_callback = callback;
}