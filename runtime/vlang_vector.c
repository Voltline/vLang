#include "vlang_runtime.h"
#include "vlang_container.h"
#include <stdlib.h>
#include <string.h>

#define VEC_INIT_CAP 8

typedef struct {
    VlangContainer base;  /* 必须是首字段 */
    void*   data;
    int64_t size;
    int64_t capacity;
    int64_t elem_size;
    int32_t kind;
} VlangVector;

/* ---------- 容器公共部分（所有容器与 channel 共用） ---------- */

void vlang_container_retain(void* container) {
    if (container) __atomic_add_fetch(&((VlangContainer*)container)->refs, 1, __ATOMIC_RELAXED);
}

void vlang_container_release(void* container) {
    if (!container) return;
    VlangContainer* c = (VlangContainer*)container;
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL) == 0) c->destroy(c);
}

void vlang_container_trace(void* container, void (*mark)(void*)) {
    if (!container) return;
    VlangContainer* c = (VlangContainer*)container;
    if (c->trace) c->trace(c, mark);
}

void vlang_container_enter_heap(void* container) {
    if (!container) return;
    VlangContainer* c = (VlangContainer*)container;
    if (!c->trace) return;
    vlang_gc_lock();
    c->heap_refs++;
    c->trace(c, vlang_gc_write_barrier);  /* 所属对象可能已扫描过 */
    vlang_gc_unlock();
}

void vlang_container_leave_heap(void* container) {
    if (!container) return;
    VlangContainer* c = (VlangContainer*)container;
    if (c->trace) {
        vlang_gc_lock();
        c->heap_refs--;
        vlang_gc_unlock();
    }
    vlang_container_release(c);
}

void vlang_container_store(void** field, void* container, void* owner) {
    int32_t in_heap = vlang_gc_is_object(owner);
    void* old = *field;
    if (in_heap) vlang_container_enter_heap(container);
    *field = container;
    if (in_heap) vlang_container_leave_heap(old); else vlang_container_release(old);
}

/* 被局部变量等非堆引用持有的容器是 GC 根 */
static void trace_as_root(void* container, void (*mark)(void*)) {
    VlangContainer* c = (VlangContainer*)container;
    if (__atomic_load_n(&c->refs, __ATOMIC_RELAXED) > c->heap_refs) c->trace(c, mark);
}

void container_set_trace(VlangContainer* c, void (*trace)(void*, void (*)(void*))) {
    if (c->trace) return;
    c->trace = trace;
    vlang_gc_add_tracer(c, trace_as_root);
}

static void vec_trace(void* vec, void (*mark)(void*)) {
    VlangVector* v = (VlangVector*)vec;
    for (int64_t i = 0; i < v->size; i++) mark(((void**)v->data)[i]);
}

/* ---------- create / destroy ---------- */

static void vector_free(void* vec) {
    VlangVector* v = (VlangVector*)vec;
    container_untrace(&v->base);
    if (v->kind == VLANG_ELEM_STRING || v->kind == VLANG_ELEM_CONTAINER) {
        for (int64_t i = 0; i < v->size; i++) elem_drop(v->kind, (char*)v->data + i * v->elem_size);
    }
    free(v->data);
    free(v);
}

void* vlang_vector_create(int64_t elem_size) {
    VlangVector* v = (VlangVector*)malloc(sizeof(VlangVector));
    container_init(&v->base, vector_free);
    v->kind      = VLANG_ELEM_PLAIN;
    v->elem_size = elem_size;
    v->size      = 0;
    v->capacity  = VEC_INIT_CAP;
    v->data      = calloc((size_t)VEC_INIT_CAP, (size_t)elem_size);
    return v;
}

void vlang_vector_destroy(void* vec) {
    vlang_container_release(vec);
}

void vlang_vector_set_kind(void* vec, int32_t kind) {
    VlangVector* v = (VlangVector*)vec;
    v->kind = kind;
    if (kind == VLANG_ELEM_GCPTR) container_set_trace(&v->base, vec_trace);
}

/* ---------- push / pop ---------- */

static void vec_grow(VlangVector* v) {
    int64_t new_cap = v->capacity * 2;
    void* new_data = calloc((size_t)new_cap, (size_t)v->elem_size);
    memcpy(new_data, v->data, (size_t)(v->size * v->elem_size));
    free(v->data);
    v->data     = new_data;
    v->capacity = new_cap;
}

void vlang_vector_push(void* vec, const void* elem) {
    VlangVector* v = (VlangVector*)vec;
    elem_lock(v->kind);
    if (v->size >= v->capacity) vec_grow(v);
    memcpy((char*)v->data + v->size * v->elem_size, elem, (size_t)v->elem_size);
    v->size++;
    elem_barrier(v->kind, elem);
    elem_unlock(v->kind);
}

void vlang_vector_pop(void* vec, void* out_elem) {
    VlangVector* v = (VlangVector*)vec;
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

void* vlang_vector_get(void* vec, int64_t index) {
    VlangVector* v = (VlangVector*)vec;
    check_index(index, v->size, "vector");
    return (char*)v->data + index * v->elem_size;
}

void vlang_vector_set(void* vec, int64_t index, const void* elem) {
    VlangVector* v = (VlangVector*)vec;
    check_index(index, v->size, "vector");
    elem_lock(v->kind);
    elem_drop(v->kind, (char*)v->data + index * v->elem_size);
    memcpy((char*)v->data + index * v->elem_size, elem, (size_t)v->elem_size);
    elem_barrier(v->kind, elem);
    elem_unlock(v->kind);
}

/* ---------- length & capacity ---------- */

int64_t vlang_vector_len(void* vec) {
    VlangVector* v = (VlangVector*)vec;
    return v->size;
}

int64_t vlang_vector_cap(void* vec) {
    VlangVector* v = (VlangVector*)vec;
    return v->capacity;
}

int32_t vlang_vector_empty(void* vec) {
    VlangVector* v = (VlangVector*)vec;
    return v->size == 0 ? 1 : 0;
}

static void vec_reserve_locked(VlangVector* v, int64_t new_cap) {
    if (new_cap <= v->capacity) return;
    void* new_data = calloc((size_t)new_cap, (size_t)v->elem_size);
    if (v->size > 0) memcpy(new_data, v->data, (size_t)(v->size * v->elem_size));
    free(v->data);
    v->data     = new_data;
    v->capacity = new_cap;
}

void vlang_vector_reserve(void* vec, int64_t new_cap) {
    VlangVector* v = (VlangVector*)vec;
    if (new_cap <= v->capacity) return;
    elem_lock(v->kind);
    vec_reserve_locked(v, new_cap);
    elem_unlock(v->kind);
}

void vlang_vector_resize(void* vec, int64_t new_size, const void* fill_val) {
    VlangVector* v = (VlangVector*)vec;
    if (new_size < 0) {
        fprintf(stderr, "vlang runtime panic: vector resize negative size %lld\n", (long long)new_size);
        abort();
    }
    elem_lock(v->kind);
    if (new_size < v->size) {
        if (v->kind == VLANG_ELEM_STRING || v->kind == VLANG_ELEM_CONTAINER) {
            for (int64_t i = new_size; i < v->size; i++) {
                elem_drop(v->kind, (char*)v->data + i * v->elem_size);
            }
        }
        v->size = new_size;
    } else if (new_size > v->size) {
        if (new_size > v->capacity) vec_reserve_locked(v, new_size);
        for (int64_t i = v->size; i < new_size; i++) {
            void* slot = (char*)v->data + i * v->elem_size;
            if (fill_val) {
                elem_copy_into(v->kind, slot, fill_val, v->elem_size);
            } else {
                elem_zero_into(v->kind, slot, v->elem_size);
            }
        }
        v->size = new_size;
    }
    elem_unlock(v->kind);
}

void vlang_vector_clear(void* vec) {
    VlangVector* v = (VlangVector*)vec;
    elem_lock(v->kind);
    if (v->kind == VLANG_ELEM_STRING || v->kind == VLANG_ELEM_CONTAINER) {
        for (int64_t i = 0; i < v->size; i++) {
            elem_drop(v->kind, (char*)v->data + i * v->elem_size);
        }
    }
    v->size = 0;
    elem_unlock(v->kind);
}

void* vlang_vector_front(void* vec) {
    VlangVector* v = (VlangVector*)vec;
    check_index(0, v->size, "vector");
    return v->data;
}

void* vlang_vector_back(void* vec) {
    VlangVector* v = (VlangVector*)vec;
    check_index(0, v->size, "vector");
    return (char*)v->data + (v->size - 1) * v->elem_size;
}

void vlang_vector_insert(void* vec, int64_t index, const void* elem) {
    VlangVector* v = (VlangVector*)vec;
    if (index < 0 || index > v->size) {
        fprintf(stderr, "vlang runtime panic: vector insert index %lld out of range (length %lld)\n",
                (long long)index, (long long)v->size);
        abort();
    }
    elem_lock(v->kind);
    if (v->size >= v->capacity) vec_grow(v);
    if (index < v->size) {
        memmove((char*)v->data + (index + 1) * v->elem_size,
                (char*)v->data + index * v->elem_size,
                (size_t)((v->size - index) * v->elem_size));
    }
    memcpy((char*)v->data + index * v->elem_size, elem, (size_t)v->elem_size);
    v->size++;
    elem_barrier(v->kind, elem);
    elem_unlock(v->kind);
}

void vlang_vector_erase(void* vec, int64_t index) {
    VlangVector* v = (VlangVector*)vec;
    check_index(index, v->size, "vector");
    elem_lock(v->kind);
    elem_drop(v->kind, (char*)v->data + index * v->elem_size);
    if (index + 1 < v->size) {
        memmove((char*)v->data + index * v->elem_size,
                (char*)v->data + (index + 1) * v->elem_size,
                (size_t)((v->size - index - 1) * v->elem_size));
    }
    v->size--;
    elem_unlock(v->kind);
}

void* vlang_vector_create_n(int64_t elem_size, int64_t count, int32_t elem_kind) {
    if (count < 0) {
        fprintf(stderr, "vlang runtime panic: vector negative initial size %lld\n", (long long)count);
        abort();
    }
    VlangVector* v = (VlangVector*)malloc(sizeof(VlangVector));
    container_init(&v->base, vector_free);
    v->kind      = VLANG_ELEM_PLAIN;
    v->elem_size = elem_size;
    int64_t cap  = count > VEC_INIT_CAP ? count : VEC_INIT_CAP;
    v->capacity  = cap;
    v->size      = 0;
    v->data      = calloc((size_t)cap, (size_t)elem_size);
    if (elem_kind != VLANG_ELEM_PLAIN) vlang_vector_set_kind(v, elem_kind);
    if (count > 0) {
        elem_lock(v->kind);
        if (v->kind == VLANG_ELEM_STRING) {
            for (int64_t i = 0; i < count; i++) {
                elem_zero_into(v->kind, (char*)v->data + i * elem_size, elem_size);
            }
        }
        v->size = count;
        elem_unlock(v->kind);
    }
    return v;
}

void* vlang_vector_create_fill(int64_t elem_size, int64_t count, const void* val, int32_t elem_kind) {
    VlangVector* v = (VlangVector*)vlang_vector_create_n(elem_size, 0, elem_kind);
    if (count > 0) {
        vlang_vector_resize(v, count, val);
    }
    return v;
}
