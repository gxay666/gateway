/**
 * @file app_vision.h
 * @brief 视觉结论的接入点：**socket 服务端 + 唯一一个判定线程（T8）**
 *
 * 数据流：
 *
 *   gateway-ai ──Unix socket（SOCK_SEQPACKET）──▶ 本模块
 *      │                                              │
 *      │  V1|HELLO  模型名/哈希（云端归因用）           │ 每 200ms tick：
 *      │  V1|STATE  状态快照（cam/cls/seq）             │   读 Modbus 快照
 *      └──── 断线自己重连（退避 1→30s）                  │   → app_fusion 判定
 *                                                     │   → app_device_sendUpFrame
 *                                                     ▼   （conn_type 4 / 5）
 *
 * ══════════════════════════════════════════════════════════════
 *  三个设计决定（都会被面试追问）
 * ══════════════════════════════════════════════════════════════
 *
 * ① **判定只有一个执行者**（就是本模块的线程）。
 *    如果"Modbus 值变了判一次、视觉状态变了也判一次"，去重状态会被两个线程
 *    撕裂（谁先谁后、谁提交 last_key）。所以本线程每 200ms 无条件 tick 一次：
 *    读快照 → 判定 → 按需上报。判定是幂等的、快照是"最新值优先"，
 *    丢一次唤醒下个 tick 必然补上 —— 这就是**不需要 eventfd** 的理由。
 *    同一个 tick 顺带解决四件事：视觉失联超时、融合心跳、视觉心跳、
 *    MQTT 重连补发。
 *
 * ② **本线程绝不碰**：串口 fd、总线锁、mqtt client。
 *    它只调 app_device_sendUpFrame（和 Modbus 上行同一条路）、
 *    app_modbus_getSnapshot（唯一允许跨线程的数据 API，自带锁）、
 *    app_mqtt_isConnected（读一个 volatile 标志）。
 *    于是它与既有锁之间**零锁序交互**。
 *
 * ③ **线程归属**：socket、视觉状态、两个上报策略全部由本线程独占 ——
 *    和 app_modbus 的"读线程独占"是同一种设计语言。
 *    别为了"对称"再加一把锁，那只会多一个死锁面。
 */
#ifndef __APP_VISION_H
#define __APP_VISION_H

#include "app_fusion.h"

#if defined(__cplusplus)
extern "C"
{
#endif

/*
 * ⚠️ socket 路径的**单一来源是 makefile 的 VISION_SOCK 变量**（同一个 -D
 *    同时喂给 gateway 和 gateway-ai）。这里只兜底。
 */
#ifndef GATEWAY_VISION_SOCK
#define GATEWAY_VISION_SOCK "/run/gateway-vision.sock"
#endif

/** 超过这么久没收到结论 = 视觉失效（3 个 10 秒心跳） */
#ifndef VISION_STALE_MS
#define VISION_STALE_MS 30000
#endif

/** 判定线程的 tick 周期。比视觉心跳（10s）和失联阈值（30s）小两个量级，
 *  也比 Modbus 轮询周期（1000ms）小 5 倍 —— 判定延迟不可见 */
#ifndef VISION_TICK_MS
#define VISION_TICK_MS 200
#endif

/** 单条 IPC 消息上限（与 ai_link 的 AI_LINK_MSG_MAX 对应） */
#define VISION_IPC_MAX 256

/** 融合判断读哪个字段：轮询表里的标签（默认表是 T/H） */
#ifndef FUSION_TEMP_LABEL
#define FUSION_TEMP_LABEL "T"
#endif
#ifndef FUSION_HUM_LABEL
#define FUSION_HUM_LABEL "H"
#endif

/** 解析出来的一条 IPC 消息 */
#define VISION_MSG_INVALID 0
#define VISION_MSG_HELLO 1
#define VISION_MSG_STATE 2

typedef struct
{
    int       type; /* VISION_MSG_* */
    int       proto;
    /* HELLO */
    char      model_name[32];
    char      model_hash[16];
    int       labels;
    /* STATE */
    long long t;
    long long seq;
    int       chg;
    int       cam_ok;
    FusionVisionIn vis; /* 类别集合（不含 model —— 由 app_vision 从 HELLO 补进去）*/
} VisionMsg;

/**
 * @brief 解析一条 IPC 文本消息（纯函数，脱机可测）。
 *
 * 未知字段忽略（向前兼容：以后加字段不影响老版本），
 * 但**未知的类型 / 缺 proto / 格式错 → 整条丢弃**（返回 -1）。
 *
 * @param len 消息长度（SEQPACKET 有边界，不需要自己找结束符）
 * @return 0 成功；-1 = 无效
 */
int app_vision_parse(const char *buf, int len, VisionMsg *out);

/**
 * @brief 启动：创建 socket、起判定线程。
 *
 * ⚠️ 失败**只记日志、绝不拖累主链路** —— 串口采集是网关存在的理由，
 *    视觉/融合只是加分项（app_runner 里照这个语义调用）。
 * @return 0 成功；-1 失败（调用方记一条 ERROR 继续跑）
 */
int app_vision_start(void);

/**
 * @brief 停止：叫停线程、关 fd、删 socket 文件。可重复调用。
 *
 * ⚠️ 必须在 app_device_destroy() / app_mqtt_close() **之前**调用 ——
 *    线程还在跑的时候把上行缓冲区 free 掉就是 use-after-free。
 */
void app_vision_stop(void);

#if defined(__cplusplus)
}
#endif
#endif /* __APP_VISION_H */
