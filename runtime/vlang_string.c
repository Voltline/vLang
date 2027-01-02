/*
 * vLang core runtime: strings.
 *
 * A string is a reference to { len, cap, bytes } (vlang_abi.h); NULL is "". Strings are immutable
 * once shared: arguments are borrowed, results carry one reference. vlang_string_append may grow
 * its first argument in place when the caller holds the only reference.
 */
#include "vlang_rt.h"

const VlangType vlang_type_string = {
    VLANG_ABI_VERSION, VLANG_KIND_STRING, 0, 8, 0, 0, 0, "string", 0, 0, 0, 0, {0}};

static uint64_t len_of(const void* s) { return s ? str_of(s)->len : 0; }
static const char* data_of(const void* s) { return s ? str_of(s)->data : ""; }

void* vlang__string_with_capacity(uint64_t cap) {
    VlangString* s = (VlangString*)vlang__alloc_uninit(&vlang_type_string, sizeof(VlangString) + cap + 1);
    s->len = 0;
    s->cap = cap;
    s->data[0] = '\0';
    s->data[cap] = '\0';
    return s;
}

void* vlang_string_new(const char* data, uint64_t len) {
    VlangString* s = (VlangString*)vlang__string_with_capacity(len);
    if (len) __builtin_memcpy(s->data, data, (size_t)len);
    s->len = len;
    s->data[len] = '\0';
    return s;
}

void* vlang_string_from_cstr(const char* cstr) {
    if (!cstr) return 0;
    uint64_t n = 0;
    while (cstr[n]) n++;
    return vlang_string_new(cstr, n);
}

uint64_t vlang_string_len(const void* s) { return len_of(s); }
const char* vlang_string_cstr(const void* s) { return data_of(s); }

/* Grow a string the caller owns alone, keeping its bytes */
void* vlang__string_reserve(void* s, uint64_t extra) {
    uint64_t len = len_of(s);
    if (s && str_of(s)->cap >= len + extra) return s;
    uint64_t cap = s ? str_of(s)->cap * 2 : 16;
    if (cap < len + extra) cap = len + extra;
    VlangString* grown = (VlangString*)vlang__string_with_capacity(cap);
    if (len) __builtin_memcpy(grown->data, str_of(s)->data, (size_t)len);
    grown->len = len;
    grown->data[len] = '\0';
    vlang_release(s);
    return grown;
}

/* Is `s` safe to change in place: owned by the caller alone, and not a literal */
static int unique(const void* s) {
    if (!s) return 0;
    const VlangHeader* h = VLANG_HEADER(s);
    return !(vlang__flags(h) & VLANG_F_IMMORTAL) && __atomic_load_n(&h->strong, __ATOMIC_ACQUIRE) == 1;
}

void* vlang_string_concat(const void* a, const void* b) {
    uint64_t na = len_of(a), nb = len_of(b);
    if (nb == 0 && a) { vlang_retain((void*)a); return (void*)a; }
    if (na == 0 && b) { vlang_retain((void*)b); return (void*)b; }
    if (na + nb == 0) return 0;
    VlangString* r = (VlangString*)vlang__string_with_capacity(na + nb);
    if (na) __builtin_memcpy(r->data, data_of(a), (size_t)na);
    if (nb) __builtin_memcpy(r->data + na, data_of(b), (size_t)nb);
    r->len = na + nb;
    r->data[na + nb] = '\0';
    return r;
}

/* a + b, taking over the reference to a */
void* vlang_string_append(void* a, const void* b) {
    uint64_t nb = len_of(b);
    if (nb == 0) return a;
    if (!unique(a) || a == b) {
        void* r = vlang_string_concat(a, b);
        vlang_release(a);
        return r;
    }
    VlangString* s = (VlangString*)vlang__string_reserve(a, nb);
    __builtin_memcpy(s->data + s->len, data_of(b), (size_t)nb);
    s->len += nb;
    s->data[s->len] = '\0';
    return s;
}

int vlang__string_equal(const void* a, const void* b) {
    if (a == b) return 1;
    uint64_t n = len_of(a);
    return n == len_of(b) && (n == 0 || __builtin_memcmp(data_of(a), data_of(b), (size_t)n) == 0);
}

uint64_t vlang__string_hash(const void* s) {
    const unsigned char* p = (const unsigned char*)data_of(s);
    uint64_t h = 14695981039346656037ULL;
    for (uint64_t i = 0, n = len_of(s); i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

int32_t vlang_string_eq(const void* a, const void* b) { return vlang__string_equal(a, b); }

/* Byte order: negative, 0 or positive; a prefix is smaller */
int32_t vlang_string_compare(const void* a, const void* b) {
    uint64_t na = len_of(a), nb = len_of(b);
    uint64_t common = na < nb ? na : nb;
    int order = common ? __builtin_memcmp(data_of(a), data_of(b), (size_t)common) : 0;
    if (order) return order;
    return na < nb ? -1 : na > nb;
}

/* ===== Methods ===== */

static int64_t find_from(const void* s, const void* needle, uint64_t from) {
    uint64_t n = len_of(s), m = len_of(needle);
    const char* d = data_of(s);
    const char* k = data_of(needle);
    if (m == 0) return from <= n ? (int64_t)from : -1;
    if (m > n) return -1;
    for (uint64_t i = from; i <= n - m; i++) {
        if (d[i] == k[0] && __builtin_memcmp(d + i, k, (size_t)m) == 0) return (int64_t)i;
    }
    return -1;
}

void* vlang_string_substr(const void* s, int32_t pos, int32_t len) {
    int64_t n = (int64_t)len_of(s);
    if (pos < 0) pos = 0;
    if (pos >= n) return 0;
    if (len < 0 || pos + (int64_t)len > n) len = (int32_t)(n - pos);
    if (len == 0) return 0;
    if (pos == 0 && len == n) { vlang_retain((void*)s); return (void*)s; }
    return vlang_string_new(data_of(s) + pos, (uint64_t)len);
}

int32_t vlang_string_find(const void* s, const void* needle) {
    return (int32_t)find_from(s, needle, 0);
}

int32_t vlang_string_contains(const void* s, const void* needle) {
    return find_from(s, needle, 0) >= 0;
}

int32_t vlang_string_char_at(const void* s, int32_t index) {
    if (index < 0 || (uint64_t)index >= len_of(s)) return -1;
    return (unsigned char)data_of(s)[index];
}

/* The byte at `index`; out of range stops the program */
int32_t vlang_string_at(const void* s, int64_t index) {
    check_index(index, (int64_t)len_of(s), "string");
    return (unsigned char)data_of(s)[index];
}

static void* map_bytes(const void* s, int upper) {
    uint64_t n = len_of(s);
    if (n == 0) return 0;
    VlangString* r = (VlangString*)vlang_string_new(data_of(s), n);
    for (uint64_t i = 0; i < n; i++) {
        char c = r->data[i];
        if (upper && c >= 'a' && c <= 'z') r->data[i] = (char)(c - 32);
        if (!upper && c >= 'A' && c <= 'Z') r->data[i] = (char)(c + 32);
    }
    return r;
}

void* vlang_string_to_upper(const void* s) { return map_bytes(s, 1); }
void* vlang_string_to_lower(const void* s) { return map_bytes(s, 0); }

/* Replaces the first occurrence of `from`; the same string when there is none */
void* vlang_string_replace(const void* s, const void* from, const void* to) {
    int64_t at = len_of(from) ? find_from(s, from, 0) : -1;
    if (at < 0) {
        vlang_retain((void*)s);
        return (void*)s;
    }
    uint64_t n = len_of(s), nf = len_of(from), nt = len_of(to);
    if (n - nf + nt == 0) return 0;
    VlangString* r = (VlangString*)vlang__string_with_capacity(n - nf + nt);
    __builtin_memcpy(r->data, data_of(s), (size_t)at);
    __builtin_memcpy(r->data + at, data_of(to), (size_t)nt);
    __builtin_memcpy(r->data + at + nt, data_of(s) + at + nf, (size_t)(n - (uint64_t)at - nf));
    r->len = n - nf + nt;
    r->data[r->len] = '\0';
    return r;
}

static int is_space(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

void* vlang_string_trim(const void* s) {
    const char* d = data_of(s);
    uint64_t start = 0, end = len_of(s);
    while (start < end && is_space(d[start])) start++;
    while (end > start && is_space(d[end - 1])) end--;
    return vlang_string_substr(s, (int32_t)start, (int32_t)(end - start));
}

/* vector<string> of the parts between occurrences of sep; an empty sep gives the whole string */
void* vlang_string_split(const void* s, const void* sep) {
    void* parts = vlang_vector_create(&vlang_type_string_ref);
    uint64_t n = len_of(s), m = len_of(sep), start = 0;
    while (m > 0) {
        int64_t at = find_from(s, sep, start);
        if (at < 0) break;
        void* part = (uint64_t)at > start ? vlang_string_new(data_of(s) + start, (uint64_t)at - start) : 0;
        vlang_vector_push(parts, &part);
        start = (uint64_t)at + m;
    }
    void* last = n > start ? vlang_string_new(data_of(s) + start, n - start) : 0;
    vlang_vector_push(parts, &last);
    return parts;
}

void vlang_string_bytes(void* s, VlangSpan* out) {
    uint64_t n = vlang_string_len(s);
    if (n == 0) {
        out->ptr = 0;
        out->len = 0;
        out->owner = 0;
        return;
    }
    vlang_retain(s);
    out->ptr = (void*)vlang_string_cstr(s);
    out->len = n;
    out->owner = s;
}

/* ===== Formatting buffer (f-strings): a string the buffer owns alone, grown in place =====
 * Part of the core runtime, so freestanding code (a kernel module) can use f-strings; only
 * floats and printing (vlang_fmt.c) need libc. */

void* vlang_fmt_new(void)
{
    VlangFmt* f = (VlangFmt*)vlang__mem_alloc_raw(sizeof(VlangFmt));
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
    __builtin_memcpy(fmt_reserve((VlangFmt*)fmt, (size_t)len), data, (size_t)len);
}

/* Write text padded to width; with zero, the zeros go after the sign */
void vlang__fmt_pad(VlangFmt* f, const char* text, size_t len, int right, int zero, int32_t width)
{
    size_t pad = width > 0 && (size_t)width > len ? (size_t)width - len : 0;
    char* at = fmt_reserve(f, len + pad);
    if (zero && right) {
        size_t sign = len > 0 && (*text == '-' || *text == '+');
        __builtin_memcpy(at, text, sign);
        __builtin_memset(at + sign, '0', pad);
        __builtin_memcpy(at + sign + pad, text + sign, len - sign);
        return;
    }
    if (right) { __builtin_memset(at, ' ', pad); at += pad; }
    __builtin_memcpy(at, text, len);
    if (!right) __builtin_memset(at + len, ' ', pad);
}

void vlang_fmt_str(void* fmt, const void* str, int32_t align, int32_t width, int32_t precision)
{
    size_t len = (size_t)vlang_string_len(str);
    if (precision >= 0 && (size_t)precision < len) len = (size_t)precision;
    vlang__fmt_pad((VlangFmt*)fmt, vlang_string_cstr(str), len, align == '>', 0, width);
}

void vlang_fmt_bool(void* fmt, int32_t value, int32_t align, int32_t width)
{
    vlang__fmt_pad((VlangFmt*)fmt, value ? "true" : "false", value ? 4 : 5, align == '>', 0, width);
}

void vlang_fmt_int(void* fmt, int64_t value, int32_t bits, int32_t type, int32_t align, int32_t zero, int32_t width)
{
    char buf[72];
    if (type == 'c') {
        buf[0] = (char)value;
        vlang__fmt_pad((VlangFmt*)fmt, buf, 1, align == '>', 0, width);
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
    vlang__fmt_pad((VlangFmt*)fmt, p, (size_t)(buf + sizeof(buf) - p), align != '<', zero, width);
}

void vlang_fmt_uint(void* fmt, uint64_t value, int32_t bits, int32_t type, int32_t align, int32_t zero, int32_t width)
{
    char buf[72];
    if (type == 'c') {
        buf[0] = (char)value;
        vlang__fmt_pad((VlangFmt*)fmt, buf, 1, align == '>', 0, width);
        return;
    }
    uint64_t rest = value;
    if (bits < 64) rest &= ((uint64_t)1 << bits) - 1;
    unsigned base = type == 'x' || type == 'X' ? 16 : type == 'o' ? 8 : type == 'b' ? 2 : 10;
    const char* digits = type == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
    char* p = buf + sizeof(buf);
    do { *--p = digits[rest % base]; rest /= base; } while (rest);
    vlang__fmt_pad((VlangFmt*)fmt, p, (size_t)(buf + sizeof(buf) - p), align != '<', zero, width);
}

void vlang_fmt_ptr(void* fmt, const void* value, int32_t align, int32_t width)
{
    char buf[20];
    char* p = buf + sizeof(buf);
    uint64_t rest = (uint64_t)(uintptr_t)value;
    if (!value) {
        vlang__fmt_pad((VlangFmt*)fmt, "nil", 3, align == '>', 0, width);
        return;
    }
    do { *--p = "0123456789abcdef"[rest % 16]; rest /= 16; } while (rest);
    *--p = 'x';
    *--p = '0';
    vlang__fmt_pad((VlangFmt*)fmt, p, (size_t)(buf + sizeof(buf) - p), align == '>', 0, width);
}

/* The formatted string, with one reference; frees the buffer */
void* vlang_fmt_end(void* fmt)
{
    VlangFmt* f = (VlangFmt*)fmt;
    VlangString* s = f->str;
    vlang__mem_free(f, sizeof(VlangFmt));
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
