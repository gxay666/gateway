#include "log/log.h"
#include "model_ota.h"   /* 阶段 5：模型 OTA 与固件巡检共用一个 update 进程 */
#include "ota_version.h"
#include <unistd.h>
#include "ota_http.h"
#include "app_common.h"  /* app_common_getMonoTimeMs —— 单调时钟 */
#include "cJSON/cJSON.h"
#include <openssl/evp.h>
#include <sys/reboot.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
/**
 * 获取文件的 SHA1 哈希值（40 位 16 进制字符串）
 * 相同文件返回相同的哈希值，可用于判断文件是否相同
 * linux 命令生成：sha1sum 文件名
 * 此函数可以利用 AI 工具帮我们生成
 */
static char *get_file_sha(const char *filepath)
{
    FILE *file = fopen(filepath, "rb");
    if (!file)
    {
        perror("Failed to open file");
        return NULL;
    }
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int hashLen;
    const int bufSize = 32768; // 32KB
    unsigned char *buffer = (unsigned char *)malloc(bufSize);
    if (!buffer)
    {
        perror("Failed to allocate memory");
        fclose(file);
        return NULL;
    }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha1(), NULL);
    int bytesRead;
    while ((bytesRead = fread(buffer, 1, bufSize, file)) > 0)
    {
        EVP_DigestUpdate(ctx, buffer, bytesRead);
    }
    EVP_DigestFinal_ex(ctx, hash, &hashLen);
    EVP_MD_CTX_free(ctx);
    fclose(file);
    free(buffer);
    char *outputBuffer = (char *)malloc(hashLen * 2 + 1);
    if (!outputBuffer)
    {
        perror("Failed to allocate memory");
        return NULL;
    }
    for (unsigned int i = 0; i < hashLen; i++)
    {
        sprintf(outputBuffer + (i * 2), "%02x", hash[i]);
    }
    return outputBuffer;
}
/**
 * 下载一个文件到 .part 暂存位，并用远端 SHA1 校验。
 * @return 0 成功；-1 失败（暂存文件已删除）
 */
static int download_and_verify(const char *url, const char *part_path,
                               const char *remote_sha)
{
    unlink(part_path);
    if (ota_http_download(url, part_path) != 0)
    {
        log_error("下载失败: %s", url);
        unlink(part_path);
        return -1;
    }

    char *sha_local = get_file_sha(part_path);
    if (sha_local == NULL)
    {
        unlink(part_path);
        return -1;
    }
    log_debug("本地文件 sha1: %s", sha_local);
    log_debug("远程文件 sha1: %s", remote_sha != NULL ? remote_sha : "(缺失)");

    int ok = (remote_sha != NULL && strcmp(sha_local, remote_sha) == 0);
    free(sha_local);
    if (!ok)
    {
        log_error("SHA1 校验失败: %s", part_path);
        unlink(part_path);
        return -1;
    }
    return 0;
}

/**
 * 写升级清单。清单是“这次升级可以换装”的唯一提交点：
 * 先写临时文件、fsync、再原子 rename，避免半截清单被 fw-swap 读到。
 *
 * 格式（每行）：<名字> <暂存路径> <sha1>
 */
static int write_manifest(const char *gw_sha, const char *ai_sha)
{
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", OTA_MANIFEST_PATH);

    FILE *fp = fopen(tmp, "w");
    if (fp == NULL)
    {
        perror("创建升级清单失败");
        return -1;
    }
    fprintf(fp, "# gateway-ota v2\n");
    fprintf(fp, "gateway %s %s\n", OTA_LOCAL_FILE_PATH, gw_sha);
    if (ai_sha != NULL)
    {
        fprintf(fp, "gateway-ai %s %s\n", OTA_AI_LOCAL_FILE_PATH, ai_sha);
    }
    if (fflush(fp) != 0 || fsync(fileno(fp)) != 0)
    {
        perror("写入升级清单失败");
        fclose(fp);
        unlink(tmp);
        return -1;
    }
    fclose(fp);

    if (rename(tmp, OTA_MANIFEST_PATH) != 0)
    {
        perror("提交升级清单失败");
        unlink(tmp);
        return -1;
    }
    return 0;
}

/**
* 检查并更新程序
* 1. 获取远程版本信息
* 2. 解析版本信息 json, 得到远程的各级版本号
* 3. 比较远程和本地的版本号，如果远程版本号不大于本地版本号，则无需更新
* 4. 如果远程版本号大于本地版本号，则下载远程程序（gateway + 可选 gateway-ai）
* 5. 每个文件下载后都与远端 SHA1 比对，任何一项失败就整批放弃
* 6. 全部通过后写升级清单（内含两个文件的路径和 SHA1）
* 7. sync + reboot，由开机脚本按清单换装
*/
int ota_version_checkUpdate()
{
    char *json = ota_http_getJson(OTA_URL_FILEINFO);
    if (json == NULL)
    {
        log_error("获取版本信息失败");
        return -1;
    }
    log_debug("获取到的版本信息: %s", json);

    cJSON *root = cJSON_Parse(json);
    if (root == NULL)
    {
        log_error("版本信息不是合法 JSON");
        free(json);
        return -1;
    }

    cJSON *j_major = cJSON_GetObjectItem(root, "major");
    cJSON *j_minor = cJSON_GetObjectItem(root, "minor");
    cJSON *j_patch = cJSON_GetObjectItem(root, "patch");
    cJSON *j_sha   = cJSON_GetObjectItem(root, "sha1");
    cJSON *j_ai    = cJSON_GetObjectItem(root, "ai_sha1");
    if (!cJSON_IsNumber(j_major) || !cJSON_IsNumber(j_minor) ||
        !cJSON_IsNumber(j_patch) || !cJSON_IsString(j_sha))
    {
        log_error("版本信息缺字段（major/minor/patch/sha1）");
        free(json);
        cJSON_Delete(root);
        return -1;
    }

    int version_major = j_major->valueint;
    int version_minor = j_minor->valueint;
    int version_patch = j_patch->valueint;
    const char *sha_remote = j_sha->valuestring;
    /* ai_sha1 可选：老服务端没有这个字段时只升级 gateway。 */
    const char *ai_sha_remote =
        (cJSON_IsString(j_ai) && j_ai->valuestring[0] != '\0')
            ? j_ai->valuestring
            : NULL;

    log_debug("远程版本信息: %d.%d.%d", version_major, version_minor,
              version_patch);
    if (VERSION_MAJOR > version_major || (VERSION_MAJOR == version_major && VERSION_MINOR > version_minor) || (VERSION_MAJOR == version_major && VERSION_MINOR == version_minor && VERSION_PATCH >= version_patch))
    {
        log_debug("当前版本已是最新版本");
        free(json);
        cJSON_Delete(root);
        return 0;
    }
    log_debug("当前版本不是最新版本, 需要更新");

    /*
     * 先把两个二进制都下到 .part 并校验，全部通过后才写清单。
     * 任何一步失败都删掉全部暂存文件 —— 绝不能留下“gateway 换了、
     * gateway-ai 没换”的半套版本。
     */
    unlink(OTA_GW_PART_PATH);
    unlink(OTA_AI_PART_PATH);
    unlink(OTA_MANIFEST_PATH);

    int ret = -1;
    if (download_and_verify(OTA_URL_DOWNLOAD, OTA_GW_PART_PATH,
                            sha_remote) != 0)
    {
        log_error("gateway 下载或校验失败");
        goto cleanup;
    }
    if (ai_sha_remote != NULL &&
        download_and_verify(OTA_URL_DOWNLOAD_AI, OTA_AI_PART_PATH,
                            ai_sha_remote) != 0)
    {
        log_error("gateway-ai 下载或校验失败");
        goto cleanup;
    }

    /*
     * 两个文件都校验通过后，才从 .part 落到最终暂存路径。
     * 最终路径故意沿用旧名字（/root/gateway.update、/root/gateway-ai.update），
     * 这样即使板子上还是旧版 fw-swap（只认 /root/gateway.update），
     * gateway 也至少能升级，不会出现“下载成功但什么都没换”的空转。
     *
     * 先提交 AI 再提交 gateway：万一掉电停在两次 rename 之间，gateway 还是
     * 旧版本，下一轮 OTA 会重新下载两个文件；反过来先换 gateway 的话，
     * 版本号已经变新，OTA 会认为已是最新，AI 就永远停在旧版本了。
     */
    if (ai_sha_remote != NULL &&
        rename(OTA_AI_PART_PATH, OTA_AI_LOCAL_FILE_PATH) != 0)
    {
        perror("提交 gateway-ai 暂存文件失败");
        goto cleanup;
    }
    if (rename(OTA_GW_PART_PATH, OTA_LOCAL_FILE_PATH) != 0)
    {
        perror("提交 gateway 暂存文件失败");
        unlink(OTA_AI_LOCAL_FILE_PATH);
        goto cleanup;
    }
    if (write_manifest(sha_remote, ai_sha_remote) != 0)
    {
        goto cleanup;
    }
    ret = 0;

cleanup:
    if (ret != 0)
    {
        unlink(OTA_GW_PART_PATH);
        unlink(OTA_AI_PART_PATH);
        unlink(OTA_MANIFEST_PATH);
    }
    free(json);
    cJSON_Delete(root);

    if (ret != 0)
    {
        return -1;
    }

    /*
     * 必须先 sync 再 reboot，顺序不能反、也不能省。
     *
     * reboot(2) 是直接调内核的重启命令，内核的 kernel_restart() 只做
     * 通知/关设备/重启，【不会】同步文件系统。平时的 sync 是 systemd 的
     * 关机流程做的（systemctl reboot → sync → 重启），而这里直接调系统调用，
     * 把整条关机流程绕过去了。
     *
     * 后果：刚下载的新版本还躺在 page cache 里没落盘，重启后就没了 ——
     * 症状正是「下载成功、SHA1 校验通过、重启后版本却没变」。
     */
    sync();
    reboot(RB_AUTOBOOT);
    return 0;
}
void ota_version_printVersion()
{
    log_debug("当前版本号: %d.%d.%d", VERSION_MAJOR, VERSION_MINOR,
              VERSION_PATCH);
}
/**
 * `gateway update` 子进程的主循环：固件 OTA 按天巡检 + **模型 OTA 按秒认领**。
 *
 * ⚠️⚠️ **这个函数永远不返回，而且任何一条路径都不许让进程非零退出。**
 *
 *     守护进程给 `update` 配的是 `reboot_on_failure = 1`（`daemon_runner.c:88-90`），
 *     而它数的是**原始 wait 状态非零**：崩溃、被信号杀、exit(1) 都算一次失败，
 *     累计 11 次就 `reboot()` 整机。于是"模型下载失败 11 次"会变成
 *     **一次莫名其妙的整机重启** —— 现场没人会往"下模型"上想。
 *
 *     所以下面每一次循环体都包在"记日志继续"里，绝不 return / exit。
 *
 * 为什么模型是 2 秒轮询而不是事件驱动（inotify 之类）：
 * 这是"配置变更"级别的事件，2 秒延迟无所谓；而 2 秒恰好和守护进程的巡检同频，
 * 少一个需要理解的时间维度。
 */
int ota_version_checkDailyUpdate(void)
{
    long long next_fw_check = 0; /* 单调时钟（板子没有 RTC，墙上钟不可信） */

    for (;;)
    {
        /* ── 模型 OTA：认领 pending.json（没有就立刻返回 1） ── */
        if (model_ota_runOnce() < 0)
        {
            log_warn("模型 OTA 这一轮没跑起来（参数/环境问题），继续等下一轮");
        }

        /* ── 固件 OTA：按天巡检（启动时先查一次） ── */
        {
            long long now = (long long)app_common_getMonoTimeMs();

            if (now >= next_fw_check)
            {
                ota_version_checkUpdate();
                next_fw_check = now + 24LL * 60 * 60 * 1000;
                log_debug("固件更新：%lld 秒后再查", (long long)(24 * 60 * 60));
            }
        }
        sleep(2);
    }
    return 0; /* 不可达；写上是为了让"永不返回"这件事在编译器面前也是显式的 */
}