/*
 * vLang Runtime — Thread Pool (goroutine-like spawn support)
 *
 * 工作线程池，通过任务队列调度 spawn 块。
 * 线程按需创建：未阻塞的线程数以 CPU 核心数为上限；当任务阻塞在 channel、
 * sleep 或网络调用上时会补充线程，否则阻塞的任务占满线程池后，
 * 能够唤醒它们的任务将永远得不到执行。
 * 一直不阻塞的任务（忙等、计算、文件读写）也会占满线程：监视线程发现队首任务
 * 排队超过 STARVE_NS 而没有空闲线程时再补一个线程（不受 CPU 数限制），
 * 保证每个任务最终都能运行，例如去设置忙等任务所等标志的那个任务。
 * 主线程在程序退出前等待所有未完成的任务。
 *
 * vOS（以 -DVLANG_VOS 编译）上线程池交给内核的 workqueue（vOS docs/workqueue.md）管理：
 * 工作线程在 workqueue 上注册并停靠，内核看得到它们在任何系统调用里的阻塞（文件、port、
 * futex，不只是运行时标注过的那几种），阻塞时直接唤醒停靠的线程补位；有任务排队时监视线程
 * 等内核的阻塞事件而不是定时轮询，没有停靠线程可唤醒就立即补线程。
 * 任务还带着 spawn 它的线程的 QoS 类别，工作线程执行前切换到该类别（vOS docs/qos.md）。
 *
 * 工作窃取：工作线程 spawn 的任务（QoS 与它当前的类别相同时）压进它自己的双端队列（Chase–Lev），
 * 不碰全局锁；它先做自己队列里最新的任务，空了再去全局队列，再去偷别的工作线程队列里最老的任务。
 * 从池外提交的任务和 QoS 不同的任务仍进全局的分档队列。监视线程也看各自队列里积压的任务。
 *
 * job：只执行一次的任务对象（job { ... }、Executor.submit）。std.set_default_executor 换掉默认执行器后，
 * spawn 和 parallel_* 的帮手任务都包成 job 交给它。
 */
#ifdef VLANG_VOS
#define _DEFAULT_SOURCE 1 /* syscall() */
#endif
#include "vlang_rt.h"
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>

#ifdef VLANG_VOS
#include <sys/syscall.h>
#define VOS_WQ_CREATE   509
#define VOS_WQ_CTL      510
#define VOS_WQ_WAIT     511
#define VOS_QOS_SET     512
#define VOS_QOS_GET     513
#define WQ_CLOEXEC        0x2
#define WQ_CTL_REGISTER   1
#define WQ_CTL_WAKE       4
#define WQ_WAIT_PARK      0x4
#define WQ_WAIT_EVENT     0x8
#define WQ_EV_BLOCK       0x1U
struct vos_wq_event {
    unsigned reason, running, blocked, parked, target, registered;
    unsigned long long block_seq, wake_seq;
};
static int wq_fd = -1;                /* 内核 workqueue；-1 表示没有（退回通用实现） */
static __thread int registered;
static int fallback_idle; /* protected by pool->mutex */
static __thread int worker_qos = -1;  /* 工作线程当前的 QoS 类别（-1：未知） */
#endif

#define STARVE_NS   10000000LL /* 队首任务等这么久就补线程 */
#define MAX_THREADS 1024        /* 监视线程补线程的上限 */

static long long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* ===== 任务节点 ===== */
typedef struct Task {
    void (*fn)(void*);
    void* arg;
    struct Task* next;
    long long queued_at; /* 入队时刻（CLOCK_MONOTONIC，纳秒） */
    int qos;             /* vOS：spawn 它的线程所请求的 QoS 类别 */
} Task;

/* ===== 工作线程自己的双端队列（Chase–Lev，Lê 等 2013 年的 C11 写法） =====
 * 只有所有者在底部压入、弹出；别的线程从顶部偷。扩容时旧数组不释放（偷的线程可能还在读），
 * 关闭线程池时一起释放。 */
typedef struct DequeArray {
    int64_t size;             /* 2 的幂 */
    struct DequeArray* older; /* 扩容前的数组 */
    struct Task* slots[];
} DequeArray;

typedef struct Deque {
    int64_t top;    /* 原子 */
    int64_t bottom; /* 原子 */
    DequeArray* array;
    int qos;        /* 所有者当前的 QoS 类别（vOS），压入时比较 */
} Deque;

static DequeArray* deque_array(int64_t size, DequeArray* older) {
    DequeArray* a = (DequeArray*)calloc(1, sizeof(DequeArray) + (size_t)size * sizeof(struct Task*));
    if (!a) vlang_panic("cannot allocate task deque");
    a->size = size;
    a->older = older;
    return a;
}

static void deque_push(Deque* d, struct Task* t) {
    int64_t b = __atomic_load_n(&d->bottom, __ATOMIC_RELAXED);
    int64_t top = __atomic_load_n(&d->top, __ATOMIC_ACQUIRE);
    DequeArray* a = __atomic_load_n(&d->array, __ATOMIC_RELAXED);
    if (b - top > a->size - 1) {
        DequeArray* bigger = deque_array(a->size * 2, a);
        for (int64_t i = top; i < b; ++i) bigger->slots[i & (bigger->size - 1)] = a->slots[i & (a->size - 1)];
        __atomic_store_n(&d->array, bigger, __ATOMIC_RELEASE);
        a = bigger;
    }
    __atomic_store_n(&a->slots[b & (a->size - 1)], t, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&d->bottom, b + 1, __ATOMIC_RELAXED);
}

static struct Task* deque_take(Deque* d) {
    int64_t b = __atomic_load_n(&d->bottom, __ATOMIC_RELAXED) - 1;
    DequeArray* a = __atomic_load_n(&d->array, __ATOMIC_RELAXED);
    __atomic_store_n(&d->bottom, b, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int64_t t = __atomic_load_n(&d->top, __ATOMIC_RELAXED);
    struct Task* x = NULL;
    if (t <= b) {
        x = __atomic_load_n(&a->slots[b & (a->size - 1)], __ATOMIC_RELAXED);
        if (t == b) {
            if (!__atomic_compare_exchange_n(&d->top, &t, t + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) x = NULL;
            __atomic_store_n(&d->bottom, b + 1, __ATOMIC_RELAXED);
        }
    } else {
        __atomic_store_n(&d->bottom, b + 1, __ATOMIC_RELAXED);
    }
    return x;
}

static struct Task* deque_steal(Deque* d) {
    int64_t t = __atomic_load_n(&d->top, __ATOMIC_ACQUIRE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int64_t b = __atomic_load_n(&d->bottom, __ATOMIC_ACQUIRE);
    if (t >= b) return NULL;
    DequeArray* a = __atomic_load_n(&d->array, __ATOMIC_ACQUIRE);
    struct Task* x = __atomic_load_n(&a->slots[t & (a->size - 1)], __ATOMIC_RELAXED);
    if (!__atomic_compare_exchange_n(&d->top, &t, t + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return NULL;
    return x;
}

static int deque_empty(Deque* d) {
    return __atomic_load_n(&d->top, __ATOMIC_ACQUIRE) >= __atomic_load_n(&d->bottom, __ATOMIC_ACQUIRE);
}

/* vOS classes 1..5, with 0 (unspecified) in the default band. */
#define QOS_BANDS 5
typedef struct { Task *head, *tail; } TaskQueue;

/* ===== 线程池 ===== */
typedef struct {
    pthread_t*      threads;
    int             num_threads;
    int             cap_threads;
    int             max_running;   /* 未阻塞线程数上限（CPU 核心数，至少 2） */
    int             idle;          /* 正在等待任务的线程数 */
    int             blocked;       /* 正在执行阻塞操作的线程数 */
    int             queued;        /* 队列中的任务数 */
    TaskQueue       queues[QOS_BANDS];
    long long       last_rescue;
    pthread_mutex_t mutex;
    pthread_cond_t  has_task;      /* 有新任务可取 */
    pthread_cond_t  all_done;      /* 所有任务完成 */
    int             shutdown;
    int             active_tasks;  /* 正在执行 + 队列中的任务数 */
    pthread_t       monitor;       /* 防饿死的监视线程 */
    int             monitor_started;
    pthread_cond_t  monitor_wake;  /* 队列由空变为非空，或关闭 */
    Deque*          deques[MAX_THREADS]; /* 第 i 个工作线程的双端队列（线程退出后保留） */
    int             num_deques;    /* 原子：已登记的双端队列数 */
    int             local_pending; /* 原子：各双端队列里还没开始的任务数 */
    int             idle_atomic;   /* 原子：idle 的副本，压入本地队列时不拿锁读 */
    long long       starve_since;  /* 监视线程：本地队列有积压且没有空闲线程的起始时刻 */
} ThreadPool;

void (*vlang_block_begin_hook)(void) = NULL;
void (*vlang_block_end_hook)(void)   = NULL;

static ThreadPool* pool = NULL;
static __thread int is_worker = 0;
static __thread Deque* my_deque = NULL;

static void* worker_main(void* arg);

/* FIFO within a band. Once the oldest head reaches the starvation
 * deadline, let it run even under a continuous stream of UI tasks. */
static TaskQueue* pick_queue(ThreadPool* p, long long now) {
    TaskQueue *highest = NULL, *oldest = NULL;
    if (!p->queued) return NULL;
    for (int i = 0; i < QOS_BANDS; ++i) {
        TaskQueue* q = &p->queues[i];
        if (!q->head) continue;
        highest = q;
        if (!oldest || q->head->queued_at < oldest->head->queued_at) oldest = q;
    }
    return oldest && now - oldest->head->queued_at >= STARVE_NS ? oldest : highest;
}

static void enqueue_task(ThreadPool* p, Task* task) {
    int band = task->qos >= 1 && task->qos <= QOS_BANDS ? task->qos - 1 : 2;
    TaskQueue* q = &p->queues[band];
    if (q->tail) q->tail->next = task;
    else q->head = task;
    q->tail = task;
    p->queued++;
}

/* 增加一个工作线程（须持有 pool->mutex） */
static void add_thread(void) {
    if (pool->num_threads == pool->cap_threads) {
        int cap = pool->cap_threads ? pool->cap_threads * 2 : 16;
        pthread_t* threads = (pthread_t*)realloc(pool->threads, (size_t)cap * sizeof(pthread_t));
        if (!threads) return;
        pool->threads     = threads;
        pool->cap_threads = cap;
    }
    if (pthread_create(&pool->threads[pool->num_threads], NULL, worker_main, NULL) == 0) {
        pool->num_threads++;
    } else if (pool->num_threads == 0) {
        fprintf(stderr, "vlang runtime panic: cannot create worker thread\n");
        abort();
    }
    /* 其余情况：达到系统线程上限，任务留在队列中等待现有线程 */
}

/* 有任务无人领取且仍有运行名额时，增加一个工作线程（须持有 pool->mutex） */
static void maybe_grow(void) {
    if (pool->queued + __atomic_load_n(&pool->local_pending, __ATOMIC_ACQUIRE) <= pool->idle) return;
    if (pool->num_threads - pool->blocked >= pool->max_running) return;
    add_thread();
}

/* 监视线程：队首任务饿着（排队超过 STARVE_NS 且没有空闲线程）就补线程 */
static void* monitor_main(void* arg) {
    (void)arg;
    pthread_mutex_lock(&pool->mutex);
    while (!pool->shutdown) {
        const int local = __atomic_load_n(&pool->local_pending, __ATOMIC_ACQUIRE);
        if (!pool->queued && !local) {
            pool->starve_since = 0;
            pthread_cond_wait(&pool->monitor_wake, &pool->mutex);
            continue;
        }
        long long now = now_ns();
        /* 本地队列里的任务没有入队时刻：积压且没有空闲线程持续 STARVE_NS 就算饿着 */
        int local_starving = 0;
        if (local && pool->idle == 0) {
            if (!pool->starve_since) pool->starve_since = now;
            else if (now - pool->starve_since >= STARVE_NS) local_starving = 1;
        } else {
            pool->starve_since = 0;
        }
        TaskQueue* head = pick_queue(pool, now);
        if (pool->idle == 0 && pool->num_threads < MAX_THREADS &&
            now - pool->last_rescue >= STARVE_NS &&
            (local_starving || (head && now - head->head->queued_at >= STARVE_NS))) {
            add_thread();
            pool->last_rescue = now; /* 给新线程时间取走它 */
            pool->starve_since = 0;
        }
        pthread_mutex_unlock(&pool->mutex);
#ifdef VLANG_VOS
        if (wq_fd >= 0) {
            /* 有任务排队：等内核报告工作线程阻塞（最多 STARVE_NS / 2），阻塞且没有停靠的线程
             * 可唤醒、运行中的线程又不足 CPU 数时立即补一个 */
            struct vos_wq_event ev;
            if (syscall(VOS_WQ_WAIT, wq_fd, &ev, WQ_WAIT_EVENT, (unsigned long long)(STARVE_NS / 2)) == 0 &&
                (ev.reason & WQ_EV_BLOCK)) {
                pthread_mutex_lock(&pool->mutex);
                if (pool->queued > pool->idle && ev.parked == 0 && (int)ev.running < pool->max_running &&
                    pool->num_threads < MAX_THREADS) {
                    add_thread();
                }
                continue;
            }
            pthread_mutex_lock(&pool->mutex);
            continue;
        }
#endif
        struct timespec nap = {0, STARVE_NS / 2};
        nanosleep(&nap, NULL);
        pthread_mutex_lock(&pool->mutex);
    }
    pthread_mutex_unlock(&pool->mutex);
    return NULL;
}

/* 空闲的工作线程等待新任务（须持有 pool->mutex，返回时仍持有） */
static void wait_for_task(void) {
#ifdef VLANG_VOS
    if (registered) {
        /* 停靠在 workqueue 上：spawn 发 WQ_CTL_WAKE，内核在别的工作线程阻塞时也会唤醒它。
         * 解锁后才发出的唤醒留在内核里（work credit），不会丢 */
        pthread_mutex_unlock(&pool->mutex);
        syscall(VOS_WQ_WAIT, wq_fd, (void*)0, WQ_WAIT_PARK, 0ULL);
        pthread_mutex_lock(&pool->mutex);
        return;
    }
    fallback_idle++;
#endif
    pthread_cond_wait(&pool->has_task, &pool->mutex);
#ifdef VLANG_VOS
    fallback_idle--;
#endif
}

/* 唤醒 n 个空闲的工作线程（须持有 pool->mutex） */
static void wake_workers(int n) {
#ifdef VLANG_VOS
    if (wq_fd >= 0) {
        // The system-wide registration table can fill up. Those workers
        // sleep on the condition variable, including during shutdown.
        int parked = pool->idle - fallback_idle;
        int wake = n < parked ? n : parked;
        if (wake > 0) syscall(VOS_WQ_CTL, wq_fd, WQ_CTL_WAKE, (unsigned long)wake);
        n -= wake;
        if (!n || !fallback_idle) return;
    }
#endif
    if (n == 1) {
        pthread_cond_signal(&pool->has_task);
    } else {
        pthread_cond_broadcast(&pool->has_task);
    }
}

/* ===== 阻塞提示（由 channel / sleep / net 调用） ===== */
static void on_block_begin(void) {
    if (!is_worker) return;
    pthread_mutex_lock(&pool->mutex);
    pool->blocked++;
    maybe_grow();
    pthread_mutex_unlock(&pool->mutex);
}

static void on_block_end(void) {
    if (!is_worker) return;
    pthread_mutex_lock(&pool->mutex);
    pool->blocked--;
    pthread_mutex_unlock(&pool->mutex);
}

/* ===== 工作线程主循环 ===== */
/* 从别的工作线程的双端队列里偷一个任务（从随机位置开始转一圈） */
static Task* steal_task(void) {
    const int n = __atomic_load_n(&pool->num_deques, __ATOMIC_ACQUIRE);
    if (n <= 1) return NULL;
    static __thread unsigned seed;
    if (!seed) seed = (unsigned)(uintptr_t)&seed | 1u;
    seed = seed * 1103515245u + 12345u;
    const int start = (int)((seed >> 8) % (unsigned)n);
    for (int k = 0; k < n; ++k) {
        Deque* d = pool->deques[(start + k) % n];
        if (!d || d == my_deque) continue;
        Task* t = deque_steal(d);
        if (t) {
            __atomic_sub_fetch(&pool->local_pending, 1, __ATOMIC_ACQ_REL);
            return t;
        }
    }
    return NULL;
}

static int any_local_work(void) {
    const int n = __atomic_load_n(&pool->num_deques, __ATOMIC_ACQUIRE);
    for (int k = 0; k < n; ++k) {
        if (pool->deques[k] && !deque_empty(pool->deques[k])) return 1;
    }
    return 0;
}

/* 取出全局队列的队首任务（须持有 pool->mutex） */
static Task* take_global(void) {
    /* 主机上 QoS 只决定排队的先后（spawn(qos: ...) 才会用到其他档），vOS 上还决定线程的类别 */
    TaskQueue* q = pick_queue(pool, now_ns());
    if (!q) return NULL;
    Task* task = q->head;
    q->head = task->next;
    if (!q->head) q->tail = NULL;
    pool->queued--;
    return task;
}

static void finish_task(void) {
    __atomic_sub_fetch(&vlang__active_tasks, 1, __ATOMIC_RELEASE); /* 回收器据此判断能否运行 */
    if (__atomic_sub_fetch(&pool->active_tasks, 1, __ATOMIC_ACQ_REL) == 0) {
        pthread_mutex_lock(&pool->mutex);
        pthread_cond_broadcast(&pool->all_done);
        pthread_mutex_unlock(&pool->mutex);
    }
}

static void run_task(Task* task) {
#ifdef VLANG_VOS
    if (wq_fd >= 0 && task->qos != worker_qos) {
        syscall(VOS_QOS_SET, 0, task->qos);
        worker_qos = task->qos;
    }
    if (my_deque) my_deque->qos = task->qos;
#endif
    task->fn(task->arg);
    free(task);
    finish_task();
}

static void* worker_main(void* arg) {
    (void)arg;
    is_worker = 1;
#ifdef VLANG_VOS
    if (wq_fd >= 0) {
        registered = syscall(VOS_WQ_CTL, wq_fd, WQ_CTL_REGISTER, 0UL) == 0;
    }
#endif
    my_deque = (Deque*)calloc(1, sizeof(Deque));
    if (!my_deque) vlang_panic("cannot allocate task deque");
    my_deque->array = deque_array(256, NULL);
    my_deque->qos = 0;

    pthread_mutex_lock(&pool->mutex);
    pool->deques[pool->num_deques] = my_deque;
    __atomic_store_n(&pool->num_deques, pool->num_deques + 1, __ATOMIC_RELEASE);
    for (;;) {
        /* 1. 全局队列里 QoS 更高的任务优先（vOS）；主机上全局队列在自己的队列之后 */
        Task* task = NULL;
#ifdef VLANG_VOS
        if (pool->queued) {
            TaskQueue* q = pick_queue(pool, now_ns());
            int band = (int)(q - pool->queues) + 1;
            if (band > my_deque->qos) task = take_global();
        }
#endif
        if (!task) {
            pthread_mutex_unlock(&pool->mutex);
            /* 2. 自己队列里最新的任务，3. 偷别人最老的任务 */
            task = deque_take(my_deque);
            if (task) __atomic_sub_fetch(&pool->local_pending, 1, __ATOMIC_ACQ_REL);
            pthread_mutex_lock(&pool->mutex);
            if (!task) task = take_global();
            if (!task) {
                pthread_mutex_unlock(&pool->mutex);
                task = steal_task();
                pthread_mutex_lock(&pool->mutex);
            }
        }
        if (!task) {
            if (pool->shutdown && !pool->queued && !any_local_work()) break;
            /* 先登记为空闲再最后看一眼：压进本地队列的一方先写入任务再读空闲数，两边总有一方看得见对方 */
            pool->idle++;
            __atomic_store_n(&pool->idle_atomic, pool->idle, __ATOMIC_SEQ_CST);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (!pool->queued && !any_local_work() && !pool->shutdown) wait_for_task();
            pool->idle--;
            __atomic_store_n(&pool->idle_atomic, pool->idle, __ATOMIC_SEQ_CST);
            continue;
        }
        maybe_grow();
        pthread_mutex_unlock(&pool->mutex);
        run_task(task);
        pthread_mutex_lock(&pool->mutex);
    }
    pthread_mutex_unlock(&pool->mutex);
    return NULL;
}

/* ===== 公共 API ===== */

void vlang_thread_pool_init(void) {
    if (pool) return;

    pool = (ThreadPool*)calloc(1, sizeof(ThreadPool));

    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    pool->max_running = ncpu < 2 ? 2 : ncpu;

    pthread_mutex_init(&pool->mutex, NULL);
    pthread_cond_init(&pool->has_task, NULL);
    pthread_cond_init(&pool->all_done, NULL);
    pthread_cond_init(&pool->monitor_wake, NULL);
#ifdef VLANG_VOS
    wq_fd = (int)syscall(VOS_WQ_CREATE, (long)pool->max_running, (long)WQ_CLOEXEC);
    if (wq_fd < 0) wq_fd = -1;
#endif

    vlang_block_begin_hook = on_block_begin;
    vlang_block_end_hook   = on_block_end;
}

static int default_executor_submit(void (*fn)(void*), void* arg, int qos);
static int default_executor_workers(void);

static void pool_submit(void (*fn)(void*), void* arg, int qos);

void vlang_thread_spawn(void (*fn)(void*), void* arg) {
    if (default_executor_submit(fn, arg, 0)) return;
    pool_submit(fn, arg, 0);
}

/* 交给运行时自己的线程池；qos 为 0 时用当前线程请求的类别 */
static void pool_submit(void (*fn)(void*), void* arg, int qos) {
    if (!pool) vlang_thread_pool_init();

    Task* task  = (Task*)malloc(sizeof(Task));
    if (!task) vlang_panic("cannot allocate task");
    task->fn    = fn;
    task->arg   = arg;
    task->next  = NULL;
    task->queued_at = now_ns();
    task->qos   = qos;
#ifdef VLANG_VOS
    if (wq_fd >= 0 && qos == 0) {
        long q = syscall(VOS_QOS_GET, 0, 0); /* QOS_GET_REQUESTED */
        task->qos = q < 0 ? 0 : (int)q;
    }
#endif

    __atomic_add_fetch(&pool->active_tasks, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&vlang__active_tasks, 1, __ATOMIC_ACQ_REL);
    /* 工作线程 spawn 的同档任务进它自己的队列，不拿全局锁 */
    if (my_deque && task->qos == my_deque->qos) {
        deque_push(my_deque, task);
        __atomic_add_fetch(&pool->local_pending, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&pool->idle_atomic, __ATOMIC_SEQ_CST) > 0) {
            pthread_mutex_lock(&pool->mutex);
            if (pool->idle > 0) wake_workers(1);
            pthread_cond_signal(&pool->monitor_wake);
            pthread_mutex_unlock(&pool->mutex);
        } else if (__atomic_load_n(&pool->local_pending, __ATOMIC_RELAXED) == 1) {
            pthread_mutex_lock(&pool->mutex);
            pthread_cond_signal(&pool->monitor_wake); /* 监视线程开始看积压 */
            pthread_mutex_unlock(&pool->mutex);
        }
        return;
    }

    pthread_mutex_lock(&pool->mutex);
    if (!pool->monitor_started && pthread_create(&pool->monitor, NULL, monitor_main, NULL) == 0) {
        pool->monitor_started = 1;
    }
    if (!pool->queued) pthread_cond_signal(&pool->monitor_wake);
    enqueue_task(pool, task);
    maybe_grow();
    if (pool->idle > 0) wake_workers(1);
    pthread_mutex_unlock(&pool->mutex);
}

void vlang_thread_pool_shutdown(void) {
    if (!pool) return;

    /* 先等待所有任务完成 */
    pthread_mutex_lock(&pool->mutex);
    while (__atomic_load_n(&pool->active_tasks, __ATOMIC_ACQUIRE) > 0) {
        pthread_cond_wait(&pool->all_done, &pool->mutex);
    }
    pool->shutdown = 1;
    wake_workers(pool->num_threads > 0 ? pool->num_threads : 1);
    pthread_cond_signal(&pool->monitor_wake);
    pthread_mutex_unlock(&pool->mutex);
    if (pool->monitor_started) pthread_join(pool->monitor, NULL);

    /* 等待所有工作线程退出 */
    for (int i = 0; i < pool->num_threads; i++) {
        pthread_join(pool->threads[i], NULL);
    }

    vlang_block_begin_hook = NULL;
    vlang_block_end_hook   = NULL;
    pthread_mutex_destroy(&pool->mutex);
    pthread_cond_destroy(&pool->has_task);
    pthread_cond_destroy(&pool->all_done);
    pthread_cond_destroy(&pool->monitor_wake);
#ifdef VLANG_VOS
    if (wq_fd >= 0) {
        close(wq_fd);
        wq_fd = -1;
    }
#endif
    for (int i = 0; i < pool->num_deques; ++i) {
        for (DequeArray* a = pool->deques[i]->array; a;) {
            DequeArray* older = a->older;
            free(a);
            a = older;
        }
        free(pool->deques[i]);
    }
    free(pool->threads);
    free(pool);
    pool = NULL;
}

/* ===== std.parallel_for：把 [lo, hi) 按 grain 切块，调用方和线程池一起做 =====
 *
 * body 是 vLang 的函数值 func(int, int)：载荷第一个字段是代码地址，调用为 code(body, a, b)（ABI v1 第 6 节）。
 * 调用方也领块来做，所以线程池忙（或在嵌套的 parallel_for 里）时也不会卡住；所有块做完才返回。
 * 帮手任务可能在全部做完之后才开始运行：它只看一眼 next 就退出，共享状态由引用计数在最后释放。 */
typedef struct ParallelRun {
    void (*code)(void*, int32_t, int32_t);
    void*   body;
    int64_t lo, hi, grain, chunks;
    int64_t batch;
    int64_t helpers; /* 帮手任务数 */
    int64_t next;  /* 下一个要领的块（原子） */
    int64_t done;  /* 做完的块数（原子） */
    int     refs;  /* 调用方 + 帮手任务（原子） */
    pthread_mutex_t mutex;
    pthread_cond_t  finished;
} ParallelRun;

static void parallel_release(ParallelRun* run) {
    if (__atomic_sub_fetch(&run->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        pthread_mutex_destroy(&run->mutex);
        pthread_cond_destroy(&run->finished);
        free(run);
    }
}

static void parallel_work(ParallelRun* run) {
    for (;;) {
        // Claim several logical blocks per atomic operation. Keep the exact
        // callback boundaries, including the short last block and reduce order.
        int64_t first = __atomic_fetch_add(&run->next, run->batch, __ATOMIC_RELAXED);
        if (first >= run->chunks) return;
        int64_t end = first + run->batch;
        if (end > run->chunks) end = run->chunks;
        for (int64_t k = first; k < end; ++k) {
            int64_t a = run->lo + k * run->grain;
            int64_t b = a + run->grain < run->hi ? a + run->grain : run->hi;
            run->code(run->body, (int32_t)a, (int32_t)b);
        }
        if (__atomic_add_fetch(&run->done, end - first, __ATOMIC_ACQ_REL) == run->chunks) {
            pthread_mutex_lock(&run->mutex);
            pthread_cond_broadcast(&run->finished);
            pthread_mutex_unlock(&run->mutex);
        }
    }
}

static void parallel_helper(void* arg) {
    parallel_work((ParallelRun*)arg);
    parallel_release((ParallelRun*)arg);
}

/* 准备一次并行循环：helpers_cap 是帮手任务的上限（执行器的工作线程数减一），
 * 返回的 run 由 vlang_parallel_finish 释放；帮手各调用一次 vlang_parallel_help。 */
void* vlang_parallel_begin(int32_t lo, int32_t hi, int32_t grain, void* body, int32_t helpers_cap) {
    if (grain < 1) grain = 1;
    ParallelRun* run = (ParallelRun*)calloc(1, sizeof(ParallelRun));
    if (!run) vlang_panic("cannot allocate parallel loop");
    run->code = body ? *(void (**)(void*, int32_t, int32_t))body : NULL;
    run->body = body;
    run->lo = lo;
    run->hi = hi > lo ? hi : lo;
    run->grain = grain;
    run->chunks = body && hi > lo ? ((int64_t)hi - lo + grain - 1) / grain : 0;
    int64_t helpers = run->chunks - 1;
    if (helpers > helpers_cap) helpers = helpers_cap;
    if (helpers < 0) helpers = 0;
    // Leave at least eight claims per participant for uneven workloads.
    run->batch = run->chunks / (8 * (helpers + 1));
    if (run->batch < 1) run->batch = 1;
    if (run->batch > 256) run->batch = 256;
    run->helpers = helpers;
    run->refs = (int)helpers + 1;
    pthread_mutex_init(&run->mutex, NULL);
    pthread_cond_init(&run->finished, NULL);
    return run;
}

int32_t vlang_parallel_helpers(void* run) { return (int32_t)((ParallelRun*)run)->helpers; }

void vlang_parallel_help(void* run) { parallel_helper(run); }

/* 调用方也领块来做，所有块做完才返回 */
void vlang_parallel_finish(void* p) {
    ParallelRun* run = (ParallelRun*)p;
    const int64_t chunks = run->chunks;
    if (chunks > 0) parallel_work(run);
    if (__atomic_load_n(&run->done, __ATOMIC_ACQUIRE) < chunks) {
        /* 等其他线程手上的块：算作阻塞，线程池可以补线程 */
        if (vlang_block_begin_hook) vlang_block_begin_hook();
        pthread_mutex_lock(&run->mutex);
        while (__atomic_load_n(&run->done, __ATOMIC_ACQUIRE) < chunks) pthread_cond_wait(&run->finished, &run->mutex);
        pthread_mutex_unlock(&run->mutex);
        if (vlang_block_end_hook) vlang_block_end_hook();
    }
    parallel_release(run);
}

void vlang_parallel_for(int32_t lo, int32_t hi, int32_t grain, void* body) {
    if (hi <= lo || !body) return;
    if (grain < 1) grain = 1;
    if (((int64_t)hi - lo + grain - 1) / grain == 1) {
        (*(void (**)(void*, int32_t, int32_t))body)(body, lo, hi);
        return;
    }
    if (!pool) vlang_thread_pool_init();
    ParallelRun* run = (ParallelRun*)vlang_parallel_begin(lo, hi, grain, body, default_executor_workers() - 1);
    for (int64_t i = 0; i < run->helpers; ++i) vlang_thread_spawn(parallel_helper, run);
    vlang_parallel_finish(run);
}


/* ===== job：只执行一次的任务对象 ===== */

typedef struct Job {
    void (*fn)(void*);   /* 执行：消费 arg（释放捕获的值并 free） */
    void (*drop)(void*); /* 没执行就被丢弃时释放 arg；可为 NULL */
    void* arg;
    int   state;         /* 原子：0 未执行，1 已领取 */
} Job;

static void job_drop(void* p) {
    Job* j = (Job*)p;
    if (__atomic_load_n(&j->state, __ATOMIC_ACQUIRE) == 0 && j->drop && j->arg) j->drop(j->arg);
}
static const VlangType job_type = {VLANG_ABI_VERSION, VLANG_KIND_SYNC, sizeof(Job), 8, job_drop, 0, 0, "job", 0, 0, 0, 0, {0}};

void* vlang_job_new(void (*fn)(void*), void (*drop)(void*), void* arg) {
    Job* j = (Job*)vlang_alloc(&job_type, 0);
    j->fn = fn;
    j->drop = drop;
    j->arg = arg;
    return j;
}

/* let j: job; 得到的空任务：执行时什么也不做 */
void* vlang_job_create(void) { return vlang_job_new(NULL, NULL, NULL); }

void vlang_job_run(void* p) {
    Job* j = (Job*)p;
    if (!j) vlang_panic("job is nil");
    int expected = 0;
    if (!__atomic_compare_exchange_n(&j->state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        vlang_panic("job has already been run");
    }
    if (j->fn) j->fn(j->arg);
}

static void job_task(void* p) {
    vlang_job_run(p);
    vlang_release(p);
}

/* std.pool() 的 submit：交给运行时的线程池，qos 为 0 时用当前线程的类别 */
void vlang_job_submit(void* j, int32_t qos) {
    vlang_retain(j);
    pool_submit(job_task, j, qos < 0 || qos > QOS_BANDS ? 0 : qos);
}

/* std.threads() 的 submit：一个新线程，main 返回后同样等它结束 */
static void* job_thread_main(void* p) {
    job_task(p);
    finish_task();
    return NULL;
}

void vlang_job_thread(void* j) {
    if (!pool) vlang_thread_pool_init();
    vlang_retain(j);
    __atomic_add_fetch(&pool->active_tasks, 1, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&vlang__active_tasks, 1, __ATOMIC_ACQ_REL);
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &attr, job_thread_main, j) != 0) vlang_panic("cannot create thread");
    pthread_attr_destroy(&attr);
}

int32_t vlang_pool_workers(void) {
    if (!pool) vlang_thread_pool_init();
    return pool->max_running;
}

/* ===== 默认执行器（std.set_default_executor） =====
 * 接口值就是对象引用；方法表按接口的标识查（ABI v1 第 3 节）：0 号是 submit(j, q)，1 号是 workers()。 */
static void* default_exec;                 /* 原子；NULL 为运行时自己的线程池 */
static void* const* default_exec_methods;

void vlang_set_default_executor(void* exec, const void* iface) {
    if (!exec) vlang_panic("default executor is nil");
    void* const* methods = vlang_interface_methods(*(const VlangType* const*)((char*)exec - 8), iface);
    vlang_retain(exec);
    default_exec_methods = methods;
    void* old = __atomic_exchange_n(&default_exec, exec, __ATOMIC_ACQ_REL);
    if (old) vlang_release(old);
}

void* vlang_default_executor_object(void) {
    void* e = __atomic_load_n(&default_exec, __ATOMIC_ACQUIRE);
    vlang_retain(e);
    return e;
}

static int default_executor_workers(void) {
    void* e = __atomic_load_n(&default_exec, __ATOMIC_ACQUIRE);
    if (!e) {
        if (!pool) vlang_thread_pool_init();
        return pool->max_running;
    }
    int32_t (*workers)(void*) = (int32_t (*)(void*))default_exec_methods[1];
    int32_t n = workers(e);
    return n < 1 ? 1 : n;
}

static int default_executor_submit(void (*fn)(void*), void* arg, int qos) {
    void* e = __atomic_load_n(&default_exec, __ATOMIC_ACQUIRE);
    if (!e) return 0;
    void (*submit)(void*, void*, int32_t) = (void (*)(void*, void*, int32_t))default_exec_methods[0];
    void* j = vlang_job_new(fn, NULL, arg);
    submit(e, j, qos);
    vlang_release(j);
    return 1;
}
