#if !defined(DAEMON_SUB_PROCESS_H)
#define DAEMON_SUB_PROCESS_H
#include <sys/types.h>
#define MAX_FAIL_COUNT 10
/*
 * 主程序路径。⚠️ 必须和 Init/S99gateway 的 EXE_PATH 一致 ——
 * OTA 替换的就是这个文件。
 * 用 argv[1] 分发子命令：app / update / ota / version / daemon
 */
#define EXE_NAME "/usr/bin/gateway"

/*
 * 视觉推理进程。**独立可执行文件，不是 gateway 的子命令**。
 *
 * 为什么单独编一个：方案里「AI 独立成进程」的理由是「librknnrt.so 缺失时
 * 不影响 app/ota/version」。如果做成同一个 gateway 二进制加个 argv 分支，
 * 那 -lrknnrt 是链在一起的 —— 动态依赖问题原样存在，只解决了崩溃/OOM 隔离。
 * 独立文件之后，.so 缺失只影响本进程自己。
 *
 * ⚠️ 这个文件**可以不存在**（比如还没部署、或者装到了别的路径）。
 *    checkStart 里对这种情况有专门的保护，见那边的注释。
 */
#define AI_EXE_NAME "/usr/bin/gateway-ai"

// 被守护的子进程信息结构体
typedef struct
{
    pid_t pid;             // 子进程的 pid
    const char *exe_path;  // 可执行文件的绝对路径
    const char *cmd_param; // 子命令参数 app|update；直接跑可执行文件时为 NULL
    int fail_count;        // 失败(非正常退出)的次数
} SubProcess;

/**
 * 初始化子进程
 * @param exe_path   可执行文件的绝对路径
 * @param cmd_param  子命令参数；传 NULL 表示直接跑这个可执行文件（AI 进程就是这样）
 */
SubProcess *daemon_sub_process_init(const char *exe_path, const char *cmd_param);

/**
 * 查检并启动子进程
 */
int daemon_sub_process_checkStart(SubProcess *sub_process);

/**
 * 结束子进程
 */
void daemon_sub_process_exit(SubProcess *sub_process);
#endif // DAEMON_SUB_PROCESS_H