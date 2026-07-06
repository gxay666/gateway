# POSIX 消息队列 & 线程池学习笔记

## 1. 编译警告修复（05_mqueue_test.c）

### `gettid` 隐式声明
- **原因**：`#define _GNU_SOURCE` 放在 `#include` 之后，glibc 不暴露 `gettid()`
- **修复**：将 `#define _GNU_SOURCE` 移到所有 `#include` 之前

### `return -1` 指针类型不匹配
- **原因**：`void *` 返回类型的函数中 `return -1`（int）
- **修复**：改为 `return NULL`

---

## 2. mqd（消息队列描述符）

- 类型：`mqd_t`
- 类比文件描述符 `fd`，是 POSIX 消息队列的操作句柄
- 由 `mq_open()` 创建，通过 `mq_close()` 关闭，`mq_unlink()` 删除队列本身

| 函数 | 成功返回值 | 失败返回值 |
|------|-----------|-----------|
| `mq_open` | `≥ 0` 的描述符 | `(mqd_t)-1` |
| `mq_send` | `0` | `-1` |
| `mq_receive` | 实际接收字节数 | `-1` |
| `mq_close` | `0` | `-1` |
| `mq_unlink` | `0` | `-1` |

---

## 3. perror

- 打印最近一次系统调用错误的描述信息到 `stderr`
- 等价于 `fprintf(stderr, "xxx: %s\n", strerror(errno))`
- 只有在系统调用返回错误（通常是 `-1`）之后调用才有意义

---

## 4. ssize_t vs size_t

| 类型 | 符号 | 用途 |
|------|------|------|
| `size_t` | 无符号 | 表示对象大小（`sizeof`、`strlen` 等的返回类型） |
| `ssize_t` | 有符号 | 系统调用返回值，需用 `-1` 表示错误 |

核心区别：`size_t` 无法表示 `-1`，所以 `read`/`write`/`mq_receive` 等需要区分"成功字节数"和"出错"的函数都返回 `ssize_t`。

---

## 5. mq_receive 详解

```c
ssize_t mq_receive(mqd_t mqdes, char *msg_ptr, size_t msg_len,
                   unsigned int *msg_prio);
```

### 调用过程（内核角度）

1. **检查队列是否为空** → 为空则阻塞等待（除非 `O_NONBLOCK`）
2. **队头出队** → 按优先级排序，高优先级先出；同优先级 FIFO
3. **拷贝到用户缓冲区** → `memcpy` 到 `msg_ptr`，消息大小超过 `msg_len` 则返回 `EMSGSIZE`
4. **可选返回优先级** → 若 `msg_prio` 非 NULL，写入优先级值
5. **返回实际字节数或 `-1`**

### 在线程池中的作用

消费者线程阻塞在 `mq_receive` 上等待任务；生产者通过 `mq_send` 放入 `Task` 结构体，唤醒消费者执行 `task.func(task.arg)`。

---

## 6. 线程池（app_pool.c）架构

```
app_pool_registerTask(func, arg)    // 生产者：序列化 Task 入队
         │
    mq_send(mqd, &task, ...)
         │
    [POSIX 消息队列]
         │
    mq_receive(mqd, &task, ...)     // 消费者：阻塞等待，出队执行
         │
    task.func(task.arg)             // 在 worker 线程中执行
```

### 已发现的 Bug

| 严重度 | 问题 | 位置 |
|--------|------|------|
| 🔴 编译错误 | 变量名不一致：声明 `mqd`，使用 `mq` | `app_pool_init`、`app_pool_close`、`app_pool_registerTask` |
| 🔴 编译错误 | `pthread_create` 调用末尾缺少 `;` | 第 46 行 |
| 🟡 运行时隐患 | `mq_receive` 返回值未检查，出错后 `task` 为垃圾数据仍会执行 | `thread_func` |

---

## 7. mq_open 详解

```c
mqd_t mq_open(const char *name, int oflag, mode_t mode, struct mq_attr *attr);
```

### 参数说明

| 参数 | 当前值 | 含义 |
|------|--------|------|
| `name` | `"/app_pool_mq"` | 队列名，必须以 `/` 开头，内核映射为 `/dev/mqueue/` 下的文件 |
| `oflag` | `O_CREAT \| O_RDWR` | 打开标志（见下表） |
| `mode` | `0666` | 权限位，仅创建时生效，最终权限受 `umask` 影响 |
| `attr` | `&attr` | 队列属性，仅创建时生效，为 NULL 则使用系统默认值 |

### oflag 标志

| 标志 | 作用 |
|------|------|
| `O_RDONLY` | 只读 |
| `O_WRONLY` | 只写 |
| `O_RDWR` | 读写 |
| `O_CREAT` | 队列不存在则创建 |
| `O_EXCL` | 与 `O_CREAT` 配合，队列已存在则报错（E EXIST） |
| `O_NONBLOCK` | 非阻塞模式，队列空时 `mq_receive` 立即返回而不等待 |

### attr 结构体

```c
struct mq_attr {
    long mq_flags;   // 0 或 O_NONBLOCK（可读写）
    long mq_maxmsg;  // 队列最大消息数
    long mq_msgsize; // 单条消息最大字节数
    long mq_curmsgs; // 当前队列中的消息数（只读，mq_open 时不使用）
};
```

### 返回值

| 情况 | 返回值 |
|------|--------|
| 成功 | `mqd_t` 类型的描述符（非负值） |
| 失败 | `(mqd_t)-1`，并设置 `errno` |

### 权限位 0666 的含义

`0666` 是八进制数，每位按掩码拆分：`r=4, w=2, x=1`：

```
0  = 0+0+0  →  ---   (suid/sgid/sticky，此处未使用)
6  = 4+2+0  →  rw-   (owner 属主可读写)
6  = 4+2+0  →  rw-   (group 属组可读写)
6  = 4+2+0  →  rw-   (other 其他人可读写)
```

消息队列没有"执行"概念，`x` 位无实际意义。最终权限受 `umask` 影响（如 `umask=002` 时实际为 `0664`）。

---

## 8. 函数指针 `void *(*func)(void *)`

```c
void *(*func)(void *)
// ↑         ↑
// 返回 void*  接收 void*
//     func 是函数指针
```

### 右左法则拆解

| 步骤 | 片段 | 含义 |
|------|------|------|
| 1 | `func` | 标识符本身 |
| 2 | `(*func)` | func 是**指针** |
| 3 | `(*func)(void *)` | 指向**函数**，接收一个 `void*` 参数 |
| 4 | `void *(*func)(void *)` | 该函数**返回 `void*`** |

### 在线程池中的用法

函数指针 + `void*` 参数 = C 语言回调的标准模式：

```c
// 定义任务函数
int my_task(void *arg) {
    int *data = (int *)arg;
    printf("%d\n", *data);
    return 0;
}

// 将函数指针和数据打包注册到线程池
app_pool_registerTask(my_task, &some_data);

// 工作线程收到 Task 后执行：
task.func(task.arg);   // 等价于 my_task(&some_data)
```

`void*` 参数让任务函数可以接收任意类型的数据（int、结构体、字符串等），是 C 语言实现泛型回调的关键。

### 常见错误：类型不匹配

`.h` 声明、`.c` 定义、调用方三者的函数签名必须完全一致：

```
❌ int (*func)(void *)    vs   void *(*func)(void *)
   ↑ 返回 int                   ↑ 返回 void*

✅ 三处统一：Task.func = 声明 = 定义 = 调用方
```

注意 `int`（4字节）和 `void*`（8字节在64位系统）大小不同，混用不仅是警告，可能导致栈/寄存器错乱。

---

## 9. 程序内存布局 & 堆与栈

### malloc 在哪分配

`malloc` 在**堆（heap）**上分配内存，通过 `brk/sbrk` 或 `mmap` 向内核申请虚拟内存，然后在用户态切分出小块返回。

### 内存五段布局

```
高地址 ┌──────────┐
      │ 栈 Stack  │ ← 局部变量、返回地址，向下增长
      ├──────────┤
      │  空闲空间  │
      ├──────────┤
      │ 堆 Heap   │ ← malloc/free，向上增长
      ├──────────┤
      │ BSS 段    │ ← 未初始化全局/静态变量（自动=0）
      ├──────────┤
      │ Data 段   │ ← 已初始化全局/静态变量
      ├──────────┤
      │ Text 段   │ ← 机器指令，只读
低地址 └──────────┘
```

### 栈 vs 堆

| | 栈 Stack | 堆 Heap |
|------|-----------|---------|
| 分配方式 | 编译器自动 | 手动 malloc/free |
| 速度 | 极快（移 SP 寄存器） | 较慢（查空闲块） |
| 大小 | 有限（通常 8MB） | 可达虚拟内存上限 |
| 生命周期 | 函数返回即释放 | 直到 free 或进程结束 |
| 典型错误 | 返回局部变量地址 | 忘记 free、悬空指针 |

```c
int x = 42;            // 栈：自动分配/释放
char *p = malloc(10);  // 堆：需手动 free(p)
```
