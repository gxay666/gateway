/**
 * @file app_serial.c
 * @brief 串口 termios 配置层：只负责「把 tty 配成什么样」，不管收发。
 *
 * 分两层：
 *   - apply_* 系列：只改传进来的 struct termios，不碰 fd
 *   - app_serial_* 系列：对外 API，负责 tcgetattr / tcsetattr 的取还
 *
 * 这样 app_serial_init() 能一次 tcgetattr → 依次 apply_* → 一次 tcsetattr，
 * 而不是像以前那样连做 5 次（端口会依次经过 5 个瞬时状态）。
 */
#define _GNU_SOURCE
#include "app_serial.h"
#include "log/log.h"

/* ══════════════════════════════════════════════════════════════
 *  串口参数 —— 换设备只改这一段
 *
 *  波特率用 9600 而不是 115200：下游要接 RS485，「自动收发」模块的方向
 *  切换靠 RC 延时，那是固定的绝对时间（常见 1ms 量级）。
 *    9600   下一字节 1.04ms   → RC 延时远小于字节时间，稳
 *    115200 下一字节 95.5µs   → RC 延时大于整个字节 → 尾字节被截断
 *  这个故障的现象是「从站不响应 / CRC 错」，和「软件写错了」长得一模一样，
 *  先把波特率降下来，排除掉这个混杂变量。
 *
 *  ⚠️ 前提：下游设备得支持 9600。若它写死 115200，把 SERIAL_BAUD 改回
 *     BR_115200（并把上面这段分析记进「上板失败原因清单」）。
 *
 *  校验位保持 NONE：Modbus 常用 8E1，但校验位配错在 Linux 上是「静默丢
 *  字节」，不该和物理层改造混在一起验。留到 Modbus 阶段跟着从站铭牌一起设。
 * ══════════════════════════════════════════════════════════════ */
#define SERIAL_BAUD BR_9600
#define SERIAL_PARITY Parity_NONE
#define SERIAL_STOP_BITS SB_1

/**
 * 原始模式 + 补齐 cfmakeraw 不管的几个位
 *
 * cfmakeraw 清的是：IGNBRK|BRKINT|PARMRK|ISTRIP|INLCR|IGNCR|ICRNL|IXON、
 * OPOST、ECHO|ECHONL|ICANON|ISIG|IEXTEN、CSIZE|PARENB，并置 CS8。
 * 下面这几个它一个都不碰，而在 RS485 上都是要命的：
 */
static void apply_raw(struct termios *attr)
{
    cfmakeraw(attr);
    // CLOCAL：忽略调制解调器控制线。uart3-m0 没接 DCD，
    // 不设它 open() 会卡在等载波上（见 app_device_init 的 O_NONBLOCK 说明）
    // CREAD ：允许接收。内核默认有，显式写出来更稳
    attr->c_cflag |= CLOCAL | CREAD;
    // CRTSCTS：硬件流控。CTS 悬空时 write/tcdrain 可能永久阻塞等信号，
    // 而且在 485 上 RTS 常被复用去控 DE/RE，开了流控会引发意外换向
    attr->c_cflag &= ~CRTSCTS;
    // IXOFF/IXANY：cfmakeraw 只清了 IXON。IXOFF 一旦置位，tty 会主动
    // 往总线上吐 XOFF(0x13)/XON(0x11) —— 在 485 上这是往全总线注入垃圾
    attr->c_iflag &= ~(IXON | IXOFF | IXANY);
}

/** 校验位：先清后置，parity 枚举值本身就是 c_cflag 的位组合 */
static void apply_parity(struct termios *attr, Parity parity)
{
    attr->c_cflag &= ~(PARENB | PARODD);
    attr->c_cflag |= parity;
}

/** 停止位 */
static void apply_stop_bits(struct termios *attr, StopBits stop_bits)
{
    attr->c_cflag &= ~CSTOPB;
    attr->c_cflag |= stop_bits;
}

/**
 * 读模式
 *
 * 固定 VMIN=1 / VTIME=0（阻塞到至少 1 字节），不用 VMIN=0/VTIME=2：
 *   - VTIME 单位是 0.1 秒，最小非零值就是 100ms，太粗
 *   - VMIN=0 时 VTIME 按「字符间间隔」计时，成串到达的响应要等满 200ms
 *   - VMIN=0 且无数据时 read 返回 0，会走进 read_thread_func 的空转分支
 * 超时判定由读线程的 poll() 负责，不归 termios 管
 */
static void apply_block(struct termios *attr)
{
    attr->c_cc[VMIN] = 1;
    attr->c_cc[VTIME] = 0;
}

/** 把波特率枚举转成日志里能看的字符串 */
static const char *baud_name(BraudRate rate)
{
    switch (rate)
    {
    case BR_4800:
        return "4800";
    case BR_9600:
        return "9600";
    case BR_19200:
        return "19200";
    case BR_38400:
        return "38400";
    case BR_57600:
        return "57600";
    case BR_115200:
        return "115200";
    default:
        return "?";
    }
}

/** 把校验位枚举转成日志里能看的字符串 */
static const char *parity_name(Parity parity)
{
    switch (parity)
    {
    case Parity_NONE:
        return "N";
    case Parity_ODD:
        return "O";
    case Parity_EVEN:
        return "E";
    default:
        return "?";
    }
}

/**
 * 初始化串口
 *
 * 一次 tcgetattr → 全部 apply → 一次 tcsetattr，中间不让端口停在半配置状态。
 * 顺序不能改：apply_raw（cfmakeraw）会清掉 PARENB，校验位必须在它之后设。
 */
int app_serial_init(Device *device)
{
    struct termios attr;
    if (tcgetattr(device->fd, &attr) != 0)
    {
        log_error("tcgetattr error");
        return -1;
    }

    apply_raw(&attr);
    // cfsetspeed 失败会静默保留旧波特率（现场表现是「全是乱码」而日志
    // 一个字不说），所以必须查返回值
    if (cfsetspeed(&attr, SERIAL_BAUD) != 0)
    {
        log_error("不支持的波特率: %s", baud_name(SERIAL_BAUD));
        return -1;
    }
    apply_parity(&attr, SERIAL_PARITY);
    apply_stop_bits(&attr, SERIAL_STOP_BITS);
    apply_block(&attr);

    // TCSANOW：立即生效，不丢弃已收未读的数据。
    // 不用 TCSAFLUSH —— 它会清空输入队列，将来运行时切参数会吃掉
    // 一个正在到达的响应
    if (tcsetattr(device->fd, TCSANOW, &attr) != 0)
    {
        log_error("tcsetattr error");
        return -1;
    }
    log_debug("串口初始化设置成功: %s 8%s1, 阻塞读",
              baud_name(SERIAL_BAUD), parity_name(SERIAL_PARITY));
    return 0;
}

int app_serial_setBraudRate(Device *device, BraudRate rate)
{
    struct termios attr;
    if (tcgetattr(device->fd, &attr) != 0)
    {
        log_error("tcgetattr error");
        return -1;
    }
    if (cfsetspeed(&attr, rate) != 0)
    {
        log_error("不支持的波特率: %s", baud_name(rate));
        return -1;
    }
    if (tcsetattr(device->fd, TCSANOW, &attr) != 0)
    {
        log_error("tcsetattr error");
        return -1;
    }
    return 0;
}

int app_serial_setParity(Device *device, Parity parity)
{
    struct termios attr;
    if (tcgetattr(device->fd, &attr) != 0)
    {
        log_error("tcgetattr error");
        return -1;
    }
    apply_parity(&attr, parity);
    if (tcsetattr(device->fd, TCSANOW, &attr) != 0)
    {
        log_error("tcsetattr error");
        return -1;
    }
    return 0;
}

int app_serial_setStopBits(Device *device, StopBits stop_bits)
{
    struct termios attr;
    if (tcgetattr(device->fd, &attr) != 0)
    {
        log_error("tcgetattr error");
        return -1;
    }
    apply_stop_bits(&attr, stop_bits);
    if (tcsetattr(device->fd, TCSANOW, &attr) != 0)
    {
        log_error("tcsetattr error");
        return -1;
    }
    return 0;
}

int app_serial_setBlock(Device *device, int is_block)
{
    struct termios attr;
    if (tcgetattr(device->fd, &attr) != 0)
    {
        log_error("tcgetattr error");
        return -1;
    }
    if (is_block == 1)
    {
        // 阻塞读：没数据就等，由读线程的 poll 负责超时
        apply_block(&attr);
    }
    else
    {
        attr.c_cc[VMIN] = 0;  // 最少读取 0 个字节
        attr.c_cc[VTIME] = 2; // 没有数据会等待 2*100ms
    }
    if (tcsetattr(device->fd, TCSANOW, &attr) != 0)
    {
        log_error("tcsetattr error");
        return -1;
    }
    return 0;
}

int app_serial_setRaw(Device *device)
{
    struct termios attr;
    if (tcgetattr(device->fd, &attr) != 0)
    {
        log_error("tcgetattr error");
        return -1;
    }
    apply_raw(&attr);
    if (tcsetattr(device->fd, TCSANOW, &attr) != 0)
    {
        log_error("tcsetattr error");
        return -1;
    }
    return 0;
}
