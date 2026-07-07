#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>

/**
标准输出重定向
*/
int main(int argc, char const *argv[])
{
    /**
     * 方式1：close-then-open（利用 open 返回最小空闲 fd）
     * 先关 1、2，再 open 时内核自动分配 fd=1 和 fd=2
     * 隐患：若前一个 open 失败，后一个 open 会错误占用前者的 fd
     */
    // 关闭标准输出和标准错误输出
    close(STDERR_FILENO);
    close(STDOUT_FILENO);
    // 将标准输出重定向到特定正常日志文件
    open("std.log", O_CREAT | O_RDWR | O_APPEND, 0644);
    // 将标准错误输出重定向到特定错误日志文件
    open("err.log", O_CREAT | O_RDWR | O_APPEND, 0644);

    /**
     * 方式2：dup2（推荐，更安全）
     * 不依赖 fd 编号的巧合，显式指定"把旧 fd 复制到目标 fd"
     *
     * int fd_out = open("std.log", O_CREAT | O_RDWR | O_APPEND, 0644);
     * int fd_err = open("err.log", O_CREAT | O_RDWR | O_APPEND, 0644);
     * dup2(fd_out, STDOUT_FILENO);   // fd=1 → std.log
     * dup2(fd_err, STDERR_FILENO);   // fd=2 → err.log
     * close(fd_out);                  // 关闭多余副本
     * close(fd_err);
     */
    // 利用标准输入 stdin 读取终端输入
    char input_name[10];
    fgets(input_name, 10, stdin);
    printf("stdin 输入内容: %s", input_name);
    // 利用标准输出 stdout 向终端输出
    fputs("stdout 输出内容\n", stdout);
    // 利用标准错误输出 stderr 向终端输出
    fputs("stderr 输出内容 \n", stderr);
    // 利用 STDIN_FILENO 读取终端输入
    char input_name2[10];
    ssize_t size = read(STDIN_FILENO, input_name2, 10);
    printf("STDIN_FILENO 输入内容: %s", input_name2);
    // 利用 STDOUT_FILENO 向终端输出
    char *str = "STDOUT_FILENO 输出内容\n";
    write(STDOUT_FILENO, str, strlen(str));
    // 利用 STDERR_FILENO 向终端输出
    char *str2 = "STDERR_FILENO 输出内容\n";
    write(STDERR_FILENO, str2, strlen(str2));
    return 0;
}