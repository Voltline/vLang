/*
 * ABI v1 layout test: the offsets and sizes below are frozen (docs/abi.md).
 * The compiler emits the same numbers directly (src/codegen_utils.cpp: the type pointer at ref-8,
 * VlangType.reflect at 56 and .methods at 64, string bytes at ref+16, literal headers), so a change
 * here breaks every compiled program and needs a new ABI version.
 */
#include "vlang_abi.h"
#include "vlang_runtime.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define FIELD(type, field, offset) \
    _Static_assert(offsetof(type, field) == (offset), #type "." #field " moved")

/* Object header: 16 bytes before the payload */
_Static_assert(sizeof(VlangHeader) == 16, "VlangHeader size");
FIELD(VlangHeader, strong, 0);
FIELD(VlangHeader, flags, 4);
FIELD(VlangHeader, type, 8);

/* Type descriptor */
_Static_assert(sizeof(VlangType) == 112, "VlangType size");
FIELD(VlangType, abi_version, 0);
FIELD(VlangType, kind, 4);
FIELD(VlangType, size, 8);
FIELD(VlangType, align, 16);
FIELD(VlangType, drop, 24);
FIELD(VlangType, copy, 32);
FIELD(VlangType, trace, 40);
FIELD(VlangType, name, 48);
FIELD(VlangType, reflect, 56);
FIELD(VlangType, methods, 64);
FIELD(VlangType, base, 72);
FIELD(VlangType, interfaces, 80);
FIELD(VlangType, reserved, 88);
_Static_assert(sizeof(VlangInterfaceEntry) == 16, "VlangInterfaceEntry size");

/* String payload */
_Static_assert(sizeof(VlangString) == 16, "VlangString size");
FIELD(VlangString, len, 0);
FIELD(VlangString, cap, 8);
FIELD(VlangString, data, 16);

/* Vector payload and its element buffer */
_Static_assert(sizeof(VlangVector) == 32, "VlangVector size");
FIELD(VlangVector, elem, 0);
FIELD(VlangVector, buf, 8);
FIELD(VlangVector, len, 16);
FIELD(VlangVector, cap, 24);
_Static_assert(sizeof(VlangBuffer) == 32, "VlangBuffer size");
FIELD(VlangBuffer, elem, 0);
FIELD(VlangBuffer, len, 8);
FIELD(VlangBuffer, cap, 16);
FIELD(VlangBuffer, reserved, 24);
FIELD(VlangBuffer, data, 32);

/* Span view */
_Static_assert(sizeof(VlangSpan) == 24, "VlangSpan size");
FIELD(VlangSpan, ptr, 0);
FIELD(VlangSpan, len, 8);
FIELD(VlangSpan, owner, 16);

/* Allocator interface */
FIELD(VlangAllocator, alloc, 0);
FIELD(VlangAllocator, free, 8);
FIELD(VlangAllocator, ctx, 16);

/* Frozen numbers */
_Static_assert(VLANG_ABI_VERSION == 1, "ABI version");
_Static_assert(VLANG_KIND_PLAIN == 0 && VLANG_KIND_REF == 1 && VLANG_KIND_STRING == 2 && VLANG_KIND_OBJECT == 3
               && VLANG_KIND_CLOSURE == 4 && VLANG_KIND_BUFFER == 5 && VLANG_KIND_VECTOR == 6
               && VLANG_KIND_MAP == 7 && VLANG_KIND_DEQUE == 8 && VLANG_KIND_QUEUE == 9
               && VLANG_KIND_CHANNEL == 10 && VLANG_KIND_WEAK == 11 && VLANG_KIND_VALUE == 12, "kinds");
_Static_assert(VLANG_F_IMMORTAL == 1 && VLANG_F_WEAK == 2 && VLANG_F_BUFFERED == 4 && VLANG_F_DROPPED == 8
               && VLANG_F_COLOR == 0x30 && VLANG_F_SHARED == 0x40, "flags");

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* A literal as the compiler emits it: an immortal object with the header in front of the payload */
static struct {
    VlangHeader header;
    uint64_t len, cap;
    char bytes[6];
} __attribute__((aligned(16))) literal = { { 1, VLANG_F_IMMORTAL, &vlang_type_string }, 5, 5, "hello" };

int main(void) {
    vlang_runtime_init();
    (void)__vlang_abi_v1;

    void* lit = &literal.header + 1;
    CHECK((char*)lit - (char*)&literal == 16);
    CHECK(vlang_string_len(lit) == 5);
    CHECK(strcmp(vlang_string_cstr(lit), "hello") == 0);
    vlang_retain(lit);
    vlang_release(lit);
    vlang_release(lit);
    CHECK(literal.header.strong == 1); /* immortal: counting does nothing */

    void* s = vlang_string_new("abc", 3);
    CHECK(VLANG_HEADER(s)->type == &vlang_type_string);
    CHECK(((VlangString*)s)->len == 3 && ((VlangString*)s)->data[3] == '\0');
    CHECK(vlang_refcount(s) == 1);
    void* joined = vlang_string_concat(lit, s);
    CHECK(strcmp(vlang_string_cstr(joined), "helloabc") == 0);
    vlang_release(joined);
    vlang_release(s);
    CHECK(vlang_string_cstr(NULL)[0] == '\0');

    /* A vector of int as the compiler creates it; its layout is public */
    VlangVector* v = vlang_vector_create(&vlang_type_plain4);
    for (int32_t i = 0; i < 10; i++) vlang_vector_push(v, &i);
    CHECK(v->elem == &vlang_type_plain4 && v->len == 10 && v->cap >= 10 && v->buf);
    VlangBuffer* buf = v->buf;
    CHECK(buf->elem == &vlang_type_plain4 && ((int32_t*)buf->data)[7] == 7);
    CHECK(VLANG_HEADER(buf)->type->kind == VLANG_KIND_BUFFER);
    CHECK(VLANG_HEADER(v)->type->kind == VLANG_KIND_VECTOR);
    vlang_release(v);

    CHECK(vlang_type_ref.trace != NULL && vlang_type_ref_acyclic.trace == NULL);
    CHECK(vlang_type_plain8.size == 8 && vlang_type_string_ref.kind == VLANG_KIND_STRING);

    vlang_runtime_shutdown();
    CHECK(vlang_live_objects() == 0);
    if (failures) return 1;
    printf("abi_layout_test: PASS\n");
    return 0;
}
