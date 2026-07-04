#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define THREAD_COUNT 20000
void *add_thread(void *argv)
{
    // 将接收的 v 参数转换为 int 指针
    int *p = argv;
    // 对指向的内存 int 数据加 1,也就是给 num 加 1
    *p = *p + 1;
    return NULL;
}
int main()
{
    pthread_t threads[THREAD_COUNT];
    int num; // 被 n 个线程进行不断累加的变量
    // 启动 20000 个线程对 num 进行累加
    for (int i = 0; i < THREAD_COUNT; i++)
    {
        pthread_create(&threads[i], NULL, add_thread, &num);
    }
    // 等待所有线程执行的结果
    for (int i = 0; i < THREAD_COUNT; i++)
    {
        pthread_join(threads[i], NULL);
    }
    // 打印累加结果 => 会比 20000 要小一些
    printf("累加结果：%d \n", num);
    return 0;
}