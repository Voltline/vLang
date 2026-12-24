// Phase 4 Step 3: freestanding + 自定义分配器 (libvlangrt-core.a) 端到端测试
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../runtime/vlang_abi.h"

extern int64_t vlang_kernel_sum(const int32_t* ptr, size_t count);
extern int32_t vlang_is_freestanding(void);
extern int32_t vlang_no_alloc_flag(void);

// 简单固定缓冲区的 bump 分配器（零 libc malloc 依赖）
static uint8_t arena[4096];
static size_t arena_pos = 0;
static int alloc_calls = 0;
static int free_calls = 0;

static void* bump_alloc(uint64_t size, uint64_t align, void* ctx) {
    (void)ctx;
    if (align < 8) align = 8;
    size_t p = (arena_pos + (size_t)align - 1) & ~((size_t)align - 1);
    if (p + (size_t)size > sizeof(arena)) return NULL;
    arena_pos = p + (size_t)size;
    alloc_calls++;
    return arena + p;
}

static void bump_free(void* ptr, uint64_t size, void* ctx) {
    (void)ptr; (void)size; (void)ctx;
    free_calls++;
}

int main(void) {
    // 1. 验证 freestanding + no-alloc 模块
    int32_t data[5] = {10, 20, 30, 40, 50};
    int64_t s = vlang_kernel_sum(data, 5);
    if (s != 150 || vlang_is_freestanding() != 1 || vlang_no_alloc_flag() != 1) {
        fprintf(stderr, "kernel_mod check failed: sum=%lld fs=%d na=%d\n",
                (long long)s, vlang_is_freestanding(), vlang_no_alloc_flag());
        return 1;
    }

    // 2. 注入自定义 bump 分配器并验证 libvlangrt-core.a 仅用自定义分配器工作
    VlangAllocator a = { bump_alloc, bump_free, NULL };
    vlang_set_allocator(&a);

    void* str = vlang_string_from_cstr("hello freestanding");
    if (!str || strcmp(vlang_string_cstr(str), "hello freestanding") != 0) {
        fprintf(stderr, "custom allocator string failed\n");
        return 2;
    }
    vlang_release(str);

    if (alloc_calls <= 0 || free_calls <= 0 || vlang_live_objects() != 0) {
        fprintf(stderr, "allocator stats mismatch: alloc=%d free=%d live=%lld\n",
                alloc_calls, free_calls, (long long)vlang_live_objects());
        return 3;
    }

    printf("freestanding ok: sum=%lld allocs=%d frees=%d live=%lld\n",
           (long long)s, alloc_calls, free_calls, (long long)vlang_live_objects());
    return 0;
}
