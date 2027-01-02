#include "utils/remaining.h"

#include <stdio.h>
#include <stdlib.h>

static size_t lowest_bit(size_t i) {
    return i & (~i + 1);
}

void remaining_init(Remaining *r, size_t n) {
    r->tree = malloc((n + 1) * sizeof(size_t));
    if (!r->tree) {
        fputs("glyphfx: out of memory (remaining)\n", stderr);
        abort();
    }
    for (size_t i = 0; i <= n; i++) {
        r->tree[i] = lowest_bit(i);
    }
    r->total = n;
    r->len = n;
}

void remaining_free(Remaining *r) {
    free(r->tree);
    r->tree = NULL;
    r->total = 0;
    r->len = 0;
}

size_t remaining_take(Remaining *r, size_t index) {
    size_t step = 1;
    while (step <= r->total / 2) {
        step *= 2;
    }
    // Descend to the longest prefix holding at most `index` items: the item
    // after it is the one to take.
    size_t at = 0;
    for (; step; step /= 2) {
        if (at + step <= r->total && r->tree[at + step] <= index) {
            at += step;
            index -= r->tree[at];
        }
    }
    for (size_t i = at + 1; i <= r->total; i += lowest_bit(i)) {
        r->tree[i]--;
    }
    r->len--;
    return at;
}
