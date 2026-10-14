/**
 * @file    ai_main.cpp
 * @brief   视觉推理进程的入口 —— **独立可执行文件，不是 gateway 的子命令**
 *
 * 为什么单独一个二进制（而不是 `gateway ai` 子命令 + 守护进程第三个子进程）：
 *
 *   方案里「AI 独立成进程」的理由是「librknnrt.so 缺失时不影响 app/ota/version
 *   等子命令」。但如果做成同一个 `/usr/bin/gateway` 二进制、只是多一个 argv 分支，
 *   那么 `-lrknnrt` 是**链在一起的** —— 动态依赖问题原样存在，只解决了崩溃/OOM 隔离。
 *
 *   做成独立文件后：`.so` 缺失影响的是本进程自己，gateway 主链路一行代码都不碰。
 *   代价是守护进程要支持「每个子进程有自己的可执行路径」（见 daemon_sub_process.c）。
 *
 * 生命周期约定（和守护进程的熔断策略配合，别搞反）：
 *
 *   · **摄像头不在 = 正常运维事件**，退避重连，**永远不退出**。
 *     如果这里退出，守护进程会记一次异常、重启、再退出…… 11 次之后整机 reboot。
 *     拔一次摄像头把板子搞重启，是绝对不能接受的。
 *   · **只有真正不可恢复的错误才非零退出**（模型加载失败、NPU 初始化失败）。
 *
 * 日志按周期打帧率 —— 这一条不是「顺手加的」：UVC 的帧率会被自动曝光拖走
 * （实测 28 fps → 9.7 fps，见 ai_capture.cpp 里的说明），
 * 而那种退化从画面上完全看不出来。不打帧率就没法发现。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

#include "ai_capture.h"
#include "ai_engine.h"
#include "ai_link.h"
#include "model_store.h"

#include <limits.h>
#include <unistd.h>

/* ⚠️ Thirdparty/log/log.h 是**上游的 C 头文件，没有 extern "C" 守卫**
 *    （对比 cJSON.h —— 那个上游自带）。
 *    不包这一层的话，C++ 调 log_log() 会按 C++ 规则做名字修饰，
 *    链到 log.o 里那个**未修饰的 C 符号**时就是 undefined reference。
 *
 * 在这里包而不是去改 log.h，是为了让 Thirdparty/ 保持上游原样 ——
 * 将来升级 rxi/log.c 时不会冲突。 */
extern "C"
{
#include "log/log.h"
}

/* ═══════════════ 换模型 / 换摄像头只改这一段 ═══════════════ */

/* 模型放**独立目录**，不要和 OTA 的 /root/gateway.update 混在一起 ——
 * Init/S99gateway:8-16 是**无条件**的：只要 .update 存在就 mv 成 /usr/bin/gateway。
 * 模型文件下到同一个路径，下次开机它就被装成网关二进制了。（方案 §七）
 *
 * ⚠️ 这三个路径用 `#if !defined` 包着，可以用 -D 覆盖 ——
 *    和 DEVICE_FILE / ADDRESS 一个思路，为了**不用 root 就能做端到端验证**
 *    （默认路径要写 /root，且模型得部署到位）。 */
#if !defined(AI_MODEL_DEFAULT)
#define AI_MODEL_DEFAULT  "/root/models/yolov5s-640-640_rk3566.rknn"
#endif
#if !defined(AI_LABELS_DEFAULT)
#define AI_LABELS_DEFAULT "/root/models/coco_80_labels_list.txt"
#endif

/* 用 by-path 不用 /dev/videoN —— 拔插后 videoN 会变，by-path 不变 */
#if !defined(AI_DEVICE_DEFAULT)
#define AI_DEVICE_DEFAULT \
    "/dev/v4l/by-path/platform-xhci-hcd.4.auto-usb-0:1:1.0-video-index0"
#endif

/* 设备丢失后的退避：1s 起，翻倍到 30s 封顶 */
#define AI_BACKOFF_MIN_MS  1000
#define AI_BACKOFF_MAX_MS  30000

/* 帧率日志周期 */
#define AI_STATS_PERIOD_MS 10000

/*
 * 边沿触发的**去抖帧数**：状态变化要连续这么多帧都成立才认。
 *
 * ⚠️ 这个不是可有可无的润色，是实测踩出来的：
 *    分数在阈值（0.25）附近抖动时，逐帧判断会产出**每帧一对**的
 *    「目标出现 / 目标消失」—— 实测 apple 的分数在 0.29~0.38 之间跳，
 *    几乎每一帧都在翻转。18 fps 下就是 36 条/秒，**比每帧打一条还糟**。
 *
 *    4 帧 @18fps ≈ 220 ms：既压住了抖动，又不会让真实事件的延迟变得可见。
 *    指标是「同一状态连续成立」，不是「连续 N 帧都有目标」——
 *    所以「一直有目标」也会被正确识别为不变的稳定状态。
 */
#define AI_EDGE_DEBOUNCE 4

/* ═══════════════════════════════════════════════════════ */

static volatile sig_atomic_t g_running = 1;

static void on_signal(int signo)
{
    (void)signo;
    /* ⚠️ 信号处理函数里只能碰 sig_atomic_t —— 不能调 log_*、不能 malloc。
     * daemon_sub_process_exit() 发的是 SIGTERM，靠这个标志让主循环收尾。 */
    g_running = 0;
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

static void sleep_ms(int ms)
{
    /* 拆成小段睡，好让 SIGTERM 能及时生效（否则停一次要等满 30 秒） */
    while (ms > 0 && g_running)
    {
        int step = (ms > 200) ? 200 : ms;
        struct timespec ts = { step / 1000, (long)(step % 1000) * 1000000L };
        nanosleep(&ts, NULL);
        ms -= step;
    }
}

static void usage(const char *argv0)
{
    printf("用法: %s [模型] [标签] [设备]\n\n", argv0);
    printf("  模型  默认 %s\n", AI_MODEL_DEFAULT);
    printf("  标签  默认 %s\n", AI_LABELS_DEFAULT);
    printf("  设备  默认 %s\n", AI_DEVICE_DEFAULT);
    printf("\n这个进程是被守护进程拉起的，通常不用手动跑。\n");
}

/**
 * 把这一帧检测到的**类别集合**压成一个有序签名（只关心有哪些类，不管坐标）。
 */
static int det_signature(const AiDet *d, int n, int *out, int cap)
{
    int cnt = 0;
    for (int i = 0; i < n && cnt < cap; i++)
    {
        bool dup = false;
        for (int j = 0; j < cnt; j++)
        {
            if (out[j] == d[i].cls)
            {
                dup = true;
                break;
            }
        }
        if (!dup)
        {
            out[cnt++] = d[i].cls;
        }
    }
    /* 排序，保证同一个集合无论检测顺序如何都得到同一个签名 */
    for (int i = 0; i < cnt; i++)
    {
        for (int j = i + 1; j < cnt; j++)
        {
            if (out[j] < out[i])
            {
                int t = out[i];
                out[i] = out[j];
                out[j] = t;
            }
        }
    }
    return cnt;
}

static bool sig_equal(const int *a, int an, const int *b, int bn)
{
    return an == bn && (an <= 0 || memcmp(a, b, sizeof(int) * an) == 0);
}

/** 状态变化被确认后打一条日志 */
static void log_edge(AiCapture *cap, AiEngine *eng, const AiDet *dets, int n, int sig_n)
{
    if (sig_n == 0)
    {
        log_info("目标消失：画面清空");
        return;
    }

    AiLetterbox lb;
    ai_capture_getLetterbox(cap, &lb);
    char buf[256];
    int  off = 0;
    for (int i = 0; i < n && off < (int)sizeof(buf) - 40; i++)
    {
        /* 同类只报第一个，避免刷屏 */
        bool first = true;
        for (int j = 0; j < i; j++)
        {
            if (dets[j].cls == dets[i].cls)
            {
                first = false;
                break;
            }
        }
        if (!first)
        {
            continue;
        }
        float x1, y1, x2, y2;
        /* 坐标要反映射回**原图**坐标系 —— 漏了这步框会整体偏 */
        ai_engine_mapToSource(&dets[i], &lb, AI_CAP_W, AI_CAP_H, &x1, &y1, &x2, &y2);
        off += snprintf(buf + off, (size_t)(sizeof(buf) - off), "%s(%.2f)@(%d,%d) ",
                        ai_engine_className(eng, dets[i].cls),
                        dets[i].score, (int)x1, (int)y1);
    }
    log_info("目标出现：共 %d 个框，类别 %s", n, buf);
}

/* ══════════════════════════════════════════════════════════════
 *  结论通道（阶段 4）：把状态送给 app 进程做融合判断
 *
 *  分工：**本进程只负责"报状态"，上报策略（边沿去重、心跳、失效判定）
 *  全在 app 侧**。这样调整上报节奏不用动视觉进程 —— 视觉进程的职责边界
 *  就一句话：把画面事实变成一条状态。
 * ══════════════════════════════════════════════════════════════ */

static AiLink *g_link = NULL;
static long long g_link_seq = 0;
static int  g_link_cam_ok = 0;             /* 当前取流是否可用 */
static char g_link_cls[192] = "";          /* 最近一次报出去的类别列表（重连后 resync 用） */
static int  g_link_need_resync = 0;        /* 刚连上：下一条状态必须按"变化"发出去 */
static char g_model_name[64] = "?";
static char g_model_hash[16] = "?";
static int  g_model_labels = 0;

/* ══════════════════════════════════════════════════════════════
 *  阶段 5：模型槽
 *
 *  为什么模型**必须由本进程来换**：`rknn_init` 只有链了 librknnrt 的进程能做。
 *  往 `gateway` 里链 librknnrt 会违反「AI 独立成进程」那条硬约束
 *  （见文件头：.so 缺失时不能影响 app/ota/version），所以
 *  **验证一个模型能不能用，只有这里能做**。
 *  于是分工是：update 只把候选文件准备好，**提交（写 active）由这里做**。
 *  —— 和 4b「规则表只有一个提交者」是同一条纪律。
 * ══════════════════════════════════════════════════════════════ */

static AiEngine *g_eng = NULL;                 /* 当前引擎（model_tick 要能换掉它） */
static AiEngine *g_pending_eng = NULL;         /* verify 回调加载成功、还没被采纳的那个 */
static char g_model_path[PATH_MAX] = "";
static char g_labels_path[PATH_MAX] = "";
static long long g_proven_at = 0;              /* >0 = 缓刑计时起点（单调时钟） */

/* 去抖状态 —— 从 main 的局部变量提上来，因为换模型时要把它们清零：
 * 旧模型确认下来的类别集合在新模型下没有意义，不清零的话要等一个心跳周期
 * 云端才知道"换过了"。 */
static int g_conf_sig[AI_MAX_DET];
static int g_conf_n = -1;
static int g_cand_sig[AI_MAX_DET];
static int g_cand_n = -1;
static int g_cand_cnt = 0;

/** model_tick 的节流间隔：1 秒足够（换模型是低频操作），又不至于忙等 */
#ifndef MODEL_TICK_MS
#define MODEL_TICK_MS 1000
#endif

/**
 * @brief 把**已确认的类别集合**拼成 "person:0.92,dog:0.31"，分数取当前帧同类别的最高分。
 *
 * ⚠️ 类别集合一律来自**去抖确认后的状态**（边沿那次是刚确认的 sig，心跳那次是
 *    conf_sig），不能直接拿当前帧的原始检测框 —— 两者不一致时（抖动帧），
 *    app 会把心跳误判成一次边沿，于是"持续有目标"又变成了定频上报。
 *    当前帧暂时看不到某个已确认类别时，分数记 0.00（状态仍在去抖窗口内）。
 *
 * @return 写入长度
 */
static int class_kv(const AiEngine *eng, const int *ids, int cnt,
                    const AiDet *dets, int n, char *out, int cap)
{
    int off = 0;

    if (out == NULL || cap <= 0)
    {
        return 0;
    }
    out[0] = '\0';

    for (int j = 0; j < cnt && j < AI_LINK_MAX_CLS; j++)
    {
        float best = 0.0f;
        int w;
        for (int i = 0; i < n; i++)
        {
            if (dets[i].cls == ids[j] && dets[i].score > best)
            {
                best = dets[i].score;
            }
        }
        w = snprintf(out + off, (size_t)(cap - off), "%s%s:%.2f",
                     (j == 0) ? "" : ",", ai_engine_className(eng, ids[j]), best);
        if (w < 0 || off + w >= cap)
        {
            break;
        }
        off += w;
    }
    return off;
}

/** 推进连接；**刚连上**时发 HELLO 并置 resync 标志（HELLO 里带模型版本做归因） */
static void link_tick(long long now)
{
    if (g_link == NULL)
    {
        return;
    }
    if (ai_link_tick(g_link, now) == 1)
    {
        /*
         * ai_link 的纪律③：连上后必须 resync —— 否则 app 会拿着断线前的
         * 旧状态继续判定，融合结论和画面就脱节了。
         * 这里置标志、由下一条状态带出去（而不是在这里发），
         * 是为了避免"刚连上就发两条一样的状态"。
         */
        ai_link_sendHello(g_link, g_model_name, g_model_hash, g_model_labels);
        g_link_need_resync = 1;
    }
}

/** 报一条状态。chg=1 表示去抖后的变化，0 = 周期心跳 */
static void link_publish(long long now, int chg, int cam_ok, const char *cls_kv)
{
    if (g_link == NULL)
    {
        return;
    }
    if (cls_kv != NULL)
    {
        snprintf(g_link_cls, sizeof(g_link_cls), "%s", cls_kv);
    }
    g_link_cam_ok = cam_ok;

    link_tick(now);
    if (g_link_need_resync)
    {
        chg = 1; /* 重连后的第一条：按"变化"发，app 才会重新上报一次 */
        g_link_need_resync = 0;
    }
    ai_link_sendState(g_link, now, ++g_link_seq, chg, g_link_cam_ok, g_link_cls);
}

/**
 * @brief 分片睡眠 + 推进链路 —— **摄像头不在时链路也不能停**。
 *
 * 没有它的话：拔掉摄像头 → 外层退避睡最多 30 秒 → 这期间断开的重连
 * 只能在"睡醒那一刻"发生一次，重连粒度被拖成 30 秒。
 * 顺带每 2 秒补一条 cam=0 的状态：让 app 判"视觉不可用"（fail-safe），
 * 而不是干等新鲜度超时（30 秒）才知道。
 */
/**
 * 把当前生效模型的路径解析出来。
 *
 * 优先级：**argv（开发/调试）> 模型槽（正常）> 编译期默认（还没迁移时的兜底）**。
 * 槽布局是 `<MODEL_STORE_DIR>/<stem>.rknn`，而 `stem` 就是模型名 ——
 * 所以 HELLO 里那个"取 basename 去掉 .rknn"的推导不用改。
 */
static void resolve_model_paths(const char *argv_model, const char *argv_labels)
{
    char stem[MODEL_STEM_MAX];

    if (argv_model != NULL)
    {
        snprintf(g_model_path, sizeof(g_model_path), "%s", argv_model);
        snprintf(g_labels_path, sizeof(g_labels_path), "%s",
                 (argv_labels != NULL) ? argv_labels : "");
        return;
    }
    if (model_ptr_read("active", stem, (int)sizeof(stem)) == 0 &&
        model_slot_path(g_model_path, (int)sizeof(g_model_path), stem, ".rknn") == 0 &&
        model_slot_path(g_labels_path, (int)sizeof(g_labels_path), stem, ".labels.txt") == 0 &&
        access(g_model_path, R_OK) == 0)
    {
        return;
    }
    /* 槽里没有（还没迁移 / 干净板子）—— 退回编译期默认，行为与阶段 4 一致 */
    snprintf(g_model_path, sizeof(g_model_path), "%s", AI_MODEL_DEFAULT);
    snprintf(g_labels_path, sizeof(g_labels_path), "%s", AI_LABELS_DEFAULT);
}

/** promote / rollback 的验证回调：**真加载一次**。成功时把新引擎暂存起来 */
static int model_verify_cb(const char *model, const char *labels, char *err, size_t errlen)
{
    AiEngine *e = ai_engine_load(model, labels, err, errlen);

    if (e == NULL)
    {
        return -1;
    }
    if (g_pending_eng != NULL)
    {
        ai_engine_free(g_pending_eng); /* 上一次没被采纳的，别漏 */
    }
    g_pending_eng = e;
    return 0;
}

/**
 * 换成刚验证过的那个引擎，并**当场把新模型身份报出去**。
 *
 * ⚠️ `link_tick` 只在**刚连上**时发 HELLO（它不是周期消息），所以换完模型
 *    必须自己补发一条 —— 否则云端要等到链路重连才看得到新哈希，
 *    而"归因即回执"（`m=` 变了就是换成了）正是本阶段的验收证据。
 */
static void adopt_engine(void)
{
    const char *slash;
    const char *dot;

    if (g_pending_eng == NULL)
    {
        return;
    }
    if (g_eng != NULL)
    {
        ai_engine_free(g_eng);
    }
    g_eng = g_pending_eng;
    g_pending_eng = NULL;

    slash = strrchr(g_model_path, '/');
    snprintf(g_model_name, sizeof(g_model_name), "%s", (slash != NULL) ? slash + 1 : g_model_path);
    dot = strrchr(g_model_name, '.');
    if (dot != NULL)
    {
        g_model_name[dot - g_model_name] = '\0';
    }
    snprintf(g_model_hash, sizeof(g_model_hash), "%08x", ai_engine_modelHash(g_eng));
    g_model_labels = ai_engine_labelCount(g_eng);

    if (g_link != NULL)
    {
        ai_link_sendHello(g_link, g_model_name, g_model_hash, g_model_labels);
    }
    g_link_need_resync = 1;

    /* 去抖清零：旧模型确认下来的类别集合在新模型下没有意义 */
    g_conf_n = -1;
    g_cand_n = -1;
    g_cand_cnt = 0;

    g_proven_at = (long long)now_ms(); /* 缓刑从这一刻算起 */
    log_info("模型已切换：%s@%s（%d 类），进入 %ld 秒缓刑期",
             g_model_name, g_model_hash, g_model_labels, (long)(MODEL_PROBATION_MS / 1000));
}

/**
 * 每个 tick 看一眼模型槽。**三个调用点**（见各处注释）：
 *   ① 启动时的加载重试循环  ② sleep_ms_link 的分片里  ③ 取帧循环里
 *
 * 只放帧循环是不够的：摄像头不在时进程一直在 sleep_ms_link 里打转，
 * 永远走不到帧循环 —— 而"摄像头不在 + 云端推个模型上来"完全是正常运维场景。
 */
static void model_tick(long long now)
{
    static long long last = 0;
    char detail[256];
    char stem[MODEL_STEM_MAX];
    char cmd_id[MODEL_CMD_ID_MAX] = "";
    int err = 0;
    int rc;

    if (now - last < MODEL_TICK_MS)
    {
        return;
    }
    last = now;

    /* ① 缓刑期满 → 转正（"能加载"和"能一直跑"是两回事，见 model_store.h） */
    if (g_proven_at > 0 && now - g_proven_at >= MODEL_PROBATION_MS)
    {
        if (model_store_markProven() == 0)
        {
            log_info("新模型跑满缓刑期，标记为可用");
        }
        g_proven_at = 0;
    }

    /* ② 回滚请求（app 写 rollback.json 转交过来） */
    {
        char rb[PATH_MAX];

        if (model_store_path(rb, (int)sizeof(rb), "rollback.json") == 0 &&
            access(rb, F_OK) == 0)
        {
            (void)model_cmdId_read("rollback.json", cmd_id, (int)sizeof(cmd_id));
            detail[0] = '\0';
            rc = model_store_rollback(model_verify_cb, &err, detail, (int)sizeof(detail));
            model_unlink(rb);
            if (rc == 0)
            {
                resolve_model_paths(NULL, NULL); /* 路径跟着 active 走 */
                adopt_engine();
                model_result_write("apply_result.json", cmd_id, "rolled_back", NULL, NULL);
            }
            else
            {
                log_error("回滚失败：%s（%s）", model_errName(err), detail);
                model_result_write("apply_result.json", cmd_id, "failed",
                                   model_errName(err), detail);
            }
            if (g_pending_eng != NULL)
            {
                ai_engine_free(g_pending_eng);
                g_pending_eng = NULL;
            }
            return;
        }
    }

    /* ③ 候选模型就位 → 验证 → 提交 */
    if (model_ptr_read("candidate", stem, (int)sizeof(stem)) != 0)
    {
        return; /* 没有候选是常态 */
    }
    (void)model_cmdId_read("candidate.meta.json", cmd_id, (int)sizeof(cmd_id));
    {
        ModelMeta m;

        if (model_meta_read(stem, &m, NULL) == 0)
        {
            snprintf(cmd_id, sizeof(cmd_id), "%s", m.cmd_id);
        }
    }

    detail[0] = '\0';
    rc = model_store_promote(model_verify_cb, &err, detail, (int)sizeof(detail));
    if (rc == 0)
    {
        char cur[MODEL_STEM_MAX];

        if (model_ptr_read("active", cur, (int)sizeof(cur)) == 0)
        {
            model_slot_path(g_model_path, (int)sizeof(g_model_path), cur, ".rknn");
            model_slot_path(g_labels_path, (int)sizeof(g_labels_path), cur, ".labels.txt");
        }
        adopt_engine();
        model_result_write("apply_result.json", cmd_id, "applied", NULL, NULL);
    }
    else if (rc == -1)
    {
        log_error("模型提交被拒：%s（%s）", model_errName(err), detail);
        model_result_write("apply_result.json", cmd_id, "failed",
                           model_errName(err), detail);
    }
    if (g_pending_eng != NULL) /* 被拒时可能已经有加载成功的引擎没被采纳 */
    {
        ai_engine_free(g_pending_eng);
        g_pending_eng = NULL;
    }
}

static void sleep_ms_link(int ms)
{
    int slept = 0;
    while (slept < ms && g_running)
    {
        if (g_link_need_resync || (slept % 2000) == 0)
        {
            link_publish((long long)now_ms(), 1, 0, "");
        }
        else
        {
            link_tick((long long)now_ms());
        }
        /* ⚠️ 这个循环是**摄像头不在时的常驻路径**：进程会一直在这里打转，
         *    永远走不到取帧循环。换模型必须在这里也看一眼 ——
         *    "摄像头不在 + 云端推个模型过来"是完全正常的运维场景。 */
        model_tick((long long)now_ms());
        sleep_ms(200);
        slept += 200;
    }
}

int main(int argc, char **argv)
{
    const char *argv_model  = (argc > 1) ? argv[1] : NULL;
    const char *argv_labels = (argc > 2) ? argv[2] : NULL;
    const char *dev_path    = (argc > 3) ? argv[3] : AI_DEVICE_DEFAULT;

    if (argc > 1 && strcmp(argv[1], "-h") == 0)
    {
        usage(argv[0]);
        return 0;
    }

    /* ⚠️ stdout 改成行缓冲：默认重定向到文件时是块缓冲，和 stderr 混在一起会
     *    让日志顺序错乱，而且进程被 kill 时最后几 KB 直接丢 —— 那往往是崩溃现场。 */
    setvbuf(stdout, NULL, _IOLBF, 0);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    /*
     * SIGPIPE 忽略：往了一个已经关闭的 socket 写数据时，默认动作是**进程死亡**。
     * app 重启/被 kill 的瞬间恰好有结论要发，就会踩到 ——
     * 症状是"视觉进程莫名其妙重启"，而守护进程 2 秒后又把它拉起来，看起来一切正常。
     * ai_link 里每次 send 还带 MSG_NOSIGNAL，两道防线都要有。
     */
    signal(SIGPIPE, SIG_IGN);

    log_info("视觉推理进程启动");

    /*
     * 阶段 5：把"升级前那个裸模型文件"纳入槽结构（幂等，重复跑无副作用）。
     * 放在加载之前 —— 迁移一完成 active 指针就位，下面 resolve 就能用上。
     * 失败只是回退到编译期默认路径，不影响本进程继续跑。
     */
    if (model_store_migrate() != 0)
    {
        log_warn("模型槽迁移失败，本次按编译期默认路径加载");
    }

    /*
     * 阶段 5：**启动自愈** —— 上一次切换的模型没跑满缓刑期就重启了，
     * 说明它多半属于"能加载、跑不住"的那一类，先退回上一版
     * （见 model_store.h 的「不会变砖的四条腿」第 ④ 条：转正那一半是 markProven，
     *   这一半就是这里 —— 少了它，坏模型会在每次重启后被反复加载）。
     *
     * 必须在 resolve 之前：回滚会改写 active，路径要跟着新的走。
     * 显式给了模型路径（argv，调试用）时不插手 —— 那次运行压根不看槽。
     */
    if (argv_model == NULL)
    {
        char heal_id[MODEL_CMD_ID_MAX] = "";
        char heal_detail[256];
        int heal_err = MODEL_OK;
        int heal_rc = model_store_healUnproven(model_verify_cb, heal_id,
                                               (int)sizeof(heal_id), &heal_err,
                                               heal_detail, (int)sizeof(heal_detail));

        if (heal_rc > 0)
        {
            /* 这次回滚是**自发的**，不写结果文件云端就永远不知道 ——
             * 而"你推的那个模型被自动退回了"恰恰是运维最需要看见的一条。 */
            model_result_write("apply_result.json", heal_id, "auto_rolled_back",
                               "probation_failed", heal_detail);
            if (g_pending_eng != NULL)
            {
                ai_engine_free(g_pending_eng); /* 下面按新的 active 重新加载 */
                g_pending_eng = NULL;
            }
        }
    }

    resolve_model_paths(argv_model, argv_labels);
    log_info("模型路径：%s（标签 %s）", g_model_path,
             (g_labels_path[0] != '\0') ? g_labels_path : "(无)");

    /* ═══════════ 加载模型：失败**退避重试，绝不退出** ═══════════
     *
     * ⚠️⚠️ 这里**不能**一失败就非零退出。这是实测踩出来的：
     *
     *   第一版写成「模型加载失败 → return 1」。在守护进程下跑，
     *   它每 2 秒被重新拉起一次、每次立刻非零退出 ——
     *   守护进程的熔断计数涨到 11 就 **reboot()**，
     *   也就是说「模型文件没部署」能在 **22 秒内把整机送进重启循环**。
     *
     *   （守护进程那边也加了「可选子系统不重启整机」的保护，见
     *     daemon_sub_process.h 的 reboot_on_failure。两道防线都要有：
     *     那道防线管不到 execve 失败——比如 librknnrt.so 不在——
     *     而这道管得到。）
     *
     * 两个理由说明「重试」才是对的语义，不只是为了躲熔断：
     *
     *   1. 「模型没部署 / 路径写错」是**部署问题，不是系统卡死**。
     *      reboot 一万次也不会好，却会把 Modbus 采集主链路一起拖死 ——
     *      那是这个网关存在的理由。
     *   2. **阶段 5 的模型 OTA 会短暂地移除/改名模型文件**
     *      （下到 .part、校验、再 rename）。如果这时进程退出，
     *      **每次模型更新都会引发一次重启循环**。
     *      退避重试的语义正好是 OTA 需要的：文件一到位，它自己就起来了。
     */
    {
        int mback_ms = AI_BACKOFF_MIN_MS;
        while (g_running && g_eng == NULL)
        {
            char why[256];

            /*
             * ⚠️ 加载失败的重试循环里也要 tick 模型槽：
             *    一开始连一个能加载的模型都没有时会一直卡在这里，
             *    而"板子上一张模型都没有、云端推一个上来它自己活了"
             *    恰好是最好的演示场景。
             */
            model_tick((long long)now_ms());
            if (g_eng == NULL)
            {
                g_eng = ai_engine_load(g_model_path, g_labels_path, why, sizeof(why));
            }
            if (g_eng == NULL)
            {
                log_error("加载模型失败（%d ms 后重试）：%s", mback_ms, why);
                sleep_ms(mback_ms);
                mback_ms = (mback_ms * 2 > AI_BACKOFF_MAX_MS)
                           ? AI_BACKOFF_MAX_MS : mback_ms * 2;
            }
        }
        if (g_eng == NULL)
        {
            return 0;   /* 只可能是收到 SIGTERM，正常退出 */
        }
    }
    log_info("模型已加载：%s", g_model_path);

    /* ── 拉起结论通道（阶段 4）──
     * 放在模型加载**之后**：HELLO 里要报模型名和内容哈希，没有模型就没得报；
     * 而且"模型都没加载起来"时连上去报个空状态，只会让 app 误判成"画面清空"。
     * 连不上不是错误 —— ai_link 自己退避重连（app 可能还没起来）。 */
    {
        /* 名字 = basename 去掉 .rknn。槽布局是 <dir>/<stem>.rknn 而 stem 就是模型名，
         * 所以这段推导在 4b 之前之后都成立，不用改（见 resolve_model_paths）。 */
        const char *slash = strrchr(g_model_path, '/');
        const char *dot;
        snprintf(g_model_name, sizeof(g_model_name), "%s", slash != NULL ? slash + 1 : g_model_path);
        dot = strrchr(g_model_name, '.'); /* 去掉 .rknn 后缀，名字短点好读 */
        if (dot != NULL)
        {
            ((char *)g_model_name)[dot - g_model_name] = '\0';
        }
        snprintf(g_model_hash, sizeof(g_model_hash), "%08x", ai_engine_modelHash(g_eng));
        g_model_labels = ai_engine_labelCount(g_eng);
        g_link = ai_link_open(NULL); /* NULL = 用编译期 GATEWAY_VISION_SOCK */
        log_info("结论通道：%s（模型 %s@%s，%d 类）",
                 (g_link != NULL) ? "已启用" : "开启失败（融合判断将拿不到视觉状态）",
                 g_model_name, g_model_hash, g_model_labels);
    }

    static uint8_t input[AI_MODEL_BYTES];
    static AiDet   dets[AI_MAX_DET];

    int      backoff_ms = AI_BACKOFF_MIN_MS;
    int      capture_lost_count = 0;
    double   stats_t0 = 0;
    uint64_t stats_frames = 0;

    /* 边沿触发 + 去抖的状态。
     * conf_n 初值 -1：保证第一帧无论有没有目标都会被当成一次「变化」，
     * 好确认链路是活的。（但走的是去抖路径，要连续 AI_EDGE_DEBOUNCE 帧才确认。） */
    /* 去抖状态在文件作用域（g_conf_sig 那一组）：换模型时 model_tick 要把它们
     * 清零，局部变量它够不着。下面直接用全局名，不再绕一层别名。 */

    /* ═══════════ 外层：设备生命周期（拔插自愈） ═══════════ */
    while (g_running)
    {
        AiCapture *cap = ai_capture_open(dev_path);
        if (cap == NULL)
        {
            /* 摄像头不在 / 被拔掉 / 格式协商被改。
             * ⚠️ 这里**不能退出** —— 见文件头的生命周期约定。 */
            log_warn("打开摄像头失败，%d ms 后重试", backoff_ms);
            /* ⚠️ 用带链路的睡眠：退出等待期间结论通道要照常重连/补状态 */
            sleep_ms_link(backoff_ms);
            backoff_ms = (backoff_ms * 2 > AI_BACKOFF_MAX_MS)
                         ? AI_BACKOFF_MAX_MS : backoff_ms * 2;
            continue;
        }

        log_info("取流已启动（设备 %s）", dev_path);
        backoff_ms = AI_BACKOFF_MIN_MS;
        stats_t0 = now_ms();
        stats_frames = 0;

        /* ═══════════ 内层：持续取帧 ═══════════ */
        while (g_running)
        {
            int r = ai_capture_read(cap, input, 2000);

            if (r == AI_CAP_SKIP)
            {
                continue;   /* 超时/坏帧，正常，接着取下一帧 */
            }
            if (r == AI_CAP_LOST)
            {
                /* 拔出摄像头时内核返回 POLLERR|POLLHUP，poll 立即返回，
                 * 走的就是这条分支。 */
                capture_lost_count++;
                log_warn("摄像头失联（第 %d 次）：%s —— 准备重连",
                         capture_lost_count, ai_capture_lastError(cap));
                /* 立刻告诉 app「取流不可用」：融合判断那边要 fail-safe
                 * （高温 + 视觉不可用 ≠ 无人），不能让云端等超时才收到 */
                link_publish((long long)now_ms(), 1, 0, "");
                break;      /* 跳到外层重连 */
            }
            if (r == AI_CAP_FATAL)
            {
                log_error("取帧遇到不可恢复的错误：%s", ai_capture_lastError(cap));
                break;
            }

            /* 换模型要在这里也看一眼：取帧是主循环，绝大多数时间都在这条路径上 */
            model_tick((long long)now_ms());
            if (g_eng == NULL)
            {
                continue; /* 理论上不会（换模型不会把引擎置空），防御一下 */
            }
            int n = ai_engine_infer(g_eng, input, dets, AI_MAX_DET);
            if (n < 0)
            {
                /* 推理失败通常是 NPU/runtime 层面的问题，不是单帧的偶发 ——
                 * 这里不主动退出，交给守护进程的熔断判断；但一定要记下来。 */
                log_error("推理失败：%s", ai_engine_lastError(g_eng));
                continue;
            }
            stats_frames++;

            /* ── 边沿触发的结果日志 ──
             *
             * ⚠️ **不能每帧打一条**：跑满 18 fps 就是 18 条/秒，
             *    在 SD 卡的 /root/gateway.log 上约 130 MB/天 —— 几天就把盘刷满。
             *    守护进程自己也因为同样的理由把日志级别提到了 INFO
             *    （daemon_runner.c:28-30）。
             *
             * 这里只关心「有哪些类别的目标」这个**状态**，状态变了才记一条：
             *   目标出现 → 记一次
             *   目标消失 → 记一次
             *   画面里一直有同一个东西 → 不记（周期的帧率日志会带出它还在）
             *
             * 这正是方案 §六 给上报定的策略（边沿触发、不是定频）——
             * 阶段 4 往云端报的时候用的是同一套判据，所以现在就把语义对齐。 */
            int sig[AI_MAX_DET];
            int sig_n = det_signature(dets, n, sig, AI_MAX_DET);
            long long frame_now = (long long)now_ms();

            if (sig_equal(sig, sig_n, g_conf_sig, g_conf_n))
            {
                g_cand_cnt = 0;          /* 还是已确认的状态，候选清零 */
            }
            else if (sig_equal(sig, sig_n, g_cand_sig, g_cand_n))
            {
                /* 候选状态又成立了一帧 —— 连续够久才认 */
                if (++g_cand_cnt >= AI_EDGE_DEBOUNCE)
                {
                    char kv[192];
                    class_kv(g_eng, sig, sig_n, dets, n, kv, (int)sizeof(kv));
                    log_edge(cap, g_eng, dets, n, sig_n);
                    /* 去抖确认后的状态变化 → 报给 app（它再做"只把结论上云"） */
                    link_publish(frame_now, 1, 1, kv);
                    memcpy(g_conf_sig, sig, sizeof(int) * sig_n);
                    g_conf_n   = sig_n;
                    g_cand_cnt = 0;
                }
            }
            else
            {
                /* 换了一个新的候选状态，重新计数 */
                memcpy(g_cand_sig, sig, sizeof(int) * sig_n);
                g_cand_n   = sig_n;
                g_cand_cnt = 1;
            }

            /* ── 周期帧率日志 ──
             * 这条是**必需**的：UVC 帧率会被自动曝光拖到 1/3，
             * 而那种退化从画面上看不出来，只有帧率数字能暴露它。 */
            double now = now_ms();
            if (now - stats_t0 >= AI_STATS_PERIOD_MS)
            {
                AiCaptureStats st;
                ai_capture_getStats(cap, &st);
                double sec = (now - stats_t0) / 1000.0;

                /* 心跳里**带上当前状态** —— 否则「画面里一直有目标」这种情况
                 * 会因为边沿触发而**一条日志都不产生**，看日志的人分不清
                 * 「一直检测到」和「AI 进程已经死了」。
                 * 这就是方案 §六 说的「持续有目标时不报，另加低频心跳」。 */
                char cur[160] = "无目标";
                if (g_conf_n > 0)
                {
                    int off = 0;
                    cur[0] = '\0';
                    for (int i = 0; i < g_conf_n && off < (int)sizeof(cur) - 24; i++)
                    {
                        off += snprintf(cur + off, sizeof(cur) - (size_t)off, "%s ",
                                        ai_engine_className(g_eng, g_conf_sig[i]));
                    }
                }

                log_info("帧率 %.1f fps｜当前：%s｜本周期 %llu 帧，累计丢 %llu、"
                         "超时 %llu、设备失联 %d 次",
                         sec > 0 ? stats_frames / sec : 0.0,
                         cur,
                         (unsigned long long)stats_frames,
                         (unsigned long long)st.frames_skipped,
                         (unsigned long long)st.timeouts,
                         capture_lost_count);

                /*
                 * 同一个心跳也把**当前状态**报给 app —— 这就是方案 §六 的
                 * 「持续有目标不报，另加低频心跳」：边沿触发会让"一直有人"
                 * 这种稳定状态一条消息都不产生，接收方分不清"稳定"和"链路断了"。
                 * 心跳的**上报节奏**由 app 控制（它可能把 10 秒的心跳攒成
                 * 1 分钟一条上行），这里只管如实报状态。
                 */
                {
                    char kv[192];
                    class_kv(g_eng, g_conf_sig, g_conf_n, dets, n, kv, (int)sizeof(kv));
                    link_publish((long long)now, 0, 1, kv);
                }

                stats_t0 = now;
                stats_frames = 0;
                ai_capture_resetStats(cap);
            }
        }

        ai_capture_close(cap);
        if (g_running)
        {
            sleep_ms_link(backoff_ms);
        }
    }

    /* 先关通道再放引擎：link_publish 里会读模型名/哈希（存的是副本，其实安全），
       但顺序上"停止对外说话"本来就该在"拆掉内部状态"之前 */
    ai_link_close(g_link);
    g_link = NULL;
    ai_engine_free(g_eng);
    ai_engine_free(g_pending_eng);
    log_info("视觉推理进程退出");
    return 0;
}
