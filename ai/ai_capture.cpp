/**
 * @file    ai_capture.cpp
 * @brief   V4L2 取帧 + MJPG 解码 + letterbox 的实现
 *
 * 内部用 C++ 写（RAII 管三种必须配对的资源），对外只有一个普通的 C 接口。
 * 选 C++ 的理由不是「为用而用」：摄像头 fd、mmap 出来的缓冲、libjpeg 的解压对象
 * 都是**有生命周期、必须按顺序释放**的东西，项目已经在这上面吃过一次亏
 * （app_device_destroy() 曾经先 close(fd) 后 pthread_cancel，见 app_device.c:533-566）。
 *
 * ⚠️ 编译时带 `-fno-exceptions`：构造函数**不能靠抛异常报错**，
 *    全部用返回值 + `valid()` 检查。
 *
 * 本文件的逻辑全部来自板端 bring-up（Test/vision_bringup.cpp），
 * 那边是单文件程序，这里拆成模块并加了拔插自愈需要的错误分类。
 */

#include "ai_capture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <setjmp.h>
#include <new>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>
#include <jpeglib.h>

/* ═══════════════════════════ 常量 ═══════════════════════════ */

/* MJPEG 下有效长度是 bytesused；bytesperline 对压缩流没有意义（实测是 0） */
#define BUF_COUNT       4
#define DROP_FRAMES     5      /* STREAMON 后前几帧是黑的/花的 */
#define MAX_DRAIN       8      /* 排空循环的硬上界（防止任何情况下的死循环） */

/* ═══════════════════════ fd 的 RAII ═══════════════════════ */

class Fd
{
public:
    Fd() = default;
    ~Fd() { reset(); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;

    int  get() const { return fd_; }
    bool valid() const { return fd_ >= 0; }
    void reset(int fd = -1)
    {
        if (fd_ >= 0)
        {
            ::close(fd_);
        }
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

/* ═══════════════════════ libjpeg 的错误出口 ═══════════════════════
 *
 * ⚠️⚠️ **默认的 `jpeg_std_error` 在任何错误上直接调 `exit()`** ——
 * 解到一帧坏数据（UVC 等时传输丢包、截断帧、STREAMON 后头几帧花屏）
 * 就**整个进程退出**，下面那个「跳过这一帧」的分支**永远不会被执行到**。
 * 对常驻进程就是「被守护进程反复重启 → 熔断 → 整机 reboot」。
 *
 * 用 setjmp/longjmp 跳回 decode()。⚠️ setjmp 必须和出错点在同一层函数 ——
 * longjmp 会跳过沿途所有栈帧的析构函数。好在 decode() 从 setjmp 到出错点
 * 之间全是 POD（libjpeg 自己是 C），没有 C++ 对象被跳过。
 * **这条不能放宽**：谁往那里塞一个 std::string，泄漏的就是它。
 *
 * `pub` 必须是第一个成员 —— libjpeg 按 `jpeg_error_mgr*` 解释这个指针。
 */
struct JpegErrorMgr
{
    struct jpeg_error_mgr pub;
    jmp_buf               jump;
};

static void jpeg_error_exit_cb(j_common_ptr cinfo)
{
    JpegErrorMgr *e = (JpegErrorMgr *)cinfo->err;
    longjmp(e->jump, 1);
}

/* 默认的 output_message 会把每个截断帧的 "Premature end of JPEG file"
 * 刷到 stderr。这里静音；告警数 libjpeg 自己记在 num_warnings 里。 */
static void jpeg_output_message_cb(j_common_ptr)
{
}

/* ═══════════════════════ MJPG 解码 ═══════════════════════ */

/**
 * 解压对象**创建一次、反复复用** —— `jpeg_create_decompress` 会建一整套内存管理器，
 * 每帧重建的话那部分开销会被算进「解码耗时」，而且纯属浪费。
 * 复用是 libjpeg 支持的：`jpeg_finish_decompress` 内部会 abort 复位状态。
 */
class JpegDec
{
public:
    JpegDec() = default;
    ~JpegDec()
    {
        if (inited_)
        {
            jpeg_destroy_decompress(&cinfo_);
        }
    }
    JpegDec(const JpegDec &) = delete;
    JpegDec &operator=(const JpegDec &) = delete;

    void init()
    {
        cinfo_.err = jpeg_std_error(&err_.pub);
        err_.pub.error_exit     = jpeg_error_exit_cb;
        err_.pub.output_message = jpeg_output_message_cb;
        jpeg_create_decompress(&cinfo_);
        inited_ = true;
    }

    /** 上一帧的告警数。>0 基本就是码流被截断了（下半张是假数据）。 */
    int lastWarnings() const { return warn_count_; }

    /**
     * 解成 RGB888。
     * @return 0 成功；-1 失败（**不会终止进程**，调用方跳过这帧即可）
     */
    int decode(const uint8_t *jpg, size_t len, uint8_t *out, int w, int h)
    {
        /* ⚠️ `jpeg_mem_src` 在 insize==0 时直接 ERREXIT(JERR_INPUT_EMPTY)，
         *    长度必须先挡住。 */
        if (!inited_ || jpg == NULL || len == 0)
        {
            return -1;
        }

        /* setjmp 非 0 = 刚从 error_exit 跳回来。
         * ⚠️ 必须 abort —— 不 abort 的话对象停在半途状态，下一帧复用直接崩。
         *    abort 在任何状态下都合法。 */
        if (setjmp(err_.jump) != 0)
        {
            jpeg_abort_decompress(&cinfo_);
            warn_count_ = 0;
            return -1;
        }

        err_.pub.num_warnings = 0;
        warn_count_ = 0;

        jpeg_mem_src(&cinfo_, jpg, (unsigned long)len);
        if (jpeg_read_header(&cinfo_, TRUE) != JPEG_HEADER_OK)
        {
            /* 没走到 start_decompress 就**只能 abort**，不能调 finish
             * —— 那会自己 ERREXIT(JERR_BAD_STATE) */
            jpeg_abort_decompress(&cinfo_);
            return -1;
        }

        /* ⭐ JCS_RGB 让 libjpeg 直接输出 RGB（scanline 恰好 width*3、无 padding）
         * —— 省掉一次 BGR→RGB。喂给 NPU 的必须是 RGB，
         * 喂 BGR **不报错、只是精度静默下降**。 */
        cinfo_.out_color_space = JCS_RGB;
        jpeg_start_decompress(&cinfo_);

        /* ⚠️ 尺寸/通道校验不只是「精度」问题：损坏的码流可以让 JPEG 头声称
         * 别的尺寸或灰度，照着 640×480×3 写就是**堆溢出**。 */
        if ((int)cinfo_.output_width != w || (int)cinfo_.output_height != h ||
            cinfo_.output_components != 3)
        {
            jpeg_abort_decompress(&cinfo_);
            return -1;
        }

        const int row_stride = w * 3;
        while (cinfo_.output_scanline < cinfo_.output_height)
        {
            JSAMPROW rows[1] = { out + (size_t)cinfo_.output_scanline * row_stride };
            if (jpeg_read_scanlines(&cinfo_, rows, 1) == 0)
            {
                jpeg_abort_decompress(&cinfo_);
                return -1;
            }
        }

        /* finish 必须调（复位状态）。它在返回前**还可能读输入缓冲**找 EOI ——
         * 这是「QBUF 必须晚于解码」的另一个理由。 */
        jpeg_finish_decompress(&cinfo_);
        warn_count_ = err_.pub.num_warnings;
        return 0;
    }

private:
    jpeg_decompress_struct cinfo_;
    JpegErrorMgr           err_;
    bool                   inited_ = false;
    int                    warn_count_ = 0;
};

/* ═══════════════════════ V4L2 取帧 ═══════════════════════ */

struct MmapBuf
{
    void  *start = NULL;
    size_t len   = 0;
};

class Capture
{
public:
    Capture() = default;
    ~Capture() { close(); }
    Capture(const Capture &) = delete;
    Capture &operator=(const Capture &) = delete;

    /* @return 0 成功；-1 打不开/不是视频节点；-2 格式协商被驱动改掉 */
    int  open(const char *path, char *err, size_t errlen);
    int  start();
    int  dequeue(unsigned *idx, uint32_t *len, double *ts_ms, int timeout_ms);
    int  dequeueLatest(unsigned *idx, uint32_t *len, double *ts_ms,
                       int *dropped, int timeout_ms);
    int  requeue(unsigned idx);
    void close();
    const void *bufPtr(unsigned idx) const
    {
        return (idx < nbuf_) ? bufs_[idx].start : NULL;
    }

private:
    Fd       fd_;
    MmapBuf  bufs_[BUF_COUNT];
    unsigned nbuf_      = 0;
    bool     streaming_ = false;
    char    *err_       = NULL;
    size_t   errlen_    = 0;
};

#define SET_ERR(...)                                        \
    do {                                                    \
        if (err_ != NULL && errlen_ > 0) {                  \
            snprintf(err_, errlen_, __VA_ARGS__);           \
        }                                                   \
    } while (0)

int Capture::open(const char *path, char *err, size_t errlen)
{
    err_    = err;
    errlen_ = errlen;

    /* ⚠️ O_NONBLOCK 在 V4L2 这里要**保留** —— poll + DQBUF 的模型靠它。
     *    这点和 app/app_device.c:99-107 的串口相反（那边 open 之后就清掉了），
     *    别照抄那一段。 */
    fd_.reset(::open(path, O_RDWR | O_NONBLOCK));
    if (!fd_.valid())
    {
        /* 设备不在时 by-path 整个目录都会消失，报的是 ENOENT 而不是 ENODEV。
         * 两种情况都只是「设备还没回来」，不是致命错误。 */
        SET_ERR("打开 %s 失败: %s", path, strerror(errno));
        return -1;
    }

    v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (ioctl(fd_.get(), VIDIOC_QUERYCAP, &cap) < 0)
    {
        SET_ERR("VIDIOC_QUERYCAP 失败: %s", strerror(errno));
        return -1;
    }
    if (!(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) ||
        !(cap.capabilities & V4L2_CAP_STREAMING))
    {
        SET_ERR("%s 不是 capture+streaming 节点（card=%s）"
                "—— 多半是 metadata 节点或 VPU 节点，不是摄像头",
                path, cap.card);
        return -1;
    }

    /* ── 协商格式 ── */
    v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type                = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width       = AI_CAP_W;
    fmt.fmt.pix.height      = AI_CAP_H;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    fmt.fmt.pix.field       = V4L2_FIELD_ANY;
    if (ioctl(fd_.get(), VIDIOC_S_FMT, &fmt) < 0)
    {
        SET_ERR("VIDIOC_S_FMT 失败: %s", strerror(errno));
        return -1;
    }

    /* ⭐ S_FMT 会**静默改**格式（分辨率/fourcc 不支持时会换成别的），
     * 所以必须 G_FMT 回读确认 —— 只看 S_FMT 的返回值会被骗。 */
    v4l2_format got;
    memset(&got, 0, sizeof(got));
    got.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd_.get(), VIDIOC_G_FMT, &got) < 0)
    {
        SET_ERR("VIDIOC_G_FMT 失败: %s", strerror(errno));
        return -1;
    }
    if (got.fmt.pix.pixelformat != V4L2_PIX_FMT_MJPEG ||
        (int)got.fmt.pix.width != AI_CAP_W || (int)got.fmt.pix.height != AI_CAP_H)
    {
        char fcc[5] = { (char)(got.fmt.pix.pixelformat & 0xff),
                        (char)((got.fmt.pix.pixelformat >> 8) & 0xff),
                        (char)((got.fmt.pix.pixelformat >> 16) & 0xff),
                        (char)((got.fmt.pix.pixelformat >> 24) & 0xff), 0 };
        SET_ERR("驱动把格式改成了 %ux%u %.4s（要的是 %dx%d MJPG）"
                "—— 用 v4l2-ctl --list-formats-ext 看支持哪些",
                got.fmt.pix.width, got.fmt.pix.height, fcc, AI_CAP_W, AI_CAP_H);
        return -2;   /* 不可恢复：继续重试也没用 */
    }

    /* 帧率要显式协商 */
    v4l2_streamparm parm;
    memset(&parm, 0, sizeof(parm));
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe.numerator   = 1;
    parm.parm.capture.timeperframe.denominator = AI_CAP_FPS;
    ioctl(fd_.get(), VIDIOC_S_PARM, &parm);

    /* ⭐⭐ 关掉「自动曝光优先」—— **不关的话帧率会随光照悄悄变化**。
     *
     * 实测（同一场景、同一条命令，只差这一个控制位）：
     *     exposure_auto_priority = 1（出厂默认）→ **9.73 fps**
     *     exposure_auto_priority = 0           → **28.27 fps**
     *
     * 原因是自动曝光为了让画面够亮会**拉长曝光时间**，曝光一长帧间隔就变长；
     * 而且它**降下去就回不来**。对边缘网关这是必须显式处理的一点：
     * 配电房的照度（白天/夜间/开柜门）会让帧率掉到 1/3，
     * 推理吞吐和告警及时性跟着掉，**而日志里什么都看不到**。
     *
     * 不支持这个控制的相机不算错 —— 调用方会从周期性的帧率日志里发现异常。 */
    v4l2_control ctl;
    memset(&ctl, 0, sizeof(ctl));
    ctl.id    = V4L2_CID_EXPOSURE_AUTO_PRIORITY;
    ctl.value = 0;
    ioctl(fd_.get(), VIDIOC_S_CTRL, &ctl);

    return 0;
}

int Capture::start()
{
    v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count  = BUF_COUNT;
    req.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd_.get(), VIDIOC_REQBUFS, &req) < 0)
    {
        SET_ERR("VIDIOC_REQBUFS 失败: %s", strerror(errno));
        return -1;
    }
    /* ⚠️ req.count 是 in/out，**驱动有权改** —— 必须用返回的 count */
    if (req.count < 2)
    {
        SET_ERR("驱动只给了 %u 个缓冲（至少 2 个才够轮转）", req.count);
        return -1;
    }
    nbuf_ = req.count;

    for (unsigned i = 0; i < nbuf_; i++)
    {
        v4l2_buffer b;
        memset(&b, 0, sizeof(b));
        b.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index  = i;
        if (ioctl(fd_.get(), VIDIOC_QUERYBUF, &b) < 0)
        {
            SET_ERR("VIDIOC_QUERYBUF(%u) 失败: %s", i, strerror(errno));
            return -1;
        }
        bufs_[i].len   = b.length;
        bufs_[i].start = mmap(NULL, b.length, PROT_READ | PROT_WRITE,
                              MAP_SHARED, fd_.get(), b.m.offset);
        if (bufs_[i].start == MAP_FAILED)
        {
            bufs_[i].start = NULL;
            SET_ERR("mmap(%u) 失败: %s", i, strerror(errno));
            return -1;
        }
    }

    /* 先把所有缓冲交给驱动再 STREAMON —— 顺序反了开头几帧会空等 */
    for (unsigned i = 0; i < nbuf_; i++)
    {
        if (requeue(i) < 0)
        {
            return -1;
        }
    }

    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd_.get(), VIDIOC_STREAMON, &type) < 0)
    {
        SET_ERR("VIDIOC_STREAMON 失败: %s", strerror(errno));
        return -1;
    }
    streaming_ = true;
    return 0;
}

int Capture::dequeue(unsigned *idx, uint32_t *len, double *ts_ms, int timeout_ms)
{
    struct pollfd pfd;
    pfd.fd      = fd_.get();
    pfd.events  = POLLIN;
    pfd.revents = 0;

    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0)
    {
        return (errno == EINTR) ? 1 : -1;
    }
    if (pr == 0)
    {
        return 1;   /* 超时：设备还在但没出帧 */
    }

    /* ⭐ 设备被拔掉时内核返回 **POLLERR|POLLHUP**（实测 revents=0x18），
     * 而且 poll 会**立即返回、不等超时**。POLLNVAL 表示 fd 已失效。
     * 三个都不是「有数据」。（POSIX 规定 ERR/HUP/NVAL 无论 events 里有没有
     * 都会置位，所以必须显式判掉，不能只判 POLLIN。） */
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
    {
        SET_ERR("poll 报告设备异常 revents=0x%x%s%s%s",
                pfd.revents,
                (pfd.revents & POLLERR)  ? " POLLERR"  : "",
                (pfd.revents & POLLHUP)  ? " POLLHUP"  : "",
                (pfd.revents & POLLNVAL) ? " POLLNVAL" : "");
        return -1;
    }

    v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    b.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd_.get(), VIDIOC_DQBUF, &b) < 0)
    {
        if (errno == EAGAIN || errno == EINTR)
        {
            return 1;   /* 还没准备好 / 信号打断，都是「重试」 */
        }
        SET_ERR("VIDIOC_DQBUF 失败: %s", strerror(errno));
        return -1;
    }

    /* ⚠️ bytesused 必须先校验：==0 会让 libjpeg 的 jpeg_mem_src 直接 ERREXIT；
     *    > length 说明驱动给的数不可信。 */
    if (b.bytesused == 0 || b.bytesused > b.length)
    {
        requeue(b.index);
        return 2;
    }
    /* ⚠️ 标了 ERROR 的缓冲直接丢。
     *    但**不能只靠这个标志**：对 MJPEG，uvcvideo 明确不会因为
     *    bytesused < length 就置位（它跳过了压缩格式）—— 截断帧照样会送到手里，
     *    那一层由 libjpeg 的告警计数兜底。 */
    if (b.flags & V4L2_BUF_FLAG_ERROR)
    {
        requeue(b.index);
        return 2;
    }

    *idx   = b.index;
    *len   = b.bytesused;
    *ts_ms = b.timestamp.tv_sec * 1000.0 + b.timestamp.tv_usec / 1000.0;
    return 0;
}

int Capture::dequeueLatest(unsigned *idx, uint32_t *len, double *ts_ms,
                           int *dropped, int timeout_ms)
{
    /* 第一帧：**等**（队列多半是空的） */
    int r = dequeue(idx, len, ts_ms, timeout_ms);
    if (r != 0)
    {
        return r;
    }
    *dropped = 0;

    /* 把已经就绪的帧全排空，只留最新那帧 —— 旧的全部立刻还回去。
     *
     * 为什么不逐帧处理：出帧 33 ms、处理 55 ms，**处理永远赶不上出帧**，
     * 缓冲一直是满的，逐帧处理意味着手上那帧永远是几帧前（≈100 ms）的画面。
     * 排空后延迟回到一帧以内。
     *
     * ⚠️ **这里必须是 0 超时**，这是踩过的坑：一开始复用了阻塞 poll，
     *    结果是**死循环** —— 排空到队列空以后 poll 会一直等，
     *    等到下一帧到达、返回、又被取走……永远排不空，外层循环一步都不推进
     *    （实测卡死 6 分钟）。
     *    「把现成的取完」和「等下一帧」是两件事，超时必须分开。 */
    for (unsigned guard = 0; guard < MAX_DRAIN; guard++)
    {
        unsigned ni  = 0;
        uint32_t nl  = 0;
        double   nts = 0.0;
        int r2 = dequeue(&ni, &nl, &nts, 0);
        if (r2 != 0)
        {
            break;      /* 没有更多现成的帧了 */
        }
        requeue(*idx);  /* 手上这帧更旧，还回去 */
        *idx   = ni;
        *len   = nl;
        *ts_ms = nts;
        (*dropped)++;
    }
    return 0;
}

int Capture::requeue(unsigned idx)
{
    v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    b.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    b.index  = idx;    /* ⚠️ 忘了设 type/memory 会 EINVAL */
    if (ioctl(fd_.get(), VIDIOC_QBUF, &b) < 0)
    {
        SET_ERR("VIDIOC_QBUF(%u) 失败: %s", idx, strerror(errno));
        return -1;
    }
    return 0;
}

void Capture::close()
{
    /* ⭐ 顺序就是 app_device_destroy() 的教训：**先让生产者停，再切内核资源，
     * 最后才拆用户态内存**。这里是 STREAMOFF → munmap → close。
     *
     * ⚠️ 设备已经消失时 STREAMOFF 会失败（ENODEV），**忽略它继续往下**——
     * 卡在错误分支里就永远清理不干净。close 本身会触发 vb2 的队列释放。 */
    if (fd_.valid() && streaming_)
    {
        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(fd_.get(), VIDIOC_STREAMOFF, &type);
        streaming_ = false;
    }
    for (unsigned i = 0; i < nbuf_; i++)
    {
        if (bufs_[i].start != NULL)
        {
            munmap(bufs_[i].start, bufs_[i].len);   /* 只改页表，设备没了也安全 */
            bufs_[i].start = NULL;
        }
    }
    nbuf_ = 0;
    fd_.reset();
}

/* ═══════════════════════ 对外的 C 接口 ═══════════════════════ */

struct AiCapture
{
    Capture        cam;
    JpegDec        dec;
    uint8_t        rgb[AI_CAP_W * AI_CAP_H * 3];
    AiLetterbox    lb;
    AiCaptureStats stats;
    char           err[256];
};

AiCapture *ai_capture_open(const char *dev_path)
{
    if (dev_path == NULL)
    {
        return NULL;
    }

    AiCapture *c = new (std::nothrow) AiCapture();
    if (c == NULL)
    {
        return NULL;
    }
    c->err[0] = '\0';

    int rc = c->cam.open(dev_path, c->err, sizeof(c->err));
    if (rc != 0)
    {
        delete c;
        return NULL;   /* 打不开或格式被改，都当「设备暂时不可用」处理 */
    }
    if (c->cam.start() < 0)
    {
        delete c;
        return NULL;
    }

    c->dec.init();
    return c;
}

int ai_capture_read(AiCapture *c, uint8_t *model_input, int timeout_ms)
{
    if (c == NULL || model_input == NULL)
    {
        return AI_CAP_FATAL;
    }

    unsigned idx  = 0;
    uint32_t len  = 0;
    double   ts   = 0.0;
    int      stale = 0;

    int r = c->cam.dequeueLatest(&idx, &len, &ts, &stale, timeout_ms);
    if (r == 1)
    {
        c->stats.timeouts++;
        return AI_CAP_SKIP;
    }
    if (r == 2)
    {
        c->stats.frames_skipped++;   /* 坏缓冲，dequeue 内部已还回驱动 */
        return AI_CAP_SKIP;
    }
    if (r < 0)
    {
        return AI_CAP_LOST;   /* 设备没了 —— 调用方该 close 后重开 */
    }
    c->stats.frames_skipped += (uint64_t)stale;

    const uint8_t *jpg = (const uint8_t *)c->cam.bufPtr(idx);
    if (jpg == NULL)
    {
        return AI_CAP_LOST;
    }

    int rc = c->dec.decode(jpg, len, c->rgb, AI_CAP_W, AI_CAP_H);

    /* ⭐ 解完码这块内存就不要了，**尽早还给驱动**。
     *    不能更早 —— libjpeg 在 finish 前还可能回头读输入缓冲找 EOI；
     *    也不该更晚 —— 后面 50 ms 的推理没必要占着驱动缓冲。 */
    c->cam.requeue(idx);

    if (rc < 0)
    {
        c->stats.frames_skipped++;
        return AI_CAP_SKIP;   /* 单帧解不开就跳过，别因此退出 */
    }
    /* 有告警基本就是码流被截断（下半张是假数据），不能送进推理 */
    if (c->dec.lastWarnings() > 0)
    {
        c->stats.frames_skipped++;
        return AI_CAP_SKIP;
    }

    ai_letterbox_rgb(c->rgb, AI_CAP_W, AI_CAP_H,
                     model_input, AI_MODEL_W, AI_MODEL_H, &c->lb);
    c->stats.frames_ok++;
    return AI_CAP_OK;
}

void ai_capture_close(AiCapture *c)
{
    delete c;   /* 析构链：Capture::close() → JpegDec 析构，顺序天然正确 */
}

const char *ai_capture_lastError(const AiCapture *c)
{
    return (c != NULL) ? c->err : "句柄为空";
}

void ai_capture_getLetterbox(const AiCapture *c, AiLetterbox *out)
{
    if (c != NULL && out != NULL)
    {
        *out = c->lb;
    }
}

void ai_capture_getStats(const AiCapture *c, AiCaptureStats *out)
{
    if (c != NULL && out != NULL)
    {
        *out = c->stats;
    }
}

void ai_capture_resetStats(AiCapture *c)
{
    if (c != NULL)
    {
        memset(&c->stats, 0, sizeof(c->stats));
    }
}
