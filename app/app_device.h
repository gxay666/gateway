#if !defined(__APP_DEVICE_H)
#define __APP_DEVICE_H
#include "app_message.h"
#include "app_buffer.h"
#include <pthread.h>
/**
 * 设备结构体
 *
 * 带 tag（struct Device）是为了让 on_idle 能在结构体内部引用自身类型 ——
 * 匿名 struct 在闭合括号前没有名字可用
 */
typedef struct Device
{
    char *filename;                        // 设备文件 接收了下游设备发过来数据的文件
    int fd;                                // 文件描述符
    Buffer *up_buffer;                     // 上行缓冲区
    Buffer *down_buffer;                   // 下行缓冲区
    pthread_t read_thread;                 // 读设备数据的线程
    int is_running;                        // 读线程是否运行
    int read_thread_started;               // 读线程是否已成功创建（决定 destroy 要不要 join）
    long last_write_time;                  // 上次写数据的时间
    long last_rx_time;                     // 上次收到数据的时间（0 = 从没收到过）
    int (*post_read)(char *data, int len); // 从设备读取数据后，对数据的处理函数，将数据处理成字符数组消息
    int (*pre_write)(char *data, int len); // 写数据前，对数据的处理函数，将字符数组消息处理成设备需要的格式

    /**
     * 总线互斥锁 —— 半双工总线上同一时刻只能有一个写者
     *
     * 线程池有 5 个 worker，都可能调 app_device_writeFrame()。没有这把锁时
     * 两个 worker 会读到同一个 last_write_time、算出同一个间隔、睡同样长，
     * 然后同时在总线上连发两帧 —— 限流想防的就是这个，而它恰恰防不住。
     * 锁必须把「限流 + 写 + tcdrain」整段包住，否则限流本身也是竞争的。
     *
     * 非递归锁：不要在已持锁的调用路径里再调 app_device_writeFrame()。
     * 需要「写 + 等响应」整个事务独占总线时，用 app_device_writeFrame()
     * 而不是自己再加一层锁（见 app_device.c 里该函数的实现）。
     */
    pthread_mutex_t bus_lock;

    /**
     * 读线程的 poll 超时（毫秒）
     *
     * <=0 → 装钩子时用默认 10ms；没装钩子时忽略该值、直接永久阻塞。
     * 「有钩子才生效」这个优先级是刻意的：只设超时忘装钩子时，读线程
     * 仍会保持改造前的阻塞行为，不会静默变成空转轮询。
     */
    int poll_timeout_ms;

    /**
     * 空闲钩子 —— 只在读线程调用，每次 poll 超时/无数据时触发一次
     *
     * 存在的意义：Modbus 的响应超时判定、t3.5 静默间隔检测都需要一个
     * 「时间在流逝」的回调，而阻塞 read 给不了。
     *
     * 契约（违反会出事）：
     *   - 不许阻塞（它跑在读线程上，卡住就收不到数据了）
     *   - 不许调 tcflush（会吃掉正在到达的响应）
     *   - 不许长期持锁
     *   - 需要计时就用绝对时间（app_common_getCurrentTime），
     *     别用「被调用了几次」来计数 —— 有流量时它被调用得更频繁
     */
    void (*on_idle)(struct Device *device);
} Device;
/**
 * 初始化设备
 */
Device *app_device_init(char *filename);
/**
 * 启动设备的读线程
 */
int app_device_start();
/**
 * 向设备写入一帧（总线互斥 + 限流 + tcdrain，全程持锁）
 * @return 0:成功 -1:失败
 */
int app_device_writeFrame(char *data, int len);
/**
 * 把一帧交给上行链路（写上行缓冲区 + 通知线程池发 MQTT）
 *
 * 协议模块的上行出口 —— send_task_func 是 static，只能从这里走
 * @return 0:成功 -1:失败
 */
int app_device_sendUp(char *buf, int len);

/**
 * 用「连接类型 + id + 文本」发一条上行（组帧 → app_device_sendUp）
 *
 * 给**非 Modbus 来源**的结论用：视觉结论（conn_type 4）、融合结论（5）。
 * Modbus 自己的 send_up() 走的是另一条路（它要带 slave/记录下标），不动它。
 *
 * ⚠️ 整帧上限 APP_BUFFER_MAX_MESSAGE（255）—— app_buffer 的长度头是单字节。
 * @return 0:成功 -1:失败（组帧失败或上行链路失败，帧被丢弃）
 */
int app_device_sendUpFrame(unsigned char conn_type,
                           const unsigned char *id, int id_len,
                           const char *text, int text_len);
/**
 * 销毁设备
 */
void app_device_destroy();
#endif // __APP_DEVICE_H
