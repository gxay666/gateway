#include "log/log.h"
#include "cJSON/cJSON.h"
#include "app_common.h"
#include <string.h>
#include <stdlib.h>

/** 帧头里的长度字段是单字节，所以 id / msg 各自最大 255 */
#define APP_MSG_FIELD_MAX 255

/**
* 将字符数组格式的消息数据转换为 json 格式的消息数据
消息数据包含
连接类型：1 代表蓝牙连接
设备 id: "xx"
消息体内容: "abcd"
字符数组格式： 1 2 4 xxabcd
字节 1：连接类型
字节 2：设备 id 长度
字节 3：消息体长度
字节 4~n：设备 id 和消息体
json 格式: {"conn_type": 1, "id": "5858", "msg": "61626364"}
*/
char *app_message_charsToJson(char *chars, int chars_len)
{
    /*
     * 校验一：帧头本身要有 3 字节。
     *
     * 这不是防御性编程，是有真实来源的：app_device.c 里有一条
     * 「没装 post_read 钩子就原样转发」的路径，设备吐出来的**任意字节**
     * 都会被送进这个函数 —— 而那根本不是本帧格式。
     */
    if (chars == NULL || chars_len < 3)
    {
        log_error("报文太短：%d 字节，帧头就要 3 字节", chars_len);
        return NULL;
    }

    /*
     * 校验二：长度字段按**无符号**解释。
     *
     * char 在 aarch64/x86 上是有符号的，报文字节 0xFF 会被读成 -1。于是：
     *   - char msg_chars[msg_len] 变成负长度 VLA —— 未定义行为
     *   - memcpy 的 size_t 参数把 -1 变成 ~1.8e19 —— 直接段错误
     * 长度字段语义上就是「字节数」，本来就该按无符号读。
     */
    int id_len = (unsigned char)chars[1];
    int msg_len = (unsigned char)chars[2];

    /*
     * 校验三：头里声明的长度必须和实际数据自洽。
     *
     * 缺了它，下面两个 memcpy 就越界读 —— 读到的垃圾被 hex 编码后当成
     * 正常数据发给云端，**全程不报任何错**，只是数据是错的。
     * 这种"静默错数据"比崩溃难查得多。
     */
    if (3 + id_len + msg_len > chars_len)
    {
        log_error("报文长度不自洽：帧头声明 id=%d msg=%d（共需 %d 字节），实际只有 %d 字节",
                  id_len, msg_len, 3 + id_len + msg_len, chars_len);
        return NULL;
    }

    // 提取数据
    char connection_type = chars[0];
    // 创建空的 JSON 对象
    cJSON *json = cJSON_CreateObject();
    // 向 JSON 对象中添加连接类型
    cJSON_AddNumberToObject(json, "conn_type", connection_type);
    // 把字符数组拷贝到临时变量中
    // 定长缓冲代替 VLA：长度上限由帧格式定死（单字节 255），
    // 不必让栈指针跟着报文内容走
    char id_chars[APP_MSG_FIELD_MAX + 1];
    char msg_chars[APP_MSG_FIELD_MAX + 1];
    memcpy(id_chars, chars + 3, id_len);
    memcpy(msg_chars, chars + 3 + id_len, msg_len);
    // 把字符数组转换 16 进制的字符串 //sprintf
    char *id_hex_str = app_common_charsToHexstr(id_chars, id_len);
    char *msg_hex_str = app_common_charsToHexstr(msg_chars, msg_len);
    // 填入 json 对象
    cJSON_AddStringToObject(json, "id", id_hex_str);
    cJSON_AddStringToObject(json, "msg", msg_hex_str);
    // 打印出 json 字符串
    char *json_str = cJSON_PrintUnformatted(json);
    // 释放空间
    cJSON_Delete(json);
    free(id_hex_str);
    free(msg_hex_str);
    return json_str;
}

/**
 * @brief JSON 消息 → 帧格式的字节数组（`[conn_type][id_len][msg_len][id][msg]`）
 *
 * ⚠️ **json 是从网络上来的，一个字节都不能信。**
 *
 * 旧实现有三处"信任输入"的地方，任何一条都可以用**一条 MQTT 消息**打崩进程：
 *
 *   1. 三个 `cJSON_GetObjectItem` 的结果**不判空就解引用** —— 云端发一个 `{}`，
 *      第一行 `conn_type_json->valueint` 就是空指针解引用（段错误）。
 *      字段在、但类型不对（`"id":123`）同样致命：`valuestring` 是 NULL，
 *      一路传到 `strlen()`。
 *   2. **成功路径从不 `cJSON_Delete`** —— 每条下行漏一整棵 cJSON 树。
 *      这是最阴的一处：不崩、不报错，只是内存一直涨，
 *      在"跑几个月没人管"的现场设备上才发作。
 *   3. 长度字段**不校验上限**：帧头两个长度字段各是**单字节**，
 *      而 id 的十六进制串只要能超过 510 个字符，id_len 就会 > 255 ——
 *      `chars_buff[1] = id_len` 悄悄截断，memcpy 却按真实长度拷贝，
 *      **帧头开始撒谎**，收端按帧头解析会读到错位的数据。
 *      组帧那边（app_message_buildFrame）一直有这个校验，这边漏了。
 *
 * 校验失败一律返回 -1（调用方按"这条下行不要了"处理），
 * 并且**所有路径都会走到 done 统一释放**。
 *
 * @param json       NUL 结尾的 JSON 字符串
 * @param chars_buff 输出缓冲
 * @param buff_len  输出缓冲大小
 * @return 写入的帧长度；非法输入返回 -1
 */
int app_message_jsonToChars(char *json, char *chars_buff, int buff_len)
{
    cJSON *json_obj = NULL;
    const cJSON *conn_type_json;
    const cJSON *id_json;
    const cJSON *msg_json;
    char *id_chars = NULL;
    char *msg_chars = NULL;
    int id_len = 0;
    int msg_len = 0;
    int len = -1; /* 只有走到底才会被赋值成真实长度 */

    if (json == NULL || chars_buff == NULL || buff_len <= 0)
    {
        return -1;
    }

    json_obj = cJSON_Parse(json);
    if (json_obj == NULL)
    {
        log_error("json 解析失败");
        return -1; /* 这里没分配任何东西，可以直接返回 */
    }

    conn_type_json = cJSON_GetObjectItem(json_obj, "conn_type");
    id_json = cJSON_GetObjectItem(json_obj, "id");
    msg_json = cJSON_GetObjectItem(json_obj, "msg");

    /* 三个字段缺一不可，且类型要对 —— 云端发 {} 就停在这 */
    if (!cJSON_IsNumber(conn_type_json) ||
        !cJSON_IsString(id_json) || id_json->valuestring == NULL ||
        !cJSON_IsString(msg_json) || msg_json->valuestring == NULL)
    {
        log_error("下行 JSON 字段缺失或类型不对（需要 conn_type:int / id:str / msg:str）");
        goto done;
    }
    if (conn_type_json->valueint < 0 || conn_type_json->valueint > 255)
    {
        log_error("conn_type 超出单字节范围：%d", conn_type_json->valueint);
        goto done;
    }

    /* 十六进制校验（含非 hex 字符、奇数长度）都在这个函数里，失败返回 NULL */
    id_chars = app_common_hexstrToChars(id_json->valuestring, &id_len);
    if (id_chars == NULL)
    {
        log_error("id 不是合法的十六进制串：\"%s\"", id_json->valuestring);
        goto done;
    }
    msg_chars = app_common_hexstrToChars(msg_json->valuestring, &msg_len);
    if (msg_chars == NULL)
    {
        log_error("msg 不是合法的十六进制串：\"%s\"", msg_json->valuestring);
        goto done;
    }

    /* 帧头两个长度字段各占一个字节 —— 超了宁可拒绝，不能截断（见函数头注释第 3 条） */
    if (id_len > APP_MSG_FIELD_MAX || msg_len > APP_MSG_FIELD_MAX)
    {
        log_error("字段过长：id=%d msg=%d，单字节长度字段装不下（上限 %d）",
                  id_len, msg_len, APP_MSG_FIELD_MAX);
        goto done;
    }

    len = 3 + id_len + msg_len;
    if (len > buff_len)
    {
        log_error("数据的长度超过缓冲区大小");
        len = -1;
        goto done;
    }

    // 最终组成字符数组
    chars_buff[0] = (char)conn_type_json->valueint;
    chars_buff[1] = (char)id_len;
    chars_buff[2] = (char)msg_len;
    memcpy(chars_buff + 3, id_chars, (size_t)id_len);
    memcpy(chars_buff + 3 + id_len, msg_chars, (size_t)msg_len);

done:
    // 所有路径共用一个出口：**成功也要 Delete**，否则每条下行漏一棵树
    free(id_chars);
    free(msg_chars);
    cJSON_Delete(json_obj);
    return len;
}

int app_message_buildFrame(unsigned char conn_type,
                           const unsigned char *id, int id_len,
                           const char *text, int text_len,
                           char *out, int out_cap)
{
    int total;

    if (out == NULL || out_cap <= 0)
    {
        return -1;
    }
    /* 长度字段是单字节，超了就装不进去（不是"截断"能糊过去的事） */
    if (id_len < 0 || id_len > APP_MSG_FIELD_MAX ||
        text_len < 0 || text_len > APP_MSG_FIELD_MAX)
    {
        log_error("组帧失败：id_len=%d text_len=%d，单字节长度字段装不下", id_len, text_len);
        return -1;
    }
    if ((id == NULL && id_len > 0) || (text == NULL && text_len > 0))
    {
        return -1;
    }

    total = 3 + id_len + text_len;
    if (total > out_cap)
    {
        /* 调用方给足缓冲就行，不在这里截断 —— 截断出来的帧头长度字段
           与实际内容不符，charsToJson 会直接判"长度不自洽"丢掉整帧 */
        log_error("组帧失败：需要 %d 字节，缓冲只有 %d", total, out_cap);
        return -1;
    }

    out[0] = (char)conn_type;
    out[1] = (char)(unsigned char)id_len;
    out[2] = (char)(unsigned char)text_len;
    if (id_len > 0)
    {
        memcpy(out + 3, id, (size_t)id_len);
    }
    if (text_len > 0)
    {
        memcpy(out + 3 + id_len, text, (size_t)text_len);
    }
    return total;
}