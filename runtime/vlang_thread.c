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
} ThreadPool;

void (*vlang_block_begin_hook)(void) = NULL;
void (*vlang_block_end_hook)(void)   = NULL;

static ThreadPool* pool = NULL;
static __thread int is_worker = 0;

static void* worker_main(void* arg);

/* FIFO within a band. Once the oldest head reaches the starvation
 * deadline, let it run even under a continuous stream of UI tasks. */
static TaskQueue* pick_queue(ThreadPool* p, long long now) {
    TaskQueue *highest = NULL, *oldest = NULL;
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
    if (pool->queued <= pool->idle) return;
    if (pool->num_threads - pool->blocked >= pool->max_running) return;
    add_thread();
}

/* 监视线程：队首任务饿着（排队超过 STARVE_NS 且没有空闲线程）就补线程 */
static void* monitor_main(void* arg) {
    (void)arg;
    pthread_mutex_lock(&pool->mutex);
    while (!pool->shutdown) {
        if (!pool->queued) {
            pthread_cond_wait(&pool->monitor_wake, &pool->mutex);
            continue;
        }
        long long now = now_ns();
        if (pool->idle == 0 && pool->num_threads < MAX_THREADS &&
            now - pool->last_rescue >= STARVE_NS &&
            now - pick_queue(pool, now)->head->queued_at >= STARVE_NS) {
            add_thread();
            pool->last_rescue = now; /* 给新线程时间取走它 */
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
static void* worker_main(void* arg) {
    (void)arg;
    is_worker = 1;
#ifdef VLANG_VOS
    if (wq_fd >= 0) {
        registered = syscall(VOS_WQ_CTL, wq_fd, WQ_CTL_REGISTER, 0UL) == 0;
    }
#endif

    pthread_mutex_lock(&pool->mutex);
    for (;;) {
        while (!pool->queued && !pool->shutdown) {
            pool->idle++;
            wait_for_task();
            pool->idle--;
        }
        if (!pool->queued) break; /* shutdown 且队列已空 */

        /* 取出队列头部任务 */
#ifdef VLANG_VOS
        TaskQueue* q = pick_queue(pool, now_ns());
#else
        TaskQueue* q = &pool->queues[2]; // All host work uses the default band.
#endif
        Task* task = q->head;
        q->head = task->next;
        if (!q->head) q->tail = NULL;
        pool->queued--;
        maybe_grow();
        pthread_mutex_unlock(&pool->mutex);

        /* 执行任务 */
#ifdef VLANG_VOS
        if (wq_fd >= 0 && task->qos != worker_qos) {
            syscall(VOS_QOS_SET, 0, task->qos);
            worker_qos = task->qos;
        }
#endif
        task->fn(task->arg);
        free(task);

        /* 完成计数 */
        pthread_mutex_lock(&pool->mutex);
        pool->active_tasks--;
        __atomic_sub_fetch(&vlang__active_tasks, 1, __ATOMIC_RELEASE); /* 回收器据此判断能否运行 */
        if (pool->active_tasks == 0) {
            pthread_cond_broadcast(&pool->all_done);
        }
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

void vlang_thread_spawn(void (*fn)(void*), void* arg) {
    if (!pool) vlang_thread_pool_init();

    Task* task  = (Task*)malloc(sizeof(Task));
    if (!task) vlang_panic("cannot allocate task");
    task->fn    = fn;
    task->arg   = arg;
    task->next  = NULL;
    task->queued_at = now_ns();
    task->qos   = 0;
#ifdef VLANG_VOS
    if (wq_fd >= 0) {
        long q = syscall(VOS_QOS_GET, 0, 0); /* QOS_GET_REQUESTED */
        task->qos = q < 0 ? 0 : (int)q;
    }
#endif

    pthread_mutex_lock(&pool->mutex);
    if (!pool->monitor_started && pthread_create(&pool->monitor, NULL, monitor_main, NULL) == 0) {
        pool->monitor_started = 1;
    }
    if (!pool->queued) pthread_cond_signal(&pool->monitor_wake);
    pool->active_tasks++;
    __atomic_add_fetch(&vlang__active_tasks, 1, __ATOMIC_ACQ_REL);
    enqueue_task(pool, task);
    maybe_grow();
    if (pool->idle > 0) wake_workers(1);
    pthread_mutex_unlock(&pool->mutex);
}

void vlang_thread_pool_shutdown(void) {
    if (!pool) return;

    /* 先等待所有任务完成 */
    pthread_mutex_lock(&pool->mutex);
    while (pool->active_tasks > 0) {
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

void vlang_parallel_for(int32_t lo, int32_t hi, int32_t grain, void* body) {
    if (hi <= lo || !body) return;
    if (grain < 1) grain = 1;
    void (*code)(void*, int32_t, int32_t) = *(void (**)(void*, int32_t, int32_t))body;
    const int64_t chunks = ((int64_t)hi - lo + grain - 1) / grain;
    if (chunks == 1) {
        code(body, lo, hi);
        return;
    }
    if (!pool) vlang_thread_pool_init();
    int64_t helpers = chunks - 1;
    if (helpers > pool->max_running - 1) helpers = pool->max_running - 1;
    ParallelRun* run = (ParallelRun*)calloc(1, sizeof(ParallelRun));
    if (!run) vlang_panic("cannot allocate parallel loop");
    run->code = code;
    run->body = body;
    run->lo = lo;
    run->hi = hi;
    run->grain = grain;
    run->chunks = chunks;
    // Leave at least eight claims per participant for uneven workloads.
    run->batch = chunks / (8 * (helpers + 1));
    if (run->batch < 1) run->batch = 1;
    if (run->batch > 256) run->batch = 256;
    run->refs = (int)helpers + 1;
    pthread_mutex_init(&run->mutex, NULL);
    pthread_cond_init(&run->finished, NULL);
    for (int64_t i = 0; i < helpers; ++i) vlang_thread_spawn(parallel_helper, run);
    parallel_work(run);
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
