/**
 * @file model_store.h
 * @brief 模型槽的存储与生命周期 —— **阶段 5（模型 OTA）的地基**。
 *
 * 三个进程都要 include 它：`app`（收命令、回执）、`update`（下载）、`gateway-ai`（验证、提交）。
 *
 * ══════════════════════════════════════════════════════════════
 *  目录布局
 * ══════════════════════════════════════════════════════════════
 *
 *   <MODEL_STORE_DIR>/            默认 /root/models
 *     active                      文本：当前生效模型的 stem
 *     previous                    文本：上一次成功切换前的 stem（回滚源）
 *     proven                      "1" = active 已经跑满过缓刑期（见下）
 *     <stem>.rknn                 模型本体
 *     <stem>.labels.txt           配套标签，**与模型同时就位**
 *     <stem>.meta.json            它的元数据
 *     candidate                   文本：update 下完并校验通过的候选 stem
 *     <stem>.rknn.part            下载中间态（只在下 OTA 时存在）
 *     pending.json / rollback.json / dl_result.json / apply_result.json
 *     update.lock / ai.lock       flock
 *
 * ══════════════════════════════════════════════════════════════
 *  ⭐ 为什么是"指针 + 固定内容文件"，而不是 live/prev/staged 三份 rename
 * ══════════════════════════════════════════════════════════════
 *
 * 最初的设计是 `live.rknn` / `prev.rknn` / `staged.rknn`，提交靠两次 rename
 * （模型一次、元数据一次）。它有个不显眼但致命的洞：**两次 rename 之间崩溃，
 * 会留下"新模型配旧名字/旧版本"**，于是还得再写一套启动自愈去补。
 *
 * 现在：**提交 = 一次原子的 `active` 写入**（20 字节），它指向的文件
 * **已经存在、已经校验过 sha256、已经成功 `rknn_init` 过一次**。
 * 没有中间态，也不需要自愈。回滚 = 把 `previous` 写回 `active`，
 * 同样是那一次原子写；旧模型文件从不搬家。
 *
 * 另一条纪律（和 4b 一脉相承）：**谁拥有资源，谁才是唯一的提交者**。
 * 4b 里规则表的唯一提交者是判定线程；这里模型槽的唯一提交者是 `gateway-ai` ——
 * 因为只有它链了 librknnrt、只有它能真正验证一个模型。
 * `update` 只把候选文件准备好，**永远不写 `active`**。
 *
 * ══════════════════════════════════════════════════════════════
 *  "不会变砖"的四条腿（面试口径）
 * ══════════════════════════════════════════════════════════════
 *
 *   ① **验证在提交之前**，且在唯一有能力验证的进程里。
 *   ② **提交是一次原子写**，指向的文件已验证。`active` 任何时刻都指向能加载的模型。
 *   ③ **旧模型从不搬家**，回滚就是把指针写回去。
 *   ④ **能加载 ≠ 能用**：量化畸形的模型可能 `rknn_init` 通过、`rknn_run` 时把
 *      进程搞死 —— 守护进程对 gateway-ai 是 `reboot_on_failure=0`，于是每 2 秒
 *      拉起一次、又加载同一个坏模型，**视觉永久死亡，现场只有一行节流日志**。
 *      所以有 `proven` 缓刑：切换后置 0，跑满缓刑期才置 1；
 *      启动时若 `active` 未转正（`proven == "0"`）且 `previous` 存在 → 自动回滚。
 *      这半截由 `model_store_healUnproven()` 做，**在 AI 进程启动时、加载模型之前调用**。
 */
#ifndef __MODEL_STORE_H
#define __MODEL_STORE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 模型目录。用 `#ifndef` 包住，板端非 root 验收靠 `-include overrides.h` 覆盖，
 * 与 `GATEWAY_VISION_SOCK` / `GATEWAY_RULES_FILE` 是同一套惯例。
 *
 * ⚠️ **绝对不能是这个目录之外的 `/root/gateway.update` 或与它同前缀**：
 * `Init/S99gateway` 是无条件的 —— 只要 `.update` 存在就 `mv` 成 `/usr/bin/gateway`，
 * 模型文件落到那条路径上，下次开机它就被装成网关二进制了（方案 §七 的坑 ①）。
 */
#ifndef MODEL_STORE_DIR
#define MODEL_STORE_DIR "/root/models"
#endif

/** 首次部署时如果没有 active 文件，用哪个 stem（= 板子上原有的那个模型名） */
#ifndef MODEL_DEFAULT_STEM
#define MODEL_DEFAULT_STEM "yolov5s-640-640_rk3566"
#endif

/**
 * 升级前那套布局里标签文件叫什么。
 *
 * ⚠️ 它的名字里**没有 stem**（`ai_main.cpp` 的 `AI_LABELS_DEFAULT` 是个固定路径），
 * 所以迁移时要把它复制成 `<stem>.labels.txt` —— **复制而不是改名**：
 * 改名会让"回滚到旧二进制"时找不到标签，而它只有 1 KB，不值得为省这点空间冒这个险。
 */
#ifndef MODEL_LEGACY_LABELS
#define MODEL_LEGACY_LABELS "coco_80_labels_list.txt"
#endif

/** 缓刑期：切换后跑满这么久没崩，才算"这个模型是好的" */
#ifndef MODEL_PROBATION_MS
#define MODEL_PROBATION_MS 60000L
#endif

#define MODEL_NAME_MAX   40   /* 含 '\0'；FUSION_MODEL_MAX(48) 要给 "@8位哈希" 留位 */
#define MODEL_STEM_MAX   64
#define MODEL_SHA_HEX    65   /* 64 hex + '\0' */
#define MODEL_LABELS_MAX 200  /* 类别数上限 */
#define MODEL_LABEL_LEN  32   /* 单个类别名上限（含 '\0'） */
#define MODEL_URL_MAX    256
#define MODEL_CMD_ID_MAX 24
#define MODEL_MAX_BYTES  (32LL * 1024LL * 1024LL) /* 单模型上限 32 MB（实测模型 7.6 MB） */

/**
 * 允许下载模型的 host 白名单（逗号分隔；空串 = 不限制）。
 *
 * ⚠️ MQTT 下行**没有鉴权**（沿用 4b 的已知限制）：能发布到该主题的人就能让板子
 * 去下任意 URL —— 既可当跳板探测内网，也能把 SD 卡写满。
 * sha256 必填 + 大小上限 + 磁盘预检 + host 白名单，四条一起才构成最低限度的约束。
 */
#ifndef MODEL_OTA_HOSTS
#define MODEL_OTA_HOSTS "192.168.63.181"
#endif

/* ══════════════════════════════════════════════════════════════
 *  错误码 —— 进回执文本，**机器可读**（云端据此分流，不靠人看日志猜）
 * ══════════════════════════════════════════════════════════════ */

typedef enum
{
    MODEL_OK = 0,
    MODEL_ERR_TOO_LONG,         /* 命令超过上限 */
    MODEL_ERR_BAD_JSON,         /* 解析失败 / 顶层非对象 */
    MODEL_ERR_BAD_CMD,          /* cmd 不是 model / rollback */
    MODEL_ERR_BAD_ID,           /* cmd_id 缺失或字符集非法 */
    MODEL_ERR_BAD_NAME,         /* name 缺失 / 超长 / 字符集非法 */
    MODEL_ERR_BAD_VERSION,      /* version 非整数或 < 1 */
    MODEL_ERR_BAD_SHA,          /* sha256 不是 64 位十六进制 */
    MODEL_ERR_BAD_URL,          /* url 前缀不对 / 超长 / host 不在白名单 */
    MODEL_ERR_BAD_LABELS,       /* 标签缺失 / 条数或长度越界 / 字符集非法 */
    MODEL_ERR_STALE,            /* 版本低于当前生效版本 */
    MODEL_ERR_VERSION_CONFLICT, /* 版本相同但内容（sha256）不同 */
    MODEL_ERR_BUSY,             /* 已有在途命令 */
    MODEL_ERR_NO_PREV,          /* 没有可回滚的上一版 */
    MODEL_ERR_NO_LIVE,          /* 当前没有生效模型 */
    MODEL_ERR_IO,               /* 文件/系统调用失败 */
    MODEL_ERR_HASH,             /* 内容 sha256 与声明不符 */
    MODEL_ERR_VERIFY,           /* 加载验证失败（rknn_init / 形状 / 标签） */
    MODEL_ERR_DUP,              /* 与当前或候选内容相同，无事可做 */
    MODEL_ERR_NOSPACE,          /* 磁盘空间预检不过 */
    MODEL_ERR_HTTP,             /* 下载失败 */
    MODEL_ERR_TOO_BIG,          /* 超过 MODEL_MAX_BYTES */
} ModelErr;

const char *model_errName(int err);

/* ══════════════════════════════════════════════════════════════
 *  元数据
 * ══════════════════════════════════════════════════════════════ */

typedef struct
{
    char      name[MODEL_NAME_MAX];   /* 归因用的模型名（进 HELLO 的 `m=`） */
    int       version;
    char      sha256[MODEL_SHA_HEX];
    char      stem[MODEL_STEM_MAX];   /* 文件名主干，<stem>.rknn / <stem>.labels.txt */
    int       labels_count;
    long long bytes;
    long long ts_ms;                  /* 仅审计；**不参与任何判断**（板子没有 RTC） */
    int       proven;                 /* 1 = 已过缓刑期 */
    char      cmd_id[MODEL_CMD_ID_MAX];
} ModelMeta;

/**
 * 解析元数据 JSON（**纯函数，不做 IO** —— 与 `app_rules_parse` 同一纪律）。
 * @return 0 成功；-1 失败（*err 有效）
 */
int model_meta_parse(const char *json, int len, ModelMeta *out, int *err);

/** 模型名 / 文件名主干是否合法（`^[A-Za-z0-9._-]{1,38}$`，且不含 `|` `=` 空格） */
int model_name_ok(const char *s);

/**
 * 校验第 `idx` 个推理输出的形状（**纯函数**）。
 *
 * ⚠️ 这条检查是有来历的：`OBJ_CLASS_NUM 80` 是 `ai_engine.cpp` 里的**编译期常量**，
 * 后处理按它算通道偏移；而现有加载路径查了 `out_attr` 却**只读 zp/scale、从不读 dims**。
 * 于是"3 个输出、类别数不对"或"输入 320×320"的模型能通过全部既有校验，
 * 然后**静默产出垃圾框**。阶段 5 之前这无所谓（模型只能重刷固件换），
 * 是"能远程推模型"让这个洞变得可达的。
 *
 * @param dims  rknn 查出来的维度数组
 * @param n_dims 维度个数（应为 4）
 * @param idx   第几个输出（0/1/2，对应 stride 8/16/32）
 * @param nclass 类别数（编译期 OBJ_CLASS_NUM）
 * @param in_w/in_h 模型输入边长（本项目 640）
 * @return 0 通过；-1 不通过
 */
int model_check_out_dims(const int dims[4], int n_dims, int idx, int nclass,
                         int in_w, int in_h);

/* ══════════════════════════════════════════════════════════════
 *  路径
 * ══════════════════════════════════════════════════════════════ */

/** 拼 `<MODEL_STORE_DIR>/<stem><ext>`；ext 形如 ".rknn" / ".labels.txt" / ".meta.json" */
int model_slot_path(char *out, int cap, const char *stem, const char *ext);

/** 拼 `<MODEL_STORE_DIR>/<leaf>`（leaf 是不含斜杠的固定文件名，如 "active"） */
int model_store_path(char *out, int cap, const char *leaf);

/* ══════════════════════════════════════════════════════════════
 *  文件读写
 * ══════════════════════════════════════════════════════════════ */

/**
 * 原子写一个文件（.tmp → fsync → rename → **fsync(父目录)**）。
 *
 * 比 `app_rules.c` 里那个同款多一步 fsync 目录：rename 只保证"目录项替换是原子的"，
 * 不保证它本身已落盘 —— 掉电后可能"内容在、目录项没更新"。规则丢了大不了重发，
 * 模型是 AI 的立命之本。
 */
int model_write_atomic(const char *path, const char *data, int len);

/**
 * 把标签数组写成 `<stem>.labels.txt`（每行一个类名）。
 *
 * ⚠️ 标签**必须与模型同时、同批就位**：`ai_engine` 里标签加载失败是**非致命**的
 * （类名全变 `"?"`），而 `person_class` 因此永远匹配不上 → 高温时全判成
 * "看不见人" → 一片假告警，**全程零报错**。配错比配不上更危险。
 */
int model_labels_write(const char *stem, const char *const *labels, int count);

/** 读一份元数据。@return 0 成功；1 文件不存在；-1 读/解析失败（*err 有效） */
int model_meta_read(const char *stem, ModelMeta *out, int *err);

/** 原子写元数据（.tmp → fsync → rename → fsync(目录)） */
int model_meta_write(const char *stem, const ModelMeta *m);

/** 流式算文件的 SHA-256，写成 64 位小写 hex（含结束符共 65 字节）。0 成功 */
int model_sha256_file(const char *path, char *hex65);

/** 读 active / previous / candidate 指针。@return 0 成功；1 不存在；-1 失败 */
int model_ptr_read(const char *leaf, char *stem_out, int cap);

/** 原子写指针（这就是**提交**那一步） */
int model_ptr_write(const char *leaf, const char *stem);

/** 删文件；不存在也算成功 */
int model_unlink(const char *path);

/* ══════════════════════════════════════════════════════════════
 *  状态机（verify 注入 —— 这是"能在 PC 上脱机测"的接缝）
 * ══════════════════════════════════════════════════════════════ */

/**
 * 验证一个模型能不能用。
 *
 * 板端传 `ai_engine_load` 的包装（真正 rknn_init 一次），
 * PC 测试传桩（比如"文件非空且不含 BAD 就通过"）。
 *
 * @return 0 可用；-1 不可用（err 里写原因）
 */
typedef int (*ModelVerifyFn)(const char *model, const char *labels,
                             char *err, size_t errlen);

/**
 * 首次部署的迁移：把老的裸模型文件（`<MODEL_DEFAULT_STEM>.rknn` + 标签）纳入槽结构。
 * 幂等，重复调用无副作用。@return 0 成功（含"无事可做"）；-1 失败
 */
int model_store_migrate(void);

/**
 * 提交候选模型（**阶段 5 的提交点**）。
 *
 * 次序（面试必问）：
 *   ① 读 candidate / 它的 meta / 当前 active
 *   ② 与 active 内容相同 → 丢弃候选，报 dup
 *   ③ 算候选文件 sha256，与 meta 对不上 → 丢弃，报 hash
 *   ④ 标签条数必须 > 0
 *   ⑤ **verify()** —— 失败一律丢弃，**绝不碰 active**
 *   ⑥ 写 active = 候选 stem（原子）→ 写 previous = 旧 active → proven = 0 → 删 candidate
 *
 * @return 0 已提交；1 无候选（无事可做）；-1 拒绝/失败（*err 有效）
 */
int model_store_promote(ModelVerifyFn verify, int *err, char *detail, int dcap);

/**
 * 回滚到 `previous`。同样**先验证再换** —— 否则"回滚"可能把 live 换成另一个坏模型。
 * @return 0 已回滚；-1 失败（*err 有效）
 */
int model_store_rollback(ModelVerifyFn verify, int *err, char *detail, int dcap);

/** 把候选标记为坏的（`candidate` → 传进来的后缀文件），免得反复重试 */
int model_store_discardCandidate(const char *suffix);

/**
 * 写一份结果文件（`dl_result.json` 由 update 写 / `apply_result.json` 由 AI 写）。
 *
 * **这条通道是必需的**：没有它，「下载中断不损坏旧模型」这条验收标准在云端
 * 根本观察不到 —— "旧模型还在"表现为"什么都没发生"，
 * 而"什么都没发生"和"命令根本没到"长得一模一样。
 *
 * @param leaf   "dl_result.json" 或 "apply_result.json"
 * @param res    downloaded / applied / failed / rolled_back / auto_rolled_back …
 * @param err    失败时的错误码名（成功传 NULL）
 * @param detail 人可读的详情（可 NULL）
 */
int model_result_write(const char *leaf, const char *cmd_id, const char *res,
                       const char *err, const char *detail);

/** 读结果文件并把三个字段拆出来。@return 0 成功；1 不存在；-1 失败 */
int model_result_read(const char *leaf, char *cmd_id, int ccap, char *res, int rcap,
                      char *err, int ecap);

/** 从一个小 JSON 文件里取 `cmd_id`（AI 侧读 rollback.json 用）。0 成功 */
int model_cmdId_read(const char *leaf, char *id, int cap);

/** 缓刑期跑满：把 proven 置 1。@return 0 成功 */
int model_store_markProven(void);

/**
 * 启动自愈：**上次切换的模型没跑满缓刑期就重启了** → 回滚到上一版。
 *
 * 与 `markProven` 是同一条设计的上下两截：那一截负责"跑满了就转正"，
 * 这一截负责"没跑满就退回去"。缺了这一截，"能加载 ≠ 能用"那条防线是**假的**——
 * 一个 `rknn_init` 能过、`rknn_run` 会死进程的模型被推上来之后，
 * 守护进程对 `gateway-ai` 是 `reboot_on_failure=0`（可选子系统，不计熔断），
 * 于是每 2 秒被试着重启一次、每次又加载同一个坏模型：视觉永久死亡，
 * 而现场只有一行节流日志。
 *
 * 判定**只认 `proven == "0"`** 这一种状态（那是 `promote` 专门写下的"缓刑进行中"）：
 *   · 指针文件不存在 / 内容是别的 → 不在缓刑里（老布局、干净板子、迁移出来的），不动；
 *   · `previous` 不存在 → **不回滚**：宁可继续用可疑的 active，也不能把仅有的一版废掉。
 *
 * @param verify  验证回调（回滚目标**也要先验证**，与 rollback 同一条纪律）
 * @param cmd_id  出参：被回滚掉那个模型的 cmd_id（取自它的元数据），
 *                让云端能把这条回执对上自己当初推的那条命令
 * @return 1 = 执行了回滚；0 = 不需要；-1 = 该回滚但失败了（*err 有效）
 */
int model_store_healUnproven(ModelVerifyFn verify, char *cmd_id, int ccap,
                             int *err, char *detail, int dcap);

#ifdef __cplusplus
}
#endif

#endif /* __MODEL_STORE_H */
