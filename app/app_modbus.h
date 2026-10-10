/**
 * @file app_modbus.h
 * @brief Modbus RTU 主站：主动轮询从站，把寄存器值解码成带标签文本上报。
 *
 * 与 app_uart.c（透传分帧）的根本区别：
 *   app_uart 是「设备说什么，我切什么」——事件驱动，被动
 *   app_modbus 是「我问什么，就知道该收多少」——主站驱动，主动
 *
 * 正因为主站知道自己发了什么请求，响应长度可以推出来，**不需要靠 3.5 字符
 * 静默间隔分帧**（那是从站的活）。这一点让整套协议逻辑能在没有硬件的 PC 上
 * 用单元测试覆盖：静默间隔在 PTY 上无法复现，而长度推导可以。
 *
 * ⚠️ 线程约定（破坏它会静默产生竞态）：
 *    本模块全部状态由【读线程】独占 —— post_read 和 on_idle 都在读线程上跑，
 *    这就是本设计不需要任何内部锁的前提。
 *    **唯一的例外是 app_modbus_getSnapshot() / app_modbus_getPollCount()**：
 *    前者自带锁、只做一份拷贝，供融合判断线程读"最近一次采集值"；
 *    后者读的 g_poll_count 在 init 之后只读。其余任何从别的线程调
 *    app_modbus_* 的代码都是在破坏这个前提。
 *
 * ⚠️ 串口参数（波特率/校验位/停止位）**故意不在这里定义**，归 app_serial.c 管。
 *    app_uart.c 里已写明项目原则：「两处都设会变成责任重叠，以后不知道该改哪边」。
 *    接真从站时按铭牌改 app_serial.c 顶部的 SERIAL_PARITY（工业常见 8E1）。
 */
#if !defined(__APP_MODBUS_H)
#define __APP_MODBUS_H

#include "app_device.h"

/* ══════════════════════════════════════════════════════════════
 *  时序参数 —— 按现场总线情况调
 * ══════════════════════════════════════════════════════════════ */

/** 响应超时（毫秒）。取 ≥300ms 是因为读线程可能被 mq_timedsend 阻塞最长达
 *  APP_POOL_SEND_TIMEOUT_MS（200ms）—— 这个上界由 app_pool.c 保证，别去掉：
 *  worker 会因等 mqtt_mtx 卡住（MQTT 重连线程持锁 connect 最长
 *  MQTT_CONNECT_TIMEOUT = 5 秒），队列满时无限阻塞会把读线程一起拖住。 */
#define MODBUS_RESP_TIMEOUT_MS 300
/** 超时后的重试次数，连续用完就判从站离线 */
#define MODBUS_RETRY_MAX 3
/** 空闲时的 tick 周期 */
#define MODBUS_TICK_IDLE_MS 10
/** 等响应时的 tick 周期 —— 调小是为了更快发现响应已到齐 */
#define MODBUS_TICK_BUSY_MS 2

/* ══════════════════════════════════════════════════════════════
 *  容量
 * ══════════════════════════════════════════════════════════════ */

/** 上行帧里设备 id 固定 2 字节：[从站地址, poll_index] */
#define MODBUS_ID_LEN 2
/** 上行 msg 上限 = 128 - 3(帧头) - 2(id) */
#define MODBUS_MSG_MAX 123
/** 一个 ADU 最长 256，但本项目上行出口只有 128 字节，取 64 足够且省心 */
#define MODBUS_ADU_MAX 64
/** 单次最多读 32 个寄存器（5 + 2×32 = 69 ≤ 123） */
#define MODBUS_MAX_REG 32
/** 轮询表最多几条记录 */
#define MODBUS_MAX_POLL 8
/** 每条记录最多几个字段 */
#define MODBUS_MAX_FIELD 8

/** 上行 JSON 的 conn_type（1 = 蓝牙透传，2 = 预留，3 = Modbus） */
#define MODBUS_CONN_TYPE 3

/** id 第二字节：这一帧是告警/恢复，而不是常规数据 */
#define MODBUS_IDX_ALARM 0xFE

/* ══════════════════════════════════════════════════════════════
 *  轮询表
 * ══════════════════════════════════════════════════════════════ */

typedef enum
{
    MB_U16, /* 无符号 16 位，吃 1 个寄存器 */
    MB_I16, /* 有符号 16 位，吃 1 个寄存器 */
    MB_U32, /* 无符号 32 位，吃 2 个寄存器（高字在前） */
    MB_F32, /* IEEE754 单精度，吃 2 个寄存器（高字在前） */
} ModbusType;

typedef struct
{
    const char *label; /* 标签，如 "T"；为 NULL 表示数组结束 */
    ModbusType type;
    float scale;       /* 倍率，如 0.1 —— 寄存器 265 -> 26.5 */
    const char *unit;  /* 单位，如 "C"；NULL = 不带 */
    float lo, hi;      /* 阈值。hi == 0 表示不判上限，lo == 0 表示不判下限 */
} ModbusField;

typedef struct
{
    unsigned char slave; /* 从站地址 1~247 */
    unsigned char func;  /* 0x03 读保持寄存器 / 0x04 读输入寄存器 */
    unsigned short start_reg;
    unsigned short reg_count; /* 必须等于 fields 各字段寄存器数之和 */
    unsigned int period_ms;   /* 轮询周期 */
    const ModbusField *fields;
} ModbusPoll;

/* ══════════════════════════════════════════════════════════════
 *  采集快照 —— 给融合判断用（阶段 4）
 *
 *  背景：解码后的值原本只存在于 handle_response() 的栈上，
 *  拼成上行文本就没了。融合判断需要"最近一次的值是多少"，
 *  所以留一份快照 —— 注意它是**最近一次成功解码**的拷贝，
 *  不是实时值，也不保证每个周期都被刷新（从站可能离线）。
 * ══════════════════════════════════════════════════════════════ */

/** 快照超过这个时间没更新就视为失效（3 倍以上轮询周期，默认表是 1000ms/条） */
#define MODBUS_STALE_MS 5000

typedef struct
{
    const char *label; /* 指向编译期只读表，跨线程安全 */
    float value;       /* **已乘过 scale** 的工程值，与上行文本一致 */
    float lo, hi;      /* 阈值，与 check_alarms 同源 */
    const char *unit;  /* 可为 NULL */
    int over;          /* 是否越限（与 check_alarms 共用同一个判定函数） */
} ModbusFieldSnap;

typedef struct
{
    long updated_ms;  /* 最近一次成功解码的单调时刻；0 = 从未 */
    int online;       /* 从站在线（与 g_offline 同源） */
    int n;            /* 有效字段数，0 = 还没有数据 */
    ModbusFieldSnap fields[MODBUS_MAX_FIELD];
} ModbusPollSnap;

/* ══════════════════════════════════════════════════════════════
 *  对外 API
 * ══════════════════════════════════════════════════════════════ */

/**
 * 初始化并把钩子装到 device 上（post_read / pre_write / on_idle / poll_timeout_ms）
 * @return 0:成功 -1:失败（轮询表非法）
 */
int app_modbus_init(Device *device);

/**
 * 轮询表条数（init 之后只读，任何线程可调）
 * @return 条数；未初始化返回 0
 */
int app_modbus_getPollCount(void);

/**
 * 取某条记录最近一次采集的快照 —— **拷贝语义，自带锁**。
 *
 * ⚠️ 这是本模块唯一允许跨线程调用的数据 API（详见文件头的线程约定）。
 *    返回的内容可能"空"：n == 0 或 updated_ms == 0 表示还没有数据，
 *    调用方要用 updated_ms 自己判新鲜度（见 MODBUS_STALE_MS）。
 *
 * @param idx 记录下标 [0, 条数)
 * @param out 非空，输出快照
 * @return 0 成功（内容可能为空）；-1 参数非法
 */
int app_modbus_getSnapshot(int idx, ModbusPollSnap *out);

/** 清空协议状态（半包缓冲、重试计数、告警边沿） */
void app_modbus_reset(void);

/** 读后处理钩子：把字节流切成完整响应帧 */
int app_modbus_postRead(char *data, int len);

/** 空闲钩子：推进轮询调度、判定响应超时与重试 —— 协议状态机跑在这里 */
void app_modbus_onIdle(Device *device);

/** 写前处理钩子：只读模式下**显式拒绝**一切下行写 */
int app_modbus_preWrite(char *data, int len);

/* ── 纯函数，可脱离线程/串口单独测 ── */

/** Modbus CRC16（多项式 0xA001 反射），返回寄存器值；上线时低字节在前 */
unsigned short modbus_crc16(const unsigned char *buf, int len);

/** 构造读寄存器请求 ADU（含 CRC）。返回帧长，-1 表示参数非法 */
int modbus_build_request(unsigned char slave, unsigned char func,
                         unsigned short start, unsigned short count,
                         unsigned char *out, int out_cap);

/**
 * 推导期望的响应长度（长度驱动分帧的核心）
 * @return >0 = 完整帧长；0 = 还需更多字节；-1 = 开头不是合法帧，应丢 1 字节重同步
 */
int modbus_rsp_len(unsigned char slave, unsigned char func,
                   const unsigned char *rx, int rx_len);

/** 校验完整帧：地址、功能码、字节数、CRC。0 = 通过，-1 = 不通过 */
int modbus_validate(const unsigned char *frame, int len,
                    unsigned char slave, unsigned char func);

/**
 * 把寄存器字节解码成带标签文本，如 "T=26.5,H=60.2"
 * @return 写入长度，-1 表示寄存器数不够或输出缓冲不足
 */
int modbus_decode(const ModbusPoll *p, const unsigned char *regs, int reg_bytes,
                  char *out, int out_cap);

/* ── 仅测试用 ── */

/** 注入时钟，让超时/重试/调度用例不必真 sleep */
void app_modbus_setClock(long (*fn)(void));
/** 注入轮询表，必须在 app_modbus_init 之前调用 */
void app_modbus_setPolls(const ModbusPoll *polls, int count);

#endif // __APP_MODBUS_H
