#if !defined(DAEMON_SUB_PROCESS_H)
#define DAEMON_SUB_PROCESS_H
#include <sys/types.h>
#define MAX_FAIL_COUNT 10
/*
 * 主程序路径。⚠️ 必须和 Init/gateway.service 的 ExecStart、以及
 * Init/gateway-fw-swap.sh 的 EXE_PATH 一致 —— OTA 替换的就是这个文件。
 * 用 argv[1] 分发子命令：app / update / ota / version / daemon
 *
 * ⚠️ 用 `#if !defined` 包着，可以用 -D 覆盖 ——
 *    和 DEVICE_FILE / ADDRESS 一样，为了**不用 root 就能做端到端验证**
 *    （默认路径要写 /usr/bin，非 root 装不进去）。
 */
#if !defined(EXE_NAME)
#define EXE_NAME "/usr/bin/gateway"
#endif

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
 *    这条保护很重要：没有它的话 execve 失败会让主循环每 2 秒记一次失败，
 *    11 次之后 reboot() —— 一个可选组件没装就能把板子拖进重启循环。
 */
#if !defined(AI_EXE_NAME)
#define AI_EXE_NAME "/usr/bin/gateway-ai"
#endif

// 被守护的子进程信息结构体
typedef struct
{
    pid_t pid;             // 子进程的 pid
    const char *exe_path;  // 可执行文件的绝对路径
    const char *cmd_param; // 子命令参数 app|update；直接跑可执行文件时为 NULL
    int fail_count;        // 失败(非正常退出)的次数

    /*
     * 反复失败时，要不要把**整机**重启？
     *
     * ⚠️ `reboot()` 的意义是「**系统卡死了**，重启能恢复」——比如 USB 子
     *    系统被卡住、内核网络栈出问题。对「某个组件没部署好」这类
     *    **配置/部署问题**，重启一万次也不会好，却会把 Modbus 采集主链路
     *    一起拖死 —— 那是这个网关存在的理由。
     *
     * 所以只有**核心功能**（app）配 true。视觉推理是可选子系统：
     * 它起不来时应当被记录、被告警，而不是把整机重启掉。
     *
     * 这一条是被实测逼出来的：`gateway-ai` 找不到模型文件时非零退出，
     * 守护进程每 2 秒重启它一次 —— **22 秒就能把板子送进重启循环**。
     * 而 gateway-ai 起不来的典型原因（模型没部署、librknnrt.so 不在）
     * 恰恰都是重启修不好的 —— 也正是「AI 独立成进程」本来要防的场景。
     */
    int reboot_on_failure;
} SubProcess;

/**
 * 初始化子进程
 * @param exe_path         可执行文件的绝对路径
 * @param cmd_param        子命令参数；传 NULL 表示直接跑这个可执行文件（AI 进程就是这样）
 * @param reboot_on_failure 反复失败时是否重启整机；只有核心功能（app）该传 1
 */
SubProcess *daemon_sub_process_init(const char *exe_path, const char *cmd_param,
                                    int reboot_on_failure);

/**
 * 查检并启动子进程
 */
int daemon_sub_process_checkStart(SubProcess *sub_process);

/**
 * 结束子进程
 */
void daemon_sub_process_exit(SubProcess *sub_process);
#endif // DAEMON_SUB_PROCESS_H