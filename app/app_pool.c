#include "app_pool.h"
#include "log/log.h"
#include <mqueue.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <sys/types.h>
/*
 * 队列名。⚠️ 用 #ifndef 包住可 -D 覆盖：**不用 root 做端到端验证**时，
 * 测试实例不能去抢线上实例（root 建的）那个队列 —— 名字一样会 open 失败，
 * 表现为「线程池没起来」，而日志里只有一行 perror，极难往这上面想。
 * 板端实测踩过：缓冲区因此永远不排空，连 Modbus 数据帧都被顶掉。
 */
#ifndef APP_POOL_MQ_NAME
#define APP_POOL_MQ_NAME "/app_pool_mq"
#endif
static const char *MQ_NAME = APP_POOL_MQ_NAME;
static mqd_t mq;
static pthread_t *threads;
static int thread_num;
/**
 * @brief 线程函数，不断循环接收任务并执行,如果没有任务则阻塞等待
 */
static void *thread_func(void *arg)
{
    Task task;
    // 不断循环接收任务并执行,如果没有任务则阻塞等待
    while (1)
    {
        /*
         * mq_receive 失败时 task 仍是未初始化的栈垃圾，紧接着 task.func(arg)
         * 就是跳到野地址。EINTR（被信号打断）是现实会发生的一种。
         */
        if (mq_receive(mq, (char *)&task, sizeof(Task), NULL) == -1)
        {
            if (errno == EINTR)
            {
                continue;
            }
            // 队列没了（EBADF 之类），再转下去只会空转刷日志
            log_error("mq_receive 失败，worker 退出: %s", strerror(errno));
            break;
        }
        task.func(task.arg);
    }
    return NULL;
}
int app_pool_init(int size)
{
    /*
     * 先删掉可能残留的同名队列，再创建。
     *
     * ⚠️ 这一步不是卫生习惯，是**防崩溃滚雪球**：
     *   队列里存的 Task 是 { 函数指针, 参数 }，那是**上一个进程镜像的地址**。
     *   进程异常退出时（app_pool_close 在生产路径从不被调用），队列连同里面
     *   的 Task 留在内核里；新进程 mq_open 拿到同一个队列，worker 取出一条就
     *   task.func(task.arg) → 跳到野地址 → SIGSEGV → daemon 重启 → 再崩一次
     *   → fail_count 累加到 MAX_FAIL_COUNT → reboot(RB_AUTOBOOT)。
     *
     *   残留任务最多 10 条（mq_maxmsg），所以最多能连崩 11 次 —— 正好把整机
     *   拖进重启。这个 bug 平时几乎不触发，但一旦进程开始崩溃就会自我放大。
     *
     * 顺带解决多实例：两个 gateway app 同时跑时，后启动的那个会拿到一条
     * 全新的队列，而不是和前一个抢同一批任务。
     *
     * ENOENT（本来就没有）是正常情况。其他错误（如权限）记一笔但不拦启动 ——
     * 队列已经被别的进程建好了也能用。
     */
    if (mq_unlink(MQ_NAME) == -1 && errno != ENOENT)
    {
        log_error("清理残留消息队列失败（继续启动）: %s", strerror(errno));
    }
    // 初始化消息队列
    /*
     * ⚠️ **三个字段都要显式写**，尤其 `mq_flags`。
     *
     * 它原来是没赋值的栈垃圾（只写了 mq_maxmsg / mq_msgsize）。栈上那一格
     * 恰好带上了 O_NONBLOCK 位时，队列变成非阻塞 —— 队列满时 `mq_send`
     * 返回 EAGAIN 而不是等一等，worker 那侧 `mq_receive` 拿到 EAGAIN 之后
     * **打印一行就 break 退出**，5 个 worker 陆续死光，上行静默瘫痪。
     *
     * 现场表现是"进程活着、日志没报错、但什么都不发了" ——
     * 和"跳野地址"完全是两个症状，根因却是同一个：结构体没初始化干净。
     * 0 = 阻塞语义（缺省），也正是这里要的行为。
     */
    struct mq_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.mq_flags = 0;
    attr.mq_maxmsg = 10;
    attr.mq_msgsize = sizeof(Task);
    if ((mq = mq_open(MQ_NAME, O_CREAT | O_RDWR, 0666, &attr)) == -1)
    {
        perror("mq_open");
        return -1;
    }
    // 初始化线程池
    thread_num = size;
    threads = (pthread_t *)malloc(sizeof(pthread_t) * size);
    if (threads == NULL)
    {
        perror("malloc");
        mq_unlink(MQ_NAME);
        return -1;
    }
    for (int i = 0; i < size; i++)
    {
        pthread_create(&threads[i], NULL, thread_func, NULL);
    }
    log_debug("线程池初始化成功");
    return 0;
}
int app_pool_close()
{
    for (int i = 0; i < thread_num; i++)
    {
        pthread_cancel(threads[i]);
        pthread_join(threads[i], NULL);
    }
    free(threads);
    mq_close(mq);
    mq_unlink(MQ_NAME);
    return 0;
}
int app_pool_registerTask(void *(*func)(void *), void *argv)
{
    Task task = {
        .func = func,
        .arg = argv};

    /*
     * 用 mq_timedsend 而不是 mq_send —— **队列满时不能让调用方无限等**。
     *
     * 调用方之一是 Modbus 读线程，它的响应超时（MODBUS_RESP_TIMEOUT_MS = 300ms）
     * 就是按"这里最多阻塞 200ms"定出来的（见 app_modbus.h 的注释）。
     * 而 worker 是会卡的：MQTT 重连线程持 mqtt_mtx 做 connect 最长
     * MQTT_CONNECT_TIMEOUT（5 秒），5 个 worker 全等锁 + 队列 10 条排满，
     * mq_send 就会把读线程一起拖住 —— 现场表现为"从站莫名超时、判离线"，
     * 而真正的原因在网络侧，极难反查。
     *
     * 超时 = 丢这一帧 + 返回 -1。上行链路本来就按"可能失败"设计：
     * check_alarms 发失败不提交边沿状态、下个轮询周期重试；
     * 数据帧丢一条无所谓（下一秒就有新的，"最新值优先"）。
     *
     * ⚠️ mq_timedsend 要的是**绝对时刻**，不是相对时长。
     */
    struct timespec ts;
    static unsigned long timeout_count = 0;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
    {
        return mq_send(mq, (char *)&task, sizeof(Task), 0); /* 拿不到时钟就退回阻塞版 */
    }
    ts.tv_nsec += APP_POOL_SEND_TIMEOUT_MS * 1000L * 1000L;
    if (ts.tv_nsec >= 1000000000L)
    {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }

    if (mq_timedsend(mq, (char *)&task, sizeof(Task), 0, &ts) == -1)
    {
        if (errno == ETIMEDOUT)
        {
            /* 限流：队列满通常会持续（worker 卡住的那几秒），不能每条都记 */
            unsigned long n = __atomic_add_fetch(&timeout_count, 1, __ATOMIC_RELAXED);
            if (n == 1 || n % 100 == 0)
            {
                log_warn("线程池队列满，已丢弃 %lu 个任务（worker 卡在等锁/发送？）", n);
            }
        }
        return -1;
    }
    return 0;
}