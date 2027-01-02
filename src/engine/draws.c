#include "engine/draws.h"

#include <string.h>

#if defined(__x86_64__) && !defined(_WIN32) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define DRAWS_AVX2 1
#endif

// Four lanes as one value; the compiler splits it where registers are smaller.
typedef uint64_t Lanes __attribute__((vector_size(32)));

// rng_next_u64's change of state.
#define STEP(a, b, c, d)                \
    do {                                \
        Lanes shifted = (b) << 17;      \
        (c) ^= (a);                     \
        (d) ^= (b);                     \
        (b) ^= (c);                     \
        (a) ^= (d);                     \
        (c) ^= shifted;                 \
        (d) = (d) << 45 | (d) >> 19;    \
    } while (0)

static void mark(Draws *d, size_t i) {
    for (size_t lane = 0; lane < 4; lane++) {
        size_t at = lane * DRAWS_LANE + i;
        d->marks[at / 64] |= (uint64_t)(d->out[i * 4 + lane] <= d->most) << (at % 64);
    }
}

// Puts lane 0 at the start and each other lane a lane's length after the last.
__attribute__((always_inline))
static inline void place_lanes(Draws *d, Lanes s[4]) {
    uint64_t now[4];
    memcpy(now, d->start.s, sizeof(now));
    for (size_t lane = 0;; lane++) {
        for (size_t word = 0; word < 4; word++) s[word][lane] = now[word];
        if (lane == 3) return;
        Lanes next = {0, 0, 0, 0};
        for (size_t word = 0; word < 4; word++) {
            uint64_t left = now[word];
            for (size_t half = word * 16; half < word * 16 + 16; half++, left >>= 4) {
                Lanes part;
                memcpy(&part, d->ahead[half][left & 15], sizeof(part));
                next ^= part;
            }
        }
        memcpy(now, &next, sizeof(now));
    }
}

// The last lane stops where the next block starts.
#define KEEP_END(d, a, b, c, e) ((d)->next = (Rng){{(a)[3], (b)[3], (c)[3], (e)[3]}})

static void fill_plain(Draws *d) {
    Lanes s[4];
    place_lanes(d, s);
    Lanes a = s[0], b = s[1], c = s[2], e = s[3];
    for (size_t i = 0; i < DRAWS_LANE; i++) {
        Lanes sum = a + e;
        Lanes made = (sum << 23 | sum >> 41) + a;
        STEP(a, b, c, e);
        uint64_t *out = d->out + i * 4;
        memcpy(out, &made, sizeof(made));
        if ((out[0] <= d->most) | (out[1] <= d->most) | (out[2] <= d->most) | (out[3] <= d->most)) mark(d, i);
    }
    KEEP_END(d, a, b, c, e);
}

#ifdef DRAWS_AVX2
__attribute__((target("avx2")))
static void fill_avx2(Draws *d) {
    Lanes s[4];
    place_lanes(d, s);
    Lanes a = s[0], b = s[1], c = s[2], e = s[3];
    // There is only a signed compare.
    const Lanes sign = {UINT64_C(1) << 63, UINT64_C(1) << 63, UINT64_C(1) << 63, UINT64_C(1) << 63};
    const __m256i most = _mm256_set1_epi64x((long long)(d->most ^ sign[0]));
    for (size_t i = 0; i < DRAWS_LANE; i += 4) {
        __m256i above = _mm256_set1_epi64x(-1);
        for (size_t k = i; k < i + 4; k++) {
            Lanes sum = a + e;
            Lanes made = (sum << 23 | sum >> 41) + a;
            STEP(a, b, c, e);
            memcpy(d->out + k * 4, &made, sizeof(made));
            above = _mm256_and_si256(above, _mm256_cmpgt_epi64((__m256i)(made ^ sign), most));
        }
        if (_mm256_movemask_epi8(above) != -1) {
            for (size_t k = i; k < i + 4; k++) mark(d, k);
        }
    }
    KEEP_END(d, a, b, c, e);
}
#endif

static void fill(Draws *d) {
    memset(d->marks, 0, sizeof(d->marks));
    d->at = 0;
#ifdef DRAWS_AVX2
    if (__builtin_cpu_supports("avx2")) {
        fill_avx2(d);
        return;
    }
#endif
    fill_plain(d);
}

// A step is linear over the bits of the state, so what a lane's length of steps
// makes of a state is the sum of what they make of its bits, taken four at a
// time from a table.
static void ahead_init(Draws *d) {
    uint64_t of_bit[256][4];
    for (size_t bit = 0; bit < 256; bit += 4) {
        uint64_t start[4][4];
        memset(start, 0, sizeof(start));
        for (size_t lane = 0; lane < 4; lane++) start[(bit + lane) / 64][lane] = UINT64_C(1) << ((bit + lane) % 64);
        Lanes s[4];
        memcpy(s, start, sizeof(s));
        Lanes a = s[0], b = s[1], c = s[2], e = s[3];
        for (size_t i = 0; i < DRAWS_LANE; i++) STEP(a, b, c, e);
        for (size_t lane = 0; lane < 4; lane++) {
            of_bit[bit + lane][0] = a[lane];
            of_bit[bit + lane][1] = b[lane];
            of_bit[bit + lane][2] = c[lane];
            of_bit[bit + lane][3] = e[lane];
        }
    }
    for (size_t half = 0; half < 64; half++) {
        for (size_t value = 0; value < 16; value++) {
            for (size_t word = 0; word < 4; word++) {
                uint64_t sum = 0;
                for (size_t bit = 0; bit < 4; bit++) {
                    if (value >> bit & 1) sum ^= of_bit[half * 4 + bit][word];
                }
                d->ahead[half][value][word] = sum;
            }
        }
    }
}

Draws *draws_new(const Rng *rng, uint64_t limit) {
    Draws *d = malloc(sizeof(*d));
    if (!d) return NULL;
    d->ahead = malloc(64 * sizeof(*d->ahead));
    if (!d->ahead) {
        free(d);
        return NULL;
    }
    // rng_chance leaves out the low 11 bits.
    d->most = ((limit ? limit : 1) << 11) - 1;
    ahead_init(d);
    d->start = *rng;
    fill(d);
    return d;
}

void draws_free(Draws *d) {
    if (!d) return;
    free(d->ahead);
    free(d);
}

void draws_refill(Draws *d) {
    d->start = d->next;
    fill(d);
}

size_t draws_skip(Draws *d, size_t most) {
    size_t skipped = 0;
    while (skipped < most) {
        if (d->at == DRAWS_BLOCK) draws_refill(d);
        size_t in_word = 64 - d->at % 64;
        uint64_t marks = d->marks[d->at / 64] >> (d->at % 64);
        size_t clear = marks ? (size_t)__builtin_ctzll(marks) : in_word;
        size_t take = clear < most - skipped ? clear : most - skipped;
        d->at += take;
        skipped += take;
        if (marks && take == clear) break;
    }
    return skipped;
}