/*
 * vLang Runtime — Channel (goroutine 间通信)
 *
 * 支持两种模式：
 *   - 无缓冲 channel (capacity=0)：同步 rendezvous，发送者阻塞直到接收者到来
 *   - 有缓冲 channel (capacity>0)：异步有界缓冲队列
 *
 * 阻塞的收发双方各自在栈上放一个 Waiter 并排队（FIFO），配对时由对方直接
 * 完成数据拷贝并单独唤醒，因此任意数量的发送者/接收者都不会互相覆盖。
 *
 * Go 语义对齐：
 *   - 向已关闭 channel 发送 / 重复关闭 → abort (panic)
 *   - 从已关闭且空的 channel 接收 → 返回零值 + ok=false
 *   - ch.closed() → 查询关闭状态
 *
 * 元素所有权：send 成功即转移给 channel，再由 recv 转移给接收者；
 * 失败的 try_send 不转移。channel 销毁时释放缓冲区中剩余的元素。
 */
#include "vlang_rt.h"
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

typedef enum { WAIT_PENDING, WAIT_DONE, WAIT_CLOSED } WaitState;

typedef struct Waiter {
    void*           data;     /* 发送者：源地址；接收者：目标地址 */
    WaitState       state;
    pthread_cond_t  cond;
    struct Waiter*  next;
    struct Waiter*  prev;
} Waiter;

typedef struct { Waiter* head; Waiter* tail; } WaitQueue;

/* ===== Channel 内部结构 ===== */
typedef struct {
    const VlangType* elem;
    char*           buffer;      /* 循环缓冲区（有缓冲模式） */
    int64_t         elem_size;   /* 元素字节大小 */
    int64_t         capacity;    /* 缓冲区容量（0 = 无缓冲） */
    int64_t         head;        /* 读位置 */
    int64_t         count;       /* 当前元素数量 */
    int             closed;      /* 是否已关闭 */
    pthread_mutex_t mutex;
    WaitQueue       senders;     /* 阻塞的发送者（仅当缓冲区满） */
    WaitQueue       receivers;   /* 阻塞的接收者（仅当缓冲区空） */
} Channel;

static void queue_push(WaitQueue* q, Waiter* w) {
    w->next = NULL;
    w->prev = q->tail;
    if (q->tail) q->tail->next = w; else q->head = w;
    q->tail = w;
}

static void queue_remove(WaitQueue* q, Waiter* w) {
    if (w->prev) w->prev->next = w->next; else q->head = w->next;
    if (w->next) w->next->prev = w->prev; else q->tail = w->prev;
}

/* 取出队首并唤醒（须持有 ch->mutex） */
static void finish_head(WaitQueue* q, WaitState state) {
    Waiter* w = q->head;
    queue_remove(q, w);
    __atomic_store_n(&w->state, state, __ATOMIC_RELEASE);
    pthread_cond_signal(&w->cond);
}

static void waiter_init(Waiter* w, void* data) {
    w->data  = data;
    w->state = WAIT_PENDING;
    pthread_cond_init(&w->cond, NULL);
}

/* 等待配对完成（进入与返回时均持有 ch->mutex）。
 * 收发节奏相近时对方往往很快就到，先短暂自旋可省去一次睡眠与唤醒；
 * 限制同时自旋的线程数，避免大量阻塞任务争抢 CPU。 */
#define SPIN_LIMIT    2000
#define MAX_SPINNERS  2

static void waiter_wait(Channel* ch, Waiter* w) {
    static int spinners = 0;
    if (__atomic_add_fetch(&spinners, 1, __ATOMIC_RELAXED) <= MAX_SPINNERS) {
        pthread_mutex_unlock(&ch->mutex);
        for (int i = 0; i < SPIN_LIMIT; i++) {
            if (__atomic_load_n(&w->state, __ATOMIC_ACQUIRE) != WAIT_PENDING) break;
        }
        pthread_mutex_lock(&ch->mutex);
    }
    __atomic_sub_fetch(&spinners, 1, __ATOMIC_RELAXED);
    if (w->state != WAIT_PENDING) return;

    VLANG_BLOCK_BEGIN();
    while (w->state == WAIT_PENDING) pthread_cond_wait(&w->cond, &ch->mutex);
    VLANG_BLOCK_END();
}

#define panic vlang_panic

/* ===== 创建 / 销毁 ===== */
static void channel_drop(void* ptr) {
    Channel* ch = (Channel*)ptr;
    for (int64_t i = 0; i < ch->count; i++) {
        elem_drop(ch->elem, ch->buffer + ((ch->head + i) % ch->capacity) * ch->elem_size);
    }
    pthread_mutex_destroy(&ch->mutex);
    vlang__mem_free(ch->buffer, (uint64_t)(ch->capacity * ch->elem_size));
}

/* 缓冲区中的元素（只在没有其他任务运行时被回收器调用） */
static void channel_trace(void* ptr, VlangVisitFn visit, void* ctx) {
    Channel* ch = (Channel*)ptr;
    for (int64_t i = 0; i < ch->count; i++) {
        ch->elem->trace(ch->buffer + ((ch->head + i) % ch->capacity) * ch->elem_size, visit, ctx);
    }
}

CONTAINER_TYPES(channel_type, VLANG_KIND_CHANNEL, sizeof(Channel), channel_drop, channel_trace, "channel")

void* vlang_channel_create(const VlangType* elem, int64_t capacity) {
    if (capacity < 0) capacity = 0;
    Channel* ch   = (Channel*)vlang_alloc(channel_type_for(elem), 0);
    ch->elem      = elem;
    ch->elem_size = (int64_t)elem->size;
    ch->capacity  = capacity;
    if (capacity > 0) ch->buffer = (char*)vlang__mem_alloc((uint64_t)(capacity * ch->elem_size));
    pthread_mutex_init(&ch->mutex, NULL);
    return ch;
}

/* ===== 立即完成的收发（须持有 ch->mutex），返回 1 = 已完成 ===== */
static int send_now(Channel* ch, const void* elem) {
    if (ch->receivers.head) {
        memcpy(ch->receivers.head->data, elem, (size_t)ch->elem_size);
        finish_head(&ch->receivers, WAIT_DONE);
        return 1;
    }
    if (ch->count < ch->capacity) {
        int64_t tail = (ch->head + ch->count) % ch->capacity;
        memcpy(ch->buffer + tail * ch->elem_size, elem, (size_t)ch->elem_size);
        ch->count++;
        return 1;
    }
    return 0;
}

static int recv_now(Channel* ch, void* out) {
    if (ch->count > 0) {
        memcpy(out, ch->buffer + ch->head * ch->elem_size, (size_t)ch->elem_size);
        ch->head = (ch->head + 1) % ch->capacity;
        ch->count--;
        /* 腾出空位：把队首发送者的数据移入缓冲区 */
        if (ch->senders.head) {
            int64_t tail = (ch->head + ch->count) % ch->capacity;
            memcpy(ch->buffer + tail * ch->elem_size, ch->senders.head->data, (size_t)ch->elem_size);
            ch->count++;
            finish_head(&ch->senders, WAIT_DONE);
        }
        return 1;
    }
    if (ch->senders.head) {
        memcpy(out, ch->senders.head->data, (size_t)ch->elem_size);
        finish_head(&ch->senders, WAIT_DONE);
        return 1;
    }
    return 0;
}

/* ===== 发送（阻塞） ===== */
void vlang_channel_send(void* ptr, const void* elem) {
    Channel* ch = (Channel*)ptr;
    pthread_mutex_lock(&ch->mutex);
    if (ch->closed) panic("send on closed channel");
    if (!send_now(ch, elem)) {
        Waiter w;
        waiter_init(&w, (void*)elem);
        queue_push(&ch->senders, &w);
        waiter_wait(ch, &w);
        pthread_cond_destroy(&w.cond);
        if (w.state == WAIT_CLOSED) panic("send on closed channel");
    }
    pthread_mutex_unlock(&ch->mutex);
}

/* ===== 接收（阻塞），返回 ok 标志 ===== */
int32_t vlang_channel_recv_ok(void* ptr, void* out) {
    Channel* ch = (Channel*)ptr;
    int32_t ok = 1;
    pthread_mutex_lock(&ch->mutex);
    if (!recv_now(ch, out)) {
        if (ch->closed) {
            ok = 0;
        } else {
            Waiter w;
            waiter_init(&w, out);
            queue_push(&ch->receivers, &w);
            waiter_wait(ch, &w);
            pthread_cond_destroy(&w.cond);
            ok = (w.state == WAIT_DONE);
        }
    }
    pthread_mutex_unlock(&ch->mutex);
    if (!ok) memset(out, 0, (size_t)ch->elem_size);
    return ok;
}

/* ===== 接收（阻塞，兼容旧接口） ===== */
void vlang_channel_recv(void* ptr, void* out) {
    vlang_channel_recv_ok(ptr, out);
}

/* ===== 缓冲区长度 ===== */
int64_t vlang_channel_len(void* ptr) {
    Channel* ch = (Channel*)ptr;
    pthread_mutex_lock(&ch->mutex);
    int64_t len = ch->count;
    pthread_mutex_unlock(&ch->mutex);
    return len;
}

/* ===== 关闭 ===== */
void vlang_channel_close(void* ptr) {
    Channel* ch = (Channel*)ptr;
    pthread_mutex_lock(&ch->mutex);

    /* Go 语义：重复关闭 → panic */
    if (ch->closed) panic("close of closed channel");
    ch->closed = 1;

    /* 唤醒所有等待者：接收者得到零值，发送者 panic */
    while (ch->receivers.head) finish_head(&ch->receivers, WAIT_CLOSED);
    while (ch->senders.head)   finish_head(&ch->senders, WAIT_CLOSED);
    pthread_mutex_unlock(&ch->mutex);
}

/* ===== 查询是否已关闭 ===== */
int32_t vlang_channel_closed(void* ptr) {
    Channel* ch = (Channel*)ptr;
    pthread_mutex_lock(&ch->mutex);
    int32_t c = ch->closed;
    pthread_mutex_unlock(&ch->mutex);
    return c;
}

/* ===== 非阻塞尝试发送（用于 select） =====
 * 返回 0 时元素所有权仍归调用者。
 */
int32_t vlang_channel_try_send(void* ptr, const void* elem) {
    Channel* ch = (Channel*)ptr;
    pthread_mutex_lock(&ch->mutex);
    if (ch->closed) panic("send on closed channel");
    int sent = send_now(ch, elem);
    pthread_mutex_unlock(&ch->mutex);
    return sent;
}

/* ===== 短暂排队等待接收者（用于没有 default 的 select） =====
 * 收发双方都在 select 中轮询时谁也不会阻塞等待，纯 try_send 永远无法配对；
 * 因此发送方在这里短暂排队，让对方的 try_recv 能看到它，超时则撤回。
 */
#define OFFER_NANOS 200000L

int32_t vlang_channel_select_send(void* ptr, const void* elem, int32_t round) {
    if (round == 0) return vlang_channel_try_send(ptr, elem);
    Channel* ch = (Channel*)ptr;
    pthread_mutex_lock(&ch->mutex);
    if (ch->closed) panic("send on closed channel");
    int sent = send_now(ch, elem);
    if (!sent) {
        Waiter w;
        waiter_init(&w, (void*)elem);
        queue_push(&ch->senders, &w);

        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += OFFER_NANOS;
        if (until.tv_nsec >= 1000000000L) { until.tv_nsec -= 1000000000L; until.tv_sec++; }

        VLANG_BLOCK_BEGIN();
        while (w.state == WAIT_PENDING) {
            if (pthread_cond_timedwait(&w.cond, &ch->mutex, &until) != 0) break;
        }
        VLANG_BLOCK_END();
        if (w.state == WAIT_PENDING) queue_remove(&ch->senders, &w);
        pthread_cond_destroy(&w.cond);
        if (w.state == WAIT_CLOSED) panic("send on closed channel");
        sent = (w.state == WAIT_DONE);
    }
    pthread_mutex_unlock(&ch->mutex);
    return sent;
}

/* ===== 非阻塞尝试接收（用于 select） =====
 * 返回: 1 = 就绪（收到数据，或 channel 已关闭且空 → 零值）, 0 = 需要等待
 */
int32_t vlang_channel_try_recv(void* ptr, void* out) {
    Channel* ch = (Channel*)ptr;
    pthread_mutex_lock(&ch->mutex);
    int got    = recv_now(ch, out);
    int closed = ch->closed;
    pthread_mutex_unlock(&ch->mutex);
    if (got) return 1;
    memset(out, 0, (size_t)ch->elem_size);
    return closed;
}

/* ===== select 一轮均未就绪时退避：先让出 CPU，再逐步休眠至 1ms ===== */
void vlang_select_idle(int32_t round) {
    if (round < 16) {
        sched_yield();
        return;
    }
    int32_t shift = (round - 16) / 8;
    struct timespec ts = { 0, shift >= 5 ? 1000000L : (31250L << shift) };
    VLANG_BLOCK_BEGIN();
    nanosleep(&ts, NULL);
    VLANG_BLOCK_END();
}

int64_t vlang_channel_cap(void* ptr) {
    Channel* ch = (Channel*)ptr;
    return ch->capacity;
}

int32_t vlang_channel_empty(void* ptr) {
    return vlang_channel_len(ptr) == 0 ? 1 : 0;
}
