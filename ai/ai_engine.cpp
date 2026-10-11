/**
 * @file    ai_engine.cpp
 * @brief   RKNN 推理封装的实现
 *
 * 硬件：RK3566 的 RKNN NPU（0.8 TOPS INT8），板端 runtime 1.6.0。
 *
 * 阶段 2 已实测的数字（面试口径）：
 *   · 量化掉点最大 1.7%（person 0.8415 → 0.8247，位移 3 px）
 *   · 板端单次推理 49.7 ms（含后处理）→ 等效 20 fps
 *   · 板端与 PC 模拟器**检测结果一致**（不是逐位相同 —— 有 LSB 级差异，
 *     第 5 个框分数差 0.011 ≈ 3 个量化步长，属正常）
 */

#include "ai_engine.h"
#include "model_store.h"  /* model_check_out_dims —— 纯函数，PC 上可单测 */
#include "ai_capture.h"   /* AI_MODEL_W/H */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <new>

/* 头文件**随仓库走**（Thirdparty/rknpu2/），不从板子的 /usr/include 摸 ——
 * 和 cJSON / log 的做法一致。理由不只是「方便」：
 * 板子上 `librknnrt.so` 是 1.6.0，编译用的头文件**必须和它版本对得上**，
 * 否则会编出一个 ABI 不匹配的二进制（症状是 rknn_init 直接失败）。
 * 把这个头文件固定下来，就等于把「编译期契约」也纳入版本控制。
 * ⚠️ 换 runtime 版本时这个头文件要跟着换。 */
#include "rknpu2/rknn_api.h"

/* ═══════════════════════ 后处理常量（同 rknn_bringup.c） ═══════════════════════ */

#define OBJ_CLASS_NUM  80
#define OBJ_THRESH     0.25f   /* 对齐板子 demo 的 box_conf_threshold */
#define NMS_THRESH     0.45f   /* 对齐板子 demo 的 nms_threshold */

/* YOLOv5 COCO 的 9 个 anchor，按 3 个检测头分三组（对应 mask） */
static const int ANCHORS[9][2] = {
    {10, 13},  {16, 30},   {33, 23},     /* stride 8  */
    {30, 61},  {62, 45},   {59, 119},    /* stride 16 */
    {116, 90}, {156, 198}, {373, 326}    /* stride 32 */
};

/* ═══════════════════════ 后处理（逐字移植自 rknn_bringup.c） ═══════════════════════ */

/** 反量化：real = (q - zp) * scale —— 逐头必须用各自那组参数 */
static inline float deq(int8_t q, int32_t zp, float scale)
{
    return ((float)q - (float)zp) * scale;
}

static float iou(const AiDet *a, const AiDet *b)
{
    float x1 = a->x1 > b->x1 ? a->x1 : b->x1;
    float y1 = a->y1 > b->y1 ? a->y1 : b->y1;
    float x2 = a->x2 < b->x2 ? a->x2 : b->x2;
    float y2 = a->y2 < b->y2 ? a->y2 : b->y2;
    float w = x2 - x1, h = y2 - y1;
    if (w <= 0 || h <= 0)
    {
        return 0.0f;
    }
    float inter = w * h;
    float uni = (a->x2 - a->x1) * (a->y2 - a->y1) +
                (b->x2 - b->x1) * (b->y2 - b->y1) - inter;
    return uni > 0 ? inter / uni : 0.0f;
}

/**
 * 解一个检测头。
 *
 * @param data     该头的原始 INT8 数据
 * @param grid_h/w 网格尺寸（80/40/20）
 * @param mask     该头用哪三个 anchor（0/3/6 起）
 * @param zp,scale 该头**自己的**量化参数
 */
static int process_head(const int8_t *data, int grid_h, int grid_w, int mask,
                        int32_t zp, float scale, AiDet *out, int cap)
{
    const int grid_len = grid_h * grid_w;
    const int stride   = AI_MODEL_H / grid_h;
    int n = 0;

    for (int a = 0; a < 3; a++)
    {
        const int   base = (a * 85) * grid_len;
        const float aw   = (float)ANCHORS[mask + a][0];
        const float ah   = (float)ANCHORS[mask + a][1];

        for (int y = 0; y < grid_h; y++)
        {
            for (int x = 0; x < grid_w; x++)
            {
                const int off = base + y * grid_w + x;

                /* 置信度低的直接跳过 —— 顺便省掉后面 80 次类别比较 */
                float obj = deq(data[off + 4 * grid_len], zp, scale);
                if (obj < OBJ_THRESH)
                {
                    continue;
                }

                float best = 0.0f;
                int   cls  = -1;
                for (int c = 0; c < OBJ_CLASS_NUM; c++)
                {
                    float p = deq(data[off + (5 + c) * grid_len], zp, scale);
                    if (p > best)
                    {
                        best = p;
                        cls  = c;
                    }
                }
                float score = best * obj;
                if (cls < 0 || score < OBJ_THRESH)
                {
                    continue;
                }
                if (n >= cap)
                {
                    continue;
                }

                /* 这个模型 sigmoid 已烘进图里，所以是 *2-0.5 而不是 sigmoid */
                float bx = deq(data[off + 0 * grid_len], zp, scale) * 2.0f - 0.5f;
                float by = deq(data[off + 1 * grid_len], zp, scale) * 2.0f - 0.5f;
                float bw = deq(data[off + 2 * grid_len], zp, scale) * 2.0f;
                float bh = deq(data[off + 3 * grid_len], zp, scale) * 2.0f;

                bx = (bx + x) * stride;
                by = (by + y) * stride;
                bw = bw * bw * aw;
                bh = bh * bh * ah;

                out[n].cls   = cls;
                out[n].score = score;
                out[n].x1    = bx - bw * 0.5f;
                out[n].y1    = by - bh * 0.5f;
                out[n].x2    = bx + bw * 0.5f;
                out[n].y2    = by + bh * 0.5f;
                n++;
            }
        }
    }
    return n;
}

/**
 * 按类别做贪心 NMS：保留结果写进 out，返回保留数。
 *
 * ⚠️ 不能写成「某个框只要有更高的同类框重叠就算被压制」那种形式。
 *    那样一旦高分框先被保留、低分框的压制条件（对手"还没被保留"）就失效，
 *    低分框反而活下来 —— 实测会多出重复框。
 *    正确做法是：**保留一个框的同时立刻压掉**与它重叠的同类框。
 */
static int nms_per_class(const AiDet *d, int n, AiDet *out, int cap)
{
    unsigned char removed[AI_MAX_DET];
    if (n > AI_MAX_DET)
    {
        n = AI_MAX_DET;
    }
    memset(removed, 0, sizeof(removed));

    int kept = 0;
    for (;;)
    {
        int best = -1;
        for (int i = 0; i < n; i++)
        {
            if (!removed[i] && (best < 0 || d[i].score > d[best].score))
            {
                best = i;
            }
        }
        if (best < 0 || kept >= cap)
        {
            break;
        }

        out[kept++] = d[best];
        removed[best] = 1;

        for (int j = 0; j < n; j++)
        {
            if (!removed[j] && d[j].cls == d[best].cls &&
                iou(&d[j], &d[best]) > NMS_THRESH)
            {
                removed[j] = 1;
            }
        }
    }
    return kept;
}

/* ═══════════════════════ 引擎 ═══════════════════════ */

struct AiEngine
{
    rknn_context          ctx    = 0;
    int8_t               *model  = NULL;
    rknn_input_output_num io_num{};
    rknn_tensor_attr      out_attr[3]{};
    const char           *labels[OBJ_CLASS_NUM];
    int                   label_count = 0;
    unsigned int          model_hash = 0; /* 模型字节的 FNV-1a，用于云端归因 */
    char                  err[256];

    /* 析构顺序：先放掉 NPU 句柄，再还模型内存，最后释放标签。
     * 这正是这个模块用 C++ 的理由 —— C 里这三步分散在四条早退路径上，
     * 漏一条就是泄漏，而且不跑很久看不出来。 */
    ~AiEngine()
    {
        if (ctx != 0)
        {
            rknn_destroy(ctx);
            ctx = 0;
        }
        free(model);
        model = NULL;
        for (int i = 0; i < label_count; i++)
        {
            free((void *)labels[i]);
            labels[i] = NULL;
        }
    }
};

static int load_labels(const char *path, const char **out, int max)
{
    FILE *fp = fopen(path, "r");
    if (fp == NULL)
    {
        return 0;
    }
    char line[128];
    int  n = 0;
    while (n < max && fgets(line, sizeof(line), fp) != NULL)
    {
        size_t L = strlen(line);
        while (L > 0 && (line[L - 1] == '\n' || line[L - 1] == '\r'))
        {
            line[--L] = '\0';
        }
        if (L > 0)
        {
            out[n++] = strdup(line);
        }
    }
    fclose(fp);
    return n;
}

/**
 * 失败收尾：把 e->err 带出去，释放句柄，返回 NULL。
 *
 * 所有失败路径都走它 —— 本模块不依赖 log，日志由调用方打；
 * 忘了带原因的话调用方只能看到「加载失败」四个字，
 * 而那恰好是最需要知道细节的时候（模型没部署？版本对不上？形状不符？）。
 */
static AiEngine *fail(AiEngine *e, char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
    {
        snprintf(errbuf, errlen, "%s", e->err);   /* 先带走原因，再释放 */
    }
    delete e;
    return NULL;
}

AiEngine *ai_engine_load(const char *model_path, const char *labels_path,
                         char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
    {
        errbuf[0] = '\0';
    }
    if (model_path == NULL)
    {
        if (errbuf != NULL && errlen > 0)
        {
            snprintf(errbuf, errlen, "模型路径为空");
        }
        return NULL;
    }

    AiEngine *e = new (std::nothrow) AiEngine();
    if (e == NULL)
    {
        return NULL;
    }

    /* ── 读模型文件 ── */
    FILE *fp = fopen(model_path, "rb");
    if (fp == NULL)
    {
        snprintf(e->err, sizeof(e->err), "打不开模型 %s: %s",
                 model_path, strerror(errno));
        return fail(e, errbuf, errlen);
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0)
    {
        snprintf(e->err, sizeof(e->err), "模型文件是空的: %s", model_path);
        fclose(fp);
        return fail(e, errbuf, errlen);
    }
    e->model = (int8_t *)malloc((size_t)sz);
    if (e->model == NULL || fread(e->model, 1, (size_t)sz, fp) != (size_t)sz)
    {
        snprintf(e->err, sizeof(e->err), "读模型失败: %s", model_path);
        fclose(fp);
        return fail(e, errbuf, errlen);
    }
    fclose(fp);

    /*
     * 模型内容哈希（FNV-1a 32 位）—— 这里算是最便宜的时机：
     * 字节已经在内存里、只算一次、7.6MB 大约十几毫秒。
     *
     * 为什么要它：阶段 5 的模型 OTA 换掉模型后，云端收到的结论必须能**归因**
     * 到具体哪个模型（否则"换了模型之后行为变了"这件事无法从数据上看出来）。
     * 文件名会重复、内容不会 —— 所以用内容哈希，而不是版本字符串。
     */
    {
        unsigned int h = 2166136261u;
        for (long i = 0; i < sz; i++)
        {
            h ^= (unsigned char)e->model[i];
            h *= 16777619u;
        }
        e->model_hash = h;
    }

    /* ── 初始化 ── */
    if (rknn_init(&e->ctx, e->model, (size_t)sz, 0, NULL) < 0)
    {
        snprintf(e->err, sizeof(e->err),
                 "rknn_init 失败 —— 板端 librknnrt 版本和转换用的 toolkit 对不上？");
        return fail(e, errbuf, errlen);
    }

    if (rknn_query(e->ctx, RKNN_QUERY_IN_OUT_NUM, &e->io_num, sizeof(e->io_num)) < 0 ||
        e->io_num.n_input != 1 || e->io_num.n_output != 3)
    {
        snprintf(e->err, sizeof(e->err),
                 "模型输入输出数不符（%d in / %d out，要 1/3）",
                 (int)e->io_num.n_input, (int)e->io_num.n_output);
        return fail(e, errbuf, errlen);
    }

    /* ⚠️ 输入尺寸必须和编译期常量对得上 —— 否则就是往 NPU 里塞错大小的缓冲。
     *    「换了模型但常量没改」是很容易发生的静默错误，这里挡死。 */
    rknn_tensor_attr in_attr;
    memset(&in_attr, 0, sizeof(in_attr));
    in_attr.index = 0;
    if (rknn_query(e->ctx, RKNN_QUERY_INPUT_ATTR, &in_attr, sizeof(in_attr)) < 0)
    {
        snprintf(e->err, sizeof(e->err), "查询输入属性失败");
        return fail(e, errbuf, errlen);
    }
    if (in_attr.n_dims != 4 || (int)in_attr.dims[1] != AI_MODEL_H ||
        (int)in_attr.dims[2] != AI_MODEL_W || (int)in_attr.dims[3] != 3)
    {
        snprintf(e->err, sizeof(e->err),
                 "模型输入形状 [%d,%d,%d,%d]，和编译期的 %dx%dx3 对不上 —— "
                 "换模型后要同步改 ai_capture.h 里的 AI_MODEL_W/H",
                 in_attr.dims[0], in_attr.dims[1], in_attr.dims[2], in_attr.dims[3],
                 AI_MODEL_W, AI_MODEL_H);
        return fail(e, errbuf, errlen);
    }

    /* zp/scale **动态读、不写死** —— 换模型就变，写死了换个模型就静默出错 */
    for (uint32_t i = 0; i < e->io_num.n_output && i < 3; i++)
    {
        memset(&e->out_attr[i], 0, sizeof(e->out_attr[i]));
        e->out_attr[i].index = i;
        if (rknn_query(e->ctx, RKNN_QUERY_OUTPUT_ATTR, &e->out_attr[i],
                       sizeof(e->out_attr[i])) < 0)
        {
            snprintf(e->err, sizeof(e->err), "查询输出 %u 属性失败", i);
            return fail(e, errbuf, errlen);
        }
    }

    /*
     * ⚠️ **输出形状必须校验** —— 上面只读了 zp/scale，`dims` 一直没人看。
     *
     * `OBJ_CLASS_NUM`（80）是编译期常量，后处理 process_head 按它算通道偏移
     * （`base = (a * (5 + OBJ_CLASS_NUM)) * grid_len`）。所以一个"3 个输出、
     * 但类别数是 20"或"输入 320×320"的模型**能通过上面全部检查**，
     * 然后**静默产出垃圾框** —— 没有一句报错。
     *
     * 阶段 5 之前这无所谓（模型只能重刷固件换，换的时候人就在现场）；
     * 是"模型能远程推上来"让这个洞变得可达的。
     * 判断本身放在 model_store.c 里做纯函数，PC 上就能单测。
     */
    for (uint32_t i = 0; i < e->io_num.n_output && i < 3; i++)
    {
        int d[4] = {0, 0, 0, 0};

        for (uint32_t k = 0; k < e->out_attr[i].n_dims && k < 4; k++)
        {
            d[k] = (int)e->out_attr[i].dims[k];
        }
        if (model_check_out_dims(d, (int)e->out_attr[i].n_dims, (int)i,
                                 OBJ_CLASS_NUM, AI_MODEL_W, AI_MODEL_H) != 0)
        {
            snprintf(e->err, sizeof(e->err),
                     "输出 %u 形状 [%d,%d,%d,%d]，期望 [1,%d,%d,%d]"
                     "（类别数不是 %d，或者输入不是 %dx%d？）",
                     i, d[0], d[1], d[2], d[3],
                     3 * (5 + OBJ_CLASS_NUM),
                     AI_MODEL_W / (8 << i), AI_MODEL_W / (8 << i),
                     OBJ_CLASS_NUM, AI_MODEL_W, AI_MODEL_H);
            return fail(e, errbuf, errlen);
        }
    }

    if (labels_path != NULL)
    {
        e->label_count = load_labels(labels_path, e->labels, OBJ_CLASS_NUM);
    }
    return e;
}

int ai_engine_infer(AiEngine *e, const uint8_t *model_input, AiDet *out, int cap)
{
    if (e == NULL || model_input == NULL || out == NULL || cap <= 0)
    {
        return -1;
    }

    rknn_input inputs[1];
    memset(inputs, 0, sizeof(inputs));
    inputs[0].index = 0;
    /* 张量 attr 是 INT8 zp=-128 scale=1/255，但这里喂 UINT8 + pass_through=0，
     * 由驱动做转换（等价 q = u - 128）。归一化 mean=0/std=255 **已烘进模型**。 */
    inputs[0].type         = RKNN_TENSOR_UINT8;
    inputs[0].size         = AI_MODEL_BYTES;
    inputs[0].fmt          = RKNN_TENSOR_NHWC;
    inputs[0].pass_through = 0;
    inputs[0].buf          = (void *)model_input;

    rknn_output outputs[3];
    memset(outputs, 0, sizeof(outputs));
    for (uint32_t i = 0; i < e->io_num.n_output; i++)
    {
        outputs[i].index      = i;
        outputs[i].want_float = 0;   /* 要原始 INT8，自己反量化，便于和 PC 对拍 */
    }

    if (rknn_inputs_set(e->ctx, e->io_num.n_input, inputs) < 0 ||
        rknn_run(e->ctx, NULL) < 0 ||
        rknn_outputs_get(e->ctx, e->io_num.n_output, outputs, NULL) < 0)
    {
        snprintf(e->err, sizeof(e->err), "推理失败");
        return -1;
    }

    /* ⚠️ 每帧都要 release。want_float=0 时三个头合计约 2.1 MB/帧，
     *    漏掉就是 20fps 下每分钟上百 MB 的泄漏。 */
    static const int grid[3]  = { 80, 40, 20 };
    static const int masks[3] = { 0, 3, 6 };
    AiDet  cand[AI_MAX_DET];
    int    total = 0;
    for (uint32_t i = 0; i < e->io_num.n_output && i < 3; i++)
    {
        if (outputs[i].buf == NULL)
        {
            rknn_outputs_release(e->ctx, e->io_num.n_output, outputs);
            snprintf(e->err, sizeof(e->err), "输出 %u 的缓冲为空", i);
            return -1;
        }
        total += process_head((const int8_t *)outputs[i].buf, grid[i], grid[i],
                              masks[i], e->out_attr[i].zp, e->out_attr[i].scale,
                              cand + total, AI_MAX_DET - total);
    }
    rknn_outputs_release(e->ctx, e->io_num.n_output, outputs);

    return nms_per_class(cand, total, out, cap);
}

void ai_engine_mapToSource(const AiDet *d, const AiLetterbox *lb,
                           int src_w, int src_h,
                           float *x1, float *y1, float *x2, float *y2)
{
    if (d == NULL || lb == NULL || x1 == NULL || y1 == NULL || x2 == NULL || y2 == NULL)
    {
        return;
    }

    /* ⚠️ 先减 pad 再除 scale，顺序反了框会整体偏 */
    float ax1 = (d->x1 - (float)lb->pad_left) / lb->scale;
    float ay1 = (d->y1 - (float)lb->pad_top) / lb->scale;
    float ax2 = (d->x2 - (float)lb->pad_left) / lb->scale;
    float ay2 = (d->y2 - (float)lb->pad_top) / lb->scale;

    /* 补边区域里的框会算出越界坐标，夹回画面内 */
    if (ax1 < 0.0f)          ax1 = 0.0f;
    if (ay1 < 0.0f)          ay1 = 0.0f;
    if (ax2 > (float)src_w)  ax2 = (float)src_w;
    if (ay2 > (float)src_h)  ay2 = (float)src_h;

    *x1 = ax1;
    *y1 = ay1;
    *x2 = ax2;
    *y2 = ay2;
}

const char *ai_engine_className(const AiEngine *e, int cls)
{
    if (e != NULL && cls >= 0 && cls < e->label_count)
    {
        return e->labels[cls];
    }
    return "?";
}

unsigned int ai_engine_modelHash(const AiEngine *e)
{
    return (e != NULL) ? e->model_hash : 0;
}

int ai_engine_labelCount(const AiEngine *e)
{
    return (e != NULL) ? e->label_count : 0;
}

const char *ai_engine_lastError(const AiEngine *e)
{
    return (e != NULL) ? e->err : "句柄为空";
}

void ai_engine_free(AiEngine *e)
{
    delete e;   /* 析构里按 rknn_destroy → free(model) → free(labels) 收尾 */
}
