/**
 * @file app_fusion.c
 * @brief 融合判断的实现（规则表 + 上报策略 + 文本格式）
 *
 * 全部是纯逻辑：不碰 socket、不碰线程、不读时钟。
 * 这样它能在 PC 上脱机跑（Test/app_fusion_test.c），
 * 而"时序类"的坑（边沿/心跳/失败重试）全部可以用注入的时刻逐条断言。
 */
#include "app_fusion.h"
#include "log/log.h"

#include <stdio.h>
#include <string.h>

/* ══════════════════════════════════════════════════════════════
 *  规则表
 * ══════════════════════════════════════════════════════════════ */

/*
 * 3×3 表，查表即结论。写成表而不是 if-else 是有意的：
 * 4b 把它换成了**运行期可替换**的结构（FusionRuleTable），
 * decide() 只依赖表、不依赖具体规则 —— 换表那天确实没改别的代码。
 *
 * ⚠️ **用 C99 指定初始化器按下标写**，不靠"行的顺序和枚举一致"这种默契 ——
 *    第一版就是按"看得懂的顺序"排的（HIGH 在前、present 在前），
 *    而行/列的下标来自枚举（NORMAL=0、HIGH=1；ABSENT=0、PRESENT=1），
 *    于是"高温"被判成了"正常"，且**编译毫无怨言**。
 *    唯一发现它的是单测里的逐格断言 —— 这就是那张表存在的意义。
 */
#define FUSION_DEFAULT_TABLE                                        \
    {                                                               \
        .version = FUSION_RULE_VERSION,                             \
        .person_class = FUSION_PERSON_CLASS,                        \
        .cell = {                                                   \
            [FUS_TEMP_NORMAL] = {                                   \
                [FUS_PRES_ABSENT] = {FUS_SEV_NONE, "ok"},           \
                [FUS_PRES_PRESENT] = {FUS_SEV_NONE, "ok"},          \
                [FUS_PRES_UNKNOWN] = {FUS_SEV_NONE, "vis_lost"},    \
            },                                                      \
            [FUS_TEMP_HIGH] = {                                     \
                [FUS_PRES_ABSENT] = {FUS_SEV_ALARM, "heat_no_person"}, \
                [FUS_PRES_PRESENT] = {FUS_SEV_NOTICE, "heat_worker"},  \
                [FUS_PRES_UNKNOWN] = {FUS_SEV_ALARM, "heat_vislost"},  \
            },                                                      \
            [FUS_TEMP_UNKNOWN] = {                                  \
                [FUS_PRES_ABSENT] = {FUS_SEV_NONE, "nodata"},       \
                [FUS_PRES_PRESENT] = {FUS_SEV_NONE, "nodata"},      \
                [FUS_PRES_UNKNOWN] = {FUS_SEV_NONE, "nodata"},      \
            },                                                      \
        },                                                          \
    }

/**
 * 当前生效的表 —— **非 const**，因为它就是那个被换掉的东西。
 *
 * 生命周期约定（见 app_fusion.h 的声明注释）：只有判定线程写它，
 * 启动时那次加载跑在判定线程创建之前，所以没有并发读者。
 */
static FusionRuleTable g_table = FUSION_DEFAULT_TABLE;

FusionDecision app_fusion_decide(FusionTemp t, FusionPresence p)
{
    /* reason 现在是内嵌数组，字面量要用复合字面量搬进来 */
    const FusionDecision bad = {FUS_SEV_NONE, "invalid"};

    if ((int)t < 0 || (int)t > 2 || (int)p < 0 || (int)p > 2)
    {
        return bad;
    }
    return g_table.cell[(int)t][(int)p];
}

void app_fusion_getRules(FusionRuleTable *out)
{
    if (out == NULL)
    {
        return;
    }
    *out = g_table;
}

void app_fusion_setRules(const FusionRuleTable *in)
{
    if (in == NULL)
    {
        return;
    }
    g_table = *in;
}

int app_fusion_ruleVersion(void)
{
    return g_table.version;
}

void app_fusion_resetRules(void)
{
    const FusionRuleTable def = FUSION_DEFAULT_TABLE;

    g_table = def;
}

/* ══════════════════════════════════════════════════════════════
 *  判定输入
 * ══════════════════════════════════════════════════════════════ */

/** 在快照里按标签找字段；找到返回 1 */
static int find_field(const ModbusPollSnap *polls, int poll_count,
                      const char *label, ModbusFieldSnap *out)
{
    if (label == NULL)
    {
        return 0;
    }
    for (int i = 0; i < poll_count; i++)
    {
        if (polls[i].n <= 0)
        {
            continue;
        }
        for (int f = 0; f < polls[i].n; f++)
        {
            if (polls[i].fields[f].label != NULL &&
                strcmp(polls[i].fields[f].label, label) == 0)
            {
                *out = polls[i].fields[f];
                return i; /* 返回记录下标：调用方还要用它看 updated_ms / online */
            }
        }
    }
    return -1;
}

/** 快照是否还新鲜（在线 且 没超过 MODBUS_STALE_MS） */
static int snapshot_fresh(const ModbusPollSnap *p, long now_ms)
{
    return (p->online && p->updated_ms > 0 &&
            now_ms - p->updated_ms <= MODBUS_STALE_MS)
               ? 1
               : 0;
}

int app_fusion_buildInput(const ModbusPollSnap *polls, int poll_count,
                          const char *temp_label, const char *hum_label,
                          const FusionVisionIn *vis, long now_ms,
                          FusionInput *out)
{
    if (polls == NULL || vis == NULL || out == NULL || poll_count < 0)
    {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->pres_score_pct = -1;

    /* ── 温度 ── */
    {
        ModbusFieldSnap f;
        int idx = find_field(polls, poll_count, temp_label, &f);
        if (idx >= 0 && snapshot_fresh(&polls[idx], now_ms))
        {
            out->temp_valid = 1;
            out->temp_val = f.value;
            out->temp_hi = f.hi;
            /* 越限判定用快照里的 over（与 check_alarms 同源，不会漂移） */
            out->temp = f.over ? FUS_TEMP_HIGH : FUS_TEMP_NORMAL;
        }
        else
        {
            out->temp_valid = 0;
            out->temp = FUS_TEMP_UNKNOWN;
        }

        if (hum_label != NULL)
        {
            int hi = find_field(polls, poll_count, hum_label, &f);
            if (hi >= 0 && snapshot_fresh(&polls[hi], now_ms))
            {
                out->hum_valid = 1;
                out->hum_val = f.value;
            }
        }
    }

    /* ── 视觉 ── */
    out->vis_state = vis->vis_state;
    out->model = (vis->model[0] != '\0') ? vis->model : NULL;

    if (vis->vis_state != FUS_VIS_OK)
    {
        out->pres = FUS_PRES_UNKNOWN;
    }
    else
    {
        /* 只看**人员类别**：画面里有个花瓶不等于有人 */
        int best = -1;
        for (int i = 0; i < vis->n && i < FUSION_MAX_CLS; i++)
        {
            if (vis->cls[i].name[0] != '\0' &&
                strcmp(vis->cls[i].name, g_table.person_class) == 0)
            {
                best = vis->cls[i].score_pct;
                out->pres_cls = vis->cls[i].name;
                break;
            }
        }
        if (best >= 0)
        {
            out->pres = FUS_PRES_PRESENT;
            out->pres_score_pct = best;
        }
        else
        {
            out->pres = FUS_PRES_ABSENT;
        }
    }
    return 0;
}

/* ══════════════════════════════════════════════════════════════
 *  文本格式
 * ══════════════════════════════════════════════════════════════ */

int app_fusion_clsText(const FusionVisionIn *vis, char *out, int cap)
{
    int off = 0;

    if (out == NULL || cap <= 0 || vis == NULL)
    {
        return 0;
    }
    out[0] = '\0';
    for (int i = 0; i < vis->n && i < FUSION_MAX_CLS; i++)
    {
        int w = snprintf(out + off, (size_t)(cap - off), "%s%s:%d.%02d",
                         (off == 0) ? "" : ",",
                         vis->cls[i].name,
                         vis->cls[i].score_pct / 100,
                         vis->cls[i].score_pct % 100);
        if (w < 0 || off + w >= cap)
        {
            break;
        }
        off += w;
    }
    return off;
}

/** 视觉状态的文本名（进 vis= 字段） */
static const char *vis_state_name(FusionVisState s)
{
    switch (s)
    {
    case FUS_VIS_OK:
        return "ok";
    case FUS_VIS_NOCAM:
        return "nocam";
    case FUS_VIS_LOST:
    default:
        return "lost";
    }
}

/* ══════════════════════════════════════════════════════════════
 *  上报策略
 * ══════════════════════════════════════════════════════════════ */

/**
 * @brief 该不该发这一条。
 *
 * 四种情况：首条必发 / 键变了必发（边沿）/ 到心跳点 / 其余不发。
 * 失败静默期内不发（FUSION_RETRY_MS）。
 */
static int policy_should_send(const FusionUpPolicy *pol, const char *key,
                              long now_ms, long hb_ms)
{
    if (!pol->inited)
    {
        return 1;
    }
    if (pol->retry_at_ms != 0 && now_ms < pol->retry_at_ms)
    {
        return 0;
    }
    if (strcmp(key, pol->last_key) != 0)
    {
        return 1;
    }
    if (now_ms - pol->last_pub_ms >= hb_ms)
    {
        return 1;
    }
    return 0;
}

void app_fusion_commit(FusionUpPolicy *pol, long now_ms)
{
    if (pol == NULL)
    {
        return;
    }
    snprintf(pol->last_key, sizeof(pol->last_key), "%s", pol->pending_key);
    pol->inited = 1;
    pol->seq++;
    pol->last_pub_ms = now_ms;
    pol->retry_at_ms = 0;
}

void app_fusion_fail(FusionUpPolicy *pol, long now_ms)
{
    if (pol == NULL)
    {
        return;
    }
    /*
     * 不提交 last_key：这条边沿还没出去，下次必须重试。
     * 但要把重试时刻推后，否则上行坏掉时每 200ms tick 都会重锤一次。
     */
    pol->retry_at_ms = now_ms + FUSION_RETRY_MS;

    /*
     * ⚠️ inited 也必须在**这里**置上，不能只在 commit 里置。
     *
     * inited 的含义是"这个策略已经开始用了"，不是"已经成功发出去过"。
     * 只在 commit 置的话，**第一条就发不出去**的场景（上行一开始就是坏的，
     * 或者线程池没起来）会让 `!inited` 永远成立 → 每个 tick 都当"首条必发"
     * 重试一次 → 板端实测 28 行/秒的日志洪水，还会把上行缓冲区塞满，
     * **连 Modbus 的数据帧都发不出去**（那是主链路）。
     * 这个 bug 单测漏掉的原因就是：单测里第一次失败前总已经成功发过几次。
     */
    pol->inited = 1;
}

void app_fusion_reset(FusionUpPolicy *pol)
{
    if (pol != NULL)
    {
        memset(pol, 0, sizeof(*pol));
    }
}

int app_fusion_step(FusionUpPolicy *pol, const FusionInput *in, long now_ms,
                    char *out, int cap)
{
    FusionDecision d;
    char key[FUSION_KEY_MAX];
    char tbuf[16];
    char hbuf[16];
    const char *vis;
    const char *hash;
    int is_hb;
    int n;

    if (pol == NULL || in == NULL || out == NULL || cap <= 0)
    {
        return -1;
    }

    d = app_fusion_decide(in->temp, in->pres);
    vis = vis_state_name(in->vis_state);

    /*
     * ⚠️ 去重键**只有离散量**：severity / reason / 视觉状态 / 模型哈希。
     * 温度、湿度、置信度这些连续量一律不进键 —— 进了就会出现
     * "温度每跳 0.1 = 一次边沿"，边沿触发退化成定频上报（方案 §六 反对的正是这个）。
     */
    snprintf(key, sizeof(key), "%d|%s|%s|%s", (int)d.sev, d.reason, vis,
             (in->model != NULL) ? in->model : "-");

    if (!policy_should_send(pol, key, now_ms, FUSION_HB_MS))
    {
        return 0;
    }

    if (in->temp_valid)
    {
        snprintf(tbuf, sizeof(tbuf), "%.1f", (double)in->temp_val);
    }
    else
    {
        snprintf(tbuf, sizeof(tbuf), "n/a"); /* 不冒充正常值 */
    }
    if (in->hum_valid)
    {
        snprintf(hbuf, sizeof(hbuf), "%.1f", (double)in->hum_val);
    }
    else
    {
        snprintf(hbuf, sizeof(hbuf), "n/a");
    }

    /*
     * 是心跳还是边沿：键与"上次成功发出去的键"相同 = 这条是心跳定时器触发的
     * （也可能是失败后的重试，那时键不同，所以不会误标）。
     * 云端据此区分"状态更新"和"我还活着"。
     */
    is_hb = (pol->inited && strcmp(key, pol->last_key) == 0) ? 1 : 0;

    /* m= 只放 8 位哈希（模型全名在 conn_type 4 的心跳里给），为了卡住 123 字节 */
    hash = (in->model != NULL) ? strchr(in->model, '@') : NULL;
    hash = (hash != NULL) ? hash + 1 : "-";

    n = snprintf(out, (size_t)cap,
                 "FUS|sev=%d|reason=%s|T=%s|H=%s|vis=%s|hb=%d|rule=%d|m=%s|seq=%u",
                 (int)d.sev, d.reason, tbuf, hbuf, vis, is_hb,
                 g_table.version, hash, pol->seq + 1);
    if (n <= 0 || n >= cap)
    {
        log_error("融合结论文本过长（需 %d 字节，上限 %d）", n, cap);
        return -1;
    }

    snprintf(pol->pending_key, sizeof(pol->pending_key), "%s", key);
    return 1;
}

int app_fusion_visionUp_step(FusionUpPolicy *pol, const FusionVisionIn *vis,
                             long now_ms, char *out, int cap)
{
    char cls[FUSION_TEXT_MAX];
    char key[64];
    const char *m;
    int is_hb;
    int n;

    if (pol == NULL || vis == NULL || out == NULL || cap <= 0)
    {
        return -1;
    }

    app_fusion_clsText(vis, cls, (int)sizeof(cls));
    m = (vis->model[0] != '\0') ? vis->model : "-";

    /*
     * 键 = **类别名集合**（不含置信度）+ 失效类别。
     *
     * ⚠️ 这里必须单独拼一份"只有名字"的键，不能拿 cls 文本凑 ——
     *    cls 里带分数（"person:0.92"），分数一抖键就变了，
     *    于是"置信度从 0.92 掉到 0.88"变成一次假边沿。
     *    和视觉进程那边 det_signature() 只认类别集合是同一个道理。
     */
    if (vis->vis_state == FUS_VIS_LOST)
    {
        snprintf(key, sizeof(key), "vislost");
    }
    else if (vis->vis_state == FUS_VIS_NOCAM)
    {
        snprintf(key, sizeof(key), "nocam");
    }
    else if (vis->n <= 0)
    {
        snprintf(key, sizeof(key), "clear");
    }
    else
    {
        int off = 0;
        key[0] = '\0';
        for (int i = 0; i < vis->n && i < FUSION_MAX_CLS; i++)
        {
            int w = snprintf(key + off, sizeof(key) - (size_t)off, "%s%s",
                             (off == 0) ? "" : ",", vis->cls[i].name);
            if (w < 0 || off + w >= (int)sizeof(key))
            {
                break;
            }
            off += w;
        }
    }

    if (!policy_should_send(pol, key, now_ms, FUSION_HB_MS))
    {
        return 0;
    }

    if (vis->vis_state == FUS_VIS_LOST)
    {
        /* 链路断了：**不是 clear**。clear 的含义是"看过了，没人" */
        n = snprintf(out, (size_t)cap, "vislost m=%s", m);
    }
    else if (vis->vis_state == FUS_VIS_NOCAM)
    {
        n = snprintf(out, (size_t)cap, "nocam m=%s", m);
    }
    else if (cls[0] == '\0')
    {
        n = snprintf(out, (size_t)cap, "clear m=%s", m);
    }
    else
    {
        n = snprintf(out, (size_t)cap, "%s m=%s", cls, m);
    }

    /* 心跳加一个标记：云端据此区分"状态更新"和"我还活着" */
    is_hb = (pol->inited && strcmp(key, pol->last_key) == 0) ? 1 : 0;
    if (is_hb && n > 0 && n < cap - 7)
    {
        int w = snprintf(out + n, (size_t)(cap - n), " hb=1");
        if (w > 0)
        {
            n += w;
        }
    }

    if (n <= 0 || n >= cap)
    {
        log_error("视觉结论文本过长（需 %d 字节，上限 %d）", n, cap);
        return -1;
    }

    snprintf(pol->pending_key, sizeof(pol->pending_key), "%s", key);
    return 1;
}
