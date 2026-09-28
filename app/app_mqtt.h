#ifndef __APP_MQTT_H
#define __APP_MQTT_H

/*
 * MQTT 服务器地址和端口。
 * 当前：mosquitto 跑在 Windows 主机上，主机和板子都连手机热点（192.168.63.x），
 *       所以填的是主机在热点网段上的地址 —— 热点 IP 由 DHCP 分配，会变。
 * ⚠️ 用 #ifndef 包住，这样 make 时可以 -DADDRESS='"tcp://x.x.x.x:1883"' 覆盖，
 *    换网络环境不用改源码。
 */
#ifndef ADDRESS
#define ADDRESS "tcp://192.168.63.181:1883"
#endif
// 下面几个同样用 #ifndef 包住：裸 #define 会让 make 时的 -D 覆盖静默失效
#ifndef CLIENTID
#define CLIENTID "b253ba38-daf6-4b37-984f-5d8fdc6a1cfb" //  定义客户端的唯一标识符
#endif
#ifndef TOPIC_PULL
#define TOPIC_PULL "remote_to_gateway" // 订阅的主题
#endif
#ifndef TOPIC_PUSH
#define TOPIC_PUSH "gateway_to_remote" // 发送消息的主题
#endif
#ifndef QOS
#define QOS 1 // 至少一次
#endif
#ifndef TIMEOUT
#define TIMEOUT 10000L // 超时时间
#endif

/**
 *@brief  MQTT初始化
 */
int app_mqtt_init(void);

/**
 * @brief  MQTT关闭
 */
void app_mqtt_close(void);

/**
 * @brief  MQTT消息发布
 */
int app_mqtt_send(char *json);

/**
 * @brief 注册接收处理接收到的消息的回调函数
 */
void app_mqtt_registerRecvCallback(int (*callback)(char *json));

#endif /* __APP_MQTT_H */