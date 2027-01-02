#include "effects/unstable.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/canvas.h"
#include "engine/character.h"
#include "engine/ctx.h"
#include "engine/flight.h"
#include "engine/doze.h"
#include "engine/motion.h"
#include "engine/terminal.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/remaining.h"

typedef enum {
    UNSTABLE_RUMBLE,
    UNSTABLE_EXPLOSION,
    UNSTABLE_REASSEMBLY,
} UnstablePhase;

// All the characters change look together and only their places differ, so
// without input colours to honour they are painted from flat arrays, in
// reading order, which is also the order they cover each other in.
typedef struct {
    Coord *at;
    Coord *home;
    const Frame **rumble;  // each character's frames; every list is as long
    const Frame **final;
    VisualHandle *look;
    size_t n;
    size_t rumble_len;
    size_t final_len;
    size_t shown;      // the rumble or final frame in `look`
    bool shifted;      // the last frame drew everything off its place
    int64_t ticks;     // of the reassembly
    Flight flight;
    VisualHandle *grid;
} UnstablePaint;

typedef struct {
    UnstableConfig config;
    // HashMap<CharId, Coord>.
    Coord *jumbled_coords;
    bool *jumbled_present;
    size_t jumbled_len;
    // HashMap<CharId, ColorPair>.
    ColorPair *character_final_color_map;
    bool *final_present;
    ColorPair *character_start_color_map;
    bool *start_present;
    size_t colors_len;
    int64_t explosion_hold_time;
    UnstablePhase phase;
    int64_t max_rumble_steps;
    int64_t current_rumble_steps;
    int64_t rumble_mod_delay;
    CharId *characters;  // top to bottom, left to right
    size_t characters_len;
    Coord *target;  // per character: where its current path ends
    UnstablePaint *paint;  // NULL when the characters run through the engine
} Unstable;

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

static Color neutral_gray(void) {
    Color c;
    color_from_hex("808080", &c);
    return c;
}

void unstable_config_defaults(void *cfg_ptr) {
    UnstableConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    color_from_hex("ff9200", &cfg->unstable_color);
    easing_parse("out_expo", &cfg->explosion_ease);
    cfg->explosion_speed = 1.0;
    easing_parse("out_expo", &cfg->reassembly_ease);
    cfg->reassembly_speed = 1.0;
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "FFFFFF");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void unstable_free_config(void *cfg_ptr) {
    UnstableConfig *cfg = cfg_ptr;
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static void mask_pair(ColorPair *out, bool has_fg, Color fg, bool has_bg, Color bg) {
    memset(out, 0, sizeof(*out));
    out->has_fg = has_fg;
    out->fg = fg;
    out->has_bg = has_bg;
    out->bg = bg;
}

#define RUMBLE_STEPS 150
#define RUMBLE_DURATION 10
#define FINAL_DURATION 3

static void paint_free(UnstablePaint *p) {
    if (!p) return;
    free(p->at);
    free(p->home);
    free(p->rumble);
    free(p->final);
    free(p->look);
    free(p->grid);
    flight_free(&p->flight);
    free(p);
}

static bool paint_possible(const EngineCtx *ctx, const CharId *characters, size_t n) {
    if (ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC) return false;
    for (size_t i = 0; i < n; i++) {
        if (i && characters[i] <= characters[i - 1]) return false;
        if (ctx->terminal.config.existing_color_handling == EXISTING_COLOR_ALWAYS &&
            ctx->terminal.arena.items[characters[i]].uses_input_preexisting_colors) return false;
    }
    return true;
}

static UnstablePaint *paint_new(EngineCtx *ctx, size_t n) {
    UnstablePaint *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    terminal_take_grid(&ctx->terminal);
    p->n = n;
    p->at = malloc((n + 1) * sizeof(Coord));
    p->home = malloc((n + 1) * sizeof(Coord));
    p->rumble = malloc((n + 1) * sizeof(Frame *));
    p->final = malloc((n + 1) * sizeof(Frame *));
    p->look = malloc((n + 1) * sizeof(VisualHandle));
    p->grid = malloc((ctx->terminal.cache_width * ctx->terminal.cache_height + 1) * sizeof(VisualHandle));
    if (!p->at || !p->home || !p->rumble || !p->final || !p->look || !p->grid) {
        paint_free(p);
        return NULL;
    }
    return p;
}

// The frames of a gradient over the character's symbol, made once for each
// symbol and final colour. The first character to need them holds the scene.
static const FrameRun *paint_frames(EngineCtx *ctx, FrameMemo *memo, CharId id, const char *name, Color key,
                                    Color from, Color to, int64_t duration) {
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    const FrameRun *known = framemo_get_run(memo, ch->input_symbol, key);
    if (known) return known;
    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));
    animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, name,
                        ch->uses_input_preexisting_colors);
    Scene *scene = (Scene *)om_get(&ch->animation.scenes, name);
    Color stops[2] = {from, to};
    const char *symbols[1] = {ch->input_symbol};
    Gradient gradient;
    if (!scene || gradient_with_steps(stops, 2, 12, false, &gradient) != 0) return NULL;
    int rc = scene_apply_gradient_to_symbols(scene, symbols, 1, duration, &gradient, NULL);
    gradient_free(&gradient);
    if (rc != 0 || framemo_put(memo, ch->input_symbol, key, scene) != 0) return NULL;
    return framemo_get_run(memo, ch->input_symbol, key);
}

static void paint_looks(UnstablePaint *p, const Frame *const *frames, size_t at) {
    for (size_t i = 0; i < p->n; i++) p->look[i] = frames[i][at].visual;
    p->shown = at;
}

static void paint_draw(UnstablePaint *p, EngineCtx *ctx, int64_t column_offset, int64_t row_offset) {
    Terminal *t = &ctx->terminal;
    size_t width = t->cache_width;
    memset(p->grid, 0, t->cache_height * width * sizeof(VisualHandle));
    for (size_t i = 0; i < p->n; i++) {
        size_t row;
        size_t column;
        if (terminal_cell_at(t, coord_new(p->at[i].column + column_offset, p->at[i].row + row_offset), &row, &column)) {
            p->grid[row * width + column] = p->look[i];
        }
    }
    for (size_t row = 0; row < t->cache_height; row++) terminal_paint_row(t, row, p->grid + row * width);
}

static void paint_launch(UnstablePaint *p, const Easing *ease, double speed, const Coord *to) {
    flight_free(&p->flight);
    flight_init(&p->flight, false, ease);
    for (size_t i = 0; i < p->n; i++) {
        if (flight_launch(&p->flight, (uint32_t)i, p->at[i], to[i], to[i], speed) != 0) {
            fputs("glyphfx: out of memory (unstable)\n", stderr);
            abort();
        }
    }
}

// One step for everyone travelling. A character stops where its path leads,
// even with steps left, unless it `must_move` on for its colours' sake.
static void paint_travel(UnstablePaint *p, bool must_move) {
    Flight *f = &p->flight;
    flight_advance(f);
    for (size_t i = f->len; i-- > 0;) {
        size_t who = f->tag[i];
        p->at[who] = coord_new(f->column[i], f->row[i]);
        bool arrived = (double)f->column[i] == f->ex[i] && (double)f->row[i] == f->ey[i];
        if (flight_over(f, i) || (arrived && !must_move)) flight_remove(f, i);
    }
}

static int unstable_build(Effect *self, EngineCtx *ctx) {
    Unstable *st = self->state;
    UnstableConfig *cfg = &st->config;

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

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    size_t characters_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &characters_len);

    size_t arena_len = ctx->terminal.arena.len;
    st->colors_len = arena_len;
    st->jumbled_len = arena_len;
    st->jumbled_coords = calloc(arena_len ? arena_len : 1, sizeof(Coord));
    st->jumbled_present = calloc(arena_len ? arena_len : 1, sizeof(bool));
    st->character_final_color_map = calloc(arena_len ? arena_len : 1, sizeof(ColorPair));
    st->final_present = calloc(arena_len ? arena_len : 1, sizeof(bool));
    st->character_start_color_map = calloc(arena_len ? arena_len : 1, sizeof(ColorPair));
    st->start_present = calloc(arena_len ? arena_len : 1, sizeof(bool));

    Color ngray = neutral_gray();

    for (size_t i = 0; i < characters_len; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        ColorPair start_colors;
        ColorPair final_colors;
        if (dynamic) {
            Color start_fg = ch->animation.has_input_fg ? ch->animation.input_fg_color : ngray;
            mask_pair(&start_colors, true, start_fg, ch->animation.has_input_bg, ch->animation.input_bg_color);
            mask_pair(&final_colors, ch->animation.has_input_fg, ch->animation.input_fg_color,
                      ch->animation.has_input_bg, ch->animation.input_bg_color);
        } else {
            const Color *mapped = coordcolormap_get(&final_gradient_mapping, ch->input_coord);
            Color fc = mapped ? *mapped : ngray;
            mask_pair(&start_colors, true, fc, false, ngray);
            final_colors = start_colors;
        }
        if ((size_t)id < st->colors_len) {
            st->character_start_color_map[id] = start_colors;
            st->start_present[id] = true;
            st->character_final_color_map[id] = final_colors;
            st->final_present[id] = true;
        }
    }

    bool painted = paint_possible(ctx, characters, characters_len);
    FrameMemo *rumble_runs = NULL;
    FrameMemo *final_runs = NULL;
    if (painted) {
        st->paint = paint_new(ctx, characters_len);
        rumble_runs = framemo_new();
        final_runs = framemo_new();
    }

    Coord *character_coords = malloc((characters_len ? characters_len : 1) * sizeof(Coord));
    Remaining coords_left;
    remaining_init(&coords_left, characters_len);
    for (size_t i = 0; i < characters_len; i++) {
        character_coords[i] = ctx->terminal.arena.items[characters[i]].input_coord;
    }

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    int rc = painted && (!st->paint || !rumble_runs || !final_runs) ? -1 : 0;
    for (size_t i = 0; i < characters_len && rc == 0; i++) {
        CharId id = characters[i];
        int64_t pos = rng_randint(&ctx->rng, 0, 3);
        int64_t col;
        int64_t row;
        if (pos == 0) {
            col = ctx->terminal.canvas.left;
            row = canvas_random_row(&ctx->terminal.canvas, &ctx->rng, false);
        } else if (pos == 1) {
            col = ctx->terminal.canvas.right;
            row = canvas_random_row(&ctx->terminal.canvas, &ctx->rng, false);
        } else if (pos == 2) {
            col = canvas_random_column(&ctx->terminal.canvas, &ctx->rng, false);
            row = ctx->terminal.canvas.bottom;
        } else {
            col = canvas_random_column(&ctx->terminal.canvas, &ctx->rng, false);
            row = ctx->terminal.canvas.top;
        }
        int64_t remove_index = rng_randint(&ctx->rng, 0, (int64_t)coords_left.len - 1);
        Coord jumbled_coord = character_coords[remaining_take(&coords_left, (size_t)remove_index)];
        if ((size_t)id < st->jumbled_len) {
            st->jumbled_coords[id] = jumbled_coord;
            st->jumbled_present[id] = true;
        }
        if (painted) {
            UnstablePaint *p = st->paint;
            Color color = st->character_final_color_map[id].fg;
            const FrameRun *rumble = paint_frames(ctx, rumble_runs, id, "rumble", color, color,
                                                  cfg->unstable_color, RUMBLE_DURATION);
            const FrameRun *final = paint_frames(ctx, final_runs, id, "final", color, cfg->unstable_color, color,
                                                 FINAL_DURATION);
            if (!rumble || !final) {
                rc = -1;
                break;
            }
            p->at[i] = jumbled_coord;
            p->home[i] = ctx->terminal.arena.items[id].input_coord;
            p->rumble[i] = rumble->frames;
            p->final[i] = final->frames;
            p->rumble_len = rumble->len;
            p->final_len = final->len;
            st->jumbled_coords[id] = coord_new(col, row);
            continue;
        }

        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        bool uses_pre = ch->uses_input_preexisting_colors;
        const char *input_symbol = ch->input_symbol;
        Coord input_coord = ch->input_coord;
        motion_set_coordinate(&ch->motion, jumbled_coord);

        const char *explosion_path = NULL;
        if (motion_new_path(&ch->motion, cfg->explosion_speed, true, cfg->explosion_ease, false, 0, 0, false,
                            "explosion", &explosion_path) != 0) {
            rc = -1;
            break;
        }
        Path *ep = (Path *)om_get(&ch->motion.paths, explosion_path);
        Waypoint wp;
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(ep, coord_new(col, row), NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        const char *reassembly_path = NULL;
        if (motion_new_path(&ch->motion, cfg->reassembly_speed, true, cfg->reassembly_ease, false, 0, 0, false,
                            "reassembly", &reassembly_path) != 0) {
            rc = -1;
            break;
        }
        Path *rp = (Path *)om_get(&ch->motion.paths, reassembly_path);
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(rp, input_coord, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, "rumble", uses_pre);

        if (dynamic) {
            ColorPair start_pair = st->character_start_color_map[id];
            Color start_fg = start_pair.has_fg ? start_pair.fg : ngray;
            Color stops[2] = {start_fg, cfg->unstable_color};
            Gradient fg_gradient;
            Gradient bg_gradient;
            bool has_bg_gradient = false;
            if (gradient_with_steps(stops, 2, 12, false, &fg_gradient) != 0) {
                rc = -1;
                break;
            }
            if (start_pair.has_bg) {
                Color bg_stops[2] = {start_pair.bg, cfg->unstable_color};
                if (gradient_with_steps(bg_stops, 2, 12, false, &bg_gradient) != 0) {
                    gradient_free(&fg_gradient);
                    rc = -1;
                    break;
                }
                has_bg_gradient = true;
            }
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "rumble");
            const char *syms[1] = {input_symbol};
            if (scene_apply_gradient_to_symbols(scene, syms, 1, 10, &fg_gradient,
                                                has_bg_gradient ? &bg_gradient : NULL) != 0) {
                rc = -1;
            }
            gradient_free(&fg_gradient);
            if (has_bg_gradient) {
                gradient_free(&bg_gradient);
            }
        } else {
            ColorPair final_pair = st->character_final_color_map[id];
            Color final_fg = final_pair.has_fg ? final_pair.fg : ngray;
            Color stops[2] = {final_fg, cfg->unstable_color};
            Gradient unstable_gradient;
            if (gradient_with_steps(stops, 2, 12, false, &unstable_gradient) != 0) {
                rc = -1;
                break;
            }
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "rumble");
            const char *syms[1] = {input_symbol};
            if (scene_apply_gradient_to_symbols(scene, syms, 1, 10, &unstable_gradient, NULL) != 0) {
                rc = -1;
            }
            gradient_free(&unstable_gradient);
        }
        if (rc != 0) {
            break;
        }

        {
            EffectCharacter *c2 = &ctx->terminal.arena.items[id];
            animation_new_scene(&c2->animation, false, false, SYNC_DISTANCE, false, no_ease, "final", uses_pre);
        }

        if (dynamic) {
            ColorPair final_pair = st->character_final_color_map[id];
            bool has_ffg = final_pair.has_fg;
            Color final_fg = final_pair.fg;
            bool has_fbg = final_pair.has_bg;
            Color final_bg = final_pair.bg;
            if (!has_ffg && !has_fbg) {
                Color stops[2] = {cfg->unstable_color, ngray};
                Gradient fg_gradient;
                if (gradient_with_steps(stops, 2, 12, false, &fg_gradient) != 0) {
                    rc = -1;
                    break;
                }
                Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "final");
                const char *syms[1] = {input_symbol};
                if (scene_apply_gradient_to_symbols(scene, syms, 1, 3, &fg_gradient, NULL) != 0) {
                    rc = -1;
                }
                gradient_free(&fg_gradient);
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                if (scene_add_frame(scene, input_symbol, 3, &vp) != 0) {
                    rc = -1;
                }
            } else {
                Gradient fg_gradient;
                Gradient bg_gradient;
                bool has_fg_gradient = false;
                bool has_bg_gradient = false;
                if (has_ffg) {
                    Color stops[2] = {cfg->unstable_color, final_fg};
                    if (gradient_with_steps(stops, 2, 12, false, &fg_gradient) != 0) {
                        rc = -1;
                        break;
                    }
                    has_fg_gradient = true;
                }
                if (has_fbg) {
                    Color stops[2] = {cfg->unstable_color, final_bg};
                    if (gradient_with_steps(stops, 2, 12, false, &bg_gradient) != 0) {
                        if (has_fg_gradient) {
                            gradient_free(&fg_gradient);
                        }
                        rc = -1;
                        break;
                    }
                    has_bg_gradient = true;
                }
                Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "final");
                const char *syms[1] = {input_symbol};
                if (scene_apply_gradient_to_symbols(scene, syms, 1, 3,
                                                    has_fg_gradient ? &fg_gradient : NULL,
                                                    has_bg_gradient ? &bg_gradient : NULL) != 0) {
                    rc = -1;
                }
                if (rc == 0 && !has_ffg) {
                    VisualParams vp;
                    memset(&vp, 0, sizeof(vp));
                    vp.has_colors = true;
                    vp.colors.has_bg = true;
                    vp.colors.bg = final_bg;
                    if (scene_add_frame(scene, input_symbol, 3, &vp) != 0) {
                        rc = -1;
                    }
                }
                if (has_fg_gradient) {
                    gradient_free(&fg_gradient);
                }
                if (has_bg_gradient) {
                    gradient_free(&bg_gradient);
                }
            }
        } else {
            ColorPair final_pair = st->character_final_color_map[id];
            Color final_fg = final_pair.has_fg ? final_pair.fg : ngray;
            Color stops[2] = {cfg->unstable_color, final_fg};
            Gradient final_color;
            if (gradient_with_steps(stops, 2, 12, false, &final_color) != 0) {
                rc = -1;
                break;
            }
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "final");
            const char *syms[1] = {input_symbol};
            if (scene_apply_gradient_to_symbols(scene, syms, 1, 3, &final_color, NULL) != 0) {
                rc = -1;
            }
            gradient_free(&final_color);
        }
        if (rc != 0) {
            break;
        }

        engine_activate_scene(ctx, self, id, "rumble");
        if (dynamic) {
            EffectCharacter *c2 = &ctx->terminal.arena.items[id];
            ColorPair start_pair = st->character_start_color_map[id];
            animation_set_appearance(&c2->animation, c2->uses_input_preexisting_colors, input_symbol,
                                     &start_pair);
        }
        terminal_set_character_visibility(&ctx->terminal, id, true);
    }

    if (rc == 0 && painted) {
        // From here on the characters are known by their place in the order.
        for (size_t i = 0; i < characters_len; i++) st->jumbled_coords[i] = st->jumbled_coords[characters[i]];
    }
    framemo_free(rumble_runs);
    framemo_free(final_runs);
    free(characters);
    free(character_coords);
    remaining_free(&coords_left);
    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);

    if (rc == 0) {
        st->explosion_hold_time = 30;
        st->phase = UNSTABLE_RUMBLE;
        st->max_rumble_steps = RUMBLE_STEPS;
        st->current_rumble_steps = 0;
        st->rumble_mod_delay = 18;
    }
    return rc;
}

static void set_target(Unstable *st, EngineCtx *ctx, CharId id, const char *path_id) {
    const Path *p = (const Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, path_id);
    st->target[id] = p->waypoints[0].coord;
}

typedef struct {
    const Unstable *st;
    const EngineCtx *ctx;
} Travel;

static bool still_travelling(CharId id, void *arg) {
    const Travel *travel = arg;
    const EffectCharacter *ch = &travel->ctx->terminal.arena.items[id];
    if (!coord_eq(ch->motion.current_coord, travel->st->target[id])) {
        return true;
    }
    if (travel->st->phase == UNSTABLE_REASSEMBLY && !animation_active_scene_is_complete(&ch->animation)) {
        return true;
    }
    doze_wake(id);  // it stops ticking here, whatever it was parked for
    return false;
}

// Drops the characters that are where their path leads, even when it has steps
// left, and in reassembly have also finished their scene. engine_update has
// dropped the ones with neither path nor scene to play; those are among them.
static void retain_travelling(const Unstable *st, EngineCtx *ctx) {
    Travel travel = {st, ctx};
    ac_retain(&ctx->active_characters, still_travelling, &travel);
}

// The painted run. jumbled_coords holds where the explosion throws each one.
static const char *paint_next_frame(Unstable *st, EngineCtx *ctx) {
    UnstablePaint *p = st->paint;
    if (st->phase == UNSTABLE_RUMBLE) {
        if (st->current_rumble_steps < st->max_rumble_steps) {
            int64_t step = st->current_rumble_steps++;
            size_t look = (size_t)(step / RUMBLE_DURATION);
            bool changed = false;
            if (step == 0 || (look != p->shown && look < p->rumble_len)) {
                paint_looks(p, p->rumble, look);
                changed = true;
            }
            int64_t row_offset = 0;
            int64_t column_offset = 0;
            bool shifted = step > 30 && step % st->rumble_mod_delay == 0;
            if (shifted) {
                static const int64_t offsets[3] = {-1, 0, 1};
                row_offset = offsets[rng_choice_index(&ctx->rng, 3)];
                column_offset = offsets[rng_choice_index(&ctx->rng, 3)];
                st->rumble_mod_delay = st->rumble_mod_delay > 2 ? st->rumble_mod_delay - 1 : 1;
            }
            if (changed || shifted || p->shifted) paint_draw(p, ctx, column_offset, row_offset);
            p->shifted = shifted;
            return engine_frame(ctx);
        }
        st->phase = UNSTABLE_EXPLOSION;
        paint_launch(p, &st->config.explosion_ease, st->config.explosion_speed, st->jumbled_coords);
    }
    if (st->phase == UNSTABLE_EXPLOSION) {
        if (p->flight.len) {
            paint_travel(p, false);
            paint_draw(p, ctx, 0, 0);
            return engine_frame(ctx);
        }
        if (st->explosion_hold_time != 0) {
            st->explosion_hold_time -= 1;
            return engine_frame(ctx);
        }
        st->phase = UNSTABLE_REASSEMBLY;
        paint_launch(p, &st->config.reassembly_ease, st->config.reassembly_speed, p->home);
    }
    int64_t colouring = (int64_t)p->final_len * FINAL_DURATION;
    if (!p->n || (!p->flight.len && p->ticks >= colouring)) {
        return NULL;
    }
    int64_t tick = p->ticks++;
    if (tick % FINAL_DURATION == 0 && tick < colouring) paint_looks(p, p->final, (size_t)(tick / FINAL_DURATION));
    if (p->flight.len) paint_travel(p, p->ticks < colouring);
    paint_draw(p, ctx, 0, 0);
    return engine_frame(ctx);
}

static const char *unstable_next_frame(Effect *self, EngineCtx *ctx) {
    Unstable *st = self->state;
    if (st->paint) {
        return paint_next_frame(st, ctx);
    }
    const char *next_frame = NULL;

    if (!st->characters) {
        size_t n = ctx->terminal.arena.len;
        st->characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &st->characters_len);
        st->target = calloc(n ? n : 1, sizeof(Coord));
        if (!st->target) {
            fputs("glyphfx: out of memory (unstable)\n", stderr);
            abort();
        }
    }

    if (st->phase == UNSTABLE_RUMBLE) {
        if (st->current_rumble_steps < st->max_rumble_steps) {
            if (st->current_rumble_steps > 30 && st->current_rumble_steps % st->rumble_mod_delay == 0) {
                static const int64_t offsets[3] = {-1, 0, 1};
                int64_t row_offset = offsets[rng_choice_index(&ctx->rng, 3)];
                int64_t column_offset = offsets[rng_choice_index(&ctx->rng, 3)];
                const CharId *characters = st->characters;
                size_t characters_len = st->characters_len;
                for (size_t i = 0; i < characters_len; i++) {
                    CharId id = characters[i];
                    Motion *motion = &ctx->terminal.arena.items[id].motion;
                    Coord current = motion->current_coord;
                    motion_set_coordinate(motion, coord_new(current.column + column_offset,
                                                            current.row + row_offset));
                    engine_step_animation(ctx, self, id);
                }
                next_frame = engine_frame(ctx);
                for (size_t i = 0; i < characters_len; i++) {
                    CharId id = characters[i];
                    Coord jumbled = st->jumbled_coords[id];
                    motion_set_coordinate(&ctx->terminal.arena.items[id].motion, jumbled);
                }
                st->rumble_mod_delay -= 1;
                if (st->rumble_mod_delay < 1) {
                    st->rumble_mod_delay = 1;
                }
            } else {
                const CharId *characters = st->characters;
                size_t characters_len = st->characters_len;
                for (size_t i = 0; i < characters_len; i++) {
                    engine_step_animation(ctx, self, characters[i]);
                }
                next_frame = engine_frame(ctx);
            }
            st->current_rumble_steps += 1;
        } else {
            st->phase = UNSTABLE_EXPLOSION;
            const CharId *characters = st->characters;
            size_t characters_len = st->characters_len;
            for (size_t i = 0; i < characters_len; i++) {
                set_target(st, ctx, characters[i], "explosion");
                engine_activate_path(ctx, self, characters[i], "explosion");
            }
            ac_clear(&ctx->active_characters);
            ac_extend(&ctx->active_characters, characters, characters_len);
        }
    }

    if (st->phase == UNSTABLE_EXPLOSION) {
        if (!ac_is_empty(&ctx->active_characters)) {
            engine_update(ctx, self);
            retain_travelling(st, ctx);
            next_frame = engine_frame(ctx);
        } else if (st->explosion_hold_time != 0) {
            st->explosion_hold_time -= 1;
            next_frame = engine_frame(ctx);
        } else {
            st->phase = UNSTABLE_REASSEMBLY;
            const CharId *characters = st->characters;
            size_t characters_len = st->characters_len;
            for (size_t i = 0; i < characters_len; i++) {
                CharId id = characters[i];
                engine_activate_scene(ctx, self, id, "final");
                ac_insert(&ctx->active_characters, id);
                set_target(st, ctx, id, "reassembly");
                engine_activate_path(ctx, self, id, "reassembly");
            }
        }
    }

    if (st->phase == UNSTABLE_REASSEMBLY && !ac_is_empty(&ctx->active_characters)) {
        engine_update(ctx, self);
        retain_travelling(st, ctx);
        next_frame = engine_frame(ctx);
    }

    return next_frame;
}

static void unstable_destroy(Effect *self) {
    Unstable *st = self->state;
    if (!st) {
        return;
    }
    free(st->jumbled_coords);
    free(st->jumbled_present);
    free(st->character_final_color_map);
    free(st->final_present);
    free(st->character_start_color_map);
    free(st->start_present);
    free(st->characters);
    free(st->target);
    paint_free(st->paint);
    free(st);
    free(self);
}

static const EffectOps UNSTABLE_OPS = {unstable_build, unstable_next_frame, unstable_destroy, NULL};

Effect *unstable_make(const void *cfg) {
    Unstable *st = calloc(1, sizeof(Unstable));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const UnstableConfig *)cfg;
    effect->ops = &UNSTABLE_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec unstable_specs[] = {
    EF_SPEC("unstable-color", 0, EF_COLOR, offsetof(UnstableConfig, unstable_color)),
    EF_SPEC("explosion-ease", 0, EF_EASING, offsetof(UnstableConfig, explosion_ease)),
    EF_SPEC("explosion-speed", 0, EF_FLOAT_POS, offsetof(UnstableConfig, explosion_speed)),
    EF_SPEC("reassembly-ease", 0, EF_EASING, offsetof(UnstableConfig, reassembly_ease)),
    EF_SPEC("reassembly-speed", 0, EF_FLOAT_POS, offsetof(UnstableConfig, reassembly_speed)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(UnstableConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(UnstableConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(UnstableConfig, final_gradient_direction)),
};

const EffectEntry unstable_entry = {
    "unstable",
    unstable_specs,
    sizeof(unstable_specs) / sizeof(unstable_specs[0]),
    sizeof(UnstableConfig),
    unstable_config_defaults,
    unstable_free_config,
    unstable_make,
};
