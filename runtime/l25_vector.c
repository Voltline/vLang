#include "l25_runtime.h"
#include "l25_container.h"
#include <stdlib.h>
#include <string.h>

#define VEC_INIT_CAP 8

typedef struct {
    L25Container base;  /* 必须是首字段 */
    void*   data;
    int64_t size;
    int64_t capacity;
    int64_t elem_size;
    int32_t kind;
} L25Vector;

/* ---------- 容器公共部分（所有容器与 channel 共用） ---------- */

void l25_container_retain(void* container) {
    if (container) __atomic_add_fetch(&((L25Container*)container)->refs, 1, __ATOMIC_RELAXED);
}

void l25_container_release(void* container) {
    if (!container) return;
    L25Container* c = (L25Container*)container;
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0) c->destroy(c);
}

void l25_container_trace(void* container, void (*mark)(void*)) {
    if (!container) return;
    L25Container* c = (L25Container*)container;
    if (c->trace) c->trace(c, mark);
}

void l25_container_enter_heap(void* container) {
    if (!container) return;
    L25Container* c = (L25Container*)container;
    if (!c->trace) return;
    l25_gc_lock();
    c->heap_refs++;
    c->trace(c, l25_gc_write_barrier);  /* 所属对象可能已扫描过 */
    l25_gc_unlock();
}

void l25_container_leave_heap(void* container) {
    if (!container) return;
    L25Container* c = (L25Container*)container;
    if (c->trace) {
        l25_gc_lock();
        c->heap_refs--;
        l25_gc_unlock();
    }
    l25_container_release(c);
}

void l25_container_store(void** field, void* container, void* owner) {
    int32_t in_heap = l25_gc_is_object(owner);
    void* old = *field;
    if (in_heap) l25_container_enter_heap(container);
    *field = container;
    if (in_heap) l25_container_leave_heap(old); else l25_container_release(old);
}

/* 被局部变量等非堆引用持有的容器是 GC 根 */
static void trace_as_root(void* container, void (*mark)(void*)) {
    L25Container* c = (L25Container*)container;
    if (__atomic_load_n(&c->refs, __ATOMIC_RELAXED) > c->heap_refs) c->trace(c, mark);
}

void container_set_trace(L25Container* c, void (*trace)(void*, void (*)(void*))) {
    if (c->trace) return;
    c->trace = trace;
    l25_gc_add_tracer(c, trace_as_root);
}

static void vec_trace(void* vec, void (*mark)(void*)) {
    L25Vector* v = (L25Vector*)vec;
    for (int64_t i = 0; i < v->size; i++) mark(((void**)v->data)[i]);
}

/* ---------- create / destroy ---------- */

static void vector_free(void* vec) {
    L25Vector* v = (L25Vector*)vec;
    container_untrace(&v->base);
    if (v->kind == L25_ELEM_STRING || v->kind == L25_ELEM_CONTAINER) {
        for (int64_t i = 0; i < v->size; i++) elem_drop(v->kind, (char*)v->data + i * v->elem_size);
    }
    free(v->data);
    free(v);
}

void* l25_vector_create(int64_t elem_size) {
    L25Vector* v = (L25Vector*)malloc(sizeof(L25Vector));
    container_init(&v->base, vector_free);
    v->kind      = L25_ELEM_PLAIN;
    v->elem_size = elem_size;
    v->size      = 0;
    v->capacity  = VEC_INIT_CAP;
    v->data      = calloc((size_t)VEC_INIT_CAP, (size_t)elem_size);
    return v;
}

void l25_vector_destroy(void* vec) {
    l25_container_release(vec);
}

void l25_vector_set_kind(void* vec, int32_t kind) {
    L25Vector* v = (L25Vector*)vec;
    v->kind = kind;
    if (kind == L25_ELEM_GCPTR) container_set_trace(&v->base, vec_trace);
}

/* ---------- push / pop ---------- */

static void vec_grow(L25Vector* v) {
    int64_t new_cap = v->capacity * 2;
    void* new_data = calloc((size_t)new_cap, (size_t)v->elem_size);
    memcpy(new_data, v->data, (size_t)(v->size * v->elem_size));
    free(v->data);
    v->data     = new_data;
    v->capacity = new_cap;
}

void l25_vector_push(void* vec, const void* elem) {
    L25Vector* v = (L25Vector*)vec;
    elem_lock(v->kind);
    if (v->size >= v->capacity) vec_grow(v);
    memcpy((char*)v->data + v->size * v->elem_size, elem, (size_t)v->elem_size);
    v->size++;
    elem_barrier(v->kind, elem);
    elem_unlock(v->kind);
}

void l25_vector_pop(void* vec, void* out_elem) {
    L25Vector* v = (L25Vector*)vec;
    if (v->size <= 0) { /* 空容器：返回零值 */
        memset(out_elem, 0, (size_t)v->elem_size);
        return;
    }
    elem_lock(v->kind);
    v->size--;
    memcpy(out_elem, (char*)v->data + v->size * v->elem_size, (size_t)v->elem_size);
    elem_protect(v->kind, out_elem);
    elem_unlock(v->kind);
}

/* ---------- get / set ---------- */

void* l25_vector_get(void* vec, int64_t index) {
    L25Vector* v = (L25Vector*)vec;
    check_index(index, v->size, "vector");
    return (char*)v->data + index * v->elem_size;
}

void l25_vector_set(void* vec, int64_t index, const void* elem) {
    L25Vector* v = (L25Vector*)vec;
    check_index(index, v->size, "vector");
    elem_lock(v->kind);
    elem_drop(v->kind, (char*)v->data + index * v->elem_size);
    memcpy((char*)v->data + index * v->elem_size, elem, (size_t)v->elem_size);
    elem_barrier(v->kind, elem);
    elem_unlock(v->kind);
}

/* ---------- length ---------- */

int64_t l25_vector_len(void* vec) {
    L25Vector* v = (L25Vector*)vec;
    return v->size;
}
