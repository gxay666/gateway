/**
 * @file ai_link.h
 * @brief 视觉进程 → app 进程的**单向结论通道**（Unix domain socket 客户端）
 *
 * 为什么是它：
 *   · 融合判断需要"画面里有没有人"，而 `ai/` 是独立进程（守护进程的第三个子进程），
 *     在此之前它**唯一的出口是日志** —— 两路数据各自成岛，没有 IPC。
 *   · `SOCK_SEQPACKET` 保留消息边界（不用自己做粘包），对端死亡有 EOF 通知。
 *   · app 侧 listen、本进程 connect + 退避重连：两边都可能先起，
 *     谁先谁后都不影响（和 ai_capture 的摄像头拔插自愈同一套语义）。
 *
 * ⚠️ 三条不能省的纪律：
 *   1. **发送非阻塞**：EAGAIN 就丢帧计数 —— 绝不因为对端不读而拖住推理循环
 *      （18fps 的实时性比"一条结论到达"重要得多）。
 *   2. **每次 send 带 MSG_NOSIGNAL**：对端挂着、我们又写了数据时，
 *      裸 send 会收到 SIGPIPE，默认动作是**进程死亡** —— 症状是
 *      "视觉进程莫名其妙重启"，而 daemon 2 秒后又把它拉起来，极难查。
 *      （ai_main 里另外还 signal(SIGPIPE, SIG_IGN)，两道防线。）
 *   3. **连接成功要重发 HELLO + 当前状态**：否则 app 在重连后拿着旧状态
 *      继续判定，融合结论会和画面脱节。
 *
 * 本文件**不依赖 rknn / libjpeg**，所以 PC 上能编能测（Test/ai_link_test.cpp）。
 */
#ifndef __AI_LINK_H
#define __AI_LINK_H

#include <stdint.h>

#if defined(__cplusplus)
extern "C"
{
#endif

/*
 * ⚠️ socket 路径的**单一来源是 makefile 的 VISION_SOCK 变量**（同一个 -D
 *    同时喂给 gateway 和 gateway-ai 两个目标）。这里只做兜底 ——
 *    两边各留一份默认值，迟早会不一致，那种故障现场是"ai 连不上，
 *    但 app 说自己在监听"，查起来要命。
 */
#ifndef GATEWAY_VISION_SOCK
#define GATEWAY_VISION_SOCK "/run/gateway-vision.sock"
#endif

/** 重连退避（毫秒），与 ai_capture 的摄像头拔插自愈同一套语义 */
#ifndef AI_LINK_BACKOFF_MIN_MS
#define AI_LINK_BACKOFF_MIN_MS 1000
#endif
#ifndef AI_LINK_BACKOFF_MAX_MS
#define AI_LINK_BACKOFF_MAX_MS 30000
#endif

/** 单条 IPC 消息上限（含结束符），app 侧按同一个值收 */
#define AI_LINK_MSG_MAX 256

/** 类别名最多几个 / 每个多长 —— 序列化超长会被截断，这里先立好预算 */
#define AI_LINK_MAX_CLS 8

    typedef struct AiLink AiLink;

    /**
     * 打开链路（**不连接**，只创建句柄）。连接由 ai_link_tick 推进。
     * @param sock_path NULL/空串 = 用 GATEWAY_VISION_SOCK
     * @return 句柄；NULL = 内存不足
     */
    AiLink *ai_link_open(const char *sock_path);

    /**
     * 推进连接状态机 —— 每个推理循环 tick 一次即可（内部按退避节流）。
     * @param now_ms 单调毫秒（由调用方给，便于测试注入）
     * @return 1 = 本次调用**刚连上**（调用方应立刻发 HELLO + 当前状态）；
     *         0 = 已连接（无需动作）；-1 = 未连接（在退避等待或刚失败）
     */
    int ai_link_tick(AiLink *l, long long now_ms);

    /** @return 1 = 当前是连接态；0 = 未连接 */
    int ai_link_isConnected(const AiLink *l);

    /**
     * 发 HELLO（每条连接成功一次；app 靠它拿到模型名/哈希做云端归因）
     * @return 0 成功；-1 = 未连接或发送失败（对端不读时丢帧，不阻塞）
     */
    int ai_link_sendHello(AiLink *l, const char *model, const char *hash, int labels);

    /**
     * 发一条状态快照（**不是事件**）：chg=1 表示这是去抖后的变化，0 = 心跳。
     *
     * ⚠️ `cam_ok` 是**取流是否可用**，不能省：画面里没有人有两种完全不同的含义 ——
     *    "看过了，没人"（cam=1, cls 为空）和"根本没看成"（cam=0）。
     *    融合判断必须区分它们，否则"摄像头坏了 + 高温"会被当成"无人 + 高温"
     *    报成散热故障，而真实情况是**我们看不见**。
     * @param mono_ms 单调毫秒（由调用方给，便于测试注入）
     * @param seq 序号（由调用方给，便于测试注入）
     * @param chg 1 = 去抖后的变化；0 = 心跳
     * @param cam_ok 1 = 取流正常；0 = 摄像头不在/失联（此时 cls 应为空）
     * @param cls_kv 形如 "person:0.92,dog:0.31"；无目标传 "" 或 NULL
     * @return 0 成功；-1 = 未连接或发送失败
     */
    int ai_link_sendState(AiLink *l, long long mono_ms, long long seq, int chg,
                          int cam_ok, const char *cls_kv);

    /** 关闭并释放（可传 NULL） */
    void ai_link_close(AiLink *l);

    /** 发送失败/丢帧累计次数（诊断用：非零说明对端不读或链路不稳） */
    unsigned long long ai_link_dropped(const AiLink *l);

#if defined(__cplusplus)
}
#endif
#endif /* __AI_LINK_H */
