#include "effects/beams.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/cell_groups.h"
#include "engine/group_clock.h"
#include "engine/terminal.h"
#include "utils/graphics.h"
#include "utils/strtab.h"

typedef enum {
    DIR_ROW,
    DIR_COLUMN,
} BeamDirection;

typedef enum {
    BEAMS_BEAMS,
    BEAMS_FINAL_WIPE,
    BEAMS_COMPLETE,
} BeamsPhase;

typedef struct {
    CharId *items;
    size_t len;
} BeamsIdVec;

typedef struct {
    BeamsIdVec characters;
    BeamDirection direction;
    double speed;
    double next_character_counter;
    size_t head;  // the next character to light; those before it are done
} BeamGroup;

#define OFF_SCREEN SIZE_MAX

// The cells lit on one frame by beams of one direction, or by the wipe.
typedef struct {
    size_t first;
    size_t end;
    GroupClock clock;
    uint32_t serial;
} BeamBurst;

typedef struct {
    GroupRun run;
    Frame timing[11];  // all fades have ten steps plus the initial colour
    uint32_t *lit;  // the bursts' cells, one burst after another
    size_t lit_len;
    BeamBurst *bursts;
    size_t bursts_len;
    size_t bursts_done;
} BeamScene;

// A row or column of cells in the order its beam crosses them.
typedef struct {
    size_t cell;  // the next one to light
    ptrdiff_t step;
    size_t left;
    BeamDirection direction;
    double speed;
    double next_character_counter;
} BeamLine;

typedef struct {
    BeamsConfig config;
    // Characters lit on the same frame by the same kind of beam play the same
    // timing, so one clock drives them and the cells are painted directly. A
    // later beam takes a cell over by leaving its serial in it.
    bool shared;
    size_t *spots;      // by cell, row by row from the bottom left of the canvas
    LookRuns fades[2];  // dimming and brightening, in identical cell order
    uint32_t *offsets;
    uint32_t *played_by;  // by cell: the serial of the burst it is playing, or 0
    BeamScene scenes[3];
    uint32_t serial;
    size_t playing;   // cells with a burst
    BeamLine *lines;
    size_t lines_len;
    size_t lines_head;
    BeamLine *crossing;
    size_t crossing_len;
    BeamGroup *pending_groups;
    size_t pending_len;
    size_t pending_cap;
    BeamGroup *active_groups;
    size_t active_len;
    size_t active_cap;
    ColorPair *final_colors;
    bool *final_present;
    size_t map_len;
    BeamsIdVec *final_wipe_groups;
    size_t final_wipe_len;
    size_t final_wipe_head;
    size_t final_wipe_cap;
    FrameMemo *looks[3];  // per scene: the frames of a symbol in a final colour
    int64_t delay;
    BeamsPhase phase;
} Beams;

// A character's scenes, in the order they are created.
enum { SCENE_ROW, SCENE_COLUMN, SCENE_BRIGHTEN };
static const char *const scene_names[3] = {"beam_row", "beam_column", "brighten"};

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

void beams_config_defaults(void *cfg_ptr) {
    BeamsConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    push_symbol_default(&cfg->beam_row_symbols, "▂");
    push_symbol_default(&cfg->beam_row_symbols, "▁");
    push_symbol_default(&cfg->beam_row_symbols, "_");
    push_symbol_default(&cfg->beam_column_symbols, "▌");
    push_symbol_default(&cfg->beam_column_symbols, "▍");
    push_symbol_default(&cfg->beam_column_symbols, "▎");
    push_symbol_default(&cfg->beam_column_symbols, "▏");
    cfg->beam_delay = 6;
    cfg->beam_row_speed_range.start = 15;
    cfg->beam_row_speed_range.end = 60;
    cfg->beam_column_speed_range.start = 9;
    cfg->beam_column_speed_range.end = 15;
    push_color_default(&cfg->beam_gradient_stops, "ffffff");
    push_color_default(&cfg->beam_gradient_stops, "00D1FF");
    push_color_default(&cfg->beam_gradient_stops, "8A008A");
    push_int_default(&cfg->beam_gradient_steps, 2);
    push_int_default(&cfg->beam_gradient_steps, 6);
    cfg->beam_gradient_frames = 2;
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "ffffff");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_frames = 4;
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
    cfg->final_wipe_speed = 3;
}

void beams_free_config(void *cfg_ptr) {
    BeamsConfig *cfg = cfg_ptr;
    free(cfg->beam_row_symbols.items);
    free(cfg->beam_column_symbols.items);
    free(cfg->beam_gradient_stops.items);
    free(cfg->beam_gradient_steps.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static void group_free(BeamGroup *g) {
    free(g->characters.items);
    g->characters.items = NULL;
    g->characters.len = 0;
}

static void groups_free(BeamGroup *groups, size_t len) {
    for (size_t i = 0; i < len; i++) {
        group_free(&groups[i]);
    }
    free(groups);
}

static void groupvec_push(BeamGroup **arr, size_t *len, size_t *cap, BeamGroup g) {
    if (*len == *cap) {
        size_t next = *cap ? *cap * 2 : 8;
        BeamGroup *grown = realloc(*arr, next * sizeof(BeamGroup));
        if (!grown) {
            return;
        }
        *arr = grown;
        *cap = next;
    }
    (*arr)[(*len)++] = g;
}

static BeamGroup groupvec_remove0(BeamGroup *arr, size_t *len) {
    BeamGroup first = arr[0];
    for (size_t i = 1; i < *len; i++) {
        arr[i - 1] = arr[i];
    }
    (*len)--;
    return first;
}

static void idvec_reverse(CharId *items, size_t len) {
    for (size_t i = 0; i < len / 2; i++) {
        CharId tmp = items[i];
        items[i] = items[len - 1 - i];
        items[len - 1 - i] = tmp;
    }
}

static BeamGroup beams_make_group(EngineCtx *ctx, const BeamsConfig *cfg, BeamsIdVec chars, BeamDirection direction) {
    IntRange range = direction == DIR_ROW ? cfg->beam_row_speed_range : cfg->beam_column_speed_range;
    double speed = (double)rng_randint(&ctx->rng, range.start, range.end) * 0.1;
    for (size_t i = 1; i < chars.len; i++) {
        CharId key = chars.items[i];
        int64_t kk = direction == DIR_ROW ? ctx->terminal.arena.items[key].input_coord.column
                                          : ctx->terminal.arena.items[key].input_coord.row;
        size_t j = i;
        while (j > 0) {
            CharId prev = chars.items[j - 1];
            int64_t pk = direction == DIR_ROW ? ctx->terminal.arena.items[prev].input_coord.column
                                              : ctx->terminal.arena.items[prev].input_coord.row;
            if (pk <= kk) {
                break;
            }
            chars.items[j] = prev;
            j--;
        }
        chars.items[j] = key;
    }
    if (rng_choice_index(&ctx->rng, 2) == 0) {
        idvec_reverse(chars.items, chars.len);
    }
    BeamGroup g;
    g.characters = chars;
    g.direction = direction;
    g.speed = speed;
    g.next_character_counter = 0.0;
    g.head = 0;
    return g;
}

static bool beams_get_next_character(EngineCtx *ctx, Effect *self, BeamGroup *group, CharId *out) {
    group->next_character_counter -= 1.0;
    CharId next = group->characters.items[group->head++];

    Scene *active = ctx->terminal.arena.items[next].animation.active_scene_ref;
    bool return_value;
    if (active) {
        scene_reset(active);
        return_value = false;
    } else {
        terminal_set_character_visibility(&ctx->terminal, next, true);
        return_value = true;
    }
    engine_activate_scene_slot(ctx, self, next, group->direction == DIR_ROW ? SCENE_ROW : SCENE_COLUMN);
    if (out) {
        *out = next;
    }
    return return_value;
}

static int gradient_pair(Color a, Color b, int64_t steps, Gradient *out) {
    Color stops[2] = {a, b};
    return gradient_with_steps(stops, 2, steps, false, out);
}

static int beam_shades(const void *source, size_t index, Gradient *out) {
    const Gradient *final = source;
    Color color;
    if (index == final->len) color_from_hex("#000000", &color);
    else color = final->spectrum[index];
    return gradient_pair(color, color_adjust_brightness(&color, 0.3), 10, out);
}

static int beam_bright(const void *source, size_t index, Gradient *out) {
    const Gradient *final = source;
    Color color;
    if (index == final->len) color_from_hex("#000000", &color);
    else color = final->spectrum[index];
    return gradient_pair(color_adjust_brightness(&color, 0.3), color, 10, out);
}

// Resolves every look. Returns 1 when the characters have to play their own
// scenes after all; nothing was drawn from the generator by then.
static int beams_build_looks(Beams *st, EngineCtx *ctx, const CharId *characters, size_t n,
                             TextGradient *mapping, const Gradient *beam_gradient) {
    const BeamsConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;
    if (!n || !cells_wear_looks(t) || cfg->final_gradient_frames > INT64_MAX / 11) return 1;
    size_t width = (size_t)t->canvas.right;
    size_t count = width * (size_t)t->canvas.top;
    st->spots = calloc(count, sizeof(size_t));
    st->played_by = calloc(count, sizeof(uint32_t));
    st->offsets = calloc(count, sizeof(uint32_t));
    if (!st->spots || !st->played_by || !st->offsets) return -1;
    const Gradient *final = mapping->gradient;
    if (group_runs_init(&st->fades[0], t, 11, final->len + 1, beam_shades, final) ||
        group_runs_init(&st->fades[1], t, 11, final->len + 1, beam_bright, final)) return -1;
    EffectCharacter *first = &t->arena.items[characters[0]];
    for (size_t k = 0; k < 3; k++) {
        BeamScene *s = &st->scenes[k];
        for (size_t j = 0; j < 11; j++) s->timing[j].duration = k == SCENE_BRIGHTEN ? cfg->final_gradient_frames : 2;
        s->run.own = s->timing;
        s->run.own_len = 11;
        if (k == SCENE_BRIGHTEN) continue;
        const StringList *symbols = k == SCENE_ROW ? &cfg->beam_row_symbols : &cfg->beam_column_symbols;
        const char *name = animation_new_scene(&first->animation, false, false, SYNC_DISTANCE, false, (Easing){0},
                                               scene_names[k], false);
        Scene *scene = name ? (Scene *)om_get(&first->animation.scenes, name) : NULL;
        if (!scene || scene_apply_gradient_to_symbols(scene, (const char *const *)symbols->items, symbols->len,
                                                      cfg->beam_gradient_frames, beam_gradient, NULL)) return -1;
        FrameRun beam = scene_frame_run(scene);
        if (!group_looks_resolved(beam.frames, beam.len)) return 1;
        s->run.common = beam.frames;
        s->run.common_len = beam.len;
    }
    for (size_t i = 0; i < n; i++) {
        EffectCharacter *ch = &t->arena.items[characters[i]];
        Coord at = ch->input_coord;
        size_t index = ch->is_fill_character ? final->len : text_gradient_at(mapping, at);
        if (index == SIZE_MAX) return 1;
        size_t cell = (size_t)(at.row - 1) * width + (size_t)(at.column - 1);
        for (size_t k = 0; k < 2; k++) {
            if (group_runs_get(&st->fades[k], ch->animation.input_symbol, index, 0, &st->offsets[cell])) return -1;
        }
        size_t row;
        size_t column;
        bool seen = terminal_cell_at(t, at, &row, &column);
        st->spots[cell] = seen ? row * (size_t)t->visible_right + column : OFF_SCREEN;
    }
    return 0;
}

static BeamLine beams_make_line(EngineCtx *ctx, const BeamsConfig *cfg, size_t first, size_t step, size_t len,
                                BeamDirection direction) {
    IntRange range = direction == DIR_ROW ? cfg->beam_row_speed_range : cfg->beam_column_speed_range;
    BeamLine line = {.cell = first, .step = (ptrdiff_t)step, .left = len, .direction = direction};
    line.speed = (double)rng_randint(&ctx->rng, range.start, range.end) * 0.1;
    if (rng_choice_index(&ctx->rng, 2) == 0) {
        line.cell += (len - 1) * step;
        line.step = -line.step;
    }
    return line;
}

static int beams_build_shared(Beams *st, EngineCtx *ctx) {
    size_t width = (size_t)ctx->terminal.canvas.right;
    size_t height = (size_t)ctx->terminal.canvas.top;
    for (size_t k = 0; k < 3; k++) {
        st->scenes[k].lit = malloc(width * height * sizeof(uint32_t));
        st->scenes[k].bursts = malloc(width * height * sizeof(BeamBurst));  // each has a cell
        if (!st->scenes[k].lit || !st->scenes[k].bursts) return -1;
    }
    st->lines = malloc((width + height) * sizeof(BeamLine));
    st->crossing = malloc((width + height) * sizeof(BeamLine));
    if (!st->lines || !st->crossing) return -1;
    for (size_t row = height; row-- > 0;) {
        st->lines[st->lines_len++] = beams_make_line(ctx, &st->config, row * width, 1, width, DIR_ROW);
    }
    for (size_t column = 0; column < width; column++) {
        st->lines[st->lines_len++] = beams_make_line(ctx, &st->config, column, width, height, DIR_COLUMN);
    }
    rng_shuffle(&ctx->rng, st->lines, st->lines_len, sizeof(BeamLine));
    terminal_take_grid(&ctx->terminal);
    ctx->terminal.sparse = true;
    st->shared = true;
    return 0;
}

static int beams_build(Effect *self, EngineCtx *ctx) {
    Beams *st = self->state;
    BeamsConfig *cfg = &st->config;
    int rc = 0;

    CharIdGrouping wipe = terminal_get_characters_grouped(&ctx->terminal, character_filter_default(),
                                                          CG_DIAGONAL_TOP_LEFT_TO_BOTTOM_RIGHT);
    st->final_wipe_cap = wipe.len;
    st->final_wipe_len = wipe.len;
    st->final_wipe_groups = calloc(wipe.len ? wipe.len : 1, sizeof(BeamsIdVec));
    for (size_t i = 0; i < wipe.len; i++) {
        st->final_wipe_groups[i].items = wipe.buckets[i].items;
        st->final_wipe_groups[i].len = wipe.buckets[i].len;
    }
    free(wipe.buckets);

    Gradient final_gradient;
    memset(&final_gradient, 0, sizeof(final_gradient));
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len,
                     cfg->final_gradient_steps.items, cfg->final_gradient_steps.len, false, false,
                     &final_gradient) != 0) {
        return -1;
    }
    TextGradient mapping;
    if (text_gradient_init(&mapping, &final_gradient, &ctx->terminal.canvas, cfg->final_gradient_direction)) {
        gradient_free(&final_gradient);
        return -1;
    }

    Gradient beam_gradient;
    memset(&beam_gradient, 0, sizeof(beam_gradient));
    if (gradient_new(cfg->beam_gradient_stops.items, cfg->beam_gradient_stops.len, cfg->beam_gradient_steps.items,
                     cfg->beam_gradient_steps.len, false, false, &beam_gradient) != 0) {
        text_gradient_free(&mapping);
        gradient_free(&final_gradient);
        return -1;
    }

    for (size_t k = 0; k < 3; k++) {
        st->looks[k] = framemo_new();
    }
    CharacterFilter all_chars = {true, true, true, false};

    size_t characters_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, all_chars,
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &characters_len);
    rc = beams_build_looks(st, ctx, characters, characters_len, &mapping, &beam_gradient);
    if (rc != 1) {
        free(characters);
        text_gradient_free(&mapping);
        gradient_free(&beam_gradient);
        gradient_free(&final_gradient);
        return rc == 0 ? beams_build_shared(st, ctx) : rc;
    }
    rc = 0;
    // The looks are built again, by the characters that wear them.
    for (size_t k = 0; k < 3; k++) {
        framemo_free(st->looks[k]);
        st->looks[k] = framemo_new();
    }

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    st->map_len = ctx->terminal.arena.len;
    st->final_colors = calloc(st->map_len ? st->map_len : 1, sizeof(ColorPair));
    st->final_present = calloc(st->map_len ? st->map_len : 1, sizeof(bool));
    for (size_t i = 0; i < characters_len; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        ColorPair fp;
        memset(&fp, 0, sizeof(fp));
        if (ch->is_fill_character) {
            Color black;
            color_from_hex("#000000", &black);
            fp.has_fg = true;
            fp.fg = black;
        } else if (dynamic) {
            fp.has_fg = ch->animation.has_input_fg;
            fp.fg = ch->animation.input_fg_color;
            fp.has_bg = ch->animation.has_input_bg;
            fp.bg = ch->animation.input_bg_color;
        } else {
            size_t index = text_gradient_at(&mapping, ch->input_coord);
            fp.has_fg = true;
            if (index != SIZE_MAX) {
                fp.fg = final_gradient.spectrum[index];
            }
        }
        if ((size_t)id < st->map_len) {
            st->final_colors[id] = fp;
            st->final_present[id] = true;
        }
    }

    BeamGroup *groups = NULL;
    size_t groups_len = 0;
    size_t groups_cap = 0;

    CharIdGrouping rows = terminal_get_characters_grouped(&ctx->terminal, all_chars, CG_ROW_TOP_TO_BOTTOM);
    for (size_t i = 0; i < rows.len; i++) {
        BeamsIdVec v;
        v.items = rows.buckets[i].items;
        v.len = rows.buckets[i].len;
        groupvec_push(&groups, &groups_len, &groups_cap, beams_make_group(ctx, cfg, v, DIR_ROW));
    }
    free(rows.buckets);

    CharIdGrouping columns = terminal_get_characters_grouped(&ctx->terminal, all_chars, CG_COLUMN_LEFT_TO_RIGHT);
    for (size_t i = 0; i < columns.len; i++) {
        BeamsIdVec v;
        v.items = columns.buckets[i].items;
        v.len = columns.buckets[i].len;
        groupvec_push(&groups, &groups_len, &groups_cap, beams_make_group(ctx, cfg, v, DIR_COLUMN));
    }
    free(columns.buckets);

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    // Scene by scene and in slot order, so the scenes a beam or the wipe plays
    // at the same time sit next to each other.
    for (size_t k = 0; k < 3; k++) {
        for (size_t slot = 0; slot < st->map_len; slot++) {
            if (st->final_present[slot]) {
                EffectCharacter *ch = &ctx->terminal.arena.items[slot];
                animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, scene_names[k],
                                    ch->uses_input_preexisting_colors);
            }
        }
    }
    FrameRun beams[2];  // the two beams themselves, the same for every character
    memset(beams, 0, sizeof(beams));
    // In reading order: once the visual pool is full it matters which looks came
    // first.
    for (size_t i = 0; i < characters_len && rc == 0; i++) {
        CharId id = characters[i];
        if (st->final_present[id]) {
            EffectCharacter *ch = &ctx->terminal.arena.items[id];
            const char *input_symbol = ch->input_symbol;
            Scene *scenes[3];
            for (size_t k = 0; k < 3; k++) {
                scenes[k] = (Scene *)om_value_at(&ch->animation.scenes, k);
            }
            Scene *row_scene = scenes[SCENE_ROW];
            Scene *col_scene = scenes[SCENE_COLUMN];
            Scene *brighten_scene = scenes[SCENE_BRIGHTEN];
            ColorPair char_colors = st->final_colors[id];
            bool shared = char_colors.has_fg && !char_colors.has_bg && scene_looks_shared(row_scene);
            if (shared && framemo_get(st->looks[SCENE_BRIGHTEN], input_symbol, char_colors.fg)) {
                for (size_t k = 0; k < 3 && rc == 0; k++) {
                    rc = scene_set_frame_run(scenes[k], *framemo_get_run(st->looks[k], input_symbol, char_colors.fg));
                }
                continue;
            }
            if (shared && beams[0].len) {
                rc = scene_set_frame_run(row_scene, beams[0]);
                if (rc == 0) rc = scene_set_frame_run(col_scene, beams[1]);
            } else {
            if (scene_apply_gradient_to_symbols(row_scene, (const char *const *)cfg->beam_row_symbols.items,
                                                cfg->beam_row_symbols.len, cfg->beam_gradient_frames,
                                                &beam_gradient, NULL) != 0) {
                rc = -1;
            }
            if (rc == 0 &&
                scene_apply_gradient_to_symbols(col_scene, (const char *const *)cfg->beam_column_symbols.items,
                                                cfg->beam_column_symbols.len, cfg->beam_gradient_frames,
                                                &beam_gradient, NULL) != 0) {
                rc = -1;
            }
            if (rc == 0 && shared) {
                beams[0] = scene_frame_run(row_scene);
                beams[1] = scene_frame_run(col_scene);
            }
            }

            Gradient fg_fade;
            Gradient bg_fade;
            Gradient fg_bright;
            Gradient bg_bright;
            bool has_fg_fade = false;
            bool has_bg_fade = false;
            bool has_fg_bright = false;
            bool has_bg_bright = false;
            if (rc == 0 && char_colors.has_fg) {
                Color faded = color_adjust_brightness(&char_colors.fg, 0.3);
                if (gradient_pair(char_colors.fg, faded, 10, &fg_fade) != 0) {
                    rc = -1;
                } else {
                    has_fg_fade = true;
                }
                if (rc == 0) {
                    if (gradient_pair(faded, char_colors.fg, 10, &fg_bright) != 0) {
                        rc = -1;
                    } else {
                        has_fg_bright = true;
                    }
                }
            }
            if (rc == 0 && char_colors.has_bg) {
                Color faded = color_adjust_brightness(&char_colors.bg, 0.3);
                if (gradient_pair(char_colors.bg, faded, 10, &bg_fade) != 0) {
                    rc = -1;
                } else {
                    has_bg_fade = true;
                }
                if (rc == 0) {
                    if (gradient_pair(faded, char_colors.bg, 10, &bg_bright) != 0) {
                        rc = -1;
                    } else {
                        has_bg_bright = true;
                    }
                }
            }

            if (rc == 0) {
                if (has_fg_fade || has_bg_fade) {
                    const char *syms[1] = {input_symbol};
                    if (scene_apply_gradient_to_symbols(row_scene, syms, 1, 2,
                                                        has_fg_fade ? &fg_fade : NULL,
                                                        has_bg_fade ? &bg_fade : NULL) != 0) {
                        rc = -1;
                    }
                    if (rc == 0) {
                        if (scene_apply_gradient_to_symbols(col_scene, syms, 1, 2,
                                                            has_fg_fade ? &fg_fade : NULL,
                                                            has_bg_fade ? &bg_fade : NULL) != 0) {
                            rc = -1;
                        }
                    }
                } else {
                    VisualParams vp;
                    memset(&vp, 0, sizeof(vp));
                    vp.has_colors = true;
                    if (scene_add_frame(row_scene, input_symbol, 2, &vp) != 0) {
                        rc = -1;
                    }
                    if (rc == 0) {
                        if (scene_add_frame(col_scene, input_symbol, 2, &vp) != 0) {
                            rc = -1;
                        }
                    }
                }
            }

            if (rc == 0) {
                if (has_fg_bright || has_bg_bright) {
                    const char *syms[1] = {input_symbol};
                    if (scene_apply_gradient_to_symbols(brighten_scene, syms, 1, cfg->final_gradient_frames,
                                                        has_fg_bright ? &fg_bright : NULL,
                                                        has_bg_bright ? &bg_bright : NULL) != 0) {
                        rc = -1;
                    }
                } else {
                    VisualParams vp;
                    memset(&vp, 0, sizeof(vp));
                    vp.has_colors = true;
                    if (scene_add_frame(brighten_scene, input_symbol, cfg->final_gradient_frames, &vp) != 0) {
                        rc = -1;
                    }
                }
            }

            if (rc == 0 && shared) {
                for (size_t k = 0; k < 3 && rc == 0; k++) {
                    rc = framemo_put(st->looks[k], input_symbol, char_colors.fg, scenes[k]);
                }
            }

            if (has_fg_fade) {
                gradient_free(&fg_fade);
            }
            if (has_bg_fade) {
                gradient_free(&bg_fade);
            }
            if (has_fg_bright) {
                gradient_free(&fg_bright);
            }
            if (has_bg_bright) {
                gradient_free(&bg_bright);
            }
        }
    }

    free(characters);
    text_gradient_free(&mapping);
    gradient_free(&beam_gradient);
    gradient_free(&final_gradient);

    if (rc != 0) {
        groups_free(groups, groups_len);
        return -1;
    }

    st->pending_groups = groups;
    st->pending_len = groups_len;
    st->pending_cap = groups_cap;
    rng_shuffle(&ctx->rng, st->pending_groups, st->pending_len, sizeof(BeamGroup));
    return 0;
}

// Starts a burst for the cells lit since the last one.
static void beams_start_burst(Beams *st, size_t kind) {
    BeamScene *scene = &st->scenes[kind];
    size_t first = scene->bursts_len ? scene->bursts[scene->bursts_len - 1].end : 0;
    if (scene->lit_len > first) {
        scene->bursts[scene->bursts_len++] =
            (BeamBurst){.first = first, .end = scene->lit_len, .serial = st->serial + (uint32_t)kind};
    }
}

static void beams_light(Beams *st, size_t kind, size_t at) {
    BeamScene *scene = &st->scenes[kind];
    st->playing += st->played_by[at] == 0;
    st->played_by[at] = st->serial + (uint32_t)kind;
    scene->lit[scene->lit_len++] = (uint32_t)at;
}

static void beams_play(Beams *st, Terminal *t, size_t kind) {
    BeamScene *scene = &st->scenes[kind];
    for (size_t b = scene->bursts_done; b < scene->bursts_len; b++) {
        BeamBurst *burst = &scene->bursts[b];
        unsigned what = group_clock_tick(&burst->clock, &scene->run);
        const uint32_t *end = scene->lit + burst->end;
        if (what & GROUP_SHOW) {
            bool common = burst->clock.shown <= scene->run.common_len;
            VisualHandle look = common ? group_clock_look(&burst->clock, &scene->run, NULL) : 0;
            size_t at = burst->clock.shown - 1 - (common ? 0 : scene->run.common_len);
            // Kept in locals: the looks written could alias any of these.
            const uint32_t *played_by = st->played_by;
            const size_t *spots = st->spots;
            const VisualHandle *own = st->fades[kind == SCENE_BRIGHTEN].looks;
            const uint32_t *offsets = st->offsets;
            uint32_t serial = burst->serial;
            for (const uint32_t *cell = scene->lit + burst->first; cell < end; cell++) {
                size_t spot = spots[*cell];
                if (played_by[*cell] != serial || spot == OFF_SCREEN) continue;
                if (!common) look = own[offsets[*cell] + at];
                terminal_paint_cell(t, spot, look);
            }
        }
        if (!(what & GROUP_DONE)) continue;
        for (const uint32_t *cell = scene->lit + burst->first; cell < end; cell++) {
            if (st->played_by[*cell] != burst->serial) continue;
            st->played_by[*cell] = 0;
            st->playing--;
        }
        // Bursts of a kind take equally long, so they end in order.
        scene->bursts_done++;
    }
}

static const char *beams_next_shared(Beams *st, EngineCtx *ctx) {
    const BeamsConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;
    if (st->phase == BEAMS_COMPLETE && !st->playing) {
        return NULL;
    }
    st->serial += 3;  // one a kind, and never 0
    if (st->phase == BEAMS_BEAMS) {
        if (st->delay == 0) {
            if (st->lines_head < st->lines_len) {
                int64_t n = rng_randint(&ctx->rng, 1, 5);
                for (; n > 0 && st->lines_head < st->lines_len; n--) {
                    st->crossing[st->crossing_len++] = st->lines[st->lines_head++];
                }
            }
            st->delay = cfg->beam_delay;
        } else {
            st->delay -= 1;
        }
        size_t keep = 0;
        for (size_t i = 0; i < st->crossing_len; i++) {
            BeamLine line = st->crossing[i];
            line.next_character_counter += line.speed;
            int64_t count = (int64_t)line.next_character_counter;
            if (count > 1) {
                for (; count > 0 && line.left; count--) {
                    line.next_character_counter -= 1.0;
                    beams_light(st, line.direction == DIR_ROW ? SCENE_ROW : SCENE_COLUMN, line.cell);
                    line.cell = (size_t)((ptrdiff_t)line.cell + line.step);
                    line.left--;
                }
            }
            if (line.left) st->crossing[keep++] = line;
        }
        st->crossing_len = keep;
        beams_start_burst(st, SCENE_ROW);
        beams_start_burst(st, SCENE_COLUMN);
        if (st->lines_head == st->lines_len && !keep && !st->playing) {
            st->phase = BEAMS_FINAL_WIPE;
        }
    } else if (st->phase == BEAMS_FINAL_WIPE) {
        if (st->final_wipe_head == st->final_wipe_len) {
            st->phase = BEAMS_COMPLETE;
        }
        size_t width = (size_t)t->canvas.right;
        for (int64_t i = 0; i < cfg->final_wipe_speed && st->final_wipe_head < st->final_wipe_len; i++) {
            BeamsIdVec group = st->final_wipe_groups[st->final_wipe_head++];
            for (size_t j = 0; j < group.len; j++) {
                Coord at = t->arena.items[group.items[j]].input_coord;
                beams_light(st, SCENE_BRIGHTEN, (size_t)(at.row - 1) * width + (size_t)(at.column - 1));
            }
            free(group.items);
        }
        beams_start_burst(st, SCENE_BRIGHTEN);
    }
    for (size_t k = 0; k < 3; k++) {
        beams_play(st, t, k);
    }
    return engine_frame(ctx);
}

static const char *beams_next_frame(Effect *self, EngineCtx *ctx) {
    Beams *st = self->state;
    if (st->shared) {
        return beams_next_shared(st, ctx);
    }
    BeamsConfig *cfg = &st->config;
    if (st->phase != BEAMS_COMPLETE || !ac_is_empty(&ctx->active_characters)) {
        switch (st->phase) {
            case BEAMS_BEAMS:
                if (st->delay == 0) {
                    if (st->pending_len > 0) {
                        int64_t n = rng_randint(&ctx->rng, 1, 5);
                        for (int64_t i = 0; i < n; i++) {
                            if (st->pending_len > 0) {
                                BeamGroup g = groupvec_remove0(st->pending_groups, &st->pending_len);
                                groupvec_push(&st->active_groups, &st->active_len, &st->active_cap, g);
                            }
                        }
                    }
                    st->delay = cfg->beam_delay;
                } else {
                    st->delay -= 1;
                }
                {
                    BeamGroup *active = st->active_groups;
                    size_t alen = st->active_len;
                    st->active_groups = NULL;
                    st->active_len = 0;
                    st->active_cap = 0;
                    for (size_t gi = 0; gi < alen; gi++) {
                        BeamGroup *group = &active[gi];
                        group->next_character_counter += group->speed;
                        int64_t count = (int64_t)group->next_character_counter;
                        if (count > 1) {
                            for (int64_t c = 0; c < count; c++) {
                                if (group->head < group->characters.len) {
                                    CharId next;
                                    if (beams_get_next_character(ctx, self, group, &next)) {
                                        ac_insert(&ctx->active_characters, next);
                                    }
                                }
                            }
                        }
                    }
                    size_t keep = 0;
                    for (size_t gi = 0; gi < alen; gi++) {
                        if (active[gi].head < active[gi].characters.len) {
                            if (keep != gi) {
                                active[keep] = active[gi];
                            }
                            keep++;
                        } else {
                            group_free(&active[gi]);
                        }
                    }
                    st->active_groups = active;
                    st->active_len = keep;
                    st->active_cap = alen;
                }
                if (st->pending_len == 0 && st->active_len == 0 && ac_is_empty(&ctx->active_characters)) {
                    st->phase = BEAMS_FINAL_WIPE;
                }
                break;
            case BEAMS_FINAL_WIPE:
                if (st->final_wipe_head < st->final_wipe_len) {
                    for (int64_t i = 0; i < cfg->final_wipe_speed; i++) {
                        if (st->final_wipe_head == st->final_wipe_len) {
                            break;
                        }
                        BeamsIdVec next_group = st->final_wipe_groups[st->final_wipe_head++];
                        for (size_t j = 0; j < next_group.len; j++) {
                            CharId id = next_group.items[j];
                            engine_activate_scene_slot(ctx, self, id, SCENE_BRIGHTEN);
                            terminal_set_character_visibility(&ctx->terminal, id, true);
                            ac_insert(&ctx->active_characters, id);
                        }
                        free(next_group.items);
                    }
                } else {
                    st->phase = BEAMS_COMPLETE;
                }
                break;
            case BEAMS_COMPLETE:
                break;
        }
        engine_update(ctx, self);
        return engine_frame(ctx);
    }
    return NULL;
}

static void beams_destroy(Effect *self) {
    Beams *st = self->state;
    if (!st) {
        return;
    }
    groups_free(st->pending_groups, st->pending_len);
    groups_free(st->active_groups, st->active_len);
    for (size_t i = st->final_wipe_head; i < st->final_wipe_len; i++) {
        free(st->final_wipe_groups[i].items);
    }
    free(st->final_wipe_groups);
    free(st->final_colors);
    free(st->final_present);
    for (size_t k = 0; k < 3; k++) {
        framemo_free(st->looks[k]);

        free(st->scenes[k].lit);
        free(st->scenes[k].bursts);
    }
    free(st->spots);
    free(st->played_by);
    free(st->offsets);
    group_runs_free(&st->fades[0]);
    group_runs_free(&st->fades[1]);
    free(st->lines);
    free(st->crossing);
    free(st);
    free(self);
}

static const EffectOps BEAMS_OPS = {beams_build, beams_next_frame, beams_destroy, NULL};

Effect *beams_make(const void *cfg) {
    Beams *st = calloc(1, sizeof(Beams));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const BeamsConfig *)cfg;
    st->phase = BEAMS_BEAMS;
    effect->ops = &BEAMS_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec beams_specs[] = {
    {"beam-row-symbols", 0, EF_STRING_LIST, offsetof(BeamsConfig, beam_row_symbols), NULL},
    {"beam-column-symbols", 0, EF_STRING_LIST, offsetof(BeamsConfig, beam_column_symbols), NULL},
    EF_SPEC("beam-delay", 0, EF_POS_INT, offsetof(BeamsConfig, beam_delay)),
    EF_SPEC("beam-row-speed-range", 0, EF_INT_RANGE, offsetof(BeamsConfig, beam_row_speed_range)),
    EF_SPEC("beam-column-speed-range", 0, EF_INT_RANGE, offsetof(BeamsConfig, beam_column_speed_range)),
    EF_SPEC("beam-gradient-stops", 0, EF_COLOR_LIST, offsetof(BeamsConfig, beam_gradient_stops)),
    EF_SPEC("beam-gradient-steps", 0, EF_INT_LIST, offsetof(BeamsConfig, beam_gradient_steps)),
    EF_SPEC("beam-gradient-frames", 0, EF_POS_INT, offsetof(BeamsConfig, beam_gradient_frames)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(BeamsConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(BeamsConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-frames", 0, EF_POS_INT, offsetof(BeamsConfig, final_gradient_frames)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(BeamsConfig, final_gradient_direction)),
    EF_SPEC("final-wipe-speed", 0, EF_POS_INT, offsetof(BeamsConfig, final_wipe_speed)),
};

const EffectEntry beams_entry = {
    "beams",
    beams_specs,
    sizeof(beams_specs) / sizeof(beams_specs[0]),
    sizeof(BeamsConfig),
    beams_config_defaults,
    beams_free_config,
    beams_make,
};
