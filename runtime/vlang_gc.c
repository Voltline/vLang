#include "vlang_gc.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>

// ===== 三色标记 =====
enum GCColor {
    GC_WHITE = 0,   // 未标记 / 待回收候选
    GC_GRAY  = 1,   // 已发现但子对象未扫描（在灰色队列中）
    GC_BLACK = 2    // 已完全扫描
};

// ===== GC 对象头部 =====
typedef struct GCObject {
    struct GCObject* next;       // 全局对象链表指针
    struct GCObject* gray_next;  // 灰色队列链表指针
    size_t           size;       // 用户数据大小（不含头部）
    uint8_t          color;      // 三色标记（GC_WHITE / GC_GRAY / GC_BLACK）
    uint8_t          dead;       // 析构已执行（sweep 时跳过 dtor）
    uint8_t          deleted;    // 已被 delete：析构已执行，内存在不可达后由 sweep 释放
    uint32_t         pins;       // 钉住计数：被 spawn 捕获 / 位于 channel 中的对象视为根
    uintptr_t        magic;      // 对象头校验值，用于识别非 GC 指针（如 &局部变量）
    vlang_gc_scan_fn   scan_fn;    // 扫描函数（NULL = 无指针字段）
    vlang_gc_dtor_fn   dtor_fn;    // 析构函数（NULL = 无需析构）
} GCObject;

// ===== 每线程根栈 =====
typedef struct {
    void***         stack;      // 根 slot 地址（变量地址），按需扩容
    int32_t         sp;
    int32_t         cap;
    void**          temps;      // 临时值根：尚未存入任何变量的对象指针
    int32_t         tsp;
    int32_t         tcap;
    pthread_mutex_t lock;       // 保护以上字段的一致性（GC 扫描 vs 线程 push/pop）
} ThreadRootStack;

// TLS：当前线程的根栈指针
static __thread ThreadRootStack* tls_roots = NULL;

// 全局线程根栈注册表（受 gc_lock 保护，按需扩容）
static ThreadRootStack** all_roots = NULL;
static int               all_roots_count = 0;
static int               all_roots_cap = 0;

// ===== 追踪器：持有 GC 指针的非 GC 内存（容器），受 gc_lock 保护 =====
typedef struct GCTracer {
    void*            obj;
    vlang_gc_scan_fn   fn;
    struct GCTracer* next;
    struct GCTracer* prev;
} GCTracer;
static GCTracer* tracers = NULL;

// ===== GC 全局互斥锁（同一线程可重入） =====
// 析构函数在持锁期间执行，其中允许再次 new / delete，因此必须可重入。
// 加锁顺序：gc_lock → 线程根栈 lock，不得反向。
static pthread_mutex_t gc_mutex = PTHREAD_MUTEX_INITIALIZER;
static __thread int    gc_lock_depth = 0;

void vlang_gc_lock(void) {
    if (gc_lock_depth++ == 0) pthread_mutex_lock(&gc_mutex);
}

void vlang_gc_unlock(void) {
    if (--gc_lock_depth == 0) pthread_mutex_unlock(&gc_mutex);
}

static void* xrealloc(void* p, size_t n) {
    void* r = realloc(p, n);
    if (!r) {
        fprintf(stderr, "vlang runtime panic: out of memory\n");
        abort();
    }
    return r;
}

// ===== GC 状态机 =====
typedef enum {
    GC_PHASE_IDLE,           // 空闲（收集完成或尚未开始）
    GC_PHASE_MARKING,        // 增量标记进行中（灰色队列非空）
    GC_PHASE_SWEEP_DTORS,    // 清除第 1 阶段：调用不可达对象的析构器
    GC_PHASE_SWEEP_FREE      // 清除第 2 阶段：释放不可达对象的内存
} GCPhase;

// ===== GC 全局状态 =====
typedef struct {
    GCObject*  objects;          // 所有 GC 对象的链表头
    size_t     bytes_allocated;  // 已分配字节数
    size_t     next_gc;          // 触发 GC 的字节阈值
    size_t     object_count;     // GC 对象计数

    // 增量 GC 状态
    GCPhase    phase;
    GCObject*  gray_list;        // 灰色队列链表头
    GCObject*  sweep_cursor;     // sweep 阶段的当前遍历位置
    GCObject** sweep_prev;       // sweep 阶段的前驱指针

    // 监测统计
    size_t     total_allocs;     // 总分配次数
    size_t     total_collections;// 总 GC 回收周期数
    size_t     total_freed;      // 总释放字节数
    int        paused;           // GC 暂停标志（>0 表示暂停）
    size_t     deleted_bytes;    // 已 delete 但内存尚未释放的字节数（计入触发压力）
    int        busy;             // 正在推进回收周期（析构函数内的分配不得重入推进）
} GCState;

static GCState gc = {0};

#define GC_INITIAL_THRESHOLD  (1024 * 64)   // 64 KB
#define GC_GROW_FACTOR        2
#define GC_MARK_STEPS_PER_ALLOC  8          // 每次 alloc 推进的灰色对象数

// ===== 内部辅助 =====
static inline GCObject* get_header(void* ptr) {
    return (GCObject*)((char*)ptr - sizeof(GCObject));
}

static inline void* get_user_ptr(GCObject* obj) {
    return (void*)((char*)obj + sizeof(GCObject));
}

#define GC_MAGIC ((uintptr_t)0x4C32354743ULL)
static inline uintptr_t object_magic(const GCObject* obj) {
    return GC_MAGIC ^ (uintptr_t)obj;
}

// 用户指针 → 对象头；不是 GC 分配的指针（&局部变量、C 库指针）返回 NULL
static GCObject* lookup_object(void* ptr) {
    if (!ptr || ((uintptr_t)ptr & (sizeof(void*) - 1))) return NULL;
    GCObject* obj = get_header(ptr);
    return obj->magic == object_magic(obj) ? obj : NULL;
}

// 触发 GC 的内存压力
static inline size_t gc_pressure(void) {
    return gc.bytes_allocated + gc.deleted_bytes;
}

// 将对象加入灰色队列（如果尚未灰色/黑色）
static void shade_gray(GCObject* obj) {
    if (obj->color != GC_WHITE) return;
    obj->color = GC_GRAY;
    obj->gray_next = gc.gray_list;
    gc.gray_list   = obj;
}

// 供 scan_fn 回调使用的标记函数：将用户指针对应的对象标灰
static void mark_gray(void* ptr) {
    if (!ptr) return;
    GCObject* obj = lookup_object(ptr);
    if (obj) shade_gray(obj);
}

// ===== 初始化 =====
void vlang_gc_init(void) {
    vlang_gc_lock();
    gc.objects        = NULL;
    gc.bytes_allocated = 0;
    gc.next_gc        = GC_INITIAL_THRESHOLD;
    gc.object_count   = 0;
    gc.phase          = GC_PHASE_IDLE;
    gc.gray_list      = NULL;
    gc.sweep_cursor   = NULL;
    gc.sweep_prev     = NULL;
    gc.total_allocs   = 0;
    gc.total_collections = 0;
    gc.total_freed    = 0;
    gc.paused         = 0;
    gc.deleted_bytes  = 0;
    gc.busy           = 0;
    vlang_gc_unlock();

    // 注册主线程
    vlang_gc_thread_init();
}

// ===== 线程注册/注销 =====
void vlang_gc_thread_init(void) {
    if (tls_roots) return; // 已注册
    ThreadRootStack* rs = (ThreadRootStack*)xrealloc(NULL, sizeof(ThreadRootStack));
    memset(rs, 0, sizeof(*rs));
    pthread_mutex_init(&rs->lock, NULL);
    tls_roots = rs;

    vlang_gc_lock();
    if (all_roots_count == all_roots_cap) {
        all_roots_cap = all_roots_cap ? all_roots_cap * 2 : 16;
        all_roots = (ThreadRootStack**)xrealloc(all_roots, (size_t)all_roots_cap * sizeof(*all_roots));
    }
    all_roots[all_roots_count++] = rs;
    vlang_gc_unlock();
}

void vlang_gc_thread_fini(void) {
    if (!tls_roots) return;
    ThreadRootStack* rs = tls_roots;
    tls_roots = NULL;

    vlang_gc_lock();
    for (int i = 0; i < all_roots_count; i++) {
        if (all_roots[i] == rs) {
            all_roots[i] = all_roots[--all_roots_count];
            break;
        }
    }
    if (all_roots_count == 0) {
        free(all_roots);
        all_roots = NULL;
        all_roots_cap = 0;
    }
    vlang_gc_unlock();
    pthread_mutex_destroy(&rs->lock);
    free(rs->stack);
    free(rs->temps);
    free(rs);
}

// ===== 根栈操作（线程安全：per-thread mutex 保护一致性） =====
void vlang_gc_root_push(void** slot) {
    ThreadRootStack* rs = tls_roots;
    if (!rs) return;
    pthread_mutex_lock(&rs->lock);
    if (rs->sp == rs->cap) {
        rs->cap = rs->cap ? rs->cap * 2 : 256;
        rs->stack = (void***)xrealloc(rs->stack, (size_t)rs->cap * sizeof(*rs->stack));
    }
    rs->stack[rs->sp++] = slot;
    pthread_mutex_unlock(&rs->lock);
}

void vlang_gc_root_pop(void) {
    ThreadRootStack* rs = tls_roots;
    if (!rs) return;
    pthread_mutex_lock(&rs->lock);
    if (rs->sp > 0) rs->sp--;
    pthread_mutex_unlock(&rs->lock);
}

// ===== 临时值根 =====
void vlang_gc_temp_push(void* ptr) {
    ThreadRootStack* rs = tls_roots;
    if (!rs || !ptr) return;
    pthread_mutex_lock(&rs->lock);
    if (rs->tsp == rs->tcap) {
        rs->tcap = rs->tcap ? rs->tcap * 2 : 64;
        rs->temps = (void**)xrealloc(rs->temps, (size_t)rs->tcap * sizeof(*rs->temps));
    }
    rs->temps[rs->tsp++] = ptr;
    pthread_mutex_unlock(&rs->lock);
}

int32_t vlang_gc_temps_save(void) {
    return tls_roots ? tls_roots->tsp : 0;
}

void vlang_gc_temps_restore(int32_t mark) {
    ThreadRootStack* rs = tls_roots;
    if (!rs) return;
    pthread_mutex_lock(&rs->lock);
    if (mark < rs->tsp) rs->tsp = mark;
    pthread_mutex_unlock(&rs->lock);
}

void vlang_gc_temps_return(int32_t mark, void* ptr) {
    ThreadRootStack* rs = tls_roots;
    if (!rs) return;
    pthread_mutex_lock(&rs->lock);
    if (mark < rs->tsp) {
        rs->tsp = mark;
        if (ptr) rs->temps[rs->tsp++] = ptr;  // 刚腾出的空间，无需扩容
        pthread_mutex_unlock(&rs->lock);
        return;
    }
    pthread_mutex_unlock(&rs->lock);
    vlang_gc_temp_push(ptr);
}

void vlang_gc_temps_return_many(int32_t mark, void** ptrs, int32_t count) {
    ThreadRootStack* rs = tls_roots;
    if (!rs) return;
    pthread_mutex_lock(&rs->lock);
    if (mark < rs->tsp) rs->tsp = mark;
    if (rs->tsp + count > rs->tcap) {
        rs->tcap = (rs->tsp + count) * 2;
        rs->temps = (void**)xrealloc(rs->temps, (size_t)rs->tcap * sizeof(*rs->temps));
    }
    for (int32_t i = 0; i < count; i++) {
        if (ptrs[i]) rs->temps[rs->tsp++] = ptrs[i];
    }
    pthread_mutex_unlock(&rs->lock);
}

// ===== 钉住 =====
void vlang_gc_pin(void* ptr) {
    if (!ptr) return;
    vlang_gc_lock();
    GCObject* obj = lookup_object(ptr);
    if (obj) obj->pins++;
    vlang_gc_unlock();
}

void vlang_gc_unpin(void* ptr) {
    if (!ptr) return;
    vlang_gc_lock();
    GCObject* obj = lookup_object(ptr);
    if (obj && obj->pins > 0) obj->pins--;
    vlang_gc_unlock();
}

int32_t vlang_gc_is_object(void* ptr) {
    return lookup_object(ptr) != NULL;
}

// ===== 追踪器注册 =====
void vlang_gc_add_tracer(void* obj, vlang_gc_scan_fn fn) {
    GCTracer* t = (GCTracer*)xrealloc(NULL, sizeof(GCTracer));
    t->obj  = obj;
    t->fn   = fn;
    t->prev = NULL;
    vlang_gc_lock();
    t->next = tracers;
    if (tracers) tracers->prev = t;
    tracers = t;
    vlang_gc_unlock();
}

void vlang_gc_remove_tracer(void* obj) {
    vlang_gc_lock();
    for (GCTracer* t = tracers; t; t = t->next) {
        if (t->obj != obj) continue;
        if (t->prev) t->prev->next = t->next; else tracers = t->next;
        if (t->next) t->next->prev = t->prev;
        free(t);
        break;
    }
    vlang_gc_unlock();
}

// ===== 增量标记：处理 N 个灰色对象 =====
static void incremental_mark(size_t steps) {
    while (steps > 0 && gc.gray_list) {
        GCObject* obj = gc.gray_list;
        gc.gray_list   = obj->gray_next;
        obj->gray_next = NULL;
        obj->color     = GC_BLACK;

        // 扫描此对象的指针字段，将引用对象标灰
        if (obj->scan_fn) {
            obj->scan_fn(get_user_ptr(obj), mark_gray);
        }
        steps--;
    }
}

// ===== 扫描全部根，将直接可达的白色对象标灰 =====
static void shade_roots(void) {
    for (int t = 0; t < all_roots_count; t++) {
        ThreadRootStack* rs = all_roots[t];
        pthread_mutex_lock(&rs->lock);
        for (int32_t i = 0; i < rs->sp; i++) mark_gray(*rs->stack[i]);
        for (int32_t i = 0; i < rs->tsp; i++) mark_gray(rs->temps[i]);
        pthread_mutex_unlock(&rs->lock);
    }
    for (GCTracer* t = tracers; t; t = t->next) t->fn(t->obj, mark_gray);
}

// ===== 开始新的 GC 周期 =====
static void gc_start_cycle(void) {
    // 1. 将所有对象设为白色（被钉住的对象在 gc_finish_marking 中标灰）
    gc.gray_list = NULL;
    for (GCObject* obj = gc.objects; obj; obj = obj->next) {
        obj->color     = GC_WHITE;
        obj->gray_next = NULL;
    }
    // 2. 从根出发标灰
    shade_roots();
    gc.phase = GC_PHASE_MARKING;
}

// ===== 结束标记：原子地重扫根 =====
// 增量标记期间局部变量的写入没有屏障，必须在进入清除前重扫所有根，
// 否则「从堆字段读到局部变量、再清空该字段」的对象会被误回收。
static void gc_finish_marking(void) {
    shade_roots();
    for (GCObject* obj = gc.objects; obj; obj = obj->next) {
        if (obj->pins > 0) shade_gray(obj);
    }
    incremental_mark(SIZE_MAX);
    gc.phase        = GC_PHASE_SWEEP_DTORS;
    gc.sweep_cursor = gc.objects;
}

// ===== 清除第 1 阶段（调用析构器，不释放内存） =====
// 遍历对象链表，对 WHITE 且未 dead 的对象调用析构器并标记 dead
static void gc_sweep_dtors_step(size_t steps) {
    while (steps > 0 && gc.sweep_cursor) {
        GCObject* obj = gc.sweep_cursor;
        if (obj->color == GC_WHITE && !obj->dead && obj->dtor_fn) {
            obj->dead = 1;  // 先置位：析构中重复 delete 不会再次执行
            obj->dtor_fn(get_user_ptr(obj));
        }
        gc.sweep_cursor = obj->next;
        steps--;
    }

    if (!gc.sweep_cursor) {
        // 析构完毕，进入释放阶段
        gc.phase        = GC_PHASE_SWEEP_FREE;
        gc.sweep_prev   = &gc.objects;
        gc.sweep_cursor = gc.objects;
    }
}

// ===== 清除第 2 阶段（释放不可达对象的内存） =====
static void gc_sweep_free_step(size_t steps) {
    while (steps > 0 && gc.sweep_cursor) {
        GCObject* obj = gc.sweep_cursor;
        if (obj->color == GC_WHITE) {
            // 不可达：从链表中移除并释放
            *gc.sweep_prev  = obj->next;
            gc.sweep_cursor = obj->next;

            size_t freed_size = sizeof(GCObject) + obj->size;
            if (obj->deleted) {
                // 计数已在 delete 时扣除
                gc.deleted_bytes -= freed_size;
            } else {
                gc.bytes_allocated -= freed_size;
                gc.object_count--;
            }
            gc.total_freed += freed_size;
            obj->magic = 0;
            free(obj);
        } else {
            // 可达：重置为白色（为下一轮做准备）
            obj->color = GC_WHITE;
            gc.sweep_prev   = &obj->next;
            gc.sweep_cursor = obj->next;
        }
        steps--;
    }

    if (!gc.sweep_cursor) {
        // 清除完毕
        gc.phase = GC_PHASE_IDLE;
        gc.total_collections++;
        // 动态调整阈值
        gc.next_gc = gc.bytes_allocated * GC_GROW_FACTOR;
        if (gc.next_gc < GC_INITIAL_THRESHOLD) {
            gc.next_gc = GC_INITIAL_THRESHOLD;
        }
    }
}

// ===== 增量推进 =====
static void gc_step(size_t steps) {
    if (gc.paused || gc.busy) return;
    if (gc.phase == GC_PHASE_IDLE) {
        if (gc_pressure() >= gc.next_gc) {
            gc_start_cycle();
        } else {
            return;
        }
    }
    gc.busy = 1;

    if (gc.phase == GC_PHASE_MARKING) {
        incremental_mark(steps);
        if (!gc.gray_list) {
            // 标记完毕，进入清除第 1 阶段（析构）
            gc_finish_marking();
        }
    }

    if (gc.phase == GC_PHASE_SWEEP_DTORS) {
        gc_sweep_dtors_step(steps);
    }

    if (gc.phase == GC_PHASE_SWEEP_FREE) {
        gc_sweep_free_step(steps);
    }
    gc.busy = 0;
}

// ===== 完整回收（STW）—— 内部版本，调用方已持有 gc_lock =====
static void gc_finish_cycle(void) {
    if (gc.busy) return;  // 析构函数内触发：由外层继续推进
    gc.busy = 1;
    if (gc.phase == GC_PHASE_MARKING) {
        incremental_mark(SIZE_MAX);
        gc_finish_marking();
    }
    if (gc.phase == GC_PHASE_SWEEP_DTORS) gc_sweep_dtors_step(SIZE_MAX);
    if (gc.phase == GC_PHASE_SWEEP_FREE)  gc_sweep_free_step(SIZE_MAX);
    gc.busy = 0;
}

static void gc_collect_locked(void) {
    if (gc.busy) return;
    // 进行中的增量周期可能保留了浮动垃圾：先完成它，再做一个完整周期
    if (gc.phase != GC_PHASE_IDLE) gc_finish_cycle();
    gc_start_cycle();
    gc_finish_cycle();
}

void vlang_gc_collect(void) {
    vlang_gc_lock();
    gc_collect_locked();
    vlang_gc_unlock();
}

// ===== 关闭 =====
void vlang_gc_shutdown(void) {
    vlang_gc_lock();

    // 先完成完整 GC
    gc_collect_locked();

    // 释放所有剩余对象（两阶段：先调析构，再释放）
    gc.busy = 1;
    for (GCObject* obj = gc.objects; obj; obj = obj->next) {
        if (!obj->dead && obj->dtor_fn) {
            obj->dead = 1;
            obj->dtor_fn(get_user_ptr(obj));
        }
    }
    gc.busy = 0;
    GCObject* obj = gc.objects;
    while (obj) {
        GCObject* next = obj->next;
        obj->magic = 0;
        free(obj);
        obj = next;
    }
    gc.objects       = NULL;
    gc.object_count  = 0;
    gc.bytes_allocated = 0;
    gc.deleted_bytes = 0;

    vlang_gc_unlock();

    // 注销主线程
    vlang_gc_thread_fini();
}

// ===== 分配 GC 管理的对象（线程安全） =====
static void* gc_alloc_impl(size_t size, vlang_gc_scan_fn scan_fn, vlang_gc_dtor_fn dtor_fn, int temp) {
    vlang_gc_lock();

    // 自适应步进
    size_t steps = GC_MARK_STEPS_PER_ALLOC;
    if (gc.next_gc > 0) {
        size_t threshold_75 = gc.next_gc / 4 * 3;
        if (gc_pressure() >= threshold_75) {
            steps = GC_MARK_STEPS_PER_ALLOC * 8;
        }
        if (gc_pressure() >= gc.next_gc && gc.phase != GC_PHASE_IDLE && !gc.paused) {
            gc_finish_cycle();
        }
    }
    gc_step(steps);

    GCObject* o = (GCObject*)malloc(sizeof(GCObject) + size);
    if (!o) {
        fprintf(stderr, "vlang runtime panic: out of memory\n");
        abort();
    }

    memset(o, 0, sizeof(GCObject) + size);
    o->size      = size;
    o->scan_fn   = scan_fn;
    o->dtor_fn   = dtor_fn;
    o->gray_next = NULL;
    o->magic     = object_magic(o);

    if (gc.phase != GC_PHASE_IDLE) {
        o->color = GC_BLACK;
    } else {
        o->color = GC_WHITE;
    }

    o->next    = gc.objects;
    // 释放阶段的前驱若仍指向链表头，需改指新对象，否则后续摘链会把它一并丢掉
    if (gc.phase == GC_PHASE_SWEEP_FREE && gc.sweep_prev == &gc.objects) {
        gc.sweep_prev = &o->next;
    }
    gc.objects = o;

    gc.bytes_allocated += sizeof(GCObject) + size;
    gc.object_count++;
    gc.total_allocs++;

    void* result = get_user_ptr(o);
    if (temp) vlang_gc_temp_push(result);  // 持锁登记，避免返回前被其他线程回收
    vlang_gc_unlock();
    return result;
}

void* vlang_gc_alloc(size_t size, vlang_gc_scan_fn scan_fn, vlang_gc_dtor_fn dtor_fn) {
    return gc_alloc_impl(size, scan_fn, dtor_fn, 0);
}

void* vlang_gc_alloc_temp(size_t size, vlang_gc_scan_fn scan_fn, vlang_gc_dtor_fn dtor_fn) {
    return gc_alloc_impl(size, scan_fn, dtor_fn, 1);
}

void* vlang_gc_alloc_array(int64_t count, int64_t elem_size) {
    if (count < 0 || count > (INT64_MAX - (int64_t)sizeof(GCObject)) / elem_size) {
        fprintf(stderr, "vlang runtime panic: invalid array size %lld\n", (long long)count);
        abort();
    }
    return gc_alloc_impl((size_t)(count * elem_size), NULL, NULL, 1);
}

// ===== 兼容接口 =====
void vlang_gc_add_root(void** root) {
    vlang_gc_root_push(root);
}

void vlang_gc_remove_root(void** root) {
    vlang_gc_root_pop();
}

// ===== 确定性析构（delete 语句，线程安全） =====
// 立即执行析构并从统计中扣除；内存在不再可达后由 sweep 释放，
// 因此其他变量、字段或线程中残留的别名仍可安全访问（字符串与容器字段已清空）。
void vlang_gc_free(void* ptr) {
    if (!ptr) return;

    vlang_gc_lock();
    GCObject* obj = lookup_object(ptr);
    if (!obj) {
        fprintf(stderr, "vlang runtime panic: delete of a pointer not allocated by new\n");
        abort();
    }

    if (!obj->dead) {
        obj->dead = 1;
        if (obj->dtor_fn) obj->dtor_fn(ptr);
    }
    if (!obj->deleted) {
        obj->deleted = 1;
        size_t bytes = sizeof(GCObject) + obj->size;
        gc.bytes_allocated -= bytes;
        gc.deleted_bytes   += bytes;
        gc.object_count--;
    }
    vlang_gc_unlock();
}

// ===== 写屏障（线程安全） =====
void vlang_gc_write_barrier(void* new_ptr) {
    if (!new_ptr) return;
    vlang_gc_lock();
    if (gc.phase == GC_PHASE_MARKING) {
        mark_gray(new_ptr);
    }
    vlang_gc_unlock();
}

// ===== GC 监测 API =====
int32_t vlang_gc_count(void) {
    vlang_gc_lock();
    int32_t val = (int32_t)gc.object_count;
    vlang_gc_unlock();
    return val;
}

int64_t vlang_gc_bytes(void) {
    vlang_gc_lock();
    int64_t val = (int64_t)gc.bytes_allocated;
    vlang_gc_unlock();
    return val;
}

int64_t vlang_gc_threshold(void) {
    vlang_gc_lock();
    int64_t val = (int64_t)gc.next_gc;
    vlang_gc_unlock();
    return val;
}

void vlang_gc_set_threshold(int64_t bytes) {
    vlang_gc_lock();
    if (bytes > 0) gc.next_gc = (size_t)bytes;
    vlang_gc_unlock();
}

int64_t vlang_gc_total_allocs(void) {
    vlang_gc_lock();
    int64_t val = (int64_t)gc.total_allocs;
    vlang_gc_unlock();
    return val;
}

int64_t vlang_gc_total_collections(void) {
    vlang_gc_lock();
    int64_t val = (int64_t)gc.total_collections;
    vlang_gc_unlock();
    return val;
}

int64_t vlang_gc_total_freed(void) {
    vlang_gc_lock();
    int64_t val = (int64_t)gc.total_freed;
    vlang_gc_unlock();
    return val;
}

void vlang_gc_stats(void) {
    vlang_gc_lock();
    fprintf(stderr, "===== vLang GC Stats =====\n");
    fprintf(stderr, "  Live objects:       %zu\n", gc.object_count);
    fprintf(stderr, "  Bytes allocated:    %zu\n", gc.bytes_allocated);
    fprintf(stderr, "  GC threshold:       %zu\n", gc.next_gc);
    fprintf(stderr, "  Total allocations:  %zu\n", gc.total_allocs);
    fprintf(stderr, "  Total collections:  %zu\n", gc.total_collections);
    fprintf(stderr, "  Total freed bytes:  %zu\n", gc.total_freed);
    fprintf(stderr, "  GC phase:           %s\n",
        gc.phase == GC_PHASE_IDLE         ? "idle" :
        gc.phase == GC_PHASE_MARKING      ? "marking" :
        gc.phase == GC_PHASE_SWEEP_DTORS  ? "sweep-dtors" :
        gc.phase == GC_PHASE_SWEEP_FREE   ? "sweep-free" : "unknown");
    fprintf(stderr, "  Paused:             %s\n", gc.paused ? "yes" : "no");
    fprintf(stderr, "  Active threads:     %d\n", all_roots_count);
    fprintf(stderr, "========================\n");
    vlang_gc_unlock();
}

void vlang_gc_pause(void) {
    vlang_gc_lock();
    gc.paused++;
    vlang_gc_unlock();
}

void vlang_gc_resume(void) {
    vlang_gc_lock();
    if (gc.paused > 0) gc.paused--;
    vlang_gc_unlock();
}


// ===== 阻塞提示钩子（由线程池安装；无线程池的平台保持为空） =====
void (*vlang_block_begin_hook)(void) = NULL;
void (*vlang_block_end_hook)(void)   = NULL;
