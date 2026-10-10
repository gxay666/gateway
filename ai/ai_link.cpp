/**
 * @file ai_link.cpp
 * @brief 结论通道客户端（见 ai_link.h 的说明与三条纪律）
 *
 * 协议是 **ASCII 文本**，不是二进制 struct：
 *   V1|HELLO|proto=1|name=gateway-ai|model=<名字>|hash=<8位>|labels=<n>
 *   V1|STATE|t=<单调ms>|seq=<序号>|chg=<0/1>|cls=<name:pct,...>
 *
 * 选文本而不是 struct 的三个理由：
 *   · 跨编译器/跨版本的 struct 布局是**隐性契约**（项目吃过 rknn ABI 的亏）；
 *   · 假对端用 Python/netcat 就能造，测试成本最低；
 *   · 消息频率是"分钟几条"，编码开销无意义。
 */
#include "ai_link.h"

#include <errno.h>
#include <fcntl.h>
#include <new> /* std::nothrow —— -fno-exceptions 下 new 失败靠它，不靠异常 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

struct AiLink
{
    int      fd;            /* -1 = 未连接 */
    long long next_try_ms;  /* 退避：到这个时刻才重试连接 */
    int      backoff_ms;    /* 当前退避值 */
    unsigned long long dropped;
    char     path[sizeof(((struct sockaddr_un *)0)->sun_path)];
};

/** 把 '|' '=' 和控制字符换成 '_' —— 它们是协议的分隔符，不能出现在值里 */
static void sanitize(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (dst == NULL || cap == 0)
    {
        return;
    }
    if (src != NULL)
    {
        for (; src[i] != '\0' && i + 1 < cap; i++)
        {
            unsigned char c = (unsigned char)src[i];
            dst[i] = (c == '|' || c == '=' || c < 0x20 || c == 0x7f) ? '_' : (char)c;
        }
    }
    dst[i] = '\0';
}

AiLink *ai_link_open(const char *sock_path)
{
    AiLink *l = new (std::nothrow) AiLink();
    if (l == NULL)
    {
        return NULL;
    }
    l->fd = -1;
    l->next_try_ms = 0; /* 第一次 tick 就试连 */
    l->backoff_ms = AI_LINK_BACKOFF_MIN_MS;
    l->dropped = 0;

    const char *p = (sock_path != NULL && sock_path[0] != '\0') ? sock_path : GATEWAY_VISION_SOCK;
    {
        size_t plen = strlen(p);
        if (plen >= sizeof(l->path))
        {
            /* sun_path 装不下 = 永远连不上，早说不晚说 */
            fprintf(stderr, "ai_link: socket 路径太长（上限 %zu）: %s\n", sizeof(l->path) - 1, p);
            delete l;
            return NULL;
        }
        memcpy(l->path, p, plen + 1);
    }
    return l;
}

/** 建一个连到 app 的 socket；成功返回 fd，失败返回 -1（不设 next_try，由调用方决定） */
static int try_connect(const char *path)
{
    struct sockaddr_un addr;
    size_t plen;
    int fd;

    plen = strlen(path);
    if (plen >= sizeof(addr.sun_path))
    {
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd < 0)
    {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    /* 用 memcpy 而不是 strncpy：长度已经算过，strncpy 会触发
       -Wstringop-truncation（"可能被截断"）—— 那种告警看多了会麻痹，留着没用 */
    memcpy(addr.sun_path, path, plen + 1);

    /* 连接这一步是阻塞的：本地 UDS 要么立刻成功，要么立刻 ENOENT/ECONNREFUSED */
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        close(fd);
        return -1;
    }

    /*
     * 连上之后才设非阻塞：这样"连接"不会半途返回 EINPROGRESS（本地 UDS 常见做法），
     * 而"发送"永远不阻塞推理循环。
     */
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0)
    {
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    return fd;
}

static void drop_link(AiLink *l, long long now_ms)
{
    if (l->fd >= 0)
    {
        close(l->fd);
        l->fd = -1;
    }
    /* 退避：1→2→4→8→16→30s 封顶，连上了就清零（见 ai_link_tick） */
    l->next_try_ms = now_ms + l->backoff_ms;
    l->backoff_ms *= 2;
    if (l->backoff_ms > AI_LINK_BACKOFF_MAX_MS)
    {
        l->backoff_ms = AI_LINK_BACKOFF_MAX_MS;
    }
}

int ai_link_tick(AiLink *l, long long now_ms)
{
    if (l == NULL)
    {
        return -1;
    }
    if (l->fd >= 0)
    {
        return 0; /* 已连接：什么都不做（断开会由 send 发现） */
    }
    if (now_ms < l->next_try_ms)
    {
        return -1; /* 还在退避里 */
    }

    l->fd = try_connect(l->path);
    if (l->fd < 0)
    {
        drop_link(l, now_ms); /* 第一次失败就进入退避，别每帧都重试 */
        return -1;
    }
    l->backoff_ms = AI_LINK_BACKOFF_MIN_MS;
    return 1; /* 刚连上 —— 调用方必须立刻发 HELLO + 当前状态 */
}

int ai_link_isConnected(const AiLink *l)
{
    return (l != NULL && l->fd >= 0) ? 1 : 0;
}

unsigned long long ai_link_dropped(const AiLink *l)
{
    return (l != NULL) ? l->dropped : 0;
}

/**
 * @brief 发一条已经拼好的消息。
 *
 * 失败语义要分清：
 *   · EAGAIN/EWOULDBLOCK → 对端缓冲区满：**丢帧**、计数，但连接还在；
 *   · EPIPE/ECONNRESET/ENOTCONN → 对端没了：关连接、进退避，下次 tick 重连。
 * 两种情况都**不重试、不阻塞** —— 结论是"最新状态优先"的数据，
 * 下一条心跳（10 秒）会把当前状态重新带上，丢一条不会让云端停在错误状态。
 */
static int send_msg(AiLink *l, const char *msg, int len)
{
    int n;

    if (l == NULL || l->fd < 0 || msg == NULL || len <= 0)
    {
        if (l != NULL)
        {
            l->dropped++;
        }
        return -1;
    }

    /* MSG_NOSIGNAL：对端已关时返回 EPIPE 而不是让进程吃 SIGPIPE 死掉 */
    n = (int)send(l->fd, msg, (size_t)len, MSG_NOSIGNAL);
    if (n < 0)
    {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            l->dropped++;
        }
        else
        {
            l->dropped++;
            /* 对端死了：立刻标记断开，不用等下一条消息才发现 */
            close(l->fd);
            l->fd = -1;
            /* now 未知 —— 用 0 会立刻重连，这里退化成"下次 tick 的 now"由调用方给。
               为了不依赖时间参数，把 next_try 置 0：下次 tick 会立刻重试，
               而 tick 的退避逻辑在失败时才生效（重连失败会重新退避）。 */
            l->next_try_ms = 0;
        }
        return -1;
    }
    return 0;
}

int ai_link_sendHello(AiLink *l, const char *model, const char *hash, int labels)
{
    char msg[AI_LINK_MSG_MAX];
    char m[64], h[32];
    int n;

    sanitize(m, sizeof(m), model != NULL ? model : "?");
    sanitize(h, sizeof(h), hash != NULL ? hash : "?");

    n = snprintf(msg, sizeof(msg), "V1|HELLO|proto=1|name=gateway-ai|model=%s|hash=%s|labels=%d",
                 m, h, labels);
    if (n <= 0 || n >= (int)sizeof(msg))
    {
        return -1;
    }
    return send_msg(l, msg, n);
}

int ai_link_sendState(AiLink *l, long long mono_ms, long long seq, int chg,
                      int cam_ok, const char *cls_kv)
{
    char head[160];
    char body[192];
    char msg[AI_LINK_MSG_MAX];
    int hn, bn;

    sanitize(body, sizeof(body), cls_kv != NULL ? cls_kv : "");

    hn = snprintf(head, sizeof(head), "V1|STATE|t=%lld|seq=%lld|chg=%d|cam=%d|cls=",
                  mono_ms, seq, chg != 0 ? 1 : 0, cam_ok != 0 ? 1 : 0);
    if (hn <= 0 || hn >= (int)sizeof(head))
    {
        return -1;
    }

    bn = snprintf(msg, sizeof(msg), "%s%s", head, body);
    if (bn < 0)
    {
        return -1;
    }
    if (bn >= (int)sizeof(msg))
    {
        /*
         * 超长：截断类别列表**而不是整条丢掉** —— 状态本身（有人/无人）
         * 比它带了几个框重要得多。这里按剩余空间硬截。
         */
        int room = (int)sizeof(msg) - 1 - hn;
        if (room < 0)
        {
            room = 0;
        }
        bn = snprintf(msg, sizeof(msg), "%s%.*s", head, room, body);
        if (bn < 0 || bn >= (int)sizeof(msg))
        {
            return -1;
        }
    }
    return send_msg(l, msg, bn);
}

void ai_link_close(AiLink *l)
{
    if (l == NULL)
    {
        return;
    }
    if (l->fd >= 0)
    {
        close(l->fd);
        l->fd = -1;
    }
    delete l;
}
