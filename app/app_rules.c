/**
 * @file app_rules.c
 * @brief 控制面实现：规则解析 / 校验 / 落盘 / 换表 / 回执（阶段 4b）。
 *
 * 线程模型的完整说明在 app_rules.h 的文件头，这里只重复最关键的一句：
 * **paho 线程只搬字节，所有决定都在判定线程上做**
 * —— 于是"原子替换"不需要任何同步原语，原子性来自"只有一个执行者"。
 */
#include "app_rules.h"

#include "app_device.h"
#include "app_mqtt.h"
#include "log/log.h"

#include "cJSON/cJSON.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* ══════════════════════════════════════════════════════════════
 *  错误码
 * ══════════════════════════════════════════════════════════════ */

const char *app_rules_errName(int err)
{
    switch (err)
    {
    case RULES_OK:                  return "ok";
    case RULES_ERR_TOO_LONG:        return "too_long";
    case RULES_ERR_BAD_JSON:        return "bad_json";
    case RULES_ERR_BAD_VERSION:     return "bad_version";
    case RULES_ERR_BAD_RULES_COUNT: return "bad_rules_count";
    case RULES_ERR_DUP_CELL:        return "dup_cell";
    case RULES_ERR_BAD_TEMP:        return "bad_temp";
    case RULES_ERR_BAD_PRES:        return "bad_pres";
    case RULES_ERR_BAD_SEV:         return "bad_sev";
    case RULES_ERR_BAD_REASON:      return "bad_reason";
    case RULES_ERR_BAD_PERSON_CLASS:return "bad_person_class";
    case RULES_ERR_STALE:           return "stale";
    case RULES_ERR_VERSION_CONFLICT:return "version_conflict";
    case RULES_ERR_IO:              return "io";
    default:                        return "unknown";
    }
}

/* ══════════════════════════════════════════════════════════════
 *  解析 + 校验（纯函数，不做 IO）
 * ══════════════════════════════════════════════════════════════ */

/** 枚举名 ↔ 下标。**顺序必须与 app_fusion.h 的枚举一致**（表就踩过这个坑） */
static const char *const TEMP_NAMES[3] = {"normal", "high", "unknown"};
static const char *const PRES_NAMES[3] = {"absent", "present", "unknown"};

/**
 * 名字是否可用于**类名 / 原因码**。
 *
 * 字符集不是洁癖，是协议约束：
 *   · `|` 是上行文本 `k=v|k=v` 和去重键 `sev|reason|vis|model` 的分隔符
 *   · `,` `:` 是视觉 IPC 里 `cls=名:分数,名:分数` 的分隔符 ——
 *     含这两个字符的类名**根本到不了这里**（在 AI 侧就被切碎了），
 *     放进来只会得到一个永远匹配不上的判据
 *   · 控制字符会污染日志与文本
 */
static int name_chars_ok(const char *s, int reject_comma_colon)
{
    for (const char *p = s; *p != '\0'; p++)
    {
        unsigned char c = (unsigned char)*p;
        if (c == '|' || c < 0x20 || c == 0x7F)
        {
            return 0;
        }
        if (reject_comma_colon && (c == ',' || c == ':'))
        {
            return 0;
        }
    }
    return 1;
}

int app_rules_parse(const char *json, int len, FusionRuleTable *out, int *err)
{
    cJSON *root = NULL;
    const cJSON *cells = NULL;
    const cJSON *version = NULL;
    const cJSON *pclass = NULL;
    int seen[3][3];
    int err_local = RULES_OK;
    int rc = -1;
    int n = 0;

    if (err != NULL)
    {
        *err = RULES_OK;
    }
    if (json == NULL || out == NULL || len <= 0)
    {
        if (err != NULL) { *err = RULES_ERR_BAD_JSON; }
        return -1;
    }
    if (len > RULES_MSG_MAX)
    {
        if (err != NULL) { *err = RULES_ERR_TOO_LONG; }
        return -1;
    }

    /*
     * payload 不是 NUL 结尾的字符串（MQTT 载荷可以含任意字节），
     * 所以先拷到栈上加结束符 —— 不能直接把裸指针交给 cJSON_Parse。
     */
    {
        char buf[RULES_MSG_MAX + 1];

        memcpy(buf, json, (size_t)len);
        buf[len] = '\0';
        root = cJSON_Parse(buf);
    }
    if (root == NULL || !cJSON_IsObject(root))
    {
        err_local = RULES_ERR_BAD_JSON;
        goto done;
    }

    /* ── rule_version：整数且 ≥ 1 ── */
    version = cJSON_GetObjectItem(root, "rule_version");
    if (version == NULL || !cJSON_IsNumber(version) ||
        version->valuedouble != (double)version->valueint ||
        version->valueint < 1)
    {
        err_local = RULES_ERR_BAD_VERSION;
        goto done;
    }
    out->version = version->valueint;

    /* ── person_class：判成"有人"的类别名 ── */
    pclass = cJSON_GetObjectItem(root, "person_class");
    if (pclass == NULL || !cJSON_IsString(pclass) ||
        pclass->valuestring == NULL || pclass->valuestring[0] == '\0' ||
        strlen(pclass->valuestring) >= FUSION_NAME_MAX ||
        !name_chars_ok(pclass->valuestring, 1))
    {
        err_local = RULES_ERR_BAD_PERSON_CLASS;
        goto done;
    }
    snprintf(out->person_class, sizeof(out->person_class), "%s", pclass->valuestring);

    /* ── cells：必须恰好 9 格、坐标不重复 ──
     * 缺格必须明确拒绝：漏过去的那格是零值（sev=0、reason=""），
     * 会产出"没有原因码的结论"，而且**编译器和运行期都不会有任何抱怨**。 */
    cells = cJSON_GetObjectItem(root, "cells");
    if (cells == NULL || !cJSON_IsArray(cells) || cJSON_GetArraySize(cells) != 9)
    {
        err_local = RULES_ERR_BAD_RULES_COUNT;
        goto done;
    }

    memset(seen, 0, sizeof(seen));
    {
        const cJSON *c = NULL;

        cJSON_ArrayForEach(c, cells)
        {
            const cJSON *jt = cJSON_GetObjectItem(c, "t");
            const cJSON *jp = cJSON_GetObjectItem(c, "p");
            const cJSON *jr = cJSON_GetObjectItem(c, "reason");
            int ti = -1, pi = -1, sev = 0;
            int k;

            if (!cJSON_IsObject(c) || jt == NULL || !cJSON_IsString(jt) ||
                jp == NULL || !cJSON_IsString(jp))
            {
                err_local = RULES_ERR_BAD_TEMP;
                goto done;
            }
            for (k = 0; k < 3; k++)
            {
                if (strcmp(jt->valuestring, TEMP_NAMES[k]) == 0) { ti = k; }
                if (strcmp(jp->valuestring, PRES_NAMES[k]) == 0) { pi = k; }
            }
            if (ti < 0) { err_local = RULES_ERR_BAD_TEMP; goto done; }
            if (pi < 0) { err_local = RULES_ERR_BAD_PRES; goto done; }
            if (seen[ti][pi]) { err_local = RULES_ERR_DUP_CELL; goto done; }

            /* sev 借 get_int 取，但错误码要报 bad_sev 而不是别的 */
            {
                const cJSON *js = cJSON_GetObjectItem(c, "sev");

                if (js == NULL || !cJSON_IsNumber(js) ||
                    js->valuedouble != (double)js->valueint ||
                    js->valueint < 0 || js->valueint > 2)
                {
                    err_local = RULES_ERR_BAD_SEV;
                    goto done;
                }
                sev = js->valueint;
            }

            if (jr == NULL || !cJSON_IsString(jr) || jr->valuestring == NULL ||
                jr->valuestring[0] == '\0' ||
                strlen(jr->valuestring) >= FUSION_REASON_MAX ||
                !name_chars_ok(jr->valuestring, 0))
            {
                /* 超长必须在这里拦住：reason 撑破文本会让 app_fusion_step 直接
                 * return -1，等于**所有融合结论静默停发** —— 坏规则变成拒绝服务。 */
                err_local = RULES_ERR_BAD_REASON;
                goto done;
            }

            seen[ti][pi] = 1;
            out->cell[ti][pi].sev = (FusionSeverity)sev;
            snprintf(out->cell[ti][pi].reason,
                     sizeof(out->cell[ti][pi].reason), "%s", jr->valuestring);
            n++;
        }
    }

    if (n != 9)
    {
        err_local = RULES_ERR_BAD_RULES_COUNT;
        goto done;
    }
    rc = 0;

done:
    /* 成功路径也必须 Delete —— 旧代码 jsonToChars 漏了这一步，每条下行漏一棵树 */
    if (root != NULL)
    {
        cJSON_Delete(root);
    }
    if (rc != 0 && err != NULL)
    {
        *err = err_local;
    }
    return rc;
}

/* ══════════════════════════════════════════════════════════════
 *  持久化：写临时文件 → fsync → rename
 *
 *  直接落**收到的原始字节**，不做序列化器：加载时用同一个 parser 重放校验，
 *  于是没有"写出去的和读回来的不是同一套代码"的漂移面，
 *  文件本身也成了可审计的「云端原话」。
 * ══════════════════════════════════════════════════════════════ */

static int file_write_atomic(const char *data, int len)
{
    char tmp[PATH_MAX];
    int fd;
    int off = 0;

    if (data == NULL || len <= 0)
    {
        return -1;
    }
    /* 临时文件必须与目标**同目录** —— 跨文件系统的 rename 不是原子操作 */
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", GATEWAY_RULES_FILE) >= (int)sizeof(tmp))
    {
        return -1;
    }

    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
    {
        log_error("规则落盘失败：打不开 %s（%s）", tmp, strerror(errno));
        return -1;
    }
    while (off < len)
    {
        ssize_t w = write(fd, data + off, (size_t)(len - off));

        if (w <= 0)
        {
            log_error("规则落盘失败：写入 %s 出错（%s）", tmp, strerror(errno));
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (int)w;
    }
    /* fsync 不能省：rename 只保证"目录项原子"，不保证数据已落盘。
     * 断电后 rename 生效而内容为空，就是复位到一张全零的表。 */
    if (fsync(fd) != 0)
    {
        log_error("规则落盘失败：fsync %s 出错（%s）", tmp, strerror(errno));
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);

    if (rename(tmp, GATEWAY_RULES_FILE) != 0)
    {
        log_error("规则落盘失败：rename %s -> %s 出错（%s）",
                  tmp, GATEWAY_RULES_FILE, strerror(errno));
        unlink(tmp);
        return -1;
    }
    return 0;
}

/** 读文件。>0 = 读到的字节数；0 = 文件不存在；-1 = 打开/读失败或超过 RULES_MSG_MAX */
static int file_read(char *buf, int cap)
{
    int fd;
    int total = 0;

    fd = open(GATEWAY_RULES_FILE, O_RDONLY);
    if (fd < 0)
    {
        return (errno == ENOENT) ? 0 : -1;
    }
    for (;;)
    {
        ssize_t r = read(fd, buf + total, (size_t)(cap - total));

        if (r < 0)
        {
            close(fd);
            return -1;
        }
        if (r == 0)
        {
            break;
        }
        total += (int)r;
        if (total >= cap)
        {
            /* 文件比上限还大 —— 只可能是被人手改坏了，不猜，直接报错 */
            close(fd);
            return -1;
        }
    }
    close(fd);
    return total;
}

int app_rules_loadFile(void)
{
    char buf[RULES_MSG_MAX];
    FusionRuleTable t;
    int err = RULES_OK;
    int n;

    n = file_read(buf, (int)sizeof(buf));
    if (n == 0)
    {
        return 0; /* 没有文件是正常状态：用出厂表 */
    }
    if (n < 0)
    {
        log_error("持久化规则文件 %s 读不了（>%d 字节或 IO 错误）—— 回退出厂表 v%d，文件保留",
                  GATEWAY_RULES_FILE, RULES_MSG_MAX, app_fusion_ruleVersion());
        return -1;
    }
    if (app_rules_parse(buf, n, &t, &err) != 0)
    {
        /*
         * **不洗文件**：坏文件是现场证据，悄悄删掉等于毁尸灭迹。
         * 修好后云端重发一条同版本规则即可（那时文件被覆盖，自愈）。
         */
        log_error("持久化规则文件 %s 解析失败（%s）—— 回退出厂表 v%d，文件保留待人工检查",
                  GATEWAY_RULES_FILE, app_rules_errName(err), app_fusion_ruleVersion());
        return -1;
    }

    app_fusion_setRules(&t);
    log_info("已加载持久化规则 v%d（%s）", t.version, GATEWAY_RULES_FILE);
    return 1;
}

/* ══════════════════════════════════════════════════════════════
 *  邮箱：paho 线程写，判定线程读
 * ══════════════════════════════════════════════════════════════ */

#define RULES_SLOT_MSG      1 /* 正常规则载荷 */
#define RULES_SLOT_OVERSIZE 2 /* 超长 —— 也要产生一条回执，不能静默丢 */

typedef struct
{
    int      kind;
    int      len;
    char     buf[RULES_MSG_MAX];
    unsigned seq; /* 序号：判定线程据此判断"有没有新东西" */
} RulesSlot;

static RulesSlot g_slot;
static unsigned g_slot_taken = 0;
static pthread_mutex_t g_slot_mtx = PTHREAD_MUTEX_INITIALIZER;

int app_rules_onMqttMessage(const char *payload, int len)
{
    if (payload == NULL || len <= 0)
    {
        return -1;
    }

    /*
     * 锁内**只做一次 memcpy**（≤1KB）。解析、fsync、换表全部留给判定线程 ——
     * 这里是 paho 的接收线程，MQTT 收包的唯一通道，堵住它等于堵住整条下行。
     */
    pthread_mutex_lock(&g_slot_mtx);
    if (len > (int)sizeof(g_slot.buf))
    {
        g_slot.kind = RULES_SLOT_OVERSIZE;
        g_slot.len = len;
    }
    else
    {
        memcpy(g_slot.buf, payload, (size_t)len);
        g_slot.kind = RULES_SLOT_MSG;
        g_slot.len = len;
    }
    g_slot.seq++;
    pthread_mutex_unlock(&g_slot_mtx);
    return 0;
}

/**
 * 取走邮箱里的最新一条。
 *
 * 覆盖策略是 **latest wins**：配置语义天然如此 —— 一个 tick 内到达两条，
 * 只处理后到的那条（前一条还没生效就被取代了，也不该再回执）。
 */
static int slot_take(int *kind, char *buf, int cap, int *len)
{
    int got = 0;

    pthread_mutex_lock(&g_slot_mtx);
    if (g_slot.seq != g_slot_taken)
    {
        *kind = g_slot.kind;
        *len = g_slot.len;
        if (g_slot.kind == RULES_SLOT_MSG && g_slot.len <= cap)
        {
            memcpy(buf, g_slot.buf, (size_t)g_slot.len);
        }
        g_slot_taken = g_slot.seq;
        got = 1;
    }
    pthread_mutex_unlock(&g_slot_mtx);
    return got;
}

/* ══════════════════════════════════════════════════════════════
 *  回执：走现有上行（conn_type 6），有界重试
 * ══════════════════════════════════════════════════════════════ */

#define RULES_ACK_CONN_TYPE 6

/** 待发回执。只留最新一条：被新回执覆盖即弃（配置类回执，旧的已经没有意义） */
static struct
{
    char text[RULES_ACK_MAX];
    int  pending;
    int  tries;
    long next_ms;
} g_ack;

static void ack_post(const char *text, long now_ms)
{
    if (text == NULL || text[0] == '\0')
    {
        return;
    }
    snprintf(g_ack.text, sizeof(g_ack.text), "%s", text);
    g_ack.pending = 1;
    g_ack.tries = 0;
    g_ack.next_ms = now_ms; /* 下一个 tick 立刻试 */
}

/**
 * 推进回执重试。
 *
 * 为什么要重试：回执恰恰在最需要它的时刻最容易丢 —— 上行刚断的时候。
 * 只发一次的话，云端会陷入"不知道规则到底生效没有"，
 * 只能靠结论文本里的 `rule=N` 去猜（那是二次证据，不是回执）。
 */
static void ack_tick(long now_ms)
{
    static const unsigned char id[2] = {0x00, 0x00};

    if (!g_ack.pending || now_ms < g_ack.next_ms)
    {
        return;
    }
    if (app_device_sendUpFrame(RULES_ACK_CONN_TYPE, id, 2, g_ack.text,
                               (int)strlen(g_ack.text)) == 0)
    {
        log_info("规则回执已上行：%s", g_ack.text);
        g_ack.pending = 0;
        return;
    }

    g_ack.tries++;
    if (g_ack.tries >= RULES_ACK_MAX_TRY)
    {
        log_error("规则回执发送失败 %d 次，放弃：%s", g_ack.tries, g_ack.text);
        g_ack.pending = 0;
        return;
    }
    g_ack.next_ms = now_ms + RULES_ACK_RETRY_MS;
}

/* ══════════════════════════════════════════════════════════════
 *  处理一条规则：解析 → 校验 → 版本门 → 落盘 → 换表 → 回执
 * ══════════════════════════════════════════════════════════════ */

static void ack_ok(char *ack, int cap, const char *res, int ver)
{
    snprintf(ack, cap, "RULE|ok=1|res=%s|ver=%d", res, ver);
}

static void ack_reject(char *ack, int cap, int err, int cur)
{
    /* 带上 cur= 让拒绝自解释：云端一看就知道自己的版本落后了还是冲突了 */
    snprintf(ack, cap, "RULE|ok=0|res=rejected|err=%s|cur=%d",
             app_rules_errName(err), cur);
}

static int rules_equal(const FusionRuleTable *a, const FusionRuleTable *b)
{
    int t, p;

    if (a->version != b->version ||
        strcmp(a->person_class, b->person_class) != 0)
    {
        return 0;
    }
    for (t = 0; t < 3; t++)
    {
        for (p = 0; p < 3; p++)
        {
            if (a->cell[t][p].sev != b->cell[t][p].sev ||
                strcmp(a->cell[t][p].reason, b->cell[t][p].reason) != 0)
            {
                return 0;
            }
        }
    }
    return 1;
}

int app_rules_handle(const char *json, int len, char *ack, int ack_cap)
{
    FusionRuleTable t;
    int err = RULES_OK;
    int cur = app_fusion_ruleVersion();

    if (ack == NULL || ack_cap <= 0)
    {
        return -1;
    }
    ack[0] = '\0';

    if (len > RULES_MSG_MAX)
    {
        ack_reject(ack, ack_cap, RULES_ERR_TOO_LONG, cur);
        return -1;
    }
    if (app_rules_parse(json, len, &t, &err) != 0)
    {
        ack_reject(ack, ack_cap, err, cur);
        return -1;
    }

    /* ── 版本门 ──
     *   > 当前  正常
     *   == 当前 比内容：相同 = QoS1 的重复投递（幂等应答）；不同 = 冲突，拒绝
     *   < 当前  stale
     *
     * 为什么"== 但内容不同"必须拒而不是当重复吞掉：QoS1 保证的是"至少一次"，
     * 它能解释"同一份消息到两次"，**解释不了"同一个版本号两份不同内容"** ——
     * 后者要么是云端状态机有 bug、要么是有人重放/串号，静默回 ok 会把它永久埋掉。 */
    if (t.version < cur)
    {
        ack_reject(ack, ack_cap, RULES_ERR_STALE, cur);
        return -1;
    }
    if (t.version == cur)
    {
        FusionRuleTable now;

        app_fusion_getRules(&now);
        if (rules_equal(&t, &now))
        {
            ack_ok(ack, ack_cap, "dup", cur);
            return 0;
        }
        ack_reject(ack, ack_cap, RULES_ERR_VERSION_CONFLICT, cur);
        return -1;
    }

    /*
     * **先落盘，再换表** —— 回执里 ok=1 的含义因此是确定的：
     * 「已生效**且**已落盘」。落不下去就不换，宁可显式失败，
     * 也不要"云端以为生效、重启后回到出厂表"的静默分叉。
     */
    if (file_write_atomic(json, len) != 0)
    {
        ack_reject(ack, ack_cap, RULES_ERR_IO, cur);
        return -1;
    }

    app_fusion_setRules(&t);
    log_info("规则已生效：v%d -> v%d（person_class=%s，落盘 %s）",
             cur, t.version, t.person_class, GATEWAY_RULES_FILE);
    ack_ok(ack, ack_cap, "applied", t.version);
    return 0;
}

void app_rules_poll(long now_ms)
{
    int kind = 0;
    int len = 0;
    char buf[RULES_MSG_MAX];
    char ack[RULES_ACK_MAX];

    if (slot_take(&kind, buf, (int)sizeof(buf), &len))
    {
        if (kind == RULES_SLOT_OVERSIZE)
        {
            /* 超长也要回一条 —— 静默丢弃会让云端以为"发出去了但没反应" */
            ack_reject(ack, (int)sizeof(ack), RULES_ERR_TOO_LONG,
                       app_fusion_ruleVersion());
        }
        else
        {
            app_rules_handle(buf, len, ack, (int)sizeof(ack));
        }
        ack_post(ack, now_ms);
    }
    ack_tick(now_ms);
}

/* ══════════════════════════════════════════════════════════════
 *  启动
 * ══════════════════════════════════════════════════════════════ */

int app_rules_init(void)
{
    int loaded = app_rules_loadFile(); /* 失败也只是回退出厂表，不算致命 */

    /*
     * "这次开机用的是出厂表还是云端下发的表" —— 控制面最该有的一条日志。
     * 少了它，现场看到结论文本里的 `rule=1` 时会分不清
     * "从没下发过" 和 "下发过但没存住"（两者的排查方向完全相反）。
     */
    if (loaded == 0)
    {
        log_info("无持久化规则文件（%s），使用出厂表 v%d",
                 GATEWAY_RULES_FILE, app_fusion_ruleVersion());
    }
    return app_mqtt_registerTopicHandler(TOPIC_RULES, app_rules_onMqttMessage);
}
