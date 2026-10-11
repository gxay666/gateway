/**
 * @file app_fusion.h
 * @brief 融合判断：把视觉结论和 Modbus 采集值**在本地关联**成一条结论。
 *
 * 为什么融合放 app 进程（而不是方案 §六 目录树里写的 ai/ai_fusion）：
 *   · Modbus 数据的唯一所有者是 app（串口、总线锁都在它那儿）
 *   · 上行只需要**一条** MQTT 连接；放 ai/ 的话要三跳
 *     （值下行 → ai 融合 → 再回传或自己连第二个 broker）
 *   · `ai/` 保持"只产视觉结论"这一件事
 *
 * 本文件是**零依赖纯逻辑**：规则表、上报策略、文本格式。
 * 不碰 socket、不碰 pthread、不读时钟（now 由调用方注入）——
 * 所以它能脱机单测（Test/app_fusion_test.c）。socket 和线程在 app_vision.c。
 *
 * ══════════════════════════════════════════════════════════════
 *  两条纪律（都是项目里已经踩过的坑，别重新踩）
 * ══════════════════════════════════════════════════════════════
 *
 * ① **去重键里不能有连续量**。
 *    如果键里带 `T=72.5`，温度每跳 0.1 就"结论变了"→ 每秒一条边沿 →
 *    边沿触发直接退化成定频上报（正是方案 §六 要避免的）。键只能是
 *    `sev|reason|vis|model`；温度、置信度只是**文本里的装饰**。
 *
 * ② **发成功才提交上报状态**。
 *    和 app_modbus.c 的 check_alarms 同一个教训：上行失败时不提交，
 *    5 秒后重试；提交了的话这个边沿就**永久消失**了。
 */
#ifndef __APP_FUSION_H
#define __APP_FUSION_H

#include "app_modbus.h" /* ModbusPollSnap / MODBUS_STALE_MS */

/** 规则表版本：写进上行文本，云端据此知道"这条结论是第几版规则产出的" */
#define FUSION_RULE_VERSION 1

/** 上行文本上限：与 MODBUS_MSG_MAX 对齐（帧 ≤128 字节） */
#define FUSION_TEXT_MAX MODBUS_MSG_MAX

/**
 * 判定成"有人"的类别名的**默认值**（表里的初值）。
 *
 * 4b 之后它只是"出厂默认"：真正生效的是 `FusionRuleTable.person_class`，
 * 云端下发的规则里可以改（阶段 4b）。
 */
#ifndef FUSION_PERSON_CLASS
#define FUSION_PERSON_CLASS "person"
#endif

/** 低频心跳：状态没变也每隔这么久报一条（方案 §六） */
#ifndef FUSION_HB_MS
#define FUSION_HB_MS 60000
#endif
/** 上报失败后隔多久再试（防止上行坏掉时每 200ms 重锤一次） */
#ifndef FUSION_RETRY_MS
#define FUSION_RETRY_MS 5000
#endif

/* ══════════════════════════════════════════════════════════════
 *  视觉输入（app_vision 维护；这里的字段是"内容"，不带链路细节）
 * ══════════════════════════════════════════════════════════════ */

#define FUSION_MAX_CLS  8
#define FUSION_NAME_MAX 16
#define FUSION_MODEL_MAX 48

/**
 * 视觉的可用性 —— **三值，不是布尔**。
 *
 * "画面里没人"和"我们看不见"是两回事：
 *   · OK   = 看过了，有没有人都是可信的
 *   · NOCAM = ai 明确报告取流不可用（摄像头不在/失联）
 *   · LOST  = 链路层失效（30 秒没消息 / 从没连上）
 * 融合判断必须区分它们：**摄像头坏了 + 高温 ≠ 无人 + 高温**。
 */
typedef enum
{
    FUS_VIS_OK = 0,
    FUS_VIS_LOST = 1,  /* 链路/进程层面看不到结论 */
    FUS_VIS_NOCAM = 2, /* ai 活着但取不到画面 */
} FusionVisState;

typedef struct
{
    char name[FUSION_NAME_MAX];
    int  score_pct; /* 置信度 ×100，整数（文本里再转成 0.92） */
} FusionCls;

typedef struct
{
    FusionVisState vis_state;
    int            n; /* 检出类别数；0 = 画面清空（仅当 vis_state == OK 才有意义） */
    FusionCls      cls[FUSION_MAX_CLS];
    char           model[FUSION_MODEL_MAX]; /* "名字@8位哈希"；空串 = 未知 */
} FusionVisionIn;

/* ══════════════════════════════════════════════════════════════
 *  规则
 * ══════════════════════════════════════════════════════════════ */

typedef enum
{
    FUS_TEMP_NORMAL = 0,
    FUS_TEMP_HIGH = 1,
    FUS_TEMP_UNKNOWN = 2, /* 485 没数据 / 快照过期 */
} FusionTemp;

typedef enum
{
    FUS_PRES_ABSENT = 0,
    FUS_PRES_PRESENT = 1,
    FUS_PRES_UNKNOWN = 2, /* 视觉不可用 —— 注意它**不等于"没人"** */
} FusionPresence;

typedef enum
{
    FUS_SEV_NONE = 0,
    FUS_SEV_NOTICE = 1, /* 提示级 */
    FUS_SEV_ALARM = 2,  /* 严重告警 */
} FusionSeverity;

/**
 * reason 的原因码上限（含结束符）—— **24，可用 23 个字符**。
 *
 * 为什么是这个数：reason 会进两处有长度约束的地方 ——
 *   ① 上行文本 `FUS|sev=..|reason=%s|...`，整条 ≤ FUSION_TEXT_MAX(123)
 *   ② 去重键 `sev|reason|vis|模型全名`
 * 定长数组（而不是 `const char *`）是 4b 的前提：**表要能被整体拷贝着替换**，
 * 指针成员会让"拷贝即交换"变成一场生命周期管理。
 */
#define FUSION_REASON_MAX 24

typedef struct
{
    FusionSeverity sev;
    char           reason[FUSION_REASON_MAX]; /* 机器可读的原因码，进上行文本 */
} FusionDecision;

/**
 * 一张完整的规则表 = 版本号 + person 类名 + 3×3 的格子。
 *
 * ⚠️ **它是值类型**：整体赋值就是"换表"，拷贝出来就是快照。
 *    也正因为如此，它必须自包含 —— 成员里不能有指针。
 *
 *   温度 \ 人     present                absent                  unknown(可见性失效)
 *   high          sev1 heat_worker        sev2 heat_no_person     sev2 heat_vislost
 *   normal        sev0 ok                sev0 ok                 sev0 vis_lost
 *   unknown       sev0 nodata            sev0 nodata             sev0 nodata
 *
 * 两条刻意的取舍（面试会问）：
 *   · **高温 + 视觉失效 = 严重告警**（不是"无人"）：看不见就不能断言没人，
 *     这是 fail-safe。
 *   · **温度 unknown 却只给 sev0**：缺数据是**可用性**问题，不是安全性问题 ——
 *     和上面那条不同级。而且板子上没有真从站时 Modbus 常年离线，
 *     若判 sev2，验收和演示会被假告警淹没。
 */
typedef struct
{
    int            version;                    /* ≥1，写进上行文本的 `rule=` */
    char           person_class[FUSION_NAME_MAX]; /* 判成"有人"的类别名 */
    FusionDecision cell[3][3];                 /* [FusionTemp][FusionPresence] */
} FusionRuleTable;

FusionDecision app_fusion_decide(FusionTemp t, FusionPresence p);

/**
 * 换表 / 读表 —— 阶段 4b 的控制面入口。
 *
 * ⚠️ **这两个函数不是线程安全的，而且是刻意如此**：规则的唯一执行者是
 *    判定线程（app_vision 的 200ms tick），下发走的邮箱也是它排空的。
 *    所谓"原子替换"不需要锁、也不需要指针交换 ——
 *    **原子性来自"只有一个执行者"**，和项目里"Modbus 模块零锁"是同一条纪律。
 *
 *    启动时那次加载是唯一的例外：它跑在 `app_vision_start()` 里、
 *    判定线程被创建**之前**，此时消费者还不存在，所以同样没有并发。
 */
void app_fusion_getRules(FusionRuleTable *out);
void app_fusion_setRules(const FusionRuleTable *in);

/** 当前生效的规则版本（进上行文本的 `rule=` 字段） */
int app_fusion_ruleVersion(void);

/** 把表还原成编译期默认表（版本回到 FUSION_RULE_VERSION）—— 测试用 */
void app_fusion_resetRules(void);

/* ══════════════════════════════════════════════════════════════
 *  判定输入
 * ══════════════════════════════════════════════════════════════ */

typedef struct
{
    FusionTemp     temp;
    int            temp_valid;
    float          temp_val, temp_hi; /* temp_valid=0 时无意义 */
    float          hum_val;
    int            hum_valid;         /* 湿度只进文本，不参与规则 */
    FusionPresence pres;
    int            pres_score_pct;    /* -1 = 未知 */
    const char    *pres_cls;          /* 主目标类别名；未检出人时为 NULL */
    FusionVisState vis_state;
    const char    *model;             /* 名字@哈希；可 NULL / "" */
} FusionInput;

/**
 * 从 Modbus 快照 + 视觉输入粘合成判定输入（纯函数）。
 *
 * 温度的有效性在这儿判：**在线 且 快照没超过 MODBUS_STALE_MS**。
 * 快照带的是"最后一次成功解码"的值，从站离线时它是**旧值**，
 * 拿旧值参与判断比"数据缺失"更危险（会报出一个看起来正常的结论）。
 *
 * @param polls      快照数组
 * @param poll_count 条数
 * @param temp_label 温度字段标签（如 "T"）；NULL = 不判温度
 * @param hum_label  湿度字段标签（如 "H"）；NULL = 不带湿度
 * @param now_ms     单调毫秒
 * @return 0 成功；-1 参数非法
 */
int app_fusion_buildInput(const ModbusPollSnap *polls, int poll_count,
                          const char *temp_label, const char *hum_label,
                          const FusionVisionIn *vis, long now_ms,
                          FusionInput *out);

/* ══════════════════════════════════════════════════════════════
 *  上报策略（融合结论 conn_type 5 与视觉结论 conn_type 4 共用）
 * ══════════════════════════════════════════════════════════════ */

/**
 * 去重键缓冲上限。
 *
 * 键 = `sev|reason|vis|模型全名`，最坏 1+1+23+1+5+1+47 = **79 字节**。
 * 4b 之前是 64 —— 那是个靠"模型名恰好短"侥幸没出事的截断
 * （截断会让两个不同的键判等，边沿触发就漏报了）。reason 放宽到 23 字符后
 * 必然踩到，所以跟着表一起升到 96。
 */
#define FUSION_KEY_MAX 96

typedef struct
{
    int      inited;
    char     last_key[FUSION_KEY_MAX];    /* 上一次**发送成功**的去重键 */
    char     pending_key[FUSION_KEY_MAX]; /* 本次要发的键（发送成功后由 commit 提交） */
    unsigned seq;             /* 已成功发送的条数，进文本便于云端查漏 */
    long     last_pub_ms;
    long     retry_at_ms;     /* 发送失败后的静默期 */
} FusionUpPolicy;

/**
 * 融合结论：需要上报时把文本写进 out（**不含结束符**），返回 1。
 *
 * @return 1 = 需要上报（文本已就绪）；0 = 不需要；-1 = 参数非法
 */
int app_fusion_step(FusionUpPolicy *pol, const FusionInput *in, long now_ms,
                    char *out, int cap);

/**
 * 视觉结论（conn_type 4）：类别集合变了立即报；否则 60 秒一条心跳。
 * @return 同上
 */
int app_fusion_visionUp_step(FusionUpPolicy *pol, const FusionVisionIn *vis,
                             long now_ms, char *out, int cap);

/**
 * @brief 上行**发送成功**后提交（顺序不能反 —— 见文件头纪律②）。
 */
void app_fusion_commit(FusionUpPolicy *pol, long now_ms);

/** @brief 上行发送失败：不提交，FUSION_RETRY_MS 后重试同一条结论。 */
void app_fusion_fail(FusionUpPolicy *pol, long now_ms);

/**
 * @brief 把策略恢复到"从未上报过"的状态 —— 下一次 step 必然返回 1（首条必发）。
 *
 * 用途：**MQTT 重连成功后补发**。断线期间状态变更是被丢弃的
 * （app_mqtt_send 在未连接时丢弃是"最新状态优先"的正确行为），
 * 但**结论类数据在重连后必须补一份**，否则云端不知道设备当前处于什么状态 ——
 * 逐秒的 Modbus 数据可以不补，结论不补就是一段盲区。
 */
void app_fusion_reset(FusionUpPolicy *pol);

/* ── 纯函数：供上层拼文本，也供单测 ── */

/** 把类别集合拼成 "person:0.92,dog:0.31"（不含 model），返回写入长度 */
int app_fusion_clsText(const FusionVisionIn *vis, char *out, int cap);

#endif /* __APP_FUSION_H */
