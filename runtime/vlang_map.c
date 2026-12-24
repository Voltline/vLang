/*
 * vLang core runtime: map (open addressing, opaque layout).
 *
 * Keys are borrowed and copied into the map (a string key gains a reference); values are moved in.
 * String keys compare by content, other keys by their bytes. Reading a missing key inserts the
 * zero value, as `m[k]` in vLang does.
 */
#include "vlang_rt.h"

#define MAP_INIT_CAP 16
#define LOAD_NUM 3 /* rebuild above 3/4 full, counting deleted slots */
#define LOAD_DEN 4

enum { EMPTY = 0, USED = 1, DELETED = 2 };

typedef struct Map {
    const VlangType* key;
    const VlangType* val;
    char*            keys;
    char*            vals;
    uint8_t*         states;
    uint64_t         cap, len, used;
} Map;

static int string_keys(const Map* m) { return m->key->kind == VLANG_KIND_STRING; }
static char* key_at(Map* m, uint64_t i) { return m->keys + i * m->key->size; }
static char* val_at(Map* m, uint64_t i) { return m->vals + i * m->val->size; }

static uint64_t hash_key(const Map* m, const void* key) {
    if (string_keys(m)) return vlang__string_hash(*(void* const*)key);
    const unsigned char* p = (const unsigned char*)key;
    uint64_t h = 14695981039346656037ULL;
    for (uint64_t i = 0; i < m->key->size; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int keys_equal(const Map* m, const void* a, const void* b) {
    if (string_keys(m)) return vlang__string_equal(*(void* const*)a, *(void* const*)b);
    return __builtin_memcmp(a, b, (size_t)m->key->size) == 0;
}

/* The slot of `key`, or where it would go; *found tells which */
static uint64_t probe(Map* m, const void* key, int* found) {
    uint64_t mask = m->cap - 1;
    uint64_t at = hash_key(m, key) & mask;
    int64_t first_deleted = -1;
    for (uint64_t i = 0; i < m->cap; i++) {
        uint64_t pos = (at + i) & mask;
        if (m->states[pos] == EMPTY) {
            *found = 0;
            return first_deleted >= 0 ? (uint64_t)first_deleted : pos;
        }
        if (m->states[pos] == DELETED) {
            if (first_deleted < 0) first_deleted = (int64_t)pos;
        } else if (keys_equal(m, key_at(m, pos), key)) {
            *found = 1;
            return pos;
        }
    }
    *found = 0;
    return first_deleted >= 0 ? (uint64_t)first_deleted : 0;
}

static void alloc_table(Map* m, uint64_t cap) {
    m->cap = cap;
    m->keys = (char*)vlang__mem_alloc(cap * m->key->size);
    m->vals = (char*)vlang__mem_alloc(cap * m->val->size);
    m->states = (uint8_t*)vlang__mem_alloc(cap);
}

static void free_table(Map* m, char* keys, char* vals, uint8_t* states, uint64_t cap) {
    vlang__mem_free(keys, cap * m->key->size);
    vlang__mem_free(vals, cap * m->val->size);
    vlang__mem_free(states, cap);
}

static void rebuild(Map* m, uint64_t cap) {
    uint64_t old_cap = m->cap;
    char* old_keys = m->keys;
    char* old_vals = m->vals;
    uint8_t* old_states = m->states;
    alloc_table(m, cap);
    m->len = m->used = 0;
    for (uint64_t i = 0; i < old_cap; i++) {
        if (old_states[i] != USED) continue;
        int found;
        uint64_t pos = probe(m, old_keys + i * m->key->size, &found);
        __builtin_memcpy(key_at(m, pos), old_keys + i * m->key->size, (size_t)m->key->size);
        __builtin_memcpy(val_at(m, pos), old_vals + i * m->val->size, (size_t)m->val->size);
        m->states[pos] = USED;
        m->len++;
        m->used++;
    }
    free_table(m, old_keys, old_vals, old_states, old_cap);
}

static void map_drop(void* payload) {
    Map* m = (Map*)payload;
    for (uint64_t i = 0; i < m->cap; i++) {
        if (m->states[i] != USED) continue;
        if (m->key->drop) m->key->drop(key_at(m, i));
        if (m->val->drop) m->val->drop(val_at(m, i));
    }
    free_table(m, m->keys, m->vals, m->states, m->cap);
    m->cap = 0;
}

static void map_trace(void* payload, VlangVisitFn visit, void* ctx) {
    Map* m = (Map*)payload;
    for (uint64_t i = 0; i < m->cap; i++) {
        if (m->states[i] != USED) continue;
        if (m->key->trace) m->key->trace(key_at(m, i), visit, ctx);
        if (m->val->trace) m->val->trace(val_at(m, i), visit, ctx);
    }
}

static const VlangType map_traced = {VLANG_ABI_VERSION, VLANG_KIND_MAP, sizeof(Map), 8, map_drop, 0, map_trace, "map", 0, 0, 0, 0, {0}};
static const VlangType map_plain  = {VLANG_ABI_VERSION, VLANG_KIND_MAP, sizeof(Map), 8, map_drop, 0, 0, "map", 0, 0, 0, 0, {0}};

void* vlang_map_create(const VlangType* key, const VlangType* val) {
    if (key->size > 64) vlang_panic("map key type too large");
    Map* m = (Map*)vlang_alloc(key->trace || val->trace ? &map_traced : &map_plain, 0);
    m->key = key;
    m->val = val;
    alloc_table(m, MAP_INIT_CAP);
    return m;
}

/* Slot for `key`, inserting the key with a zero value when it is missing */
static uint64_t find_or_insert(Map* m, const void* key, int* found) {
    uint64_t pos = probe(m, key, found);
    if (*found) return pos;
    if ((m->used + 1) * LOAD_DEN > m->cap * LOAD_NUM) {
        rebuild(m, m->len * 2 >= m->cap ? m->cap * 2 : m->cap);
        pos = probe(m, key, found);
    }
    elem_copy(m->key, key_at(m, pos), key);
    __builtin_memset(val_at(m, pos), 0, (size_t)m->val->size);
    if (m->states[pos] == EMPTY) m->used++;
    m->states[pos] = USED;
    m->len++;
    return pos;
}

void vlang_map_set(void* map, const void* key, const void* val) {
    Map* m = (Map*)map;
    int found;
    uint64_t pos = find_or_insert(m, key, &found);
    char* slot = val_at(m, pos);
    char old[64];
    const uint64_t size = m->val->size;
    if (found && m->val->drop && size <= sizeof(old)) {
        /* Store first: dropping the old value may run code that reads the map */
        __builtin_memcpy(old, slot, (size_t)size);
        __builtin_memcpy(slot, val, (size_t)size);
        m->val->drop(old);
        return;
    }
    if (found && m->val->drop) m->val->drop(slot);
    __builtin_memcpy(slot, val, (size_t)size);
}

void* vlang_map_get(void* map, const void* key) {
    int found;
    Map* m = (Map*)map;
    return val_at(m, find_or_insert(m, key, &found));
}

int32_t vlang_map_contains(void* map, const void* key) {
    int found;
    probe((Map*)map, key, &found);
    return found;
}

void vlang_map_erase(void* map, const void* key) {
    Map* m = (Map*)map;
    int found;
    uint64_t pos = probe(m, key, &found);
    if (!found) return;
    m->states[pos] = DELETED;
    m->len--;
    elem_drop(m->key, key_at(m, pos));
    elem_drop(m->val, val_at(m, pos));
}

int64_t vlang_map_len(void* map) { return (int64_t)((Map*)map)->len; }
int32_t vlang_map_empty(void* map) { return ((Map*)map)->len == 0; }

void vlang_map_reserve(void* map, int64_t entries) {
    Map* m = (Map*)map;
    if (entries <= 0) return;
    uint64_t need = ((uint64_t)entries * LOAD_DEN + LOAD_NUM - 1) / LOAD_NUM;
    uint64_t cap = m->cap;
    while (cap < need) cap *= 2;
    if (cap > m->cap) rebuild(m, cap);
}

void vlang_map_clear(void* map) {
    Map* m = (Map*)map;
    for (uint64_t i = 0; i < m->cap; i++) {
        if (m->states[i] == USED) {
            m->states[i] = EMPTY;
            elem_drop(m->key, key_at(m, i));
            elem_drop(m->val, val_at(m, i));
        }
        m->states[i] = EMPTY;
    }
    m->len = m->used = 0;
}

/* A vector with a copy of each key */
void* vlang_map_keys(void* map) {
    Map* m = (Map*)map;
    void* vec = vlang_vector_create(m->key);
    vlang_vector_reserve(vec, (int64_t)m->len);
    char tmp[64];
    for (uint64_t i = 0; i < m->cap; i++) {
        if (m->states[i] != USED) continue;
        elem_copy(m->key, tmp, key_at(m, i));
        vlang_vector_push(vec, tmp);
    }
    return vec;
}

/* Address of the next key, or NULL at the end */
void* vlang_map_next(void* map, int64_t* position) {
    Map* m = (Map*)map;
    while ((uint64_t)*position < m->cap) {
        uint64_t i = (uint64_t)(*position)++;
        if (m->states[i] == USED) return key_at(m, i);
    }
    return 0;
}
