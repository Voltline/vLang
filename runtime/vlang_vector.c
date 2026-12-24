/*
 * vLang core runtime: vector (ABI v1 layout, vlang_abi.h).
 *
 * The elements live in a counted buffer. A vector changes its buffer only while it holds the only
 * reference to it; otherwise it copies the buffer first (unshare), so that views sharing the buffer
 * never see a change. Inserted elements are moved in (the vector takes over their references);
 * fill values are copied.
 */
#include "vlang_rt.h"

/* ===== Buffer ===== */

static void buffer_drop(void* payload) {
    VlangBuffer* b = (VlangBuffer*)payload;
    if (b->elem->drop) {
        for (uint64_t i = 0; i < b->len; i++) b->elem->drop(b->data + i * b->elem->size);
    }
}

static void buffer_trace(void* payload, VlangVisitFn visit, void* ctx) {
    VlangBuffer* b = (VlangBuffer*)payload;
    for (uint64_t i = 0; i < b->len; i++) b->elem->trace(b->data + i * b->elem->size, visit, ctx);
}

CONTAINER_TYPES(buffer_type, VLANG_KIND_BUFFER, 0, buffer_drop, buffer_trace, "buffer")

static VlangBuffer* buffer_new(const VlangType* elem, uint64_t cap) {
    VlangBuffer* b = (VlangBuffer*)vlang_alloc(buffer_type_for(elem), sizeof(VlangBuffer) + cap * elem->size);
    b->elem = elem;
    b->cap = cap;
    return b;
}

/* ===== Vector ===== */

static void vector_drop(void* payload) {
    VlangVector* v = (VlangVector*)payload;
    vlang_release(v->buf);
    v->buf = 0;
}

static void vector_trace(void* payload, VlangVisitFn visit, void* ctx) {
    VlangVector* v = (VlangVector*)payload;
    if (v->buf) visit(v->buf, ctx);
}

CONTAINER_TYPES(vector_type, VLANG_KIND_VECTOR, sizeof(VlangVector), vector_drop, vector_trace, "vector")

static VlangBuffer* buf_of(VlangVector* v) { return (VlangBuffer*)v->buf; }
static char* slot(VlangVector* v, uint64_t i) { return buf_of(v)->data + i * v->elem->size; }
static void set_len(VlangVector* v, uint64_t len) {
    v->len = len;
    if (v->buf) buf_of(v)->len = len;
}

/* Give the vector its own buffer with room for at least `cap` elements */
static void own_buffer(VlangVector* v, uint64_t cap) {
    VlangBuffer* old = buf_of(v);
    int shared = old && vlang_refcount(old) > 1;
    if (!shared && v->cap >= cap) return;
    if (cap < v->len) cap = v->len;
    VlangBuffer* b = buffer_new(v->elem, cap ? cap : 1);
    uint64_t n = v->len, size = v->elem->size;
    if (shared) {
        for (uint64_t i = 0; i < n; i++) elem_copy(v->elem, b->data + i * size, old->data + i * size);
    } else if (old) {
        __builtin_memcpy(b->data, old->data, (size_t)(n * size));
        old->len = 0; /* the elements moved */
    }
    b->len = n;
    vlang_release(old);
    v->buf = b;
    v->cap = b->cap;
}

static void make_unique(VlangVector* v) {
    if (v->buf && vlang_refcount(v->buf) > 1) own_buffer(v, v->cap);
}

static void grow_for(VlangVector* v, uint64_t need) {
    if (need <= v->cap && (!v->buf || vlang_refcount(v->buf) == 1)) return;
    uint64_t cap = v->cap ? v->cap : 4;
    while (cap < need) cap *= 2;
    own_buffer(v, cap);
}

void* vlang_vector_create(const VlangType* elem) {
    VlangVector* v = (VlangVector*)vlang_alloc(vector_type_for(elem), 0);
    v->elem = elem;
    return v;
}

void* vlang_vector_create_n(const VlangType* elem, int64_t count) {
    VlangVector* v = (VlangVector*)vlang_vector_create(elem);
    if (count > 0) {
        own_buffer(v, (uint64_t)count);
        set_len(v, (uint64_t)count); /* zeroed elements are valid values */
    }
    return v;
}

void* vlang_vector_create_fill(const VlangType* elem, int64_t count, const void* value) {
    VlangVector* v = (VlangVector*)vlang_vector_create(elem);
    if (count > 0) {
        own_buffer(v, (uint64_t)count);
        for (int64_t i = 0; i < count; i++) elem_copy(elem, slot(v, (uint64_t)i), value);
        set_len(v, (uint64_t)count);
    }
    return v;
}

const VlangType* vlang_vector_elem_type(void* vec) { return ((VlangVector*)vec)->elem; }

void vlang_vector_push(void* vec, const void* elem) {
    VlangVector* v = (VlangVector*)vec;
    grow_for(v, v->len + 1);
    __builtin_memcpy(slot(v, v->len), elem, (size_t)v->elem->size);
    set_len(v, v->len + 1);
}

/* Moves the last element out; an empty vector gives the zero value */
void vlang_vector_pop(void* vec, void* out) {
    VlangVector* v = (VlangVector*)vec;
    if (v->len == 0) {
        __builtin_memset(out, 0, (size_t)v->elem->size);
        return;
    }
    make_unique(v);
    __builtin_memcpy(out, slot(v, v->len - 1), (size_t)v->elem->size);
    __builtin_memset(slot(v, v->len - 1), 0, (size_t)v->elem->size);
    set_len(v, v->len - 1);
}

/* The element's slot, for reading or writing in place (shared with spans) */
void* vlang_vector_get(void* vec, int64_t index) {
    VlangVector* v = (VlangVector*)vec;
    check_index(index, (int64_t)v->len, "vector");
    return slot(v, (uint64_t)index);
}

void vlang_vector_set(void* vec, int64_t index, const void* elem) {
    VlangVector* v = (VlangVector*)vec;
    check_index(index, (int64_t)v->len, "vector");
    char* s = slot(v, (uint64_t)index);
    char old[64];
    const uint64_t size = v->elem->size;
    if (v->elem->drop && size <= sizeof(old)) {
        /* Store first: dropping the old value may run code that reads the vector */
        __builtin_memcpy(old, s, (size_t)size);
        __builtin_memcpy(s, elem, (size_t)size);
        v->elem->drop(old);
        return;
    }
    if (v->elem->drop) v->elem->drop(s);
    __builtin_memcpy(s, elem, (size_t)size);
}

int64_t vlang_vector_len(void* vec) { return (int64_t)((VlangVector*)vec)->len; }
int64_t vlang_vector_cap(void* vec) { return (int64_t)((VlangVector*)vec)->cap; }
int32_t vlang_vector_empty(void* vec) { return ((VlangVector*)vec)->len == 0; }

void vlang_vector_reserve(void* vec, int64_t cap) {
    VlangVector* v = (VlangVector*)vec;
    if (cap > 0 && (uint64_t)cap > v->cap) own_buffer(v, (uint64_t)cap);
}

void vlang_vector_resize(void* vec, int64_t size, const void* fill) {
    VlangVector* v = (VlangVector*)vec;
    if (size < 0) vlang__panic_index("vector resize", size, (int64_t)v->len);
    uint64_t n = (uint64_t)size;
    if (n < v->len) {
        if (v->buf && vlang_refcount(v->buf) > 1) {
            VlangBuffer* old = buf_of(v);
            VlangBuffer* b = n ? buffer_new(v->elem, n) : 0;
            uint64_t size = v->elem->size;
            for (uint64_t i = 0; i < n; i++) elem_copy(v->elem, b->data + i * size, old->data + i * size);
            if (b) b->len = n;
            vlang_release(old);
            v->buf = b;
            v->cap = b ? b->cap : 0;
            v->len = n;
            return;
        }
        for (uint64_t i = n; i < v->len; i++) elem_drop(v->elem, slot(v, i));
    } else if (n > v->len) {
        grow_for(v, n);
        for (uint64_t i = v->len; i < n; i++) {
            if (fill) elem_copy(v->elem, slot(v, i), fill);
        }
    }
    set_len(v, n);
}

void vlang_vector_clear(void* vec) {
    VlangVector* v = (VlangVector*)vec;
    if (!v->buf) return;
    if (vlang_refcount(v->buf) > 1) {
        vlang_release(v->buf);
        v->buf = 0;
        v->cap = 0;
        v->len = 0;
        return;
    }
    uint64_t n = v->len;
    set_len(v, 0);
    for (uint64_t i = 0; i < n; i++) elem_drop(v->elem, slot(v, i));
}

void* vlang_vector_front(void* vec) { return vlang_vector_get(vec, 0); }
void* vlang_vector_back(void* vec) { return vlang_vector_get(vec, (int64_t)((VlangVector*)vec)->len - 1); }

void vlang_vector_insert(void* vec, int64_t index, const void* elem) {
    VlangVector* v = (VlangVector*)vec;
    if (index < 0 || (uint64_t)index > v->len) vlang__panic_index("vector insert", index, (int64_t)v->len);
    grow_for(v, v->len + 1);
    const uint64_t size = v->elem->size;
    char* at = slot(v, (uint64_t)index);
    __builtin_memmove(at + size, at, (size_t)((v->len - (uint64_t)index) * size));
    __builtin_memcpy(at, elem, (size_t)size);
    set_len(v, v->len + 1);
}

void vlang_vector_erase(void* vec, int64_t index) {
    VlangVector* v = (VlangVector*)vec;
    check_index(index, (int64_t)v->len, "vector");
    make_unique(v);
    const uint64_t size = v->elem->size;
    char* at = slot(v, (uint64_t)index);
    char old[64];
    int deferred = v->elem->drop && size <= sizeof(old);
    if (deferred) __builtin_memcpy(old, at, (size_t)size);
    else elem_drop(v->elem, at);
    __builtin_memmove(at, at + size, (size_t)((v->len - (uint64_t)index - 1) * size));
    __builtin_memset(slot(v, v->len - 1), 0, (size_t)size);
    set_len(v, v->len - 1);
    if (deferred) v->elem->drop(old);
}

void vlang_vector_span(void* vec, int64_t pos, int64_t count, VlangSpan* out) {
    VlangVector* v = (VlangVector*)vec;
    if (pos < 0 || count < 0 || (uint64_t)pos > v->len || (uint64_t)count > v->len - (uint64_t)pos) {
        vlang__panic_index("vector span", pos + count, (int64_t)v->len);
    }
    if (count == 0 || !v->buf) {
        out->ptr = 0;
        out->len = 0;
        out->owner = 0;
        return;
    }
    vlang_retain(v->buf);
    out->ptr = buf_of(v)->data + (uint64_t)pos * v->elem->size;
    out->len = (uint64_t)count;
    out->owner = v->buf;
}

void* vlang_vector_from_span(const VlangType* elem, const void* ptr, uint64_t len) {
    VlangVector* v = (VlangVector*)vlang_vector_create(elem);
    if (len > 0 && ptr) {
        own_buffer(v, len);
        uint64_t size = elem->size;
        const char* src = (const char*)ptr;
        for (uint64_t i = 0; i < len; i++) elem_copy(elem, slot(v, i), src + i * size);
        set_len(v, len);
    }
    return v;
}
