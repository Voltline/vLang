#ifndef L25_RUNTIME_H
#define L25_RUNTIME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===== Key type tags (used by map hash/compare) ===== */
#define L25_KEY_INT    0
#define L25_KEY_FLOAT  1
#define L25_KEY_STRING 2
#define L25_KEY_PTR    3
#define L25_KEY_OTHER  4

/* ===== 字符串布局：与编译器的 __l25_string 一致 ===== */
typedef struct { int32_t len; char* data; } L25Str;

/* ===== 容器元素类别 =====
 * PLAIN : 普通值，按字节拷贝
 * STRING: L25Str，容器拥有缓冲区（写入即转移所有权，销毁时释放）
 * GCPTR : 对象指针，容器内的元素会被 GC 视为可达
 * CONTAINER: 嵌套容器，容器持有其一个引用
 */
#define L25_ELEM_PLAIN  0
#define L25_ELEM_STRING 1
#define L25_ELEM_GCPTR  2
#define L25_ELEM_CONTAINER 3

/* 容器与 channel 使用引用计数：destroy 递减，归零时真正释放。
 * 被 spawn 捕获或作为返回值传出时 retain。 */
void    l25_container_retain(void* container);
void    l25_container_release(void* container);
/* 引用存入 / 移出堆对象字段。仅被堆对象引用的容器不作为 GC 根，由所属对象负责遍历，
 * 这样「对象 → 容器 → 对象」的环也能被回收。leave 同时释放该引用。 */
void    l25_container_enter_heap(void* container);
void    l25_container_leave_heap(void* container);
void    l25_container_trace(void* container, void (*mark)(void*));
/* 覆盖对象字段中的容器：接管 container 的一个引用并释放旧容器。
 * owner 为字段所属对象；它可能是按值存放在栈上的实例，此时不按堆引用处理 */
void    l25_container_store(void** field, void* container, void* owner);

/* 阻塞提示：线程池据此补充工作线程，避免所有线程都在等待时任务饿死 */
extern void (*l25_block_begin_hook)(void);
extern void (*l25_block_end_hook)(void);
#define L25_BLOCK_BEGIN() do { if (l25_block_begin_hook) l25_block_begin_hook(); } while (0)
#define L25_BLOCK_END()   do { if (l25_block_end_hook) l25_block_end_hook(); } while (0)

/* ===== Vector API ===== */

void    l25_vector_set_kind(void* vec, int32_t elem_kind);

void*   l25_vector_create(int64_t elem_size);
void    l25_vector_destroy(void* vec);
void    l25_vector_push(void* vec, const void* elem);
void    l25_vector_pop(void* vec, void* out_elem);
void*   l25_vector_get(void* vec, int64_t index);
void    l25_vector_set(void* vec, int64_t index, const void* elem);
int64_t l25_vector_len(void* vec);

/* ===== Map API ===== */

/* 字符串键由 map 自行拷贝；val_kind 含义同上 */
void    l25_map_set_kind(void* map, int32_t val_kind);

void*   l25_map_create(int64_t key_size, int64_t val_size, int32_t key_type);
void    l25_map_destroy(void* map);
void    l25_map_set(void* map, const void* key, const void* val);
void*   l25_map_get(void* map, const void* key);
int32_t l25_map_contains(void* map, const void* key);
void    l25_map_erase(void* map, const void* key);
int64_t l25_map_len(void* map);

/* ===== Deque API ===== */

void    l25_deque_set_kind(void* deq, int32_t elem_kind);

void*   l25_deque_create(int64_t elem_size);
void    l25_deque_destroy(void* deq);
void    l25_deque_push_front(void* deq, const void* elem);
void    l25_deque_push_back(void* deq, const void* elem);
void    l25_deque_pop_front(void* deq, void* out_elem);
void    l25_deque_pop_back(void* deq, void* out_elem);
void*   l25_deque_get(void* deq, int64_t index);
void    l25_deque_set(void* deq, int64_t index, const void* elem);
void*   l25_deque_front(void* deq);
void*   l25_deque_back(void* deq);
int64_t l25_deque_len(void* deq);

/* ===== Queue API ===== */

void    l25_queue_set_kind(void* que, int32_t elem_kind);

void*   l25_queue_create(int64_t elem_size);
void    l25_queue_destroy(void* que);
void    l25_queue_push(void* que, const void* elem);
void    l25_queue_pop(void* que, void* out_elem);
void*   l25_queue_front(void* que);
void*   l25_queue_back(void* que);
int64_t l25_queue_len(void* que);

/* ===== Channel API ===== */

void    l25_channel_set_kind(void* ch, int32_t elem_kind);

void*   l25_channel_create(int64_t elem_size, int64_t capacity);
void    l25_channel_destroy(void* ch);
void    l25_channel_send(void* ch, const void* elem);
void    l25_channel_recv(void* ch, void* out_elem);
int32_t l25_channel_recv_ok(void* ch, void* out_elem); /* 返回 ok: 1=成功, 0=已关闭且空 */
int64_t l25_channel_len(void* ch);
void    l25_channel_close(void* ch);
int32_t l25_channel_closed(void* ch); /* 返回 1=已关闭, 0=未关闭 */
/* 以下用于 select。已关闭的 channel：recv 立即就绪并得到零值，send 触发 panic */
int32_t l25_channel_try_send(void* ch, const void* elem);   /* 非阻塞, 1=成功 */
/* 无 default 的 select：首轮不等待，之后短暂排队等待接收者, 1=成功 */
int32_t l25_channel_select_send(void* ch, const void* elem, int32_t round);
int32_t l25_channel_try_recv(void* ch, void* out_elem);     /* 非阻塞, 1=就绪 */
void    l25_select_idle(int32_t round);                     /* 一轮均未就绪时退避 */

/* ===== Thread Pool API ===== */

void    l25_thread_pool_init(void);
void    l25_thread_spawn(void (*fn)(void*), void* arg);
void    l25_thread_pool_shutdown(void);

/* ===== Networking API ===== */

int32_t l25_net_tcp_listen(int32_t port);
int32_t l25_net_tcp_accept(int32_t listen_fd);
int32_t l25_net_tcp_connect(const char* host, int32_t port);
int32_t l25_net_tcp_send(int32_t fd, const char* data, int32_t len);
char*   l25_net_tcp_recv(int32_t fd, int32_t max_len, int32_t* out_len);
void    l25_net_close(int32_t fd);
int32_t l25_net_udp_socket(void);
int32_t l25_net_udp_bind(int32_t fd, int32_t port);
int32_t l25_net_udp_sendto(int32_t fd, const char* host, int32_t port, const char* data, int32_t len);
char*   l25_net_udp_recvfrom(int32_t fd, int32_t max_len, int32_t* out_len);

/* ===== String API ===== */

char*   l25_string_substr(const char* data, int32_t data_len, int32_t pos, int32_t sub_len, int32_t* out_len);
int32_t l25_string_find(const char* haystack, int32_t h_len, const char* needle, int32_t n_len);
int32_t l25_string_char_at(const char* data, int32_t data_len, int32_t index);
char*   l25_string_to_upper(const char* data, int32_t data_len, int32_t* out_len);
char*   l25_string_to_lower(const char* data, int32_t data_len, int32_t* out_len);
char*   l25_string_replace(const char* data, int32_t data_len, const char* old_s, int32_t old_len, const char* new_s, int32_t new_len, int32_t* out_len);
int32_t l25_string_contains(const char* haystack, int32_t h_len, const char* needle, int32_t n_len);
char*   l25_readln(int32_t* out_len);
char*   l25_itos(int32_t val, int32_t* out_len);
char*   l25_i64tos(int64_t val, int32_t* out_len);
char*   l25_string_dup(const char* data, int32_t len);
char*   l25_string_concat(const char* a, int32_t a_len, const char* b, int32_t b_len, int32_t* out_len);
int32_t l25_string_eq(const char* a, int32_t a_len, const char* b, int32_t b_len);

/* ===== Clock API ===== */

float   l25_clock_ms(void);  /* CLOCK_MONOTONIC 毫秒数 */

/* ===== Stdlib API ===== */

void    l25_sleep_ms(int ms);   /* 毫秒级休眠 */
void    l25_exit(int code);     /* 进程退出 */
int     l25_rand(void);         /* 伪随机整数 [0, RAND_MAX] */
void    l25_srand(int seed);    /* 设置随机种子 */

/* ===== OS & Filesystem API (import os;) ===== */

void    l25_os_init_args(int32_t argc, char** argv);
int32_t l25_os_argc(void);
char*   l25_os_argv(int32_t idx, int32_t* out_len);
char*   l25_os_getenv(const char* name, int32_t* out_len);
int32_t l25_os_getpid(void);
char*   l25_os_getcwd(int32_t* out_len);
int32_t l25_os_chdir(const char* path);
char*   l25_os_read_file(const char* path, int32_t* out_len);
int32_t l25_os_write_file(const char* path, const char* data, int32_t len);
int32_t l25_os_append_file(const char* path, const char* data, int32_t len);
int32_t l25_os_exists(const char* path);
int32_t l25_os_is_dir(const char* path);
int32_t l25_os_file_size(const char* path);
int32_t l25_os_mkdir(const char* path);
int32_t l25_os_remove(const char* path);
int32_t l25_os_rename(const char* old_path, const char* new_path);
char*   l25_os_list_dir(const char* path, int32_t* out_len);
int32_t l25_os_spawn(const char* path);
char*   l25_os_read_stdin(int32_t* out_len);
int32_t l25_os_stoi(const char* s);
int32_t l25_os_print(const char* data, int32_t len);

#ifdef __cplusplus
}
#endif

#endif /* L25_RUNTIME_H */
