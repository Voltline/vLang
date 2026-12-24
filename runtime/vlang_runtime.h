#ifndef VLANG_RUNTIME_H
#define VLANG_RUNTIME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===== Key type tags (used by map hash/compare) ===== */
#define VLANG_KEY_INT    0
#define VLANG_KEY_FLOAT  1
#define VLANG_KEY_STRING 2
#define VLANG_KEY_PTR    3
#define VLANG_KEY_OTHER  4

/* ===== 字符串布局：与编译器的 __vlang_string 一致 ===== */
typedef struct { int32_t len; char* data; } VlangStr;

/* ===== 容器元素类别 =====
 * PLAIN : 普通值，按字节拷贝
 * STRING: VlangStr，容器拥有缓冲区（写入即转移所有权，销毁时释放）
 * GCPTR : 对象指针，容器内的元素会被 GC 视为可达
 * CONTAINER: 嵌套容器，容器持有其一个引用
 */
#define VLANG_ELEM_PLAIN  0
#define VLANG_ELEM_STRING 1
#define VLANG_ELEM_GCPTR  2
#define VLANG_ELEM_CONTAINER 3

/* 容器与 channel 使用引用计数：destroy 递减，归零时真正释放。
 * 被 spawn 捕获或作为返回值传出时 retain。 */
void    vlang_container_retain(void* container);
void    vlang_container_release(void* container);
/* 引用存入 / 移出堆对象字段。仅被堆对象引用的容器不作为 GC 根，由所属对象负责遍历，
 * 这样「对象 → 容器 → 对象」的环也能被回收。leave 同时释放该引用。 */
void    vlang_container_enter_heap(void* container);
void    vlang_container_leave_heap(void* container);
void    vlang_container_trace(void* container, void (*mark)(void*));
/* 覆盖对象字段中的容器：接管 container 的一个引用并释放旧容器。
 * owner 为字段所属对象；它可能是按值存放在栈上的实例，此时不按堆引用处理 */
void    vlang_container_store(void** field, void* container, void* owner);

/* 阻塞提示：线程池据此补充工作线程，避免所有线程都在等待时任务饿死 */
extern void (*vlang_block_begin_hook)(void);
extern void (*vlang_block_end_hook)(void);
#define VLANG_BLOCK_BEGIN() do { if (vlang_block_begin_hook) vlang_block_begin_hook(); } while (0)
#define VLANG_BLOCK_END()   do { if (vlang_block_end_hook) vlang_block_end_hook(); } while (0)

/* ===== Vector API ===== */

void    vlang_vector_set_kind(void* vec, int32_t elem_kind);

void*   vlang_vector_create(int64_t elem_size);
void*   vlang_vector_create_n(int64_t elem_size, int64_t count, int32_t elem_kind);
void*   vlang_vector_create_fill(int64_t elem_size, int64_t count, const void* val, int32_t elem_kind);
void    vlang_vector_destroy(void* vec);
void    vlang_vector_push(void* vec, const void* elem);
void    vlang_vector_pop(void* vec, void* out_elem);
void*   vlang_vector_get(void* vec, int64_t index);
void    vlang_vector_set(void* vec, int64_t index, const void* elem);
int64_t vlang_vector_len(void* vec);
int64_t vlang_vector_cap(void* vec);
int32_t vlang_vector_empty(void* vec);
void    vlang_vector_reserve(void* vec, int64_t new_cap);
void    vlang_vector_resize(void* vec, int64_t new_size, const void* fill_val);
void    vlang_vector_clear(void* vec);
void*   vlang_vector_front(void* vec);
void*   vlang_vector_back(void* vec);
void    vlang_vector_insert(void* vec, int64_t index, const void* elem);
void    vlang_vector_erase(void* vec, int64_t index);

/* ===== Map API ===== */

/* 字符串键由 map 自行拷贝；val_kind 含义同上 */
void    vlang_map_set_kind(void* map, int32_t val_kind);

void*   vlang_map_create(int64_t key_size, int64_t val_size, int32_t key_type);
void    vlang_map_destroy(void* map);
void    vlang_map_set(void* map, const void* key, const void* val);
void*   vlang_map_get(void* map, const void* key);
int32_t vlang_map_contains(void* map, const void* key);
void    vlang_map_erase(void* map, const void* key);
int64_t vlang_map_len(void* map);
int32_t vlang_map_empty(void* map);
void    vlang_map_reserve(void* map, int64_t expected_entries);
void    vlang_map_clear(void* map);
void*   vlang_map_keys(void* map);
void*   vlang_map_next(void* map, int64_t* position); /* 下一个键的地址，遍历完返回 NULL */

/* ===== Deque API ===== */

void    vlang_deque_set_kind(void* deq, int32_t elem_kind);

void*   vlang_deque_create(int64_t elem_size);
void*   vlang_deque_create_n(int64_t elem_size, int64_t count, int32_t elem_kind);
void*   vlang_deque_create_fill(int64_t elem_size, int64_t count, const void* val, int32_t elem_kind);
void    vlang_deque_destroy(void* deq);
void    vlang_deque_push_front(void* deq, const void* elem);
void    vlang_deque_push_back(void* deq, const void* elem);
void    vlang_deque_pop_front(void* deq, void* out_elem);
void    vlang_deque_pop_back(void* deq, void* out_elem);
void*   vlang_deque_get(void* deq, int64_t index);
void    vlang_deque_set(void* deq, int64_t index, const void* elem);
void*   vlang_deque_front(void* deq);
void*   vlang_deque_back(void* deq);
int64_t vlang_deque_len(void* deq);
int64_t vlang_deque_cap(void* deq);
int32_t vlang_deque_empty(void* deq);
void    vlang_deque_reserve(void* deq, int64_t new_cap);
void    vlang_deque_resize(void* deq, int64_t new_size, const void* fill_val);
void    vlang_deque_clear(void* deq);

/* ===== Queue API ===== */

void    vlang_queue_set_kind(void* que, int32_t elem_kind);

void*   vlang_queue_create(int64_t elem_size);
void    vlang_queue_destroy(void* que);
void    vlang_queue_push(void* que, const void* elem);
void    vlang_queue_pop(void* que, void* out_elem);
void*   vlang_queue_front(void* que);
void*   vlang_queue_back(void* que);
int64_t vlang_queue_len(void* que);
int64_t vlang_queue_cap(void* que);
int32_t vlang_queue_empty(void* que);
void    vlang_queue_reserve(void* que, int64_t new_cap);
void    vlang_queue_clear(void* que);

/* ===== Channel API ===== */

void    vlang_channel_set_kind(void* ch, int32_t elem_kind);

void*   vlang_channel_create(int64_t elem_size, int64_t capacity);
void    vlang_channel_destroy(void* ch);
void    vlang_channel_send(void* ch, const void* elem);
void    vlang_channel_recv(void* ch, void* out_elem);
int32_t vlang_channel_recv_ok(void* ch, void* out_elem); /* 返回 ok: 1=成功, 0=已关闭且空 */
int64_t vlang_channel_len(void* ch);
int64_t vlang_channel_cap(void* ch);
int32_t vlang_channel_empty(void* ch);
void    vlang_channel_close(void* ch);
int32_t vlang_channel_closed(void* ch); /* 返回 1=已关闭, 0=未关闭 */
/* 以下用于 select。已关闭的 channel：recv 立即就绪并得到零值，send 触发 panic */
int32_t vlang_channel_try_send(void* ch, const void* elem);   /* 非阻塞, 1=成功 */
/* 无 default 的 select：首轮不等待，之后短暂排队等待接收者, 1=成功 */
int32_t vlang_channel_select_send(void* ch, const void* elem, int32_t round);
int32_t vlang_channel_try_recv(void* ch, void* out_elem);     /* 非阻塞, 1=就绪 */
void    vlang_select_idle(int32_t round);                     /* 一轮均未就绪时退避 */

/* ===== Thread Pool API ===== */

void    vlang_thread_pool_init(void);
void    vlang_thread_spawn(void (*fn)(void*), void* arg);
void    vlang_thread_pool_shutdown(void);

/* ===== Networking API ===== */

int32_t vlang_net_tcp_listen(int32_t port);
int32_t vlang_net_tcp_accept(int32_t listen_fd);
int32_t vlang_net_tcp_connect(const char* host, int32_t port);
int32_t vlang_net_tcp_send(int32_t fd, const char* data, int32_t len);
char*   vlang_net_tcp_recv(int32_t fd, int32_t max_len, int32_t* out_len);
void    vlang_net_close(int32_t fd);
int32_t vlang_net_udp_socket(void);
int32_t vlang_net_udp_bind(int32_t fd, int32_t port);
int32_t vlang_net_udp_sendto(int32_t fd, const char* host, int32_t port, const char* data, int32_t len);
char*   vlang_net_udp_recvfrom(int32_t fd, int32_t max_len, int32_t* out_len);

/* ===== String API ===== */

char*   vlang_string_substr(const char* data, int32_t data_len, int32_t pos, int32_t sub_len, int32_t* out_len);
int32_t vlang_string_find(const char* haystack, int32_t h_len, const char* needle, int32_t n_len);
int32_t vlang_string_char_at(const char* data, int32_t data_len, int32_t index);
char*   vlang_string_to_upper(const char* data, int32_t data_len, int32_t* out_len);
char*   vlang_string_to_lower(const char* data, int32_t data_len, int32_t* out_len);
char*   vlang_string_replace(const char* data, int32_t data_len, const char* old_s, int32_t old_len, const char* new_s, int32_t new_len, int32_t* out_len);
int32_t vlang_string_contains(const char* haystack, int32_t h_len, const char* needle, int32_t n_len);
char*   vlang_readln(int32_t* out_len);
/* 本线程最近一次 readln / parse_int 等调用是否成功 */
int32_t vlang_last_ok(void);
void    vlang_set_last_ok(int32_t ok);
int64_t vlang_parse_int(const char* s);
int32_t vlang_string_at(const char* data, int32_t len, int64_t index);
char*   vlang_string_trim(const char* data, int32_t len, int32_t* out_len);
void*   vlang_string_split(const char* data, int32_t len, const char* sep, int32_t sep_len);
char*   vlang_string_dup(const char* data, int32_t len);
char*   vlang_string_concat(const char* a, int32_t a_len, const char* b, int32_t b_len, int32_t* out_len);
int32_t vlang_string_eq(const char* a, int32_t a_len, const char* b, int32_t b_len);
int32_t vlang_string_compare(const char* a, int32_t a_len, const char* b, int32_t b_len);

/* 格式化缓冲区：new 之后依次追加，以 end（得到字符串）或 print（写出）结束。
 * align 为 '<'、'>' 或 0；type 为格式字母或 0；precision < 0 表示未指定 */
void*   vlang_fmt_new(void);
void    vlang_fmt_text(void* fmt, const char* data, int32_t len);
void    vlang_fmt_str(void* fmt, const char* data, int32_t len, int32_t align, int32_t width, int32_t precision);
void    vlang_fmt_bool(void* fmt, int32_t value, int32_t align, int32_t width);
void    vlang_fmt_int(void* fmt, int64_t value, int32_t bits, int32_t type, int32_t align, int32_t zero, int32_t width);
void    vlang_fmt_uint(void* fmt, uint64_t value, int32_t bits, int32_t type, int32_t align, int32_t zero, int32_t width);
void    vlang_fmt_float(void* fmt, double value, int32_t type, int32_t align, int32_t zero, int32_t width, int32_t precision);
void    vlang_fmt_ptr(void* fmt, const void* value, int32_t align, int32_t width);
char*   vlang_fmt_end(void* fmt, int32_t* out_len);
void    vlang_fmt_print(void* fmt, int32_t to_stderr);

/* ===== Clock API ===== */

float   vlang_clock_ms(void);  /* CLOCK_MONOTONIC 毫秒数 */
int64_t vlang_time(void);      /* 1970 年以来的秒数 */
char*   vlang_format_time(int64_t time, const char* format, int32_t* out_len); /* 本地时间，格式同 strftime */

/* ===== Stdlib API ===== */

void    vlang_sleep_ms(int ms);   /* 毫秒级休眠 */
int     vlang_rand(void);         /* 伪随机整数 [0, RAND_MAX] */
void    vlang_srand(int seed);    /* 设置随机种子 */

/* ===== os 模块的底层接口，约定见 vlang_os.c ===== */

int32_t vlang_os_errno(void);
char*   vlang_os_strerror(int32_t number, int32_t* out_len);
int32_t vlang_os_error_kind(int32_t number);
void    vlang_os_init_args(int32_t argc, char** argv);
void*   vlang_os_args(void);
char*   vlang_os_getenv(const char* name, int32_t* out_len);
void*   vlang_os_environ(void);
int32_t vlang_os_setenv(const char* name, const char* value);
int32_t vlang_os_getpid(void);
int32_t vlang_os_getuid(void);
int32_t vlang_os_chdir(const char* path);
void    vlang_os_exit(int32_t code);
char*   vlang_os_user_name(int32_t uid, int32_t* out_len);
char*   vlang_os_group_name(int32_t gid, int32_t* out_len);
char*   vlang_os_getcwd(int32_t* out_len);
int64_t vlang_os_stdio(int32_t fd);
int64_t vlang_os_open(const char* path, const char* mode);
void    vlang_os_file_close(int64_t handle);
char*   vlang_os_file_read(int64_t handle, int32_t max, int32_t* out_len);
char*   vlang_os_file_read_all(int64_t handle, int32_t* out_len);
char*   vlang_os_file_readln(int64_t handle, int32_t* out_len);
int32_t vlang_os_file_write(int64_t handle, const char* data, int32_t len);
int32_t vlang_os_file_flush(int64_t handle);
int32_t vlang_os_file_seek(int64_t handle, int64_t offset);
int32_t vlang_os_file_is_terminal(int64_t handle);
int32_t vlang_os_stat(const char* path, int32_t follow);
int64_t vlang_os_stat_field(int32_t index);
void*   vlang_os_list_dir(const char* path);
int32_t vlang_os_mkdir(const char* path);
int32_t vlang_os_remove(const char* path);
int32_t vlang_os_rename(const char* from, const char* to);
int32_t vlang_os_chmod(const char* path, int32_t mode);
int32_t vlang_os_chown(const char* path, int32_t uid, int32_t gid);
int32_t vlang_os_symlink(const char* target, const char* path);
int32_t vlang_os_link(const char* target, const char* path);
int32_t vlang_os_set_times(const char* path, int64_t atime, int64_t mtime);
char*   vlang_os_readlink(const char* path, int32_t* out_len);
int64_t vlang_os_pipe(void);
int64_t vlang_os_pipe_writer(void);
int32_t vlang_os_start(void* command, int64_t input, int64_t output);
int32_t vlang_os_wait(int32_t pid);
int32_t vlang_os_notify(void* channel, int32_t signal);
int32_t vlang_os_kill(int32_t pid, int32_t signal);
int32_t vlang_os_terminal_size(void);
int32_t vlang_os_raw_mode(int32_t enable);

#ifdef __cplusplus
}
#endif

#endif /* VLANG_RUNTIME_H */
