/*
 * vlang_clock.c  –  高精度计时 API
 *
 * clock_ms()  返回自首次调用以来的毫秒数 (float)
 *             首次调用返回 0.0，后续返回相对偏移
 *             使用相对值保证 float32 有足够精度
 */

#include <time.h>

static struct timespec vlang_clock_base;
static int vlang_clock_initialized = 0;

float vlang_clock_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    if (!vlang_clock_initialized) {
        vlang_clock_base = ts;
        vlang_clock_initialized = 1;
    }
    double sec  = (double)(ts.tv_sec  - vlang_clock_base.tv_sec);
    double nsec = (double)(ts.tv_nsec - vlang_clock_base.tv_nsec);
    return (float)(sec * 1000.0 + nsec / 1000000.0);
}
