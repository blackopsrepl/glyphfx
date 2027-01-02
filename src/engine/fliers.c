#include "engine/fliers.h"

#include <float.h>
#include <stdlib.h>
#include <string.h>

#include "utils/pycompat.h"

#define NEVER INT64_MAX
#define CALENDAR 1024  // ticks ahead, a power of two; later turns wait there and go round again
#define LIFT (UINT32_C(1) << 31)
#define TABLE_STEPS (1 << 16)
#define TABLE_VALUES ((size_t)1 << 20)

typedef struct {
    int32_t row, column;  // on the screen
    int32_t cell;         // -1 off it
} Place;

struct Flier {
    double distance;
    double per_column, per_row;  // progress to cross one; 0 on an axis it does not move on
    const double *factors;       // the easing by step, or NULL
    int64_t steps;
    int64_t launched;
    int64_t move_at;
    int64_t look_at;
    const Frame *frames;
    int64_t ticks;       // the scene's length
    uint32_t frames_len;
    uint32_t frame;      // shown at look_at
    int32_t from_column, from_row, to_column, to_row;
    Place place;
    uint32_t rank;       // painter order
    VisualHandle look;
    int32_t next, prev;  // in its cell
    int32_t due_next;    // in its calendar tick
};

struct FlierCell {
    int32_t first;
    int32_t owner;  // the one drawn
};

int fliers_init(Fliers *f, Terminal *t, size_t cap, Easing ease, FlierScene scene, bool lifted) {
    memset(f, 0, sizeof(*f));
    terminal_take_grid(t);
    t->sparse = true;
    f->terminal = t;
    f->ease = ease;
    f->scene = scene;
    f->lifted = lifted;
    f->last = -1;
    size_t cells = t->cache_width * t->cache_height;
    if (cap > INT32_MAX || cells > INT32_MAX) return -1;
    f->items = malloc((cap + 1) * sizeof(Flier));
    f->cells = malloc((cells + 1) * sizeof(FlierCell));
    f->calendar = malloc(CALENDAR * sizeof(int32_t));
    if (!f->items || !f->cells || !f->calendar) return -1;
    f->cap = cap;
    memset(f->cells, 0xFF, (cells + 1) * sizeof(FlierCell));
    memset(f->calendar, 0xFF, CALENDAR * sizeof(int32_t));
    return 0;
}

void fliers_free(Fliers *f) {
    for (size_t i = 0; i < f->tables_cap; i++) free(f->tables[i]);
    free(f->tables);
    free(f->items);
    free(f->cells);
    free(f->calendar);
    memset(f, 0, sizeof(*f));
}

// Paths of as many steps share their easing. Bounded: past that, and when out
// of memory, each step is eased on its own.
static const double *ease_table(Fliers *f, int64_t steps) {
    if (steps > TABLE_STEPS) return NULL;
    size_t n = (size_t)steps;
    if (n >= f->tables_cap) {
        size_t cap = f->tables_cap ? f->tables_cap : 512;
        while (cap <= n) cap *= 2;
        double **grown = realloc(f->tables, cap * sizeof(double *));
        if (!grown) return NULL;
        memset(grown + f->tables_cap, 0, (cap - f->tables_cap) * sizeof(double *));
        f->tables = grown;
        f->tables_cap = cap;
    }
    if (!f->tables[n]) {
        if (f->table_values + n + 1 > TABLE_VALUES) return NULL;
        double *table = malloc((n + 1) * sizeof(double));
        if (!table) return NULL;
        for (size_t k = 0; k <= n; k++) table[k] = easing_ease(&f->ease, (double)k / (double)n);
        f->tables[n] = table;
        f->table_values += n + 1;
    }
    return f->tables[n];
}

int fliers_add(Fliers *f, CharId id, Coord start, double speed, VisualHandle look, FrameRun scene) {
    if (f->len == f->cap || speed <= 0.0 || !scene.len || scene.len > UINT32_MAX) return -1;
    const EffectCharacter *ch = &f->terminal->arena.items[id];
    Coord end = ch->input_coord;
    double distance = find_length_of_line(start, end, true);
    int64_t steps = py_round_half_even(distance / speed);
    if (steps <= 0) {
        // Too short for a step: the first tick ends it at its end.
        steps = 1;
        start = end;
        distance = 0.0;
    }
    Flier *a = &f->items[f->len++];
    memset(a, 0, sizeof(*a));
    a->distance = distance;
    if (end.column != start.column) a->per_column = 1.0 / (double)(end.column - start.column);
    if (end.row != start.row) a->per_row = 1.0 / (double)(end.row - start.row);
    a->factors = ease_table(f, steps);
    a->steps = steps;
    a->move_at = NEVER;
    a->look_at = NEVER;
    a->frames = scene.frames;
    a->frames_len = (uint32_t)scene.len;
    a->ticks = scene.total_steps;
    a->from_column = (int32_t)start.column;
    a->from_row = (int32_t)start.row;
    a->to_column = (int32_t)end.column;
    a->to_row = (int32_t)end.row;
    a->place.cell = -1;
    a->rank = f->lifted ? ch->character_id | LIFT : ch->character_id;
    a->look = look;
    return 0;
}

// A tick `after` now, kept clear of NEVER.
static int64_t tick_after(const Fliers *f, int64_t after) {
    return after < NEVER - 1 - f->now ? f->now + after : NEVER - 1;
}

static void await_turn(Fliers *f, int32_t i) {
    Flier *a = &f->items[i];
    int64_t at = a->move_at < a->look_at ? a->move_at : a->look_at;
    if (at == NEVER) return;
    if (at - f->now >= CALENDAR) at = f->now + CALENDAR - 1;
    int32_t *due = &f->calendar[at & (CALENDAR - 1)];
    a->due_next = *due;
    *due = i;
}

static void start_scene(Fliers *f, Flier *a) {
    a->look_at = f->now;
    int64_t end = tick_after(f, a->ticks - 1);
    if (end > f->last) f->last = end;
}

void fliers_launch(Fliers *f, size_t index) {
    Flier *a = &f->items[index];
    a->launched = f->now;
    a->move_at = f->now;
    int64_t end = tick_after(f, a->steps - 1);
    if (end > f->last) f->last = end;
    if (f->scene == FLIER_SCENE_AT_LAUNCH) start_scene(f, a);
    await_turn(f, (int32_t)index);
}

// Half to even, as the processor rounds a sum whose last bit is worth one.
static inline int32_t round_even(double x) {
#if defined(FLT_EVAL_METHOD) && FLT_EVAL_METHOD == 0
    const double ones = 0x1.8p52;
    return (int32_t)((x + ones) - ones);
#else
    return (int32_t)py_round_half_even(x);
#endif
}

// Narrows (*low, *high) to the progress that surely rounds to `at` on an axis.
// The margin covers the rounding of both the progress and the interpolation.
static inline void narrow(int32_t from, int32_t at, double per, double *low, double *high) {
    const double margin = 1e-8;
    double middle = (double)(at - from) * per;
    double half = (per < 0.0 ? -per : per) * 0.5 - margin;
    if (middle - half > *low) *low = middle - half;
    if (middle + half < *high) *high = middle + half;
}

// Takes the step due now and finds the next that may leave the cell. Path
// stepping and interpolation are the engine's, operation for operation: their
// roundings decide which cell a character is in.
static Place fly(const Fliers *f, Flier *a) {
    int64_t step = f->now - a->launched + 1;
    const double *factors = a->factors;
    double t = 0.0;
    if (a->distance != 0.0) {
        double factor = factors ? factors[step] : easing_ease(&f->ease, (double)step / (double)a->steps);
        double d = factor * a->distance;
        if (!(d <= a->distance)) d = (d - a->distance) + a->distance;
        t = d / a->distance;
    }
    int32_t column = round_even((1.0 - t) * (double)a->from_column + t * (double)a->to_column);
    int32_t row = round_even((1.0 - t) * (double)a->from_row + t * (double)a->to_row);
    if (step == a->steps) {
        a->move_at = NEVER;
    } else {
        int64_t next = step + 1;
        if (factors) {
            double low = -DBL_MAX;
            double high = DBL_MAX;
            if (a->per_column != 0.0) narrow(a->from_column, column, a->per_column, &low, &high);
            if (a->per_row != 0.0) narrow(a->from_row, row, a->per_row, &low, &high);
            while (next < a->steps && factors[next] > low && factors[next] < high) next++;
        }
        a->move_at = a->launched + next - 1;
    }
    const Terminal *term = f->terminal;
    int64_t x = column + term->canvas_column_offset;
    int64_t y = row + term->canvas_row_offset;
    if (y < term->visible_bottom || y > term->visible_top || x < term->visible_left || x > term->visible_right) {
        return (Place){0, 0, -1};
    }
    return (Place){(int32_t)(y - 1), (int32_t)(x - 1), (int32_t)((size_t)(y - 1) * term->cache_width + (size_t)(x - 1))};
}

// Draws the highest of a cell's characters.
static void redraw(Fliers *f, Place at) {
    FlierCell *cell = &f->cells[at.cell];
    int32_t best = cell->first;
    if (best >= 0) {
        for (int32_t o = f->items[best].next; o >= 0; o = f->items[o].next) {
            if (f->items[o].rank > f->items[best].rank) best = o;
        }
    }
    cell->owner = best;
    terminal_paint_cell(f->terminal, (size_t)at.cell, best < 0 ? 0 : f->items[best].look);
}

static void leave(Fliers *f, int32_t i) {
    Flier *a = &f->items[i];
    FlierCell *cell = &f->cells[a->place.cell];
    if (a->next >= 0) f->items[a->next].prev = a->prev;
    if (a->prev >= 0) {
        f->items[a->prev].next = a->next;
    } else {
        cell->first = a->next;
    }
    if (cell->owner == i) redraw(f, a->place);
}

static void join(Fliers *f, int32_t i) {
    Flier *a = &f->items[i];
    FlierCell *cell = &f->cells[a->place.cell];
    a->next = cell->first;
    a->prev = -1;
    if (a->next >= 0) f->items[a->next].prev = i;
    cell->first = i;
    if (cell->owner < 0 || a->rank > f->items[cell->owner].rank) {
        cell->owner = i;
        terminal_paint_cell(f->terminal, (size_t)a->place.cell, a->look);
    }
}

static void take_turn(Fliers *f, int32_t i) {
    Flier *a = &f->items[i];
    Place place = a->place;
    bool sank = false;
    if (a->move_at == f->now) {
        place = fly(f, a);
        if (a->move_at == NEVER) {
            sank = f->lifted;
            a->rank &= ~LIFT;
            if (f->scene == FLIER_SCENE_ON_LANDING) start_scene(f, a);
        }
    }
    bool restyled = false;
    if (a->look_at == f->now) {
        const Frame *frame = &a->frames[a->frame++];
        a->look_at = a->frame < a->frames_len ? tick_after(f, frame->duration) : NEVER;
        restyled = frame->visual && frame->visual != a->look;
        if (restyled) a->look = frame->visual;
    }
    if (place.cell != a->place.cell) {
        if (a->place.cell >= 0) leave(f, i);
        a->place = place;
        if (place.cell >= 0) join(f, i);
    } else if (place.cell >= 0) {
        if (sank) {
            redraw(f, place);
        } else if (restyled && f->cells[place.cell].owner == i) {
            terminal_paint_cell(f->terminal, (size_t)place.cell, a->look);
        }
    }
    await_turn(f, i);
}

void fliers_tick(Fliers *f) {
    int32_t *due = &f->calendar[f->now & (CALENDAR - 1)];
    int32_t i = *due;
    *due = -1;
    while (i >= 0) {
        int32_t next = f->items[i].due_next;
        take_turn(f, i);
        i = next;
    }
    f->now++;
}