/**
 * @file model_store.c
 * @brief 模型槽的存储与生命周期实现。设计与纪律见 model_store.h 的文件头。
 */
#include "model_store.h"

#include "log/log.h"

#include "cJSON/cJSON.h"
#include <openssl/evp.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ══════════════════════════════════════════════════════════════
 *  错误码
 * ══════════════════════════════════════════════════════════════ */

const char *model_errName(int err)
{
    switch (err)
    {
    case MODEL_OK:                  return "ok";
    case MODEL_ERR_TOO_LONG:        return "too_long";
    case MODEL_ERR_BAD_JSON:        return "bad_json";
    case MODEL_ERR_BAD_CMD:         return "bad_cmd";
    case MODEL_ERR_BAD_ID:          return "bad_id";
    case MODEL_ERR_BAD_NAME:        return "bad_name";
    case MODEL_ERR_BAD_VERSION:     return "bad_version";
    case MODEL_ERR_BAD_SHA:         return "bad_sha";
    case MODEL_ERR_BAD_URL:         return "bad_url";
    case MODEL_ERR_BAD_LABELS:      return "bad_labels";
    case MODEL_ERR_STALE:           return "stale";
    case MODEL_ERR_VERSION_CONFLICT:return "version_conflict";
    case MODEL_ERR_BUSY:            return "busy";
    case MODEL_ERR_NO_PREV:         return "no_prev";
    case MODEL_ERR_NO_LIVE:         return "no_live";
    case MODEL_ERR_IO:              return "io";
    case MODEL_ERR_HASH:            return "hash";
    case MODEL_ERR_VERIFY:          return "verify";
    case MODEL_ERR_DUP:             return "dup";
    case MODEL_ERR_NOSPACE:         return "nospace";
    case MODEL_ERR_HTTP:            return "http";
    case MODEL_ERR_TOO_BIG:         return "too_big";
    default:                        return "unknown";
    }
}

/* ══════════════════════════════════════════════════════════════
 *  纯函数
 * ══════════════════════════════════════════════════════════════ */

int model_name_ok(const char *s)
{
    size_t i;
    size_t n;

    if (s == NULL || s[0] == '\0')
    {
        return 0;
    }
    n = strlen(s);
    if (n >= MODEL_NAME_MAX) /* 留一位给 '@' 与哈希，见头文件 */
    {
        return 0;
    }
    for (i = 0; i < n; i++)
    {
        char c = s[i];

        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
        {
            continue;
        }
        /*
         * 其余一律拒。`|` 和 `=` 是上行文本/去重键的分隔符（同 app_rules 的理由），
         * 而空格之类会被 ai_link 的 sanitize() **静默换成 '_'** ——
         * 那样云端看到的模型名和它发下去的就不是同一个了，归因当场失真。
         */
        return 0;
    }
    return 1;
}

int model_check_out_dims(const int dims[4], int n_dims, int idx, int nclass,
                         int in_w, int in_h)
{
    int grid[3];
    int want_ch;

    if (dims == NULL || n_dims != 4 || idx < 0 || idx > 2 || nclass <= 0 ||
        in_w <= 0 || in_h <= 0)
    {
        return -1;
    }
    grid[0] = in_w / 8;  grid[1] = in_w / 16; grid[2] = in_w / 32;
    /* 输入必须是 8/16/32 的整数倍，否则下面按整除去比会误判 */
    if (in_w % 32 != 0 || in_h % 32 != 0 || in_w != in_h)
    {
        return -1;
    }
    /* YOLOv5 的输出是 [1, 3*(5+类别数), g, g]（DFL 头的模型是 4*reg 通道，不是这个） */
    want_ch = 3 * (5 + nclass);

    if (dims[0] != 1 || dims[1] != want_ch ||
        dims[2] != grid[idx] || dims[3] != grid[idx])
    {
        return -1;
    }
    return 0;
}

/* ══════════════════════════════════════════════════════════════
 *  路径
 * ══════════════════════════════════════════════════════════════ */

int model_store_path(char *out, int cap, const char *leaf)
{
    int n;

    if (out == NULL || cap <= 0 || leaf == NULL || leaf[0] == '\0')
    {
        return -1;
    }
    n = snprintf(out, (size_t)cap, "%s/%s", MODEL_STORE_DIR, leaf);
    return (n > 0 && n < cap) ? 0 : -1;
}

int model_slot_path(char *out, int cap, const char *stem, const char *ext)
{
    int n;

    if (out == NULL || cap <= 0 || stem == NULL || ext == NULL)
    {
        return -1;
    }
    n = snprintf(out, (size_t)cap, "%s/%s%s", MODEL_STORE_DIR, stem, ext);
    return (n > 0 && n < cap) ? 0 : -1;
}

int model_unlink(const char *path)
{
    if (path == NULL)
    {
        return -1;
    }
    if (unlink(path) == 0 || errno == ENOENT)
    {
        return 0;
    }
    /* 传进来的是目录（比如 .tmp 被目录占着）—— 这也算"没删掉" */
    return -1;
}

/* ══════════════════════════════════════════════════════════════
 *  原子写 —— 项目里的第二处，与 app_rules.c 的 file_write_atomic 同款
 *
 *  ⚠️ 这里比它多一步：**fsync 父目录**。
 *     rename 只保证"目录项替换是原子的"，不保证它本身已经落盘 ——
 *     掉电后可能"文件内容在、目录项没更新"。规则丢了大不了重发，
 *     模型是 AI 进程的立命之本，这一下不能省。
 * ══════════════════════════════════════════════════════════════ */

static int fsync_dir(const char *dirpath)
{
    int fd = open(dirpath, O_RDONLY | O_DIRECTORY);

    if (fd < 0)
    {
        return -1;
    }
    if (fsync(fd) != 0)
    {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

int model_write_atomic(const char *path, const char *data, int len)
{
    char tmp[PATH_MAX];
    char dir[PATH_MAX];
    const char *slash;
    int fd;
    int off = 0;

    if (path == NULL || data == NULL || len < 0)
    {
        return -1;
    }
    /* 临时文件必须与目标**同目录**：跨文件系统的 rename 不是原子的 */
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
    {
        return -1;
    }

    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
    {
        log_error("原子写失败：打不开 %s（%s）", tmp, strerror(errno));
        return -1;
    }
    while (off < len)
    {
        ssize_t w = write(fd, data + off, (size_t)(len - off));

        if (w <= 0)
        {
            log_error("原子写失败：写 %s 出错（%s）", tmp, strerror(errno));
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (int)w;
    }
    if (fsync(fd) != 0)
    {
        log_error("原子写失败：fsync %s 出错（%s）", tmp, strerror(errno));
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);

    if (rename(tmp, path) != 0)
    {
        log_error("原子写失败：rename %s -> %s 出错（%s）", tmp, path, strerror(errno));
        unlink(tmp);
        return -1;
    }

    /* 目录项也要落盘（见本节注释） */
    slash = strrchr(path, '/');
    if (slash != NULL && slash != path)
    {
        snprintf(dir, sizeof(dir), "%.*s", (int)(slash - path), path);
        (void)fsync_dir(dir); /* 失败只记不报：文件已经写成了，不值得为此回退 */
    }
    return 0;
}

/** 读一个小文本文件（指针/计数器用）。@return 0 成功；1 不存在；-1 失败 */
static int read_text(const char *path, char *out, int cap)
{
    int fd;
    ssize_t r;

    if (path == NULL || out == NULL || cap <= 0)
    {
        return -1;
    }
    fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        return (errno == ENOENT) ? 1 : -1;
    }
    r = read(fd, out, (size_t)(cap - 1));
    close(fd);
    if (r < 0)
    {
        return -1;
    }
    out[r] = '\0';
    /* 去掉结尾换行 */
    while (r > 0 && (out[r - 1] == '\n' || out[r - 1] == '\r'))
    {
        out[--r] = '\0';
    }
    return 0;
}

/* ══════════════════════════════════════════════════════════════
 *  指针（active / previous / candidate）
 * ══════════════════════════════════════════════════════════════ */

int model_ptr_read(const char *leaf, char *stem_out, int cap)
{
    char path[PATH_MAX];
    char buf[MODEL_STEM_MAX];

    if (model_store_path(path, (int)sizeof(path), leaf) != 0)
    {
        return -1;
    }
    {
        int rc = read_text(path, buf, (int)sizeof(buf));

        if (rc != 0)
        {
            return rc; /* 0 成功 / 1 不存在 / -1 失败 */
        }
    }
    if (!model_name_ok(buf))
    {
        log_error("指针文件 %s 内容不合法：\"%s\"", path, buf);
        return -1;
    }
    snprintf(stem_out, (size_t)cap, "%s", buf);
    return 0;
}

int model_ptr_write(const char *leaf, const char *stem)
{
    char path[PATH_MAX];

    if (model_store_path(path, (int)sizeof(path), leaf) != 0 || !model_name_ok(stem))
    {
        return -1;
    }
    return model_write_atomic(path, stem, (int)strlen(stem));
}

/* ══════════════════════════════════════════════════════════════
 *  SHA-256（新写，不动 ota_version.c 里那个已验收的 SHA1）
 *
 *  ⚠️ 必须判 ferror：读错误时 EVP_DigestUpdate 不报错，
 *     会**静默算出一个"看起来正常"的短哈希** —— 那比报错危险得多。
 * ══════════════════════════════════════════════════════════════ */

int model_sha256_file(const char *path, char *hex65)
{
    static const char HEX[] = "0123456789abcdef";
    unsigned char buf[32 * 1024];
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int md_len = 0;
    EVP_MD_CTX *ctx = NULL;
    FILE *fp;
    size_t n;
    int i;
    int rc = -1;

    if (path == NULL || hex65 == NULL)
    {
        return -1;
    }
    fp = fopen(path, "rb");
    if (fp == NULL)
    {
        return -1;
    }
    ctx = EVP_MD_CTX_new();
    if (ctx == NULL || EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) != 1)
    {
        goto done;
    }
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
    {
        if (EVP_DigestUpdate(ctx, buf, n) != 1)
        {
            goto done;
        }
    }
    if (ferror(fp)) /* 见函数头注释 */
    {
        log_error("算 %s 的 sha256 时读错误", path);
        goto done;
    }
    if (EVP_DigestFinal_ex(ctx, md, &md_len) != 1 || md_len != 32)
    {
        goto done;
    }
    for (i = 0; i < 32; i++)
    {
        hex65[i * 2]     = HEX[md[i] >> 4];
        hex65[i * 2 + 1] = HEX[md[i] & 0x0F];
    }
    hex65[64] = '\0';
    rc = 0;

done:
    if (ctx != NULL)
    {
        EVP_MD_CTX_free(ctx);
    }
    fclose(fp);
    return rc;
}

/* ══════════════════════════════════════════════════════════════
 *  元数据（JSON）
 * ══════════════════════════════════════════════════════════════ */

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

int model_meta_parse(const char *json, int len, ModelMeta *out, int *err)
{
    cJSON *root = NULL;
    const cJSON *jname, *jver, *jsha, *jstem, *jcount, *jbytes;
    int err_local = MODEL_OK;
    int rc = -1;

    if (err != NULL)
    {
        *err = MODEL_OK;
    }
    if (json == NULL || out == NULL || len <= 0)
    {
        if (err != NULL) { *err = MODEL_ERR_BAD_JSON; }
        return -1;
    }
    memset(out, 0, sizeof(*out));

    /* payload 不保证 NUL 结尾，先拷一份 */
    {
        char buf[2048];

        if (len >= (int)sizeof(buf))
        {
            if (err != NULL) { *err = MODEL_ERR_TOO_LONG; }
            return -1;
        }
        memcpy(buf, json, (size_t)len);
        buf[len] = '\0';
        root = cJSON_Parse(buf);
    }
    if (root == NULL || !cJSON_IsObject(root))
    {
        err_local = MODEL_ERR_BAD_JSON;
        goto done;
    }

    jname  = cJSON_GetObjectItem(root, "name");
    jver   = cJSON_GetObjectItem(root, "version");
    jsha   = cJSON_GetObjectItem(root, "sha256");
    jstem  = cJSON_GetObjectItem(root, "stem");
    jcount = cJSON_GetObjectItem(root, "labels_count");
    jbytes = cJSON_GetObjectItem(root, "bytes");

    if (jname == NULL || !cJSON_IsString(jname) || !model_name_ok(jname->valuestring))
    {
        err_local = MODEL_ERR_BAD_NAME;
        goto done;
    }
    if (jver == NULL || !cJSON_IsNumber(jver) ||
        jver->valuedouble != (double)jver->valueint || jver->valueint < 1)
    {
        err_local = MODEL_ERR_BAD_VERSION;
        goto done;
    }
    if (jsha == NULL || !cJSON_IsString(jsha) || !hex64_ok(jsha->valuestring))
    {
        err_local = MODEL_ERR_BAD_SHA;
        goto done;
    }
    if (jstem == NULL || !cJSON_IsString(jstem) || !model_name_ok(jstem->valuestring))
    {
        err_local = MODEL_ERR_BAD_NAME;
        goto done;
    }
    /*
     * labels_count 允许为 0：升级前的老模型可能压根没有标签文件
     * （`ai_engine` 里标签本来就可选），迁移出来的元数据不能因此读不回来。
     * **但"候选模型必须带标签"这条纪律没有放松** —— 它在 promote 里把关（那里要 ≥1）。
     */
    if (jcount == NULL || !cJSON_IsNumber(jcount) || jcount->valueint < 0 ||
        jcount->valueint > MODEL_LABELS_MAX)
    {
        err_local = MODEL_ERR_BAD_LABELS;
        goto done;
    }

    snprintf(out->name, sizeof(out->name), "%s", jname->valuestring);
    snprintf(out->sha256, sizeof(out->sha256), "%s", jsha->valuestring);
    snprintf(out->stem, sizeof(out->stem), "%s", jstem->valuestring);
    out->version = jver->valueint;
    out->labels_count = jcount->valueint;
    out->bytes = (jbytes != NULL && cJSON_IsNumber(jbytes)) ? (long long)jbytes->valuedouble : 0;

    /*
     * ⚠️ `proven` / `ts` / `cmd_id` 是**可选**字段（首次迁移写出来的元数据里没有），
     *    但必须解析 —— 少了解析，`model_meta_write` 写进去的 `proven` 就**永远读不回来**，
     *    而 AI 启动时要靠它判"上一版有没有过缓刑期"。这个 bug 我在单测里撞到过一次：
     *    写进去 proven=1，读回来 0，只有往返断言能发现（逐字段断言看不出来）。
     */
    {
        const cJSON *jp = cJSON_GetObjectItem(root, "proven");
        const cJSON *jt = cJSON_GetObjectItem(root, "ts");
        const cJSON *jc = cJSON_GetObjectItem(root, "cmd_id");

        out->proven = (jp != NULL && cJSON_IsNumber(jp)) ? jp->valueint : 0;
        out->ts_ms = (jt != NULL && cJSON_IsNumber(jt)) ? (long long)jt->valuedouble : 0;
        if (jc != NULL && cJSON_IsString(jc) && jc->valuestring != NULL)
        {
            snprintf(out->cmd_id, sizeof(out->cmd_id), "%s", jc->valuestring);
        }
    }
    rc = 0;

done:
    if (root != NULL)
    {
        cJSON_Delete(root); /* 成功路径也要删 —— 旧代码 jsonToChars 漏过这一步 */
    }
    if (rc != 0 && err != NULL)
    {
        *err = err_local;
    }
    return rc;
}

int model_meta_read(const char *stem, ModelMeta *out, int *err)
{
    char path[PATH_MAX];
    char buf[2048];
    int rc;

    if (err != NULL)
    {
        *err = MODEL_OK;
    }
    if (model_slot_path(path, (int)sizeof(path), stem, ".meta.json") != 0)
    {
        if (err != NULL) { *err = MODEL_ERR_IO; }
        return -1;
    }
    rc = read_text(path, buf, (int)sizeof(buf));
    if (rc == 1)
    {
        return 1; /* 不存在 */
    }
    if (rc != 0)
    {
        if (err != NULL) { *err = MODEL_ERR_IO; }
        return -1;
    }
    return model_meta_parse(buf, (int)strlen(buf), out, err);
}

int model_meta_write(const char *stem, const ModelMeta *m)
{
    char path[PATH_MAX];
    char json[1024];
    int n;

    if (m == NULL || !model_name_ok(stem))
    {
        return -1;
    }
    if (model_slot_path(path, (int)sizeof(path), stem, ".meta.json") != 0)
    {
        return -1;
    }
    /*
     * 手拼而不是 cJSON_Print：字段都是受控的枚举/数字/hex，
     * 且这样输出**字段顺序稳定**，人工 cat 出来对比时不会因为顺序变化而看错。
     */
    n = snprintf(json, sizeof(json),
                 "{\"name\":\"%s\",\"version\":%d,\"sha256\":\"%s\",\"stem\":\"%s\","
                 "\"labels_count\":%d,\"bytes\":%lld,\"ts\":%lld,\"proven\":%d,"
                 "\"cmd_id\":\"%s\"}",
                 m->name, m->version, m->sha256, stem, m->labels_count,
                 m->bytes, m->ts_ms, m->proven, m->cmd_id);
    if (n <= 0 || n >= (int)sizeof(json))
    {
        return -1;
    }
    return model_write_atomic(path, json, n);
}

/* ══════════════════════════════════════════════════════════════
 *  标签文件
 * ══════════════════════════════════════════════════════════════ */

int model_labels_write(const char *stem, const char *const *labels, int count)
{
    char path[PATH_MAX];
    char *buf;
    int cap;
    int off = 0;
    int i;
    int rc;

    if (!model_name_ok(stem) || labels == NULL || count < 1 || count > MODEL_LABELS_MAX)
    {
        return -1;
    }
    if (model_slot_path(path, (int)sizeof(path), stem, ".labels.txt") != 0)
    {
        return -1;
    }
    /* 每行一个类名 + '\n'，另留结束符 */
    cap = count * (MODEL_LABEL_LEN + 1) + 1;
    buf = (char *)malloc((size_t)cap);
    if (buf == NULL)
    {
        return -1;
    }
    for (i = 0; i < count; i++)
    {
        int n;

        if (labels[i] == NULL || labels[i][0] == '\0')
        {
            free(buf);
            return -1;
        }
        n = snprintf(buf + off, (size_t)(cap - off), "%s\n", labels[i]);
        if (n <= 0 || n >= cap - off)
        {
            free(buf);
            return -1;
        }
        off += n;
    }
    rc = model_write_atomic(path, buf, off);
    free(buf);
    return rc;
}

/* ══════════════════════════════════════════════════════════════
 *  迁移与状态机
 * ══════════════════════════════════════════════════════════════ */

/** 数一个文本文件有多少行（非空行）。@return 行数；文件打不开返回 -1 */
static int count_lines(const char *path)
{
    FILE *fp = fopen(path, "rb");
    int lines = 0;
    int c;
    int line_has_content = 0;

    if (fp == NULL)
    {
        return -1;
    }
    while ((c = fgetc(fp)) != EOF)
    {
        if (c == '\n')
        {
            if (line_has_content)
            {
                lines++;
            }
            line_has_content = 0;
        }
        else if (c != '\r' && c != ' ' && c != '\t')
        {
            line_has_content = 1;
        }
    }
    if (line_has_content)
    {
        lines++; /* 最后一行没有换行符也算 */
    }
    fclose(fp);
    return lines;
}

/** 复制一个小文件（标签只有 ~1 KB）。0 成功 */
static int copy_file(const char *src, const char *dst)
{
    char buf[4096];
    FILE *in = fopen(src, "rb");
    FILE *out;
    size_t n;

    if (in == NULL)
    {
        return -1;
    }
    out = fopen(dst, "wb");
    if (out == NULL)
    {
        fclose(in);
        return -1;
    }
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
    {
        if (fwrite(buf, 1, n, out) != n)
        {
            fclose(in);
            fclose(out);
            unlink(dst);
            return -1;
        }
    }
    fclose(in);
    if (fclose(out) != 0)
    {
        unlink(dst);
        return -1;
    }
    return 0;
}

int model_store_migrate(void)
{
    char stem[MODEL_STEM_MAX];
    char path[PATH_MAX];
    ModelMeta m;

    /* 已经有 active 指针 = 已经迁移过，直接返回（幂等的关键） */
    {
        int rc = model_ptr_read("active", stem, (int)sizeof(stem));

        if (rc == 0)
        {
            return 0;
        }
        if (rc < 0)
        {
            /* 指针文件存在但内容不合法 —— 不猜，报错让人来看 */
            return -1;
        }
    }

    /*
     * 老的裸模型就在 MODEL_DEFAULT_STEM 这个名字上（板子上升级前就是这个文件名）。
     * 它已经是"能加载的模型"，所以不搬家、不改名，**只补一个指针和一份元数据**。
     */
    snprintf(stem, sizeof(stem), "%s", MODEL_DEFAULT_STEM);
    if (model_slot_path(path, (int)sizeof(path), stem, ".rknn") != 0)
    {
        return -1;
    }
    if (access(path, R_OK) != 0)
    {
        /* 没有老模型：可能是一块干净的板子，等云端推。不是错误。 */
        log_info("没有可迁移的模型（%s 不存在），等云端下发", path);
        return 0;
    }

    /* 名字与 stem 共用同一个字符串 —— 但要先确认它装得进 name（40 < stem 的 64）。
     * 长度这一条要显式写出来：只调 model_name_ok 编译器看不出边界，
     * 会一直报 -Wformat-truncation。 */
    if (strlen(stem) >= MODEL_NAME_MAX || !model_name_ok(stem))
    {
        log_error("迁移失败：默认模型名 \"%s\" 不合法", stem);
        return -1;
    }
    memset(&m, 0, sizeof(m));
    /* 用 memcpy 而不是 snprintf：长度刚刚已经验过，且这样不会触发 -Wformat-truncation
     * （编译器看不出 strlen 的边界，只会看到"64 字节的源往 40 字节的坑里灌"） */
    memcpy(m.name, stem, strlen(stem) + 1);
    memcpy(m.stem, stem, strlen(stem) + 1);
    m.version = 1;
    m.proven = 1; /* 它已经在线跑过了，不需要缓刑 */

    /*
     * 标签：老布局里它叫 `coco_80_labels_list.txt` —— 名字里**没有 stem**
     * （`ai_main.cpp` 的 `AI_LABELS_DEFAULT` 是个固定路径）。这里补一份
     * `<stem>.labels.txt`，**复制而不是改名**：改名会让"回滚到旧二进制"时
     * 找不到标签，而它只有 1 KB，不值得为省这点空间冒那个险。
     */
    {
        char labels[PATH_MAX];
        char legacy[PATH_MAX];
        int n;

        if (model_slot_path(labels, (int)sizeof(labels), stem, ".labels.txt") != 0 ||
            model_store_path(legacy, (int)sizeof(legacy), MODEL_LEGACY_LABELS) != 0)
        {
            log_error("迁移失败：拼不出标签路径");
            return -1;
        }
        if (access(labels, R_OK) != 0 && access(legacy, R_OK) == 0)
        {
            if (copy_file(legacy, labels) != 0)
            {
                log_warn("迁移：标签复制失败（%s -> %s），模型仍可用但类名会显示为 ?",
                         legacy, labels);
            }
        }
        n = count_lines(labels);
        m.labels_count = (n > 0) ? n : 0;
        if (m.labels_count == 0)
        {
            /* 没有标签不是致命的（ai_engine 里标签本来就可选），但必须记一条 ——
             * 类名全变 "?" 之后 person_class 永远匹配不上，现场就是一片假告警。 */
            log_warn("迁移：%s 没有标签文件，融合判定会按「看不见人」处理", stem);
        }
    }


    /* 用 memcpy 而不是 snprintf：长度刚刚已经验过，且这样不会触发 -Wformat-truncation
     * （编译器看不出 strlen 的边界，只会看到"64 字节的源往 40 字节的坑里灌"） */
    memcpy(m.name, stem, strlen(stem) + 1);
    memcpy(m.stem, stem, strlen(stem) + 1);
    m.version = 1;
    m.proven = 1; /* 它已经在线跑过了，不需要缓刑 */
    if (model_sha256_file(path, m.sha256) != 0)
    {
        log_error("迁移失败：算不出 %s 的 sha256", path);
        return -1;
    }
    if (model_meta_write(stem, &m) != 0)
    {
        log_error("迁移失败：写不了 %s 的元数据", stem);
        return -1;
    }
    if (model_ptr_write("active", stem) != 0)
    {
        log_error("迁移失败：写不了 active 指针");
        return -1;
    }
    log_info("模型已迁入槽结构：%s（v%d sha=%.12s…）", stem, m.version, m.sha256);
    return 0;
}

int model_store_discardCandidate(const char *suffix)
{
    char path[PATH_MAX];
    char to[PATH_MAX];
    char stem[MODEL_STEM_MAX];
    int rc = model_ptr_read("candidate", stem, (int)sizeof(stem));

    if (rc != 0)
    {
        return 0; /* 没有候选，无事可做 */
    }
    if (suffix == NULL || suffix[0] == '\0')
    {
        suffix = ".bad";
    }
    /* 把候选指针挪到一边：这样它不会被反复重试，但证据还在 */
    if (model_store_path(path, (int)sizeof(path), "candidate") != 0 ||
        snprintf(to, sizeof(to), "%s%s", path, suffix) >= (int)sizeof(to))
    {
        return -1;
    }
    if (rename(path, to) != 0 && errno != ENOENT)
    {
        log_error("丢弃候选失败：rename %s -> %s（%s）", path, to, strerror(errno));
        return -1;
    }
    log_warn("候选模型 %s 已标记为不可用（%s）", stem, to);
    return 0;
}

int model_store_promote(ModelVerifyFn verify, int *err, char *detail, int dcap)
{
    char cand_stem[MODEL_STEM_MAX];
    char live_stem[MODEL_STEM_MAX];
    char model[PATH_MAX];
    char labels[PATH_MAX];
    ModelMeta cm;
    int rc;
    int err_local = MODEL_OK;

    if (err != NULL) { *err = MODEL_OK; }
    if (detail != NULL && dcap > 0) { detail[0] = '\0'; }

    /* ① 有没有候选 */
    rc = model_ptr_read("candidate", cand_stem, (int)sizeof(cand_stem));
    if (rc == 1)
    {
        return 1; /* 没有候选，无事可做 */
    }
    if (rc < 0)
    {
        if (err != NULL) { *err = MODEL_ERR_IO; }
        return -1;
    }

    /* ② 读候选的元数据 */
    rc = model_meta_read(cand_stem, &cm, &err_local);
    if (rc != 0)
    {
        if (err != NULL) { *err = (rc == 1) ? MODEL_ERR_IO : err_local; }
        model_store_discardCandidate(".bad");
        return -1;
    }

    /* ③ 与当前生效模型比内容 —— 同一个模型重推是云端必然会做的动作 */
    rc = model_ptr_read("active", live_stem, (int)sizeof(live_stem));
    if (rc == 0)
    {
        ModelMeta lm;

        if (model_meta_read(live_stem, &lm, NULL) == 0 &&
            strcasecmp(lm.sha256, cm.sha256) == 0)
        {
            log_info("候选与当前生效模型内容相同（sha=%.12s…），丢弃", cm.sha256);
            model_store_discardCandidate(".dup");
            if (err != NULL) { *err = MODEL_ERR_DUP; }
            return -1;
        }
    }

    /* ④ 内容校验：声明的 sha256 必须对得上实际文件 */
    if (model_slot_path(model, (int)sizeof(model), cand_stem, ".rknn") != 0 ||
        model_slot_path(labels, (int)sizeof(labels), cand_stem, ".labels.txt") != 0)
    {
        if (err != NULL) { *err = MODEL_ERR_IO; }
        return -1;
    }
    {
        char actual[MODEL_SHA_HEX];

        if (model_sha256_file(model, actual) != 0)
        {
            log_error("候选模型读不了：%s", model);
            model_store_discardCandidate(".bad");
            if (err != NULL) { *err = MODEL_ERR_IO; }
            return -1;
        }
        if (strcasecmp(actual, cm.sha256) != 0)
        {
            log_error("候选模型内容与元数据不符：实际 %.12s… 声明 %.12s…",
                      actual, cm.sha256);
            model_store_discardCandidate(".bad");
            if (err != NULL) { *err = MODEL_ERR_HASH; }
            return -1;
        }
    }

    /* ⑤ 标签必须存在且不为空 —— 标签加载失败在 ai_engine 里是**非致命**的，
     *    结果是类名全变 "?"、person_class 永远匹配不上 → 高温时全判成
     *    "看不见人" → 一片假告警，全程零报错。所以在这里挡住。 */
    if (cm.labels_count < 1 || access(labels, R_OK) != 0)
    {
        log_error("候选模型缺标签（declared=%d, %s）", cm.labels_count, labels);
        model_store_discardCandidate(".bad");
        if (err != NULL) { *err = MODEL_ERR_BAD_LABELS; }
        return -1;
    }

    /*
     * ⑥ **验证**：唯二有能力做这件事的进程就是调用者（它链了 librknnrt）。
     *    失败一律不碰 active —— 这是"不变砖"的第一条腿。
     */
    if (verify == NULL || verify(model, labels, detail, (size_t)dcap) != 0)
    {
        log_error("候选模型验证失败：%s", (detail != NULL && detail[0]) ? detail : "(无详情)");
        model_store_discardCandidate(".bad");
        if (err != NULL) { *err = MODEL_ERR_VERIFY; }
        return -1;
    }

    /* ⑦ ★ 提交：一次原子的指针写。到这一步为止，active 一直指着旧的、能用的模型。 */
    if (model_ptr_write("active", cand_stem) != 0)
    {
        if (err != NULL) { *err = MODEL_ERR_IO; }
        return -1;
    }
    if (live_stem[0] != '\0')
    {
        (void)model_ptr_write("previous", live_stem);
    }
    (void)model_ptr_write("proven", "0"); /* 缓刑开始（见头文件第 ④ 条腿） */
    model_store_discardCandidate("");     /* 删掉 candidate 指针，提交完成 */
    log_info("模型已切换：%s -> %s（v%d sha=%.12s…）",
             live_stem[0] ? live_stem : "(无)", cand_stem, cm.version, cm.sha256);
    return 0;
}

int model_store_rollback(ModelVerifyFn verify, int *err, char *detail, int dcap)
{
    char prev[MODEL_STEM_MAX];
    char cur[MODEL_STEM_MAX];
    char model[PATH_MAX];
    char labels[PATH_MAX];
    int rc;

    if (err != NULL) { *err = MODEL_OK; }
    if (detail != NULL && dcap > 0) { detail[0] = '\0'; }

    rc = model_ptr_read("previous", prev, (int)sizeof(prev));
    if (rc != 0)
    {
        if (err != NULL) { *err = MODEL_ERR_NO_PREV; }
        return -1;
    }
    /* **先验证再换** —— 否则"回滚"可能把 live 换成另一个坏模型 */
    if (model_slot_path(model, (int)sizeof(model), prev, ".rknn") != 0 ||
        model_slot_path(labels, (int)sizeof(labels), prev, ".labels.txt") != 0 ||
        access(model, R_OK) != 0)
    {
        if (err != NULL) { *err = MODEL_ERR_NO_PREV; }
        return -1;
    }
    if (verify == NULL || verify(model, labels, detail, (size_t)dcap) != 0)
    {
        log_error("回滚目标 %s 自身验证失败：%s", prev,
                  (detail != NULL && detail[0]) ? detail : "(无详情)");
        if (err != NULL) { *err = MODEL_ERR_VERIFY; }
        return -1;
    }

    rc = model_ptr_read("active", cur, (int)sizeof(cur));
    if (model_ptr_write("active", prev) != 0)
    {
        if (err != NULL) { *err = MODEL_ERR_IO; }
        return -1;
    }
    if (rc == 0)
    {
        (void)model_ptr_write("previous", cur); /* 换过去，回滚本身也可回滚 */
    }
    (void)model_ptr_write("proven", "1"); /* 上一版是跑过的，直接算数 */
    log_info("模型已回滚：%s -> %s", cur[0] ? cur : "(无)", prev);
    return 0;
}

int model_store_markProven(void)
{
    return model_ptr_write("proven", "1");
}

int model_store_healUnproven(ModelVerifyFn verify, char *cmd_id, int ccap,
                             int *err, char *detail, int dcap)
{
    char proven[8];
    char prev[MODEL_STEM_MAX];
    char cur[MODEL_STEM_MAX];
    int rc;

    if (err != NULL) { *err = MODEL_OK; }
    if (detail != NULL && dcap > 0) { detail[0] = '\0'; }
    if (cmd_id != NULL && ccap > 0) { cmd_id[0] = '\0'; }

    /*
     * ① **只认 proven == "0"**：那是 promote 专门写下的"缓刑进行中"。
     *    文件不存在（老布局 / 干净板子）或内容是别的，都当"不在缓刑里"。
     */
    proven[0] = '\0';
    if (model_ptr_read("proven", proven, (int)sizeof(proven)) != 0 ||
        strcmp(proven, "0") != 0)
    {
        return 0;
    }
    /* ② 没有可回的上一版 → 继续用当前这个。**别把仅有的一版废掉**：
     *    回滚到这里只会得到"什么都没有"，比"用一个可疑的模型"更糟。 */
    if (model_ptr_read("previous", prev, (int)sizeof(prev)) != 0)
    {
        log_warn("缓刑未满但 `previous` 不存在，继续使用当前模型（没有可回滚的版本）");
        return 0;
    }
    /* ③ cmd_id 取自**正在被换下的那个模型**的元数据 —— 云端据此把
     *    「你推的那条命令自动回滚了」对上是哪一条，而不是收到一个无主的回执。 */
    if (model_ptr_read("active", cur, (int)sizeof(cur)) == 0 &&
        cmd_id != NULL && ccap > 0)
    {
        ModelMeta m;

        if (model_meta_read(cur, &m, NULL) == 0)
        {
            snprintf(cmd_id, (size_t)ccap, "%s", m.cmd_id);
        }
    }
    /* ④ 真的回滚（内部**先验证目标再换** —— 与手动回滚同一条纪律） */
    rc = model_store_rollback(verify, err, detail, dcap);
    if (rc != 0)
    {
        log_error("启动自愈回滚失败：%s", model_errName((err != NULL) ? *err : MODEL_OK));
        return -1;
    }
    log_error("模型 %s 没跑满缓刑期就重启了（疑似「能加载但跑不住」），已自动回滚到 %s",
              (cur[0] != '\0') ? cur : "(无)", prev);
    return 1;
}

/* ══════════════════════════════════════════════════════════════
 *  结果文件（dl_result / apply_result）
 * ══════════════════════════════════════════════════════════════ */

int model_result_write(const char *leaf, const char *cmd_id, const char *res,
                       const char *err, const char *detail)
{
    char path[PATH_MAX];
    char json[512];
    int n;

    if (leaf == NULL || res == NULL)
    {
        return -1;
    }
    if (model_store_path(path, (int)sizeof(path), leaf) != 0)
    {
        return -1;
    }
    n = snprintf(json, sizeof(json),
                 "{\"cmd_id\":\"%s\",\"res\":\"%s\",\"err\":\"%s\",\"detail\":\"%.180s\"}",
                 (cmd_id != NULL) ? cmd_id : "",
                 res,
                 (err != NULL) ? err : "",
                 (detail != NULL) ? detail : "");
    if (n <= 0 || n >= (int)sizeof(json))
    {
        return -1;
    }
    return model_write_atomic(path, json, n);
}

int model_cmdId_read(const char *leaf, char *id, int cap)
{
    char path[PATH_MAX];
    char buf[256];
    cJSON *root;
    const cJSON *jc;
    int rc;

    if (id != NULL && cap > 0) { id[0] = '\0'; }
    if (model_store_path(path, (int)sizeof(path), leaf) != 0)
    {
        return -1;
    }
    rc = read_text(path, buf, (int)sizeof(buf));
    if (rc != 0)
    {
        return rc;
    }
    root = cJSON_Parse(buf);
    if (root == NULL)
    {
        return -1;
    }
    jc = cJSON_GetObjectItem(root, "cmd_id");
    if (jc != NULL && cJSON_IsString(jc) && jc->valuestring != NULL && id != NULL)
    {
        snprintf(id, (size_t)cap, "%s", jc->valuestring);
    }
    cJSON_Delete(root);
    return 0;
}

int model_result_read(const char *leaf, char *cmd_id, int ccap, char *res, int rcap,
                      char *err, int ecap)
{
    char path[PATH_MAX];
    char buf[512];
    cJSON *root;
    const cJSON *jc, *jr, *je;
    int rc;

    if (cmd_id != NULL && ccap > 0) { cmd_id[0] = '\0'; }
    if (res != NULL && rcap > 0) { res[0] = '\0'; }
    if (err != NULL && ecap > 0) { err[0] = '\0'; }

    if (model_store_path(path, (int)sizeof(path), leaf) != 0)
    {
        return -1;
    }
    rc = read_text(path, buf, (int)sizeof(buf));
    if (rc != 0)
    {
        return rc; /* 1 = 不存在 / -1 = 失败 */
    }
    root = cJSON_Parse(buf);
    if (root == NULL)
    {
        return -1;
    }
    jc = cJSON_GetObjectItem(root, "cmd_id");
    jr = cJSON_GetObjectItem(root, "res");
    je = cJSON_GetObjectItem(root, "err");
    if (jc != NULL && cJSON_IsString(jc) && cmd_id != NULL)
    {
        snprintf(cmd_id, (size_t)ccap, "%s", jc->valuestring);
    }
    if (jr != NULL && cJSON_IsString(jr) && res != NULL)
    {
        snprintf(res, (size_t)rcap, "%s", jr->valuestring);
    }
    if (je != NULL && cJSON_IsString(je) && err != NULL)
    {
        snprintf(err, (size_t)ecap, "%s", je->valuestring);
    }
    cJSON_Delete(root);
    return 0;
}
