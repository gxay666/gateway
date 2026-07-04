#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

void *thread_func1(void *arg)
{
    printf("线程一%d开始执行\n", gettid());
    return NULL;
}
void *thread_func2(void *arg)
{
    printf("线程二%d开始执行\n", gettid());
    return NULL;
}
int main(int argc, char *argv[])
{
    printf("线程%d开始执行\n", gettid());

    pthread_t pt1, pt2; // 定义两个线程标识变量
    pthread_create(&pt1, NULL, thread_func1, NULL);
    pthread_create(&pt2, NULL, thread_func2, NULL);
    // 等子线程结束
    pthread_join(pt1, NULL);
    pthread_join(pt2, NULL);

    printf("线程%d结束执行,pt1=%ld,pt2=%ld\n", gettid(), pt1, pt2);
}