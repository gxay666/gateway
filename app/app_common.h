#if !defined(__APP_COMMON_H__)
#define __APP_COMMON_H__
/**
 * @brief 获取自 1970 年开始的时间戳，以 ms 为单位
 *
 * @return long 时间戳
 */
long app_common_getCurrentTime();

/**
 * @brief 获取单调时钟（毫秒），自开机起算，不受 NTP 校时影响
 *
 * 超时 / 重试 / 周期这类判断必须用它，不要用 getCurrentTime（墙上时钟会被回拨）
 *
 * @return long 单调毫秒数（只有差值有意义）
 */
long app_common_getMonoTimeMs();

/**
 * @brief 字符数组转为对应的十六进制字符串
 * @param chars 字符数组
 * @param chars_len 字符数组长度
 * @return char* 转换生成的十六进制字符串
 */
char *app_common_charsToHexstr(char *chars, int chars_len);

/**
 * @brief 十六进制字符串转为对应的字符数组
 *
 * ⚠️ **输入非法时返回 NULL**（旧版是"照转不误"：非 hex 字符解析失败时
 *    把**未初始化的栈变量**写进结果，奇数长度则悄悄丢掉最后半个字节）。
 *    下行的 id/msg 都经过这里，是**不可信输入**的入口 —— 调用方必须判空。
 *
 * @param hex_str   十六进制字符串（大小写皆可）
 * @param chars_len 非空，成功时写入字节数
 * @return 新分配的字符数组（调用方 free）；输入非法返回 NULL
 */
char *app_common_hexstrToChars(char *hex_str, int *chars_len);

#endif // __APP_COMMON_H__
