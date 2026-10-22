#if !defined(_DAEMON_RUNNER)
#define _DAEMON_RUNNER
/*
 * 守护进程的日志文件。
 * ⚠️ 不要放 /var/log —— 香橙派上它是 zram（内存盘），只有 47MB，
 *    而网关每帧要打 10 行 DEBUG 日志，一帧/秒的话一天就能撑满，
 *    而且掉电就丢。/root 在 SD 卡上，和 OTA 的 .update/.old 也放一起。
 *
 * ⚠️ 三个路径都用 `#if !defined` 包起来，是为了能用 -D 覆盖 ——
 *    和 main.c 那套 DEVICE_FILE / ADDRESS 的覆盖是一个思路。
 *    用途：**不用 root 就能跑守护进程做端到端验证**（默认路径全在 /root 和 /var/run，
 *    非 root 根本写不了，守护进程会直接 _exit）。
 */
#if !defined(LOG_FILE)
#define LOG_FILE "/root/gateway.log"
#endif

/*
 * pid 文件路径（仅后台模式使用；systemd 前台模式不写，靠 cgroup 跟踪）。
 * 由守护进程自己在 daemon() 之后写入（见 daemon_runner.c）；
 * 不能在 fork 之前写 —— 那个 pid 在 daemon() 之后就失效了。
 */
#if !defined(PID_FILE)
#define PID_FILE "/var/run/gateway.pid"
#endif

/*
 * 被守护的子进程个数：app / update / ai
 *
 * ⚠️ 第三个（视觉推理）是一个**独立可执行文件**，不是 gateway 的子命令 ——
 *    理由见 daemon_sub_process.h 里 AI_EXE_NAME 的注释。
 * ⚠️ 它没装的时候守护进程会跳过（不累加失败次数），不会把整机拖进重启循环。
 */
#define SUB_PROCESS_COUNT 3
/**
 * 守护进程的主程序
 *
 * @param foreground 0 = 自己 daemon() 后台化、写 pid、把日志重定向到 LOG_FILE
 *                   （手动调试，或没有 systemd 的 rootfs 自行管理）
 *                   1 = 前台运行，跳过上面三件事，只保留信号处理和巡检循环
 *                   （systemd Type=simple：systemd 负责后台化、日志和重启策略）
 *
 * 无论哪种模式，步骤 3~6 都一样：
 * //3 注册终止信号的处理函数
 * //4 初始化 子进程
 * //5 不断检查启动子进程
 * //6 退出所有子进程
 */
int daemon_runner_start(int foreground);
#endif // _DAEMON_RUNNER
