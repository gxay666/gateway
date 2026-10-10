#if !defined(APP_POOL_H)
#define APP_POOL_H

/*
 * 入队的最长等待（毫秒）。队列满时超时丢任务而不是无限阻塞 ——
 * 调用方里有 Modbus 读线程，它的响应超时预算依赖这个上界。理由见 app_pool.c。
 */
#ifndef APP_POOL_SEND_TIMEOUT_MS
#define APP_POOL_SEND_TIMEOUT_MS 200
#endif

// 任务结构体
typedef struct
{
    void *(*func)(void *); // 任务函数
    void *arg;             // 任务参数
} Task;
/**
 * @brief 初始化线程池(同时创建消息队列)
 * @param size 线程池大小
 * @return int 0:成功 -1:失败
 */
int app_pool_init(int size);
/**
 * @brief 关闭线程池
 * @return int 0:成功 -1:失败
 */
int app_pool_close();
/**
 * @brief 向线程池中添加任务
 * @param func 任务函数
 * @param argv 任务参数
 */
int app_pool_registerTask(void *(*func)(void *), void *argv);
#endif // APP_POOL_H