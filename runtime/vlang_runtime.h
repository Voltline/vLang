/*
 * vLang runtime functions called by compiled programs (not frozen; see vlang_abi.h for ABI v1).
 *
 * Conventions: strings, containers and channels are references (vlang_abi.h). Arguments are
 * borrowed; results carry one reference. Element pointers passed to push, set, insert and send
 * are moved in: the container takes over what they hold. pop and recv move the element out.
 */
#ifndef VLANG_RUNTIME_H
#define VLANG_RUNTIME_H

#include "vlang_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ===== Startup ===== */
void    vlang_runtime_init(void);      /* allocator, panic output, cycle collector */
void    vlang_runtime_shutdown(void);  /* final cycle collection */

/* Placement hint only. Ownership and initialization match vlang_alloc. */
void*   vlang_alloc_retained(const VlangType* type, uint64_t size);

/* ===== Strings ===== */
void*   vlang_string_concat(const void* a, const void* b);
void*   vlang_string_append(void* a, const void* b);   /* a + b, taking over the reference to a */
int32_t vlang_string_eq(const void* a, const void* b);
int32_t vlang_string_compare(const void* a, const void* b);
void*   vlang_string_substr(const void* s, int32_t pos, int32_t len);
int32_t vlang_string_find(const void* s, const void* needle);
int32_t vlang_string_contains(const void* s, const void* needle);
int32_t vlang_string_char_at(const void* s, int32_t index);
int32_t vlang_string_at(const void* s, int64_t index);
void*   vlang_string_to_upper(const void* s);
void*   vlang_string_to_lower(const void* s);
void*   vlang_string_replace(const void* s, const void* from, const void* to);
void*   vlang_string_trim(const void* s);
void*   vlang_string_split(const void* s, const void* sep);
void*   vlang_readln(void);
int32_t vlang_last_ok(void);          /* whether this thread's last readln / parse_int succeeded */
void    vlang_set_last_ok(int32_t ok);
int64_t vlang_parse_int(const void* s);

/* Formatting buffer: append after new, finish with end (gives the string) or print.
 * align is '<', '>' or 0; type is a format letter or 0; precision < 0 means none */
void*   vlang_fmt_new(void);
void    vlang_fmt_text(void* fmt, const char* data, int32_t len);
void    vlang_fmt_str(void* fmt, const void* str, int32_t align, int32_t width, int32_t precision);
void    vlang_fmt_bool(void* fmt, int32_t value, int32_t align, int32_t width);
void    vlang_fmt_int(void* fmt, int64_t value, int32_t bits, int32_t type, int32_t align, int32_t zero, int32_t width);
void    vlang_fmt_uint(void* fmt, uint64_t value, int32_t bits, int32_t type, int32_t align, int32_t zero, int32_t width);
void    vlang_fmt_float(void* fmt, double value, int32_t type, int32_t align, int32_t zero, int32_t width, int32_t precision);
void    vlang_fmt_ptr(void* fmt, const void* value, int32_t align, int32_t width);
void*   vlang_fmt_end(void* fmt);
void    vlang_fmt_print(void* fmt, int32_t to_stderr);

/* ===== Vector ===== */
void*   vlang_vector_create(const VlangType* elem);
void*   vlang_vector_create_n(const VlangType* elem, int64_t count);
void*   vlang_vector_create_fill(const VlangType* elem, int64_t count, const void* value);
const VlangType* vlang_vector_elem_type(void* vec);
void    vlang_vector_push(void* vec, const void* elem);
void    vlang_vector_pop(void* vec, void* out);
void*   vlang_vector_get(void* vec, int64_t index);
void    vlang_vector_set(void* vec, int64_t index, const void* elem);
int64_t vlang_vector_len(void* vec);
int64_t vlang_vector_cap(void* vec);
int32_t vlang_vector_empty(void* vec);
void    vlang_vector_reserve(void* vec, int64_t cap);
void    vlang_vector_resize(void* vec, int64_t size, const void* fill);
void    vlang_vector_clear(void* vec);
void*   vlang_vector_front(void* vec);
void*   vlang_vector_back(void* vec);
void    vlang_vector_insert(void* vec, int64_t index, const void* elem);
void    vlang_vector_erase(void* vec, int64_t index);
void    vlang_vector_span(void* vec, int64_t pos, int64_t count, VlangSpan* out);
void*   vlang_vector_from_span(const VlangType* elem, const void* ptr, uint64_t len);
void    vlang_string_bytes(void* s, VlangSpan* out);

/* ===== Map ===== */
void*   vlang_map_create(const VlangType* key, const VlangType* val);
void    vlang_map_set(void* map, const void* key, const void* val);
void*   vlang_map_get(void* map, const void* key);
int32_t vlang_map_contains(void* map, const void* key);
void    vlang_map_erase(void* map, const void* key);
int64_t vlang_map_len(void* map);
int32_t vlang_map_empty(void* map);
void    vlang_map_reserve(void* map, int64_t entries);
void    vlang_map_clear(void* map);
void*   vlang_map_keys(void* map);
void*   vlang_map_next(void* map, int64_t* position);

/* ===== Deque ===== */
void*   vlang_deque_create(const VlangType* elem);
void*   vlang_deque_create_n(const VlangType* elem, int64_t count);
void*   vlang_deque_create_fill(const VlangType* elem, int64_t count, const void* value);
void    vlang_deque_push_front(void* deq, const void* elem);
void    vlang_deque_push_back(void* deq, const void* elem);
void    vlang_deque_pop_front(void* deq, void* out);
void    vlang_deque_pop_back(void* deq, void* out);
void*   vlang_deque_get(void* deq, int64_t index);
void    vlang_deque_set(void* deq, int64_t index, const void* elem);
void*   vlang_deque_front(void* deq);
void*   vlang_deque_back(void* deq);
int64_t vlang_deque_len(void* deq);
int64_t vlang_deque_cap(void* deq);
int32_t vlang_deque_empty(void* deq);
void    vlang_deque_reserve(void* deq, int64_t cap);
void    vlang_deque_resize(void* deq, int64_t size, const void* fill);
void    vlang_deque_clear(void* deq);

/* ===== Queue ===== */
void*   vlang_queue_create(const VlangType* elem);
void    vlang_queue_push(void* que, const void* elem);
void    vlang_queue_pop(void* que, void* out);
void*   vlang_queue_front(void* que);
void*   vlang_queue_back(void* que);
int64_t vlang_queue_len(void* que);
int64_t vlang_queue_cap(void* que);
int32_t vlang_queue_empty(void* que);
void    vlang_queue_reserve(void* que, int64_t cap);
void    vlang_queue_clear(void* que);

/* ===== Channel ===== */
void*   vlang_channel_create(const VlangType* elem, int64_t capacity);
void    vlang_channel_send(void* ch, const void* elem);
void    vlang_channel_recv(void* ch, void* out);
int32_t vlang_channel_recv_ok(void* ch, void* out);  /* 1 = received, 0 = closed and empty */
int64_t vlang_channel_len(void* ch);
int64_t vlang_channel_cap(void* ch);
int32_t vlang_channel_empty(void* ch);
void    vlang_channel_close(void* ch);
int32_t vlang_channel_closed(void* ch);
/* select: a closed channel is ready to receive (zero value); sending to it panics */
int32_t vlang_channel_try_send(void* ch, const void* elem);   /* 1 = sent; 0 keeps the element */
int32_t vlang_channel_select_send(void* ch, const void* elem, int32_t round);
int32_t vlang_channel_try_recv(void* ch, void* out);         /* 1 = ready */
void    vlang_select_idle(int32_t round);

/* ===== Thread pool ===== */
/* ===== Synchronization (vlang_sync.c) ===== */
void*   vlang_atomic_create(void);                     /* 8 zeroed bytes; the compiler emits atomic instructions */
void*   vlang_mutex_create(const VlangType* value);    /* value: descriptor of the protected value, or NULL */
void    vlang_mutex_lock(void* m);
int32_t vlang_mutex_try_lock(void* m);
void    vlang_mutex_unlock(void* m);
void*   vlang_mutex_value(void* m);                    /* slot of the protected value; panics unless held */
void*   vlang_rwlock_create(const VlangType* value);
void    vlang_rwlock_lock(void* l);
int32_t vlang_rwlock_try_lock(void* l);
void    vlang_rwlock_unlock(void* l);
void    vlang_rwlock_lock_shared(void* l);
int32_t vlang_rwlock_try_lock_shared(void* l);
void    vlang_rwlock_unlock_shared(void* l);
void*   vlang_rwlock_value(void* l, int32_t write);    /* write: needs the exclusive lock */
void*   vlang_condvar_create(void);
void    vlang_condvar_wait(void* cv, void* m);
int32_t vlang_condvar_wait_for(void* cv, void* m, int64_t ms);   /* 0 = timed out */
void    vlang_condvar_notify_one(void* cv);
void    vlang_condvar_notify_all(void* cv);
void*   vlang_once_create(void);
int32_t vlang_once_begin(void* o);                     /* 1 = run the body, then call vlang_once_end */
void    vlang_once_end(void* o);
int32_t vlang_once_done(void* o);
void*   vlang_cancel_create(void);
void    vlang_cancel_cancel(void* c);
int32_t vlang_cancel_cancelled(void* c);
void*   vlang_cancel_done(void* c);                    /* channel<bool> closed on cancel, one reference */
void    vlang_cancel_after(void* c, int64_t ms);
void*   vlang_after(int64_t ms);                       /* channel<bool>: true once after ms, then closed */
int32_t vlang_cpu_has(int32_t id);                     /* cpu.has: 1 if this CPU has extension id (src/simd.cpp) */
int32_t vlang_cpu_vector_bytes(void);                  /* cpu.vector_bytes: vector register width, 0 without one */

void    vlang_thread_pool_init(void);
void    vlang_thread_spawn(void (*fn)(void*), void* arg);
void    vlang_parallel_for(int32_t lo, int32_t hi, int32_t grain, void* body); /* std.parallel_for */
void*   vlang_parallel_begin(int32_t lo, int32_t hi, int32_t grain, void* body, int32_t helpers_cap); /* parallel_* on: */
int32_t vlang_parallel_helpers(void* run);               /* helper jobs to submit for this run */
void    vlang_parallel_help(void* run);                  /* one helper's share */
void    vlang_parallel_finish(void* run);                /* the caller's share, then wait for the rest */
void*   vlang_job_new(void (*fn)(void*), void (*drop)(void*), void* arg); /* job { ... } */
void*   vlang_job_create(void);                          /* let j: job; does nothing when run */
void    vlang_job_run(void* job);                        /* j.run(): once, panics the second time */
void    vlang_job_submit(void* job, int32_t qos);        /* std.pool(): the runtime's work-stealing pool */
void    vlang_job_thread(void* job);                     /* std.threads(): a new thread for the job */
int32_t vlang_pool_workers(void);                        /* workers of the runtime's pool (CPU count, at least 2) */
void    vlang_set_default_executor(void* exec, const void* iface); /* std.set_default_executor */
void*   vlang_default_executor_object(void);             /* the executor set by std.set_default_executor (owned), or NULL */
void    vlang_thread_pool_shutdown(void);

/* ===== Networking ===== */
int32_t vlang_net_tcp_listen(int32_t port);
int32_t vlang_net_tcp_accept(int32_t listen_fd);
int32_t vlang_net_tcp_connect(const void* host, int32_t port);
int32_t vlang_net_tcp_send(int32_t fd, const void* data);
void*   vlang_net_tcp_recv(int32_t fd, int32_t max_len);
void    vlang_net_close(int32_t fd);
int32_t vlang_net_udp_socket(void);
int32_t vlang_net_udp_bind(int32_t fd, int32_t port);
int32_t vlang_net_udp_sendto(int32_t fd, const void* host, int32_t port, const void* data);
void*   vlang_net_udp_recvfrom(int32_t fd, int32_t max_len);

/* ===== Clock and stdlib ===== */
float   vlang_clock_ms(void);
int64_t vlang_time(void);
void*   vlang_format_time(int64_t time, const void* format);
void    vlang_sleep_ms(int ms);
int     vlang_rand(void);
void    vlang_srand(int seed);

/* ===== Per-thread runtime counters (VLANG_COUNTERS=1) ===== */
int32_t vlang_counters_enabled(void);
void    vlang_counters_enable(int32_t on);
void    vlang_counters_reset(void);
int64_t vlang_thread_allocs(void);
int64_t vlang_thread_frees(void);
int64_t vlang_thread_retains(void);
int64_t vlang_thread_releases(void);

/* ===== os module (conventions in vlang_os.c) ===== */
int32_t vlang_os_errno(void);
void*   vlang_os_strerror(int32_t number);
int32_t vlang_os_error_kind(int32_t number);
void    vlang_os_init_args(int32_t argc, char** argv);
void*   vlang_os_args(void);
void*   vlang_os_getenv(const void* name);
void*   vlang_os_environ(void);
int32_t vlang_os_setenv(const void* name, const void* value);
int32_t vlang_os_getpid(void);
int32_t vlang_os_getuid(void);
int32_t vlang_os_chdir(const void* path);
void    vlang_os_exit(int32_t code);
void*   vlang_os_user_name(int32_t uid);
void*   vlang_os_group_name(int32_t gid);
void*   vlang_os_getcwd(void);
int64_t vlang_os_stdio(int32_t fd);
int64_t vlang_os_open(const void* path, const void* mode);
void    vlang_os_file_close(int64_t handle);
void*   vlang_os_file_read(int64_t handle, int32_t max);
void*   vlang_os_file_read_all(int64_t handle);
void*   vlang_os_file_readln(int64_t handle);
int32_t vlang_os_file_write(int64_t handle, const void* data);
int32_t vlang_os_file_read_into(int64_t handle, const VlangSpan* buf);
int32_t vlang_os_file_write_bytes(int64_t handle, const VlangSpan* data);
int32_t vlang_os_file_flush(int64_t handle);
int32_t vlang_os_file_seek(int64_t handle, int64_t offset);
int32_t vlang_os_file_is_terminal(int64_t handle);
int32_t vlang_os_stat(const void* path, int32_t follow);
int64_t vlang_os_stat_field(int32_t index);
void*   vlang_os_list_dir(const void* path);
int32_t vlang_os_mkdir(const void* path);
int32_t vlang_os_remove(const void* path);
int32_t vlang_os_rename(const void* from, const void* to);
int32_t vlang_os_chmod(const void* path, int32_t mode);
int32_t vlang_os_chown(const void* path, int32_t uid, int32_t gid);
int32_t vlang_os_symlink(const void* target, const void* path);
int32_t vlang_os_link(const void* target, const void* path);
int32_t vlang_os_set_times(const void* path, int64_t atime, int64_t mtime);
void*   vlang_os_readlink(const void* path);
int64_t vlang_os_pipe(void);
int64_t vlang_os_pipe_writer(void);
int32_t vlang_os_start(void* command, int64_t input, int64_t output);
int32_t vlang_os_wait(int32_t pid);
int32_t vlang_os_notify(void* channel, int32_t signal);
int32_t vlang_os_kill(int32_t pid, int32_t signal);
int32_t vlang_os_terminal_size(void);
int32_t vlang_os_raw_mode(int32_t enable);
int32_t vlang_os_file_fd(int64_t handle);
int64_t vlang_os_from_fd(int32_t fd);

/* sys：薄的 POSIX 层（runtime/vlang_os.c）；失败返回 -1，原因用 vlang_os_errno 取得 */
int64_t vlang_sys_mmap(int64_t len, int32_t prot, int32_t flags, int32_t fd, int64_t offset);
int32_t vlang_sys_munmap(int64_t addr, int64_t len);
int32_t vlang_sys_ioctl(int32_t fd, int64_t request, int64_t arg);
int32_t vlang_sys_poll(int64_t fds, int64_t count, int32_t timeout_ms);
int32_t vlang_sys_epoll_create(void);
int32_t vlang_sys_epoll_ctl(int32_t epfd, int32_t op, int32_t fd, int64_t events, int64_t data);
int32_t vlang_sys_epoll_wait(int32_t epfd, int64_t out, int64_t max, int32_t timeout_ms);
int32_t vlang_sys_memfd_create(const void* name, int32_t flags);
int32_t vlang_sys_fcntl(int32_t fd, int32_t cmd, int64_t arg);
int32_t vlang_sys_set_nonblocking(int32_t fd, int32_t on);
int32_t vlang_sys_set_cloexec(int32_t fd, int32_t on);
int32_t vlang_sys_add_seals(int32_t fd, int32_t seals);
int32_t vlang_sys_get_seals(int32_t fd);
int32_t vlang_sys_ftruncate(int32_t fd, int64_t len);
int32_t vlang_sys_close(int32_t fd);
int64_t vlang_sys_read(int32_t fd, const VlangSpan* buf);
int64_t vlang_sys_write(int32_t fd, const VlangSpan* data);
int32_t vlang_sys_eventfd(int32_t initial, int32_t flags);
int32_t vlang_sys_timerfd_create(int32_t flags);
int32_t vlang_sys_timerfd_set(int32_t fd, int64_t initial_ns, int64_t interval_ns);
int64_t vlang_sys_monotonic_ns(void);
int32_t vlang_sys_unix_listen(const void* path, int32_t type, int32_t backlog);
int32_t vlang_sys_unix_connect(const void* path, int32_t type);
int32_t vlang_sys_accept(int32_t fd);
int64_t vlang_sys_socketpair(int32_t type);
int64_t vlang_sys_send_fds(int32_t fd, const VlangSpan* data, int64_t fds, int64_t count);
int64_t vlang_sys_recv_fds(int32_t fd, const VlangSpan* buf, int64_t fds, int64_t max);
int32_t vlang_sys_received_fds(void);

#ifdef __cplusplus
}
#endif

#endif /* VLANG_RUNTIME_H */
