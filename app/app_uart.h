#ifndef _APP_UART_H_
#define _APP_UART_H_

#include "app_device.h"

/*
 * uart 串口设备初始化
 */
int app_uart_init(Device *device);
/*
 * 读后处理：把字节流切成一条条字符数组消息
 * 返回 >0 消息长度，0 数据不完整（等下一批），-1 出错
 */
int app_uart_postRead(char *data, int len);
/*
 * 写前处理：把字符数组消息组帧成下游设备认的格式
 * 返回 >0 帧长，-1 出错
 */
int app_uart_preWrite(char *data, int len);
/*
 * 清空分帧状态（残留的半包）
 */
void app_uart_reset(void);

#endif /* _APP_UART_H_ */
