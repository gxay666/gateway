/**
 * @file app_device.c
 * @brief 设备接入模块：读写本地设备文件，并与 MQTT 上/下行缓冲区对接。
 *
 * 上行：读线程从设备文件读数据 -> 写入上行缓冲区 -> 线程池发布到 MQTT。
 * 下行：MQTT 回调收到远程消息 -> 写入下行缓冲区 -> 线程池写回设备文件。
 */
#define _GNU_SOURCE
#include "app_device.h"
#include "log/log.h"
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <errno.h>
#include <time.h>
#include <string.h>
#include <termios.h> // tcdrain
#include "app_pool.h"
#include "app_mqtt.h"
#include "app_common.h"

/** @brief 全局设备实例，供本文件内各线程/任务函数共享访问 */
static Device *device;

/** 两次写之间的最小间隔（毫秒） */
#define WRITE_MIN_INTERVAL_MS 200

/**
 * 总线释放 guard（毫秒）
 *
 * tcdrain 只等到「最后一个字节移出 SoC 的移位寄存器」。RS485 自动收发模块
 * 释放 DE 还要靠 RC 延时，那是一段软件看不见的纯模拟时间，从站可能在释放
 * 完成前就开始回 —— 头几个字节就丢了。软件唯一能做的是等一个 guard，
 * 再从这一刻起算响应超时。
 *
 * 初值取 9600 下约 2 个字符时间（1 字符 = 10bit / 9600 = 1.04ms）。
 * 真实值要上板二分确定：让对端收到就用最快速度回帧，把 guard 从 0 往上调
 * 到刚好不丢首字节，把结论记进 docs/note.md。
 */
#define BUS_RELEASE_GUARD_MS 2

/** 读错误日志的限流窗口（毫秒）—— 别让一个拔掉的串口刷满日志 */
#define READ_ERR_LOG_INTERVAL_MS 5000

/** 上次打印读错误日志的时间 */
static long read_err_last_log_ms = 0;

/** 毫秒级睡眠（EINTR 直接忽略，本项目对睡眠精度无要求） */
static void sleep_ms(long ms)
{
    struct timespec ts;
    if (ms <= 0)
    {
        return;
    }
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/**
 * @brief 初始化设备：分配内存、打开设备文件、创建上/下行缓冲区并置默认值。
 *
 * @param filename 设备文件路径。
 * @return Device* 初始化完成的设备实例指针。
 */
Device *app_device_init(char *filename)
{
    // 为设备分配内存
    device = (Device *)malloc(sizeof(Device));
    if (device == NULL)
    {
        log_error("设备实例内存分配失败");
        return NULL;
    }
    // 初始化设备的属性
    device->filename = filename;
    /*
     * O_NONBLOCK：让 open 跳过 tty_port_block_til_ready()。没有 CLOCAL 且
     *   DCD 没接时（uart3-m0 本来就没接 modem 控制线），裸 O_RDWR 会卡在
     *   open 里等载波 —— 而你连 tcsetattr 设 CLOCAL 的机会都没有。
     * O_NOCTTY：不让 ttyS3 变成控制终端，免得换来 SIGHUP，
     *   以及后台进程组调 tcsetattr 时的 SIGTTOU 暂停。
     * 下面紧接着就把 O_NONBLOCK 清掉，所以 VMIN/VTIME 语义不受影响。
     */
    device->fd = open(filename, O_RDWR | O_NOCTTY | O_NONBLOCK);

    if (device->fd == -1)
    {
        log_error("打开设备文件失败: %s", filename);
        free(device);
        device = NULL;
        return NULL;
    }

    // 清掉 O_NONBLOCK：留着它 VMIN/VTIME 会作废，read/write 都返回 EAGAIN，
    // 超时判定也就无从谈起了
    int flags = fcntl(device->fd, F_GETFL);
    if (flags == -1 || fcntl(device->fd, F_SETFL, flags & ~O_NONBLOCK) == -1)
    {
        log_error("清除 O_NONBLOCK 失败: %s", strerror(errno));
        close(device->fd);
        free(device);
        device = NULL;
        return NULL;
    }

    device->up_buffer = app_buffer_init(1024);
    device->down_buffer = app_buffer_init(1024);
    device->is_running = 0;
    device->read_thread_started = 0;
    device->last_write_time = 0;
    device->last_rx_time = 0;
    device->post_read = NULL;
    device->pre_write = NULL;
    device->on_idle = NULL;
    device->poll_timeout_ms = 0;
    pthread_mutex_init(&device->bus_lock, NULL);
    return device;
}
/**
 * @brief 发送消息的任务函数 =》 由线程池线程在分线程执行。
 *
 * 从上行缓冲区取出一帧数据，转换为 JSON 后发布到 MQTT 服务器。
 *
 * @param arg 线程池传入的参数（此处未使用，直接访问全局 device）。
 * @return void* 成功返回 NULL，失败返回 NULL（返回值被线程池丢弃，仅匹配签名）。
 */
/**
 * 发送消息的任务函数 =》 由线程池线程在分线程执行
 */
static void *send_task_func(void *arg)
{
    // Device *device = (Device *)arg;
    // 从上行缓冲区读取一帧数据（也就是字符数组消息）
    // 容器必须给得起 app_buffer 允许的最大帧，否则那一帧会永远读不出来
    char read_buf[APP_BUFFER_MAX_MESSAGE];
    int data_len = app_buffer_read(device->up_buffer, read_buf,
                                   sizeof(read_buf));
    if (data_len == -1)
    {
        log_error("从上行缓冲区读取数据失败");
        return NULL;
    }
    // 将字符数组消息转换为 JSON 消息
    char *json = app_message_charsToJson(read_buf, data_len);
    if (json == NULL)
    {
        log_error("字符数组消息转换为 JSON 消息失败");
        return NULL;
    }
    // 发送消息到 MQTT 服务器
    int result = app_mqtt_send(json);
    if (result == -1)
    {
        log_error("发送消息到 MQTT 服务器失败");
        return NULL;
    }
    log_debug("发送消息到 MQTT 服务器成功: %s", json);
    // 释放内存
    free(json);
    return NULL;
}

/**
 * @brief 把一帧交给上行链路：写上行缓冲区 + 通知线程池发 MQTT。
 *
 * 供 post_read 和 on_idle 两条路径共用 —— 协议模块（如 app_modbus）的响应
 * 是请求触发的，CRC 一校验通过就该立刻上报，不能等下一批总线流量。
 *
 * @note 本函数是唯一能把帧送出去的出口。send_task_func 是 static，
 *       协议模块叫不到它，所以必须从这里走。
 * @return int 0:成功 -1:失败
 */
int app_device_sendUp(char *buf, int len)
{
    if (device == NULL || buf == NULL || len <= 0)
    {
        return -1;
    }
    // 写成功才注册任务 —— 以前不管写没写成都注册，worker 醒来发现缓冲区是空的，
    // 打一行「读缓冲区为空，无法读取数据」，排查串口问题时极具误导性
    if (app_buffer_write(device->up_buffer, buf, len) != 0)
    {
        log_error("写入上行缓冲区失败，丢弃这一帧");
        return -1;
    }
    return app_pool_registerTask(send_task_func, device);
}

int app_device_sendUpFrame(unsigned char conn_type,
                           const unsigned char *id, int id_len,
                           const char *text, int text_len)
{
    /*
     * 缓冲按单条消息上限开：组帧函数会自己判"装不下"并返回 -1，
     * 这样"帧太长"在**组帧那一步**就被拦住，而不是等 app_buffer_write
     * 静默丢掉（那条日志只说"写入失败"，看不出是长度问题）。
     */
    char frame[APP_BUFFER_MAX_MESSAGE];
    int n = app_message_buildFrame(conn_type, id, id_len, text, text_len,
                                   frame, (int)sizeof(frame));
    if (n < 0)
    {
        return -1;
    }
    return app_device_sendUp(frame, n);
}

/**
 * @brief 打印读错误日志，按 READ_ERR_LOG_INTERVAL_MS 限流。
 *
 * 串口被拔掉时 read 会以每轮循环一次的频率失败，不限流会把日志刷爆，
 * 反而看不到真正有用的信息。
 */
static void log_read_error(int len)
{
    long now = app_common_getCurrentTime();
    // 时钟回拨时 now - last 会变负，当成「刚打过」处理，宁可少打不多打
    if (now >= read_err_last_log_ms &&
        now - read_err_last_log_ms < READ_ERR_LOG_INTERVAL_MS)
    {
        return;
    }
    read_err_last_log_ms = now;
    if (len == 0)
    {
        log_error("串口已挂断（read 返回 0），等待设备恢复");
    }
    else
    {
        log_error("读取设备文件失败: %s", strerror(errno));
    }
}

/**
 * @brief 不断读取设备文件的线程函数。
 *
 * 循环从设备文件读取数据，经可选的读后处理后写入上行缓冲区，
 * 并注册线程池任务将数据发布到 MQTT，直到 is_running 被清零。
 *
 * ⚠️ post_read 一次调用最多只切出一帧（分帧器自己有半包缓冲），
 *    所以拿到一帧后要用 post_read(buffer, 0) 把残留缓冲里的帧一次榨干 ——
 *    否则剩下的帧要等下一次 read() 才处理，而 VMIN=1 的 read() 会一直阻塞，
 *    问答式设备就会永久卡住。
 *
 * ⚠️ poll 的作用是「让时间流逝可见」：没装 on_idle 时它阻塞（-1），
 *    行为与改造前的裸 read 完全一致；装了钩子才按 poll_timeout_ms 醒来，
 *    把「空闲」这件事交给钩子去做超时判定。
 *
 * @param arg 线程参数（此处未使用）。
 * @return void* 恒返回 NULL。
 */
static void *read_thread_func(void *arg)
{
    // fd 只在启动时取一次：destroy 会先 join 本线程再 close(fd)，
    // 顺序保证了这里不会监视到一个已经被回收、又被别人复用的 fd 号
    struct pollfd pfd;
    pfd.fd = device->fd;
    pfd.events = POLLIN; // 监视读事件

    while (device->is_running)
    {
        // 每轮重新读 poll_timeout_ms，不缓存到循环外 ——
        // 钩子可以在等响应时调小它、空闲时调回，白送一个动态 tick 能力
        int tmo; // 本轮 poll 的超时时间（毫秒）
        int pr;  // poll 返回值暂存

        if (device->on_idle == NULL)
        {
            tmo = -1; // 没钩子：保持改造前的永久阻塞行为
        }
        else
        {
            tmo = (device->poll_timeout_ms > 0) ? device->poll_timeout_ms : 10;
        }
        //&pfd, 1, tmo：监视一个 fd，监听数组首地址&pfd，超时时间 tmo 毫秒
        // 等待设备 fd 可读，最多 tmo 毫秒
        pr = poll(&pfd, 1, tmo);

        // poll 成功但 fd 被判定无效
        if (pr > 0 && (pfd.revents & POLLNVAL))
        {
            log_error("poll 报告 fd 无效，读线程退出");
            break;
        }
        // POLLERR / POLLHUP 不在这里处理：挂断时内核缓冲里可能还有数据要
        // 排空。交给下面的 read 去决定 —— read 会返回 0 或 -1，走退避路径

        // poll 返回正数：有事件发生（可能是数据、错误、挂断）
        if (pr > 0)
        {
            // 读取设备文件
            char buffer[128];
            int len = read(device->fd, buffer, sizeof(buffer));

            if (len > 0)
            {
                // 给心跳钩子用：区分「对端沉默」和「读线程死了」
                device->last_rx_time = app_common_getCurrentTime();
                char *hex = app_common_charsToHexstr(buffer, len);
                log_debug("从设备收到 %d 字节: %s", len, hex ? hex : "?");
                free(hex);

                // 对读取的设备数据进行读后处理
                if (device->post_read)
                {
                    len = device->post_read(buffer, len);
                    // 把残留缓冲里已经完整的帧一次榨干
                    while (len > 0)
                    {
                        // 将读取的数据写入到上行缓冲区
                        app_device_sendUp(buffer, len);
                        // 0 = 没有新字节，只是从残留缓冲里再取一帧
                        len = device->post_read(buffer, 0);
                    }
                }
                else
                {
                    // 没装配钩子：原样转发
                    app_device_sendUp(buffer, len);
                }
            }
            else if (len < 0 && errno == EINTR)
            {
                // 被信号打断，不是错误，也不该背退避，直接进下一轮
            }
            else if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                // VMIN=1 下不该出现。出现了说明 termios 被改成非阻塞了，
                // 那会让本函数变成忙等，所以也退避一下
                sleep_ms(READ_ERR_LOG_INTERVAL_MS);
            }
            else
            {
                /*
                 * len == 0（挂断）和 len < 0 的真错误（EIO/ENXIO/EBADF）走这里。
                 *
                 * ⚠️ 以前这两种情况两个分支都进不去，while 立刻下一轮 ——
                 *    读线程空转打满一个核。拔掉 USB 转接板就是这条路。
                 *
                 * 选择「退避 + 继续」而不是 break：串口/USB 适配器拔插后
                 * 能自愈，代价只是 5Hz 的无害循环
                 */
                log_read_error(len);
                sleep_ms(200);
            }
        }
        else if (pr < 0 && errno != EINTR)
        {
            // EBADF / EINVAL 之类。poll 属于「即使带 SA_RESTART 也不会自动
            // 重启」的系统调用，EINTR 已在上面排除；其余错误退避防自旋
            log_error("poll 失败: %s", strerror(errno));
            sleep_ms(200);
        }

        // ── tick：本轮迭代的收尾，所有分支的共同出口 ──
        // 放在这里而不是 read 之前：否则响应已经在分帧缓冲里躺着了，
        // 超时却先触发。也不能放进 len>0 分支内，否则空闲时钩子永不触发
        if (device->on_idle != NULL)
        {
            device->on_idle(device);
        }
    }
    return NULL;
}

/**
 * @brief 向设备写入一帧：总线互斥 + 限流 + 写全 + tcdrain + 释放 guard。
 *
 * 半双工总线（RS485）上同一时刻只能有一个驱动器，所以整段必须原子。
 *
 * 锁为什么在这一层而不是 write_task_func 里：Modbus 阶段的事务是
 * 「清 RX → 写 → 等响应」，write 只是中间一步，锁必须能被更外层持有。
 *
 * @param data 待写入的字节
 * @param len  字节数
 * @return int 0:成功 -1:失败
 */
int app_device_writeFrame(char *data, int len)
{
    int written;
    int ret = -1;

    if (device == NULL || data == NULL || len <= 0)
    {
        return -1;
    }

    pthread_mutex_lock(&device->bus_lock);

    // ① 限流必须在锁内。放锁外的话两个 worker 会读到同一个
    //    last_write_time、算出同一个间隔、睡同样长，然后同时在总线上
    //    连发两帧 —— 限流想防的就是这个，而它恰恰防不住
    long distance = app_common_getCurrentTime() - device->last_write_time;
    if (distance < 0)
    {
        distance = 0; // 时钟回拨保护：gettimeofday 不是单调时钟
    }
    if (distance < WRITE_MIN_INTERVAL_MS)
    {
        sleep_ms(WRITE_MIN_INTERVAL_MS - distance);
    }

    // ② 写全。短写要续写 —— 以前把短写直接当失败丢，结果是半帧留在
    //    485 总线上，从站按不完整帧解析，整条链路从此错位。
    //    有了排他锁，「续写」是安全的：没有第二个写者能插进来
    written = 0;
    while (written < len)
    {
        int n = write(device->fd, data + written, len - written);
        if (n > 0)
        {
            written += n;
            continue;
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        log_error("向设备文件写入数据失败: %s", strerror(errno));
        goto unlock;
    }

    // ③ tcdrain：write() 返回只代表字节进了内核缓冲，tcdrain 才等到最后
    //    一个字节移出移位寄存器。
    //    ⚠️ 它不是用来判断「总线空闲」的 —— 模块释放 DE 靠 RC 延时，
    //       那段纯模拟时间软件看不见（这正是下面 guard 存在的原因）。
    //       它的价值是让「我写完了」这个语义变诚实，否则日志时序、
    //       「是不是丢了首字节」这类判断全都失去参考
    while (tcdrain(device->fd) != 0)
    {
        if (errno != EINTR)
        {
            log_error("tcdrain 失败: %s", strerror(errno));
            goto unlock;
        }
    }

    // ④ 等模块把差分驱动器真正释放掉
    sleep_ms(BUS_RELEASE_GUARD_MS);

    device->last_write_time = app_common_getCurrentTime();
    log_debug("向设备文件写入数据成功: %d 字节", len);
    ret = 0;

unlock:
    pthread_mutex_unlock(&device->bus_lock);
    return ret;
}

/**
 * @brief 向设备文件写入数据的任务函数 =》 由线程池线程在分线程执行。
 *
 * 从下行缓冲区取出一帧数据，经可选的写前处理后交给 app_device_writeFrame
 * 落总线（互斥 + 限流 + tcdrain 都在那一层）。
 *
 * @param arg 线程池传入的参数（此处未使用，直接访问全局 device）。
 * @return void* 成功返回 NULL，失败返回 NULL（返回值被线程池丢弃，仅匹配签名）。
 */
/**
 * 向设备文件写入数据的任务函数 =》 由线程池线程在分线程执行
 */
static void *write_task_func(void *arg)
{
    // Device *device = (Device *)arg;
    // 从下行缓冲区读取一帧数据（也就是字符数组消息）
    char chars_msg[APP_BUFFER_MAX_MESSAGE];
    int msg_len = app_buffer_read(device->down_buffer, chars_msg,
                                  sizeof(chars_msg));
    if (msg_len == -1)
    {
        log_error("从下行缓冲区读取数据失败");
        return NULL;
    }
    // 对消息数据进行写前处理
    // 读缓冲 + 组帧留在锁外：既缩短临界区，又保住「缓冲区空就立刻返回，
    // 不必排在别人后面等 200ms」这个性质
    if (device->pre_write)
    {
        msg_len = device->pre_write(chars_msg, msg_len);
        if (msg_len == -1)
        {
            log_error("消息数据写前处理失败");
            return NULL;
        }
    }
    // 落总线（内部持总线锁，含限流 / 续写 / tcdrain / 释放 guard）
    app_device_writeFrame(chars_msg, msg_len);
    return NULL;
}
/**
 * @brief **数据面**下行处理器：把云端发来的数据帧写回下游设备。
 *
 * 注册在 TOPIC_PULL（`remote_to_gateway`）上。控制面（规则）走的是
 * 另一个主题、另一个处理器，由 app_rules 注册 —— 两者在 broker 层就分开了，
 * 这里不需要、也**不应该**再看一眼 payload 去猜它是什么。
 *
 * ⚠️ payload **不是** NUL 结尾的 C 字符串（MQTT 载荷可以含任意字节），
 *    长度由 len 给出；jsonToChars 要的是 C 字符串，所以这里显式拷一份补 '\0'。
 *    旧实现直接把裸 payload 当 `char *json` 传下去，那是依赖 paho 恰好补了结束符。
 *
 * @param payload 收到的 JSON 消息（不一定 NUL 结尾）
 * @param len     消息长度
 * @return int 成功返回 0，失败返回 -1。
 */
static int receive_msg_callback(const char *payload, int len)
{
    char json[APP_BUFFER_MAX_MESSAGE];
    // 将接收到的 JSON 消息转换为字符数组消息
    // 同样按 APP_BUFFER_MAX_MESSAGE 开 —— 它写进的 down_buffer 就是这个契约
    char chars_msg[APP_BUFFER_MAX_MESSAGE];
    int msg_len;

    if (payload == NULL || len <= 0)
    {
        return -1;
    }
    if (len >= (int)sizeof(json))
    {
        log_error("下行消息过长（%d 字节，上限 %d）", len, (int)sizeof(json) - 1);
        return -1;
    }
    memcpy(json, payload, (size_t)len);
    json[len] = '\0';

    msg_len = app_message_jsonToChars(json, chars_msg, sizeof(chars_msg));
    if (msg_len == -1)
    {
        log_error("JSON 消息转换为字符数组消息失败");
        return -1;
    }
    // 将字符数组消息写入到下行缓冲区
    int result = app_buffer_write(device->down_buffer, chars_msg,
                                  msg_len);
    if (result == -1)
    {
        log_error("将字符数组消息写入到下行缓冲区失败");
        return -1;
    }
    // 将向设备文件写入数据传递给下游设备的操作交给线程池处理
    app_pool_registerTask(write_task_func, device);
    return 0;
}
/**
 * @brief 启动设备：置运行标志、创建读线程并注册 MQTT 接收回调。
 *
 * @return int 成功返回 0（若已在运行也返回 0），创建线程失败返回 -1。
 */
int app_device_start()
{
    if (device->is_running == 1)
    {
        log_debug("设备已经运行中");
        return 0;
    }
    device->is_running = 1; // 设置设备为运行状态
    // 启动读设备文件的线程
    if (pthread_create(&device->read_thread, NULL, read_thread_func, NULL) != 0)
    {
        log_error("创建读线程失败");
        device->is_running = 0;
        return -1;
    }
    device->read_thread_started = 1;
    log_debug("设备启动成功");
    // 注册数据面下行（TOPIC_PULL）的处理器
    app_mqtt_registerTopicHandler(TOPIC_PULL, receive_msg_callback);
    return 0;
}
/**
 * @brief 销毁设备：停读线程、关设备文件、释放缓冲区与锁。
 *
 * ⚠️ 顺序是有讲究的，不能随意调换：
 *   1. 先停读线程再 close(fd) —— 反过来的话读线程可能正阻塞在一个已经
 *      关闭的 fd 上；加了 poll 之后更糟：fd 号被别的线程复用后，
 *      poll 监视的是另一个文件，可能永久不返回或乱唤醒
 *   2. 缓冲区在 join 之后才 free —— worker 可能正持着 buffer 锁在里面读，
 *      提前 free 就是 use-after-free
 */
void app_device_destroy()
{
    if (device == NULL)
    {
        return;
    }
    // ① 让读线程看到停止标志，再用 cancel 兜底（它可能正阻塞在 poll 上）
    device->is_running = 0;
    if (device->read_thread_started)
    {
        pthread_cancel(device->read_thread);
        pthread_join(device->read_thread, NULL);
        device->read_thread_started = 0;
    }
    // ② 关设备文件
    close(device->fd);
    // ③ 释放上行和下行缓冲区
    app_buffer_free(device->up_buffer);
    app_buffer_free(device->down_buffer);
    pthread_mutex_destroy(&device->bus_lock);
    // 释放设备内存
    free(device);
    device = NULL;
}
