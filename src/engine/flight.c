#include "engine/flight.h"

#include <float.h>
#include <stdlib.h>
#include <string.h>

#include "utils/pycompat.h"

void flight_init(Flight *f, bool curved, const Easing *ease) {
    memset(f, 0, sizeof(*f));
    f->curved = curved;
    if (ease) {
        f->has_ease = true;
        f->ease = *ease;
    }
}

void flight_free(Flight *f) {
    for (size_t i = 0; i < f->tables_cap; i++) free(f->tables[i]);
    free(f->tables);
    free(f->block);
    memset(f, 0, sizeof(*f));
}

// One block holds every array, the widest types first.
static bool flight_grow(Flight *f) {
    size_t cap = f->cap ? f->cap * 2 : 256;
    size_t stride = 8 * sizeof(double) + sizeof(double *) + 5 * sizeof(int32_t);
    if (cap < f->cap || cap > SIZE_MAX / stride) return false;
    unsigned char *block = malloc(cap * stride);
    if (!block) return false;
    Flight old = *f;
    double **doubles[8] = {&f->total, &f->factor, &f->sx, &f->sy, &f->cx, &f->cy, &f->ex, &f->ey};
    double *from[8] = {old.total, old.factor, old.sx, old.sy, old.cx, old.cy, old.ex, old.ey};
    double *to = (double *)(void *)block;
    for (size_t k = 0; k < 8; k++, to += cap) {
        if (f->len) memcpy(to, from[k], f->len * sizeof(double));
        *doubles[k] = to;
    }
    f->eased = (const double **)(void *)to;
    if (f->len) memcpy(f->eased, old.eased, f->len * sizeof(double *));
    int32_t *ints = (int32_t *)(void *)(f->eased + cap);
    int32_t **words[4] = {&f->step, &f->steps, &f->column, &f->row};
    int32_t *word_from[4] = {old.step, old.steps, old.column, old.row};
    for (size_t k = 0; k < 4; k++, ints += cap) {
        if (f->len) memcpy(ints, word_from[k], f->len * sizeof(int32_t));
        *words[k] = ints;
    }
    f->tag = (uint32_t *)(void *)ints;
    if (f->len) memcpy(f->tag, old.tag, f->len * sizeof(uint32_t));
    free(f->block);
    f->block = block;
    f->cap = cap;
    return true;
}

// The easing at every step of a path of `steps`, shared by all such paths.
static const double *flight_table(Flight *f, size_t steps) {
    if (steps >= f->tables_cap) {
        size_t cap = f->tables_cap ? f->tables_cap : 128;
        while (cap <= steps) cap *= 2;
        double **grown = realloc(f->tables, cap * sizeof(double *));
        if (!grown) return NULL;
        memset(grown + f->tables_cap, 0, (cap - f->tables_cap) * sizeof(double *));
        f->tables = grown;
        f->tables_cap = cap;
    }
    if (!f->tables[steps]) {
        double *table = malloc((steps + 1) * sizeof(double));
        if (!table) return NULL;
        for (size_t k = 0; k <= steps; k++) {
            double ratio = (double)k / (double)steps;
            table[k] = f->has_ease ? easing_ease(&f->ease, ratio) : ratio;
        }
        f->tables[steps] = table;
    }
    return f->tables[steps];
}

int flight_launch(Flight *f, uint32_t tag, Coord start, Coord end, Coord control, double speed) {
    if (f->len == f->cap && !flight_grow(f)) return -1;
    double total = f->curved ? find_length_of_bezier_curve(start, &control, 1, end)
                             : find_length_of_line(start, end, true);
    int64_t steps = py_round_half_even(total / speed);
    if (steps > INT32_MAX - 1) return -1;
    if (steps <= 0 || total == 0.0) {
        // Too short for a step: the first tick ends it at its end.
        steps = 1;
        total = 1.0;
        start = end;
        control = end;
    }
    // Slow flights may last millions of ticks. Cache only short curves.
    const double *table = steps <= 2048 ? flight_table(f, (size_t)steps) : NULL;
    if (steps <= 2048 && !table) return -1;
    size_t i = f->len++;
    f->tag[i] = tag;
    f->step[i] = 0;
    f->steps[i] = (int32_t)steps;
    f->column[i] = (int32_t)start.column;
    f->row[i] = (int32_t)start.row;
    f->total[i] = total;
    f->eased[i] = table;
    f->sx[i] = (double)start.column;
    f->sy[i] = (double)start.row;
    f->cx[i] = (double)control.column;
    f->cy[i] = (double)control.row;
    f->ex[i] = (double)end.column;
    f->ey[i] = (double)end.row;
    return 0;
}

void flight_remove(Flight *f, size_t i) {
    size_t last = --f->len;
    if (i == last) return;
    f->tag[i] = f->tag[last];
    f->step[i] = f->step[last];
    f->steps[i] = f->steps[last];
    f->column[i] = f->column[last];
    f->row[i] = f->row[last];
    f->total[i] = f->total[last];
    f->factor[i] = f->factor[last];
    f->eased[i] = f->eased[last];
    f->sx[i] = f->sx[last];
    f->sy[i] = f->sy[last];
    f->cx[i] = f->cx[last];
    f->cy[i] = f->cy[last];
    f->ex[i] = f->ex[last];
    f->ey[i] = f->ey[last];
}

// Half to even, as the processor rounds a sum whose last bit is worth one.
static inline int32_t flight_round(double x) {
#if defined(FLT_EVAL_METHOD) && FLT_EVAL_METHOD == 0
    const double ones = 0x1.8p52;
    return (int32_t)((x + ones) - ones);
#else
    return (int32_t)py_round_half_even(x);
#endif
}

// path_step and the interpolation behind it, operation for operation: their
// roundings decide which cell a character lands in. Plain loops, which the
// compiler turns into vector code.
__attribute__((always_inline))
static inline void flight_kernel(const Flight *f) {
    size_t n = f->len;
    const double *restrict total = f->total, *restrict factor = f->factor;
    const double *restrict sx = f->sx, *restrict sy = f->sy, *restrict cx = f->cx, *restrict cy = f->cy;
    const double *restrict ex = f->ex, *restrict ey = f->ey;
    int32_t *restrict column = f->column, *restrict row = f->row;
    const double most = f->has_ease ? DBL_MAX : 1.0;  // only an eased path may pass its end
    if (f->curved) {
        for (size_t i = 0; i < n; i++) {
            double d = factor[i] * total[i];
            double past = (d - total[i]) + total[i];
            double t = (d <= total[i] ? d : past) / total[i];
            t = t < most ? t : most;
            double u = 1.0 - t;
            double ax = u * sx[i] + t * cx[i], ay = u * sy[i] + t * cy[i];
            double bx = u * cx[i] + t * ex[i], by = u * cy[i] + t * ey[i];
            column[i] = flight_round(u * ax + t * bx);
            row[i] = flight_round(u * ay + t * by);
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            double d = factor[i] * total[i];
            double past = (d - total[i]) + total[i];
            double t = (d <= total[i] ? d : past) / total[i];
            t = t < most ? t : most;
            double u = 1.0 - t;
            column[i] = flight_round(u * sx[i] + t * ex[i]);
            row[i] = flight_round(u * sy[i] + t * ey[i]);
        }
    }
}

#if defined(__x86_64__) && !defined(_WIN32) && (defined(__GNUC__) || defined(__clang__))
#define FLIGHT_AVX2 1
__attribute__((target("avx2")))
static void flight_kernel_avx2(const Flight *f) {
    flight_kernel(f);
}
#endif

static void flight_kernel_plain(const Flight *f) {
    flight_kernel(f);
}

void flight_advance(Flight *f) {
    for (size_t i = 0; i < f->len; i++) {
        int32_t step = ++f->step[i];
        if (f->eased[i]) {
            f->factor[i] = f->eased[i][step];
        } else {
            double ratio = (double)step / (double)f->steps[i];
            f->factor[i] = f->has_ease ? easing_ease(&f->ease, ratio) : ratio;
        }
    }
#ifdef FLIGHT_AVX2
    if (__builtin_cpu_supports("avx2")) {
        flight_kernel_avx2(f);
        return;
    }
#endif
    flight_kernel_plain(f);
}