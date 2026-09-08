# Gateway 项目 Commit API 总结

> 按提交时间顺序（最旧→最新），记录每次 `git commit` 新增的代码 API。
> 仅列出**对外暴露的公共 API**（函数声明、结构体/类型定义、宏），不包含 `main()` 和 `static` 内部函数。

---

## 1. `74bb116` — 初始化项目

**新增文件:** `Test/make_test/hello.h`, `Test/make_test/hello.c`, `Test/make_test/main.c`

### 新增函数

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `void` | `hello(void)` | 打印 "Hello, world!" 到 stdout |

---

## 2. `425899c` — 添加 README

无新增 C/H 文件。仅添加 `README.md`。

---

## 3. `38b4258` — log_test（rxi/log.c 日志库）

**新增文件:** `Thirdparty/log/log.h`, `Thirdparty/log/log.c`

### 新增结构体/类型

```c
typedef struct {
    va_list ap;
    const char *fmt;
    const char *file;
    struct tm *time;
    void *udata;
    int line;
    int level;
} log_Event;

typedef void (*log_LogFn)(log_Event *ev);
typedef void (*log_LockFn)(bool lock, void *udata);

enum { LOG_TRACE, LOG_DEBUG, LOG_INFO, LOG_WARN, LOG_ERROR, LOG_FATAL };
```

### 新增宏

```c
#define LOG_VERSION "0.1.0"
#define log_trace(...) log_log(LOG_TRACE, __FILE__, __LINE__, __VA_ARGS__)
#define log_debug(...) log_log(LOG_DEBUG, __FILE__, __LINE__, __VA_ARGS__)
#define log_info(...)  log_log(LOG_INFO,  __FILE__, __LINE__, __VA_ARGS__)
#define log_warn(...)  log_log(LOG_WARN,  __FILE__, __LINE__, __VA_ARGS__)
#define log_error(...) log_log(LOG_ERROR, __FILE__, __LINE__, __VA_ARGS__)
#define log_fatal(...) log_log(LOG_FATAL, __FILE__, __LINE__, __VA_ARGS__)
```

### 新增函数

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `const char*` | `log_level_string(int level)` | 返回日志级别对应的可读名称 |
| `void` | `log_set_lock(log_LockFn fn, void *udata)` | 设置线程安全锁回调 |
| `void` | `log_set_level(int level)` | 设置最低日志级别阈值 |
| `void` | `log_set_quiet(bool enable)` | 启用/静默 stderr 输出 |
| `int` | `log_add_callback(log_LogFn fn, void *udata, int level)` | 注册自定义日志输出回调 |
| `int` | `log_add_fp(FILE *fp, int level)` | 注册 FILE 流作为日志输出目标 |
| `void` | `log_log(int level, const char *file, int line, const char *fmt, ...)` | 核心日志输出函数 |

---

## 4. `516f9cc` — cJSON_test（cJSON v1.7.17 库）

**新增文件:** `Thirdparty/cJSON/cJSON.h`, `Thirdparty/cJSON/cJSON.c`

### 新增结构体/类型

```c
typedef struct cJSON {
    struct cJSON *next, *prev;
    struct cJSON *child;
    int type;
    char *valuestring;
    int valueint;
    double valuedouble;
    char *string;
} cJSON;

typedef struct cJSON_Hooks {
    void *(CJSON_CDECL *malloc_fn)(size_t sz);
    void (CJSON_CDECL *free_fn)(void *ptr);
} cJSON_Hooks;

typedef int cJSON_bool;

#define cJSON_Invalid (0)
#define cJSON_False  (1 << 0)
#define cJSON_True   (1 << 1)
#define cJSON_NULL   (1 << 2)
#define cJSON_Number (1 << 3)
#define cJSON_String (1 << 4)
#define cJSON_Array  (1 << 5)
#define cJSON_Object (1 << 6)
#define cJSON_Raw    (1 << 7)
```

### 新增函数（按类别）

**版本与初始化:**

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `const char*` | `cJSON_Version(void)` | 返回库版本字符串 |
| `void` | `cJSON_InitHooks(cJSON_Hooks* hooks)` | 设置自定义内存分配函数 |

**JSON 解析:**

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `cJSON*` | `cJSON_Parse(const char *value)` | 解析 JSON 字符串为 cJSON 树 |
| `cJSON*` | `cJSON_ParseWithLength(const char *value, size_t buffer_length)` | 解析指定长度的 JSON 缓冲区 |
| `cJSON*` | `cJSON_ParseWithOpts(const char *value, const char **return_parse_end, cJSON_bool require_null_terminated)` | 带选项解析 JSON |
| `cJSON*` | `cJSON_ParseWithLengthOpts(const char *value, size_t buffer_length, const char **return_parse_end, cJSON_bool require_null_terminated)` | 带长度和选项的解析 |
| `const char*` | `cJSON_GetErrorPtr(void)` | 返回解析失败时的错误位置指针 |

**JSON 渲染/打印:**

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `char*` | `cJSON_Print(const cJSON *item)` | 格式化打印 cJSON 为字符串 |
| `char*` | `cJSON_PrintUnformatted(const cJSON *item)` | 紧凑打印（无格式） |
| `char*` | `cJSON_PrintBuffered(const cJSON *item, int prebuffer, cJSON_bool fmt)` | 带预估缓冲区大小的打印 |
| `cJSON_bool` | `cJSON_PrintPreallocated(cJSON *item, char *buffer, const int length, const cJSON_bool format)` | 打印到预分配缓冲区 |
| `void` | `cJSON_Delete(cJSON *item)` | 递归释放 cJSON 树 |
| `void` | `cJSON_Minify(char *json)` | 原地移除 JSON 字符串中的空白字符 |

**数组/对象遍历:**

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `int` | `cJSON_GetArraySize(const cJSON *array)` | 返回数组/对象条目数 |
| `cJSON*` | `cJSON_GetArrayItem(const cJSON *array, int index)` | 按索引获取数组元素 |
| `cJSON*` | `cJSON_GetObjectItem(const cJSON * const object, const char * const string)` | 按 key 获取对象条目（不区分大小写） |
| `cJSON*` | `cJSON_GetObjectItemCaseSensitive(const cJSON * const object, const char * const string)` | 按 key 获取对象条目（区分大小写） |
| `cJSON_bool` | `cJSON_HasObjectItem(const cJSON *object, const char *string)` | 检查对象是否存在指定 key |

**取值:**

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `char*` | `cJSON_GetStringValue(const cJSON * const item)` | 返回字符串节点的值 |
| `double` | `cJSON_GetNumberValue(const cJSON * const item)` | 返回数字节点的值 |

**类型检查（10 个函数）:**

`cJSON_IsInvalid`, `cJSON_IsFalse`, `cJSON_IsTrue`, `cJSON_IsBool`, `cJSON_IsNull`, `cJSON_IsNumber`, `cJSON_IsString`, `cJSON_IsArray`, `cJSON_IsObject`, `cJSON_IsRaw`

**创建节点（9 个函数）:**

`cJSON_CreateNull`, `cJSON_CreateTrue`, `cJSON_CreateFalse`, `cJSON_CreateBool`, `cJSON_CreateNumber`, `cJSON_CreateString`, `cJSON_CreateRaw`, `cJSON_CreateArray`, `cJSON_CreateObject`

**引用创建:**

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `cJSON*` | `cJSON_CreateStringReference(const char *string)` | 创建引用外部字符串的节点 |
| `cJSON*` | `cJSON_CreateObjectReference(const cJSON *child)` | 创建引用现有子节点的对象 |
| `cJSON*` | `cJSON_CreateArrayReference(const cJSON *child)` | 创建引用现有子节点的数组 |

**批量创建数组（4 个函数）:**

`cJSON_CreateIntArray`, `cJSON_CreateFloatArray`, `cJSON_CreateDoubleArray`, `cJSON_CreateStringArray`

**添加/插入:**

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `cJSON_bool` | `cJSON_AddItemToArray(cJSON *array, cJSON *item)` | 追加条目到数组 |
| `cJSON_bool` | `cJSON_AddItemToObject(cJSON *object, const char *string, cJSON *item)` | 添加键值到对象 |
| `cJSON_bool` | `cJSON_AddItemToObjectCS(cJSON *object, const char *string, cJSON *item)` | 添加键值到对象（区分大小写） |
| `cJSON_bool` | `cJSON_AddItemReferenceToArray(cJSON *array, cJSON *item)` | 添加条目引用到数组 |
| `cJSON_bool` | `cJSON_AddItemReferenceToObject(cJSON *object, const char *string, cJSON *item)` | 添加条目引用到对象 |

**快捷添加（9 个函数）:**

`cJSON_AddNullToObject`, `cJSON_AddTrueToObject`, `cJSON_AddFalseToObject`, `cJSON_AddBoolToObject`, `cJSON_AddNumberToObject`, `cJSON_AddStringToObject`, `cJSON_AddRawToObject`, `cJSON_AddObjectToObject`, `cJSON_AddArrayToObject`

**删除/分离:**

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `cJSON*` | `cJSON_DetachItemViaPointer(cJSON *parent, cJSON * const item)` | 通过指针分离条目 |
| `cJSON*` | `cJSON_DetachItemFromArray(cJSON *array, int which)` | 从数组中分离条目 |
| `void` | `cJSON_DeleteItemFromArray(cJSON *array, int which)` | 从数组中删除条目 |
| `cJSON*` | `cJSON_DetachItemFromObject(cJSON *object, const char *string)` | 从对象中分离条目 |
| `cJSON*` | `cJSON_DetachItemFromObjectCaseSensitive(cJSON *object, const char *string)` | 从对象中分离条目（区分大小写） |
| `void` | `cJSON_DeleteItemFromObject(cJSON *object, const char *string)` | 从对象中删除条目 |
| `void` | `cJSON_DeleteItemFromObjectCaseSensitive(cJSON *object, const char *string)` | 从对象中删除条目（区分大小写） |

**替换（5 个函数）:**

`cJSON_InsertItemInArray`, `cJSON_ReplaceItemViaPointer`, `cJSON_ReplaceItemInArray`, `cJSON_ReplaceItemInObject`, `cJSON_ReplaceItemInObjectCaseSensitive`

**工具:**

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `cJSON*` | `cJSON_Duplicate(const cJSON *item, cJSON_bool recurse)` | 深拷贝 cJSON 节点 |
| `cJSON_bool` | `cJSON_Compare(const cJSON * const a, const cJSON * const b, const cJSON_bool case_sensitive)` | 递归比对两个 cJSON 树 |
| `double` | `cJSON_SetNumberHelper(cJSON *object, double number)` | 设置数字值的辅助函数 |
| `char*` | `cJSON_SetValuestring(cJSON *object, const char *valuestring)` | 修改字符串节点的 valuestring |
| `void*` | `cJSON_malloc(size_t size)` | 通过已配置 hooks 分配内存 |
| `void` | `cJSON_free(void *object)` | 通过已配置 hooks 释放内存 |

**重要宏:**

| 宏 | 描述 |
|---|------|
| `cJSON_SetIntValue(object, number)` | 同时设置 valueint 和 valuedouble |
| `cJSON_SetNumberValue(object, number)` | 设置数字值并同步 |
| `cJSON_SetBoolValue(object, boolValue)` | 设置布尔节点类型 |
| `cJSON_ArrayForEach(element, array)` | 数组/对象子元素遍历 for 循环 |

---

## 5. `dddce9c` — Makefile_debug

无新增 C/H 文件。仅修改 Makefile 调试标志配置。

---

## 6. `e121031` — 时间戳测试

**新增文件:** `app/app_common.h`, `app/app_common.c`

### 新增函数

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `long` | `app_common_getCurrentTime()` | 返回 Unix 纪元以来的毫秒级时间戳 |

---

## 7. `f8d8c18` — app_message_test（消息编解码模块）

**新增文件:** `app/app_message.h`, `app/app_message.c`
**修改文件:** `app/app_common.h`, `app/app_common.c`

### 新增函数（app_message）

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `char*` | `app_message_charsToJson(char *chars, int chars_len)` | 将紧凑二进制消息格式转换为 JSON 字符串 |
| `int` | `app_message_jsonToChars(char *json, char *chars_buff, int buff_len)` | 将 JSON 消息转换为紧凑二进制格式，返回数据长度 |

### 新增函数（app_common 追加）

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `char*` | `app_common_hexstrToChars(char *hex_str, int *chars_len)` | 十六进制字符串 → 原始字节数组 |
| `char*` | `app_common_charsToHexstr(char *chars, int chars_len)` | 原始字节数组 → 大写十六进制字符串 |

### 消息线格式

```
字节 0:  conn_type  (1 字节)
字节 1:  id_len     (1 字节)
字节 2:  msg_len    (1 字节)
字节 3+: id + msg   (变长)
```

---

## 8. `dd6c4f1` — mqtt_test（MQTT 外部库调用测试）

**新增文件:** `Test/mqtt_test.c`

无新增内部 API。使用 Eclipse Paho MQTT C Client 外部库。测试了 3 个 MQTT 回调模式：
- `delivered(void *context, MQTTClient_deliveryToken dt)` — 消息送达确认
- `msgarrvd(void *context, char *topicName, int topicLen, MQTTClient_message *message)` — 消息到达处理
- `connlost(void *context, char *cause)` — 连接丢失处理

---

## 9. `77f05ca` — app_mqtt_test（MQTT 业务封装模块）

**新增文件:** `app/app_mqtt.h`, `app/app_mqtt.c`

### 新增宏

```c
#define ADDRESS   "tcp://192.168.159.1:1883"
#define CLIENTID  "b253ba38-daf6-4b37-984f-5d8fdc6a1cfb"
#define TOPIC_PULL "remote_to_gateway"    // 订阅主题
#define TOPIC_PUSH "gateway_to_remote"    // 发布主题
#define QOS       1                       // 至少一次
#define TIMEOUT   10000L                  // 超时时间(ms)
```

### 新增函数

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `int` | `app_mqtt_init(void)` | MQTT 客户端初始化：创建客户端、连接 broker、订阅主题 |
| `void` | `app_mqtt_close(void)` | MQTT 关闭：取消订阅、断开连接、销毁客户端 |
| `int` | `app_mqtt_send(char *json)` | 向 TOPIC_PUSH 发布 JSON 格式消息 |
| `void` | `app_mqtt_registerRecvCallback(int (*callback)(char *json))` | 注册接收消息的回调函数 |

---

## 10. `32eb3ef` — 回调函数名称重构

**修改文件:** `Test/app_mqtt_test.c`

无新增 API。仅将测试回调 `recv_callback` 重命名为 `app_recv_callback`，避免与 `app_mqtt.c` 内部变量重名。

---

## 11. `2dac1d1` — 创建线程测试

**新增文件:** `Test/thread/01_create.c`, `Test/thread/02_sum_sqr.c`, `Test/thread/02_sum_sqr_thread.c`

无新增公共 API。纯 pthread 教学测试代码（`pthread_create` / `pthread_join`）。

---

## 12. `f51dbe3` — 取消线程测试

**新增文件:** `Test/thread/03_concel.c`

无新增公共 API。纯 pthread 教学测试代码（`pthread_cancel` / `pthread_testcancel`）。

---

## 13. `9aabbaa` — 互斥锁 mutex 解决多线程竞争

**新增文件:** `Test/thread/04_race_condition.c`, `Test/thread/04_mutex_lock.c`

无新增公共 API。演示 `pthread_mutex_init` / `pthread_mutex_lock` / `pthread_mutex_unlock` 解决竞态条件。

---

## 14. `6ee8fef` — 消息队列测试

**新增文件:** `Test/thread/05_mqueue_test.c`

无新增公共 API。演示 POSIX 消息队列 (`mq_open` / `mq_send` / `mq_receive` / `mq_close` / `mq_unlink`)。

---

## 15. `e5ab318` — 线程池模块

**新增文件:** `app/app_pool.h`, `app/app_pool.c`

### 新增结构体

```c
typedef struct {
    void *(*func)(void *); // 任务函数
    void *arg;             // 任务参数
} Task;
```

### 新增函数

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `int` | `app_pool_init(int size)` | 初始化线程池并创建 POSIX 消息队列 |
| `int` | `app_pool_close()` | 关闭线程池：取消所有线程、销毁消息队列 |
| `int` | `app_pool_registerTask(void *(*func)(void *), void *argv)` | 向线程池添加任务（通过消息队列投递） |

**设计模型:** 线程池中的工作线程阻塞等待 POSIX 消息队列投递的 `Task`，取出后执行 `func(argv)`。

---

## 16. `b285b0c` — 双缓冲机制

**新增文件:** `app/app_buffer.h`, `app/app_buffer.c`

### 新增结构体

```c
// 小缓冲区（单块数据区）
typedef struct {
    unsigned char *ptr;  // 数据指针
    int total_size;      // 空间总大小
    int len;             // 有效数据长度
} SubBuffer;

// 大缓冲区（双缓冲：读写分离）
typedef struct {
    SubBuffer *sub_buffers[2];   // [0]: 写缓冲, [1]: 读缓冲
    int read_index;              // 读缓冲区索引
    int write_index;             // 写缓冲区索引
    pthread_mutex_t read_lock;   // 读锁
    pthread_mutex_t write_lock;  // 写锁
} Buffer;
```

### 新增函数

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `Buffer*` | `app_buffer_init(int total_size)` | 初始化双缓冲区，分配读写子缓冲区 |
| `void` | `app_buffer_free(Buffer *buffer)` | 释放双缓冲区所有内存 |
| `int` | `app_buffer_write(Buffer *buffer, char *data, int data_len)` | 向写缓冲区写入数据，写满后交换读写缓冲 |
| `int` | `app_buffer_read(Buffer *buffer, char *data_buf, int buf_len)` | 从读缓冲区读取数据，返回读取字节数 |

**核心机制:** 读写缓冲分离 + 原子交换（swap），读线程和写线程各自操作独立的 SubBuffer，通过索引交换来切换角色，避免锁竞争。

---

## 17. `fc40b2b` — 系统调用测试

**新增文件:** `Test/io/01_system_call.c`

无新增公共 API。演示系统调用 `open`/`read`/`write`/`close` 实现文件拷贝。

---

## 18. `6ec199e` — 标准 IO 与文件描述符

**新增文件:** `Test/io/02_std_io.c`

无新增公共 API。对比 C 标准库流和 POSIX 文件描述符的输入输出方式。

---

## 19. `b4c525c` — 标准输出重定向

**新增文件:** `Test/io/03_std_io_redirect.c`

无新增公共 API。演示两种 stdout 重定向方式：close-then-open 和 dup2。

---

## 20. `7c6e1bc` — 设备模块

**新增文件:** `app/app_device.h`, `app/app_device.c`

### 新增结构体

```c
typedef struct {
    char *filename;                        // 设备文件路径
    int fd;                                // 设备文件描述符
    Buffer *up_buffer;                     // 上行缓冲区（设备 → MQTT）
    Buffer *down_buffer;                   // 下行缓冲区（MQTT → 设备）
    pthread_t read_thread;                 // 读设备数据的线程
    int is_running;                        // 读线程运行标志
    long last_write_time;                  // 上次写数据时间戳
    int (*post_read)(char *data, int len); // 读后处理钩子
    int (*pre_write)(char *data, int len); // 写前处理钩子
} Device;
```

### 新增函数

| 返回类型 | 函数签名 | 描述 |
|---------|--------|------|
| `Device*` | `app_device_init(char *filename)` | 初始化设备：分配内存、打开设备文件（O_RDWR）、创建上下行缓冲区 |
| `int` | `app_device_start()` | 启动设备读线程，注册 MQTT 下行消息回调 |
| `void` | `app_device_destroy()` | 销毁设备：释放缓冲区、关闭文件描述符、取消读线程、释放内存 |

**数据流设计:**

```
设备文件 ──(read)──> post_read 钩子 ──> up_buffer ──> charsToJson ──> MQTT 发布
MQTT 订阅 ──> jsonToChars ──> down_buffer ──> pre_write 钩子 ──(write)──> 设备文件
```

依赖于 buffer、pool、mqtt、message、common 等已有模块。

---

## 21. `b1a9196` — 设备模块测试（代码清理）

无新增 API。删除重复注释，记录测试笔记到 note.md。

---

## 22. `b183cf6` — 设备模块集成测试

**新增文件:** `Test/app_device_test.c`
**修改文件:** `app/app_device.c`, `app/app_pool.c`

### 关键 API 行为修正（非新增 API）

| 变更项 | 变更前 | 变更后 |
|--------|--------|--------|
| `send_task_func` 返回值 | `static int ...(void *)` | `static void *...(void *)` |
| `write_task_func` 返回值 | `static int ...(void *)` | `static void *...(void *)` |
| 错误返回值 | `return -1` | `return NULL` |
| `app_device_start` | 无日志 | 新增 `log_debug("设备启动成功")` |
| `app_pool_init` | 无日志 | 新增 `log_debug("线程池初始化成功")` |

---

## 模块总览

| 模块 | 引入于 | 公共 API 数 | 职责 |
|------|--------|-----------|------|
| **log** (rxi) | `38b4258` | 7 函数 + 5 宏 | 分级日志输出（支持回调和文件输出） |
| **cJSON** | `516f9cc` | ~70 函数 | JSON 解析/构建/操作库 |
| **app_common** | `e121031`, `f8d8c18` | 3 函数 | 时间戳获取、十六进制编解码 |
| **app_message** | `f8d8c18` | 2 函数 | 二进制线协议 ↔ JSON 互转 |
| **app_mqtt** | `77f05ca` | 4 函数 + 6 宏 | MQTT 客户端封装（初始化/发布/回调注册） |
| **app_pool** | `e5ab318` | 3 函数 + 1 结构体 | 基于消息队列的线程池 |
| **app_buffer** | `b285b0c` | 4 函数 + 2 结构体 | 读写分离双缓冲区 |
| **app_device** | `7c6e1bc` | 3 函数 + 1 结构体 | 设备抽象层（读写线程 + 数据处理管道） |

### 模块依赖关系

```
app_device ──┬── app_buffer (双缓冲)
             ├── app_pool   (线程池)
             ├── app_mqtt   (MQTT 通信)
             ├── app_message (消息编解码)
             └── app_common (工具函数)

app_mqtt ──── Thirdparty (外部 paho-mqtt3c 库)
app_message ─── Thirdparty/cJSON + app_common
app_pool ───── POSIX mqueue / pthread
app_buffer ─── pthread (mutex)
```
