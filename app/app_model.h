/**
 * @file app_model.h
 * @brief 模型 OTA 的**控制面入口** —— app 进程那一半（阶段 5）。
 *
 * 与 app_rules 的关系：**同一套骨架，两个不同的载荷**。
 *   app_rules 管 `remote_to_gateway/rules`（融合判定表，几百字节，自己消化）
 *   app_model 管 `remote_to_gateway/model`（模型更新命令，几百字节，**只是转发**：
 *             真正的大文件走 HTTP，由 update 进程下载）
 *
 * 为什么骨架是照抄而不是抽公共的：4b 那套刚在板子上验收通过，
 * 抽公共等于在被验证过的代码上动刀。这点重复是刻意买的保险。
 *
 * ══════════════════════════════════════════════════════════════
 *  线程模型（与 app_rules 完全一致）
 * ══════════════════════════════════════════════════════════════
 *
 *   paho 回调线程                     判定线程（app_vision 的 200ms tick）
 *   ─────────────                     ──────────────────────────────────
 *   onMqttMessage:                     poll:
 *     锁内一次 memcpy                    排空邮箱 → 校验 → 版本门
 *     （锁外啥也不做）                   → 写 pending.json / rollback.json
 *                                        → 立刻回 res=queued
 *                                        → 再轮询 dl_result / apply_result → 回执
 *
 * 两条纪律同 4b：**锁内只 memcpy**（paho 的接收线程是 MQTT 收包的唯一通道）、
 * **一切决定都在判定线程上做**（所以"同一时刻只有一个在途命令"这种状态不需要锁）。
 */
#ifndef __APP_MODEL_H
#define __APP_MODEL_H

/**
 * 注册 + 加载（启动时调一次）。调用点必须在判定线程创建之前
 * （与 app_rules_init 同理：此时消费者还不存在，注册无并发）。
 */
int app_model_init(void);

/** **paho 回调线程**：把 payload 拷进邮箱就返回，不做任何别的事 */
int app_model_onMqttMessage(const char *payload, int len);

/** **判定线程**：每个 tick 调一次（排空邮箱 + 推进回执重试） */
void app_model_poll(long now_ms);

/**
 * 同步处理一条命令并生成回执文本（给测试与 poll 共用）。
 *
 * @return 0 已受理；-1 被拒（回执里的 err= 说明原因）
 */
int app_model_handle(const char *json, int len, char *ack, int ack_cap);

/** 回执文本上限 */
#define APP_MODEL_ACK_MAX 96

/** 回执发送失败后的重试：次数与间隔（与 4b 的规则回执同一套有界重试） */
#ifndef APP_MODEL_RETRY_MS
#define APP_MODEL_RETRY_MS 5000
#endif
#ifndef APP_MODEL_MAX_TRY
#define APP_MODEL_MAX_TRY 3
#endif

#endif /* __APP_MODEL_H */
