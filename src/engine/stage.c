#include "engine/stage.h"

#include <stdlib.h>
#include <string.h>

int stage_init(Stage *s, Terminal *t, size_t sprites) {
    memset(s, 0, sizeof(*s));
    terminal_take_grid(t);
    t->sparse = true;
    s->t = t;
    s->width = (uint32_t)t->cache_width;
    s->left = (uint32_t)(1 - t->canvas_column_offset);
    s->bottom = (uint32_t)(1 - t->canvas_row_offset);
    s->first_column = (uint32_t)(t->visible_left - 1);
    s->first_row = (uint32_t)(t->visible_bottom - 1);
    s->columns = t->visible_right >= t->visible_left ? (uint32_t)(t->visible_right - t->visible_left + 1) : 0;
    s->rows = t->visible_top >= t->visible_bottom ? (uint32_t)(t->visible_top - t->visible_bottom + 1) : 0;
    size_t cells = t->cache_width * t->cache_height;
    s->base = calloc(cells + 1, sizeof(uint64_t));
    s->top = calloc(cells + 1, sizeof(uint64_t));
    s->covered = malloc((sprites + 1) * sizeof(uint32_t));
    s->was_covered = malloc((sprites + 1) * sizeof(uint32_t));
    s->faded = malloc((sprites + 1) * sizeof(uint32_t));
    s->fades = malloc((sprites + 1) * sizeof(StageFade));
    s->changed = malloc((sprites + 1) * sizeof(uint32_t));
    s->redraw = true;
    return s->base && s->top && s->covered && s->was_covered && s->faded && s->fades && s->changed ? 0 : -1;
}

void stage_free(Stage *s) {
    free(s->base);
    free(s->top);
    free(s->covered);
    free(s->was_covered);
    free(s->faded);
    free(s->changed);
    free(s->fades);
    memset(s, 0, sizeof(*s));
}

void stage_settle(Stage *s, uint32_t cell, uint32_t rank, VisualHandle look) {
    if (cell != STAGE_OFF && rank >= s->base[cell] >> 32) s->base[cell] = (uint64_t)rank << 32 | look;
}

void stage_begin(Stage *s) {
    s->now++;
    uint32_t *last = s->covered;
    s->covered = s->was_covered;
    s->was_covered = last;
    s->was_covered_len = s->covered_len;
    s->covered_len = 0;
    for (size_t i = 0; i < s->was_covered_len; i++) s->top[last[i]] = s->base[last[i]];
    if (s->redraw) memcpy(s->top, s->base, s->t->cache_width * s->t->cache_height * sizeof(uint64_t));

    s->faded_len = 0;
    for (size_t i = 0; i < s->fades_len;) {
        StageFade *f = &s->fades[i];
        if (s->now == f->next) {
            f->next += f->ticks;
            f->at++;
            if (f->cell != STAGE_OFF) {
                stage_settle(s, f->cell, f->rank, f->run->looks[f->at]);
                s->top[f->cell] = s->base[f->cell];
                s->faded[s->faded_len++] = f->cell;
            }
        }
        if (s->now == f->end) {
            *f = s->fades[--s->fades_len];
        } else {
            i++;
        }
    }
}

void stage_land(Stage *s, uint32_t cell, uint32_t rank, const LookRun *run, uint32_t ticks, int64_t start) {
    int64_t at = (s->now - start) / ticks;
    int64_t last = (int64_t)run->len - 1;
    int64_t end = start + (int64_t)run->len * ticks - 1;
    if (at > last) at = last;
    stage_settle(s, cell, rank, run->looks[at]);
    stage_put(s, cell, rank, run->looks[at]);
    if (s->now >= end) return;
    s->fades[s->fades_len++] = (StageFade){.run = run,
                                           .next = at < last ? start + (at + 1) * ticks : INT64_MAX,
                                           .end = end,
                                           .cell = cell,
                                           .rank = rank,
                                           .at = (uint32_t)at,
                                           .ticks = ticks};
}

void stage_clear(Stage *s) {
    size_t cells = s->t->cache_width * s->t->cache_height;
    memset(s->base, 0, cells * sizeof(uint64_t));
    s->redraw = true;
}

// Collects the cells whose look changed, then paints those. Whether a flying
// character moved this tick is a coin toss, so collecting takes no branch.
static void paint_changed(Stage *s, const uint32_t *cells, size_t n) {
    const VisualHandle *restrict shown = s->t->cell_visual;
    const uint64_t *restrict top = s->top;
    uint32_t *restrict changed = s->changed;
    size_t len = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t cell = cells[i];
        changed[len] = cell;
        len += shown[cell] != (VisualHandle)top[cell];
    }
    for (size_t i = 0; i < len; i++) {
        uint32_t cell = changed[i];
        terminal_paint_cell(s->t, cell, (VisualHandle)top[cell]);
    }
}

void stage_end(Stage *s) {
    if (s->redraw) {
        uint32_t cells = (uint32_t)(s->t->cache_width * s->t->cache_height);
        for (uint32_t cell = 0; cell < cells; cell++) {
            terminal_paint_cell(s->t, cell, (VisualHandle)s->top[cell]);
        }
        s->redraw = false;
        return;
    }
    paint_changed(s, s->was_covered, s->was_covered_len);
    paint_changed(s, s->faded, s->faded_len);
    paint_changed(s, s->covered, s->covered_len);
}

// --- looks ---

typedef struct LookRunEntry {
    LookRun *run;  // NULL: a free slot
    SymbolId symbol;
    Color from;
    Color to;
} LookRunEntry;

void stage_runs_init(LookRuns *m, const Terminal *t) {
    memset(m, 0, sizeof(*m));
    m->no_color = t->config.no_color;
    m->xterm_colors = t->config.xterm_colors;
}

void stage_runs_free(LookRuns *m) {
    for (size_t i = 0; i < m->cap; i++) free(m->slots[i].run);
    free(m->slots);
    memset(m, 0, sizeof(*m));
}

static uint32_t color_bits(const Color *c) {
    return (uint32_t)c->rgb[0] << 16 | (uint32_t)c->rgb[1] << 8 | c->rgb[2];
}

// The entry's slot, or the free one it would take.
static size_t stage_runs_slot(const LookRuns *m, SymbolId symbol, const Color *from, const Color *to) {
    uint64_t h = (uint64_t)symbol * UINT64_C(0x9E3779B97F4A7C15);
    h = (h ^ color_bits(from)) * UINT64_C(0xBF58476D1CE4E5B9);
    h = (h ^ h >> 32 ^ color_bits(to)) * UINT64_C(0x94D049BB133111EB);
    size_t mask = m->cap - 1;
    size_t at = (size_t)(h >> 32) & mask;
    while (m->slots[at].run && (m->slots[at].symbol != symbol || memcmp(&m->slots[at].to, to, sizeof(*to)) != 0 ||
                                memcmp(&m->slots[at].from, from, sizeof(*from)) != 0)) {
        at = (at + 1) & mask;
    }
    return at;
}

const LookRun *stage_runs_find(const LookRuns *m, SymbolId symbol, const Color *from, const Color *to) {
    return m->cap ? m->slots[stage_runs_slot(m, symbol, from, to)].run : NULL;
}

const LookRun *stage_runs_add(LookRuns *m, SymbolId symbol, const Color *from, const Color *to, const Color *colors,
                             size_t n) {
    if (!n) return NULL;
    if (m->len * 2 >= m->cap) {
        LookRuns grown = *m;
        grown.cap = m->cap ? m->cap * 2 : 256;
        grown.slots = calloc(grown.cap, sizeof(LookRunEntry));
        if (!grown.slots) return NULL;
        for (size_t i = 0; i < m->cap; i++) {
            const LookRunEntry *e = &m->slots[i];
            if (e->run) grown.slots[stage_runs_slot(&grown, e->symbol, &e->from, &e->to)] = *e;
        }
        free(m->slots);
        *m = grown;
    }
    LookRun *run = malloc(sizeof(*run) + n * sizeof(VisualHandle));
    if (!run) return NULL;
    run->len = n;
    ColorPair pair;
    memset(&pair, 0, sizeof(pair));
    pair.has_fg = true;
    for (size_t i = 0; i < n; i++) {
        pair.fg = colors[i];
        run->looks[i] = visual_make_appearance_symbol(symbol, &pair, false, m->no_color, m->xterm_colors);
    }
    LookRunEntry *e = &m->slots[stage_runs_slot(m, symbol, from, to)];
    e->run = run;
    e->symbol = symbol;
    e->from = *from;
    e->to = *to;
    m->len++;
    return run;
}

const LookRun *stage_runs_fade(LookRuns *m, SymbolId symbol, const Color *from, const Color *to, int64_t steps) {
    const LookRun *run = stage_runs_find(m, symbol, from, to);
    if (run) return run;
    Color stops[2] = {*from, *to};
    Gradient gradient;
    if (gradient_with_steps(stops, 2, steps, false, &gradient) != 0) return NULL;
    run = stage_runs_add(m, symbol, from, to, gradient.spectrum, gradient.len);
    gradient_free(&gradient);
    return run;
}

VisualHandle look_of(const Terminal *t, SymbolId symbol, const Color *fg) {
    ColorPair pair;
    memset(&pair, 0, sizeof(pair));
    pair.has_fg = true;
    pair.fg = *fg;
    return visual_make_appearance_symbol(symbol, &pair, false, t->config.no_color, t->config.xterm_colors);
}

// --- glides ---

#define CURVE_MAX_STEPS (1 << 16)
#define CURVE_MAX_VALUES (1u << 20)

void ease_curve_init(EaseCurve *c, Easing ease) {
    memset(c, 0, sizeof(*c));
    c->ease = ease;
}

void ease_curve_free(EaseCurve *c) {
    for (size_t i = 0; i < c->cap; i++) free(c->tables[i]);
    free(c->tables);
    c->tables = NULL;
    c->cap = 0;
}

const double *ease_curve_get(EaseCurve *c, int64_t steps) {
    if (steps < 1 || steps > CURVE_MAX_STEPS) return NULL;
    size_t n = (size_t)steps;
    if (n < c->cap && c->tables[n]) return c->tables[n];
    if (c->values + n + 1 > CURVE_MAX_VALUES) return NULL;
    if (n >= c->cap) {
        size_t cap = c->cap ? c->cap : 256;
        while (cap <= n) cap *= 2;
        double **grown = realloc(c->tables, cap * sizeof(double *));
        if (!grown) return NULL;
        for (size_t i = c->cap; i < cap; i++) grown[i] = NULL;
        c->tables = grown;
        c->cap = cap;
    }
    double *factors = malloc((n + 1) * sizeof(double));
    if (!factors) return NULL;
    for (size_t step = 0; step <= n; step++) {
        factors[step] = easing_ease(&c->ease, (double)step / (double)steps);
    }
    c->tables[n] = factors;
    c->values += n + 1;
    return factors;
}

void glide_start(Glide *f, EaseCurve *curve, double speed, Coord from, Coord to) {
    f->from[0] = (double)from.column;
    f->from[1] = (double)from.row;
    f->to[0] = (double)to.column;
    f->to[1] = (double)to.row;
    f->length = find_length_of_line(from, to, true);
    f->reached = 0.0;
    f->step = 0;
    f->steps = py_round_half_even(f->length / speed);
    f->curve = curve;
    f->factors = ease_curve_get(curve, f->steps);
}