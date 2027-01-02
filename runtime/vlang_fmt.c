/*
 * vLang hosted runtime: formatting floats, print, parse_int, last_ok.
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

/* ===== Formatting: the buffer itself is in the core runtime (vlang_string.c); floats and printing need libc ===== */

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
    vlang__fmt_pad((VlangFmt*)fmt, text, (size_t)len, align != '<', zero, width);
    if (text != small) free(text);
}

void vlang_fmt_print(void* fmt, int32_t to_stderr)
{
    VlangFmt* f = (VlangFmt*)fmt;
    fwrite(f->str->data, 1, (size_t)f->str->len, to_stderr ? stderr : stdout);
    vlang_release(f->str);
    vlang__mem_free(f, sizeof(VlangFmt));
}
