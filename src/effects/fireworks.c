#include "effects/fireworks.h"

#include <math.h>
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
#include "engine/motion.h"
#include "engine/stage.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/pycompat.h"
#include "utils/strtab.h"

typedef struct {
    CharId *items;
    size_t len;
    size_t cap;
} IdVec;

// What the build draws at random for a character of a staged shell.
typedef struct {
    Coord explode;
    double speed;
    const LookRun *bloom;
    const LookRun *fall;
} Charge;

// A shell on its way up: its characters are one until it bursts.
typedef struct {
    Glide apex;
    size_t shell;
    uint32_t character_id;  // the highest, which is the one drawn
    int64_t ticks;
} Rocket;

// A character of a burst shell. It flies a line and then a curve, and after
// that a second path that is only a curve.
typedef struct {
    double from[2], turn[2], control[2], to[2];
    double near, bend, total;  // the line's length, the curve's, the path's
    const EaseCurve *curve;
    const double *factors;
    int64_t step, steps;
    int64_t fall_start;
    const LookRun *bloom;
    const LookRun *fall;
    Coord home;
    uint32_t character_id;
    bool falling;
} Spark;

#define FALL_TICKS 10

typedef struct {
    Coord from;  // the launch coordinate and the apex
    Coord apex;
    VisualHandle look;
} ShellPlan;

typedef struct {
    FireworksConfig config;
    IdVec *shells;
    size_t shells_len;
    size_t shells_cap;
    int64_t firework_volume;
    int64_t explode_distance;
    ColorPair *character_final_color_map;
    bool *final_present;
    size_t map_len;
    int64_t launch_delay;
    // Without input colours to respect, the show is drawn on a stage and no
    // character runs in the engine.
    bool staged;
    Stage stage;
    EaseCurve apex_curve, explode_curve, fall_curve;
    LookRuns blooms, falls;
    ShellPlan *plans;  // by shell
    Charge *charges;   // by arena slot
    VisualHandle white;
    Rocket *rockets;
    size_t rockets_len;
    Spark *sparks;
    size_t sparks_len;
} Fireworks;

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

static void idvec_push(IdVec *v, CharId id) {
    if (v->len == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 16;
        CharId *grown = realloc(v->items, cap * sizeof(CharId));
        if (!grown) {
            return;
        }
        v->items = grown;
        v->cap = cap;
    }
    v->items[v->len++] = id;
}

static void idvec_free(IdVec *v) {
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

static void shells_push(Fireworks *st, IdVec *shell) {
    if (st->shells_len == st->shells_cap) {
        size_t cap = st->shells_cap ? st->shells_cap * 2 : 8;
        IdVec *grown = realloc(st->shells, cap * sizeof(IdVec));
        if (!grown) {
            return;
        }
        st->shells = grown;
        st->shells_cap = cap;
    }
    st->shells[st->shells_len++] = *shell;
    memset(shell, 0, sizeof(*shell));
}

void fireworks_config_defaults(void *cfg_ptr) {
    FireworksConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    cfg->explode_anywhere = false;
    const char *colors[5] = {"88F7E2", "44D492", "F5EB67", "FFA15C", "FA233E"};
    for (size_t i = 0; i < 5; i++) {
        push_color_default(&cfg->firework_colors, colors[i]);
    }
    cfg->firework_symbol = malloc(2);
    strcpy(cfg->firework_symbol, "o");
    cfg->firework_volume = 0.05;
    cfg->launch_delay = 45;
    cfg->explode_distance = 0.2;
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "FFFFFF");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_HORIZONTAL;
}

void fireworks_free_config(void *cfg_ptr) {
    FireworksConfig *cfg = cfg_ptr;
    free(cfg->firework_colors.items);
    free(cfg->firework_symbol);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static int prepare_waypoints(Fireworks *st, Effect *self, EngineCtx *ctx) {
    FireworksConfig *cfg = &st->config;
    IdVec firework_shell;
    memset(&firework_shell, 0, sizeof(firework_shell));

    size_t chars_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &chars_len);
    int64_t canvas_bottom = ctx->terminal.canvas.bottom;
    int64_t canvas_top = ctx->terminal.canvas.top;
    int64_t canvas_right = ctx->terminal.canvas.right;

    int64_t origin_x = 0;
    Coord origin_coord = coord_new(0, 0);
    CoordVec explode_waypoint_coords;
    coordvec_init(&explode_waypoint_coords);

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    int rc = 0;
    for (size_t ci = 0; ci < chars_len && rc == 0; ci++) {
        CharId id = characters[ci];
        if ((int64_t)firework_shell.len == st->firework_volume || firework_shell.len == 0) {
            origin_x = rng_randrange(&ctx->rng, 0, canvas_right);
            shells_push(st, &firework_shell);
            int64_t min_row = !cfg->explode_anywhere ? ctx->terminal.arena.items[id].input_coord.row
                                                     : canvas_bottom;
            int64_t origin_y = rng_randrange(&ctx->rng, min_row, canvas_top + 1);
            origin_coord = coord_new(origin_x, origin_y);
            coordvec_free(&explode_waypoint_coords);
            explode_waypoint_coords = find_coords_in_circle(origin_coord, st->explode_distance);
        }
        if (st->staged) {
            // Its shell is pushed once full, as number shells_len.
            st->plans[st->shells_len] = (ShellPlan){coord_new(origin_x, canvas_bottom), origin_coord, 0};
            Charge *charge = &st->charges[id];
            charge->speed = rng_uniform(&ctx->rng, 0.2, 0.4);
            charge->explode =
                explode_waypoint_coords.items[rng_choice_index(&ctx->rng, explode_waypoint_coords.len)];
            idvec_push(&firework_shell, id);
            continue;
        }
        Coord input_coord = ctx->terminal.arena.items[id].input_coord;

        motion_set_coordinate(&ctx->terminal.arena.items[id].motion, coord_new(origin_x, canvas_bottom));
        const char *apex_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.35, true, easing_named(EASE_OUT_EXPO), true,
                            2, 0, false, "apex_pth", &apex_path) != 0) {
            rc = -1;
            break;
        }
        Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, apex_path);
        Waypoint wp;
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(p, origin_coord, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);
        Coord apex_wpt_coord = origin_coord;

        double explode_speed = rng_uniform(&ctx->rng, 0.2, 0.4);
        const char *explode_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, explode_speed, true, easing_named(EASE_OUT_CIRC),
                            true, 2, 0, false, "", &explode_path) != 0) {
            rc = -1;
            break;
        }
        Coord explode_wpt_coord =
            explode_waypoint_coords.items[rng_choice_index(&ctx->rng, explode_waypoint_coords.len)];
        p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, explode_path);
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(p, explode_wpt_coord, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        Coord bloom_control_point =
            extrapolate_along_ray(apex_wpt_coord, explode_wpt_coord, (double)py_floor_div(st->explode_distance, 2));
        int64_t bloom_row = bloom_control_point.row - 7;
        if (bloom_row < 1) {
            bloom_row = 1;
        }
        Coord bloom_wpt_coord = coord_new(bloom_control_point.column, bloom_row);
        p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, explode_path);
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(p, bloom_wpt_coord, &bloom_control_point, 1, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        const char *input_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.6, true, easing_named(EASE_IN_OUT_QUART), true,
                            2, 0, false, "input_pth", &input_path) != 0) {
            rc = -1;
            break;
        }
        Coord input_control_point = coord_new(bloom_wpt_coord.column, 1);
        p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, input_path);
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(p, input_coord, &input_control_point, 1, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        CallerKey caller;
        EventAction action;
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_PATH;
        caller.id = "apex_pth";
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_ACTIVATE_PATH;
        action.has_id = true;
        action.id = explode_path;
        if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
            rc = -1;
        }
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_PATH;
        caller.id = explode_path;
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_ACTIVATE_PATH;
        action.has_id = true;
        action.id = "input_pth";
        if (rc == 0 && engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
            rc = -1;
        }
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_PATH;
        caller.id = "input_pth";
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_SET_LAYER;
        action.layer = 0;
        if (rc == 0 && engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
            rc = -1;
        }

        if (rc == 0) {
            engine_activate_path(ctx, self, id, "apex_pth");
            idvec_push(&firework_shell, id);
        }

    }

    free(characters);
    coordvec_free(&explode_waypoint_coords);
    if (rc == 0 && firework_shell.len > 0) {
        shells_push(st, &firework_shell);
    } else {
        idvec_free(&firework_shell);
    }
    return rc;
}

static int prepare_scenes(Fireworks *st, Effect *self, EngineCtx *ctx) {
    FireworksConfig *cfg = &st->config;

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
    size_t chars_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &chars_len);

    size_t arena_len = ctx->terminal.arena.len;
    st->map_len = arena_len;
    st->character_final_color_map = calloc(arena_len ? arena_len : 1, sizeof(ColorPair));
    st->final_present = calloc(arena_len ? arena_len : 1, sizeof(bool));
    for (size_t i = 0; i < chars_len; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        ColorPair pair;
        memset(&pair, 0, sizeof(pair));
        if (dynamic) {
            pair.has_fg = ch->animation.has_input_fg;
            pair.fg = ch->animation.input_fg_color;
            pair.has_bg = ch->animation.has_input_bg;
            pair.bg = ch->animation.input_bg_color;
        } else {
            const Color *mapped = coordcolormap_get(&mapping, ch->input_coord);
            pair.has_fg = true;
            if (mapped) {
                pair.fg = *mapped;
            }
        }
        if ((size_t)id < st->map_len) {
            st->character_final_color_map[id] = pair;
            st->final_present[id] = true;
        }
    }
    free(characters);

    Color white;
    color_from_hex("FFFFFF", &white);

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    int rc = 0;
    for (size_t si = 0; si < st->shells_len && rc == 0; si++) {
        IdVec *shell = &st->shells[si];
        Color shell_color = cfg->firework_colors.items[rng_choice_index(&ctx->rng, cfg->firework_colors.len)];
        Gradient shell_gradient;
        Color sstops[3] = {shell_color, white, shell_color};
        if (gradient_with_steps(sstops, 3, 5, false, &shell_gradient) != 0) {
            rc = -1;
            break;
        }
        if (st->staged) {
            st->plans[si].look = look_of(&ctx->terminal, strtab_handle(cfg->firework_symbol), &shell_color);
        }
        for (size_t ii = 0; ii < shell->len && rc == 0 && st->staged; ii++) {
            CharId id = shell->items[ii];
            SymbolId symbol = strtab_interned_handle(ctx->terminal.arena.items[id].input_symbol);
            Charge *charge = &st->charges[id];
            charge->bloom = stage_runs_find(&st->blooms, symbol, &shell_color, &shell_color);
            if (!charge->bloom) {
                charge->bloom = stage_runs_add(&st->blooms, symbol, &shell_color, &shell_color,
                                              shell_gradient.spectrum, shell_gradient.len);
            }
            charge->fall =
                stage_runs_fade(&st->falls, symbol, &shell_color, &st->character_final_color_map[id].fg, 15);
            if (!charge->bloom || !charge->fall) {
                rc = -1;
            }
        }
        for (size_t ii = 0; ii < shell->len && rc == 0 && !st->staged; ii++) {
            CharId id = shell->items[ii];
            EffectCharacter *ch = &ctx->terminal.arena.items[id];
            const char *input_symbol = ch->input_symbol;
            bool has_input_fg = ch->animation.has_input_fg;
            Color input_fg = ch->animation.input_fg_color;
            bool has_input_bg = ch->animation.has_input_bg;
            Color input_bg = ch->animation.input_bg_color;
            bool uses_pre = ch->uses_input_preexisting_colors;

            const char *launch_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                         SYNC_DISTANCE, false, no_ease, "", uses_pre);
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, launch_scn);
            VisualParams vp;
            memset(&vp, 0, sizeof(vp));
            vp.has_colors = true;
            vp.colors.has_fg = true;
            vp.colors.fg = shell_color;
            if (scene_add_frame(scene, cfg->firework_symbol, 2, &vp) != 0) {
                rc = -1;
            }
            memset(&vp, 0, sizeof(vp));
            vp.has_colors = true;
            vp.colors.has_fg = true;
            vp.colors.fg = white;
            if (rc == 0 && scene_add_frame(scene, cfg->firework_symbol, 1, &vp) != 0) {
                rc = -1;
            }
            if (rc == 0) {
                scene_wake(scene);
                scene->is_looping = true;
            }

            const char *bloom_scn = NULL;
            if (rc == 0) {
                bloom_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, true, SYNC_STEP,
                                                false, no_ease, "", uses_pre);
                Scene *bloom = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, bloom_scn);
                for (size_t j = 0; j < shell_gradient.len && rc == 0; j++) {
                    VisualParams bvp;
                    memset(&bvp, 0, sizeof(bvp));
                    bvp.has_colors = true;
                    bvp.colors.has_fg = true;
                    bvp.colors.fg = shell_gradient.spectrum[j];
                    if (scene_add_frame(bloom, input_symbol, 2, &bvp) != 0) {
                        rc = -1;
                    }
                }
            }

            const char *fall_scn = NULL;
            if (rc == 0) {
                fall_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                               SYNC_DISTANCE, false, no_ease, "fall_scn", uses_pre);
                Scene *fall = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, fall_scn);
                if (dynamic) {
                    Gradient fg_gradient;
                    Gradient bg_gradient;
                    bool has_fg_grad = false;
                    bool has_bg_grad = false;
                    if (has_input_fg) {
                        Color fstops[2] = {shell_color, input_fg};
                        if (gradient_with_steps(fstops, 2, 15, false, &fg_gradient) != 0) {
                            rc = -1;
                        } else {
                            has_fg_grad = true;
                        }
                    }
                    if (rc == 0 && has_input_bg) {
                        Color bstops[2] = {shell_color, input_bg};
                        if (gradient_with_steps(bstops, 2, 15, false, &bg_gradient) != 0) {
                            rc = -1;
                        } else {
                            has_bg_grad = true;
                        }
                    }
                    if (rc == 0) {
                        if (has_fg_grad || has_bg_grad) {
                            const char *syms[1] = {input_symbol};
                            if (scene_apply_gradient_to_symbols(fall, syms, 1, 10, has_fg_grad ? &fg_gradient : NULL,
                                                                has_bg_grad ? &bg_gradient : NULL) != 0) {
                                rc = -1;
                            }
                        } else {
                            VisualParams dvp;
                            memset(&dvp, 0, sizeof(dvp));
                            dvp.has_colors = true;
                            if (scene_add_frame(fall, input_symbol, 10, &dvp) != 0) {
                                rc = -1;
                            }
                        }
                    }
                    if (has_fg_grad) {
                        gradient_free(&fg_gradient);
                    }
                    if (has_bg_grad) {
                        gradient_free(&bg_gradient);
                    }
                } else {
                    Color final_fg = st->character_final_color_map[id].fg;
                    Gradient fall_gradient;
                    Color fstops[2] = {shell_color, final_fg};
                    if (gradient_with_steps(fstops, 2, 15, false, &fall_gradient) != 0) {
                        rc = -1;
                    } else {
                        const char *syms[1] = {input_symbol};
                        if (scene_apply_gradient_to_symbols(fall, syms, 1, 10, &fall_gradient, NULL) != 0) {
                            rc = -1;
                        }
                        gradient_free(&fall_gradient);
                    }
                }
            }

            if (rc == 0) {
                engine_activate_scene(ctx, self, id, launch_scn);
                CallerKey caller;
                EventAction action;
                memset(&caller, 0, sizeof(caller));
                caller.kind = CALLER_PATH;
                caller.id = "apex_pth";
                memset(&action, 0, sizeof(action));
                action.kind = ACTION_ACTIVATE_SCENE;
                action.has_id = true;
                action.id = bloom_scn;
                if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
                    rc = -1;
                }
                memset(&caller, 0, sizeof(caller));
                caller.kind = CALLER_PATH;
                caller.id = "input_pth";
                memset(&action, 0, sizeof(action));
                action.kind = ACTION_ACTIVATE_SCENE;
                action.has_id = true;
                action.id = fall_scn;
                if (rc == 0 && engine_register_event(ctx, id, EVENT_PATH_ACTIVATED, &caller, &action) != 0) {
                    rc = -1;
                }
            }
        }
        gradient_free(&shell_gradient);
    }

    coordcolormap_free(&mapping);
    gradient_free(&final_gradient);
    return rc;
}

static int show_init(Fireworks *st, EngineCtx *ctx) {
    Terminal *t = &ctx->terminal;
    size_t n = t->input_characters_len;
    st->staged = true;
    ease_curve_init(&st->apex_curve, easing_named(EASE_OUT_EXPO));
    ease_curve_init(&st->explode_curve, easing_named(EASE_OUT_CIRC));
    ease_curve_init(&st->fall_curve, easing_named(EASE_IN_OUT_QUART));
    stage_runs_init(&st->blooms, t);
    stage_runs_init(&st->falls, t);
    Color white;
    color_from_hex("FFFFFF", &white);
    st->white = look_of(t, strtab_handle(st->config.firework_symbol), &white);
    st->plans = calloc(n + 2, sizeof(ShellPlan));
    st->charges = calloc(t->arena.len + 1, sizeof(Charge));
    st->rockets = malloc((n + 1) * sizeof(Rocket));
    st->sparks = malloc((n + 1) * sizeof(Spark));
    return st->plans && st->charges && st->rockets && st->sparks && stage_init(&st->stage, t, n) == 0 ? 0 : -1;
}

static inline void point_set(double to[2], Coord at) {
    to[0] = (double)at.column;
    to[1] = (double)at.row;
}

static void spark_path(Spark *spark, EaseCurve *curve, double speed) {
    spark->total = spark->bend + spark->near;
    spark->step = 0;
    spark->steps = py_round_half_even(spark->total / speed);
    spark->curve = curve;
    spark->factors = ease_curve_get(curve, spark->steps);
}

static void spark_explode(Fireworks *st, Spark *spark, const Charge *charge, Coord at, Coord apex) {
    Coord control = extrapolate_along_ray(apex, charge->explode, (double)py_floor_div(st->explode_distance, 2));
    Coord bloom = coord_new(control.column, control.row - 7 < 1 ? 1 : control.row - 7);
    point_set(spark->from, at);
    point_set(spark->turn, charge->explode);
    point_set(spark->control, control);
    point_set(spark->to, bloom);
    spark->near = find_length_of_line(at, charge->explode, true);
    spark->bend = find_length_of_bezier_curve(charge->explode, &control, 1, bloom);
    spark->bloom = charge->bloom;
    spark->fall = charge->fall;
    spark->falling = false;
    spark_path(spark, &st->explode_curve, charge->speed);
}

static void spark_fall(Fireworks *st, Spark *spark, Spot spot) {
    Coord at = coord_new(spot.column, spot.row);
    // The control point is under the bloom, which ended the last path.
    Coord control = coord_new((int64_t)spark->to[0], 1);
    point_set(spark->turn, at);
    point_set(spark->control, control);
    point_set(spark->to, spark->home);
    spark->near = 0.0;
    spark->bend = find_length_of_bezier_curve(at, &control, 1, spark->home);
    spark->falling = true;
    spark->fall_start = st->stage.now;
    spark_path(spark, &st->fall_curve, 0.6);
}

static inline Spot spark_step(Spark *spark) {
    if (spark->steps == 0) {
        Spot end = {(int32_t)spark->to[0], (int32_t)spark->to[1]};
        return end;
    }
    spark->step++;
    double distance = ease_curve_at(spark->curve, spark->factors, spark->step, spark->steps) * spark->total;
    if (distance <= spark->near) return spot_on_line(spark->from, spark->turn, distance / spark->near);
    distance -= spark->near;
    double t = spark->bend == 0.0 ? 0.0 : segment_share(distance, spark->bend);
    return spot_on_curve(spark->turn, spark->control, spark->to, t);
}

// The bloom follows the steps of the path it plays over.
static inline VisualHandle spark_bloom(const Spark *spark) {
    double step = spark->step > 1 ? (double)spark->step : 1.0;
    double steps = spark->steps > 1 ? (double)spark->steps : 1.0;
    size_t last = spark->bloom->len - 1;
    size_t at = (size_t)round_half_even_32((double)last * (step / steps));
    return spark->bloom->looks[at < last ? at : last];
}

static void rocket_launch(Fireworks *st, const EngineCtx *ctx, size_t shell) {
    const IdVec *members = &st->shells[shell];
    if (!members->len) return;
    Rocket *rocket = &st->rockets[st->rockets_len++];
    rocket->shell = shell;
    rocket->ticks = 0;
    rocket->character_id = 0;
    for (size_t i = 0; i < members->len; i++) {
        uint32_t character_id = ctx->terminal.arena.items[members->items[i]].character_id;
        if (character_id > rocket->character_id) rocket->character_id = character_id;
    }
    glide_start(&rocket->apex, &st->apex_curve, 0.35, st->plans[shell].from, st->plans[shell].apex);
}

static void rocket_burst(Fireworks *st, const EngineCtx *ctx, const Rocket *rocket, Spot at) {
    IdVec *members = &st->shells[rocket->shell];
    for (size_t i = 0; i < members->len; i++) {
        const EffectCharacter *ch = &ctx->terminal.arena.items[members->items[i]];
        Spark *spark = &st->sparks[st->sparks_len++];
        spark->character_id = ch->character_id;
        spark->home = ch->input_coord;
        spark_explode(st, spark, &st->charges[members->items[i]], coord_new(at.column, at.row),
                      st->plans[rocket->shell].apex);
        stage_put(&st->stage, stage_cell(&st->stage, at.column, at.row), stage_rank(2, spark->character_id),
                  spark_bloom(spark));
    }
    idvec_free(members);
}

static void fireworks_draw(Fireworks *st, const EngineCtx *ctx) {
    Stage *s = &st->stage;
    stage_begin(s);
    for (size_t i = 0; i < st->sparks_len;) {
        Spark *spark = &st->sparks[i];
        Spot at = spark_step(spark);
        uint32_t cell = stage_cell(s, at.column, at.row);
        bool over = spark->step == spark->steps;
        if (over && spark->falling) {
            stage_land(s, cell, stage_rank(0, spark->character_id), spark->fall, FALL_TICKS, spark->fall_start);
            *spark = st->sparks[--st->sparks_len];
            continue;
        }
        if (over) spark_fall(st, spark, at);
        stage_put(s, cell, stage_rank(2, spark->character_id),
                  spark->falling ? look_run_at(spark->fall, s->now - spark->fall_start, FALL_TICKS)
                                 : spark_bloom(spark));
        i++;
    }
    for (size_t i = 0; i < st->rockets_len;) {
        Rocket *rocket = &st->rockets[i];
        Spot at = glide_step(&rocket->apex);
        if (glide_over(&rocket->apex)) {
            rocket_burst(st, ctx, rocket, at);
            *rocket = st->rockets[--st->rockets_len];
            continue;
        }
        // Two ticks in the shell's colour, one in white.
        VisualHandle look = rocket->ticks++ % 3 < 2 ? st->plans[rocket->shell].look : st->white;
        stage_put(s, stage_cell(s, at.column, at.row), stage_rank(2, rocket->character_id), look);
        i++;
    }
    stage_end(s);
}

static int fireworks_build(Effect *self, EngineCtx *ctx) {
    Fireworks *st = self->state;
    FireworksConfig *cfg = &st->config;

    int64_t volume = py_round_half_even(cfg->firework_volume * (double)ctx->terminal.input_characters_len);
    st->firework_volume = volume < 1 ? 1 : volume;
    int64_t dist = py_round_half_even((double)ctx->terminal.canvas.right * cfg->explode_distance);
    if (dist < 1) {
        dist = 1;
    }
    if (dist > 15) {
        dist = 15;
    }
    st->explode_distance = dist;
    st->launch_delay = 0;

    if (ctx->terminal.config.existing_color_handling == EXISTING_COLOR_IGNORE && show_init(st, ctx) != 0) {
        return -1;
    }
    if (prepare_waypoints(st, self, ctx) != 0) {
        return -1;
    }
    return prepare_scenes(st, self, ctx);
}

static const char *fireworks_next_frame(Effect *self, EngineCtx *ctx) {
    Fireworks *st = self->state;
    if (st->shells_len > 0 || !ac_is_empty(&ctx->active_characters) || st->rockets_len > 0 || st->sparks_len > 0 ||
        st->stage.fades_len > 0) {
        if (st->shells_len > 0 && st->launch_delay <= 0) {
            size_t shell = --st->shells_len;
            if (st->staged) {
                rocket_launch(st, ctx, shell);
            } else {
                IdVec *group = &st->shells[shell];
                for (size_t i = 0; i < group->len; i++) {
                    terminal_set_character_visibility(&ctx->terminal, group->items[i], true);
                    ac_insert(&ctx->active_characters, group->items[i]);
                }
                idvec_free(group);
            }
            st->launch_delay = (int64_t)((double)st->config.launch_delay * rng_uniform(&ctx->rng, 0.5, 1.5));
        }
        st->launch_delay -= 1;
        if (st->staged) {
            fireworks_draw(st, ctx);
        } else {
            engine_update(ctx, self);
        }
        return engine_frame(ctx);
    }
    return NULL;
}

static void fireworks_destroy(Effect *self) {
    Fireworks *st = self->state;
    if (!st) {
        return;
    }
    // Shells in the air hold on to their characters until they burst.
    for (size_t i = 0; i < st->rockets_len; i++) {
        idvec_free(&st->shells[st->rockets[i].shell]);
    }
    for (size_t i = 0; i < st->shells_len; i++) {
        idvec_free(&st->shells[i]);
    }
    stage_free(&st->stage);
    ease_curve_free(&st->apex_curve);
    ease_curve_free(&st->explode_curve);
    ease_curve_free(&st->fall_curve);
    stage_runs_free(&st->blooms);
    stage_runs_free(&st->falls);
    free(st->plans);
    free(st->charges);
    free(st->rockets);
    free(st->sparks);
    free(st->shells);
    free(st->character_final_color_map);
    free(st->final_present);
    free(st);
    free(self);
}

static const EffectOps FIREWORKS_OPS = {fireworks_build, fireworks_next_frame, fireworks_destroy, NULL};

Effect *fireworks_make(const void *cfg) {
    Fireworks *st = calloc(1, sizeof(Fireworks));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const FireworksConfig *)cfg;
    effect->ops = &FIREWORKS_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec fireworks_specs[] = {
    EF_SPEC("explode-anywhere", 0, EF_FLAG, offsetof(FireworksConfig, explode_anywhere)),
    EF_SPEC("firework-colors", 0, EF_COLOR_LIST, offsetof(FireworksConfig, firework_colors)),
    EF_SPEC("firework-symbol", 0, EF_SYMBOL, offsetof(FireworksConfig, firework_symbol)),
    EF_SPEC("firework-volume", 0, EF_RATIO_NONNEG, offsetof(FireworksConfig, firework_volume)),
    EF_SPEC("launch-delay", 0, EF_NONNEG_INT, offsetof(FireworksConfig, launch_delay)),
    EF_SPEC("explode-distance", 0, EF_RATIO_NONNEG, offsetof(FireworksConfig, explode_distance)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(FireworksConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(FireworksConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(FireworksConfig, final_gradient_direction)),
};

const EffectEntry fireworks_entry = {
    "fireworks",
    fireworks_specs,
    sizeof(fireworks_specs) / sizeof(fireworks_specs[0]),
    sizeof(FireworksConfig),
    fireworks_config_defaults,
    fireworks_free_config,
    fireworks_make,
};
