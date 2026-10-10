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
 * pid 文件路径。⚠️ 必须和 Init/S99gateway 的 PID_PATH 一致。
 * 由守护进程自己在 daemon() 之后写入（见 daemon_runner.c），
 * 不是 start-stop-daemon 写的 —— 后者记下的 pid 在 daemon() fork 之后就失效了。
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
 * //1 程序后台化 daemon()
 * //2 重定向日志 把控制台的日志 重定向到日志文件
 * //3 注册终止信号的处理函数
 * //4 初始化 子进程
 * //5 不断检查启动子进程
 * //6 退出所有子进程
 */
int daemon_runner_start();
#endif // _DAEMON_RUNNER