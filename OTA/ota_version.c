#include "log/log.h"
#include "ota_version.h"
#include <unistd.h>
#include "ota_http.h"
#include "cJSON/cJSON.h"
#include <openssl/evp.h>
#include <sys/reboot.h>
#include <string.h>
#include <stdlib.h>
/**
 * 获取文件的 SHA1 哈希值（40 位 16 进制字符串）
 * 相同文件返回相同的哈希值，可用于判断文件是否相同
 * linux 命令生成：sha1sum 文件名
 * 此函数可以利用 AI 工具帮我们生成
 */
static char *get_file_sha(char *filepath)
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
* 检查并更新程序
* 1. 获取远程版本信息
* 2. 解析版本信息 json, 得到远程的各级版本号
* 3. 比较远程和本地的版本号，如果远程版本号不大于本地版本号，则无需更新
* 4. 如果远程版本号大于本地版本号，则下载远程程序（固件）
* 5. 下载完成后，生成文件的 SHA1 哈希值， 同时得到远程版本信息中的 SHA1 哈希值
相同
* 6. 如果这 2 个哈希值相同，才认可下载的新版本，否则删除它，更新失败
* 7. 重启系统，加载新版本运行（由脚本来处理）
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
    // 解析版本信息
    cJSON *root = cJSON_Parse(json);
    int version_major = cJSON_GetObjectItem(root, "major")->valueint;
    int version_minor = cJSON_GetObjectItem(root, "minor")->valueint;
    int version_patch = cJSON_GetObjectItem(root, "patch")->valueint;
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
    // 下载远程最新版本程序
    unlink(OTA_LOCAL_FILE_PATH);
    int result = ota_http_download(OTA_URL_DOWNLOAD,
                                   OTA_LOCAL_FILE_PATH);
    if (result != 0)
    {
        log_error("下载新版本失败");
        free(json);
        cJSON_Delete(root);
        return -1;
    }
    // 生成本地文件的验证码
    char *sha_local = get_file_sha(OTA_LOCAL_FILE_PATH);
    // 与远程文件验证码比较，如果相同才认可当前文件
    char *sha_remote = cJSON_GetObjectItem(root, "sha1")->valuestring;
    log_debug("本地文件 sha1: %s", sha_local);
    log_debug("远程文件 sha1: %s", sha_remote);
    if (strcmp(sha_local, sha_remote) == 0)
    {
        log_debug("下载文件验证成功");
        free(json);
        free(sha_local);
        cJSON_Delete(root);
    }
    else
    {
        log_error("下载文件验证失败");
        free(json);
        free(sha_local);
        cJSON_Delete(root);
        unlink(OTA_LOCAL_FILE_PATH);
        return -1;
    }
    /*
     * ⚠️ 必须先 sync 再 reboot，顺序不能反、也不能省。
     *
     * reboot(2) 是直接调内核的重启命令，内核的 kernel_restart() 只做
     * 通知/关设备/重启，【不会】同步文件系统。平时的 sync 是 systemd 的
     * 关机流程做的（systemctl reboot → sync → 重启），而这里直接调系统调用，
     * 把整条关机流程绕过去了。
     *
     * 后果：刚下载的新版本还躺在 page cache 里没落盘，重启后就没了 ——
     * 症状正是「下载成功、SHA1 校验通过、重启后版本却没变」，
     * /root/gateway.update 也消失，开机脚本自然找不到它。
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
int ota_version_checkDailyUpdate()
{
    while (1)
    {
        ota_version_checkUpdate();
        log_debug("等待 24 小时后再次检查更新");
        sleep(60 * 60 * 24);
    }
}