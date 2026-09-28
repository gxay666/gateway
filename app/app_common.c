#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h> // timeval / gettimeofday()
#include <time.h>     // timespec / clock_gettime()
/**
 * 获取当前时间戳（毫秒级）
 * @return 返回当前时间的毫秒时间戳
 */
long app_common_getCurrentTime()
{
    struct timeval tv; // 定义时间结构体变量，用于存储时间信息
    // 获取当前时间，填充到tv结构体中
    gettimeofday(&tv, NULL);
    // 将秒和微秒转换为毫秒并返回
    // tv_sec: 存储自Epoch以来的秒数
    // tv_usec: 存储微秒数（1秒 = 1000000微秒）
    return tv.tv_sec * 1000 + tv.tv_usec / 1000;
    // tv_sec: 秒 tv_usec:微秒
}

/**
 * 获取单调时钟（毫秒级，自开机起算）
 *
 * 和 getCurrentTime 的区别：这个用 CLOCK_MONOTONIC，不受 NTP 校时、手动改时间、
 * OTA 改时间的影响，永远只增不减。
 *
 * 凡是「超时 / 重试 / 周期」这类判断都必须用它。用墙上时钟的后果不是算错几毫秒，
 * 而是：开机时 NTP 把时间往回拨，`now >= deadline` 就可能长时间不成立 ——
 * 状态机静默卡死在「等待响应」，且永远不报超时，日志里一片安静。
 *
 * @return 单调毫秒数（只保证差值有意义，绝对值无意义）
 */
long app_common_getMonoTimeMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/**
 * @brief 十六进制字符串转换为对应的字符数组
 * @param hex_str 十六进制字符串
 * @param chars_len 接收字符数组长度的指针
 * @return char* 转换生生成的字符数组
 */
char *app_common_hexstrToChars(char *hex_str, int *chars_len)
{
    int hex_len = strlen(hex_str);
    *chars_len = hex_len / 2;

    char *chars = (char *)malloc(*chars_len + 1);
    if (chars == NULL)
        return NULL;

    for (int i = 0; i < hex_len - 1; i += 2)
    {
        unsigned int tmp;
        sscanf(hex_str + i, "%02X", &tmp);
        chars[i / 2] = (char)tmp;
    }

    chars[*chars_len] = '\0';
    return chars;
}

/**
 * @brief 字符数组转换为十六进制字符串
 * @param chars 字符数组
 * @param chars_len 字符数组长度
 * @return char* 转换生成的十六进制字符串
 */
char *app_common_charsToHexstr(char *chars, int chars_len)
{
    char *hex_str = (char *)malloc(chars_len * 2 + 1);
    if (hex_str == NULL)
        return NULL;

    for (int i = 0; i < chars_len; i++)
    {
        sprintf(hex_str + i * 2, "%02X", (unsigned char)chars[i]);
    }

    hex_str[chars_len * 2] = '\0';
    return hex_str;
}
