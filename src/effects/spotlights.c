#include "effects/spotlights.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/active_characters.h"
#include "engine/animation.h"
#include "engine/canvas.h"
#include "engine/character.h"
#include "engine/ctx.h"
#include "engine/motion.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/pycompat.h"

typedef struct {
    ColorPair bright;
    ColorPair dark;
} ColorPair2;

typedef struct {
    uint64_t key;  // 0 when empty
    ColorPair colors;
} DimColors;

typedef struct {
    uint64_t key;  // 0 when empty
    VisualHandle visual;
} DimLook;

typedef struct {
    SymbolId symbol;
    uint32_t color;  // number of the style's bright colours
} Style;

// A dimmed look depends on the character's glyph and bright colours (its
// style) and on its offset from the nearest beam (a cell of the offset table);
// the beam's range is part of every key. Both caches are direct mapped.
#define DIM_COLOR_BITS 12
#define DIM_LOOK_BITS 16  // swept 16 to 20: larger tables cost more in cache misses
#define LIT_BEAMS 8

typedef struct {
    CharId id;
    int32_t column;
    int32_t row;
} Lit;

// The looks every glyph of the text has in one colour, made when first shown.
typedef struct {
    Color color;
    VisualHandle any;     // one of the looks, to make the others from
    VisualHandle *looks;  // by glyph number, 0 until made
} Tint;

// Where a beam meets the row it is being drawn on: columns from 0, end
// exclusive. Bright is the part inside the falloff radius.
typedef struct {
    int64_t first, end;
    int64_t bright_first, bright_end;
    int64_t column;
    size_t rows_away;
} BeamSpan;

// Without input colours to honour, rows are painted whole: dark, then the
// beams' falloff, then their bright parts.
typedef struct {
    Tint *tints;
    size_t tints_len, tints_cap;
    uint32_t *tint_slots;  // open addressing by colour, one above the number
    size_t tint_slots_cap;
    SymbolId *glyphs;
    size_t glyphs_len;
    // By canvas cell, row by row from the bottom; a glyph of 0 is an empty cell.
    uint32_t *glyph;
    uint32_t *tint;  // the bright colour
    VisualHandle *bright;
    VisualHandle *dark;
    size_t width, height;
    uint32_t *base;  // the tints that are some cell's bright colour
    size_t base_len;
    uint32_t *base_of;  // and a tint's place among them
    // For the range being drawn: how far a beam and its bright part reach to
    // either side by rows away (-1 when not at all), and the dimmed tint by
    // bright colour and offset, one above its number.
    int64_t range;
    bool kept;  // the range was drawn before, so dimmed tints are worth keeping
    int64_t *reach;
    int64_t *bright_reach;
    uint32_t *dimmed;
    size_t dimmed_cap;
    size_t dimmed_columns, dimmed_rows;
    BeamSpan *spans;
    VisualHandle *row;     // of the canvas
    VisualHandle *screen;  // the same as the screen shows it
    bool *lit;  // rows that are not all dark
} SpotPaint;

typedef struct {
    SpotlightsConfig config;
    Lit *lit;       // the characters in the beams, in no particular order
    size_t lit_len;
    Lit *next_lit;  // storage for the next illumination
    uint32_t *lit_stamp;  // per character: the last illumination that lit it
    uint32_t stamp;
    CharId *grid;  // the character of each canvas cell, column by column, or CHAR_ID_NONE
    int64_t *reach;  // per |column offset|: the rows a beam of reach_range covers
    int64_t reach_range;
    ColorPair2 *color_map;
    bool *color_present;  // the characters a beam can light: all of the input's
    uint8_t *shown;       // per character: the constant look it wears, if any
    size_t map_len;
    // style is NULL when a character's own input colours override its look.
    uint32_t *style;     // per character
    uint32_t *color_of;  // per character: the number of its bright colours
    size_t n_styles;
    DimColors *dim_colors;
    DimLook *dim_looks;
    double *lengths;  // per |row offset|, |column offset|: the distance, -1 until asked
    size_t lengths_width;
    size_t lengths_height;
    Coord lit_from[LIT_BEAMS];  // the beams of the last illumination
    size_t lit_beams;           // 0 before the first, or when there are too many to keep
    int64_t lit_range;
    bool lit_expanding;
    CharId *spotlights;
    size_t spotlights_len;
    size_t spotlights_cap;
    int64_t illuminate_range;
    int64_t search_duration;
    bool searching;
    bool expanding;
    bool complete;
    SpotPaint *paint;  // NULL when each character is restyled by itself
} Spotlights;

// A character keeps SHOWN_BRIGHT or SHOWN_DARK until this effect restyles it,
// so putting the same look on again is skipped.
enum { SHOWN_OTHER, SHOWN_BRIGHT, SHOWN_DARK };

static void push_color_default(ColorList *list, const char *hex) {
    if (list->len == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 4;
        Color *grown = realloc(list->items, cap * sizeof(Color));
        if (!grown) {
            return;
        }
        list->items = grown;
        list->cap = cap;
    }
    Color c;
    color_from_hex(hex, &c);
    list->items[list->len++] = c;
}

static void push_int_default(IntList *list, int64_t v) {
    if (list->len == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 4;
        int64_t *grown = realloc(list->items, cap * sizeof(int64_t));
        if (!grown) {
            return;
        }
        list->items = grown;
        list->cap = cap;
    }
    list->items[list->len++] = v;
}

static void spotlight_push(Spotlights *st, CharId id) {
    if (st->spotlights_len == st->spotlights_cap) {
        size_t cap = st->spotlights_cap ? st->spotlights_cap * 2 : 8;
        CharId *grown = realloc(st->spotlights, cap * sizeof(CharId));
        if (!grown) {
            return;
        }
        st->spotlights = grown;
        st->spotlights_cap = cap;
    }
    st->spotlights[st->spotlights_len++] = id;
}

void spotlights_config_defaults(void *cfg_ptr) {
    SpotlightsConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    cfg->beam_width_ratio = 2.0;
    cfg->beam_falloff = 0.3;
    cfg->search_duration = 550;
    cfg->search_speed_range.start = 0.35;
    cfg->search_speed_range.end = 0.75;
    cfg->spotlight_count = 3;
    push_color_default(&cfg->final_gradient_stops, "ab48ff");
    push_color_default(&cfg->final_gradient_stops, "e7b2b2");
    push_color_default(&cfg->final_gradient_stops, "fffebd");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void spotlights_free_config(void *cfg_ptr) {
    SpotlightsConfig *cfg = cfg_ptr;
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static ColorPair adjust_pair(const ColorPair *in, double factor) {
    ColorPair out;
    memset(&out, 0, sizeof(out));
    out.has_fg = in->has_fg;
    if (in->has_fg) {
        out.fg = color_adjust_brightness(&in->fg, factor);
    }
    out.has_bg = in->has_bg;
    if (in->has_bg) {
        out.bg = color_adjust_brightness(&in->bg, factor);
    }
    return out;
}

static bool has_input_colors(const EngineCtx *ctx, CharId id) {
    const EffectCharacter *ch = &ctx->terminal.arena.items[id];
    return ch->animation.has_input_fg || ch->animation.has_input_bg;
}

// Returns true and fills *out when an expand override applies.
static bool get_expand_color_override(const Spotlights *st, const EngineCtx *ctx, CharId id, ColorPair *out) {
    if (ctx->terminal.config.existing_color_handling != EXISTING_COLOR_DYNAMIC || !st->expanding) {
        return false;
    }
    const EffectCharacter *ch = &ctx->terminal.arena.items[id];
    if (!ch->animation.has_input_fg && ch->animation.has_input_bg) {
        memset(out, 0, sizeof(*out));
        out->has_bg = true;
        out->bg = ch->animation.input_bg_color;
        return true;
    }
    if (!has_input_colors(ctx, id)) {
        memset(out, 0, sizeof(*out));
        return true;
    }
    return false;
}

// Reference Canvas.random_coord(rng, false, false) evaluates its column and row
// arguments left-to-right. Calling the engine helper here would let the C
// compiler evaluate them right-to-left and swap the two RNG draws, so sequence
// them explicitly to preserve the reference RNG order.
static Coord canvas_random_coord_inside(EngineCtx *ctx) {
    int64_t column = canvas_random_column(&ctx->terminal.canvas, &ctx->rng, false);
    int64_t row = canvas_random_row(&ctx->terminal.canvas, &ctx->rng, false);
    return coord_new(column, row);
}

static Coord find_coord_at_minimum_distance(EngineCtx *ctx, Coord origin_coord, int64_t minimum_distance) {
    for (;;) {
        Coord coord = canvas_random_coord_inside(ctx);
        double distance = find_length_of_line(origin_coord, coord, false);
        if (distance >= (double)minimum_distance) {
            return coord;
        }
    }
}

static int make_spotlights(Spotlights *st, EngineCtx *ctx, int64_t num) {
    int64_t minimum_distance = py_floor_div(ctx->terminal.canvas.right, 4);
    for (int64_t s = 0; s < num; s++) {
        Coord spawn_coord = canvas_random_coord(&ctx->terminal.canvas, &ctx->rng, true, false);
        CharId spotlight = terminal_add_character(&ctx->terminal, "O", spawn_coord);
        spotlight_push(st, spotlight);

        CoordVec targets;
        coordvec_init(&targets);
        Coord last_coord = canvas_random_coord_inside(ctx);
        coordvec_push(&targets, last_coord);
        for (int i = 0; i < 10; i++) {
            last_coord = find_coord_at_minimum_distance(ctx, last_coord, minimum_distance);
            coordvec_push(&targets, last_coord);
        }
        const char **paths = NULL;
        size_t paths_len = 0;
        size_t paths_cap = 0;
        for (size_t i = 0; i < targets.len; i++) {
            double speed = rng_uniform(&ctx->rng, st->config.search_speed_range.start,
                                       st->config.search_speed_range.end);
            char path_id[32];
            snprintf(path_id, sizeof(path_id), "%zu", paths_len);
            const char *pid = NULL;
            if (motion_new_path(&ctx->terminal.arena.items[spotlight].motion, speed, true,
                                easing_named(EASE_IN_OUT_QUAD), false, 0, 0, false, path_id, &pid) != 0) {
                free(paths);
                coordvec_free(&targets);
                return -1;
            }
            Coord bezier_control = canvas_random_coord(&ctx->terminal.canvas, &ctx->rng, true, false);
            Path *p = (Path *)om_get(&ctx->terminal.arena.items[spotlight].motion.paths, pid);
            Waypoint wp;
            memset(&wp, 0, sizeof(wp));
            if (path_new_waypoint(p, targets.items[i], &bezier_control, 1, "", &wp) != 0) {
                waypoint_free(&wp);
                free(paths);
                coordvec_free(&targets);
                return -1;
            }
            waypoint_free(&wp);
            if (paths_len == paths_cap) {
                size_t cap = paths_cap ? paths_cap * 2 : 16;
                const char **grown = realloc(paths, cap * sizeof(char *));
                if (!grown) {
                    free(paths);
                    coordvec_free(&targets);
                    return -1;
                }
                paths = grown;
                paths_cap = cap;
            }
            paths[paths_len++] = pid;
        }
        // Path ids are interned: the array is freed, its names are not.
        int chain_rc = engine_chain_paths(ctx, spotlight, paths, paths_len, true);
        free(paths);
        if (chain_rc != 0) {
            coordvec_free(&targets);
            return -1;
        }
        coordvec_free(&targets);

        Coord canvas_center = ctx->terminal.canvas.center;
        const char *center_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[spotlight].motion, 0.5, true,
                            easing_named(EASE_IN_OUT_SINE), false, 0, 0, false, "center", &center_path) != 0) {
            return -1;
        }
        Path *cp = (Path *)om_get(&ctx->terminal.arena.items[spotlight].motion.paths, center_path);
        Waypoint wp;
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(cp, canvas_center, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            return -1;
        }
        waypoint_free(&wp);
    }
    return 0;
}

// Restyles the character; `look` names the constant look `colors` is, or
// SHOWN_OTHER. An expand override takes precedence over either.
static void show_colors(Spotlights *st, EngineCtx *ctx, CharId id, const ColorPair *colors, uint8_t look) {
    ColorPair override;
    if (get_expand_color_override(st, ctx, id, &override)) {
        colors = &override;
        look = SHOWN_OTHER;
    }
    if (look != SHOWN_OTHER && st->shown[id] == look) {
        return;
    }
    st->shown[id] = look;
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    animation_set_appearance(&ch->animation, ch->uses_input_preexisting_colors, ch->input_symbol, colors);
}

static int styles_alloc(Spotlights *st, const Canvas *canvas) {
    size_t n = st->map_len ? st->map_len : 1;
    st->lengths_width = (size_t)canvas->right + 1;
    st->lengths_height = (size_t)canvas->top + 1;
    size_t cells = st->lengths_width * st->lengths_height;
    st->style = calloc(n, sizeof(uint32_t));
    st->color_of = calloc(n, sizeof(uint32_t));
    st->dim_colors = calloc((size_t)1 << DIM_COLOR_BITS, sizeof(DimColors));
    st->dim_looks = calloc((size_t)1 << DIM_LOOK_BITS, sizeof(DimLook));
    st->lengths = malloc(cells * sizeof(double));
    if (!st->style || !st->color_of || !st->dim_colors || !st->dim_looks || !st->lengths) {
        return -1;
    }
    for (size_t i = 0; i < cells; i++) {
        st->lengths[i] = -1.0;
    }
    return 0;
}

// Numbers the distinct (glyph, bright colours) among the characters.
static int make_styles(Spotlights *st, EngineCtx *ctx) {
    if (ctx->terminal.config.existing_color_handling == EXISTING_COLOR_ALWAYS) {
        return 0;
    }
    if (styles_alloc(st, &ctx->terminal.canvas) != 0) {
        return -1;
    }
    size_t cap = 64;
    while (cap < st->map_len * 2) {
        cap *= 2;
    }
    // Open addressing, entries one above the number they stand for.
    uint32_t *by_style = calloc(cap, sizeof(uint32_t));
    uint32_t *by_color = calloc(cap, sizeof(uint32_t));
    Style *styles = malloc((st->map_len ? st->map_len : 1) * sizeof(Style));
    CharId *colors = malloc((st->map_len ? st->map_len : 1) * sizeof(CharId));
    uint32_t n_colors = 0;
    bool ok = by_style && by_color && styles && colors;
    for (size_t id = 0; ok && id < st->map_len; id++) {
        if (!st->color_present[id]) {
            continue;
        }
        // ColorPair is all bytes, zeroed before use: equal bytes, equal colours.
        const ColorPair *bright = &st->color_map[id].bright;
        uint64_t hash = UINT64_C(14695981039346656037);
        for (size_t b = 0; b < sizeof(*bright); b++) {
            hash = (hash ^ ((const unsigned char *)bright)[b]) * UINT64_C(1099511628211);
        }
        size_t at = (size_t)(hash >> 20) & (cap - 1);
        while (by_color[at] &&
               memcmp(&st->color_map[colors[by_color[at] - 1]].bright, bright, sizeof(*bright)) != 0) {
            at = (at + 1) & (cap - 1);
        }
        if (!by_color[at]) {
            colors[n_colors] = (CharId)id;
            by_color[at] = ++n_colors;
        }
        uint32_t color = by_color[at] - 1;
        SymbolId symbol = ctx->terminal.arena.items[id].animation.input_symbol;
        at = ((size_t)color * 2654435761u + (size_t)symbol * 40503u) & (cap - 1);
        while (by_style[at] &&
               (styles[by_style[at] - 1].symbol != symbol || styles[by_style[at] - 1].color != color)) {
            at = (at + 1) & (cap - 1);
        }
        if (!by_style[at]) {
            styles[st->n_styles] = (Style){.symbol = symbol, .color = color};
            by_style[at] = (uint32_t)++st->n_styles;
        }
        st->style[id] = by_style[at] - 1;
        st->color_of[id] = color;
    }
    free(by_style);
    free(by_color);
    free(styles);
    free(colors);
    return ok ? 0 : -1;
}

static size_t dim_slot(uint64_t key, int bits) {
    return (size_t)((key * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - bits));
}

// Dims the character by `factor`, which its offset `cell` from the beam and the
// range determine.
static void show_dimmed(Spotlights *st, EngineCtx *ctx, CharId id, int64_t range_, size_t cell, double factor) {
    uint64_t place = ((uint64_t)range_ * (st->lengths_width * st->lengths_height) + cell) * st->n_styles + 1;
    uint64_t key = place + st->style[id];
    Animation *anim = &ctx->terminal.arena.items[id].animation;
    DimLook *look = &st->dim_looks[dim_slot(key, DIM_LOOK_BITS)];
    st->shown[id] = SHOWN_OTHER;
    if (look->key != key) {
        uint64_t color_key = place + st->color_of[id];
        DimColors *dim = &st->dim_colors[dim_slot(color_key, DIM_COLOR_BITS)];
        if (dim->key != color_key) {
            dim->colors = adjust_pair(&st->color_map[id].bright, factor);
            dim->key = color_key;
        }
        look->visual = visual_make_appearance_symbol(anim->input_symbol, &dim->colors, false, anim->no_color,
                                                     anim->use_xterm_colors);
        look->key = look->visual ? key : 0;
    }
    animation_show_visual(anim, look->visual);
}

// Whether the beams light exactly what they lit last time; remembers them.
static bool same_light(Spotlights *st, const EngineCtx *ctx, int64_t range_) {
    if (st->spotlights_len == 0 || st->spotlights_len > LIT_BEAMS) {
        st->lit_beams = 0;
        return false;
    }
    bool same = st->lit_beams == st->spotlights_len && st->lit_range == range_ && st->lit_expanding == st->expanding;
    for (size_t i = 0; i < st->spotlights_len; i++) {
        Coord beam = ctx->terminal.arena.items[st->spotlights[i]].motion.current_coord;
        same = same && coord_eq(beam, st->lit_from[i]);
        st->lit_from[i] = beam;
    }
    st->lit_beams = st->spotlights_len;
    st->lit_range = range_;
    st->lit_expanding = st->expanding;
    return same;
}

// find_length_of_line with doubled rows; *cell is its place in the offset
// table, which ignores signs as hypot does, or SIZE_MAX outside it.
static double beam_length(Spotlights *st, Coord beam, Coord at, size_t *cell) {
    size_t columns = (size_t)llabs((long long)(at.column - beam.column));
    size_t rows = (size_t)llabs((long long)(at.row - beam.row));
    if (!st->style || columns >= st->lengths_width || rows >= st->lengths_height) {
        *cell = SIZE_MAX;
        return find_length_of_line(beam, at, true);
    }
    *cell = rows * st->lengths_width + columns;
    double *length = &st->lengths[*cell];
    if (*length < 0.0) {
        *length = find_length_of_line(beam, at, true);
    }
    return *length;
}

// The beam's outline at each column offset, worked out once per range.
static const int64_t *beam_reach(Spotlights *st, int64_t range_) {
    if (st->reach_range != range_) {
        for (int64_t x = 0; x <= range_; x++) {
            st->reach[x] = circle_row_offset(coord_new(0, 0), range_, x);
        }
        st->reach_range = range_;
    }
    return st->reach;
}

static void illuminate_chars(Spotlights *st, EngineCtx *ctx, int64_t range_) {
    if (same_light(st, ctx, range_)) {
        return;
    }
    const Terminal *t = &ctx->terminal;
    const int64_t *reach = beam_reach(st, range_);
    const int64_t width = t->canvas.right;
    const int64_t height = t->canvas.top;
    const uint32_t stamp = ++st->stamp;
    Lit *lit = st->next_lit;
    size_t lit_len = 0;
    for (size_t i = 0; i < st->spotlights_len; i++) {
        // find_coords_in_circle, clipped to the canvas: cells outside it hold
        // no character, and a wide beam is mostly outside.
        Coord beam = t->arena.items[st->spotlights[i]].motion.current_coord;
        int64_t left = beam.column - range_ > 1 ? beam.column - range_ : 1;
        int64_t right = beam.column + range_ < width ? beam.column + range_ : width;
        for (int64_t x = left; x <= right; x++) {
            int64_t offset = reach[x < beam.column ? beam.column - x : x - beam.column];
            int64_t low = beam.row - offset > 1 ? beam.row - offset : 1;
            int64_t high = beam.row + offset < height ? beam.row + offset : height;
            const CharId *column = &st->grid[(x - 1) * height];
            for (int64_t y = low; y <= high; y++) {
                CharId id = column[y - 1];
                if (id != CHAR_ID_NONE && st->lit_stamp[id] != stamp) {
                    st->lit_stamp[id] = stamp;
                    lit[lit_len++] = (Lit){.id = id, .column = (int32_t)x, .row = (int32_t)y};
                }
            }
        }
    }

    // Each character is restyled at most once here, and nothing observes the
    // order, so neither list is sorted.
    for (size_t i = 0; i < st->lit_len; i++) {
        CharId id = st->lit[i].id;
        if (st->lit_stamp[id] != stamp) {
            show_colors(st, ctx, id, &st->color_map[id].dark, SHOWN_DARK);
        }
    }

    // Most of a beam is inside its falloff radius and needs no exact distance:
    // the integer squared distance settles those, with a margin far wider than
    // the rounding of either side.
    const double falloff_start = (double)range_ * (1.0 - st->config.beam_falloff);
    const double inside = falloff_start > 0.0 ? falloff_start * falloff_start * (1.0 - 1e-9) : 0.0;
    for (size_t i = 0; i < lit_len; i++) {
        CharId id = lit[i].id;
        Coord input_coord = coord_new(lit[i].column, lit[i].row);
        double distance = INFINITY;
        size_t nearest = SIZE_MAX;
        bool bright = false;
        for (size_t j = 0; j < st->spotlights_len && !bright; j++) {
            CharId spotlight = st->spotlights[j];
            Coord current_coord = ctx->terminal.arena.items[spotlight].motion.current_coord;
            double dx = (double)(input_coord.column - current_coord.column);
            double dy = 2.0 * (double)(input_coord.row - current_coord.row);
            if (dx * dx + dy * dy < inside) {
                bright = true;
                break;
            }
            size_t cell;
            double d = beam_length(st, current_coord, input_coord, &cell);
            if (d < distance) {
                distance = d;
                nearest = cell;
            }
        }
        if (!bright && distance > falloff_start) {
            double brightness_factor =
                1.0 - (distance - falloff_start) / ((double)range_ * st->config.beam_falloff);
            if (brightness_factor < 0.2) {
                brightness_factor = 0.2;
            }
            ColorPair adjusted;
            if (nearest != SIZE_MAX && !get_expand_color_override(st, ctx, id, &adjusted)) {
                show_dimmed(st, ctx, id, range_, nearest, brightness_factor);
            } else {
                adjusted = adjust_pair(&st->color_map[id].bright, brightness_factor);
                show_colors(st, ctx, id, &adjusted, SHOWN_OTHER);
            }
        } else {
            show_colors(st, ctx, id, &st->color_map[id].bright, SHOWN_BRIGHT);
        }
    }
    st->next_lit = st->lit;
    st->lit = lit;
    st->lit_len = lit_len;
}

static void paint_free(SpotPaint *p) {
    if (!p) return;
    for (size_t i = 0; i < p->tints_len; i++) free(p->tints[i].looks);
    free(p->tints);
    free(p->tint_slots);
    free(p->glyphs);
    free(p->glyph);
    free(p->tint);
    free(p->bright);
    free(p->dark);
    free(p->base);
    free(p->base_of);
    free(p->reach);
    free(p->bright_reach);
    free(p->dimmed);
    free(p->spans);
    free(p->row);
    free(p->screen);
    free(p->lit);
    free(p);
}

static void *must(void *memory) {
    if (!memory) {
        fputs("glyphfx: out of memory (spotlights)\n", stderr);
        abort();
    }
    return memory;
}

static size_t tint_slot(const SpotPaint *p, const Color *color) {
    uint64_t hex;
    memcpy(&hex, color->hex, sizeof(hex));
    size_t at = (size_t)((hex * UINT64_C(0x9e3779b97f4a7c15)) >> 32) & (p->tint_slots_cap - 1);
    while (p->tint_slots[at] && !color_eq(&p->tints[p->tint_slots[at] - 1].color, color)) {
        at = (at + 1) & (p->tint_slots_cap - 1);
    }
    return at;
}

static uint32_t tint_of(SpotPaint *p, Color color) {
    if ((p->tints_len + 1) * 2 > p->tint_slots_cap) {
        p->tint_slots_cap = p->tint_slots_cap ? p->tint_slots_cap * 2 : 1024;
        free(p->tint_slots);
        p->tint_slots = must(calloc(p->tint_slots_cap, sizeof(uint32_t)));
        for (size_t i = 0; i < p->tints_len; i++) {
            p->tint_slots[tint_slot(p, &p->tints[i].color)] = (uint32_t)i + 1;
        }
    }
    size_t at = tint_slot(p, &color);
    if (!p->tint_slots[at]) {
        if (p->tints_len == p->tints_cap) {
            p->tints_cap = p->tints_cap ? p->tints_cap * 2 : 256;
            p->tints = must(realloc(p->tints, p->tints_cap * sizeof(Tint)));
        }
        p->tints[p->tints_len] =
            (Tint){.color = color, .looks = must(calloc(p->glyphs_len + 1, sizeof(VisualHandle)))};
        p->tint_slots[at] = (uint32_t)++p->tints_len;
    }
    return p->tint_slots[at] - 1;
}

static VisualHandle tint_make_look(SpotPaint *p, const EngineCtx *ctx, uint32_t number, uint32_t glyph) {
    Tint *tint = &p->tints[number];
    const TerminalConfig *config = &ctx->terminal.config;
    VisualHandle look;
    if (tint->any && !config->no_color && !config->xterm_colors) {
        look = visual_with_symbol(tint->any, p->glyphs[glyph - 1]);
    } else {
        ColorPair pair;
        memset(&pair, 0, sizeof(pair));
        pair.has_fg = true;
        pair.fg = tint->color;
        look = visual_make_appearance_symbol(p->glyphs[glyph - 1], &pair, false, config->no_color,
                                             config->xterm_colors);
        tint->any = look;
    }
    tint->looks[glyph - 1] = look;
    return look;
}

static inline VisualHandle tint_look(SpotPaint *p, const EngineCtx *ctx, uint32_t tint, uint32_t glyph) {
    VisualHandle look = p->tints[tint].looks[glyph - 1];
    return look ? look : tint_make_look(p, ctx, tint, glyph);
}

static uint32_t glyph_number(SpotPaint *p, uint32_t **numbers, size_t *cap, SymbolId symbol) {
    if (symbol >= *cap) {
        size_t grown = (size_t)symbol * 2 + 64;
        *numbers = must(realloc(*numbers, grown * sizeof(uint32_t)));
        memset(*numbers + *cap, 0, (grown - *cap) * sizeof(uint32_t));
        *cap = grown;
    }
    if (!(*numbers)[symbol]) {
        p->glyphs[p->glyphs_len++] = symbol;
        (*numbers)[symbol] = (uint32_t)p->glyphs_len;
    }
    return (*numbers)[symbol];
}

static int paint_build(Spotlights *st, EngineCtx *ctx, const CoordColorMap *mapping, const CharId *characters,
                       size_t n) {
    Terminal *t = &ctx->terminal;
    SpotPaint *p = st->paint = must(calloc(1, sizeof(*p)));
    p->width = (size_t)t->canvas.right;
    p->height = (size_t)t->canvas.top;
    size_t cells = p->width * p->height;
    size_t widest = (p->width > p->height ? p->width : p->height) + 2;
    p->glyphs = must(malloc((n + 1) * sizeof(SymbolId)));
    p->glyph = must(calloc(cells + 1, sizeof(uint32_t)));
    p->tint = must(calloc(cells + 1, sizeof(uint32_t)));
    p->bright = must(calloc(cells + 1, sizeof(VisualHandle)));
    p->dark = must(calloc(cells + 1, sizeof(VisualHandle)));
    p->reach = must(malloc((widest + 1) * sizeof(int64_t)));
    p->bright_reach = must(malloc((widest + 1) * sizeof(int64_t)));
    p->spans = must(malloc((st->spotlights_len + 1) * sizeof(BeamSpan)));
    p->lit = must(calloc(p->height + 1, sizeof(bool)));
    p->range = -1;
    terminal_take_grid(t);
    p->row = must(calloc(p->width + 1, sizeof(VisualHandle)));
    p->screen = must(calloc(t->cache_width + 1, sizeof(VisualHandle)));

    uint32_t *numbers = NULL;
    size_t numbers_cap = 0;
    for (size_t i = 0; i < n; i++) {
        const EffectCharacter *ch = &t->arena.items[characters[i]];
        size_t cell = (size_t)(ch->input_coord.row - 1) * p->width + (size_t)(ch->input_coord.column - 1);
        p->glyph[cell] = glyph_number(p, &numbers, &numbers_cap, ch->animation.input_symbol);
    }
    free(numbers);
    // The looks need every glyph numbered first: a tint has room for them all.
    uint32_t dark = 0;
    uint32_t last = UINT32_MAX;
    for (size_t i = 0; i < n; i++) {
        Coord at = t->arena.items[characters[i]].input_coord;
        size_t cell = (size_t)(at.row - 1) * p->width + (size_t)(at.column - 1);
        Color bright;
        memset(&bright, 0, sizeof(bright));
        const Color *mapped = coordcolormap_get(mapping, at);
        if (mapped) bright = *mapped;
        uint32_t tint = last != UINT32_MAX && color_eq(&p->tints[last].color, &bright) ? last : tint_of(p, bright);
        if (tint != last) dark = tint_of(p, color_adjust_brightness(&bright, 0.2));
        last = tint;
        p->tint[cell] = tint;
        p->bright[cell] = tint_look(p, ctx, tint, p->glyph[cell]);
        p->dark[cell] = tint_look(p, ctx, dark, p->glyph[cell]);
    }
    // Number the bright colours from 0, to index the dimmed ones with.
    p->base_of = must(calloc(p->tints_len + 1, sizeof(uint32_t)));
    p->base = must(malloc((p->tints_len + 1) * sizeof(uint32_t)));
    for (size_t cell = 0; cell < cells; cell++) {
        if (!p->glyph[cell]) continue;
        uint32_t tint = p->tint[cell];
        if (!p->base_of[tint]) {
            p->base[p->base_len++] = tint;
            p->base_of[tint] = (uint32_t)p->base_len;
        }
        p->tint[cell] = p->base_of[tint] - 1;
    }
    return 0;
}

// Distances are those of find_length_of_line with doubled rows, which only
// depend on how many columns and rows the two cells are apart.
static double paint_length(size_t columns, size_t rows) {
    return find_length_of_line(coord_new(0, 0), coord_new((int64_t)columns, (int64_t)rows), true);
}

static void paint_range(Spotlights *st, int64_t range) {
    SpotPaint *p = st->paint;
    p->kept = p->range == range;
    if (p->kept) return;
    p->range = range;
    const double falloff_start = (double)range * (1.0 - st->config.beam_falloff);
    for (size_t y = 0; y < p->height; y++) p->reach[y] = p->bright_reach[y] = -1;
    // find_coords_in_circle works column by column; turned into rows, a row is
    // reached as far out as the last column that covers it.
    for (int64_t x = 0; x <= range; x++) {
        int64_t rows = circle_row_offset(coord_new(0, 0), range, x);
        for (int64_t y = 0; y <= rows && y < (int64_t)p->height; y++) p->reach[y] = x;
    }
    int64_t x = (int64_t)(p->width > p->height ? p->width : p->height) + 1;
    for (size_t y = 0; y < p->height; y++) {
        while (x >= 0 && !(paint_length((size_t)x, y) <= falloff_start)) x--;
        p->bright_reach[y] = x;
    }
    p->dimmed_columns = (size_t)(range < (int64_t)p->width ? range : (int64_t)p->width) + 1;
    p->dimmed_rows = (size_t)range / 2 + 1;
}

static uint32_t paint_dimmed(Spotlights *st, uint32_t base, size_t columns, size_t rows) {
    SpotPaint *p = st->paint;
    uint32_t *known = NULL;
    if (p->kept && columns < p->dimmed_columns && rows < p->dimmed_rows) {
        size_t room = p->base_len * p->dimmed_rows * p->dimmed_columns;
        if (p->dimmed_cap != room) {
            free(p->dimmed);
            p->dimmed = must(calloc(room, sizeof(uint32_t)));
            p->dimmed_cap = room;
        }
        known = &p->dimmed[(base * p->dimmed_rows + rows) * p->dimmed_columns + columns];
        if (*known) return *known - 1;
    }
    double range = (double)p->range;
    double falloff_start = range * (1.0 - st->config.beam_falloff);
    double factor = 1.0 - (paint_length(columns, rows) - falloff_start) / (range * st->config.beam_falloff);
    if (factor < 0.2) factor = 0.2;
    uint32_t tint = tint_of(p, color_adjust_brightness(&p->tints[p->base[base]].color, factor));
    if (known) *known = tint + 1;
    return tint;
}

static inline int64_t clamp_column(int64_t x, size_t width) {
    return x < 0 ? 0 : x > (int64_t)width ? (int64_t)width : x;
}

// The cells of a beam outside every bright part, dimmed by the nearest beam.
static void paint_flank(Spotlights *st, const EngineCtx *ctx, size_t y, size_t n, int64_t first, int64_t end) {
    SpotPaint *p = st->paint;
    const BeamSpan *spans = p->spans;
    uint32_t base = UINT32_MAX;
    size_t columns = SIZE_MAX;
    size_t rows = 0;
    uint32_t tint = 0;
    for (int64_t x = first; x < end; x++) {
        size_t cell = y * p->width + (size_t)x;
        if (!p->glyph[cell]) continue;
        size_t nearest = (size_t)llabs((long long)(x - spans[0].column));
        size_t away = spans[0].rows_away;
        for (size_t j = 1; j < n; j++) {
            // Squares order whole-number offsets as their distances do.
            size_t dx = (size_t)llabs((long long)(x - spans[j].column));
            size_t dy = spans[j].rows_away;
            if (dx * dx + 4 * dy * dy < nearest * nearest + 4 * away * away) {
                nearest = dx;
                away = dy;
            }
        }
        if (nearest != columns || away != rows || p->tint[cell] != base) {
            columns = nearest;
            rows = away;
            base = p->tint[cell];
            tint = paint_dimmed(st, base, columns, rows);
        }
        p->row[x] = tint_look(p, ctx, tint, p->glyph[cell]);
    }
}

static void paint_light(Spotlights *st, EngineCtx *ctx, int64_t range) {
    SpotPaint *p = st->paint;
    Terminal *t = &ctx->terminal;
    bool first_time = p->range < 0;
    if (same_light(st, ctx, range) && !first_time) return;
    paint_range(st, range);
    size_t n = st->spotlights_len;
    BeamSpan *spans = p->spans;
    for (size_t y = 0; y < p->height; y++) {
        bool lit = false;
        for (size_t j = 0; j < n; j++) {
            Coord beam = t->arena.items[st->spotlights[j]].motion.current_coord;
            int64_t away = llabs((long long)((int64_t)y + 1 - beam.row));
            int64_t reach = away < (int64_t)p->height ? p->reach[away] : -1;
            int64_t bright = away < (int64_t)p->height ? p->bright_reach[away] : -1;
            int64_t x = beam.column - 1;
            spans[j] = (BeamSpan){.column = x, .rows_away = (size_t)away};
            if (reach >= 0) {
                spans[j].first = clamp_column(x - reach, p->width);
                spans[j].end = clamp_column(x + reach + 1, p->width);
                lit = lit || spans[j].first < spans[j].end;
            }
            if (bright >= 0) {
                spans[j].bright_first = clamp_column(x - bright, p->width);
                spans[j].bright_end = clamp_column(x + bright + 1, p->width);
            }
        }
        if (!lit && !p->lit[y] && !first_time) continue;
        p->lit[y] = lit;
        int64_t screen_row = (int64_t)y + t->canvas_row_offset;
        if (screen_row + 1 < t->visible_bottom || screen_row + 1 > t->visible_top) continue;
        if (t->visible_left > t->visible_right) continue;
        memcpy(p->row, p->dark + y * p->width, p->width * sizeof(VisualHandle));
        for (size_t j = 0; j < n && lit; j++) {
            // Left and right of its own bright part; what another beam makes
            // bright is painted over below.
            int64_t left = spans[j].bright_first < spans[j].bright_end ? spans[j].bright_first : spans[j].end;
            int64_t right = spans[j].bright_first < spans[j].bright_end ? spans[j].bright_end : spans[j].end;
            paint_flank(st, ctx, y, n, spans[j].first, left < spans[j].end ? left : spans[j].end);
            paint_flank(st, ctx, y, n, right > spans[j].first ? right : spans[j].first, spans[j].end);
        }
        for (size_t j = 0; j < n; j++) {
            for (size_t k = 0; k < n; k++) {
                int64_t from = spans[j].bright_first > spans[k].first ? spans[j].bright_first : spans[k].first;
                int64_t to = spans[j].bright_end < spans[k].end ? spans[j].bright_end : spans[k].end;
                if (from < to) {
                    memcpy(p->row + from, p->bright + y * p->width + from, (size_t)(to - from) * sizeof(VisualHandle));
                }
            }
        }
        // The part of the canvas row on the screen; the rest of it stays empty.
        size_t from = (size_t)(t->visible_left - t->canvas_column_offset - 1);
        memcpy(p->screen + t->visible_left - 1, p->row + from,
               (size_t)(t->visible_right - t->visible_left + 1) * sizeof(VisualHandle));
        terminal_paint_row(t, (size_t)screen_row, p->screen);
    }
}

// The characters by canvas cell, and room for every one of them to be lit.
static int make_grid(Spotlights *st, const EngineCtx *ctx) {
    const Terminal *t = &ctx->terminal;
    int64_t width = t->canvas.right;
    int64_t height = t->canvas.top;
    size_t n = st->map_len ? st->map_len : 1;
    // The range never exceeds the larger side: see the expanding phase.
    size_t widest = (size_t)(width > height ? width : height) + 2;
    st->grid = malloc((size_t)width * (size_t)height * sizeof(CharId));
    st->lit = malloc(n * sizeof(Lit));
    st->next_lit = malloc(n * sizeof(Lit));
    st->lit_stamp = calloc(n, sizeof(uint32_t));
    st->reach = malloc((widest + 1) * sizeof(int64_t));
    st->reach_range = -1;
    if (!st->grid || !st->lit || !st->next_lit || !st->lit_stamp || !st->reach) {
        return -1;
    }
    for (int64_t x = 1; x <= width; x++) {
        for (int64_t y = 1; y <= height; y++) {
            CharId id = terminal_get_character_by_input_coord(t, coord_new(x, y));
            bool lights = id != CHAR_ID_NONE && (size_t)id < st->map_len && st->color_present[id];
            st->grid[(x - 1) * height + y - 1] = lights ? id : CHAR_ID_NONE;
        }
    }
    return 0;
}

static int spotlights_build(Effect *self, EngineCtx *ctx) {
    Spotlights *st = self->state;
    SpotlightsConfig *cfg = &st->config;

    Color dynamic_neutral_gray;
    color_from_hex("#808080", &dynamic_neutral_gray);

    if (make_spotlights(st, ctx, cfg->spotlight_count) != 0) {
        return -1;
    }

    Gradient final_gradient;
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len,
                     cfg->final_gradient_steps.items, cfg->final_gradient_steps.len, false, false,
                     &final_gradient) != 0) {
        return -1;
    }
    CoordColorMap mapping;
    if (gradient_build_coordinate_color_mapping(&final_gradient, ctx->terminal.canvas.text_bottom,
                                                ctx->terminal.canvas.text_top, ctx->terminal.canvas.text_left,
                                                ctx->terminal.canvas.text_right,
                                                cfg->final_gradient_direction, &mapping) != 0) {
        gradient_free(&final_gradient);
        return -1;
    }

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    size_t n = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);

    size_t arena_len = ctx->terminal.arena.len;
    st->map_len = arena_len;
    st->color_map = calloc(arena_len ? arena_len : 1, sizeof(ColorPair2));
    st->color_present = calloc(arena_len ? arena_len : 1, sizeof(bool));
    st->shown = calloc(arena_len ? arena_len : 1, sizeof(uint8_t));

    int rc = 0;
    bool painted = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_IGNORE;
    if (painted) {
        rc = paint_build(st, ctx, &mapping, characters, n);
    }
    for (size_t i = 0; i < n && rc == 0 && !painted; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        Coord input_coord = ch->input_coord;
        bool has_input_fg = ch->animation.has_input_fg;
        Color input_fg = ch->animation.input_fg_color;
        bool has_input_bg = ch->animation.has_input_bg;
        Color input_bg = ch->animation.input_bg_color;
        bool uses_pre = ch->uses_input_preexisting_colors;
        const char *input_symbol = ch->input_symbol;

        ColorPair bright_pair;
        ColorPair dark_pair;
        memset(&bright_pair, 0, sizeof(bright_pair));
        memset(&dark_pair, 0, sizeof(dark_pair));
        if (dynamic) {
            if (has_input_fg || has_input_bg) {
                bool bright_has_fg = has_input_fg;
                Color bright_fg = input_fg;
                if (!has_input_fg && has_input_bg) {
                    bright_fg = dynamic_neutral_gray;
                    bright_has_fg = true;
                }
                bright_pair.has_fg = bright_has_fg;
                bright_pair.fg = bright_fg;
                bright_pair.has_bg = has_input_bg;
                bright_pair.bg = input_bg;
                dark_pair.has_fg = bright_has_fg;
                if (bright_has_fg) {
                    dark_pair.fg = color_adjust_brightness(&bright_fg, 0.2);
                }
                dark_pair.has_bg = has_input_bg;
                if (has_input_bg) {
                    dark_pair.bg = color_adjust_brightness(&input_bg, 0.2);
                }
            } else {
                bright_pair.has_fg = true;
                bright_pair.fg = dynamic_neutral_gray;
                dark_pair.has_fg = true;
                dark_pair.fg = color_adjust_brightness(&dynamic_neutral_gray, 0.2);
            }
        } else {
            const Color *mapped = coordcolormap_get(&mapping, input_coord);
            Color color_bright;
            if (mapped) {
                color_bright = *mapped;
            } else {
                memset(&color_bright, 0, sizeof(color_bright));
            }
            bright_pair.has_fg = true;
            bright_pair.fg = color_bright;
            dark_pair.has_fg = true;
            dark_pair.fg = color_adjust_brightness(&color_bright, 0.2);
        }

        terminal_set_character_visibility(&ctx->terminal, id, true);
        if ((size_t)id < st->map_len) {
            st->color_map[id] = (ColorPair2){.bright = bright_pair, .dark = dark_pair};
            st->color_present[id] = true;
        }
        ch = &ctx->terminal.arena.items[id];
        animation_set_appearance(&ch->animation, uses_pre, input_symbol, &dark_pair);
    }
    free(characters);
    if (!painted && (make_styles(st, ctx) != 0 || make_grid(st, ctx) != 0)) {
        rc = -1;
    }

    int64_t smallest_dimension =
        ctx->terminal.canvas.right < ctx->terminal.canvas.top ? ctx->terminal.canvas.right
                                                             : ctx->terminal.canvas.top;
    double range_val = floor((double)smallest_dimension / cfg->beam_width_ratio);
    if (range_val > (double)smallest_dimension) {
        range_val = (double)smallest_dimension;
    }
    st->illuminate_range = (int64_t)range_val;
    if (st->illuminate_range < 1) {
        st->illuminate_range = 1;
    }

    st->search_duration = cfg->search_duration;
    st->searching = true;
    st->expanding = false;
    st->complete = false;

    for (size_t i = 0; i < st->spotlights_len; i++) {
        CharId spotlight = st->spotlights[i];
        engine_activate_path(ctx, self, spotlight, "0");
        ac_insert(&ctx->active_characters, spotlight);
    }

    coordcolormap_free(&mapping);
    gradient_free(&final_gradient);
    return rc;
}

static const char *spotlights_next_frame(Effect *self, EngineCtx *ctx) {
    Spotlights *st = self->state;
    if (!st->complete) {
        if (st->paint) {
            paint_light(st, ctx, st->illuminate_range);
        } else {
            illuminate_chars(st, ctx, st->illuminate_range);
        }
        if (st->searching) {
            st->search_duration -= 1;
            if (st->search_duration == 0) {
                for (size_t i = 0; i < st->spotlights_len; i++) {
                    engine_activate_path(ctx, self, st->spotlights[i], "center");
                }
                st->searching = false;
            }
        }
        bool any_active = false;
        for (size_t i = 0; i < st->spotlights_len; i++) {
            if (ctx->terminal.arena.items[st->spotlights[i]].motion.active_path != NULL) {
                any_active = true;
                break;
            }
        }
        if (!any_active) {
            while (st->spotlights_len > 1) {
                st->spotlights_len--;
            }
            st->expanding = true;
            st->illuminate_range += 1;
            double limit =
                floor((double)(ctx->terminal.canvas.right > ctx->terminal.canvas.top ? ctx->terminal.canvas.right
                                                                                     : ctx->terminal.canvas.top) /
                      1.5);
            if ((double)st->illuminate_range > limit) {
                st->complete = true;
            }
        }
        engine_update(ctx, self);
        return engine_frame(ctx);
    }
    return NULL;
}

static void spotlights_destroy(Effect *self) {
    Spotlights *st = self->state;
    if (!st) {
        return;
    }
    paint_free(st->paint);
    free(st->lit);
    free(st->next_lit);
    free(st->lit_stamp);
    free(st->grid);
    free(st->reach);
    free(st->color_map);
    free(st->color_present);
    free(st->shown);
    free(st->style);
    free(st->color_of);
    free(st->dim_colors);
    free(st->dim_looks);
    free(st->lengths);
    free(st->spotlights);
    free(st);
    free(self);
}

static const EffectOps SPOTLIGHTS_OPS = {spotlights_build, spotlights_next_frame, spotlights_destroy, NULL};

Effect *spotlights_make(const void *cfg) {
    Spotlights *st = calloc(1, sizeof(Spotlights));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const SpotlightsConfig *)cfg;
    effect->ops = &SPOTLIGHTS_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec spotlights_specs[] = {
    EF_SPEC("beam-width-ratio", 0, EF_FLOAT_POS, offsetof(SpotlightsConfig, beam_width_ratio)),
    EF_SPEC("beam-falloff", 0, EF_FLOAT_NONNEG, offsetof(SpotlightsConfig, beam_falloff)),
    EF_SPEC("search-duration", 0, EF_POS_INT, offsetof(SpotlightsConfig, search_duration)),
    EF_SPEC("search-speed-range", 0, EF_FLOAT_RANGE, offsetof(SpotlightsConfig, search_speed_range)),
    EF_SPEC("spotlight-count", 0, EF_POS_INT, offsetof(SpotlightsConfig, spotlight_count)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(SpotlightsConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(SpotlightsConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(SpotlightsConfig, final_gradient_direction)),
};

const EffectEntry spotlights_entry = {
    "spotlights",
    spotlights_specs,
    sizeof(spotlights_specs) / sizeof(spotlights_specs[0]),
    sizeof(SpotlightsConfig),
    spotlights_config_defaults,
    spotlights_free_config,
    spotlights_make,
};
