// Insertion-ordered string-keyed map. Python dict iteration order is behavior
// in several places (Motion.paths, Animation.scenes, gradient mappings), so
// these maps keep insertion order and replace values in place on re-insert.
#ifndef GLYPHFX_ORDMAP_H
#define GLYPHFX_ORDMAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *key;  // interned, so its hash sits beside its text (utils/strtab.h)
    void *value;
} OrdEntry;

// Every character holds two maps, mostly of no or one entry, so a map is small
// and keeps its first entry inline. Larger maps move to the heap. Once a map
// holds OM_INDEX_MIN keys, an open-addressing index of slot numbers is kept in
// the tail of the same heap block (sized from `cap`, so the struct itself never
// grows); small maps keep the linear scan, which is cheaper for a handful of
// entries. The owner may move (the character arena reallocs), so no
// self-pointer is stored: `cap` says which storage is in use.
#define OM_INLINE 1
#define OM_INDEX_MIN 14

typedef struct {
    union {
        OrdEntry one;    // cap <= OM_INLINE
        OrdEntry *heap;  // above it
    } at;
    uint32_t len;
    uint32_t cap;
} OrdMap;

static inline const OrdEntry *om_entries(const OrdMap *m) {
    return m->cap > OM_INLINE ? m->at.heap : &m->at.one;
}

void om_init(OrdMap *m);
void om_free(OrdMap *m);
static inline size_t om_len(const OrdMap *m) {
    return m->len;
}
bool om_contains(const OrdMap *m, const char *key);
// Index of key, or -1.
long om_slot(const OrdMap *m, const char *key);
// Lookups by a name strtab_intern returned: every key is interned, so equal
// names are equal pointers and no hashing or strcmp runs.
long om_slot_interned(const OrdMap *m, const char *key);
void *om_get_interned(const OrdMap *m, const char *key);
void *om_get(const OrdMap *m, const char *key);
// Inserts or replaces, preserving position. Takes ownership of value.
void om_insert(OrdMap *m, const char *key, void *value);
// om_insert for a name strtab_intern returned.
void om_insert_interned(OrdMap *m, const char *key, void *value);
void om_set_at(OrdMap *m, size_t slot, void *value);
static inline const char *om_key_at(const OrdMap *m, size_t slot) {
    return slot < m->len ? om_entries(m)[slot].key : NULL;
}
static inline void *om_value_at(const OrdMap *m, size_t slot) {
    return slot < m->len ? om_entries(m)[slot].value : NULL;
}
void om_clear(OrdMap *m);

#endif