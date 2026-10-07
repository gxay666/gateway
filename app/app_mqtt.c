/**
 * @file app_mqtt.c
 * @brief MQTT 客户端模块：负责与 MQTT 服务器建立连接、收发消息。
 *
 * 上行：本地设备数据 -> app_mqtt_send() 发布到 TOPIC_PUSH。
 * 下行：服务器下发到 TOPIC_PULL -> msgarrvd() 回调 -> recv_callback 处理。
 */
#include "app_mqtt.h"
#include "MQTTClient.h"
#include "log/log.h"
#include <string.h>

/** @brief 全局 MQTT 客户端句柄 */
static MQTTClient client;
/** @brief 连接参数，初始化为默认值 */
static MQTTClient_connectOptions conn_opts = MQTTClient_connectOptions_initializer;

/** @brief 上层注册的接收消息回调；为 NULL 时收到的消息被丢弃 */
static int (*recv_callback)(char *json) = NULL;

/**
 * @brief 消息送达确认回调（QoS>0 时由 MQTT 库触发）。
 *
 * @param context 用户上下文，此处未使用。
 * @param dt      本次投递的令牌。
 */
static void delivered(void *context, MQTTClient_deliveryToken dt)
{
    log_debug("消息已送达");
}

/**
 * @brief 消息到达回调：收到订阅主题的消息时由 MQTT 库调用。
 *
 * 将消息 payload 交给上层注册的 recv_callback 处理，处理完毕后
 * 释放库分配的消息与主题名内存。
 *
 * @param context  用户上下文，此处未使用。
 * @param topicName 主题名（由库分配，需 MQTTClient_free 释放）。
 * @param topicLen  主题名长度。
 * @param message   到达的消息（需 MQTTClient_freeMessage 释放）。
 * @return int 返回 1 表示消息已被消费（库会移除该消息），返回 0 表示处理失败。
 */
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

/**
 * @brief 连接断开回调：与 MQTT 服务器的连接丢失时由库调用。
 *
 * @param context 用户上下文，此处未使用。
 * @param cause   断开原因描述字符串。
 */
static void connlost(void *context, char *cause)
{
    printf("\nConnection lost\n");
    printf("cause: %s\n", cause);
}

/**
 * @brief 初始化 MQTT 客户端：创建、设置回调、连接服务器并订阅主题。
 *
 * @return int 成功返回 0，任一步骤失败返回 -1（失败时已清理已创建的资源）。
 */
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

/**
 * @brief 关闭 MQTT 客户端：断开连接并销毁客户端句柄。
 */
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

/**
 * @brief 向 MQTT 服务器发布一条消息（发布到 TOPIC_PUSH）。
 *
 * @param json 待发布的消息内容（以 '\0' 结尾的字符串）。
 * @return int 成功返回 0，发布失败返回 -1。
 */
int app_mqtt_send(char *json)
{
    /*
     * MQTT 没连上时，client 已经被 app_mqtt_init 的失败路径 destroy 成 NULL 了。
     * 不挡这一下就是空指针解引用 —— 崩的是**整个网关进程**，而且没有任何
     * 崩溃日志，现场表现是「网关跑一会儿就没了」，根因却在启动时的网络故障。
     *
     * 这个 bug 在 RS485/Modbus 改造前就存在：只要 broker 连不上，
     * 第一帧上行就会打死进程。串口侧收到数据正是触发条件。
     */
    if (client == NULL)
    {
        log_error("MQTT 未连接，丢弃上行消息");
        return -1;
    }
    if (json == NULL)
    {
        log_error("上行消息为空，丢弃");
        return -1;
    }

    /*
     * pubmsg 必须是**每次调用的局部变量**，不能是文件级 static。
     *
     * 线程池是 app_pool_init(5) —— 5 个 worker 都在跑 send_task_func，
     * 所以本函数是真并发。静态共享一份结构体的后果：
     *   - A 刚把 payload 指向自己的 json，B 就把这个指针覆盖掉，
     *     A 的 publishMessage 发出去的是 B 的内容（串消息）
     *   - 更糟的是 A 返回后 free(json)，B 手里的 payload 就成了悬垂指针，
     *     paho 在它上面 memcpy 等于读已释放内存
     *
     * 放栈上就没有共享状态，代价只是一个结构体的初始化。
     *
     * 这里能安全地让调用方在返回后 free(json)：QOS=1，
     * paho 在 publishMessage 返回前会把 payload 拷进自己的重传队列。
     */
    MQTTClient_message pubmsg = MQTTClient_message_initializer;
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

/**
 * @brief 注册接收消息的回调函数。
 *
 * 收到订阅主题的消息时，msgarrvd() 会调用该回调并传入消息 payload。
 * 回调约定：返回 0 表示处理成功，返回非 0 表示处理失败。
 *
 * @param callback 回调函数指针，参数为消息内容字符串。
 */
void app_mqtt_registerRecvCallback(int (*callback)(char *json))
{
    // 注册接收回调函数
    recv_callback = callback;
}