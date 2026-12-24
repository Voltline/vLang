/*
 * vLang ABI v1: objects, reference counting, type descriptors, strings, and vectors.
 *
 * Every managed value (string, object, closure, container, channel, weak cell) is a payload
 * preceded by a 16-byte VlangHeader. A reference is the payload address; nil is NULL.
 * The layouts and functions in this file are frozen (docs/abi.md): later versions may only add
 * functions, kinds and flags, and use the reserved fields.
 */
#ifndef VLANG_ABI_H
#define VLANG_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VLANG_ABI_VERSION 1

typedef struct VlangType VlangType;

/* Called by trace functions for each reference a value holds */
typedef void (*VlangVisitFn)(void* ref, void* ctx);

/* ===== Type descriptors ===== */

enum {
    VLANG_KIND_PLAIN   = 0,  /* bytes without references: scalars, fixed arrays of scalars */
    VLANG_KIND_REF     = 1,  /* a slot holding one reference */
    VLANG_KIND_STRING  = 2,  /* string payload, or a slot holding a string reference */
    VLANG_KIND_OBJECT  = 3,  /* class instance payload */
    VLANG_KIND_CLOSURE = 4,  /* function value payload: code address, then captures */
    VLANG_KIND_BUFFER  = 5,  /* vector element buffer */
    VLANG_KIND_VECTOR  = 6,
    VLANG_KIND_MAP     = 7,
    VLANG_KIND_DEQUE   = 8,
    VLANG_KIND_QUEUE   = 9,
    VLANG_KIND_CHANNEL = 10,
    VLANG_KIND_WEAK    = 11, /* weak cell */
    VLANG_KIND_VALUE   = 12, /* aggregate stored by value (compiler generated) */
    VLANG_KIND_SYNC    = 13, /* atomic, mutex, rwlock, condvar, once, cancel_token (payload not public) */
};

/*
 * Describes a value: a payload behind a header, or a slot inside a container or object.
 *   drop:    release what the value holds (destructors, references). NULL: nothing to release.
 *   copy:    copy src to dst, taking new references. NULL: memcpy.
 *   trace:   visit each reference that can be part of a cycle. NULL: the value is never part of one.
 *   methods: virtual method table of a class (slot i = method i); NULL otherwise.
 *   base:    descriptor of the base class; NULL otherwise.
 *   interfaces: the interfaces a class implements (its own and its base classes'), ending with an
 *            entry whose iface is NULL; NULL when it implements none. Added in ABI 1.1: the slot was
 *            reserved and zero before, so older descriptors read as implementing nothing.
 */
typedef struct VlangInterfaceEntry {
    const void*  iface;   /* identity of the interface: compare addresses only */
    void* const* methods; /* implementation of interface method i (declaration order) */
} VlangInterfaceEntry;

struct VlangType {
    uint32_t           abi_version;  /* VLANG_ABI_VERSION */
    uint32_t           kind;         /* VLANG_KIND_* */
    uint64_t           size;         /* value size in bytes; 0: variable (string, buffer) */
    uint64_t           align;
    void             (*drop)(void* value);
    void             (*copy)(void* dst, const void* src);
    void             (*trace)(void* value, VlangVisitFn visit, void* ctx);
    const char*        name;
    const void*        reflect;      /* class reflection info, or NULL */
    void* const*       methods;
    const VlangType*   base;
    const VlangInterfaceEntry* interfaces;
    void*              reserved[3];  /* zero */
};

/* ===== Object header ===== */

#define VLANG_F_IMMORTAL 0x0001u /* static or saturated: retain and release do nothing */
#define VLANG_F_WEAK     0x0002u /* a weak cell refers to this object */
#define VLANG_F_BUFFERED 0x0004u /* in a cycle collector candidate buffer */
#define VLANG_F_DROPPED  0x0008u /* drop has run */
#define VLANG_F_COLOR    0x0030u /* cycle collector color (internal) */
#define VLANG_F_SHARED   0x0040u /* reserved: the object reached another thread */

typedef struct VlangHeader {
    uint32_t         strong;  /* strong references, atomic */
    uint32_t         flags;   /* VLANG_F_*, atomic */
    const VlangType* type;
} VlangHeader;

#define VLANG_HEADER(ref) ((VlangHeader*)(ref) - 1)

/* ===== Allocation and reference counting ===== */

/* A zeroed payload of `size` bytes (type->size when 0) holding one reference */
void*    vlang_alloc(const VlangType* type, uint64_t size);
void     vlang_retain(void* ref);   /* NULL and immortal objects are ignored */
void     vlang_release(void* ref);
uint32_t vlang_refcount(const void* ref);

/* Allocator used for every runtime allocation; set before the first allocation */
typedef struct VlangAllocator {
    void* (*alloc)(uint64_t size, uint64_t align, void* ctx); /* NULL when out of memory */
    void  (*free)(void* ptr, uint64_t size, void* ctx);
    void*   ctx;
} VlangAllocator;
void vlang_set_allocator(const VlangAllocator* allocator);

/* ===== Weak references ===== */

/* A weak cell for `ref` (shared by all weak references to it) holding one reference; NULL for NULL */
void* vlang_weak_new(void* ref);
/* The object with one new strong reference, or NULL once it has been destroyed */
void* vlang_weak_load(const void* cell);
/* Method table of interface iface on an object whose descriptor is t (see VlangType.interfaces). */
void* const* vlang_interface_methods(const VlangType* t, const void* iface);

/* ===== Strings =====
 * A string reference points to { len, cap, bytes[cap + 1] }; the bytes end with '\0'.
 * NULL is the empty string. Literals are immortal objects emitted by the compiler. */

typedef struct VlangString {
    uint64_t len;
    uint64_t cap;
    char     data[];
} VlangString;

extern const VlangType vlang_type_string;

void*       vlang_string_new(const char* data, uint64_t len);     /* new string, one reference */
void*       vlang_string_from_cstr(const char* cstr);            /* copy of a C string; NULL stays "" */
uint64_t    vlang_string_len(const void* str);
const char* vlang_string_cstr(const void* str);                  /* never NULL */

/* ===== Vectors =====
 * A vector payload; its elements live in `buf`, a reference-counted buffer that slices can share.
 * A vector writes to its buffer only while it holds the only reference to it. */

typedef struct VlangVector {
    const VlangType* elem;
    void*            buf;   /* VlangBuffer payload, or NULL when the capacity is 0 */
    uint64_t         len;
    uint64_t         cap;
} VlangVector;

typedef struct VlangBuffer {
    const VlangType* elem;
    uint64_t         len;   /* initialized elements, dropped with the buffer */
    uint64_t         cap;
    uint64_t         reserved;
    char             data[];
} VlangBuffer;

/* ===== Spans (borrowed views, Phase 3) ===== */

typedef struct VlangSpan {
    void*    ptr;
    uint64_t len;
    void*    owner;
} VlangSpan;

/* ===== Built-in slot types ===== */

extern const VlangType vlang_type_plain1, vlang_type_plain2, vlang_type_plain4, vlang_type_plain8;
extern const VlangType vlang_type_ref;         /* reference that may be part of a cycle */
extern const VlangType vlang_type_ref_acyclic; /* reference that cannot be part of a cycle */
extern const VlangType vlang_type_string_ref;  /* string reference */

/* ===== Panic =====
 * Prints the message, calls the handler if one is set, then aborts. Does not unwind. */

void vlang_panic(const char* message) __attribute__((noreturn));
extern void (*vlang_panic_handler)(const char* message);

/* ===== Cycle collector (hosted runtime) ===== */

void    vlang_collect_cycles(void);
void    vlang_pause_cycles(void);
void    vlang_resume_cycles(void);
int64_t vlang_cycle_threshold(void);
void    vlang_set_cycle_threshold(int64_t candidates);

/* ===== Statistics ===== */

int64_t vlang_live_objects(void);
int64_t vlang_live_bytes(void);
int64_t vlang_total_allocs(void);
int64_t vlang_total_freed(void);
int64_t vlang_total_collections(void);
void    vlang_memory_stats(void);

/* Every program references this symbol, so linking against another ABI fails */
extern const int __vlang_abi_v1;

#ifdef __cplusplus
}
#endif

#endif /* VLANG_ABI_H */
