/*
 * vLang hosted runtime: formatting buffers (f-strings and print), parse_int, last_ok.
 */
#include "vlang_rt.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local int32_t last_ok = 1;
int32_t vlang_last_ok(void) { return last_ok; }
void vlang_set_last_ok(int32_t ok) { last_ok = ok; }

static int is_space(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

/* Decimal integer with optional surrounding spaces and sign; otherwise, or on overflow, last_ok = 0 */
int64_t vlang_parse_int(const void* s)
{
    const char* text = vlang_string_cstr(s);
    char* end = NULL;
    errno = 0;
    long long value = strtoll(text, &end, 10);
    last_ok = end != text && errno == 0;
    while (is_space(*end)) end++;
    if ((uint64_t)(end - text) != vlang_string_len(s)) last_ok = 0;
    return last_ok ? value : 0;
}

/* ===== Formatting buffer: a string the buffer owns alone, grown in place ===== */

typedef struct { VlangString* str; } VlangFmt;

void* vlang_fmt_new(void)
{
    VlangFmt* f = (VlangFmt*)malloc(sizeof(VlangFmt));
    if (!f) vlang_panic("out of memory");
    f->str = (VlangString*)vlang__string_with_capacity(16); /* most results are short; grows by doubling */
    return f;
}

static char* fmt_reserve(VlangFmt* f, size_t extra)
{
    f->str = (VlangString*)vlang__string_reserve(f->str, extra);
    char* at = f->str->data + f->str->len;
    f->str->len += extra;
    return at;
}

void vlang_fmt_text(void* fmt, const char* data, int32_t len)
{
    memcpy(fmt_reserve((VlangFmt*)fmt, (size_t)len), data, (size_t)len);
}

/* Write text padded to width; with zero, the zeros go after the sign */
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

void vlang_fmt_str(void* fmt, const void* str, int32_t align, int32_t width, int32_t precision)
{
    size_t len = (size_t)vlang_string_len(str);
    if (precision >= 0 && (size_t)precision < len) len = (size_t)precision;
    fmt_pad((VlangFmt*)fmt, vlang_string_cstr(str), len, align == '>', 0, width);
}

void vlang_fmt_bool(void* fmt, int32_t value, int32_t align, int32_t width)
{
    fmt_pad((VlangFmt*)fmt, value ? "true" : "false", value ? 4 : 5, align == '>', 0, width);
}

void vlang_fmt_int(void* fmt, int64_t value, int32_t bits, int32_t type, int32_t align, int32_t zero, int32_t width)
{
    char buf[72];
    if (type == 'c') {
        buf[0] = (char)value;
        fmt_pad((VlangFmt*)fmt, buf, 1, align == '>', 0, width);
        return;
    }
    int is_signed = type == 0 || type == 'd';
    uint64_t rest = (uint64_t)value;
    if (is_signed && value < 0) rest = 0 - rest;
    if (!is_signed && bits < 64) rest &= ((uint64_t)1 << bits) - 1;  /* negative values in their own width */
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

/* The formatted string, with one reference; frees the buffer */
void* vlang_fmt_end(void* fmt)
{
    VlangFmt* f = (VlangFmt*)fmt;
    VlangString* s = f->str;
    free(f);
    s->data[s->len] = '\0';
    if (s->len == 0) {
        vlang_release(s);
        return NULL;
    }
    if (s->cap - s->len > 16 + s->len) {
        /* more than half empty: results often live on (map keys, fields), so trim the slack */
        void* exact = vlang_string_new(s->data, s->len);
        vlang_release(s);
        return exact;
    }
    return s;
}

void vlang_fmt_print(void* fmt, int32_t to_stderr)
{
    VlangFmt* f = (VlangFmt*)fmt;
    fwrite(f->str->data, 1, (size_t)f->str->len, to_stderr ? stderr : stdout);
    vlang_release(f->str);
    free(f);
}
