/*
 * vLang core runtime: allocation, reference counting, weak references, panics (ABI v1).
 *
 * Counts are atomic. An object whose count drops to zero is dropped and freed at once. When a
 * count drops but stays above zero and the type can be part of a cycle (it has a trace function),
 * the object may now be held only by a cycle: it is offered to the cycle collector, if one is
 * installed (vlang_cycles.c), which buffers it as a candidate.
 */
#include "vlang_rt.h"

const int __vlang_abi_v1 = VLANG_ABI_VERSION;

/* ===== Allocator ===== */

static VlangAllocator allocator;

void vlang_set_allocator(const VlangAllocator* a) {
    allocator = *a;
}

void* vlang__mem_alloc(uint64_t size) {
    if (!allocator.alloc) vlang_panic("no allocator installed");
    void* p = allocator.alloc(size ? size : 1, 16, allocator.ctx);
    if (!p) vlang_panic("out of memory");
    __builtin_memset(p, 0, (size_t)size);
    return p;
}

void vlang__mem_free(void* ptr, uint64_t size) {
    if (ptr) allocator.free(ptr, size ? size : 1, allocator.ctx);
}

/* ===== Panic ===== */

void (*vlang_panic_handler)(const char* message) = 0;
void (*vlang__panic_writer)(const char* message) = 0;
void (*vlang__abort)(void) = 0;

void vlang_panic(const char* message) {
    if (vlang__panic_writer) vlang__panic_writer(message);
    if (vlang_panic_handler) vlang_panic_handler(message);
    if (vlang__abort) vlang__abort();
    __builtin_trap();
}

static char* put_text(char* at, const char* text) {
    while (*text) *at++ = *text++;
    return at;
}

static char* put_int(char* at, int64_t value) {
    char digits[24];
    int n = 0;
    uint64_t v = value < 0 ? (uint64_t)0 - (uint64_t)value : (uint64_t)value;
    do { digits[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    if (value < 0) *at++ = '-';
    while (n) *at++ = digits[--n];
    return at;
}

void vlang__panic_index(const char* what, int64_t index, int64_t length) {
    char message[160];
    char* at = message;
    int n = 0;
    while (what[n] && n < 60) *at++ = what[n++];
    at = put_text(at, " index ");
    at = put_int(at, index);
    at = put_text(at, " out of range (length ");
    at = put_int(at, length);
    at = put_text(at, ")");
    *at = '\0';
    vlang_panic(message);
}

/* ===== Statistics ===== */

static int64_t live_objects, live_bytes, total_allocs, total_freed;

int64_t vlang_live_objects(void) { return RT_LOAD(live_objects); }
int64_t vlang_live_bytes(void)   { return RT_LOAD(live_bytes); }
int64_t vlang_total_allocs(void) { return RT_LOAD(total_allocs); }
int64_t vlang_total_freed(void)  { return RT_LOAD(total_freed); }

/* ===== Objects ===== */

uint64_t vlang__object_size(const VlangHeader* h) {
    const VlangType* t = h->type;
    uint64_t payload = t->size;
    if (t->kind == VLANG_KIND_STRING) payload = sizeof(VlangString) + ((const VlangString*)(h + 1))->cap + 1;
    else if (t->kind == VLANG_KIND_BUFFER) {
        const VlangBuffer* b = (const VlangBuffer*)(h + 1);
        payload = sizeof(VlangBuffer) + b->cap * b->elem->size;
    }
    return sizeof(VlangHeader) + payload;
}

void* vlang_alloc(const VlangType* type, uint64_t size) {
    if (size == 0) size = type->size;
    VlangHeader* h = (VlangHeader*)vlang__mem_alloc(sizeof(VlangHeader) + size);
    h->strong = 1;
    h->type = type;
    RT_ADD(live_objects, 1);
    RT_ADD(live_bytes, (int64_t)(sizeof(VlangHeader) + size));
    RT_ADD(total_allocs, 1);
    return h + 1;
}

void vlang__free_object(VlangHeader* h) {
    uint64_t bytes = vlang__object_size(h);
    RT_ADD(live_objects, -1);
    RT_ADD(live_bytes, -(int64_t)bytes);
    RT_ADD(total_freed, 1);
    vlang__mem_free(h, bytes);
}

#define SATURATED 0xFFFFFFF0u

void vlang_retain(void* ref) {
    if (!ref) return;
    VlangHeader* h = VLANG_HEADER(ref);
    if (vlang__flags(h) & VLANG_F_IMMORTAL) return;
    if (__atomic_fetch_add(&h->strong, 1, __ATOMIC_RELAXED) >= SATURATED) {
        /* Too many references to count: the object lives until the process ends */
        __atomic_or_fetch(&h->flags, VLANG_F_IMMORTAL, __ATOMIC_ACQ_REL);
    }
}

uint32_t vlang_refcount(const void* ref) {
    return ref ? __atomic_load_n(&VLANG_HEADER(ref)->strong, __ATOMIC_ACQUIRE) : 0;
}

static void weak_detach(VlangHeader* h);

/* Mark the object dropped and clear its weak cells; 0 if it was dropped before */
static int begin_drop(VlangHeader* h) {
    if (__atomic_fetch_or(&h->flags, VLANG_F_DROPPED, __ATOMIC_ACQ_REL) & VLANG_F_DROPPED) return 0;
    if (vlang__flags(h) & VLANG_F_WEAK) weak_detach(h);
    return 1;
}

void vlang__drop_object(VlangHeader* h) {
    if (begin_drop(h) && h->type->drop) h->type->drop(h + 1);
}

int  (*vlang__candidate_hook)(VlangHeader* h) = 0;
void (*vlang__buffer_full_hook)(void) = 0;

/* The count reached zero: nobody else can reach the object */
static void destroy(VlangHeader* h) {
    if (begin_drop(h) && h->type->drop) {
        /* Hold one reference while the destructor runs, so that code it calls with `this`
         * cannot bring the count to zero again */
        __atomic_store_n(&h->strong, 1, __ATOMIC_RELEASE);
        h->type->drop(h + 1);
        if (__atomic_load_n(&h->strong, __ATOMIC_ACQUIRE) != 1) {
            vlang_panic("an object was stored somewhere by its own destructor");
        }
        __atomic_store_n(&h->strong, 0, __ATOMIC_RELEASE);
    }
    /* A buffered candidate stays allocated until the collector removes it from its buffer */
    if (__atomic_load_n(&h->flags, __ATOMIC_ACQUIRE) & VLANG_F_BUFFERED) {
        __atomic_or_fetch(&h->flags, VLANG_F_DEAD, __ATOMIC_RELEASE);
        return;
    }
    vlang__free_object(h);
}

void vlang_release(void* ref) {
    if (!ref) return;
    VlangHeader* h = VLANG_HEADER(ref);
    uint32_t flags = vlang__flags(h);
    if (flags & VLANG_F_IMMORTAL) return;
    /* Offer the object before decrementing: afterwards another thread may free it */
    int full = 0;
    if (h->type->trace && vlang__candidate_hook && !(flags & (VLANG_F_BUFFERED | VLANG_F_DROPPED))
        && __atomic_load_n(&h->strong, __ATOMIC_ACQUIRE) > 1) {
        full = vlang__candidate_hook(h);
    }
    if (__atomic_sub_fetch(&h->strong, 1, __ATOMIC_ACQ_REL) == 0) destroy(h);
    if (full) vlang__buffer_full_hook();
}

/* ===== Weak references =====
 * A weak cell is an object holding the target address. A table maps each target to its cell so
 * that destroying the target clears it. One spin lock covers the table and every cell. */

typedef struct WeakCell {
    void* target;
} WeakCell;

typedef struct WeakEntry {
    void*     target;
    WeakCell* cell;
} WeakEntry;

static int weak_lock_word;
static WeakEntry* weak_table;
static uint64_t weak_cap, weak_used;

static void weak_lock(void) {
    while (__atomic_exchange_n(&weak_lock_word, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&weak_lock_word, __ATOMIC_RELAXED)) {
        }
    }
}

static void weak_unlock(void) {
    __atomic_store_n(&weak_lock_word, 0, __ATOMIC_RELEASE);
}

static uint64_t weak_hash(const void* p, uint64_t cap) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x & (cap - 1);
}

/* The entry of `target`, or the empty slot where it would go (lock held) */
static WeakEntry* weak_slot(const void* target) {
    for (uint64_t i = weak_hash(target, weak_cap);; i = (i + 1) & (weak_cap - 1)) {
        if (weak_table[i].target == target || !weak_table[i].target) return &weak_table[i];
    }
}

static void weak_remove(WeakEntry* e) {
    /* Backward-shift deletion keeps probe chains intact */
    uint64_t i = (uint64_t)(e - weak_table);
    weak_table[i].target = 0;
    weak_used--;
    for (uint64_t j = (i + 1) & (weak_cap - 1); weak_table[j].target; j = (j + 1) & (weak_cap - 1)) {
        WeakEntry moved = weak_table[j];
        weak_table[j].target = 0;
        *weak_slot(moved.target) = moved;
    }
}

static void weak_grow(void) {
    uint64_t old_cap = weak_cap;
    WeakEntry* old = weak_table;
    weak_cap = weak_cap ? weak_cap * 2 : 64;
    weak_table = (WeakEntry*)vlang__mem_alloc(weak_cap * sizeof(WeakEntry));
    for (uint64_t i = 0; i < old_cap; i++) {
        if (old[i].target) *weak_slot(old[i].target) = old[i];
    }
    vlang__mem_free(old, old_cap * sizeof(WeakEntry));
}

static void weak_cell_drop(void* payload) {
    WeakCell* cell = (WeakCell*)payload;
    weak_lock();
    if (cell->target) {
        WeakEntry* e = weak_slot(cell->target);
        if (e->target) {
            __atomic_and_fetch(&VLANG_HEADER(cell->target)->flags, ~VLANG_F_WEAK, __ATOMIC_ACQ_REL);
            weak_remove(e);
        }
        cell->target = 0;
    }
    weak_unlock();
}

static const VlangType weak_cell_type = {
    VLANG_ABI_VERSION, VLANG_KIND_WEAK, sizeof(WeakCell), 8, weak_cell_drop, 0, 0, "weak", 0, 0, 0, 0, {0}};

void* vlang_weak_new(void* ref) {
    if (!ref) return 0;
    VlangHeader* h = VLANG_HEADER(ref);
    if (vlang__flags(h) & VLANG_F_IMMORTAL) {
        WeakCell* cell = (WeakCell*)vlang_alloc(&weak_cell_type, 0); /* never cleared */
        cell->target = ref;
        return cell;
    }
    weak_lock();
    if (weak_used * 2 >= weak_cap) weak_grow();
    WeakEntry* e = weak_slot(ref);
    WeakCell* cell;
    if (e->target) {
        cell = e->cell;
        vlang_retain(cell);
    } else {
        cell = (WeakCell*)vlang_alloc(&weak_cell_type, 0);
        cell->target = ref;
        e->target = ref;
        e->cell = cell;
        weak_used++;
        __atomic_or_fetch(&h->flags, VLANG_F_WEAK, __ATOMIC_ACQ_REL);
    }
    weak_unlock();
    return cell;
}

/* Method table of the interface iface on an object of type t. The compiler only emits the call
 * when the static type guarantees the object implements it. */
void* const* vlang_interface_methods(const VlangType* t, const void* iface) {
    for (const VlangInterfaceEntry* e = t->interfaces; e && e->iface; ++e) {
        if (e->iface == iface) return e->methods;
    }
    vlang_panic("object does not implement the interface");
    return 0;
}

void* vlang_weak_load(const void* cell_ref) {
    if (!cell_ref) return 0;
    const WeakCell* cell = (const WeakCell*)cell_ref;
    weak_lock();
    void* target = cell->target;
    if (target) {
        VlangHeader* h = VLANG_HEADER(target);
        if (!(vlang__flags(h) & VLANG_F_IMMORTAL)) {
            /* Only an object that is still alive may gain a reference */
            uint32_t n = __atomic_load_n(&h->strong, __ATOMIC_ACQUIRE);
            while (n > 0 && !__atomic_compare_exchange_n(&h->strong, &n, n + 1, 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            }
            if (n == 0 || (vlang__flags(h) & VLANG_F_DROPPED)) {
                if (n > 0) __atomic_sub_fetch(&h->strong, 1, __ATOMIC_ACQ_REL);
                target = 0;
            }
        }
    }
    weak_unlock();
    return target;
}

/* The target is being destroyed: clear its cell */
static void weak_detach(VlangHeader* h) {
    weak_lock();
    WeakEntry* e = weak_slot(h + 1);
    if (e->target) {
        e->cell->target = 0;
        weak_remove(e);
    }
    __atomic_and_fetch(&h->flags, ~VLANG_F_WEAK, __ATOMIC_ACQ_REL);
    weak_unlock();
}

/* ===== Built-in slot types ===== */

static void ref_drop(void* slot) {
    void* p = *(void**)slot;
    *(void**)slot = 0;
    vlang_release(p);
}

static void ref_copy(void* dst, const void* src) {
    void* p = *(void* const*)src;
    vlang_retain(p);
    *(void**)dst = p;
}

static void ref_trace(void* slot, VlangVisitFn visit, void* ctx) {
    if (*(void**)slot) visit(*(void**)slot, ctx);
}

#define SLOT_TYPE(var, kind, size, drop, copy, trace, name) \
    const VlangType var = {VLANG_ABI_VERSION, kind, size, size, drop, copy, trace, name, 0, 0, 0, 0, {0}}

SLOT_TYPE(vlang_type_ref, VLANG_KIND_REF, sizeof(void*), ref_drop, ref_copy, ref_trace, "ref");
SLOT_TYPE(vlang_type_ref_acyclic, VLANG_KIND_REF, sizeof(void*), ref_drop, ref_copy, 0, "ref");
SLOT_TYPE(vlang_type_string_ref, VLANG_KIND_STRING, sizeof(void*), ref_drop, ref_copy, 0, "string");
SLOT_TYPE(vlang_type_plain1, VLANG_KIND_PLAIN, 1, 0, 0, 0, "plain");
SLOT_TYPE(vlang_type_plain2, VLANG_KIND_PLAIN, 2, 0, 0, 0, "plain");
SLOT_TYPE(vlang_type_plain4, VLANG_KIND_PLAIN, 4, 0, 0, 0, "plain");
SLOT_TYPE(vlang_type_plain8, VLANG_KIND_PLAIN, 8, 0, 0, 0, "plain");
