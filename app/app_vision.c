/**
 * @file app_vision.c
 * @brief 视觉结论接入 + 融合判定线程（设计说明见 app_vision.h）
 */
#include "app_vision.h"
#include "app_common.h"
#include "app_device.h"
#include "app_mqtt.h"
#include "app_rules.h"
#include "app_model.h"
#include "log/log.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

/* ══════════════════════════════════════════════════════════════
 *  状态（除 g_listen_fd 外全部由判定线程独占）
 * ══════════════════════════════════════════════════════════════ */

static int g_listen_fd = -1;
static int g_conn_fd = -1;
static pthread_t g_tid;
static int g_thread_started = 0;
static volatile int g_stop = 0;

static long            g_last_rx_ms = 0; /* 最近一次收到结论的时刻（本地单调钟）*/
static int             g_ever_seen = 0;  /* 收到过 HELLO 吗 */
static int             g_cam_ok = 0;     /* 对端最近一次报的取流状态 */
static FusionVisionIn  g_vis;            /* 最近一次结论的内容 */
static char            g_model_full[FUSION_MODEL_MAX]; /* "名字@哈希"，供 con4 文本用 */
static long long       g_peer_seq = -1;
static long long       g_last_chg_ms = 0;
static unsigned long long g_bad_msgs = 0; /* 解析失败/超长，限流上报 */

/* 两个上报策略：融合结论（conn_type 5）与视觉结论（conn_type 4） */
static FusionUpPolicy g_fus_pol;
static FusionUpPolicy g_vis_pol;
static int g_last_mqtt_conn = 0;

/* ══════════════════════════════════════════════════════════════
 *  解析（纯函数）
 * ══════════════════════════════════════════════════════════════ */

/** 把 "0.92" 转成 92（四舍五入）；非法返回 -1 */
static int score_to_pct(const char *s)
{
    char *end = NULL;
    double v;

    if (s == NULL || s[0] == '\0')
    {
        return -1;
    }
    v = strtod(s, &end);
    if (end == s || v < 0.0 || v > 1.0)
    {
        return -1;
    }
    return (int)(v * 100.0 + 0.5);
}

/** 解析 "person:0.92,dog:0.31" → vis->cls[] */
static void parse_cls(const char *s, FusionVisionIn *vis)
{
    char buf[VISION_IPC_MAX];
    char *save = NULL;
    char *tok;

    vis->n = 0;
    if (s == NULL || s[0] == '\0')
    {
        return;
    }
    snprintf(buf, sizeof(buf), "%s", s);

    for (tok = strtok_r(buf, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save))
    {
        char *colon;
        int pct;
        if (vis->n >= FUSION_MAX_CLS)
        {
            break;
        }
        colon = strchr(tok, ':');
        if (colon != NULL)
        {
            *colon = '\0';
            pct = score_to_pct(colon + 1);
        }
        else
        {
            pct = -1;
        }
        if (tok[0] == '\0')
        {
            continue;
        }
        snprintf(vis->cls[vis->n].name, FUSION_NAME_MAX, "%s", tok);
        vis->cls[vis->n].score_pct = (pct >= 0) ? pct : 0;
        vis->n++;
    }
}

int app_vision_parse(const char *buf, int len, VisionMsg *out)
{
    char tmp[VISION_IPC_MAX];
    char *type;
    char *tok;

    if (buf == NULL || out == NULL || len <= 0 || len >= VISION_IPC_MAX)
    {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->type = VISION_MSG_INVALID;

    memcpy(tmp, buf, (size_t)len);
    tmp[len] = '\0';

    /* 版本前缀：不带 V1| 的一律不认（将来 V2 可以并存） */
    if (strncmp(tmp, "V1|", 3) != 0)
    {
        return -1;
    }
    type = tmp + 3;
    tok = strchr(type, '|');
    if (tok != NULL)
    {
        *tok = '\0';
    }

    if (strcmp(type, "HELLO") == 0)
    {
        out->type = VISION_MSG_HELLO;
    }
    else if (strcmp(type, "STATE") == 0)
    {
        out->type = VISION_MSG_STATE;
        out->cam_ok = 1; /* 老版本消息没有 cam= 时按"可用"处理，免得误判成看不见 */
    }
    else
    {
        return -1; /* 未知类型：整条丢弃（向前兼容靠的是忽略未知**字段**） */
    }

    /*
     * ⚠️ 必须是 while 循环，不能写成 for 的步进表达式 `tok = strchr(tok,'|')`：
     *    循环体已经把那个 '|' 写成了 '\0'，步进再去找 '|' 必然返回 NULL ——
     *    结果是**只解析了第一个键值对**（HELLO 的 model/hash、STATE 的 cls 全丢），
     *    而且不报错，表现为"模型版本一直是空的""画面一直是空的"。
     */
    tok = (tok != NULL) ? tok + 1 : NULL;
    while (tok != NULL)
    {
        char *eq;
        char *next = strchr(tok, '|');

        if (next != NULL)
        {
            *next = '\0';
        }
        eq = strchr(tok, '=');
        if (eq != NULL)
        {
            const char *k = tok;
            const char *v;
            *eq = '\0';
            v = eq + 1; /* 值从 '=' 后面开始 */

            if (strcmp(k, "proto") == 0)
            {
                out->proto = atoi(v);
            }
            else if (strcmp(k, "model") == 0)
            {
                snprintf(out->model_name, sizeof(out->model_name), "%s", v);
            }
            else if (strcmp(k, "hash") == 0)
            {
                snprintf(out->model_hash, sizeof(out->model_hash), "%s", v);
            }
            else if (strcmp(k, "labels") == 0)
            {
                out->labels = atoi(v);
            }
            else if (strcmp(k, "t") == 0)
            {
                out->t = strtoll(v, NULL, 10);
            }
            else if (strcmp(k, "seq") == 0)
            {
                out->seq = strtoll(v, NULL, 10);
            }
            else if (strcmp(k, "chg") == 0)
            {
                out->chg = atoi(v);
            }
            else if (strcmp(k, "cam") == 0)
            {
                out->cam_ok = atoi(v);
            }
            else if (strcmp(k, "cls") == 0)
            {
                parse_cls(v, &out->vis);
            }
            /* 其余键：忽略（向前兼容） */
        }
        /*
         * ⚠️ 是 `next + 1` 不是 `next`：上面刚把那个 '|' 写成了 '\0'，
         * 直接跳 next 落到的是一个空串，下一圈就结束了 ——
         * 表现是"只解析了第一个键值对"，而且一声不吭（HELLO 的 model/hash、
         * STATE 的 cls 全丢，画面永远是空的）。这个坑我在这个函数里踩了两次。
         */
        tok = (next != NULL) ? next + 1 : NULL;
    }

    /*
     * 版本：`V1|` 前缀才是权威的（两种消息都带）。
     * `proto=` 只是 HELLO 里的冗余说明，**STATE 不带它** ——
     * 所以缺省按 1 处理，只有"明确写了别的版本号"才拒收：
     * 宁可不用，也别按错的格式解释。
     */
    if (out->proto != 0 && out->proto != 1)
    {
        return -1;
    }
    return 0;
}

/* ══════════════════════════════════════════════════════════════
 *  连接管理（都在判定线程里）
 * ══════════════════════════════════════════════════════════════ */

static void accept_client(void)
{
    int fd = accept(g_listen_fd, NULL, NULL);
    if (fd < 0)
    {
        return;
    }
    /*
     * 单客户端：ai 重启时旧连接一定已经 EOF，新连接到来就说明旧的没用了。
     * 先关旧 fd 再收新的 —— 否则旧 fd 会一直挂在 poll 里空转。
     */
    if (g_conn_fd >= 0)
    {
        log_warn("视觉进程重复连接：关掉旧连接，收下新的");
        close(g_conn_fd);
    }
    g_conn_fd = fd;
    log_info("视觉进程已接入（%s）", GATEWAY_VISION_SOCK);
}

static void drop_client(const char *why)
{
    if (g_conn_fd >= 0)
    {
        close(g_conn_fd);
        g_conn_fd = -1;
        log_warn("视觉进程断开：%s", why);
    }
    /* 注意：这里**不**立刻把视觉判成失效 —— 守护进程 2 秒内就会把它拉起来，
       频繁连接抖动不该让云端看到一串 lost/ok 边沿。失效由"30 秒没消息"决定。 */
}

static void recv_client(void)
{
    char buf[VISION_IPC_MAX];
    VisionMsg msg;
    int n;

    /*
     * MSG_TRUNC：对端发超长时也要拿到真实长度，好把它识别出来丢掉；
     * **永远不信对端给的任何长度**。
     */
    n = (int)recv(g_conn_fd, buf, sizeof(buf) - 1, MSG_TRUNC);
    if (n == 0)
    {
        drop_client("对端关闭");
        return;
    }
    if (n < 0)
    {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        {
            return; /* 非阻塞 accept 的误报，不是错误 */
        }
        drop_client(strerror(errno));
        return;
    }
    if (n >= (int)sizeof(buf))
    {
        g_bad_msgs++;
        if (g_bad_msgs == 1 || g_bad_msgs % 100 == 0)
        {
            log_error("视觉结论超长（%d 字节，上限 %d），已丢弃 %llu 条",
                      n, VISION_IPC_MAX - 1, g_bad_msgs);
        }
        return;
    }

    if (app_vision_parse(buf, n, &msg) != 0)
    {
        g_bad_msgs++;
        if (g_bad_msgs == 1 || g_bad_msgs % 100 == 0)
        {
            log_error("视觉结论解析失败，已丢弃 %llu 条（内容：%.40s）", g_bad_msgs, buf);
        }
        return;
    }

    if (msg.type == VISION_MSG_HELLO)
    {
        log_info("视觉模型：%s@%s（%d 类）", msg.model_name, msg.model_hash, msg.labels);
        /* 模型版本拼进 vision.model，供 conn_type 4 的文本带出去（云端归因） */
        snprintf(g_vis.model, sizeof(g_vis.model), "%s@%s", msg.model_name, msg.model_hash);
        snprintf(g_model_full, sizeof(g_model_full), "%s@%s", msg.model_name, msg.model_hash);
        g_ever_seen = 1;
        return;
    }

    /* STATE：整条都是状态快照，不是事件 */
    g_last_rx_ms = app_common_getMonoTimeMs();
    g_peer_seq = msg.seq;
    g_cam_ok = msg.cam_ok;
    g_vis.vis_state = FUS_VIS_OK; /* 内容有效性由新鲜度决定，见 current_vis_state() */
    g_vis.n = msg.vis.n;
    memcpy(g_vis.cls, msg.vis.cls, sizeof(g_vis.cls));
    g_ever_seen = 1;

    /* 每条 IPC 只记 DEBUG：10 秒一条心跳按 INFO 打就是 8640 行/天 */
    log_debug("视觉状态：seq=%lld chg=%d cam=%d 类别数=%d", msg.seq, msg.chg, msg.cam_ok, g_vis.n);
    if (msg.chg)
    {
        if (!msg.cam_ok)
        {
            /* ⚠️ 别写成"画面清空" —— 那是"看过了、没人"的意思，
               而 cam=0 是"根本没看成"，两者对融合判断完全相反 */
            log_info("视觉：取流不可用（cam=0，去抖后确认）");
        }
        else if (msg.vis.n == 0)
        {
            log_info("视觉：画面清空（去抖后确认）");
        }
        else
        {
            char cls[FUSION_TEXT_MAX];
            app_fusion_clsText(&g_vis, cls, (int)sizeof(cls));
            log_info("视觉：%s（去抖后确认）", cls);
        }
        g_last_chg_ms = g_last_rx_ms;
    }
}

/* ══════════════════════════════════════════════════════════════
 *  判定与上报
 * ══════════════════════════════════════════════════════════════ */

/** 视觉当前的可用性：新鲜度只看**本地接收时刻**，不信任对端给的时间 */
static FusionVisState current_vis_state(long now_ms)
{
    if (!g_ever_seen)
    {
        return FUS_VIS_LOST; /* 从没连上过（ai 没起来/模型没加载） */
    }
    if (g_last_rx_ms == 0 || now_ms - g_last_rx_ms > VISION_STALE_MS)
    {
        return FUS_VIS_LOST; /* 30 秒没消息 */
    }
    if (!g_cam_ok)
    {
        return FUS_VIS_NOCAM; /* ai 活着，但取不到画面 */
    }
    return FUS_VIS_OK;
}

/** 发一条结论帧（conn_type 4 或 5，id 固定 0000 —— 方案 §二 的契约） */
static int send_conclusion(unsigned char conn_type, const char *text)
{
    static const unsigned char id[2] = {0x00, 0x00};
    return app_device_sendUpFrame(conn_type, id, 2, text, (int)strlen(text));
}

/** 融合结论：读快照 → 判定 → 按需上报 */
static void fusion_publish(long now_ms)
{
    ModbusPollSnap snaps[MODBUS_MAX_POLL];
    FusionInput in;
    char text[FUSION_TEXT_MAX];
    int count = app_modbus_getPollCount();
    int n;

    if (count <= 0)
    {
        return;
    }
    if (count > MODBUS_MAX_POLL)
    {
        count = MODBUS_MAX_POLL;
    }
    for (int i = 0; i < count; i++)
    {
        if (app_modbus_getSnapshot(i, &snaps[i]) != 0)
        {
            memset(&snaps[i], 0, sizeof(snaps[i]));
        }
    }

    if (app_fusion_buildInput(snaps, count, FUSION_TEMP_LABEL, FUSION_HUM_LABEL,
                              &g_vis, now_ms, &in) != 0)
    {
        return;
    }

    n = app_fusion_step(&g_fus_pol, &in, now_ms, text, (int)sizeof(text));
    if (n != 1)
    {
        return;
    }
    if (send_conclusion(5, text) == 0)
    {
        log_info("融合结论已上报：%s", text);
        app_fusion_commit(&g_fus_pol, now_ms);
    }
    else
    {
        /* 不提交：这条边沿还没出去，5 秒后重试（check_alarms 的老教训） */
        log_warn("融合结论上报失败，%d ms 后重试", FUSION_RETRY_MS);
        app_fusion_fail(&g_fus_pol, now_ms);
    }
}

/** 视觉结论：类别集合变了就报，否则 60 秒一条心跳 */
static void vision_publish(long now_ms)
{
    char text[FUSION_TEXT_MAX];
    int n;

    n = app_fusion_visionUp_step(&g_vis_pol, &g_vis, now_ms, text, (int)sizeof(text));
    if (n != 1)
    {
        return;
    }
    if (send_conclusion(4, text) == 0)
    {
        log_debug("视觉结论已上报：%s", text);
        app_fusion_commit(&g_vis_pol, now_ms);
    }
    else
    {
        app_fusion_fail(&g_vis_pol, now_ms);
    }
}

static void *vision_thread(void *arg)
{
    (void)arg;
    log_info("融合判定线程启动（tick %d ms，失联阈值 %d ms）", VISION_TICK_MS, VISION_STALE_MS);

    while (!g_stop)
    {
        struct pollfd pfd[2];
        nfds_t n = 0;
        long now_ms;

        pfd[n].fd = g_listen_fd;
        pfd[n].events = POLLIN;
        pfd[n].revents = 0;
        n++;
        if (g_conn_fd >= 0)
        {
            pfd[n].fd = g_conn_fd;
            pfd[n].events = POLLIN;
            pfd[n].revents = 0;
            n++;
        }

        if (poll(pfd, n, VISION_TICK_MS) > 0)
        {
            if (pfd[0].revents & POLLIN)
            {
                accept_client();
            }
            if (n > 1 && (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)))
            {
                recv_client();
            }
        }

        now_ms = app_common_getMonoTimeMs();

        /* 视觉可用性跟着时间和 cam 标志走（每条结论都刷新一次状态） */
        g_vis.vis_state = current_vis_state(now_ms);

        /*
         * MQTT 重连后补发：断线期间结论是被丢弃的（"最新状态优先"），
         * 但结论不补就是一段盲区 —— 云端不知道设备现在什么状态。
         * 把策略恢复成"从未上报"，下一次 step 必然发一条。
         */
        {
            int conn = app_mqtt_isConnected();
            if (conn && !g_last_mqtt_conn)
            {
                log_info("MQTT 已连接：补发当前视觉/融合结论");
                app_fusion_reset(&g_fus_pol);
                app_fusion_reset(&g_vis_pol);
            }
            g_last_mqtt_conn = conn;
        }

        /*
         * 控制面（规则）—— 必须在 fusion_publish **之前**：
         * 同一个 tick 里刚下发的规则，这一轮判定就该按新表走，
         * 否则"云端改规则 → 结论翻转"会多延迟一个 tick（演示时看得出来）。
         *
         * 这一行也是"规则表只有一个执行者"的全部秘密：
         * 换表发生在这里，而读表（app_fusion_decide）也在这一条线程上。
         */
        app_rules_poll(now_ms);

        /* 模型 OTA 的控制面（阶段 5）—— 同样是"只有一个执行者"，
         * 命令的校验/版本门/落盘都在这一条线程上，所以不需要锁。 */
        app_model_poll(now_ms);

        fusion_publish(now_ms);
        vision_publish(now_ms);
    }

    log_info("融合判定线程退出");
    return NULL;
}

/* ══════════════════════════════════════════════════════════════
 *  启动 / 停止
 * ══════════════════════════════════════════════════════════════ */

/** 填一个 AF_UNIX 地址；路径太长返回 -1 */
static int fill_addr(struct sockaddr_un *addr, const char *path)
{
    size_t plen = strlen(path);
    if (plen >= sizeof(addr->sun_path))
    {
        log_error("socket 路径太长（上限 %zu）：%s", sizeof(addr->sun_path) - 1, path);
        return -1;
    }
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    memcpy(addr->sun_path, path, plen + 1);
    return 0;
}

int app_vision_start(void)
{
    struct sockaddr_un addr;

    if (g_thread_started)
    {
        return 0; /* 幂等 */
    }
    if (fill_addr(&addr, GATEWAY_VISION_SOCK) != 0)
    {
        return -1;
    }

    /*
     * 路径已存在？先**探活**再决定：
     *   · 能连上 → 真有一个实例在跑，让出（两个 gateway app 抢同一个 socket 没有意义）
     *   · 连不上（ECONNREFUSED）→ 是上次崩溃留下的**死文件**，unlink 掉
     * 直接 unlink 是错的：会把正在跑的实例的 socket 删掉。
     */
    if (access(GATEWAY_VISION_SOCK, F_OK) == 0)
    {
        int probe = socket(AF_UNIX, SOCK_SEQPACKET, 0);
        int alive = 0;
        if (probe >= 0)
        {
            if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0)
            {
                alive = 1;
            }
            close(probe);
        }
        if (alive)
        {
            log_error("%s 已被占用（另一个实例在跑？）—— 融合判断不启动", GATEWAY_VISION_SOCK);
            return -1;
        }
        log_warn("%s 是上次残留的死 socket，清理掉", GATEWAY_VISION_SOCK);
        unlink(GATEWAY_VISION_SOCK);
    }

    g_listen_fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (g_listen_fd < 0)
    {
        log_error("创建视觉 socket 失败：%s", strerror(errno));
        return -1;
    }
    if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        log_error("绑定 %s 失败：%s", GATEWAY_VISION_SOCK, strerror(errno));
        close(g_listen_fd);
        g_listen_fd = -1;
        return -1;
    }
    /* 同 uid 才能连（两边都是 root；放 /run 而不是 /tmp，也是为了避免被抢注） */
    (void)chmod(GATEWAY_VISION_SOCK, 0600);
    if (listen(g_listen_fd, 2) != 0)
    {
        log_error("监听 %s 失败：%s", GATEWAY_VISION_SOCK, strerror(errno));
        close(g_listen_fd);
        g_listen_fd = -1;
        unlink(GATEWAY_VISION_SOCK);
        return -1;
    }

    /* 策略从"从未上报"开始：首条结论必发（哪怕 ai 还没接进来，
       也要让云端知道"当前视觉不可用"） */
    app_fusion_reset(&g_fus_pol);
    app_fusion_reset(&g_vis_pol);
    g_last_mqtt_conn = app_mqtt_isConnected();

    g_stop = 0;
    if (pthread_create(&g_tid, NULL, vision_thread, NULL) != 0)
    {
        log_error("创建融合判定线程失败");
        close(g_listen_fd);
        g_listen_fd = -1;
        unlink(GATEWAY_VISION_SOCK);
        return -1;
    }
    g_thread_started = 1;
    log_info("视觉结论通道已就绪：%s", GATEWAY_VISION_SOCK);
    return 0;
}

void app_vision_stop(void)
{
    if (!g_thread_started)
    {
        return; /* 幂等 */
    }
    g_stop = 1;
    pthread_join(g_tid, NULL);
    g_thread_started = 0;

    if (g_conn_fd >= 0)
    {
        close(g_conn_fd);
        g_conn_fd = -1;
    }
    if (g_listen_fd >= 0)
    {
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    unlink(GATEWAY_VISION_SOCK);
    log_info("视觉结论通道已关闭");
}
