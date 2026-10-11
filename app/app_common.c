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

/** 单个十六进制字符 → 数值；不是十六进制返回 -1 */
static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

/**
 * @brief 十六进制字符串转换为对应的字符数组
 *
 * ⚠️ **输入是不可信的**（下行的 id/msg 都经这里），所以三条都必须拒：
 *   · 非十六进制字符 —— 旧实现用 `sscanf(..., "%02X", &tmp)` 且**不看返回值**，
 *     解析失败时 `tmp` 是**未初始化**的栈变量，直接写进结果数组。
 *     更隐蔽的是 `"1z"`：`%02X` 会匹配上那个 `1` 并返回 1，
 *     于是"校验通过"却只吃了一半。所以这里不用 sscanf，自己逐字符判。
 *   · 奇数长度 —— 旧实现 `hex_len / 2` 把最后半个字节**悄悄丢掉**，
 *     现场表现是"消息莫名短了一个字节"，而不是报错。
 *   · NULL / 空指针。
 *
 * @param hex_str 十六进制字符串（大小写皆可）
 * @param chars_len 非空，成功时写入字节数；失败时不保证被赋值
 * @return 新分配的字符数组（调用方 free）；**输入非法返回 NULL**
 */
char *app_common_hexstrToChars(char *hex_str, int *chars_len)
{
    int hex_len;
    int i;
    char *chars;

    if (hex_str == NULL || chars_len == NULL)
    {
        return NULL;
    }
    hex_len = (int)strlen(hex_str);
    if ((hex_len % 2) != 0)
    {
        return NULL;
    }

    chars = (char *)malloc((size_t)(hex_len / 2) + 1);
    if (chars == NULL)
    {
        return NULL;
    }

    for (i = 0; i < hex_len; i += 2)
    {
        int hi = hex_nibble(hex_str[i]);
        int lo = hex_nibble(hex_str[i + 1]);

        if (hi < 0 || lo < 0)
        {
            free(chars); /* 已经分配了就别漏出去 */
            return NULL;
        }
        chars[i / 2] = (char)((hi << 4) | lo);
    }

    chars[hex_len / 2] = '\0';
    *chars_len = hex_len / 2;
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
