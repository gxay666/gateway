#define _GNU_SOURCE
#include "daemon_runner.h"
#include "daemon_sub_process.h"
#include "log/log.h"
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>

static int is_running = 1;
SubProcess *sub_processes[SUB_PROCESS_COUNT];
void stop_handler(int signo)
{
    is_running = 0;
}
/**
 * 守护进程的主程序
 * //1 程序后台化 daemon() + 日志重定向 + pid 文件（前台模式跳过）
 * //2 注册终止信号的处理函数
 * //3 初始化 子进程
 * //4 不断检查启动子进程
 * //5 退出所有子进程
 */
int daemon_runner_start(int foreground)
{
    if (!foreground)
    {
        /*
         * ⚠️ 这里设的级别**只对守护进程自己有效**，管不到子进程 ——
         *    子进程是 fork + execve 出来的新镜像，日志库的静态状态会重置。
         *    真正起作用的那一次在 main.c（按 isatty 判断运行方式）。
         *
         *    保留这一句是为了守护进程自己的日志也安静；
         *    但**别以为改这里就能控制子进程的日志量** —— 部署到板上实测过：
         *    只改这里的话，/root/gateway.log 里照样是 3.6 行/秒的 DEBUG。
         */
        log_set_level(LOG_INFO);

        // 程序进程后台化
        // 参数 1 = 0：把程序主目录改为 /
        // 参数 2 = 1：不关闭标准 fd（下面自己重定向，顺便检查返回值）
        daemon(0, 1);

        // 关闭控制台输入 将日志输出重定向到日志文件
        close(STDIN_FILENO);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        // ⚠️ 这三个 open 靠"返回最小可用 fd"的行为来落到 0/1/2，所以返回值必须检查：
        //    一旦日志文件打不开（比如路径不存在），fd 1/2 会一直保持关闭，
        //    之后所有日志静默丢失，程序看起来还在正常跑 —— 非常难查。
        if (open("/dev/null", O_RDWR) == -1 ||
            open(LOG_FILE, O_CREAT | O_WRONLY | O_APPEND, 0644) == -1 ||
            open(LOG_FILE, O_CREAT | O_WRONLY | O_APPEND, 0644) == -1)
        {
            // 此时 stderr 已经关了，写不了日志，只能直接退出
            _exit(EXIT_FAILURE);
        }

        /*
         * ⚠️ 必须在这里写 pid 文件 —— daemon() 内部 fork 过一次，pid 已经变了。
         *    如果交给 start-stop-daemon 的 -m 去写，它记下的是 fork 前的进程号，
         *    那个进程早就 exit 了，后果是：
         *      · stop() 去杀一个不存在的 pid → 杀不掉
         *      · start() 的防重复判断以为"没在跑" → 又起一个实例
         */
        FILE *pid_file = fopen(PID_FILE, "w");
        if (pid_file != NULL)
        {
            fprintf(pid_file, "%d\n", getpid());
            fclose(pid_file);
        }
        else
        {
            log_error("写 pid 文件失败: %s", PID_FILE);
        }
    }
    else
    {
        /*
         * 前台模式（systemd Type=simple）：
         *   · 不调 daemon()：systemd 要直接看到这个进程；fork 一次它会以为服务结束了
         *   · 不写 pid 文件：systemd 用 cgroup 跟踪，pid 文件是 start-stop-daemon 的机器
         *   · 不重定向 fd：由 unit 的 StandardOutput/StandardError=append: 负责
         *   · 不强制日志级别：main.c 已经按 isatty 判过（终端 → DEBUG，日志文件 → INFO）
         *
         * daemon(0,1) 会 chdir("/")；这里显式做一次，保持路径语义一致。
         * 所有路径宏都是绝对路径，chdir 失败也不影响运行。
         */
        (void)chdir("/");
    }

    // 注册终止信号处理函数
    signal(SIGTERM, stop_handler);
    if (foreground)
    {
        // 前台手跑时 Ctrl+C 也能走正常清理（退出循环 → 杀子进程 → waitpid）
        signal(SIGINT, stop_handler);
    }
    // 初始化子进程
    //
    // 第三个参数是**反复失败时要不要重启整机**。
    // · app    = 1：它是核心功能（Modbus 采集 + 上行）。它起不来 = 网关是死的，
    //          这时候重启是合理的最后手段。
    // · update = 1：保持原有行为（它是 OTA 检查，本就是可选功能，
    //          按新标准它其实也该是不重启的 —— 但那是既有决策，不在本次改动范围）。
    // · ai     = 0：**可选子系统**。模型没部署、librknnrt.so 不在，这类问题
    //          重启一万次也不会好，却会把 Modbus 主链路一起拖死。
    //          （实测：它找不到模型时非零退出，22 秒就能把板子送进重启循环。）
    sub_processes[0] = daemon_sub_process_init(EXE_NAME, "app", 1);
    sub_processes[1] = daemon_sub_process_init(EXE_NAME, "update", 1);
    sub_processes[2] = daemon_sub_process_init(AI_EXE_NAME, NULL, 0);
    // 每隔 2 秒检查并启动子进程
    while (is_running)
    {
        for (int i = 0; i < SUB_PROCESS_COUNT; i++)
        {
            daemon_sub_process_checkStart(sub_processes[i]);
        }
        sleep(2);
    }
    // 退出所有子程序
    for (int i = 0; i < SUB_PROCESS_COUNT; i++)
    {
        daemon_sub_process_exit(sub_processes[i]);
    }
    return 0;
}
