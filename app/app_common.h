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
 * @param hex_str 十六进制字符串
 * @param chars_len 接收生成的字符数组长度的指针
 * @return char* 转换生成的字符数组
 */
char *app_common_hexstrToChars(char *hex_str, int *chars_len);

#endif // __APP_COMMON_H__
