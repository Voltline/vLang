#ifndef L25_GC_H
#define L25_GC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 扫描函数类型：遍历对象中的指针字段并对每个 GC 管理的指针调用 mark_fn
typedef void (*l25_gc_scan_fn)(void* obj, void (*mark_fn)(void*));
// 析构函数类型
typedef void (*l25_gc_dtor_fn)(void* obj);

// ===== 每线程根栈 (Per-Thread Root Stack) =====
// 每个线程拥有独立的根栈，GC 扫描时统一收集所有线程的根。
// 编译器通过 l25_gc_root_push/l25_gc_root_pop 操作当前线程的根栈。
// 根栈与线程表均按需扩容。

// 初始化 GC 子系统（程序启动时调用一次，同时注册主线程）
void l25_gc_init(void);

// 关闭 GC 子系统，释放所有剩余对象（程序退出前调用）
void l25_gc_shutdown(void);

// ===== 线程生命周期 =====
// 每个 spawn 线程在入口调用 init，退出前调用 fini
void l25_gc_thread_init(void);
void l25_gc_thread_fini(void);

// ===== 根栈操作（线程安全，操作当前线程的根栈） =====
void l25_gc_root_push(void** slot);
void l25_gc_root_pop(void);

// 分配 GC 管理的对象（线程安全）
void* l25_gc_alloc(size_t size, l25_gc_scan_fn scan_fn, l25_gc_dtor_fn dtor_fn);

// 同上，并在返回前把结果登记为当前线程的临时值根（编译器生成的 new 使用）
void* l25_gc_alloc_temp(size_t size, l25_gc_scan_fn scan_fn, l25_gc_dtor_fn dtor_fn);

// 分配清零的数值数组并登记为临时值根；元素个数为负或过大时终止程序
void* l25_gc_alloc_array(int64_t count, int64_t elem_size);

// ===== 临时值根 =====
// 表达式求值过程中、尚未存入变量的对象指针。语句结束时恢复到函数入口的水位。
void    l25_gc_temp_push(void* ptr);
int32_t l25_gc_temps_save(void);
void    l25_gc_temps_restore(int32_t mark);
void    l25_gc_temps_return(int32_t mark, void* ptr);  // 恢复水位并登记 ptr（函数返回值），两步之间不会触发回收
void    l25_gc_temps_return_many(int32_t mark, void** ptrs, int32_t count);  // 同上，一次登记多个返回的指针

// ===== 钉住 =====
// 被钉住的对象不会被回收（用于 spawn 捕获与 channel 传递）
void l25_gc_pin(void* ptr);
void l25_gc_unpin(void* ptr);

// ptr 是否指向 new 分配的对象
int32_t l25_gc_is_object(void* ptr);

// ===== 追踪器 =====
// 让 GC 扫描非 GC 内存（容器）中的对象指针；容器修改结构时须持有 l25_gc_lock
void l25_gc_add_tracer(void* obj, l25_gc_scan_fn fn);
void l25_gc_remove_tracer(void* obj);
void l25_gc_lock(void);
void l25_gc_unlock(void);

// 注册 / 移除 GC 根（兼容接口，内部转发到 root_push/pop）
void l25_gc_add_root(void** root);
void l25_gc_remove_root(void** root);

// 手动触发垃圾回收（完整的标记-清除周期，线程安全）
void l25_gc_collect(void);

// 确定性析构（用于 delete 语句，线程安全）；内存由后续 GC 释放
void l25_gc_free(void* ptr);

// 写屏障（线程安全）：必须在把指针写入堆字段之后调用
void l25_gc_write_barrier(void* new_ptr);

// ===== GC 监测 API =====
// 获取当前存活的 GC 对象数量
int32_t l25_gc_count(void);
// 获取当前 GC 管理的已分配字节数
int64_t l25_gc_bytes(void);
// 获取当前 GC 触发阈值（字节）
int64_t l25_gc_threshold(void);
// 设置 GC 触发阈值（字节）
void    l25_gc_set_threshold(int64_t bytes);
// 获取自初始化以来的总分配次数
int64_t l25_gc_total_allocs(void);
// 获取自初始化以来的总回收周期数
int64_t l25_gc_total_collections(void);
// 获取自初始化以来被释放的总字节数
int64_t l25_gc_total_freed(void);
// 打印详细 GC 统计到 stderr
void    l25_gc_stats(void);
// 暂停 GC（禁止自动触发，手动 collect 仍可用）
void    l25_gc_pause(void);
// 恢复 GC
void    l25_gc_resume(void);

#ifdef __cplusplus
}
#endif

#endif // L25_GC_H
