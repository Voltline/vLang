#include "vlang_container.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static _Thread_local int32_t last_ok = 1;
int32_t vlang_last_ok(void) { return last_ok; }
void vlang_set_last_ok(int32_t ok) { last_ok = ok; }

/* 十进制整数，允许首尾空白与正负号；其他内容或溢出时置 last_ok = 0 */
int64_t vlang_parse_int(const char* s)
{
    char* end = NULL;
    errno = 0;
    long long value = strtoll(s, &end, 10);
    last_ok = end != s && errno == 0;
    while (isspace((unsigned char)*end)) end++;
    if (*end) last_ok = 0;
    return last_ok ? value : 0;
}

/* 下标处的字节，越界时终止 */
int32_t vlang_string_at(const char* data, int32_t len, int64_t index)
{
    check_index(index, len, "string");
    return (unsigned char)data[index];
}

char* vlang_string_trim(const char* data, int32_t len, int32_t* out_len)
{
    while (len > 0 && isspace((unsigned char)*data)) { data++; len--; }
    while (len > 0 && isspace((unsigned char)data[len - 1])) len--;
    *out_len = len;
    return vlang_string_dup(data, len);
}

/* 按 sep 切分为 vector<string>；sep 为空时整个字符串作为一项 */
void* vlang_string_split(const char* data, int32_t len, const char* sep, int32_t sep_len)
{
    void* parts = vlang_vector_create(sizeof(VlangStr));
    vlang_vector_set_kind(parts, VLANG_ELEM_STRING);
    int32_t start = 0;
    for (int32_t i = 0; sep_len > 0 && i + sep_len <= len;) {
        if (memcmp(data + i, sep, (size_t)sep_len) != 0) { i++; continue; }
        VlangStr part = { i - start, vlang_string_dup(data + start, i - start) };
        vlang_vector_push(parts, &part);
        i += sep_len;
        start = i;
    }
    VlangStr last = { len - start, vlang_string_dup(data + start, len - start) };
    vlang_vector_push(parts, &last);
    return parts;
}

/* ===== 格式化缓冲区：f 字符串与 print 共用 ===== */

typedef struct { char* data; size_t len, cap; } VlangFmt;

void* vlang_fmt_new(void)
{
    VlangFmt* f = (VlangFmt*)malloc(sizeof(VlangFmt));
    f->cap = 64;
    f->len = 0;
    f->data = (char*)malloc(f->cap);
    return f;
}

static char* fmt_reserve(VlangFmt* f, size_t extra)
{
    if (f->len + extra + 1 > f->cap) {
        while (f->len + extra + 1 > f->cap) f->cap *= 2;
        f->data = (char*)realloc(f->data, f->cap);
    }
    char* at = f->data + f->len;
    f->len += extra;
    return at;
}

void vlang_fmt_text(void* fmt, const char* data, int32_t len)
{
    memcpy(fmt_reserve((VlangFmt*)fmt, (size_t)len), data, (size_t)len);
}

/* 写入 text 并补足宽度；zero 时在符号之后补 0 */
static void fmt_pad(VlangFmt* f, const char* text, size_t len, int right, int zero, int32_t width)
{
    size_t pad = width > 0 && (size_t)width > len ? (size_t)width - len : 0;
    char* at = fmt_reserve(f, len + pad);
    if (zero && right) {
        size_t sign = len > 0 && (*text == '-' || *text == '+');
        memcpy(at, text, sign);
        memset(at + sign, '0', pad);
        memcpy(at + sign + pad, text + sign, len - sign);
        return;
    }
    if (right) { memset(at, ' ', pad); at += pad; }
    memcpy(at, text, len);
    if (!right) memset(at + len, ' ', pad);
}

void vlang_fmt_str(void* fmt, const char* data, int32_t len, int32_t align, int32_t width, int32_t precision)
{
    if (precision >= 0 && precision < len) len = precision;
    fmt_pad((VlangFmt*)fmt, data, (size_t)len, align == '>', 0, width);
}

void vlang_fmt_bool(void* fmt, int32_t value, int32_t align, int32_t width)
{
    vlang_fmt_str(fmt, value ? "true" : "false", value ? 4 : 5, align, width, -1);
}

void vlang_fmt_int(void* fmt, int64_t value, int32_t bits, int32_t type, int32_t align, int32_t zero, int32_t width)
{
    char buf[72];
    size_t len = 0;
    if (type == 'c') {
        buf[len++] = (char)value;
        fmt_pad((VlangFmt*)fmt, buf, len, align == '>', 0, width);
        return;
    }
    int is_signed = type == 0 || type == 'd';
    uint64_t rest = (uint64_t)value;
    if (is_signed && value < 0) rest = 0 - rest;
    if (!is_signed && bits < 64) rest &= ((uint64_t)1 << bits) - 1;  /* 负数按自身宽度的补码显示 */
    unsigned base = type == 'x' || type == 'X' ? 16 : type == 'o' ? 8 : type == 'b' ? 2 : 10;
    const char* digits = type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
    char* p = buf + sizeof(buf);
    do { *--p = digits[rest % base]; rest /= base; } while (rest);
    if (is_signed && value < 0) *--p = '-';
    fmt_pad((VlangFmt*)fmt, p, (size_t)(buf + sizeof(buf) - p), align != '<', zero, width);
}

void vlang_fmt_uint(void* fmt, uint64_t value, int32_t bits, int32_t type, int32_t align, int32_t zero, int32_t width)
{
    char buf[72];
    if (type == 'c') {
        buf[0] = (char)value;
        fmt_pad((VlangFmt*)fmt, buf, 1, align == '>', 0, width);
        return;
    }
    uint64_t rest = value;
    if (bits < 64) rest &= ((uint64_t)1 << bits) - 1;
    unsigned base = type == 'x' || type == 'X' ? 16 : type == 'o' ? 8 : type == 'b' ? 2 : 10;
    const char* digits = type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
    char* p = buf + sizeof(buf);
    do { *--p = digits[rest % base]; rest /= base; } while (rest);
    fmt_pad((VlangFmt*)fmt, p, (size_t)(buf + sizeof(buf) - p), align != '<', zero, width);
}

void vlang_fmt_float(void* fmt, double value, int32_t type, int32_t align, int32_t zero, int32_t width, int32_t precision)
{
    char small[64];
    const char* format = type == 'e' ? "%.*e" : "%.*f";
    if (precision < 0) precision = 6;
    int len = snprintf(small, sizeof(small), format, (int)precision, value);
    if (len < 0) return;
    char* text = small;
    if ((size_t)len >= sizeof(small)) {
        text = (char*)malloc((size_t)len + 1);
        snprintf(text, (size_t)len + 1, format, (int)precision, value);
    }
    fmt_pad((VlangFmt*)fmt, text, (size_t)len, align != '<', zero, width);
    if (text != small) free(text);
}

void vlang_fmt_ptr(void* fmt, const void* value, int32_t align, int32_t width)
{
    char buf[32];
    int len = value ? snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)(uintptr_t)value) : snprintf(buf, sizeof(buf), "nil");
    fmt_pad((VlangFmt*)fmt, buf, (size_t)len, align == '>', 0, width);
}

char* vlang_fmt_end(void* fmt, int32_t* out_len)
{
    VlangFmt* f = (VlangFmt*)fmt;
    char* data = f->data;
    data[f->len] = '\0';
    *out_len = (int32_t)f->len;
    free(f);
    return data;
}

void vlang_fmt_print(void* fmt, int32_t to_stderr)
{
    VlangFmt* f = (VlangFmt*)fmt;
    fwrite(f->data, 1, f->len, to_stderr ? stderr : stdout);
    free(f->data);
    free(f);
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

/* 逐字节比较大小：负数、0 或正数；前缀较小 */
int32_t vlang_string_compare(const char* a, int32_t a_len, const char* b, int32_t b_len)
{
    if (!a) a_len = 0;
    if (!b) b_len = 0;
    const int32_t common = a_len < b_len ? a_len : b_len;
    const int order = common ? memcmp(a, b, (size_t)common) : 0;
    return order ? order : a_len - b_len;
}
