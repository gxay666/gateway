/**
 * @file app_mqtt.c
 * @brief MQTT 客户端模块：负责与 MQTT 服务器建立连接、收发消息。
 *
 * 上行：本地设备数据 -> app_mqtt_send() 发布到 TOPIC_PUSH。
 * 下行：服务器下发 -> msgarrvd() 按 **topic** 查处理器表分发。
 *       TOPIC_PULL（数据面，写下游设备）和 TOPIC_RULES（控制面，规则）
 *       各自注册，互不串台 —— 这就是"两个平面"在代码里的落点。
 *
 * ══════════════════════════════════════════════════════════════════
 *  连接管理：一个专职线程，不是「启动时连一次」
 * ══════════════════════════════════════════════════════════════════
 *
 * 2026-10-10 板端实测暴露的故障：网关是 systemd 开机自启的，**它比网络起得早**。
 * `journalctl -b -o short-monotonic`（单调时钟，不受 NTP 拨表影响）：
 *
 *     [   17.437] systemd[1]: Starting Gateway (MQTT <-> Serial)...
 *     [   17.547] S99gateway[1128]: OK
 *     [   30.932] kernel: wlan0: link becomes ready
 *
 * 服务 17.5 秒就「启动完成」，而 wlan0 31 秒才就绪 —— 差 13 秒。
 * 原实现只在启动时连一次：失败 → client 被 destroy 成 NULL → 再也没人碰它。
 * **一次开机竞态 = 这一整次开机全程离线**，日志里只有一行「连接MQTT服务器失败」，
 * 直到人工重启服务。（而且 systemd 的 After=network-online.target 救不了：
 * 本进程是守护进程 fork 出来的，systemd 管不到它和网卡之间的顺序。）
 *
 * 现在的分工：
 *   · app_mqtt_init()  只做「创建 + 设回调 + 起后台线程」，**连不上不算失败**，
 *                      也不阻塞调用方（原实现的 connect 会阻塞到 TCP 超时，分钟级）
 *   · 重连线程         未连接就 connect + subscribe；失败退避 1→2→4→8→16→30s
 *   · connlost()       只置标志 + 记日志，重连交给上面那个线程（理由见函数内注释）
 *   · app_mqtt_send()  未连接时丢弃 + 计数，不逐条刷日志
 */
#include "app_mqtt.h"
#include "MQTTClient.h"
#include "log/log.h"
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>

/** @brief 全局 MQTT 客户端句柄（只在持有 mqtt_mtx 时读写） */
static MQTTClient client;
/** @brief 连接参数，初始化为默认值 */
static MQTTClient_connectOptions conn_opts = MQTTClient_connectOptions_initializer;

/*
 * ── 下行处理器表（阶段 4b）────────────────────────────────────
 *
 * 按**主题**注册处理器，msgarrvd 查表分发。原来的实现只有"一个回调"，
 * 于是 msgarrvd 拿到 topicName 也只能丢掉 —— 云端发的每条消息都只能
 * 按同一种语义解释（"写到下游设备去"）。控制面（规则）就是这样被挡在门外的。
 *
 * 表很小（下行主题就两个），线性查找足够；**不排序、不做哈希**，
 * 因为可读性比那点查找开销值钱。
 *
 * 独立一把锁，**不复用 mqtt_mtx**：mqtt_mtx 是持锁做连接/发布的重锁，
 * 在它下面跑用户回调会造成锁倒置（回调里若再碰 MQTT 就死锁）。
 */
#define MQTT_MAX_HANDLERS 4

/** 主题名上限：`remote_to_gateway/rules` 才 24 字节，64 很宽松 */
#define MQTT_TOPIC_MAX 64

typedef struct
{
    char topic[MQTT_TOPIC_MAX]; /* 存拷贝 */
    int (*fn)(const char *payload, int len);
} MqttHandler;

static MqttHandler g_handlers[MQTT_MAX_HANDLERS];
static int g_handler_count = 0;
static pthread_mutex_t g_handlers_mtx = PTHREAD_MUTEX_INITIALIZER;

/*
 * ⚠️ 一把锁保护**所有**对 client 的访问 —— 不能省。
 *
 * paho 同步 API 的头文件写得很直白：
 *   "This API is not thread safe however - it is not possible to call it from
 *    multiple threads without synchronization."
 *
 * 本模块的并发访问者有两类：线程池的 5 个 worker 调 app_mqtt_send()，
 * 以及下面这个重连线程。没有这把锁，退避重试期间的一次 publish 就是
 * 「并发使用同一个句柄」—— 和已经修过的 ④ 号缺陷（pubmsg 曾是文件级 static
 * 无锁）同一类问题，只是这次句柄本身是共享的。
 */
static pthread_mutex_t mqtt_mtx = PTHREAD_MUTEX_INITIALIZER;

static pthread_t reconnect_tid;          /**< 连接管理线程 */
static int reconnect_thread_started = 0; /**< pthread_create 成功的标志 */
static volatile int mqtt_stop = 0;       /**< 置 1 让重连线程退出 */
static volatile int mqtt_connected = 0;  /**< connlost 清零、重连线程置 1 */

/** @brief 未连接期间丢弃的上行条数（由 mqtt_mtx 保护，只用于低频告警） */
static unsigned long long dropped_count = 0;

/**
 * @brief 取 broker 地址：环境变量优先，其次编译期 ADDRESS。
 *
 * 环境变量是给**测试和临时换网**用的：Test/app_mqtt_retry_test.c 要绑一个
 * 运行期才知道的端口，编译期宏做不到；换热点网段时也不用重新编译一遍。
 */
static const char *mqtt_address(void)
{
    const char *env = getenv("GATEWAY_MQTT_ADDRESS");
    return (env != NULL && env[0] != '\0') ? env : ADDRESS;
}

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
 * @brief 按主题找处理器。调用者**不要**持有 g_handlers_mtx（内部会加锁取一次）。
 *
 * @return 处理函数；没有注册则返回 NULL
 */
static int (*find_handler(const char *topic, int topic_len))(const char *, int)
{
    int (*fn)(const char *, int) = NULL;
    int i;

    pthread_mutex_lock(&g_handlers_mtx);
    for (i = 0; i < g_handler_count; i++)
    {
        if ((int)strlen(g_handlers[i].topic) == topic_len &&
            strncmp(g_handlers[i].topic, topic, (size_t)topic_len) == 0)
        {
            fn = g_handlers[i].fn;
            break;
        }
    }
    pthread_mutex_unlock(&g_handlers_mtx);
    return fn;
}

/**
 * @brief 消息到达回调：收到订阅主题的消息时由 MQTT 库调用。
 *
 * 按 **topic** 查处理器表分发，然后把裸 payload + 长度交给它 ——
 * payload 不保证 NUL 结尾，长度必须显式传（旧实现把它当 C 字符串，
 * 那是依赖 paho 恰好补了一个 '\0'）。
 *
 * ⚠️ 运行在 **paho 的接收线程**上，处理器里不要做重活（见头文件说明）。
 *
 * @param context  用户上下文，此处未使用。
 * @param topicName 主题名（由库分配，需 MQTTClient_free 释放）。
 * @param topicLen  主题名长度；**为 0 时表示库没有给出长度**，需自己 strlen
 *                  （paho 的行为：某些情况下不填这个字段）。
 * @param message   到达的消息（需 MQTTClient_freeMessage 释放）。
 * @return int 返回 1 表示消息已被消费（库会移除该消息），返回 0 表示处理失败。
 */
static int msgarrvd(void *context, char *topicName, int topicLen,
                    MQTTClient_message *message)
{
    int res = 0;
    int len = topicLen;
    int (*fn)(const char *, int) = NULL;

    if (topicName != NULL)
    {
        if (len <= 0)
        {
            len = (int)strlen(topicName);
        }
        fn = find_handler(topicName, len);
    }

    if (fn != NULL)
    {
        int handled = fn((const char *)message->payload, message->payloadlen);

        /*
         * ⚠️ **无论处理器成功还是拒绝，这里都必须返回 1（已消费）。**
         *
         * 踩过的雷：旧写法是 `res = (handler(...) == 0) ? 1 : 0` ——
         * 处理器**拒绝**一条消息时返回 0（"未消费"），而**这一版 paho
         * 在 messageArrived 返回 0 之后会把后续报文流解析错位**：
         * 实测（Test/paho_return_probe.c，连发 5 条同主题 QoS1 消息）——
         *
         *     返回值=1  → 5 次回调，payload 全对
         *     返回值=0  → **10 次回调，从第 2 次起 payload 全是乱码**
         *
         * 也就是说"一条格式不对的下行消息"能把整条 MQTT 接收通道搞乱，
         * 而 4b 之后规则下行走的是**同一条连接** —— 数据面的一条垃圾消息
         * 会把控制面一起带走。
         *
         * 何况返回 0 的语义本来就是"没消费，请重投"：QoS1 下 broker 会
         * 反复投递同一条**格式错误**的消息 —— 它永远不可能被消费成功，
         * 于是变成一条永久的中毒消息。**拒绝也是一种处理结果**，
         * 该 ACK 就 ACK，处理器是否接受只记日志（见 app_mqtt.h 的回调约定）。
         */
        if (handled != 0)
        {
            log_error("下行处理器拒绝了这条消息（%d 字节），已丢弃不重投",
                      message->payloadlen);
        }
        res = 1;
    }
    else
    {
        /*
         * 没注册处理器的主题：**限流**打日志（否则一个配错的主题能刷爆日志，
         * 这个模块在"每 tick 重试"上已经吃过一次日志洪水的亏）。
         */
        static int warned = 0;

        if (warned < 3 && topicName != NULL)
        {
            warned++;
            log_error("收到没有处理器的主题（丢弃）：%.*s", len, topicName);
        }
    }

    MQTTClient_freeMessage(&message);
    MQTTClient_free(topicName);
    return res;
}

/**
 * @brief 连接断开回调：与 MQTT 服务器的连接丢失时由库调用。
 *
 * ⚠️ 这里**只置标志，不自己重连**。
 *
 * paho 头文件确实为这一处开了例外（MQTTClient.h 的 callbacks 一节：
 * "The only exception to this is the ability to call connect within the
 * connection lost callback, to allow a reconnect"），但那条路覆盖不到本模块
 * 真正踩过的坑：**开机时网络还没就绪，连接从没成功过 —— 根本不会触发 connlost**。
 * 一条统一的后台重连路径同时覆盖「启动时没网」和「连上后被断」两种场景，
 * 也少维护一套状态机。
 *
 * @param context 用户上下文，此处未使用。
 * @param cause   断开原因描述字符串。
 */
static void connlost(void *context, char *cause)
{
    mqtt_connected = 0;
    /* cause 可能是 NULL（板端实测：broker 主动关连接时不带原因），别把日志打成 (null) */
    log_error("MQTT 连接丢失：%s（由重连线程接管）", cause != NULL ? cause : "未提供原因");
}

/* ══════════════════════════════════════════════════════════════════
 *  连接维护
 * ══════════════════════════════════════════════════════════════════ */

/**
 * @brief 退避序列：1 → 2 → 4 → 8 → 16 → 30 → 30 …
 *
 * 和 ai_capture 的摄像头拔插自愈是同一套语义（那边是 1000→2000→…→30000 毫秒）：
 * 都是"外部资源还没就绪"这类正常运维事件，退避重试、永不放弃。
 */
int app_mqtt_nextRetryDelay(int current)
{
    int next;
    if (current < MQTT_RETRY_MIN)
    {
        return MQTT_RETRY_MIN;
    }
    next = current * 2;
    return next > MQTT_RETRY_MAX ? MQTT_RETRY_MAX : next;
}

/**
 * @brief 连接服务器并订阅下行主题（数据面 + 控制面两个）。
 *
 * @note 调用者必须已持有 mqtt_mtx（paho 同步 API 非线程安全）。
 * @return int 成功 0，失败 -1（失败时已把这次连接清干净，可以整体重来）。
 */
static int mqtt_connect_and_subscribe(void)
{
    if (MQTTClient_connect(client, &conn_opts) != MQTTCLIENT_SUCCESS)
    {
        return -1;
    }
    /*
     * 重连之后**必须重新订阅**：conn_opts.cleansession 仍是默认的 1，
     * broker 不替客户端保留订阅，paho 更不会自动恢复。
     * 漏了这一步的现场最误导 ——「上行恢复了，下行永远静默」，
     * 比完全不连更难查，因为它在监控上"看起来是好的"。
     */
    if (MQTTClient_subscribe(client, TOPIC_PULL, QOS) != MQTTCLIENT_SUCCESS)
    {
        log_error("订阅下行主题 %s 失败，本次连接作废重来", TOPIC_PULL);
        MQTTClient_disconnect(client, TIMEOUT);
        return -1;
    }

    /*
     * 控制面主题（规则）。
     *
     * ⚠️ 它失败**不作废连接** —— 与上面那条刻意不对称：
     *    数据面是主业务，订不上就等于没有下行；而规则只是配置通道，
     *    一个 ACL 没放行不该把整条上行一起拖死。
     *    代价写清楚：这种情况下**上行照常、规则永远静默**，
     *    所以这里必须打 error（不能只 debug）。
     */
    if (MQTTClient_subscribe(client, TOPIC_RULES, QOS) != MQTTCLIENT_SUCCESS)
    {
        log_error("订阅规则主题 %s 失败（数据面不受影响，但规则下发收不到）",
                  TOPIC_RULES);
    }
    /* 模型主题同理：它也是配置通道，收不到只影响"换模型"这一件事 */
    if (MQTTClient_subscribe(client, TOPIC_MODEL, QOS) != MQTTCLIENT_SUCCESS)
    {
        log_error("订阅模型主题 %s 失败（数据面不受影响，但模型下发收不到）",
                  TOPIC_MODEL);
    }
    return 0;
}

/**
 * @brief 可中断睡眠：分片睡 100ms，让 app_mqtt_close() 不必等退避睡满 30 秒。
 *
 * @param seconds 期望睡眠时长（秒）
 */
static void mqtt_sleep_interruptible(int seconds)
{
    int i;
    for (i = 0; i < seconds * 10 && !mqtt_stop; i++)
    {
        usleep(100 * 1000);
    }
}

/**
 * @brief 连接管理线程：未连接就尝试，成功清零退避、失败则退避后重试。
 *
 * 这是**唯一**的连接路径 —— 既管「开机时网络还没就绪」，也管「连上之后被断」。
 *
 * @param arg 未使用。
 * @return void* 恒返回 NULL。
 */
static void *mqtt_reconnect_thread(void *arg)
{
    int delay = MQTT_RETRY_MIN;
    unsigned int attempts = 0;
    (void)arg;

    log_info("MQTT 连接管理线程启动（%s，退避 %d→%d 秒封顶）",
             mqtt_address(), MQTT_RETRY_MIN, MQTT_RETRY_MAX);

    while (!mqtt_stop)
    {
        int rc;

        if (mqtt_connected)
        {
            /* 已连接：connlost() 会把标志清零，这里只是近乎零开销的看护 */
            mqtt_sleep_interruptible(1);
            continue;
        }

        pthread_mutex_lock(&mqtt_mtx);
        rc = (client != NULL) ? mqtt_connect_and_subscribe() : -1;
        pthread_mutex_unlock(&mqtt_mtx);

        if (rc == 0)
        {
            mqtt_connected = 1;
            log_info("MQTT 已连接（第 %u 次尝试）", attempts + 1);
            attempts = 0;
            delay = MQTT_RETRY_MIN;
            continue;
        }

        attempts++;
        /*
         * 边沿触发 + 低频心跳：只记第 1 次和之后每 20 次。
         * 断网时串口还在来数据，退避封顶后每 30 秒一条 —— 逐次都记就是
         * 2880 行/天，和这个项目已经踩过的「告警风暴」「每帧一行日志」同一个坑。
         * 20 次 × 30 秒 ≈ 10 分钟一条「仍在重试」的心跳。
         */
        if (attempts == 1 || attempts % 20 == 0)
        {
            log_warn("MQTT 连接失败，%d 秒后重试（已重试 %u 次）", delay, attempts);
        }
        mqtt_sleep_interruptible(delay);
        delay = app_mqtt_nextRetryDelay(delay);
    }

    log_info("MQTT 连接管理线程退出");
    return NULL;
}

/**
 * @brief 初始化 MQTT 客户端：创建、设置回调，然后交给后台线程去连。
 *
 * ⚠️ 这里的语义和 2026-10-10 之前**反过来了**：连不上服务器**不算失败**。
 * 网关是开机自启的，而 wlan0 比它晚 13 秒就绪 —— 把"当时能不能连上"当成
 * 初始化成败，等于让网络启动顺序决定网关这一整次开机的可用性。
 *
 * @return int 成功 0（**包括"暂时连不上"**）；创建客户端 / 起线程失败返回 -1。
 */
int app_mqtt_init()
{
    pthread_mutex_lock(&mqtt_mtx);
    /* 幂等：已经建过就直接返回，避免第二份客户端和第二个线程 */
    if (client != NULL)
    {
        pthread_mutex_unlock(&mqtt_mtx);
        log_debug("MQTT 客户端已存在，跳过重复初始化");
        return 0;
    }

    // 初始化MQTT客户端
    if (MQTTClient_create(&client, mqtt_address(), CLIENTID, MQTTCLIENT_PERSISTENCE_NONE, NULL) != MQTTCLIENT_SUCCESS)
    {
        pthread_mutex_unlock(&mqtt_mtx);
        log_error("创建MQTT客户端失败");
        return -1;
    }
    // 设置回调函数
    if (MQTTClient_setCallbacks(client, NULL, connlost, msgarrvd, delivered) != MQTTCLIENT_SUCCESS)
    {
        log_error("设置回调函数失败");
        MQTTClient_destroy(&client);
        pthread_mutex_unlock(&mqtt_mtx);
        return -1;
    }
    /*
     * paho 默认 connectTimeout = 30 秒，太长：重连线程是**持锁**连接的
     * （paho 非线程安全，见 mqtt_mtx 的注释），这期间 publish 要等这把锁 ——
     * 30 秒的等待会实打实卡住 worker。收到 MQTT_CONNECT_TIMEOUT。
     */
    conn_opts.connectTimeout = MQTT_CONNECT_TIMEOUT;
    pthread_mutex_unlock(&mqtt_mtx);

    mqtt_stop = 0;
    if (pthread_create(&reconnect_tid, NULL, mqtt_reconnect_thread, NULL) != 0)
    {
        log_error("创建 MQTT 重连线程失败：本次运行只能靠重启进程恢复上行");
        return -1;
    }
    reconnect_thread_started = 1;
    log_info("MQTT 客户端已创建（%s），连接与重连由后台线程负责", mqtt_address());
    return 0;
}

/**
 * @brief 关闭 MQTT 客户端：叫停重连线程、断开连接、销毁客户端。可重复调用。
 */
void app_mqtt_close()
{
    mqtt_stop = 1;
    if (reconnect_thread_started)
    {
        /* 必须先 join 再 destroy：否则重连线程可能在 client 被销毁之后碰它 */
        pthread_join(reconnect_tid, NULL);
        reconnect_thread_started = 0;
    }

    pthread_mutex_lock(&mqtt_mtx);
    /*
     * client 可能是 NULL —— app_mqtt_init 的失败路径已经 destroy 过，
     * 那种情况下再把它喂给 paho 就是 API 误用（旧代码这里没有判空）。
     */
    if (client != NULL)
    {
        // 主动 DISCONNECT：不让 broker 等 keepalive 超时才判定我们走了
        MQTTClient_disconnect(client, TIMEOUT);
        MQTTClient_destroy(&client);
    }
    mqtt_connected = 0;
    pthread_mutex_unlock(&mqtt_mtx);
    log_debug("MQTT关闭成功");
}

/**
 * @brief 查询当前连接状态。
 *
 * @return int 1 = 已连接；0 = 未连接（重连线程正在退避重试）
 */
int app_mqtt_isConnected(void)
{
    return mqtt_connected;
}

/**
 * @brief 向 MQTT 服务器发布一条消息（发布到 TOPIC_PUSH）。
 *
 * @param json 待发布的消息内容（以 '\0' 结尾的字符串）。
 * @return int 成功返回 0；未连接或发布失败返回 -1（消息被丢弃，不排队补传）。
 */
int app_mqtt_send(char *json)
{
    int rc;

    if (json == NULL)
    {
        log_error("上行消息为空，丢弃");
        return -1;
    }

    pthread_mutex_lock(&mqtt_mtx);
    /*
     * 未连接时**丢弃 + 计数**，而不是逐条打日志。
     *
     * 串口一直在收数据，断网 10 分钟就是几百条 —— 逐条记会把日志刷满，
     * 真正有用的行被淹没（和告警风暴、每帧一行日志是同一个教训）。
     * 边沿第 1 条 + 之后每 100 条一条心跳，量级就压住了。
     *
     * 另外这一判空**不能省**：client 为 NULL 时喂给 paho 是空指针解引用，
     * 崩的是整个网关进程且没有任何崩溃日志 —— 这个 bug 在 RS485/Modbus
     * 改造前就存在（见 git 历史），现在 client 由初始化失败路径清成 NULL 时
     * 仍然可能出现，所以判空和状态标志一起留着。
     */
    if (!mqtt_connected || client == NULL)
    {
        unsigned long long n;
        dropped_count++;
        n = dropped_count;
        pthread_mutex_unlock(&mqtt_mtx);
        if (n == 1 || n % 100 == 0)
        {
            log_error("MQTT 未连接，已丢弃 %llu 条上行消息", n);
        }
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
    rc = MQTTClient_publishMessage(client, TOPIC_PUSH, &pubmsg, NULL);
    pthread_mutex_unlock(&mqtt_mtx);

    if (rc != MQTTCLIENT_SUCCESS)
    {
        log_error("发布消息失败");
        return -1;
    }
    log_debug("MQTT发布消息成功: %s", json);
    return 0;
}

/**
 * @brief 按主题注册下行消息的处理器。
 *
 * 见头文件里对签名与回调约定的完整说明（payload 不是 C 字符串、
 * 运行在 paho 接收线程上、不要做重活）。
 *
 * 重复注册同一主题 = 覆盖（后注册的生效），不报错 ——
 * 这样"改主意"不用先注销。
 */
int app_mqtt_registerTopicHandler(const char *topic,
                                  int (*callback)(const char *payload, int len))
{
    int i;

    if (topic == NULL || topic[0] == '\0')
    {
        return -1;
    }

    pthread_mutex_lock(&g_handlers_mtx);
    for (i = 0; i < g_handler_count; i++)
    {
        if (strcmp(g_handlers[i].topic, topic) == 0)
        {
            g_handlers[i].fn = callback; /* 覆盖；callback 为 NULL 即注销 */
            pthread_mutex_unlock(&g_handlers_mtx);
            return 0;
        }
    }
    if (g_handler_count >= MQTT_MAX_HANDLERS)
    {
        pthread_mutex_unlock(&g_handlers_mtx);
        log_error("下行处理器表已满（%d），无法注册 %s", MQTT_MAX_HANDLERS, topic);
        return -1;
    }
    /* 存**拷贝**而不是调用方的指针：调用方传什么进来都行，不用背"必须是字面量"的约定 */
    snprintf(g_handlers[g_handler_count].topic,
             sizeof(g_handlers[g_handler_count].topic), "%s", topic);
    g_handlers[g_handler_count].fn = callback;
    g_handler_count++;
    pthread_mutex_unlock(&g_handlers_mtx);
    return 0;
}
