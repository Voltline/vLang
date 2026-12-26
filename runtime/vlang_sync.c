/*
 * vLang Runtime — synchronization (hosted)
 *
 * atomic<T>, mutex<T>, rwlock<T>, condvar, once, cancel_token and after(ms).
 * Every one is a reference-counted object, shared by reference like a channel.
 *
 * atomic<T> is only storage: the compiler emits LLVM atomic instructions on its 8-byte payload.
 * mutex<T> and rwlock<T> hold an optional value of type T, reachable only while the calling thread
 * holds the lock (get/set check this and panic otherwise). Locks are not recursive: locking a lock
 * the thread already holds panics instead of deadlocking.
 *
 * Timers (after, cancel_after) run on one background thread. A pending timer counts as an active
 * task, so the cycle collector does not run while the timer thread may release references.
 */
#include "vlang_rt.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

extern int vlang__active_tasks;

/* ===== Common ===== */

static void absolute_deadline(struct timespec* ts, int64_t ms) {
    struct timeval now;
    gettimeofday(&now, NULL);
    int64_t ns = (int64_t)now.tv_usec * 1000 + (ms > 0 ? ms : 0) % 1000 * 1000000;
    ts->tv_sec = now.tv_sec + (ms > 0 ? ms : 0) / 1000 + ns / 1000000000;
    ts->tv_nsec = ns % 1000000000;
}

static void lock_blocking(pthread_mutex_t* m) {
    if (pthread_mutex_trylock(m) == 0) return;
    VLANG_BLOCK_BEGIN();
    pthread_mutex_lock(m);
    VLANG_BLOCK_END();
}

static const VlangType sync_plain_type = {
    VLANG_ABI_VERSION, VLANG_KIND_SYNC, 8, 8, 0, 0, 0, "atomic", 0, 0, 0, 0, {0}};

/* ===== atomic<T> ===== */

void* vlang_atomic_create(void) {
    return vlang_alloc(&sync_plain_type, 0);
}

/* ===== mutex<T> ===== */

/* The holding thread, 0 when free. Read without the lock (to catch relocking), so accessed atomically */
static uintptr_t self_id(void) { return (uintptr_t)pthread_self(); }

typedef struct Mutex {
    pthread_mutex_t  lock;
    uintptr_t        owner;  /* atomic */
    const VlangType* value;  /* descriptor of the protected value, or NULL */
    void*            data;   /* the protected value (separate block, so the object has a fixed size) */
} Mutex;

static int held_by_me(const Mutex* m) {
    return __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self_id();
}

static void set_owner(uintptr_t* owner, uintptr_t value) {
    __atomic_store_n(owner, value, __ATOMIC_RELAXED);
}

static void mutex_drop(void* p) {
    Mutex* m = (Mutex*)p;
    if (m->value) {
        if (m->value->drop) m->value->drop(m->data);
        vlang__mem_free(m->data, m->value->size ? m->value->size : 1);
    }
    pthread_mutex_destroy(&m->lock);
}

static void mutex_trace(void* p, VlangVisitFn visit, void* ctx) {
    Mutex* m = (Mutex*)p;
    if (m->value && m->value->trace) m->value->trace(m->data, visit, ctx);
}

static const VlangType mutex_traced = {VLANG_ABI_VERSION, VLANG_KIND_SYNC, sizeof(Mutex), 8, mutex_drop, 0, mutex_trace, "mutex", 0, 0, 0, 0, {0}};
static const VlangType mutex_plain  = {VLANG_ABI_VERSION, VLANG_KIND_SYNC, sizeof(Mutex), 8, mutex_drop, 0, 0, "mutex", 0, 0, 0, 0, {0}};

/* A value block for `value`, zeroed; never NULL when value is set */
static void* value_block(const VlangType* value) {
    return value ? vlang__mem_alloc(value->size ? value->size : 1) : 0;
}

void* vlang_mutex_create(const VlangType* value) {
    Mutex* m = (Mutex*)vlang_alloc(value && value->trace ? &mutex_traced : &mutex_plain, 0);
    pthread_mutex_init(&m->lock, NULL);
    m->value = value;
    m->data = value_block(value);
    return m;
}

void vlang_mutex_lock(void* p) {
    Mutex* m = (Mutex*)p;
    if (held_by_me(m)) vlang_panic("mutex 已被当前线程持有，不能重复加锁");
    lock_blocking(&m->lock);
    set_owner(&m->owner, self_id());
}

int32_t vlang_mutex_try_lock(void* p) {
    Mutex* m = (Mutex*)p;
    if (held_by_me(m)) return 0;
    if (pthread_mutex_trylock(&m->lock) != 0) return 0;
    set_owner(&m->owner, self_id());
    return 1;
}

void vlang_mutex_unlock(void* p) {
    Mutex* m = (Mutex*)p;
    if (!held_by_me(m)) vlang_panic("mutex 没有被当前线程持有，不能解锁");
    set_owner(&m->owner, 0);
    pthread_mutex_unlock(&m->lock);
}

void* vlang_mutex_value(void* p) {
    Mutex* m = (Mutex*)p;
    if (!held_by_me(m)) vlang_panic("访问 mutex 保护的值之前必须先 lock()");
    return m->data;
}

/* ===== rwlock<T> ===== */

typedef struct RwLock {
    pthread_mutex_t  mu;
    pthread_cond_t   r_cv;
    pthread_cond_t   w_cv;
    int              readers;          /* active readers */
    int              writer_active;    /* 1 while a writer holds the lock */
    int              waiting_writers;  /* writers blocked in lock() */
    int              waiting_readers;  /* readers blocked in lock_shared() */
    int              reader_grant;     /* waiting readers granted one turn after a writer unlocks */
    uintptr_t        writer;           /* atomic: the thread holding the write lock, 0 when none */
    const VlangType* value;
    void*            data;
} RwLock;

/* Read locks this thread holds, to check get() and catch upgrades that would deadlock */
#define MAX_READ_LOCKS 32
static __thread RwLock* my_reads[MAX_READ_LOCKS];
static __thread int     my_read_count;

static int read_index(const RwLock* l) {
    for (int i = 0; i < my_read_count; i++) if (my_reads[i] == l) return i;
    return -1;
}

static int written_by_me(const RwLock* l) {
    return __atomic_load_n(&l->writer, __ATOMIC_RELAXED) == self_id();
}

static void rwlock_drop(void* p) {
    RwLock* l = (RwLock*)p;
    if (l->value) {
        if (l->value->drop) l->value->drop(l->data);
        vlang__mem_free(l->data, l->value->size ? l->value->size : 1);
    }
    pthread_cond_destroy(&l->r_cv);
    pthread_cond_destroy(&l->w_cv);
    pthread_mutex_destroy(&l->mu);
}

static void rwlock_trace(void* p, VlangVisitFn visit, void* ctx) {
    RwLock* l = (RwLock*)p;
    if (l->value && l->value->trace) l->value->trace(l->data, visit, ctx);
}

static const VlangType rwlock_traced = {VLANG_ABI_VERSION, VLANG_KIND_SYNC, sizeof(RwLock), 8, rwlock_drop, 0, rwlock_trace, "rwlock", 0, 0, 0, 0, {0}};
static const VlangType rwlock_plain  = {VLANG_ABI_VERSION, VLANG_KIND_SYNC, sizeof(RwLock), 8, rwlock_drop, 0, 0, "rwlock", 0, 0, 0, 0, {0}};

void* vlang_rwlock_create(const VlangType* value) {
    RwLock* l = (RwLock*)vlang_alloc(value && value->trace ? &rwlock_traced : &rwlock_plain, 0);
    pthread_mutex_init(&l->mu, NULL);
    pthread_cond_init(&l->r_cv, NULL);
    pthread_cond_init(&l->w_cv, NULL);
    l->readers = 0;
    l->writer_active = 0;
    l->waiting_writers = 0;
    l->waiting_readers = 0;
    l->reader_grant = 0;
    l->writer = 0;
    l->value = value;
    l->data = value_block(value);
    return l;
}

void vlang_rwlock_lock(void* p) {
    RwLock* l = (RwLock*)p;
    if (written_by_me(l)) vlang_panic("rwlock 已被当前线程持有写锁，不能重复加锁");
    if (read_index(l) >= 0) vlang_panic("持有 rwlock 读锁时不能再加写锁（会死锁）；请先 unlock_shared()");
    pthread_mutex_lock(&l->mu);
    if (l->writer_active || l->readers > 0 || l->reader_grant > 0) {
        l->waiting_writers++;
        VLANG_BLOCK_BEGIN();
        while (l->writer_active || l->readers > 0 || l->reader_grant > 0) {
            pthread_cond_wait(&l->w_cv, &l->mu);
        }
        VLANG_BLOCK_END();
        l->waiting_writers--;
    }
    l->writer_active = 1;
    pthread_mutex_unlock(&l->mu);
    set_owner(&l->writer, self_id());
}

int32_t vlang_rwlock_try_lock(void* p) {
    RwLock* l = (RwLock*)p;
    if (written_by_me(l) || read_index(l) >= 0) return 0;
    pthread_mutex_lock(&l->mu);
    if (l->writer_active || l->readers > 0 || l->reader_grant > 0) {
        pthread_mutex_unlock(&l->mu);
        return 0;
    }
    l->writer_active = 1;
    pthread_mutex_unlock(&l->mu);
    set_owner(&l->writer, self_id());
    return 1;
}

void vlang_rwlock_unlock(void* p) {
    RwLock* l = (RwLock*)p;
    if (!written_by_me(l)) vlang_panic("rwlock 的写锁没有被当前线程持有，不能 unlock()");
    set_owner(&l->writer, 0);
    pthread_mutex_lock(&l->mu);
    l->writer_active = 0;
    if (l->waiting_readers > 0) {
        l->reader_grant = l->waiting_readers;
        pthread_cond_broadcast(&l->r_cv);
    } else if (l->waiting_writers > 0) {
        pthread_cond_signal(&l->w_cv);
    }
    pthread_mutex_unlock(&l->mu);
}

static void remember_read(RwLock* l) {
    if (my_read_count == MAX_READ_LOCKS) vlang_panic("同时持有的 rwlock 读锁过多");
    my_reads[my_read_count++] = l;
}

void vlang_rwlock_lock_shared(void* p) {
    RwLock* l = (RwLock*)p;
    if (written_by_me(l)) vlang_panic("持有 rwlock 写锁时不能再加读锁（会死锁）");
    if (read_index(l) >= 0) vlang_panic("rwlock 读锁已被当前线程持有，不能重复加锁");
    pthread_mutex_lock(&l->mu);
    if (l->writer_active || l->waiting_writers > 0) {
        l->waiting_readers++;
        VLANG_BLOCK_BEGIN();
        while (l->writer_active || (l->waiting_writers > 0 && l->reader_grant == 0)) {
            pthread_cond_wait(&l->r_cv, &l->mu);
        }
        VLANG_BLOCK_END();
        l->waiting_readers--;
        if (l->reader_grant > 0) l->reader_grant--;
    }
    l->readers++;
    pthread_mutex_unlock(&l->mu);
    remember_read(l);
}

int32_t vlang_rwlock_try_lock_shared(void* p) {
    RwLock* l = (RwLock*)p;
    if (written_by_me(l) || read_index(l) >= 0) return 0;
    pthread_mutex_lock(&l->mu);
    if (l->writer_active || l->waiting_writers > 0) {
        pthread_mutex_unlock(&l->mu);
        return 0;
    }
    l->readers++;
    pthread_mutex_unlock(&l->mu);
    remember_read(l);
    return 1;
}

void vlang_rwlock_unlock_shared(void* p) {
    RwLock* l = (RwLock*)p;
    int i = read_index(l);
    if (i < 0) vlang_panic("rwlock 的读锁没有被当前线程持有，不能 unlock_shared()");
    my_reads[i] = my_reads[--my_read_count];
    pthread_mutex_lock(&l->mu);
    l->readers--;
    if (l->readers == 0 && l->reader_grant == 0 && l->waiting_writers > 0) {
        pthread_cond_signal(&l->w_cv);
    }
    pthread_mutex_unlock(&l->mu);
}

void* vlang_rwlock_value(void* p, int32_t write) {
    RwLock* l = (RwLock*)p;
    if (written_by_me(l)) return l->data;
    if (write) vlang_panic("修改 rwlock 保护的值之前必须先 lock()");
    if (read_index(l) < 0) vlang_panic("访问 rwlock 保护的值之前必须先 lock() 或 lock_shared()");
    return l->data;
}

/* ===== condvar ===== */

typedef struct CondVar {
    pthread_cond_t cond;
} CondVar;

static void condvar_drop(void* p) { pthread_cond_destroy(&((CondVar*)p)->cond); }
static const VlangType condvar_type = {VLANG_ABI_VERSION, VLANG_KIND_SYNC, sizeof(CondVar), 8, condvar_drop, 0, 0, "condvar", 0, 0, 0, 0, {0}};

void* vlang_condvar_create(void) {
    CondVar* cv = (CondVar*)vlang_alloc(&condvar_type, 0);
    pthread_cond_init(&cv->cond, NULL);
    return cv;
}

static int condvar_wait(CondVar* cv, Mutex* m, int64_t ms, int timed) {
    if (!held_by_me(m)) vlang_panic("condvar.wait 需要当前线程先持有传入的 mutex");
    set_owner(&m->owner, 0);
    int rc = 0;
    VLANG_BLOCK_BEGIN();
    if (timed) {
        struct timespec ts;
        absolute_deadline(&ts, ms);
        rc = pthread_cond_timedwait(&cv->cond, &m->lock, &ts);
    } else {
        pthread_cond_wait(&cv->cond, &m->lock);
    }
    VLANG_BLOCK_END();
    set_owner(&m->owner, self_id());
    return rc != ETIMEDOUT;
}

void vlang_condvar_wait(void* cv, void* m) { condvar_wait((CondVar*)cv, (Mutex*)m, 0, 0); }
int32_t vlang_condvar_wait_for(void* cv, void* m, int64_t ms) { return condvar_wait((CondVar*)cv, (Mutex*)m, ms, 1); }
void vlang_condvar_notify_one(void* cv) { pthread_cond_signal(&((CondVar*)cv)->cond); }
void vlang_condvar_notify_all(void* cv) { pthread_cond_broadcast(&((CondVar*)cv)->cond); }

/* ===== once ===== */

enum { ONCE_NEW = 0, ONCE_RUNNING = 1, ONCE_DONE = 2 };

typedef struct Once {
    int             state;  /* atomic */
    pthread_t       runner;
    pthread_mutex_t lock;
    pthread_cond_t  done;
} Once;

static void once_drop(void* p) {
    Once* o = (Once*)p;
    pthread_mutex_destroy(&o->lock);
    pthread_cond_destroy(&o->done);
}
static const VlangType once_type = {VLANG_ABI_VERSION, VLANG_KIND_SYNC, sizeof(Once), 8, once_drop, 0, 0, "once", 0, 0, 0, 0, {0}};

void* vlang_once_create(void) {
    Once* o = (Once*)vlang_alloc(&once_type, 0);
    pthread_mutex_init(&o->lock, NULL);
    pthread_cond_init(&o->done, NULL);
    return o;
}

/* 1: the caller runs the body, then calls vlang_once_end. 0: the body has already run */
int32_t vlang_once_begin(void* p) {
    Once* o = (Once*)p;
    if (__atomic_load_n(&o->state, __ATOMIC_ACQUIRE) == ONCE_DONE) return 0;
    pthread_mutex_lock(&o->lock);
    if (o->state == ONCE_NEW) {
        o->runner = pthread_self();
        __atomic_store_n(&o->state, ONCE_RUNNING, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&o->lock);
        return 1;
    }
    if (o->state == ONCE_RUNNING && pthread_equal(o->runner, pthread_self())) {
        pthread_mutex_unlock(&o->lock);
        vlang_panic("once.call 在自己的函数体里再次调用了同一个 once");
    }
    if (o->state == ONCE_RUNNING) {
        VLANG_BLOCK_BEGIN();
        while (o->state == ONCE_RUNNING) pthread_cond_wait(&o->done, &o->lock);
        VLANG_BLOCK_END();
    }
    pthread_mutex_unlock(&o->lock);
    return 0;
}

void vlang_once_end(void* p) {
    Once* o = (Once*)p;
    pthread_mutex_lock(&o->lock);
    __atomic_store_n(&o->state, ONCE_DONE, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&o->done);
    pthread_mutex_unlock(&o->lock);
}

int32_t vlang_once_done(void* p) {
    return __atomic_load_n(&((Once*)p)->state, __ATOMIC_ACQUIRE) == ONCE_DONE;
}

/* ===== Timers ===== */

enum { TIMER_SEND = 0, TIMER_CANCEL = 1 };

typedef struct Timer {
    int64_t deadline;  /* CLOCK_MONOTONIC, ms */
    void*   target;    /* channel or cancel_token, holding one reference */
    int     action;
} Timer;

static pthread_mutex_t timers_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  timers_changed = PTHREAD_COND_INITIALIZER;
static Timer*          timers;  /* binary min-heap by deadline */
static int             timer_count, timer_cap;
static int             timers_started, timers_stopping;
static pthread_t       timer_thread;

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void heap_push(Timer t) {
    if (timer_count == timer_cap) {
        timer_cap = timer_cap ? timer_cap * 2 : 16;
        timers = (Timer*)realloc(timers, (size_t)timer_cap * sizeof(Timer));
        if (!timers) vlang_panic("out of memory");
    }
    int i = timer_count++;
    while (i > 0 && timers[(i - 1) / 2].deadline > t.deadline) {
        timers[i] = timers[(i - 1) / 2];
        i = (i - 1) / 2;
    }
    timers[i] = t;
}

static Timer heap_pop(void) {
    Timer top = timers[0];
    Timer last = timers[--timer_count];
    int i = 0;
    for (;;) {
        int c = 2 * i + 1;
        if (c >= timer_count) break;
        if (c + 1 < timer_count && timers[c + 1].deadline < timers[c].deadline) c++;
        if (timers[c].deadline >= last.deadline) break;
        timers[i] = timers[c];
        i = c;
    }
    if (timer_count > 0) timers[i] = last;
    return top;
}

void vlang_cancel_cancel(void* token);

static void fire(Timer t) {
    if (t.action == TIMER_SEND) {
        uint8_t value = 1;
        vlang_channel_try_send(t.target, &value);
        vlang_channel_close(t.target);
    } else {
        vlang_cancel_cancel(t.target);
    }
    vlang_release(t.target);
    __atomic_sub_fetch(&vlang__active_tasks, 1, __ATOMIC_RELEASE);
}

static void* timer_main(void* arg) {
    (void)arg;
    pthread_mutex_lock(&timers_lock);
    while (!timers_stopping) {
        if (timer_count == 0) {
            pthread_cond_wait(&timers_changed, &timers_lock);
            continue;
        }
        int64_t wait = timers[0].deadline - now_ms();
        if (wait > 0) {
            struct timespec ts;
            absolute_deadline(&ts, wait);
            pthread_cond_timedwait(&timers_changed, &timers_lock, &ts);
            continue;
        }
        Timer t = heap_pop();
        pthread_mutex_unlock(&timers_lock);
        fire(t);
        pthread_mutex_lock(&timers_lock);
    }
    pthread_mutex_unlock(&timers_lock);
    return NULL;
}

static void schedule(void* target, int64_t ms, int action) {
    vlang_retain(target);
    __atomic_add_fetch(&vlang__active_tasks, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_lock(&timers_lock);
    if (!timers_started) {
        if (pthread_create(&timer_thread, NULL, timer_main, NULL) != 0) vlang_panic("无法创建计时器线程");
        timers_started = 1;
    }
    heap_push((Timer){ now_ms() + (ms > 0 ? ms : 0), target, action });
    pthread_cond_signal(&timers_changed);
    pthread_mutex_unlock(&timers_lock);
}

/* Stop the timer thread and drop the timers that have not fired (at program exit) */
void vlang__timers_shutdown(void) {
    pthread_mutex_lock(&timers_lock);
    if (!timers_started) {
        pthread_mutex_unlock(&timers_lock);
        return;
    }
    timers_stopping = 1;
    pthread_cond_signal(&timers_changed);
    pthread_mutex_unlock(&timers_lock);
    pthread_join(timer_thread, NULL);
    while (timer_count > 0) {
        Timer t = heap_pop();
        vlang_release(t.target);
        __atomic_sub_fetch(&vlang__active_tasks, 1, __ATOMIC_RELEASE);
    }
    free(timers);
    timers = NULL;
    timer_cap = 0;
    timers_started = timers_stopping = 0;
}

void* vlang_after(int64_t ms) {
    void* ch = vlang_channel_create(&vlang_type_plain1, 1);
    schedule(ch, ms, TIMER_SEND);
    return ch;
}

/* ===== cancel_token ===== */

typedef struct CancelToken {
    int   cancelled;  /* atomic */
    void* done;       /* channel<bool>, closed on cancel */
} CancelToken;

static void cancel_drop(void* p) { vlang_release(((CancelToken*)p)->done); }
static const VlangType cancel_type = {VLANG_ABI_VERSION, VLANG_KIND_SYNC, sizeof(CancelToken), 8, cancel_drop, 0, 0, "cancel_token", 0, 0, 0, 0, {0}};

void* vlang_cancel_create(void) {
    CancelToken* c = (CancelToken*)vlang_alloc(&cancel_type, 0);
    c->done = vlang_channel_create(&vlang_type_plain1, 0);
    return c;
}

void vlang_cancel_cancel(void* p) {
    CancelToken* c = (CancelToken*)p;
    int expected = 0;
    if (__atomic_compare_exchange_n(&c->cancelled, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        vlang_channel_close(c->done);
    }
}

int32_t vlang_cancel_cancelled(void* p) {
    return __atomic_load_n(&((CancelToken*)p)->cancelled, __ATOMIC_ACQUIRE);
}

void* vlang_cancel_done(void* p) {
    void* ch = ((CancelToken*)p)->done;
    vlang_retain(ch);
    return ch;
}

void vlang_cancel_after(void* p, int64_t ms) {
    schedule(p, ms, TIMER_CANCEL);
}
