#if !defined(__OTA_HTTP_H)
#define __OTA_HTTP_H
/*
 * OTA 服务端地址。跑在 Windows 主机上（板子和主机都连手机热点 192.168.63.x）。
 * ⚠️ 服务端不能放在你这台 Linux VM 里 —— 板子够不到 VMware NAT 后面的地址。
 */
#define OTA_URL_FILEINFO "http://192.168.63.181:8000/fileinfo.json"
#define OTA_URL_DOWNLOAD "http://192.168.63.181:8000/download/gateway"
#define OTA_URL_DOWNLOAD_AI "http://192.168.63.181:8000/download/gateway-ai"

/*
 * 下载暂存位置。
 * ⚠️ 程序无法替换正在运行的自己（文件被占用），所以这里只负责下载；
 *    真正的替换是重启后由 Init/gateway-fw-swap.sh 做的。
 *
 * 两个二进制先写 .part，全部校验通过后才落到 /root 下的 *.update 并写清单。
 * 最终路径沿用旧名字：旧版 fw-swap 只认 /root/gateway.update，至少能换掉
 * gateway，不会出现“下载成功但什么都没换”的空转；新版 fw-swap 按清单
 * 一次换两个，保证不会出现“gateway 换了、gateway-ai 没换”的半套版本。
 */
#define OTA_GW_PART_PATH       "/root/gateway.update.part"
#define OTA_AI_PART_PATH       "/root/gateway-ai.update.part"
#define OTA_MANIFEST_PATH      "/root/gateway.update.manifest"

/* 旧版单文件流程的落点：没有清单时 fw-swap 仍按它换装，保持兼容。 */
#define OTA_LOCAL_FILE_PATH    "/root/gateway.update"
#define OTA_AI_LOCAL_FILE_PATH "/root/gateway-ai.update"
/**
 * 访问 url，获取 json 数据
 */
char *ota_http_getJson(const char *url);
/**
 * 访问 url, 下载文件到指定位置
 */
int ota_http_download(const char *url, const char *filename);
#endif // __OTA_HTTP_H