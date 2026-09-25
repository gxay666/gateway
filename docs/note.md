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

---

## 10. 线程池 vs 裸创建多线程

### 核心区别

| | 裸创建多线程 | 线程池 |
|------|-----------|--------|
| 线程创建 | 每个任务一次 | 启动时一次，复用 |
| 生命周期 | 任务结束线程即消亡 | 常驻，直到程序关闭 |
| 任务调度 | 自己写同步逻辑 | 队列自动缓冲 |
| 并发控制 | 无上限，可能线程爆炸 | 固定数量 |
| 创建开销 | 每次 ~10~100μs + 8MB 栈 | 仅启动时一次 |

### 直观类比

- 裸创建：现雇现用现辞，每接一单聘一个人
- 线程池：长期员工待命接单，队列自动缓冲，零招聘开销

### 适用场景

- 裸创建：线程数固定且少、任务明确（如 A 发 B 收）
- 线程池：任务数量不可预知、高频提交（如 Web 服务器处理请求）

---

## 11. 双缓冲区（app_buffer）

### 核心思想

两个 `SubBuffer` 交替充当读/写缓冲区。读者操作一块、写者操作另一块，仅在交换时短暂冲突，实现读写分离高并发。

### 数据结构

```
Buffer {
    SubBuffer *sub_buffers[2];  // 两块缓冲区
    int read_index;             // 当前读缓冲区索引
    int write_index;            // 当前写缓冲区索引
    read_lock + write_lock      // 独立的读写锁
}
SubBuffer { ptr, total_size, len }
```

### 工作流程

```
初始: read_index=0, write_index=1
读者 ← [0]（空）    写者 → [1]（写入中）

[0] 读空 → swap → 读者 ← [1]（有数据）  写者 → [0]（继续写）
```

### 为什么比单缓冲区好

| | 单缓冲 | 双缓冲 |
|------|--------|--------|
| 读写关系 | 全程互斥 | 操作不同块，不冲突 |
| 交换时 | 无 | 短暂冲突（仅 swap 瞬间） |

### 关键设计

- **锁分离**：read_lock / write_lock 独立，读写互不阻塞
- **交换时机**：读缓冲区为空时由读者触发 swap，swap 期间持有 write_lock 阻止写者
- **数据格式**：`[1字节长度][数据]`，memmove 消费后前移剩余数据，解决粘包

---

## 12. pthread_mutex_init

### 作用

初始化互斥锁，让锁从"未初始化"变为"可用"。必须先初始化才能使用 `lock`/`unlock`。

```c
int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutex_attr_t *attr);
// attr 传 NULL 使用默认属性（普通锁，非递归、非跨进程共享）
```

### 类比

`init` = 装门，`lock` = 锁门，`unlock` = 开门。先装门再谈锁开。

### 在 app_buffer.c 中的调用链

```
app_buffer_init  → init(read_lock) + init(write_lock)
app_buffer_write → lock(write_lock) → 写数据 → unlock(write_lock)
app_buffer_read  → lock(read_lock)  → 读数据 → unlock(read_lock)
```

### 第二参数 attr：锁属性

四种类型：`NORMAL`（默认、重复 lock 死锁）、`ERRORCHECK`（重复 lock 报错）、`RECURSIVE`（同一线程可多次 lock 计数）、`DEFAULT`（未定义行为）。

跨进程共享、优先级继承、健壮性等也可通过 attr 设置。传 `NULL` 即用默认，大多数场景够用。

### 静态 vs 动态初始化

```c
// 静态：编译期初始化，不释放
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// 动态：运行时初始化，需配对 destroy
pthread_mutex_init(&lock, NULL);
pthread_mutex_destroy(&lock);
```

---

## 13. 指针类型选择 & unsigned char *ptr

### 常见类型

| 类型 | 场景 |
|------|------|
| `char *` | C 字符串（有 `\0`） |
| `unsigned char *` | 原始字节/二进制缓冲区 |
| `uint8_t *` | 同上，强调"就是 8 位无符号" |
| `void *` | 不关心类型，只传地址 |

### app_buffer 为何选 unsigned char *

1. 语义明确：存的是二进制，不是字符串
2. 避免符号问题：`char` 可能是 signed，存长度值 255 会变成 -1
3. 标准惯例：网络/协议/缓冲区都用 `unsigned char *`

> 文本用 `char *`，二进制用 `unsigned char *`，不在乎的用 `void *`。

### sizeof 和结构体大小

```c
SubBuffer *sub_buffer = malloc(sizeof(SubBuffer));  // 分配 16 字节（64位系统）
// sizeof(SubBuffer) = ptr(8B) + total_size(4B) + len(4B) = 16B
```

- `sizeof` 在编译期计算，不是函数调用
- `SubBuffer` 本身是元数据（管在哪、多大、用了多少），真正的数据在 `ptr` 指向的另一块独立内存中

---

## 14. TLV 帧格式 & app_buffer_write

缓冲区按 `[长度(1B)][数据(N B)]` 的帧格式连续打包多条消息：

```c
w_buffer->ptr[w_buffer->len] = data_len;              // 写 1 字节长度头
memcpy(w_buffer->ptr + w_buffer->len + 1, data, data_len); // 紧接写数据
w_buffer->len += data_len + 1;                        // 总长度 = 1字节头 + 数据
```

示例：先写 `"hello"`(5) 再写 `"world"`(5)：

```
[5][h][e][l][l][o][5][w][o][r][l][d]
 ←消息1→           ←消息2→
```

读时反解：先读 1 字节得长度，按长度取数据，`memmove` 消费后前移余下内容。

---

## 15. swap_buffer：读写缓冲区交换

```c
pthread_mutex_lock(&buffer->write_lock);   // 阻止写者
int temp = buffer->read_index;
buffer->read_index = buffer->write_index;  // 交换索引
buffer->write_index = temp;
pthread_mutex_unlock(&buffer->write_lock);
```

交换时实际有双重保护：调用者 `app_buffer_read` 已持 `read_lock`（挡读者）+ swap 内持 `write_lock`（挡写者）。

```
交换前: read_index=0, write_index=1  → 读者读[0], 写者写[1]
交换后: read_index=1, write_index=0  → 读者读[1]（刚写满）, 写者写[0]（刚读空）
```

---

## 16. 阻塞等待的底层实现：futex

`pthread_mutex_lock` 阻塞等待的本质：

1. **快速路径**：用户态原子指令 `cmpxchg` 直接抢锁，不进入内核
2. **慢速路径**（锁已被持）：调用 `futex(FUTEX_WAIT)` 陷入内核，当前线程被移出运行队列进入睡眠（`TASK_INTERRUPTIBLE`）
3. **唤醒**：持锁者 `unlock` 时调用 `futex(FUTEX_WAKE)`，内核把等待者放回运行队列

整个过程 CPU 零消耗（非忙等），靠内核调度器挂起/唤醒线程。

---

## 17. 文件描述符（File Descriptor，fd）

### 是什么

一个**非负整数**，是进程打开文件（或资源）的索引。进程通过 fd 去操作文件，而不是直接操作内核数据结构。

```
用户程序               内核空间
write(3, buf, n) ──→ 进程打开文件表[3] ──→ 系统级文件表 ──→ inode
```

### 作用（4 点）

| 作用 | 说明 |
|------|------|
| 身份标识 | 每次 open/socket/mq_open 分配一个 fd，代表一次打开；同文件开两次得两个独立 fd |
| 操作入口 | read/write/close 靠 fd 定位目标，不用反复传路径 |
| 统一抽象 | 文件/设备/socket/管道/消息队列都封装成 fd，共用 read/write 接口（一切皆文件） |
| 可重定向 | fd 只是索引，指向谁可换 → `./app > out.txt` 把 fd=1 从屏幕改到文件 |

一句话：fd 是用户态和内核态之间的"提货单"——你报号，内核找出对应文件对象干活。

### 默认的三个 fd

| fd | 常量 | 指向 |
|----|------|------|
| 0 | `STDIN_FILENO` | 标准输入 |
| 1 | `STDOUT_FILENO` | 标准输出 |
| 2 | `STDERR_FILENO` | 标准错误 |

### fd 能代表什么（一切皆文件）

`open/creat`(文件) / `socket`(网络) / `pipe`(管道) / `mq_open`(消息队列) / `epoll_create`(epoll) / `timerfd_create`(定时器) —— 都通过 fd 统一操作。

### 在你项目中的对比

```c
mqd_t mqd = mq_open(...);  // 消息队列描述符，如 fd=3
int fd = open("a.txt", ...); // 文件描述符，如 fd=4
// printf 底层 = write(1, buf, n)，fd=1=stdout
```

### 三个标准 fd

| 宏 | 值 | 作用 |
|----|-----|------|
| `STDIN_FILENO` | 0 | 从键盘/管道读 |
| `STDOUT_FILENO` | 1 | 向屏幕写正常结果 |
| `STDERR_FILENO` | 2 | 向屏幕写错误信息 |

分 1/2 是为了可分别重定向：`./app 2>error.log` 只收错误，`./app >out.txt 2>&1` 合并。

---

## 18. open() 系统调用

```c
int fd = open("love2.txt", O_CREAT | O_WRONLY | O_APPEND, 0664);
//            路径         创建+只写+追加              权限
```

### 和 mq_open 结构一致

POSIX 统一设计：`open(路径, 标志, 权限)` / `mq_open(名称, 标志, 权限, 属性)`

### 标志位按位或原理

```
O_CREAT  = 0100 (bit 6)   三个标志占据不同 bit，互不冲突
O_WRONLY = 0001 (bit 0)   内核逐位检查：if (flags & O_APPEND) ...
O_APPEND = 2000 (bit 9)
─────────────────────
结果     = 2101
```

只有 `O_RDONLY`/`O_WRONLY`/`O_RDWR` 互斥（共享低 2 位），其余标志随意组合。

### 权限 0664 为什么自己能写

文件是你创建的 → owner 是你 → 内核只看 owner 权限（`6=rw-`），不看 other（`4=r--`）。`4` 限制的是"别人"。

---

## 19. read/write 为什么用 char buf[1024]

- `char` 正好 1 字节，C 标准保证 `sizeof(char) == 1`
- `read`/`write` 操作原始字节流，不关心文件内容类型
- `char[]` = 连续 1024 字节的栈空间，天然适合当缓冲区

`unsigned char buf[1024]` 语义更准确（二进制），`char` 是历史惯例。

---

## 20. app_buffer 溢出 Bug

```c
// 检查空间时忘了算 1 字节长度头
if (data_len > total_size - len)     // 只比了数据，没算头 → 可能溢出 1 字节
// 应改为
if (1 + data_len > total_size - len) // 正确：数据 + 1 字节头
```

test 中 buffer 12 字节，先写 5B 再写 6B，实际需要 6+7=13 字节，检查漏掉长度头导致越界 1 字节。已修复。

---

## 21. Makefile 大小写陷阱

`-Ithirdparty`（小写 t）在 Linux 上找不到 `Thirdparty`（大写 T）目录，导致 `fatal error: log/log.h: 没有那个文件或目录`。Linux 文件名区分大小写。

---

## 22. FILE * vs fd（标准 I/O vs 系统调用）

### 关系

同一扇门的两把钥匙，都指向同一个底层 fd：

```
FILE *stdout  ──→ 内部 _fileno=1 ──→ STDOUT_FILENO ──→ 内核 → 屏幕
```

### 区别

| | `FILE *` (stdio) | fd (unistd) |
|------|------------------|-------------|
| 头文件 | `<stdio.h>` | `<unistd.h>` |
| 类型 | `FILE *` 指针 | `int` 整数 |
| 函数 | `fprintf`、`fread`、`fgets` | `write`、`read` |
| 缓冲 | **有用户态缓冲区** | 无缓冲，直接进内核 |
| 跨平台 | C 标准库，跨平台 | POSIX，Unix/Linux 专用 |

### 缓冲区的意义

stdio 在用户态攒够数据后才调用一次 `write()`，减少系统调用次数：

```c
fprintf(stdout, "hello");  // 拷进缓冲区，未必真写
fprintf(stdout, "world");  // 同上
fflush(stdout);            // 现在才 write(1, ...)
```

fd 每次都是直接系统调用进内核，开销更大但实时。

### 对应表

| FILE * | fd | 设备 |
|--------|-----|------|
| `stdin` | `STDIN_FILENO` (0) | 键盘 |
| `stdout` | `STDOUT_FILENO` (1) | 屏幕 |
| `stderr` | `STDERR_FILENO` (2) | 屏幕（无缓冲，立刻输出） |

### 为什么 perror/stderr 不用 stdout

stderr 通常无缓冲，错误信息能立即显示，不会因为 stdout 的缓冲被延迟或混在正常输出中。

---

## 23. 标准 I/O 重定向：close-then-open 实现

### 原理：内核 fd 分配规则

> **`open()` 永远返回当前最小的空闲 fd 编号。**

### 三步实现

```c
close(STDERR_FILENO);                      // fd=2 空闲
close(STDOUT_FILENO);                      // fd=1 空闲
int fd1 = open("std.log", ...);            // 最小空闲=1 → stdout(fd=1)→std.log
int fd2 = open("err.log", ...);            // 最小空闲=2 → stderr(fd=2)→err.log
```

不需要 `dup2`，先关再开即完成重定向。shell 的 `> file` 底层同理。

### 推导 printf 最终去哪

```
printf → 走 stdout(C标准) → fd 必然是 1(POSIX) → fd=1 已被 open 接管线 → std.log
```

每一步都是硬性规定，结论确定。

### 隐患

若 `open("std.log")` 失败返回 -1，下一个 `open("err.log")` 会错误地拿到 fd=1。dup2 方式更安全。

### 重定向前 vs 后

| | 前 | 后 |
|------|-----|-----|
| stdout(1) | 屏幕 | std.log |
| stderr(2) | 屏幕 | err.log |
| stdin(0) | 键盘 | 键盘（未动） |

---

## 24. #define _GNU_SOURCE 启用了谁

### 作用

一次性打开 glibc 的**全部特性开关**，等价于同时定义了 `_POSIX_C_SOURCE`、`_XOPEN_SOURCE`、`_BSD_SOURCE`/`_DEFAULT_SOURCE`、`_SVID_SOURCE` 以及 GNU 私有扩展。启用后 glibc 头文件才会暴露这些"非纯 ISO C"函数的声明。

### 在 app_device.c 中具体为谁

| 函数 | 位置 | 需要的特性宏 |
|------|------|------------|
| `usleep` | write_task_func | `_DEFAULT_SOURCE`/`_BSD_SOURCE` 或 `_XOPEN_SOURCE>=500`（**主要原因**） |
| `pthread_create` / `pthread_cancel` | app_device_start / destroy | `_POSIX_C_SOURCE` |
| `open` / `O_RDWR` | app_device_init | POSIX 文件接口 |

### 不定义的后果

出现 `implicit declaration of function 'usleep'` 警告；64 位平台上隐式声明还可能因返回值/指针被当作 int 截断而埋隐患。

### 关键：必须放在所有 #include 之前

头文件根据"当前已定义的特性宏"决定要不要暴露声明。若 `_GNU_SOURCE` 写在 `#include` 之后，头文件已经处理完毕，定义就失效了（同 note 第 1 节 `gettid` 隐式声明的坑）。app_device.c 第 1 行正是正确写法。

---

## 25. open(filename, O_RDWR) 返回什么

### 返回值：int 类型的文件描述符（fd）

| 情况 | 返回值 | 说明 |
|------|--------|------|
| 成功 | **≥ 0 的整数** | 当前最小空闲 fd（3、4…），供 read/write/close 使用 |
| 失败 | **-1** | 同时设置 errno（文件不存在、无权限等） |

### 本项目用法

```c
device->fd = open(filename, O_RDWR);  // O_RDWR=读写打开已存在文件，无 O_CREAT
```

拿到的 fd 用于 `read(device->fd,...)`、`write(device->fd,...)`、`close(device->fd)`。

### ⚠️ 隐患：未检查返回值

打开失败时 `device->fd = -1` 被当正常 fd 继续用，之后 read/write(-1) 全部失败。应补：

```c
if (device->fd == -1) { log_error("打开设备文件失败"); free(device); return NULL; }
```

---

## 26. post_read / pre_write 钩子机制

### 类型定义

```c
int (*post_read)(char *data, int len); // 读后处理：原始数据 → 字符数组消息
int (*pre_write)(char *data, int len); // 写前处理：字符数组消息 → 设备需要的格式
```

### 两个钩子的完整性对比

| | post_read（读后处理） | pre_write（写前处理） |
|------|------|------|
| 调用时机 | read() 读到数据之后 | 从下行缓冲区取出消息之后 |
| 所在函数 | read_thread_func | write_task_func |
| 写入目标 | up_buffer（上行缓冲区） | device->fd（设备文件） |
| 数据流 | 设备 → up_buffer 之前 | down_buffer → 设备之前 |
| 当前状态 | ⚠️ 始终为 NULL | ⚠️ 始终为 NULL |

### 关键代码行解析

```c
// 第一关：短路求值
if (len > 0 && device->post_read)   // len>0 为假 → post_read 不被计算，防空解引用
    len = device->post_read(buffer, len);  // 返回值覆盖原长度
// 第二关
if (len > 0)                        // 检查新长度，勾子若返回 0 则丢弃数据
    app_buffer_write(...);
```

### `len > 0` 两重作用

| 位置 | 作用 |
|------|------|
| `&&` 前面的 `len > 0` | read() 返回 -1（出错）或 0（EOF）时短路，不触发钩子 |
| `if` 后面的 `len > 0` | 钩子处理后可能返回 0（丢弃数据），阻止写入上行缓冲区 |

### `len = device->post_read(buffer, len)` 为何覆盖

钩子可能做的事情决定了新长度：

| 操作 | len 变化 |
|------|----------|
| 解帧/去协议头 | 变小（原始帧含起始符、校验等） |
| 解压缩 | 变大 |
| 校验和不通过 | 返回 0（丢弃） |
| 透传 | 不变 |

### 当前：两个钩子都无人挂载

整个项目中：
- `app_device_init` 初始化为 `NULL`（第 46、47 行）
- **没有任何 `.c` 文件向 `post_read` / `pre_write` 赋值**
- `if (device->post_read)` 和 `if (device->pre_write)` 永远为假，钩子体从未执行

### 设计意图：预留扩展点

外部模块应在 `init` 之后、`start` 之前挂载处理函数：

```c
Device *dev = app_device_init("/dev/ttyUSB0");
dev->post_read = my_protocol_parse;   // 把我自己的解帧函数挂上去
dev->pre_write = my_protocol_pack;    // 把我自己的封帧函数挂上去
app_device_start();
```

---

## 27. 上行缓冲区与下行缓冲区

### 一句话区分

| 缓冲区 | 方向 | 数据流 |
|--------|------|--------|
| **up_buffer（上行）** | 设备 → 云端 | 设备文件 → 读线程写入 → 线程池取出 → MQTT 发布 |
| **down_buffer（下行）** | 云端 → 设备 | MQTT 收到 → receive_msg_callback 写入 → 线程池取出 → write() 写回 |

### 两条管道详细拆解

**上行管道：**
```
设备文件 ──read()──→ [post_read 钩子] ──write()──→ up_buffer ──read()──→ 线程池 ──→ MQTT ──→ 云端
        读线程(生产者)                          双缓冲区        send_task_func(消费者)
```

**下行管道：**
```
云端 ──→ MQTT ──→ msgarrvd ──→ receive_msg_callback ──write()──→ down_buffer ──read()──→ 线程池 ──write()──→ 设备文件
                                MQTT回调(生产者)               双缓冲区          write_task_func(消费者)
```

**端到端完整环路：**
```
设备 ←──read/write──→ [post_read/pre_write] ←──→ up_buffer/down_buffer ←──→ 线程池 ←──→ MQTT ←──→ 云端
```

### 为什么需要缓冲区：解耦生产与消费

生产者（读线程/MQTT回调）和消费者（线程池任务）速度不匹配：

| 场景 | 无缓冲区 | 有缓冲区 |
|------|----------|----------|
| 设备 10ms 吐一帧，MQTT 网速慢 200ms | 读线程阻塞等网络 → 下一帧没人读 → 设备丢数据 | 读线程写完 buffer 立刻返回继续读设备 |
| 云端同时下推 5 条消息 | receive_msg_callback 里串行 write → 慢 | 快写进 down_buffer，线程池慢慢写 |

核心价值：**生产者不用等消费者，各自按自己的节奏跑。**（底层双缓冲区机制见 note 第 11 节）

---

## 28. usleep

### 作用

让当前线程**睡眠微秒级**，挂起不占 CPU，到期后内核将其放回运行队列。

```c
#include <unistd.h>
int usleep(useconds_t usec);  // usec: 微秒数（1秒=1,000,000μs）
```

| 返回值 | 含义 |
|--------|------|
| 0 | 成功休眠指定时间 |
| -1 | 出错（设 errno） |

### 项目中的用法（app_device.c:162）

```c
long distance = app_common_getCurrentTime() - device->last_write_time;
if (distance < 200)
    usleep(200000 - distance * 1000);
//  distance 单位 ms，*1000 转 μs，200000μs=200ms
//  距上次写不到 200ms → 补足差额后再写设备
```

目的：**限流**——防止向串口/外设写太快导致设备端缓冲区溢出丢数据。

### usleep vs sleep vs nanosleep

| | usleep | sleep | nanosleep |
|------|--------|-------|-----------|
| 精度 | 微秒 | 秒 | 纳秒 |
| 示例 | `usleep(150000)` = 150ms | `sleep(1)` = 1s | `req.tv_nsec = 50000000` = 50ms |
| 头文件 | `<unistd.h>` | `<unistd.h>` | `<time.h>` |
| 标准 | POSIX.1-2008 已标记过时 | C 标准 | POSIX 推荐替代品 |
| 信号打断 | 可能提前返回，剩余时间丢失 | 同左 | 支持 `rem` 获取剩余时间 |

### nanosleep 详解

```c
#include <time.h>
int nanosleep(const struct timespec *req, struct timespec *rem);

struct timespec { time_t tv_sec; long tv_nsec; }; // 秒 + 纳秒(0~999,999,999)
```

| 参数 | 含义 |
|------|------|
| `req` | 指定睡眠时长 |
| `rem` | 被信号打断时写回剩余时间；不需要续睡可传 NULL |

核心优势：`usleep` 被打断后剩余时间丢了；`nanosleep` 用 `rem` 记录下来，可续睡：

```c
struct timespec req = {0, 50000000}, rem;              // 50ms
while (nanosleep(&req, &rem) == -1 && errno == EINTR)  // 被信号打断
    req = rem;                                          // 用剩余时间继续睡
```

### 项目中的等价替换

```c
// 原来：
usleep(200000 - distance * 1000);
// 等价 nanosleep：
struct timespec req = { .tv_sec = 0, .tv_nsec = (200 - distance) * 1000000L };
nanosleep(&req, NULL);
```

嵌入式/小项目 `usleep` 够用；严谨场景应换 `nanosleep`。

---

## 29. STM32 delay vs Linux sleep

### STM32 常见 delay

| 函数 | 来源 | 精度 | 实现 |
|------|------|------|------|
| `HAL_Delay(n)` | HAL 库 | 毫秒 | SysTick 中断递增 `uwTick`，while 自旋等到达目标值 |
| `delay_us(n)` / `delay_ms(n)` | 正点原子/自写 | 微秒 | DWT 周期计数器或 SysTick 忙等 |
| `vTaskDelay(n)` / `osDelay(n)` | FreeRTOS / CMSIS-RTOS | tick | 任务挂起，让出 CPU 给其他任务 |

### 根本区别

| | STM32 裸机 | Linux |
|------|-----------|-------|
| 底层机制 | **忙等**——CPU 空转循环数周期 | **睡眠**——内核把线程移出运行队列 |
| CPU 占用 | 100%（裸机就一个核全给它了） | 0%（线程挂起，CPU 干别的事） |
| 精度来源 | 硬件定时器 / SysTick / DWT | 内核 hrtimer |
| 典型调用 | `HAL_Delay(500)` | `usleep(500000)` / `nanosleep()` |

### 命名差异

STM32 上叫 `delay`（延时），Linux 上叫 `sleep`（睡眠）。目的相同（暂停一段时间），实现完全不同——裸机靠忙等死循环数时钟，Linux 靠内核调度挂起线程。

---

## 30. 设备文件是什么

### 概念

Linux 把物理设备抽象成文件，程序用普通文件操作（open/read/write/close）就能与硬件通信：

```
物理世界:  STM32 板子 ──串口线──→ 电脑 USB 口
                              ↓
Linux 抽象:              /dev/ttyUSB0   ← "设备文件"
                              ↓
程序:         open("/dev/ttyUSB0") → read/write → 与设备通信
```

### 项目中的用

[app_device.h:11](app/app_device.h#L11)：`char *filename`，调用者传什么就开什么：

| 文件路径 | 含义 |
|----------|------|
| `/dev/ttyUSB0` | USB 转串口（最常见） |
| `/dev/ttyS0` | 原生串口 |
| `/tmp/device.fifo` | 命名管道（测试用） |
| `test.dat` | 普通文件（开发调试用） |

### STM32 vs Linux 对比

| STM32 | Linux 网关 |
|-------|-----------|
| 读 `USART1->DR` 寄存器 | `read(device->fd, buffer, ...)` |
| 写 `USART1->DR` 寄存器 | `write(device->fd, buffer, ...)` |
| `USART_Init()` | `open("/dev/ttyUSB0", O_RDWR)` |
| `USART_DeInit()` | `close(device->fd)` |

STM32 操作外设靠读/写寄存器，Linux 操作外设靠读/写设备文件。

---

## 31. write() 返回值

```c
#include <unistd.h>
ssize_t write(int fd, const void *buf, size_t count);
```

| 情况 | 返回值 | 项目检查方式 |
|------|--------|-------------|
| 完全写入 | `== count` | `write_len == msg_len` ✓ |
| 短写 | `> 0 && < count` | `write_len != msg_len` → 报错 |
| 失败 | `-1` | `write_len != msg_len` → 报错 |

### 项目用法（app_device.c:165）

```c
int write_len = write(device->fd, chars_msg, msg_len);
if (write_len != msg_len) { /* 短写或失败一律报错 */ }
```

短写（如期望 128B 只写了 64B）理论上可补写，但设备文件短写概率很低，当前写法够用。

---

## 32. receive_msg_callback、send_task_func、write_task_func 三者关系

### 两条独立数据管道

```
上行（设备→云端）:
  读线程 → up_buffer → 线程池执行 send_task_func → MQTT → 云端

下行（云端→设备）:
  云端 → MQTT → receive_msg_callback → down_buffer → 线程池执行 write_task_func → 设备
```

### 各自身份

| 函数 | 管道 | 角色 | 执行位置 |
|------|------|------|----------|
| `send_task_func` | 上行 | 消费者 | 线程池工作线程 |
| `receive_msg_callback` | 下行 | 入口/生产者 | MQTT 库回调线程 |
| `write_task_func` | 下行 | 消费者 | 线程池工作线程 |

### 谁注册谁

```
read_thread_func → app_pool_registerTask(send_task_func)     ← 上行任务发起
receive_msg_callback → app_pool_registerTask(write_task_func) ← 下行任务发起
```

### receive_msg_callback 详细调用链

```
云端下发 → MQTT 库线程 → msgarrvd() → recv_callback(json) = receive_msg_callback
                                                          │
                                          jsonToChars → 写入 down_buffer
                                          app_pool_registerTask(write_task_func)
                                          return 0; // 快速返回，不阻塞
```

设计要点：
- 只做转发不做事（真正 write 留给 write_task_func）
- 快速返回不阻塞 MQTT 回调线程
- 对 MQTT 模块隐藏设备细节（依赖倒置）

### 三者从不直接互调

通过 **两个缓冲区 + 线程池** 解耦，生产者不关心消费者是谁，各自独立运行。

---

## 33. read_thread 读线程

### 创建与关闭

[app_device.c:225](app/app_device.c#L225)：`pthread_create(&device->read_thread, NULL, read_thread_func, NULL)`

[app_device.c:241](app/app_device.c#L241)：`pthread_cancel(device->read_thread)`（关闭时）

### 工作流程

```c
static void *read_thread_func(void *arg) {
    while (device->is_running) {                    // 循环直到 is_running=0
        char buffer[128];
        int len = read(device->fd, buffer, ...);    // 阻塞等待设备吐数据
        if (len > 0 && device->post_read)           // 有钩子 → 加工
            len = device->post_read(buffer, len);
        if (len > 0) {
            app_buffer_write(device->up_buffer, ...);// 写入上行缓冲区
            app_pool_registerTask(send_task_func);  // 投递发送任务给线程池
        }
    }
}
```

### 关键特点

- `read()` 是阻塞的，平时睡着，设备吐数据才醒，CPU 占用几乎为 0
- 它只负责"读 + 入队"，不负责发 MQTT（快活自己干，慢活丢给线程池）
- 退出方式：`is_running=0` + `close(fd)` 让阻塞的 read 出错返回

---

## 34. send_task_func 与 write_task_func（分线程任务函数）

### 它们不是线程，只是被线程池调用的普通函数

| | read_thread_func | send_task_func / write_task_func |
|------|-----------------|----------------------------------|
| 结构 | `while(1)` 死循环 | 一次性函数，执行完就 return |
| 生命周期 | 一直运行直到被取消 | 每次调用存活几毫秒 |
| 创建方式 | `pthread_create` | 打包成 `Task`，扔进线程池 |
| 身份 | **线程函数** | **普通任务函数** |

### 不需要 pthread_create 的原因

线程池在 `app_pool_init` 里早已创建好 N 个工作线程，它们循环调用 `mq_receive` 阻塞等任务：

```c
// 线程池工作线程（app_pool.c）
static void *thread_func(void *arg) {
    while (1) {
        mq_receive(mq, &task, ...);   // 阻塞等 Task
        task.func(task.arg);          // ← send_task_func 或 write_task_func 在这里被调用
    }
}
```

`send_task_func` / `write_task_func` 寄生在这些已有线程上，被调用、执行完、返回，工作线程继续回去 `mq_receive` 等下一单。

### 上行任务函数 send_task_func

```c
static int send_task_func(void *arg) {
    // ① 从 up_buffer 取一帧 → ② 字节转 JSON → ③ mqtt_send → ④ free
}
```

### 下行任务函数 write_task_func

```c
static int write_task_func(void *arg) {
    // ① 从 down_buffer 取一帧 → ② pre_write 钩子 → ③ usleep 补足 200ms → ④ write(设备)
}
```

### 各线程总结

```
pthread_create 只发生两次：
  app_pool_init:    创建 N 个工作线程（寄生 send_task_func / write_task_func）
  app_device_start: 创建 1 个读线程（运行 read_thread_func）

整个 app_device.c 里：
  1 个线程函数:   read_thread_func（有 while 循环，需 pthread_create）
  2 个任务函数:   send_task_func、write_task_func（一次性，被线程池调用）
  3 个回调函数:   delivered、msgarrvd、connlost、receive_msg_callback
```

---

## 35. is_running 竞态与先设后判

### 当前代码顺序（正确）

```c
device->is_running = 1;                            // 先设标志
pthread_create(&device->read_thread, NULL, ...);    // 再创线程
```

如果颠倒：新线程起来发现 `is_running==0`，`while` 直接跳过，线程瞬间死亡。

### 防重入问题

当前 `app_device_start` 先判后设，存在 TOCTOU 窗口——两个线程同时调 start 可能两次创建线程：

```c
// 当前：
if (device->is_running == 1) { ... return; }  // 先判
device->is_running = 1;                        // 后设 ← 窗口
```

改良为**先设后判**：

```c
int was = device->is_running;
device->is_running = 1;    // 先占位
if (was) { return; }       // 再判断 —— 杜绝窗口
```

严格多线程安全还需 `pthread_mutex`，但先设后判比先判后设可靠得多。

---

## 36. 线程池模块原理（app_pool.c）

### 核心：N 个常驻工作线程 + 一个 POSIX 消息队列

```
生产者（任何线程）                         消费者（N 个工作线程）
     │                                           │
     │ app_pool_registerTask(func, arg)           │
     │   → Task{func, arg}                        │
     │   → mq_send(mq, &task) ─────→ 消息队列 ←── mq_receive(mq, &task)
     │                                           │
     │                                           │ task.func(task.arg)
     │                                           │ 执行完毕 → 回去等下一单
```

### Task 结构体：把"要干什么"打包

```c
typedef struct {
    void *(*func)(void *);  // 函数指针
    void *arg;              // 参数
} Task;
```

生产者指定执行哪个函数+传什么参数，线程不管内容只管调用。

### POSIX 消息队列：任务缓冲管道

```c
mqd_t mq = mq_open("/app_pool_mq", O_CREAT | O_RDWR, 0666, &attr);
mq_send(mq, &task, sizeof(Task), 0);                    // 入队（生产者）
mq_receive(mq, &task, sizeof(Task), NULL);              // 出队（消费者，阻塞）
```

`mq_receive` 队列空时自动阻塞，不占 CPU；`mq_send` 后内核自动唤醒一个等待线程。

### 工作线程：死循环内阻塞等任务

```c
static void *thread_func(void *arg) {
    Task task;
    while (1) {
        mq_receive(mq, &task, sizeof(Task), NULL);  // 没任务就阻塞睡觉
        task.func(task.arg);                        // 有任务就执行
    }
}
```

N 个线程共享同一个 `mq`，内核调度：谁先从 `mq_receive` 醒来谁领走任务。

### 完整生命周期

```
app_pool_init(4)
  ├── mq_open("/app_pool_mq")    ← 创建消息队列
  ├── pthread_create × 4        ← 创建 4 个工作线程（都阻塞在 mq_receive）
  └── return 0

... 运行中 ...
app_pool_registerTask(func, arg) → mq_send → 内核唤醒某个线程执行

app_pool_close()
  ├── pthread_cancel × 4 + join  ← 取消等待
  ├── mq_close + mq_unlink       ← 关闭删除队列
  └── free(threads)
```

### 为什么用消息队列而非自己写锁+链表

| | 自己写 mutex+cond | 用 POSIX mq |
|------|-------------------|------------|
| 同步代码量 | 几十行 | 一行 mq_send + 一行 mq_receive |
| 阻塞等待 | 手动 cond_wait | mq_receive 自动阻塞 |
| 唤醒 | 手动 cond_signal | 内核自动唤醒 |

### 与每任务创建线程的对比

| | 每任务创建线程 | 线程池 |
|------|-------------|--------|
| 线程数 | 不可控，可能爆炸 | 固定 N 个 |
| 创建开销 | 每次 10~100μs + 8MB 栈 | 零（启动时一次性） |
| 上下文切换 | 线程越多越频繁 | 平稳可控 |

---

## 37. Task、app_pool_registerTask、thread_func 三者关系

### 一句话

**Task 是信封，app_pool_registerTask 是寄信人（生产者），thread_func 是收信人（消费者）。**

### 图解

```
┌──────────────────────────────────────────────────────────────────┐
│                        Task（消息载体）                           │
│  ┌──────────────────────────────────────────┐                   │
│  │ void *(*func)(void *)  ← 要执行的函数指针  │                   │
│  │ void *arg              ← 传给函数的参数    │                   │
│  └──────────────────────────────────────────┘                   │
│           ↑ 打包                                ↓ 拆包执行        │
│  app_pool_registerTask()                   thread_func()         │
│  ┌────────────────────┐              ┌──────────────────────┐    │
│  │ Task task;         │  ──mq_send→  │ Task task;           │    │
│  │ task.func = func;  │  [消息队列]   │ mq_receive(&task);   │    │
│  │ task.arg = argv;   │              │ task.func(task.arg); │    │
│  └────────────────────┘              └──────────────────────┘    │
│      生产者（调用方）                   消费者（线程池中的线程）    │
└──────────────────────────────────────────────────────────────────┘
```

### 各自角色

| 组件 | 身份 | 职责 |
|------|------|------|
| `Task` | 数据结构 | 把"干什么"（函数指针）和"用什么干"（参数）打包在一起 |
| `app_pool_registerTask` | 生产者 | 接收 func+arg → 填入 Task → `mq_send` 入队 |
| `thread_func` | 消费者 | `while(1)` 循环 → `mq_receive` 阻塞取 Task → 调用 `task.func(task.arg)` 执行 |

### thread_func 在哪里被使用

只在 `app_pool_init()` 的 `pthread_create(&threads[i], NULL, thread_func, NULL)` 中作为线程入口函数传入，`static` 限定文件内可见，外部无法引用。

### app_pool_registerTask 在哪里被调用

| 文件 | 行号 | 投递的任务 |
|------|------|-----------|
| `app_device.c:119` | `app_pool_registerTask(send_task_func, device)` | 上行：从 up_buffer 取数据 → MQTT 发布 |
| `app_device.c:208` | `app_pool_registerTask(write_task_func, device)` | 下行：从 down_buffer 取数据 → write 到设备 |
| `Test/app_pool_test.c:21` | `app_pool_registerTask(task_func, name)` | 测试：打印任务名和线程 ID |

---

## 38. mq_unlink 资源泄漏 Bug

### 问题代码（app_pool.c:39-43）

```c
threads = (pthread_t *)malloc(sizeof(pthread_t) * size);
if (threads == NULL)
{
    perror("malloc");
    mq_unlink(MQ_NAME);   // ❌ 只删名字，没关描述符
    return -1;
}
```

### 原因

`mq_unlink` 只是从系统中移除消息队列的名字，但此前 `mq_open` 返回的描述符 `mq` 仍然被进程持有。消息队列真正的销毁要等到**所有打开该队列的进程都 `mq_close` 之后**才会发生。这里缺少 `mq_close(mq)`，导致描述符泄露。

### 对比：app_pool_close 中的正确写法

```c
mq_close(mq);        // ✅ 先关描述符
mq_unlink(MQ_NAME);  // ✅ 再删名字
```

### 修复

```c
if (threads == NULL)
{
    perror("malloc");
    mq_close(mq);          // 先关闭描述符
    mq_unlink(MQ_NAME);    // 再移除队列名
    return -1;
}
```

---

## 39. 线程池的并发模型：竞争消费者

### 核心问题：多个线程是"一起干一个活"还是"各抢各的活"？

**各抢各的活。** 6 个线程全部阻塞在 `mq_receive` 上，当一条消息入队时，内核只唤醒**其中一个**线程来领取，其他线程继续阻塞等下一轮。

```
         ┌─→ thread-1: mq_receive(阻塞)
         │
mq_send ─┼─→ thread-2: mq_receive(阻塞)  ← 内核随机挑一个唤醒
         │
         ├─→ thread-3: mq_receive(阻塞)
         │
         └─→ thread-N: mq_receive(阻塞)
```

这是 POSIX 消息队列的**内置语义**：多读者共享同一队列时，每条消息只投递给一个读者。不需要额外的锁或调度逻辑。

### 测试代码验证

```c
app_pool_init(6);    // 6 个线程阻塞等待
for (int i = 0; i < 5; i++)
    app_pool_registerTask(task_func, name);  // 5 个任务
```

实际效果：5 个任务被 6 个线程竞争抢走，至少 1 个线程全程没抢到任务。每个 `task_func` 内部打印的 `tid` 各不相同，证明任务被分发到了不同线程。

### 空闲线程不占 CPU

`mq_receive` 是阻塞睡眠而非忙等——队列空时内核把线程移出运行队列（`TASK_INTERRUPTIBLE`），有新消息到达时才唤醒。0% CPU 占用。

---

## 40. mq_send 返回值与任务结果丢失

### mq_send 返回值

| 返回值 | 含义 |
|--------|------|
| `0` | 发送成功 |
| `-1` | 失败，`errno` 被设置 |

`app_pool_registerTask` 直接透传 `mq_send` 的返回值，调用方可据此判断投递是否成功。

### 阻塞风险

`mq_open` 时未设置 `O_NONBLOCK`，队列满（10 条消息）时 `mq_send` 会**阻塞调用方**直到有空位。如果调用方是主线程，可能导致程序整体卡死。

### 任务函数的返回值被丢弃

```c
static void *thread_func(void *arg)
{
    Task task;
    while (1)
    {
        mq_receive(mq, (char *)&task, sizeof(Task), NULL);
        task.func(task.arg);  // ← 返回 void*，直接被忽略
    }
}
```

这是 **fire-and-forget（投后即忘）** 模型：
- 调用方只能知道"任务有没有投递成功"（`mq_send` 返回值）
- 无法知道"任务执行结果是什么"（`task.func` 返回值被丢弃）
- 也无法知道 `mq_receive` 是否成功（返回值未检查）

适合日志写入、通知发送等不需要结果的场景；需要获取任务结果则需引入另一条回传通道。

---

# Git Commit API 分析（按时间顺序）

## Commit 1: 77f05ca — app_mqtt_test

**新增函数声明** (`app/app_mqtt.h`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `int app_mqtt_init(void)` | 初始化 MQTT 客户端连接（连接到 broker、订阅主题） |
| `void app_mqtt_close(void)` | 关闭 MQTT 连接并释放资源 |
| `int app_mqtt_send(char *json)` | 向 MQTT broker 发布一条 JSON 格式消息到推送主题 |
| `void app_mqtt_registerRecvCallback(int (*callback)(char *json))` | 注册接收消息的回调函数，当订阅主题收到消息时被调用 |

**新增宏定义** (`app/app_mqtt.h`)：

| 宏 | 值 | 含义 |
|----|-----|------|
| `ADDRESS` | `"tcp://192.168.159.1:1883"` | MQTT broker 地址 |
| `CLIENTID` | `"b253ba38-..."` | MQTT 客户端唯一标识 |
| `TOPIC_PULL` | `"remote_to_gateway"` | 订阅主题（云端下发） |
| `TOPIC_PUSH` | `"gateway_to_remote"` | 发布主题（网关上推） |
| `QOS` | `1` | 消息质量等级：至少一次 |
| `TIMEOUT` | `10000L` | 连接超时（毫秒） |

**新增测试函数** (`Test/app_mqtt_test.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `int recv_callback(char *json)` | 测试用的消息接收回调函数 |

---

## Commit 2: 32eb3ef — app_mqtt_test 改业务层回调函数名称

**无新增 API，仅重命名**：
- 将 `recv_callback` 重命名为 `app_recv_callback`，使其不与 `app_mqtt.c` 中内部的 `recv_callback` 变量同名，提升代码可读性。

---

## Commit 3: 2dac1d1 — 创建线程测试

**新增测试函数** (`Test/thread/01_create.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `void *thread_func1(void *arg)` | 第一个测试线程函数，打印线程 ID |
| `void *thread_func2(void *arg)` | 第二个测试线程函数，打印线程 ID |

> 使用 POSIX `pthread_create` / `pthread_join` API 创建和等待两个子线程。

---

## Commit 4: f51dbe3 — 取消线程测试

**新增函数** (`Test/thread/02_sum_sqr.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `int calc_sqr(int a)` | 模拟耗时计算（sleep 1秒），返回 a 的平方 |

**新增函数** (`Test/thread/02_sum_sqr_thread.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `int calc_sqr(int a)` | 模拟耗时计算，返回 a 的平方 |
| `void *calc_sqr_thread_fun(void *arg)` | 线程函数，计算数值平方并通过 `pthread_exit` 返回结果 |

**新增函数** (`Test/thread/03_concel.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `void *task(void *arg)` | 长时间运行的任务线程函数（sleep 3秒），用于演示 `pthread_cancel` 取消线程 |

> 演示 `pthread_cancel` + `pthread_join` + `PTHREAD_CANCELED` 判断线程是否被取消。

---

## Commit 5: 9aabbaa — 使用互斥锁 mutex 解决多线程竞争

**新增函数** (`Test/thread/04_race_condition.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `void *add_thread(void *argv)` | 不加锁地对共享变量执行 `+1`，暴露竞态条件 |

**新增函数** (`Test/thread/04_mutex_lock.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `void *add_thread(void *argv)` | 使用 `pthread_mutex_lock`/`pthread_mutex_unlock` 保护共享变量累加操作 |

**关键数据类型/宏** (`04_mutex_lock.c`)：

| 定义 | 说明 |
|------|------|
| `static pthread_mutex_t counter_mutex = PTHREAD_MUTEX_INITIALIZER` | 静态初始化互斥锁 |
| `#define THREAD_COUNT 20000` | 创建的线程数量 |

> 对比两个文件演示：无锁时 20000 个线程累加结果小于 20000（竞态导致丢失更新），加锁后结果为准确的 20000。

---

## Commit 6: 6ee8fef — 消息队列测试

**新增函数** (`Test/thread/05_mqueue_test.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `void *first_thread_func(void *arg)` | 接收线程，阻塞调用 `mq_receive` 读取消息队列中的消息 |
| `void *second_thread_func(void *arg)` | 发送线程，调用 `mq_send` 向消息队列发送一条字符串消息 |

**关键全局变量**：

| 定义 | 类型 | 说明 |
|------|------|------|
| `mq_name` | `const char *` | 消息队列名称 `"/test_queue"` |
| `mqd` | `mqd_t` | 消息队列描述符 |

> 演示 POSIX 消息队列的完整生命周期：`mq_open`（创建） -> `mq_send`（发送） -> `mq_receive`（接收） -> `mq_close`（关闭） -> `mq_unlink`（删除）。

---

## Commit 7: e5ab318 — 线程池测试

**新增类型定义** (`app/app_pool.h`)：

```c
typedef struct {
    void *(*func)(void *);  // 任务函数指针
    void *arg;              // 任务参数
} Task;
```

**新增函数声明** (`app/app_pool.h`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `int app_pool_init(int size)` | 初始化线程池，创建 size 个工作线程和一个 POSIX 消息队列 |
| `int app_pool_close()` | 关闭线程池，取消所有工作线程并清理消息队列 |
| `int app_pool_registerTask(void *(*func)(void *), void *argv)` | 向线程池提交一个任务（函数指针+参数），通过消息队列分发给空闲工作线程 |

**新增内部静态函数** (`app/app_pool.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `static void *thread_func(void *arg)` | 工作线程的主循环，阻塞等待消息队列中的 Task 并执行 |

**新增测试函数** (`Test/app_pool_test.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `void *task_func(void *arg)` | 测试任务函数，打印任务名称和线程 ID |

---

## Commit 8: b285b0c — 双缓冲机制测试

**新增类型定义** (`app/app_buffer.h`)：

```c
typedef struct {
    unsigned char *ptr;   // 数据指针
    int total_size;       // 缓冲区总容量（字节）
    int len;              // 当前已用长度
} SubBuffer;

typedef struct {
    SubBuffer *sub_buffers[2];   // 两个子缓冲区
    int read_index;              // 当前读缓冲区索引
    int write_index;             // 当前写缓冲区索引
    pthread_mutex_t read_lock;   // 读互斥锁
    pthread_mutex_t write_lock;  // 写互斥锁
} Buffer;
```

**新增函数声明** (`app/app_buffer.h`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `Buffer *app_buffer_init(int total_size)` | 分配并初始化双缓冲区，创建两个 SubBuffer 和两个互斥锁 |
| `void app_buffer_free(Buffer *buffer)` | 释放双缓冲区占用的所有内存 |
| `int app_buffer_write(Buffer *buffer, char *data, int data_len)` | 以 TLV 格式向写缓冲区追加一条消息（线程安全） |
| `int app_buffer_read(Buffer *buffer, char *data_buf, int buf_len)` | 从读缓冲区读取一条消息（线程安全），自动处理缓冲区切换 |

**新增内部静态函数** (`app/app_buffer.c`)：

| 函数签名 | 功能描述 |
|---------|---------|
| `static SubBuffer *sub_buffer_init(int total_size)` | 分配并初始化一个子缓冲区 |
| `static void swap_buffer(Buffer *buffer)` | 交换读写缓冲区索引，在双重锁保护下完成原子切换 |

**新增测试文件** (`Test/app_buffer_test.c`)：

无新增命名函数，`main()` 直接测试 `app_buffer_init` / `write` / `read` 完整流程。

---

## API 演进总结

| 阶段 | Commit | 新增的核心抽象 |
|------|--------|-------------|
| 1. MQTT 通信 | 77f05ca | MQTT 初始化/发送/接收回调 |
| 2. 多线程基础 | 2dac1d1, f51dbe3 | `pthread_create` / `pthread_join` / `pthread_cancel` |
| 3. 线程同步 | 9aabbaa | `pthread_mutex_lock` / `pthread_mutex_unlock` |
| 4. 线程间通信 | 6ee8fef | POSIX `mqueue`（`mq_open` / `mq_send` / `mq_receive`） |
| 5. 线程池 | e5ab318 | `Task` 结构体 + 消息队列驱动的固定大小线程池 |
| 6. 双缓冲区 | b285b0c | `SubBuffer` + `Buffer` + 读写锁分离 + TLV 帧格式 |

---

# 项目架构总结（2026-07-27）

## 项目定位

基于嵌入式 Linux 的智能网关（C 语言），目标硬件全志 V3s（ARM Cortex-A7）。通过蓝牙/串口连接非联网设备，经 MQTT 与云端双向通信。

## 目录结构

- `main.c` — 应用入口，调用 `app_runner_run()`
- `app/` — 9 个核心模块（app_runner / app_device / app_buffer / app_pool / app_mqtt / app_bt / app_serial / app_message / app_common）
- `Thirdparty/` — rxi/log.c + cJSON
- `toolchain/` — Linaro GCC 12.3.1 交叉编译工具链
- `Test/` — 单元测试 + 教学示例
- `output/` — 预构建的嵌入式系统镜像
- `daemon/` / `Init/` / `OTA/` — 预留未开发

## 核心数据流

```
上行：Device File ──read──> post_read hook ──> up_buffer ──> 线程池 ──> MQTT Publish ──> 云端
下行：云端 ──> MQTT Subscribe ──> 线程池 ──> down_buffer ──> pre_write hook ──write──> Device File
```

## 并发模型

| 线程 | 数量 | 职责 |
|------|------|------|
| 读线程 | 1 | 循环读取设备文件，经钩子处理后写入上游缓冲区 |
| 线程池工作线程 | N | 上行→MQTT发布；下行→设备写入 |
| MQTT 回调线程 | Paho管理 | 接收云端消息写入下游缓冲区 |

## 关键技术设计

- **双缓冲区（乒乓缓冲）**：两个 SubBuffer 交替读写，读/写持有不同互斥锁，互不阻塞。数据按 TLV 帧（1字节长度头+载荷）组织
- **插件式钩子**：Device.post_read / Device.pre_write 函数指针，蓝牙模块用 AT 命令实现
- **线协议**：3 字节头（conn_type/id_len/msg_len）+ 变长 id/msg 的紧凑二进制格式，与 JSON 互转
- **Fire-and-forget 任务**：线程池丢弃任务返回值
- **信号驱动退出**：SIGTERM/SIGINT 触发应用退出

## 开发进度

✅ 已完成：日志、JSON编解码、消息编解码、MQTT客户端、线程池、双缓冲区、设备抽象、蓝牙Mesh+AT命令、串口配置、应用编排器、信号处理、main入口

❌ 未开发：daemon（守护进程）、Init（启动脚本）、OTA（固件升级）

## 已知问题

1. `app_pool_init` malloc 失败时 mq_unlink 前未 mq_close，泄漏消息队列描述符
2. `app_device_start` 检查 is_running 与设置之间非原子（TOCTOU 竞态）
3. `app_device_init` 中 open() 返回值未检查；线程池 mq_receive 返回值未检查

---

# OTA 模块 — ota_http.c 函数实现分析（2026-08-01）

## 概述

OTA/ota_http.c 是基于 libcurl 的 HTTP 客户端层，提供固件信息查询和固件下载两个接口。头文件 ota_http.h 定义了两个 URL 宏和本地存储路径：

- `OTA_URL_FILEINFO` = `http://192.168.0.104:8000/fileinfo.json`（固件元信息）
- `OTA_URL_DOWNLOAD` = `http://192.168.0.104:8000/download/gateway`（固件下载）
- `OTA_LOCAL_FILE_PATH` = `/root/gateway.update`（本地保存路径）

## 函数实现

### write_callback — libcurl 写回调

```c
size_t write_callback(void *ptr, size_t size, size_t nmemb, void *userp)
```

每次 HTTP 响应到达时被 curl 调用：
- `data_len = size * nmemb` 计算实际字节数
- `memcpy(json_buf, data, data_len)` 拷入用户缓冲区
- `json_buf[data_len] = '\0'` 结尾补终止符
- 返回 data_len 告知 curl 成功；返回其他值 curl 视为出错

### ota_http_getJson — GET 获取 JSON

```c
char *ota_http_getJson(char *url)
```

用于查询固件更新信息的 HTTP GET 请求：

1. `curl_easy_init()` 创建会话
2. `CURLOPT_URL` 设置目标 URL
3. `CURLOPT_WRITEFUNCTION` 注册 write_callback 回调
4. `malloc(1024)` 分配 1KB 缓冲区作为回调参数
5. `curl_easy_perform()` 阻塞执行请求
6. 出错时 log_error + 返回 NULL
7. `curl_easy_cleanup()` 释放资源
8. 返回 JSON 字符串（调用者负责 free）

⚠️ 固定 1KB 缓冲区，超大 JSON 会溢出；失败时部分路径未释放 json 缓冲区。

### ota_http_download — 下载固件文件

```c
int ota_http_download(char *url, char *file_path)
```

GET 下载固件二进制到本地文件，返回 0 成功 / -1 失败：

1. `curl_easy_init()` 创建会话
2. `CURLOPT_URL` 设置下载 URL
3. `CURLOPT_WRITEFUNCTION` 设为标准库 `fwrite`（无需自定义回调）
4. `fopen(file_path, "wb")` 打开目标文件
5. `CURLOPT_WRITEDATA` 传 FILE* 指针
6. `curl_easy_perform()` 阻塞下载
7. `curl_easy_cleanup()` + `fclose(file)` 释放资源

### 两个函数对比

| | ota_http_getJson | ota_http_download |
|---|---|---|
| 用途 | 查询固件版本/元信息 JSON | 下载固件二进制文件 |
| URL | fileinfo.json | download/gateway |
| 写回调 | 自定义 write_callback → 内存 | 标准库 fwrite → 文件 |
| 数据容器 | malloc(1024) 缓冲区 | FILE* 文件指针 |
| 返回值 | char* / NULL | 0 / -1 |

## 调用关系

上层 ota_runner 先用 getJson 查询服务器固件版本，若需更新则用 download 下载 .update 文件到 OTA_LOCAL_FILE_PATH，后续替换/重启。

## 已知问题

- write_callback 固定 1KB 缓冲区，无分界大小检查，长 JSON 响应会导致缓冲区溢出
- getJson 中 malloc 的 json 在 curl_easy_perform 失败路径上未 free，造成内存泄漏

## libcurl 核心 API 详解

### curl_easy_setopt(curl, CURLOPT_URL, url)

告诉 curl **请求的目标地址**。指定 URL 后，`curl_easy_perform()` 会向该地址发起 HTTP 请求。

### curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback)

告诉 curl **收到响应数据后交给哪个函数处理**。签名为 `size_t(void *ptr, size_t size, size_t nmemb, void *userp)`，curl 每收到一块数据就调用一次该函数，由回调决定如何存储。如果不设此项，curl 默认将响应数据写到 stdout。

### curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)json)

告诉 curl **回调函数的第四个参数（userp）传什么**。这里传入 `json` 缓冲区指针，回调函数内部通过 `userp` 拿到它并写入数据。`getJson` 传内存指针、`download` 传 `FILE*` 指针，同一套回调机制适配不同存储目标。

### curl_easy_perform(curl)

**阻塞执行 HTTP 请求**，完成建连→发请求→收响应→写数据的全过程：

1. 解析 URL，建立 TCP 连接
2. 构造并发送 HTTP GET 请求报文
3. 接收响应头和数据，每收到一块数据就调用已注册的 `WRITEFUNCTION` 回调写入 `WRITEDATA` 指定的容器
4. 传输完毕或出错时返回

返回值类型为 `CURLcode` 枚举：
- `CURLE_OK`（0）— 成功
- 其他值 — 各类错误码，可用 `curl_easy_strerror(res)` 转换为可读字符串

调用前需完成三项配置（URL + WRITEFUNCTION + WRITEDATA），调用后需 `curl_easy_cleanup()` 释放资源。

### curl_easy_cleanup(curl)

释放 `curl_easy_init()` 创建的 CURL 句柄及其内部持有的所有资源（连接缓存、SSL 上下文等）。每个 `init` 必须对应一次 `cleanup`，否则内存泄漏。

### curl_easy_strerror(res)

将 `CURLcode` 错误码翻译为人类可读的字符串（如 `"Couldn't connect to server"`），用于日志输出和调试。仅用于可读显示，不应在程序逻辑中做字符串匹配。

### CURL* 与 URL 的区别

`curl` 变量（`CURL *`）是 libcurl 的**会话句柄**（不透明指针），不是 URL 字符串。url 字符串通过 `CURLOPT_URL` 设置进去，只是句柄内部配置的众多属性之一。

- `CURL *curl` — libcurl 会话对象，封装了一次 HTTP 请求的全部配置和状态
- `char *url` — 目标地址字符串

### 句柄 vs 指针

**本质相同**（都是指针），区别在于**是否暴露内部结构**：

| | 普通指针 | 句柄（不透明指针） |
|------|------|------|
| 内部结构 | 头文件中公开 | 对调用者隐藏 |
| 操作方式 | 可直接 `p->field` | 只能通过库函数 |
| 为什么 | 简单直接 | 库可随意改内部实现，不影响调用方代码 |
| 例子 | 自定义 `struct MyData *` | `CURL *`、`FILE *` |

日常交流中两者经常混用，说"句柄"强调的是"你不该碰它内部，只能通过 API 用"。

### fwrite — C 标准库文件写入函数

```c
size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream);
```

| 参数 | 含义 |
|------|------|
| `ptr` | 要写入的数据指针 |
| `size` | 每项大小（始终为 1 字节） |
| `nmemb` | 项数 |
| `stream` | 目标 `FILE*` 流 |
| 返回值 | 实际写入的项数 |

ota_http_download 中将其直接作为 curl 的回调：

```c
curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, fwrite);  // fwrite 签名正好匹配 WRITEFUNCTION 要求
curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);         // file 作为 fwrite 的第四个参数
```

签名 `size_t(void*, size_t, size_t, void*)` 天然匹配 curl 回调要求——curl 每收到一块数据就调用 `fwrite(ptr, size, nmemb, file)`，数据被顺序写入磁盘文件，无需自定义回调。

---

## OTA 版本管理模块（OTA/ota_version.c）

### 模块整体流程

```
获取远程 JSON → 解析版本号(major.minor.patch) → 版本比较 → [无需更新] 返回 0
                                                    ↓
                                              [需要更新]
                                                    ↓
                                              下载固件文件
                                                    ↓
                                         计算本地文件 SHA1 哈希
                                                    ↓
                                        SHA1 比对: 相同 → reboot() 重启
                                                 不同 → 删除文件, 返回 -1
```

### get_file_sha() — 计算文件 SHA1 哈希

对文件内容分块计算 SHA1（40 位十六进制字符串），用于下载文件的完整性校验：

1. `fopen(filepath, "rb")` 二进制模式打开
2. 分配 32KB 堆缓冲区，循环 `fread` 分块读取
3. 每块数据用 `EVP_DigestUpdate` 增量更新哈希
4. `EVP_DigestFinal_ex` 得到 20 字节摘要
5. `sprintf("%02x")` 把每字节转 2 位十六进制字符，得到 41 字节输出串（含结尾 `\0`）

返回值是 `malloc` 分配的字符串，调用者需 `free()` 释放。

### 语义化版本号比较

三级优先级比较：先主版本，再次版本，最后修订版本：

```c
if (VERSION_MAJOR > version_major || 
    (VERSION_MAJOR == version_major && VERSION_MINOR > version_minor) || 
    (VERSION_MAJOR == version_major && VERSION_MINOR == version_minor && VERSION_PATCH >= version_patch))
```

**易错点：** 最后一级必须用 `>=` 而不是 `>`，否则版本完全相等时（如 3.1.0 == 3.1.0）会误判为"需要更新"，导致每次启动都重复下载固件。

### OpenSSL 3.0 SHA1 旧 API 迁移到 EVP_Digest

OpenSSL 3.0 起 `SHA1_Init/SHA1_Update/SHA1_Final` 被标记废弃（`-Wdeprecated-declarations` 警告）。现代写法使用 EVP 通用摘要接口：

| 旧 API（废弃） | 新 API（EVP） | 说明 |
|------|------|------|
| `SHA_CTX ctx; SHA1_Init(&ctx)` | `EVP_MD_CTX *ctx = EVP_MD_CTX_new();` + `EVP_DigestInit_ex(ctx, EVP_sha1(), NULL)` | 初始化上下文 |
| `SHA1_Update(&ctx, data, len)` | `EVP_DigestUpdate(ctx, data, len)` | 增量输入数据 |
| `SHA1_Final(hash, &ctx)` | `EVP_DigestFinal_ex(ctx, hash, &hashLen)` | 得到摘要，长度由 `hashLen` 输出参数给出 |
| （无需显式释放） | `EVP_MD_CTX_free(ctx)` | 释放上下文 |

EVP 是**算法无关**的通用接口，换成 MD5/SHA256 只需把 `EVP_sha1()` 换成 `EVP_sha256()`，其余代码不变。摘要缓冲区用 `EVP_MAX_MD_SIZE`（64 字节）定长即可容纳任何算法。

### reboot() 系统调用

```c
reboot(RB_AUTOBOOT);
```

内核提供的重启调用，`RB_AUTOBOOT` 表示正常重启（等效 `reboot` 命令）。固件验证通过后调用，由启动脚本负责用新固件替换旧程序。需要 `#include <sys/reboot.h>`，一般需要 root 权限。

### 内存泄漏易错点

`cJSON_Parse` 返回的 `root`（`cJSON_Delete` 释放）和 HTTP 接口返回的 `json` 字符串（`free` 释放），在函数内**每个提前 `return` 的分支**都要释放：

- "已是最新版本" 提前返回 → 必须 `free(json) + cJSON_Delete(root)`
- "下载失败" 提前返回 → 同上
- 注意区分 `cJSON_Delete`（cJSON 树用）和 `free`（普通 malloc 内存用）

排查方法：函数体里数一下 `malloc/cJSON_Parse` 出现次数，和 `free/cJSON_Delete` 出现次数对不上就说明有泄漏分支。

---

## makefile 排错：权限不够 / 错误 127

### 现象

```
OTA/ota_http.c OTA/ota_http.h Thirdparty/log/log.h Thirdparty/log/log.c
make: OTA/ota_http.c: 权限不够
make: *** [makefile:58：ota_version_test] 错误 127
```

### 原因

makefile 规则中，依赖行和命令行**以 Tab 开头区分**。本例中：

```makefile
ota_version_test: Test/ota_version_test.c $(ota_version) $(json)
	$(ota_http) $(log)          ← 以 Tab 开头，被当作 shell 命令执行！
	-$(CC) $^ -o $@ ...
```

`$(ota_http)` 展开为 `OTA/ota_http.c OTA/ota_http.h`，shell 把 `.c` 文件当可执行文件运行，但它没有 x 权限（`-rw-rw-r--`），于是报"权限不够"，shell 命令失败退出 → make 报错误 127（127 = 命令执行失败）。

### 修复

把误写成命令行的变量展开合并到依赖行：

```makefile
ota_version_test: Test/ota_version_test.c $(ota_version) $(json) $(ota_http) $(log)
	-$(CC) $^ -o $@ -Iapp -IOTA -I Thirdparty -lcurl -lcrypto
```

### makefile 语法要点回顾

| 符号 | 含义 |
|------|------|
| 行首 Tab | 该行是 shell 命令（配方 recipe） |
| 无 Tab | 目标/依赖声明或变量定义 |
| `-` 前缀 | 该命令失败也继续执行（如测试编译失败不中断 make） |
| `$^` | 所有依赖文件列表 |
| `$@` | 目标名 |
| `-I` 目录 | 头文件搜索路径 |
| `-l` 库名 | 链接库（如 `-lcurl`、`-lcrypto`、`-lpaho-mqtt3c`） |

---

## 守护进程 daemon 模块（daemon_runner.c + daemon_sub_process.c）

### 整体作用

嵌入式网关上的**进程看门狗（supervisor）**：守护 `app`（主业务）和 `ota`（在线升级）两个子进程。同一个可执行文件 `/usr/bin/gateway`，靠参数区分运行模式（`gateway app` / `gateway ota`）。子进程挂了自动拉起，累计异常退出超过 10 次则 `reboot(RB_AUTOBOOT)` 重启整机——嵌入式设备无人工值守，重启是最后的自愈手段。

### daemon_runner.c 六步流程

```c
daemon(0, 1);          // 后台化：nochdir=0 → 工作目录切到 /；noclose=1 → 不自动重定向标准流（后面手动做）
close(STDIN_FILENO); close(STDOUT_FILENO); close(STDERR_FILENO);
open("/dev/null", O_RDWR);                    // 得到 fd 0（stdin），丢弃数据
open(LOG_FILE, O_CREAT|O_WRONLY|O_APPEND, 0644); // 得到 fd 1（stdout）→ 日志文件
open(LOG_FILE, O_CREAT|O_WRONLY|O_APPEND, 0644); // 得到 fd 2（stderr）→ 日志文件
signal(SIGTERM, stop_handler); // 终止信号 → is_running = 0
sub_processes[0] = daemon_sub_process_init("app");
sub_processes[1] = daemon_sub_process_init("ota");
while (is_running) { for(...) daemon_sub_process_checkStart(...); sleep(2); }
for(...) daemon_sub_process_exit(...);
```

要点：

- **重定向原理**：`open()` 总是返回当前最小的可用 fd。先关 0/1/2，再 open 三次，就依次拿到 fd 0、1、2。
- `daemon()` 内部做了 fork（父进程退出）+ setsid（脱离控制终端成为新会话首进程）。
- `daemon()` 之后 fork 出来的子进程（gateway app/ota）会**继承**重定向好的标准流，所以子进程的 printf 日志也自动写进 gateway.log。
- 注意：代码注释写的"参数 1 0"与实际调用 `daemon(0, 1)` 不符，且语义描述是反的（0 才表示切换目录/关闭）。

### daemon_sub_process_checkStart 看门狗核心

```c
if (pid > 0 && waitpid(pid, &exit_status, WNOHANG) == 0)
    return 0;                       // 还活着，不管
if (exit_status != 0) {             // 已挂且是异常退出
    if (++fail_count > MAX_FAIL_COUNT) {  // > 10 次
        log_error("...重启系统");
        reboot(RB_AUTOBOOT);        // 重启整机
    }
}
pid = fork();                       // 拉起子进程
if (pid == 0) {
    char *argv[] = {EXE_NAME, cmd_param, NULL};
    execve(EXE_NAME, argv, NULL);   // 执行 /usr/bin/gateway app|ota
    _exit(EXIT_FAILURE);            // exec 失败（exec 成功则本行不执行）
}
```

`waitpid` 三返回值：`0`=还活着、`>0`(等于 pid)=已退出(状态写入 exit_status)、`-1`=出错。异常退出 = 非 0 退出码或被信号杀死。`_exit` 不刷新 stdio 缓冲区、不调用 atexit，fork 出的子进程里必须用它（用 `exit` 会把父进程缓冲的数据重复写出）。

### 易错点 / 隐患

1. **`fail_count` 从不复位**——累计（而非连续）失败 10 次就重启，即使中间正常跑了很久。
2. **`exit_status` 初始为 0**：若 `waitpid` 返回 -1（如子进程被外部收尸），exit_status 仍为 0，这次失败不计入次数。
3. **`kill(-1, SIGTERM)` 风险**：若 `daemon_sub_process_exit` 在进程从未启动（pid=-1）时被调用，`kill(-1,...)` 会向**所有**能发信号的进程广播 SIGTERM，后果严重。正常流程下先 checkStart 过所以 pid 有效，但属于隐患。
4. 信号处理函数里的 `is_running` 严格来说应声明为 `volatile sig_atomic_t`；注册信号建议用 `sigaction` 代替 `signal`（跨平台语义不稳定）。
5. `execve(..., NULL)` 的 envp 传 NULL 表示**不继承环境变量**，子程序若依赖环境变量会出问题。

---

## gateway_test：整个项目的统一入口（makefile 集成测试）

makefile 第 72-75 行把 `Test/gateway_test.c` + `$(OBJS)`（全部 app/OTA/daemon/Thirdparty 源码）编译成单个二进制 `gateway_test`，然后 `./gateway_test daemon` 运行。

`Test/gateway_test.c` 的 `main` 就是**真实 /usr/bin/gateway 的等价入口**，靠 `argv[1]` 分发：

| 参数 | 调用 | 功能 |
|------|------|------|
| `app` | `app_runner_run()` | 主业务模块 |
| `ota` | `ota_version_checkDailyUpdate()` | OTA 每日检查更新 |
| `daemon` | `daemon_runner_start()` | 启动守护进程（看门狗） |
| `version` | `ota_version_printVersion()` | 打印版本号 |
| 其他 | 报错提示 | |

注意：`./$@ daemon` 没有 `-` 前缀（失败会中断 make），且 daemon 模式是死循环——`make gateway_test` 会一直挂着不返回，直到 daemon 收到 SIGTERM；后面的 `-rm $@` 永远执行不到。

---

## 网关项目能否在香橙派3B上运行（2026-09-08 问答）

### 结论
**能跑，但要适配**：原目标硬件是全志 V3s（ARM Cortex-A7，32 位 armhf），香橙派 3B 是瑞芯微 RK3566（ARM Cortex-A55，64 位 aarch64），二进制不通用。但项目代码是纯 C + POSIX（termios/线程/socket/curl/paho），无任何架构相关代码，可移植性好。

### 方案对比
- **方案 A（推荐）**：交叉工具链换成 `aarch64-linux-gnu-gcc` 重新编译；paho-mqtt3c/curl/openssl 在 3B 上 `apt install libpaho-mqtt3c-dev libcurl4-openssl-dev libssl-dev` 装 aarch64 版。
- **方案 B（不推荐）**：保留 armhf 二进制 + 系统开 multiarch（A55 支持 AArch32、内核有 CONFIG_COMPAT 就能执行），但要 `dpkg --add-architecture armhf` 装一堆 `:armhf` 兼容库，且 glibc 版本要匹配编译 sysroot（本工程是 glibc 12.3.1），折腾。

### 必须适配的硬件/环境点
1. **串口**：V3s 用 `/dev/ttyS1` 接外置 AT 串口蓝牙模块；3B 的 UART 要先用设备树 overlay / armbian-config 使能引脚复用，节点号可能不是 ttyS1 → 改 `app/app_runner.h` 的 `DEVICE_FILE` 宏。
2. **蓝牙**：项目用的是外接串口 BLE 模块（AT 命令），不是 SoC 自带蓝牙；3B 无板载蓝牙，接同一模块到 UART 即可，代码不用动。
3. **服务器 IP**：MQTT broker（`app/app_mqtt.h`，原 192.168.159.1 是电脑 IP）、OTA 服务器（`OTA/ota_http.h`，192.168.0.104）改为目标局域网实际地址。
4. **开机启动**：`Init/S99gateway` 用 start-stop-daemon，Debian/Ubuntu 系直接放 `/etc/init.d/` + `update-rc.d` 即可；daemon 模块的 `reboot(RB_AUTOBOOT)` 重启整机也通用。
5. **glibc 版本**：编译用 sysroot 的 glibc 较新（gcc 12.3.1），部署系统需 ≥ 对应版本（Ubuntu 22.04+/Debian 12 无问题）。

### 知识点：ARM 生态速记
- `arm-linux-gnueabihf`（armhf）= 32 位 ARMv7 + 硬浮点；`aarch64-linux-gnu` = 64 位 ARMv8。
- 64 位核（如 A55/A53）多数支持 AArch32 执行模式，但跑 32 位程序需要内核 CONFIG_COMPAT + 系统里装 32 位库（multiarch）。
- 香橙派 3B：RK3566，四核 A55，官方系统是 Debian/Ubuntu aarch64。

---

## 项目能否不用板子直接跑（2026-09-11 问答）

### 结论
**能跑，而且现在就能在本机编译通过。** 但 `daemon` 子命令有把电脑搞重启的风险，见下面第 4 条。

### 1. 编译：本来就是本机 gcc，不是交叉编译
- `makefile:1` 是 `CC := gcc`，直接调本机编译器；`toolchain/`、`sysroot/` 两个目录里只有几个 `crt*.o` 桩文件（且已被 `.gitignore` 忽略），不是可用的交叉工具链。
- 实测本机编译通过：
  ```bash
  gcc main.c app/*.c OTA/*.c daemon/*.c Thirdparty/log/log.c Thirdparty/cJSON/cJSON.c \
      -o gateway_test -IThirdparty -Iapp -IOTA -Idaemon -lpaho-mqtt3c -lcurl -lcrypto
  ```
- 三个外部库本机已装齐：`libpaho-mqtt3c`、`libcurl`、`libcrypto`。

### 2. 唯一的硬件依赖是 `/dev/ttyS1`，而且它不会让程序崩
- `app/app_runner.h:3` 的 `DEVICE_FILE "/dev/ttyS1"`。
- 本机确实有 `/dev/ttyS1` 节点（`crw-rw---- root dialout`），但当前用户 `gxay` **不在 dialout 组**，`open()` 会 EACCES 失败。
- 关键：`app/app_device.c` 里 open 失败的判断被注释掉了 → `fd = -1` 也照样往下走，后面的 `tcgetattr`/`tcflush` 报错但程序不退出。所以**不会崩，只是收不到真实数据**。
- 想真跑通收发，用虚拟串口对模拟蓝牙模块：
  ```bash
  sudo apt install socat
  socat -d -d pty,raw,echo=0 pty,raw,echo=0     # 会打印两个 /dev/pts/N
  ```
  然后把 `DEVICE_FILE` 改成其中一个从设备路径（宏在头文件里，只能改代码重新编译）。

### 3. 网络依赖：把服务器地址改回本机
- MQTT broker `app/app_mqtt.h:4` 是 `tcp://192.168.159.1:1883` —— VMware NAT 网段，说明原来 broker（mosquitto）就跑在电脑上。
- OTA 服务器 `OTA/ota_http.h:3-4` 是 `http://192.168.0.104:8000/...`，对应一个 `python3 -m http.server 8000`。
- 不用板子时都改成 `127.0.0.1` 最省事：`sudo apt install mosquitto` + `python3 -m http.server 8000`。

### 4. ⚠️ `daemon` 子命令会重启电脑
- `daemon/daemon_sub_process.h:4` 写死 `EXE_NAME "/usr/bin/gateway"`，本机**不存在**这个文件。
- 于是子进程 `execve` 失败 → `_exit(EXIT_FAILURE)` → 每 2 秒一轮 → `fail_count` 很快超过 `MAX_FAIL_COUNT`(10) → 走 `reboot(RB_AUTOBOOT)`。
- **约 22 秒**（11 轮 × 2 秒）就会触发重启调用。
- 普通用户跑：`reboot()` 需要 `CAP_SYS_BOOT`，返回 EPERM，**不会真重启**，只是刷错误日志。
- **`sudo` 跑（或装成开机脚本跑）就会真的把电脑重启掉** —— 别这么干。
- 非要在本机测 daemon，先把 `EXE_NAME` 改成实际二进制路径（头文件里第 5 行有注释掉的测试写法），再把 `daemon/daemon_runner.h:3` 的 `LOG_FILE "/home/root/gateway.log"` 改成存在的目录（`/home/root` 在本机不存在，open 失败且返回值没检查 → 日志直接丢）。

### 5. 各子命令在本机的可用性
| 子命令 | 本机可用性 |
| --- | --- |
| `./gateway_test version` | ✅ 实测可用，输出 `当前版本号: 3.1.0` |
| `./gateway_test ota` / `update` | ⚠️ 要先把 OTA 地址改到本机并起 HTTP 服务 |
| `./gateway_test app` | ⚠️ 能起来、不崩，但要虚拟串口 + 本机 mosquitto 才有真实收发 |
| `./gateway_test daemon` | ❌ 见第 4 条，有重启风险 |

### 一句话
项目的业务代码是纯 POSIX（termios / 线程 / socket / curl / paho），没有任何架构相关代码，**本机（x86 Linux 桌面）跑得通**；要动的只有三个宏：串口路径、MQTT 地址、OTA 地址，外加 daemon 的 `EXE_NAME` / `LOG_FILE`。

---

## PC 上不接板子跑通完整链路（2026-09-12 实操记录）

### 结论
**跑通了，上下游全部验证通过，且一行源码都没改。** 关键在于：真正能跑的入口不是 `gateway_test`，而是 `Test/app_device_test.c`。

### 三个决定性发现

1. **MQTT broker 是现成的**。`app/app_mqtt.h:4` 里硬编码的 `192.168.159.1:1883` 实测是活着的 broker，裸 socket 发 CONNECT 收到 `20 02 00 00`（CONNACK，返回码 0 = 匿名连接被接受）。所以**不用装 mosquitto，也不用改地址**。
2. **主流程 `./gateway_test app` 是断的**。`app_mqtt_init()` 和 `app_pool_init()` 在整个仓库的生产代码路径里**从来没有被调用过**，只在 `Test/app_device_test.c:8-9` 出现。而 `app/app_runner.c` 的注释写着"初始化设备, 内部初始化线程池和 mqtt"——说明这是漏了，不是有意设计。所以走 `gateway_test app` 永远不会连 MQTT。
3. **`Test/app_device_test.c` 才是设计好的 PC 调试入口**。它自己补上了 mqtt/pool 初始化，并且把"设备文件"写成一个**普通文件** `/home/gxay/桌面/gateway/test_dev_file`——`.gitignore` 里早有 `/test_dev_file`，证明这条路本来就是留给自己在电脑上跑的，不需要串口。

### 完整命令

```bash
cd /home/gxay/桌面/gateway

# 1. 编译。不要用 make app_device_test：那个目标末尾有 -./$@ 而测试里是 sleep(10000)，会挂住终端
gcc Test/app_device_test.c \
    app/app_device.c app/app_bt.c app/app_serial.c app/app_buffer.c \
    app/app_pool.c app/app_message.c app/app_common.c app/app_mqtt.c \
    Thirdparty/log/log.c Thirdparty/cJSON/cJSON.c \
    -o app_device_test -IThirdparty -Iapp -lpaho-mqtt3c -lpthread

# 2. 建设备文件（路径在测试里硬编码）
touch test_dev_file

# 3. 后台运行
./app_device_test > /tmp/app.log 2>&1 &

# 4. 上行：往设备文件追加一帧，程序会读到并发布到 gateway_to_remote
printf '\xf1\xdd\x07\x23\x23\xff\xffABC' >> test_dev_file

# 5. 下行：向 remote_to_gateway 发 JSON，程序会转成 AT 指令写回设备文件
#    （本机没装 mosquitto 客户端，用 LLCOM 或裸 socket 脚本发）
```

### 实测日志

启动：
```
DEBUG app/app_mqtt.c:108: MQTT初始化成功
DEBUG app/app_pool.c:49: 线程池初始化成功
ERROR app/app_serial.c:117: tcgetattr error          ← 正常，普通文件不是 tty
ERROR app/app_bt.c:121: 蓝牙初始化失败                 ← 正常，没有真蓝牙模块
DEBUG app/app_device.c:224: 设备启动成功
```

上行（追加帧之后）：
```
DEBUG app/app_mqtt.c:145: MQTT发布消息成功: {"conn_type":1,"id":"2323","msg":"414243"}
DEBUG app/app_mqtt.c:32: 消息已送达                   ← QOS 1 的 broker 确认回调
```

下行（发 JSON `{"conn_type":1,"id":"2323","msg":"68656c6c6f"}` 之后）：
```
DEBUG app/app_buffer.c:98: 写数据成功解锁, data=##hello
DEBUG app/app_device.c:171: 向设备文件写入数据成功: AT+MESH
```
设备文件末尾实际内容（`od -c`）：
```
A B C  A T + M E S H \0 # # h e l l o \r \n
```

### 踩到的四个坑

1. **日志在 `AT+MESH` 后被截断**，不是 bug。`app/app_bt.c:84` 的 `memcpy(blue_data, "AT+MESH", 8)` 把字符串结尾的 `\0` 一起拷进去了，所以真实写出的字节是 `AT+MESH\0##hello\r\n`，NUL 把 printf 的输出截断了。这与 `app/app_bt.c:68` 注释里的协议样例 `41 54 2b 4d 45 53 48 00` 一致，**是有意为之**。
2. **AT 配置指令会被写进设备文件**。因为 `app_bt_status` / `app_bt_rename` 等函数直接 `write(device->fd, ...)`，而设备文件就是普通文件、没有真模块消费它们。启动时那 52 字节的 `AT\r\n` `AT+NAMEatguigu\r\n` `AT+NETID1234\r\n` `AT+MADDR0001\r\n` 全留在文件里了。
3. **一个核 100% 空转**。普通文件读到 EOF 后 `read()` 立刻返回 0，而 `app/app_device.c:104` 是 `while (device->is_running)` 死循环。功能不受影响，但白烧一个核。想避免就把设备文件换成 `mkfifo` 建的命名管道（`read()` 会阻塞）。
4. **`daemon` 子命令别在本机跑**，理由见上一节（`EXE_NAME` 不存在 → 约 22 秒后触发 `reboot(RB_AUTOBOOT)`，加 `sudo` 跑会真重启）。

### 分工说明
用户 PC 主机上装的是 **LLCOM**（串口/MQTT 调试工具，是客户端不是 broker），所以在 LLCOM 里订阅 `gateway_to_remote` 就能看到上行 JSON、往 `remote_to_gateway` 发 JSON 就能触发下行。本机（Linux）没装 mosquitto 客户端，验证时用了一个裸 socket 手搓 MQTT 报文的小脚本（临时放在 `/tmp/mqtt_cli.py`，没进仓库）。

## 一句话概括当前项目功能（2026-09-13 问答）

**一句话**：基于全志 V3s（ARM Cortex-A7）的嵌入式 Linux 智能网关——把不具备联网能力的设备（BLE Mesh 蓝牙 / 串口）经「设备文件 ↔ 双缓冲数据管道 ↔ MQTT」双向桥接到云服务器，并自带守护进程与 OTA 远程升级能力。

拆成三个子命令：
- `./gateway app` —— 核心网关：读线程把设备原始数据经 `post_read` 钩子转成线协议帧进上行缓冲区，线程池取出后用 MQTT 发布；下行则 MQTT 回调经 `pre_write` 钩子（编成 `AT+MESH=...`）写回设备文件。插件式钩子让蓝牙/串口可切换。
- `./gateway daemon` —— 守护进程：后台化、日志重定向到 `/home/root/gateway.log`、守护 2 个子进程。
- `./gateway ota | update | version` —— OTA：比对远端版本号 → 下载 → 校验码比对 → 退出，由 `Init/S99gateway` 开机脚本用 `gateway.update` 替换旧程序。

## ADDRESS / CLIENTID 从哪来（2026-09-13 问答）

两行都在 `app/app_mqtt.h:4-5`，由 commit `77f05ca`（2026-07-01，app_mqtt_test）引入，是**照抄教程项目时手填的常量，不是从 broker 动态获取的**。

**`ADDRESS "tcp://192.168.159.1:1883"`** —— 即 MQTT 服务器地址。
- `192.168.159.1` 是 **VMware NAT（vmnet8）虚拟网卡的网关地址**，也就是开发者 PC 在这个虚拟网段里的地址。说明当年 mosquitto broker 就跑在电脑上，板子/虚拟机经 NAT 网段访问它（佐证见 note.md「不用板子直接跑」一节：该地址实测仍有一个活着的 broker，裸 socket CONNECT 能收到 CONNACK）。
- 另外设备名 `AT+NAMEatguigu`（app_bt.c）表明这是**尚硅谷教程项目**，IP 是教学环境里老师 PC 的地址。
- 格式由 Paho 规定：`MQTTClient_create(&client, ADDRESS, ...)` 的 serverURI 必须是 `协议://主机:端口`，此处即 TCP + 1883 标准 MQTT 端口。

**`CLIENTID "b253ba38-daf6-4b37-984f-5d8fdc6a1cfb"`** —— 即 MQTT 客户端标识。
- 这是一个**随机生成的 UUID v4**：第三段以 `4` 开头（版本位）、第四段以 `9` 开头（RFC4122 variant 位），符合 v4 规范。用 `uuidgen`、在线 UUID 生成器或 Paho 的自动生成都能得到这种串。
- MQTT 协议只要求 clientId 在**同一 broker 上唯一**，内容本身无意义。同一个 clientId 重复连接会导致旧连接被 broker 踢下线，所以每个客户端要填不同的串。
- 佐证：`Test/mqtt_test.c:5-6` 用的是 `...5d8fdc6a1cf` **a**（只差最后一位 f→a），显然是从上面那个 UUID 复制后改一位，好让测试客户端不把网关客户端踢掉。

**换 broker 时改哪里**：`app/app_mqtt.h:4-5`（MQTT 地址/ID）、`OTA/ota_http.h:3-4`（OTA 服务器）。真机部署到别的局域网要改成目标网段实际地址；本机自测改成 `tcp://127.0.0.1:1883` 最省事。

## app_mqtt.c 里的 static 函数是不是 Paho 库的（2026-09-13 问答）

**结论：不是。** 那三个 static 函数（`delivered` / `msgarrvd` / `connlost`）是**我们自己写的代码**，只是名字和骨架抄自 Paho 官方示例。库真正提供的东西只有三样：

1. **函数指针类型**（规定回调签名必须长这样）：`/usr/include/MQTTClient.h:360` `MQTTClient_messageArrived`、`:382` `MQTTClient_deliveryComplete`、`:399` `MQTTClient_connectionLost`
2. **注册接口** `MQTTClient_setCallbacks(client, ctx, connlost, msgarrvd, delivered)` —— 把我们的函数指针交给库
3. **初始化宏** `MQTTClient_message_initializer`(`:328`)、`MQTTClient_connectOptions_initializer`(`:963`)

**调用方向是反的：库调我们。** Paho 内部接收线程 → `msgarrvd` → 我们注册的 `recv_callback` → app_bt 的下行钩子。

### 「官方示例」在哪里

Paho 把示例代码**原文贴在头文件的 doxygen `@code` 块里**，所以能直接对上看：
- `/usr/include/MQTTClient.h:1660/1666/1676`（async publication example）与 `:1769/1775/1785`（async subscription example）里就有 `void delivered(...)` / `int msgarrvd(...)` / `void connlost(...)`。
- 我们的 `connlost`（app_mqtt.c:67-71）几乎是逐字照抄示例 `:1676-1680` 的 `printf("\nConnection lost\n"); printf("     cause: %s\n", cause);`，只去掉了第二行的缩进空格。
- 我们的 `msgarrvd` / `delivered` 保留了签名和骨架，把函数体换成了真实逻辑（调 `recv_callback`、`log_debug`）。

### 顺带：ADDRESS/CLIENTID 的宏名也来自同一份示例

示例里是 `#define ADDRESS "tcp://mqtt.eclipse.org:1883"`（`:1584`）、`#define CLIENTID "ExampleClientPub"`（`:1585`）、`#define QOS 1`、`#define TIMEOUT 10000L`（`:1588-1589`）——和 app_mqtt.h 的宏名、连 `QOS 1` / `TIMEOUT 10000L` 的取值都一模一样。我们只是把 ADDRESS 换成自己 PC 的 IP、CLIENTID 换成随机 UUID。

### `static` 也不是库的要求

对比 `Test/mqtt_test.c:14/18/28`：同样的三个回调**没有 static**（与示例一致）。app_mqtt.c 里是作者自己加的：
- **函数加 static** = 内部链接，符号不出本文件，避免 `delivered`/`msgarrvd`/`connlost` 这种大众名跟别的 .c 撞符号。目前 makefile 里 app_mqtt.c 与 mqtt_test.c 从不一起链接（`mqtt_test` 只编 Test/mqtt_test.c），所以没暴露冲突；但 `gateway_test` 把 `$(OBJS)` 全链在一起，将来谁再写个同名非 static 函数就会重复定义报错。
- **变量加 static**（`client` / `conn_opts` / `pubmsg` / `recv_callback`）= 模块级单例：这个模块只支持一个 MQTT 客户端连接，且 `conn_opts` 状态会在多次 init 之间累积保留（示例的做法，非库要求）。

| 名字 | 类型 | 来源 | 属于 Paho 库？ |
|------|------|------|----------------|
| `delivered` | 函数 | 抄示例 `:1660`，函数体换成 log_debug | ✗ 我们的代码，被库回调 |
| `msgarrvd` | 函数 | 抄示例 `:1666`，函数体换成调 `recv_callback` | ✗ 同上 |
| `connlost` | 函数 | 抄示例 `:1676`，几乎逐字 | ✗ 同上 |
| `client` / `conn_opts` / `pubmsg` | 变量 | 变量是示例同名；**初始化宏**来自库头文件 | 变量 ✗ / 宏 ✓ |
| `recv_callback` | 变量 | 项目自己发明的（示例里没有） | ✗ |

## static 的函数怎么还能被 MQTT 库调用（2026-09-13 问答）

**一句话：`static` 管的是「名字能不能被链接器找到」，库调用靠的是「地址」，两码事，不矛盾。**

### `static` 到底限制了什么

文件作用域的 `static` = **内部链接（internal linkage）**，只影响**编译/链接期**：这个符号不进全局符号表，别的 .c 不能靠名字 `msgarrvd` 引用它。它**不限制运行时谁能调用** —— static 函数在 `.text` 段里照样有地址，把地址传给谁，谁就能调。

### 实测证据：库根本不认识这些名字

```
$ nm -D /usr/lib/x86_64-linux-gnu/libpaho-mqtt3c.so | grep -i "msgarrvd\|connlost\|delivered"
（无 —— 库完全不认识这些名字）
$ nm -D …libpaho-mqtt3c.so | grep -i setCallbacks
T MQTTClient_setCallbacks        ← 库只导出这一个注册接口
```

链接期的符号对比（`t`/`d`/`b` = 本地，`T` = 全局）：

```
$ nm app_mqtt.o          $ nm mqtt_test.o
t msgarrvd               T msgarrvd        ← 同一个回调，有无 static 的差别
t connlost               T connlost
t delivered              T delivered
b client / d conn_opts / d pubmsg
U MQTTClient_setCallbacks  ← 库那头只认这个符号，从不认回调名
```

### 那库是怎么调到它们的

靠**函数指针**，运行时传参：

```c
MQTTClient_setCallbacks(client, NULL, connlost, msgarrvd, delivered);  // app_mqtt.c:87
```

1. 编译时，`connlost` 等退化成"函数地址"，作为普通参数压栈 → 库在内部结构体里存下这三个指针；
2. 运行时，Paho 的后台接收线程在报文到达时执行 `cb->msgArrived(...)` —— 调用的是**指针里的地址**，跟这个函数叫什么名字、是不是 static 毫无关系。
3. 名字只在**注册那一瞬间**起作用（也就是 app_mqtt.c:87 这一行，编译器把名字解析成地址）；注册完之后名字就退场了。

同类例子：`qsort` 的比较函数 `cmp`、`pthread_create` 的线程函数，都可以写成 static —— 库/内核照样调用它们。

### 注释里的「自动」指什么

指**不用自己写接收循环**：不需要手动 `MQTTClient_receive()` 轮询，Paho 自己的后台线程会在报文到达（`msgarrvd`）、QoS>0 收到 PUBACK（`delivered`）、心跳超时/连接断开（`connlost`）时触发。

但「自动」≠「凭空」——**前提是必须先 `MQTTClient_setCallbacks()` 显式注册**，不注册库就永远不知道这些函数存在。所以更精确的注释写法是：**「由 Paho 后台线程通过 `MQTTClient_setCallbacks` 注册的函数指针回调」**。

### 为什么作者要加 static

对照 `Test/mqtt_test.c` 的同名回调是 `T`（全局）：`delivered`/`msgarrvd`/`connlost` 是大众名，不加 static 就占用了全局命名空间，将来和别的 .c 一起链接时容易重复定义（`gateway_test` 目标就是把 `$(OBJS)` 全链在一起的）。加 static 是「这是本文件的实现细节，别处别来找我」的声明，与「库会调我」并不冲突。

---

# 帧格式问答（2026-09-16）

## 为什么 MAX_MESSAGE_SIZE 是 255

**一句话：这个数不是"选的"，是 1 字节长度头能表示的上限，被协议写死了。**

### 推导

[app_buffer.c:92](app/app_buffer.c#L92) 长度头只占一个字节：

```c
w_buffer->ptr[w_buffer->len] = (unsigned char)data_len;  // 1 字节
```

| 项 | 值 |
|----|-----|
| 长度头宽度 | 1 字节 = 8 bit |
| 可表示取值 | 2⁸ = 256 种，即 **0 ~ 255** |
| 因此单条载荷上限 | **255 字节** |

`data_len = 255` → 头字节写 255，读回还是 255，无损；
`data_len = 256` → `(unsigned char)256` 截断成 `0`，接收方会把这一帧当成长度 0 的空帧，**后面的字节全部错位**，是静默的数据损坏而非报错。

### 判定条件为什么用 `>` 而不是 `>=`

```c
if (data_len > MAX_MESSAGE_SIZE)   // 255 放行，256 拒绝 —— 正确
```

因为 255 本身是**合法可编码**的值，编不了的是 256。若写成 `>=`，恰好 255 字节的合法帧会被误拒。

### 读侧是对称的

[app_buffer.c:153](app/app_buffer.c#L153) `int data_len = r_buffer->ptr[0];`，`ptr` 是 `unsigned char *`（见第 13 节），0~255 原样读回，不会像 `signed char` 那样把 255 变 -1。

### 想发更长的消息只能换协议

255 是"1 字节定长头"的物理天花板，绕不开：

| 方案 | 长度头 | 上限 |
|------|--------|------|
| 当前（1 字节定长） | 1 B | 255 |
| 2 字节定长（uint16） | 2 B | 65535 |
| 变长编码（varint / 高位置 1 续位） | 1~N B | 很大，且小包不浪费空间 |

改造点只集中在两处：写头 [app_buffer.c:92](app/app_buffer.c#L92)、读头 [app_buffer.c:153](app/app_buffer.c#L153)，其余逻辑不动。

### 顺带一个隐患：只设了上界没设下界

```c
if (data_len > MAX_MESSAGE_SIZE)   // 只拦上界
```

`data_len <= 0` 时拦不住，负值传给 `memcpy(..., data_len)` 会隐式转成 `size_t` 的巨数 → 段错误。稳妥写法：

```c
if (data_len <= 0 || data_len > MAX_MESSAGE_SIZE) return -1;
```

---

# app_buffer.c 里的 malloc 问答（2026-09-16）

## 三个 malloc 各分配了什么

app_buffer.c 里一共 **3 处 malloc 调用点**，一次 `app_buffer_init` 实际执行 **5 次 malloc**（`sub_buffer_init` 被调两次）：

| # | 位置 | 代码 | 分配的东西 | 大小（x86_64 实测） |
|---|------|------|-----------|-------------------|
| 1 | [app_buffer.c:16](app/app_buffer.c#L16) | `malloc(sizeof(SubBuffer))` | **元数据块**——只存"数据在哪/多大/用了多少" | 16 B |
| 2 | [app_buffer.c:17](app/app_buffer.c#L17) | `malloc(total_size)` | **真正的数据区**——memcpy 最终落地的字节 | `total_size`（调用者决定） |
| 3 | [app_buffer.c:32](app/app_buffer.c#L32) | `malloc(sizeof(Buffer))` | **顶层结构体**——两个子缓冲区指针 + 索引 + 两把锁 | 104 B |

```c
// 1 —— 分配"标签卡片"，里面还不存数据
SubBuffer *sub_buffer = malloc(sizeof(SubBuffer));   // → SubBuffer *（16B 的壳）
// 2 —— 分配"货架"，数据真正住这里
sub_buffer->ptr = malloc(total_size);                // → void*，赋给 unsigned char *ptr
// 3 —— 分配"总控台"，作为 app_buffer_init 的返回值交给调用者
Buffer *buffer = malloc(sizeof(Buffer));             // → Buffer *（104B）
```

### 内存图

```
栈上局部变量              堆（5 块互不相干的内存）
buffer ──────────→ ┌─────────────────────┐  ← malloc#3  (104 B)
                   │ Buffer              │
                   │  sub_buffers[0] ────┼──→ ┌──────────────┐ ← malloc#1  (16 B)
                   │  sub_buffers[1] ────┼─┐  │ SubBuffer    │
                   │  read_index  = 0    │ │  │  ptr ────────┼──→ [ total_size 字节 ] ← malloc#2
                   │  write_index = 1    │ │  │  total_size  │
                   │  read_lock          │ │  │  len = 0     │
                   │  write_lock         │ │  └──────────────┘
                   └─────────────────────┘ │  ┌──────────────┐ ← malloc#1' (16 B)
                                           └─→│ SubBuffer    │
                                              │  ptr ────────┼──→ [ total_size 字节 ] ← malloc#2'
                                              └──────────────┘
```

### `sizeof` 为什么是这些数

`SubBuffer`（64 位）= `ptr`(8) + `total_size`(4) + `len`(4) = **16 B**
`Buffer`（64 位）= `sub_buffers[2]`(16) + `read_index`(4) + `write_index`(4) + `read_lock`(40) + `write_lock`(40) = **104 B**

其中 `pthread_mutex_t` 在 x86_64 glibc 上是 40 字节（32 位 ARM 上指针 4 字节、mutex 24 字节，所以目标板 V3s 上这两个结构体会小得多）。实测偏移：

```
offsetof(sub_buffers)=0   read_index=16   write_index=20   read_lock=24   write_lock=64
```

### 三个 malloc 返回的都是"堆内存块的首地址"

| 问题 | 答案 |
|------|------|
| 返回类型 | 都是 `void *`，即"这块内存从哪开始"的地址 |
| 成功 | 非 NULL，指向堆上一块**可读写、内容未初始化（垃圾值）**的内存 |
| 失败 | `NULL` |
| 区别 | 只在于**赋给谁、当成什么类型用**——`SubBuffer *` / `unsigned char *` / `Buffer *` |

关键：`malloc` 返回的是地址，不是"一个结构体"。刚分配出来的结构体字段全是垃圾，所以代码里紧接着逐字段赋值（`buffer->read_index = 0;` 等）——这不是"初始化"，是**往一块脏内存里写有效值**。

名字相同（都叫 malloc）但三块内存职责完全不同：**壳（16B）管账、货架（total_size）存货、总控台（104B）管全局**。

### 与 free 的配对

5 次 malloc ↔ [app_buffer_free](app/app_buffer.c#L49) 里 5 次 free（2 个数据区 + 2 个 SubBuffer + 1 个 Buffer），配对正确。

⚠️ 但两把锁只 `pthread_mutex_init` 了，从没 `pthread_mutex_destroy`。Linux 上默认锁不 destroy 不会泄漏内核资源，只是不严谨。

## 隐患：三处 malloc 都没检查返回值

```c
static SubBuffer *sub_buffer_init(int total_size)
{
    SubBuffer *sub_buffer = malloc(sizeof(SubBuffer));   // 可能返回 NULL
    sub_buffer->ptr = malloc(total_size);                // ← 上一行失败则此处解引用 NULL → 段错误
    ...
}
```

| 隐患 | 说明 |
|------|------|
| 不检查 NULL | 内存耗尽时 `malloc` 返回 NULL，`sub_buffer->ptr` 直接解引用 → 崩溃 |
| 注释与实现不符 | [app_buffer.h:23](app/app_buffer.h#L23) 写"失败返回 NULL"，但 `sub_buffer_init` / `app_buffer_init` 里根本没有 `return NULL` 的代码路径 |

改良写法：

```c
static SubBuffer *sub_buffer_init(int total_size)
{
    SubBuffer *sub_buffer = malloc(sizeof(SubBuffer));
    if (sub_buffer == NULL) { log_error("malloc SubBuffer 失败"); return NULL; }
    sub_buffer->ptr = malloc(total_size);
    if (sub_buffer->ptr == NULL) { free(sub_buffer); return NULL; }   // 注意回滚
    sub_buffer->total_size = total_size;
    sub_buffer->len = 0;
    return sub_buffer;
}
```

---

## 写缓冲区空间判断为什么这么写

```c
if (1 + data_len > w_buffer->total_size - w_buffer->len)   // app_buffer.c:84
```

**读作：要写的字节数 > 还能写的字节数 → 写不下。** 左边是「需求」，右边是「供给」。

```
┌───────────────────────────────────────────────┐
│  已占用 len 字节  │      剩余 total_size-len    │
└───────────────────────────────────────────────┘
 0                len                        total_size
      ↑ 新帧追加位置：需要 1 + data_len 字节
```

### 左边为什么是 `1 + data_len`

一条消息的物理长度 = **1 字节长度头 + data_len 字节载荷**：

```c
w_buffer->ptr[w_buffer->len] = (unsigned char)data_len;      // 头占 1 字节 (:92)
memcpy(w_buffer->ptr + w_buffer->len + 1, data, data_len);   // 载荷 data_len 字节 (:93)
w_buffer->len += data_len + 1;                               // 消耗 1 + data_len (:95)
```

这个 `1` 是最容易漏的——本项目早期就漏过（第 20 节）：`if (data_len > total_size - len)` 只比了载荷，12 字节缓冲区写 5B+6B 时实际需要 13 字节，越界 1 字节。写成 `1 + data_len > 剩余` 后，需要多少、还剩多少，两边单位一致，不容易再漏。

### 右边为什么是 `total_size - len`

因为这块缓冲区的使用方式决定了它**永远是「前缀占用 + 后缀空闲」**：

| 操作 | 效果 |
|------|------|
| 写（[app_buffer_write](app/app_buffer.c#L70)） | 追加到 `ptr[len]` 起，占用区向前长 |
| 读（[app_buffer_read](app/app_buffer.c#L166)） | `memmove` 把剩余数据整体前移，空闲区永远在尾部 |

既然中间不会出现空洞，剩余空间就是简单的 `总量 − 已用`，不需要空闲链表。

### 为什么是 `>` 而不是 `>=`

相等 = **正好装满，是合法的**，必须放行。若写成 `>=`，恰好填满的场景会被误拒。

以 `total_size = 12` 为例：

| `len` | `data_len` | 需要 `1+data_len` | 剩余 `12-len` | 判定 | 结果 |
|-------|-----------|------------------|--------------|------|------|
| 0 | 11 | 12 | 12 | 12 > 12 假 | ✅ 通过，正好填满 |
| 0 | 12 | 13 | 12 | 13 > 12 真 | ❌ 拒绝（且 12 > MAX 另说） |
| 6 | 5 | 6 | 6 | 6 > 6 假 | ✅ 通过，正好填满 |
| 6 | 6 | 7 | 6 | 7 > 6 真 | ❌ 拒绝 |
| 12 | 0 | 1 | 0 | 1 > 0 真 | ❌ 拒绝（满） |

### 这个检查必须在锁内做

它读的 `w_buffer`（`write_index`）和 `w_buffer->len` 都是会被别人改的状态：

| 字段 | 谁改 | 不改的后果 |
|------|------|-----------|
| `w_buffer->len` | 其他写者 | 读到过期值 → 算出的剩余空间偏大 → 真写入时越界 |
| `write_index` | `swap_buffer`（也想拿 write_lock） | 拿到正在被交换的那块，写错对象 |

代码里检查位于 `pthread_mutex_lock(&buffer->write_lock)` **之后**（[app_buffer.c:80-84](app/app_buffer.c#L80-L84)），顺序是对的——典型的「检查—使用」必须原子。

### 等价写法与失败后果

```c
// 等价，但更容易漏掉 -1：
if (data_len > w_buffer->total_size - w_buffer->len - 1)
```

仓库里选择前一种（需求 vs 供给）更直观。

判满后返回 `-1`，两个调用方处理不一致：

| 调用方 | 位置 | 行为 |
|--------|------|------|
| 上行读线程 | [app_device.c:117](app/app_device.c#L117) | **忽略返回值**，帧静默丢失，但仍照常投递 `send_task_func` → 该任务读到空缓冲区报「读缓冲区为空」 |
| 下行 MQTT 回调 | [app_device.c:200-206](app/app_device.c#L200-L206) | 检查 `-1`，记日志并放弃投递 |

另外，这里没有等待/重试/扩容机制——缓冲区满就是**丢帧**。当前 `up_buffer`/`down_buffer` 容量都是 1024 字节（[app_device.c:42-43](app/app_device.c#L42-L43)），单帧上限 255，理论上能堆 4 帧左右。

---

## 再讲一遍：为什么偏偏是 255（从零开始版）

### 第一步：这个「1 字节」是谁定的

长度头不是凭空长出来的，是**写数据时自己放进去的**一个字节：

```c
w_buffer->ptr[w_buffer->len] = (unsigned char)data_len;   // ← 一次只写 1 个字节
```

`= ` 左边是一个字节的格子（`unsigned char`），右边是长度值。**长度值必须塞进这一个格子里**，所以能塞多大，取决于这个格子有多大 —— 8 位，就这么多。

### 第二步：8 位能表示的最大数是几

这是最关键的误会点：

> **2⁸ = 256 是「有多少个」，不是「最大是几」。**

因为数从 **0** 开始：

```
0, 1, 2, 3, ……, 254, 255
└──────── 一共 256 个 ────────┘
                    最大是 255
```

**个数 = 256，最大值 = 256 − 1 = 255。**

类比：一位十进制数字能表示 `0~9` 共 **10** 种，最大是 **9** 不是 10。8 位二进制同理：共 **256** 种，最大 **255**。

### 第三步：用二进制看更直观

```
255 = 1111 1111   ← 8 个格子全占满，这就是极限
256 = 1 0000 0000 ← 需要 9 位！只有 8 个格子，最高那位没地方放，掉了
```

### 第四步：实测（跑了个小程序验证）

```
payload=254  ->  头字节里存的是 254   二进制 11111110   OK
payload=255  ->  头字节里存的是 255   二进制 11111111   OK
payload=256  ->  头字节里存的是   0   二进制 00000000   **被截断**
payload=257  ->  头字节里存的是   1   二进制 00000001   **被截断**
```

255 塞得进去，256 直接变成 0。所以 **255 不是作者挑的数字，是格子的物理上限** —— 就像你不能让一个两位数的显示屏显示 300。

### 第五步：如果硬把 MAX_MESSAGE_SIZE 定义成 256 会怎样

灾难链条（静默的数据错乱，不报错）：

```
data_len = 256
  → 检查 256 > 256 为假      → 放行（以为是合法的）
  → 头字节写入 (unsigned char)256 = 0
  → 接收方读头，得到 0       → 认为这是一帧「长度 0」的空帧
  → memmove 只前移 1 字节     → 把真正的数据当成了下一帧的长度头
  → 后续整个缓冲区全部错位
```

所以规则是：**`MAX_MESSAGE_SIZE` 必须 ≤ 编码能表达的上限**。255 正好等于上限，取它既能拦住 256+ 的非法帧，又放行全部合法帧，是最划算的值（定成 128 就白白浪费一半可表示范围）。

### 第六步：这个数字其实很眼熟

同一个道理你早就见过：**RGB 每个通道 0~255**、`uint8_t` 范围 0~255、ASCII 码 0~255 —— 都是「1 字节 = 8 位 = 最大值 255」。不是巧合，是同一件事。

### 通用公式

| 长度头字节数 | 能表示范围 | 最大值 | 本项目 |
|-------------|-----------|--------|--------|
| 1 | 0 ~ 255 | **255** | ✅ 当前 |
| 2 | 0 ~ 65535 | 65535 | 想发更长消息就改这个 |
| 4 | 0 ~ 42 亿 | 4294967295 | |

**最大值 = 2^(8 × 字节数) − 1**，永远是「2 的幂**减 1**」。

---

## 香橙派 3B 能不能直接跑（2026-09-17 问答）

**结论：源码基本不用改，但「现在」放不上去。卡点不在代码，在工具链和系统配置。**

### 一、先看目标板是什么

| 项 | 香橙派 3B |
|----|-----------|
| SoC | **瑞芯微 RK3566**（注意：不是全志 H618，H618 是另一块板 Orange Pi Zero 3） |
| CPU | 四核 64 位 **Cortex-A55** @1.8GHz |
| 架构 | **aarch64**（64 位），内核 EL0 也支持 AArch32 |
| 内存 | 2/4/8 GB LPDDR4/4x |
| 系统 | 官方 Debian 11/12、Ubuntu 22.04/20.04 镜像，**systemd** |
| 扩展口 | 40Pin（GPIO / UART / I2C / SPI / PWM） |

> 关于 SoC 的更正：第一版笔记里误写成 H618/A53，实际 3B 是 RK3566/A55。架构结论（aarch64）不变，A55 同样是 ARMv8-A。

### 二、最大的阻塞：编译这一环是断的

**1. 现在编出来的是 x86-64，不是 ARM**

`makefile:1` → `CC := gcc`，用本机 gcc 编，产物是 x86-64 ELF，板子上跑不了。

**2. `toolchain/` 目录是残缺的**

```
$ find toolchain -type f | wc -l
14
```

14 个文件**全是 `crt1.o` / `crti.o` 这类启动文件**，`find -executable` 一个都没有 —— 没有 gcc、没有 ld。这份工具链用不了。

**3. 而且架构型号也不对：armhf ≠ aarch64**

```
arm-linux-gnueabihf  = ARM 32 位 + 硬浮点
aarch64-linux-gnu    = ARM 64 位   ← 3B 要的是这个
```

RK3566 是 Cortex-A55（ARMv8-A），**硬件上**能执行 32 位指令，但**用户态**要有 32 位运行时才行：

```
跑 32 位程序需要  /lib/ld-linux-armhf.so.3   ← 纯 64 位 rootfs 里没有
      还需要      armhf 版的 libpaho / libcurl / libcrypto
```

官方 Debian/Ubuntu 镜像是纯 64 位，这些东西都不在。→ 换 `gcc-aarch64-linux-gnu`。

**4. `sysroot/` 也是空的**

里面同样只有 crt 文件，没有目标机的 `.so`。交叉链接时缺库。最省事的做法是从板子上把 `/usr/lib`、`/lib`、`/usr/include` 拉下来当 sysroot。

**5. 少链接了 pthread 和 rt**

```makefile
LLIBS := -lpaho-mqtt3c -lcurl -lcrypto     # 当前
LLIBS := -lpaho-mqtt3c -lcurl -lcrypto -lpthread -lrt   # 交叉编译时要加
```

为什么本机能过？**glibc 2.34 是个分水岭**：

| glibc 版本 | pthread / librt 在哪 | 要不要显式 -l |
|-----------|---------------------|--------------|
| < 2.34（Debian 11 = 2.31） | 独立的 `libpthread.so` / `librt.so` | **要** |
| ≥ 2.34（Debian 12 = 2.36） | 已并进 `libc.so` | 不用（加了也没事） |

本机是新 glibc 所以蒙混过关；老镜像上会直接报 `undefined reference to pthread_create`、`undefined reference to mq_open`。

**6. makefile 没有可部署的构建目标**

- 没有 `all`
- 没有 README 里写的 `cross-compile`
- 唯一的 `gateway_test` 是「编译 → 立刻运行 → `rm` 删掉」

→ 产不出能拷到板子上的二进制，得先加一个 build 目标。

### 三、板子上需要的依赖库

| 库 | 来源 |
|----|------|
| `libcurl4` | OPi Debian 自带 |
| `libssl` / `libcrypto` | OPi Debian 自带 |
| `libpaho-mqtt3c.so.1` | **通常要自己交叉编译一份挪过去**，先 `apt-cache search paho` 看源里有没有 |

### 四、串口设备名对不上（代码写死）

`app/app_runner.h:3`

```c
#define DEVICE_FILE "/dev/ttyS1"
```

**3B 上根本没有 `/dev/ttyS1`：**

```
uart2_m0 →  /dev/ttyS2   调试串口（console），默认就占着 40pin 的第 8/10 脚，别抢
40pin 上另外三组 UART 默认【关闭】，要手动开：
   uart3-m0  →  /dev/ttyS3
   uart7-m2  →  /dev/ttyS7
   uart9-m2  →  /dev/ttyS9
```

开法：`/boot/orangepiEnv.txt` 里加一行，重启

```
overlays=uart3-m0          # 或 uart7-m2 / uart9-m2，看接哪组引脚
```

引脚对应（官方手册的 UART 测试表与引脚复用表对 uart7/uart9 的 TX/RX 标注有出入，以复用表为准）：

| 节点 | overlay | TX | RX |
|------|---------|----|----|
| `/dev/ttyS3` | `uart3-m0` | 28 脚 | 27 脚 |
| `/dev/ttyS7` | `uart7-m2` | 13 脚 | 16 脚 |
| `/dev/ttyS9` | `uart9-m2` | 22 脚 | 29 脚 |

⚠️ `uart3_m0` 和 `i2c3_m0` **引脚复用，只能二选一**。

开完之后两种改法：

1. 直接改宏 `DEVICE_FILE`（要重编译）
2. 建软链 `/dev/ttyS1 -> /dev/ttyS7`（**代码零改动**，推荐调试期用）

接线：蓝牙模块是 **3.3V 电平**，TX/RX **交叉接**、必须**共地**，千万别接 5V。

权限：`/dev/ttyS*` 默认 `root:dialout 660`，程序用 root 跑（daemon 模式和 Init 脚本本来就是 root）。

### 五、两个写死的 IP 要改

| 位置 | 当前值 | 说明 |
|------|--------|------|
| `app/app_mqtt.h:4` | `tcp://192.168.159.1:1883` | 你 PC 的网段，板子要能 ping 通 |
| `OTA/ota_http.h:3` | `http://192.168.0.104:8000/fileinfo.json` | **另一个网段**，必须改 |
| `OTA/ota_http.h:4` | `http://192.168.0.104:8000/download/gateway` | 同上 |

### 六、开机自启要换写法

`Init/S99gateway` 是 **SysV 风格 + `start-stop-daemon`**，而 3B 是 **systemd**。

systemd 的 `systemd-sysv-generator` 还兼容 `/etc/init.d` 脚本（要加 LSB 头 + `update-rc.d` 注册），但直接写 `.service` 更稳。

### 七、不用担心的部分

**性能** —— 4 核 A55 @1.8GHz + 2GB 起步，本项目是：线程池 + 1KB 双缓冲 + 少量 MQTT 报文，占用可以忽略。瓶颈完全不在算力。

**源码可移植性** —— 全程标准 POSIX/Linux API：

```
termios     串口
pthread     线程 / 互斥锁
mq_*        POSIX 消息队列
socket      MQTT 底层
```

没有 x86 汇编、没有架构判断分支，**源码层面零改动就能编 aarch64**。

### 八、动手清单

| # | 事项 | 状态 |
|---|------|------|
| 1 | 装 `gcc-aarch64-linux-gnu` | ⬜ |
| 2 | 从板子拉 sysroot（含 paho/curl/openssl 的 aarch64 库） | ⬜ |
| 3 | makefile 加 `cross-compile` 目标 + 补 `-lpthread -lrt` | ⬜ |
| 4 | 板子上装/编译 `libpaho-mqtt3c` | ⬜ |
| 5 | `orangepiEnv.txt` 开 UART，确认 `/dev/ttySx` | ⬜ |
| 6 | 改 `DEVICE_FILE` 或建软链 | ⬜ |
| 7 | 改 MQTT / OTA 两个 IP | ⬜ |
| 8 | 换 systemd service | ⬜ |

**一句话总结：代码没问题，缺的是 aarch64 交叉编译工具链 + 板子上的依赖库 + 打开 UART，补上这三样就能跑。**

---

## 移植到香橙派 3B：具体操作步骤（2026-09-17）

### 总览

| 步骤 | 在哪做 | 耗时 | 能不能跳过 |
|------|--------|------|-----------|
| 0 确认架构 | 板子 | 1 min | 不能 |
| 1 装依赖 | 板子 | 5 min | 不能 |
| 2 开 UART | 板子 | 5 min + 重启 | 不能 |
| 3 改三处配置 | PC | 2 min | 不能 |
| 4 加 makefile 目标 | PC | 5 min | 不能 |
| 5 编译 | PC 或板子 | 10 min | 不能 |
| 6 部署运行 | 两边 | 5 min | 不能 |
| 7 systemd 自启 | 板子 | 5 min | 可以先跳过 |

> 本机自测基线：源码树用 `gcc ... -lpaho-mqtt3c -lcurl -lcrypto -lpthread -lrt` 编译，零警告通过，`./gateway version` 输出 `当前版本号: 3.1.0`。

---

### 第 0 步：确认板子架构

```bash
uname -m
cat /etc/os-release | head -3
```

| 输出 | 含义 | 后续用的编译器 |
|------|------|--------------|
| `aarch64` | ✅ 3B 官方镜像的正常值 | `aarch64-linux-gnu-gcc` |
| `armv7l` | 刷的是 32 位镜像 | `arm-linux-gnueabihf-gcc` |

**这一步决定了后面所有工具链的选择，一定先做。**

---

### 第 1 步：板子装依赖

```bash
sudo apt update
sudo apt install -y build-essential libpaho-mqtt-dev libcurl4-openssl-dev libssl-dev
```

验证（两个路径都要有输出）：

```bash
ls /usr/lib/aarch64-linux-gnu/libpaho-mqtt3c.so* /usr/include/MQTTClient.h
```

**装不上怎么办**：老镜像的源里可能没有 `libpaho-mqtt-dev`（Ubuntu 20.10 以前都没有）。那就源码编译：

```bash
sudo apt install -y git cmake
git clone https://github.com/eclipse/paho.mqtt.c.git
cd paho.mqtt.c
cmake -Bbuild -DPAHO_WITH_SSL=TRUE -DPAHO_BUILD_SHARED=TRUE -DPAHO_BUILD_STATIC=FALSE .
cmake --build build -j4
sudo cmake --install build
sudo ldconfig
```

`libcurl4-openssl-dev` 和 `libssl-dev` 官方源里一直都有，不用担心。

---

### 第 2 步：打开 UART

```bash
sudo vim /boot/orangepiEnv.txt
```

加一行（按实际接线选一组）：

```
overlays=uart3-m0
```

⚠️ 两个坑：
1. 如果文件里**已经有** `overlays=` 行，要在**那一行后面追加**，不能新加第二行 `overlays=`（后者会覆盖前者）。
2. 别用 40pin 的 8/10 脚 —— 那是 `uart2_m0`，被系统当调试串口占着。

重启：

```bash
sudo reboot
```

回来后确认节点出现：

```bash
ls -l /dev/ttyS*
```

**握手自测**（拿杜邦线短接该 UART 的 TX 和 RX）：

```bash
sudo apt install -y python3-serial
python3 -m serial.tools.miniterm /dev/ttyS3 115200
```

敲字符能回显 = 通了，`Ctrl+]` 退出。

---

### 第 3 步：改三处配置

| 文件 | 行 | 改成 |
|------|----|------|
| `app/app_runner.h` | 3 | `#define DEVICE_FILE "/dev/ttyS3"` |
| `app/app_mqtt.h` | 4 | broker 的真实 IP |
| `OTA/ota_http.h` | 3、4 | OTA 服务器 IP（暂时不玩 OTA 可不改） |

改完在 PC 上 `ping 192.168.159.1` 确认 broker 可达（换成你实际的 IP）。

---

### 第 4 步：给 makefile 加构建目标

**现状**：没有 `all`、没有 `gateway`、没有 `cross-compile`，唯一的 `gateway_test` 是「编译 → 立刻运行 → `rm` 删掉」，产不出可部署的二进制。

在 makefile **末尾**追加：

```makefile
# ── 本机编译（x86-64，PC 上自测用）──────────────
gateway: main.c $(OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(IPATHS) $(LLIBS) -lpthread -lrt

# ── 交叉编译（香橙派 3B / aarch64）──────────────
CROSS_CC    := aarch64-linux-gnu-gcc
CROSS_ROOT  := $(CURDIR)/sysroot-aarch64
CROSS_FLAGS := --sysroot=$(CROSS_ROOT) -g -O0 -Wall
CROSS_LIBS  := -lpaho-mqtt3c -lcurl -lcrypto -lpthread -lrt
CROSS_LD    := --sysroot=$(CROSS_ROOT) \
               -Wl,-rpath-link=$(CROSS_ROOT)/usr/lib/aarch64-linux-gnu \
               -Wl,-rpath-link=$(CROSS_ROOT)/lib/aarch64-linux-gnu

cross-compile: main.c $(OBJS)
	$(CROSS_CC) $(CROSS_FLAGS) $^ -o gateway-aarch64 $(IPATHS) $(CROSS_LIBS) $(CROSS_LD)
```

**为什么必须显式写 `-lpthread -lrt`**：宿主 glibc ≥2.34 已经把这两个并进 `libc.so`，所以 PC 上不加也能过；板子上若是 Debian 11（glibc 2.31）或 Ubuntu 20.04（2.28）就会报 `undefined reference to pthread_create` / `mq_open`。加上在两种环境下都安全。

---

### 第 5 步：编译

#### 路线 A：板上原生编译（推荐先走这条）

把源码传上去（排除掉用不着的）：

```bash
cd ~/桌面/gateway
rsync -av --exclude=.git --exclude=toolchain --exclude=sysroot \
  --exclude=Test --exclude=app_device_test \
  ./ orangepi@<板子IP>:~/gateway/
```

板子上：

```bash
cd ~/gateway
make gateway
./gateway version          # 冒烟测试
```

**为什么推荐先走这条**：这个项目一共 16 个 .c 文件、三千多行，4 核 A55 @1.8GHz 编它也就十几秒。省掉整个 sysroot 的折腾，能最快验证「代码本身有没有问题」。

#### 路线 B：PC 交叉编译（课程要求的正规做法）

**5B.1 装工具链**

```bash
sudo apt install -y gcc-aarch64-linux-gnu
aarch64-linux-gnu-gcc --version
```

**5B.2 从板子拉 sysroot**

```bash
cd ~/桌面/gateway
mkdir -p sysroot-aarch64
rsync -avz root@<板子IP>:/lib/        sysroot-aarch64/lib/
rsync -avz root@<板子IP>:/usr/include/ sysroot-aarch64/usr/include/
rsync -avz root@<板子IP>:/usr/lib/     sysroot-aarch64/usr/lib/
```

> 板子的 `/lib` 是指向 `/usr/lib` 的软链，rsync 源路径带尾斜杠会直接展开成内容，不用特殊处理。

**5B.3 编译并验证架构**

```bash
make cross-compile
file gateway-aarch64       # 应显示 ARM aarch64
```

---

### 第 6 步：部署运行

```bash
scp gateway-aarch64 root@<板子IP>:/usr/bin/gateway
ssh root@<板子IP> "chmod +x /usr/bin/gateway && /usr/bin/gateway app"
```

**必须用 root** —— `/dev/ttyS*` 默认是 `root:dialout 660`。

联调验证：

| 方向 | 操作 | 期望 |
|------|------|------|
| 上行 | 串口侧发数据 | PC 上 `mosquitto_sub -h <broker> -t gateway_to_remote` 收到 |
| 下行 | 往 `remote_to_gateway` 发 | 串口侧收到 |

---

### 第 7 步：开机自启（systemd）

`Init/S99gateway` 是 SysV 写法，3B 是 systemd，建议换掉。

新建 `/etc/systemd/system/gateway.service`：

```ini
[Unit]
Description=Gateway Service
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
ExecStart=/usr/bin/gateway daemon
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now gateway
systemctl status gateway
journalctl -u gateway -f
```

---

### 排查表

| 现象 | 原因 | 处理 |
|------|------|------|
| `打开设备文件失败: /dev/ttyS1` | 设备名没改 / UART 没开 | 回第 2、3 步 |
| `undefined reference to pthread_create` | 缺 `-lpthread` | 第 4 步已加 |
| `undefined reference to mq_open` | 缺 `-lrt` | 第 4 步已加 |
| `cannot find -lpaho-mqtt3c` | 没装 paho dev 包 | 回第 1 步 |
| 交叉编译报 `skipping incompatible ...` | 混进了宿主机的 .so | 检查 `-I`/`-L` 有没有宿主路径 |
| `ping` 不通 broker | 网段不对 | 改 `app_mqtt.h` |
| 串口读写没反应 | TX/RX 没交叉接 / 没共地 | 检查接线 |

---

## 工具链到底用哪个（2026-09-17 追问）

### 结论

```
aarch64-linux-gnu-gcc        ← 就这个
```

对应 Ubuntu 包：

```bash
sudo apt install -y gcc-aarch64-linux-gnu
```

本机（Ubuntu 22.04 jammy）源里的版本是 **GCC 11.2.0**（`4:11.2.0-1ubuntu1`），装完会有：

| 路径 | 是什么 |
|------|--------|
| `/usr/bin/aarch64-linux-gnu-gcc` | 编译器 |
| `/usr/bin/aarch64-linux-gnu-{ld,as,objdump,strip}` | 配套 binutils |
| `/usr/aarch64-linux-gnu/` | **工具链自带的精简 sysroot**（只有 glibc） |

自动带上的依赖：`binutils-aarch64-linux-gnu`、`libc6-dev-arm64-cross`。

### 为什么是它

```
香橙派 3B
  └─ RK3566
      └─ Cortex-A55
          └─ ARMv8-A
              └─ aarch64（64 位）
```

对应工具链三元组就是 `aarch64-linux-gnu-`。官方 Debian / Ubuntu 镜像全是 64 位，没有例外。

### 关键：apt 装的工具链**不够**

`/usr/aarch64-linux-gnu/` 里**只有 glibc**，没有 `libpaho-mqtt3c`、`libcurl`、`libcrypto` 的 aarch64 版本。

所以还得补一步 —— 从板子上把库拉下来当额外 sysroot：

```bash
rsync -avz root@<板子IP>:/usr/lib/     sysroot-aarch64/usr/lib/
rsync -avz root@<板子IP>:/usr/include/ sysroot-aarch64/usr/include/
```

然后编译时 `--sysroot=$(CURDIR)/sysroot-aarch64`。

> 另一条路是 `dpkg --add-architecture arm64` 装 `libpaho-mqtt-dev:arm64`，但 Ubuntu 上 arm64 包要走 ports 源，配起来更麻烦，不推荐。

### 哪些别用

| 工具链 | 为什么不行 |
|--------|-----------|
| ❌ 项目里的 `toolchain/arm-linux-gnueabihf` | ① **32 位**，3B 是 64 位；② **残缺** —— 只剩 14 个 `crt*.o`，`bin/`、`cc1`、`libgcc.a` 全没了，跑不起来 |
| ❌ apt 的 `arm-linux-gnueabihf-gcc` | 架构不对，除非刷了 32 位镜像 |
| ❌ Rockchip 官方 SDK 的 buildroot 工具链 | 能用，但那是给内核/uboot 用的，配起来远比 apt 装的麻烦，对纯用户态程序没必要 |

### 如果走「板上原生编译」路线

**PC 上一个工具链都不用装**，板子自带：

```bash
sudo apt install -y build-essential      # 在板子上执行
```

板子上的 gcc 编出来的天然就是 aarch64，不存在 sysroot 问题。项目才 16 个 .c 文件，A55 编十几秒。

### 装完怎么验证

```bash
# 1. 三元组对不对
aarch64-linux-gnu-gcc -dumpmachine
# 期望输出：aarch64-linux-gnu

# 2. 自带 sysroot 在哪
aarch64-linux-gnu-gcc -print-sysroot
# 期望输出：/usr/aarch64-linux-gnu

# 3. 实际编一个，看产物架构
echo 'int main(void){return 0;}' > /tmp/t.c
aarch64-linux-gnu-gcc /tmp/t.c -o /tmp/t
file /tmp/t
# 期望：ELF 64-bit LSB executable, ARM aarch64 ...
```

第 3 条能过 = 工具链本身没问题。之后编译报错就只会是**缺 paho/curl/openssl 的 aarch64 库**，不会是工具链的锅。

---

## 交叉编译完整流程：PC 编译 → 板子运行（2026-09-17）

### 全景图

```
┌─ PC (x86-64 Ubuntu) ──────────────┐      ┌─ 板子 (aarch64) ──────┐
│                                   │      │                       │
│  gcc-aarch64-linux-gnu            │      │  运行库               │
│         ↓                         │      │  (/usr/lib/           │
│  make cross-compile               │      │   aarch64-linux-gnu/) │
│         ↓                         │      │        ↑              │
│  gateway-aarch64 ──── scp ───────────────→ /usr/bin/gateway      │
│         ↑                         │      │        ↓              │
│  sysroot-aarch64 ←──── rsync ──────────── /usr/include /usr/lib  │
│  (编译时的"参考库")                │      │  (dev 包)             │
└───────────────────────────────────┘      └───────────────────────┘
```

**为什么要 sysroot**：PC 上的 aarch64 工具链只自带 glibc，没有 paho/curl/openssl 的 aarch64 版本。链接时必须能看到这些 `.so`，所以要从板子上把它们抄一份过来。

---

### 第 1 步：板子上装依赖（必须先做，sysroot 从这里来）

```bash
# 在板子上执行
sudo apt update
sudo apt install -y libpaho-mqtt-dev libcurl4-openssl-dev libssl-dev libc6-dev
```

- `libc6-dev` **必须有** —— sysroot 里要有 `crt1.o` / `crti.o` / `libc.so` 链接脚本，否则交叉链接会报 `cannot find crt1.o`
- 装 `-dev` 包会自动带上运行库，所以板子上不用再单独装运行时

验证：

```bash
ls /usr/lib/aarch64-linux-gnu/libpaho-mqtt3c.so* /usr/include/MQTTClient.h
```

---

### 第 2 步：PC 上装交叉工具链

```bash
sudo apt update
sudo apt install -y gcc-aarch64-linux-gnu
```

验证三连（能过就说明工具链本身没问题）：

```bash
aarch64-linux-gnu-gcc -dumpmachine      # → aarch64-linux-gnu
aarch64-linux-gnu-gcc -print-sysroot    # → /usr/aarch64-linux-gnu

echo 'int main(void){return 0;}' > /tmp/t.c
aarch64-linux-gnu-gcc /tmp/t.c -o /tmp/t && file /tmp/t
# → ELF 64-bit LSB executable, ARM aarch64 ...
```

---

### 第 3 步：从板子拉 sysroot 到 PC

```bash
cd ~/桌面/gateway
mkdir -p sysroot-aarch64

B=root@<板子IP>

rsync -avz --copy-unsafe-links $B:/usr/include/ sysroot-aarch64/usr/include/
rsync -avz --copy-unsafe-links $B:/usr/lib/     sysroot-aarch64/usr/lib/
rsync -avz --copy-unsafe-links $B:/lib/         sysroot-aarch64/lib/
```

**`--copy-unsafe-links` 是干嘛的**：板子上有些头文件是**绝对路径软链**，比如

```
/usr/include/openssl/opensslconf.h  →  /usr/include/aarch64-linux-gnu/openssl/opensslconf.h
```

这种软链搬到 PC 上会指向 PC 的 `/usr/include/...`（不存在或指错版本）。`--copy-unsafe-links` 让 rsync 把这些软链**直接复制成真实文件**，做出来的 sysroot 才是自包含的。

体积：`/usr/lib` 复制过来大概几百 MB，一次性的事。

传完检查有没有残留的坏软链：

```bash
find sysroot-aarch64 -xtype l | head
```

有输出就说明还有软链指向板子上的绝对路径，需要处理。

---

### 第 4 步：编译

makefile 里已经加好了目标（本次新增）：

```makefile
gateway: $(SRCS)
	$(CC) $(CFLAGS) $^ -o $@ $(IPATHS) $(LLIBS)

CROSS_CC    := aarch64-linux-gnu-gcc
CROSS_ROOT  := $(CURDIR)/sysroot-aarch64
CROSS_FLAGS := --sysroot=$(CROSS_ROOT) -g -O0 -Wall
CROSS_LD    := -Wl,-rpath-link=$(CROSS_ROOT)/usr/lib/aarch64-linux-gnu \
               -Wl,-rpath-link=$(CROSS_ROOT)/lib/aarch64-linux-gnu

cross-compile: $(SRCS)
	$(CROSS_CC) $(CROSS_FLAGS) $^ -o gateway-aarch64 $(IPATHS) $(LLIBS) $(CROSS_LD)
	@file gateway-aarch64
```

执行：

```bash
make cross-compile
```

预期最后一行输出：

```
gateway-aarch64: ELF 64-bit LSB executable, ARM aarch64, ...
```

看它到底依赖了哪些 `.so`：

```bash
aarch64-linux-gnu-readelf -d gateway-aarch64 | grep NEEDED
```

应该能看到 `libpaho-mqtt3c.so.1`、`libcurl.so.4`、`libcrypto.so.3`、`libc.so.6`。

---

### 第 5 步：部署运行

```bash
scp gateway-aarch64 root@<板子IP>:/usr/bin/gateway
ssh root@<板子IP> 'chmod +x /usr/bin/gateway && /usr/bin/gateway app'
```

**不用配 `rpath`** —— 板子的库就在 `/usr/lib/aarch64-linux-gnu/`，本来就在 `ld.so` 的默认搜索路径里。

---

### 关键提醒：`DEVICE_FILE` 是编译期常量

`app/app_runner.h` 的 `#define DEVICE_FILE` 是**宏**，编译时就被替换掉了。所以：

```
改设备名 → 必须重新编译 → 再 scp
```

不能指望在板子上改配置生效。同理 `app_mqtt.h` 的 broker IP、`OTA/ota_http.h` 的 URL 也都是宏。

---

### 交叉编译专属排查表

| 现象 | 原因 | 处理 |
|------|------|------|
| `找不到 sysroot: .../sysroot-aarch64` | 没做第 3 步 | 先 rsync |
| `cannot find crt1.o` / `Scrt1.o` | 板子没装 `libc6-dev` | 板子上装完重新 rsync |
| `cannot find -lpaho-mqtt3c` | sysroot 里没有该 .so | 检查板子装了 `libpaho-mqtt-dev` 没 |
| `skipping incompatible ...libpaho...` | 混进了 PC 的 x86-64 库 | `-L` 路径写错，检查有没有指到宿主机目录 |
| `undefined reference to X509_...` | 库的链接顺序不对 | 调整 `-l` 顺序，被依赖的放后面 |
| `file` 显示 `x86-64` | 用错编译器 | 确认走的是 `cross-compile` 不是 `gateway` |
| 板子上跑报 `No such file or directory` | **32/64 位不匹配**，或目标机缺库 | `file` 确认是 ARM aarch64；`readelf -d` 看缺哪个 |

---

### 顺带发现的一个警告（未修）

```bash
make gateway
# app/app_pool.c: In function 'thread_func':
# app/app_pool.c:24:1: warning: no return statement in function returning non-void [-Wreturn-type]
```

`app/app_pool.c:15` 的 `thread_func` 返回类型是 `void *`，但函数体是 `while(1)` 死循环、末尾没有 `return`。

对照 `app/app_device.c` 里其他线程函数（`read_thread_func`、`send_task_func`）末尾都写了 `return NULL;`，这里漏了。补一行即可消除警告。

---

## `-lcrypto` 是什么库（2026-09-17）

### 一句话

`-lcrypto` = 链接 **OpenSSL 的 libcrypto**。`-l` 是链接选项前缀，`crypto` 是库名，链接器去找 `libcrypto.so`（动态）或 `libcrypto.a`（静态）。

### OpenSSL 的两个库怎么分工

| 库 | 链接选项 | 职责 |
|---|---|---|
| libssl | `-lssl` | TLS/SSL 协议本身 —— 握手、证书校验、加密通道 |
| **libcrypto** | **`-lcrypto`** | **底层密码学算法** —— 不涉及网络 |

`libcrypto` 提供的能力：摘要（SHA1/SHA256/MD5）、对称加密（AES/DES）、非对称（RSA/ECC）、大数运算（BN）、随机数（`RAND_bytes`），以及统一封装这些算法的 **EVP 高层接口**。

**依赖方向是单向的**：`libssl` 依赖 `libcrypto`，反过来不成立。所以只做哈希/加解密/签名、不碰网络时，只链 `-lcrypto` 就够。

### 本项目为什么需要它

`OTA/ota_version.c:6` 引入 `<openssl/evp.h>`，用 EVP 接口算固件文件的 SHA1：

```c
#include <openssl/evp.h>

EVP_MD_CTX *ctx = EVP_MD_CTX_new();
EVP_DigestInit_ex(ctx, EVP_sha1(), NULL);      // 选择 SHA1 算法
while ((bytesRead = fread(buffer, 1, bufSize, file)) > 0)
    EVP_DigestUpdate(ctx, buffer, bytesRead);  // 流式喂数据，32KB 一块
EVP_DigestFinal_ex(ctx, hash, &hashLen);       // 取出最终结果
EVP_MD_CTX_free(ctx);
```

**为什么要分块喂**：固件几十 MB，一次读进内存不现实。`EVP_DigestUpdate` 可以反复调用，内部维护中间状态，这正是 EVP 接口存在的意义（等价于命令行的 `sha1sum 文件名`）。

算出的哈希与云端 OTA 接口返回的 `md5` / `sha1` 字段比对，不一致说明下载的固件损坏/被篡改，不能刷。

### 坑：`libssl-dev` 这个包名有误导性

Ubuntu/Debian 上：

- `libssl-dev` —— 装**头文件 + `libcrypto.so` 符号链接**（给链接器用的）
- `libssl3` —— 装 `libcrypto.so.3` / `libssl.so.3`（运行时要的实体）

```
/usr/lib/x86_64-linux-gnu/libcrypto.so    -> libcrypto.so.3   ← dev 包提供，链接器认这个
/usr/lib/x86_64-linux-gnu/libcrypto.so.3                      ← 运行时库
```

**只有 `.so.3` 没有 `.so` 时会报 `cannot find -lcrypto`** —— 链接器不认带版本号的文件名。

**交叉编译同理**：板子上必须先 `sudo apt install libssl-dev`，再 rsync 出 sysroot。否则 sysroot 里只有 `libcrypto.so.3`，交叉链接直接报 `cannot find -lcrypto`。

验证 sysroot 里有没有：

```bash
ls sysroot-aarch64/usr/lib/aarch64-linux-gnu/libcrypto.so*
# 必须看到 libcrypto.so 这个软链接才算齐
```

### `-l` 的顺序为什么重要

GNU ld **从左到右**扫描，遇到未定义符号会去**后面**的库里找：

```makefile
$(CC) $^ -o gateway $(IPATHS) $(LLIBS)
#     └─ 源文件/目标文件在前      └─ 库在后 ✓
```

库写在源文件前面，符号还没被引用到，库会被直接跳过，最终报一片 `undefined reference to EVP_...`。

被依赖的库要放**更后面**：`-lssl -lcrypto`（libssl 依赖 libcrypto），写反了同样报错。本项目只用了 EVP，不涉及 libssl，所以只写 `-lcrypto` 即可。

### 顺带一提：libcurl 也依赖 libcrypto

`-lcurl` 走 https 时需要 crypto 做 TLS。但 curl 是**动态**依赖 libcrypto，运行时由 `libcurl.so` 自己加载，不会因为你写了 `-lcurl` 就自动满足对 `EVP_*` 的直接引用 —— 代码里显式调了 OpenSSL API，就必须显式 `-lcrypto`。

## `app_device.c` 里的 “device” 指什么设备？（2026-09-18）

### 一句话

**不是某个型号的设备，是「串口下游设备」的抽象接口层。** 本项目里它具体落在 `/dev/ttyS1` 上，挂着的是一块**蓝牙 mesh 模块**。

### 证据链：从抽象到具体

```
app/app_runner.h:3     #define DEVICE_FILE "/dev/ttyS1"
       ↓
app/app_runner.c:21    Device *device = app_device_init(DEVICE_FILE);
       ↓
app/app_bt.c:23        app_bt_init(device);   ← 把「跟谁说话」注入进来
```

`app_device.h:11` 自己写得很清楚：`char *filename; // 设备文件 接收了下游设备发过来数据的文件` —— 它只管「有个文件描述符可以读写」，不关心对面是蓝牙、4G 还是传感器。

### 关键设计：`post_read` / `pre_write` 两个钩子

`Device` 结构体里留了两个函数指针，这是整层的分界线：

| 钩子 | 方向 | 干什么 | 谁实现的 |
|---|---|---|---|
| `post_read` | 设备 → MQTT | 把设备吐出来的**字节流**解析成内部统一的「字符数组消息」 | `app_bt_postRead` |
| `pre_write` | MQTT → 设备 | 把内部消息**打包**成设备认的帧格式 | `app_bt_preWrite` |

所以 `app_device.c` 里看到的全是 `1 2 3 XX abc`（`conn_type id_len msg_len id msg`）这种**统一消息格式**，看不到任何蓝牙协议细节。

真正的蓝牙味儿在 `app_bt.c`：

- 收：`f1 dd` 固定头 → 校验长度 → 剥出 `MADDR(2) + 数据`
- 发：`AT+MESH` 固定头 + 对端 MADDR + 数据 + `\r\n`

`app_bt_init()` 还顺手在**同一个 fd** 上做了 termios 配置（`app_serial_init` → `cfmakeraw`、9600 试探 → 切 115200、最后改回阻塞模式），这也说明了 device 的本质就是**一个串口**。

### 结论

- 「设备」= 通过 `/dev/ttyS1` 与之通信的**下游设备**，当前实现是蓝牙 mesh 模块（支持 `AT+MESH` / `AT+MADDR` / `AT+NETID` 的那款）
- 换成别的下游设备，只要新写一版 `post_read` / `pre_write` 并 `app_device_init(新路径)`，`app_device.c` 一行都不用改
- 一旦要换串口（比如 `/dev/ttyS0`），改的是 `app/app_runner.h:3` 的 `DEVICE_FILE` —— 这是**编译期常量**，改完必须重新交叉编译再部署，不是改配置文件就行

## 香橙派 3B 板载蓝牙能不能用这个程序？（2026-09-18）

**结论：不能。** 板载蓝牙芯片和本程序要的模块，在**协议层、驱动层、设备节点**三层全部对不上。

### 一、程序期望的是什么

`app_bt.c` 全程在跟对面说 **ASCII 文本 AT 指令**：

| 函数 | 发出的指令 | 等待的应答 |
|---|---|---|
| `app_bt_status` | `AT\r\n` | `OK\r\n` |
| `app_bt_rename` | `AT+NAMEatguigu\r\n` | `OK\r\n` |
| `app_bt_setNetId` | `AT+NETID1234\r\n` | `OK\r\n` |
| `app_bt_setmaddr` | `AT+MADDR0001\r\n` | `OK\r\n` |
| `app_bt_setBraudRate` | `AT+BAUD<字符>\r\n` | `OK\r\n` |
| `app_bt_reset` | `AT+RESET\r\n` | `OK\r\n` |
| 收发数据 | `AT+MESH` + MADDR + data + `\r\n` | — |

`app_bt.c:145` 的 `wait_ack` 直接 `read(fd, buf, 4)` 然后 `memcmp(buf, "OK\r\n", 4)` —— 这是**纯文本协议**。

所以它要的是**外挂的、自带 AT 固件的私有协议蓝牙 mesh 透传模块**（市面常见的那种 "蓝牙 mesh 组网模块"）。

### 二、香橙派 3B 板载的是什么

| 项 | 香橙派 3B |
|---|---|
| SoC | RK3566 |
| 板载 WiFi/BT | v1.1：Spreadtrum/Unisoc **UWE5622**（CDW-20U5622）；v2.1：换成 **AP6256** |
| BT 节点 | v1.1：**`/dev/ttyBT0`**（`sprd-mtty` 节点，不是 `/dev/ttyS*`）；v2.1 无此节点 |
| 驱动 | `sprdbt_tty` + `sprdwl_ng`（v2.1 是 brcm 系） |
| 初始化 | 开机跑 `hciattach_opi -s 1500000 /dev/ttyBT0 sprd`（服务 `orangepi3b-sprd-bluetooth.service`） |
| 应用访问 | BlueZ（D-Bus / `AF_BLUETOOTH` socket） |

**无论哪个批次，它都是标准蓝牙控制器**，串口上跑的是 **HCI H4 二进制包**（`0x01` 命令 / `0x04` 事件），不是 ASCII 文本。

### 三、三层对不上

| 维度 | 本程序 | 板载芯片 |
|---|---|---|
| 串口协议 | ASCII `AT+...` | **HCI 二进制包** |
| 谁管串口 | 应用自己 `open` + `termios` | **内核蓝牙栈 + BlueZ**（独占） |
| 固件/校准 | 模块自带出厂固件 | 驱动启动时下 `.hcd` + NVRAM |
| 应用接口 | 裸 fd `read`/`write` | D-Bus / `AF_BLUETOOTH` |
| 节点 | `/dev/ttyS1`（写死） | `/dev/ttyBT0` 等 |

**实际会怎么挂**：

1. `init_bt` → `app_bt_status` 往串口写 `AT\r\n`
2. 芯片收到的字节不符合 HCI 包头格式 → 丢弃（或回一个二进制 Error 事件）
3. `wait_ack` 永远读不到 `"OK\r\n"` → 返回 -1
4. `init_bt` 末尾再判一次 `app_bt_status() != 0` → `log_error("蓝牙初始化失败")`，返回 -1

把 `DEVICE_FILE` 改成 `/dev/ttyBT0` **也没用** —— 那个节点被 `hciattach_opi`/BlueZ 独占，raw open 拿不到有意义的字节流。

### 四、更深的坑：mesh 语义不是一回事

即使改用 BlueZ API 重写，**语义也不等价**：

| | 本程序（私有 mesh 模块） | BlueZ |
|---|---|---|
| 寻址 | **MADDR** 16 位短地址，`ff ff` = 群发 | 无此概念（BD_ADDR / Mesh 地址是另一套） |
| 组网 | `AT+NETID` 划组 | BLE 连接，或 SIG Mesh 配网 |
| 数据模型 | 裸字节**透传** | **GATT**（连接 + 特征读写/通知）或 **SIG Mesh**（`bluetooth-meshd`，元素/模型/发布订阅） |

所以不是"换个接口调用"，是**换一套通信范式**。

### 五、两条路

#### 路线 A（推荐）：继续用外挂模块，接到 40pin 的 UART

- `app_bt.c` **一行不用改**，只改 `app/app_runner.h:3` 的 `DEVICE_FILE`
- 用 overlay 开一组 UART（`/boot/orangepiEnv.txt`）：

| 节点 | overlay | TX 脚 | RX 脚 |
|---|---|---|---|
| `/dev/ttyS3` | `uart3-m0` | 28 | 27 |
| `/dev/ttyS7` | `uart7-m2` | 13 | 16 |
| `/dev/ttyS9` | `uart9-m2` | 22 | 29 |

  ⚠️ `uart3_m0` 与 `i2c3_m0` **引脚复用，只能二选一**
  ⚠️ `uart2_m0` 是调试串口（console），别抢

- 接线：模块 TX→板 RX、模块 RX→板 TX、GND 共地，**注意 3.3V 电平**（模块若是 5V TTL 要加电平转换，RK3566 IO 不耐 5V）
- 前提条件：外挂模块的出厂波特率要能配上 `init_bt` 的 **9600 握手 → 切 115200** 流程

#### 路线 B：改用板载蓝牙 → 是重写，不是改宏

需要做：

1. 换通信层：libdbus/libsystemd（走 BlueZ D-Bus API）或 raw HCI socket（`socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI)`）
2. **`app_device.c` 的模型整个作废**：蓝牙不走 tty，`fd + termios + read_thread` 那套用不了，`post_read`/`pre_write` 语义要推翻重写
3. 自己设计组网/寻址方案替代 MADDR + NETID
4. makefile 加 `-ldbus-1` / `-lsystemd`，板子上补依赖

**工程量远超此前"移植到香橙派 3B 源码基本不用改"的评估** —— 那个结论只在**继续用外挂模块**的前提下成立。

### 一句话

> 这个程序要的是**外挂的 AT 指令 mesh 模块**；香橙派 3B 板载的是**标准 HCI 蓝牙控制器**。
> 想用板载的，等于重写整个蓝牙层；想省事，就用 40pin 外挂模块 + 改 `DEVICE_FILE` 一个宏。

## 该买什么蓝牙模块（2026-09-18）

**结论：JDY-24M**（深圳骏德 JDY 系列，淘宝约 10~20 元/个）。代码里的 AT 指令是**指纹级**的，能唯一锁定型号。

### 指纹比对

| 代码里的写法 | 出处 | JDY-24M 手册 |
|---|---|---|
| `BT_BAUD_9600 = '4'` / `BT_BAUD_115200 = '8'` | `app/app_bt.h:7-8` | `AT+BAUD` 参数表 4=9600、8=115200 ✅ |
| `AT+NETID1234` | `app/app_bt.c:204` | NETID 0000~FFFF ✅ |
| `AT+MADDR0001` | `app/app_bt.c:215` | MADDR 0001~FFFF ✅ |
| `AT+MESH` | `app/app_bt.c:84` | MESH 发数据 ✅ |
| 帧头 `f1 dd` | `app/app_bt.c:9` | 接收格式 `F1 DD ...` ✅ |
| `ff ff` 群发 | `app/app_bt.c:70` | FFFF = 广播 ✅ |
| 3.3V | — | 工作电压 1.9~3.6V ✅ |

> **最硬的指纹是那对波特率枚举值 `'4'` / `'8'`** —— 波特率参数表各模块不通用，这对值就是 JDY/HC 系的编码方式。

### 别买错系列

| 型号 | 能不能用 |
|---|---|
| **JDY-24M** | ✅ 要的就是它 |
| JDY-10M | ❌ 也支持 mesh，但数据帧是 `AA`/`BB` 格式，不是 `F1DD` |
| JDY-23 / JDY-25M | ⚠️ 25M 也是 mesh，帧格式不同，要核对 |

采购关键词：`JDY-24M 蓝牙mesh`。

### 比模块本身更容易漏的东西

1. **至少买 2 个** —— mesh 要有对端才能验证收发，1 个只能测 AT 指令
2. **USB-TTL 串口线**（CH340/CP2102，**3.3V 版**）—— 先在 PC 上用 LLCOM 手动验证再接板子
3. 杜邦线 + 就近一颗 100µF 电容（别从排针末端细走线取电）

### 到手先做这件事（代码里没做）

`init_bt`（`app/app_bt.c:95`）**从头到尾没发 `AT+ROLE5`**，但 JDY-24M 出厂默认不是 MESH 模式，必须手动配一次：

```
AT+ROLE5        → OK     进入 MESH 模式（代码里缺这一步）
AT+NETID1234    → OK     组网 ID，同组必须一致
AT+MADDR0001    → OK     短地址，同组内必须唯一
AT+RESET        → OK     重启保存
```

配置存在模块 flash，之后代码那几条 AT 指令就够用了。**两个模块 NETID 相同、MADDR 不同**（一个 `0001`、一个 `0002`）。

### 两个不用纠结的点

**波特率**：出厂默认有说 9600 有说 115200，批次不一。但代码两种都能过 —— 9600 走正常握手；115200 首次 `app_bt_status` 失败后会跳到 `app/app_bt.c:112` 直接切到 115200，末尾那次 `app_bt_status` 复检照样通过。

**`AT+MESH` 后面那个 `\0`**：`app/app_bt.c:84` 把字符串结尾的 NUL 一起拷进去了（`41 54 2b 4d 45 53 48 00`）。注释写了这是**固定头部的一部分**，别"顺手修掉"。

### 买不到怎么办

`post_read`/`pre_write` 就是为换模块设计的。拿这份代码当规格书，买之前让卖家给 AT 指令手册，核对五点：`AT+MESH`、`AT+NETID`、`AT+MADDR`、`AT+BAUD4|8`、`F1DD` 帧头。五项全中才能不改代码。

---

## 砍掉蓝牙改成纯串口，以及「这个项目有什么意义」（2026-09-18）

### 一、砍掉蓝牙：改动量比想象的小得多

蓝牙被**完全隔离在 `app/app_bt.c` 一个文件**里，通过 `Device` 结构体的两个函数指针接进来（`app/app_device.h:18-19`）：

```
app_device.c   ← 完全设备无关，只管 fd + 缓冲区 + 线程，一行都不用改
      ↑ post_read / pre_write（接缝）
app_bt.c       ← 唯一蓝牙相关文件
```

**注意区分两个文件，别一起删：**

| 文件 | 内容 | 砍蓝牙后 |
|---|---|---|
| `app/app_serial.c` | 纯 termios 配置（波特率/校验/停止位/阻塞/raw） | ✅ **留**，完全通用，跟蓝牙无关 |
| `app/app_bt.c` | 蓝牙私有协议（AT 指令 + F1DD 分帧） | 🔄 换成 `app_uart.c` |

改动清单：

1. `app/app_runner.c:23` 删掉 `app_bt_init(device);`
2. 新写 `uart_post_read` / `uart_pre_write`，装配到 `device->post_read` / `device->pre_write`
3. `app/app_runner.h:3` 的 `DEVICE_FILE` 改成 40pin 上开的那个 UART
4. `app_message.c` / `app_mqtt.c` / `app_pool.c` / `app_buffer.c` —— **一行不动**

### 二、⚠️ 坑：钩子不能简单设成 NULL

直觉上"不用钩子 = 裸透传"，但 `app_device.c:109` / `:149` 的判空之后，原始字节会直接冲进 `app_message_charsToJson`：

```c
char connection_type = chars[0];   // 无条件当 3 字节头读
int id_len  = chars[1];
int msg_len = chars[2];
char id_chars[id_len];             // VLA，尺寸失控
char msg_chars[msg_len];
memcpy(id_chars, chars + 3, id_len);   // 越界读（chars 只有 128 字节）
```

**后果**：栈越界读 + 往 MQTT 发垃圾，大概率段错误。

**所以那 3 字节头（`conn_type id_len msg_len`）是应用层线协议，不是蓝牙的。** 它被 `app_message.c` 无条件依赖，砍蓝牙不能砍它。

### 三、关键认知：`post_read` 的真正职责是「分帧」

串口是**字节流**，没有"包"的概念。`app_bt_postRead` 干的事，一半是解蓝牙（`f1dd` 头），**另一半是分帧**：

```c
// app/app_bt.c:41-55
if (memcmp(read_buf + i, fix_header, 2) == 0) {   // 找固定头
    if (buf_len < read_buf[2] + 3) return 0;      // 长度不够 → 等下一批
    ...                                            // 够了 → 切出一个完整的包
}
```

换成裸串口，**这活儿还得有人干**。这是串口网关最核心的技术问题 —— 定界。常见方案：

| 方案 | 做法 | 典型用例 |
|---|---|---|
| 固定头 + 长度 | `F1DD` + len + payload | 本项目蓝牙；很多工业模组 |
| 分隔符 | 以 `\r\n` 结尾 | AT 指令、多数传感器 ASCII 协议 |
| 定长 | 每个包固定 N 字节 | 电表 DL/T645（可变长）、老式仪表 |
| 超时分帧 | 静默 ≥3.5 字符时间即断帧 | **Modbus RTU** |
| 转义/字节填充 | 转义 0x7E 等特殊字节 | SLIP / PPP |

### 四、这个项目到底有什么意义

#### 网关存在的理由

一句话：**下游设备没有联网能力，上游云只认一种语言，中间必须有人翻译。**

拆开看：

1. **下游设备做不到**：几十 KB RAM 的 MCU 跑不了 TCP/IP + TLS + MQTT，装不下证书，断线重连得自己写
2. **上游云不认**：云只认 MQTT/JSON
3. **中间还得干一堆脏活**：

| 脏活 | 本项目对应模块 |
|---|---|
| 协议转换（裸字节 ↔ JSON） | `app_message.c` |
| 分帧 | `app_bt.c` 的 `post_read` |
| 速率不匹配（下游突发 vs MQTT 吞吐） | `app_buffer.c` 双缓冲 + `app_pool.c` 线程池 |
| 连接保持 / 重连 | `app_mqtt.c` 的 `connlost` 回调 |
| 断网缓存 | （本项目只有双缓冲，无持久化） |
| OTA 远程升级 | `OTA/ota_version.c` |
| 崩了自动拉起 | `daemon/` + systemd |
| 多设备聚合共用一条上行链路 | `Device` 结构 + `post_read` 钩子 |

#### 本项目具体在干什么

```
[蓝牙 mesh 设备群] ~~BLE mesh~~> [JDY-24M] <--串口--> [香橙派3B] <--MQTT--> [云]
                                          DEVICE_FILE              TOPIC_PUSH/PULL
```

`atguigu` = 尚硅谷，这是培训课程项目。所以意义有两层：

- **工程意义**：一个 MQTT 网关 / DTU 的真实形态
- **教学意义**：把嵌入式 Linux 核心技能串成一个完整项目 —— 文件 IO/termios、多线程+线程池+同步、生产者消费者（双缓冲）、网络编程+MQTT、函数指针/插件式架构、守护进程/信号、交叉编译/移植、OTA、systemd

### 五、砍掉蓝牙后，项目还有意义吗？**更有意义**

砍掉蓝牙后它变成 **串口服务器 / DTU（Data Transfer Unit）**。这不是"简化版教学玩具"，而是**工业物联网里出货量最大的网关形态**：

- 有人物联网 USR-DR 系列、亿佰特、汉枫、摩莎
- 典型链路：串口设备（PLC / 电表 / 传感器 / 老机床）→ DTU → 云

**产业现实**：中国有海量的存量设备只有 RS485 / RS232 口，**DTU 就是把这些设备"上网"的唯一途径**。所以砍掉蓝牙不是失去意义，是**回到了网关最本质、最主流的形态**。

### 六、具体怎么改

**方案：保留线协议，只换传输层**

```c
// 新建 app/app_uart.c，替换 app_bt.c 的角色
static int uart_post_read(char *data, int len)
{
    // 你的分帧规则：找自己定的帧头 / 等 \r\n / 超时断帧
    // 输出必须是 3 字节头格式：conn_type id_len msg_len id msg
}

static int uart_pre_write(char *data, int len)
{
    // 反向：把 3 字节头格式包成下游设备认的帧
}

int app_uart_init(Device *device)
{
    app_serial_init(device);          // ← 复用 app_serial.c，纯通用 termios
    app_serial_setBraudRate(device, BR_115200);
    device->post_read  = uart_post_read;
    device->pre_write  = uart_pre_write;
    return 0;
}
```

**最省事的版本**：如果下游就是块单片机/传感器，**保持 3 字节线协议不变**，只把自己定的分帧规则写进 `uart_post_read`。这样 `app_message.c` / `app_mqtt.c` / `app_pool.c` / `app_buffer.c` 全都一行不动。

**没有硬件也能先验证**：用 `socat` 造一对虚拟串口，一个当"板子"、一个当"下游设备"：

```bash
socat -d -d pty,raw,echo=0 pty,raw,echo=0
# 输出两个 /dev/pts/N，把 DEVICE_FILE 指过去
```

## 实施步骤：砍掉蓝牙改通用串口（2026-09-18）

> 详细设计见 `~/.claude/plans/steady-toasting-sutherland.md`。本节是**照着做**的操作清单。
> ⚠️ 修正之前的说法：我此前说「`app_device.c` 一行不用改」是**错的**，见步骤 7。

### 步骤总览与顺序

```
1. 新建 app/app_uart.h          ← 先定配置宏（数据格式的真相都在这）
2. 新建 app/app_uart.c          ← 分帧核心（最大块）
3. 改 makefile（3 处引用 + 新目标）
4. 新建 Test/app_uart_test.c    ← 单元测试
5. 跑 make app_uart_test 验证    ← ★ 检查点：不碰生产路径就能验证
6. 改 app/app_runner.h / .c     ← 接上生产路径
7. 改 app/app_device.c（drain 循环）
8. 改 Test/app_device_test.c
9. app/app_bt.c / .h 停用
10. 跑 make gateway 编译通过     ← ★ 检查点
11. socat 虚拟串口端到端        ← ★ 检查点
12. 交叉编译上板
```

---

### 步骤 1 — 新建 `app/app_uart.h`

配置宏**全部用 `#ifndef` 包裹**（否则 `-D` 会被头文件覆盖且**静默失效**，PC 上调试半天找不到原因）。

```c
/* ── 分帧模式（唯一的总开关）── */
#define UART_FRAME_MODE_HEADER_LEN  1
#define UART_FRAME_MODE_DELIMITER   2
#ifndef UART_FRAME_MODE
#define UART_FRAME_MODE  UART_FRAME_MODE_HEADER_LEN   /* ← 接真设备时改这里 */
#endif

/* ── 线协议公共 ── */
#ifndef UART_CONN_TYPE      /* 上行 JSON 的 conn_type，保持 1 与旧行为一致 */
#define UART_CONN_TYPE  1
#endif
#ifndef UART_ID_LEN         /* payload 头部多少字节是设备 id，0 = 无 id 概念 */
#define UART_ID_LEN     2
#endif
#ifndef UART_TAIL_LEN       /* 帧尾固定字节数（CRC 等），不进入 msg */
#define UART_TAIL_LEN   0
#endif

/* ── 模式 1：固定头 + 长度 ── */
#ifndef UART_HEADER
#define UART_HEADER     "\xAA\x55"
#endif
#define UART_HEADER_LEN ((int)(sizeof(UART_HEADER) - 1))
#ifndef UART_LEN_OFFSET     /* 长度字段相对帧首的偏移 */
#define UART_LEN_OFFSET 2
#endif
#ifndef UART_LEN_BYTES      /* 长度字段宽度：1 / 2 / 4 */
#define UART_LEN_BYTES  1
#endif
#ifndef UART_LEN_BIG_ENDIAN
#define UART_LEN_BIG_ENDIAN 1
#endif
#ifndef UART_LEN_ADJUST     /* 整帧总长 = 长度字段值 + 本值，见下方语义表 */
#define UART_LEN_ADJUST 3
#endif
#define UART_PAYLOAD_OFFSET (UART_LEN_OFFSET + UART_LEN_BYTES)

/* ── 模式 2：分隔符 ── */
#ifndef UART_DELIMITER
#define UART_DELIMITER  "\r\n"
#endif
#define UART_DELIM_LEN  ((int)(sizeof(UART_DELIMITER) - 1))

/* ── 容量与串口参数 ── */
#ifndef UART_RX_BUF_SIZE
#define UART_RX_BUF_SIZE  1024
#endif
#ifndef UART_WIRE_MAX       /* 钩子出口上限，必须 ≤ app_device.c 的 buffer[128] */
#define UART_WIRE_MAX     124      /* 留 4 字节余量，不顶格 128 */
#endif
#define UART_RX_FRAME_MAX (UART_WIRE_MAX - 3 - UART_ID_LEN)
#ifndef UART_BAUD_RATE
#define UART_BAUD_RATE    BR_115200
#endif
#ifndef UART_PARITY
#define UART_PARITY       Parity_NONE
#endif
#ifndef UART_STOP_BITS
#define UART_STOP_BITS    SB_1
#endif

int  app_uart_init(Device *device);
int  app_uart_postRead(char *data, int len);
int  app_uart_preWrite(char *data, int len);
void app_uart_reset(void);        /* 清空分帧状态，给测试/重连用 */
```

头文件 `#include "app_serial.h"` 即可（它内部已经 include 了 `app_device.h`，能拿到 `Device` 和三个枚举）。

#### `UART_LEN_ADJUST` 的语义 —— 配错就是永久错位

统一约定 **整帧总长 = 长度字段值 + `UART_LEN_ADJUST`**：

| 下游协议的约定 | `UART_LEN_ADJUST` |
|---|---|
| 长度字段 = payload 字节数（最常见） | `UART_PAYLOAD_OFFSET + UART_TAIL_LEN` = 3 |
| 长度字段 = 整帧字节数 | `0` |
| 长度字段 = 帧头之后的字节数 | `UART_HEADER_LEN + UART_LEN_BYTES` = 3 |

---

### 步骤 2 — 新建 `app/app_uart.c`

写之前先记住 **`post_read` 的三条契约**（`app_device.c` 依赖它们）：

1. 返回 **>0** = 有效长度；返回 **0** = 「数据不完整，等下一批」；返回 **-1** = 错误
2. 解析结果要**原地写回 `data` 参数**
3. **绝不能返回 >124 的长度** —— `read_thread_func` 的 `buffer` 只有 128 字节

#### 2.1 状态与辅助函数

```c
static unsigned char rx_buf[UART_RX_BUF_SIZE];   /* 刻意用 unsigned：杜绝符号陷阱 */
static int rx_len = 0;

static void rx_drop(int n);        /* 丢掉最前面 n 字节（memmove） */
static void rx_keep_tail(int keep);/* 只保留末尾 keep 字节 */
static int  rx_find(const char *pat, int pat_len, int from);
static int  wire_pack(char *out, const unsigned char *payload, int payload_len);
```

`wire_pack` 是**唯一的出口**，必须保证硬不变量 `out[1] + out[2] + 3 == 返回值`：

- `payload_len < UART_ID_LEN` → 丢帧（连 id 都装不下）
- `3 + payload_len > UART_WIRE_MAX` → 丢帧（**绝不返回超长值**）
- 全用 `memmove`（源目标可能重叠）
- **禁用一切 `str*` 函数**（msg 是二进制，可能含 `0x00`）

#### 2.2 两种分帧实现（共同骨架）

关键是要写成**一个循环**，这样一次调用能处理粘包：

```
loop:
  找帧头/分隔符
    找不到 → rx_keep_tail(N-1); return 0      // 半包，等下一批
               模式2额外：rx_len > UART_RX_FRAME_MAX → 整块丢弃重同步
  找到 → 丢掉它之前的垃圾（模式1）
  解析长度（严格按 unsigned 解析）
  长度非法 → rx_drop(1); continue             // ⚠️ 只丢 1 字节，不能整块清空
  长度不足 → return 0                          // 半包
  切帧 → wire_pack()
  无论该帧是否被丢弃，都必须 rx_drop(整帧长度) // 消费与丢弃都要前移
  命中 → return out_len
```

**三个容易写错的地方**：

- `rx_keep_tail(N-1)` **不能省** —— 不然 `AA 55` 或 `\r\n` 正好被切在两次 `read` 之间就**永久**认不出（典型的「实验室好的、现场偶发」）
- 长度非法时**只丢 1 字节**重新找头，**不能整块清空**（清空会吞掉后面真正的帧）
- 空帧（`msg_len == 0 && id_len == 0`）直接丢弃，**永不返回 0 长度** —— 0 是「半包」的保留值，且 0 长度帧会让 `charsToJson` 去读未初始化栈内存

#### 2.3 `app_uart_postRead` 入口

```c
int app_uart_postRead(char *data, int len)
{
    if (len > 0) {
        if (len > UART_RX_BUF_SIZE - rx_len) {
            log_error("累积缓冲已满(%d)，丢弃最老的一半", rx_len);
            rx_drop(rx_len / 2);        /* 丢老保新，靠重同步自愈 */
        }
        memcpy(rx_buf + rx_len, data, len);
        rx_len += len;
    }
    if (rx_len == 0) return 0;
    /* len == 0 是合法输入：没有新字节，只是再从残留里榨一帧（给 drain 循环用）*/
    ...按 UART_FRAME_MODE 分发...
}
```

#### 2.4 `app_uart_preWrite`

输入 `conn_type id_len msg_len id msg`，输出串口帧，**原地 `memmove` 写回 `data`**：

- **id 不剥**，按 `UART_ID_LEN` 宽度写回 payload 头部（不足补 0、超出截断），保证帧结构恒定 —— 不能让云端 JSON 多给几个字节就把对端帧结构搞乱
- 模式 2 **必须补分隔符**，否则对端无法分帧
- **必须做输入自洽校验** `3 + id_len + msg_len <= len`（旧 `app_bt_preWrite` 只查 `len < 6`，会越界读）
- 输出帧超过 `UART_WIRE_MAX` → 返回 -1
- ⚠️ **发送缓冲必须是栈数组**：`app_pool_init(5)` 起了 5 个工作线程，`write_task_func` 会**并发**调用 `pre_write`，static 缓冲会串数据（旧代码用 VLA 侥幸躲过，新实现要写清）

#### 2.5 `app_uart_init`

```c
app_uart_reset();                          /* 清上次运行的残留 */
app_serial_init(device);                   /* ← 完全复用 app_serial.c，不要动它 */
app_serial_setBraudRate(device, UART_BAUD_RATE);
app_serial_setParity(device, UART_PARITY);
app_serial_setStopBits(device, UART_STOP_BITS);
app_serial_setBlock(device, 1);            /* 阻塞读 VMIN=1，读线程不空转 */
tcflush(device->fd, TCIOFLUSH);
device->post_read  = app_uart_postRead;
device->pre_write  = app_uart_preWrite;
log_debug("设备文件: %s mode=%d", device->filename, UART_FRAME_MODE);
```

`app_serial_init` 内部会先设 9600 再被改成 115200，一次无谓中间态，无害。

---

### 步骤 3 — 改 `makefile`

三处独立引用**都要改**（漏一处就是 undefined reference）：

| 行 | 改法 |
|---|---|
| L10 | `app_bt := app/app_bt.h app/app_bt.c` → `app_uart := app/app_uart.h app/app_uart.c` |
| L24 | `OBJS` 里的 `$(app_bt)` → `$(app_uart)` |
| L65 | `app_device_test` 依赖链里的 `$(app_bt)` → `$(app_uart)` |

新增目标：

```make
# 分帧单元测试：默认模式 + 强制两种模式各编一遍
app_uart_test: Test/app_uart_test.c $(app_uart) $(app_serial) $(log)
	-$(CC) $^ -o $@ -IThirdparty -Iapp
	-./$@
	-rm $@
app_uart_test_hdr: Test/app_uart_test.c $(app_uart) $(app_serial) $(log)
	-$(CC) $^ -o $@ -IThirdparty -Iapp -DUART_FRAME_MODE=1
	-./$@
	-rm $@
app_uart_test_delim: Test/app_uart_test.c $(app_uart) $(app_serial) $(log)
	-$(CC) $^ -o $@ -IThirdparty -Iapp -DUART_FRAME_MODE=2
	-./$@
	-rm $@

# PC 自测：宏覆盖设备文件（配合 socat）
gateway-pc: $(SRCS)
	$(CC) $(CFLAGS) -DDEVICE_FILE='"/tmp/ttyGW"' $^ -o gateway $(IPATHS) $(LLIBS)
```

`gateway:`（板子用）**不动**，取头文件默认值。`.PHONY` 补上新增的目标。

---

### 步骤 4 — 新建 `Test/app_uart_test.c`

风格沿用现有测试（不引入断言框架），用极简 `CHECK` 宏 + 计数器，最后打印 `PASS n / FAIL m`（现有测试只打印日志，看不出对错）。

直接调用 `app_uart_postRead` / `app_uart_preWrite` / `app_uart_reset`，字节序列硬编码进数组 —— **这是唯一能精确控制「半包/粘包/逐字节」的层，PTY 做不到**。

#### 模式 1 用例

| 用例 | 期望 |
|---|---|
| 完整单帧 | 返回 11，三字节头 + id/msg 逐字节正确 |
| **逐字节喂**（循环 11 次每次 1 字节） | 前 10 次返回 0，最后一次返回 11 |
| 粘包（两帧一次喂） | 第一次返回帧 1；`postRead(buf, 0)` 返回帧 2 |
| 前导垃圾 + 完整帧 | 垃圾被丢弃，帧正确切出 |
| **假帧头** `AA 55 50 AA 55 05 ...` | 第一个头长度非法 → 丢 1 字节 → 在偏移 3 找到真头 |
| **长度字节 0x80 的符号陷阱** | 不崩、不越界，判非法后重同步（旧代码在此**当场段错误**） |
| 边界帧长 = 124（msg 恰好 119） | 返回 124，不越界 |
| 帧长 125 | 判非法丢弃，**绝不返回超长值** |
| msg 含 `0x00` / 含假帧头 `AA 55` | 原样透传，不影响切帧 |
| 空帧 / 空读 | 返回 0，不产生消息，不破坏 `rx_len` |
| 2000 字节无帧头垃圾 | 不越界，缓冲被限制 |
| f1dd 回归配置（`-DUART_HEADER='"\xf1\xdd"'`） | 验证宏改配置这条路真的通 |

#### 模式 2 用例

正常帧、半包、`\r` 与 `\n` 分两次喂（验证保留尾部 1 字节）、一次两帧、只有分隔符的空帧、超长无分隔符垃圾被清理。

#### `preWrite` 用例（两种模式）

正常帧逐字节比对、超长返回 -1、`len < 3` 返回 -1、**长度不自洽**（`data[1]=5, data[2]=200, len=10`）返回 -1。

**必写 round-trip 用例**：`preWrite` 的输出喂回 `postRead`，还原出相同 id/msg —— 这一个用例能一次抓住绝大多数配置错误。

---

### 步骤 5 — 跑单元测试（★ 检查点）

```bash
make app_uart_test          # 默认模式
make app_uart_test_hdr      # -DUART_FRAME_MODE=1
make app_uart_test_delim    # -DUART_FRAME_MODE=2
```

**这一步不碰生产路径就能验证分帧逻辑，通过了再往下走。**

---

### 步骤 6 — 改 `app/app_runner.c` 与 `.h`

`app_runner.c`：

```c
- #include "app_bt.h"
+ #include "app_uart.h"
  ...
  Device *device = app_device_init(DEVICE_FILE);
- // 初始化蓝牙，内部初始化串口
- app_bt_init(device);
+ if (device == NULL) { log_error("设备初始化失败: %s", DEVICE_FILE); return -1; }
+ if (app_uart_init(device) != 0) { log_error("串口初始化失败"); return -1; }
```

顺手修掉既有 bug：`app_device_init` 失败返回 NULL，旧代码直接喂给 `app_bt_init` → 解引用 NULL 段错误。

`app_runner.h`：

```c
#ifndef DEVICE_FILE
#define DEVICE_FILE "/dev/ttyS3"   /* 板子：uart3-m0（28 脚 TX / 27 脚 RX）*/
#endif
```

`#ifndef` **必须有** —— 否则 `-DDEVICE_FILE` 会被头文件覆盖且**静默失效**。

---

### 步骤 7 — 改 `app/app_device.c` 读线程

**问题**：`read_thread_func`（`app_device.c:101-123`）每次 `read()` 只调用**一次** `post_read`，只切出**一帧**。一次 read 若收到 3 帧，剩下 2 帧留在 `rx_buf` 里，而 `read()` 在 VMIN=1 下会**阻塞到有新数据** —— 残留帧要等下次数据到才处理。问答式设备就是**永久卡住**；持续积压最终撑满 `rx_buf` 触发丢弃。

（旧蓝牙版也有这个问题，只是 mesh 模块持续发帧掩盖了。）

**修法**（`app_device.c:109-120`，把 `if` 块换成 drain 循环）：

```c
if (len > 0 && device->post_read)
{
    log_debug("从设备文件读取数据: %.*s", len, buffer);
    len = device->post_read(buffer, len);
    /* 把残留缓冲里已完整的帧一次榨干，否则要等下次 read 才处理 */
    while (len > 0)
    {
        app_buffer_write(device->up_buffer, buffer, len);
        app_pool_registerTask(send_task_func, device);
        len = device->post_read(buffer, 0);   /* 0 = 无新字节，只再取一帧 */
    }
}
else if (len > 0)
{
    app_buffer_write(device->up_buffer, buffer, len);
    app_pool_registerTask(send_task_func, device);
}
```

契约向后兼容：`post_read(buf, 0)` 对旧 `app_bt_postRead` 是空操作 + 再解析一次，行为不变。

---

### 步骤 8 — 改 `Test/app_device_test.c`

```c
- #include "app_bt.h"
+ #include "app_uart.h"
- Device *device = app_device_init("/home/gxay/桌面/gateway/test_dev_file");
- app_bt_init(device);
+ Device *device = app_device_init(DEVICE_FILE);   // 改成 DEVICE_FILE，别硬编码绝对路径
+ if (device) app_uart_init(device);
```

---

### 步骤 9 — `app/app_bt.c` / `.h` 停用

**保留文件，从构建中移除**（步骤 3 已经把它移出 OBJS），两个文件顶部加：

```c
/* ⚠️ 已停用（蓝牙模块已由 app/app_uart.c 取代）。
   保留作为 post_read/pre_write 契约与「累积缓冲 + 半包返回 0」的参考实现。 */
```

理由：`docs/note.md`、`README.md`、`docs/ARCHITECTURE.md` 有大量**按行号**引用 `app_bt.c` 的内容，删掉会让文档全部失效；且它是钩子契约的活样例，横向对照排错很省事。不被编译就没有风险。

---

### 步骤 10 — 编译（★ 检查点）

```bash
make gateway          # 本机 x86，板子用
make gateway-pc       # PC 自测版，DEVICE_FILE 被覆盖成 /tmp/ttyGW
file gateway          # 确认产物架构
```

---

### 步骤 11 — socat 虚拟串口端到端（★ 检查点）

```bash
# 终端 1：造一对虚拟串口
socat -d -d pty,raw,echo=0,link=/tmp/ttyGW pty,raw,echo=0,link=/tmp/ttyDEV

# 终端 2：PC 版网关
make gateway-pc && ./gateway app

# 终端 3：模拟下游设备（pyserial，能精确控制半包时序）
python3 -c "
import serial, time
s = serial.Serial('/tmp/ttyDEV', 115200, timeout=2)
s.write(bytes([0xAA,0x55,0x08,0x01,0x02,0x61,0x62,0x63,0x64,0x65,0x66]))
time.sleep(0.3)
print('DOWN:', s.read(64).hex())
"

# 终端 4：云端
mosquitto_sub -h 192.168.159.1 -t gateway_to_remote -v
mosquitto_pub -h 192.168.159.1 -t remote_to_gateway \
  -m '{"conn_type":1,"id":"0102","msg":"414243"}'
```

⚠️ `socat` **必须 `raw,echo=0`**，否则 PTY 行规程的 `ONLCR/ICRNL` 会把 `\n` 改写成 `\r\n`，分隔符直接匹配不上。

---

### 步骤 12 — 交叉编译上板

```bash
# 1) /boot/orangepiEnv.txt 加 overlays=uart3-m0，重启，确认节点
ls -l /dev/ttyS3

# 2) 交叉编译 + 传输
make cross-compile
scp gateway-aarch64 orangepi@<板子IP>:/home/orangepi/gateway

# 3) 先做 TX/RX 短接回环自测 —— 没有第二台设备也能验证整条链路
./gateway app                 # 前台跑看日志，同时 mosquitto_sub 观察

# 4) 接真设备：TX/RX 交叉、必须共地、电平 3.3V
```

⚠️ `uart3_m0` 与 `i2c3_m0` **引脚复用，二选一**；`uart2_m0` 是调试串口别抢。

---

### 六个坑

| # | 坑 | 说明 |
|---|---|---|
| 1 | **PTY 掩盖问题** | socat 上波特率无意义、分包时序被平滑，「层 b 全绿」≠ 板上能跑 |
| 2 | **`UART_LEN_ADJUST` 配错** | 现场最常见的失败模式。症状是「rx 缓冲一直涨」「收到的 msg 少几个字节」。对策：拿真实抓包字节写进单元测试做回归 |
| 3 | **分隔符模式用在二进制协议上** | 数据里出现 `0x0A` 就切错帧。二进制协议请用模式 1 |
| 4 | **`conn_type` 变更破坏云端兼容** | 默认保持 `1`。若改成 `2` 表示串口，云端解析必须同步改 |
| 5 | **机械性遗漏** | `app_runner.c` 的 include、makefile 的**三处**引用、`Test/app_device_test.c` |
| 6 | **`-D` 被头文件覆盖** | `DEVICE_FILE` 不用 `#ifndef` 包住的话，`-DDEVICE_FILE` 静默失效 |

### 本次修 / 不修的既有 bug

**修**：
- 步骤 7 的 drain 循环（粘包卡帧）
- 步骤 6 的 NULL 检查
- `app_uart.c` 里显式夹长度，杜绝旧 `app_bt.c` 在长度字节 ≥ 0x80 时的**段错误**

**不修（超出本次范围，但值得知道）**：
- `app_buffer_read` 遇到超长消息会**永久毒住管道**（该消息不被消费，以后每次读都失败）
- `app_buffer_write` 失败被调用方忽略（`app_device.c:117`），缓冲区满时静默丢包
- `app_pool` 的 `mq_open` 没带 `O_NONBLOCK`，队列满(10)时 `mq_send` 会阻塞读线程

---

## app_pool_registerTask 的原理（2026-09-19）

### 一句话

它不是「把任务丢进数组」，而是**把「函数指针 + 参数」打包成一个定长结构体，序列化后塞进内核的 POSIX 消息队列**；真正的工作队列、互斥锁、条件变量、环形缓冲全由内核提供，所以 C 代码只有 6 行。

### 三段式拆解

```c
int app_pool_registerTask(void *(*func)(void *), void *argv)
{
    Task task = { .func = func, .arg = argv };     // ① 栈上打包
    return mq_send(mq, (char *)&task, sizeof(Task), 0); // ② 序列化投递
}
```

| 步 | 动作 | 要点 |
|---|---|---|
| ① | 栈上构造 `Task{func, arg}` | 只是**搬运**两个指针，不复制参数指向的数据 |
| ② | `mq_send` 把 `sizeof(Task)` 字节整块拷进内核队列 | 优先级恒为 `0` → 严格 FIFO |
| ③ | 某个 worker 在 `thread_func` 里 `mq_receive` 出来，调 `task.func(task.arg)` | 反序列化 + 执行 |

### 为什么必须是 `(函数指针, 参数)` 结构体

C 没有闭包 / lambda，无法「把一段代码连同它要用的上下文一起当值传递」。`Task` 就是**手写闭包**：

- `func` = 代码入口（`void *(*)(void *)` 统一签名）
- `arg` = 捕获的上下文（本项目里固定传全局 `device`）

想传多参数，就把它们塞进一个 struct，把它的地址当 `arg`。代价：**生命周期要自己保证**——`arg` 指向栈变量会 use-after-free；本项目传 `device`（静态全局）所以安全。

### 数据流全景

```
串口读线程 read_thread_func                     MQTT 回调 receive_msg_callback
        │                                                  │
        │ app_pool_registerTask(send_task_func, device)     │ app_pool_registerTask(write_task_func, device)
        └──────────────────┬───────────────────────────────┘
                           ▼
              /app_pool_mq  (内核态队列, 最多 10 条)
                           │
        ┌──────────────────┼──────────────────┐
        ▼                  ▼                  ▼
   worker0             worker1     ...     worker4        (app_pool_init(5))
   mq_receive → task.func(task.arg)
```

**生产者是「异步事件源」（读线程、MQTT 回调），消费者是 5 个 worker。** 调用方投递完立刻返回（队列不满时），不关心谁执行、何时执行。

### 内核替你做了什么

| 经典线程池要手写的 | 这里谁做 |
|---|---|
| 环形/链表任务队列 | 内核 mqueue |
| `pthread_mutex_t` 保护队列 | 内核 |
| `pthread_cond_t` 空了就睡、有货就唤醒 | 内核 |
| 阻塞等待逻辑 | `mq_receive` 内部 |

所以 `thread_func` 里没有任何锁和条件变量——**「没有任务就阻塞」是 `mq_receive` 的天然语义**，不是自己实现的。

### 四个关键参数

| 参数 | 值 | 含义 |
|---|---|---|
| `mq_maxmsg` | 10 | 队列**条目**上限，满了 `mq_send` 阻塞 |
| `mq_msgsize` | `sizeof(Task)` | 单条消息字节上限（64 位下 16 字节） |
| priority | 恒 `0` | 虽然 mq 支持优先级，这里没用 → FIFO |
| flags | `O_CREAT \| O_RDWR`，**无 `O_NONBLOCK`** | 满队列时**阻塞**而非返回 `EAGAIN` |

### 四个真实陷阱（本项目代码里都存在）

1. **队列满 → 阻塞生产者**。`mq_maxmsg=10`，10 条任务排队时 `mq_send` 卡住 → `read_thread_func` 卡住 → **停止读串口**，上游开始丢数据。改 `O_NONBLOCK` 则要处理 `EAGAIN` 自己重试或丢弃。
2. **返回值全被忽略**。`app_device.c:119` 和 `:208` 都没检查 `mq_send` 的 `-1`，投递失败=任务静默丢失。
3. **改 `Task` 定义后不 unlink 会 `EMSGSIZE`**。`mq_open` 对**已存在**的队列会忽略 `attr`，`mq_msgsize` 还是旧值。进程被 `SIGKILL` 时 `app_pool_close` 跑不到，`/dev/mqueue/app_pool_mq` 残留 → 新程序收发都失败。排查：`ls /dev/mqueue/`，清掉再跑。
4. **不做去重/互斥**。同一设备可能被同时投递多个 `write_task_func`，它们并发读写 `device->down_buffer` 和 `last_write_time`。任务间**没有串行化保证**——需要「同一设备的任务必须串行」时得自己加锁或用 key 做路由。

### 一句话对比

| 方案 | 投递函数的「等待」 | 队列实现 |
|---|---|---|
| 经典线程池（数组+锁+条件变量） | 有锁，快 | 用户态，可无限长 |
| **本实现（POSIX mqueue）** | 有内核队列，满则阻塞 | 内核态，硬上限 10 |
| 无锁环形队列 | 通常 `EAGAIN` 不阻塞 | 用户态，需自己做内存序 |

**选 mqueue 的收益**：代码量极小、跨进程可用（多个进程都能 `mq_open` 同名队列投递任务）、内核保证原子性。
**代价**：消息大小和条数都必须编译期定死，且满队列的背压会直接传导给生产者。

---

## receive_msg_callback 有什么用（2026-09-19）

### 一句话

它是**下行链路（云端 → 设备）的入口函数**，只做三件事：**翻译协议 → 入缓冲区 → 叫醒线程池**。真正的串口 `write()` 不在它里面，被甩给了 worker 线程。

位置在 `app/app_device.c:188`，`static` 修饰但注册给了 MQTT 模块当回调。

### 它站在哪条链路上

```
云端 mosquitto_pub -t remote_to_gateway
        │
        ▼  TCP/MQTT
  paho 库的收包回调线程
        │  msgarrvd()                        app_mqtt.c:48
        ▼  recv_callback(payload)   ← 就是这里分叉
  receive_msg_callback()                      app_device.c:188   ★ 本函数
        │
        ├─① app_message_jsonToChars    JSON → 字节数组
        ├─② app_buffer_write           写进 device->down_buffer
        └─③ app_pool_registerTask      往 /app_pool_mq 投递 write_task_func
                    │
                    ▼  (异步, 换线程)
              worker 线程 write_task_func      app_device.c:136
                    │  取帧 → pre_write → 200ms 节流
                    ▼
              write(device->fd) → 串口 → 下游设备
```

注册点：`app_device_start()` 里的 `app_mqtt_registerRecvCallback(receive_msg_callback)`（`app_device.c:228`）。

### 三步逐行拆

```c
static int receive_msg_callback(char *json)
{
    char chars_msg[128];
    // ① 协议转换：JSON 文本 → 二进制帧
    int msg_len = app_message_jsonToChars(json, chars_msg, sizeof(chars_msg));
    if (msg_len == -1) { log_error(...); return -1; }

    // ② 入队：帧追加到下行双缓冲区
    int result = app_buffer_write(device->down_buffer, chars_msg, msg_len);
    if (result == -1) { log_error(...); return -1; }

    // ③ 只投递「信号」，不投递数据
    app_pool_registerTask(write_task_func, device);
    return 0;
}
```

**关键设计**：`Task` 里传的是 `device`（全局设备对象），**不是数据本身**。数据走 `down_buffer`，任务只是「有活干了，去缓冲区拿」的**通知信号**。这就是为什么 `write_task_func` 第一件事是 `app_buffer_read`。

### 完整实例走一遍

云端发：
```bash
mosquitto_pub -h 192.168.159.1 -t remote_to_gateway \
  -m '{"conn_type":1,"id":"0102","msg":"414243"}'
```

| 步 | 在哪 | 发生了什么 | 字节 |
|---|---|---|---|
| 1 | paho 回调线程 | `msgarrvd` 拿到 payload，调 `receive_msg_callback` | `{"conn_type":1,...}` 文本 |
| 2 | `jsonToChars` | `conn_type=1`；`"0102"`→`01 02`；`"414243"`→`41 42 43`(="ABC") | — |
| 3 | `jsonToChars` | 拼 3 字节头：`[0]`=类型 `[1]`=id长度 `[2]`=msg长度 | **`01 02 03 01 02 41 42 43`** (len=8) |
| 4 | `app_buffer_write` | 加 `write_lock`，追加「1字节长度头+数据」 | **`08 \| 01 02 03 01 02 41 42 43`** (9字节) |
| 5 | `registerTask` | `mq_send` 投递 `{write_task_func, device}`，**立即返回 0** | — |
| 6 | worker 线程 | `mq_receive` 取出 → `task.func(task.arg)` | — |
| 7 | `write_task_func` | `app_buffer_read` 取回 8 字节 → `pre_write` 加工 → 节流 → `write(fd)` | 串口线上 |
| 8 | 下游设备 | 收到 `01 02 03 41 42 43`，知道是 id=`0102` 的 3 字节 "ABC" | — |

### 为什么要这么绕？直接 `write()` 不行吗

**不行**——因为它跑在 paho 的**回调线程**上。那条线程还要继续收 MQTT 包，一旦堵住，后续所有云端消息都堆在 socket 里。

看 [write_task_func](app/app_device.c#L136-L175) 里有两件「慢事」：

```c
long distance = app_common_getCurrentTime() - device->last_write_time;
if (distance < 200) usleep(200000 - distance * 1000);   // 最长睡 200ms
int write_len = write(device->fd, chars_msg, msg_len);    // 可能阻塞
```

`usleep(200ms)` + 阻塞 `write()` 直接放在回调里，等于**每收一条云端消息就把 MQTT 收包线程冻住 200ms**。甩给线程池后，回调函数从「执行者」退化成「登记员」，几十微秒就返回。

这也是**上下行对称设计**：上行 `read_thread_func` 读完也立刻 `registerTask(send_task_func, device)` 就回去 `read()`，不等 MQTT 发完。

### 两个真实隐患

**① 畸形 JSON 直接段错误**

`app_message.c:52-56`：

```c
cJSON *json_obj = cJSON_Parse(json);
if (json_obj == NULL) { log_error("json 解析失败"); }   // ← 只 log，没有 return！
cJSON *conn_type_json = cJSON_GetObjectItem(json_obj, "conn_type");  // 传 NULL 进去 → 返回 NULL
char conn_type = conn_type_json->valueint;   // ← 解引用 NULL，SIGSEGV
```

云端（或任何能往 `remote_to_gateway` 发包的人）发一条 `not-a-json`，**网关进程当场崩**。修法：`if (json_obj == NULL) { log_error(...); return -1; }`。

**② 缓冲区满了但任务已投递 / 投递失败但数据已入队**

- `app_buffer_write` 失败 → 直接 `return -1`，**不投递任务**，这半段逻辑是对的。
- 但 `app_pool_registerTask` 的返回值没查：队列满(10)时 `mq_send` 阻塞或返回 `-1`。若返回 `-1`，数据**已经躺在 `down_buffer` 里了**，这一帧要等**下一条**消息投递的任务来取（因为是 FIFO，届时会被读出）。如果之后再无消息，它就永远发不出去。

### 一句话总结

`receive_msg_callback` 只负责**「标准化 + 交接」**——把 MQTT 的 JSON 翻译成设备能懂的字节帧塞进缓冲区，再用一个不带数据的任务通知 worker 去取。它是**生产者-消费者模型里下行方向的消费者入口**，也是把慢 I/O 从协议栈线程解耦出去的那道闸门。

---

## app_serial.c — 串口 termios 配置层（只管配，不管收发）

### 一句话定位

`app_serial.c` 是**纯硬件参数配置模块**：它不 `read`、不 `write`、不解析任何协议，只负责把一个已经 `open()` 好的 `device->fd` 设置成"我们想要的串口形态"（原始模式 / 波特率 / 校验位 / 停止位 / 阻塞行为）。

它封装的是 Linux 的 `termios` API。**`open()` 只是把串口"接上"，参数得靠 `tcsetattr` 配。**

### 6 个函数一览

| 函数 | 改哪个字段 | 作用 |
|---|---|---|
| `app_serial_setRaw` | `cfmakeraw(&attr)` | 原始模式：关掉回显/行缓冲/信号/CR-LF 转换，字节原样进出 |
| `app_serial_setBraudRate` | `cfsetspeed(&attr, rate)` | 波特率 9600 / 115200 |
| `app_serial_setParity` | `c_cflag` 的 `PARENB\|PARODD` | 无 / 奇 / 偶校验 |
| `app_serial_setStopBits` | `c_cflag` 的 `CSTOPB` | 1 位 / 2 位停止位 |
| `app_serial_setBlock` | `c_cc[VMIN]` / `c_cc[VTIME]` | 阻塞读 vs 非阻塞（200ms 超时） |
| `app_serial_init` | 依次调用上面几个 + `tcflush` | 一次性把串口配成默认形态 |

### 三个关键设计点

**① 每个 setter 都必须是「读—改—写」三步**

```c
tcgetattr(device->fd, &attr);   // 1. 取出当前全部属性
attr.c_cflag &= ~CSTOPB;        // 2. 只改我要改的那一位
attr.c_cflag |= stop_bits;
tcsetattr(device->fd, TCSAFLUSH, &attr);  // 3. 整体写回
```

`termios` 是**一个结构体整体生效**的，不是"设置某一项"的增量接口。如果不先 `tcgetattr` 就声明一个**未初始化**的结构体直接 `tcsetattr` 回去，其他字段全是栈上的垃圾值，串口会变成什么样就不好说了。所以哪怕只想改一个 bit，也必须先读出来。

**② 枚举值直接就是 termios 宏**

```c
typedef enum { BR_9600 = B9600, BR_115200 = B115200 } BraudRate;
typedef enum { Parity_NONE = 0, Parity_ODD = PARENB|PARODD, Parity_EVEN = PARENB } Parity;
typedef enum { SB_1 = 0, SB_2 = CSTOPB } StopBits;
```

所以 `setParity` / `setStopBits` 里能直接 `attr.c_cflag |= parity;` ——枚举值本身就是"要或进去的那几位"。`NONE = 0` 是靠前面 `&= ~(PARENB|PARODD)` 清零来实现的，**清零和或值的顺序不能反**。

**③ `TCSAFLUSH`：设置生效的同时会丢弃未读数据**

三处 `tcsetattr` 都用 `TCSAFLUSH`，含义是"新参数立即生效 + 清空输入输出缓冲"。`app_serial_init` 里 5 个 setter 连续调用 = 连续 5 次 flush，最后还有一次 `tcflush(fd, TCIOFLUSH)`——对初始化场景无害，但要知道**运行期改参数会顺手丢掉串口里正躺着的半包数据**。

### 一个隐藏的顺序依赖：`cfmakeraw` 会动 `VMIN`/`VTIME`

glibc 的 `cfmakeraw()` 内部大致是：

```c
c_iflag &= ~(IGNBRK|BRKINT|PARMRK|ISTRIP|INLCR|IGNCR|ICRNL|IXON);
c_oflag &= ~OPOST;
c_lflag &= ~(ECHO|ECHONL|ICANON|ISIG|IEXTEN);
c_cflag &= ~(CSIZE|PARENB);  c_cflag |= CS8;
c_cc[VMIN] = 1;  c_cc[VTIME] = 0;   // ← 顺手把阻塞模式也设了
```

两个结论：

- 它**不动波特率位**（`c_cflag` 里只清 `CSIZE|PARENB`），所以 `init` 里"先 `setRaw` 再 `setBraudRate`"的顺序是安全的。
- 它**会把串口恢复成阻塞读**（`VMIN=1, VTIME=0`）。所以"先非阻塞试探、再切回阻塞"的流程（`app_bt.c` 的 `init_bt`）里，`setBlock` 必须在 `setRaw` **之后**调用，否则会被 `cfmakeraw` 覆盖掉。

### 它在架构里的位置

```
app_bt.c / app_uart.c        ← 协议层（AT 指令、分帧、post_read / pre_write 钩子）
        │  调用
        ▼
app_serial.c                 ← 本篇：termios 参数配置（不碰数据）
        │  操作
        ▼
device->fd                   ← 串口文件描述符（由上层 open）
```

`app_serial.c` 与"挂的是什么设备"**完全无关**——蓝牙模块也好、485 也好、单纯一根串口也好，对它来说都只是"一个需要设参数的 tty"。真正跟设备协议相关的部分（蓝牙的 AT 指令、`F1DD` 分帧）在 `app_bt.c` 里，通过 `device->post_read` / `device->pre_write` 两个钩子挂进读写链路。

### 眼下正在发生的事

`note.md` 里已经规划的重构（把 `app_bt.c` 的蓝牙私有协议换成通用的 `app_uart.c`）对它的处置是：

| 文件 | 处置 |
|---|---|
| `app/app_serial.c` | ✅ **留**，纯 termios 配置，完全通用 |
| `app/app_bt.c` | 🔄 换成 `app/app_uart.c`（分帧 + 钩子） |

所以 `app_serial.c` 是这次重构里**唯一不用动的硬件层**，`app_uart.c` 的 `app_uart_init()` 直接复用它。

### 顺手记下的几个小坑

1. **拼写**：函数名是 `setBraudRate`（Braud），不是 Baud。搜索代码时要按 `Braud` 搜才搜得到。
2. **`cfsetspeed` 的返回值没查**：波特率不合法时它返回 `-1`，这里被忽略了，会静默沿用旧波特率。
3. **只有 `tcflush` 的返回值被检查了**：前面 5 个 setter 的返回值在 `app_serial_init` 里都没查，`tcsetattr` 失败（比如 fd 已失效）只能靠它内部的 `log_error` 暴露。
4. **`setBlock` 非阻塞分支的 `VTIME = 2` 单位是 0.1 秒**，即 **200ms** 超时，不是 2ms。

---

## 实战：给下游设备设置串口波特率

目标硬件：**香橙派 3B（RK3566）**，通过 40pin 上的 UART 与下游设备通信。

### 一、代码层：波特率改哪里

波特率的"唯一真源"只有两处：

| 位置 | 作用 |
|---|---|
| `app_serial_setBraudRate()` | 底层动作（`cfsetspeed`） |
| `BraudRate` 枚举（`app_serial.h`） | **能选哪些值** |

调用点有三处：`app_serial_init` 先写死 9600；`app_bt.c` 的 `init_bt` 再改成 115200；`app_uart.c` 的计划是走宏 `UART_BAUD_RATE`（默认 `BR_115200`）。

**接下游设备，改的是 `app_uart.h` 里那一行宏。**

#### 前提：先把枚举扩了

```c
typedef enum { BR_9600 = B9600, BR_115200 = B115200 } BraudRate;
```

下游设备如果不是 9600/115200（很多 PLC、电表、传感器是 19200 / 38400 / 57600），必须先扩：

```c
typedef enum
{
    BR_4800   = B4800,
    BR_9600   = B9600,
    BR_19200  = B19200,
    BR_38400  = B38400,
    BR_57600  = B57600,
    BR_115200 = B115200,
} BraudRate;
```

`Bxxxx` 是 termios 的 `speed_t` **编码常量，不是数字**（`B9600` 实际等于 13，`B115200` 等于 4098）。绝不能自己写 `115200` 传进去——termios 用的是一张查表编码，直接传数字会得到错误甚至非法的波特率。

#### 顺序

必须在 `open()` 之后、真正收发之前设。`app_serial_init` 内部先设 9600 再被改成目标值，中间有一小段 9600 的窗口；因为每次 `tcsetattr` 都带 `TCSAFLUSH`，这窗口里下游发来的数据会被丢弃。通常无害，但**初始化时最好让下游设备先静默**。

### 二、三个会挡住你的代码问题

**① 设备路径硬编码**：`app_runner.h` 里写死 `#define DEVICE_FILE "/dev/ttyS1"`。香橙派 3B 上具体是哪个 `ttySx`，取决于开了哪个 UART 的 overlay。

**② `open()` 缺 `O_NOCTTY`**（`app_device.c:33`）：

```c
device->fd = open(filename, O_RDWR);
```

规范写法是 `open(filename, O_RDWR | O_NOCTTY | O_NONBLOCK)`。少了 `O_NOCTTY`，如果网关以守护进程方式跑，串口可能变成进程的**控制终端**，之后一个 SIGHUP 就把进程杀了。

**③ `open()` 缺 `O_NONBLOCK`**：某些串口在 `CLOCAL` 未置位时会**等 DCD 载波信号**，`open()` 直接卡死。标准四步：

1. `open(path, O_RDWR | O_NOCTTY | O_NONBLOCK)` —— 先不阻塞地打开
2. `tcgetattr` / 改参数 / `tcsetattr`
3. `fcntl(fd, F_SETFL, 0)` 清掉 `O_NONBLOCK`
4. **注意**：之后阻塞行为由 `VMIN`/`VTIME` 决定（见 `app_serial_setBlock`）

内置 UART 通常不会犯这个病，但如果程序启动时卡在打开设备那步，就是它。

### 三、验证

```bash
stty -F /dev/ttySx -a          # 看内核里实际生效的参数（含 speed）
```

`stty` 读出来的是**内核里真正生效的**值。如果它和代码里设的不一致，说明 `tcsetattr` 失败了——而 `app_serial.c` 里 5 个 setter 的返回值都没检查，只会打一行日志，很容易被忽略。

回环自测：把 TX 和 RX 短接，一端 `cat /dev/ttySx`，另一端 `echo hello > /dev/ttySx`，能回显说明 UART 节点、权限、参数都通了。

### 四、接线（最容易翻车的地方）

- **电平**：香橙派 3B 的 UART 是 **3.3V TTL**，直接接 5V 设备会烧。要接 5V 设备必须加电平转换。
- **交叉**：本机 TX → 对方 RX，本机 RX → 对方 TX。TX 接 TX 是最常见的错误，现象是"完全收不到数据"。
- **共地**：GND 必须连，只接两根信号线时好时坏、或者干脆不工作。
- **别用调试串口**：RK3566 主线设备树里 **serial2 是控制台（1500000 波特率）**，`/dev/ttyS2` 被 console 占着，不能拿来接下游设备。

> 待确认（未查证）：香橙派 3B 的 40pin 上具体暴露了哪几个 UART、对应哪几个物理引脚、以及开 overlay 的确切配置文件名。需要用官方 wiki / Armbian 文档确认后再补。
>
> 已确认（用户提供）：**UART3 → `/dev/ttyS3`**，本项目就接这个。

### 五、怎么知道下游设备的波特率和帧格式

串口参数是**双方协商**的，不是猜出来的。分两种情况：

- **设备还没定** → 你自己定。选 **115200**（最常见），然后让对方设备也配成 115200。
- **设备已在手上** → 用下面四种办法查。

#### ① 查手册 / 铭牌 / 拨码开关（优先）

设备型号搜 datasheet；工控设备身上常有 **DIP 拨码开关**，那通常就是波特率选择；部分设备带厂家配置软件，连上就能看到全部参数。**这一步能解决大部分情况。**

#### ② 示波器 / 逻辑分析仪量位宽（最确定）

UART 一位的持续时间 = **1 / 波特率**：

| 波特率 | 一位时间 |
|---|---|
| 9600 | 104 µs |
| 19200 | 52 µs |
| 38400 | 26 µs |
| 115200 | 8.7 µs |

抓一帧波形，量**最短的脉冲**就是一位。8 通道逻辑分析仪配 PulseView/sigrok 能自动识别波特率。

#### ③ 逐个试，看字节长什么样（最实用，无需额外设备）

判断依据——**波特率错了会怎样**：

- **波特率偏** → 采样点错位 → 一堆 `0x00` / `0xFF` / 随机高位字节，无可读字符
- **波特率对** → 可读 ASCII，或有规律结构（固定帧头、递增序号）

```bash
for b in 1200 2400 4800 9600 19200 38400 57600 115200; do
  stty -F /dev/ttyS3 $b raw -echo
  printf '\n=== %s ===\n' "$b"
  timeout 2 cat /dev/ttyS3 | xxd | head -4
done
```

**设错波特率不会损坏任何东西**，只是收到乱码，放心试。

#### ④ 被动设备：光听是听不到的

**最容易踩的坑**：从机设备（Modbus RTU 从站、多数传感器）平时一个字都不发，**只有被问才回答**。这时 `cat` 永远收不到数据，跟波特率对不对无关。只能靠 ①查手册 或嗅探。

**嗅探**：设备原本接在别的机器上正常跑时，可在 TTL 电平下**并一个接收端偷听**——第三方只接 RX 和 GND，**绝不接 TX**。

> ⚠️ 下游若是 **RS-485 多点总线**，不要随便往里发试探数据，可能干扰同总线上其他设备。点对点 TTL 串口则随便试。

#### 帧格式也是"看"出来的

拿到正确波特率下的数据后，帧格式靠读不靠猜：

1. 反复出现的相同字节序列 → **帧头**
2. 帧之间的固定结尾（`0D 0A`、`7E` 等）→ **分隔符模式**
3. 帧头后紧跟一个字节、其值 ≈ 后续字节数 → **长度字段模式**

例：`AA 55 03 41 42 43 | AA 55 03 44 45 46` —— `AA 55` 是帧头、`03` 是长度、后 3 字节是负载。这正是 `app_uart.h` 里那套宏预留的形态。

#### 实操建议：先在 PC 上用 LLCOM 摸清参数

PC 上装了 **LLCOM**，比在板子上敲命令方便：USB-TTL 转接板接下游设备，LLCOM 开串口，波特率下拉框逐个试，能出可读文本就是对了。注意转接板电平选对（3.3V/5V，看设备）。**先在 PC 上把参数摸清楚再搬到香橙派上**，省得反复改板子配置。

---

## 下游设备选型：工业实践视角

### 六大类下游设备

| 类别 | 例子 | 协议谁定 |
|---|---|---|
| **MCU 开发板** | STM32、ESP32、Arduino、Pico | **你自己写** |
| 串口传感器模块 | 温湿度、气体、GPS、激光测距、RFID、扫码枪 | 厂家定，查手册 |
| 执行器控制板 | 继电器板、步进电机驱动、舵机板、变频器 | 多半查手册 |
| 工业设备 | PLC、电表、称重仪表、Modbus RTU 从站 | 标准协议 + 寄存器表 |
| 通信模块 | 4G DTU、LoRa、蓝牙模块 | 厂家定 |
| PC / 调试工具 | USB-TTL + LLCOM | 随便发 |

### 判断"工业实践意义"的四条标准

1. **对标真实产品** —— 有人物联 USR-DR 系列、亿佰特、研华的边缘网关做什么，你就做什么
2. **协议是硬通货** —— Modbus RTU/TCP、DL/T645（电表）、CAN、IEC104。协议栈自己实现过 = 面试直接能聊
3. **可靠性工程** —— 断网缓存补传、时间戳对齐、看门狗、心跳保活。这是"实验室能跑"和"现场能跑"的分水岭
4. **可运维性** —— 远程配置、远程升级（本项目已有 OTA 骨架）

### Modbus RTU 协议要点

物理层：**RS485 半双工**，A/B 差分线，总线两端各一个 120Ω 终端电阻。

```
地址(1) | 功能码(1) | 数据(N) | CRC16(2)     ← CRC 低字节在前
```

常用功能码：`03` 读保持寄存器 / `04` 读输入寄存器 / `06` 写单个寄存器 / `16` 写多个寄存器。

架构：**主从，主站轮询，从站绝不主动发**（只有被问才答）。所以「光 cat 收不到数据」在 Modbus 上是常态。

#### ⚠️ Modbus 的分帧方式和本项目现有的 `UART_FRAME_MODE` 都不兼容

**Modbus RTU 用「3.5 个字符时间的静默间隔」分帧，不是分隔符字节，也不是固定帧头。**

`app_uart.h` 里预留的两种模式（固定头+长度 / 分隔符）**都套不上**。走 Modbus 要换思路，两条路：

1. **定时器判超时**：用 `poll`/`select` 带超时，两字节间隔超过 3.5 字符时间即认为帧结束
2. **利用主站优势**（更简单可靠，工业网关常见做法）：你发的请求就决定了响应长度 —— 功能码 `03` 读 N 个寄存器 → 响应固定 `5 + 2N` 字节。不需要通用分帧，只要一个**请求-应答状态机**

> 3.5 字符时间：115200 波特率下约 300 µs；9600 下约 4 ms。

### 边缘 AI 异常检测的分层

工业异常检测的工程现实：**90% 靠规则，10% 靠模型**。分层做才讲得通。

| 层 | 方法 | 在哪跑 |
|---|---|---|
| L1 | 硬阈值（电流 > 100A 报警） | 网关本地，毫秒级 |
| L2 | 统计（滑动均值/方差、3σ、变化率） | 网关本地 |
| L3 | 模型（Isolation Forest / 小 autoencoder / 1D-CNN） | 网关本地或云端 |

真正有工程含量的是**链路**而非模型本身：

- 特征窗口怎么算、时间戳怎么对齐
- 模型怎么部署（ONNX Runtime 或纯 C 手写推理）
- **模型怎么远程更新**（OTA 骨架复用）
- **告警去抖**（避免告警风暴）

> RK3566 据称带 NPU（约 0.8 TOPS，未查证），但时序数据用不上 NPU，CPU 足够；NPU 是给视觉留的。

另一条更有说服力的路：**网关上报结构化数据 + 云端 LLM 做告警根因分析和运维问答**（AIoT + LLM），比"我训了个 LSTM"更能讲。

---

## 串口分帧（framing）是什么

### 一、根源：UART 是字节流，不是消息流

串口硬件只做一件事：**把字节一个位一个位地搬过去**。它对"消息""帧""包"一无所知。你从串口拿到的是一条**没有边界的字节流**。

```c
char buffer[128];
int len = read(device->fd, buffer, sizeof(buffer));
```

**请求 128 字节，实际拿到几个完全不确定**：可能 1 个、可能 37 个、可能 128 个。取决于此刻内核缓冲区里正好攒了多少。这不是 bug，这就是串口的本质。

### 二、于是必然发生两件事

```
粘包：一次 read 拿到两条粘在一起
  设备发:  [A 消息][B 消息]
  你收到:  ABBBBBBBBBBBBBBBB   ← 边界没了

半包：一条消息被切成两次 read
  设备发:  [A 消 息]
  你收到:  "A 消"  ...  "息"    ← 被劈成两半
```

两个问题都**无法避免**，只能在应用层解决。

**分帧（framing）= 从这条无边界字节流里，切出一条完整消息。**

> 类比：和朋友发微信，但信道会把多条消息粘成一条、或把一条切成两半，还不告诉你边界在哪。分帧就是双方约定的一套切分规则。

### 三、四种分帧方法

| 方法 | 怎么切 | 优点 | 缺点 |
|---|---|---|---|
| **① 固定长度** | 每条消息都是 N 字节 | 最简单 | 长度不能变，不实用 |
| **② 分隔符** | 遇到 `\r\n` 就认为一条结束 | 实现简单，人能直接看懂 | **负载里不能出现分隔符**，否则提前截断 |
| **③ 帧头 + 长度字段** | 找到 `AA 55`，读下一字节得知长度 | 负载可以是任意字节（含 `0x00`） | 要处理帧头出现在负载里的情况 |
| **④ 静默间隔** | 两字节间隔超过 X 时间即认为帧结束 | 不占任何字节，负载完全自由 | 需要定时器/超时机制 |

**Modbus RTU 用的是第 ④ 种**（3.5 个字符时间的静默间隔）。

### 四、本项目已有的分帧实现：`app_bt_postRead`

用的正是**第 ③ 种：帧头 + 长度字段**。

```
f1 dd 07 23 23 ff ff 41 42 43
│  │  │  └─ 7 字节（2+2+3）─┘
│  │  └ 长度字段 = 7
└──┴ 帧头
```

标准分帧流程：

1. 把新收到的数据**追加**到累积缓冲区 `read_buf`（处理半包）
2. 在缓冲区里**找帧头** `f1 dd`
3. 找到 → 读长度字段 → **判断够不够一帧**，不够就 `return 0` 等下一批
4. 够了 → 切出来，`remove_data()` 移走这一帧，返回有效长度

**骨架是对的**，`app_uart.c` 的新设计就是它的正规化版本。

### 五、现有实现的三个坑

#### 坑 ①（最严重）：`buf_len` 是 `char`

```c
static char read_buf[1024];   // 1024 字节缓冲区
static char buf_len;          // ← char！最大只能表示 127
```

缓冲区 1024 字节，**记录长度的变量最大只到 127**。而 `read()` 一次最多返回 128 字节：

```c
buf_len = 3;                      // 上次残留
memcpy(read_buf + 3, data, 128);
buf_len += 128;                   // 131 → char 溢出 → 变成 -125
// 下一次调用：
memcpy(read_buf + (-125), data, len);   // ← 越界写！踩到 read_buf 前面 125 字节
```

`read_buf` 是 `static`，写它会破坏其他静态变量。且 C 里 `signed char` 溢出本身是**未定义行为**。

**修法**：`static int buf_len;`，且 `memcpy` 前检查 `buf_len + len <= sizeof(read_buf)`。

#### 坑 ②：长度字段没校验，且是有符号的

```c
if (buf_len < read_buf[2] + 3) { ... }        // read_buf[2] 是 signed char
data[2] = read_buf[2] - 4;
memcpy(data + 5, read_buf + 7, data[2]);      // ← data[2] 可能是负数
```

协议约定长度字段在 5~16 之间（代码注释里写了），**但代码从未检查**。

干扰下收到 `f1 dd 80 ...`：`read_buf[2]` = `0x80` = **-128**：

- `buf_len < (-128 + 3)` → 恒假，跳过所有保护
- `data[2] = -132`
- `memcpy(data + 5, read_buf + 7, data[2])` → 长度提升成 `size_t` 变成 **1.8×10¹⁹** → **段错误**

**修法**：长度先转 `unsigned char` 再校验合法区间；非法就**丢 1 字节重新找头**（不能整块清空，会吞掉后面的真帧）。

#### 坑 ③：一次只出一帧，没有 drain 循环

函数找到并处理**一帧就 return**。若一次 read 里粘了两帧，第二帧留在 `read_buf` 里，要等下一次 read 触发。而调用方 `read_thread_func` 只在 `len > 0` 时才调 `post_read`——**设备发完两帧就静默的话，第二帧永远卡在缓冲区里出不去。**

**修法**：用 `while` 循环榨干缓冲区（即 note.md 里的 "drain 循环"，`len == 0` 也作为合法输入那条）。

### 六、为什么这三个坑值得单独讲

它们的共同特征：**实验室跑不出来，现场才偶发**。要凑齐"一次收到 125+ 字节""被干扰的长度字段""两帧粘一起后设备静默"这些条件。

这正是分帧值得**单独成模块 + 单独写单元测试**的原因 —— `Test/app_uart_test.c` 用硬编码字节序列精确控制半包/粘包/逐字节，就是干这个的，PTY 做不到这种精度。

---

## Modbus RTU 主站接入（方案设计）

项目下一阶段：从"透传网关"升级为"主动轮询 Modbus 从站的边缘网关"。完整计划见 `~/.claude/plans/goofy-juggling-diffie.md`。

### 已定决策

| 项 | 值 |
|---|---|
| 设备节点 | `/dev/ttyS3`（香橙派 3B UART3） |
| 功能码 | 只读：0x03 / 0x04 |
| `conn_type` | **3**（蓝牙用 1） |
| 上行 `msg` | 带标签文本，如 `T=26.5,H=60.2` |
| 解码深度 | 数值解码 + 本地阈值告警（L1 层） |
| 轮询配置 | 编译期静态表 |

### 三个最重要的设计判断

#### ① 分帧必须靠**长度**，不能靠静默间隔

Modbus RTU 规范用 3.5 个字符时间的静默做帧边界，但算一下就知道行不通：

| 波特率 | 1 字符 | t3.5 | 10ms tick 相当于 |
|---|---|---|---|
| 9600 | 1.146 ms | **4.0 ms** | 8.7 个字符时间 |
| 38400 | 0.286 ms | 1.0 ms | 35 个字符时间 |
| 115200 | 95.5 µs | **334 µs** | **105 个字符时间** |

115200 下要分辨 334µs 的间隔，需要 tick 远小于 334µs 加上亚 100µs 的调度延迟 —— **普通 Linux 进程做不到**。9600 下"勉强可以"反而更危险：台面上能跑，现场偶发失败。

**正确做法**：主站知道自己请求了什么，响应长度可推 ——
- FC03/04 → `5 + 2N`
- 异常响应（功能码 \| 0x80）→ 固定 5
- 攒够 3 字节后改用响应**自己的字节数字段**（`3 + bytecount + 2`）修正，容忍从站截短

静默只用于**响应超时**（≥300ms），这个量级 PTY 和真实串口测出来一致 —— 所以整套协议逻辑都能在 PTY 上测。

> 另两个时序细节：`write()` 返回 ≠ 数据已上线，必须 `write` → `tcdrain(fd)` → `usleep(t3.5)` 才开始计超时；每次事务前 `tcflush(fd, TCIFLUSH)` 并清空自己的累积缓冲。

#### ② 读线程必须补上定时能力

`read_thread_func` 现在是裸阻塞 `read()`，协议层**永远拿不到控制权**，无法判断"响应结束了没""从站掉线了没"。改成 `poll()` + 超时 + `on_idle` 钩子。

> **不要用 `app_serial_setBlock(device, 0)`（VMIN=0/VTIME=2）代替。** `VTIME` 单位是 0.1 秒，最小非零值就是 100ms，而且 VMIN=0 时按**字符间间隔**计时 —— 一个成串到达的响应要等满 200ms 才交付，比响应超时还长。`poll` + `VMIN=1` 则一有字节立刻返回，超时任意可调。

#### ③ 上行帧必须由新导出函数投递

`send_task_func` 是 `static`（`app_device.c:61`），协议模块叫不到它。新增 `app_device_sendUp()` 把"写 up_buffer + 注册发送任务"封起来。

**不能**让 `on_idle` 把帧暂存等下次 `post_read` 返回 —— `read_thread_func` 只在 `len > 0` 时调 `post_read`，**从站一沉默帧就永远发不出去**（就是上面"坑 ③"那一类 bug）。

### Modbus CRC16 要点

多项式 `0xA001`（反射的 `0x8005`），初值 `0xFFFF`，**无最终异或**，传输时**低字节在前**。

「低字节在前」是最容易写错也最容易测出来的地方 —— 用规范里的标准向量：

```
01 03 00 00 00 0A  →  CRC = 0xCDC5  →  线上字节  C5 CD
```

**第一条测试就写这条**。字节序反了、或没做反射的实现，立刻挂。

其他已核算的向量（用独立实现逐条验证过）：

| 用途 | 字节 | 线上（低字节在前） |
|---|---|---|
| FC03 读 2 寄存器 @0 | `01 03 00 00 00 02` | `C4 0B` |
| FC03 读 4 寄存器 @0 | `01 03 00 00 00 04` | `44 09` |
| FC03 读 2 寄存器 @6 | `01 03 00 06 00 02` | `24 0A` |
| FC04 读 1 寄存器 | `02 04 00 00 00 01` | `31 F9` |
| FC03 响应 2 寄存器 | `01 03 04 00 0A 00 0B` | `9B F6` |
| 字节数截短 | `01 03 02 00 0A` | `38 43` |
| 异常码 非法数据值 | `01 83 02` | `C0 F1` |
| 异常码 非法地址 | `01 83 03` | `01 31` |
| 广播地址 | `FF 03 00 00 00 02` | `D1 D5` |

### 其他关键设计点

- **告警必须边沿触发**：只在 `正常→越限` 和 `越限→正常` 两个边沿上报。电平触发 = 告警风暴（1 秒一条，一晚上几万条）。
- **时间基准用单调时钟**：`gettimeofday` 会被 NTP 回拨，导致 `now >= deadline` 长期不成立、状态机静默卡死。Modbus 所有 deadline 用新增的 `app_common_getMonoTimeMs()`（`CLOCK_MONOTONIC`）。
- **时钟可注入**：`app_modbus_setClock()` 让超时/重试用例零真实耗时、完全确定性。
- **上行 `id` = `[从站地址, poll_index]`**：FC03 的**响应里不含寄存器地址**，没有索引云端无法解释数据。
- **只读也必须挡住下行**：`write_task_func` 仍在，云端一发消息就会往 Modbus 总线写裸字节。`pre_write` 要**显式拒绝**（返回 -1 + 日志），不能返回 0 静默吞掉 —— 静默吞掉的话现场表现是"什么都没发生"，查不出来。

### 测试策略：PTY 假从站

本机**没有 socat**，用 `openpty()` 自造 PTY。可行性：PTY 不需要特权，`cfmakeraw`/`tcsetattr`/`tcflush`/`tcdrain` 在 pts 从端全部可用（`app_serial_init` 能原样跑）。

**因为设计是长度驱动分帧，PTY 无法复现 t3.5 间隔这件事完全不构成损失。**

两个注意：PTY 不按波特率限速，**绝不断言 tick 粒度以下的时序**；测试**只读写 master 端**，否则会和网关抢字节。

### 下游设备选型（计划的缺口）

计划里**没有指定具体设备**——它写的是"接入 Modbus 从站的通用能力"，设备靠编译期静态表填进去。这里补上。

**主线：STM32F103C8T6 跑 Modbus RTU 从站固件**（零成本，已有硬件，寄存器表自己定）。霍尔传感器接上去，就是一个"旋转设备状态监测节点"。

建议寄存器表：

| 寄存器 | 内容 | 类型 | 倍率 | 单位 |
|---|---|---|---|---|
| `0x0000` | 转速 | u16 | 1 | RPM |
| `0x0001` | 累计计数 | u16 | 1 | 次 |
| `0x0002` | 预留（温度/状态） | u16 | 1 | — |

对应轮询表：

```c
static const ModbusField fields_motor[] = {
    { "RPM", MB_U16, 1.0f, NULL, 0.0f, 3000.0f },  /* 超 3000 报警 */
    { "CNT", MB_U16, 1.0f, NULL, 0.0f, 0.0f    },  /* hi=0 表示不判阈值 */
};
static const ModbusPoll g_poll_table[] = {
    { 0x01, 0x03, 0x0000, 2, 1000, fields_motor },  /* 从站1，每 1 秒读 2 个寄存器 */
};
```

串口参数正好对上计划默认值 `BR_9600` + `Parity_EVEN`（工业默认 8E1），STM32 照配即可。

#### ⚠️ 缺口：STM32 从站固件不在计划范围内

计划从头到尾只讲**网关侧**。就算计划全做完，也只有"一个会发问的主站"，没有"能回答的从站"——**调试时会一直超时**。

需要的 STM32 固件：
- Modbus RTU 从站：接收 → 校验 CRC → 按 03/04 应答 → 组帧回发
- 霍尔传感器读取：外部中断计数 / 定时器输入捕获 → 算转速
- 裸机 + HAL/标准外设库即可，不需要 RTOS

#### 破解"自导自演"质疑

两端都自己写，面试官会问"怎么证明你能跟**真设备**互通？"

**办法：再挂一个便宜的商用真设备到同一条 485 总线上**（温湿度变送器 / RS485 继电器板）。故事就变成"我的主站同时轮询一台商用变送器和自己实现的从站模拟器"——**互操作性直接被证明**。

预算参考（价格随行就市，需自行核对）：

| 物品 | 约价 | 说明 |
|---|---|---|
| USB 转 RS485 模块 | 13 元 | PC 端调试总线用，省一半时间 |
| MAX485 自动收发模块 ×2 | 10 元 | **认准「自动收发方向切换」**，否则要额外加 GPIO 控制 DE/RE |
| 温湿度变送器（工业 485 型） | 35 元 | 真设备，证明互操作 |
| 合计 | **≈58 元** | 剩 40 元可加 RS485 继电器板 |

> ⚠️ **别买电表 / PZEM-004T 那类**：它们的供电就是被测电路，要接 **220V 市电**，接线不当有触电风险，不值得拿安全换。

#### 不阻塞开发

**Phase 1 / Phase 2 完全不需要硬件**——`openpty()` 造假从站就能把 CRC、分帧、超时重试、告警边沿、轮询调度全测完。设备可以边做边等快递。

---

## app_uart.c 落地：分帧实现 + 实测（2026-09-19）

### 一、文件职责

| 文件 | 装什么 |
|---|---|
| `app/app_uart.h` | 4 个函数声明（沿用原本的骨架，没加东西） |
| `app/app_uart.c` | 协议规格（7 个宏）+ 分帧状态机，全部逻辑 |
| `app/app_serial.c` | 纯 termios 配置，跟协议无关，一行没动 |

### 二、帧结构（写在 `app_uart.c` 顶部，换设备只改这一段）

```
[ 帧头 2 ][ 长度 1 ][ 设备 id 2 ][ 消息体 n ]
AA    55    len       01    02    61 62 63

长度字段的值 = 整帧长 - UART_LEN_ADJUST(3)
```

```c
#define UART_HEADER     "\xAA\x55"
#define UART_HEADER_LEN 2
#define UART_LEN_OFFSET 2      // 长度字段相对帧首的偏移
#define UART_LEN_ADJUST 3      // 整帧长 = 长度字段的值 + 3
#define UART_PAYLOAD_OFFSET 3  // payload 起点 = 帧头 + 长度字段
#define UART_ID_LEN     2      // payload 头部 2 字节是设备 id
#define UART_CONN_TYPE  1      // 上行 JSON 的 conn_type
```

**为什么 `UART_LEN_ADJUST` 是最容易配错的一个**：它定义了「长度字段到底指谁」。

| 下游协议的约定 | 该填几 |
|---|---|
| 长度字段 = payload 字节数（最常见） | `UART_PAYLOAD_OFFSET` = 3 |
| 长度字段 = 整帧字节数 | `0` |
| 长度字段 = 帧头之后的字节数 | `UART_HEADER_LEN + 长度字段宽度` |

配错的症状：**rx 缓冲一直涨** 或 **收到的 msg 少几个字节**，而且发出去的帧对端一直不认。
`postRead` 和 `preWrite` 里各有一处用到它，是互逆运算，必须同时改。

### 三、分帧到底在干什么（一句话）

**串口是字节流，没有「包」的概念。** `post_read` 的唯一职责是找出每帧的边界。
两件事必须做对，否则就是「实验室里好好的，现场偶发丢帧」：

1. **半包**：帧头正好被切在两次 `read()` 之间 → 留住末尾 1 字节等下一批
2. **粘包**：一次 `read()` 来了三帧 → 一次调用切一帧，剩下的留缓冲里

### 四、postRead 的流程

拆成「追加 → 循环(对齐帧头 → 切一帧)」，主循环里是 7 个平铺的步骤，
每一小步要么 return、要么 continue，**没有嵌套分支**：

⚠️ **先纠正一个很容易搞错的点**（我自己第一遍就理解偏了，还在代码注释里写错了）：

**`while` 循环不是用来「一次把粘包全切出来」的** —— 循环里只有两个 `continue`
（④ 和 ⑥，都是「这帧是坏的，丢掉继续找」），**切到一帧就 `return` 了**。

所以：

| | 事实 |
|---|---|
| `while` 的真正作用 | **重同步循环**：连续遇到垃圾/坏帧时，一次调用就一路找下去 |
| 一次调用的产出 | **最多一帧** |
| 那 "一次 read 到三帧" 怎么办 | 留在 `rx_buf`，**等调用方再调一次** |

**「追加」为什么在 `while` 外面**：一次 `postRead` 调用 = 读线程 `read()` 到的一批新字节，
追加只该做一次；放进循环里会把同一批 `data` 反复拷进去，`rx_len` 疯涨。
**「切多帧」靠的是外层**——读线程反复调 `postRead`：

```
读线程 while (is_running)        ← 外层：每次 read() 到数据就调一次 postRead
    └─ postRead(buffer, len)     ← 每次追加一批，最多切出一帧
         └─ 调用方再调 postRead(buffer, 0)  ← drain：没有新字节，只切残留的帧
```

**最后这一行（drain 循环）已经补上了**（2026-09-22，见 `app_device.c` 的 `read_thread_func`）——
没补之前，一次 `read()` 收到多帧时，剩下的帧要等下次 `read()` 才处理，
而 VMIN=1 会一直阻塞 → 问答式设备永久卡住。

```c
追加新数据 → 缓冲快满就丢最老的一半（丢老保新）

while (rx_len > 0):
    ① rx_sync_header() → 没有帧头：只留末尾 1 字节，return 0   ← 半包解药 A
    ② rx_len < 3      → return 0                              ← 长度字段没收齐
    ③ 算 total / payload_len / msg_len
    ④ msg_len <= 0    → rx_drop(1)、continue                  ← ⚠️ 假帧头，只丢 1 字节重同步
    ⑤ rx_len < total  → return 0                              ← 半包解药 B
    ⑥ 3+payload_len > 124 → rx_drop(total)、continue          ← 长度字段没错，整帧丢
    ⑦ 切帧 data = [conn_type][id_len][msg_len][id][msg]
       rx_drop(total)、return 消息长度
```

**两个 return 0 的区别**（都是"数据不完整"，但原因不同）：

| 位置 | 含义 | 缓冲怎么处理 |
|---|---|---|
| ① | 这一批里**根本没有帧头**（全是垃圾 / 头被切两半） | 丢掉垃圾，只留末尾 1 字节 |
| ② ⑤ | 帧头找到了，但**长度字段 / 帧体还没到齐** | 一个字节都不动，原样等下一批 |

**两个"丢"的区别**（④ 和 ⑥ 都是丢帧，但丢法必须不同）：

| 位置 | 判断依据 | 丢多少 | 为什么 |
|---|---|---|---|
| ④ | 帧短得装不下 id → 说明**这个帧头是假的** | `rx_drop(1)` | 长度字段不可信，只能丢 1 字节重新找头 |
| ⑥ | 消息超过出口上限 → 说明**长度字段是可信的** | `rx_drop(total)` | 整帧确实是这么长，全消费掉再找下一帧 |

> 这两个如果写反了：④ 用 `rx_drop(total)` 会把后面真正的帧一起吞掉；⑥ 用 `rx_drop(1)` 会在超长帧的帧体里乱找假帧头。

**为什么不用怕"长度字段谎报一个超大值"**：那只会让我们一直等一个永远凑不齐的帧，
缓冲涨到快满时被第一步的"丢老保新"兜住，之后靠重同步自愈。
所以 `total > 缓冲大小` 那条检查是死代码，已经删掉。

### 五、三条契约（`app_device.c` 依赖，改代码前先背下来）

| 返回值 | 含义 |
|---|---|
| `> 0` | 有效消息长度 |
| `0` | **数据不完整，等下一批**（保留值，绝不能拿来表示「空帧」） |
| `-1` | 错误 |

外加两条：结果**原地写回 `data`**；**绝不返回 > 124** —— `read_thread_func` 的 `buffer` 只有 128 字节。

### 六、七个关键决定，每个都对应一个具体的坑

| 决定 | 不这么做会怎样 |
|---|---|
| 长度字节按 `unsigned char` 取 | 旧 `app_bt.c` 用 `char` 接，遇 `0x80` 变负数 → 一路走到 `memcpy` 的 size 参数 → **当场段错误** |
| 出口夹长度 `3 + payload_len > 124` 就丢帧 | 返回值超过调用方 128 字节的 buffer → 栈越界写 |
| 长度非法时**只丢 1 字节**重同步 | 整块清空会把后面**真正的帧**一起吞掉 |
| 找不到帧头时**只留末尾 1 字节** | 帧头被切在两次 `read` 之间就**永久**认不出（现场偶发丢帧的经典成因） |
| `preWrite` **就地组帧，不用任何缓冲** | 线程池 5 个线程并发调 `pre_write`，用 `static` 缓冲会串数据；就地改调用方的 `chars_msg[128]`，天然没有共享状态（详见第九节） |
| 输入自洽校验 `3 + id_len + msg_len <= len` | 旧代码只查了 `len < 6`，云端多给几个字节就越界读 |
| 空帧（`msg_len <= 0`）直接丢 | 0 是「半包」的保留值；且 0 长度会让 `app_message_charsToJson` 去读未初始化栈内存 |

### 七、⚠️ 一个中途翻车的教训：两个模式的辅助函数不能共用

最初的版本做了两套分帧（固定头 / 分隔符），共用一个 `rx_keep_tail()`。结果**分隔符模式挂在一个看着很正当的理由上**：

> 「分隔符可能被切在两次 read 之间，所以留住末尾 `DELIM_LEN-1` 字节」

**错在哪**：固定头模式里帧头之前的字节**都可以是垃圾**（丢得起），但分隔符模式里「还没出现分隔符的那一整段」**全都是待收的 payload**（一个字节都丢不起）。留尾巴 = 丢数据。症状是 `\r` 和 `\n` 分两次到达时，**前半帧直接没了**。

**教训**：两套分帧看着像，但「找不到定界符时该丢什么」的语义**完全相反**。这类「共用了一个看着通用的辅助函数」是分帧代码最典型的翻车方式。

后来版本精简成只保留固定头一种，顺带把这个坑也一起消掉了（见下节）。

### 八、为什么最后砍掉了宏配置系统

第一版按 `docs/note.md` 步骤 1 的计划写了 20 多个配置宏（`UART_FRAME_MODE` / `UART_LEN_BYTES` / `UART_LEN_BIG_ENDIAN` / `UART_TAIL_LEN`…）+ 两套分帧 + 一堆 `#if`。

**问题**：整个 `app/` 目录下没有第二个文件是这种风格 —— `app_bt.c` 直接把 `fix_header[2] = {0xf1,0xdd}` 写死在文件里。为了「将来可能换设备」提前付出的复杂度，换来的是一屏都读不完的条件编译，**为了灵活性牺牲了可读性**，对求职作品集来说这是负分。

**精简后**：7 个宏写到文件顶部（就是上面那个规格表），只有一种分帧，零条件编译，从 460 行降到 255 行。

> **判断标准**：如果「换设备」这件事**没有真实发生过第二次**，那它就不是需求，是想象。真换的时候再抽 —— 那时候你才知道该抽什么。

### 九、`preWrite` 还能再简单：就地组帧

第一版的 `preWrite` 是「建一个 `frame[124]` 栈缓冲 → 拼好 → `memmove` 回 `data`」，还要 `memset` 整个缓冲、用 `for` 循环逐字节对齐 id。

**其实整块缓冲都是多余的**，因为有一个之前没注意到的对称性：

```
输入消息（应用层线协议）        输出帧（下游设备协议）
[0]   conn_type                [0..1] 帧头 AA 55
[1]   id_len                   [2]    长度字段
[2]   msg_len                  ────────────────  ← 都是 3 字节！
[3..] 设备 id      ←────────→  [3..]  设备 id      ← 位置完全一样
      msg                             msg
```

**输入里 id 的下标是 3，输出里 payload 的起点也是 3** —— 因为两边的 3 字节头刚好一样长。所以 **id 一个字节都不用搬**，`data` 自己就是输出缓冲。

于是整个函数只剩三步，顺序不能换：

```c
// ① 消息体先挪到最终位置（源和目标会重叠，必须 memmove）
memmove(data + UART_PAYLOAD_OFFSET + UART_ID_LEN, data + 3 + id_len, msg_len);
// ② id 不够宽就「左补零」到 UART_ID_LEN 字节（大端：低字节在右）
if (id_len < UART_ID_LEN)
{
    int pad = UART_ID_LEN - id_len;
    memmove(data + 3 + pad, data + 3, id_len); // 先把自己挪到右边
    memset(data + 3, 0, pad);                  // 左边腾出来的位置补 0
}
// ③ 帧头和长度字段最后盖 —— 它会覆盖 data[0..2]，
//    必须等 id_len/msg_len 都读出来、payload 都摆好之后再做
memcpy(data, UART_HEADER, UART_HEADER_LEN);
data[UART_LEN_OFFSET] = frame_len - UART_LEN_ADJUST;
```

**② 必须在 ① 之后**：`id_len < 2` 时，`data[3+id_len]` 那一格本来是**消息体的第一个字节**，先补 0 就把消息体改坏了。

**③ 必须在最后**：`data[0..2]` 装的是 `conn_type / id_len / msg_len`，盖掉了就再也读不出来（所以先存进局部变量）。

**顺带解决的问题**：不用缓冲 → 没有 `static` 就没有线程池并发串数据的风险，也没有 124 字节的栈占用。

#### 补零方向：左，不是右

⚠️ 这是踩过一次的地方：**一开始写成了右补零**（`02` → `02 00`），后来才改成**左补零**（`02` → `00 02`）。

```c
// ❌ 右补零：memset(data + 3 + id_len, 0, UART_ID_LEN - id_len)
//    02 -> 02 00    把设备 2 变成了设备 512

// ✓ 左补零（大端右对齐）
//    02 -> 00 02    就是设备 2
```

左补零还有个好处：**云端把 id 写成简写还是全写都一样**

| 云端发的 | id_len | 输出帧里的 id |
|---|---|---|
| `"id":"02"` | 1 | `00 02` |
| `"id":"0002"` | 2 | `00 02` |

而且这和**上行方向自洽**：设备 `00 02` 发的帧 → `wire_pack` 原样搬进 `data[3..5)` → `charsToHexstr` 编成 `"0002"` 发到云端。往返一圈不变形。

#### ⚠️ 超宽只能丢帧，绝不能截断

```c
// 设备 id 固定占 UART_ID_LEN 字节，云端给多了不能截断 ——
// 截断会把消息投递到错误的设备上（01020304 -> 0102），比丢帧危险得多
if (id_len > UART_ID_LEN)
{
    log_error("设备 id 最多 %d 字节，收到 %d 字节", UART_ID_LEN, id_len);
    return -1;
}
```

**截断和补齐都是「猜」**（`"7"` 补成 `07 00` 还是 `00 07`？没有依据），猜错了就是把消息投给了另一台设备，而且没人知道。**宁可丢帧 + `log_error`，让问题暴露在日志里。**

不过要注意：`app_common_hexstrToChars`（[app_common.c:30](../app/app_common.c#L30)）的 `*chars_len = hex_len / 2` 是**整数除法**，所以奇数长度的十六进制串会被静默砍掉半个字节：

| 云端发的 | hex_len | id_len | 值 |
|---|---|---|---|
| `"2"` | 1 | **0** | **丢了**（`for (i = 0; i < hex_len - 1; ...)` 一次都不执行） |
| `"102"` | 3 | 1 | `0x10`（尾巴那个 `2` 丢了） |

所以想测「1 字节 id」得写 `"id":"02"`，写 `"id":"2"` 会得到 `id_len = 0`。

**代价**：顺序是有约束的，必须靠注释守住。用大消息压重叠区（`id_len=1` 时消息体右移、`id_len=2` 时原地不动）能验证方向正确 —— 这条用例已经加进验证清单。

### 十、验证（编译通过 ≠ 逻辑对）

跑 24 个用例，**24/24 通过**：

```bash
make app_uart_test          # 一条命令：编译 → 跑 → 删产物
```

测试文件是 [`Test/app_uart_test.c`](../Test/app_uart_test.c)。帧格式（`AA 55 | len | id(2) | msg`）在测试里**独立写死了一份 `T_` 宏** —— 改了 `app_uart.c` 顶部的协议规格而忘了同步时，测试会失败，这是故意的。

> 这套用例最早是放在 `/tmp` 的临时程序，被系统清掉过三次才决定搬进仓库。**测试放 `/tmp` 等于没有测试。**

| 用例组 | 覆盖 |
|---|---|
| 半包 | 逐字节喂 8 次，前 7 次必须返回 0 |
| 粘包 | 一次喂两帧 + `postRead(buf, 0)` drain 出第二帧 |
| 重同步 | 假帧头、前导垃圾、长度 `0x80` 符号陷阱 |
| 边界 | msg 119 → 正好 124；msg 120 → 丢弃**绝不返回 125** |
| 二进制安全 | msg 含 `0x00` / 含假帧头 `AA55`，原样透传不受骗 |
| 抗污染 | 2000 字节无帧头垃圾，不越界，之后仍能正常切帧 |
| preWrite | 组帧字节逐字节比对、输入不自洽、超长、`id_len` 0~2 左补零 / 3~4 超宽丢帧 |
| 重叠搬家 | 100 字节大消息 + `id_len` 0~4：右移（id_len<2）和左移（id_len>2）两个方向都对 |
| **round-trip** | `preWrite` 输出喂回 `postRead`，id/msg 完全还原 |

> **round-trip 是性价比最高的一个用例**：`UART_LEN_ADJUST` 之类配错，单看一个方向都「挺正常」，一喂回去立刻现原形。接真设备前先把这个用例写进 `Test/`。

### 十一、这次没做的（下一步）

1. ~~**makefile**：`OBJS` 里 `$(app_bt)` → `$(app_uart)`~~ ✅ 2026-09-22 已改（L10 变量定义 / L24 OBJS / L65 测试依赖链）
2. ~~**`app_runner.c/h`**：`app_bt_init` → `app_uart_init`，`DEVICE_FILE` 改 `/dev/ttyS3`~~ ✅ 已改（`DEVICE_FILE` 用 `#ifndef` 包住了），顺带补了 `app_device_init` 的 NULL 检查和 `app_pool.h`/`app_mqtt.h` 的 include
3. ~~**`app_device.c` 的 drain 循环**~~ ✅ 已改：`if (len > 0)` 那段换成了 `while (len > 0) { ...; len = post_read(buffer, 0); }`
4. ~~**`Test/app_uart_test.c`**~~ ✅ 2026-09-22 已落地：24 个用例搬进仓库，`make app_uart_test` 一条命令跑完（**不加 `-` 前缀**，用例失败时 make 直接报错）
5. **`app/app_bt.c` 的遗留**：已从构建里移除，但文件还在，且 `app_serial.c` 改成 115200 后它那套「先用 9600 握手」的逻辑已经失效，注释和实际行为对不上

> `app/app_bt.c` 暂时保留（不删）：它是 `post_read` / `pre_write` 契约和「累积缓冲 + 半包返回 0」的参考实现，而且 `README.md`、`ARCHITECTURE.md` 里有大量按行号引用它的内容。

---

## app_uart.c 全景流程图（2026-09-21）

> 补一节「看图版」：`postRead` / `preWrite` 到底是谁在什么时候调的、内部每一步用了哪个函数。
> 代码细节见前面「app_uart.c 落地」那一节。

### 图 1 · 全链路：app_uart.c 站在哪

```
下游设备 (单片机 / 传感器)
    │
    │   AA 55 05 01 02 61 62 63          ← 字节流，没有"包"的边界
    ▼
/dev/ttyS3  (uart3-m0, 115200 8N1)       ← app_serial.c 配的 termios
    │
    │   read(device->fd, buffer, 128)
    ▼
┌── app_device.c · read_thread_func() ──────────────┐
│    len = read(fd, buffer, sizeof(buffer));        │
│    len = device->post_read(buffer, len);  ────────┼───┐
│    app_buffer_write(上行缓冲区, buffer, len);      │   │
│    app_pool_registerTask(send_task_func);         │   │
└───────────────────────────────────────────────────┘   │
                                                        │ 函数指针
┌── ★ app_uart.c · app_uart_postRead() ★ ───────────┐   │ （app_uart_init
│                                                    │◀──┘   里装配的）
│    输入  AA 55 05 01 02 61 62 63   8 字节原始数据   │
│    输出  01 02 03 01 02 61 62 63   8 字节 3 字节头  │
│          │  │  │  └──┬──┘ └──┬──┘                  │
│          │  │  │    id      msg                    │
│          │  │  └ msg_len                           │
│          │  └── id_len                             │
│          └──── conn_type                           │
└────────────────────────────────────────────────────┘
    │
    ▼
app_message.c · app_message_charsToJson()
    {"conn_type":1,"id":"0102","msg":"616263"}
    │
    ▼
app_mqtt.c → TOPIC_PUSH = gateway_to_remote
```

### 图 2 · 上行：postRead 内部，7 步 + 4 个内部函数

```
app_uart_postRead(data, len)          ← 读线程回调
    │
    ├─ ① 追加：memcpy(rx_buf + rx_len, data, len)
    │        └─ 缓冲快满 ──▶ rx_drop(rx_len / 2)      丢老保新，靠重同步自愈
    │
    └─ ② while (rx_len > 0) ─── 循环切帧（一次调用处理粘包）───────────┐
          │                                                          │
          ├─ 步骤 1  rx_sync_header() ── 对齐帧头                      │
          │            ├─ rx_find_header()   在 rx_buf 里找 AA 55     │
          │            └─ rx_drop(pos)       丢掉帧头前面的垃圾        │
          │        找不到 ──▶ rx_drop(rx_len - 1) ──▶ return 0        │
          │                  只留末尾 1 字节，等下一批  【半包 A】      │
          │                                                          │
          ├─ 步骤 2  rx_len < 3 ？──▶ return 0    长度字段还没收齐      │
          │                                                          │
          ├─ 步骤 3  total = rx_buf[2] + 3                            │
          │        payload_len = total - 3                            │
          │        msg_len     = payload_len - 2                      │
          │                                                          │
          ├─ 步骤 4  msg_len <= 0 ？                                   │
          │        └─ 是 ──▶ rx_drop(1) ──────────────────────────────┼─↺
          │                 长度字段不可信（假帧头），只丢 1 字节重找     │
          │                                                          │
          ├─ 步骤 5  rx_len < total ？──▶ return 0   【半包 B】         │
          │                                                          │
          ├─ 步骤 6  3 + payload_len > 124 ？                          │
          │        └─ 是 ──▶ rx_drop(total) ──────────────────────────┼─↺
          │                 长度字段是可信的，整帧消费掉再找下一帧        │
          │                                                          │
          └─ 步骤 7  切帧：data = [conn_type][id_len][msg_len][id][msg]
                     rx_drop(total)                 消费掉整帧
                     return 3 + payload_len         ──▶ 交给上行缓冲区
```

**四个内部辅助函数各自只干一件事**：

| 函数 | 在哪被调 | 干什么 |
|---|---|---|
| `rx_find_header()` | 步骤 1 | 扫 `rx_buf` 找 `AA 55`，返回下标 / -1 |
| `rx_sync_header()` | 步骤 1 | 找头 + 丢垃圾；找不到就只留末尾 1 字节 |
| `rx_drop(n)` | 步骤 1/4/6/7、① | 缓冲区最前面 n 字节前移（消费和丢弃都靠它） |
| `app_uart_reset()` | `app_uart_init` | 清 `rx_len`，抹掉残留半包 |

### 图 3 · 下行：preWrite 内部（无辅助函数，就地组帧）

```
app_device.c · write_task_func()          ← 线程池 5 个线程里任意一个
    │   msg_len = app_buffer_read(下行缓冲区, chars_msg, 128)
    │   msg_len = device->pre_write(chars_msg, msg_len);  ──┐
    │   usleep(...) 限速 200ms                              │
    │   write(device->fd, chars_msg, msg_len);              │
    │                                                       │
    │                                                       ▼
    │                                    ┌── ★ app_uart_preWrite() ★ ──┐
    │                                    │                               │
    │    输入  01 02 03 01 02 61 62 63   │  ① memmove 消息体右移/左移      │
    │          │  │  │  └──┬──┘ └──┬──┘  │     到最终位置（下标 5）        │
    │          │  │  │    id      msg    │                               │
    │          │  │  └ msg_len           │  ② id 不足宽 → 左补零到 2 字节  │
    │          │  └── id_len             │                               │
    │          └──── conn_type           │  ③ 最后盖帧头 + 长度字段        │
    │                                    │                               │
    │    输出  AA 55 05 01 02 61 62 63   │  就地写回 data，不用临时缓冲    │
    │                                    └───────────────┬───────────────┘
    └────────────────────────────────────────────────────┘
                                    │
                                    ▼ write(fd, ...) → /dev/ttyS3 → 下游设备
```

### 图 4 · 启动时：app_uart_init 把钩子装上（只跑一次）

```
app_runner_run()
    │
    ├─ app_mqtt_init()         连 broker
    ├─ app_pool_init(5)        起 5 个工作线程
    ├─ app_device_init(DEVICE_FILE)
    │      └─ fd = open("/dev/ttyS3", O_RDWR)     只是打开，还没配串口
    │
    ├─ app_uart_init(device)  ◀══ 【你唯一主动调的函数】
    │      ├─ app_uart_reset()                     清残留半包
    │      ├─ app_serial_init()                    cfmakeraw + 9600(临时)
    │      ├─ app_serial_setBraudRate(BR_115200)   ↓
    │      ├─ app_serial_setParity(Parity_NONE)    配成 115200 8N1
    │      ├─ app_serial_setStopBits(SB_1)         ↑
    │      ├─ app_serial_setBlock(device, 1)       VMIN=1，读线程不空转
    │      ├─ tcflush(fd, TCIOFLUSH)               清空收发队列
    │      ├─ device->post_read  = app_uart_postRead    ┐ 装配钩子
    │      └─ device->pre_write = app_uart_preWrite     ┘
    │
    └─ app_device_start()
           ├─ pthread_create(read_thread_func)    读线程起来，开始无限循环
           └─ app_mqtt_registerRecvCallback(receive_msg_callback)
```

⚠️ **关键**：`app_uart_init` **自己不读也不写串口**，它只做「配串口 + 装两个函数指针」。
装配完成之后，`postRead` / `preWrite` 就由 `app_device.c` 的读线程和线程池在后台反复回调了 ——
**业务代码里永远不需要手动调它们**。

### 七个函数一览

| 函数 | 类型 | 谁调用 | 职责 |
|---|---|---|---|
| `app_uart_init` | 对外 | `app_runner.c` 启动时一次 | 配 termios + 装配钩子 |
| `app_uart_postRead` | 对外 | `read_thread_func` 每读到一批数据 | 字节流 → 3 字节头消息（分帧） |
| `app_uart_preWrite` | 对外 | `write_task_func`（线程池并发） | 3 字节头消息 → 串口帧（组帧） |
| `app_uart_reset` | 对外 | `app_uart_init`、单元测试 | 清空残留半包 |
| `rx_sync_header` | static | `postRead` 步骤 1 | 对齐到帧头 |
| `rx_find_header` | static | `rx_sync_header` | 扫描 `AA 55` |
| `rx_drop` | static | 6 处 | 缓冲区前移 n 字节 |

**调用关系的三个要点**：

1. **外面只碰三个 `app_uart_*`**：`init` 调一次，`postRead` / `preWrite` 由 `app_device.c` 通过
   `Device` 结构体里的函数指针回调 —— 这正是「砍掉蓝牙只换一个文件」能成立的原因。
2. **`rx_find_header` 只有唯一一个调用者**（`rx_sync_header`），职责单一到极致。
3. **`preWrite` 一个辅助函数都不需要**：它不涉及跨调用状态（没有半包概念），
   纯粹是一次就地变换，所以自包含。

---

## OTA + daemon + 开机自启：从零到闭环（2026-09-25）

> 这一天踩了 7 个坑，其中「`reboot(2)` 不同步文件系统」藏得最深 ——
> 每一步日志都显示成功，数据却根本没落盘。完整记录如下。

### 一、三块拼图怎么配合

| 模块 | 文件 | 职责 |
|---|---|---|
| **OTA** | `OTA/ota_version.c` `OTA/ota_http.c` | 查版本、下载新固件、SHA1 校验 |
| **daemon** | `daemon/daemon_runner.c` `daemon_sub_process.c` | 保活：子进程崩了自动拉起，崩太多就重启整机 |
| **开机自启** | `Init/S99gateway` | 开机替换固件（OTA 的"提交"）+ 启动 daemon |

**闭环**：

```
gateway ota
   ├─ 取 fileinfo.json  → 比较版本号
   ├─ 下载新固件        → /root/gateway.update
   ├─ SHA1 校验         → 本地 == 远程
   ├─ sync()            ★ 关键：数据落盘
   └─ reboot()
          ↓
   开机 /etc/init.d/S99gateway start
      ├─ /usr/bin/gateway      → /root/gateway.old     （备份旧的）
      ├─ /root/gateway.update  → /usr/bin/gateway      （装新的）
      └─ chmod +x
          ↓
   systemd 拉起 gateway.service → 新版本在跑 ✓
```

**为什么"下载"和"替换"必须分开**：程序**无法替换正在运行的自己** ——
`cp` 到正在执行的二进制会报 `Text file busy`（`ETXTBSY`）。
所以只能下载到临时位置，重启后由启动脚本换。

### 二、完整部署步骤（可复用 checklist）

#### 阶段 0 · 统一路径（PC 侧改代码）

四个路径必须互相对齐，**错一个 OTA 就静默失败**：

| 用途 | 位置 | 值 |
|---|---|---|
| OTA 版本信息 | `OTA/ota_http.h` `OTA_URL_FILEINFO` | `http://<主机IP>:8000/fileinfo.json` |
| OTA 下载 | `OTA/ota_http.h` `OTA_URL_DOWNLOAD` | `http://<主机IP>:8000/download/gateway` |
| **下载到哪** | `OTA/ota_http.h` `OTA_LOCAL_FILE_PATH` | `/root/gateway.update` |
| **脚本从哪取** | `Init/S99gateway` `OTA_PATH` | `/root/gateway.update` ← 必须相同 |
| **从哪启动** | `daemon/daemon_sub_process.h` `EXE_NAME` | `/usr/bin/gateway` |
| **脚本装到哪** | `Init/S99gateway` `EXE_PATH` | `/usr/bin/gateway` ← 必须相同 |
| pid 文件 | `daemon/daemon_runner.h` `PID_FILE` | `/var/run/gateway.pid` |
| 日志 | `daemon/daemon_runner.h` `LOG_FILE` | `/root/gateway.log` |

⚠️ **日志别放 `/var/log`**：香橙派上它是 **zram（内存盘）**，只有 47MB。
而网关每帧打 10 行 DEBUG 日志（一帧/秒 ≈ 65MB/天），一天就能撑满，且掉电就丢。

#### 阶段 1 · 部署基础版到板子

```bash
# VM
cd /home/gxay/桌面/gateway
rsync -av app OTA daemon Thirdparty main.c makefile orangepi@<板子IP>:~/gateway/

# 板子
cd ~/gateway && make gateway
sudo cp gateway /usr/bin/gateway && sudo chmod +x /usr/bin/gateway
/usr/bin/gateway version
```

#### 阶段 2 · 搭 OTA 服务端

⚠️ **服务端必须跑在 Windows 主机上** —— 板子够不到 VMware NAT 后面的 Linux VM。

```
D:\OTAserver\
├── fileinfo.json          {"major":3,"minor":1,"patch":1,"sha1":"40位小写"}
└── download\
    └── gateway            ← 新版本二进制
```

```cmd
cd /d D:\OTAserver
python -m http.server 8000
```

**必做**：防火墙放行（8000 是全新端口，默认一定被拦）

```powershell
New-NetFirewallRule -DisplayName "OTA HTTP 8000" -Direction Inbound -Protocol TCP -LocalPort 8000 -Action Allow -Profile Any
```

**验证**（板子上）：`curl -s http://<主机IP>:8000/fileinfo.json`

#### 阶段 3 · 装 systemd 服务

```bash
sudo tee /etc/systemd/system/gateway.service >/dev/null <<'EOF'
[Unit]
Description=Gateway (MQTT <-> Serial)
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/etc/init.d/S99gateway start
ExecStop=/etc/init.d/S99gateway stop

[Install]
WantedBy=multi-user.target
EOF

sudo systemctl daemon-reload
sudo systemctl enable gateway
sudo systemctl start gateway
```

**为什么用 `Type=oneshot` 而不是 `Type=forking` + `PIDFile=`**：
`gateway daemon` 内部调了 `daemon()`（会 fork），systemd 直接追踪 pid 会跟丢。
交给 SysV 脚本 + pid 文件这套成熟机制更稳。

#### 阶段 4 · 触发并验证 OTA

```bash
sudo /usr/bin/gateway ota          # 会重启板子
# 重启后：
sudo /usr/bin/gateway version      # 版本变了 ✓
sudo ls -l /root/gateway.old       # 旧版本备份 ✓
sudo ls -l /root/gateway.update    # 不存在（被移走）✓
```

### 三、七个 bug 详解

#### ⭐ #1 `reboot(2)` 不同步文件系统（最隐蔽）

**症状**：`gateway ota` 的日志**每一步都成功** ——

```
远程版本信息: 3.1.1
当前版本不是最新版本, 需要更新
本地文件 sha1: 0d72e55e0afbf0b0ffffedd424854c15518620d5
远程文件 sha1: 0d72e55e0afbf0b0ffffedd424854c15518620d5
下载文件验证成功
→ 重启
```

重启后却：版本没变、`/root/gateway.update` 不见了、`/root/gateway.old` 也没生成。

**根因**：`reboot(2)` 是直接调内核的重启命令，内核的 `kernel_restart()` 只做
通知 / 关设备 / 重启，**不会同步文件系统**。

平时的 `sync` 是谁做的？**systemd 的关机流程**（`systemctl reboot` → sync → 重启）。
而程序直接调 `reboot(2)`，**把整条关机流程绕过去了**：

```c
ota_http_download(...);   // fclose → 数据进了 page cache，还没落盘
get_file_sha(...);        // 重新读 → 从 page cache 读，当然对得上！
reboot(RB_AUTOBOOT);      // ← 没有 sync，数据随断电消失
```

**修法**：

```c
sync();                 // Linux 上 sync() 会等 I/O 真正完成（等价于对每个文件 fsync）
reboot(RB_AUTOBOOT);
```

**教训**：
- **"日志显示成功" ≠ "数据落盘了"**。`fclose` 只保证数据交给了 OS，不保证写进磁盘。
- 凡是「写完就立刻重启/断电」的场景，都要显式 `sync()`/`fsync()`。
- 排查时注意区分**进程视角的成功**和**持久化视角的成功**。

#### #2 pid 文件里的 pid 差 1

**症状**：`/etc/init.d/S99gateway stop` 报
`start-stop-daemon: warning: failed to kill 2564: No such process`，
杀了之后进程还在。

**根因**：

```
start-stop-daemon -S -m  →  fork 出 2564，把 2564 写进 pid 文件，exec
   └─ 2564 执行 /usr/bin/gateway daemon
        └─ 程序里调用 daemon(0,1)  →  【又 fork 了一次！】
              ├─ 2564（父）exit(0)
              └─ 2565（子）继续跑 ← 真正干活的
```

**修法**：**让进程在 `daemon()` 之后自己写 pid 文件**（此时 pid 已稳定），
同时去掉 `start-stop-daemon` 的 `-m`：

```c
daemon(0, 1);
/* ⚠️ 必须在这之后写 —— daemon() 内部 fork 过，pid 已经变了 */
FILE *fp = fopen(PID_FILE, "w");
if (fp) { fprintf(fp, "%d\n", getpid()); fclose(fp); }
```

**教训**：凡是"程序自己会 fork"的，外部的 pid 记录都会失效 —— 得让它自己报。

#### #3 `stop` 报 OK 但进程还在

**症状**：`stop` 打印 `OK`，紧接着 `pgrep` 却还能看到进程 → 之后 `cp` 报 `Text file busy`。

**根因**：守护进程的巡查循环是 `while (is_running) { 检查子进程; sleep(2); }`，
SIGTERM 只能让它**下一轮**退出，`start-stop-daemon -K` 默认发完信号就返回、不等。

**修法**：`start-stop-daemon -K -q -p $PID_PATH --retry TERM/5`

#### #4 daemon 每 2 秒跑一次 OTA 检查

**症状**：OTA 服务端被高频请求（一天 4 万多次）。

**根因**：`daemon_sub_process_init("ota")` —— 而 `main.c` 里 `ota` 是**跑一次就退出**的
（`update` 才是常驻的每日循环）。子进程一退出，daemon 2 秒后就把它重新拉起来。

**修法**：改成 `"update"`。

#### #5 `LOG_FILE` 指向不存在的目录

**症状**：程序跑起来了，但**一条日志都没有**，也没有任何报错。

**根因**：`#define LOG_FILE "/home/root/gateway.log"` —— 板子上没有 `/home/root/` 这一层。

而且失败得极其隐蔽：

```c
close(STDIN_FILENO); close(STDOUT_FILENO); close(STDERR_FILENO);
open("/dev/null", O_RDWR);                            // 靠"最小可用 fd"拿到 0
open(LOG_FILE, O_CREAT | O_WRONLY | O_APPEND, 0644);  // 期望拿到 1
open(LOG_FILE, O_CREAT | O_WRONLY | O_APPEND, 0644);  // 期望拿到 2
```

这三行靠"open 返回最小可用 fd"的行为落到 0/1/2，**且全都没检查返回值**。
文件打不开 → fd 1/2 保持关闭 → 之后所有日志写进黑洞，**一句报错都没有**。

**修法**：改 `/root/gateway.log` + 三个 `open` 都检查返回值，失败就 `_exit`。

#### #6 `update-rc.d` 在 systemd 系统上不生效

**症状**：`sudo update-rc.d S99gateway defaults` 什么也没输出，
`/etc/rc*.d/` 里也没有软链。

**根因**：香橙派 3B 的 Armbian 跑的是 **systemd**，SysV 的 `rc?.d` 机制不是主力。

**修法**：用 systemd 单元包装 SysV 脚本（见阶段 3）。
另外脚本名带 `S99` 前缀本身也不符合 `update-rc.d` 的约定（前缀是它自己加的）。

#### #7 daemon 没有"已在运行"检查

**症状**：手滑敲了两次 `gateway daemon`，出现**两套完整进程树**。

**危害**（比想象中严重）：

| | |
|---|---|
| **抢串口** | 两个 `app` 都能 `open("/dev/ttyS3")`（tty 允许多次 open），两边的 `read()` 会**瓜分同一批字节**，谁都拼不出完整帧 |
| **抢 MQTT ClientID** | `CLIENTID` 是写死的，两个进程用同一个 ID 连 broker → **broker 把先连的踢下线**，互相踢 |

**修法**：pid 文件写对之后（#2），`start-stop-daemon -S -p` 的防重复判断才真正生效。
更彻底的做法是用 `flock`（内核维护，进程一死锁自动释放，不像 pid 文件会留僵尸记录）。

#### 另有一个没修的

`log_set_level(LOG_INFO)` 放在 `daemon_runner_start()` 里**不生效** ——
daemon 用 `fork()` + `execve()` 拉子进程，而 **`execve` 会完全替换进程映像**，
log 库的全局变量被重置回默认值。父进程设的级别传不到子进程。

**修法思路**：daemon 给子进程传一个标记，子进程自己设：

```c
// daemon_sub_process.c
char *argv[] = {EXE_NAME, sub_process->cmd_param, "quiet", NULL};

// main.c
if (argc >= 3 && strcmp(argv[2], "quiet") == 0)
    log_set_level(LOG_INFO);
```

这样前台 `./gateway app` 仍是 DEBUG（好调试），后台由 daemon 拉起的才是 INFO。

### 四、排查方法论（这一天最有价值的部分）

**1. 分层定位，别瞎试**

"没收到数据" → 先看 `/proc/tty/driver/serial` 的 rx 计数：
- 计数涨了 → 信号到了，是软件问题
- 计数不涨 → 信号没到，是接线/配置问题

一刀切开，比逐个换线试快得多。

**2. 设计"分水岭"测试**

OTA 失败的表现是"重启后版本没变"，可能有两处原因：
- 开机脚本没做替换
- 文件活不过重启

**手动造一个 `/root/gateway.update`，手动跑一次 `S99gateway start`** ——
不用重启就能验证脚本。结果脚本正常，问题立刻锁定到"文件存活"上。

**3. 验证"编译进去的常量"，而不是猜**

```bash
strings /usr/bin/gateway | grep -E "\.update|192\.168"
```
直接看**正在运行的二进制**里到底编译进了什么路径 —— 比翻源码快且准。

**4. 验证"分区是否持久"**

```bash
df -h /root
findmnt /root
```
`/var/log` 是 zram 就是在这一步发现的。**这个检查应该在一开始就做。**

**5. 看清报错的区别**

```
ls: cannot access '/root/gateway.old': No such file or directory   ← 文件不存在
ls: cannot access '/root/gateway.old': Permission denied           ← 没加 sudo
```
两个结论完全相反，别混。`/root` 目录只有 root 能进，查它下面的东西必须 `sudo`。

**6. 注意"看似成功"的日志**

#1 那个 bug 里，`下载文件验证成功` 是**真的**（文件确实写成功了），
只是**没落盘**。日志没错，是排查时要多想一层：
"这个成功，是哪个层面的成功？"

### 五、常用命令速查

```bash
# 服务管理
sudo systemctl start|stop|restart|status gateway
sudo systemctl disable gateway          # 取消开机自启

# 看日志（注意 sudo）
sudo tail -f /root/gateway.log

# 进程
pgrep -af gateway

# 手动触发一次 OTA 检查（会重启！）
sudo /usr/bin/gateway ota

# 版本
/usr/bin/gateway version

# 当前状态
systemctl status gateway
ls -l /root/gateway.old /root/gateway.update      # 要 sudo
uptime
```

### 六、这套东西在面试/作品集里怎么讲

**别只说"我实现了 OTA"。** 这一天的价值在这些细节上：

| 可讲的点 | 为什么加分 |
|---|---|
| **为什么下载和替换要分离** | 因为程序替换不了正在运行的自己（`ETXTBSY`）—— 这是设计约束，不是随意选择 |
| **`reboot(2)` 绕过 systemd 导致数据没落盘** | 能讲清"进程视角的成功 vs 持久化视角的成功"，说明你理解 OS 的写回机制 |
| **`daemon()` 二次 fork 让 pid 文件失效** | 经典的守护进程坑，能讲清楚说明真写过 |
| **抢串口 / 抢 MQTT ClientID** | 说明你考虑了多实例的边界情况 |
| **排查时先分层、再设计分水岭测试** | 展示方法论，比"我试了很多次终于好了"强得多 |
| **每帧 10 行日志 × 内存盘 = 一天撑满** | 有量化意识，不是拍脑袋 |

**一句话版本**：
> OTA 的难点不在"下载文件"，而在**下载完之后的每一步** ——
> 数据要落盘、进程要换成新的、服务要拉起来、失败要能回滚。
> 每一条都能单独出问题，而且日志往往显示"成功"。

---

## OTA 到底解决什么问题 + systemd 入门（2026-09-25）

> 两个被问到的问题，答案值得留档：
> 「OTA 反正也要设备上电，那和 SSH 上去手动 `gateway ota` 有什么区别？」
> 以及「systemd 是什么？」

### 一、先承认：在实验室里，OTA 就是多余的

设备在桌上、线在你手里、编译器就在板子上 —— 改一行代码 `make` 一下，
比走一遍 OTA 快十倍。**这个观察是对的。**

区别要从"设备在谁手里"开始看：

| | 开发阶段 | 生产阶段 |
|---|---|---|
| 设备在哪 | 你桌上 | 客户现场（工厂车间 / 路边电表箱 / 天花板里） |
| 你能碰到吗 | 随时 | **碰不到** |
| 有几台 | 1 台 | 几百到几百万台 |
| 出 bug 怎么办 | 改代码重编 | **只能靠 OTA** |

### 二、和 SSH 手动操作的四个本质区别

**⚠️ 前提先说清楚：OTA 也要设备上电、也要联网。** 区别不在"能不能跑"，
而在这四点：

#### 区别一：连接方向（最本质的）

```
【传统 SSH 运维】
   你的电脑 ────主动连接────▶ 设备
                              ↑
                    前提：你能"找到"设备
                    设备在内网 / NAT 后 / 没公网 IP → 连不上 ✗

【OTA】
   设备 ────主动连接────▶ 云端服务器 ◀────你的电脑
                            ↑
                  设备只要能上网就行，不需要被找到
```

**大多数物联网设备都在内网里**（工厂内网、客户家路由器后面）。你在外面
SSH 不进去，但设备**主动往外连**是通的 —— 这正是 OTA 能工作而 SSH 不能的原因。

拿本项目举例：板子连的是手机热点。如果板子放在学校、你在家 —— SSH 连不上，
但板子照样能连到公网的 MQTT / OTA 服务器。

#### 区别二：人在环 vs 无人值守

```
SSH 方式：
  你 → 决定升级 → 登录 → 敲命令 → 看结果
  ↑ 每一台设备都需要你操作一次

OTA 方式：
  设备 → 每 24 小时自己检查 → 发现新版 → 下载 → 校验 → 重启 → 验证
  ↑ 整个过程没有人参与。你只是"发布"了一次版本
```

**1000 台设备，SSH 方式就是登录 1000 次。人是瓶颈。**

而且本项目**已经在走无人值守这条路了**：daemon 拉起的 `update` 子进程
就是每 24 小时自动检查一次。手动敲 `gateway ota` 只是为了测试时立刻触发，
真实运行时根本不用敲 —— **手动敲的那次，本质上是在扮演那个自动的 update 进程。**

#### 区别三：现场设备没有编译器和源码

回想完整部署流程：

```bash
rsync 源码到板子     ← 现场没有源码
板子上 make          ← 现场没有 gcc / 工具链 / 头文件
cp 到 /usr/bin/      ← 还得先停服务，否则 Text file busy
```

**生产设备是精简系统，装不下也不该装编译环境**（几百 MB 工具链 + 源码，
还多一堆攻击面）。OTA 只需要设备能上网，下载一个 160KB 的二进制就完事。

#### 区别四：失败处理和原子性

| | SSH 手动 | OTA |
|---|---|---|
| `cp` 到一半断线 | 设备上是**半截二进制** → 变砖 | 下载到临时文件，校验通过才替换 |
| 升级后起不来 | 不知道，等你下次发现 | 定期检查能发现异常 |
| 谁保证完整性 | 靠你没手抖 | 程序里写死的 SHA1 校验 |

本项目虽然没做 A/B 分区，但"**下载 → 校验 → 重启时替换**"这个设计本身
就是为了让替换这一步尽量原子。

### 三、具体应用场景

| 场景 | 说明 |
|---|---|
| **批量修复** | 1000 台已装在 200 个变电站，第 3 天发现内存泄漏 —— 推一版，3 天全部到位 |
| **安全补丁** | OpenSSL 爆漏洞，不可能等"下次去现场维护时顺便升一下" |
| **功能迭代** | 客户要新功能 → 今晚推送，明早自动升级好 |
| **真的够不着的设备** | 井下传感器、高空塔吊/风机、野外监测站、无人值守机房 |

**算笔账**：派人去一次现场，差旅 + 停机损失少说几千块；1000 台就是几百万。
OTA 的成本几乎为零。

### 四、OTA 的边界（它不是什么都能解决）

```
设备断电          →  OTA 没用，只能等人去现场
设备没网          →  OTA 没用
固件本身是坏的    →  单分区方案会变砖（生产上要 A/B 分区）
设备根本没启动起来 →  OTA 更没用
```

所以准确表述是：

> **在设备能够联网的前提下，让"你够不着的软件更新"变成可能。**
> 它替代的是"派人去现场"和"手动 SSH 一台台操作"，不是替代"设备需要上电"。

### 五、和 SSH 手动的总结对比

| | SSH 手动 | OTA |
|---|---|---|
| 谁发起 | **你**（需要能连到设备） | **设备**（只需要能连出去） |
| 适用规模 | 几台 | 几百到几百万台 |
| 现场要求 | 有网络 + 你能连进去 | 只要能上网 |
| 人的角色 | 操作员 | 发布者 |
| 边界 | 必须能连上设备 | 必须能联网 + 固件得是对的 |

### 六、本项目的 OTA 离生产可用还差什么

| 能力 | 本项目 | 真实产品 |
|---|---|---|
| 完整性校验 | SHA1 | **非对称签名**（见下方说明） |
| 传输 | 明文 HTTP | **HTTPS** |
| 失败回滚 | 无 | **A/B 双分区**，新版本起不来就回退旧分区 |
| 断点续传 | 无 | 有（几百 MB 固件不能重来） |
| 灰度发布 | 无 | 先升 1%，观察没问题再全量 |
| 带宽优化 | 全量下载 | **差分升级**（只传差异，省 90% 流量） |
| 失败熔断 | 无 | 升级失败几次就停止重试（**详见第八节 —— 这是防止变砖的底线**） |

**两个最关键的**：

1. **SHA1 校验形同虚设** —— 二进制和它的 sha1 来自**同一个 HTTP 响应源**，
   攻击者把两个一起换掉就绕过去了。真防篡改必须用**私钥签名 + 设备端公钥验签**，
   攻击者没有私钥就伪造不了。

2. **A/B 双分区才是真 OTA 的核心** —— 本项目有个致命缺陷：**新固件是坏的
   设备就变砖**（旧版本已被覆盖）。A/B 分区的做法是：新固件写到另一个分区，
   启动时用新分区，起不来就自动回退到旧分区。这需要 bootloader 配合。

---

### 七、⚠️ 澄清：什么情况下才会"无限重启循环"

先纠正一个容易搞混的点：

| | |
|---|---|
| **错误理解** | fileinfo 的版本高于板子 → 无限重启循环 |
| **正确理解** | fileinfo 高于板子 → 触发**一次**升级；<br>只有升级**没能真正生效**时，才会循环 |

#### 正常闭环（替换成功）

```
板子 3.1.0，fileinfo 3.1.1
   → 下载 3.1.1
   → 重启
   → 替换成功 → 板子变成 3.1.1
   → 下次检查：fileinfo 3.1.1 == 板子 3.1.1 → "已是最新" → 睡 24 小时 ✓ 停止
```

**"fileinfo 比板子新"本身是设计要的触发条件，不是 bug。**

#### 故障闭环（替换失败）

```
板子 3.1.0，fileinfo 3.1.1
   → 下载 3.1.1
   → 重启
   → 替换失败（比如文件没落盘）→ 板子【还是 3.1.0】
   → 下次检查：3.1.1 > 3.1.0 → 又下载 → 又重启 → 循环 ✗
```

**循环的本质是"重试"** —— 系统发现升级没生效，于是再试一次。
问题在于它**没有次数上限**。

#### 实测证据

| 时间 | 板子版本 | 运行中的二进制带 `sync` 吗 | 结果 |
|---|---|---|---|
| 04:44 | 3.1.0 | ✗ | 下载 3.1.1 → 重启 → **替换失败** → 循环 |
| 09:47 | 3.1.1 | ✓ | 下载 3.1.2 → 重启 → **替换成功** → **循环立刻停止** |

**替换一旦生效，循环马上就没了** —— 这也正是"闭环成立"的证明。

#### 为什么这个循环特别可怕

因为它**不给你排查的机会**：

```
开机 → 几秒内开始下载 → 下载完立刻重启
   ↑                              │
   └──────────────────────────────┘

你想 SSH 进去看看 → 刚登上就断线 → 周而复始
```

设备事实上已经变砖了，而且**你连日志都来不及看**。

### 八、失败熔断：防止变砖的底线

**这不是"锦上添花"，是底线。** 能让替换失败的原因不止 `sync` 一个：

| 原因 | 场景 |
|---|---|
| 数据没落盘 | 就是我们踩的那个（`reboot(2)` 不同步文件系统） |
| 磁盘满 | 日志把分区写满了，`mv` 失败 |
| 权限被改坏 | `/usr/bin/gateway` 的属主/权限不对 |
| 新固件本身是坏的 | 下载校验都对，但程序起不来 |
| 启动脚本被误改 | `OTA_PATH` 写错 |

**任何一个都会导致无限循环。**

#### 设计思路

核心是：**把"升级有没有成功"的判断，从内存移到"重启后的现实"**。

```
① 下载校验通过后，把【目标版本】写进文件 /root/gateway.ota_target
② reboot
③ 开机后，程序读这个文件：
     当前版本 >= 目标版本  →  升级成功 → 删掉 ota_target，失败计数清零
     当前版本 <  目标版本  →  升级没生效 → 失败计数 +1
④ 失败计数 >= 3  →  停止自动检查，正常启动，等人工介入
```

**为什么必须落盘**：重启之后内存里的计数器就没了 —— 而重启正是这个流程的一部分。

#### 代码骨架

```c
#define OTA_STATE_FILE  "/root/gateway.ota_state"   /* 连续失败次数 */
#define OTA_TARGET_FILE "/root/gateway.ota_target"  /* 本次要升到哪个版本 */
#define OTA_MAX_FAIL    3

static int ota_get_fail_count(void)
{
    FILE *f = fopen(OTA_STATE_FILE, "r");
    int n = 0;
    if (f != NULL) { fscanf(f, "%d", &n); fclose(f); }
    return n;
}

static void ota_set_fail_count(int n)
{
    FILE *f = fopen(OTA_STATE_FILE, "w");
    if (f != NULL) { fprintf(f, "%d\n", n); fclose(f); }
    sync();     /* ⚠️ 写完就得 sync —— 紧接着可能就 reboot 了 */
}

/* ── 加在 ota_version_checkUpdate() 开头 ── */
if (ota_get_fail_count() >= OTA_MAX_FAIL)
{
    log_error("已连续 %d 次升级失败，停止自动升级，等待人工介入", OTA_MAX_FAIL);
    return -1;              /* 不再下载、不再重启，设备保持可用 */
}

/* ── 加在下载校验通过、准备 reboot 之前 ── */
FILE *tf = fopen(OTA_TARGET_FILE, "w");
if (tf != NULL)
{
    fprintf(tf, "%d\n", VERSION_MAJOR * 10000 + VERSION_MINOR * 100 + version_patch);
    fclose(tf);
}
ota_set_fail_count(ota_get_fail_count() + 1);   /* 先记上"这次还没成功" */
sync();
reboot(RB_AUTOBOOT);
```

**开机后的判定**（放在 `main()` 或 `app_runner_run()` 开头）：

```c
/* 读 ota_target 和当前版本比 —— 判断上次升级到底成没成 */
static void ota_check_last_result(void)
{
    FILE *tf = fopen(OTA_TARGET_FILE, "r");
    int target = 0;
    if (tf == NULL) return;                 /* 没有待验证的升级 */
    fscanf(tf, "%d", &target);
    fclose(tf);

    int self = VERSION_MAJOR * 10000 + VERSION_MINOR * 100 + VERSION_PATCH;
    if (self >= target)
    {
        log_debug("上次升级成功（%d → %d），失败计数清零", target, self);
        ota_set_fail_count(0);
    }
    else
    {
        log_error("上次升级【没有生效】（期望 %d，实际 %d）", target, self);
        /* 失败计数已经在升级前 +1 了，这里不用再加 */
    }
    unlink(OTA_TARGET_FILE);                /* 删掉，下次升级会重新写 */
}
```

#### 熔断触发后的表现（这才是你要的效果）

```
开机 → app 正常启动，串口 / MQTT 照常工作 ✓
     → update 子进程：读到 fail_count = 3
     → 拒绝检查更新 → 睡 24 小时
     → 【设备可用，只是不再尝试升级】
```

而你能 SSH 进去看全部经过：

```bash
cat /root/gateway.ota_state          # 连续失败次数
sudo tail -50 /root/gateway.log      # 每次失败的记录
```

**A/B 双分区是"自动回退"，失败熔断是"人工兜底"** —— 两个都做才完整。

### 九、systemd 入门

#### 一句话

**systemd 是 Linux 的"首号进程"（PID 1），负责开机启动一切、并管理系统上
所有长期运行的服务。**

```
内核启动完成
   ↓
启动第一个用户态进程 → systemd（PID 1）
   ↓
systemd 按依赖关系拉起所有服务：
   ├─ 网络
   ├─ ssh
   ├─ mosquitto
   └─ gateway          ← 你写的那个
```

#### 它替代了什么：SysV init

老方法就是 `Init/S99gateway` 那种：

```sh
#!/bin/sh
start() { start-stop-daemon -S --exec /usr/bin/gateway -- daemon; }
stop()  { start-stop-daemon -K -p /var/run/gateway.pid; }
case "$1" in
  start) start ;;  stop) stop ;;  restart) stop; start ;;
esac
```

| SysV 的问题 | 说明 |
|---|---|
| **串行启动** | `S01` → `S02` → `S99` 一个接一个等，开机慢 |
| **顺序靠编号** | "samba 要在 network 之后"→ 只能靠人肉分配编号 |
| **状态靠猜** | 脚本返回 0 就算"启动成功"，哪怕进程 3 秒后就崩了 |
| **重复启动** | 得自己写 pid 文件判重 —— **本次踩的那个坑就在这里** |
| **日志各写各的** | 每个服务自己往 `/var/log/` 写，格式不统一 |

systemd 全部重新设计：**声明式配置 + 依赖图 + 并行启动 + 统一日志**。

#### 核心概念：unit（单元）

systemd 管的东西都叫 **unit**，用后缀区分类型：

| 类型 | 作用 |
|---|---|
| `.service` | 一个服务（最常用） |
| `.socket` | 套接字激活（有连接才拉起服务） |
| `.timer` | 定时任务（替代 cron） |
| `.target` | 一组 unit（类似"运行级别"） |
| `.mount` | 挂载点 |

#### 逐行拆解本项目用的 unit

```ini
# /etc/systemd/system/gateway.service

[Unit]                                    ← 元信息
Description=Gateway (MQTT <-> Serial)      # 人类可读描述，systemctl status 里显示
After=network-online.target                # 等网络真正就绪【之后】再启动我
Wants=network-online.target                # 弱依赖：网络起不来也尝试启动我

[Service]                                 ← 怎么跑
Type=oneshot                               # 启动方式：跑完就退出
RemainAfterExit=yes                        # 退出后仍标记 active，否则会被当成"已停止"
ExecStart=/etc/init.d/S99gateway start     # 启动时执行
ExecStop=/etc/init.d/S99gateway stop       # systemctl stop 时执行

[Install]                                 ← enable 时怎么挂
WantedBy=multi-user.target                 # 挂到 multi-user 下 → 开机自启
```

##### `Type=` 特别重要

| Type | 含义 | 适用 |
|---|---|---|
| `simple` | 默认。**主进程一直跑不退出** | 大多数服务 |
| `forking` | 主进程 fork 后**父进程退出**，靠 PIDFile 追踪 | 老式守护进程 |
| `oneshot` | **跑完就退出**（systemd 会等它跑完） | 初始化脚本、一次性任务 |
| `notify` | 程序自己调 `sd_notify()` 说"我好了" | 现代守护进程 |

**本项目为什么用 `oneshot`**：`gateway daemon` 内部调了 `daemon()`（会 fork），
systemd 用 `forking` 追踪 pid 会跟丢。交给 SysV 脚本 + pid 文件这套成熟机制更省事。

#### 常用命令

```bash
sudo systemctl start gateway      # 启动
sudo systemctl stop gateway       # 停止
sudo systemctl restart gateway    # 重启
sudo systemctl status gateway     # 看状态
sudo systemctl enable gateway     # 开机自启（建软链）
sudo systemctl disable gateway    # 取消自启

systemctl is-active gateway       # 只问"活着吗"（写脚本时好用）
systemctl list-units --type=service --state=running    # 所有在跑的服务
systemctl list-unit-files | grep gateway               # 找 unit 文件
```

#### 日志：journalctl（systemd 送的礼物）

所有服务的 stdout/stderr 都被 systemd 收集，不用自己重定向：

```bash
journalctl -u gateway                  # 只看 gateway 的日志
journalctl -u gateway -f               # 实时跟踪（类似 tail -f）
journalctl -u gateway -n 50            # 最近 50 条
journalctl -u gateway -b               # 只看本次开机以来
journalctl -u gateway --since "10 min ago"
```

**本项目为什么还自己写 `/root/gateway.log`？** 因为 daemon 把 stderr
重定向到文件了，走的是自己的路，journald 收不到。两种做法都行：

| 做法 | 优点 | 缺点 |
|---|---|---|
| 自己重定向到文件（本项目） | 独立、简单、不依赖 systemd | 没有自动轮转 |
| 交给 journald | 自动轮转、统一查询、带时间戳 | 依赖 journald |

#### 怎么判断一台机器用哪个

```bash
ps -p 1 -o comm=        # 输出 systemd → 用 systemd；输出 init → 用 SysV
systemctl --version     # 有输出就是 systemd
```

Armbian（Debian 系）从 Debian 8 起全面转向 systemd。`/etc/init.d/` 那套
还能用，但系统是靠 `systemd-sysv-generator` 自动生成个包装 unit 来跑的 ——
生成的东西你控制不了，所以不如自己写个 unit 明确。

**本次踩的坑正是这两者的区别**：

```
update-rc.d S99gateway defaults    ← SysV 的注册方式（在 systemd 系统上不管用）
systemctl enable gateway           ← systemd 的注册方式 ✓
```

#### 一句话总结

> **systemd = 声明式地描述"你要什么服务、什么依赖、怎么启停"，
> 剩下的启动顺序、并行、重启、日志、防重复它全包了。**

本项目手写的 pid 文件、`--retry`、日志重定向，本质上都是在**手动实现
systemd 本来就该干的事** —— 这也是为什么现代做法是"**别自己 daemonize，
让 systemd 管**"。
