// Fairness test for vlang_rwlock: waiting writers must not starve under continuous readers,
// and waiting readers must get a turn after a writer unlocks.
#include "../vlang_runtime.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define NUM_READERS 6
#define NUM_WRITERS 2

static void* g_lock;
static atomic_int g_stop;
static atomic_long g_reads;
static atomic_long g_writes[NUM_WRITERS];

static void* reader_fn(void* arg) {
    (void)arg;
    long local = 0;
    while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        vlang_rwlock_lock_shared(g_lock);
        local++;
        vlang_rwlock_unlock_shared(g_lock);
    }
    atomic_fetch_add_explicit(&g_reads, local, memory_order_relaxed);
    return NULL;
}

static void* writer_fn(void* arg) {
    int id = (int)(uintptr_t)arg;
    long local = 0;
    while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
        vlang_rwlock_lock(g_lock);
        local++;
        vlang_rwlock_unlock(g_lock);
    }
    atomic_store_explicit(&g_writes[id], local, memory_order_relaxed);
    return NULL;
}

int main(void) {
    vlang_runtime_init();
    g_lock = vlang_rwlock_create(NULL);

    /* Basic try_lock / try_lock_shared checks */
    assert(vlang_rwlock_try_lock_shared(g_lock) == 1);
    assert(vlang_rwlock_try_lock(g_lock) == 0);
    vlang_rwlock_unlock_shared(g_lock);

    assert(vlang_rwlock_try_lock(g_lock) == 1);
    assert(vlang_rwlock_try_lock_shared(g_lock) == 0);
    assert(vlang_rwlock_try_lock(g_lock) == 0);
    vlang_rwlock_unlock(g_lock);

    pthread_t readers[NUM_READERS];
    pthread_t writers[NUM_WRITERS];
    for (int i = 0; i < NUM_READERS; i++) {
        assert(pthread_create(&readers[i], NULL, reader_fn, NULL) == 0);
    }
    for (int i = 0; i < NUM_WRITERS; i++) {
        assert(pthread_create(&writers[i], NULL, writer_fn, (void*)(uintptr_t)i) == 0);
    }

    struct timespec ts = {0, 400000000L};
    nanosleep(&ts, NULL);
    atomic_store_explicit(&g_stop, 1, memory_order_relaxed);

    for (int i = 0; i < NUM_READERS; i++) pthread_join(readers[i], NULL);
    for (int i = 0; i < NUM_WRITERS; i++) pthread_join(writers[i], NULL);

    long reads = atomic_load(&g_reads);
    long w0 = atomic_load(&g_writes[0]);
    long w1 = atomic_load(&g_writes[1]);
    printf("rwlock_fair_test: reads=%ld writes=[%ld, %ld]\n", reads, w0, w1);
    assert(reads > 0);
    assert(w0 > 0);
    assert(w1 > 0);

    vlang_release(g_lock);
    puts("rwlock_fair_test: ok");
    return 0;
}
