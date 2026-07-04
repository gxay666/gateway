#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
// 长时间执行的线程
void *task(void *arg)
{
    printf("task 线程开始执行\n");
    // 模拟工作
    printf("task 线程工作中...\n");
    sleep(3);
    printf("task 线程 sleep 之后执行结束\n");
    return NULL;
}
int main()
{
    printf("主线程开始\n");
    pthread_t pt;
    // 创建线程
    pthread_create(&pt, NULL, task, NULL);

    sleep(1);
    // 取消线程
    pthread_cancel(pt);
    void *res;
    // 等待线程取消结束
    pthread_join(pt, &res);
    if (res == PTHREAD_CANCELED)
    { // 线程被取消
        printf("线程被取消\n");
    }
    else
    {
        printf("线程正常结束\n");
    }
    printf("主线程结束\n");
    return 0;
}