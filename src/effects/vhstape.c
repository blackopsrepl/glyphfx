// vhstape, ported from the reference effects/vhstape.rs.
//
// The inner VHSTapeIterator.Line class is the `VhsLine` struct; lines live in
// an array indexed the way upstream's `lines` dict keys 0..n-1 order them. The
// wave/glitch line lists hold indices (upstream holds Line objects compared by
// identity). The glitch budget counts frames, not clock reads.
#include "effects/vhstape.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/motion.h"
#include "engine/paint_path.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/graphics.h"
#include "utils/ordmap.h"
#include "utils/pycompat.h"
#include "utils/strtab.h"

typedef struct {
    CharId *characters;
    size_t len;
} VhsLine;

typedef enum {
    VHS_GLITCHING,
    VHS_NOISE,
    VHS_REDRAW,
    VHS_COMPLETE,
} VhsPhase;

#define SNOW_FRAMES 25
#define FINAL_SNOW_FRAMES 30
#define SNOW_DURATION 2
#define SNOW_TICKS (SNOW_FRAMES * SNOW_DURATION + 1)  // the last one shows the character
#define FINAL_SNOW_TICKS (FINAL_SNOW_FRAMES * SNOW_DURATION)
#define BLOCK_TICKS 6  // the final redraw's block, before the character

// A character without the engine: what its path and scene would be at. It only
// ever moves along its row.
typedef struct {
    int32_t home;
    int32_t column;
    int32_t from, to;
    int32_t step, max_steps;
    int32_t hold;           // ticks left at the end of the path
    int32_t restore_speed;  // as 40 / speed, which is what is drawn
    int8_t path;            // PATH_ constant, or -1
    int8_t scene;           // SCENE_ constant, or -1
    bool live;              // it is in the engine's active set
    // Ticks these have played: another scene can interrupt them, and they then
    // carry on from there.
    uint8_t snow, final_snow, redraw;
    uint32_t glitch;        // its symbol's first look in TapePaint.glitch
    VisualHandle look;
    VisualHandle base, final;
} TapeChar;

typedef struct {
    size_t first;     // its characters, in painter order
    size_t moving;    // those on a path
    size_t live;
    int64_t hold_time;
    int32_t offset;   // how far a glitch takes it
    int64_t row;      // on the screen, or -1
    bool changed;
} TapeLine;

typedef struct {
    TapeChar *chars;
    TapeLine *lines;
    size_t live;
    uint16_t *snow;  // per character: its snow, then its final snow, as looks of snow_looks
    VisualHandle *snow_looks;
    VisualHandle *glitch;  // per symbol: its looks in the glitch colours
    size_t glitch_len, glitch_cap;
    size_t glitch_colors;
    VisualHandle block;
    int32_t left;  // canvas column of the first cell of a row
    int32_t first_column, end_column;  // the cells that can be seen
    VisualHandle *cells;
} TapePaint;

typedef struct {
    VhsTapeConfig config;
    TapePaint *painted;  // NULL when every character runs in the engine
    VhsLine *lines;
    size_t lines_len;
    bool has_active_glitch_wave_top;
    int64_t active_glitch_wave_top;
    size_t *active_glitch_wave_lines;
    size_t active_glitch_wave_len;
    size_t active_glitch_wave_cap;
    size_t *active_glitch_lines;
    size_t active_glitch_len;
    size_t active_glitch_cap;
    ColorPair *character_stable_color_map;
    ColorPair *character_final_color_map;
    size_t map_len;
    int64_t glitching_steps_elapsed;
    VhsPhase phase;
    size_t *to_redraw;
    size_t to_redraw_len;
    bool redrawing;
    LookTable snow;
    FrameMemo *rgb[2];  // the forward and backward glitch frames per symbol
} VhsTape;

// A character's paths and scenes, in the order vhs_build_line_effects creates
// them.
enum { PATH_GLITCH, PATH_RESTORE, PATH_WAVE_MID, PATH_WAVE_END };
enum { SCENE_BASE, SCENE_RGB_FWD, SCENE_RGB_BWD, SCENE_SNOW, SCENE_FINAL_SNOW, SCENE_FINAL_REDRAW };

static Path *vhs_path(EngineCtx *ctx, CharId id, size_t slot) {
    const OrdMap *paths = &ctx->terminal.arena.items[id].motion.paths;
    return slot < om_len(paths) ? (Path *)om_value_at(paths, slot) : NULL;
}

// --- the same without characters in the engine ---

static void tape_free(TapePaint *p) {
    if (!p) return;
    free(p->chars);
    free(p->lines);
    free(p->snow);
    free(p->snow_looks);
    free(p->glitch);
    free(p->cells);
    free(p);
}

static VisualHandle tape_glitch_look(const TapePaint *p, const TapeChar *c, size_t k) {
    return p->glitch[c->glitch + (c->scene == SCENE_RGB_BWD ? p->glitch_colors - 1 - k : k)];
}

static void tape_activate_path(TapeLine *line, TapeChar *c, int8_t path, int32_t to, double speed) {
    if (c->path < 0) line->moving++;
    c->path = path;
    c->from = c->column;
    c->to = to;
    c->step = 0;
    c->max_steps = (int32_t)py_round_half_even((double)abs(to - c->from) / speed);
    c->hold = path == PATH_GLITCH ? (int32_t)line->hold_time : 0;
}

static void tape_activate_scene(const TapePaint *p, TapeLine *line, size_t i, int8_t scene) {
    TapeChar *c = &p->chars[i];
    const uint16_t *snow = p->snow + i * (SNOW_FRAMES + FINAL_SNOW_FRAMES);
    c->scene = scene;
    line->changed = true;
    switch (scene) {
        case SCENE_SNOW:
            c->look = c->snow < SNOW_TICKS - 1 ? p->snow_looks[snow[c->snow / SNOW_DURATION]] : c->base;
            break;
        case SCENE_FINAL_SNOW:
            c->look = p->snow_looks[snow[SNOW_FRAMES + c->final_snow / SNOW_DURATION]];
            break;
        case SCENE_FINAL_REDRAW:
            c->look = c->redraw < BLOCK_TICKS ? p->block : c->final;
            break;
        case SCENE_BASE:
            c->look = c->base;
            break;
        default:
            c->look = tape_glitch_look(p, c, 0);
            break;
    }
}

// Any path but the glitch, whose speed is drawn with it.
static void tape_play_path(const TapePaint *p, TapeLine *line, size_t i, int8_t path) {
    TapeChar *c = &p->chars[i];
    if (path == PATH_RESTORE) {
        tape_activate_path(line, c, path, c->home, 40.0 / (double)c->restore_speed);
        tape_activate_scene(p, line, i, SCENE_RGB_BWD);
    } else {
        tape_activate_path(line, c, path, c->home + (path == PATH_WAVE_MID ? 8 : 14), 2.0);
        tape_activate_scene(p, line, i, SCENE_RGB_FWD);
    }
}

static void tape_glitch(const TapePaint *p, TapeLine *line, size_t i, double speed) {
    TapeChar *c = &p->chars[i];
    tape_activate_path(line, c, PATH_GLITCH, c->home + line->offset, speed);
    tape_activate_scene(p, line, i, SCENE_RGB_FWD);
}

static void tape_move(const TapePaint *p, TapeLine *line, size_t i) {
    TapeChar *c = &p->chars[i];
    int32_t column = c->to;
    if (c->step < c->max_steps) {
        // The engine's arithmetic: the distance travelled, then its share of the way.
        double length = (double)abs(c->to - c->from);
        double t = (double)++c->step / (double)c->max_steps * length / length;
        column = paint_between((double)c->from, (double)c->to, t < 1.0 ? t : 1.0);
    }
    if (column != c->column) {
        c->column = column;
        line->changed = true;
    }
    if (c->step != c->max_steps) return;
    if (c->hold) {
        c->hold--;
        return;
    }
    line->moving--;
    bool glitched = c->path == PATH_GLITCH;
    c->path = -1;
    if (glitched) tape_play_path(p, line, i, PATH_RESTORE);
}

// A tick of the scene: it shows a look, and may end.
static VisualHandle tape_animate(const TapePaint *p, size_t i) {
    TapeChar *c = &p->chars[i];
    const uint16_t *snow = p->snow + i * (SNOW_FRAMES + FINAL_SNOW_FRAMES);
    VisualHandle look;
    switch (c->scene) {
        case SCENE_BASE:
            c->scene = -1;
            return c->base;
        case SCENE_RGB_FWD:
        case SCENE_RGB_BWD: {
            // These follow the path, and end with it.
            const int64_t last = (int64_t)p->glitch_colors - 1;
            if (c->path < 0) {
                look = tape_glitch_look(p, c, (size_t)last);
                bool back = c->scene == SCENE_RGB_BWD;
                c->scene = back ? SCENE_BASE : -1;
                return back ? c->base : look;
            }
            double ratio = (double)(c->step > 1 ? c->step : 1) / (double)(c->max_steps > 1 ? c->max_steps : 1);
            int32_t k = paint_round((double)last * ratio);
            return tape_glitch_look(p, c, (size_t)k);
        }
        case SCENE_SNOW:
            look = c->snow < SNOW_TICKS - 1 ? p->snow_looks[snow[c->snow / SNOW_DURATION]] : c->base;
            if (++c->snow == SNOW_TICKS) {
                c->snow = 0;
                c->scene = -1;
            }
            return look;
        case SCENE_FINAL_SNOW:
            look = p->snow_looks[snow[SNOW_FRAMES + c->final_snow / SNOW_DURATION]];
            if (++c->final_snow == FINAL_SNOW_TICKS) {
                c->final_snow = 0;
                c->scene = -1;
            }
            return look;
        case SCENE_FINAL_REDRAW:
            look = c->redraw < BLOCK_TICKS ? p->block : c->final;
            if (++c->redraw == BLOCK_TICKS + 1) {
                c->redraw = 0;
                c->scene = -1;
            }
            return look;
        default:
            return c->look;
    }
}

static void tape_paint_line(const TapePaint *p, Terminal *t, const TapeLine *line, size_t len) {
    if (line->row < 0) return;
    memset(p->cells, 0, t->cache_width * sizeof(VisualHandle));
    const TapeChar *c = p->chars + line->first;
    for (const TapeChar *end = c + len; c < end; c++) {
        int32_t at = c->column - p->left;
        if (at >= p->first_column && at < p->end_column) p->cells[at] = c->look;
    }
    terminal_paint_row(t, (size_t)line->row, p->cells);
}

static void tape_update(const VhsTape *st, EngineCtx *ctx) {
    TapePaint *p = st->painted;
    for (size_t l = 0; l < st->lines_len; l++) {
        TapeLine *line = &p->lines[l];
        if (line->live) {
            size_t live = 0;
            for (size_t i = line->first; i < line->first + st->lines[l].len; i++) {
                TapeChar *c = &p->chars[i];
                if (!c->live) continue;
                if (c->path >= 0) tape_move(p, line, i);
                VisualHandle look = tape_animate(p, i);
                if (look != c->look) {
                    c->look = look;
                    line->changed = true;
                }
                c->live = c->path >= 0 || c->scene >= 0;
                live += c->live;
            }
            p->live -= line->live - live;
            line->live = live;
        }
        if (line->changed) {
            line->changed = false;
            tape_paint_line(p, &ctx->terminal, line, st->lines[l].len);
        }
    }
}

// Starts a scene for a whole line.
static void tape_line_scene(const VhsTape *st, size_t idx, int8_t scene) {
    TapeLine *line = &st->painted->lines[idx];
    for (size_t i = 0; i < st->lines[idx].len; i++) tape_activate_scene(st->painted, line, line->first + i, scene);
}

// --- lines, in the engine or painted ---

// Whether no character is active.
static bool vhs_at_rest(const VhsTape *st, const EngineCtx *ctx) {
    return st->painted ? st->painted->live == 0 : ac_is_empty(&ctx->active_characters);
}

// A glitching path plays its colour scene from the moment it starts.
static void vhs_play_path(Effect *self, EngineCtx *ctx, CharId id, size_t path) {
    engine_activate_path_slot(ctx, self, id, path);
    engine_activate_scene_slot(ctx, self, id, path == PATH_RESTORE ? SCENE_RGB_BWD : SCENE_RGB_FWD);
}

// Random snow: a symbol, then a colour, for two ticks each.
static int vhs_add_snow(VhsTape *st, EngineCtx *ctx, Scene *scene, const char *const *symbols, size_t count) {
    Frame frames[30];
    size_t n_colors = st->config.noise_colors.len;
    bool shared = scene_looks_shared(scene);
    for (size_t k = 0; k < count; k++) {
        size_t symbol = rng_choice_index(&ctx->rng, 4);
        size_t color = rng_choice_index(&ctx->rng, n_colors);
        if (shared) {
            frames[k] = (Frame){.visual = look_table_get(&st->snow, scene, symbol, color), .duration = 2};
            continue;
        }
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        vp.colors.has_fg = true;
        vp.colors.fg = st->config.noise_colors.items[color];
        if (scene_add_frame(scene, symbols[symbol], 2, &vp) != 0) return -1;
    }
    return shared ? scene_add_frames(scene, frames, count, (int64_t)count * 2) : 0;
}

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

static void idxvec_push(size_t **items, size_t *len, size_t *cap, size_t v) {
    if (*len == *cap) {
        size_t c = *cap ? *cap * 2 : 8;
        size_t *grown = realloc(*items, c * sizeof(size_t));
        if (!grown) {
            return;
        }
        *items = grown;
        *cap = c;
    }
    (*items)[(*len)++] = v;
}

static bool idxvec_contains(const size_t *items, size_t len, size_t v) {
    for (size_t i = 0; i < len; i++) {
        if (items[i] == v) {
            return true;
        }
    }
    return false;
}

static Easing no_ease(void) {
    Easing e;
    memset(&e, 0, sizeof(e));
    return e;
}

void vhstape_config_defaults(void *cfg_ptr) {
    VhsTapeConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    push_color_default(&cfg->glitch_line_colors, "ffffff");
    push_color_default(&cfg->glitch_line_colors, "ff0000");
    push_color_default(&cfg->glitch_line_colors, "00ff00");
    push_color_default(&cfg->glitch_line_colors, "0000ff");
    push_color_default(&cfg->glitch_line_colors, "ffffff");
    push_color_default(&cfg->glitch_wave_colors, "ffffff");
    push_color_default(&cfg->glitch_wave_colors, "ff0000");
    push_color_default(&cfg->glitch_wave_colors, "00ff00");
    push_color_default(&cfg->glitch_wave_colors, "0000ff");
    push_color_default(&cfg->glitch_wave_colors, "ffffff");
    push_color_default(&cfg->noise_colors, "1e1e1f");
    push_color_default(&cfg->noise_colors, "3c3b3d");
    push_color_default(&cfg->noise_colors, "6d6c70");
    push_color_default(&cfg->noise_colors, "a2a1a6");
    push_color_default(&cfg->noise_colors, "cbc9cf");
    push_color_default(&cfg->noise_colors, "ffffff");
    cfg->glitch_line_chance = 0.05;
    cfg->noise_chance = 0.004;
    cfg->total_glitch_time = 600;
    push_color_default(&cfg->final_gradient_stops, "ab48ff");
    push_color_default(&cfg->final_gradient_stops, "e7b2b2");
    push_color_default(&cfg->final_gradient_stops, "fffebd");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void vhstape_free_config(void *cfg_ptr) {
    VhsTapeConfig *cfg = cfg_ptr;
    free(cfg->glitch_line_colors.items);
    free(cfg->glitch_wave_colors.items);
    free(cfg->noise_colors.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

/// Line.line_movement_complete.
static bool vhs_line_movement_complete(VhsTape *st, EngineCtx *ctx, size_t idx) {
    if (st->painted) return st->painted->lines[idx].moving == 0;
    VhsLine *line = &st->lines[idx];
    for (size_t i = 0; i < line->len; i++) {
        if (!motion_movement_is_complete(&ctx->terminal.arena.items[line->characters[i]].motion)) {
            return false;
        }
    }
    return true;
}

/// VhsTape.insert_line_characters.
static void vhs_insert_line_characters(VhsTape *st, EngineCtx *ctx, size_t idx) {
    VhsLine *line = &st->lines[idx];
    if (st->painted) {
        TapeLine *painted = &st->painted->lines[idx];
        for (size_t i = 0; i < line->len; i++) st->painted->chars[painted->first + i].live = true;
        st->painted->live += line->len - painted->live;
        painted->live = line->len;
        return;
    }
    for (size_t i = 0; i < line->len; i++) {
        ac_insert(&ctx->active_characters, line->characters[i]);
    }
}

/// Line.snow.
static void vhs_line_snow(Effect *self, EngineCtx *ctx, size_t idx) {
    VhsTape *st = self->state;
    if (st->painted) {
        tape_line_scene(st, idx, SCENE_SNOW);
        return;
    }
    VhsLine *line = &st->lines[idx];
    for (size_t i = 0; i < line->len; i++) {
        engine_activate_scene_slot(ctx, self, line->characters[i], SCENE_SNOW);
    }
}

/// Line.set_hold_time.
static void vhs_line_set_hold_time(VhsTape *st, EngineCtx *ctx, size_t idx, int64_t hold_time) {
    if (st->painted) {
        st->painted->lines[idx].hold_time = hold_time;
        return;
    }
    VhsLine *line = &st->lines[idx];
    for (size_t i = 0; i < line->len; i++) {
        CharId id = line->characters[i];
        Path *p = vhs_path(ctx, id, PATH_GLITCH);
        if (p) {
            p->hold_time = hold_time;
        }
    }
}

/// Line.activate_path.
static void vhs_line_activate_path(Effect *self, EngineCtx *ctx, size_t idx, size_t path) {
    VhsTape *st = self->state;
    VhsLine *line = &st->lines[idx];
    if (st->painted) {
        TapeLine *painted = &st->painted->lines[idx];
        for (size_t i = 0; i < line->len; i++) tape_play_path(st->painted, painted, painted->first + i, (int8_t)path);
        return;
    }
    for (size_t i = 0; i < line->len; i++) {
        vhs_play_path(self, ctx, line->characters[i], path);
    }
}

/// Line.glitch.
static void vhs_line_glitch(Effect *self, EngineCtx *ctx, size_t idx, bool final_) {
    VhsTape *st = self->state;
    VhsLine *line = &st->lines[idx];
    if (st->painted) {
        TapeLine *painted = &st->painted->lines[idx];
        for (size_t i = painted->first; i < painted->first + line->len; i++) {
            TapeChar *c = &st->painted->chars[i];
            double speed = 40.0 / (double)rng_randint(&ctx->rng, 20, 40);
            c->restore_speed = (int32_t)rng_randint(&ctx->rng, 20, 40);
            tape_glitch(st->painted, painted, i, speed);
        }
        return;
    }
    for (size_t i = 0; i < line->len; i++) {
        CharId id = line->characters[i];
        if (final_) {
            Path *gp = vhs_path(ctx, id, PATH_GLITCH);
            if (gp) {
                gp->hold_time = 0;
            }
            Path *rp = vhs_path(ctx, id, PATH_RESTORE);
            if (rp) {
                rp->hold_time = 0;
            }
        }
        double glitch_speed = 40.0 / (double)rng_randint(&ctx->rng, 20, 40);
        double restore_speed = 40.0 / (double)rng_randint(&ctx->rng, 20, 40);
        Path *gp = vhs_path(ctx, id, PATH_GLITCH);
        if (gp) {
            gp->speed = glitch_speed;
        }
        Path *rp = vhs_path(ctx, id, PATH_RESTORE);
        if (rp) {
            rp->speed = restore_speed;
        }
        vhs_play_path(self, ctx, id, PATH_GLITCH);
    }
}

/// Line.restore.
static void vhs_line_restore(Effect *self, EngineCtx *ctx, size_t idx) {
    VhsTape *st = self->state;
    VhsLine *line = &st->lines[idx];
    if (st->painted) {
        TapeLine *painted = &st->painted->lines[idx];
        for (size_t i = painted->first; i < painted->first + line->len; i++) {
            st->painted->chars[i].restore_speed = (int32_t)rng_randint(&ctx->rng, 20, 40);
            tape_play_path(st->painted, painted, i, PATH_RESTORE);
        }
        return;
    }
    for (size_t i = 0; i < line->len; i++) {
        CharId id = line->characters[i];
        double restore_speed = 40.0 / (double)rng_randint(&ctx->rng, 20, 40);
        Path *rp = vhs_path(ctx, id, PATH_RESTORE);
        if (rp) {
            rp->speed = restore_speed;
        }
        vhs_play_path(self, ctx, id, PATH_RESTORE);
    }
}

/// Line.build_line_effects.
static int vhs_build_line_effects(Effect *self, EngineCtx *ctx, CharId *characters, size_t n) {
    VhsTape *st = self->state;
    VhsTapeConfig *cfg = &st->config;
    Color *glitch_line_colors = cfg->glitch_line_colors.items;
    size_t glitch_line_n = cfg->glitch_line_colors.len;
    Color *noise_colors = cfg->noise_colors.items;
    size_t noise_n = cfg->noise_colors.len;
    static const char *snow_chars[4] = {"#", "*", ".", ":"};

    int64_t offset = rng_randint(&ctx->rng, 4, 25);
    static const int64_t directions[2] = {-1, 1};
    int64_t direction = directions[rng_choice_index(&ctx->rng, 2)];
    int64_t hold_time = rng_randint(&ctx->rng, 1, 50);

    Easing ease = no_ease();
    Color no_color;
    memset(&no_color, 0, sizeof(no_color));
    if (!st->snow.looks && look_table_init(&st->snow, (char *const *)snow_chars, 4, noise_colors, noise_n) != 0) {
        return -1;
    }
    for (size_t way = 0; way < 2; way++) {
        if (!st->rgb[way] && !(st->rgb[way] = framemo_new())) {
            return -1;
        }
    }

    for (size_t ci = 0; ci < n; ci++) {
        CharId id = characters[ci];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        Coord input_coord = ch->input_coord;
        ColorPair stable_colors = st->character_stable_color_map[id];
        ColorPair final_colors = st->character_final_color_map[id];

        // make glitch and restore waypoints + glitch wave waypoints
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 2.0, false, ease, false, 0, hold_time, false,
                            "glitch", NULL) != 0) {
            return -1;
        }
        {
            Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, "glitch");
            Waypoint wp;
            memset(&wp, 0, sizeof(wp));
            (void)path_new_waypoint(p, coord_new(input_coord.column + offset * direction, input_coord.row), NULL, 0,
                                    "glitch", &wp);
            waypoint_free(&wp);
        }
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 2.0, false, ease, false, 0, 0, false, "restore",
                            NULL) != 0) {
            return -1;
        }
        {
            Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, "restore");
            Waypoint wp;
            memset(&wp, 0, sizeof(wp));
            (void)path_new_waypoint(p, input_coord, NULL, 0, "restore", &wp);
            waypoint_free(&wp);
        }
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 2.0, false, ease, false, 0, 0, false,
                            "glitch_wave_mid", NULL) != 0) {
            return -1;
        }
        {
            Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, "glitch_wave_mid");
            Waypoint wp;
            memset(&wp, 0, sizeof(wp));
            (void)path_new_waypoint(p, coord_new(input_coord.column + 8, input_coord.row), NULL, 0, "glitch_wave_mid",
                                    &wp);
            waypoint_free(&wp);
        }
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 2.0, false, ease, false, 0, 0, false,
                            "glitch_wave_end", NULL) != 0) {
            return -1;
        }
        {
            Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, "glitch_wave_end");
            Waypoint wp;
            memset(&wp, 0, sizeof(wp));
            (void)path_new_waypoint(p, coord_new(input_coord.column + 14, input_coord.row), NULL, 0, "glitch_wave_end",
                                    &wp);
            waypoint_free(&wp);
        }

        // make glitch scenes
        bool uses_pre = ctx->terminal.arena.items[id].uses_input_preexisting_colors;
        const char *input_symbol = ctx->terminal.arena.items[id].input_symbol;
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        vp.colors = stable_colors;

        animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE, false, ease,
                            "base", uses_pre);
        {
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "base");
            if (!scene || scene_add_frame(scene, input_symbol, 1, &vp) != 0) {
                return -1;
            }
        }
        animation_new_scene(&ctx->terminal.arena.items[id].animation, false, true, SYNC_STEP, false, ease,
                            "rgb_glitch_fwd", uses_pre);
        {
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "rgb_glitch_fwd");
            if (!scene) {
                return -1;
            }
            bool shared = scene_looks_shared(scene);
            const FrameRun *known = shared ? framemo_get_run(st->rgb[0], input_symbol, no_color) : NULL;
            if (known && scene_set_frame_run(scene, *known) != 0) {
                return -1;
            }
            for (size_t k = 0; !known && k < glitch_line_n; k++) {
                VisualParams fvp;
                memset(&fvp, 0, sizeof(fvp));
                fvp.has_colors = true;
                fvp.colors.has_fg = true;
                fvp.colors.fg = glitch_line_colors[k];
                if (scene_add_frame(scene, input_symbol, 1, &fvp) != 0) {
                    return -1;
                }
            }
            if (!known && shared && framemo_put(st->rgb[0], input_symbol, no_color, scene) != 0) {
                return -1;
            }
        }
        animation_new_scene(&ctx->terminal.arena.items[id].animation, false, true, SYNC_STEP, false, ease,
                            "rgb_glitch_bwd", uses_pre);
        {
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "rgb_glitch_bwd");
            if (!scene) {
                return -1;
            }
            bool shared = scene_looks_shared(scene);
            const FrameRun *known = shared ? framemo_get_run(st->rgb[1], input_symbol, no_color) : NULL;
            if (known && scene_set_frame_run(scene, *known) != 0) {
                return -1;
            }
            for (size_t k = glitch_line_n; !known && k > 0; k--) {
                VisualParams fvp;
                memset(&fvp, 0, sizeof(fvp));
                fvp.has_colors = true;
                fvp.colors.has_fg = true;
                fvp.colors.fg = glitch_line_colors[k - 1];
                if (scene_add_frame(scene, input_symbol, 1, &fvp) != 0) {
                    return -1;
                }
            }
            if (!known && shared && framemo_put(st->rgb[1], input_symbol, no_color, scene) != 0) {
                return -1;
            }
        }
        animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE, false, ease,
                            "snow", uses_pre);
        {
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "snow");
            if (!scene) {
                return -1;
            }
            if (vhs_add_snow(st, ctx, scene, snow_chars, 25) != 0) {
                return -1;
            }
            if (scene_add_frame(scene, input_symbol, 1, &vp) != 0) {
                return -1;
            }
        }
        animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE, false, ease,
                            "final_snow", uses_pre);
        animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE, false, ease,
                            "final_redraw", uses_pre);
        {
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "final_redraw");
            if (!scene) {
                return -1;
            }
            VisualParams wvp;
            memset(&wvp, 0, sizeof(wvp));
            wvp.has_colors = true;
            wvp.colors.has_fg = true;
            color_from_hex("ffffff", &wvp.colors.fg);
            if (scene_add_frame(scene, "█", 6, &wvp) != 0) {
                return -1;
            }
            VisualParams fvp;
            memset(&fvp, 0, sizeof(fvp));
            fvp.has_colors = true;
            fvp.colors = final_colors;
            if (scene_add_frame(scene, input_symbol, 1, &fvp) != 0) {
                return -1;
            }
        }
        {
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "final_snow");
            if (!scene) {
                return -1;
            }
            if (vhs_add_snow(st, ctx, scene, snow_chars, 30) != 0) {
                return -1;
            }
        }

        // register events
        CallerKey caller;
        EventAction action;
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_PATH;
        caller.id = "glitch";
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_ACTIVATE_PATH;
        action.has_id = true;
        action.id = "restore";
        if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
            return -1;
        }
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_PATH;
        caller.id = "glitch";
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_ACTIVATE_SCENE;
        action.has_id = true;
        action.id = "rgb_glitch_bwd";
        if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
            return -1;
        }
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_SCENE;
        caller.id = "rgb_glitch_bwd";
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_ACTIVATE_SCENE;
        action.has_id = true;
        action.id = "base";
        if (engine_register_event(ctx, id, EVENT_SCENE_COMPLETE, &caller, &action) != 0) {
            return -1;
        }
    }
    return 0;
}

/// VHSTapeIterator.glitch_wave.
static void vhs_glitch_wave(Effect *self, EngineCtx *ctx) {
    VhsTape *st = self->state;
    if (!st->has_active_glitch_wave_top || st->active_glitch_wave_top == 0) {
        if (ctx->terminal.canvas.text_height >= 3) {
            int64_t lower = 3;
            int64_t half = py_round_half_even((double)ctx->terminal.canvas.text_height * 0.5);
            if (half > lower) {
                lower = half;
            }
            int64_t pick =
                rng_randint(&ctx->rng, lower, ctx->terminal.canvas.text_height);
            st->active_glitch_wave_top = ctx->terminal.canvas.text_bottom + pick;
            st->has_active_glitch_wave_top = true;
        } else {
            return;
        }
    }

    bool all_complete = true;
    for (size_t i = 0; i < st->active_glitch_wave_len; i++) {
        if (!vhs_line_movement_complete(st, ctx, st->active_glitch_wave_lines[i])) {
            all_complete = false;
            break;
        }
    }
    if (!all_complete) {
        return;
    }

    if (st->active_glitch_wave_len > 0) {
        bool should_move = rng_random(&ctx->rng) < 0.3;
        int64_t wave_top_delta = 0;
        if (should_move) {
            wave_top_delta = rng_random(&ctx->rng) < 0.3 ? 1 : -1;
        }
        int64_t top = st->active_glitch_wave_top + wave_top_delta;
        int64_t clamped = top < ctx->terminal.canvas.text_top ? top : ctx->terminal.canvas.text_top;
        if (clamped < 2) {
            clamped = 2;
        }
        st->active_glitch_wave_top = clamped;
    }

    int64_t wave_top = st->active_glitch_wave_top;
    size_t *new_wave_lines = NULL;
    size_t new_wave_len = 0;
    size_t new_wave_cap = 0;
    for (int64_t line_index = wave_top - 2; line_index <= wave_top; line_index++) {
        int64_t adjusted_line_index = line_index - (ctx->terminal.canvas.text_bottom - 1);
        if (adjusted_line_index >= 0 && (size_t)adjusted_line_index < st->lines_len) {
            idxvec_push(&new_wave_lines, &new_wave_len, &new_wave_cap, (size_t)adjusted_line_index);
        }
    }

    size_t *old_wave_lines = st->active_glitch_wave_lines;
    size_t old_wave_len = st->active_glitch_wave_len;
    for (size_t i = 0; i < old_wave_len; i++) {
        size_t idx = old_wave_lines[i];
        if (!idxvec_contains(new_wave_lines, new_wave_len, idx)) {
            vhs_line_restore(self, ctx, idx);
            vhs_insert_line_characters(st, ctx, idx);
        }
    }
    free(old_wave_lines);
    st->active_glitch_wave_lines = new_wave_lines;
    st->active_glitch_wave_len = new_wave_len;
    st->active_glitch_wave_cap = new_wave_cap;

    if (wave_top < ctx->terminal.canvas.text_bottom + 2) {
        size_t *wave_lines = st->active_glitch_wave_lines;
        size_t wave_lines_len = st->active_glitch_wave_len;
        st->active_glitch_wave_lines = NULL;
        st->active_glitch_wave_len = 0;
        st->active_glitch_wave_cap = 0;
        for (size_t i = 0; i < wave_lines_len; i++) {
            vhs_line_restore(self, ctx, wave_lines[i]);
            vhs_insert_line_characters(st, ctx, wave_lines[i]);
        }
        free(wave_lines);
        st->has_active_glitch_wave_top = false;
        st->active_glitch_wave_top = 0;
    } else {
        static const size_t wave_paths[3] = {PATH_WAVE_MID, PATH_WAVE_END, PATH_WAVE_MID};
        size_t count = st->active_glitch_wave_len < 3 ? st->active_glitch_wave_len : 3;
        for (size_t i = 0; i < count; i++) {
            size_t idx = st->active_glitch_wave_lines[i];
            vhs_line_activate_path(self, ctx, idx, wave_paths[i]);
            vhs_insert_line_characters(st, ctx, idx);
        }
    }
}

// The colours a character settles in, while glitching and in the end.
static void vhs_colors(const EffectCharacter *ch, bool dynamic, const CoordColorMap *mapping, ColorPair *stable,
                       ColorPair *final_) {
    memset(stable, 0, sizeof(*stable));
    if (!dynamic) {
        const Color *mapped = coordcolormap_get(mapping, ch->input_coord);
        stable->has_fg = true;
        if (mapped) {
            stable->fg = *mapped;
        } else {
            color_from_hex("ffffff", &stable->fg);
        }
        *final_ = *stable;
        return;
    }
    const Animation *anim = &ch->animation;
    stable->has_bg = anim->has_input_bg;
    stable->bg = anim->input_bg_color;
    *final_ = *stable;
    final_->has_fg = anim->has_input_fg;
    final_->fg = anim->input_fg_color;
    stable->has_fg = true;
    if (anim->has_input_fg) {
        stable->fg = anim->input_fg_color;
    } else {
        color_from_hex("808080", &stable->fg);
    }
}

// Whether a character's looks depend only on its colours and symbol, and
// painter order follows the columns.
static bool tape_covers(const VhsTape *st, const EngineCtx *ctx, const CharIdGrouping *rows) {
    const Terminal *t = &ctx->terminal;
    if (t->config.existing_color_handling == EXISTING_COLOR_ALWAYS || !paint_view_fits(t) ||
        st->config.noise_colors.len > UINT16_MAX / 4) {
        return false;
    }
    for (size_t r = 0; r < rows->len; r++) {
        const CharIdBucket *row = &rows->buckets[r];
        for (size_t k = 1; k < row->len; k++) {
            if (t->arena.items[row->items[k]].character_id <= t->arena.items[row->items[k - 1]].character_id) {
                return false;
            }
        }
    }
    return true;
}

static VisualHandle tape_look(const Terminal *t, SymbolId symbol, const ColorPair *colors) {
    return visual_make_appearance_symbol(symbol, colors, false, t->config.no_color, t->config.xterm_colors);
}

static VisualHandle tape_look_fg(const Terminal *t, SymbolId symbol, const Color *fg) {
    ColorPair colors;
    memset(&colors, 0, sizeof(colors));
    colors.has_fg = true;
    colors.fg = *fg;
    return tape_look(t, symbol, &colors);
}

// The index of a symbol's glitch looks. `known` holds it, plus 1, by symbol.
static int tape_glitch_looks(VhsTape *st, const Terminal *t, SymbolId symbol, uint32_t **known, size_t *known_len,
                             uint32_t *out) {
    TapePaint *p = st->painted;
    if (symbol >= *known_len) {
        size_t len = (size_t)symbol * 2 + 64;
        uint32_t *grown = realloc(*known, len * sizeof(uint32_t));
        if (!grown) return -1;
        memset(grown + *known_len, 0, (len - *known_len) * sizeof(uint32_t));
        *known = grown;
        *known_len = len;
    }
    if (!(*known)[symbol]) {
        if (p->glitch_len + p->glitch_colors > p->glitch_cap) {
            size_t cap = (p->glitch_len + p->glitch_colors) * 2;
            VisualHandle *grown = realloc(p->glitch, cap * sizeof(VisualHandle));
            if (!grown) return -1;
            p->glitch = grown;
            p->glitch_cap = cap;
        }
        (*known)[symbol] = (uint32_t)p->glitch_len + 1;
        for (size_t k = 0; k < p->glitch_colors; k++) {
            p->glitch[p->glitch_len++] = tape_look_fg(t, symbol, &st->config.glitch_line_colors.items[k]);
        }
    }
    *out = (*known)[symbol] - 1;
    return 0;
}

static int tape_build(VhsTape *st, EngineCtx *ctx, const CoordColorMap *mapping) {
    static const char *const snow_symbols[4] = {"#", "*", ".", ":"};
    Terminal *t = &ctx->terminal;
    TapePaint *p = st->painted = calloc(1, sizeof(TapePaint));
    if (!p) return -1;
    terminal_take_grid(t);
    size_t n = 0;
    for (size_t l = 0; l < st->lines_len; l++) n += st->lines[l].len;
    const size_t n_colors = st->config.noise_colors.len;
    const size_t per_char = SNOW_FRAMES + FINAL_SNOW_FRAMES;
    p->glitch_colors = st->config.glitch_line_colors.len;
    p->chars = calloc(n + 1, sizeof(TapeChar));
    p->lines = calloc(st->lines_len + 1, sizeof(TapeLine));
    p->snow = malloc((n * per_char + 1) * sizeof(uint16_t));
    p->snow_looks = malloc((4 * n_colors + 1) * sizeof(VisualHandle));
    p->cells = calloc(t->cache_width + 1, sizeof(VisualHandle));
    if (!p->chars || !p->lines || !p->snow || !p->snow_looks || !p->cells) return -1;
    p->left = (int32_t)(1 - t->canvas_column_offset);
    p->first_column = (int32_t)(t->visible_left - 1);
    p->end_column = (int32_t)t->visible_right;
    for (size_t k = 0; k < 4 * n_colors; k++) {
        p->snow_looks[k] =
            tape_look_fg(t, strtab_handle(snow_symbols[k / n_colors]), &st->config.noise_colors.items[k % n_colors]);
    }
    Color white;
    color_from_hex("ffffff", &white);
    p->block = tape_look_fg(t, strtab_handle("█"), &white);

    const bool dynamic = t->config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    uint32_t *known = NULL;
    size_t known_len = 0;
    int rc = 0;
    size_t i = 0;
    for (size_t l = 0; l < st->lines_len && rc == 0; l++) {
        TapeLine *line = &p->lines[l];
        line->first = i;
        line->row = -1;
        line->changed = true;
        int32_t offset = (int32_t)rng_randint(&ctx->rng, 4, 25);
        line->offset = rng_choice_index(&ctx->rng, 2) ? offset : -offset;
        line->hold_time = rng_randint(&ctx->rng, 1, 50);
        int64_t y = t->arena.items[st->lines[l].characters[0]].input_coord.row + t->canvas_row_offset;
        if (y >= t->visible_bottom && y <= t->visible_top) line->row = y - 1;
        for (size_t k = 0; k < st->lines[l].len && rc == 0; k++, i++) {
            const EffectCharacter *ch = &t->arena.items[st->lines[l].characters[k]];
            TapeChar *c = &p->chars[i];
            SymbolId symbol = strtab_interned_handle(ch->input_symbol);
            ColorPair stable;
            ColorPair final;
            vhs_colors(ch, dynamic, mapping, &stable, &final);
            c->home = c->column = (int32_t)ch->input_coord.column;
            c->path = c->scene = -1;
            c->restore_speed = 20;
            c->look = c->base = tape_look(t, symbol, &stable);
            c->final = dynamic ? tape_look(t, symbol, &final) : c->base;
            rc = tape_glitch_looks(st, t, symbol, &known, &known_len, &c->glitch);
            // Drawn now, because every later draw depends on it.
            uint16_t *snow = p->snow + i * per_char;
            for (size_t s = 0; s < per_char; s++) {
                size_t which = rng_choice_index(&ctx->rng, 4);
                snow[s] = (uint16_t)(which * n_colors + rng_choice_index(&ctx->rng, n_colors));
            }
            // The engine plays the base scene, but only once the character is active.
            c->scene = SCENE_BASE;
        }
    }
    free(known);
    return rc;
}

static int vhs_build_characters(Effect *self, EngineCtx *ctx, const CoordColorMap *mapping) {
    VhsTape *st = self->state;
    const bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    st->map_len = ctx->terminal.arena.len;
    st->character_stable_color_map = calloc(st->map_len ? st->map_len : 1, sizeof(ColorPair));
    st->character_final_color_map = calloc(st->map_len ? st->map_len : 1, sizeof(ColorPair));
    if (!st->character_stable_color_map || !st->character_final_color_map) return -1;
    for (size_t l = 0; l < st->lines_len; l++) {
        VhsLine *line = &st->lines[l];
        for (size_t i = 0; i < line->len; i++) {
            CharId id = line->characters[i];
            vhs_colors(&ctx->terminal.arena.items[id], dynamic, mapping, &st->character_stable_color_map[id],
                       &st->character_final_color_map[id]);
        }
        if (vhs_build_line_effects(self, ctx, line->characters, line->len) != 0) return -1;
    }
    size_t chars_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &chars_len);
    for (size_t i = 0; i < chars_len; i++) {
        CharId id = characters[i];
        terminal_set_character_visibility(&ctx->terminal, id, true);
        engine_activate_scene(ctx, self, id, "base");
    }
    free(characters);
    return 0;
}

static int vhstape_build(Effect *self, EngineCtx *ctx) {
    VhsTape *st = self->state;
    VhsTapeConfig *cfg = &st->config;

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
                                                cfg->final_gradient_direction, &final_gradient_mapping) != 0) {
        gradient_free(&final_gradient);
        return -1;
    }

    CharIdGrouping rows = terminal_get_characters_grouped(&ctx->terminal, character_filter_default(),
                                                          CG_ROW_BOTTOM_TO_TOP);
    bool covered = tape_covers(st, ctx, &rows);
    st->lines = malloc((rows.len + 1) * sizeof(VhsLine));
    if (!st->lines) {
        charidgrouping_free(&rows);
        coordcolormap_free(&final_gradient_mapping);
        gradient_free(&final_gradient);
        return -1;
    }
    for (size_t i = 0; i < rows.len; i++) {
        st->lines[st->lines_len++] = (VhsLine){rows.buckets[i].items, rows.buckets[i].len};
    }
    free(rows.buckets);
    int rc = covered ? tape_build(st, ctx, &final_gradient_mapping)
                     : vhs_build_characters(self, ctx, &final_gradient_mapping);

    st->glitching_steps_elapsed = 0;
    st->phase = VHS_GLITCHING;
    st->to_redraw = malloc((st->lines_len ? st->lines_len : 1) * sizeof(size_t));
    if (!st->to_redraw) rc = -1;
    st->to_redraw_len = st->lines_len;
    for (size_t i = 0; i < st->lines_len && rc == 0; i++) {
        st->to_redraw[i] = i;
    }
    st->redrawing = false;

    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);
    return rc;
}

static const char *vhstape_next_frame(Effect *self, EngineCtx *ctx) {
    VhsTape *st = self->state;
    if (st->phase == VHS_COMPLETE && vhs_at_rest(st, ctx)) {
        return NULL;
    }
    switch (st->phase) {
        case VHS_GLITCHING: {
            bool all_complete = true;
            for (size_t i = 0; i < st->active_glitch_wave_len; i++) {
                if (!vhs_line_movement_complete(st, ctx, st->active_glitch_wave_lines[i])) {
                    all_complete = false;
                    break;
                }
            }
            if (st->active_glitch_wave_len == 0 || all_complete) {
                vhs_glitch_wave(self, ctx);
            }
            size_t keep = 0;
            for (size_t i = 0; i < st->active_glitch_len; i++) {
                size_t idx = st->active_glitch_lines[i];
                if (!vhs_line_movement_complete(st, ctx, idx)) {
                    st->active_glitch_lines[keep++] = idx;
                }
            }
            st->active_glitch_len = keep;

            if (rng_random(&ctx->rng) < st->config.glitch_line_chance && st->active_glitch_len < 3) {
                size_t glitch_line = (size_t)rng_choice_index(&ctx->rng, st->lines_len);
                if (!idxvec_contains(st->active_glitch_wave_lines, st->active_glitch_wave_len, glitch_line) &&
                    !idxvec_contains(st->active_glitch_lines, st->active_glitch_len, glitch_line)) {
                    int64_t hold_time = rng_randint(&ctx->rng, 20, 75);
                    vhs_line_set_hold_time(st, ctx, glitch_line, hold_time);
                    idxvec_push(&st->active_glitch_lines, &st->active_glitch_len, &st->active_glitch_cap,
                                glitch_line);
                    vhs_line_glitch(self, ctx, glitch_line, false);
                    vhs_insert_line_characters(st, ctx, glitch_line);
                }
            }

            if (rng_random(&ctx->rng) < st->config.noise_chance) {
                for (size_t idx = 0; idx < st->lines_len; idx++) {
                    vhs_line_snow(self, ctx, idx);
                    if (!idxvec_contains(st->active_glitch_wave_lines, st->active_glitch_wave_len, idx) &&
                        !idxvec_contains(st->active_glitch_lines, st->active_glitch_len, idx)) {
                        vhs_insert_line_characters(st, ctx, idx);
                    }
                }
            }

            st->glitching_steps_elapsed += 1;
            if (st->glitching_steps_elapsed >= st->config.total_glitch_time) {
                size_t *wave_lines = st->active_glitch_wave_lines;
                size_t wave_lines_len = st->active_glitch_wave_len;
                for (size_t i = 0; i < wave_lines_len; i++) {
                    vhs_line_restore(self, ctx, wave_lines[i]);
                }
                size_t *glitch_lines = st->active_glitch_lines;
                size_t glitch_lines_len = st->active_glitch_len;
                for (size_t i = 0; i < glitch_lines_len; i++) {
                    vhs_line_restore(self, ctx, glitch_lines[i]);
                }
                st->phase = VHS_NOISE;
            }
            break;
        }
        case VHS_NOISE:
            if (!vhs_at_rest(st, ctx)) break;
            if (st->painted) {
                for (size_t idx = 0; idx < st->lines_len; idx++) {
                    tape_line_scene(st, idx, SCENE_FINAL_SNOW);
                    vhs_insert_line_characters(st, ctx, idx);
                }
            } else {
                CharacterFilter filter = character_filter_default();
                size_t chars_len = 0;
                CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, filter,
                                                             CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &chars_len);
                for (size_t i = 0; i < chars_len; i++) {
                    CharId id = characters[i];
                    engine_activate_scene_slot(ctx, self, id, SCENE_FINAL_SNOW);
                    ac_insert(&ctx->active_characters, id);
                }
                free(characters);
            }
            st->phase = VHS_REDRAW;
            break;
        case VHS_REDRAW:
            if (st->redrawing || vhs_at_rest(st, ctx)) {
                st->redrawing = true;
                if (st->to_redraw_len > 0) {
                    size_t next_line = st->to_redraw[--st->to_redraw_len];
                    VhsLine *line = &st->lines[next_line];
                    if (st->painted) {
                        tape_line_scene(st, next_line, SCENE_FINAL_REDRAW);
                        vhs_insert_line_characters(st, ctx, next_line);
                        break;
                    }
                    for (size_t i = 0; i < line->len; i++) {
                        CharId id = line->characters[i];
                        engine_activate_scene_slot(ctx, self, id, SCENE_FINAL_REDRAW);
                        ac_insert(&ctx->active_characters, id);
                    }
                } else {
                    st->phase = VHS_COMPLETE;
                }
            }
            break;
        case VHS_COMPLETE:
            break;
    }
    if (st->painted) {
        tape_update(st, ctx);
    } else {
        engine_update(ctx, self);
    }
    return engine_frame(ctx);
}

static void vhstape_destroy(Effect *self) {
    VhsTape *st = self->state;
    if (!st) {
        return;
    }
    for (size_t i = 0; i < st->lines_len; i++) {
        free(st->lines[i].characters);
    }
    free(st->lines);
    free(st->active_glitch_wave_lines);
    free(st->active_glitch_lines);
    free(st->character_stable_color_map);
    free(st->character_final_color_map);
    free(st->to_redraw);
    tape_free(st->painted);
    look_table_free(&st->snow);
    framemo_free(st->rgb[0]);
    framemo_free(st->rgb[1]);
    free(st);
    free(self);
}

static const EffectOps VHSTAPE_OPS = {vhstape_build, vhstape_next_frame, vhstape_destroy, NULL};

Effect *vhstape_make(const void *cfg) {
    VhsTape *st = calloc(1, sizeof(VhsTape));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const VhsTapeConfig *)cfg;
    st->phase = VHS_GLITCHING;
    effect->ops = &VHSTAPE_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec vhstape_specs[] = {
    EF_SPEC("glitch-line-colors", 0, EF_COLOR_LIST, offsetof(VhsTapeConfig, glitch_line_colors)),
    EF_SPEC("glitch-wave-colors", 0, EF_COLOR_LIST, offsetof(VhsTapeConfig, glitch_wave_colors)),
    EF_SPEC("noise-colors", 0, EF_COLOR_LIST, offsetof(VhsTapeConfig, noise_colors)),
    EF_SPEC("glitch-line-chance", 0, EF_RATIO_NONNEG, offsetof(VhsTapeConfig, glitch_line_chance)),
    EF_SPEC("noise-chance", 0, EF_RATIO_NONNEG, offsetof(VhsTapeConfig, noise_chance)),
    EF_SPEC("total-glitch-time", 0, EF_POS_INT, offsetof(VhsTapeConfig, total_glitch_time)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(VhsTapeConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(VhsTapeConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(VhsTapeConfig, final_gradient_direction)),
};

const EffectEntry vhstape_entry = {
    "vhstape",
    vhstape_specs,
    sizeof(vhstape_specs) / sizeof(vhstape_specs[0]),
    sizeof(VhsTapeConfig),
    vhstape_config_defaults,
    vhstape_free_config,
    vhstape_make,
};
