#if !defined(_APP_MESSAGE)
#define _APP_MESSAGE
/**
 * @brief 将字符数组格式的消息数据转换为 json 格式的消息数据
 * @param chars 字符数组格式的消息数据
 * @param chars_len 字符数组长度
 * @return json 格式的消息数据
 *
 */
char *app_message_charsToJson(char *chars, int chars_len);
/**
 * @brief 将 json 格式的消息数据转换为字符数组格式的消息数据
 * @param json json 格式的消息数据
 * @param chars_buff 用来存储字符数组格式的消息数据的容器（空）
 * @return 生成的字符数组的数据长度
 */
int app_message_jsonToChars(char *json, char *chars_buff, int buff_len);

/**
 * @brief 组上行帧：[conn_type][id_len][msg_len][id...][text...]
 *
 * 与 app_message_charsToJson 是同一套帧格式的两端 —— 这里组帧、那里转 JSON。
 * 之前这段是 app_modbus.c 的 send_up() 手写的；阶段 4 的视觉（conn_type 4）/
 * 融合（conn_type 5）结论要走同一条上行，所以抽成公共的纯函数。
 *
 * ⚠️ 长度字段是**单字节**，id 与 text 各自上限 255；整帧还要装得进
 *    app_buffer 的单条消息上限（APP_BUFFER_MAX_MESSAGE）。
 *
 * @param conn_type 连接类型（1 蓝牙 / 3 Modbus / 4 视觉 / 5 融合）
 * @param id        设备 id 字节；id_len 为 0 时可为 NULL
 * @param id_len    0~255
 * @param text      正文（不带结束符，按 text_len 算）
 * @param text_len  0~255
 * @param out       输出缓冲
 * @param out_cap   容量，需 >= 3 + id_len + text_len
 * @return int 帧长；-1 = 参数非法或缓冲不足
 */
int app_message_buildFrame(unsigned char conn_type,
                           const unsigned char *id, int id_len,
                           const char *text, int text_len,
                           char *out, int out_cap);

#endif // _APP_MESSAGE