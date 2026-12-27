/*
 * vlang_os.c - os 模块的底层接口
 *
 * 面向用户的函数与类由编译器内置的 vLang 源码提供（include/os_module.h）。
 * 约定：失败时返回 -1（句柄为 0），原因用 vlang_os_errno 取得；
 * 返回字符串或列表的函数以 vlang_last_ok 表示是否成功。
 */

#define _GNU_SOURCE
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "vlang_rt.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

static int32_t g_argc = 0;
static char** g_argv = NULL;
static _Thread_local int32_t g_errno = 0;

/* 记录失败原因；result 为系统调用的返回值 */
static int32_t check(int result)
{
    if (result < 0) g_errno = errno;
    return result < 0 ? -1 : 0;
}

static char* make_string(const char* s, int32_t* out_len)
{
    size_t len = strlen(s);
    *out_len = (int32_t)len;
    return strdup(s);
}

static void* new_list(void)
{
    return vlang_vector_create(&vlang_type_string_ref);
}

static void push_string(void* list, const char* s)
{
    void* item = vlang_string_from_cstr(*s ? s : NULL);
    vlang_vector_push(list, &item);
}

int32_t vlang_os_errno(void) { return g_errno; }

static char* vlang_os_strerror__c(int32_t number, int32_t* out_len) { return make_string(strerror(number), out_len); }

void* vlang_os_strerror(int32_t number)
{
    int32_t len = 0;
    char* data = vlang_os_strerror__c(number, &len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}

/* 与 os_module.h 中的 enum Kind 一致 */
int32_t vlang_os_error_kind(int32_t number)
{
    switch (number) {
    case ENOENT:    return 1;
    case EEXIST:    return 2;
    case EACCES: case EPERM: case EROFS: return 3;
    case ENOTDIR:   return 4;
    case EISDIR:    return 5;
    case ENOTEMPTY: return 6;
    case EINVAL:    return 7;
    case EINTR:     return 8;
    case EPIPE:     return 9;
    case ENOSPC:    return 10;
    case EAGAIN:    return 11;
#if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK: return 11;
#endif
    default:        return 0;
    }
}

/* ===== 环境 ===== */

void vlang_os_init_args(int32_t argc, char** argv)
{
    g_argc = argc;
    g_argv = argv;
}

void* vlang_os_args(void)
{
    void* list = new_list();
    for (int32_t i = 0; i < g_argc; ++i) push_string(list, g_argv[i]);
    return list;
}

static char* vlang_os_getenv__c(const char* name, int32_t* out_len)
{
    const char* value = getenv(name);
    return make_string(value ? value : "", out_len);
}

void* vlang_os_getenv(const void* name_ref)
{
    int32_t len = 0;
    char* data = vlang_os_getenv__c(vlang_string_cstr(name_ref), &len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}

void* vlang_os_environ(void)
{
    void* list = new_list();
    for (char** entry = environ; entry && *entry; ++entry) push_string(list, *entry);
    return list;
}

static int32_t vlang_os_setenv__c(const char* name, const char* value) { return check(setenv(name, value, 1)); }

int32_t vlang_os_setenv(const void* name_ref, const void* value_ref)
{
    return vlang_os_setenv__c(vlang_string_cstr(name_ref), vlang_string_cstr(value_ref));
}
int32_t vlang_os_getpid(void) { return (int32_t)getpid(); }
int32_t vlang_os_getuid(void) { return (int32_t)getuid(); }
static int32_t vlang_os_chdir__c(const char* path) { return check(chdir(path)); }

int32_t vlang_os_chdir(const void* path_ref)
{
    return vlang_os_chdir__c(vlang_string_cstr(path_ref));
}
void    vlang_os_exit(int32_t code) { exit(code); }

/* 没有对应的名称时得到数字 */
static char* vlang_os_user_name__c(int32_t uid, int32_t* out_len)
{
    char number[16];
    struct passwd* user = getpwuid((uid_t)uid);
    snprintf(number, sizeof(number), "%u", (unsigned)uid);
    return make_string(user ? user->pw_name : number, out_len);
}

void* vlang_os_user_name(int32_t uid)
{
    int32_t len = 0;
    char* data = vlang_os_user_name__c(uid, &len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}

static char* vlang_os_group_name__c(int32_t gid, int32_t* out_len)
{
    char number[16];
    struct group* group = getgrgid((gid_t)gid);
    snprintf(number, sizeof(number), "%u", (unsigned)gid);
    return make_string(group ? group->gr_name : number, out_len);
}

void* vlang_os_group_name(int32_t gid)
{
    int32_t len = 0;
    char* data = vlang_os_group_name__c(gid, &len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}

static char* vlang_os_getcwd__c(int32_t* out_len)
{
    char* path = getcwd(NULL, 0);
    if (!path) g_errno = errno;
    char* result = make_string(path ? path : "", out_len);
    free(path);
    return result;
}

void* vlang_os_getcwd(void)
{
    int32_t len = 0;
    char* data = vlang_os_getcwd__c(&len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}

/* ===== 文件 =====
 * 读取有缓冲，写入直接交给系统；标准输出经由 stdio，与 println 保持先后顺序 */

#define FILE_BUFFER 65536

typedef struct {
    int fd;
    char* buffer;       /* 首次读取时分配 */
    size_t pos, len;
} VlangFile;

static VlangFile g_stdio[3] = { { 0, NULL, 0, 0 }, { 1, NULL, 0, 0 }, { 2, NULL, 0, 0 } };

int64_t vlang_os_stdio(int32_t fd) { return (int64_t)(intptr_t)&g_stdio[fd]; }

static VlangFile* to_file(int64_t handle)
{
    if (!handle) g_errno = EBADF;  /* 已关闭 */
    return (VlangFile*)(intptr_t)handle;
}

static int64_t new_file(int fd)
{
    VlangFile* file = (VlangFile*)calloc(1, sizeof(VlangFile));
    file->fd = fd;
    return (int64_t)(intptr_t)file;
}

static int64_t vlang_os_open__c(const char* path, const char* mode)
{
    int flags = -1;
    if (!strcmp(mode, "r"))       flags = O_RDONLY;
    else if (!strcmp(mode, "w"))  flags = O_WRONLY | O_CREAT | O_TRUNC;
    else if (!strcmp(mode, "a"))  flags = O_WRONLY | O_CREAT | O_APPEND;
    else if (!strcmp(mode, "r+")) flags = O_RDWR;
    if (flags < 0) {
        g_errno = EINVAL;
        return 0;
    }
    VLANG_BLOCK_BEGIN();
    int fd = open(path, flags | O_CLOEXEC, 0666);
    VLANG_BLOCK_END();
    return check(fd) < 0 ? 0 : new_file(fd);
}

int64_t vlang_os_open(const void* path_ref, const void* mode_ref)
{
    return vlang_os_open__c(vlang_string_cstr(path_ref), vlang_string_cstr(mode_ref));
}

void vlang_os_file_close(int64_t handle)
{
    VlangFile* file = (VlangFile*)(intptr_t)handle;
    if (!file || (file >= g_stdio && file < g_stdio + 3)) return;
    close(file->fd);
    free(file->buffer);
    free(file);
}

static ssize_t read_some(int fd, char* data, size_t size)
{
    ssize_t n;
    VLANG_BLOCK_BEGIN();
    do n = read(fd, data, size); while (n < 0 && errno == EINTR);
    int saved = errno;
    VLANG_BLOCK_END();
    errno = saved;
    return n;
}

/* 缓冲区为空时读入一批；返回可用的字节数，结束为 0，出错为 -1 */
static ssize_t file_fill(VlangFile* file)
{
    if (file->pos < file->len) return (ssize_t)(file->len - file->pos);
    if (!file->buffer) file->buffer = (char*)malloc(FILE_BUFFER);
    ssize_t n = read_some(file->fd, file->buffer, FILE_BUFFER);
    file->pos = 0;
    file->len = n > 0 ? (size_t)n : 0;
    if (n < 0) g_errno = errno;
    return n;
}

static char* empty_result(int ok, int32_t* out_len)
{
    vlang_set_last_ok(ok);
    *out_len = 0;
    return (char*)calloc(1, 1);
}

static char* vlang_os_file_read__c(int64_t handle, int32_t max, int32_t* out_len)
{
    VlangFile* file = to_file(handle);
    if (!file) return empty_result(0, out_len);
    if (file == &g_stdio[0]) fflush(stdout);
    if (max <= 0) return empty_result(1, out_len);
    ssize_t n;
    char* data;
    if (file->pos == file->len && max >= FILE_BUFFER) {  /* 大块读取不经过缓冲区 */
        data = (char*)malloc((size_t)max + 1);
        n = read_some(file->fd, data, (size_t)max);
        if (n < 0) g_errno = errno;
    } else {
        n = file_fill(file);
        if (n > max) n = max;
        data = (char*)malloc((n > 0 ? (size_t)n : 0) + 1);
        if (n > 0) memcpy(data, file->buffer + file->pos, (size_t)n);
        if (n > 0) file->pos += (size_t)n;
    }
    vlang_set_last_ok(n >= 0);
    if (n < 0) n = 0;
    data[n] = '\0';
    *out_len = (int32_t)n;
    return data;
}

void* vlang_os_file_read(int64_t handle, int32_t max)
{
    int32_t len = 0;
    char* data = vlang_os_file_read__c(handle, max, &len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}

static char* vlang_os_file_read_all__c(int64_t handle, int32_t* out_len)
{
    VlangFile* file = to_file(handle);
    if (!file) return empty_result(0, out_len);
    if (file == &g_stdio[0]) fflush(stdout);
    size_t len = file->len - file->pos;
    size_t cap = len + 4096;
    char* data = (char*)malloc(cap + 1);
    if (len) memcpy(data, file->buffer + file->pos, len);
    file->pos = file->len;
    ssize_t n;
    while ((n = read_some(file->fd, data + len, cap - len)) > 0) {
        len += (size_t)n;
        if (len == cap) data = (char*)realloc(data, (cap *= 2) + 1);
    }
    if (n < 0 || len > INT32_MAX) {
        g_errno = n < 0 ? errno : EFBIG;
        free(data);
        return empty_result(0, out_len);
    }
    vlang_set_last_ok(1);
    data[len] = '\0';
    *out_len = (int32_t)len;
    return data;
}

void* vlang_os_file_read_all(int64_t handle)
{
    int32_t len = 0;
    char* data = vlang_os_file_read_all__c(handle, &len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}

/* 一行，不含行尾换行符；输入结束或出错时 last_ok 为 0 */
static char* vlang_os_file_readln__c(int64_t handle, int32_t* out_len)
{
    VlangFile* file = to_file(handle);
    if (!file) return empty_result(0, out_len);
    if (file == &g_stdio[0]) fflush(stdout);  /* 使未换行的提示先显示出来 */
    char* line = NULL;
    size_t len = 0, cap = 0;
    int found = 0;
    while (!found && file_fill(file) > 0) {
        const char* start = file->buffer + file->pos;
        size_t size = file->len - file->pos;
        const char* newline = (const char*)memchr(start, '\n', size);
        if (newline) size = (size_t)(newline - start);
        if (len + size + 1 > cap) {
            /* 按倍数增长：很长的一行不再是 O(L²) 的复制 */
            cap = cap ? cap * 2 : 128;
            if (cap < len + size + 1) cap = len + size + 1;
            line = (char*)realloc(line, cap);
        }
        memcpy(line + len, start, size);
        len += size;
        file->pos += size + (newline != NULL);
        found = newline != NULL;
    }
    if (!line) return empty_result(0, out_len);
    line[len] = '\0';
    vlang_set_last_ok(1);
    *out_len = (int32_t)len;
    return line;
}

void* vlang_os_file_readln(int64_t handle)
{
    int32_t len = 0;
    char* data = vlang_os_file_readln__c(handle, &len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}

void* vlang_readln(void) { return vlang_os_file_readln(vlang_os_stdio(0)); }

static int32_t vlang_os_file_write__c(int64_t handle, const char* data, int32_t len)
{
    VlangFile* file = to_file(handle);
    if (!file) return -1;
    if (file == &g_stdio[1]) return check(fwrite(data, 1, (size_t)len, stdout) == (size_t)len ? 0 : -1);
    VLANG_BLOCK_BEGIN();
    int32_t result = 0;
    while (len > 0 && result == 0) {
        ssize_t n = write(file->fd, data, (size_t)len);
        if (n < 0 && errno == EINTR) continue;
        result = check((int)(n < 0 ? -1 : 0));
        if (n > 0) { data += n; len -= (int32_t)n; }
    }
    VLANG_BLOCK_END();
    return result;
}

int32_t vlang_os_file_write(int64_t handle, const void* data_ref)
{
    return vlang_os_file_write__c(handle, vlang_string_cstr(data_ref), (int32_t)vlang_string_len(data_ref));
}

int32_t vlang_os_file_read_into(int64_t handle, const VlangSpan* buf)
{
    VlangFile* file = to_file(handle);
    if (!file || !buf) return -1;
    if (buf->len == 0) return 0;
    if (file == &g_stdio[0]) fflush(stdout);
    size_t want = (size_t)buf->len;
    if (want > (size_t)INT32_MAX) want = (size_t)INT32_MAX;
    size_t buffered = file->len - file->pos;
    if (buffered > 0) {
        size_t take = buffered < want ? buffered : want;
        memcpy(buf->ptr, file->buffer + file->pos, take);
        file->pos += take;
        return (int32_t)take;
    }
    ssize_t n = read_some(file->fd, (char*)buf->ptr, want);
    if (n < 0) {
        g_errno = errno;
        return -1;
    }
    return (int32_t)n;
}

int32_t vlang_os_file_write_bytes(int64_t handle, const VlangSpan* data)
{
    if (!data) return -1;
    if (data->len == 0) return 0;
    return vlang_os_file_write__c(handle, (const char*)data->ptr, (int32_t)data->len);
}

int32_t vlang_os_file_flush(int64_t handle)
{
    VlangFile* file = to_file(handle);
    if (!file) return -1;
    return file == &g_stdio[1] ? check(fflush(stdout)) : 0;
}

int32_t vlang_os_file_seek(int64_t handle, int64_t offset)
{
    VlangFile* file = to_file(handle);
    if (!file) return -1;
    file->pos = file->len = 0;
    return check(lseek(file->fd, (off_t)offset, SEEK_SET) < 0 ? -1 : 0);
}

int32_t vlang_os_file_is_terminal(int64_t handle)
{
    VlangFile* file = to_file(handle);
    return file && isatty(file->fd);
}

static _Thread_local struct stat g_stat;

static int32_t vlang_os_stat__c(const char* path, int32_t follow)
{
    return check(follow ? stat(path, &g_stat) : lstat(path, &g_stat));
}

int32_t vlang_os_stat(const void* path_ref, int32_t follow)
{
    return vlang_os_stat__c(vlang_string_cstr(path_ref), follow);
}

/* 最近一次 stat 的字段，顺序见 os_module.h 的 __stat */
int64_t vlang_os_stat_field(int32_t index)
{
    const struct stat* st = &g_stat;
    switch (index) {
    case 0:  return st->st_size;
    case 1:  return st->st_mode & 07777;
    case 2:
        return S_ISREG(st->st_mode) ? 'f' : S_ISDIR(st->st_mode) ? 'd' : S_ISLNK(st->st_mode) ? 'l'
             : S_ISCHR(st->st_mode) ? 'c' : S_ISBLK(st->st_mode) ? 'b' : S_ISFIFO(st->st_mode) ? 'p' : 's';
    case 3:  return st->st_uid;
    case 4:  return st->st_gid;
    case 5:  return st->st_nlink;
    case 6:  return (int64_t)st->st_ino;
    case 7:  return (int64_t)st->st_dev;
    case 8:  return (int64_t)st->st_rdev;
    case 9:  return st->st_blocks;
    case 10: return st->st_atime;
    case 11: return st->st_mtime;
    default: return st->st_ctime;
    }
}

static int compare_names(const void* a, const void* b)
{
    return strcmp(vlang_string_cstr(*(void* const*)a), vlang_string_cstr(*(void* const*)b));
}

static void* vlang_os_list_dir__c(const char* path)
{
    void* list = new_list();
    DIR* dir = opendir(path);
    struct dirent* entry = NULL;
    errno = 0;
    while (dir && (entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) push_string(list, entry->d_name);
        errno = 0;
    }
    if (errno || !dir) g_errno = errno;
    vlang_set_last_ok(dir && !errno);
    if (dir) closedir(dir);
    int64_t count = vlang_vector_len(list);
    if (count > 1) qsort(vlang_vector_get(list, 0), (size_t)count, sizeof(void*), compare_names);
    return list;
}

void* vlang_os_list_dir(const void* path_ref)
{
    return vlang_os_list_dir__c(vlang_string_cstr(path_ref));
}

static int32_t vlang_os_mkdir__c(const char* path) { return check(mkdir(path, 0777)); }

int32_t vlang_os_mkdir(const void* path_ref)
{
    return vlang_os_mkdir__c(vlang_string_cstr(path_ref));
}

static int32_t vlang_os_remove__c(const char* path)
{
    struct stat st;
    if (lstat(path, &st) < 0) return check(-1);
    return check(S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path));
}

int32_t vlang_os_remove(const void* path_ref)
{
    return vlang_os_remove__c(vlang_string_cstr(path_ref));
}

static int32_t vlang_os_rename__c(const char* from, const char* to) { return check(rename(from, to)); }

int32_t vlang_os_rename(const void* from_ref, const void* to_ref)
{
    return vlang_os_rename__c(vlang_string_cstr(from_ref), vlang_string_cstr(to_ref));
}
static int32_t vlang_os_chmod__c(const char* path, int32_t mode) { return check(chmod(path, (mode_t)mode)); }

int32_t vlang_os_chmod(const void* path_ref, int32_t mode)
{
    return vlang_os_chmod__c(vlang_string_cstr(path_ref), mode);
}
static int32_t vlang_os_chown__c(const char* path, int32_t uid, int32_t gid) { return check(chown(path, (uid_t)uid, (gid_t)gid)); }

int32_t vlang_os_chown(const void* path_ref, int32_t uid, int32_t gid)
{
    return vlang_os_chown__c(vlang_string_cstr(path_ref), uid, gid);
}
static int32_t vlang_os_symlink__c(const char* target, const char* path) { return check(symlink(target, path)); }

int32_t vlang_os_symlink(const void* target_ref, const void* path_ref)
{
    return vlang_os_symlink__c(vlang_string_cstr(target_ref), vlang_string_cstr(path_ref));
}
static int32_t vlang_os_link__c(const char* target, const char* path) { return check(link(target, path)); }

int32_t vlang_os_link(const void* target_ref, const void* path_ref)
{
    return vlang_os_link__c(vlang_string_cstr(target_ref), vlang_string_cstr(path_ref));
}

static int32_t vlang_os_set_times__c(const char* path, int64_t atime, int64_t mtime)
{
    struct timespec times[2] = { { (time_t)atime, 0 }, { (time_t)mtime, 0 } };
    return check(utimensat(AT_FDCWD, path, times, 0));
}

int32_t vlang_os_set_times(const void* path_ref, int64_t atime, int64_t mtime)
{
    return vlang_os_set_times__c(vlang_string_cstr(path_ref), atime, mtime);
}

static char* vlang_os_readlink__c(const char* path, int32_t* out_len)
{
    char target[4096];
    ssize_t n = readlink(path, target, sizeof(target));
    if (check(n < 0 ? -1 : 0) < 0) return empty_result(0, out_len);
    vlang_set_last_ok(1);
    *out_len = (int32_t)n;
    return strndup(target, (size_t)n);
}

void* vlang_os_readlink(const void* path_ref)
{
    int32_t len = 0;
    char* data = vlang_os_readlink__c(vlang_string_cstr(path_ref), &len);
    void* result = len ? vlang_string_new(data, (uint64_t)len) : NULL;
    free(data);
    return result;
}

/* ===== 进程 ===== */

static _Thread_local int64_t g_pipe_writer = 0;

/* 返回读端，写端由紧接着的 vlang_os_pipe_writer 取得 */
int64_t vlang_os_pipe(void)
{
    int fds[2];
#ifdef __APPLE__
    if (check(pipe(fds)) < 0) return 0;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
#else
    if (check(pipe2(fds, O_CLOEXEC)) < 0) return 0;
#endif
    g_pipe_writer = new_file(fds[1]);
    return new_file(fds[0]);
}

int64_t vlang_os_pipe_writer(void) { return g_pipe_writer; }

int32_t vlang_os_start(void* command, int64_t input, int64_t output)
{
    const int64_t count = vlang_vector_len(command);
    if (count <= 0) { g_errno = EINVAL; return -1; }   /* posix_spawnp needs argv[0] */
    char** argv = (char**)calloc((size_t)count + 1, sizeof(char*));
    for (int64_t i = 0; i < count; ++i) {
        argv[i] = (char*)vlang_string_cstr(*(void**)vlang_vector_get(command, i));
    }
    fflush(stdout);
    fflush(stderr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    const VlangFile* files[2] = { (VlangFile*)(intptr_t)input, (VlangFile*)(intptr_t)output };
    for (int fd = 0; fd < 2; ++fd) {
        if (files[fd] && files[fd]->fd != fd) posix_spawn_file_actions_adddup2(&actions, files[fd]->fd, fd);
    }
    /* 子进程从未屏蔽任何信号的状态开始；处理函数在 exec 时自动还原 */
    posix_spawnattr_t attributes;
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setsigmask(&attributes, &none);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK);

    pid_t pid = -1;
    const int failure = posix_spawnp(&pid, argv[0], &actions, &attributes, argv, environ);
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&actions);
    free(argv);
    if (failure) g_errno = failure;
    return failure ? -1 : (int32_t)pid;
}

int32_t vlang_os_wait(int32_t pid)
{
    int status = 0;
    pid_t result;
    VLANG_BLOCK_BEGIN();
    do result = waitpid(pid, &status, 0); while (result < 0 && errno == EINTR);
    int saved = errno;
    VLANG_BLOCK_END();
    errno = saved;
    if (check(result < 0 ? -1 : 0) < 0) return -1;
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}

/* ===== 信号 =====
 * 处理函数只把编号写入管道，由专门的线程转交给各个 channel */

#define SIGNAL_COUNT 32

/* 下标为 Linux 编号；本系统没有的信号为 0 */
static const int g_native_signals[SIGNAL_COUNT] = {
    0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1, SIGSEGV, SIGUSR2,
    SIGPIPE, SIGALRM, SIGTERM, 0, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGURG, SIGXCPU,
    SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO,
#ifdef SIGPWR
    SIGPWR,
#else
    0,
#endif
    SIGSYS
};

typedef struct Listener {
    void* channel;
    int32_t signal;
    struct Listener* next;
} Listener;

static int g_signal_pipe[2] = { -1, -1 };
static Listener* g_listeners = NULL;
static pthread_mutex_t g_signal_lock = PTHREAD_MUTEX_INITIALIZER;

static void on_signal(int native)
{
    int saved = errno;
    unsigned char byte = 0;
    for (int i = 1; i < SIGNAL_COUNT; ++i) {
        if (g_native_signals[i] == native) byte = (unsigned char)i;
    }
    ssize_t ignored = write(g_signal_pipe[1], &byte, 1);
    (void)ignored;
    errno = saved;
}

static void* deliver_signals(void* unused)
{
    unsigned char byte;
    (void)unused;
    for (;;) {
        if (read(g_signal_pipe[0], &byte, 1) != 1) continue;
        pthread_mutex_lock(&g_signal_lock);
        for (Listener* item = g_listeners; item; item = item->next) {
            int32_t signal = byte;
            /* 没有人接收时丢弃，不能阻塞其他信号 */
            if (item->signal == signal && !vlang_channel_closed(item->channel)) vlang_channel_try_send(item->channel, &signal);
        }
        pthread_mutex_unlock(&g_signal_lock);
    }
    return NULL;
}

static int native_signal(int32_t signal)
{
    return signal > 0 && signal < SIGNAL_COUNT ? g_native_signals[signal] : 0;
}

int32_t vlang_os_notify(void* channel, int32_t signal)
{
    const int native = native_signal(signal);
    if (!native) return 0;
    pthread_mutex_lock(&g_signal_lock);
    if (g_signal_pipe[0] < 0) {
        pthread_t thread;
        sigset_t all, old;
        if (pipe(g_signal_pipe) < 0) {
            pthread_mutex_unlock(&g_signal_lock);
            return check(-1);
        }
        for (int i = 0; i < 2; ++i) fcntl(g_signal_pipe[i], F_SETFD, FD_CLOEXEC);
        fcntl(g_signal_pipe[1], F_SETFL, O_NONBLOCK);
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &old);
        pthread_create(&thread, NULL, deliver_signals, NULL);
        pthread_detach(thread);
        pthread_sigmask(SIG_SETMASK, &old, NULL);
    }
    Listener* item = (Listener*)malloc(sizeof(Listener));
    vlang_retain(channel);
    item->channel = channel;
    item->signal = signal;
    item->next = g_listeners;
    g_listeners = item;
    pthread_mutex_unlock(&g_signal_lock);

    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    return check(sigaction(native, &action, NULL));
}

int32_t vlang_os_kill(int32_t pid, int32_t signal)
{
    const int native = native_signal(signal);
    if (signal && !native) {
        g_errno = EINVAL;
        return -1;
    }
    return check(kill(pid, native));
}

/* ===== 终端 ===== */

/* 列数在高 16 位，行数在低 16 位 */
int32_t vlang_os_terminal_size(void)
{
    struct winsize size;
    for (int fd = 0; fd < 3; ++fd) {
        if (ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) return (int32_t)(size.ws_col << 16 | size.ws_row);
    }
    if (errno == 0) errno = ENOTTY;
    return check(-1);
}

static struct termios g_saved_termios;
static int g_raw = 0;

static void restore_terminal(void)
{
    if (g_raw) tcsetattr(0, TCSAFLUSH, &g_saved_termios);
    g_raw = 0;
}

int32_t vlang_os_raw_mode(int32_t enable)
{
    static int registered = 0;
    if (!enable) {
        restore_terminal();
        return 0;
    }
    if (g_raw) return 0;
    if (tcgetattr(0, &g_saved_termios) < 0) return check(-1);
    struct termios raw = g_saved_termios;
    raw.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSAFLUSH, &raw) < 0) return check(-1);
    g_raw = 1;
    if (!registered) atexit(restore_terminal);
    registered = 1;
    return 0;
}

/* ===== sys：薄的 POSIX 层（import sys;，include/os_module.h 的 sysModuleSource） =====
 * 与 os 相同的约定：失败返回 -1，原因用 vlang_os_errno 取得。
 * 常量一律采用 Linux 的编号；其他系统在这里转换，没有对应功能（epoll、memfd、eventfd、timerfd、封印）时以 ENOSYS 失败。 */
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#ifdef __linux__
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#endif

static int64_t sys_ret(int64_t result)
{
    if (result < 0) g_errno = errno;
    return result < 0 ? -1 : result;
}

__attribute__((unused)) static int32_t sys_nosys(void)
{
    g_errno = ENOSYS;
    return -1;
}

int32_t vlang_os_file_fd(int64_t handle)
{
    VlangFile* file = (VlangFile*)(intptr_t)handle;
    return file ? file->fd : -1;
}

int64_t vlang_os_from_fd(int32_t fd)
{
    if (fd < 0) {
        g_errno = EBADF;
        return 0;
    }
    return new_file(fd);
}

int64_t vlang_sys_mmap(int64_t len, int32_t prot, int32_t flags, int32_t fd, int64_t offset)
{
    int native = 0;
    if (flags & 0x01) native |= MAP_SHARED;
    if (flags & 0x02) native |= MAP_PRIVATE;
    if (flags & 0x20) native |= MAP_ANON;
    void* p = mmap(0, (size_t)len, prot, native, fd, (off_t)offset);
    if (p == MAP_FAILED) {
        g_errno = errno;
        return -1;
    }
    return (int64_t)(intptr_t)p;
}

int32_t vlang_sys_munmap(int64_t addr, int64_t len)
{
    return (int32_t)sys_ret(munmap((void*)(intptr_t)addr, (size_t)len));
}

int32_t vlang_sys_ioctl(int32_t fd, int64_t request, int64_t arg)
{
    return (int32_t)sys_ret(ioctl(fd, (unsigned long)request, (void*)(intptr_t)arg));
}

/* fds 指向 count 个 sys.PollFd，布局与 struct pollfd 相同 */
int32_t vlang_sys_poll(int64_t fds, int64_t count, int32_t timeout_ms)
{
    VLANG_BLOCK_BEGIN();
    int r = poll((struct pollfd*)(intptr_t)fds, (nfds_t)count, timeout_ms);
    VLANG_BLOCK_END();
    return (int32_t)sys_ret(r);
}

int32_t vlang_sys_epoll_create(void)
{
#ifdef __linux__
    return (int32_t)sys_ret(epoll_create1(EPOLL_CLOEXEC));
#else
    return sys_nosys();
#endif
}

int32_t vlang_sys_epoll_ctl(int32_t epfd, int32_t op, int32_t fd, int64_t events, int64_t data)
{
#ifdef __linux__
    struct epoll_event ev = { .events = (uint32_t)events, .data.u64 = (uint64_t)data };
    return (int32_t)sys_ret(epoll_ctl(epfd, op, fd, &ev));
#else
    (void)epfd; (void)op; (void)fd; (void)events; (void)data;
    return sys_nosys();
#endif
}

/* out 指向 max 个 sys.EpollEvent { u32 events; u64 data; }（16 字节）；struct epoll_event 在 x86-64 上是紧凑布局，所以逐个转换 */
typedef struct { uint32_t events; uint64_t data; } SysEpollEvent;

int32_t vlang_sys_epoll_wait(int32_t epfd, int64_t out, int64_t max, int32_t timeout_ms)
{
#ifdef __linux__
    struct epoll_event local[64];
    if (max > 64) max = 64;
    if (max <= 0) {
        g_errno = EINVAL;
        return -1;
    }
    VLANG_BLOCK_BEGIN();
    int n = epoll_wait(epfd, local, (int)max, timeout_ms);
    VLANG_BLOCK_END();
    if (n < 0) return (int32_t)sys_ret(n);
    SysEpollEvent* dst = (SysEpollEvent*)(intptr_t)out;
    for (int i = 0; i < n; ++i) {
        dst[i].events = local[i].events;
        dst[i].data = local[i].data.u64;
    }
    return n;
#else
    (void)epfd; (void)out; (void)max; (void)timeout_ms;
    return sys_nosys();
#endif
}

int32_t vlang_sys_memfd_create(const void* name_ref, int32_t flags)
{
#ifdef __linux__
    return (int32_t)sys_ret(memfd_create(vlang_string_cstr(name_ref), (unsigned)flags | MFD_CLOEXEC));
#else
    (void)name_ref; (void)flags;
    return sys_nosys();
#endif
}

int32_t vlang_sys_fcntl(int32_t fd, int32_t cmd, int64_t arg)
{
    return (int32_t)sys_ret(fcntl(fd, cmd, (long)arg));
}

static int32_t sys_set_flag(int32_t fd, int get, int set, int flag, int32_t on)
{
    int flags = fcntl(fd, get);
    if (flags < 0) return (int32_t)sys_ret(flags);
    flags = on ? (flags | flag) : (flags & ~flag);
    return (int32_t)sys_ret(fcntl(fd, set, flags));
}

int32_t vlang_sys_set_nonblocking(int32_t fd, int32_t on) { return sys_set_flag(fd, F_GETFL, F_SETFL, O_NONBLOCK, on); }
int32_t vlang_sys_set_cloexec(int32_t fd, int32_t on) { return sys_set_flag(fd, F_GETFD, F_SETFD, FD_CLOEXEC, on); }

int32_t vlang_sys_add_seals(int32_t fd, int32_t seals)
{
#ifdef F_ADD_SEALS
    return (int32_t)sys_ret(fcntl(fd, F_ADD_SEALS, seals));
#else
    (void)fd; (void)seals;
    return sys_nosys();
#endif
}

int32_t vlang_sys_get_seals(int32_t fd)
{
#ifdef F_GET_SEALS
    return (int32_t)sys_ret(fcntl(fd, F_GET_SEALS));
#else
    (void)fd;
    return sys_nosys();
#endif
}

int32_t vlang_sys_ftruncate(int32_t fd, int64_t len) { return (int32_t)sys_ret(ftruncate(fd, (off_t)len)); }
int32_t vlang_sys_close(int32_t fd) { return (int32_t)sys_ret(close(fd)); }

int64_t vlang_sys_read(int32_t fd, const VlangSpan* buf)
{
    VLANG_BLOCK_BEGIN();
    ssize_t n = read(fd, buf->ptr, (size_t)buf->len);
    VLANG_BLOCK_END();
    return sys_ret(n);
}

int64_t vlang_sys_write(int32_t fd, const VlangSpan* data)
{
    VLANG_BLOCK_BEGIN();
    ssize_t n = write(fd, data->ptr, (size_t)data->len);
    VLANG_BLOCK_END();
    return sys_ret(n);
}

int32_t vlang_sys_eventfd(int32_t initial, int32_t flags)
{
#ifdef __linux__
    return (int32_t)sys_ret(eventfd((unsigned)initial, flags | EFD_CLOEXEC));
#else
    (void)initial; (void)flags;
    return sys_nosys();
#endif
}

int32_t vlang_sys_timerfd_create(int32_t flags)
{
#ifdef __linux__
    return (int32_t)sys_ret(timerfd_create(CLOCK_MONOTONIC, flags | TFD_CLOEXEC));
#else
    (void)flags;
    return sys_nosys();
#endif
}

int32_t vlang_sys_timerfd_set(int32_t fd, int64_t initial_ns, int64_t interval_ns)
{
#ifdef __linux__
    struct itimerspec spec = {
        .it_interval = { (time_t)(interval_ns / 1000000000), (long)(interval_ns % 1000000000) },
        .it_value = { (time_t)(initial_ns / 1000000000), (long)(initial_ns % 1000000000) },
    };
    return (int32_t)sys_ret(timerfd_settime(fd, 0, &spec, 0));
#else
    (void)fd; (void)initial_ns; (void)interval_ns;
    return sys_nosys();
#endif
}

int64_t vlang_sys_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int sys_socket_type(int32_t type)
{
    /* Linux 编号：1 SOCK_STREAM、2 SOCK_DGRAM、5 SOCK_SEQPACKET */
    switch (type) {
    case 1: return SOCK_STREAM;
    case 2: return SOCK_DGRAM;
    case 5: return SOCK_SEQPACKET;
    default: return -1;
    }
}

static int sys_cloexec_socket(int type)
{
#ifdef SOCK_CLOEXEC
    return socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, type, 0);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
#endif
}

static int sys_unix_address(const char* path, struct sockaddr_un* addr)
{
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr->sun_path)) {
        g_errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(addr->sun_path, path);
    return 0;
}

int32_t vlang_sys_unix_listen(const void* path_ref, int32_t type, int32_t backlog)
{
    const int native = sys_socket_type(type);
    struct sockaddr_un addr;
    if (native < 0) {
        g_errno = EINVAL;
        return -1;
    }
    if (sys_unix_address(vlang_string_cstr(path_ref), &addr) < 0) return -1;
    int fd = sys_cloexec_socket(native);
    if (fd < 0) return (int32_t)sys_ret(fd);
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(fd, backlog) < 0) {
        g_errno = errno;
        close(fd);
        return -1;
    }
    return fd;
}

int32_t vlang_sys_unix_connect(const void* path_ref, int32_t type)
{
    const int native = sys_socket_type(type);
    struct sockaddr_un addr;
    if (native < 0) {
        g_errno = EINVAL;
        return -1;
    }
    if (sys_unix_address(vlang_string_cstr(path_ref), &addr) < 0) return -1;
    int fd = sys_cloexec_socket(native);
    if (fd < 0) return (int32_t)sys_ret(fd);
    VLANG_BLOCK_BEGIN();
    int r = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    VLANG_BLOCK_END();
    if (r < 0) {
        g_errno = errno;
        close(fd);
        return -1;
    }
    return fd;
}

int32_t vlang_sys_accept(int32_t fd)
{
    VLANG_BLOCK_BEGIN();
    int client = accept(fd, 0, 0);
    VLANG_BLOCK_END();
    if (client >= 0) fcntl(client, F_SETFD, FD_CLOEXEC);
    return (int32_t)sys_ret(client);
}

/* 成功时返回 fds[0] | fds[1] << 32 */
int64_t vlang_sys_socketpair(int32_t type)
{
    const int native = sys_socket_type(type);
    int fds[2];
    if (native < 0) {
        g_errno = EINVAL;
        return -1;
    }
    if (socketpair(AF_UNIX, native, 0, fds) < 0) return sys_ret(-1);
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return (int64_t)(uint32_t)fds[0] | ((int64_t)(uint32_t)fds[1] << 32);
}

#define SYS_MAX_FDS 32

/* 发送 data 的字节，并用 SCM_RIGHTS 附带 count 个 fd（fds 指向 int32） */
int64_t vlang_sys_send_fds(int32_t fd, const VlangSpan* data, int64_t fds, int64_t count)
{
    if (count < 0 || count > SYS_MAX_FDS) {
        g_errno = EINVAL;
        return -1;
    }
    char dummy = 0;
    struct iovec iov = { data->len ? data->ptr : &dummy, data->len ? (size_t)data->len : 1 };
    union { struct cmsghdr align; char buf[CMSG_SPACE(sizeof(int) * SYS_MAX_FDS)]; } control;
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (count > 0) {
        msg.msg_control = control.buf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)count);
        struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)count);
        memcpy(CMSG_DATA(c), (const void*)(intptr_t)fds, sizeof(int) * (size_t)count);
    }
    VLANG_BLOCK_BEGIN();
    ssize_t n = sendmsg(fd, &msg, 0);
    VLANG_BLOCK_END();
    return sys_ret(n);
}

static _Thread_local int32_t g_received_fds = 0;

int32_t vlang_sys_received_fds(void) { return g_received_fds; }

/* 接收至多 buf.len 字节；收到的 fd 写入 fds（至多 max 个，多出的关闭），个数由 vlang_sys_received_fds 取得 */
int64_t vlang_sys_recv_fds(int32_t fd, const VlangSpan* buf, int64_t fds, int64_t max)
{
    g_received_fds = 0;
    struct iovec iov = { buf->ptr, (size_t)buf->len };
    union { struct cmsghdr align; char buf[CMSG_SPACE(sizeof(int) * SYS_MAX_FDS)]; } control;
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.buf;
    msg.msg_controllen = sizeof(control.buf);
    int flags = 0;
#ifdef MSG_CMSG_CLOEXEC
    flags |= MSG_CMSG_CLOEXEC;
#endif
    VLANG_BLOCK_BEGIN();
    ssize_t n = recvmsg(fd, &msg, flags);
    VLANG_BLOCK_END();
    if (n < 0) return sys_ret(n);
    int32_t* out = (int32_t*)(intptr_t)fds;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        const size_t k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const int* got = (const int*)CMSG_DATA(c);
        for (size_t i = 0; i < k; ++i) {
            int received;
            memcpy(&received, got + i, sizeof(int));
#ifndef MSG_CMSG_CLOEXEC
            fcntl(received, F_SETFD, FD_CLOEXEC);
#endif
            if (g_received_fds < max) {
                out[g_received_fds++] = received;
            } else {
                close(received);
            }
        }
    }
    return n;
}
