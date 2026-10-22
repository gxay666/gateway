#define _GNU_SOURCE
#include "daemon_sub_process.h"
#include <stdio.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <sys/reboot.h>
#include <signal.h>
#include <time.h>
#include "log/log.h"

/** 单调钟（毫秒）。守护进程不该依赖 app 层的 app_common，这里自己取一份。 */
static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1000000.0;
}

/**
 * 初始化子进程
 */
SubProcess *daemon_sub_process_init(const char *exe_path, const char *cmd_param,
                                    int reboot_on_failure)
{
    SubProcess *sub_process = malloc(sizeof(SubProcess));
    sub_process->exe_path = exe_path;
    sub_process->cmd_param = cmd_param;
    sub_process->pid = -1;
    sub_process->fail_count = 0;
    sub_process->reboot_on_failure = reboot_on_failure;
    return sub_process;
}

/**
 * 查检并启动子进程
 */
int daemon_sub_process_checkStart(SubProcess *sub_process)
{
    int exit_status = 0;
    // 检查子进程的情况
    // 已启动过，且当前还活着
    if (sub_process->pid > 0 && waitpid(sub_process->pid, &exit_status,
                                        WNOHANG) == 0)
    {
        return 0; // 子进程正在运行中，无需处理
    }
    // 已启动过，但当前已经挂了
    // 如果是异常挂掉，失败次数加 1，达到阈值则重启
    if (exit_status != 0)
    {
        sub_process->fail_count++;
        if (sub_process->fail_count > MAX_FAIL_COUNT)
        {
            if (sub_process->reboot_on_failure)
            {
                log_error("主程序 %s 异常退出次数太多，重启系统", sub_process->exe_path);
                reboot(RB_AUTOBOOT);
            }
            /*
             * ⚠️ 可选子系统（视觉推理）不重启整机 —— 只记日志。
             *
             * 理由见头文件里 reboot_on_failure 的注释：重启修不好「配置没做对」，
             * 却会把 Modbus 采集主链路一起拖死。这类问题该被看到、被告警，
             * 而不是把整机重启掉。
             *
             * 日志限流 60 秒一次 —— 每 2 秒刷一行会把日志淹掉，
             * 真正有用的信息反而被埋了。
             */
            else
            {
                static double last_err_ms = 0;
                double now = now_ms();
                if (now - last_err_ms > 60000.0)
                {
                    log_error("子进程 %s 已连续异常退出 %d 次，跳过重启（需要人工介入："
                              "多半是模型/依赖没部署好）",
                              sub_process->exe_path, sub_process->fail_count);
                    last_err_ms = now;
                }
            }
        }
    }

    /*
     * ⚠️⚠️ 可执行文件不存在时，**绝不能**往下走 fork/exec。
     *
     * fork 出来的子进程 execve 失败会立刻以非零退出，主循环每 2 秒重试一次，
     * 11 次之后就是 reboot() —— 也就是说「某个可选组件没装」会把整机
     * 拖进**重启循环**，而且看门狗日志里只有一句「异常退出次数太多」，
     * 根本指不到真正的原因。
     *
     * 所以这里先探一下：不存在就只记日志、**不累加 fail_count**。
     * （日志限流 60 秒一次 —— 每 2 秒刷一行会把日志淹掉。）
     */
    if (access(sub_process->exe_path, X_OK) != 0)
    {
        static double last_warn_ms = 0;
        double now = now_ms();
        if (now - last_warn_ms > 60000.0)
        {
            log_warn("子进程 %s 不存在或不可执行，跳过（不会计入失败次数）",
                     sub_process->exe_path);
            last_warn_ms = now;
        }
        sub_process->pid = -1;
        return -1;
    }

    // 未启动过或未达到异常退出的阈值，则启动子进程
    sub_process->pid = fork();
    if (sub_process->pid == 0)
    {
        // 子进程。cmd_param 为 NULL 时 argv 只有程序名本身 ——
        // AI 进程是独立可执行文件，不需要子命令参数。
        char *argv[3] = {(char *)sub_process->exe_path,
                         (char *)sub_process->cmd_param, NULL};
        execve(sub_process->exe_path, argv, NULL);
        log_error("执行 %s 失败", sub_process->exe_path);
        _exit(EXIT_FAILURE);
    }
    return 0;
}

/**
 * 结束子进程
 */
void daemon_sub_process_exit(SubProcess *sub_process)
{
    /*
     * ⚠️ pid == -1 表示“从未成功启动”（典型场景：gateway-ai 不存在，
     *    checkStart 直接跳过）。此时绝不能调 kill/waitpid：
     *      · kill(-1, SIGTERM) 在 Linux 上会向**所有有权限的进程**广播
     *        （内核只跳过 pid 1 和调用者自己）——守护进程是 root，等于
     *        给整机发 SIGTERM；
     *      · waitpid(-1, ...) 会回收任意一个子进程，可能把 app 的 pid 抢走。
     */
    if (sub_process->pid > 0)
    {
        // kill 子进程，并发送 SIGTERM 信号
        kill(sub_process->pid, SIGTERM);
        // 等待子进程结束
        waitpid(sub_process->pid, NULL, 0);
    }
    // 释放内存
    free(sub_process);
}