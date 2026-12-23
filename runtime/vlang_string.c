#include "vlang_runtime.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>

/* ===== String methods runtime =====
 * vLang strings are { i32 len, i8* data }.
 * Functions that return a new string return a malloc'd char*
 * and write the new length to *out_len.
 */

/* substr(data, data_len, pos, sub_len, out_len) → char*  */
char* vlang_string_substr(const char* data, int32_t data_len,
                        int32_t pos, int32_t sub_len,
                        int32_t* out_len)
{
    if (pos < 0) pos = 0;
    if (pos >= data_len) {
        *out_len = 0;
        char* r = (char*)malloc(1);
        r[0] = '\0';
        return r;
    }
    if (sub_len < 0 || pos + sub_len > data_len)
        sub_len = data_len - pos;
    *out_len = sub_len;
    char* r = (char*)malloc((size_t)sub_len + 1);
    memcpy(r, data + pos, (size_t)sub_len);
    r[sub_len] = '\0';
    return r;
}

/* find(haystack, haystack_len, needle, needle_len) → int32_t index, -1 if not found */
int32_t vlang_string_find(const char* haystack, int32_t haystack_len,
                        const char* needle, int32_t needle_len)
{
    (void)haystack_len;
    (void)needle_len;
    const char* p = strstr(haystack, needle);
    if (!p) return -1;
    return (int32_t)(p - haystack);
}

/* char_at(data, data_len, index) → int32_t ASCII value, -1 if out of range */
int32_t vlang_string_char_at(const char* data, int32_t data_len, int32_t index)
{
    if (index < 0 || index >= data_len) return -1;
    return (int32_t)(unsigned char)data[index];
}

/* to_upper(data, data_len, out_len) → char* (malloc'd) */
char* vlang_string_to_upper(const char* data, int32_t data_len, int32_t* out_len)
{
    *out_len = data_len;
    char* r = (char*)malloc((size_t)data_len + 1);
    for (int32_t i = 0; i < data_len; ++i)
        r[i] = (char)toupper((unsigned char)data[i]);
    r[data_len] = '\0';
    return r;
}

/* to_lower(data, data_len, out_len) → char* (malloc'd) */
char* vlang_string_to_lower(const char* data, int32_t data_len, int32_t* out_len)
{
    *out_len = data_len;
    char* r = (char*)malloc((size_t)data_len + 1);
    for (int32_t i = 0; i < data_len; ++i)
        r[i] = (char)tolower((unsigned char)data[i]);
    r[data_len] = '\0';
    return r;
}

/* replace(data, data_len, old_s, old_len, new_s, new_len, out_len) → char*
 * Replaces the FIRST occurrence of old_s in data. Returns data copy if not found. */
char* vlang_string_replace(const char* data, int32_t data_len,
                         const char* old_s, int32_t old_len,
                         const char* new_s, int32_t new_len,
                         int32_t* out_len)
{
    const char* p = strstr(data, old_s);
    if (!p) {
        /* no match — return a copy */
        *out_len = data_len;
        char* r = (char*)malloc((size_t)data_len + 1);
        memcpy(r, data, (size_t)data_len + 1);
        return r;
    }
    int32_t prefix = (int32_t)(p - data);
    int32_t result_len = data_len - old_len + new_len;
    *out_len = result_len;
    char* r = (char*)malloc((size_t)result_len + 1);
    memcpy(r, data, (size_t)prefix);
    memcpy(r + prefix, new_s, (size_t)new_len);
    memcpy(r + prefix + new_len, p + old_len, (size_t)(data_len - prefix - old_len));
    r[result_len] = '\0';
    return r;
}

/* contains(haystack, haystack_len, needle, needle_len) → int32_t (0 or 1) */
int32_t vlang_string_contains(const char* haystack, int32_t haystack_len,
                            const char* needle, int32_t needle_len)
{
    (void)haystack_len;
    (void)needle_len;
    return strstr(haystack, needle) ? 1 : 0;
}

/* readln(out_len) → char*  — reads one line from stdin */
char* vlang_readln(int32_t* out_len)
{
    char buf[4096];
    if (!fgets(buf, sizeof(buf), stdin)) {
        *out_len = 0;
        char* r = (char*)malloc(1);
        r[0] = '\0';
        return r;
    }
    int32_t len = (int32_t)strlen(buf);
    /* strip trailing newline */
    while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r')) len--;
    char* r = (char*)malloc((size_t)len + 1);
    memcpy(r, buf, (size_t)len);
    r[len] = '\0';
    *out_len = len;
    return r;
}

/* itos(val, out_len) → char*  — convert int to string */
char* vlang_itos(int32_t val, int32_t* out_len)
{
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%d", val);
    if (n < 0) n = 0;
    *out_len = (int32_t)n;
    char* r = (char*)malloc((size_t)n + 1);
    memcpy(r, buf, (size_t)n);
    r[n] = '\0';
    return r;
}

/* i64 → string */
char* vlang_i64tos(int64_t val, int32_t* out_len)
{
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)val);
    char* r = (char*)malloc((size_t)n + 1);
    memcpy(r, buf, (size_t)n + 1);
    *out_len = (int32_t)n;
    return r;
}

/* 深拷贝；空串（data == NULL）仍为 NULL */
char* vlang_string_dup(const char* data, int32_t len)
{
    if (!data) return NULL;
    char* r = (char*)malloc((size_t)len + 1);
    memcpy(r, data, (size_t)len);
    r[len] = '\0';
    return r;
}

/* 拼接；任一侧可为空串 */
char* vlang_string_concat(const char* a, int32_t a_len, const char* b, int32_t b_len, int32_t* out_len)
{
    if (!a) a_len = 0;
    if (!b) b_len = 0;
    char* r = (char*)malloc((size_t)a_len + (size_t)b_len + 1);
    if (a_len) memcpy(r, a, (size_t)a_len);
    if (b_len) memcpy(r + a_len, b, (size_t)b_len);
    r[a_len + b_len] = '\0';
    *out_len = a_len + b_len;
    return r;
}

/* 相等比较；NULL 与 "" 相等 */
int32_t vlang_string_eq(const char* a, int32_t a_len, const char* b, int32_t b_len)
{
    if (!a) a_len = 0;
    if (!b) b_len = 0;
    return a_len == b_len && (a_len == 0 || memcmp(a, b, (size_t)a_len) == 0);
}
