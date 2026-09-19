#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h> // timeval / gettimeofday()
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
