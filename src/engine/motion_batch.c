#include "engine/motion_batch.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include "utils/win32.h"
#endif
// 64-bit only: the kernel loads four table pointers as four 64-bit integers.
#if defined(__x86_64__) && !defined(__ILP32__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define GLYPHFX_MOTION_AVX2 1
#endif

#include "engine/ctx.h"
#include "utils/pycompat.h"

static bool ease_equal(const Easing *a, const Easing *b) {
    if (a->kind != b->kind) return false;
    return a->kind != EASE_CUBIC_BEZIER ||
           (a->x1 == b->x1 && a->y1 == b->y1 && a->x2 == b->x2 && a->y2 == b->y2);
}

// Easing depends only on the function and the step's ratio, so paths with the
// same step count share a table. Bounded: an unusual run falls back to easing
// each step.
static const double *ease_table(EngineCtx *ctx, const Path *p) {
    if (!p->has_ease || p->max_steps <= 0 || p->max_steps > (1 << 16)) return NULL;
    MotionEaseTable **bucket =
        &ctx->motion_eases[((size_t)p->max_steps + (size_t)p->ease.kind * 37u) % MOTION_EASE_BUCKETS];
    for (MotionEaseTable *t = *bucket; t; t = t->next) {
        if (t->steps == p->max_steps && ease_equal(&t->ease, &p->ease)) return t->factors;
    }
    size_t count = (size_t)p->max_steps + 1;
    if (ctx->motion_ease_values + count > 1u << 20) return NULL;
    MotionEaseTable *t = malloc(sizeof(*t) + count * sizeof(double));
    if (!t) return NULL;
    t->ease = p->ease;
    t->steps = p->max_steps;
    for (size_t step = 0; step < count; step++) {
        t->factors[step] = easing_ease(&p->ease, (double)step / (double)p->max_steps);
    }
    t->next = *bucket;
    *bucket = t;
    ctx->motion_ease_values += count;
    return t->factors;
}

// Room for every character. Zeroed pages are only touched by words in use.
static bool words_grow(EngineCtx *ctx, size_t slots) {
    if (slots <= ctx->motion_slots) return true;
    size_t cap = ctx->motion_slots ? ctx->motion_slots : 1024;
    while (cap < slots) cap *= 2;
    MotionWord *words = calloc(cap / 64, sizeof(MotionWord));
    uint64_t *mirrored = calloc(cap / 64, sizeof(uint64_t));
    if (!words || !mirrored) {
        free(words);
        free(mirrored);
        return false;
    }
    if (ctx->motion_slots) {
        memcpy(words, ctx->motion_words, ctx->motion_slots / 64 * sizeof(MotionWord));
        memcpy(mirrored, ctx->motion_mirrored, ctx->motion_slots / 64 * sizeof(uint64_t));
    }
    free(ctx->motion_words);
    free(ctx->motion_mirrored);
    ctx->motion_words = words;
    ctx->motion_mirrored = mirrored;
    ctx->motion_slots = cap;
    return true;
}

void motion_batch_free(EngineCtx *ctx) {
    free(ctx->motion_words);
    free(ctx->motion_mirrored);
    for (size_t b = 0; b < MOTION_EASE_BUCKETS; b++) {
        while (ctx->motion_eases[b]) {
            MotionEaseTable *next = ctx->motion_eases[b]->next;
            free(ctx->motion_eases[b]);
            ctx->motion_eases[b] = next;
        }
    }
}

static inline void put_bit(uint64_t *mask, uint64_t bit, bool on) {
    *mask = on ? *mask | bit : *mask & ~bit;
}

void motion_capture(EngineCtx *ctx, CharId id, Path *p, size_t k, bool over) {
    // The last step runs the path's holding and completion: nothing is left to
    // mirror once it is next. Steps are exact in a double below 2^52.
    if (k >= p->segments_len || p->current_step + 1 >= p->max_steps || p->max_steps > INT64_C(1) << 52 ||
        !(fabs(p->total_distance) < 0x1p52) || p->total_distance == 0.0) {
        return;
    }
    const Segment *s = &p->segments[k];
    if (s->end.has_bezier && s->end.bezier_len > 1) return;
    // The walk subtracts the preceding distances one by one. Their sum gives
    // the same result only when there is one, or all are whole numbers.
    size_t passed = k + (over ? 1u : 0u);
    double offset = 0.0;
    bool deep = false;
    for (size_t j = 0; j < passed; j++) {
        double d = p->segments[j].distance;
        if (!(d >= 0.0)) return;
        deep = deep || (passed > 1 && trunc(d) != d);
        offset += d;
    }
    if (deep && passed > MOTION_CUTS + 1) return;
    if (!(offset < 0x1p52) || !words_grow(ctx, ctx->terminal.arena.len)) return;
    MotionWord *word = &ctx->motion_words[(size_t)id >> 6];
    unsigned lane = (unsigned)id & 63u;
    uint64_t bit = lane_bit(id);
    bool curved = s->end.has_bezier && s->end.bezier_len == 1;
    Coord control = curved ? s->end.bezier[0] : s->end.coord;
    Coord at = ctx->terminal.arena.items[id].motion.current_coord;
    const double *factors = ease_table(ctx, p);
    word->step[lane] = (double)p->current_step;
    word->last[lane] = p->last_distance_reached;
    word->max[lane] = (double)p->max_steps;
    word->total[lane] = p->total_distance;
    word->offset[lane] = deep ? p->segments[0].distance : offset;
    if (deep || (word->deep & bit)) {
        for (size_t j = 0; j < MOTION_CUTS; j++) {
            word->cuts[j][lane] = deep && j + 1 < passed ? p->segments[j + 1].distance : 0.0;
        }
        put_bit(&word->deep, bit, deep);
    }
    word->limit[lane] = s->distance;
    word->sx[lane] = (double)s->start.coord.column;
    word->sy[lane] = (double)s->start.coord.row;
    word->cx[lane] = (double)control.column;
    word->cy[lane] = (double)control.row;
    word->ex[lane] = (double)s->end.coord.column;
    word->ey[lane] = (double)s->end.coord.row;
    word->column[lane] = (double)at.column;
    word->row[lane] = (double)at.row;
    word->factors[lane] = factors;
    word->path[lane] = p;
    put_bit(&word->eased, bit, p->has_ease);
    put_bit(&word->tableless, bit, p->has_ease && !factors);
    put_bit(&word->bounded, bit, over || k > 0);
    put_bit(&word->over, bit, over);
    put_bit(&word->curved, bit, curved);
    p->mirrored_by = id;
    ctx->motion_mirrored[(size_t)id >> 6] |= bit;
}

void motion_sync_path(EngineCtx *ctx, CharId id) {
    if (!engine_path_mirrored(ctx, id)) return;
    const MotionWord *word = &ctx->motion_words[(size_t)id >> 6];
    unsigned lane = (unsigned)id & 63u;
    word->path[lane]->current_step = (int64_t)word->step[lane];
    word->path[lane]->last_distance_reached = word->last[lane];
}

void motion_release(EngineCtx *ctx, CharId id) {
    if (!engine_path_mirrored(ctx, id)) return;
    motion_sync_path(ctx, id);
    ctx->motion_words[(size_t)id >> 6].path[(unsigned)id & 63u]->mirrored_by = -1;
    ctx->motion_mirrored[(size_t)id >> 6] &= ~lane_bit(id);
    doze_forget_lane(&ctx->doze, id);
}

void path_release_slow(Path *p) {
    EngineCtx *ctx = g_doze ? g_doze->ctx : NULL;
    CharId id = p->mirrored_by;
    // A path of a context that is not bound (being freed, say) is left alone.
    if (ctx && engine_path_mirrored(ctx, id) &&
        ctx->motion_words[(size_t)id >> 6].path[(unsigned)id & 63u] == p) {
        motion_release(ctx, id);
    }
}

void engine_follow_coordinate(CharId id, Coord coord) {
    EngineCtx *ctx = g_doze ? g_doze->ctx : NULL;
    if (!ctx || !engine_path_mirrored(ctx, id)) return;
    MotionWord *word = &ctx->motion_words[(size_t)id >> 6];
    word->column[(unsigned)id & 63u] = (double)coord.column;
    word->row[(unsigned)id & 63u] = (double)coord.row;
}

// The step path_step would take, in its own operations and order: divide, ease,
// multiply, subtract, divide, interpolate, round half to even.
static bool lane_next(const MotionWord *m, unsigned lane, Coord *out, double *distance) {
    uint64_t bit = UINT64_C(1) << lane;
    double step = m->step[lane] + 1.0;
    if (!(step < m->max[lane])) return false;
    double ratio = step / m->max[lane];
    double factor = ratio;
    if (m->eased & bit) {
        factor = m->factors[lane] ? m->factors[lane][(size_t)step] : easing_ease(&m->path[lane]->ease, ratio);
    }
    double d = factor * m->total[lane];
    double remaining = d - m->offset[lane];
    double limit = m->limit[lane];
    if (m->deep & bit) {
        for (size_t j = 0; j < MOTION_CUTS; j++) remaining -= m->cuts[j][lane];
    }
    // Past every preceding segment: each difference is positive exactly when
    // the distance exceeded that segment, and the last is the smallest.
    if ((m->bounded & bit) && !(remaining > 0.0)) return false;
    if (m->over & bit) {
        remaining += limit;
    } else if (!(remaining <= limit)) {
        return false;
    }
    double t = limit == 0.0 ? 0.0 : remaining / limit;
    if (!(m->eased & bit) && !(t < 1.0)) t = 1.0;
    Coord start = coord_new((int64_t)m->sx[lane], (int64_t)m->sy[lane]);
    Coord end = coord_new((int64_t)m->ex[lane], (int64_t)m->ey[lane]);
    if (m->curved & bit) {
        Coord control = coord_new((int64_t)m->cx[lane], (int64_t)m->cy[lane]);
        *out = find_coord_on_bezier_curve(start, &control, 1, end, t);
    } else {
        *out = find_coord_on_line(start, end, t);
    }
    *distance = d;
    return true;
}

bool motion_step_one(EngineCtx *ctx, CharId id, Coord *out) {
    MotionWord *word = &ctx->motion_words[(size_t)id >> 6];
    unsigned lane = (unsigned)id & 63u;
    double distance;
    if (!lane_next(word, lane, out, &distance)) return false;
    word->step[lane] += 1.0;
    word->last[lane] = distance;
    return true;
}

// step_synced_scene's frame index for the lane's progress.
static double synced_index(const MotionWord *m, unsigned lane, double step, double distance) {
    double last = m->sync_last[lane];
    double ratio;
    if (m->by_step & (UINT64_C(1) << lane)) {
        ratio = (step > 1.0 ? step : 1.0) / (m->max[lane] > 1.0 ? m->max[lane] : 1.0);
    } else {
        double total = m->total[lane] > 1.0 ? m->total[lane] : 1.0;
        double remaining = m->total[lane] - distance;
        if (remaining < 1.0) remaining = 1.0;
        double reached = total - remaining;
        if (reached < 1.0) reached = 1.0;
        ratio = reached / total;
    }
    double index = (double)py_round_half_even(last * ratio);
    if (index > last) index = last;
    return index < 0.0 ? 0.0 : index;
}

static void prepare_one(MotionBatch *b, MotionWord *m, unsigned lane, uint64_t calm, uint64_t synced) {
    uint64_t bit = UINT64_C(1) << lane;
    Coord next;
    double distance;
    if (!lane_next(m, lane, &next, &distance)) return;
    b->old[lane] = m->last[lane];
    m->step[lane] += 1.0;
    m->last[lane] = distance;
    b->x[lane] = (double)next.column;
    b->y[lane] = (double)next.row;
    b->ready |= bit;
    bool same_visual = calm & bit;
    if (synced & bit) {
        b->index[lane] = synced_index(m, lane, m->step[lane], distance);
        same_visual = b->index[lane] == m->shown[lane];
    }
    if (b->x[lane] == m->column[lane] && b->y[lane] == m->row[lane]) {
        b->still |= bit;
        if (same_visual) b->idle |= bit;
    }
}

#ifdef GLYPHFX_MOTION_AVX2
// No "no-fma" here: a build whose -march already has FMA would then give this
// function a smaller ISA than the intrinsics it calls, and GCC refuses to
// inline them. With contraction off the multiplies and adds stay separate
// whether or not the target has FMA.
#if defined(__GNUC__) && !defined(__clang__)
#define MOTION_TARGET __attribute__((target("avx2"), optimize("fp-contract=off")))
#else
#define MOTION_TARGET __attribute__((target("avx2")))
#endif

// prepare_one on four neighbouring lanes at a time. Compiled with and without
// the deep lanes' subtractions, so that words without any do not pay for them.
MOTION_TARGET __attribute__((always_inline))
static inline void prepare_groups(MotionBatch *b, MotionWord *m, uint64_t slots, uint64_t calm, uint64_t synced,
                                  const bool deep) {
#if defined(__clang__)
#pragma clang fp contract(off)
#endif
    const __m256d one = _mm256_set1_pd(1.0);
    const __m256d zero = _mm256_setzero_pd();
    const __m256i places = _mm256_setr_epi64x(1, 2, 4, 8);
// A macro: clang takes the rounding mode only as a constant expression.
#define NEAREST (_MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC)
#define LOAD(field) _mm256_loadu_pd(m->field + g)
// The lanes whose bit is set in `bits`, as a mask of whole lanes.
#define LANES(bits)                                                                                  \
    _mm256_castsi256_pd(                                                                             \
        _mm256_cmpeq_epi64(_mm256_and_si256(_mm256_set1_epi64x((long long)(bits)), places), places))
#define GROUP(mask) ((unsigned)((mask) >> g) & 15u)
#define LERP(a, z) _mm256_add_pd(_mm256_mul_pd(u, a), _mm256_mul_pd(t, z))
    uint64_t ready = 0, idle = 0, still = 0;
    uint64_t singles = slots & m->tableless;
    slots &= ~m->tableless;
    while (slots) {
        unsigned g = (unsigned)__builtin_ctzll(slots) & ~3u;
        unsigned lanes = GROUP(slots);
        slots &= ~(UINT64_C(15) << g);
        __m256d step = _mm256_add_pd(LOAD(step), one);
        __m256d max = LOAD(max);
        __m256d ok = _mm256_and_pd(LANES(lanes), _mm256_cmp_pd(step, max, _CMP_LT_OQ));
        unsigned eased = GROUP(m->eased);
        __m256d factor = zero;
        if (lanes & ~eased) factor = _mm256_div_pd(step, max);
        if (lanes & eased) {
            // Each lane's table entry, by address.
            __m256d wanted = _mm256_and_pd(ok, LANES(eased));
            __m256i entry = _mm256_cvtepi32_epi64(_mm256_cvttpd_epi32(_mm256_and_pd(step, wanted)));
            __m256i table = _mm256_loadu_si256((const __m256i *)(const void *)(m->factors + g));
            __m256i address = _mm256_add_epi64(table, _mm256_slli_epi64(entry, 3));
            factor = _mm256_mask_i64gather_pd(factor, (const double *)0, address, wanted, 1);
        }
        __m256d total = LOAD(total);
        __m256d d = _mm256_mul_pd(factor, total);
        __m256d offset = LOAD(offset);
        __m256d limit = LOAD(limit);
        __m256d over = LANES(GROUP(m->over));
        __m256d remaining = _mm256_sub_pd(d, offset);
        if (deep) {
            for (size_t j = 0; j < MOTION_CUTS; j++) remaining = _mm256_sub_pd(remaining, LOAD(cuts[j]));
        }
        __m256d within = _mm256_or_pd(_mm256_cmp_pd(remaining, limit, _CMP_LE_OQ), over);
        __m256d above = _mm256_or_pd(_mm256_cmp_pd(remaining, zero, _CMP_GT_OQ), LANES(~GROUP(m->bounded) & 15u));
        ok = _mm256_and_pd(ok, _mm256_and_pd(within, above));
        remaining = _mm256_blendv_pd(remaining, _mm256_add_pd(remaining, limit), over);
        __m256d t = _mm256_div_pd(remaining, limit);
        // A linear ratio stops at 1, which min also picks over a NaN; an empty
        // segment gives 0.
        t = _mm256_blendv_pd(_mm256_min_pd(t, one), t, LANES(eased));
        t = _mm256_andnot_pd(_mm256_cmp_pd(limit, zero, _CMP_EQ_OQ), t);
        __m256d u = _mm256_sub_pd(one, t);
        __m256d sx = LOAD(sx), sy = LOAD(sy), ex = LOAD(ex), ey = LOAD(ey);
        __m256d x = LERP(sx, ex);
        __m256d y = LERP(sy, ey);
        unsigned curved = GROUP(m->curved);
        if (lanes & curved) {
            __m256d cx = LOAD(cx), cy = LOAD(cy);
            __m256d ax = LERP(sx, cx), ay = LERP(sy, cy);
            __m256d bx = LERP(cx, ex), by = LERP(cy, ey);
            x = _mm256_blendv_pd(x, LERP(ax, bx), LANES(curved));
            y = _mm256_blendv_pd(y, LERP(ay, by), LANES(curved));
        }
        x = _mm256_round_pd(x, NEAREST);
        y = _mm256_round_pd(y, NEAREST);
        __m256d last = LOAD(last);
        __m256i taken = _mm256_castpd_si256(ok);
        _mm256_storeu_pd(b->old + g, last);
        _mm256_maskstore_pd(m->step + g, taken, step);
        _mm256_maskstore_pd(m->last + g, taken, d);
        _mm256_storeu_pd(b->x + g, x);
        _mm256_storeu_pd(b->y + g, y);
        unsigned done = (unsigned)_mm256_movemask_pd(ok);
        __m256d same = _mm256_and_pd(_mm256_cmp_pd(x, LOAD(column), _CMP_EQ_OQ),
                                     _mm256_cmp_pd(y, LOAD(row), _CMP_EQ_OQ));
        unsigned unmoved = done & (unsigned)_mm256_movemask_pd(same);
        unsigned quiet = GROUP(calm);
        unsigned follows = done & GROUP(synced);
        if (follows) {
            __m256d final = LOAD(sync_last);
            __m256d by_step = _mm256_div_pd(_mm256_max_pd(step, one), _mm256_max_pd(max, one));
            __m256d whole = _mm256_max_pd(total, one);
            __m256d left = _mm256_max_pd(_mm256_sub_pd(total, d), one);
            __m256d by_distance = _mm256_div_pd(_mm256_max_pd(_mm256_sub_pd(whole, left), one), whole);
            __m256d ratio = _mm256_blendv_pd(by_distance, by_step, LANES(GROUP(m->by_step)));
            __m256d index = _mm256_round_pd(_mm256_mul_pd(final, ratio), NEAREST);
            index = _mm256_max_pd(_mm256_min_pd(index, final), zero);
            _mm256_storeu_pd(b->index + g, index);
            unsigned shown = (unsigned)_mm256_movemask_pd(_mm256_cmp_pd(index, LOAD(shown), _CMP_EQ_OQ));
            quiet = (quiet & ~follows) | (follows & shown);
        }
        ready |= (uint64_t)done << g;
        still |= (uint64_t)unmoved << g;
        idle |= (uint64_t)(unmoved & quiet) << g;
    }
#undef LERP
#undef GROUP
#undef LANES
#undef LOAD
#undef NEAREST
    b->ready = ready;
    b->still = still;
    b->idle = idle;
    while (singles) {
        prepare_one(b, m, (unsigned)__builtin_ctzll(singles), calm, synced);
        singles &= singles - 1;
    }
}

MOTION_TARGET
static void prepare_avx2(MotionBatch *b, MotionWord *m, uint64_t slots, uint64_t calm, uint64_t synced) {
    prepare_groups(b, m, slots, calm, synced, false);
}

MOTION_TARGET
static void prepare_avx2_deep(MotionBatch *b, MotionWord *m, uint64_t slots, uint64_t calm, uint64_t synced) {
    prepare_groups(b, m, slots, calm, synced, true);
}

static bool have_avx2(void) {
#if defined(_WIN32)
    return win32_have_avx2();
#else
    return __builtin_cpu_supports("avx2") != 0;
#endif
}
#endif

void motion_prepare(EngineCtx *ctx, size_t w, uint64_t lanes) {
    MotionBatch *b = &ctx->motion_batch;
    MotionWord *m = &ctx->motion_words[w];
    uint64_t calm = ctx->doze.calm[w];
    uint64_t synced = ctx->doze.synced[w];
    b->word = w;
    b->ready = 0;
    b->still = 0;
    b->idle = 0;
#ifdef GLYPHFX_MOTION_AVX2
    if (have_avx2()) {
        if (lanes & m->deep) {
            prepare_avx2_deep(b, m, lanes, calm, synced);
        } else {
            prepare_avx2(b, m, lanes, calm, synced);
        }
        b->waiting = b->idle;
        return;
    }
#endif
    while (lanes) {
        prepare_one(b, m, (unsigned)__builtin_ctzll(lanes), calm, synced);
        lanes &= lanes - 1;
    }
    b->waiting = b->idle;
}

void motion_pass(EngineCtx *ctx, uint64_t lanes) {
    MotionBatch *b = &ctx->motion_batch;
    lanes &= b->waiting;
    b->waiting &= ~lanes;
    b->ready &= ~lanes;
}

void motion_settle(EngineCtx *ctx) {
    MotionBatch *b = &ctx->motion_batch;
    Doze *d = &ctx->doze;
    if (!b->ready || !d->in_update || (size_t)d->cursor >> 6 != b->word) return;
    uint64_t after = ~(lane_bit(d->cursor) | (lane_bit(d->cursor) - 1));
    motion_pass(ctx, ~after);
    MotionWord *m = &ctx->motion_words[b->word];
    d->snapshot[b->word] |= b->waiting;
    uint64_t back = b->ready & after;
    while (back) {
        unsigned lane = (unsigned)__builtin_ctzll(back);
        back &= back - 1;
        m->step[lane] -= 1.0;
        m->last[lane] = b->old[lane];
    }
    b->ready = 0;
    b->waiting = 0;
}
