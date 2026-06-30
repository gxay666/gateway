#include "app_common.h"
#include "log/log.h"
// 需要将 app 添加到 vscode 的 include 路径中
int main(int argc, char const *argv[])
{
    long time = app_common_getCurrentTime();
    log_debug("time=%ld", time);
    return 0;
}