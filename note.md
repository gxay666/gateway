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
