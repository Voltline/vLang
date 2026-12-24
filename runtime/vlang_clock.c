/*
 * vlang_clock.c  –  高精度计时 API
 *
 * clock_ms()  返回自首次调用以来的毫秒数 (float)
 *             首次调用返回 0.0，后续返回相对偏移
 *             使用相对值保证 float32 有足够精度
 */

#include "vlang_rt.h"
#include <stdlib.h>
#include <string.h>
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

int64_t vlang_time(void)
{
    return (int64_t)time(NULL);
}

static char* vlang_format_time__c(int64_t when, const char* format, int32_t* out_len)
{
    char text[256];
    time_t value = (time_t)when;
    struct tm* local = localtime(&value);
    size_t len = local ? strftime(text, sizeof(text), format, local) : 0;
    *out_len = (int32_t)len;
    return strdup(text);
}

void* vlang_format_time(int64_t when, const void* format_ref)
{
    int32_t len = 0;
    char* data = vlang_format_time__c(when, vlang_string_cstr(format_ref), &len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}
