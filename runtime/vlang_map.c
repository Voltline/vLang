#include "vlang_runtime.h"
#include "vlang_container.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define MAP_INIT_CAP   16
#define MAP_LOAD_NUM   3   /* load factor = 3/4 = 75 % */
#define MAP_LOAD_DEN   4

/* Slot states */
#define SLOT_EMPTY   0
#define SLOT_USED    1
#define SLOT_DELETED 2

typedef struct {
    VlangContainer base;  /* 必须是首字段 */
    void*    keys;       /* flat buffer: capacity * key_size  */
    void*    vals;       /* flat buffer: capacity * val_size  */
    uint8_t* states;     /* per‑slot state                    */
    int64_t  capacity;
    int64_t  size;       /* number of SLOT_USED entries       */
    int64_t  key_size;
    int64_t  val_size;
    int64_t  used;       /* SLOT_USED + SLOT_DELETED，决定何时重建 */
    int32_t  key_type;
    int32_t  val_kind;
} VlangMap;

/* ------------------------------------------------------------------ */
/*  FNV‑1a hash                                                       */
/* ------------------------------------------------------------------ */
static uint64_t fnv1a(const void* data, int64_t len) {
    const uint8_t* p = (const uint8_t*)data;
    uint64_t h = 14695981039346656037ULL;
    for (int64_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t hash_key(const void* key, int64_t key_size, int32_t key_type) {
    if (key_type == VLANG_KEY_STRING) {
        const VlangStr* s = (const VlangStr*)key;
        if (!s->data || s->len == 0) return 0;
        return fnv1a(s->data, s->len);
    }
    return fnv1a(key, key_size);
}

static int keys_equal(const void* a, const void* b,
                      int64_t key_size, int32_t key_type) {
    if (key_type == VLANG_KEY_STRING) {
        const VlangStr* sa = (const VlangStr*)a;
        const VlangStr* sb = (const VlangStr*)b;
        if (sa->len != sb->len) return 0;
        if (sa->len == 0) return 1;
        return memcmp(sa->data, sb->data, (size_t)sa->len) == 0;
    }
    return memcmp(a, b, (size_t)key_size) == 0;
}

/* ------------------------------------------------------------------ */
/*  Internal helpers                                                   */
/* ------------------------------------------------------------------ */
static void* key_at(VlangMap* m, int64_t i)
{ return (char*)m->keys + i * m->key_size; }

static void* val_at(VlangMap* m, int64_t i)
{ return (char*)m->vals + i * m->val_size; }

/* Find slot: returns index.  *found = 1 if existing key. */
static int64_t probe(VlangMap* m, const void* key, int* found) {
    uint64_t h = hash_key(key, m->key_size, m->key_type);
    int64_t mask = m->capacity - 1; /* capacity is always a power of 2 */
    int64_t idx = (int64_t)(h & (uint64_t)mask);
    int64_t first_deleted = -1;

    for (int64_t i = 0; i < m->capacity; ++i) {
        int64_t pos = (idx + i) & mask;
        uint8_t st = m->states[pos];
        if (st == SLOT_EMPTY) {
            *found = 0;
            return (first_deleted >= 0) ? first_deleted : pos;
        }
        if (st == SLOT_DELETED) {
            if (first_deleted < 0) first_deleted = pos;
            continue;
        }
        /* SLOT_USED */
        if (keys_equal(key_at(m, pos), key, m->key_size, m->key_type)) {
            *found = 1;
            return pos;
        }
    }
    /* table full (shouldn't happen with proper load factor) */
    *found = 0;
    return (first_deleted >= 0) ? first_deleted : 0;
}

static void map_trace(void* map, void (*mark)(void*)) {
    VlangMap* m = (VlangMap*)map;
    for (int64_t i = 0; i < m->capacity; ++i) {
        if (m->states[i] != SLOT_USED) continue;
        if (m->key_type == VLANG_KEY_PTR)       mark(*(void**)key_at(m, i));
        if (m->val_kind == VLANG_ELEM_GCPTR)    mark(*(void**)val_at(m, i));
    }
}

/* 是否含有需要 GC 追踪的指针；若有，修改结构时须持有 GC 锁 */
static int32_t map_gc_kind(const VlangMap* m) {
    return (m->key_type == VLANG_KEY_PTR || m->val_kind == VLANG_ELEM_GCPTR) ? VLANG_ELEM_GCPTR : VLANG_ELEM_PLAIN;
}

/* 写入新键；字符串键由 map 拷贝一份 */
static void store_key(VlangMap* m, int64_t pos, const void* key) {
    memcpy(key_at(m, pos), key, (size_t)m->key_size);
    if (m->key_type == VLANG_KEY_STRING) {
        VlangStr* k = (VlangStr*)key_at(m, pos);
        if (k->data) {
            char* copy = (char*)malloc((size_t)k->len + 1);
            memcpy(copy, k->data, (size_t)k->len);
            copy[k->len] = '\0';
            k->data = copy;
        }
    }
    if (m->key_type == VLANG_KEY_PTR) elem_barrier(VLANG_ELEM_GCPTR, key);
    if (m->states[pos] == SLOT_EMPTY) m->used++;
    m->states[pos] = SLOT_USED;
    m->size++;
}

static void drop_entry(VlangMap* m, int64_t pos) {
    if (m->key_type == VLANG_KEY_STRING) elem_drop(VLANG_ELEM_STRING, key_at(m, pos));
    elem_drop(m->val_kind, val_at(m, pos));
}

static void map_rehash(VlangMap* m) {
    int64_t old_cap = m->capacity;
    void*    old_keys   = m->keys;
    void*    old_vals   = m->vals;
    uint8_t* old_states = m->states;

    /* 墓碑较多时原容量重建即可，否则翻倍 */
    int64_t new_cap = (m->size * 2 >= old_cap) ? old_cap * 2 : old_cap;
    m->capacity = new_cap;
    m->size     = 0;
    m->used     = 0;
    m->keys   = calloc((size_t)new_cap, (size_t)m->key_size);
    m->vals   = calloc((size_t)new_cap, (size_t)m->val_size);
    m->states = (uint8_t*)calloc((size_t)new_cap, 1);

    for (int64_t i = 0; i < old_cap; ++i) {
        if (old_states[i] == SLOT_USED) {
            int found;
            int64_t pos = probe(m, (char*)old_keys + i * m->key_size, &found);
            memcpy(key_at(m, pos), (char*)old_keys + i * m->key_size, (size_t)m->key_size);
            memcpy(val_at(m, pos), (char*)old_vals + i * m->val_size, (size_t)m->val_size);
            m->states[pos] = SLOT_USED;
            m->size++;
            m->used++;
        }
    }
    free(old_keys);
    free(old_vals);
    free(old_states);
}

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

static void map_free(void* map) {
    VlangMap* m = (VlangMap*)map;
    container_untrace(&m->base);
    for (int64_t i = 0; i < m->capacity; ++i) {
        if (m->states[i] == SLOT_USED) drop_entry(m, i);
    }
    free(m->keys);
    free(m->vals);
    free(m->states);
    free(m);
}

void* vlang_map_create(int64_t key_size, int64_t val_size, int32_t key_type) {
    VlangMap* m = (VlangMap*)malloc(sizeof(VlangMap));
    container_init(&m->base, map_free);
    m->used      = 0;
    m->val_kind  = VLANG_ELEM_PLAIN;
    m->key_size  = key_size;
    m->val_size  = val_size;
    m->key_type  = key_type;
    m->capacity  = MAP_INIT_CAP;
    m->size      = 0;
    m->keys   = calloc(MAP_INIT_CAP, (size_t)key_size);
    m->vals   = calloc(MAP_INIT_CAP, (size_t)val_size);
    m->states = (uint8_t*)calloc(MAP_INIT_CAP, 1);
    return m;
}

void vlang_map_destroy(void* map) {
    vlang_container_release(map);
}

void vlang_map_set_kind(void* map, int32_t val_kind) {
    VlangMap* m = (VlangMap*)map;
    m->val_kind = val_kind;
    if (map_gc_kind(m) == VLANG_ELEM_GCPTR) container_set_trace(&m->base, map_trace);
}

void vlang_map_set(void* map, const void* key, const void* val) {
    VlangMap* m = (VlangMap*)map;
    int32_t gk = map_gc_kind(m);
    elem_lock(gk);
    int found;
    int64_t pos = probe(m, key, &found);
    if (found) {
        elem_drop(m->val_kind, val_at(m, pos));
    } else {
        /* 仅在确实插入时检查负载 */
        if ((m->used + 1) * MAP_LOAD_DEN > m->capacity * MAP_LOAD_NUM) {
            map_rehash(m);
            pos = probe(m, key, &found);
        }
        store_key(m, pos, key);
    }
    memcpy(val_at(m, pos), val, (size_t)m->val_size);
    elem_barrier(m->val_kind, val);
    elem_unlock(gk);
}

void* vlang_map_get(void* map, const void* key) {
    VlangMap* m = (VlangMap*)map;
    int found;
    int64_t pos = probe(m, key, &found);
    if (!found) {
        /* Auto‑insert zero entry (like C++ operator[]) */
        int32_t gk = map_gc_kind(m);
        elem_lock(gk);
        if ((m->used + 1) * MAP_LOAD_DEN > m->capacity * MAP_LOAD_NUM) {
            map_rehash(m);
            pos = probe(m, key, &found);
        }
        memset(val_at(m, pos), 0, (size_t)m->val_size);
        store_key(m, pos, key);
        elem_unlock(gk);
    }
    return val_at(m, pos);
}

int32_t vlang_map_contains(void* map, const void* key) {
    VlangMap* m = (VlangMap*)map;
    int found;
    probe(m, key, &found);
    return found ? 1 : 0;
}

void vlang_map_erase(void* map, const void* key) {
    VlangMap* m = (VlangMap*)map;
    int found;
    int64_t pos = probe(m, key, &found);
    if (found) {
        int32_t gk = map_gc_kind(m);
        elem_lock(gk);
        drop_entry(m, pos);
        m->states[pos] = SLOT_DELETED;
        m->size--;
        elem_unlock(gk);
    }
}

int64_t vlang_map_len(void* map) {
    VlangMap* m = (VlangMap*)map;
    return m->size;
}

int32_t vlang_map_empty(void* map) {
    VlangMap* m = (VlangMap*)map;
    return m->size == 0 ? 1 : 0;
}

void vlang_map_reserve(void* map, int64_t expected_entries) {
    VlangMap* m = (VlangMap*)map;
    if (expected_entries <= 0) return;
    int64_t needed = (expected_entries * MAP_LOAD_DEN + MAP_LOAD_NUM - 1) / MAP_LOAD_NUM;
    int64_t new_cap = m->capacity;
    while (new_cap < needed) new_cap *= 2;
    if (new_cap <= m->capacity) return;

    int32_t gk = map_gc_kind(m);
    elem_lock(gk);
    int64_t  old_cap    = m->capacity;
    void*    old_keys   = m->keys;
    void*    old_vals   = m->vals;
    uint8_t* old_states = m->states;

    m->capacity = new_cap;
    m->size     = 0;
    m->used     = 0;
    m->keys     = calloc((size_t)new_cap, (size_t)m->key_size);
    m->vals     = calloc((size_t)new_cap, (size_t)m->val_size);
    m->states   = (uint8_t*)calloc((size_t)new_cap, 1);

    for (int64_t i = 0; i < old_cap; ++i) {
        if (old_states[i] == SLOT_USED) {
            int found;
            int64_t pos = probe(m, (char*)old_keys + i * m->key_size, &found);
            memcpy(key_at(m, pos), (char*)old_keys + i * m->key_size, (size_t)m->key_size);
            memcpy(val_at(m, pos), (char*)old_vals + i * m->val_size, (size_t)m->val_size);
            m->states[pos] = SLOT_USED;
            m->size++;
            m->used++;
        }
    }
    free(old_keys);
    free(old_vals);
    free(old_states);
    elem_unlock(gk);
}

void vlang_map_clear(void* map) {
    VlangMap* m = (VlangMap*)map;
    int32_t gk = map_gc_kind(m);
    elem_lock(gk);
    for (int64_t i = 0; i < m->capacity; ++i) {
        if (m->states[i] == SLOT_USED) drop_entry(m, i);
        m->states[i] = SLOT_EMPTY;
    }
    m->size = 0;
    m->used = 0;
    elem_unlock(gk);
}

void* vlang_map_keys(void* map) {
    VlangMap* m = (VlangMap*)map;
    int32_t elem_kind = m->key_type == VLANG_KEY_STRING ? VLANG_ELEM_STRING
                      : m->key_type == VLANG_KEY_PTR    ? VLANG_ELEM_GCPTR
                      : VLANG_ELEM_PLAIN;
    void* vec = vlang_vector_create_n(m->key_size, 0, elem_kind);
    vlang_vector_reserve(vec, m->size);
    for (int64_t i = 0; i < m->capacity; ++i) {
        if (m->states[i] != SLOT_USED) continue;
        if (m->key_type == VLANG_KEY_STRING) {
            const VlangStr* ks = (const VlangStr*)key_at(m, i);
            VlangStr copy;
            copy.len = ks->len;
            copy.data = vlang_string_dup(ks->data ? ks->data : "", ks->len);
            vlang_vector_push(vec, &copy);
        } else {
            vlang_vector_push(vec, key_at(m, i));
        }
    }
    return vec;
}

void* vlang_map_next(void* map, int64_t* position) {
    VlangMap* m = (VlangMap*)map;
    while (*position < m->capacity) {
        int64_t i = (*position)++;
        if (m->states[i] == SLOT_USED) return key_at(m, i);
    }
    return NULL;
}
