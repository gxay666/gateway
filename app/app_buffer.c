#include "app_buffer.h"
#include "log/log.h"
#include <string.h>
#include <stdlib.h>

/** 单条消息的最大长度（定义在 app_buffer.h，读方要按它开容器） */
#define MAX_MESSAGE_SIZE APP_BUFFER_MAX_MESSAGE

/**
 * @brief 初始化子缓冲区（分配内存并置零长度）
 * @param[in] total_size 缓冲区总容量（字节）
 * @return 成功返回 SubBuffer 指针，失败返回 NULL
 */
static SubBuffer *sub_buffer_init(int total_size)
{
    SubBuffer *sub_buffer = malloc(sizeof(SubBuffer));
    sub_buffer->ptr = malloc(total_size);
    sub_buffer->total_size = total_size;
    sub_buffer->len = 0;
    return sub_buffer;
}

/**
 * @brief 初始化双缓冲区（含两个子缓冲区、读写索引、互斥锁）
 * @param[in] total_size 每个子缓冲区的容量（字节）
 * @return 成功返回 Buffer 指针，失败返回 NULL
 * @note 默认 read_index=0 为读缓冲区，write_index=1 为写缓冲区
 */
Buffer *app_buffer_init(int total_size)
{
    // 分配缓冲区内存
    Buffer *buffer = malloc(sizeof(Buffer));
    // 初始化两个小缓冲区
    buffer->sub_buffers[0] = sub_buffer_init(total_size);
    buffer->sub_buffers[1] = sub_buffer_init(total_size);
    // 初始化读写索引
    buffer->read_index = 0;  // 默认第一个为读缓冲区
    buffer->write_index = 1; // 默认第二个为写缓冲区
    // 初始化读写锁
    pthread_mutex_init(&buffer->read_lock, NULL);
    pthread_mutex_init(&buffer->write_lock, NULL);
    return buffer;
}

/**
 * @brief 释放双缓冲区及其所有子缓冲区内存
 * @param[in] buffer 要释放的缓冲区指针
 */
void app_buffer_free(Buffer *buffer)
{
    // 释放两个小缓冲区中的数据内存
    free(buffer->sub_buffers[0]->ptr);
    free(buffer->sub_buffers[1]->ptr);
    // 释放两个小缓冲区内存
    free(buffer->sub_buffers[0]);
    free(buffer->sub_buffers[1]);
    // 释放缓冲区内存
    free(buffer);
}

/**
 * @brief 向写缓冲区追加一条消息（线程安全）
 * @param[in]     buffer   缓冲区指针
 * @param[in]     data     要写入的数据
 * @param[in]     data_len 数据长度（1 ~ 255）
 * @retval  0  成功
 * @retval -1  失败（数据超长或写缓冲区空间不足）
 * @note 数据格式：1 字节长度头 + 数据内容，连续追加到写缓冲区尾部
 */
int app_buffer_write(Buffer *buffer, char *data, int data_len)
{
    // 如果要写入数据长度大于一个消息的最大长度，则返回错误
    if (data_len > MAX_MESSAGE_SIZE)
    {
        log_error("数据长度超过消息数据的最大长度");
        return -1;
    }
    log_debug("开始写数据加锁, data=%.*s", data_len, data);
    // 加锁
    pthread_mutex_lock(&buffer->write_lock);
    // 得到写缓冲区
    SubBuffer *w_buffer = buffer->sub_buffers[buffer->write_index];
    // 如果写缓冲区剩余空间不足，则返回错误
    if (1 + data_len > w_buffer->total_size - w_buffer->len)
    {
        log_error("写缓冲区剩余空间不足");
        // 解锁
        pthread_mutex_unlock(&buffer->write_lock);
        return -1;
    }
    // 将数据写入写缓冲区: 先写长度（一个字节），再写数据
    w_buffer->ptr[w_buffer->len] = (unsigned char)data_len;
    memcpy(w_buffer->ptr + w_buffer->len + 1, data, data_len);
    // 更新写缓冲区的长度
    w_buffer->len += data_len + 1;
    // 解锁
    pthread_mutex_unlock(&buffer->write_lock);
    log_debug("写数据成功解锁, data=%.*s", data_len, data);
    return 0;
}

/**
 * @brief 交换读写缓冲区索引（将刚写满的缓冲区交给读者）
 * @param[in,out] buffer 缓冲区指针
 * @note 调用者必须已持有 read_lock；本函数内部持有 write_lock，
 *       双重锁保证交换期间读写双方均不可访问正在交换的索引。
 *       若当前正在写数据，此处阻塞等待写锁释放后再交换。
 */
static void swap_buffer(Buffer *buffer)
{
    log_debug("切换缓冲区, 加锁");
    // 加写锁 =》如果当前正在写数据，不能切换缓冲区，会阻塞等待
    pthread_mutex_lock(&buffer->write_lock);
    int temp = buffer->read_index;
    buffer->read_index = buffer->write_index;
    buffer->write_index = temp;
    // 解写锁
    pthread_mutex_unlock(&buffer->write_lock);
    log_debug("切换缓冲区, 解锁");
}

/**
 * @brief 消费掉读缓冲区里的第一条消息（取走或丢弃都走它）
 * @note 调用者必须已持有 read_lock
 */
static void drop_first(SubBuffer *r_buffer, int data_len)
{
    // 把第一条之后的数据整体前移，覆盖掉第一条
    memmove(r_buffer->ptr, r_buffer->ptr + 1 + data_len,
            r_buffer->len - 1 - data_len);
    r_buffer->len -= 1 + data_len;
}

/**
 * @brief 从读缓冲区读取一条消息（线程安全）
 * @param[in]     buffer   缓冲区指针
 * @param[out]    data_buf 接收数据的容器
 * @param[in]     buf_len  容器容量（字节）
 * @return 成功返回实际读取的数据长度，失败返回 -1
 * @note 读取一条消息后通过 memmove 将剩余数据前移；
 *       当前读缓冲区为空时自动触发 swap_buffer 切换缓冲区
 */
int app_buffer_read(Buffer *buffer, char *data_buf, int buf_len)
{
    log_debug("开始读数据，加锁");
    // 加锁
    pthread_mutex_lock(&buffer->read_lock);
    // 得到读缓冲区
    SubBuffer *r_buffer = buffer->sub_buffers[buffer->read_index];
    // 如果读缓冲区为空，尝试切换缓冲区
    if (r_buffer->len == 0)
    {
        swap_buffer(buffer);
        r_buffer = buffer->sub_buffers[buffer->read_index];
        // 如果切换后的读缓冲区仍为空，则返回错误
        if (r_buffer->len == 0)
        {
            log_error("读缓冲区为空, 无法读取数据");
            // 解锁
            pthread_mutex_unlock(&buffer->read_lock);
            return -1;
        }
    }
    // 得到读缓冲区中第一个消息的长度
    // （ptr 是 unsigned char*，长度头天然是 0~255，没有符号陷阱）
    int data_len = r_buffer->ptr[0];
    /*
     * 容器装不下这一帧 —— **丢弃并前进**，绝不能只 return -1。
     *
     * 只返回不消费的话，这一帧会永久卡在队首：读缓冲区永远非空 →
     * swap_buffer 永远不触发（它只在 len == 0 时被调用）→ 写缓冲区单调
     * 累积到满 → 此后**所有**上行数据永久丢弃，只能重启进程才能恢复。
     *
     * 现场表现是「日志一直在刷丢弃」，看着像串口出问题，根因却是一个
     * 长度不匹配的帧。契约上写方允许 APP_BUFFER_MAX_MESSAGE 字节，
     * 读方就必须给得起这么大的容器（见 app_buffer.h）。
     */
    if (data_len > buf_len)
    {
        log_error("消息长度 %d 超过接收容器 %d，丢弃该帧", data_len, buf_len);
        drop_first(r_buffer, data_len);
        // 丢弃后读缓冲可能空了 —— 照样要让 swap 发生，否则写方还是被憋住
        if (r_buffer->len == 0)
        {
            swap_buffer(buffer);
        }
        // 解锁
        pthread_mutex_unlock(&buffer->read_lock);
        return -1;
    }
    // 将读缓冲区中的第一个数据帧写入接收容器
    memcpy(data_buf, r_buffer->ptr + 1, data_len);
    // 移除读缓冲区中的第一个数据帧
    drop_first(r_buffer, data_len);
    // 如果读缓冲区为空，尝试切换缓冲区
    if (r_buffer->len == 0)
    {
        swap_buffer(buffer);
    }
    // 解锁
    pthread_mutex_unlock(&buffer->read_lock);
    log_debug("读数据完成，解锁");
    // 返回读取的消息长度
    return data_len;
}
