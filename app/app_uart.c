/**
 * @file app_uart.c
 * @brief 通用串口接入：把下游设备的字节流切成一条条「3 字节头」字符数组消息。
 *
 * 替代 app/app_bt.c 的角色（蓝牙私有协议 → 通用串口）。
 * app_device.c 不关心串口那头接的是什么，它只认 Device 里的两个函数指针：
 *
 *     上行：read() 字节流 → post_read（分帧）→ 3 字节头消息 → 上行缓冲区 → MQTT
 *     下行：MQTT JSON → 3 字节头消息 → pre_write（组帧）→ write() 字节流
 *
 * 串口是「字节流」，没有包的概念。post_read 的真正职责是「分帧」：
 * 半包要缓存起来等下一批数据；粘包靠「一次调用返回一帧 + 调用方反复调」切干净。
 */
#define _GNU_SOURCE
#include "app_uart.h"
#include "app_serial.h"
#include "log/log.h"
#include <string.h>
#include <termios.h>

/* ══════════════════════════════════════════════════════════════
 *  下游设备的协议规格 —— 换设备只改这一段
 *
 *  帧结构： [ 帧头 2 ][ 消息长度 1 ][ 设备 id 2 ][ 消息体 n ]
 *  长度字段的值 = 整帧长度 - UART_LEN_ADJUST
 * ══════════════════════════════════════════════════════════════ */

#define UART_RX_BUF_SIZE 1024 /* 半包累积缓冲 */
#define UART_WIRE_MAX 124     /* 钩子出口上限，必须 ≤ app_device.c 的 buffer[128] */

#define UART_HEADER "\xAA\x55" /* 固定帧头 */
#define UART_HEADER_LEN 2
#define UART_LEN_OFFSET 2     /* 长度字段相对帧首的偏移 */
#define UART_LEN_ADJUST 3     /* 整帧长 = 长度字段的值 + 3 */
#define UART_PAYLOAD_OFFSET 3 /* payload 起点 = 帧头 + 长度字段 */
#define UART_ID_LEN 2         /* payload 头部 2 字节是设备 id */
#define UART_CONN_TYPE 1      /* 上行 JSON 的 conn_type */

/* 半包累积缓冲。用 unsigned char：杜绝 0x80 以上字节的符号陷阱 */
static unsigned char rx_buf[UART_RX_BUF_SIZE];
static int rx_len = 0;

/**
 * 清空分帧状态（残留的半包）
 */
void app_uart_reset(void)
{
    rx_len = 0;
}

/**
 * 丢掉累积缓冲最前面的 n 字节
 * 帧被消费或被丢弃后都要调用，否则下一轮会从同一处重新找头
 */
static void rx_drop(int n)
{
    if (n <= 0) //  检查输入参数n是否小于等于0
    {
        return; //  如果n小于等于0，直接返回，不做任何处理
    }
    if (n >= rx_len) //  检查n是否大于等于接收缓冲区的长度
    {
        rx_len = 0; //  如果n大于等于缓冲区长度，将缓冲区长度置0
        return;     //  直接返回，相当于清空缓冲区
    }
    memmove(rx_buf, rx_buf + n, rx_len - n); //  将接收缓冲区中的数据向前移动n个字节
                                             // 移动后的数据从缓冲区开头开始，长度为rx_len - n
    rx_len -= n;                             //  更新接收缓冲区的长度，减去已经移除的n个字节
}

/**
 * 从缓冲开头找帧头，返回下标，找不到返回 -1
 */
static int rx_find_header(void)
{
    int i;
    for (i = 0; i + UART_HEADER_LEN <= rx_len; i++)
    {
        if (memcmp(rx_buf + i, UART_HEADER, UART_HEADER_LEN) == 0)
        {
            return i;
        }
    }
    return -1;
}

/**
 * 把缓冲对齐到帧头（丢掉帧头前面的垃圾）
 * 返回 0：已对齐，可以往后切帧；-1：这一批里没有帧头，等下一批
 */
static int rx_sync_header(void)
{
    int pos = rx_find_header();
    if (pos == -1)
    {
        // 没找到。可能是垃圾，也可能帧头正好被切在两次 read 之间，
        // 所以只留末尾 1 字节等下一批
        rx_drop(rx_len - (UART_HEADER_LEN - 1));
        return -1;
    }
    if (pos > 0)
    {
        log_debug("丢弃帧头前的 %d 字节垃圾", pos);
        rx_drop(pos);
    }
    return 0;
}

/**
* 从串口读取数据后的处理 postRead
接收到的数据格式：
AA 55 : 固定的头部
05    : 之后数据的长度（帧头 + 长度字段自身不计入）
01 02 : 对端（发送方）的 MADDR，也就是设备 id
61 62 63 : 消息体
处理后的数据格式：conn_type id_len msg_len id msg
*/
int app_uart_postRead(char *data, int len)
{
    // 把本次读到的字节追加到累积缓冲
    if (len > 0)
    {
        if (len > UART_RX_BUF_SIZE - rx_len)
        {
            log_error("累积缓冲已满(%d)，丢弃最老的一半", rx_len);
            rx_drop(rx_len / 2); // 丢老保新，靠重同步自愈
        }
        memcpy(rx_buf + rx_len, data, len);
        rx_len += len;
    }

    // 重同步循环：碰到坏帧就丢掉继续找，直到切出一帧 or 数据不够
    // ⚠️ 切出一帧就 return，本次调用最多只返回一帧 ——
    //    剩下的帧留在 rx_buf 里，靠调用方再用 post_read(buffer, 0) 来榨
    //    （app_device.c 的 drain 循环干这事，见 docs/note.md）
    while (rx_len > 0)
    {
        int total;
        int payload_len;
        int msg_len;

        // ① 对齐到帧头，没有帧头就等下一批
        if (rx_sync_header() != 0)
        {
            return 0;
        }
        // ② 长度字段还没收齐
        if (rx_len < UART_PAYLOAD_OFFSET)
        {
            return 0;
        }

        // ③ 按长度字段算出整帧长度
        // （帧尾若有 CRC 之类的固定字节，在这里从 payload_len 里减掉）
        total = (unsigned char)rx_buf[UART_LEN_OFFSET] + UART_LEN_ADJUST;
        payload_len = total - UART_PAYLOAD_OFFSET;
        msg_len = payload_len - UART_ID_LEN;

        // ④ 帧短得连设备 id 都装不下，说明这个帧头是假的。
        //    只丢 1 字节重新找头，整块清空会把后面真正的帧一起吞掉
        if (msg_len <= 0)
        {
            log_debug("长度字段 %d 装不下 id,丢 1 字节重同步",
                      rx_buf[UART_LEN_OFFSET]);
            rx_drop(1);
            continue;
        }
        // ⑤ 半包，等下一批数据
        if (rx_len < total)
        {
            return 0;
        }
        // ⑥ 消息太长，超过出口上限（调用方的 buffer 只有 128 字节）。
        //    长度字段本身没错，整帧消费掉再找下一帧
        if (3 + payload_len > UART_WIRE_MAX)
        {
            log_error("消息长度 %d 超过上限 %d,丢帧", 3 + payload_len,
                      UART_WIRE_MAX);
            rx_drop(total);
            continue;
        }

        // ⑦ 切出一帧：3 字节头 + id + msg，原地写回 data
        data[0] = UART_CONN_TYPE;
        data[1] = UART_ID_LEN;
        data[2] = msg_len;
        memmove(data + 3, rx_buf + UART_PAYLOAD_OFFSET, payload_len);
        rx_drop(total); // 消费掉整帧
        return UART_PAYLOAD_OFFSET + payload_len;
    }
    return 0;
}

/**
* 向串口写入数据前的处理 preWrite
字符数组消息格式：conn_type id_len msg_len id msg
组帧后的数据格式：帧头 + 长度 + id + 消息体
*/
int app_uart_preWrite(char *data, int len)
{
    int id_len;
    int msg_len;
    int frame_len;

    if (len < 3)
    {
        log_error("数据长度不能小于 3 字节");
        return -1;
    }
    // data 是 char*，长度字节要按 unsigned 取，否则 0x80 以上会变成负数
    id_len = (unsigned char)data[1];
    msg_len = (unsigned char)data[2];
    // 输入自洽校验，不然拿 data[1]/data[2] 当长度用就是越界读
    if (3 + id_len + msg_len > len)
    {
        log_error("数据长度不自洽: 3 + %d + %d > %d", id_len, msg_len, len);
        return -1;
    }
    // 设备 id 固定占 UART_ID_LEN 字节，云端给多了不能截断 ——
    // 截断会把消息投递到错误的设备上（01020304 -> 0102），比丢帧危险得多
    if (id_len > UART_ID_LEN)
    {
        log_error("设备 id 最多 %d 字节，收到 %d 字节", UART_ID_LEN, id_len);
        return -1;
    }
    frame_len = UART_PAYLOAD_OFFSET + UART_ID_LEN + msg_len;
    if (frame_len > UART_WIRE_MAX)
    {
        log_error("组帧后 %d 字节超过上限 %d", frame_len, UART_WIRE_MAX);
        return -1;
    }

    /*
     * 就地组帧，不需要临时缓冲：
     * 输入消息的设备 id 在下标 3，输出帧的 payload 起点也是下标 3
     * （两边的 3 字节头一样长），所以 id 原地不动就行。
     * 下面三步的顺序不能换。
     */
    // ① 消息体挪到最终位置（id_len<UART_ID_LEN 时要右移，源和目标重叠，必须 memmove）
    memmove(data + UART_PAYLOAD_OFFSET + UART_ID_LEN, data + 3 + id_len, msg_len);
    // ② id 不够宽就左补零到 UART_ID_LEN 字节（大端：低字节在右）
    //    id_len=1 的 02 -> 00 02，所以云端发 "02" 和 "0002" 是一个意思
    if (id_len < UART_ID_LEN)
    {
        int pad = UART_ID_LEN - id_len;
        memmove(data + 3 + pad, data + 3, id_len); // 先把自己挪到右边
        memset(data + 3, 0, pad);                  // 左边腾出来的位置补 0
    }
    // ③ 最后才盖帧头和长度字段 —— 它会覆盖 data[0..2]，
    //    必须等 id_len/msg_len 都读出来、payload 都摆好之后再做
    memcpy(data, UART_HEADER, UART_HEADER_LEN);
    // 长度字段 = 整帧长 - UART_LEN_ADJUST，正好是 postRead 的逆运算
    data[UART_LEN_OFFSET] = frame_len - UART_LEN_ADJUST;

    log_debug("组帧 %d 字节 (id %d / msg %d)", frame_len, UART_ID_LEN, msg_len);
    return frame_len;
}

/**
 * 初始化串口连接
 */
int app_uart_init(Device *device)
{
    if (device == NULL)
    {
        log_error("设备实例为空");
        return -1;
    }
    // 清掉上一次运行的残留半包
    app_uart_reset();
    // 串口参数（115200 8N1 + 阻塞读）由 app_serial_init 一次设好，
    // 本函数不重复设置 —— 两处都设会变成责任重叠，以后不知道该改哪边
    if (app_serial_init(device) != 0)
    {
        log_error("串口初始化失败: %s", device->filename);
        return -1;
    }
    // 清空串口缓冲区
    tcflush(device->fd, TCIOFLUSH);
    // 给 device 配置本模块实现的分帧 / 组帧
    device->post_read = app_uart_postRead;
    device->pre_write = app_uart_preWrite;
    log_debug("串口初始化成功: %s", device->filename);
    return 0;
}
