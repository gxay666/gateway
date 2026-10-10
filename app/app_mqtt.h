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

/*
 * ── 连接自愈参数（2026-10-10 加）────────────────────────────────
 * 都用 #ifndef 包住：单测要用 -D 把退避压到秒级以内，否则一个用例要等半分钟。
 */
#ifndef MQTT_CONNECT_TIMEOUT
// 单次连接尝试的上限（秒）。paho 默认 30 秒太长 —— 重连线程是持锁连接的，
// publish 要等这把锁，30 秒会实打实卡住 worker。理由详见 app_mqtt.c。
#define MQTT_CONNECT_TIMEOUT 5
#endif
#ifndef MQTT_RETRY_MIN
#define MQTT_RETRY_MIN 1 // 首次重试的退避（秒）
#endif
#ifndef MQTT_RETRY_MAX
#define MQTT_RETRY_MAX 30 // 退避封顶（秒）
#endif

/**
 *@brief  MQTT初始化：创建客户端 + 启动后台连接/重连线程。
 *
 * ⚠️ **连不上服务器不再算失败**（返回 0），也不再阻塞调用方 ——
 *    开机竞态（网关比 wlan0 早 13 秒起）由后台线程退避重试覆盖。
 *    只有「创建客户端 / 起线程」这种本机故障才返回 -1。
 */
int app_mqtt_init(void);

/**
 * @brief  MQTT关闭：叫停重连线程并断开、销毁客户端。可重复调用。
 */
void app_mqtt_close(void);

/**
 * @brief  MQTT消息发布
 *
 * 未连接时**丢弃并返回 -1**（不阻塞、不重试）—— 上行的语义是"最新状态优先"，
 * 断网期间攒下来的旧数据没有补传价值，补传路径留给阶段 4 的融合结论再设计。
 */
int app_mqtt_send(char *json);

/**
 * @brief  查询当前是否与服务器保持连接。
 * @return int 1 = 已连接；0 = 未连接（重连线程正在退避重试）
 */
int app_mqtt_isConnected(void);

/**
 * @brief  退避序列：1 → 2 → 4 → 8 → 16 → 30 → 30 …（封顶 MQTT_RETRY_MAX）
 *
 * 单独暴露是为了**可单测**（Test/app_mqtt_retry_test.c 逐项钉住），
 * 免得以后有人顺手把增长方式改掉。
 *
 * @param current 当前退避值（秒）
 * @return int 下一次的退避值（秒）
 */
int app_mqtt_nextRetryDelay(int current);

/**
 * @brief 注册接收处理接收到的消息的回调函数
 */
void app_mqtt_registerRecvCallback(int (*callback)(char *json));

#endif /* __APP_MQTT_H */