#include "effects/overflow.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/canvas.h"
#include "engine/character.h"
#include "engine/ctx.h"
#include "engine/terminal.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/pycompat.h"

// A line of text across the screen: a look per column for the final text, a
// glyph number per column for the copies, which change colour as they rise. 0
// where there is no character.
typedef struct {
    const uint32_t *cells;
    bool shaded;
} OverflowRow;

// The rows enter one by one at the bottom and push the others up, so the rows
// on the screen are always the last ones to have entered, whole and in order.
// They are painted, and no character moves.
typedef struct {
    OverflowConfig config;
    OverflowRow *rows;  // in the order they enter
    size_t rows_len;
    size_t entered;
    uint32_t *cells;  // the rows'
    int64_t delay;
    Gradient overflow_gradient;
    // Per gradient colour: a look for every glyph number, and whether they are
    // made yet.
    VisualHandle *looks;
    bool *shade_ready;
    SymbolId *symbols;  // by glyph number
    size_t glyphs;      // one more than the highest number
    VisualHandle *painted;  // a shaded row's looks
} Overflow;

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

void overflow_config_defaults(void *cfg_ptr) {
    OverflowConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    push_color_default(&cfg->overflow_gradient_stops, "f2ebc0");
    push_color_default(&cfg->overflow_gradient_stops, "8dbfb3");
    push_color_default(&cfg->overflow_gradient_stops, "f2ebc0");
    cfg->overflow_cycles_range.start = 2;
    cfg->overflow_cycles_range.end = 4;
    cfg->overflow_speed = 3;
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "FFFFFF");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void overflow_free_config(void *cfg_ptr) {
    OverflowConfig *cfg = cfg_ptr;
    free(cfg->overflow_gradient_stops.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

// One line of characters by screen column: their glyph numbers, or without
// `numbers` the looks they wear.
static void overflow_fill(const Terminal *t, const CharIdBucket *line, const uint32_t *numbers, uint32_t *cells) {
    for (size_t k = 0; k < line->len; k++) {
        const EffectCharacter *ch = &t->arena.items[line->items[k]];
        int64_t x = ch->input_coord.column + t->canvas_column_offset;
        if (x < t->visible_left || x > t->visible_right) continue;
        cells[x - 1] = numbers ? numbers[ch->animation.input_symbol] : ch->animation.current_visual;
    }
}

// Numbers the glyphs of the text, from 1.
static uint32_t *overflow_number_glyphs(Overflow *st, const Terminal *t) {
    SymbolId highest = 0;
    for (size_t i = 0; i < t->input_characters_len; i++) {
        SymbolId symbol = t->arena.items[t->input_characters[i]].animation.input_symbol;
        if (symbol > highest) highest = symbol;
    }
    uint32_t *numbers = calloc((size_t)highest + 1, sizeof(uint32_t));
    st->symbols = malloc(((size_t)highest + 2) * sizeof(SymbolId));
    if (!numbers || !st->symbols) {
        free(numbers);
        return NULL;
    }
    st->glyphs = 1;
    for (size_t i = 0; i < t->input_characters_len; i++) {
        SymbolId symbol = t->arena.items[t->input_characters[i]].animation.input_symbol;
        if (!numbers[symbol]) {
            st->symbols[st->glyphs] = symbol;
            numbers[symbol] = (uint32_t)st->glyphs++;
        }
    }
    return numbers;
}

// A copy that keeps its input colours has one look, without the bold of the
// original.
static void overflow_fill_kept(const Terminal *t, const CharIdBucket *line, uint32_t *cells) {
    for (size_t k = 0; k < line->len; k++) {
        const EffectCharacter *ch = &t->arena.items[line->items[k]];
        int64_t x = ch->input_coord.column + t->canvas_column_offset;
        if (x < t->visible_left || x > t->visible_right) continue;
        ColorPair colors;
        memset(&colors, 0, sizeof(colors));
        colors.has_fg = ch->animation.has_input_fg;
        colors.fg = ch->animation.input_fg_color;
        colors.has_bg = ch->animation.has_input_bg;
        colors.bg = ch->animation.input_bg_color;
        cells[x - 1] = visual_make_appearance_symbol(ch->animation.input_symbol, &colors, false,
                                                     ch->animation.no_color, ch->animation.use_xterm_colors);
    }
}

// The colours of the final text, fills included.
static void overflow_dress_final(EngineCtx *ctx, const CharIdGrouping *lines, const CoordColorMap *mapping) {
    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    Color fallback;
    color_from_hex("000000", &fallback);
    for (size_t r = 0; r < lines->len; r++) {
        for (size_t k = 0; k < lines->buckets[r].len; k++) {
            EffectCharacter *ch = &ctx->terminal.arena.items[lines->buckets[r].items[k]];
            ColorPair colors;
            memset(&colors, 0, sizeof(colors));
            if (dynamic) {
                colors.has_fg = ch->animation.has_input_fg;
                colors.fg = ch->animation.input_fg_color;
                colors.has_bg = ch->animation.has_input_bg;
                colors.bg = ch->animation.input_bg_color;
            } else {
                const Color *mapped = coordcolormap_get(mapping, ch->input_coord);
                colors.has_fg = true;
                colors.fg = mapped ? *mapped : fallback;
            }
            animation_set_appearance(&ch->animation, ch->uses_input_preexisting_colors, ch->input_symbol, &colors);
        }
    }
}

static int overflow_build_rows(Overflow *st, EngineCtx *ctx, const CharIdGrouping *text,
                               const CharIdGrouping *final_lines) {
    Terminal *t = &ctx->terminal;
    size_t width = t->cache_width;
    int64_t cycles = 0;
    if (st->config.overflow_cycles_range.end > 0) {
        cycles = rng_randint(&ctx->rng, st->config.overflow_cycles_range.start, st->config.overflow_cycles_range.end);
    }
    size_t copies = cycles > 0 ? (size_t)cycles : 0;
    if (text->len && copies > (SIZE_MAX / sizeof(OverflowRow) - final_lines->len - 1) / text->len) return -1;
    st->rows = malloc((copies * text->len + final_lines->len + 1) * sizeof(OverflowRow));
    st->cells = calloc((text->len + final_lines->len) * width + 1, sizeof(uint32_t));
    st->painted = malloc((width + 1) * sizeof(VisualHandle));
    uint32_t *order = malloc((text->len + 1) * sizeof(uint32_t));
    uint32_t *numbers = overflow_number_glyphs(st, t);
    if (!st->rows || !st->cells || !st->painted || !order || !numbers) {
        free(order);
        free(numbers);
        return -1;
    }
    bool kept = t->config.existing_color_handling == EXISTING_COLOR_ALWAYS;
    for (size_t r = 0; r < text->len; r++) {
        order[r] = (uint32_t)r;
        if (kept) {
            overflow_fill_kept(t, &text->buckets[r], st->cells + r * width);
        } else {
            overflow_fill(t, &text->buckets[r], numbers, st->cells + r * width);
        }
    }
    for (size_t c = 0; c < copies; c++) {
        rng_shuffle(&ctx->rng, order, text->len, sizeof(uint32_t));
        for (size_t r = 0; r < text->len; r++) {
            st->rows[st->rows_len++] = (OverflowRow){st->cells + order[r] * width, !kept};
        }
    }
    for (size_t r = 0; r < final_lines->len; r++) {
        uint32_t *cells = st->cells + (text->len + r) * width;
        overflow_fill(t, &final_lines->buckets[r], NULL, cells);
        st->rows[st->rows_len++] = (OverflowRow){cells, false};
    }
    free(order);
    free(numbers);
    return 0;
}

static int overflow_build(Effect *self, EngineCtx *ctx) {
    Overflow *st = self->state;
    OverflowConfig *cfg = &st->config;

    Gradient final_gradient;
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len,
                     cfg->final_gradient_steps.items, cfg->final_gradient_steps.len, false, false,
                     &final_gradient) != 0) {
        return -1;
    }
    CoordColorMap final_gradient_mapping;
    if (gradient_build_coordinate_color_mapping(&final_gradient, ctx->terminal.canvas.text_bottom,
                                                ctx->terminal.canvas.text_top, ctx->terminal.canvas.text_left,
                                                ctx->terminal.canvas.text_right,
                                                cfg->final_gradient_direction,
                                                &final_gradient_mapping) != 0) {
        gradient_free(&final_gradient);
        return -1;
    }

    CharacterFilter fills_filter;
    fills_filter.input_chars = true;
    fills_filter.inner_fill_chars = true;
    fills_filter.outer_fill_chars = true;
    fills_filter.added_chars = false;
    CharIdGrouping text =
        terminal_get_characters_grouped(&ctx->terminal, character_filter_default(), CG_ROW_TOP_TO_BOTTOM);
    CharIdGrouping final_lines =
        terminal_get_characters_grouped(&ctx->terminal, fills_filter, CG_ROW_TOP_TO_BOTTOM);
    overflow_dress_final(ctx, &final_lines, &final_gradient_mapping);
    terminal_take_grid(&ctx->terminal);
    int rc = overflow_build_rows(st, ctx, &text, &final_lines);
    charidgrouping_free(&text);
    charidgrouping_free(&final_lines);
    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);

    int64_t divisor = (int64_t)cfg->overflow_gradient_stops.len - 1;
    if (divisor < 1) {
        divisor = 1;
    }
    int64_t steps = py_floor_div(ctx->terminal.canvas.top, divisor);
    if (steps < 1) {
        steps = 1;
    }
    if (rc != 0 || gradient_with_steps(cfg->overflow_gradient_stops.items, cfg->overflow_gradient_stops.len, steps,
                                       false, &st->overflow_gradient) != 0) {
        return -1;
    }
    st->looks = calloc(st->glyphs * st->overflow_gradient.len + 1, sizeof(VisualHandle));
    st->shade_ready = calloc(st->overflow_gradient.len + 1, sizeof(bool));
    return st->looks && st->shade_ready ? 0 : -1;
}

// Every glyph's look in one colour of the overflow gradient.
static const VisualHandle *overflow_shade(Overflow *st, const Terminal *t, size_t shade) {
    VisualHandle *looks = st->looks + shade * st->glyphs;
    if (!st->shade_ready[shade]) {
        st->shade_ready[shade] = true;
        ColorPair colors;
        memset(&colors, 0, sizeof(colors));
        colors.has_fg = true;
        colors.fg = st->overflow_gradient.spectrum[shade];
        for (size_t g = 1; g < st->glyphs; g++) {
            looks[g] = visual_make_appearance_symbol(st->symbols[g], &colors, false, t->config.no_color,
                                                     t->config.xterm_colors);
        }
    }
    return looks;
}

static void overflow_paint(Overflow *st, Terminal *t) {
    size_t last = st->overflow_gradient.len - 1;
    for (int64_t y = 1; y <= t->canvas.top && (uint64_t)y <= st->entered; y++) {
        int64_t at = y + t->canvas_row_offset;
        if (at < t->visible_bottom || at > t->visible_top) continue;
        const OverflowRow *row = &st->rows[st->entered - (size_t)y];
        const VisualHandle *looks = row->cells;
        if (row->shaded) {
            // A row enters in the first colour and takes the one of its height
            // from then on.
            size_t shade = y == 1 ? 0 : (size_t)y < last ? (size_t)y : last;
            const VisualHandle *by_glyph = overflow_shade(st, t, shade);
            for (size_t x = 0; x < t->cache_width; x++) st->painted[x] = by_glyph[row->cells[x]];
            looks = st->painted;
        }
        terminal_paint_row(t, (size_t)(at - 1), looks);
    }
}

static const char *overflow_next_frame(Effect *self, EngineCtx *ctx) {
    Overflow *st = self->state;
    if (st->entered == st->rows_len) {
        return NULL;
    }
    if (st->delay == 0) {
        int64_t scrolls = rng_randint(&ctx->rng, 1, st->config.overflow_speed);
        size_t left = st->rows_len - st->entered;
        st->entered += (uint64_t)scrolls < left ? (size_t)scrolls : left;
        overflow_paint(st, &ctx->terminal);
        st->delay = rng_randint(&ctx->rng, 0, 3);
    } else {
        st->delay -= 1;
    }
    return engine_frame(ctx);
}

static void overflow_destroy(Effect *self) {
    Overflow *st = self->state;
    if (!st) {
        return;
    }
    free(st->rows);
    free(st->cells);
    free(st->looks);
    free(st->shade_ready);
    free(st->symbols);
    free(st->painted);
    gradient_free(&st->overflow_gradient);
    free(st);
    free(self);
}

static const EffectOps OVERFLOW_OPS = {overflow_build, overflow_next_frame, overflow_destroy, NULL};

Effect *overflow_make(const void *cfg) {
    Overflow *st = calloc(1, sizeof(Overflow));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const OverflowConfig *)cfg;
    effect->ops = &OVERFLOW_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec overflow_specs[] = {
    EF_SPEC("overflow-gradient-stops", 0, EF_COLOR_LIST, offsetof(OverflowConfig, overflow_gradient_stops)),
    EF_SPEC("overflow-cycles-range", 0, EF_INT_RANGE, offsetof(OverflowConfig, overflow_cycles_range)),
    EF_SPEC("overflow-speed", 0, EF_POS_INT, offsetof(OverflowConfig, overflow_speed)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(OverflowConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(OverflowConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(OverflowConfig, final_gradient_direction)),
};

const EffectEntry overflow_entry = {
    "overflow",
    overflow_specs,
    sizeof(overflow_specs) / sizeof(overflow_specs[0]),
    sizeof(OverflowConfig),
    overflow_config_defaults,
    overflow_free_config,
    overflow_make,
};
