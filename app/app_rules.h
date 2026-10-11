/**
 * @file app_rules.h
 * @brief 规则远程下发 —— **控制面**（阶段 4b）
 *
 * ══════════════════════════════════════════════════════════════
 *  它和"数据面下行"是两条路，区别不在 payload 而在**语义**
 * ══════════════════════════════════════════════════════════════
 *
 *   数据面（早就有）：云端发来的字节 → down_buffer → 写下游设备
 *                      Modbus 只读模式下被 app_modbus_preWrite 全拒。
 *   控制面（本文件）：云端发来的规则 → **网关自己消化**，一个字节都不出串口。
 *
 * 所以两者的"形状"根本不是一类东西：数据面那条是 `{conn_type,id,msg}`
 * 且 msg 是 hex（天生"带 id 和长度头、要原样转发"的形状）；规则没有 id、
 * 没有要转发的字节，塞不进那个格式。**能分开它们的只有 topic** ——
 * 这就是为什么下行回调必须拿到 topicName。
 *
 * ══════════════════════════════════════════════════════════════
 *  线程模型：paho 线程只搬字节，判定线程做所有决定 ⭐
 * ══════════════════════════════════════════════════════════════
 *
 *   paho 回调线程          判定线程（app_vision 的 200ms tick）
 *   ─────────────          ──────────────────────────────────
 *   onMqttMessage:           poll:
 *     锁内一次 memcpy          取出邮箱 → 解析 → 校验 → 版本门
 *     （锁外啥也不做）         → **落盘** → 换表 → 发回执
 *
 * 两条纪律，都是项目里已经踩过的坑：
 *
 *   ① **换表这件事只有判定线程做**。于是"原子替换"不需要锁、不需要指针交换、
 *      不需要 RCU —— **原子性来自"只有一个执行者"**，与"Modbus 模块零锁"
 *      （post_read/on_idle 都跑在读线程上）是同一条纪律。
 *      代价是规则生效延迟最多一个 tick（200ms），配置变更完全可接受。
 *
 *   ② **锁内只 memcpy**。paho 的接收线程是 MQTT 收包的唯一通道，
 *      在它上面做解析或 fsync 会把整条下行链路拖住。
 *
 * ══════════════════════════════════════════════════════════════
 *  先落盘，再换表 —— 回执里 ok=1 的严格含义
 * ══════════════════════════════════════════════════════════════
 *
 * `ok=1` 的含义是**「已生效且已落盘」**，不是"我收到了"。
 *
 * 时序论证（面试会问）：如果崩在"落盘成功"和"换表"之间，重启后文件会被加载生效，
 * 而云端没收到回执会重发 → 撞上「同版本同内容 → dup」→ 幂等收敛，无害。
 * 反过来（先换表后落盘）崩溃，就是「云端以为生效、设备实际没生效」的静默分叉 ——
 * 那是配置类功能的经典事故形态。
 *
 * ══════════════════════════════════════════════════════════════
 *  已知限制（不在这版解决，别假装它有）
 * ══════════════════════════════════════════════════════════════
 *
 * · **无鉴权**：能 publish 到规则主题的人就能改判定规则（可以把告警静音）。
 *   边界要说清楚：**控制面只能改"网关怎么理解数据"，碰不到下游的物理世界**
 *   （写设备是数据面的事，那个开关从来没打开过）。
 *   生产上这里要 TLS + 客户端证书，鉴权属于 broker 的职责。
 * · **版本号只增不减**：云端发旧版本会被 `stale` 永久拒绝（回执带 `cur=` 可自解释）。
 */
#ifndef __APP_RULES_H
#define __APP_RULES_H

#include "app_fusion.h"

/**
 * 规则持久化文件。
 *
 * 路径按项目惯例放 `/root`（持久数据在 SD 卡；`/var/log` 是 zram 不能放），
 * 且用 `#ifndef` 包住 —— 板端非 root 的验证版靠 `-include overrides.h`
 * 把整条链路的路径都指到 `~/stage4`（见 makefile 的 RULES_FILE 单一来源）。
 */
#ifndef GATEWAY_RULES_FILE
#define GATEWAY_RULES_FILE "/root/gateway-rules.json"
#endif

/** 单条规则消息上限。规则表序列化后约 600 字节，留一倍余量 */
#define RULES_MSG_MAX 1024

/** 回执文本上限（最长的一条：`RULE|ok=0|res=rejected|err=bad_person_class|cur=999999`） */
#define RULES_ACK_MAX 80

/** 回执发送失败后的重试：次数与间隔 */
#ifndef RULES_ACK_RETRY_MS
#define RULES_ACK_RETRY_MS 5000
#endif
#ifndef RULES_ACK_MAX_TRY
#define RULES_ACK_MAX_TRY 3
#endif

/**
 * 拒绝原因码 —— **机器可读**，云端据此分流（不是让人看日志猜）。
 *
 * 校验的粒度刻意做细：一个"规则被拒"如果能说出是哪一格、错在哪，
 * 排障就只是看一眼回执；说不出来就变成"你发的那个不work"。
 */
typedef enum
{
    RULES_OK = 0,
    RULES_ERR_TOO_LONG,         /* 消息超过 RULES_MSG_MAX */
    RULES_ERR_BAD_JSON,         /* 解析失败 / 顶层不是对象 */
    RULES_ERR_BAD_VERSION,      /* rule_version 缺失、非整数、< 1 */
    RULES_ERR_BAD_RULES_COUNT,  /* cells 不是数组，或条数 ≠ 9 */
    RULES_ERR_DUP_CELL,         /* 同一 (t,p) 出现了两次 */
    RULES_ERR_BAD_TEMP,         /* t 不在 {normal,high,unknown} */
    RULES_ERR_BAD_PRES,         /* p 不在 {absent,present,unknown} */
    RULES_ERR_BAD_SEV,          /* sev 不是 0..2 的整数 */
    RULES_ERR_BAD_REASON,       /* reason 空 / 超长 / 含 '|' 或控制字符 */
    RULES_ERR_BAD_PERSON_CLASS, /* person_class 空 / 超长 / 字符集非法 */
    RULES_ERR_STALE,            /* 版本号小于当前生效版本 */
    RULES_ERR_VERSION_CONFLICT, /* 版本号相同但内容不同 */
    RULES_ERR_IO,               /* 落盘失败（此时**不换表**） */
} RulesErr;

/** 错误码 → 文本（进回执） */
const char *app_rules_errName(int err);

/**
 * 解析 + 校验一条规则 JSON（**纯函数，不做任何 IO**）。
 *
 * 9 格必须齐全且不重复：缺一格在下发语义里必须能被明确拒绝 ——
 * 放过去的话那个格子是零值（sev=0、reason=""），会产出"没有原因码的结论"，
 * 而且**编译器和运行期都不会有任何抱怨**，正是这张表最初踩过的那个坑。
 *
 * @param json 非空，长度 len（**不需要 NUL 结尾**）
 * @param out  非空，成功时写入解析结果（含 version / person_class / 9 格）
 * @param err  非空，失败时写入 RulesErr
 * @return 0 成功；-1 失败（err 有效）
 */
int app_rules_parse(const char *json, int len, FusionRuleTable *out, int *err);

/**
 * **paho 回调线程**：把 payload 拷进邮箱就返回，不做任何别的事。
 *
 * payload **不是** NUL 结尾的 C 字符串（MQTT 载荷可以含任何字节），
 * 所以靠的是显式的 len —— 这也正是它和旧回调签名的主要区别。
 *
 * @return 0 已受理；-1 参数非法
 */
int app_rules_onMqttMessage(const char *payload, int len);

/**
 * **判定线程**：每个 tick 调一次。
 *
 * 排空邮箱（解析/校验/版本门/落盘/换表/发回执），再推进回执重试。
 * 全部工作都在这一个执行者上 —— 这是本模块最重要的性质。
 */
void app_rules_poll(long now_ms);

/**
 * 处理一条规则消息并生成回执文本（**同步**，给测试与 poll 共用）。
 *
 * 顺序固定为：解析 → 校验 → 版本门 → **落盘** → 换表。
 * 无论成败都会写出回执文本（调用方只管拿去发）。
 *
 * @return 0 = 规则已生效；-1 = 被拒（回执里的 err= 说明原因）
 */
int app_rules_handle(const char *json, int len, char *ack, int ack_cap);

/**
 * 启动：加载持久化规则（失败回退出厂表，**不洗文件**）+ 注册规则主题的处理器。
 *
 * 调用点必须在**判定线程被创建之前**（app_runner 里 device 之后、vision 之前）——
 * 此时消费者还不存在，所以这次换表同样没有并发。
 *
 * @return 0（加载失败也不算致命：退回出厂表，网关照常工作）
 */
int app_rules_init(void);

/** 启动时那次加载的独立入口（供测试直接调）：1 = 加载成功；0 = 没有文件；-1 = 文件有问题 */
int app_rules_loadFile(void);

#endif /* __APP_RULES_H */
