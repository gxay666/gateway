/**
 * @file    ai_engine.h
 * @brief   RKNN 推理封装：加载 .rknn → 推理 → 反量化 → NMS
 *
 * 对外是普通的 C 接口，内部是 C++（RAII 管 `rknn_context`）。
 *
 * 后处理（`process_head` / `nms_per_class`）是从 `Test/rknn_bringup.c` **逐字移植**的，
 * 刻意没改 —— 那是阶段 2 已经验证过的部分，出问题时能少一个可疑环节。
 *
 * ⚠️ 唯一新增的是 **letterbox 反映射**（`ai_engine_mapToSource`）。
 *    漏了这步的表现是「所有框整体下移 80 px」，看起来很像检测不准，
 *    很容易被误诊成模型问题 —— 其实是坐标没换算。
 *
 * 本模块依赖 `librknnrt.so`，**和 ai_capture 是分开的**：
 * 缺 librknnrt 时取帧部分仍能单独编译测试。
 */
#if !defined(__AI_ENGINE_H)
#define __AI_ENGINE_H

#include <stdint.h>
#include <stddef.h>       /* size_t */

#include "ai_capture.h"   /* 用 AI_MODEL_W / AI_MODEL_H / AiLetterbox */

#if defined(__cplusplus)
extern "C"
{
#endif

#define AI_MAX_DET  128

/** 一个检测框。坐标是**模型输入坐标系**（640×640），不是原图 */
typedef struct
{
    int   cls;
    float score;
    float x1, y1, x2, y2;
} AiDet;

typedef struct AiEngine AiEngine;

/**
 * 加载模型 + 标签。
 *
 * @param model_path   .rknn 文件路径
 * @param labels_path  标签文件，可为 NULL（类别显示为编号）
 * @param errbuf       失败时写入可读原因；可为 NULL
 * @param errlen       errbuf 的长度
 * @return 句柄；失败返回 NULL。
 *
 * ⚠️ **失败不代表该退出进程** —— 调用方应当**退避重试**而不是非零退出。
 *    原因见 ai_main.cpp 里加载模型那段的长注释：
 *    「模型没部署」是配置问题，重启修不好；而且模型 OTA 会短暂移除模型文件。
 */
AiEngine *ai_engine_load(const char *model_path, const char *labels_path,
                         char *errbuf, size_t errlen);

/** 释放句柄：rknn_destroy → 还模型内存 → 释放标签。传 NULL 安全。 */
void ai_engine_free(AiEngine *e);

/**
 * 推理一帧 + 后处理出 NMS 之后的框。
 * @param model_input  AI_MODEL_BYTES 字节的 RGB888（NHWC）
 * @param out          出参，至少 cap 个 AiDet
 * @return 保留的框数；-1 出错
 */
int ai_engine_infer(AiEngine *e, const uint8_t *model_input, AiDet *out, int cap);

/**
 * 把模型坐标系的框反映射回**原图**坐标系，并夹到画面内。
 *
 * ⚠️ 顺序是 **先减 pad 再除 scale**，反了框会整体偏。
 *    补边区域里的框会算出越界坐标，所以要 clamp。
 * @param lb  从 ai_capture_getLetterbox() 拿到的那组参数（**必须是同一组**）
 */
void ai_engine_mapToSource(const AiDet *d, const AiLetterbox *lb,
                           int src_w, int src_h,
                           float *x1, float *y1, float *x2, float *y2);

/** 类别名。越界或没加载标签时返回 "?" */
const char *ai_engine_className(const AiEngine *e, int cls);

/**
 * 模型字节的 FNV-1a 32 位哈希（加载时算一次）。
 *
 * 用途：**云端归因** —— 阶段 5 换模型后，结论里带的这个哈希能回答
 * "这条数据是哪个模型产出的"。用内容哈希而不是文件名/版本号：
 * 文件名会重复、内容不会。
 *
 * @return 8 位十六进制形式见 ai_main；本函数返回原始 32 位值（0 = 无效句柄）
 */
unsigned int ai_engine_modelHash(const AiEngine *e);

/** 标签数（= 模型输出类别数）。HELLO 里报给 app/云端做归因。0 = 无效句柄 */
int ai_engine_labelCount(const AiEngine *e);

const char *ai_engine_lastError(const AiEngine *e);

#if defined(__cplusplus)
}
#endif

#endif /* __AI_ENGINE_H */
