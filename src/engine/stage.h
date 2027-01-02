// A stage for effects whose characters fly in straight or curved lines and then
// stand still: the grid is drawn from flat records instead of characters.
//
// Each cell keeps two words, a painter rank above a look, so the larger word is
// the one drawn. The base holds what stands still; the top adds this frame's
// flying characters, and the next frame puts the base back where they were.
// A frame is stage_begin, one stage_put per flying character, stage_end.
#ifndef GLYPHFX_STAGE_H
#define GLYPHFX_STAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "engine/terminal.h"
#include "engine/visual.h"
#include "utils/easing.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/pycompat.h"

#define STAGE_OFF UINT32_MAX  // the cell of a coordinate off the screen

// Looks of one symbol in a row of colours.
typedef struct {
    size_t len;
    VisualHandle looks[];
} LookRun;

// A standing character still playing its last scene.
typedef struct {
    const LookRun *run;
    int64_t next;  // the tick its look changes
    int64_t end;   // the tick its scene completes
    uint32_t cell;
    uint32_t rank;
    uint32_t at;
    uint32_t ticks;  // per look
} StageFade;

typedef struct {
    Terminal *t;
    uint32_t width;
    uint32_t left, bottom;    // what to take off a coordinate to count cells from 0
    uint32_t first_column, first_row;  // the visible part of the grid
    uint32_t columns, rows;
    uint64_t *base;
    uint64_t *top;
    uint32_t *covered;      // cells of this frame's flying characters
    uint32_t *was_covered;  // and of the last one's
    size_t covered_len;
    size_t was_covered_len;
    uint32_t *faded;        // cells whose base changed before this frame's flights
    size_t faded_len;
    uint32_t *changed;      // scratch for stage_end
    StageFade *fades;
    size_t fades_len;
    int64_t now;            // ticks since the start
    bool redraw;
} Stage;

// Takes the grid over (terminal_take_grid) for at most `sprites` characters.
int stage_init(Stage *s, Terminal *t, size_t sprites);
void stage_free(Stage *s);
void stage_begin(Stage *s);
void stage_end(Stage *s);
// Empties the base: everything standing takes off. Before stage_begin, and not
// while the stage plays fades.
void stage_clear(Stage *s);
// Stands a character still for good. It shows from the next frame on, or the
// first; in this one, put it as well.
void stage_settle(Stage *s, uint32_t cell, uint32_t rank, VisualHandle look);
// Lands a flying character whose last scene shows each look of the run for
// `ticks` ticks and had its first tick at `start`; the stage plays the rest.
void stage_land(Stage *s, uint32_t cell, uint32_t rank, const LookRun *run, uint32_t ticks, int64_t start);

// Painter order: the layer (0 to 3), then the character's id.
static inline uint32_t stage_rank(uint32_t layer, uint32_t character_id) {
    return layer << 30 | character_id;
}

static inline uint32_t stage_cell(const Stage *s, int32_t column, int32_t row) {
    uint32_t x = (uint32_t)column - s->left;
    uint32_t y = (uint32_t)row - s->bottom;
    if (x - s->first_column >= s->columns || y - s->first_row >= s->rows) return STAGE_OFF;
    return y * s->width + x;
}

static inline void stage_put(Stage *s, uint32_t cell, uint32_t rank, VisualHandle look) {
    if (cell == STAGE_OFF) return;
    uint64_t word = (uint64_t)rank << 32 | look;
    uint64_t held = s->top[cell];
    s->top[cell] = word > held ? word : held;
    s->covered[s->covered_len++] = cell;
}

// The look of a scene that has had `age` ticks before this one.
static inline VisualHandle look_run_at(const LookRun *run, int64_t age, int64_t ticks) {
    uint64_t at = (uint64_t)age / (uint64_t)ticks;
    return run->looks[at < run->len ? at : run->len - 1];
}

// --- looks ---

// Runs of looks by symbol and two colours, each made once.
typedef struct {
    struct LookRunEntry *slots;
    size_t cap;
    size_t len;
    bool no_color;
    bool xterm_colors;
} LookRuns;

void stage_runs_init(LookRuns *m, const Terminal *t);
void stage_runs_free(LookRuns *m);
const LookRun *stage_runs_find(const LookRuns *m, SymbolId symbol, const Color *from, const Color *to);
const LookRun *stage_runs_add(LookRuns *m, SymbolId symbol, const Color *from, const Color *to, const Color *colors,
                             size_t n);
// The symbol in gradient_with_steps(from, to). NULL on failure.
const LookRun *stage_runs_fade(LookRuns *m, SymbolId symbol, const Color *from, const Color *to, int64_t steps);
// One symbol in one foreground colour.
VisualHandle look_of(const Terminal *t, SymbolId symbol, const Color *fg);

// --- glides ---

// An easing by step, one table per step count.
typedef struct {
    Easing ease;
    double **tables;
    size_t cap;
    size_t values;
} EaseCurve;

void ease_curve_init(EaseCurve *c, Easing ease);
void ease_curve_free(EaseCurve *c);
// steps + 1 factors, or NULL: then ease each step.
const double *ease_curve_get(EaseCurve *c, int64_t steps);

static inline double ease_curve_at(const EaseCurve *c, const double *factors, int64_t step, int64_t steps) {
    return factors ? factors[step] : easing_ease(&c->ease, (double)step / (double)steps);
}

typedef struct {
    int32_t column;
    int32_t row;
} Spot;

static inline int32_t round_half_even_32(double x) {
#if defined(__SSE2__)
    return _mm_cvtsd_si32(_mm_set_sd(x));
#else
    int64_t whole = py_round_half_even(x);
    return whole > INT32_MAX || whole < INT32_MIN ? INT32_MIN : (int32_t)whole;
#endif
}

#if defined(__SSE2__)
static inline Spot spot_round(__m128d at) {
    Spot spot;
    _mm_storel_epi64((__m128i *)(void *)&spot, _mm_cvtpd_epi32(at));
    return spot;
}
#endif

// find_coord_on_line; points are {column, row}.
static inline Spot spot_on_line(const double from[2], const double to[2], double t) {
#if defined(__SSE2__)
    return spot_round(_mm_add_pd(_mm_mul_pd(_mm_set1_pd(1.0 - t), _mm_loadu_pd(from)),
                                 _mm_mul_pd(_mm_set1_pd(t), _mm_loadu_pd(to))));
#else
    Spot spot = {round_half_even_32((1.0 - t) * from[0] + t * to[0]),
                 round_half_even_32((1.0 - t) * from[1] + t * to[1])};
    return spot;
#endif
}

// find_coord_on_bezier_curve with one control point.
static inline Spot spot_on_curve(const double from[2], const double control[2], const double to[2], double t) {
#if defined(__SSE2__)
    __m128d u = _mm_set1_pd(1.0 - t);
    __m128d v = _mm_set1_pd(t);
    __m128d c = _mm_loadu_pd(control);
    __m128d a = _mm_add_pd(_mm_mul_pd(u, _mm_loadu_pd(from)), _mm_mul_pd(v, c));
    __m128d b = _mm_add_pd(_mm_mul_pd(u, c), _mm_mul_pd(v, _mm_loadu_pd(to)));
    return spot_round(_mm_add_pd(_mm_mul_pd(u, a), _mm_mul_pd(v, b)));
#else
    double p[2];
    for (int i = 0; i < 2; i++) {
        double a = (1.0 - t) * from[i] + t * control[i];
        double b = (1.0 - t) * control[i] + t * to[i];
        p[i] = (1.0 - t) * a + t * b;
    }
    Spot spot = {round_half_even_32(p[0]), round_half_even_32(p[1])};
    return spot;
#endif
}

// The point of find_coords_on_circle at `arm`, the radius times {cos, sin}.
static inline Spot spot_on_circle(const double centre[2], const double arm[2]) {
#if defined(__SSE2__)
    __m128d c = _mm_loadu_pd(centre);
    __m128d at = _mm_add_pd(c, _mm_loadu_pd(arm));
    return spot_round(_mm_add_pd(at, _mm_move_sd(_mm_setzero_pd(), _mm_sub_pd(at, c))));
#else
    double x = centre[0] + arm[0];
    double x_diff = x - centre[0];
    Spot spot = {round_half_even_32(x + x_diff), round_half_even_32(centre[1] + arm[1])};
    return spot;
#endif
}

// A path with one waypoint, flown as the engine does.
typedef struct {
    double from[2];
    double to[2];
    double length;
    double reached;  // the path's last_distance_reached
    const EaseCurve *curve;
    const double *factors;
    int64_t step;
    int64_t steps;
} Glide;

void glide_start(Glide *f, EaseCurve *curve, double speed, Coord from, Coord to);

// The share of a last segment covered: a distance past its end has the length
// taken off and added again, as the engine's walk does.
static inline double segment_share(double distance, double length) {
    if (distance > length) distance = distance - length + length;
    return distance / length;
}

static inline Spot glide_step(Glide *f) {
    if (f->steps == 0) {
        Spot end = {(int32_t)f->to[0], (int32_t)f->to[1]};
        return end;
    }
    f->step++;
    double distance = ease_curve_at(f->curve, f->factors, f->step, f->steps) * f->length;
    f->reached = distance;
    return spot_on_line(f->from, f->to, segment_share(distance, f->length));
}

static inline bool glide_over(const Glide *f) {
    return f->step == f->steps;
}

// The frame of a distance-synced scene of n frames that the engine shows.
static inline size_t synced_frame(double total, double reached, size_t n) {
    double whole = total > 1.0 ? total : 1.0;
    double remaining = total - reached;
    if (remaining < 1.0) remaining = 1.0;
    double done = whole - remaining;
    if (done < 1.0) done = 1.0;
    int32_t at = round_half_even_32((double)(n - 1) * (done / whole));
    return at < 0 ? 0 : (size_t)at < n ? (size_t)at : n - 1;
}

#endif