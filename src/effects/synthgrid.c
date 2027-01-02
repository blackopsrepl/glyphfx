// synthgrid, ported from the reference effects/synthgrid.rs.
//
// Nothing moves here: the grid lines uncover and cover cells in a fixed order,
// and a block of text plays its random looks by the age of its group. So no
// character runs in the engine; the cells are painted.
#include "effects/synthgrid.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/looks.h"
#include "engine/terminal.h"
#include "utils/graphics.h"
#include "utils/pycompat.h"
#include "utils/strtab.h"

typedef enum {
    SG_GRID_EXPAND,
    SG_ADD_CHARS,
    SG_COLLAPSE,
    SG_COMPLETE,
} SgPhase;

#define DISSOLVE_MIN 15
#define DISSOLVE_MAX 30
#define DISSOLVE_TICKS 2  // of each random look; the final one follows for a tick

// A grid line shows its first `shown` cells. Later lines are drawn over
// earlier ones, and all of them over the text.
typedef struct {
    bool horizontal;
    int64_t across;       // its row, or its column
    VisualHandle *looks;  // from the left, or from the bottom
    int64_t len;
    int64_t shown;
} GridLine;

// A character of a block that no grid line will cover.
typedef struct {
    uint32_t row, column;
    size_t looks;    // its random looks' place in SynthGrid.looks
    uint32_t count;
    VisualHandle final;
} BlockCell;

typedef struct {
    size_t first, end;  // its cells
    uint32_t longest;   // the most random looks of any of its characters
    uint64_t started;   // the frame it appeared in
} Block;

typedef struct {
    SynthGridConfig config;
    GridLine *lines;
    size_t lines_len;
    size_t lines_cap;
    BlockCell *cells;
    VisualHandle *looks;
    size_t looks_len;
    VisualHandle *finals;  // by canvas position, row after row
    Block *blocks;
    size_t blocks_len;
    size_t next_block;
    size_t *active;        // the blocks still dissolving
    size_t active_len;
    uint64_t frame;
    SgPhase phase;
} SynthGrid;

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

static void i64vec_push(int64_t **items, size_t *len, size_t *cap, int64_t v) {
    if (*len == *cap) {
        size_t next = *cap ? *cap * 2 : 8;
        int64_t *grown = realloc(*items, next * sizeof(int64_t));
        if (!grown) {
            return;
        }
        *items = grown;
        *cap = next;
    }
    (*items)[(*len)++] = v;
}

void synthgrid_config_defaults(void *cfg_ptr) {
    SynthGridConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    push_color_default(&cfg->grid_gradient_stops, "CC00CC");
    push_color_default(&cfg->grid_gradient_stops, "ffffff");
    push_int_default(&cfg->grid_gradient_steps, 12);
    cfg->grid_gradient_direction = GRADIENT_DIAGONAL;
    push_color_default(&cfg->text_gradient_stops, "8A008A");
    push_color_default(&cfg->text_gradient_stops, "00D1FF");
    push_color_default(&cfg->text_gradient_stops, "FFFFFF");
    push_int_default(&cfg->text_gradient_steps, 12);
    cfg->text_gradient_direction = GRADIENT_VERTICAL;
    cfg->grid_row_symbol = malloc(4);
    strcpy(cfg->grid_row_symbol, "\xe2\x94\x80");
    cfg->grid_column_symbol = malloc(4);
    strcpy(cfg->grid_column_symbol, "\xe2\x94\x82");
    push_symbol_default(&cfg->text_generation_symbols, "\xe2\x96\x91");
    push_symbol_default(&cfg->text_generation_symbols, "\xe2\x96\x92");
    push_symbol_default(&cfg->text_generation_symbols, "\xe2\x96\x93");
    cfg->max_active_blocks = 0.1;
}

void synthgrid_free_config(void *cfg_ptr) {
    SynthGridConfig *cfg = cfg_ptr;
    free(cfg->grid_gradient_stops.items);
    free(cfg->grid_gradient_steps.items);
    free(cfg->text_gradient_stops.items);
    free(cfg->text_gradient_steps.items);
    free(cfg->grid_row_symbol);
    free(cfg->grid_column_symbol);
    free(cfg->text_generation_symbols.items);
}

/// SynthGridIterator.find_even_gap.
static int64_t sg_find_even_gap(int64_t dimension) {
    dimension -= 2;
    if (dimension <= 0) {
        return 0;
    }
    // [i for i in range(dimension, 4, -1) if dimension % i <= 1]
    int64_t *potential_gaps = NULL;
    size_t gaps_len = 0;
    size_t gaps_cap = 0;
    for (int64_t i = dimension; i > 4; i--) {
        if (dimension % i <= 1) {
            i64vec_push(&potential_gaps, &gaps_len, &gaps_cap, i);
        }
    }
    if (gaps_len == 0) {
        free(potential_gaps);
        return 4;
    }
    // min(potential_gaps, key=lambda x: abs(x - dimension // 5)) — first minimum wins
    int64_t target = py_floor_div(dimension, 5);
    int64_t best = potential_gaps[0];
    int64_t best_key = llabs(potential_gaps[0] - target);
    for (size_t i = 1; i < gaps_len; i++) {
        int64_t key = llabs(potential_gaps[i] - target);
        if (key < best_key) {
            best = potential_gaps[i];
            best_key = key;
        }
    }
    free(potential_gaps);
    return best;
}

static int sg_add_line(SynthGrid *st, EngineCtx *ctx, bool horizontal, int64_t across,
                       const CoordColorMap *mapping) {
    Terminal *t = &ctx->terminal;
    if (st->lines_len == st->lines_cap) {
        size_t next = st->lines_cap ? st->lines_cap * 2 : 8;
        GridLine *grown = realloc(st->lines, next * sizeof(GridLine));
        if (!grown) return -1;
        st->lines = grown;
        st->lines_cap = next;
    }
    // A vertical line stops below the top row.
    int64_t len = horizontal ? t->canvas.right - t->canvas.left + 1 : t->canvas.top - t->canvas.bottom;
    if (len < 0) len = 0;
    GridLine *line = &st->lines[st->lines_len];
    *line = (GridLine){.horizontal = horizontal, .across = across, .len = len};
    line->looks = malloc(((size_t)len + 1) * sizeof(VisualHandle));
    if (!line->looks) return -1;
    st->lines_len++;
    SymbolId symbol = strtab_handle(horizontal ? st->config.grid_row_symbol : st->config.grid_column_symbol);
    for (int64_t i = 0; i < len; i++) {
        Coord coord = horizontal ? coord_new(t->canvas.left + i, across) : coord_new(across, t->canvas.bottom + i);
        const Color *fg = coordcolormap_get(mapping, coord);
        ColorPair colors;
        memset(&colors, 0, sizeof(colors));
        colors.has_fg = true;
        if (fg) {
            colors.fg = *fg;
        }
        line->looks[i] = visual_make_appearance_symbol(symbol, &colors, false, t->config.no_color,
                                                       t->config.xterm_colors);
    }
    return 0;
}

static Coord line_coord(const GridLine *line, const Terminal *t, int64_t i) {
    return line->horizontal ? coord_new(t->canvas.left + i, line->across)
                            : coord_new(line->across, t->canvas.bottom + i);
}

// The look of the topmost grid line shown at a position, or 0. With `whole`,
// as if every line were fully shown.
static VisualHandle grid_look(const SynthGrid *st, const Terminal *t, Coord coord, bool whole) {
    for (size_t l = st->lines_len; l-- > 0;) {
        const GridLine *line = &st->lines[l];
        if ((line->horizontal ? coord.row : coord.column) != line->across) continue;
        int64_t i = line->horizontal ? coord.column - t->canvas.left : coord.row - t->canvas.bottom;
        if (i < (whole ? line->len : line->shown)) return line->looks[i];
    }
    return 0;
}

static VisualHandle *final_at(const SynthGrid *st, const Terminal *t, Coord coord) {
    return &st->finals[(size_t)(coord.row - 1) * (size_t)t->canvas.right + (size_t)(coord.column - 1)];
}

// Extends or collapses every line by a step. False when there was none left.
static bool lines_step(SynthGrid *st, Terminal *t, bool extend) {
    bool stepped = false;
    for (size_t l = 0; l < st->lines_len; l++) {
        GridLine *line = &st->lines[l];
        int64_t was = line->shown;
        int64_t step = line->horizontal ? 3 : 1;
        int64_t now = extend ? was + step : was - step;
        now = now < 0 ? 0 : now > line->len ? line->len : now;
        line->shown = now;
        stepped = stepped || now != was;
        for (int64_t i = now < was ? now : was; i < (now < was ? was : now); i++) {
            Coord coord = line_coord(line, t, i);
            size_t row;
            size_t column;
            if (!terminal_cell_at(t, coord, &row, &column)) continue;
            VisualHandle look = grid_look(st, t, coord, false);
            // The text appears only once the whole grid is there.
            if (!look && !extend) look = *final_at(st, t, coord);
            terminal_paint(t, row, column, look);
        }
    }
    return stepped;
}

// The random looks: every text symbol in every gradient colour, resolved on
// first use.
typedef struct {
    SymbolId *symbols;
    size_t symbols_len;
    const Gradient *gradient;
    VisualHandle *looks;
} Dissolve;

// What one character shows before its final look. Always draws the same numbers.
static void draw_looks(SynthGrid *st, Rng *rng, const EffectCharacter *ch, Dissolve *d, uint32_t count) {
    bool own = look_is_own(ch);
    VisualHandle *out = st->looks + st->looks_len;
    Rng local = *rng;
    for (uint32_t f = 0; f < count; f++) {
        size_t symbol = rng_choice_index(&local, d->symbols_len);
        size_t color = rng_choice_index(&local, d->gradient->len);
        VisualHandle *shared = &d->looks[symbol * d->gradient->len + color];
        VisualHandle look = *shared;
        if (!look || own) {
            look = look_make_fg(ch, d->symbols[symbol], &d->gradient->spectrum[color]);
            if (!own) *shared = look;
        }
        out[f] = look;
    }
    *rng = local;
}

static void sg_add_block(SynthGrid *st, EngineCtx *ctx, Dissolve *d, const CoordColorMap *mapping, Coord from,
                         Coord to, size_t *cells_len) {
    Terminal *t = &ctx->terminal;
    bool dynamic = t->config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    Block block = {.first = *cells_len, .end = *cells_len};
    for (int64_t row = from.row; row < to.row; row++) {
        for (int64_t column = from.column; column < to.column; column++) {
            Coord coord = coord_new(column, row);
            CharId id = terminal_get_character_by_input_coord(t, coord);
            if (id == CHAR_ID_NONE) continue;
            const EffectCharacter *ch = &t->arena.items[id];
            uint32_t count = (uint32_t)rng_randint(&ctx->rng, DISSOLVE_MIN, DISSOLVE_MAX);
            draw_looks(st, &ctx->rng, ch, d, count);
            if (count > block.longest) block.longest = count;

            ColorPair colors;
            memset(&colors, 0, sizeof(colors));
            if (!ch->is_fill_character) {
                if (dynamic) {
                    colors.has_fg = ch->animation.has_input_fg;
                    colors.fg = ch->animation.input_fg_color;
                    colors.has_bg = ch->animation.has_input_bg;
                    colors.bg = ch->animation.input_bg_color;
                } else if (strcmp(ch->input_symbol, " ") != 0) {
                    const Color *mapped = coordcolormap_get(mapping, coord);
                    colors.has_fg = true;
                    if (mapped) {
                        colors.fg = *mapped;
                    }
                }
            }
            VisualHandle final = look_make(ch, ch->animation.input_symbol, &colors);
            *final_at(st, t, coord) = final;
            size_t y;
            size_t x;
            if (terminal_cell_at(t, coord, &y, &x) && !grid_look(st, t, coord, true)) {
                st->cells[(*cells_len)++] = (BlockCell){(uint32_t)y, (uint32_t)x, st->looks_len, count, final};
                st->looks_len += count;
            }
        }
    }
    block.end = *cells_len;
    if (block.longest) st->blocks[st->blocks_len++] = block;
}

static int synthgrid_build(Effect *self, EngineCtx *ctx) {
    SynthGrid *st = self->state;
    SynthGridConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;
    int64_t c_left = t->canvas.left;
    int64_t c_right = t->canvas.right;
    int64_t c_bottom = t->canvas.bottom;
    int64_t c_top = t->canvas.top;
    int64_t *row_indexes = NULL;
    size_t row_indexes_len = 0;
    size_t row_indexes_cap = 0;
    int64_t *column_indexes = NULL;
    size_t column_indexes_len = 0;
    size_t column_indexes_cap = 0;
    Gradient grid_gradient = {NULL, 0};
    Gradient text_gradient = {NULL, 0};
    CoordColorMap grid_mapping;
    CoordColorMap text_mapping;
    memset(&grid_mapping, 0, sizeof(grid_mapping));
    memset(&text_mapping, 0, sizeof(text_mapping));
    Dissolve dissolve = {.symbols_len = cfg->text_generation_symbols.len, .gradient = &text_gradient};
    int rc = -1;

    if (gradient_new(cfg->grid_gradient_stops.items, cfg->grid_gradient_stops.len, cfg->grid_gradient_steps.items,
                     cfg->grid_gradient_steps.len, false, false, &grid_gradient) != 0 ||
        gradient_build_coordinate_color_mapping(&grid_gradient, 1, c_top, 1, c_right, cfg->grid_gradient_direction,
                                                &grid_mapping) != 0 ||
        gradient_new(cfg->text_gradient_stops.items, cfg->text_gradient_stops.len, cfg->text_gradient_steps.items,
                     cfg->text_gradient_steps.len, false, false, &text_gradient) != 0 ||
        gradient_build_coordinate_color_mapping(&text_gradient, t->canvas.text_bottom, t->canvas.text_top,
                                                t->canvas.text_left, t->canvas.text_right,
                                                cfg->text_gradient_direction, &text_mapping) != 0) {
        goto done;
    }
    if (sg_add_line(st, ctx, true, c_bottom, &grid_mapping) != 0 ||
        sg_add_line(st, ctx, true, c_top, &grid_mapping) != 0 ||
        sg_add_line(st, ctx, false, c_left, &grid_mapping) != 0 ||
        sg_add_line(st, ctx, false, c_right, &grid_mapping) != 0) {
        goto done;
    }
    int64_t row_gap;
    int64_t column_gap;
    if (c_top > 2 * c_right) {
        row_gap = sg_find_even_gap(c_top) + 1;
        column_gap = row_gap * 2;
    } else {
        column_gap = sg_find_even_gap(c_right) + 1;
        row_gap = py_floor_div(column_gap, 2);
    }
    // range(bottom + row_gap, top, max(row_gap, 1))
    for (int64_t row = c_bottom + row_gap; row < c_top; row += row_gap > 1 ? row_gap : 1) {
        if (c_top - row < 2) continue;
        i64vec_push(&row_indexes, &row_indexes_len, &row_indexes_cap, row);
        if (sg_add_line(st, ctx, true, row, &grid_mapping) != 0) goto done;
    }
    // range(left + column_gap, right, max(column_gap, 1))
    for (int64_t column = c_left + column_gap; column < c_right; column += column_gap > 1 ? column_gap : 1) {
        if (c_right - column < 2) continue;
        i64vec_push(&column_indexes, &column_indexes_len, &column_indexes_cap, column);
        if (sg_add_line(st, ctx, false, column, &grid_mapping) != 0) goto done;
    }
    i64vec_push(&row_indexes, &row_indexes_len, &row_indexes_cap, c_top + 1);
    i64vec_push(&column_indexes, &column_indexes_len, &column_indexes_cap, c_right + 1);

    size_t cells = (size_t)c_top * (size_t)c_right;
    dissolve.symbols = strtab_handles(cfg->text_generation_symbols.items, dissolve.symbols_len);
    dissolve.looks = calloc(dissolve.symbols_len * text_gradient.len + 1, sizeof(VisualHandle));
    st->cells = malloc((cells + 1) * sizeof(BlockCell));
    st->looks = malloc((cells + 1) * DISSOLVE_MAX * sizeof(VisualHandle));
    st->finals = calloc(cells + 1, sizeof(VisualHandle));
    st->blocks = malloc(row_indexes_len * column_indexes_len * sizeof(Block) + 1);
    st->active = malloc(row_indexes_len * column_indexes_len * sizeof(size_t) + 1);
    if (!dissolve.symbols || !dissolve.looks || !st->cells || !st->looks || !st->finals || !st->blocks ||
        !st->active) {
        goto done;
    }
    size_t cells_len = 0;
    int64_t prev_row_index = 1;
    for (size_t ri = 0; ri < row_indexes_len; ri++) {
        int64_t row_index = row_indexes[ri];
        if (row_index == c_top) {
            // make sure the top row is included
            row_index += 1;
        }
        int64_t prev_column_index = 1;
        for (size_t ci = 0; ci < column_indexes_len; ci++) {
            sg_add_block(st, ctx, &dissolve, &text_mapping, coord_new(prev_column_index, prev_row_index),
                         coord_new(column_indexes[ci], row_index), &cells_len);
            prev_column_index = column_indexes[ci];
        }
        prev_row_index = row_index;
    }
    rng_shuffle(&ctx->rng, st->blocks, st->blocks_len, sizeof(Block));
    st->phase = SG_GRID_EXPAND;
    terminal_take_grid(t);
    rc = 0;

done:
    free(dissolve.symbols);
    free(dissolve.looks);
    free(row_indexes);
    free(column_indexes);
    coordcolormap_free(&text_mapping);
    coordcolormap_free(&grid_mapping);
    gradient_free(&text_gradient);
    gradient_free(&grid_gradient);
    return rc;
}

// Shows the blocks at their age and retires those whose last character is done.
static void blocks_step(SynthGrid *st, Terminal *t) {
    const CellPainter painter = cell_painter(t);
    size_t kept = 0;
    for (size_t a = 0; a < st->active_len; a++) {
        const Block *block = &st->blocks[st->active[a]];
        uint64_t age = st->frame - block->started;
        if (age % DISSOLVE_TICKS == 0) {
            uint32_t at = (uint32_t)(age / DISSOLVE_TICKS);
            for (size_t i = block->first; i < block->end; i++) {
                const BlockCell *cell = &st->cells[i];
                if (at > cell->count) continue;
                VisualHandle look = at < cell->count ? st->looks[cell->looks + at] : cell->final;
                cell_paint(&painter, cell->row, cell->column, look);
            }
        }
        if (age < (uint64_t)block->longest * DISSOLVE_TICKS) st->active[kept++] = st->active[a];
    }
    st->active_len = kept;
}

static const char *synthgrid_next_frame(Effect *self, EngineCtx *ctx) {
    SynthGrid *st = self->state;
    Terminal *t = &ctx->terminal;
    st->frame++;
    switch (st->phase) {
        case SG_GRID_EXPAND:
            if (!lines_step(st, t, true)) st->phase = SG_ADD_CHARS;
            break;
        case SG_ADD_CHARS:
            if (st->next_block < st->blocks_len &&
                (double)st->active_len < (double)st->blocks_len * st->config.max_active_blocks) {
                st->blocks[st->next_block].started = st->frame;
                st->active[st->active_len++] = st->next_block++;
            }
            if (st->active_len == 0 && st->next_block == st->blocks_len) st->phase = SG_COLLAPSE;
            blocks_step(st, t);
            break;
        case SG_COLLAPSE:
            if (!lines_step(st, t, false)) st->phase = SG_COMPLETE;
            break;
        case SG_COMPLETE:
            return NULL;
    }
    return engine_frame(ctx);
}

static void synthgrid_destroy(Effect *self) {
    SynthGrid *st = self->state;
    if (!st) {
        return;
    }
    for (size_t i = 0; i < st->lines_len; i++) {
        free(st->lines[i].looks);
    }
    free(st->lines);
    free(st->cells);
    free(st->looks);
    free(st->finals);
    free(st->blocks);
    free(st->active);
    free(st);
    free(self);
}

static const EffectOps SYNTHGRID_OPS = {synthgrid_build, synthgrid_next_frame, synthgrid_destroy, NULL};

Effect *synthgrid_make(const void *cfg) {
    SynthGrid *st = calloc(1, sizeof(SynthGrid));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const SynthGridConfig *)cfg;
    effect->ops = &SYNTHGRID_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec synthgrid_specs[] = {
    EF_SPEC("grid-gradient-stops", 0, EF_COLOR_LIST, offsetof(SynthGridConfig, grid_gradient_stops)),
    EF_SPEC("grid-gradient-steps", 0, EF_INT_LIST, offsetof(SynthGridConfig, grid_gradient_steps)),
    EF_SPEC("grid-gradient-direction", 0, EF_DIRECTION, offsetof(SynthGridConfig, grid_gradient_direction)),
    EF_SPEC("text-gradient-stops", 0, EF_COLOR_LIST, offsetof(SynthGridConfig, text_gradient_stops)),
    EF_SPEC("text-gradient-steps", 0, EF_INT_LIST, offsetof(SynthGridConfig, text_gradient_steps)),
    EF_SPEC("text-gradient-direction", 0, EF_DIRECTION, offsetof(SynthGridConfig, text_gradient_direction)),
    EF_SPEC("grid-row-symbol", 0, EF_SYMBOL, offsetof(SynthGridConfig, grid_row_symbol)),
    EF_SPEC("grid-column-symbol", 0, EF_SYMBOL, offsetof(SynthGridConfig, grid_column_symbol)),
    {"text-generation-symbols", 0, EF_STRING_LIST, offsetof(SynthGridConfig, text_generation_symbols), NULL},
    EF_SPEC("max-active-blocks", 0, EF_RATIO_POS, offsetof(SynthGridConfig, max_active_blocks)),
};

const EffectEntry synthgrid_entry = {
    "synthgrid",
    synthgrid_specs,
    sizeof(synthgrid_specs) / sizeof(synthgrid_specs[0]),
    sizeof(SynthGridConfig),
    synthgrid_config_defaults,
    synthgrid_free_config,
    synthgrid_make,
};
