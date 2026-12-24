#include "vlang_runtime.h"
#include "vlang_container.h"
#include <stdlib.h>
#include <string.h>

/*
 * vLang Queue — 基于环形缓冲区实现的 FIFO 队列
 * push (入队尾) O(1), pop (出队首) O(1), front (查看队首) O(1)
 */

#define QUEUE_INIT_CAP 8

typedef struct {
    VlangContainer base;  /* 必须是首字段 */
    void*   data;
    int64_t head;       /* 队首索引 */
    int64_t tail;       /* 队尾下一个可写位置 */
    int64_t size;
    int64_t capacity;
    int64_t elem_size;
    int32_t kind;
} VlangQueue;

static void queue_trace(void* p, void (*mark)(void*)) {
    VlangQueue* q = (VlangQueue*)p;
    for (int64_t i = 0; i < q->size; i++) mark(((void**)q->data)[(q->head + i) % q->capacity]);
}

/* ---------- 内部辅助 ---------- */

static void queue_grow(VlangQueue* q) {
    int64_t new_cap = q->capacity * 2;
    void* new_data = calloc((size_t)new_cap, (size_t)q->elem_size);

    for (int64_t i = 0; i < q->size; i++) {
        int64_t phys = (q->head + i) % q->capacity;
        memcpy((char*)new_data + i * q->elem_size,
               (char*)q->data + phys * q->elem_size,
               (size_t)q->elem_size);
    }

    free(q->data);
    q->data     = new_data;
    q->head     = 0;
    q->tail     = q->size;
    q->capacity = new_cap;
}

/* ---------- create / destroy ---------- */

static void queue_free(void* que) {
    VlangQueue* q = (VlangQueue*)que;
    container_untrace(&q->base);
    if (q->kind == VLANG_ELEM_STRING || q->kind == VLANG_ELEM_CONTAINER) {
        for (int64_t i = 0; i < q->size; i++) {
            elem_drop(q->kind, (char*)q->data + ((q->head + i) % q->capacity) * q->elem_size);
        }
    }
    free(q->data);
    free(q);
}

void* vlang_queue_create(int64_t elem_size) {
    VlangQueue* q = (VlangQueue*)malloc(sizeof(VlangQueue));
    container_init(&q->base, queue_free);
    q->kind      = VLANG_ELEM_PLAIN;
    q->elem_size = elem_size;
    q->size      = 0;
    q->head      = 0;
    q->tail      = 0;
    q->capacity  = QUEUE_INIT_CAP;
    q->data      = calloc((size_t)QUEUE_INIT_CAP, (size_t)elem_size);
    return q;
}

void vlang_queue_destroy(void* que) {
    vlang_container_release(que);
}

void vlang_queue_set_kind(void* que, int32_t kind) {
    VlangQueue* q = (VlangQueue*)que;
    q->kind = kind;
    if (kind == VLANG_ELEM_GCPTR) container_set_trace(&q->base, queue_trace);
}

/* ---------- push (入队尾) ---------- */

void vlang_queue_push(void* que, const void* elem) {
    VlangQueue* q = (VlangQueue*)que;
    elem_lock(q->kind);
    if (q->size >= q->capacity) queue_grow(q);
    memcpy((char*)q->data + q->tail * q->elem_size, elem, (size_t)q->elem_size);
    q->tail = (q->tail + 1) % q->capacity;
    q->size++;
    elem_barrier(q->kind, elem);
    elem_unlock(q->kind);
}

/* ---------- pop (出队首) ---------- */

void vlang_queue_pop(void* que, void* out_elem) {
    VlangQueue* q = (VlangQueue*)que;
    if (q->size <= 0) { /* 空容器：返回零值 */
        memset(out_elem, 0, (size_t)q->elem_size);
        return;
    }
    elem_lock(q->kind);
    memcpy(out_elem, (char*)q->data + q->head * q->elem_size, (size_t)q->elem_size);
    q->head = (q->head + 1) % q->capacity;
    q->size--;
    elem_protect(q->kind, out_elem);
    elem_unlock(q->kind);
}

/* ---------- front (查看队首，不弹出) ---------- */

void* vlang_queue_front(void* que) {
    VlangQueue* q = (VlangQueue*)que;
    check_index(0, q->size, "queue");
    return (char*)q->data + q->head * q->elem_size;
}

/* ---------- back (查看队尾，不弹出) ---------- */

void* vlang_queue_back(void* que) {
    VlangQueue* q = (VlangQueue*)que;
    check_index(0, q->size, "queue");
    int64_t last = (q->tail - 1 + q->capacity) % q->capacity;
    return (char*)q->data + last * q->elem_size;
}

/* ---------- length & capacity ---------- */

int64_t vlang_queue_len(void* que) {
    VlangQueue* q = (VlangQueue*)que;
    return q->size;
}

int64_t vlang_queue_cap(void* que) {
    VlangQueue* q = (VlangQueue*)que;
    return q->capacity;
}

int32_t vlang_queue_empty(void* que) {
    VlangQueue* q = (VlangQueue*)que;
    return q->size == 0 ? 1 : 0;
}

void vlang_queue_reserve(void* que, int64_t new_cap) {
    VlangQueue* q = (VlangQueue*)que;
    if (new_cap <= q->capacity) return;
    elem_lock(q->kind);
    void* new_data = calloc((size_t)new_cap, (size_t)q->elem_size);
    for (int64_t i = 0; i < q->size; i++) {
        int64_t phys = (q->head + i) % q->capacity;
        memcpy((char*)new_data + i * q->elem_size,
               (char*)q->data + phys * q->elem_size,
               (size_t)q->elem_size);
    }
    free(q->data);
    q->data     = new_data;
    q->head     = 0;
    q->tail     = q->size % new_cap;
    q->capacity = new_cap;
    elem_unlock(q->kind);
}

void vlang_queue_clear(void* que) {
    VlangQueue* q = (VlangQueue*)que;
    elem_lock(q->kind);
    if (q->kind == VLANG_ELEM_STRING || q->kind == VLANG_ELEM_CONTAINER) {
        for (int64_t i = 0; i < q->size; i++) {
            elem_drop(q->kind, (char*)q->data + ((q->head + i) % q->capacity) * q->elem_size);
        }
    }
    q->head = 0;
    q->tail = 0;
    q->size = 0;
    elem_unlock(q->kind);
}
