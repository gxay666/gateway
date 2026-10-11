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
#define TOPIC_PULL "remote_to_gateway" // 订阅的主题：**数据面**下行
#endif
/*
 * 控制面下行（阶段 4b）：云端往这里发融合规则。
 *
 * 为什么是**子主题**而不是在 TOPIC_PULL 里加个 "cmd" 字段：
 * MQTT 的订阅是精确匹配的 —— 订了 `remote_to_gateway` **不会**收到
 * `remote_to_gateway/rules`。两个平面因此在 broker 层就分开了，
 * 各自还能单独配 ACL。反过来用同主题加字段，就又回到
 * 「先解析 JSON 才知道该不该处理」——用载荷内容做路由，正是要避免的。
 *
 * ⚠️ 若 broker 配了精确主题 ACL，需要放行这一条；
 *    漏了不会静默：订阅失败会打 error（但**不会**拖垮数据面，见 mqtt_connect_and_subscribe）。
 */
#ifndef TOPIC_RULES
#define TOPIC_RULES TOPIC_PULL "/rules"
#endif
/*
 * 控制面下行（阶段 5）：云端往这里发**模型更新命令**。
 *
 * 注意这条主题上跑的是**命令**，不是模型本身 —— 7.6 MB 的文件走 HTTP，
 * 这条只承载 url + sha256 + 标签（约 1 KB）。"控制面下命令、大文件走 HTTP、
 * 结果用结论里的 m= 哈希确认"，三者分工不同但拼成一条闭环。
 */
#ifndef TOPIC_MODEL
#define TOPIC_MODEL TOPIC_PULL "/model"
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
 * @brief 按主题注册下行消息的处理器（阶段 4b 起，替代原来的单一回调）
 *
 * ⚠️ **处理器拿到的是 `(payload, len)`，不含 topic** —— 这是有意的：
 *    路由在**注册时**按主题就做完了，再把 topic 传进去只会诱发处理者
 *    二次按 topic 分叉，而"按内容分叉"正是这次改造要消灭的东西。
 *    代价：**一个函数不能同时服务两个主题**（要服务就注册两次、写两个函数）。
 *
 * ⚠️ **payload 不是 NUL 结尾的 C 字符串**：MQTT 载荷可以含任意字节，
 *    长度由 len 给出。需要当字符串用请自己拷进缓冲补 '\0'。
 *    （旧签名直接把它当 `char *json` 用，那是靠 paho 恰好会补一个 '\0' —— 不该依赖。）
 *
 * ⚠️ 回调在 **paho 的接收线程**上执行，不持有 mqtt_mtx。**不要在回调里做重活**
 *    （解析、落盘、发网络请求）—— 那是 MQTT 收包的唯一通道，堵住它等于堵住整个下行。
 *    正确做法是拷进自己的邮箱，交给别的线程处理（见 app_rules.c）。
 *
 * ⚠️ **回调的返回值只是"我收下了没有"的汇报，不控制重投**：
 *    返回 0 = 处理成功；非 0 = 拒绝（会被记一条 error 日志，然后**同样丢弃**）。
 *    曾经它不是这样的 —— 旧写法把"拒绝"映射成 paho 的"未消费"，指望 broker 重投；
 *    结果这一版 paho 在 messageArrived 返回 0 之后**会把后续报文流解析错位**
 *    （实测见 Test/paho_return_probe.c），而且 QoS1 下一条格式错误的消息
 *    永远不可能被消费成功，只会被反复重投 —— 变成一条永久的中毒消息。
 *    **对不可信输入，拒绝就是终态。**
 *
 * @param topic    要订阅/关心的主题（与 MQTTClient_subscribe 用的字符串逐字相同）
 * @param callback 处理函数；传 NULL 表示注销该主题
 * @return 0 成功；-1 参数非法或处理者表已满
 */
int app_mqtt_registerTopicHandler(const char *topic,
                                  int (*callback)(const char *payload, int len));

#endif /* __APP_MQTT_H */