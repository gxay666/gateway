/**
 * @file model_ota.c
 * @brief 模型 OTA 的下载侧实现。分工与纪律见 model_ota.h 的文件头。
 */
#include "model_ota.h"

#include "log/log.h"

#include "cJSON/cJSON.h"
#include <curl/curl.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

/** 命令 JSON 上限：80 个标签 ≈ 1.2 KB，留足余量 */
#define MODEL_CMD_MAX 8192

/** 下载前要求的剩余空间余量（除模型本身之外） */
#define MODEL_DISK_MARGIN (8LL * 1024 * 1024)

/* ══════════════════════════════════════════════════════════════
 *  命令解析
 * ══════════════════════════════════════════════════════════════ */



static int id_ok(const char *s)
{
    size_t i;
    size_t n;

    if (s == NULL)
    {
        return 0;
    }
    n = strlen(s);
    if (n < 1 || n >= MODEL_CMD_ID_MAX)
    {
        return 0;
    }
    for (i = 0; i < n; i++)
    {
        char c = s[i];

        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
        {
            return 0;
        }
    }
    return 1;
}

static int hex64_ok(const char *s)
{
    int i;

    if (s == NULL || strlen(s) != 64)
    {
        return 0;
    }
    for (i = 0; i < 64; i++)
    {
        char c = s[i];

        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
        {
            return 0;
        }
    }
    return 1;
}

int model_task_parse(const char *json, int len, ModelTask *out, int *err)
{
    cJSON *root = NULL;
    const cJSON *jcmd, *jid, *jname, *jver, *jsha, *jurl, *jbytes, *jlabels;
    int err_local = MODEL_OK;
    int rc = -1;

    if (err != NULL) { *err = MODEL_OK; }
    if (json == NULL || out == NULL || len <= 0)
    {
        if (err != NULL) { *err = MODEL_ERR_BAD_JSON; }
        return -1;
    }
    if (len > MODEL_CMD_MAX)
    {
        if (err != NULL) { *err = MODEL_ERR_TOO_LONG; }
        return -1;
    }
    memset(out, 0, sizeof(*out));

    {
        char *buf = (char *)malloc((size_t)len + 1);

        if (buf == NULL)
        {
            if (err != NULL) { *err = MODEL_ERR_IO; }
            return -1;
        }
        memcpy(buf, json, (size_t)len);
        buf[len] = '\0';
        root = cJSON_Parse(buf);
        free(buf);
    }
    if (root == NULL || !cJSON_IsObject(root))
    {
        err_local = MODEL_ERR_BAD_JSON;
        goto done;
    }

    jcmd = cJSON_GetObjectItem(root, "cmd");
    if (jcmd == NULL || !cJSON_IsString(jcmd) ||
        strcmp(jcmd->valuestring, "model") != 0)
    {
        /* rollback 不走这条路径（它由 app 直接写 rollback.json 交给 AI） */
        err_local = MODEL_ERR_BAD_CMD;
        goto done;
    }

    jid = cJSON_GetObjectItem(root, "cmd_id");
    if (jid == NULL || !cJSON_IsString(jid) || !id_ok(jid->valuestring))
    {
        err_local = MODEL_ERR_BAD_ID;
        goto done;
    }
    snprintf(out->cmd_id, sizeof(out->cmd_id), "%s", jid->valuestring);

    jname = cJSON_GetObjectItem(root, "name");
    if (jname == NULL || !cJSON_IsString(jname) || !model_name_ok(jname->valuestring))
    {
        err_local = MODEL_ERR_BAD_NAME;
        goto done;
    }
    snprintf(out->name, sizeof(out->name), "%s", jname->valuestring);
    snprintf(out->stem, sizeof(out->stem), "%s", jname->valuestring);

    jver = cJSON_GetObjectItem(root, "version");
    if (jver == NULL || !cJSON_IsNumber(jver) ||
        jver->valuedouble != (double)jver->valueint || jver->valueint < 1)
    {
        err_local = MODEL_ERR_BAD_VERSION;
        goto done;
    }
    out->version = jver->valueint;

    jsha = cJSON_GetObjectItem(root, "sha256");
    if (jsha == NULL || !cJSON_IsString(jsha) || !hex64_ok(jsha->valuestring))
    {
        err_local = MODEL_ERR_BAD_SHA;
        goto done;
    }
    snprintf(out->sha256, sizeof(out->sha256), "%s", jsha->valuestring);

    jurl = cJSON_GetObjectItem(root, "url");
    if (jurl == NULL || !cJSON_IsString(jurl) ||
        strlen(jurl->valuestring) >= MODEL_URL_MAX ||
        (strncmp(jurl->valuestring, "http://", 7) != 0 &&
         strncmp(jurl->valuestring, "https://", 8) != 0) ||
        !model_host_allowed(jurl->valuestring))
    {
        err_local = MODEL_ERR_BAD_URL;
        goto done;
    }
    snprintf(out->url, sizeof(out->url), "%s", jurl->valuestring);

    jbytes = cJSON_GetObjectItem(root, "bytes");
    out->bytes = (jbytes != NULL && cJSON_IsNumber(jbytes))
                     ? (long long)jbytes->valuedouble : 0;

    /* ── 标签：内联在命令里，不搞"模型一个 URL、标签另一个 URL" ──
     * 那等于把一个原子性问题从磁盘搬到网络上：两边分别下载，任何一边失败
     * 都会留下模型与标签不配对的状态，而标签配错是**静默**的（类名全变 ?）。 */
    jlabels = cJSON_GetObjectItem(root, "labels");
    if (jlabels == NULL || !cJSON_IsArray(jlabels))
    {
        err_local = MODEL_ERR_BAD_LABELS;
        goto done;
    }
    {
        const cJSON *item = NULL;
        int i = 0;

        cJSON_ArrayForEach(item, jlabels)
        {
            if (i >= MODEL_LABELS_MAX)
            {
                err_local = MODEL_ERR_BAD_LABELS;
                goto done;
            }
            if (!cJSON_IsString(item) || item->valuestring == NULL ||
                item->valuestring[0] == '\0' ||
                strlen(item->valuestring) >= MODEL_LABEL_LEN)
            {
                err_local = MODEL_ERR_BAD_LABELS;
                goto done;
            }
            /* 类名进的是视觉文本 `cls=名:分数,...`，所以 `,` `:` `|` 都必须拒 */
            if (strpbrk(item->valuestring, ",|:=\n") != NULL)
            {
                err_local = MODEL_ERR_BAD_LABELS;
                goto done;
            }
            snprintf(out->labels[i], MODEL_LABEL_LEN, "%s", item->valuestring);
            i++;
        }
        out->labels_count = i;
        if (i < 1)
        {
            err_local = MODEL_ERR_BAD_LABELS;
            goto done;
        }
    }
    rc = 0;

done:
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

/**
 * URL 的 host 是否在白名单里。
 *
 * ⚠️ 这不是"洁癖"：MQTT 下行**没有鉴权**（沿用 4b 的已知限制），
 *    能发布到该主题的人就能让板子去下任意 URL —— 既能当跳板探测内网（SSRF），
 *    也能把 SD 卡写满。sha256 必填 + 大小上限 + 白名单，三条一起才构成最低限度的约束。
 */
int model_host_allowed(const char *url)
{
    static const char *const ALLOW[] = {
        MODEL_OTA_HOSTS,
        NULL,
    };
    const char *p;
    const char *host;
    int i;

    if (url == NULL)
    {
        return 0;
    }
    p = strstr(url, "://");
    if (p == NULL)
    {
        return 0;
    }
    host = p + 3;
    for (i = 0; ALLOW[i] != NULL; i++)
    {
        size_t n = strlen(ALLOW[i]);

        if (n == 0)
        {
            return 1; /* 空串 = 不限制 */
        }
        /* host 后必须紧跟 ':' 或 '/' 或结束，避免 "10.0.0.1.evil.com" 这种绕过 */
        if (strncasecmp(host, ALLOW[i], n) == 0 &&
            (host[n] == '\0' || host[n] == ':' || host[n] == '/'))
        {
            return 1;
        }
    }
    log_error("模型 URL 的 host 不在白名单里：%s", url);
    return 0;
}

/* ══════════════════════════════════════════════════════════════
 *  pending.json
 * ══════════════════════════════════════════════════════════════ */

int model_task_writePending(const ModelTask *t)
{
    char path[PATH_MAX];
    char *json;
    int cap;
    int off = 0;
    int i;
    int rc;

    if (t == NULL || !model_name_ok(t->stem))
    {
        return -1;
    }
    if (model_store_path(path, (int)sizeof(path), "pending.json") != 0)
    {
        return -1;
    }
    cap = MODEL_CMD_MAX;
    json = (char *)malloc((size_t)cap);
    if (json == NULL)
    {
        return -1;
    }
    off += snprintf(json + off, (size_t)(cap - off),
                    "{\"cmd\":\"model\",\"cmd_id\":\"%s\",\"name\":\"%s\","
                    "\"version\":%d,\"sha256\":\"%s\",\"url\":\"%s\",\"bytes\":%lld,"
                    "\"labels\":[",
                    t->cmd_id, t->stem, t->version, t->sha256, t->url, t->bytes);
    for (i = 0; i < t->labels_count; i++)
    {
        off += snprintf(json + off, (size_t)(cap - off), "%s\"%s\"",
                        (i == 0) ? "" : ",", t->labels[i]);
        if (off >= cap - 8)
        {
            free(json);
            return -1;
        }
    }
    off += snprintf(json + off, (size_t)(cap - off), "]}");
    if (off <= 0 || off >= cap)
    {
        free(json);
        return -1;
    }
    rc = model_write_atomic(path, json, off);
    free(json);
    return rc;
}

int model_task_readPending(ModelTask *t, int *err)
{
    char path[PATH_MAX];
    char *buf;
    int rc;

    if (err != NULL) { *err = MODEL_OK; }
    if (t == NULL)
    {
        return -1;
    }
    if (model_store_path(path, (int)sizeof(path), "pending.json") != 0)
    {
        if (err != NULL) { *err = MODEL_ERR_IO; }
        return -1;
    }
    buf = (char *)malloc(MODEL_CMD_MAX);
    if (buf == NULL)
    {
        if (err != NULL) { *err = MODEL_ERR_IO; }
        return -1;
    }
    {
        FILE *fp = fopen(path, "rb");

        if (fp == NULL)
        {
            free(buf);
            return (errno == ENOENT) ? 1 : -1;
        }
        {
            size_t n = fread(buf, 1, MODEL_CMD_MAX - 1, fp);

            buf[n] = '\0';
            rc = model_task_parse(buf, (int)n, t, err);
        }
        fclose(fp);
    }
    free(buf);
    return (rc == 0) ? 0 : -1;
}

/* ══════════════════════════════════════════════════════════════
 *  下载
 * ══════════════════════════════════════════════════════════════ */

typedef struct
{
    FILE      *fp;
    long long  written;
    long long  max;
    int        overflow; /* 超过上限就置位，写回调返回 0 让 curl 中止 */
    int        io_err;
} DlSink;

static size_t dl_write_cb(char *ptr, size_t size, size_t nmemb, void *userp)
{
    DlSink *s = (DlSink *)userp;
    size_t n = size * nmemb;

    if (s->overflow)
    {
        return 0;
    }
    if (s->written + (long long)n > s->max)
    {
        s->overflow = 1;
        return 0; /* 返回不等于 n 会让 curl 以 CURLE_WRITE_ERROR 中止 */
    }
    if (fwrite(ptr, 1, n, s->fp) != n)
    {
        s->io_err = 1;
        return 0;
    }
    s->written += (long long)n;
    return n;
}

int model_http_download(const char *url, const char *dst, long long max_bytes,
                        char *err, int errlen)
{
    CURL *curl;
    CURLcode cc;
    FILE *fp;
    DlSink sink;
    long code = 0;
    int rc = -1;

    if (err != NULL && errlen > 0) { err[0] = '\0'; }
    if (url == NULL || dst == NULL)
    {
        return -1;
    }

    fp = fopen(dst, "wb");
    if (fp == NULL) /* 旧 ota_http_download 没查这一条，会在 curl 里崩 */
    {
        if (err != NULL) { snprintf(err, (size_t)errlen, "%s", model_errName(MODEL_ERR_IO)); }
        return -1;
    }
    memset(&sink, 0, sizeof(sink));
    sink.fp = fp;
    sink.max = max_bytes;

    curl = curl_easy_init();
    if (curl == NULL)
    {
        fclose(fp);
        unlink(dst);
        return -1;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, dl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    /* 见头文件：低速超时而不是总超时 */
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 4096L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 20L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L); /* 多线程/信号环境下必须 */
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "gateway-model-ota/1.0");

    cc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);

    if (cc != CURLE_OK)
    {
        if (err != NULL)
        {
            snprintf(err, (size_t)errlen, "%s",
                     sink.overflow ? model_errName(MODEL_ERR_TOO_BIG) : model_errName(MODEL_ERR_HTTP));
        }
        goto fail;
    }
    if (code != 200)
    {
        /* 旧实现不查状态码：404 页面会被当成"下载成功" */
        if (err != NULL) { snprintf(err, (size_t)errlen, "%s", model_errName(MODEL_ERR_HTTP)); }
        goto fail;
    }
    if (sink.io_err || sink.written <= 0)
    {
        if (err != NULL) { snprintf(err, (size_t)errlen, "%s", model_errName(MODEL_ERR_IO)); }
        goto fail;
    }
    /* fsync 之后才算落盘：这台板子掉电是常态，而 .part 之后要被 rename 成正式文件 */
    if (fflush(fp) != 0 || fsync(fileno(fp)) != 0 || fclose(fp) != 0)
    {
        if (err != NULL) { snprintf(err, (size_t)errlen, "%s", model_errName(MODEL_ERR_IO)); }
        unlink(dst);
        return -1;
    }
    return 0;

fail:
    fclose(fp);
    unlink(dst); /* 失败不留半截文件，尤其不能留 .part 之外的正式文件 */
    return rc;
}

/* ══════════════════════════════════════════════════════════════
 *  跑一轮
 * ══════════════════════════════════════════════════════════════ */

/** 剩余空间够不够放这个模型（还要给 prev/候选留位置） */
static int space_ok(long long need)
{
    struct statvfs vfs;

    if (need <= 0)
    {
        need = MODEL_MAX_BYTES;
    }
    if (statvfs(MODEL_STORE_DIR, &vfs) != 0)
    {
        log_warn("statvfs(%s) 失败，跳过空间预检", MODEL_STORE_DIR);
        return 1;
    }
    {
        long long avail = (long long)vfs.f_bavail * (long long)vfs.f_frsize;

        if (avail < need * 2 + MODEL_DISK_MARGIN)
        {
            log_error("磁盘空间不足：需要 %lld MB，可用 %lld MB",
                      (need * 2 + MODEL_DISK_MARGIN) / (1024 * 1024),
                      avail / (1024 * 1024));
            return 0;
        }
    }
    return 1;
}

int model_ota_runOnce(void)
{
    ModelTask t;
    char part[PATH_MAX];
    char final_path[PATH_MAX];
    char labels_path[PATH_MAX];
    char lock_path[PATH_MAX];
    char detail[192];
    char down_err[64];
    char actual[MODEL_SHA_HEX];
    ModelMeta m;
    int err = MODEL_OK;
    int lock_fd = -1;
    int rc;
    int ret = 0;

    rc = model_task_readPending(&t, &err);
    if (rc == 1)
    {
        return 1; /* 没有待办 —— 这是常态，不是错误 */
    }
    if (rc != 0)
    {
        log_error("pending.json 坏了（%s），丢弃", model_errName(err));
        model_result_write("dl_result.json", "", "failed", model_errName(err), "pending 解析失败");
        model_unlink(MODEL_STORE_DIR "/pending.json");
        return 0;
    }

    /*
     * 认领：`flock` 而不是"过期时间戳" —— 内核在**进程死亡时自动释放**，
     * 于是"上一轮下到一半被 kill"这种情况不需要任何超时逻辑去收拾。
     * 板子**没有 RTC**，墙上钟本来就不可信。
     */
    if (model_store_path(lock_path, (int)sizeof(lock_path), "update.lock") != 0)
    {
        return -1;
    }
    lock_fd = open(lock_path, O_WRONLY | O_CREAT, 0600);
    if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0)
    {
        if (lock_fd >= 0)
        {
            close(lock_fd);
        }
        return 1; /* 有别的实例在做，下一轮再说 */
    }

    log_info("认领模型下发的命令 %s（%s v%d）", t.cmd_id, t.stem, t.version);

    /* 空间预检：宁可不更新，也不要把卡写满 —— 写满会连带搞死 Modbus 采集与日志 */
    if (!space_ok(t.bytes))
    {
        model_result_write("dl_result.json", t.cmd_id, "failed",
                           model_errName(MODEL_ERR_NOSPACE), "磁盘空间预检不过");
        model_unlink(MODEL_STORE_DIR "/pending.json");
        goto out;
    }

    if (model_slot_path(part, (int)sizeof(part), t.stem, ".rknn.part") != 0 ||
        model_slot_path(final_path, (int)sizeof(final_path), t.stem, ".rknn") != 0 ||
        model_slot_path(labels_path, (int)sizeof(labels_path), t.stem, ".labels.txt") != 0)
    {
        ret = -1;
        goto out;
    }

    /* ── 下载到 .part ── */
    down_err[0] = '\0';
    if (model_http_download(t.url, part, MODEL_MAX_BYTES, down_err, sizeof(down_err)) != 0)
    {
        snprintf(detail, sizeof(detail), "下载失败（%s）", down_err);
        log_error("模型下载失败：%s", detail);
        model_result_write("dl_result.json", t.cmd_id, "failed", down_err, detail);
        model_unlink(MODEL_STORE_DIR "/pending.json");
        goto out;
    }

    /* ── 校验 sha256（对**下载下来的文件**算，不是对内存） ── */
    if (model_sha256_file(part, actual) != 0)
    {
        log_error("下载到的文件读不了：%s", part);
        model_result_write("dl_result.json", t.cmd_id, "failed",
                           model_errName(MODEL_ERR_IO), "读不了下载文件");
        unlink(part);
        model_unlink(MODEL_STORE_DIR "/pending.json");
        goto out;
    }
    if (strcasecmp(actual, t.sha256) != 0)
    {
        snprintf(detail, sizeof(detail), "实际 %.12s… 声明 %.12s…", actual, t.sha256);
        log_error("模型内容与声明的 sha256 不符：%s", detail);
        model_result_write("dl_result.json", t.cmd_id, "failed",
                           model_errName(MODEL_ERR_HASH), detail);
        unlink(part);
        model_unlink(MODEL_STORE_DIR "/pending.json");
        goto out;
    }

    /* ── 就位：模型、标签、元数据三样一起落，**最后才写 candidate 指针** ── */
    if (rename(part, final_path) != 0)
    {
        log_error("模型改名失败：%s -> %s（%s）", part, final_path, strerror(errno));
        model_result_write("dl_result.json", t.cmd_id, "failed",
                           model_errName(MODEL_ERR_IO), "rename 失败");
        unlink(part);
        model_unlink(MODEL_STORE_DIR "/pending.json");
        goto out;
    }
    {
        const char *ptrs[MODEL_LABELS_MAX];
        int i;

        for (i = 0; i < t.labels_count; i++)
        {
            ptrs[i] = t.labels[i];
        }
        if (model_labels_write(t.stem, ptrs, t.labels_count) != 0)
        {
            log_error("标签落盘失败");
            model_result_write("dl_result.json", t.cmd_id, "failed",
                               model_errName(MODEL_ERR_IO), "标签落盘失败");
            model_unlink(MODEL_STORE_DIR "/pending.json");
            goto out;
        }
    }
    memset(&m, 0, sizeof(m));
    memcpy(m.name, t.name, strlen(t.name) + 1);
    snprintf(m.stem, sizeof(m.stem), "%s", t.stem);
    snprintf(m.sha256, sizeof(m.sha256), "%s", t.sha256);
    snprintf(m.cmd_id, sizeof(m.cmd_id), "%s", t.cmd_id);
    m.version = t.version;
    m.labels_count = t.labels_count;
    m.bytes = t.bytes;
    m.proven = 0;
    if (model_meta_write(t.stem, &m) != 0)
    {
        model_result_write("dl_result.json", t.cmd_id, "failed",
                           model_errName(MODEL_ERR_IO), "元数据落盘失败");
        model_unlink(MODEL_STORE_DIR "/pending.json");
        goto out;
    }

    /*
     * ★ 这一步才是 update 的**提交点**（AI 的提交点是写 active）：
     *   候选指针一出现，AI 就会去加载它。所以它必须最后写。
     *   反过来的话，AI 可能看到一个"指针在、文件还没到"的候选。
     */
    if (model_ptr_write("candidate", t.stem) != 0)
    {
        model_result_write("dl_result.json", t.cmd_id, "failed",
                           model_errName(MODEL_ERR_IO), "写候选指针失败");
        model_unlink(MODEL_STORE_DIR "/pending.json");
        goto out;
    }

    log_info("模型已下载并校验通过，等 AI 进程验证后提交：%s（%.12s…）", t.stem, t.sha256);
    model_result_write("dl_result.json", t.cmd_id, "downloaded", NULL, NULL);
    model_unlink(MODEL_STORE_DIR "/pending.json");

out:
    if (lock_fd >= 0)
    {
        close(lock_fd); /* 关掉即释放 flock */
    }
    return ret;
}
