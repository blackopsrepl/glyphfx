// Removal by index from a fixed list, without moving its tail.
//
// The reference draws from a list with Vec::remove(random index): the k-th
// item still present, which shifts everything after it. Here the items stay
// put and a Fenwick tree counts the ones left, so a draw costs O(log n).
#ifndef GLYPHFX_REMAINING_H
#define GLYPHFX_REMAINING_H

#include <stddef.h>

typedef struct {
    size_t *tree;  // tree[i] counts the items left among the (i & -i) ending at i, 1-based
    size_t total;
    size_t len;  // items left
} Remaining;

// All n items present. Aborts when out of memory.
void remaining_init(Remaining *r, size_t n);
void remaining_free(Remaining *r);
// Takes out the index-th item left (index < len) and returns its position in
// the original list.
size_t remaining_take(Remaining *r, size_t index);

#endif
