/*
 * vlang_os.c - POSIX / vOS system runtime module (import os;)
 *
 * Provides argv/argc, environment variables, process info/spawn,
 * and file/directory I/O for vLang programs on vOS RV64 and POSIX hosts.
 */

#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
/* macOS 在定义 _POSIX_C_SOURCE 后会隐藏 DT_DIR 等扩展，需显式开启 */
#define _DARWIN_C_SOURCE
#endif

#include "vlang_runtime.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if !defined(__riscv) && !defined(_WIN32)
#include <sys/wait.h>
#endif

static int32_t g_argc = 0;
static char** g_argv = NULL;

static char* dup_cstr(const char* s, int32_t* out_len)
{
    if (!s) {
        s = "";
    }
    size_t len = strlen(s);
    char* buf = (char*)malloc(len + 1);
    if (!buf) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    memcpy(buf, s, len + 1);
    if (out_len) *out_len = (int32_t)len;
    return buf;
}

void vlang_os_init_args(int32_t argc, char** argv)
{
    g_argc = argc;
    g_argv = argv;
}

int32_t vlang_os_argc(void)
{
    return g_argc;
}

char* vlang_os_argv(int32_t idx, int32_t* out_len)
{
    if (!g_argv || idx < 0 || idx >= g_argc) {
        return dup_cstr("", out_len);
    }
    return dup_cstr(g_argv[idx], out_len);
}

char* vlang_os_getenv(const char* name, int32_t* out_len)
{
    if (!name || !name[0]) {
        return dup_cstr("", out_len);
    }
    const char* val = getenv(name);
    return dup_cstr(val ? val : "", out_len);
}

int32_t vlang_os_getpid(void)
{
    return (int32_t)getpid();
}

char* vlang_os_getcwd(int32_t* out_len)
{
    char buf[256];
    if (!getcwd(buf, sizeof(buf))) {
        return dup_cstr("", out_len);
    }
    return dup_cstr(buf, out_len);
}

int32_t vlang_os_chdir(const char* path)
{
    if (!path) return -1;
    return chdir(path) == 0 ? 0 : -1;
}

char* vlang_os_read_file(const char* path, int32_t* out_len)
{
    if (!path) {
        return dup_cstr("", out_len);
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return dup_cstr("", out_len);
    }

    size_t cap = 256;
    size_t len = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) {
        fclose(fp);
        if (out_len) *out_len = 0;
        return NULL;
    }

    for (;;) {
        if (len + 256 >= cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) {
                free(buf);
                fclose(fp);
                if (out_len) *out_len = 0;
                return NULL;
            }
            buf = nb;
        }
        size_t n = fread(buf + len, 1, cap - len - 1, fp);
        len += n;
        if (n == 0) {
            break;
        }
    }
    fclose(fp);

    buf[len] = '\0';
    if (out_len) *out_len = (int32_t)len;
    return buf;
}

static int32_t write_file_mode(const char* path, const char* data, int32_t len, const char* mode)
{
    if (!path) return -1;
    FILE* fp = fopen(path, mode);
    if (!fp) return -1;
    size_t written = 0;
    if (data && len > 0) {
        written = fwrite(data, 1, (size_t)len, fp);
    }
    fclose(fp);
    return (int32_t)written;
}

int32_t vlang_os_write_file(const char* path, const char* data, int32_t len)
{
    return write_file_mode(path, data, len, "wb");
}

int32_t vlang_os_append_file(const char* path, const char* data, int32_t len)
{
    return write_file_mode(path, data, len, "ab");
}

int32_t vlang_os_exists(const char* path)
{
    if (!path) return 0;
    struct stat st;
    return stat(path, &st) == 0 ? 1 : 0;
}

int32_t vlang_os_is_dir(const char* path)
{
    if (!path) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode) ? 1 : 0;
}

int32_t vlang_os_file_size(const char* path)
{
    if (!path) return -1;
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (int32_t)st.st_size;
}

int32_t vlang_os_mkdir(const char* path)
{
    if (!path) return -1;
    return mkdir(path, 0755) == 0 ? 0 : -1;
}

int32_t vlang_os_remove(const char* path)
{
    if (!path) return -1;
    if (unlink(path) == 0) return 0;
    if (rmdir(path) == 0) return 0;
    return -1;
}

int32_t vlang_os_rename(const char* old_path, const char* new_path)
{
    if (!old_path || !new_path) return -1;
    return rename(old_path, new_path) == 0 ? 0 : -1;
}

char* vlang_os_list_dir(const char* path, int32_t* out_len)
{
    if (!path || !path[0]) {
        path = ".";
    }
    DIR* dir = opendir(path);
    if (!dir) {
        return dup_cstr("", out_len);
    }

    size_t cap = 256;
    size_t len = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) {
        closedir(dir);
        if (out_len) *out_len = 0;
        return NULL;
    }

    struct dirent* de;
    while ((de = readdir(dir)) != NULL) {
        size_t nlen = strlen(de->d_name);
        int is_dir = (de->d_type == DT_DIR);
        size_t need = nlen + (is_dir ? 2 : 1);
        while (len + need + 1 > cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) {
                free(buf);
                closedir(dir);
                if (out_len) *out_len = 0;
                return NULL;
            }
            buf = nb;
        }
        memcpy(buf + len, de->d_name, nlen);
        len += nlen;
        if (is_dir) {
            buf[len++] = '/';
        }
        buf[len++] = '\n';
    }
    closedir(dir);

    buf[len] = '\0';
    if (out_len) *out_len = (int32_t)len;
    return buf;
}

int32_t vlang_os_spawn(const char* path)
{
    if (!path || !path[0]) return -1;
#if defined(__riscv)
    const char* argv[2] = { path, NULL };
    register long a0 __asm__("a0") = (long)path;
    register long a1 __asm__("a1") = (long)argv;
    register long a7 __asm__("a7") = 400; /* SYS_vos_spawn */
    __asm__ __volatile__("ecall" : "+r"(a0) : "r"(a1), "r"(a7) : "memory");
    if (a0 <= 0) {
        return -1;
    }
    int wstatus = 0;
    register long w0 __asm__("a0") = a0;
    register long w1 __asm__("a1") = (long)&wstatus;
    register long w2 __asm__("a2") = 0;
    register long w3 __asm__("a3") = 0;
    register long w7 __asm__("a7") = 260; /* SYS_wait4 */
    __asm__ __volatile__("ecall" : "+r"(w0) : "r"(w1), "r"(w2), "r"(w3), "r"(w7) : "memory");
    return (int32_t)((wstatus >> 8) & 0xff);
#elif !defined(_WIN32)
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execl(path, path, (char*)NULL);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#else
    return -1;
#endif
}

char* vlang_os_read_stdin(int32_t* out_len)
{
    size_t cap = 256;
    size_t len = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) {
        if (out_len) *out_len = 0;
        return NULL;
    }

    for (;;) {
        if (len + 256 >= cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) {
                free(buf);
                if (out_len) *out_len = 0;
                return NULL;
            }
            buf = nb;
        }
        size_t n = fread(buf + len, 1, cap - len - 1, stdin);
        len += n;
        if (n == 0) {
            break;
        }
    }

    buf[len] = '\0';
    if (out_len) *out_len = (int32_t)len;
    return buf;
}

int32_t vlang_os_stoi(const char* s)
{
    if (!s) return 0;
    return (int32_t)atoi(s);
}

int32_t vlang_os_print(const char* data, int32_t len)
{
    if (!data || len <= 0) return 0;
    return (int32_t)fwrite(data, 1, (size_t)len, stdout);
}
