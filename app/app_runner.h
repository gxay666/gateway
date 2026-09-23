#if !defined(_APP_RUNNER)
#define _APP_RUNNER
/*
 * 下游设备所在的串口节点。
 * 板子：香橙派 3B 的 uart3-m0（40pin 的 28 脚 TX / 27 脚 RX）
 * ⚠️ 必须用 #ifndef 包住，否则 make 时的 -DDEVICE_FILE=... 会被这里覆盖且静默失效
 */
#ifndef DEVICE_FILE
#define DEVICE_FILE "/dev/ttyS3"
#endif
int app_runner_run();
#endif // _APP_RUNNER