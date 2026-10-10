/**
 * @file    ai_capture.h
 * @brief   视觉支线的取帧层：V4L2 取 MJPG → 解码 → letterbox → 模型输入
 *
 * 数据流：
 *
 *     /dev/v4l/by-path/...  ──DQBUF──▶ MJPG 码流 ──libjpeg-turbo──▶ RGB 640×480
 *                                                                      │
 *                                                       letterbox（补边）
 *                                                                      ▼
 *                                              模型输入 RGB 640×640（1228800 B）
 *
 * 设计要点（都是实测换来的，细节见 docs/note.md「阶段 3a」）：
 *
 *  - **设备路径用 by-path，不用 /dev/videoN** —— 拔插后 videoN 会变。
 *  - **只处理最新一帧**：出帧比处理快，逐帧处理会让延迟堆到 100 ms 量级；
 *    排空队列只留最新那帧，延迟回到一帧以内。
 *  - **帧率不是固定属性**：UVC 的自动曝光会拉长曝光时间、把帧率拖到 1/3，
 *    所以 `ai_capture_open` 里显式关掉 `exposure_auto_priority`。
 *  - **坏帧要能跳过**：libjpeg 默认的错误处理器会直接 `exit()`，这里换成了
 *    `setjmp/longjmp`，解不开的帧返回 `AI_CAP_SKIP`。
 *
 * 本模块**不依赖 librknnrt**，可以单独编译测试。
 */
#if !defined(__AI_CAPTURE_H)
#define __AI_CAPTURE_H

#include <stdint.h>

/* 对外必须是 C 链接 —— 本模块内部是 C++（RAII 管 fd/mmap/解压对象），
 * 但调用方（以及将来的 C 侧代码）看到的是一个普通的 C 接口。
 * 先例见 Thirdparty/cJSON/cJSON.h。 */
#if defined(__cplusplus)
extern "C"
{
#endif

/* ═══════════════ 换摄像头 / 换模型只改这一段 ═══════════════ */

#define AI_CAP_W 640
#define AI_CAP_H 480
#define AI_MODEL_W 640
#define AI_MODEL_H 640
#define AI_MODEL_BYTES (AI_MODEL_W * AI_MODEL_H * 3)

/* MJPG 而不是 YUYV：带宽 1.84 MB/s(8%) vs 18.43 MB/s(75%)。
 * UVC 走等时传输，主机按**协商的格式**预留带宽、不是按实际帧数。 */
#define AI_CAP_FPS 30

/* letterbox 补边颜色。YOLOv5 训练时用的是 114（官方 RKNN demo 用的是 128）——
 * 前处理要和模型训练时一致，所以取 114。 */
#define AI_PAD_VAL 114

/* ══════════════════════════════════════════════════════════ */

/** `ai_capture_read()` 的返回值 */
#define AI_CAP_OK     0    /**< 拿到一帧，模型输入已写好 */
#define AI_CAP_SKIP   1    /**< 这一帧跳过（超时/坏帧/被丢弃），重试即可 */
#define AI_CAP_LOST  (-1)  /**< **设备丢了**：调用方应 close 后重新 open */
#define AI_CAP_FATAL (-2)  /**< 不可恢复（格式协商失败、编程错误），别重试 */

/** 不透明句柄 */
typedef struct AiCapture AiCapture;

/** letterbox 的换算参数。后处理做坐标反映射时**必须用同一组**，
 *  两边算法不一致框就会整体偏。 */
typedef struct
{
    float scale;      /**< 缩放比。640×480 → 640×640 时是 1.0（纯补边） */
    int   pad_left;
    int   pad_top;
    int   pad_right;
    int   pad_bottom;
} AiLetterbox;

/** 运行统计。用来发现「帧率悄悄掉了」这类问题 */
typedef struct
{
    uint64_t frames_ok;      /**< 成功取到并转好的帧数 */
    uint64_t frames_skipped; /**< 主动丢掉的帧数（坏帧 / 让位给新帧） */
    uint64_t timeouts;       /**< poll 超时次数 */
} AiCaptureStats;

/**
 * 打开设备并开始取流：协商格式 → 申请缓冲 → mmap → STREAMON。
 *
 * 设备不在、格式协商被驱动改掉、或不是 capture+streaming 节点，都会返回 NULL
 * （原因用 `ai_capture_lastError()` 取）。**调用方应当退避重试**，
 * 不要把它当成致命错误退出 —— 摄像头被拔掉是正常运维动作。
 *
 * @param dev_path  用 /dev/v4l/by-path/... ，不要写死 /dev/videoN
 * @return 句柄；失败返回 NULL
 */
AiCapture *ai_capture_open(const char *dev_path);

/**
 * 取一帧并转成模型输入。
 *
 * 内部顺序：排空队列只留最新帧 → 解码 → letterbox → 写进 model_input。
 * 注意 **缓冲在解码之后就还给驱动了**，推理期间不占用驱动缓冲。
 *
 * @param model_input  出参，必须是 AI_MODEL_BYTES 字节（RGB888，NHWC）
 * @param timeout_ms   等第一帧的上限；一般给 2000
 * @return AI_CAP_OK / AI_CAP_SKIP / AI_CAP_LOST / AI_CAP_FATAL
 */
int ai_capture_read(AiCapture *c, uint8_t *model_input, int timeout_ms);

/** 关闭：STREAMOFF → munmap → close。顺序不能反（先停生产者再切资源）。 */
void ai_capture_close(AiCapture *c);

/** 最近一次错误的可读描述。返回的指针归本模块所有，不要 free。 */
const char *ai_capture_lastError(const AiCapture *c);

/** 最近的 letterbox 换算参数（后处理反映射要用） */
void ai_capture_getLetterbox(const AiCapture *c, AiLetterbox *out);

/** 取运行统计 / 清零（清零时把帧计数归零，方便按周期算帧率） */
void ai_capture_getStats(const AiCapture *c, AiCaptureStats *out);
void ai_capture_resetStats(AiCapture *c);

/* ─────────────── 以下为纯函数，供脱机单测（不碰设备、不依赖 libjpeg） ─────────────── */

/**
 * 等比缩放 + 居中补边到 dw×dh，输出 RGB888。
 *
 * 补边的**不对称分配**（`left = w/2, right = w - left`）是照官方 demo
 * `rknn_yolov5_demo/src/preprocess.cc:17-34` 抄的：奇数差时多的一行给右侧/下侧。
 *
 * ⚠️ 640×480 → 640×640 时 `scale = min(640/640, 640/480) = 1.0`，
 * 即**不重采样、只是上下各补 80 行灰边**，走的是逐行拷贝的快路径。
 * 通用双线性在这条路上会被白算（实测慢 25 倍），所以两条路都留着。
 *
 * @param out  可为 NULL。非 NULL 时回填换算参数，供后处理反映射使用
 */
void ai_letterbox_rgb(const uint8_t *src, int sw, int sh,
                      uint8_t *dst, int dw, int dh, AiLetterbox *out);

#if defined(__cplusplus)
}   /* extern "C" */
#endif

#endif /* __AI_CAPTURE_H */
