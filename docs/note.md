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
