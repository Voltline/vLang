/*
 * vLang core runtime: deque and queue, on one ring buffer (opaque layouts).
 *
 * Inserted elements are moved in, removed ones moved out; fill values are copied. Popping an
 * empty container gives the zero value.
 */
#include "vlang_rt.h"

typedef struct Ring {
    const VlangType* elem;
    char*            data;
    uint64_t         head, len, cap;
} Ring;

static char* ring_slot(Ring* r, uint64_t i) { return r->data + ((r->head + i) % r->cap) * r->elem->size; }

static void ring_drop(void* payload) {
    Ring* r = (Ring*)payload;
    if (r->elem->drop) {
        for (uint64_t i = 0; i < r->len; i++) r->elem->drop(ring_slot(r, i));
    }
    vlang__mem_free(r->data, r->cap * r->elem->size);
    r->data = 0;
}

static void ring_trace(void* payload, VlangVisitFn visit, void* ctx) {
    Ring* r = (Ring*)payload;
    for (uint64_t i = 0; i < r->len; i++) r->elem->trace(ring_slot(r, i), visit, ctx);
}

CONTAINER_TYPES(deque_type, VLANG_KIND_DEQUE, sizeof(Ring), ring_drop, ring_trace, "deque")
CONTAINER_TYPES(queue_type, VLANG_KIND_QUEUE, sizeof(Ring), ring_drop, ring_trace, "queue")

static void ring_reserve(Ring* r, uint64_t cap) {
    if (cap <= r->cap) return;
    const uint64_t size = r->elem->size;
    char* data = (char*)vlang__mem_alloc(cap * size);
    for (uint64_t i = 0; i < r->len; i++) __builtin_memcpy(data + i * size, ring_slot(r, i), (size_t)size);
    vlang__mem_free(r->data, r->cap * size);
    r->data = data;
    r->head = 0;
    r->cap = cap;
}

static void ring_grow(Ring* r) {
    if (r->len == r->cap) ring_reserve(r, r->cap ? r->cap * 2 : 8);
}

static Ring* ring_new(const VlangType* type, const VlangType* elem) {
    Ring* r = (Ring*)vlang_alloc(type, 0);
    r->elem = elem;
    ring_reserve(r, 8);
    return r;
}

static void ring_push_back(Ring* r, const void* elem) {
    ring_grow(r);
    __builtin_memcpy(ring_slot(r, r->len), elem, (size_t)r->elem->size);
    r->len++;
}

static void ring_push_front(Ring* r, const void* elem) {
    ring_grow(r);
    r->head = (r->head + r->cap - 1) % r->cap;
    __builtin_memcpy(ring_slot(r, 0), elem, (size_t)r->elem->size);
    r->len++;
}

static void ring_pop_front(Ring* r, void* out) {
    const uint64_t size = r->elem->size;
    if (r->len == 0) { __builtin_memset(out, 0, (size_t)size); return; }
    char* s = ring_slot(r, 0);
    __builtin_memcpy(out, s, (size_t)size);
    __builtin_memset(s, 0, (size_t)size);
    r->head = (r->head + 1) % r->cap;
    r->len--;
}

static void ring_pop_back(Ring* r, void* out) {
    const uint64_t size = r->elem->size;
    if (r->len == 0) { __builtin_memset(out, 0, (size_t)size); return; }
    char* s = ring_slot(r, r->len - 1);
    __builtin_memcpy(out, s, (size_t)size);
    __builtin_memset(s, 0, (size_t)size);
    r->len--;
}

static void ring_clear(Ring* r) {
    uint64_t n = r->len;
    r->len = 0;
    for (uint64_t i = 0; i < n; i++) elem_drop(r->elem, ring_slot(r, i));
    r->head = 0;
}

static void* ring_get(Ring* r, int64_t index, const char* what) {
    check_index(index, (int64_t)r->len, what);
    return ring_slot(r, (uint64_t)index);
}

/* ===== Deque ===== */

void* vlang_deque_create(const VlangType* elem) { return ring_new(deque_type_for(elem), elem); }

void* vlang_deque_create_n(const VlangType* elem, int64_t count) {
    Ring* r = (Ring*)vlang_deque_create(elem);
    if (count > 0) {
        ring_reserve(r, (uint64_t)count);
        r->len = (uint64_t)count;
    }
    return r;
}

void* vlang_deque_create_fill(const VlangType* elem, int64_t count, const void* value) {
    Ring* r = (Ring*)vlang_deque_create(elem);
    if (count > 0) {
        ring_reserve(r, (uint64_t)count);
        for (int64_t i = 0; i < count; i++) elem_copy(elem, ring_slot(r, (uint64_t)i), value);
        r->len = (uint64_t)count;
    }
    return r;
}

void vlang_deque_push_front(void* deq, const void* elem) { ring_push_front((Ring*)deq, elem); }
void vlang_deque_push_back(void* deq, const void* elem)  { ring_push_back((Ring*)deq, elem); }
void vlang_deque_pop_front(void* deq, void* out)         { ring_pop_front((Ring*)deq, out); }
void vlang_deque_pop_back(void* deq, void* out)          { ring_pop_back((Ring*)deq, out); }
void* vlang_deque_get(void* deq, int64_t index)          { return ring_get((Ring*)deq, index, "deque"); }
void* vlang_deque_front(void* deq)                       { return ring_get((Ring*)deq, 0, "deque"); }
void* vlang_deque_back(void* deq) { return ring_get((Ring*)deq, (int64_t)((Ring*)deq)->len - 1, "deque"); }
int64_t vlang_deque_len(void* deq)   { return (int64_t)((Ring*)deq)->len; }
int64_t vlang_deque_cap(void* deq)   { return (int64_t)((Ring*)deq)->cap; }
int32_t vlang_deque_empty(void* deq) { return ((Ring*)deq)->len == 0; }
void vlang_deque_reserve(void* deq, int64_t cap) { if (cap > 0) ring_reserve((Ring*)deq, (uint64_t)cap); }
void vlang_deque_clear(void* deq) { ring_clear((Ring*)deq); }

void vlang_deque_set(void* deq, int64_t index, const void* elem) {
    Ring* r = (Ring*)deq;
    char* s = (char*)ring_get(r, index, "deque");
    char old[64];
    const uint64_t size = r->elem->size;
    if (r->elem->drop && size <= sizeof(old)) {
        __builtin_memcpy(old, s, (size_t)size);
        __builtin_memcpy(s, elem, (size_t)size);
        r->elem->drop(old);
        return;
    }
    if (r->elem->drop) r->elem->drop(s);
    __builtin_memcpy(s, elem, (size_t)size);
}

void vlang_deque_resize(void* deq, int64_t size, const void* fill) {
    Ring* r = (Ring*)deq;
    if (size < 0) vlang__panic_index("deque resize", size, (int64_t)r->len);
    uint64_t n = (uint64_t)size;
    while (r->len > n) {
        r->len--;
        elem_drop(r->elem, ring_slot(r, r->len));
    }
    if (n > r->len) {
        ring_reserve(r, n);
        for (uint64_t i = r->len; i < n; i++) {
            if (fill) elem_copy(r->elem, ring_slot(r, i), fill);
            else __builtin_memset(ring_slot(r, i), 0, (size_t)r->elem->size);
        }
        r->len = n;
    }
}

/* ===== Queue ===== */

void* vlang_queue_create(const VlangType* elem) { return ring_new(queue_type_for(elem), elem); }
void vlang_queue_push(void* que, const void* elem) { ring_push_back((Ring*)que, elem); }
void vlang_queue_pop(void* que, void* out)         { ring_pop_front((Ring*)que, out); }
void* vlang_queue_front(void* que)                 { return ring_get((Ring*)que, 0, "queue"); }
void* vlang_queue_back(void* que) { return ring_get((Ring*)que, (int64_t)((Ring*)que)->len - 1, "queue"); }
int64_t vlang_queue_len(void* que)   { return (int64_t)((Ring*)que)->len; }
int64_t vlang_queue_cap(void* que)   { return (int64_t)((Ring*)que)->cap; }
int32_t vlang_queue_empty(void* que) { return ((Ring*)que)->len == 0; }
void vlang_queue_reserve(void* que, int64_t cap) { if (cap > 0) ring_reserve((Ring*)que, (uint64_t)cap); }
void vlang_queue_clear(void* que) { ring_clear((Ring*)que); }
