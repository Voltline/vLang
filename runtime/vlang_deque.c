#include "vlang_runtime.h"
#include "vlang_container.h"
#include <stdlib.h>
#include <string.h>

/*
 * vLang Deque — 基于环形缓冲区（circular buffer）实现
 * 满足双端 O(1) 摊还插入/删除，O(1) 随机访问
 *
 * 布局:
 *   [  ...  | head ... tail |  ...  ]
 *   head 指向第一个元素的位置
 *   tail 指向最后一个元素的下一个位置
 *   size 维护元素计数
 *   扩容时 capacity 翻倍并重排
 */

#define DEQUE_INIT_CAP 8

typedef struct {
    VlangContainer base;  /* 必须是首字段 */
    void*   data;
    int64_t head;       /* 环形缓冲区的头索引 */
    int64_t tail;       /* 环形缓冲区的尾索引（指向下一个可写位置） */
    int64_t size;
    int64_t capacity;
    int64_t elem_size;
    int32_t kind;
} VlangDeque;

static void deque_trace(void* p, void (*mark)(void*)) {
    VlangDeque* d = (VlangDeque*)p;
    for (int64_t i = 0; i < d->size; i++) mark(((void**)d->data)[(d->head + i) % d->capacity]);
}

/* ---------- 内部辅助 ---------- */

static inline void* deque_slot(VlangDeque* d, int64_t logical_idx) {
    int64_t phys = (d->head + logical_idx) % d->capacity;
    return (char*)d->data + phys * d->elem_size;
}

static void deque_grow(VlangDeque* d) {
    int64_t new_cap = d->capacity * 2;
    void* new_data = calloc((size_t)new_cap, (size_t)d->elem_size);

    /* 将旧环形缓冲区线性化拷贝到新缓冲区 */
    for (int64_t i = 0; i < d->size; i++) {
        int64_t phys = (d->head + i) % d->capacity;
        memcpy((char*)new_data + i * d->elem_size,
               (char*)d->data + phys * d->elem_size,
               (size_t)d->elem_size);
    }

    free(d->data);
    d->data     = new_data;
    d->head     = 0;
    d->tail     = d->size;
    d->capacity = new_cap;
}

/* ---------- create / destroy ---------- */

static void deque_free(void* deq) {
    VlangDeque* d = (VlangDeque*)deq;
    container_untrace(&d->base);
    if (d->kind == VLANG_ELEM_STRING || d->kind == VLANG_ELEM_CONTAINER) {
        for (int64_t i = 0; i < d->size; i++) {
            elem_drop(d->kind, (char*)d->data + ((d->head + i) % d->capacity) * d->elem_size);
        }
    }
    free(d->data);
    free(d);
}

void* vlang_deque_create(int64_t elem_size) {
    VlangDeque* d = (VlangDeque*)malloc(sizeof(VlangDeque));
    container_init(&d->base, deque_free);
    d->kind      = VLANG_ELEM_PLAIN;
    d->elem_size = elem_size;
    d->size      = 0;
    d->head      = 0;
    d->tail      = 0;
    d->capacity  = DEQUE_INIT_CAP;
    d->data      = calloc((size_t)DEQUE_INIT_CAP, (size_t)elem_size);
    return d;
}

void vlang_deque_destroy(void* deq) {
    vlang_container_release(deq);
}

void vlang_deque_set_kind(void* deq, int32_t kind) {
    VlangDeque* d = (VlangDeque*)deq;
    d->kind = kind;
    if (kind == VLANG_ELEM_GCPTR) container_set_trace(&d->base, deque_trace);
}

/* ---------- push_front / push_back ---------- */

void vlang_deque_push_front(void* deq, const void* elem) {
    VlangDeque* d = (VlangDeque*)deq;
    elem_lock(d->kind);
    if (d->size >= d->capacity) deque_grow(d);
    d->head = (d->head - 1 + d->capacity) % d->capacity;
    memcpy((char*)d->data + d->head * d->elem_size, elem, (size_t)d->elem_size);
    d->size++;
    elem_barrier(d->kind, elem);
    elem_unlock(d->kind);
}

void vlang_deque_push_back(void* deq, const void* elem) {
    VlangDeque* d = (VlangDeque*)deq;
    elem_lock(d->kind);
    if (d->size >= d->capacity) deque_grow(d);
    memcpy((char*)d->data + d->tail * d->elem_size, elem, (size_t)d->elem_size);
    d->tail = (d->tail + 1) % d->capacity;
    d->size++;
    elem_barrier(d->kind, elem);
    elem_unlock(d->kind);
}

/* ---------- pop_front / pop_back ---------- */

void vlang_deque_pop_front(void* deq, void* out_elem) {
    VlangDeque* d = (VlangDeque*)deq;
    if (d->size <= 0) { /* 空容器：返回零值 */
        memset(out_elem, 0, (size_t)d->elem_size);
        return;
    }
    elem_lock(d->kind);
    memcpy(out_elem, (char*)d->data + d->head * d->elem_size, (size_t)d->elem_size);
    d->head = (d->head + 1) % d->capacity;
    d->size--;
    elem_protect(d->kind, out_elem);
    elem_unlock(d->kind);
}

void vlang_deque_pop_back(void* deq, void* out_elem) {
    VlangDeque* d = (VlangDeque*)deq;
    if (d->size <= 0) { /* 空容器：返回零值 */
        memset(out_elem, 0, (size_t)d->elem_size);
        return;
    }
    elem_lock(d->kind);
    d->tail = (d->tail - 1 + d->capacity) % d->capacity;
    memcpy(out_elem, (char*)d->data + d->tail * d->elem_size, (size_t)d->elem_size);
    d->size--;
    elem_protect(d->kind, out_elem);
    elem_unlock(d->kind);
}

/* ---------- get / set (随机访问 O(1)) ---------- */

void* vlang_deque_get(void* deq, int64_t index) {
    VlangDeque* d = (VlangDeque*)deq;
    check_index(index, d->size, "deque");
    return deque_slot(d, index);
}

void vlang_deque_set(void* deq, int64_t index, const void* elem) {
    VlangDeque* d = (VlangDeque*)deq;
    check_index(index, d->size, "deque");
    elem_lock(d->kind);
    elem_drop(d->kind, deque_slot(d, index));
    memcpy(deque_slot(d, index), elem, (size_t)d->elem_size);
    elem_barrier(d->kind, elem);
    elem_unlock(d->kind);
}

/* ---------- front / back ---------- */

void* vlang_deque_front(void* deq) {
    VlangDeque* d = (VlangDeque*)deq;
    check_index(0, d->size, "deque");
    return (char*)d->data + d->head * d->elem_size;
}

void* vlang_deque_back(void* deq) {
    VlangDeque* d = (VlangDeque*)deq;
    check_index(0, d->size, "deque");
    int64_t last = (d->tail - 1 + d->capacity) % d->capacity;
    return (char*)d->data + last * d->elem_size;
}

/* ---------- length & capacity ---------- */

int64_t vlang_deque_len(void* deq) {
    VlangDeque* d = (VlangDeque*)deq;
    return d->size;
}

int64_t vlang_deque_cap(void* deq) {
    VlangDeque* d = (VlangDeque*)deq;
    return d->capacity;
}

int32_t vlang_deque_empty(void* deq) {
    VlangDeque* d = (VlangDeque*)deq;
    return d->size == 0 ? 1 : 0;
}

static void deque_reserve_locked(VlangDeque* d, int64_t new_cap) {
    if (new_cap <= d->capacity) return;
    void* new_data = calloc((size_t)new_cap, (size_t)d->elem_size);
    for (int64_t i = 0; i < d->size; i++) {
        int64_t phys = (d->head + i) % d->capacity;
        memcpy((char*)new_data + i * d->elem_size,
               (char*)d->data + phys * d->elem_size,
               (size_t)d->elem_size);
    }
    free(d->data);
    d->data     = new_data;
    d->head     = 0;
    d->tail     = d->size % new_cap;
    d->capacity = new_cap;
}

void vlang_deque_reserve(void* deq, int64_t new_cap) {
    VlangDeque* d = (VlangDeque*)deq;
    if (new_cap <= d->capacity) return;
    elem_lock(d->kind);
    deque_reserve_locked(d, new_cap);
    elem_unlock(d->kind);
}

void vlang_deque_resize(void* deq, int64_t new_size, const void* fill_val) {
    VlangDeque* d = (VlangDeque*)deq;
    if (new_size < 0) {
        fprintf(stderr, "vlang runtime panic: deque resize negative size %lld\n", (long long)new_size);
        abort();
    }
    elem_lock(d->kind);
    if (new_size < d->size) {
        if (d->kind == VLANG_ELEM_STRING || d->kind == VLANG_ELEM_CONTAINER) {
            for (int64_t i = new_size; i < d->size; i++) {
                elem_drop(d->kind, deque_slot(d, i));
            }
        }
        d->size = new_size;
        d->tail = (d->head + d->size) % d->capacity;
    } else if (new_size > d->size) {
        if (new_size > d->capacity) deque_reserve_locked(d, new_size);
        for (int64_t i = d->size; i < new_size; i++) {
            void* slot = (char*)d->data + ((d->head + i) % d->capacity) * d->elem_size;
            if (fill_val) {
                elem_copy_into(d->kind, slot, fill_val, d->elem_size);
            } else {
                elem_zero_into(d->kind, slot, d->elem_size);
            }
        }
        d->size = new_size;
        d->tail = (d->head + d->size) % d->capacity;
    }
    elem_unlock(d->kind);
}

void vlang_deque_clear(void* deq) {
    VlangDeque* d = (VlangDeque*)deq;
    elem_lock(d->kind);
    if (d->kind == VLANG_ELEM_STRING || d->kind == VLANG_ELEM_CONTAINER) {
        for (int64_t i = 0; i < d->size; i++) {
            elem_drop(d->kind, deque_slot(d, i));
        }
    }
    d->head = 0;
    d->tail = 0;
    d->size = 0;
    elem_unlock(d->kind);
}

void* vlang_deque_create_n(int64_t elem_size, int64_t count, int32_t elem_kind) {
    if (count < 0) {
        fprintf(stderr, "vlang runtime panic: deque negative initial size %lld\n", (long long)count);
        abort();
    }
    VlangDeque* d = (VlangDeque*)malloc(sizeof(VlangDeque));
    container_init(&d->base, deque_free);
    d->kind      = VLANG_ELEM_PLAIN;
    d->elem_size = elem_size;
    int64_t cap  = count > DEQUE_INIT_CAP ? count : DEQUE_INIT_CAP;
    d->capacity  = cap;
    d->head      = 0;
    d->tail      = 0;
    d->size      = 0;
    d->data      = calloc((size_t)cap, (size_t)elem_size);
    if (elem_kind != VLANG_ELEM_PLAIN) vlang_deque_set_kind(d, elem_kind);
    if (count > 0) {
        elem_lock(d->kind);
        if (d->kind == VLANG_ELEM_STRING) {
            for (int64_t i = 0; i < count; i++) {
                elem_zero_into(d->kind, (char*)d->data + i * elem_size, elem_size);
            }
        }
        d->size = count;
        d->tail = count % cap;
        elem_unlock(d->kind);
    }
    return d;
}

void* vlang_deque_create_fill(int64_t elem_size, int64_t count, const void* val, int32_t elem_kind) {
    VlangDeque* d = (VlangDeque*)vlang_deque_create_n(elem_size, 0, elem_kind);
    if (count > 0) {
        vlang_deque_resize(d, count, val);
    }
    return d;
}
