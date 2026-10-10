#include "log/log.h"
#include <string.h>
#include <unistd.h>
#include "app_runner.h"
#include "ota_version.h"
#include "daemon_runner.h"
int main(int argc, char const *argv[])
{
    /*
     * 日志级别跟着**运行方式**走：
     *   · 前台跑（stdout 连着终端）→ DEBUG，方便调试
     *   · 守护态（stdout 已被重定向到日志文件）→ INFO
     *
     * ⚠️ 为什么必须在这里设，而不能只在 daemon_runner 里设：
     *    守护进程用 `fork` + `execve` 拉起子进程，子进程是**全新的进程镜像** ——
     *    日志库的静态状态（级别、回调）被重置成默认值，在守护进程里调过的
     *    `log_set_level` **传不下去**。
     *
     *    这个是实测发现的：部署到板上之后 `/root/gateway.log` 里满是
     *    `app_modbus` / `app_device` 的 DEBUG，约 3.6 行/秒（≈19 MB/天，
     *    写在 SD 卡上），而真正有用的 INFO（比如 AI 那行帧率心跳）
     *    被彻底淹没 —— 恰恰是 daemon_runner.c 那段注释想避免的情况。
     *
     * 判据用 `isatty(STDOUT_FILENO)`：守护态下 stdout 被重定向到日志文件，
     * 不是终端；前台直接跑时就是终端。语义正好是「有没有人能当场看调试输出」。
     */
    log_set_level(isatty(STDOUT_FILENO) ? LOG_DEBUG : LOG_INFO);

    if (argc == 1)
    {
        log_error("至少要有一个参数");
        return -1;
    }
    // 判断是否是 app => 运行 app 模块
    if (strcmp(argv[1], "app") == 0)
    {
        app_runner_run();
    }
    else if (strcmp(argv[1], "ota") == 0)
    {
        ota_version_checkUpdate();
    }
    else if (strcmp(argv[1], "daemon") == 0)
    {
        daemon_runner_start();
    }
    else if (strcmp(argv[1], "update") == 0)
    {
        ota_version_checkDailyUpdate();
    }
    else if (strcmp(argv[1], "version") == 0)
    {
        ota_version_printVersion();
    }
    else
    {
        log_debug("请输入参数:(app|daemon|ota|version|update)");
    }
    return 0;
}
