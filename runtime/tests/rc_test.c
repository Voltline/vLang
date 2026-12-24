// Unit tests for the reference counting runtime: cycles, weak references, statistics.
#include "../vlang_runtime.h"
#include <assert.h>
#include <stdio.h>

typedef struct Node { void* next; void* other; int* dropped; } Node;

static void node_drop(void* p) {
    Node* n = p;
    (*n->dropped)++;
    void* a = n->next, *b = n->other;
    n->next = n->other = NULL;
    vlang_release(a);
    vlang_release(b);
}

static void node_trace(void* p, VlangVisitFn visit, void* ctx) {
    Node* n = p;
    if (n->next) visit(n->next, ctx);
    if (n->other) visit(n->other, ctx);
}

static const VlangType node_type = {VLANG_ABI_VERSION, VLANG_KIND_OBJECT, sizeof(Node), 8, node_drop, NULL, node_trace, "Node", NULL, NULL, NULL, {0}};

static Node* node(int* dropped) {
    Node* n = vlang_alloc(&node_type, 0);
    n->dropped = dropped;
    return n;
}

static void strings_and_containers(void) {
    int64_t base = vlang_live_objects();
    void* a = vlang_string_new("hello", 5);
    void* b = vlang_string_from_cstr(" world");
    void* c = vlang_string_concat(a, b);
    assert(vlang_string_len(c) == 11 && vlang_string_eq(c, vlang_string_from_cstr("hello world")) == 1);
    c = vlang_string_append(c, a); // unique: grows in place
    assert(vlang_string_len(c) == 16);
    void* parts = vlang_string_split(c, b);
    assert(vlang_vector_len(parts) == 2);
    assert(vlang_string_eq(*(void**)vlang_vector_get(parts, 1), vlang_string_from_cstr("hello")));
    assert(vlang_string_find(c, b) == 5 && vlang_string_substr(c, 20, 3) == NULL);
    vlang_release(parts);

    // Vector of strings: push moves in, pop moves out, set drops the old value
    void* v = vlang_vector_create(&vlang_type_string_ref);
    for (int i = 0; i < 100; i++) { void* s = vlang_string_concat(a, b); vlang_vector_push(v, &s); }
    void* s = vlang_string_new("x", 1);
    vlang_vector_set(v, 3, &s);
    vlang_vector_erase(v, 0);
    vlang_vector_pop(v, &s);
    vlang_release(s);
    assert(vlang_vector_len(v) == 98);
    vlang_release(v);

    // Map with string keys: keys are copied, values moved in
    void* m = vlang_map_create(&vlang_type_string_ref, &vlang_type_plain4);
    for (int i = 0; i < 1000; i++) {
        char text[16];
        int n = snprintf(text, sizeof(text), "k%d", i);
        void* k = vlang_string_new(text, (uint64_t)n);
        int32_t val = i;
        vlang_map_set(m, &k, &val);
        vlang_release(k);
    }
    void* k = vlang_string_from_cstr("k500");
    assert(vlang_map_contains(m, &k) && *(int32_t*)vlang_map_get(m, &k) == 500);
    vlang_map_erase(m, &k);
    assert(vlang_map_len(m) == 999);
    void* keys = vlang_map_keys(m);
    assert(vlang_vector_len(keys) == 999);
    vlang_release(keys);
    vlang_release(k);
    vlang_release(m);
    vlang_release(a);
    vlang_release(b);
    vlang_release(c);
    // the leaked literals of the asserts above: 2 strings
    assert(vlang_live_objects() <= base + 3);
}

int main(void) {
    vlang_runtime_init();
    strings_and_containers();
    int dropped = 0;
    int64_t base = vlang_live_objects();

    // A chain is freed at once
    Node* a = node(&dropped);
    a->next = node(&dropped);
    vlang_release(a);
    assert(dropped == 2 && vlang_live_objects() == base);

    // A two-object cycle needs the collector; a reachable cycle survives it
    dropped = 0;
    Node* x = node(&dropped), *y = node(&dropped);
    x->next = y; vlang_retain(y);
    y->next = x; vlang_retain(x);
    Node* keep = node(&dropped), *k2 = node(&dropped);
    keep->next = k2; vlang_retain(k2);
    k2->next = keep; vlang_retain(keep);
    vlang_release(y);
    vlang_release(x);
    vlang_release(k2); // keep still holds the cycle
    vlang_collect_cycles();
    assert(dropped == 2);
    assert(vlang_refcount(keep) == 2 && vlang_refcount(k2) == 1);
    vlang_release(keep);
    vlang_collect_cycles();
    assert(dropped == 4 && vlang_live_objects() == base);

    // A cycle hanging off an acyclic object, and a self-loop
    dropped = 0;
    Node* s = node(&dropped);
    s->next = s; vlang_retain(s);
    vlang_release(s);
    vlang_collect_cycles();
    assert(dropped == 1 && vlang_live_objects() == base);

    // Weak references see the object until it is freed, and share one cell
    dropped = 0;
    Node* w = node(&dropped);
    void* c1 = vlang_weak_new(w), *c2 = vlang_weak_new(w);
    assert(c1 == c2);
    void* got = vlang_weak_load(c1);
    assert(got == w && vlang_refcount(w) == 2);
    vlang_release(got);
    vlang_release(w);
    assert(dropped == 1 && vlang_weak_load(c1) == NULL);
    vlang_release(c1);
    vlang_release(c2);
    // Cells dropped before the object
    Node* w2 = node(&dropped);
    void* c3 = vlang_weak_new(w2);
    vlang_release(c3);
    vlang_release(w2);
    vlang_collect_cycles(); // w died while buffered as a candidate
    assert(vlang_live_objects() == base);

    // Many cycles through the safe point
    dropped = 0;
    vlang_set_cycle_threshold(100);
    for (int i = 0; i < 1000; i++) {
        Node* p = node(&dropped), *q = node(&dropped);
        p->next = q; vlang_retain(q);
        q->other = p; vlang_retain(p);
        vlang_release(p);
        vlang_release(q);
    }
    vlang_collect_cycles();
    assert(dropped == 2000 && vlang_live_objects() == base);
    vlang_memory_stats();
    puts("rc_test: PASS");
    return 0;
}
