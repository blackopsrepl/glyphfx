#include "utils/ordmap.h"

#include <stdlib.h>
#include <string.h>

#include "utils/strhash.h"
#include "utils/strtab.h"

static OrdEntry *om_arr(OrdMap *m) {
    return m->cap > OM_INLINE ? m->at.heap : &m->at.one;
}

// FNV-1a's low bits correlate for short numeric keys ("0".."706" in rings), so
// probe positions pass through a murmur3-style finalizer first.
static inline uint64_t om_probe_hash(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

// Capacity of the index table for a map of `n` entries: a power of two that
// keeps the load factor at or under 50%. Derived from len on every use so the
// index needs no header of its own.
static size_t om_idx_cap(size_t n) {
    size_t cap = 32;
    while (cap < n * 2) {
        cap <<= 1;
    }
    return cap;
}

// The index table lives in the tail of the heap block, behind the entry array,
// sized for the block's full entry capacity.
static uint32_t *om_index(const OrdMap *m) {
    return (uint32_t *)((const char *)m->at.heap + m->cap * sizeof(OrdEntry));
}

static void om_index_put(uint32_t *idx, size_t idx_cap, const OrdEntry *a, size_t slot) {
    size_t i = (size_t)om_probe_hash(strtab_interned_hash(a[slot].key)) & (idx_cap - 1);
    while (idx[i] != 0) {
        i = (i + 1) & (idx_cap - 1);
    }
    idx[i] = (uint32_t)(slot + 1);
}

// Out-of-line on purpose: inlining the probe beside the linear scan doubles
// om_slot's footprint and costs the small-map path more than the big-map path
// saves. Indexed lookups are rare relative to linear ones.
__attribute__((noinline)) static long om_slot_indexed(const OrdMap *m, const char *key, uint64_t h) {
    const OrdEntry *a = om_entries(m);
    size_t idx_cap = om_idx_cap(m->len);
    size_t mask = idx_cap - 1;
    size_t i = (size_t)om_probe_hash(h) & mask;
    const uint32_t *idx = om_index(m);
    for (;;) {
        uint32_t s = idx[i];
        if (s == 0) {
            return -1;
        }
        const OrdEntry *e = &a[s - 1];
        if (strtab_interned_hash(e->key) == h && strcmp(e->key, key) == 0) {
            return (long)(s - 1);
        }
        i = (i + 1) & mask;
    }
}

static void om_index_rebuild(OrdMap *m) {
    uint32_t *idx = om_index(m);
    memset(idx, 0, om_idx_cap(m->cap) * sizeof(uint32_t));
    OrdEntry *a = om_arr(m);
    size_t idx_cap = om_idx_cap(m->len);
    for (size_t s = 0; s < m->len; s++) {
        om_index_put(idx, idx_cap, a, s);
    }
}

void om_init(OrdMap *m) {
    m->len = 0;
    m->cap = OM_INLINE;
}

void om_free(OrdMap *m) {
    if (m->cap > OM_INLINE) free(m->at.heap);
    om_init(m);
}

long om_slot(const OrdMap *m, const char *key) {
    // An interned key (every map key is one), or a literal naming one, is
    // found by identity.
    const char *interned = strtab_resolve(key);
    if (interned) {
        return om_slot_interned(m, interned);
    }
    const OrdEntry *a = om_entries(m);
    uint64_t h = str_hash64(key);
    // len alone gates the index: the inline storage holds OM_INLINE entries, so
    // any map this large already lives on the heap. The hint keeps the linear
    // scan (the overwhelmingly common case) first in layout.
    if (__builtin_expect(m->len >= OM_INDEX_MIN, 0)) {
        return om_slot_indexed(m, key, h);
    }
    for (size_t i = 0; i < m->len; i++) {
        if (strtab_interned_hash(a[i].key) == h && strcmp(a[i].key, key) == 0) {
            return (long)i;
        }
    }
    return -1;
}

bool om_contains(const OrdMap *m, const char *key) {
    return om_slot(m, key) >= 0;
}

long om_slot_interned(const OrdMap *m, const char *key) {
    const OrdEntry *a = om_entries(m);
    if (__builtin_expect(m->len >= OM_INDEX_MIN, 0)) {
        size_t mask = om_idx_cap(m->len) - 1;
        size_t i = (size_t)om_probe_hash(strtab_interned_hash(key)) & mask;
        const uint32_t *idx = om_index(m);
        for (;;) {
            uint32_t s = idx[i];
            if (s == 0) {
                return -1;
            }
            if (a[s - 1].key == key) {
                return (long)(s - 1);
            }
            i = (i + 1) & mask;
        }
    }
    for (const OrdEntry *e = a, *end = a + m->len; e != end; e++) {
        if (e->key == key) {
            return (long)(e - a);
        }
    }
    return -1;
}

void *om_get_interned(const OrdMap *m, const char *key) {
    long slot = om_slot_interned(m, key);
    return slot < 0 ? NULL : om_entries(m)[slot].value;
}

void *om_get(const OrdMap *m, const char *key) {
    long slot = om_slot(m, key);
    return slot < 0 ? NULL : om_entries(m)[slot].value;
}

void om_insert(OrdMap *m, const char *key, void *value) {
    // Keys are interned: a character's scenes and paths repeat the same handful
    // of names, so the map shares one copy per distinct name instead of
    // malloc'ing one per entry. The table owns the bytes for the process
    // lifetime, which is why om_free and om_clear never free a key. Interning
    // first makes the duplicate check a pointer compare.
    const char *interned = strtab_intern(key);
    if (interned) {
        om_insert_interned(m, interned, value);
    }
}

void om_insert_interned(OrdMap *m, const char *interned, void *value) {
    long slot = om_slot_interned(m, interned);
    if (slot >= 0) {
        om_arr(m)[slot].value = value;
        return;
    }
    if (m->len == m->cap) {
        if (m->cap > UINT32_MAX / 2) return;
        uint32_t cap = m->cap > OM_INLINE ? m->cap * 2 : 4;
        // The block carries the index tail behind the entries, sized for the
        // full capacity, so enabling the index later costs no reallocation.
        size_t index = cap >= OM_INDEX_MIN ? om_idx_cap(cap) * sizeof(uint32_t) : 0;
        OrdEntry *grown = realloc(m->cap > OM_INLINE ? m->at.heap : NULL, cap * sizeof(OrdEntry) + index);
        if (!grown) {
            return;
        }
        if (m->cap <= OM_INLINE && m->len) grown[0] = m->at.one;
        m->at.heap = grown;
        m->cap = cap;
    }
    OrdEntry *a = om_arr(m);
    a[m->len].key = interned;
    a[m->len].value = value;
    m->len++;
    if (m->len >= OM_INDEX_MIN) {
        // Slot numbers survive entry-array reallocs, so a full rebuild is only
        // needed when the index comes into existence or widens.
        if (m->len - 1 < OM_INDEX_MIN || om_idx_cap(m->len) != om_idx_cap(m->len - 1)) {
            om_index_rebuild(m);
        } else {
            om_index_put(om_index(m), om_idx_cap(m->len), a, m->len - 1);
        }
    }
}

void om_set_at(OrdMap *m, size_t slot, void *value) {
    if (slot < m->len) {
        om_arr(m)[slot].value = value;
    }
}

void om_clear(OrdMap *m) {
    // Slot numbers stay valid for re-used slots; the len >= OM_INDEX_MIN gate
    // turns the index off, and it is rebuilt from scratch on the next crossing.
    m->len = 0;
}
