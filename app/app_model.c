/**
 * @file app_model.c
 * @brief 模型 OTA 控制面入口的实现。线程模型与分工见 app_model.h 的文件头。
 */
#include "app_model.h"

#include "app_device.h"
#include "app_mqtt.h"
#include "model_ota.h"   /* ModelTask / model_task_parse / model_task_writePending */
#include "model_store.h"
#include "log/log.h"

#include "cJSON/cJSON.h"

#include <limits.h>
#include <stdlib.h>
#include <pthread.h>
#include <strings.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MODEL_ACK_CONN_TYPE 7

/** 命令载荷上限（80 个标签的 JSON ≈ 1.2 KB，留足余量） */
#define APP_MODEL_MSG_MAX 8192

/* ══════════════════════════════════════════════════════════════
 *  邮箱（与 app_rules 同款：单槽 + latest-wins）
 * ══════════════════════════════════════════════════════════════ */

#define SLOT_MSG      1
#define SLOT_OVERSIZE 2

typedef struct
{
    int      kind;
    int      len;
    char     buf[APP_MODEL_MSG_MAX];
    unsigned seq;
} ModelSlot;

static ModelSlot g_slot;
static unsigned g_slot_taken = 0;
static pthread_mutex_t g_slot_mtx = PTHREAD_MUTEX_INITIALIZER;

int app_model_onMqttMessage(const char *payload, int len)
{
    if (payload == NULL || len <= 0)
    {
        return -1;
    }
    /* 锁内只做一次 memcpy —— 这里是 paho 的接收线程，堵住它等于堵住整条下行 */
    pthread_mutex_lock(&g_slot_mtx);
    if (len > (int)sizeof(g_slot.buf))
    {
        g_slot.kind = SLOT_OVERSIZE;
        g_slot.len = len;
    }
    else
    {
        memcpy(g_slot.buf, payload, (size_t)len);
        g_slot.kind = SLOT_MSG;
        g_slot.len = len;
    }
    g_slot.seq++;
    pthread_mutex_unlock(&g_slot_mtx);
    return 0;
}

static int slot_take(int *kind, char *buf, int cap, int *len)
{
    int got = 0;

    pthread_mutex_lock(&g_slot_mtx);
    if (g_slot.seq != g_slot_taken)
    {
        *kind = g_slot.kind;
        *len = g_slot.len;
        if (g_slot.kind == SLOT_MSG && g_slot.len <= cap)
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
 *  回执（conn_type 7，有界重试 —— 与 4b 同款）
 * ══════════════════════════════════════════════════════════════ */

static struct
{
    char text[APP_MODEL_ACK_MAX];
    int  pending;
    int  tries;
    long next_ms;
} g_ack;

/**
 * 已经回过的 (cmd_id, res)，避免同一件事回两遍。
 *
 * ⚠️ **必须按结果文件分开记**（`dl_result.json` 和 `apply_result.json` 各一份）。
 * 一开始我只有一对，于是两个文件互相把对方挤成"新结果"：
 *     poll N  ：dl 与上次(apply)不同 -> 回 dl；apply 又不同 -> 回 apply
 *     poll N+1：dl 与上次(apply)不同 -> 又回 dl；apply 又不同 -> 又回 apply
 * **每 200ms 交替重发一次，永远停不下来** —— 一个刷爆上行的活锁。
 * 单测里表现为"同一个结果被回了第二遍"，而它在线上是看不见尽头的洪水。
 */
#define RESULT_SLOTS 2

typedef struct
{
    const char *leaf;
    char        id[MODEL_CMD_ID_MAX];
    char        res[24];
} AckedSlot;

static AckedSlot g_acked[RESULT_SLOTS] = {
    {"dl_result.json", "", ""},
    {"apply_result.json", "", ""},
};

static void ack_post(const char *text, long now_ms)
{
    if (text == NULL || text[0] == '\0')
    {
        return;
    }
    snprintf(g_ack.text, sizeof(g_ack.text), "%s", text);
    g_ack.pending = 1;
    g_ack.tries = 0;
    g_ack.next_ms = now_ms;
}

static void ack_tick(long now_ms)
{
    static const unsigned char id[2] = {0x00, 0x00};

    if (!g_ack.pending || now_ms < g_ack.next_ms)
    {
        return;
    }
    if (app_device_sendUpFrame(MODEL_ACK_CONN_TYPE, id, 2, g_ack.text,
                               (int)strlen(g_ack.text)) == 0)
    {
        log_info("模型回执已上行：%s", g_ack.text);
        g_ack.pending = 0;
        return;
    }
    g_ack.tries++;
    if (g_ack.tries >= APP_MODEL_MAX_TRY)
    {
        log_error("模型回执发送失败 %d 次，放弃：%s", g_ack.tries, g_ack.text);
        g_ack.pending = 0;
        return;
    }
    g_ack.next_ms = now_ms + APP_MODEL_RETRY_MS;
}

/* ══════════════════════════════════════════════════════════════
 *  版本门
 * ══════════════════════════════════════════════════════════════ */

/** 读当前生效的模型版本；没有 active 模型时返回 0 */
static int active_version(char *sha_out, int scap)
{
    char stem[MODEL_STEM_MAX];
    ModelMeta m;

    if (sha_out != NULL && scap > 0)
    {
        sha_out[0] = '\0';
    }
    if (model_ptr_read("active", stem, (int)sizeof(stem)) != 0)
    {
        return 0;
    }
    if (model_meta_read(stem, &m, NULL) != 0)
    {
        return 0;
    }
    if (sha_out != NULL && scap > 0)
    {
        snprintf(sha_out, (size_t)scap, "%s", m.sha256);
    }
    return m.version;
}

/** 有没有在途命令（pending 或候选文件还在 = 上一个还没走完） */
static int command_in_flight(void)
{
    char path[PATH_MAX];
    char stem[MODEL_STEM_MAX];

    if (model_ptr_read("candidate", stem, (int)sizeof(stem)) == 0)
    {
        return 1;
    }
    if (model_store_path(path, (int)sizeof(path), "pending.json") == 0 &&
        access(path, F_OK) == 0)
    {
        return 1;
    }
    return 0;
}

static void ack_ok(char *ack, int cap, const char *res)
{
    snprintf(ack, (size_t)cap, "MODEL|ok=1|res=%s", res);
}

static void ack_reject(char *ack, int cap, int err, int cur)
{
    snprintf(ack, (size_t)cap, "MODEL|ok=0|res=rejected|err=%s",
             model_errName(err));
    if (cur > 0 && cap > 40)
    {
        size_t n = strlen(ack);

        snprintf(ack + n, (size_t)(cap - n), "|cur=%d", cur);
    }
}

/* ══════════════════════════════════════════════════════════════
 *  处理一条命令
 * ══════════════════════════════════════════════════════════════ */

/** 回滚命令：`{"cmd":"rollback","cmd_id":"c8"}` → 写 rollback.json 交给 AI */
static int handle_rollback(cJSON *root, char *ack, int cap)
{
    const cJSON *jid;
    char id[MODEL_CMD_ID_MAX] = "";
    char path[PATH_MAX];
    char out[256];

    jid = cJSON_GetObjectItem(root, "cmd_id");
    if (jid != NULL && cJSON_IsString(jid) && jid->valuestring != NULL)
    {
        snprintf(id, sizeof(id), "%.*s", MODEL_CMD_ID_MAX - 1, jid->valuestring);
    }

    if (command_in_flight())
    {
        ack_reject(ack, cap, MODEL_ERR_BUSY, 0);
        return -1;
    }
    /* 回滚目标在不在由 AI 判断（只有它能验证），这里只转交 */
    if (model_store_path(path, (int)sizeof(path), "rollback.json") != 0)
    {
        ack_reject(ack, cap, MODEL_ERR_IO, 0);
        return -1;
    }
    snprintf(out, sizeof(out), "{\"cmd_id\":\"%s\",\"reason\":\"operator\"}", id);
    if (model_write_atomic(path, out, (int)strlen(out)) != 0)
    {
        ack_reject(ack, cap, MODEL_ERR_IO, 0);
        return -1;
    }
    log_info("模型回滚请求已受理（%s），交给 AI 进程验证后执行", id);
    ack_ok(ack, cap, "queued");
    return 0;
}

int app_model_handle(const char *json, int len, char *ack, int ack_cap)
{
    ModelTask t;
    char cur_sha[MODEL_SHA_HEX];
    cJSON *root;
    const cJSON *jcmd;
    char *buf;
    int cur;
    int err = MODEL_OK;
    int is_rollback = 0;

    if (ack == NULL || ack_cap <= 0)
    {
        return -1;
    }
    ack[0] = '\0';

    if (json == NULL || len <= 0)
    {
        ack_reject(ack, ack_cap, MODEL_ERR_BAD_JSON, 0);
        return -1;
    }
    if (len > APP_MODEL_MSG_MAX)
    {
        ack_reject(ack, ack_cap, MODEL_ERR_TOO_LONG, 0);
        return -1;
    }

    /*
     * 分发看的是 **`cmd` 字段本身**，不是"payload 里有没有出现过 rollback 这个词"。
     *
     * 一开始我写的正是后者（`strstr(json, "\"rollback\"")`），它有一个不容易想到的
     * 假阳性：**一个叫 `rollback-v2` 的模型**，它的 `"name":"rollback-v2"` 里
     * 正好含有 `"rollback` 这个子串 —— 于是模型更新命令会被当成回滚命令处理。
     * 名字字符集允许字母，这不是臆想出来的输入。
     */
    buf = (char *)malloc((size_t)len + 1);
    if (buf == NULL)
    {
        ack_reject(ack, ack_cap, MODEL_ERR_IO, 0);
        return -1;
    }
    memcpy(buf, json, (size_t)len);
    buf[len] = '\0';
    root = cJSON_Parse(buf);
    free(buf);
    if (root == NULL)
    {
        ack_reject(ack, ack_cap, MODEL_ERR_BAD_JSON, 0);
        return -1;
    }
    jcmd = cJSON_GetObjectItem(root, "cmd");
    if (jcmd != NULL && cJSON_IsString(jcmd) && jcmd->valuestring != NULL &&
        strcmp(jcmd->valuestring, "rollback") == 0)
    {
        is_rollback = 1;
    }
    if (is_rollback)
    {
        int rc = handle_rollback(root, ack, ack_cap);

        cJSON_Delete(root);
        return rc;
    }
    cJSON_Delete(root);

    if (model_task_parse(json, len, &t, &err) != 0)
    {
        ack_reject(ack, ack_cap, err, 0);
        return -1;
    }

    cur = active_version(cur_sha, sizeof(cur_sha));

    /*
     * 版本门（镜像 4b 的三道，但"相同版本"的判定按**内容**）：
     *   <  当前 → stale
     *   == 当前 且 sha 相同 → dup（幂等应答，**不下载** —— 重推同一个
     *                        7.6MB 模型是云端必然会做的动作）
     *   == 当前 且 sha 不同 → version_conflict（同版本两份内容 = 要么云端状态机
     *                        有 bug 要么有人重放，静默接受会把它永久埋掉）
     */
    if (cur > 0 && t.version < cur)
    {
        ack_reject(ack, ack_cap, MODEL_ERR_STALE, cur);
        return -1;
    }
    if (cur > 0 && t.version == cur)
    {
        if (cur_sha[0] != '\0' && strcasecmp(cur_sha, t.sha256) == 0)
        {
            ack_ok(ack, ack_cap, "dup");
            log_info("模型命令 %s 与当前生效内容相同，忽略", t.cmd_id);
            return 0;
        }
        ack_reject(ack, ack_cap, MODEL_ERR_VERSION_CONFLICT, cur);
        return -1;
    }

    if (command_in_flight())
    {
        ack_reject(ack, ack_cap, MODEL_ERR_BUSY, cur);
        return -1;
    }

    if (model_task_writePending(&t) != 0)
    {
        ack_reject(ack, ack_cap, MODEL_ERR_IO, cur);
        return -1;
    }
    log_info("模型更新命令已受理：%s v%d（%.12s…）交给 update 下载",
             t.stem, t.version, t.sha256);
    ack_ok(ack, ack_cap, "queued");
    return 0;
}

/* ══════════════════════════════════════════════════════════════
 *  结果轮询：把 update / AI 的结果转成上行回执
 * ══════════════════════════════════════════════════════════════ */

static void relay_result(const char *leaf, long now_ms)
{
    char cmd_id[MODEL_CMD_ID_MAX];
    char res[24];
    char err[24];
    char ack[APP_MODEL_ACK_MAX];
    AckedSlot *slot = NULL;
    int i;
    int rc;

    for (i = 0; i < RESULT_SLOTS; i++)
    {
        if (strcmp(g_acked[i].leaf, leaf) == 0)
        {
            slot = &g_acked[i];
            break;
        }
    }
    if (slot == NULL)
    {
        return; /* 没登记的结果文件，不处理 */
    }

    rc = model_result_read(leaf, cmd_id, (int)sizeof(cmd_id), res,
                           (int)sizeof(res), err, (int)sizeof(err));
    if (rc != 0)
    {
        return; /* 没有结果文件是常态 */
    }
    if (strcmp(cmd_id, slot->id) == 0 && strcmp(res, slot->res) == 0)
    {
        return; /* 这个结果已经回过了 */
    }
    snprintf(slot->id, sizeof(slot->id), "%s", cmd_id);
    snprintf(slot->res, sizeof(slot->res), "%s", res);

    if (strcmp(res, "downloaded") == 0 || strcmp(res, "applied") == 0 ||
        strcmp(res, "rolled_back") == 0 || strcmp(res, "dup") == 0)
    {
        snprintf(ack, sizeof(ack), "MODEL|ok=1|res=%s|id=%s", res, cmd_id);
    }
    else if (strcmp(res, "auto_rolled_back") == 0)
    {
        snprintf(ack, sizeof(ack), "MODEL|ok=0|res=auto_rolled_back|id=%s|err=%s",
                 cmd_id, err);
    }
    else
    {
        snprintf(ack, sizeof(ack), "MODEL|ok=0|res=failed|id=%s|err=%s", cmd_id, err);
    }
    log_info("模型流程结果：%s", ack);
    ack_post(ack, now_ms);
}

/* ══════════════════════════════════════════════════════════════
 *  对外
 * ══════════════════════════════════════════════════════════════ */

void app_model_poll(long now_ms)
{
    int kind = 0;
    int len = 0;
    char buf[APP_MODEL_MSG_MAX];
    char ack[APP_MODEL_ACK_MAX];

    if (slot_take(&kind, buf, (int)sizeof(buf), &len))
    {
        if (kind == SLOT_OVERSIZE)
        {
            ack_reject(ack, (int)sizeof(ack), MODEL_ERR_TOO_LONG, 0);
        }
        else
        {
            app_model_handle(buf, len, ack, (int)sizeof(ack));
        }
        ack_post(ack, now_ms);
    }

    /* 两个结果文件分别由 update 和 AI 写，轮询到就转成上行回执 */
    relay_result("dl_result.json", now_ms);
    relay_result("apply_result.json", now_ms);

    ack_tick(now_ms);
}

int app_model_init(void)
{
    return app_mqtt_registerTopicHandler(TOPIC_MODEL, app_model_onMqttMessage);
}
