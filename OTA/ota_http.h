#if !defined(__OTA_HTTP_H)
#define __OTA_HTTP_H
/*
 * OTA 服务端地址。跑在 Windows 主机上（板子和主机都连手机热点 192.168.63.x）。
 * ⚠️ 服务端不能放在你这台 Linux VM 里 —— 板子够不到 VMware NAT 后面的地址。
 */
#define OTA_URL_FILEINFO "http://192.168.63.181:8000/fileinfo.json"
#define OTA_URL_DOWNLOAD "http://192.168.63.181:8000/download/gateway"

/*
 * 新版本下载到哪。
 * ⚠️ 必须和 Init/S99gateway 的 OTA_PATH 一致 —— 程序无法替换正在运行的自己
 *    （文件被占用），所以这里只负责下载，真正的替换是重启后由启动脚本做的。
 */
#define OTA_LOCAL_FILE_PATH "/root/gateway.update"
/**
 * 访问 url，获取 json 数据
 */
char *ota_http_getJson(char *url);
/**
 * 访问 url, 下载文件到指定位置
 */
int ota_http_download(char *url, char *filename);
#endif // __OTA_HTTP_H