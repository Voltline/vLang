#ifndef VLANG_CONTAINER_H
#define VLANG_CONTAINER_H

/* 容器实现共用的元素所有权辅助函数（运行时内部使用） */
#include "vlang_runtime.h"
#include "vlang_gc.h"
#include <stdio.h>
#include <stdlib.h>

/* 所有容器与 channel 的公共头，必须是结构体的首字段 */
typedef struct {
    int64_t refs;       /* 总引用数，归零时释放 */
    int64_t heap_refs;  /* 其中由堆对象字段持有的引用数 */
    void  (*trace)(void* self, void (*mark)(void*));  /* 遍历元素中的对象指针，可为 NULL */
    void  (*destroy)(void* self);                     /* 真正释放 */
} VlangContainer;

static inline void container_init(VlangContainer* c, void (*destroy)(void*)) {
    c->refs      = 1;
    c->heap_refs = 0;
    c->trace     = NULL;
    c->destroy   = destroy;
}

/* 声明元素含对象指针：登记到 GC，在 destroy 中须调用 container_untrace */
void container_set_trace(VlangContainer* c, void (*trace)(void*, void (*)(void*)));

static inline void container_untrace(VlangContainer* c) {
    if (c->trace) vlang_gc_remove_tracer(c);
}

/* 释放元素持有的资源 */
static inline void elem_drop(int32_t kind, void* slot) {
    if (kind == VLANG_ELEM_STRING) {
        VlangStr* s = (VlangStr*)slot;
        free(s->data);
        s->data = NULL;
        s->len  = 0;
    } else if (kind == VLANG_ELEM_CONTAINER) {
        vlang_container_release(*(void**)slot);
        *(void**)slot = NULL;
    }
}

/* GC 可能在其他线程扫描容器：修改对象指针容器的结构时持有 GC 锁 */
static inline void elem_lock(int32_t kind) {
    if (kind == VLANG_ELEM_GCPTR) vlang_gc_lock();
}

static inline void elem_unlock(int32_t kind) {
    if (kind == VLANG_ELEM_GCPTR) vlang_gc_unlock();
}

/* 元素移出容器后、存入变量前，登记为临时值根 */
static inline void elem_protect(int32_t kind, void* slot) {
    if (kind == VLANG_ELEM_GCPTR) vlang_gc_temp_push(*(void**)slot);
}

/* 下标检查：越界立即终止，而不是读写任意内存 */
static inline void check_index(int64_t index, int64_t size, const char* what) {
    if (index < 0 || index >= size) {
        fprintf(stderr, "vlang runtime panic: %s index %lld out of range (length %lld)\n",
                what, (long long)index, (long long)size);
        abort();
    }
}

/* 写入对象指针后通知 GC：容器可能只被已扫描过的堆对象引用（须持有 GC 锁） */
static inline void elem_barrier(int32_t kind, const void* slot) {
    if (kind == VLANG_ELEM_GCPTR) vlang_gc_write_barrier(*(void* const*)slot);
}

/* 将一个已有元素按语义拷贝到目标槽位（不消耗 src 的所有权；须持有 GC 锁） */
static inline void elem_copy_into(int32_t kind, void* dst, const void* src, int64_t elem_size) {
    if (kind == VLANG_ELEM_STRING) {
        const VlangStr* s = (const VlangStr*)src;
        VlangStr* d = (VlangStr*)dst;
        d->len = s->len;
        if (s->data && s->len > 0) {
            d->data = vlang_string_dup(s->data, s->len);
        } else {
            d->data = vlang_string_dup("", 0);
        }
    } else if (kind == VLANG_ELEM_CONTAINER) {
        void* p = *(void* const*)src;
        *(void**)dst = p;
        vlang_container_retain(p);
    } else {
        __builtin_memcpy(dst, src, (size_t)elem_size);
        elem_barrier(kind, dst);
    }
}

/* 将目标槽位初始化为类型零值（字符串初始化为空串拷贝，其余清零） */
static inline void elem_zero_into(int32_t kind, void* dst, int64_t elem_size) {
    if (kind == VLANG_ELEM_STRING) {
        VlangStr* d = (VlangStr*)dst;
        d->len = 0;
        d->data = vlang_string_dup("", 0);
    } else {
        __builtin_memset(dst, 0, (size_t)elem_size);
    }
}

#endif /* VLANG_CONTAINER_H */
