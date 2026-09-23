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
#include "app_pool.h"
#include "app_mqtt.h"
#include "app_common.h"

/** @brief 全局设备实例，供本文件内各线程/任务函数共享访问 */
static Device *device;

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
    // 初始化设备的属性
    device->filename = filename;
    device->fd = open(filename, O_RDWR);

    if (device->fd == -1)
    {
        log_error("打开设备文件失败: %s", filename);
        free(device);
        return NULL;
    }

    device->up_buffer = app_buffer_init(1024);
    device->down_buffer = app_buffer_init(1024);
    device->is_running = 0;
    device->last_write_time = 0;
    device->post_read = NULL;
    device->pre_write = NULL;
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
    char read_buf[128];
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
 * @param arg 线程参数（此处未使用）。
 * @return void* 恒返回 NULL。
 */
static void *read_thread_func(void *arg)
{
    while (device->is_running)
    {
        // 读取设备文件
        char buffer[128];
        int len = read(device->fd, buffer, sizeof(buffer));
        // 对读取的设备数据进行读后处理
        if (len > 0 && device->post_read)
        {
            log_debug("从设备文件读取数据: %.*s", len, buffer);
            len = device->post_read(buffer, len);
            // 把残留缓冲里已经完整的帧一次榨干
            while (len > 0)
            {
                // 将读取的数据写入到上行缓冲区
                app_buffer_write(device->up_buffer, buffer, len);
                // 将发送消息的操作交给线程池处理
                app_pool_registerTask(send_task_func, device);
                // 0 = 没有新字节，只是从残留缓冲里再取一帧
                len = device->post_read(buffer, 0);
            }
        }
        else if (len > 0)
        {
            // 没装配钩子：原样转发
            app_buffer_write(device->up_buffer, buffer, len);
            // 将发送消息的操作交给线程池处理
            app_pool_registerTask(send_task_func, device);
        }
    }
    return NULL;
}
/**
 * @brief 向设备文件写入数据的任务函数 =》 由线程池线程在分线程执行。
 *
 * 从下行缓冲区取出一帧数据，经可选的写前处理后写入设备文件；
 * 并限制两次写入间隔不小于 200ms。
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
    char chars_msg[128];
    int msg_len = app_buffer_read(device->down_buffer, chars_msg,
                                  sizeof(chars_msg));
    if (msg_len == -1)
    {
        log_error("从下行缓冲区读取数据失败");
        return NULL;
    }
    // 对消息数据进行写前处理
    if (device->pre_write)
    {
        msg_len = device->pre_write(chars_msg, msg_len);
        if (msg_len == -1)
        {
            log_error("消息数据写前处理失败");
            return NULL;
        }
    }
    // 限制两次写入间隔时间不能小于 200ms
    long distance = app_common_getCurrentTime() - device->last_write_time;
    if (distance < 200)
    {
        usleep(200000 - distance * 1000);
    }
    // 向设备文件写入数据
    int write_len = write(device->fd, chars_msg, msg_len);
    if (write_len != msg_len)
    {
        log_error("向设备文件写入数据失败");
        return NULL;
    }
    log_debug("向设备文件写入数据成功: %.*s", msg_len, chars_msg);
    // 更新最后写入时间
    device->last_write_time = app_common_getCurrentTime();
    return NULL;
}
/**
 * @brief 设备接收远程消息的回调函数。
 *
 * 由 MQTT 模块在收到下行消息时调用：将 JSON 消息转换为字符数组，
 * 写入下行缓冲区，并注册线程池任务将数据写回设备文件。
 *
 * @param json 收到的 JSON 格式消息字符串。
 * @return int 成功返回 0，失败返回 -1。
 */
/**
 * 设备接收远程消息的回调函数
 */
static int receive_msg_callback(char *json)
{
    // 将接收到的 JSON 消息转换为字符数组消息
    char chars_msg[128];
    int msg_len = app_message_jsonToChars(json, chars_msg,
                                          sizeof(chars_msg));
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
 * @return int 成功返回 0（若已在运行也返回 0）。
 */
int app_device_start()
{
    if (device->is_running == 1)
    {
        log_debug("设备已经运行中");
        return 0;
    }
    device->is_running = 1; // 设置设备为运行状态
    log_debug("设备启动成功");
    // 启动读设备文件的线程
    pthread_create(&device->read_thread, NULL, read_thread_func, NULL);
    // 注册接收远程消息的回调处理函数
    app_mqtt_registerRecvCallback(receive_msg_callback);
    return 0;
}
/**
 * @brief 销毁设备：释放缓冲区、关闭设备文件、取消读线程并释放设备内存。
 */
void app_device_destroy()
{
    // 释放上行和下行缓冲区
    app_buffer_free(device->up_buffer);
    app_buffer_free(device->down_buffer);
    // 关闭设备文件
    close(device->fd);
    // 取消读线程
    pthread_cancel(device->read_thread);
    pthread_join(device->read_thread, NULL);
    // 释放设备内存
    free(device);
}