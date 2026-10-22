/**
 * @file app_modbus.c
 * @brief Modbus RTU 主站实现：轮询调度 + 长度驱动分帧 + 阈值告警。
 *
 * 分帧为什么不按规范用 3.5 字符静默间隔：
 *   主站知道自己发了什么请求，响应长度可以直接推出来（FC03/04 → 5 + 2N）。
 *   而静默间隔需要 tick 远小于 t3.5 —— 115200 下 t3.5 只有 334µs，普通
 *   Linux 进程分辨不了；9600 下「勉强能分辨」反而更糟（台面上能跑、现场偶发
 *   失败）。长度驱动则完全确定，且能在 PC 上无硬件测试。
 *   静默只用于**响应超时**（300ms 量级），这个 PTY 和真串口表现一致。
 *
 * 线程模型：全部状态由读线程独占（post_read 与 on_idle 都在读线程上跑），
 *          所以本文件内**不需要任何锁**。详见 app_modbus.h 顶部说明。
 */
#define _GNU_SOURCE
#include "app_modbus.h"
#include "app_serial.h"
#include "app_common.h"
#include "log/log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <termios.h> // tcflush

/* ══════════════════════════════════════════════════════════════
 *  默认轮询表 —— 接真设备时改这里
 *
 *  ⚠️ 这是一张**占位表**，对应一台常见的 485 温湿度变送器。
 *     真实从站的寄存器地址、倍率、字节序必须按厂家手册核对：
 *     同样是「温度」，有的厂是 0x0000 有的从 0x0001 起，有的 scale 0.1
 *     有的 0.01，有的 I16 有的 U16 —— 猜错了不会报错，只会报出错误的数值。
 * ══════════════════════════════════════════════════════════════ */
static const ModbusField g_demo_fields[] = {
    /* label, type,   scale, unit, lo,     hi     */
    {"T", MB_I16, 0.1f, NULL, 0.0f, 80.0f},
    {"H", MB_U16, 0.1f, NULL, 0.0f, 95.0f},
    {NULL, MB_U16, 0.0f, NULL, 0.0f, 0.0f}, /* 结束哨兵 */
};

static const ModbusPoll g_default_polls[] = {
    /* slave, func, start_reg, reg_count, period_ms, fields */
    {1, 0x03, 0x0000, 2, 1000, g_demo_fields},
};

/* ══════════════════════════════════════════════════════════════
 *  模块状态（全部由读线程独占）
 * ══════════════════════════════════════════════════════════════ */
static Device *g_device;

/** 时钟。默认单调时钟，测试可注入 —— 否则每个超时用例都要真 sleep 300ms */
static long (*g_now_ms)(void) = app_common_getMonoTimeMs;

static const ModbusPoll *g_polls = NULL; /* 轮询表 */
static int g_poll_count = 0;             /* 轮询表长度 */

/** 每条记录的下一次轮询时刻 */
static long g_due[MODBUS_MAX_POLL];
/** 每条记录是否已判离线 */
static unsigned char g_offline[MODBUS_MAX_POLL];
/** 告警边沿状态：[记录][字段]，1 = 当前处于越限 */
static unsigned char g_alarm[MODBUS_MAX_POLL][MODBUS_MAX_FIELD];

typedef enum
{
    ST_IDLE, /* 等下一次轮询到点 */
    ST_WAIT, /* 请求已发，等响应 */
} ModbusState;

static ModbusState g_state = ST_IDLE;
static int g_cur = -1;  /* 当前事务对应的记录下标 */
static int g_retry = 0; /* 本事务已重试次数 */
static long g_deadline_ms;

/** 最近一次发出的请求 ADU，用于回显识别与日志 */
static unsigned char g_req[MODBUS_ADU_MAX];
static int g_req_len = 0;

/** 接收累积缓冲 */
static unsigned char g_rx[MODBUS_ADU_MAX * 2];
static int g_rx_len = 0;

/*
 * 采集快照（阶段 4 融合判断的输入）。
 *
 * ⚠️ 这是全模块**唯一**需要锁的状态：读线程写（每次成功解码 / 判离线），
 *    融合判断所在的那个线程读。临界区只有一次结构体拷贝（几微秒），
 *    而且**绝不在锁内调 log_***（日志库有自己的锁，没必要把两把锁的顺序
 *    变成需要论证的东西）。
 *    其余状态（g_state / g_offline / g_alarm …）仍然由读线程独占，不加锁。
 */
static pthread_mutex_t g_snap_mtx = PTHREAD_MUTEX_INITIALIZER;
static ModbusPollSnap g_snap[MODBUS_MAX_POLL];

/* ══════════════════════════════════════════════════════════════
 *  内部：快照与越限判定
 * ══════════════════════════════════════════════════════════════ */

/**
 * @brief 越限判定：返回 1 表示越限，并把命中的阈值写到 *limit_out。
 *
 * 抽出来是为了让 check_alarms（上行告警）和快照（融合判断）**用同一套判定**
 * —— 两处各写一遍，迟早会漂移（改了一处忘了另一处，表现为"告警报了但融合说正常"）。
 */
static int field_over(const ModbusField *f, float v, float *limit_out)
{
    if (f->hi != 0.0f && v > f->hi)
    {
        *limit_out = f->hi;
        return 1;
    }
    if (f->lo != 0.0f && v < f->lo)
    {
        *limit_out = f->lo;
        return 1;
    }
    return 0;
}

/** 把最近一次解码结果写进快照（读线程调用，自带锁） */
static void snapshot_update(int idx, const ModbusPoll *p, const float *vals)
{
    int fi = 0;
    float limit;

    if (idx < 0 || idx >= MODBUS_MAX_POLL)
    {
        return;
    }

    pthread_mutex_lock(&g_snap_mtx);
    g_snap[idx].n = 0;
    for (const ModbusField *f = p->fields; f->label != NULL && fi < MODBUS_MAX_FIELD; f++, fi++)
    {
        ModbusFieldSnap *s = &g_snap[idx].fields[fi];
        s->label = f->label;
        s->value = vals[fi];
        s->lo = f->lo;
        s->hi = f->hi;
        s->unit = f->unit;
        s->over = field_over(f, vals[fi], &limit);
        g_snap[idx].n = fi + 1;
    }
    g_snap[idx].updated_ms = g_now_ms();
    g_snap[idx].online = 1;
    pthread_mutex_unlock(&g_snap_mtx);
}

/** 判离线时更新快照的在线标志（**保留最后一次的值**，不伪造成"清零"） */
static void snapshot_setOffline(int idx)
{
    if (idx < 0 || idx >= MODBUS_MAX_POLL)
    {
        return;
    }
    pthread_mutex_lock(&g_snap_mtx);
    g_snap[idx].online = 0;
    pthread_mutex_unlock(&g_snap_mtx);
}

/* ══════════════════════════════════════════════════════════════
 *  纯函数
 * ══════════════════════════════════════════════════════════════ */

unsigned short modbus_crc16(const unsigned char *buf, int len)
{
    unsigned short crc = 0xFFFF;
    for (int i = 0; i < len; i++)
    {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++)
        {
            if (crc & 1)
            {
                crc = (unsigned short)((crc >> 1) ^ 0xA001);
            }
            else
            {
                crc >>= 1;
            }
        }
    }
    return crc;
}

int modbus_build_request(unsigned char slave, unsigned char func,
                         unsigned short start, unsigned short count,
                         unsigned char *out, int out_cap)
{
    if (out == NULL || out_cap < 8)
    {
        return -1;
    }
    // 0 = 广播，主站只读用不上；>247 是保留地址
    if (slave == 0 || slave > 247)
    {
        return -1;
    }
    if (func != 0x03 && func != 0x04)
    {
        return -1;
    }
    // 0x03/0x04 单次最多 125 个寄存器，本项目再压到 MODBUS_MAX_REG
    if (count == 0 || count > MODBUS_MAX_REG)
    {
        return -1;
    }

    out[0] = slave;
    out[1] = func;
    out[2] = (unsigned char)(start >> 8);
    out[3] = (unsigned char)(start & 0xFF);
    out[4] = (unsigned char)(count >> 8);
    out[5] = (unsigned char)(count & 0xFF);
    unsigned short crc = modbus_crc16(out, 6);
    out[6] = (unsigned char)(crc & 0xFF); /* CRC 低字节在前 */
    out[7] = (unsigned char)(crc >> 8);
    return 8;
}

int modbus_rsp_len(unsigned char slave, unsigned char func,
                   const unsigned char *rx, int rx_len)
{
    if (rx_len < 1)
    {
        return 0;
    }
    // 地址对不上：这不是给我们的帧（或者是回显/垃圾）→ 丢 1 字节重同步
    if (rx[0] != slave)
    {
        return -1;
    }
    if (rx_len < 2)
    {
        return 0;
    }
    /*
     * 功能码对不上也丢 —— 这一条同时解决了**回显**：
     * 自己发出的请求回显回来时 rx[1] 与本请求的 func 相同，躲不过这一关，
     * 但它的 rx[2] 是起始地址高字节（通常是 0x00），会在下面被判为非法字节数。
     */
    if ((rx[1] & 0x7F) != func)
    {
        return -1;
    }
    // 异常响应：功能码最高位置 1，固定 5 字节
    if (rx[1] & 0x80)
    {
        return rx_len < 5 ? 0 : 5;
    }
    if (rx_len < 3)
    {
        return 0;
    }
    /*
     * 攒够 3 字节就改用响应**自己的**字节数字段，而不是按请求推算 ——
     * 这样从站少回几个寄存器（截短）也能正确切帧，不会一直等一个永远
     * 不会到齐的长度。
     */
    int bc = rx[2];
    if (bc < 2 || (bc & 1) || bc > 250)
    {
        return -1; /* 字节数必须是正的偶数；0 或奇数说明帧头是错位的 */
    }
    int total = 3 + bc + 2;
    if (total > MODBUS_ADU_MAX)
    {
        return -1;
    }
    return rx_len < total ? 0 : total;
}

int modbus_validate(const unsigned char *frame, int len,
                    unsigned char slave, unsigned char func)
{
    if (frame == NULL || len < 5)
    {
        return -1;
    }
    if (frame[0] != slave)
    {
        return -1;
    }
    if ((frame[1] & 0x7F) != func)
    {
        return -1;
    }
    unsigned short got = (unsigned short)(frame[len - 2] | (frame[len - 1] << 8));
    unsigned short want = modbus_crc16(frame, len - 2);
    return got == want ? 0 : -1;
}

/** 按倍率决定小数位数：scale 0.1 → 1 位，0.01 → 2 位，1 以上 → 0 位 */
static int decimals_for(float scale)
{
    if (scale >= 1.0f)
    {
        return 0;
    }
    if (scale >= 0.1f)
    {
        return 1;
    }
    if (scale >= 0.01f)
    {
        return 2;
    }
    return 3;
}

/** 把一个字段从寄存器字节解出来 */
static int decode_field(const ModbusField *f, const unsigned char *regs, int reg_bytes,
                        int off, float *out)
{
    switch (f->type)
    {
    case MB_U16:
        if (off + 2 > reg_bytes)
            return -1;
        *out = (float)((regs[off] << 8) | regs[off + 1]);
        return 2;

    case MB_I16:
        if (off + 2 > reg_bytes)
            return -1;
        // 先按 16 位有符号解释，再转 float —— 否则 0xFFFE 会变成 65534 而不是 -2
        *out = (float)(short)((regs[off] << 8) | regs[off + 1]);
        return 2;

    case MB_U32:
        if (off + 4 > reg_bytes)
            return -1;
        *out = (float)(((unsigned long)regs[off] << 24) |
                       ((unsigned long)regs[off + 1] << 16) |
                       ((unsigned long)regs[off + 2] << 8) |
                       (unsigned long)regs[off + 3]);
        return 4;

    case MB_F32:
    {
        if (off + 4 > reg_bytes)
            return -1;
        // 线上是大端。先拼成数值，再按【主机字节序】摆回内存交给 float。
        // 用 memcpy 而不是 union/指针强转 —— 后者违反严格别名规则，
        // -O2 下会优化出难以复现的错值。
        // （假设主机是小端：x86-64 与 aarch64 都是）
        unsigned long bits = ((unsigned long)regs[off] << 24) |
                             ((unsigned long)regs[off + 1] << 16) |
                             ((unsigned long)regs[off + 2] << 8) |
                             (unsigned long)regs[off + 3];
        unsigned char host[4] = {
            (unsigned char)(bits & 0xFF), (unsigned char)((bits >> 8) & 0xFF),
            (unsigned char)((bits >> 16) & 0xFF), (unsigned char)((bits >> 24) & 0xFF)};
        float fv;
        memcpy(&fv, host, 4);
        *out = fv;
        return 4;
    }
    }
    return -1;
}

/** decode_regs / modbus_decode 的公共实现。vals 可为 NULL（不需要数值时） */
static int decode_regs(const ModbusPoll *p, const unsigned char *regs, int reg_bytes,
                       float *vals, int vals_cap, char *out, int out_cap)
{
    int off = 0;
    int pos = 0;
    int fi = 0;

    if (p == NULL || p->fields == NULL || regs == NULL || out == NULL || out_cap <= 0)
    {
        return -1;
    }

    for (const ModbusField *f = p->fields; f->label != NULL; f++, fi++)
    {
        float v;
        int used = decode_field(f, regs, reg_bytes, off, &v);
        if (used < 0)
        {
            log_error("字段 %s 越界：需要 %d 字节，只剩 %d",
                      f->label, (f->type == MB_U16 || f->type == MB_I16) ? 2 : 4,
                      reg_bytes - off);
            return -1;
        }
        off += used;
        if (vals != NULL && fi < vals_cap)
        {
            vals[fi] = v * f->scale;
        }

        int n = snprintf(out + pos, out_cap - pos, "%s%s=%.*f%s",
                         pos == 0 ? "" : ",", f->label,
                         decimals_for(f->scale), (double)(v * f->scale),
                         f->unit != NULL ? f->unit : "");
        if (n < 0 || n >= out_cap - pos)
        {
            log_error("解码输出缓冲不足（已用 %d / %d）", pos, out_cap);
            return -1;
        }
        pos += n;
    }
    return pos;
}

int modbus_decode(const ModbusPoll *p, const unsigned char *regs, int reg_bytes,
                  char *out, int out_cap)
{
    return decode_regs(p, regs, reg_bytes, NULL, 0, out, out_cap);
}

/* ══════════════════════════════════════════════════════════════
 *  内部：上行出口
 * ══════════════════════════════════════════════════════════════ */

/**
 * 组一帧上行消息并交出去
 *
 * 线上格式：[conn_type][id_len=2][msg_len][slave][kind][msg...]
 * kind = 记录下标（常规数据）或 MODBUS_IDX_ALARM（告警/恢复）
 */
static int send_up(unsigned char slave, unsigned char kind,
                   const char *text, int text_len)
{
    char frame[128];
    if (text_len < 0 || text_len > MODBUS_MSG_MAX)
    {
        log_error("上行消息长度 %d 超过上限 %d", text_len, MODBUS_MSG_MAX);
        return -1;
    }
    frame[0] = MODBUS_CONN_TYPE;
    frame[1] = MODBUS_ID_LEN;
    frame[2] = (char)text_len;
    frame[3] = (char)slave;
    frame[4] = (char)kind;
    if (text_len > 0)
    {
        memcpy(frame + 5, text, text_len);
    }
    return app_device_sendUp(frame, 5 + text_len);
}

/* ══════════════════════════════════════════════════════════════
 *  内部：告警边沿
 * ══════════════════════════════════════════════════════════════ */

/**
 * 逐字段判阈值，**只在边沿上报**
 *
 * 电平触发就是告警风暴：越限后每个轮询周期报一条，1 秒一条、一晚上几万条。
 * 所以只在「正常 → 越限」和「越限 → 正常」两个边沿各报一次，持续越限不再报。
 */
static void check_alarms(int idx, const ModbusPoll *p, const float *vals, int val_count)
{
    int fi = 0;
    for (const ModbusField *f = p->fields; f->label != NULL && fi < val_count; f++, fi++)
    {
        // hi == 0 / lo == 0 表示该方向不判 —— 0 是很常见的正常值，
        // 拿它当「不判」的哨兵意味着没法设「大于 0 就报警」，这是个已知取舍。
        // 判定抽到 field_over()，与快照共用同一套逻辑，防止两处阈值漂移
        float limit = 0.0f;
        int over = field_over(f, vals[fi], &limit);

        // 缓冲上限和 send_up 的检查对齐（MODBUS_MSG_MAX），这样下面的
        // 「n 超了就丢弃」等价于「send_up 会拒绝的都不发」，两者不会打架
        char msg[MODBUS_MSG_MAX + 1];
        int n;
        int next_state; // 只在发送成功后才提交，见下
        if (over && !g_alarm[idx][fi])
        {
            next_state = 1;
            n = snprintf(msg, sizeof(msg), "ALARM %s=%.*f%s%s%.*f",
                         f->label, decimals_for(f->scale), (double)vals[fi],
                         f->unit != NULL ? f->unit : "",
                         vals[fi] > limit ? ">" : "<",
                         decimals_for(f->scale), (double)limit);
        }
        else if (!over && g_alarm[idx][fi])
        {
            next_state = 0;
            n = snprintf(msg, sizeof(msg), "CLEAR %s=%.*f%s",
                         f->label, decimals_for(f->scale), (double)vals[fi],
                         f->unit != NULL ? f->unit : "");
        }
        else
        {
            continue; // 无边沿，不上报
        }

        /*
         * snprintf 返回的是「本来要写多少」，不是「实际写了多少」。
         * 被截断时 n 会大于缓冲容量，而 send_up 只挡 > MODBUS_MSG_MAX 的，
         * 于是 n 落在 (sizeof(msg), MODBUS_MSG_MAX] 这段时它会照着 n 去
         * memcpy，读越界的栈。所以这里必须拦住截断，不能只判 n > 0。
         */
        if (n <= 0 || n > MODBUS_MSG_MAX)
        {
            log_error("记录 %d 字段 %s 的告警消息过长（需 %d 字节，上限 %d），丢弃这条边沿",
                      idx, f->label, n, MODBUS_MSG_MAX);
            continue;
        }

        /*
         * 顺序是「先发，发成功了才提交状态」—— 反过来会**永久丢告警**。
         *
         * send_up 是可能失败的：上行缓冲区满、线程池注册任务失败，都会
         * 让它返回 -1，那一帧就真的没了。若此时 g_alarm 已经写成「已上报」，
         * 这条边沿再也不会触发 —— 现场看一切正常，实际告警从没出去过，
         * 而且下个周期不会重试。
         *
         * 不提交的话，下一个轮询周期同一条边沿会重新命中并重试；
         * 代价只是持续失败时每个周期多一次尝试。
         */
        if (send_up(p->slave, MODBUS_IDX_ALARM, msg, n) != 0)
        {
            log_error("记录 %d 字段 %s 的告警上报失败，状态不提交，下个周期重试",
                      idx, f->label);
            continue;
        }
        g_alarm[idx][fi] = next_state;

        if (next_state)
        {
            log_error("记录 %d 字段 %s 越限：%.*f（阈值 %.*f）", idx, f->label,
                      decimals_for(f->scale), (double)vals[fi],
                      decimals_for(f->scale), (double)limit);
        }
        else
        {
            log_debug("记录 %d 字段 %s 恢复正常", idx, f->label);
        }
    }
}

/* ══════════════════════════════════════════════════════════════
 *  内部：事务调度
 * ══════════════════════════════════════════════════════════════ */

/** 丢掉累积缓冲最前面的 n 字节 */
static void rx_drop(int n)
{
    if (n <= 0)
    {
        return;
    }
    if (n >= g_rx_len)
    {
        g_rx_len = 0;
        return;
    }
    memmove(g_rx, g_rx + n, g_rx_len - n);
    g_rx_len -= n;
}

/** 排下一条记录的下一轮时刻 */
static void schedule_next(int idx)
{
    if (idx < 0 || idx >= g_poll_count || g_polls[idx].period_ms == 0)
    {
        return;
    }
    long period = (long)g_polls[idx].period_ms;
    g_due[idx] += period;

    /*
     * 落后太多就跳到下一个整周期。
     * 不这么做的话，一次长阻塞（比如读线程被 mq_send 卡住）之后会攒下一串
     * 「补发」，把总线瞬间打满 —— 而现场关心的是当前值，不是补历史。
     */
    long now = g_now_ms();
    if (g_due[idx] <= now)
    {
        long skipped = (now - g_due[idx]) / period + 1;
        g_due[idx] += skipped * period;
    }
}

/** 事务收尾：回 IDLE、排下一轮、清残包 */
static void finish_transaction(void)
{
    schedule_next(g_cur);
    g_state = ST_IDLE;
    g_rx_len = 0; /* 从站不该主动发；留着只会污染下一个事务 */
    g_cur = -1;
}

/** 把请求写上线，并从「返回」这一刻起算响应超时 */
static int send_request(void)
{
    if (app_device_writeFrame((char *)g_req, g_req_len) != 0)
    {
        log_error("Modbus 请求发送失败");
        return -1;
    }
    /*
     * app_device_writeFrame 内部已经 tcdrain 过、并等过了模块释放 DE 的 guard，
     * 所以从它返回的这一刻总线才算空闲，超时也从这里起算 —— 而不是从 write 返回起算
     */
    g_deadline_ms = g_now_ms() + MODBUS_RESP_TIMEOUT_MS;
    g_state = ST_WAIT;
    return 0;
}

/** 开始一次事务 */
static int start_transaction(int idx)
{
    const ModbusPoll *p = &g_polls[idx];
    int n = modbus_build_request(p->slave, p->func, p->start_reg,
                                 p->reg_count, g_req, (int)sizeof(g_req));
    if (n < 0)
    {
        log_error("记录 %d 请求构造失败（slave=%d func=0x%02X count=%d）",
                  idx, p->slave, p->func, p->reg_count);
        return -1;
    }

    /*
     * 每次事务前把两侧缓冲成对清掉：
     *   tcflush 清的是内核 FIFO，清不掉我们自己的 g_rx —— 只清一个的话，
     *   上一次的半包会和这一次的响应拼在一起，拼出一条永远校验不过的假帧
     */
    if (g_device != NULL)
    {
        tcflush(g_device->fd, TCIFLUSH);
    }
    g_rx_len = 0;
    g_req_len = n;
    g_retry = 0;
    g_cur = idx;
    // 发送请求并返回其结果
    return send_request();
}

/** 收到一帧合法响应后的处理 */
static void handle_response(int total)
{
    const ModbusPoll *p = &g_polls[g_cur];
    unsigned char *f = g_rx;

    if (f[1] & 0x80)
    {
        // 异常响应：原样上报给云端。吞掉的话，现场表现是「什么都没发生」，
        // 没人查得出来从站在说「这个寄存器我不支持」
        char msg[32];
        int n = snprintf(msg, sizeof(msg), "EXC %d", f[2]);
        log_error("从站 %d 功能码 0x%02X 返回异常码 %d", p->slave, p->func, f[2]);
        if (n > 0)
        {
            send_up(p->slave, (unsigned char)g_cur, msg, n);
        }
    }
    else
    {
        int bc = f[2];
        float vals[MODBUS_MAX_FIELD];
        char text[MODBUS_MSG_MAX + 1];
        int n = decode_regs(p, f + 3, bc, vals, MODBUS_MAX_FIELD, text, (int)sizeof(text));
        if (n < 0)
        {
            log_error("从站 %d 响应解码失败", p->slave);
        }
        else
        {
            send_up(p->slave, (unsigned char)g_cur, text, n);
            check_alarms(g_cur, p, vals, MODBUS_MAX_FIELD);
            /* 快照更新放在解码成功之后：融合判断读到的必须是"有效的一次采集" */
            snapshot_update(g_cur, p, vals);
        }
    }

    // 之前判过离线的话，收到响应就自动恢复 —— 这就是探活
    if (g_offline[g_cur])
    {
        g_offline[g_cur] = 0;
        log_debug("从站 %d 恢复在线", p->slave);
    }
    log_debug("事务完成：记录 %d，%d 字节", g_cur, total);

    finish_transaction();
}

/* ══════════════════════════════════════════════════════════════
 *  钩子
 * ══════════════════════════════════════════════════════════════ */

int app_modbus_postRead(char *data, int len)
{
    if (len > 0)
    {
        // 还剩的空位装不下这次新数据
        if (len > (int)sizeof(g_rx) - g_rx_len)
        {
            // Modbus 帧没有帧头，没法像 app_uart 那样「丢老保新」自愈 ——
            // 只能整块清掉，从头开始找
            log_error("Modbus 累积缓冲满（%d 字节），整块丢弃", g_rx_len);
            g_rx_len = 0;
        }
        memcpy(g_rx + g_rx_len, data, len);
        g_rx_len += len;
    }

    // 不在等响应时收到的字节是「迟到的」或「不请自来的」：
    // Modbus 从站绝不主动发，所以这些字节只可能污染下一个事务
    if (g_state != ST_WAIT || g_cur < 0)
    {
        if (len > 0)
        {
            log_debug("非等待期收到 %d 字节，丢弃", g_rx_len);
            g_rx_len = 0;
        }
        return 0;
    }

    for (;;)
    {
        int total = modbus_rsp_len(g_polls[g_cur].slave, g_polls[g_cur].func,
                                   g_rx, g_rx_len);
        if (total == 0)
        {
            return 0; // 还需要更多字节
        }
        if (total < 0)
        {
            /*
             * 开头不是合法帧（垃圾 / 回显 / 长度字段非法）：
             * 只丢 1 字节重新对齐。整块清空会把后面真正的响应一起吞掉 ——
             * 而回显和响应往往就贴在同一个 read 里回来
             */
            rx_drop(1);
            continue;
        }

        if (modbus_validate(g_rx, total, g_polls[g_cur].slave, g_polls[g_cur].func) != 0)
        {
            log_debug("CRC 校验失败（%d 字节），丢 1 字节重同步", total);
            // 丢 1 字节而不是整帧：帧边界本身可能就是错的（前面混进了垃圾）
            rx_drop(1);
            continue;
        }

        handle_response(total);
        return 0;
    }
}

void app_modbus_onIdle(Device *device)
{
    // 轮询表未初始化或为空
    if (g_polls == NULL || g_poll_count <= 0)
    {
        return;
    }

    /*
     * tick 周期跟着状态走：等响应时调快（早点发现字节到齐），空闲时放慢。
     * app_device 每轮循环重新读 poll_timeout_ms，所以这里改了下一轮就生效。
     */
    // 按当前状态机状态，把下一轮 poll() 的超时在「忙」和「闲」两档之间切换。
    device->poll_timeout_ms = (g_state == ST_WAIT) ? MODBUS_TICK_BUSY_MS
                                                   : MODBUS_TICK_IDLE_MS;

    long now = g_now_ms();

    if (g_state == ST_WAIT)
    {
        if (now < g_deadline_ms)
        {
            return; // 还没超时，继续等
        }
        if (g_retry < MODBUS_RETRY_MAX)
        {
            g_retry++;
            log_debug("从站 %d 响应超时，第 %d/%d 次重试",
                      g_polls[g_cur].slave, g_retry, MODBUS_RETRY_MAX);
            if (send_request() == 0)
            {
                return;
            }
        }
        // 重试用完：判离线，但轮询节奏照常 —— 这就是探活，收到响应自动恢复
        if (!g_offline[g_cur])
        {
            g_offline[g_cur] = 1;
            snapshot_setOffline(g_cur); /* 快照保留最后一次的值，只把 online 置 0 */
            log_error("从站 %d 连续 %d 次无响应，判定离线",
                      g_polls[g_cur].slave, MODBUS_RETRY_MAX + 1);
        }
        finish_transaction();
        return;
    }

    // IDLE：挑最早到点的那条记录
    int pick = -1; // 最早到点的那条记录的索引
    // 遍历所有轮询记录，找出最早到点的那条记录
    for (int i = 0; i < g_poll_count; i++)
    {
        // 该记录还没到点
        if (g_due[i] > now)
        {
            continue;
        }
        // 还没选过，或这条比已选中的更早到点
        if (pick < 0 || g_due[i] < g_due[pick])
        {
            pick = i;
        }
    }
    if (pick < 0)
    {
        return;
    }

    if (start_transaction(pick) != 0)
    {
        // 构造/发送失败也要排下一轮，否则这条记录会卡在「永远到点」，
        // 每次 tick 都重试一次，变成忙等
        finish_transaction();
    }
}

int app_modbus_preWrite(char *data, int len)
{
    (void)data;
    /*
     * 只读 MVP：显式拒绝一切下行写。
     *
     * 绝不能返回 0 静默吞掉 —— 架构里 write_task_func 还在，云端往
     * remote_to_gateway 发一条消息就会走到这里；静默吞掉的话，哪天有人
     * 误发了一条控制命令，现场表现是「什么都没发生」，没人查得出来。
     */
    log_error("只读模式，拒绝下行写（%d 字节）", len);
    return -1;
}

/* ══════════════════════════════════════════════════════════════
 *  初始化
 * ══════════════════════════════════════════════════════════════ */

void app_modbus_reset(void)
{
    g_state = ST_IDLE;
    g_cur = -1;
    g_retry = 0;
    g_req_len = 0;
    g_rx_len = 0;
    g_deadline_ms = 0;
    memset(g_alarm, 0, sizeof(g_alarm));
    memset(g_offline, 0, sizeof(g_offline));

    /* 快照是跨线程读的，清空也要在锁里做 */
    pthread_mutex_lock(&g_snap_mtx);
    memset(g_snap, 0, sizeof(g_snap));
    pthread_mutex_unlock(&g_snap_mtx);

    long now = g_now_ms();
    for (int i = 0; i < MODBUS_MAX_POLL; i++)
    {
        // 首轮不在 t=0 就发，而是等满一个周期 —— 否则调度计数会多出一次
        g_due[i] = (i < g_poll_count) ? now + (long)g_polls[i].period_ms : 0;
    }
}

/* ══════════════════════════════════════════════════════════════
 *  采集快照的对外 API（阶段 4：融合判断读它）
 * ══════════════════════════════════════════════════════════════ */

int app_modbus_getPollCount(void)
{
    /*
     * g_polls / g_poll_count 只在 init（或测试的 setPolls）里赋值，
     * 那都发生在读线程启动之前 —— 之后只读，所以这里不加锁是安全的。
     */
    return g_poll_count;
}

int app_modbus_getSnapshot(int idx, ModbusPollSnap *out)
{
    if (out == NULL || idx < 0 || idx >= MODBUS_MAX_POLL)
    {
        return -1;
    }
    pthread_mutex_lock(&g_snap_mtx);
    *out = g_snap[idx];
    pthread_mutex_unlock(&g_snap_mtx);
    /* 内容可能是空的（n == 0 / updated_ms == 0）：新鲜度由调用方判，见头文件 */
    return 0;
}

/** 校验一条轮询记录，顺带数出字段总寄存器数 */
static int validate_poll(const ModbusPoll *p, int idx)
{
    if (p->slave == 0 || p->slave > 247)
    {
        log_error("记录 %d：从站地址 %d 非法（必须 1~247）", idx, p->slave);
        return -1;
    }
    if (p->func != 0x03 && p->func != 0x04)
    {
        log_error("记录 %d：只读模式只支持功能码 0x03/0x04，收到 0x%02X", idx, p->func);
        return -1;
    }
    if (p->reg_count == 0 || p->reg_count > MODBUS_MAX_REG)
    {
        log_error("记录 %d：寄存器数 %d 非法（1~%d）", idx, p->reg_count, MODBUS_MAX_REG);
        return -1;
    }
    if (p->period_ms == 0)
    {
        log_error("记录 %d：轮询周期不能为 0", idx);
        return -1;
    }
    if (p->fields == NULL)
    {
        log_error("记录 %d：字段表为空", idx);
        return -1;
    }

    int sum = 0;
    int fc = 0;
    for (const ModbusField *f = p->fields; f->label != NULL; f++, fc++)
    {
        if (fc >= MODBUS_MAX_FIELD)
        {
            log_error("记录 %d：字段数超过上限 %d", idx, MODBUS_MAX_FIELD);
            return -1;
        }
        if (f->type != MB_U16 && f->type != MB_I16 &&
            f->type != MB_U32 && f->type != MB_F32)
        {
            log_error("记录 %d 字段 %s：类型非法", idx, f->label);
            return -1;
        }
        sum += (f->type == MB_U16 || f->type == MB_I16) ? 1 : 2;
    }
    if (fc == 0)
    {
        log_error("记录 %d：字段表里一个字段都没有", idx);
        return -1;
    }
    // 这个不一致是最容易犯又最难查的错：字段表改了、reg_count 忘了改，
    // 结果是少读几个寄存器、解码时越界，而日志里不会有任何提示
    if (sum != p->reg_count)
    {
        log_error("记录 %d：字段共占 %d 个寄存器，但 reg_count 写的是 %d",
                  idx, sum, p->reg_count);
        return -1;
    }
    // 响应长度必须塞得进上行出口：5 + 2N <= MODBUS_MSG_MAX
    if (5 + 2 * (int)p->reg_count > MODBUS_MSG_MAX)
    {
        log_error("记录 %d：%d 个寄存器解码后的文本可能超过上行上限 %d",
                  idx, p->reg_count, MODBUS_MSG_MAX);
        return -1;
    }
    return 0;
}

int app_modbus_init(Device *device)
{
    if (device == NULL)
    {
        log_error("设备实例为空");
        return -1;
    }
    if (g_polls == NULL)
    {
        g_polls = g_default_polls;
        g_poll_count = (int)(sizeof(g_default_polls) / sizeof(g_default_polls[0]));
    }
    if (g_poll_count <= 0 || g_poll_count > MODBUS_MAX_POLL)
    {
        log_error("轮询记录数 %d 非法（1~%d）", g_poll_count, MODBUS_MAX_POLL);
        return -1;
    }
    for (int i = 0; i < g_poll_count; i++)
    {
        if (validate_poll(&g_polls[i], i) != 0)
        {
            return -1;
        }
    }

    /*
     * 配置串口。参数（波特率/校验位/停止位）由 app_serial.c 一次设好，
     * 本函数不重复设置 —— 那是责任重叠，以后不知道该改哪边（见 app_modbus.h 顶部）。
     *
     * ⚠️ 这一步曾经漏掉过：单元测试把 writeFrame 桩掉了、直接驱动 post_read，
     *    从头到尾不碰真 tty，所以 85 条断言全绿也没发现 —— 切到真设备后端口
     *    停在默认的规范模式（带 ECHO/ICRNL、按换行切帧），二进制帧根本递不上来。
     */
    if (app_serial_init(device) != 0)
    {
        log_error("串口初始化失败: %s", device->filename);
        return -1;
    }
    // 清掉上一次运行的残留字节（内核 FIFO 侧；应用层的 g_rx 由 reset 清）
    tcflush(device->fd, TCIOFLUSH);

    g_device = device;
    app_modbus_reset();

    // 装钩子
    device->post_read = app_modbus_postRead;
    device->pre_write = app_modbus_preWrite;
    device->on_idle = app_modbus_onIdle;
    device->poll_timeout_ms = MODBUS_TICK_IDLE_MS;

    log_debug("Modbus 主站初始化成功：%d 条轮询记录", g_poll_count);
    return 0;
}

/* ══════════════════════════════════════════════════════════════
 *  测试注入
 * ══════════════════════════════════════════════════════════════ */

void app_modbus_setClock(long (*fn)(void))
{
    g_now_ms = (fn != NULL) ? fn : app_common_getMonoTimeMs;
}

void app_modbus_setPolls(const ModbusPoll *polls, int count)
{
    g_polls = polls;
    g_poll_count = count;
}
