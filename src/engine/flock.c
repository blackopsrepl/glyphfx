#include "engine/flock.h"

#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils/geometry.h"
#include "utils/pycompat.h"

// The longest flight, in ticks. Longer ones are left to the engine.
#define FLOCK_STEPS 4096
// What gradient_with_steps makes of two colours and ten steps.
#define FLOCK_FRAMES 11

static _Noreturn void flock_oom(void) {
    fputs("glyphfx: out of memory (flock)\n", stderr);
    abort();
}

bool flock_fits(const EngineCtx *ctx, const CharId *ids, size_t n, double speed) {
    const Terminal *t = &ctx->terminal;
    if (t->config.existing_color_handling == EXISTING_COLOR_DYNAMIC) return false;
    if (t->config.existing_color_handling == EXISTING_COLOR_ALWAYS) {
        for (size_t i = 0; i < n; i++) {
            if (t->arena.items[ids[i]].uses_input_preexisting_colors) return false;
        }
    }
    // Flights start at most one cell outside the canvas; a diagonal one may
    // start as far beyond its side as the canvas is high.
    Coord farthest = coord_new(t->canvas.right + t->canvas.top + 2, t->canvas.top + 2);
    return find_length_of_line(coord_new(0, 0), farthest, true) / speed < FLOCK_STEPS - 1;
}

static int flock_fade(Flock *f, const Easing *ease, int64_t frame_ticks) {
    f->ease = *ease;
    f->tables = calloc(FLOCK_STEPS + 1, sizeof(double *));
    if (!f->tables) return -1;
    f->synced = frame_ticks == 0;
    f->frame_ticks = frame_ticks;
    if (f->synced) return 0;
    if (!f->frame_at) f->frame_at = malloc((FLOCK_STEPS + 1) * sizeof(uint32_t));
    if (!f->frame_at) return -1;
    for (int64_t tick = 0; tick <= FLOCK_STEPS; tick++) {
        int64_t frame = tick / frame_ticks;
        f->frame_at[tick] = (uint32_t)(frame < FLOCK_FRAMES ? frame : FLOCK_FRAMES - 1);
    }
    return 0;
}

int flock_init(Flock *f, EngineCtx *ctx, const Easing *ease, Color from, int64_t frame_ticks, bool lifted) {
    Terminal *t = &ctx->terminal;
    memset(f, 0, sizeof(*f));
    terminal_take_grid(t);
    f->from = from;
    f->lifted = lifted;
    f->cells = t->cache_width * t->cache_height;
    f->home = calloc(f->cells + 1, sizeof(uint64_t));
    f->air = malloc((f->cells + 1) * sizeof(uint64_t));
    f->row = malloc((t->cache_width + 1) * sizeof(VisualHandle));
    f->run_of = calloc(t->arena.len + 1, sizeof(uint32_t));
    return f->home && f->air && f->row && f->run_of ? flock_fade(f, ease, frame_ticks) : -1;
}

static void flock_free_tables(Flock *f) {
    for (size_t i = 0; f->tables && i <= FLOCK_STEPS; i++) free(f->tables[i]);
    free(f->tables);
    f->tables = NULL;
}

int flock_restart(Flock *f, const Easing *ease, int64_t frame_ticks) {
    flock_free_tables(f);
    memset(f->home, 0, (f->cells + 1) * sizeof(uint64_t));
    return flock_fade(f, ease, frame_ticks);
}

void flock_free(Flock *f) {
    flock_free_tables(f);
    free(f->flyers.block);
    free(f->frame_at);
    free(f->looks);
    free(f->runs);
    free(f->run_of);
    free(f->home);
    free(f->air);
    free(f->row);
    free(f->rest);
    memset(f, 0, sizeof(*f));
}

// Appends a symbol's looks in the colours of a fade; returns where, or 0.
static uint32_t flock_add_looks(Flock *f, const EngineCtx *ctx, SymbolId symbol, const Color *fade) {
    if (f->looks_len + FLOCK_FRAMES + 1 > f->looks_cap) {
        size_t cap = f->looks_cap ? f->looks_cap * 2 : 1024;
        VisualHandle *grown = realloc(f->looks, cap * sizeof(VisualHandle));
        if (!grown) return 0;
        f->looks = grown;
        f->looks_cap = cap;
    }
    if (!f->looks_len) f->looks[f->looks_len++] = 0;
    uint32_t at = (uint32_t)f->looks_len;
    for (size_t i = 0; i < FLOCK_FRAMES; i++) {
        ColorPair colors;
        memset(&colors, 0, sizeof(colors));
        colors.has_fg = true;
        colors.fg = fade[i];
        f->looks[f->looks_len++] = visual_make_appearance_symbol(symbol, &colors, false, ctx->terminal.config.no_color,
                                                                 ctx->terminal.config.xterm_colors);
    }
    return at;
}

static FlockRun *flock_slot(FlockRun *runs, size_t cap, const uint64_t key[2]) {
    uint64_t h = (key[0] ^ (key[1] * UINT64_C(0x9e3779b97f4a7c15))) * UINT64_C(0xff51afd7ed558ccd);
    size_t i = (size_t)(h >> 32) & (cap - 1);
    while (runs[i].run && (runs[i].key[0] != key[0] || runs[i].key[1] != key[1])) i = (i + 1) & (cap - 1);
    return &runs[i];
}

static uint32_t flock_run(Flock *f, const EngineCtx *ctx, SymbolId symbol, const Color *to) {
    if (f->runs_len * 2 >= f->runs_cap) {
        size_t cap = f->runs_cap ? f->runs_cap * 2 : 256;
        FlockRun *grown = calloc(cap, sizeof(FlockRun));
        if (!grown) return 0;
        for (size_t i = 0; i < f->runs_cap; i++) {
            if (f->runs[i].run) *flock_slot(grown, cap, f->runs[i].key) = f->runs[i];
        }
        free(f->runs);
        f->runs = grown;
        f->runs_cap = cap;
    }
    uint64_t key[2] = {symbol, 0};
    key[0] |= (uint64_t)to->is_xterm << 32 | (uint64_t)to->xterm << 40 | (uint64_t)to->hex_len << 48;
    memcpy(&key[1], to->hex, sizeof(to->hex));
    FlockRun *slot = flock_slot(f->runs, f->runs_cap, key);
    if (!slot->run) {
        Color stops[2] = {f->from, *to};
        Gradient gradient;
        if (gradient_with_steps(stops, 2, 10, false, &gradient) != 0) return 0;
        uint32_t run = flock_add_looks(f, ctx, symbol, gradient.spectrum);
        gradient_free(&gradient);
        if (!run) return 0;
        *slot = (FlockRun){{key[0], key[1]}, run};
        f->runs_len++;
    }
    return slot->run;
}

int flock_dress(Flock *f, const EngineCtx *ctx, CharId id, const Color *to) {
    uint32_t run = flock_run(f, ctx, ctx->terminal.arena.items[id].animation.input_symbol, to);
    f->run_of[id] = run;
    return run ? 0 : -1;
}

int flock_dress_plain(Flock *f, const EngineCtx *ctx, CharId id) {
    Color same[FLOCK_FRAMES];
    for (size_t i = 0; i < FLOCK_FRAMES; i++) same[i] = f->from;
    f->run_of[id] = flock_add_looks(f, ctx, ctx->terminal.arena.items[id].animation.input_symbol, same);
    return f->run_of[id] ? 0 : -1;
}

// One block holds every array, the widest types first.
static bool flyers_grow(Flyers *f) {
    size_t cap = f->cap ? f->cap * 2 : 1024;
    unsigned char *block = malloc(cap * (sizeof(double) + sizeof(double *) + 8 * sizeof(uint32_t)));
    if (!block) return false;
    Flyers old = *f;
    f->total = (double *)(void *)block;
    f->eased = (const double **)(void *)(f->total + cap);
    f->step = (int32_t *)(void *)(f->eased + cap);
    f->steps = f->step + cap;
    f->sx = (float *)(void *)(f->steps + cap);
    f->sy = f->sx + cap;
    f->ex = f->sy + cap;
    f->ey = f->ex + cap;
    f->order = (uint32_t *)(void *)(f->ey + cap);
    f->run = f->order + cap;
    if (f->len) {
        memcpy(f->total, old.total, f->len * sizeof(double));
        memcpy(f->eased, old.eased, f->len * sizeof(double *));
        memcpy(f->step, old.step, f->len * sizeof(int32_t));
        memcpy(f->steps, old.steps, f->len * sizeof(int32_t));
        memcpy(f->sx, old.sx, f->len * sizeof(float));
        memcpy(f->sy, old.sy, f->len * sizeof(float));
        memcpy(f->ex, old.ex, f->len * sizeof(float));
        memcpy(f->ey, old.ey, f->len * sizeof(float));
        memcpy(f->order, old.order, f->len * sizeof(uint32_t));
        memcpy(f->run, old.run, f->len * sizeof(uint32_t));
    }
    free(old.block);
    f->block = block;
    f->cap = cap;
    return true;
}

static void flyers_remove(Flyers *f, size_t i) {
    size_t last = --f->len;
    f->total[i] = f->total[last];
    f->eased[i] = f->eased[last];
    f->step[i] = f->step[last];
    f->steps[i] = f->steps[last];
    f->sx[i] = f->sx[last];
    f->sy[i] = f->sy[last];
    f->ex[i] = f->ex[last];
    f->ey[i] = f->ey[last];
    f->order[i] = f->order[last];
    f->run[i] = f->run[last];
}

// The easing at every step of a flight of `steps`, shared by all such flights.
static const double *flock_table(Flock *f, size_t steps) {
    if (!f->tables[steps]) {
        double *table = malloc((steps + 1) * sizeof(double));
        if (!table) return NULL;
        for (size_t k = 0; k <= steps; k++) table[k] = easing_ease(&f->ease, (double)k / (double)steps);
        f->tables[steps] = table;
    }
    return f->tables[steps];
}

int flock_launch(Flock *f, CharId id, Coord from, Coord to, double speed) {
    Flyers *flyers = &f->flyers;
    if (flyers->len == flyers->cap && !flyers_grow(flyers)) return -1;
    double total = find_length_of_line(from, to, true);
    int64_t steps = py_round_half_even(total / speed);
    // A flight too short for a step is over on its first tick all the same.
    if (steps < 1) steps = 1;
    if (steps > FLOCK_STEPS) return -1;
    const double *table = flock_table(f, (size_t)steps);
    if (!table) return -1;
    size_t i = flyers->len++;
    flyers->total[i] = total > 0.0 ? total : 1.0;
    flyers->eased[i] = table;
    flyers->step[i] = 0;
    flyers->steps[i] = (int32_t)steps;
    flyers->sx[i] = (float)from.column;
    flyers->sy[i] = (float)from.row;
    flyers->ex[i] = (float)to.column;
    flyers->ey[i] = (float)to.row;
    flyers->order[i] = (uint32_t)id + 1u;
    flyers->run[i] = f->run_of[id];
    return 0;
}

// The visible part of the grid, in canvas coordinates; wrapping around is how
// one comparison checks both ends. `spare` is the cell for the rest.
typedef struct {
    uint32_t left, columns;
    uint32_t bottom, rows;
    uint32_t width;
    uint32_t origin;  // the cell of coordinate 0, 0, were it visible
    uint32_t spare;
} FlockScreen;

static FlockScreen flock_screen(const Flock *f, const Terminal *t) {
    FlockScreen s = {.width = (uint32_t)t->cache_width, .spare = (uint32_t)f->cells};
    if (t->visible_left <= t->visible_right && t->visible_bottom <= t->visible_top) {
        s.left = (uint32_t)(t->visible_left - t->canvas_column_offset);
        s.bottom = (uint32_t)(t->visible_bottom - t->canvas_row_offset);
        s.columns = (uint32_t)(t->visible_right - t->visible_left + 1);
        s.rows = (uint32_t)(t->visible_top - t->visible_bottom + 1);
        s.origin = (uint32_t)(t->canvas_row_offset - 1) * s.width + (uint32_t)(t->canvas_column_offset - 1);
    }
    return s;
}

// Half to even, as the processor rounds a sum whose last bit is worth one.
static inline double flock_round(double x) {
#if defined(FLT_EVAL_METHOD) && FLT_EVAL_METHOD == 0
    const double ones = 0x1.8p52;
    return (x + ones) - ones;
#else
    return (double)py_round_half_even(x);
#endif
}

// Flyers per round of the kernel: their results stay in the first cache.
#define FLOCK_ROUND 256

typedef struct {
    double factor[FLOCK_ROUND];
    double done[FLOCK_ROUND], past[FLOCK_ROUND];  // the distance covered
    int32_t column[FLOCK_ROUND], row[FLOCK_ROUND];
    uint32_t cell[FLOCK_ROUND];
    int32_t frame[FLOCK_ROUND];
} FlockRound;

// path_step, find_coord_on_line and step_synced_scene for n flyers from `at`,
// operation for operation: their roundings decide the cell and the frame. Plain
// loops, which the compiler turns into vector code.
__attribute__((always_inline))
static inline void flock_kernel(const Flyers *f, size_t at, size_t n, const FlockScreen *screen, bool synced,
                                FlockRound *out) {
    const FlockScreen s = *screen;
    const double *restrict total = f->total + at, *restrict factor = out->factor;
    const float *restrict sx = f->sx + at, *restrict sy = f->sy + at;
    const float *restrict ex = f->ex + at, *restrict ey = f->ey + at;
    int32_t *restrict column = out->column, *restrict row = out->row, *restrict frame = out->frame;
    double *restrict done = out->done, *restrict past = out->past;
    uint32_t *restrict cell = out->cell;
    for (size_t i = 0; i < n; i++) {
        // Easing may pass the end: the walk takes the segment off and adds it.
        // In a loop of its own, because a sum worked out only when it is wanted
        // keeps the choice below from becoming vector code.
        done[i] = factor[i] * total[i];
        past[i] = (done[i] - total[i]) + total[i];
    }
    for (size_t i = 0; i < n; i++) {
        double t = (done[i] <= total[i] ? done[i] : past[i]) / total[i];
        double u = 1.0 - t;
        column[i] = (int32_t)flock_round(u * (double)sx[i] + t * (double)ex[i]);
        row[i] = (int32_t)flock_round(u * (double)sy[i] + t * (double)ey[i]);
    }
    for (size_t i = 0; i < n; i++) {
        uint32_t x = (uint32_t)column[i], y = (uint32_t)row[i];
        uint32_t seen = (0u - (uint32_t)(x - s.left < s.columns)) & (0u - (uint32_t)(y - s.bottom < s.rows));
        cell[i] = ((s.origin + y * s.width + x) & seen) | (s.spare & ~seen);
    }
    if (!synced) return;
    const double last = FLOCK_FRAMES - 1;
    for (size_t i = 0; i < n; i++) {
        double whole = total[i] > 1.0 ? total[i] : 1.0;
        double left = total[i] - done[i];
        left = left > 1.0 ? left : 1.0;
        double reached = whole - left;
        reached = reached > 1.0 ? reached : 1.0;
        double index = flock_round(last * (reached / whole));
        frame[i] = (int32_t)(index < last ? index : last);
    }
}

#if defined(__x86_64__) && !defined(_WIN32) && (defined(__GNUC__) || defined(__clang__))
#define FLOCK_AVX2 1
__attribute__((target("avx2")))
static void flock_kernel_avx2(const Flyers *f, size_t at, size_t n, const FlockScreen *screen, bool synced,
                              FlockRound *out) {
    flock_kernel(f, at, n, screen, synced, out);
}
#endif

static void flock_kernel_plain(const Flyers *f, size_t at, size_t n, const FlockScreen *screen, bool synced,
                               FlockRound *out) {
    flock_kernel(f, at, n, screen, synced, out);
}

static inline uint64_t flock_drawn(const Flock *f, uint32_t order, uint32_t run, size_t frame) {
    return (uint64_t)order << 32 | f->looks[run + frame];
}

static inline void flock_put(uint64_t *grid, size_t cell, uint64_t drawn) {
    grid[cell] = grid[cell] < drawn ? drawn : grid[cell];
}

static void flock_paint(Flock *f, Terminal *t) {
    size_t width = t->cache_width;
    for (size_t row = 0; row < t->cache_height; row++) {
        const uint64_t *from = f->air + row * width;
        VisualHandle *to = f->row;
        for (size_t x = 0; x < width; x++) to[x] = (VisualHandle)from[x];
        terminal_paint_row(t, row, to);
    }
}

void flock_show(Flock *f, EngineCtx *ctx) {
    const Flyers *flyers = &f->flyers;
    memcpy(f->air, f->home, (f->cells + 1) * sizeof(uint64_t));
    for (size_t i = 0; i < flyers->len; i++) {
        size_t row;
        size_t column;
        Coord at = coord_new((int64_t)flyers->sx[i], (int64_t)flyers->sy[i]);
        if (!terminal_cell_at(&ctx->terminal, at, &row, &column)) continue;
        flock_put(f->air, row * ctx->terminal.cache_width + column,
                  flock_drawn(f, flyers->order[i], flyers->run[i], 0));
    }
    flock_paint(f, &ctx->terminal);
}

// Advances the fades of those already in place.
static void flock_fade_rest(Flock *f) {
    size_t kept = 0;
    for (size_t i = 0; i < f->rest_len; i++) {
        FlockRest r = f->rest[i];
        if (r.ticks % f->frame_ticks == 0) {
            f->home[r.cell] = flock_drawn(f, r.order, r.run, (size_t)(r.ticks / f->frame_ticks));
        }
        r.ticks++;
        if (r.ticks < FLOCK_FRAMES * f->frame_ticks) f->rest[kept++] = r;
    }
    f->rest_len = kept;
}

static void flock_land(Flock *f, size_t i, size_t cell) {
    const Flyers *flyers = &f->flyers;
    uint32_t order = flyers->order[i];
    uint32_t run = flyers->run[i];
    int64_t ticks = flyers->step[i];
    uint64_t drawn = flock_drawn(f, f->lifted ? 0 : order, run, f->synced ? FLOCK_FRAMES - 1 : f->frame_at[ticks - 1]);
    flock_put(f->home, cell, drawn);
    flock_put(f->air, cell, drawn);
    if (f->synced || ticks >= FLOCK_FRAMES * f->frame_ticks) return;
    if (f->rest_len == f->rest_cap) {
        size_t cap = f->rest_cap ? f->rest_cap * 2 : 256;
        FlockRest *grown = realloc(f->rest, cap * sizeof(FlockRest));
        if (!grown) flock_oom();
        f->rest = grown;
        f->rest_cap = cap;
    }
    f->rest[f->rest_len++] = (FlockRest){order, run, (uint32_t)cell, ticks};
}

// The round of n flyers from `at`; the landed ones leave.
static void flock_fly(Flock *f, size_t at, size_t n, const FlockScreen *screen, FlockRound *round) {
    Flyers *flyers = &f->flyers;
    for (size_t i = 0; i < n; i++) round->factor[i] = flyers->eased[at + i][++flyers->step[at + i]];
#ifdef FLOCK_AVX2
    if (__builtin_cpu_supports("avx2")) {
        flock_kernel_avx2(flyers, at, n, screen, f->synced, round);
    } else
#endif
        flock_kernel_plain(flyers, at, n, screen, f->synced, round);
    if (!f->synced) {
        for (size_t i = 0; i < n; i++) round->frame[i] = (int32_t)f->frame_at[flyers->step[at + i] - 1];
    }
    uint64_t *air = f->air;
    const VisualHandle *looks = f->looks;
    const uint32_t *order = flyers->order + at, *run = flyers->run + at;
    const int32_t *step = flyers->step + at, *steps = flyers->steps + at;
    size_t landed = 0;
    for (size_t i = 0; i < n; i++) {
        size_t cell = round->cell[i];
        if (step[i] == steps[i]) {
            round->frame[landed++] = (int32_t)i;
            continue;
        }
        flock_put(air, cell, (uint64_t)order[i] << 32 | looks[run[i] + (uint32_t)round->frame[i]]);
    }
    // Backwards, so that whoever fills a place is not one of the landed.
    while (landed-- > 0) {
        size_t i = (size_t)round->frame[landed];
        flock_land(f, at + i, round->cell[i]);
        flyers_remove(flyers, at + i);
    }
}

void flock_tick(Flock *f, EngineCtx *ctx) {
    FlockRound round;
    FlockScreen screen = flock_screen(f, &ctx->terminal);
    if (f->rest_len) flock_fade_rest(f);
    memcpy(f->air, f->home, (f->cells + 1) * sizeof(uint64_t));
    // The last round first: a landed flyer's place is filled by one that has
    // had its turn.
    size_t at = (f->flyers.len + FLOCK_ROUND - 1) / FLOCK_ROUND * FLOCK_ROUND;
    while (at > 0) {
        at -= FLOCK_ROUND;
        size_t n = f->flyers.len - at;
        flock_fly(f, at, n < FLOCK_ROUND ? n : FLOCK_ROUND, &screen, &round);
    }
    flock_paint(f, &ctx->terminal);
}