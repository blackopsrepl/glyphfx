#include "effects/sweep.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/cell_groups.h"
#include "engine/ctx.h"
#include "engine/terminal.h"
#include "utils/graphics.h"
#include "utils/sequence_easer.h"
#include "utils/strtab.h"

typedef struct {
    SweepConfig config;
    Color *dynamic_palette;
    size_t dynamic_palette_len;
    bool complete;
    bool first_phase;
    SequenceEaser easer;
    bool has_easer;
    CharIdGrouping groups_first;
    CharIdGrouping groups_second;
    // The cells are painted from the looks drawn for them at build, and no
    // character runs through the engine.
    bool painted;
    CellGroups sweeps[2];
    size_t sweep_len;      // looks in one sweep: the symbols, then the character
    VisualHandle *looks;   // by cell: both sweeps
    uint8_t *second;       // by cell: its second sweep has started
    uint64_t *started[2];  // by group: its first tick, 0 before it
    size_t oldest[2];      // the first group still playing
    size_t reached;        // groups the easer has started
    uint64_t now;
    uint64_t last;         // the tick the last started group ends on
} Sweep;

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

void sweep_config_defaults(void *cfg_ptr) {
    SweepConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    push_symbol_default(&cfg->sweep_symbols, "█");
    push_symbol_default(&cfg->sweep_symbols, "▓");
    push_symbol_default(&cfg->sweep_symbols, "▒");
    push_symbol_default(&cfg->sweep_symbols, "░");
    cfg->first_sweep_direction = CG_COLUMN_RIGHT_TO_LEFT;
    cfg->second_sweep_direction = CG_COLUMN_LEFT_TO_RIGHT;
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "ffffff");
    push_int_default(&cfg->final_gradient_steps, 8);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void sweep_free_config(void *cfg_ptr) {
    SweepConfig *cfg = cfg_ptr;
    free(cfg->sweep_symbols.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

#define SWEEP_DURATION 5

typedef struct {
    const Gradient *final_gradient;
    Color gray;
    Color fill;
} SweepEnds;

// What a character shows itself: gray after the first sweep, its final colour
// after the second. Fills have the position after the spectrum.
static int sweep_ends(const void *from, size_t color, Gradient *out) {
    const SweepEnds *s = from;
    out->len = 2;
    out->spectrum = malloc(2 * sizeof(Color));
    if (!out->spectrum) return -1;
    out->spectrum[0] = s->gray;
    out->spectrum[1] = color < s->final_gradient->len ? s->final_gradient->spectrum[color] : s->fill;
    return 0;
}

// Each symbol in a random colour. Looks are made when first drawn.
static void sweep_draw(EngineCtx *ctx, const SymbolId *symbols, size_t n_symbols, const Color *colors,
                       size_t n_colors, VisualHandle *table, VisualHandle *out) {
    for (size_t k = 0; k < n_symbols; k++) {
        size_t color = rng_choice_index(&ctx->rng, n_colors);
        VisualHandle *look = &table[k * n_colors + color];
        if (!*look) *look = cell_look(&ctx->terminal, symbols[k], &colors[color]);
        out[k] = *look;
    }
}

static int sweep_build_painted(Sweep *st, EngineCtx *ctx, const Gradient *final_gradient, const Color *grays,
                               size_t n_grays) {
    SweepConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;
    st->painted = true;
    size_t n_symbols = cfg->sweep_symbols.len;
    st->sweep_len = n_symbols + 1;
    size_t n = (size_t)t->canvas.top * (size_t)t->canvas.right;
    size_t stride = st->sweep_len * 2;
    SweepEnds from = {.final_gradient = final_gradient};
    color_from_hex("#808080", &from.gray);
    color_from_hex("000000", &from.fill);
    TextGradient colors;
    LookRuns ends;
    int rc = text_gradient_init(&colors, final_gradient, &t->canvas, cfg->final_gradient_direction);
    if (group_runs_init(&ends, t, 2, final_gradient->len + 1, sweep_ends, &from) != 0) rc = -1;
    SymbolId *symbols = strtab_handles(cfg->sweep_symbols.items, n_symbols);
    VisualHandle *gray_looks = calloc(n_symbols * n_grays + 1, sizeof(VisualHandle));
    VisualHandle *final_looks = calloc(n_symbols * final_gradient->len + 1, sizeof(VisualHandle));
    Coord *coords = malloc((n + 1) * sizeof(Coord));
    uint32_t *at = malloc((n + 1) * sizeof(uint32_t));
    st->looks = malloc((n * stride + 1) * sizeof(VisualHandle));
    st->second = calloc(n + 1, 1);
    if (!symbols || !gray_looks || !final_looks || !coords || !at || !st->looks || !st->second) rc = -1;
    size_t i = 0;
    for (int64_t row = t->canvas.top; row >= 1 && rc == 0; row--) {
        for (int64_t column = 1; column <= t->canvas.right && rc == 0; column++, i++) {
            coords[i] = coord_new(column, row);
            at[i] = (uint32_t)i;
            // Every canvas cell has an input or a fill character.
            const EffectCharacter *ch = &t->arena.items[terminal_get_character_by_input_coord(t, coords[i])];
            VisualHandle *first = st->looks + i * stride;
            VisualHandle *second = first + st->sweep_len;
            sweep_draw(ctx, symbols, n_symbols, grays, n_grays, gray_looks, first);
            sweep_draw(ctx, symbols, n_symbols, final_gradient->spectrum, final_gradient->len, final_looks, second);
            size_t color = ch->is_fill_character ? final_gradient->len : text_gradient_at(&colors, coords[i]);
            uint32_t own;
            rc = group_runs_get(&ends, ch->animation.input_symbol, color, ch->animation.current_visual, &own);
            if (rc != 0) break;
            first[n_symbols] = ends.looks[own];
            second[n_symbols] = ends.looks[own + 1];
            // A look that could not be made leaves the one before it.
            if (!first[0]) first[0] = ch->animation.current_visual;
        }
    }
    const CharacterGroup directions[2] = {cfg->first_sweep_direction, cfg->second_sweep_direction};
    for (int s = 0; s < 2 && rc == 0; s++) {
        rc = cell_groups_init(&st->sweeps[s], t, coords, at, n, directions[s]);
        st->started[s] = calloc(st->sweeps[s].len + 1, sizeof(uint64_t));
        if (!st->started[s]) rc = -1;
    }
    easing_tracker_init(&st->easer.tracker, easing_named(EASE_IN_OUT_CIRC), 100, true);
    st->first_phase = true;
    if (rc == 0) terminal_take_grid(t);
    text_gradient_free(&colors);
    group_runs_free(&ends);
    free(symbols);
    free(gray_looks);
    free(final_looks);
    free(coords);
    free(at);
    return rc;
}

// Shows the groups of one sweep whose look changes on this tick.
static void sweep_paint(Sweep *st, Terminal *t, int sweep) {
    const CellGroups *groups = &st->sweeps[sweep];
    const uint64_t *started = st->started[sweep];
    const uint64_t life = (uint64_t)(st->sweep_len - 1) * SWEEP_DURATION + 1;
    size_t stride = st->sweep_len * 2;
    for (size_t g = st->oldest[sweep]; g < groups->len && started[g]; g++) {
        uint64_t age = st->now - started[g];
        if (age >= life) {
            st->oldest[sweep] = g + 1;
            continue;
        }
        if (age % SWEEP_DURATION != 0) continue;
        const VisualHandle *looks = st->looks + (size_t)sweep * st->sweep_len + (size_t)(age / SWEEP_DURATION);
        const PaintCell *end = cell_groups_end(groups, g);
        for (const PaintCell *cell = cell_groups_begin(groups, g); cell < end; cell++) {
            if (sweep == 1 && age == 0) st->second[cell->at] = 1;
            VisualHandle look = looks[cell->at * stride];
            // The second sweep takes a cell over even while the first is on it.
            if (look && (sweep == 1 || !st->second[cell->at])) terminal_paint(t, cell->row, cell->column, look);
        }
    }
}

static const char *sweep_next_painted(Sweep *st, EngineCtx *ctx) {
    if (st->complete && st->now >= st->last) {
        return NULL;
    }
    st->now++;
    int sweep = st->first_phase ? 0 : 1;
    size_t reached = eased_groups(&st->easer.tracker, st->sweeps[sweep].len);
    for (; st->reached < reached; st->reached++) {
        st->started[sweep][st->reached] = st->now;
        st->last = st->now + (uint64_t)(st->sweep_len - 1) * SWEEP_DURATION;
    }
    if (easing_tracker_is_complete(&st->easer.tracker)) {
        if (st->first_phase) {
            easing_tracker_reset(&st->easer.tracker);
            st->reached = 0;
            st->first_phase = false;
        } else {
            st->complete = true;
        }
    }
    sweep_paint(st, &ctx->terminal, 0);
    sweep_paint(st, &ctx->terminal, 1);
    return engine_frame(ctx);
}

// One frame per sweep symbol, each in a random colour of the table.
static int sweep_add_looks(EngineCtx *ctx, Scene *scene, LookTable *table, size_t n_symbols) {
    for (size_t at = 0; at < n_symbols;) {
        Frame frames[32];
        size_t n = 0;
        for (; n < 32 && at < n_symbols; n++, at++) {
            size_t color = rng_choice_index(&ctx->rng, table->n_colors);
            frames[n] = (Frame){.visual = look_table_get(table, scene, at, color), .duration = 5};
        }
        if (scene_add_frames(scene, frames, n, (int64_t)n * 5) != 0) return -1;
    }
    return 0;
}

static int sweep_build(Effect *self, EngineCtx *ctx) {
    Sweep *st = self->state;
    SweepConfig *cfg = &st->config;

    Gradient final_fg_gradient;
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len,
                     cfg->final_gradient_steps.items, cfg->final_gradient_steps.len, false, false,
                     &final_fg_gradient) != 0) {
        return -1;
    }
    const char *shade_hex[5] = {"A0A0A0", "808080", "404040", "202020", "101010"};
    Color shades_of_gray[5];
    for (size_t i = 0; i < 5; i++) {
        color_from_hex(shade_hex[i], &shades_of_gray[i]);
    }

    if (cells_wear_looks(&ctx->terminal)) {
        int built = sweep_build_painted(st, ctx, &final_fg_gradient, shades_of_gray, 5);
        gradient_free(&final_fg_gradient);
        return built;
    }
    CoordColorMap mapping;
    if (gradient_build_coordinate_color_mapping(&final_fg_gradient, ctx->terminal.canvas.text_bottom,
                                                ctx->terminal.canvas.text_top, ctx->terminal.canvas.text_left,
                                                ctx->terminal.canvas.text_right,
                                                cfg->final_gradient_direction, &mapping) != 0) {
        gradient_free(&final_fg_gradient);
        return -1;
    }

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    int rc = 0;

    if (dynamic) {
        size_t n = 0;
        CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                     CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);
        st->dynamic_palette = malloc((n ? n : 1) * 2 * sizeof(Color));
        for (size_t i = 0; i < n; i++) {
            EffectCharacter *ch = &ctx->terminal.arena.items[characters[i]];
            if (ch->animation.has_input_fg) {
                st->dynamic_palette[st->dynamic_palette_len++] = ch->animation.input_fg_color;
            }
            if (ch->animation.has_input_bg) {
                st->dynamic_palette[st->dynamic_palette_len++] = ch->animation.input_bg_color;
            }
        }
        free(characters);
        if (st->dynamic_palette_len == 0) {
            free(st->dynamic_palette);
            st->dynamic_palette = malloc(final_fg_gradient.len * sizeof(Color));
            memcpy(st->dynamic_palette, final_fg_gradient.spectrum, final_fg_gradient.len * sizeof(Color));
            st->dynamic_palette_len = final_fg_gradient.len;
        }
    }

    CharacterFilter fills_filter;
    fills_filter.input_chars = true;
    fills_filter.inner_fill_chars = true;
    fills_filter.outer_fill_chars = true;
    fills_filter.added_chars = false;

    size_t n = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, fills_filter,
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    size_t n_symbols = cfg->sweep_symbols.len;
    LookTable grays;
    LookTable finals;
    if (look_table_init(&grays, cfg->sweep_symbols.items, n_symbols, shades_of_gray, 5) != 0) rc = -1;
    if (look_table_init(&finals, cfg->sweep_symbols.items, n_symbols, final_fg_gradient.spectrum,
                        final_fg_gradient.len) != 0) rc = -1;
    Color gray808080;
    color_from_hex("#808080", &gray808080);
    for (size_t i = 0; i < n && rc == 0; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        bool is_fill = ch->is_fill_character;
        bool has_input_fg = ch->animation.has_input_fg;
        Color input_fg = ch->animation.input_fg_color;
        bool has_input_bg = ch->animation.has_input_bg;
        Color input_bg = ch->animation.input_bg_color;
        Coord input_coord = ch->input_coord;
        bool uses_pre = ch->uses_input_preexisting_colors;
        const char *input_symbol = ch->input_symbol;

        ColorPair char_final;
        memset(&char_final, 0, sizeof(char_final));
        if (!is_fill) {
            if (dynamic) {
                char_final.has_fg = has_input_fg;
                char_final.fg = input_fg;
                char_final.has_bg = has_input_bg;
                char_final.bg = input_bg;
            } else {
                const Color *mapped = coordcolormap_get(&mapping, input_coord);
                char_final.has_fg = true;
                if (mapped) {
                    char_final.fg = *mapped;
                }
            }
        }

        animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, "initial_sweep", uses_pre);
        Scene *scene = (Scene *)om_get(&ch->animation.scenes, "initial_sweep");
        bool shared = scene_looks_shared(scene);
        if (shared) {
            rc = sweep_add_looks(ctx, scene, &grays, n_symbols);
        }
        for (size_t j = shared ? n_symbols : 0; j < cfg->sweep_symbols.len; j++) {
            Color color = shades_of_gray[rng_choice_index(&ctx->rng, 5)];
            VisualParams vp;
            memset(&vp, 0, sizeof(vp));
            vp.has_colors = true;
            vp.colors.has_fg = true;
            vp.colors.fg = color;
            if (scene_add_frame(scene, cfg->sweep_symbols.items[j], 5, &vp) != 0) {
                rc = -1;
                break;
            }
        }
        if (rc == 0) {
            Color gray = gray808080;
            VisualParams vp;
            memset(&vp, 0, sizeof(vp));
            vp.has_colors = true;
            vp.colors.has_fg = true;
            vp.colors.fg = gray;
            if (scene_add_frame(scene, input_symbol, 1, &vp) != 0) {
                rc = -1;
            }
        }

        if (rc == 0) {
            ch = &ctx->terminal.arena.items[id];
            animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, "second_sweep", uses_pre);
            scene = (Scene *)om_get(&ch->animation.scenes, "second_sweep");
            bool drawn = shared && !dynamic;
            if (drawn) {
                rc = sweep_add_looks(ctx, scene, &finals, n_symbols);
            }
            for (size_t j = drawn ? n_symbols : 0; j < cfg->sweep_symbols.len; j++) {
                Color color;
                if (dynamic) {
                    size_t k = rng_choice_index(&ctx->rng, st->dynamic_palette_len);
                    color = st->dynamic_palette[k];
                } else {
                    size_t k = rng_choice_index(&ctx->rng, final_fg_gradient.len);
                    color = final_fg_gradient.spectrum[k];
                }
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                vp.colors.has_fg = true;
                vp.colors.fg = color;
                if (scene_add_frame(scene, cfg->sweep_symbols.items[j], 5, &vp) != 0) {
                    rc = -1;
                    break;
                }
            }
            if (rc == 0) {
                ColorPair sweep_final;
                memset(&sweep_final, 0, sizeof(sweep_final));
                if (!is_fill) {
                    sweep_final = char_final;
                } else if (!dynamic) {
                    Color black;
                    color_from_hex("000000", &black);
                    sweep_final.has_fg = true;
                    sweep_final.fg = black;
                }
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                vp.colors = sweep_final;
                if (scene_add_frame(scene, input_symbol, 1, &vp) != 0) {
                    rc = -1;
                }
            }
        }
    }
    look_table_free(&grays);
    look_table_free(&finals);
    free(characters);

    if (rc == 0) {
        st->groups_first =
            terminal_get_characters_grouped(&ctx->terminal, fills_filter, cfg->first_sweep_direction);
        sequence_easer_init(&st->easer, st->groups_first.buckets, st->groups_first.len,
                            easing_named(EASE_IN_OUT_CIRC), 100);
        st->has_easer = true;
        st->groups_second =
            terminal_get_characters_grouped(&ctx->terminal, fills_filter, cfg->second_sweep_direction);
        st->first_phase = true;
    }

    coordcolormap_free(&mapping);
    gradient_free(&final_fg_gradient);
    return rc;
}

static const char *sweep_next_frame(Effect *self, EngineCtx *ctx) {
    Sweep *st = self->state;
    if (st->painted) {
        return sweep_next_painted(st, ctx);
    }
    if (!ac_is_empty(&ctx->active_characters) || !st->complete) {
        SequenceStep step = sequence_easer_step(&st->easer);
        for (size_t g = 0; g < step.added_len; g++) {
            for (size_t k = 0; k < step.added[g].len; k++) {
                CharId id = step.added[g].items[k];
                if (st->first_phase) {
                    terminal_set_character_visibility(&ctx->terminal, id, true);
                }
                engine_activate_scene(ctx, self, id, st->first_phase ? "initial_sweep" : "second_sweep");
            }
            for (size_t k = 0; k < step.added[g].len; k++) {
                ac_insert(&ctx->active_characters, step.added[g].items[k]);
            }
        }
        bool easer_complete = sequence_easer_is_complete(&st->easer);
        if (easer_complete && st->first_phase) {
            st->easer.sequence = st->groups_second.buckets;
            st->easer.len = st->groups_second.len;
            sequence_easer_reset(&st->easer);
            st->first_phase = false;
        } else if (easer_complete && !st->first_phase) {
            st->complete = true;
        }
        engine_update(ctx, self);
        return engine_frame(ctx);
    }
    return NULL;
}

static void sweep_destroy(Effect *self) {
    Sweep *st = self->state;
    if (!st) {
        return;
    }
    charidgrouping_free(&st->groups_first);
    charidgrouping_free(&st->groups_second);
    free(st->dynamic_palette);
    for (int s = 0; s < 2; s++) {
        cell_groups_free(&st->sweeps[s]);
        free(st->started[s]);
    }
    free(st->looks);
    free(st->second);
    free(st);
    free(self);
}

static const EffectOps SWEEP_OPS = {sweep_build, sweep_next_frame, sweep_destroy, NULL};

Effect *sweep_make(const void *cfg) {
    Sweep *st = calloc(1, sizeof(Sweep));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const SweepConfig *)cfg;
    effect->ops = &SWEEP_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec sweep_specs[] = {
    {"sweep-symbols", 0, EF_STRING_LIST, offsetof(SweepConfig, sweep_symbols), NULL},
    EF_SPEC("first-sweep-direction", 0, EF_CHAR_GROUP, offsetof(SweepConfig, first_sweep_direction)),
    EF_SPEC("second-sweep-direction", 0, EF_CHAR_GROUP, offsetof(SweepConfig, second_sweep_direction)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(SweepConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(SweepConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(SweepConfig, final_gradient_direction)),
};

const EffectEntry sweep_entry = {
    "sweep",
    sweep_specs,
    sizeof(sweep_specs) / sizeof(sweep_specs[0]),
    sizeof(SweepConfig),
    sweep_config_defaults,
    sweep_free_config,
    sweep_make,
};
