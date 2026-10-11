/**
 * @file model_ota.h
 * @brief 模型 OTA 的**下载侧** —— `update` 子进程干的活（阶段 5）。
 *
 * 分工（详见 model_store.h 的"三方分工"）：
 *   app      收 MQTT 命令、校验、写 `pending.json`、回执
 *   **update** ← 本模块：认领 pending → 下载 → 校验 → 落盘 → 写 `candidate` → 写结果
 *   gateway-ai 看到 candidate → 真加载一次 → 提交
 *
 * ⚠️ **update 永远不写 `active`** —— 它没有能力验证一个模型能不能用（那要 `rknn_init`，
 *    只有链了 librknnrt 的 AI 进程能做）。它只把候选文件准备好。
 *    这条边界就是"不变砖"的第二条腿。
 *
 * ⚠️ **本模块的任何路径都不许让进程非零退出**：`update` 在守护进程里的
 *    `reboot_on_failure=1`，失败累计 11 次就是一次**整机重启** ——
 *    现场表现是"下个模型把板子重启了"，没人能往这上面想。
 */
#ifndef __MODEL_OTA_H
#define __MODEL_OTA_H

#include "model_store.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 一条模型更新命令（= `pending.json` 的内容） */
typedef struct
{
    char      cmd_id[MODEL_CMD_ID_MAX];
    char      name[MODEL_NAME_MAX];
    char      stem[MODEL_STEM_MAX];   /* 落盘用的文件名主干，= name */
    int       version;
    char      sha256[MODEL_SHA_HEX];
    char      url[MODEL_URL_MAX];
    long long bytes;                  /* 声明的大小，0 = 未知（不预检空间，靠 max_bytes 兜底） */
    char      labels[MODEL_LABELS_MAX][MODEL_LABEL_LEN];
    int       labels_count;
    long long ts_ms;
} ModelTask;

/**
 * 解析一条模型命令（**纯函数，不做 IO**）。
 * 校验顺序是先便宜后昂贵：长度 → JSON → cmd → cmd_id → name → version →
 * sha256 → url（含 host 白名单）→ labels。
 *
 * @return 0 成功；-1 失败（*err 有效）
 */
int model_task_parse(const char *json, int len, ModelTask *out, int *err);

/**
 * URL 的 host 是否在 `MODEL_OTA_HOSTS` 白名单里。
 *
 * ⚠️ 不是洁癖：MQTT 下行**没有鉴权**，能发布到该主题的人就能让板子去下任意 URL。
 *    比对时要求 host 后紧跟 `:` 或 `/` 或结束 —— 否则 `127.0.0.1.evil.com`
 *    会以"前缀匹配"的名义溜过去。
 */
int model_host_allowed(const char *url);

/** 写 `pending.json`（app 侧调用；也供测试造夹具） */
int model_task_writePending(const ModelTask *t);

/** 读 `pending.json`。@return 0 有；1 没有；-1 坏了 */
int model_task_readPending(ModelTask *t, int *err);

/**
 * 下载到一个文件。
 *
 * **不复用 `ota_http_download`**：那个函数的错误路径泄漏 `FILE*` 与 curl handle、
 * **没有任何超时**（挂死会静默拖住整个 update 进程），而且它的调用方是
 * "先 unlink 再下"的写法 —— 那正是方案 §七 点名的、会把旧模型搞没的坑。
 *
 * 本函数的超时策略：`CONNECTTIMEOUT` + **低速超时**（`LOW_SPEED_LIMIT/TIME`），
 * **不用总 TIMEOUT** —— 慢而正常的链路会被总超时误杀。
 *
 * @param dst       目标路径（应为 `.part`）
 * @param max_bytes 超过就中止
 * @return 0 成功；-1 失败（*err 里写 MODEL_ERR_* 的名字）
 */
int model_http_download(const char *url, const char *dst, long long max_bytes,
                        char *err, int errlen);

/**
 * 跑一轮：认领 pending → 下载 → 校验 → 落盘 → 写 candidate → 写结果 → 删 pending。
 *
 * @return 1 = 没有待办（正常）；0 = 做完了（成功或失败，结果看 `dl_result.json`）；
 *         -1 = 参数/环境问题（调用方记日志后**继续循环，不要退出**）
 */
int model_ota_runOnce(void);

#ifdef __cplusplus
}
#endif

#endif /* __MODEL_OTA_H */
