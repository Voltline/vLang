/*
 * vlang_stdlib.c  –  系统调用相关的内置函数
 *
 * sleep_ms(int ms)     – 毫秒级休眠
 * exit(int code)       – 进程退出
 * rand() -> int        – 伪随机整数 [0, RAND_MAX]
 * srand(int seed)      – 设置随机种子
 */

#include "vlang_runtime.h"
#include <stdlib.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

void vlang_sleep_ms(int ms)
{
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts;
    ts.tv_sec  = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    VLANG_BLOCK_BEGIN();
    nanosleep(&ts, NULL);
    VLANG_BLOCK_END();
#endif
}

void vlang_exit(int code)
{
    exit(code);
}

int vlang_rand(void)
{
    return rand();
}

void vlang_srand(int seed)
{
    srand((unsigned int)seed);
}
