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
 * 模型文件下到同一个路径，下次开机它就被装成网关二进制了。（方案 §七） */
#define AI_MODEL_DEFAULT  "/root/models/yolov5s-640-640_rk3566.rknn"
#define AI_LABELS_DEFAULT "/root/models/coco_80_labels_list.txt"

/* 用 by-path 不用 /dev/videoN —— 拔插后 videoN 会变，by-path 不变 */
#define AI_DEVICE_DEFAULT \
    "/dev/v4l/by-path/platform-xhci-hcd.4.auto-usb-0:1:1.0-video-index0"

/* 设备丢失后的退避：1s 起，翻倍到 30s 封顶 */
#define AI_BACKOFF_MIN_MS  1000
#define AI_BACKOFF_MAX_MS  30000

/* 帧率日志周期 */
#define AI_STATS_PERIOD_MS 10000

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

int main(int argc, char **argv)
{
    const char *model_path  = (argc > 1) ? argv[1] : AI_MODEL_DEFAULT;
    const char *labels_path = (argc > 2) ? argv[2] : AI_LABELS_DEFAULT;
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

    log_info("视觉推理进程启动");

    /* ── 加载模型 ──
     * 这一步失败**直接非零退出**，不退避重试：模型不对，重试一万次也不对。
     * 守护进程会把它算作异常退出 —— 那是正确的，这种情况就该被人看到。 */
    AiEngine *eng = ai_engine_load(model_path, labels_path);
    if (eng == NULL)
    {
        log_fatal("加载模型失败：%s", model_path);
        return 1;
    }
    log_info("模型已加载：%s", model_path);

    static uint8_t input[AI_MODEL_BYTES];
    static AiDet   dets[AI_MAX_DET];

    int      backoff_ms = AI_BACKOFF_MIN_MS;
    int      capture_lost_count = 0;
    double   stats_t0 = 0;
    uint64_t stats_frames = 0;

    /* ═══════════ 外层：设备生命周期（拔插自愈） ═══════════ */
    while (g_running)
    {
        AiCapture *cap = ai_capture_open(dev_path);
        if (cap == NULL)
        {
            /* 摄像头不在 / 被拔掉 / 格式协商被改。
             * ⚠️ 这里**不能退出** —— 见文件头的生命周期约定。 */
            log_warn("打开摄像头失败，%d ms 后重试", backoff_ms);
            sleep_ms(backoff_ms);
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
                break;      /* 跳到外层重连 */
            }
            if (r == AI_CAP_FATAL)
            {
                log_error("取帧遇到不可恢复的错误：%s", ai_capture_lastError(cap));
                break;
            }

            int n = ai_engine_infer(eng, input, dets, AI_MAX_DET);
            if (n < 0)
            {
                /* 推理失败通常是 NPU/runtime 层面的问题，不是单帧的偶发 ——
                 * 这里不主动退出，交给守护进程的熔断判断；但一定要记下来。 */
                log_error("推理失败：%s", ai_engine_lastError(eng));
                continue;
            }
            stats_frames++;

            /* 结果先打日志。真正的「融合判断 + 只把结论上云」是阶段 4 的事。 */
            if (n > 0)
            {
                AiLetterbox lb;
                ai_capture_getLetterbox(cap, &lb);
                char buf[256];
                int  off = 0;
                for (int i = 0; i < n && off < (int)sizeof(buf) - 40; i++)
                {
                    float x1, y1, x2, y2;
                    ai_engine_mapToSource(&dets[i], &lb, AI_CAP_W, AI_CAP_H,
                                          &x1, &y1, &x2, &y2);
                    off += snprintf(buf + off, (size_t)(sizeof(buf) - off), "%s%.2f(%d,%d) ",
                                    ai_engine_className(eng, dets[i].cls),
                                    dets[i].score, (int)x1, (int)y1);
                }
                log_info("检测到 %d 个目标：%s", n, buf);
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
                log_info("帧率 %.1f fps（区间内处理 %llu 帧，累计丢 %llu、超时 %llu、"
                         "设备失联 %d 次）",
                         sec > 0 ? stats_frames / sec : 0.0,
                         (unsigned long long)stats_frames,
                         (unsigned long long)st.frames_skipped,
                         (unsigned long long)st.timeouts,
                         capture_lost_count);
                stats_t0 = now;
                stats_frames = 0;
                ai_capture_resetStats(cap);
            }
        }

        ai_capture_close(cap);
        if (g_running)
        {
            sleep_ms(backoff_ms);
        }
    }

    ai_engine_free(eng);
    log_info("视觉推理进程退出");
    return 0;
}
