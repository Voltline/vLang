/*
 * Internal interface shared by the runtime sources; not part of the ABI.
 *
 * The core runtime (rc, strings, containers) uses only this header, the allocator interface, and
 * the freestanding memory functions (memcpy, memmove, memset, memcmp). The hosted runtime adds the
 * cycle collector, threads, channels, formatting, os and net.
 */
#ifndef VLANG_RT_H
#define VLANG_RT_H

#include "vlang_abi.h"
#include "vlang_runtime.h"

#define RT_ADD(var, n) __atomic_add_fetch(&(var), (n), __ATOMIC_RELAXED)
#define RT_LOAD(var)   __atomic_load_n(&(var), __ATOMIC_RELAXED)

#ifdef VLANG_NO_STATS
#define VLANG_STATS_ENABLED 0
#else
#define VLANG_STATS_ENABLED 1
#endif

#if defined(VLANG_FREESTANDING_NO_TLS)
#define VLANG_HAVE_TLS 0
#else
#define VLANG_HAVE_TLS 1
#endif

/* ===== Memory (through the installed allocator) ===== */
void* vlang__mem_alloc_raw(uint64_t size);          /* uninitialized; panics when out of memory */
void* vlang__mem_alloc(uint64_t size);              /* zeroed; panics when out of memory */
void  vlang__mem_free(void* ptr, uint64_t size);

// Hosted only. Returns bytes given back to malloc, not a change in RSS.
uint64_t vlang_trim_slabs(void);

/* ===== Per-thread statistics shards ===== */
extern int vlang__counters_enabled;
typedef struct VlangStats {
    int64_t            live_objects;
    int64_t            live_bytes;
    int64_t            total_allocs;
    int64_t            total_freed;
    struct VlangStats* next;
    uint8_t            heap_owned;
    uint8_t            pad[23];
} VlangStats;

extern VlangStats* (*vlang__stats_alloc_hook)(void);
extern void        (*vlang__stats_free_hook)(VlangStats* s);
extern void        (*vlang__stats_thread_hook)(VlangStats* s); /* register TLS cleanup on exit */
void vlang__stats_detach(VlangStats* s);

/* ===== Objects ===== */
extern void* (*vlang__retained_alloc_hook)(uint64_t bytes);
void*    vlang__alloc_uninit(const VlangType* type, uint64_t size);
uint64_t vlang__object_size(const VlangHeader* h);  /* header + payload bytes */
void     vlang__free_object(VlangHeader* h);
void     vlang__drop_object(VlangHeader* h);        /* detach weak cells and run drop once */
static inline uint32_t vlang__flags(const VlangHeader* h) { return __atomic_load_n(&h->flags, __ATOMIC_ACQUIRE); }

/* Internal flag: destroy finished on an object left allocated because it was buffered */
#define VLANG_F_DEAD 0x0100u

/* The cycle collector buffers possible cycle roots through this hook (NULL disables buffering).
 * It returns 1 when its buffer is full; vlang_release then calls the full hook after decrementing */
extern int  (*vlang__candidate_hook)(VlangHeader* h);
extern void (*vlang__buffer_full_hook)(void);

/* ===== Panic ===== */
/* Installed by the hosted runtime: write the message, and end the process */
extern void (*vlang__panic_writer)(const char* message);
extern void (*vlang__abort)(void);
void vlang__panic_index(const char* what, int64_t index, int64_t length) __attribute__((noreturn));

/* Index check: out of range stops the program instead of touching other memory */
static inline void check_index(int64_t index, int64_t size, const char* what) {
    if (index < 0 || index >= size) vlang__panic_index(what, index, size);
}

/* ===== Elements described by a VlangType ===== */
static inline void elem_drop(const VlangType* t, void* slot) {
    if (t->drop) t->drop(slot);
    __builtin_memset(slot, 0, (size_t)t->size);
}

static inline void elem_copy(const VlangType* t, void* dst, const void* src) {
    if (t->copy) t->copy(dst, src);
    else __builtin_memcpy(dst, src, (size_t)t->size);
}

/* Two descriptors for a container kind: one with a trace function, used when the element type
 * can be part of a cycle, and one without */
#define CONTAINER_TYPES(prefix, kind_, size_, drop_, trace_, name_)                                           \
    static const VlangType prefix##_traced = {VLANG_ABI_VERSION, kind_, size_, 8, drop_, 0, trace_, name_, 0, 0, 0, 0, {0}}; \
    static const VlangType prefix##_plain  = {VLANG_ABI_VERSION, kind_, size_, 8, drop_, 0, 0, name_, 0, 0, 0, 0, {0}};  \
    static const VlangType* prefix##_for(const VlangType* elem) { return elem->trace ? &prefix##_traced : &prefix##_plain; }

/* ===== Strings ===== */
static inline VlangString* str_of(const void* s) { return (VlangString*)s; }
int      vlang__string_equal(const void* a, const void* b);
uint64_t vlang__string_hash(const void* s);
/* A string with room for `cap` bytes and length 0, holding one reference */
void*    vlang__string_with_capacity(uint64_t cap);
/* Make room for `extra` more bytes in a string the caller owns alone; returns the string to use */
void*    vlang__string_reserve(void* s, uint64_t extra);

/* ===== Blocking hints for the thread pool ===== */
extern void (*vlang_block_begin_hook)(void);
extern void (*vlang_block_end_hook)(void);
#define VLANG_BLOCK_BEGIN() do { if (vlang_block_begin_hook) vlang_block_begin_hook(); } while (0)
#define VLANG_BLOCK_END()   do { if (vlang_block_end_hook) vlang_block_end_hook(); } while (0)

/* Spawned tasks queued or running, kept by the thread pool */
extern int vlang__active_tasks;

/* ===== Formatting buffer (core, vlang_string.c; floats and printing in vlang_fmt.c) ===== */
typedef struct { VlangString* str; } VlangFmt;
void vlang__fmt_pad(VlangFmt* f, const char* text, size_t len, int right, int zero, int32_t width);

#endif /* VLANG_RT_H */
