// Unit tests for per-thread allocation statistics, slab cache, and unshared destroy fast path.
#include "../vlang_rt.h"
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

typedef struct Small {
    uint64_t a;
    uint64_t b;
    void*    weak_out;
} Small;

typedef struct Big {
    uint8_t data[512];
} Big;

static void small_drop_make_weak(void* p) {
    Small* s = (Small*)p;
    if (s->weak_out) {
        *(void**)s->weak_out = vlang_weak_new(s);
    }
}

static const VlangType small_type = {
    VLANG_ABI_VERSION, VLANG_KIND_OBJECT, sizeof(Small), 8, 0, 0, 0, "Small", 0, 0, 0, 0, {0}
};
static const VlangType small_weak_drop_type = {
    VLANG_ABI_VERSION, VLANG_KIND_OBJECT, sizeof(Small), 8, small_drop_make_weak, 0, 0, "SmallWeak", 0, 0, 0, 0, {0}
};
static const VlangType big_type = {
    VLANG_ABI_VERSION, VLANG_KIND_OBJECT, sizeof(Big), 8, 0, 0, 0, "Big", 0, 0, 0, 0, {0}
};

#define N_THREADS 8
#define N_ITEMS   2000

typedef struct WorkerArgs {
    int   id;
    void* handoff[N_ITEMS];
} WorkerArgs;

static void* producer(void* arg) {
    WorkerArgs* w = (WorkerArgs*)arg;
    for (int i = 0; i < N_ITEMS; i++) {
        Small* s = (Small*)vlang_alloc(&small_type, 0);
        assert(s->a == 0 && s->b == 0);
        s->a = (uint64_t)w->id;
        s->b = (uint64_t)i;
        vlang_release(s);

        Big* b = (Big*)vlang_alloc(&big_type, 0);
        assert(b->data[0] == 0 && b->data[511] == 0);
        b->data[0] = (uint8_t)i;
        vlang_release(b);

        Small* h = (i & 1) ? vlang_alloc_retained(&small_type, 0) : vlang_alloc(&small_type, 0);
        h->a = (uint64_t)i;
        w->handoff[i] = h;
        // Trim while other threads use their own free lists. Every handoff
        // must remain readable, including those in the caller's last chunk.
        if ((i & 511) == 511) vlang_trim_slabs();
    }
    return NULL;
}

static void* consumer(void* arg) {
    WorkerArgs* w = (WorkerArgs*)arg;
    for (int i = 0; i < N_ITEMS; i++) {
        Small* h = (Small*)w->handoff[i];
        assert(h->a == (uint64_t)i);
        vlang_release(h);
        w->handoff[i] = NULL;
    }
    return NULL;
}

// Keep the first slot live while trimming, then consume the entire
// remaining range, including classes with a short unusable suffix.
static void test_slab_tails(void) {
    static uint8_t* slots[4096];
    for (size_t size = 16; size <= 256; size += 16) {
        size_t count = (65536 - 32) / size;
        for (size_t i = 0; i < count; ++i) {
            slots[i] = vlang__mem_alloc_raw(size);
            slots[i][0] = (uint8_t)i;
            slots[i][size - 1] = (uint8_t)(i >> 8);
            if (i == 0 || i + 2 == count) assert(vlang_trim_slabs() == 0);
        }
        for (size_t i = 0; i < count; ++i) {
            assert(slots[i][0] == (uint8_t)i && slots[i][size - 1] == (uint8_t)(i >> 8));
            vlang__mem_free(slots[i], size);
        }
        assert(vlang_trim_slabs() == 65536);
    }
}

// Keep one object per 128 while dropping the other band. Every regular
// slab must be releasable, and the retained contents must survive a trim.
static void test_placement(void) {
    Small* values[4096];
    for (int i = 0; i < 4096; i++) {
        values[i] = i % 128 ? vlang_alloc(&small_type, 0) : vlang_alloc_retained(&small_type, 0);
        assert(!values[i]->a && !values[i]->weak_out);
        values[i]->a = (uint64_t)i;
    }
    for (int i = 0; i < 4096; i++) if (i % 128) vlang_release(values[i]);
    assert(vlang_trim_slabs() >= 2 * 65536);
    for (int i = 0; i < 4096; i += 128) {
        assert(values[i]->a == (uint64_t)i);
        vlang_release(values[i]);
    }
    assert(vlang_trim_slabs() == 65536);
    Big* big = vlang_alloc_retained(&big_type, 0);
    assert(!big->data[511]);
    vlang_release(big);
}

int main(void) {
    vlang_runtime_init();
    test_slab_tails();
    test_placement();
    int64_t base_objs = vlang_live_objects();
    int64_t base_bytes = vlang_live_bytes();

    /* 1. Multi-threaded alloc/free + cross-thread handoff + thread exit stats folding */
    static WorkerArgs args[N_THREADS];
    pthread_t prod[N_THREADS], cons[N_THREADS];
    for (int i = 0; i < N_THREADS; i++) {
        args[i].id = i;
        assert(pthread_create(&prod[i], NULL, producer, &args[i]) == 0);
    }
    for (int i = 0; i < N_THREADS; i++) {
        assert(pthread_join(prod[i], NULL) == 0);
    }
    for (int i = 0; i < N_THREADS; i++) {
        assert(pthread_create(&cons[i], NULL, consumer, &args[i]) == 0);
    }
    for (int i = 0; i < N_THREADS; i++) {
        assert(pthread_join(cons[i], NULL) == 0);
    }
    assert(vlang_live_objects() == base_objs);
    assert(vlang_live_bytes() == base_bytes);
    assert(vlang_total_allocs() - vlang_total_freed() == vlang_live_objects());

    // A partial chunk must survive even when all its neighbours are free.
    Small* keep = vlang_alloc(&small_type, 0);
    keep->a = 42;
    uint64_t bytes = vlang_trim_slabs();
    assert(bytes > 0 && keep->a == 42);
    assert(vlang_trim_slabs() == 0);
    vlang_release(keep);
    assert(vlang_trim_slabs() >= 65536);
    assert(vlang_trim_slabs() == 0);
    printf("stats_alloc_test: released %llu bytes after handoff\n", (unsigned long long)bytes);

    /* 2. Weak ref created before unshared release */
    Small* sw = (Small*)vlang_alloc(&small_type, 0);
    void* wc = vlang_weak_new(sw);
    vlang_release(sw);
    assert(vlang_weak_load(wc) == NULL);
    vlang_release(wc);

    /* 3. Destructor creates a weak ref to `this` during unshared destroy fast path */
    void* captured_weak = NULL;
    Small* sd = (Small*)vlang_alloc(&small_weak_drop_type, 0);
    sd->weak_out = &captured_weak;
    vlang_release(sd);
    assert(captured_weak != NULL);
    assert(vlang_weak_load(captured_weak) == NULL);
    vlang_release(captured_weak);

    assert(vlang_live_objects() == base_objs);
    assert(vlang_live_bytes() == base_bytes);
    vlang_runtime_shutdown();
    puts("stats_alloc_test: PASS");
    return 0;
}
