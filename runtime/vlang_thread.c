/*
 * vLang Runtime — Thread Pool (goroutine-like spawn support)
 *
 * 工作线程池，通过任务队列调度 spawn 块。
 * 线程按需创建：未阻塞的线程数以 CPU 核心数为上限；当任务阻塞在 channel、
 * sleep 或网络调用上时会补充线程，否则阻塞的任务占满线程池后，
 * 能够唤醒它们的任务将永远得不到执行。
 * 主线程在程序退出前等待所有未完成的任务。
 */
#include "vlang_rt.h"
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>

/* ===== 任务节点 ===== */
typedef struct Task {
    void (*fn)(void*);
    void* arg;
    struct Task* next;
} Task;

/* ===== 线程池 ===== */
typedef struct {
    pthread_t*      threads;
    int             num_threads;
    int             cap_threads;
    int             max_running;   /* 未阻塞线程数上限（CPU 核心数，至少 2） */
    int             idle;          /* 正在等待任务的线程数 */
    int             blocked;       /* 正在执行阻塞操作的线程数 */
    int             queued;        /* 队列中的任务数 */
    Task*           task_head;
    Task*           task_tail;
    pthread_mutex_t mutex;
    pthread_cond_t  has_task;      /* 有新任务可取 */
    pthread_cond_t  all_done;      /* 所有任务完成 */
    int             shutdown;
    int             active_tasks;  /* 正在执行 + 队列中的任务数 */
} ThreadPool;

void (*vlang_block_begin_hook)(void) = NULL;
void (*vlang_block_end_hook)(void)   = NULL;

static ThreadPool* pool = NULL;
static __thread int is_worker = 0;

static void* worker_main(void* arg);

/* 有任务无人领取且仍有运行名额时，增加一个工作线程（须持有 pool->mutex） */
static void maybe_grow(void) {
    if (pool->queued <= pool->idle) return;
    if (pool->num_threads - pool->blocked >= pool->max_running) return;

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

    pthread_mutex_lock(&pool->mutex);
    for (;;) {
        while (!pool->task_head && !pool->shutdown) {
            pool->idle++;
            pthread_cond_wait(&pool->has_task, &pool->mutex);
            pool->idle--;
        }
        if (!pool->task_head) break; /* shutdown 且队列已空 */

        /* 取出队列头部任务 */
        Task* task = pool->task_head;
        pool->task_head = task->next;
        if (!pool->task_head) pool->task_tail = NULL;
        pool->queued--;
        maybe_grow();
        pthread_mutex_unlock(&pool->mutex);

        /* 执行任务 */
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

    vlang_block_begin_hook = on_block_begin;
    vlang_block_end_hook   = on_block_end;
}

void vlang_thread_spawn(void (*fn)(void*), void* arg) {
    if (!pool) vlang_thread_pool_init();

    Task* task  = (Task*)malloc(sizeof(Task));
    task->fn    = fn;
    task->arg   = arg;
    task->next  = NULL;

    pthread_mutex_lock(&pool->mutex);
    pool->active_tasks++;
    __atomic_add_fetch(&vlang__active_tasks, 1, __ATOMIC_ACQ_REL);
    pool->queued++;
    if (pool->task_tail) {
        pool->task_tail->next = task;
    } else {
        pool->task_head = task;
    }
    pool->task_tail = task;
    maybe_grow();
    pthread_cond_signal(&pool->has_task);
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
    pthread_cond_broadcast(&pool->has_task);
    pthread_mutex_unlock(&pool->mutex);

    /* 等待所有工作线程退出 */
    for (int i = 0; i < pool->num_threads; i++) {
        pthread_join(pool->threads[i], NULL);
    }

    vlang_block_begin_hook = NULL;
    vlang_block_end_hook   = NULL;
    pthread_mutex_destroy(&pool->mutex);
    pthread_cond_destroy(&pool->has_task);
    pthread_cond_destroy(&pool->all_done);
    free(pool->threads);
    free(pool);
    pool = NULL;
}
