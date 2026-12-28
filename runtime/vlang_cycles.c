/*
 * vLang hosted runtime: cycle collector (synchronous trial deletion, Bacon & Rajan 2001).
 *
 * vlang_release offers an object whose count drops but stays above zero, if its type has a trace
 * function. The object is marked BUFFERED and pushed onto the calling thread's candidate buffer;
 * no lock is taken. A collection runs only when no spawned task is queued or running, so it sees
 * every buffer and no count changes while it works. Meanwhile a thread whose buffer fills only
 * frees the candidates that have died (destroy marks them DEAD).
 *
 * Collection: for the candidates, subtract the references their subgraphs hold among themselves
 * (mark gray); what is left at zero is referenced only from inside (white); restore the rest
 * (black). The white objects are held, dropped together, checked for resurrection, and freed.
 */
#include "vlang_rt.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef VLANG_VOS
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#endif

enum { BLACK = 0x00, GRAY = 0x10, WHITE = 0x20, PURPLE = 0x30 };

typedef struct Buffer {
    VlangHeader**  items;
    size_t         len, cap;
    size_t         trigger;   /* length that starts the next collection or purge */
    struct Buffer* next;
} Buffer;

static pthread_mutex_t buffers_lock = PTHREAD_MUTEX_INITIALIZER;
static Buffer* buffers;               /* every thread's buffer; kept after the thread ends */
static __thread Buffer* my_buffer;
static int64_t threshold = 10000;
static int paused, collecting;
static int64_t total_collections;
static pthread_t main_thread;

int vlang__active_tasks;

static uint32_t color(const VlangHeader* h) { return vlang__flags(h) & VLANG_F_COLOR; }

static void set_color(VlangHeader* h, uint32_t c) {
    uint32_t f = vlang__flags(h);
    while (!__atomic_compare_exchange_n(&h->flags, &f, (f & ~VLANG_F_COLOR) | c, 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
}

static void clear_flags(VlangHeader* h, uint32_t bits) { __atomic_and_fetch(&h->flags, ~bits, __ATOMIC_ACQ_REL); }

static void push(Buffer* b, VlangHeader* h) {
    if (b->len == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 256;
        b->items = (VlangHeader**)realloc(b->items, b->cap * sizeof(*b->items));
        if (!b->items) vlang_panic("out of memory");
    }
    b->items[b->len++] = h;
}

static Buffer* thread_buffer(void) {
    if (!my_buffer) {
        Buffer* b = (Buffer*)calloc(1, sizeof(Buffer));
        if (!b) vlang_panic("out of memory");
        b->trigger = (size_t)threshold;
        pthread_mutex_lock(&buffers_lock);
        b->next = buffers;
        buffers = b;
        pthread_mutex_unlock(&buffers_lock);
        my_buffer = b;
    }
    return my_buffer;
}

static int may_collect(void) {
    return !paused && !collecting && __atomic_load_n(&vlang__active_tasks, __ATOMIC_ACQUIRE) == 0
        && pthread_equal(pthread_self(), main_thread);
}

static void collect(void);

/* Free the candidates of this thread's buffer that have died */
static void purge_dead(Buffer* b) {
    size_t left = 0;
    for (size_t i = 0; i < b->len; i++) {
        VlangHeader* h = b->items[i];
        if (__atomic_load_n(&h->flags, __ATOMIC_ACQUIRE) & VLANG_F_DEAD) vlang__free_object(h);
        else b->items[left++] = h;
    }
    b->len = left;
}

static int candidate(VlangHeader* h) {
    uint32_t f = vlang__flags(h);
    do {
        if (f & (VLANG_F_BUFFERED | VLANG_F_DROPPED)) return 0;
    } while (!__atomic_compare_exchange_n(&h->flags, &f, (f & ~VLANG_F_COLOR) | VLANG_F_BUFFERED | PURPLE, 1,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    Buffer* b = thread_buffer();
    push(b, h);
    return b->len >= b->trigger;
}

/* Called by vlang_release once the reference that made the buffer full is gone */
static void buffer_full(void) {
    Buffer* b = thread_buffer();
    if (b->len < b->trigger) return;
    if (may_collect()) collect();
    else purge_dead(b);
    /* Candidates that survive count against the next round, so that it does not start at once */
    b->trigger = b->len + (size_t)threshold;
}

/* ===== Trial deletion (no other thread runs) ===== */

static void trace(VlangHeader* h, VlangVisitFn fn) {
    if (h->type->trace && !(vlang__flags(h) & VLANG_F_DROPPED)) h->type->trace(h + 1, fn, NULL);
}

static int collectable(void* ref) {
    return ref && !(vlang__flags(VLANG_HEADER(ref)) & VLANG_F_IMMORTAL);
}

static void mark_gray(VlangHeader* h);
static void visit_mark_gray(void* ref, void* ctx) {
    (void)ctx;
    if (!collectable(ref)) return;
    VlangHeader* t = VLANG_HEADER(ref);
    t->strong--;
    mark_gray(t);
}
static void mark_gray(VlangHeader* h) {
    if (color(h) == GRAY) return;
    set_color(h, GRAY);
    trace(h, visit_mark_gray);
}

static void scan_black(VlangHeader* h);
static void visit_scan_black(void* ref, void* ctx) {
    (void)ctx;
    if (!collectable(ref)) return;
    VlangHeader* t = VLANG_HEADER(ref);
    t->strong++;
    if (color(t) != BLACK) scan_black(t);
}
static void scan_black(VlangHeader* h) {
    set_color(h, BLACK);
    trace(h, visit_scan_black);
}

static void scan(VlangHeader* h);
static void visit_scan(void* ref, void* ctx) {
    (void)ctx;
    if (collectable(ref)) scan(VLANG_HEADER(ref));
}
static void scan(VlangHeader* h) {
    if (color(h) != GRAY) return;
    if (h->strong > 0) {
        scan_black(h);
    } else {
        set_color(h, WHITE);
        trace(h, visit_scan);
    }
}

static Buffer garbage;

static void collect_white(VlangHeader* h);
static void visit_collect_white(void* ref, void* ctx) {
    (void)ctx;
    if (collectable(ref)) collect_white(VLANG_HEADER(ref));
}
static void collect_white(VlangHeader* h) {
    if (color(h) != WHITE || (vlang__flags(h) & VLANG_F_BUFFERED)) return;
    set_color(h, BLACK);
    push(&garbage, h);
    trace(h, visit_collect_white);
}

static void visit_restore(void* ref, void* ctx) {
    (void)ctx;
    if (collectable(ref)) VLANG_HEADER(ref)->strong++;
}

static void collect(void) {
    collecting = 1;
    Buffer roots = {0};
    pthread_mutex_lock(&buffers_lock);
    for (Buffer* b = buffers; b; b = b->next) {
        for (size_t i = 0; i < b->len; i++) push(&roots, b->items[i]);
        b->len = 0;
    }
    pthread_mutex_unlock(&buffers_lock);

    size_t kept = 0;
    for (size_t i = 0; i < roots.len; i++) {
        VlangHeader* h = roots.items[i];
        uint32_t f = vlang__flags(h);
        if (f & VLANG_F_DEAD) {
            vlang__free_object(h); /* died while buffered */
        } else if (color(h) == PURPLE && h->strong > 0) {
            mark_gray(h);
            roots.items[kept++] = h;
        } else {
            clear_flags(h, VLANG_F_BUFFERED); /* already gray from another candidate */
        }
    }
    for (size_t i = 0; i < kept; i++) scan(roots.items[i]);
    garbage.len = 0;
    for (size_t i = 0; i < kept; i++) {
        clear_flags(roots.items[i], VLANG_F_BUFFERED);
        collect_white(roots.items[i]);
    }
    free(roots.items);

    /* The garbage counts lack the references held inside the garbage: put them back, hold each
     * object, drop them all (which releases those references), check, and let go */
    Buffer dead = garbage;
    garbage = (Buffer){0};
    for (size_t i = 0; i < dead.len; i++) trace(dead.items[i], visit_restore);
    for (size_t i = 0; i < dead.len; i++) dead.items[i]->strong++;
    for (size_t i = 0; i < dead.len; i++) vlang__drop_object(dead.items[i]);
    for (size_t i = 0; i < dead.len; i++) {
        if (dead.items[i]->strong != 1) vlang_panic("an object was stored somewhere by its own destructor");
    }
    for (size_t i = 0; i < dead.len; i++) vlang_release(dead.items[i] + 1);
    free(dead.items);

    total_collections++;
    collecting = 0;
    /* Dropping the garbage may have buffered objects that then died */
    if (my_buffer) purge_dead(my_buffer);
}

void vlang_collect_cycles(void) {
    if (may_collect()) collect();
}

void vlang_pause_cycles(void)  { paused = 1; }
void vlang_resume_cycles(void) { paused = 0; }

int64_t vlang_cycle_threshold(void) { return threshold; }

void vlang_set_cycle_threshold(int64_t candidates) {
    threshold = candidates < 1 ? 1 : candidates;
    if (my_buffer) my_buffer->trigger = my_buffer->len + (size_t)threshold;
}

int64_t vlang_total_collections(void) { return total_collections; }

void vlang_memory_stats(void) {
    fprintf(stderr, "[memory] live objects: %lld, live bytes: %lld, allocated: %lld, freed: %lld, cycle collections: %lld\n",
            (long long)vlang_live_objects(), (long long)vlang_live_bytes(), (long long)vlang_total_allocs(),
            (long long)vlang_total_freed(), (long long)total_collections);
}

/* ===== Hosted setup: segregated TLS slab cache + malloc, panic output, collector ===== */

/* Small objects (up to SLAB_MAX_SIZE bytes, in 16-byte classes) are cut from 64 KiB chunks and
 * cached until a trim. A freed slot goes on its thread's list for that class, and the next
 * allocation of the class takes it. Lists longer than SLAB_CAP move a batch of SLAB_BATCH to a
 * shared pool, where threads short of objects look before cutting a new chunk; a thread that
 * exits leaves its lists there. A program that frees a large structure therefore allocates the
 * next one without calling malloc at all (bench/trees.vl). */
#define SLAB_SIZES    16
#define SLAB_CLASSES  (2 * SLAB_SIZES)  /* regular and retained */
#define SLAB_MAX_SIZE (SLAB_SIZES * 16)
#define SLAB_CAP      8192
#define SLAB_BATCH    4096
#define SLAB_CHUNK    (64 * 1024)

typedef struct TlsHost {
    void*       lists[SLAB_CLASSES];
    uint32_t    counts[SLAB_CLASSES];
    char*       bump[SLAB_CLASSES];     /* the rest of the class's current chunk */
    char*       bump_end[SLAB_CLASSES];
    VlangStats* stats;
} TlsHost;

static pthread_key_t tls_host_key;
static pthread_once_t tls_host_once = PTHREAD_ONCE_INIT;
static __thread TlsHost* tls_host;

/* The shared pool: per class, batches of objects linked through their second word */
// Only the cold trim path needs per-chunk metadata. Counting slots from
// detached batches avoids a shared atomic on each allocation and release.
typedef struct Slab {
    struct Slab* next;
    void* slots;
    uint32_t count;
    uint32_t cls; // immutable, including while another thread trims the slab
    void* tail;
} Slab;

static pthread_mutex_t trim_lock = PTHREAD_MUTEX_INITIALIZER;
static int pool_lock_word;
static void* pool_batches[SLAB_CLASSES];
// The unissued suffix of a slab is a single range. Linking every slot
// would fault in otherwise untouched pages just as we try to release them.
static void* pool_tails[SLAB_CLASSES];

static void pool_lock(void) {
    while (__atomic_exchange_n(&pool_lock_word, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&pool_lock_word, __ATOMIC_RELAXED)) {
        }
    }
}

static void pool_unlock(void) {
    __atomic_store_n(&pool_lock_word, 0, __ATOMIC_RELEASE);
}

/* Hand `head`, a list of objects of class cls, to the pool (its first object carries the link) */
static void pool_put(uint32_t cls, void* head) {
    if (!head) return;
    pool_lock();
    ((void**)head)[1] = pool_batches[cls];
    __atomic_store_n(&pool_batches[cls], head, __ATOMIC_RELAXED);
    pool_unlock();
}

static void* pool_take(uint32_t cls) {
    if (!__atomic_load_n(&pool_batches[cls], __ATOMIC_RELAXED)) return NULL;
    pool_lock();
    void* head = pool_batches[cls];
    if (head) __atomic_store_n(&pool_batches[cls], ((void**)head)[1], __ATOMIC_RELAXED);
    pool_unlock();
    return head;
}

static Slab* slab_of(void* p) {
    return (Slab*)((uintptr_t)p & ~(uintptr_t)(SLAB_CHUNK - 1));
}

static size_t tail_slots(void* p, size_t size) {
    return (SLAB_CHUNK - ((uintptr_t)p & (SLAB_CHUNK - 1))) / size;
}

static void tail_put(uint32_t cls, void* tail) {
    if (!tail) return;
    pool_lock();
    *(void**)tail = pool_tails[cls];
    pool_tails[cls] = tail;
    pool_unlock();
}

static void* tail_take(uint32_t cls) {
    pool_lock();
    void* tail = pool_tails[cls];
    if (tail) pool_tails[cls] = *(void**)tail;
    pool_unlock();
    return tail;
}

static void tls_host_drain(TlsHost* h) {
    for (int i = 0; i < SLAB_CLASSES; i++) {
        if (h->bump[i] != h->bump_end[i]) tail_put(i, h->bump[i]);
        pool_put((uint32_t)i, h->lists[i]);
        h->lists[i] = NULL;
        h->counts[i] = 0;
        h->bump[i] = h->bump_end[i] = NULL;
    }
}

// Only detach the caller's lists and shared batches. An in-use slot or
// even a single free slot cached by a different thread prevents release.
// No other thread touches slab headers. Do not hold the pool lock over free.
uint64_t vlang_trim_slabs(void) {
    if (pthread_mutex_trylock(&trim_lock) != 0) return 0;
    if (tls_host) tls_host_drain(tls_host);
    uint64_t released = 0;
    for (uint32_t i = 0; i < SLAB_CLASSES; ++i) {
        pool_lock();
        void* batches = __atomic_exchange_n(&pool_batches[i], NULL, __ATOMIC_RELAXED);
        void* tails = pool_tails[i];
        pool_tails[i] = NULL;
        pool_unlock();
        Slab* slabs = NULL;
        size_t size = (i % SLAB_SIZES + 1) * 16;
        // Each slab has at most one unissued suffix. Attach it before
        // counting individual slots that other threads returned.
        while (tails) {
            void* tail = tails;
            tails = *(void**)tail;
            Slab* s = slab_of(tail);
            s->tail = tail;
            s->count = tail_slots(tail, size);
            s->next = slabs;
            slabs = s;
        }
        while (batches) {
            void* p = batches;
            batches = ((void**)p)[1];
            while (p) {
                void* next = *(void**)p;
                Slab* s = slab_of(p);
                if (s->count++ == 0) {
                    s->next = slabs;
                    slabs = s;
                }
                *(void**)p = s->slots;
                s->slots = p;
                p = next;
            }
        }
        while (slabs) {
            Slab* s = slabs;
            slabs = s->next;
            if (s->count == (SLAB_CHUNK - sizeof(Slab)) / size) {
                free(s);
                released += SLAB_CHUNK;
            } else {
                void* slots = s->slots;
                void* tail = s->tail;
                s->next = NULL;
                s->slots = NULL;
                s->count = 0;
                s->tail = NULL;
                pool_put(i, slots);
                tail_put(i, tail);
            }
        }
    }
    pthread_mutex_unlock(&trim_lock);
    return released;
}

#ifdef VLANG_VOS
// Sample only on the slow path, once per 4 MiB of slab growth per thread.
// A missing or inaccessible pressure file leaves ordinary allocation intact.
static void trim_under_pressure(void) {
    static __thread unsigned refills;
    if (++refills < 64) return;
    refills = 0;
    int saved = errno;
    int fd = open("/proc/vos/mempressure", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buf[128];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
            buf[n] = 0;
            if (strstr(buf, "level_num=1") || strstr(buf, "level_num=2")) vlang_trim_slabs();
        }
    }
    errno = saved;
}
#endif

static void tls_host_destroy(void* ptr) {
    TlsHost* h = (TlsHost*)ptr;
    if (!h) return;
    tls_host_drain(h);
    if (h->stats) vlang__stats_detach(h->stats);
    tls_host = NULL;
    free(h);
}

static void tls_host_key_init(void) {
    pthread_key_create(&tls_host_key, tls_host_destroy);
}

static TlsHost* get_tls_host(void) {
    TlsHost* h = tls_host;
    if (__builtin_expect(h != NULL, 1)) return h;
    pthread_once(&tls_host_once, tls_host_key_init);
    h = (TlsHost*)calloc(1, sizeof(TlsHost));
    if (!h) return NULL;
    tls_host = h;
    pthread_setspecific(tls_host_key, h);
    return h;
}

/* A new object of class cls when the thread's list is empty: a batch from the pool, else the
 * current chunk, else a new chunk */
static void* __attribute__((noinline)) slab_refill(TlsHost* h, uint32_t cls) {
    void* batch = pool_take(cls);
    if (batch) {
        uint32_t n = 0;
        for (void* p = batch; p; p = *(void**)p) n++;
        h->lists[cls] = *(void**)batch;
        h->counts[cls] = n - 1;
        return batch;
    }
    uint64_t size = (uint64_t)(cls % SLAB_SIZES + 1) * 16;
    if (h->bump[cls] == h->bump_end[cls]) {
        void* tail = tail_take(cls);
        if (!tail) {
#ifdef VLANG_VOS
            trim_under_pressure();
#endif
            void* chunk = NULL;
            if (posix_memalign(&chunk, SLAB_CHUNK, SLAB_CHUNK) != 0) return NULL;
            *(Slab*)chunk = (Slab){.cls = cls};
            tail = (char*)chunk + sizeof(Slab);
        }
        h->bump[cls] = tail;
        h->bump_end[cls] = h->bump[cls] + tail_slots(tail, size) * size;
    }
    void* p = h->bump[cls];
    h->bump[cls] += size;
    return p;
}

static void* alloc_in_band(uint64_t size, uint64_t align, uint32_t band) {
    if (size <= SLAB_MAX_SIZE && align <= 16) {
        uint32_t cls = band + (size ? (uint32_t)((size - 1) >> 4) : 0);
        TlsHost* h = get_tls_host();
        if (__builtin_expect(h != NULL, 1)) {
            void* p = h->lists[cls];
            if (__builtin_expect(p != NULL, 1)) {
                h->lists[cls] = *(void**)p;
                h->counts[cls]--;
                return p;
            }
            p = slab_refill(h, cls);
            if (p) return p;
        }
        return NULL;
    }
    return malloc((size_t)size); /* malloc aligns to 16 bytes on supported hosts */
}

static void* host_alloc(uint64_t size, uint64_t align, void* ctx) {
    (void)ctx;
    return alloc_in_band(size, align, 0);
}

static void* host_alloc_retained(uint64_t size) {
    return alloc_in_band(size, 16, SLAB_SIZES);
}

static void host_free(void* ptr, uint64_t size, void* ctx) {
    (void)ctx;
    if (size <= SLAB_MAX_SIZE) {
        uint32_t cls = slab_of(ptr)->cls;
        TlsHost* h = get_tls_host();
        if (__builtin_expect(h == NULL, 0)) return;  /* out of memory for the thread's lists: kept */
        if (__builtin_expect(h->counts[cls] >= SLAB_CAP, 0)) {
            /* Keep SLAB_CAP - SLAB_BATCH here, give the oldest SLAB_BATCH to the pool */
            void* keep = h->lists[cls];
            void* p = keep;
            for (uint32_t i = 1; i < SLAB_CAP - SLAB_BATCH; i++) p = *(void**)p;
            void* rest = *(void**)p;
            *(void**)p = NULL;
            h->counts[cls] = SLAB_CAP - SLAB_BATCH;
            pool_put(cls, rest);
        }
        *(void**)ptr = h->lists[cls];
        h->lists[cls] = ptr;
        h->counts[cls]++;
        return;
    }
    free(ptr);
}

static VlangStats* stats_alloc_host(void) {
    return (VlangStats*)calloc(1, sizeof(VlangStats));
}

static void stats_free_host(VlangStats* s) {
    free(s);
}

static void stats_thread_host(VlangStats* s) {
    TlsHost* h = get_tls_host();
    if (h) h->stats = s;
}

static void host_panic_writer(const char* message) {
    fflush(stdout);
    fprintf(stderr, "vlang runtime panic: %s\n", message);
}

static void host_abort(void) { abort(); }

void vlang_runtime_init(void) {
    static const VlangAllocator host = {host_alloc, host_free, 0};
    vlang_set_allocator(&host);
    vlang__retained_alloc_hook = host_alloc_retained;
    vlang__stats_alloc_hook = stats_alloc_host;
    vlang__stats_free_hook = stats_free_host;
    vlang__stats_thread_hook = stats_thread_host;
    vlang__panic_writer = host_panic_writer;
    vlang__abort = host_abort;
    main_thread = pthread_self();
    vlang__candidate_hook = candidate;
    vlang__buffer_full_hook = buffer_full;
    const char* cnt = getenv("VLANG_COUNTERS");
    if (cnt && *cnt && *cnt != '0') vlang_counters_enable(1);
}

void vlang__timers_shutdown(void);

void vlang_runtime_shutdown(void) {
    vlang__timers_shutdown(); /* drop timers that have not fired */
    vlang_collect_cycles();
    /* VLANG_LEAK_CHECK=1: report objects still alive after the final collection */
    const char* check = getenv("VLANG_LEAK_CHECK");
    if (check && *check && *check != '0' && vlang_live_objects() > 0) {
        fprintf(stderr, "vlang: %lld objects (%lld bytes) still alive at exit\n",
                (long long)vlang_live_objects(), (long long)vlang_live_bytes());
    }
    vlang_trim_slabs();
}
