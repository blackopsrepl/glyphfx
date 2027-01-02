// An Rng's draws made ahead, a block at a time, for effects that draw for every
// character in every frame and mostly miss.
//
// Draws come out one by one in the generator's order. They are made on four
// lanes, each a quarter of a block further along the sequence, and a draw under
// the chance being watched is marked, so that a run of misses is passed over
// without being looked at.
#ifndef GLYPHFX_DRAWS_H
#define GLYPHFX_DRAWS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "utils/rng.h"

#define DRAWS_LANE 1024
#define DRAWS_BLOCK (4 * DRAWS_LANE)

typedef struct {
    Rng start;                      // the generator before the current block
    Rng next;                       // and after it
    uint64_t (*ahead)[16][4];       // what a lane's length of steps makes of each half byte of a state
    uint64_t most;                  // the largest draw under the chance being watched
    size_t at;                      // the next draw of the block
    uint64_t out[DRAWS_BLOCK];      // lane l's i-th draw at i * 4 + l
    uint64_t marks[DRAWS_BLOCK / 64];
} Draws;

// Goes on from rng. `limit` is the largest rng_chance_limit that draws_skip
// will be used for. NULL when out of memory.
Draws *draws_new(const Rng *rng, uint64_t limit);
void draws_free(Draws *d);
void draws_refill(Draws *d);
// Passes over at most `most` draws that are misses; returns how many. Fewer than
// `most` means the next draw is under the limit.
size_t draws_skip(Draws *d, size_t most);

static inline uint64_t draws_next(Draws *d) {
    if (d->at == DRAWS_BLOCK) draws_refill(d);
    size_t at = d->at++;
    return d->out[at % DRAWS_LANE * 4 + at / DRAWS_LANE];
}

// rng_chance, rng_randbelow and rng_randint on these draws.
static inline bool draws_chance(Draws *d, uint64_t limit) {
    return (draws_next(d) >> 11) < limit;
}

static inline uint64_t draws_below(Draws *d, uint64_t n) {
    if (n == 0) {
        fputs("glyphfx: randbelow(0)\n", stderr);
        abort();
    }
    int bits = n == 1 ? 1 : 64 - __builtin_clzll(n - 1);
    for (;;) {
        uint64_t r = draws_next(d) >> (64 - bits);
        if (r < n) return r;
    }
}

static inline int64_t draws_randint(Draws *d, int64_t a, int64_t b) {
    if (a > b) {
        fputs("glyphfx: randint range empty\n", stderr);
        abort();
    }
    return a + (int64_t)draws_below(d, (uint64_t)(b - a) + 1);
}

#endif