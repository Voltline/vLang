// format_mod.vl 以 --freestanding 编译，只链接 libvlangrt-core.a 和这里的分配器
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../runtime/vlang_abi.h"

extern uint64_t vl_format(uint8_t* buf, uint64_t cap, int64_t n);

static uint8_t arena[1 << 16];
static size_t arena_pos;

static void* bump_alloc(uint64_t size, uint64_t align, void* ctx)
{
    (void)ctx;
    size_t p = (arena_pos + (size_t)align - 1) & ~((size_t)align - 1);
    if (p + (size_t)size > sizeof(arena)) return NULL;
    arena_pos = p + (size_t)size;
    return arena + p;
}

static void bump_free(void* ptr, uint64_t size, void* ctx) { (void)ptr; (void)size; (void)ctx; }

int main(void)
{
    VlangAllocator a = { bump_alloc, bump_free, NULL };
    vlang_set_allocator(&a);
    char buf[128];
    uint64_t n = vl_format((uint8_t*)buf, sizeof(buf) - 1, 255);
    buf[n] = 0;
    printf("%s\n", buf);
    printf("live %lld\n", (long long)vlang_live_objects());
    return 0;
}
