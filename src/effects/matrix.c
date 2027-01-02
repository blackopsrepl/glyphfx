// matrix, ported from the reference effects/matrix.rs.
//
// THE CLOCK EFFECT: rain_start is taken via clock.now_wall() after build and the
// rain phase ends at effect_matrix.py:549 when now_wall() - rain_start exceeds
// rain_time. The parity harness virtualizes the clock (1/frame_rate per emitted
// frame), so the deadline is deterministic. The inner RainColumn is the
// RainColumn struct; columns are compared by identity upstream, so the
// pending/active/full lists hold indices into a Vec arena.
//
// Nothing runs through the engine: a column's characters only ever move down
// together, and each keeps its look here and is painted when it changes.
#include "effects/matrix.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/draws.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/graphics.h"
#include "utils/ordmap.h"
#include "utils/pycompat.h"
#include "utils/strtab.h"

typedef enum {
    COLUMN_RAIN,
    COLUMN_FILL,
} ColumnPhase;

typedef enum {
    PHASE_RAIN,
    PHASE_FILL,
    PHASE_RESOLVE,
} Phase;

typedef struct {
    // By place in the column, from the top.
    const CharId *characters;
    const int64_t *rows;  // on the screen, where the character belongs
    const bool *own_colors;  // the input's, which override any other
    VisualHandle *looks;
    uint32_t *symbols;       // which of the rain symbols each shows
    size_t len;
    size_t shown;       // characters that have appeared; the rest are to come
    uint32_t *visible;  // places in the order they appeared
    size_t visible_len;
    int64_t dropped;    // rows the visible characters have come down
    size_t x;           // on the screen
    bool on_screen;
    bool full;          // in full_columns
    ColumnPhase phase;
    double column_drop_chance;
    int64_t base_rain_fall_delay;
    int64_t active_rain_fall_delay;
    size_t length;
    int64_t hold_time;
} RainColumn;

// A character playing its resolve scene.
typedef struct {
    const Frame *frames;
    size_t len;
    int64_t start;
    size_t row;
    size_t column;
    bool on_screen;
} Resolving;

typedef struct {
    MatrixConfig config;
    SymbolId *symbols;
    Draws *draws;
    uint64_t symbol_limit;
    uint64_t color_limit;
    RainColumn *columns;
    size_t columns_len;
    // What the columns point into.
    CharId *characters;
    int64_t *rows;
    bool *own_colors;
    VisualHandle *looks;
    uint32_t *shown_symbols;
    uint32_t *visible;
    // The colours of the rain gradient, its last ones darkened, the highlight.
    Color *palette;
    size_t palette_len;
    VisualHandle *palette_looks;  // by symbol and colour; 0 until made
    size_t *pending_columns;
    size_t pending_columns_len;
    size_t *active_columns;
    size_t active_columns_len;
    size_t *full_columns;
    size_t full_columns_len;
    FrameRun *resolve;  // by CharId: the frames of those that resolve
    Resolving *resolving;  // in the order they started
    size_t resolving_len;
    size_t *frame_heads;   // by frame number: the first to show it next
    size_t frames_most;
    int64_t resolve_end;   // the tick the last one ends
    int64_t now;
    Gradient rain_gradient;
    int64_t column_delay;
    int64_t resolve_delay;
    bool final_frame_shown;
    bool rain_complete;
    Phase phase;
    double rain_start;
    FrameMemo *resolve_runs;  // (input symbol, final foreground) -> template scene
} Matrix;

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

static void push_symbol_default(StringList *list, const char *symbol) {
    if (list->len == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 4;
        char **grown = realloc(list->items, cap * sizeof(char *));
        if (!grown) {
            return;
        }
        list->items = grown;
        list->cap = cap;
    }
    list->items[list->len++] = (char *)strtab_intern(symbol);
}

static size_t size_take_first(size_t *a, size_t *len) {
    size_t first = a[0];
    (*len)--;
    memmove(a, a + 1, *len * sizeof(size_t));
    return first;
}

static Easing no_ease(void) {
    Easing e;
    memset(&e, 0, sizeof(e));
    return e;
}

void matrix_config_defaults(void *cfg_ptr) {
    MatrixConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    color_from_hex("dbffdb", &cfg->highlight_color);
    push_color_default(&cfg->rain_color_gradient, "92be92");
    push_color_default(&cfg->rain_color_gradient, "185318");
    static const char *rain_symbols[] = {
        "2", "5", "9", "8", "Z", "*", ")", ":", ".", "\"", "=", "+", "-", "¦", "|", "_",
        "ｦ", "ｱ", "ｳ", "ｴ", "ｵ", "ｶ", "ｷ", "ｹ", "ｺ", "ｻ", "ｼ", "ｽ", "ｾ", "ｿ", "ﾀ", "ﾂ",
        "ﾃ", "ﾅ", "ﾆ", "ﾇ", "ﾈ", "ﾊ", "ﾋ", "ﾎ", "ﾏ", "ﾐ", "ﾑ", "ﾒ", "ﾓ", "ﾔ", "ﾕ", "ﾗ",
        "ﾘ", "ﾜ",
    };
    for (size_t i = 0; i < sizeof(rain_symbols) / sizeof(rain_symbols[0]); i++) {
        push_symbol_default(&cfg->rain_symbols, rain_symbols[i]);
    }
    cfg->rain_fall_delay_range.start = 2;
    cfg->rain_fall_delay_range.end = 15;
    cfg->rain_column_delay_range.start = 3;
    cfg->rain_column_delay_range.end = 9;
    cfg->rain_time = 15;
    cfg->symbol_swap_chance = 0.005;
    cfg->color_swap_chance = 0.001;
    cfg->resolve_delay = 3;
    push_color_default(&cfg->final_gradient_stops, "92be92");
    push_color_default(&cfg->final_gradient_stops, "336b33");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_frames = 3;
    cfg->final_gradient_direction = GRADIENT_RADIAL;
}

void matrix_free_config(void *cfg_ptr) {
    MatrixConfig *cfg = cfg_ptr;
    free(cfg->rain_color_gradient.items);
    free(cfg->rain_symbols.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

// MatrixIterator._has_input_colors.
static bool matrix_has_input_colors(EngineCtx *ctx, CharId character) {
    Animation *anim = &ctx->terminal.arena.items[character].animation;
    return anim->has_input_fg || anim->has_input_bg;
}

// Draws the character at a place, or an empty cell for look 0.
static void rain_paint(const RainColumn *rc, Terminal *t, size_t place, VisualHandle look) {
    int64_t y = rc->rows[place] - rc->dropped;
    if (rc->on_screen && y >= t->visible_bottom && y <= t->visible_top) {
        terminal_paint(t, (size_t)(y - 1), rc->x, look);
    }
}

static void rain_show(RainColumn *rc, EngineCtx *ctx, size_t place, VisualHandle look) {
    if (!look) return;
    rc->looks[place] = look;
    rain_paint(rc, &ctx->terminal, place, look);
}

// Animation.set_appearance for a character, which only keeps its look here.
static void rain_restyle(RainColumn *rc, EngineCtx *ctx, size_t place, SymbolId symbol, const Color *fg) {
    ColorPair colors;
    memset(&colors, 0, sizeof(colors));
    if (fg) {
        colors.has_fg = true;
        colors.fg = *fg;
    }
    if (rc->own_colors[place]) {
        Animation *anim = &ctx->terminal.arena.items[rc->characters[place]].animation;
        animation_set_appearance_symbol(anim, true, symbol, &colors);
        rain_show(rc, ctx, place, anim->current_visual);
    } else {
        rain_show(rc, ctx, place,
                  visual_make_appearance_symbol(symbol, &colors, false, ctx->terminal.config.no_color,
                                                ctx->terminal.config.xterm_colors));
    }
}

// The same with the symbol the character has and a colour of the palette. Each
// pair's look is made when first shown.
static void rain_recolor(RainColumn *rc, EngineCtx *ctx, Matrix *st, size_t place, size_t color) {
    size_t symbol = rc->symbols[place];
    VisualHandle *look = &st->palette_looks[symbol * st->palette_len + color];
    if (*look && !rc->own_colors[place]) {
        rain_show(rc, ctx, place, *look);
        return;
    }
    rain_restyle(rc, ctx, place, st->symbols[symbol], &st->palette[color]);
    if (!rc->own_colors[place]) *look = rc->looks[place];
}

// RainColumn.setup_column.
static void rain_setup_column(RainColumn *rc, EngineCtx *ctx, const MatrixConfig *cfg, Draws *draws,
                              ColumnPhase phase) {
    for (size_t i = 0; i < rc->visible_len; i++) rain_paint(rc, &ctx->terminal, rc->visible[i], 0);
    rc->shown = 0;
    rc->visible_len = 0;
    rc->dropped = 0;
    rc->phase = phase;
    if (rc->phase == COLUMN_FILL) {
        int64_t lo = py_floor_div(cfg->rain_fall_delay_range.start, 3);
        int64_t hi = py_floor_div(cfg->rain_fall_delay_range.end, 3);
        if (lo < 1) {
            lo = 1;
        }
        if (hi < 1) {
            hi = 1;
        }
        rc->base_rain_fall_delay = draws_randint(draws, lo, hi);
    } else {
        rc->base_rain_fall_delay =
            draws_randint(draws, cfg->rain_fall_delay_range.start, cfg->rain_fall_delay_range.end);
    }
    rc->active_rain_fall_delay = 0;
    if (rc->phase == COLUMN_RAIN) {
        int64_t lo = (int64_t)((double)rc->len * 0.1);
        if (lo < 1) {
            lo = 1;
        }
        rc->length = (size_t)draws_randint(draws, lo, (int64_t)rc->len);
    } else {
        rc->length = rc->len;
    }
    rc->hold_time = 0;
    if (rc->length == rc->len) {
        rc->hold_time = draws_randint(draws, 20, 45);
    }
}

static uint32_t rain_take_visible(RainColumn *rc, size_t index) {
    uint32_t place = rc->visible[index];
    rc->visible_len--;
    memmove(&rc->visible[index], &rc->visible[index + 1], (rc->visible_len - index) * sizeof(uint32_t));
    return place;
}

// The gradient's last colours, one of which a fading character darkens.
static size_t rain_tail(const Gradient *rain) {
    return rain->len < 3 ? rain->len : 3;
}

// RainColumn.trim_column, with fade_last_character.
static void rain_trim_column(RainColumn *rc, EngineCtx *ctx, Matrix *st) {
    if (rc->visible_len == 0) {
        return;
    }
    rain_paint(rc, &ctx->terminal, rain_take_visible(rc, 0), 0);
    if (rc->visible_len > 1) {
        size_t darker = st->rain_gradient.len + draws_below(st->draws, rain_tail(&st->rain_gradient));
        rain_recolor(rc, ctx, st, rc->visible[0], darker);
    }
}

// RainColumn.drop_column.
static void rain_drop_column(RainColumn *rc, EngineCtx *ctx) {
    Terminal *t = &ctx->terminal;
    for (size_t i = 0; i < rc->visible_len; i++) rain_paint(rc, t, rc->visible[i], 0);
    rc->dropped++;
    size_t keep = 0;
    for (size_t i = 0; i < rc->visible_len; i++) {
        uint32_t place = rc->visible[i];
        if (rc->rows[place] - rc->dropped < t->canvas.bottom + t->canvas_row_offset) continue;
        rain_paint(rc, t, place, rc->looks[place]);
        rc->visible[keep++] = place;
    }
    rc->visible_len = keep;
}

// The swaps of a tick: for each visible character a draw for a new symbol and
// one for a new colour, nearly all of them misses.
static void rain_swap(RainColumn *rc, EngineCtx *ctx, Matrix *st) {
    Draws *draws = st->draws;
    const size_t end = rc->visible_len * 2;
    for (size_t at = 0; at < end;) {
        at += draws_skip(draws, end - at);
        if (at == end) return;
        size_t place = rc->visible[at / 2];
        bool has_next_symbol = false;
        if (at % 2 == 0) {
            has_next_symbol = draws_chance(draws, st->symbol_limit);
            if (has_next_symbol) {
                rc->symbols[place] = (uint32_t)draws_below(draws, st->config.rain_symbols.len);
            }
            at++;
        }
        at++;
        if (draws_chance(draws, st->color_limit)) {
            rain_recolor(rc, ctx, st, place, draws_below(draws, st->rain_gradient.len));
        } else if (has_next_symbol) {
            Color fg, bg;
            bool colored = visual_colors(rc->looks[place], &fg, &bg, NULL);
            rain_restyle(rc, ctx, place, st->symbols[rc->symbols[place]], colored ? &fg : NULL);
        }
    }
}

// RainColumn.tick.
static void rain_tick(RainColumn *rc, EngineCtx *ctx, Matrix *st) {
    const MatrixConfig *cfg = &st->config;
    Draws *draws = st->draws;
    const size_t rain_colors = st->rain_gradient.len;
    if (rc->active_rain_fall_delay == 0) {
        if (rc->shown < rc->len) {
            size_t next = rc->shown++;
            rc->symbols[next] = (uint32_t)draws_below(draws, cfg->rain_symbols.len);
            rain_recolor(rc, ctx, st, next, st->palette_len - 1);
            if (rc->visible_len > 0) {
                rain_recolor(rc, ctx, st, rc->visible[rc->visible_len - 1], draws_below(draws, rain_colors));
            }
            rc->visible[rc->visible_len++] = (uint32_t)next;
        } else if (rc->visible_len > 0) {
            size_t last = rc->visible[rc->visible_len - 1];
            Color fg, bg;
            if (visual_colors(rc->looks[last], &fg, &bg, NULL) && color_eq(&fg, &cfg->highlight_color)) {
                rain_recolor(rc, ctx, st, last, draws_below(draws, rain_colors));
            }

            if (rc->hold_time != 0) {
                rc->hold_time -= 1;
            } else if (rc->phase == COLUMN_RAIN) {
                if (draws_chance(draws, rng_chance_limit(rc->column_drop_chance))) {
                    rain_drop_column(rc, ctx);
                }
                rain_trim_column(rc, ctx, st);
            }
        }

        if (rc->visible_len > rc->length) {
            rain_trim_column(rc, ctx, st);
        }
        rc->active_rain_fall_delay = rc->base_rain_fall_delay;
    } else {
        rc->active_rain_fall_delay -= 1;
    }
    rain_swap(rc, ctx, st);
}

// Matrix::column_phase_for.
static ColumnPhase column_phase_for(Phase phase) {
    return phase == PHASE_FILL ? COLUMN_FILL : COLUMN_RAIN;
}

static bool matrix_all_active_full(const Matrix *st) {
    for (size_t i = 0; i < st->active_columns_len; i++) {
        size_t ci = st->active_columns[i];
        if (st->columns[ci].shown < st->columns[ci].len || st->columns[ci].phase != COLUMN_FILL) {
            return false;
        }
    }
    return true;
}

// The character's resolve scene, from the highlight colour to its own. Frames
// depend only on the symbol and the final colour unless the input's colours
// come into it.
static int matrix_resolve_scene(Matrix *st, EngineCtx *ctx, const CoordColorMap *mapping, CharId id, FrameRun *out) {
    const MatrixConfig *cfg = &st->config;
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    ExistingColorHandling handling = ctx->terminal.config.existing_color_handling;
    bool dynamic = handling == EXISTING_COLOR_DYNAMIC;
    bool shared = !dynamic && !(handling == EXISTING_COLOR_ALWAYS && ch->uses_input_preexisting_colors);
    ColorPair final_colors;
    memset(&final_colors, 0, sizeof(final_colors));
    if (dynamic) {
        final_colors.has_fg = ch->animation.has_input_fg;
        final_colors.fg = ch->animation.input_fg_color;
        final_colors.has_bg = ch->animation.has_input_bg;
        final_colors.bg = ch->animation.input_bg_color;
    } else {
        const Color *mapped = coordcolormap_get(mapping, ch->input_coord);
        final_colors.has_fg = true;
        if (mapped) {
            final_colors.fg = *mapped;
        }
    }
    if (shared) {
        const FrameRun *known = framemo_get_run(st->resolve_runs, ch->input_symbol, final_colors.fg);
        if (known) {
            *out = *known;
            return 0;
        }
    }
    const char *name = animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease(), "resolve",
                                           ch->uses_input_preexisting_colors);
    Scene *scene = name ? (Scene *)om_get(&ch->animation.scenes, name) : NULL;
    if (!scene) return -1;
    int rc = 0;
    if (final_colors.has_fg || final_colors.has_bg) {
        Color fg_stops[2] = {cfg->highlight_color, final_colors.fg};
        Color bg_stops[2] = {cfg->highlight_color, final_colors.bg};
        Gradient fg = {NULL, 0};
        Gradient bg = {NULL, 0};
        const char *symbols[1] = {ch->input_symbol};
        if ((final_colors.has_fg && gradient_with_steps(fg_stops, 2, 8, false, &fg) != 0) ||
            (final_colors.has_bg && gradient_with_steps(bg_stops, 2, 8, false, &bg) != 0) ||
            scene_apply_gradient_to_symbols(scene, symbols, 1, cfg->final_gradient_frames,
                                            final_colors.has_fg ? &fg : NULL, final_colors.has_bg ? &bg : NULL) != 0) {
            rc = -1;
        }
        gradient_free(&fg);
        gradient_free(&bg);
    } else {
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        rc = scene_add_frame(scene, ch->input_symbol, cfg->final_gradient_frames, &vp);
    }
    if (rc == 0 && shared) rc = framemo_put(st->resolve_runs, ch->input_symbol, final_colors.fg, scene);
    *out = scene_frame_run(scene);
    return rc;
}

static int matrix_build_columns(Matrix *st, EngineCtx *ctx) {
    Terminal *t = &ctx->terminal;
    CharacterFilter all_chars_filter;
    all_chars_filter.input_chars = true;
    all_chars_filter.inner_fill_chars = true;
    all_chars_filter.outer_fill_chars = true;
    all_chars_filter.added_chars = false;
    CharIdGrouping groups = terminal_get_characters_grouped(t, all_chars_filter, CG_COLUMN_LEFT_TO_RIGHT);
    size_t n = 0;
    for (size_t g = 0; g < groups.len; g++) n += groups.buckets[g].len;
    st->columns = calloc(groups.len + 1, sizeof(RainColumn));
    st->characters = malloc((n + 1) * sizeof(CharId));
    st->rows = malloc((n + 1) * sizeof(int64_t));
    st->own_colors = malloc((n + 1) * sizeof(bool));
    st->looks = malloc((n + 1) * sizeof(VisualHandle));
    st->shown_symbols = calloc(n + 1, sizeof(uint32_t));
    st->visible = malloc((n + 1) * sizeof(uint32_t));
    st->pending_columns = malloc((groups.len + 1) * sizeof(size_t));
    st->active_columns = malloc((groups.len + 1) * sizeof(size_t));
    st->full_columns = malloc((groups.len + 1) * sizeof(size_t));
    st->draws = draws_new(&ctx->rng, st->symbol_limit > st->color_limit ? st->symbol_limit : st->color_limit);
    if (!st->columns || !st->characters || !st->rows || !st->own_colors || !st->looks ||
        !st->shown_symbols || !st->visible || !st->pending_columns ||
        !st->active_columns || !st->full_columns || !st->draws) {
        charidgrouping_free(&groups);
        return -1;
    }
    size_t used = 0;
    for (size_t g = 0; g < groups.len; g++) {
        const CharIdBucket *bucket = &groups.buckets[g];
        RainColumn *column = &st->columns[g];
        column->characters = st->characters + used;
        column->rows = st->rows + used;
        column->own_colors = st->own_colors + used;
        column->looks = st->looks + used;
        column->symbols = st->shown_symbols + used;
        column->visible = st->visible + used;
        column->len = bucket->len;
        column->column_drop_chance = 0.08;
        int64_t x = t->arena.items[bucket->items[0]].input_coord.column + t->canvas_column_offset;
        column->on_screen = x >= t->visible_left && x <= t->visible_right;
        column->x = column->on_screen ? (size_t)(x - 1) : 0;
        for (size_t i = bucket->len; i-- > 0; used++) {
            const EffectCharacter *ch = &t->arena.items[bucket->items[i]];
            st->characters[used] = bucket->items[i];
            st->rows[used] = ch->input_coord.row + t->canvas_row_offset;
            st->own_colors[used] = t->config.existing_color_handling == EXISTING_COLOR_ALWAYS &&
                                   ch->uses_input_preexisting_colors;
            st->looks[used] = ch->animation.current_visual;
        }
        rain_setup_column(column, ctx, &st->config, st->draws, COLUMN_RAIN);
        st->pending_columns[g] = g;
    }
    st->columns_len = groups.len;
    st->pending_columns_len = groups.len;
    charidgrouping_free(&groups);
    // rng_shuffle
    for (size_t i = st->columns_len; i-- > 1;) {
        size_t with = (size_t)draws_below(st->draws, i + 1);
        size_t held = st->pending_columns[i];
        st->pending_columns[i] = st->pending_columns[with];
        st->pending_columns[with] = held;
    }
    return 0;
}

static int matrix_build(Effect *self, EngineCtx *ctx) {
    Matrix *st = self->state;
    MatrixConfig *cfg = &st->config;

    // __init__: rain_colors gradient (no RNG consumed).
    if (gradient_with_steps(cfg->rain_color_gradient.items, cfg->rain_color_gradient.len, 6, false,
                            &st->rain_gradient) != 0) {
        return -1;
    }

    Gradient final_gradient;
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len, cfg->final_gradient_steps.items,
                     cfg->final_gradient_steps.len, false, false, &final_gradient) != 0) {
        return -1;
    }
    CoordColorMap final_gradient_mapping;
    if (gradient_build_coordinate_color_mapping(&final_gradient, ctx->terminal.canvas.text_bottom,
                                                ctx->terminal.canvas.text_top, ctx->terminal.canvas.text_left,
                                                ctx->terminal.canvas.text_right, cfg->final_gradient_direction,
                                                &final_gradient_mapping) != 0) {
        gradient_free(&final_gradient);
        return -1;
    }

    size_t rain_len = st->rain_gradient.len;
    size_t tail_len = rain_tail(&st->rain_gradient);
    st->palette_len = rain_len + tail_len + 1;
    st->palette = malloc(st->palette_len * sizeof(Color));
    st->palette_looks = calloc(cfg->rain_symbols.len * st->palette_len + 1, sizeof(VisualHandle));
    if (st->palette) {
        memcpy(st->palette, st->rain_gradient.spectrum, rain_len * sizeof(Color));
        for (size_t i = 0; i < tail_len; i++) {
            st->palette[rain_len + i] = color_adjust_brightness(&st->palette[rain_len - tail_len + i], 0.65);
        }
        st->palette[st->palette_len - 1] = cfg->highlight_color;
    }

    terminal_take_grid(&ctx->terminal);
    size_t chars_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &chars_len);
    st->symbols = strtab_handles(cfg->rain_symbols.items, cfg->rain_symbols.len);
    st->resolve = calloc(ctx->terminal.arena.len + 1, sizeof(FrameRun));
    st->resolving = malloc((chars_len + 1) * sizeof(Resolving));
    int rc = characters && st->palette && st->palette_looks && st->symbols && st->resolve && st->resolving ? 0 : -1;
    for (size_t i = 0; i < chars_len && rc == 0; i++) {
        FrameRun *run = &st->resolve[characters[i]];
        rc = matrix_resolve_scene(st, ctx, &final_gradient_mapping, characters[i], run);
        if (run->len > st->frames_most) st->frames_most = run->len;
    }
    free(characters);
    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);
    st->frame_heads = calloc(st->frames_most + 1, sizeof(size_t));
    st->symbol_limit = rng_chance_limit(cfg->symbol_swap_chance);
    st->color_limit = rng_chance_limit(cfg->color_swap_chance);
    if (rc != 0 || !st->frame_heads || matrix_build_columns(st, ctx) != 0) {
        return -1;
    }

    // MatrixIterator.__init__: rain_start = time.time() (after build).
    st->rain_start = clock_now_wall(&ctx->clock);
    return 0;
}

static void matrix_start_resolving(Matrix *st, EngineCtx *ctx, CharId id) {
    const FrameRun *run = &st->resolve[id];
    Resolving *r = &st->resolving[st->resolving_len++];
    r->frames = run->frames;
    r->len = run->len;
    r->start = st->now;
    r->on_screen = terminal_cell_at(&ctx->terminal, ctx->terminal.arena.items[id].input_coord, &r->row, &r->column);
    int64_t ticks = run->total_steps - 1;
    int64_t end = ticks < INT64_MAX - st->now ? st->now + ticks : INT64_MAX;
    if (end > st->resolve_end) st->resolve_end = end;
}

// One tick of the resolve scenes. Every frame lasts equally long, so the
// characters come to each frame in the order they started.
static void matrix_step_resolving(Matrix *st, Terminal *t) {
    for (size_t k = 0; k < st->frames_most; k++) {
        size_t at = st->frame_heads[k];
        for (; at < st->resolving_len; at++) {
            const Resolving *r = &st->resolving[at];
            if ((st->now - r->start) / st->config.final_gradient_frames < (int64_t)k) break;
            if (k < r->len && r->on_screen && r->frames[k].visual) {
                terminal_paint(t, r->row, r->column, r->frames[k].visual);
            }
        }
        st->frame_heads[k] = at;
    }
}

static const char *matrix_next_frame(Effect *self, EngineCtx *ctx) {
    Matrix *st = self->state;
    MatrixConfig *cfg = &st->config;
    Draws *draws = st->draws;

    if (st->phase == PHASE_RAIN || st->phase == PHASE_FILL) {
        if (st->column_delay == 0) {
            size_t starting = st->pending_columns_len;
            if (st->phase == PHASE_RAIN) {
                size_t most = (size_t)draws_randint(draws, 1, 3);
                if (starting > most) starting = most;
            }
            while (starting-- > 0) {
                st->active_columns[st->active_columns_len++] =
                    size_take_first(st->pending_columns, &st->pending_columns_len);
            }
            if (st->phase == PHASE_RAIN) {
                st->column_delay =
                    draws_randint(draws, cfg->rain_column_delay_range.start, cfg->rain_column_delay_range.end);
            } else {
                st->column_delay = 1;
            }
        } else {
            st->column_delay -= 1;
        }

        size_t keep = 0;
        for (size_t k = 0; k < st->active_columns_len; k++) {
            size_t column_index = st->active_columns[k];
            RainColumn *column = &st->columns[column_index];
            rain_tick(column, ctx, st);
            if (column->shown == column->len) {
                if (column->phase == COLUMN_FILL && !column->full) {
                    column->full = true;
                    st->full_columns[st->full_columns_len++] = column_index;
                } else if (column->visible_len == 0) {
                    rain_setup_column(column, ctx, cfg, draws, column_phase_for(st->phase));
                    st->pending_columns[st->pending_columns_len++] = column_index;
                }
            }
            if (column->visible_len > 0) st->active_columns[keep++] = column_index;
        }
        st->active_columns_len = keep;

        if (st->phase == PHASE_FILL && st->pending_columns_len == 0 && matrix_all_active_full(st)) {
            st->phase = PHASE_RESOLVE;
            st->active_columns_len = 0;
        }

        // effect_matrix.py:549 — time.time() rain deadline check.
        if (st->phase == PHASE_RAIN && cfg->rain_time > 0 &&
            clock_now_wall(&ctx->clock) - st->rain_start > (double)cfg->rain_time) {
            st->rain_complete = true;
            st->phase = PHASE_FILL;
            for (size_t i = 0; i < st->active_columns_len; i++) {
                size_t ci = st->active_columns[i];
                st->columns[ci].hold_time = 0;
                st->columns[ci].column_drop_chance = 1.0;
            }
            for (size_t i = 0; i < st->pending_columns_len; i++) {
                rain_setup_column(&st->columns[st->pending_columns[i]], ctx, cfg, draws, COLUMN_FILL);
            }
        }
    } else if (st->phase == PHASE_RESOLVE) {
        size_t keep = 0;
        for (size_t k = 0; k < st->full_columns_len; k++) {
            size_t column_index = st->full_columns[k];
            RainColumn *column = &st->columns[column_index];
            rain_tick(column, ctx, st);
            if (column->visible_len > 0) {
                if (st->resolve_delay == 0) {
                    int64_t count = draws_randint(draws, 1, 4);
                    // RainColumn.resolve_char.
                    for (int64_t i = 0; i < count && column->visible_len > 0; i++) {
                        size_t index = (size_t)draws_randint(draws, 0, (int64_t)column->visible_len - 1);
                        uint32_t place = rain_take_visible(column, index);
                        CharId next_char = column->characters[place];
                        const char *input_symbol = ctx->terminal.arena.items[next_char].input_symbol;
                        if (strcmp(input_symbol, " ") != 0 || matrix_has_input_colors(ctx, next_char)) {
                            matrix_start_resolving(st, ctx, next_char);
                        } else {
                            rain_paint(column, &ctx->terminal, place, 0);
                        }
                    }
                    st->resolve_delay = cfg->resolve_delay;
                } else {
                    st->resolve_delay -= 1;
                }
            }
            if (column->visible_len > 0) st->full_columns[keep++] = column_index;
        }
        st->full_columns_len = keep;
    }
    // Replay the partial block only if a resize restarts this run.
    ctx->rng = draws->start;
    ctx->rng_consumed = draws->at;

    if (st->full_columns_len == 0 && st->active_columns_len == 0 && st->resolve_end < st->now &&
        st->pending_columns_len == 0 && st->rain_complete) {
        if (st->final_frame_shown) return NULL;
        st->final_frame_shown = true;
    }
    matrix_step_resolving(st, &ctx->terminal);
    st->now++;
    return engine_frame(ctx);
}

static void matrix_destroy(Effect *self) {
    Matrix *st = self->state;
    if (!st) {
        return;
    }
    free(st->symbols);
    draws_free(st->draws);
    free(st->columns);
    free(st->characters);
    free(st->rows);
    free(st->own_colors);
    free(st->looks);
    free(st->shown_symbols);
    free(st->palette);
    free(st->palette_looks);
    free(st->visible);
    free(st->pending_columns);
    free(st->active_columns);
    free(st->full_columns);
    free(st->resolve);
    free(st->resolving);
    free(st->frame_heads);
    framemo_free(st->resolve_runs);
    gradient_free(&st->rain_gradient);
    free(st);
    free(self);
}

static const EffectOps MATRIX_OPS = {matrix_build, matrix_next_frame, matrix_destroy, NULL};

Effect *matrix_make(const void *cfg) {
    Matrix *st = calloc(1, sizeof(Matrix));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const MatrixConfig *)cfg;
    st->resolve_runs = framemo_new();
    st->resolve_end = -1;
    st->resolve_delay = st->config.resolve_delay;
    st->phase = PHASE_RAIN;
    effect->ops = &MATRIX_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec matrix_specs[] = {
    EF_SPEC("highlight-color", 0, EF_COLOR, offsetof(MatrixConfig, highlight_color)),
    EF_SPEC("rain-color-gradient", 0, EF_COLOR_LIST, offsetof(MatrixConfig, rain_color_gradient)),
    {"rain-symbols", 0, EF_STRING_LIST, offsetof(MatrixConfig, rain_symbols), NULL},
    EF_SPEC("rain-fall-delay-range", 0, EF_INT_RANGE, offsetof(MatrixConfig, rain_fall_delay_range)),
    EF_SPEC("rain-column-delay-range", 0, EF_INT_RANGE, offsetof(MatrixConfig, rain_column_delay_range)),
    EF_SPEC("rain-time", 0, EF_POS_INT, offsetof(MatrixConfig, rain_time)),
    EF_SPEC("symbol-swap-chance", 0, EF_FLOAT_POS, offsetof(MatrixConfig, symbol_swap_chance)),
    EF_SPEC("color-swap-chance", 0, EF_FLOAT_POS, offsetof(MatrixConfig, color_swap_chance)),
    EF_SPEC("resolve-delay", 0, EF_POS_INT, offsetof(MatrixConfig, resolve_delay)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(MatrixConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(MatrixConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-frames", 0, EF_POS_INT, offsetof(MatrixConfig, final_gradient_frames)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(MatrixConfig, final_gradient_direction)),
};

const EffectEntry matrix_entry = {
    "matrix",
    matrix_specs,
    sizeof(matrix_specs) / sizeof(matrix_specs[0]),
    sizeof(MatrixConfig),
    matrix_config_defaults,
    matrix_free_config,
    matrix_make,
};
