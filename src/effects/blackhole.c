#include "effects/blackhole.h"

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
#include "engine/stage.h"
#include "engine/motion.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/pycompat.h"
#include "utils/strtab.h"

typedef enum {
    BH_FORMING,
    BH_CONSUMING,
    BH_COLLAPSING,
    BH_EXPLODING,
    BH_COMPLETE,
} BhPhase;

typedef struct {
    CharId *items;
    size_t len;
    size_t cap;
} IdVec;

#define STAR_SYMBOLS 7
#define STAR_SHADES 7
#define COOL_TICKS 20

// A star drawn on the stage, and the character it turns into: it is pulled into
// the hole, thrown out near its place and drifts home.
typedef struct {
    Glide path;
    union {
        const LookRun *consumed;
        const LookRun *cooling;
    } looks;
    Coord next;    // where the path after this one leads
    double speed;  // and how fast
    int64_t cooling_start;
    uint32_t character_id;
    uint32_t layer;
    bool drifting;
} Star;

typedef struct {
    BlackholeConfig config;
    IdVec blackhole_chars;
    IdVec awaiting_consumption;
    int64_t blackhole_radius;
    Color *character_final_color_map;
    bool *character_final_present;
    size_t map_len;
    int64_t formation_delay;
    int64_t f_delay;
    BhPhase phase;
    IdVec awaiting_blackhole;
    bool *in_ring;  // by arena slot
    // Without input colours to respect, all but the ring's few characters are
    // drawn on a stage, and those too once they have exploded.
    bool staged;
    Stage stage;
    EaseCurve singularity_curve, nearby_curve, drift_curve;
    LookRun *consumed[STAR_SYMBOLS * STAR_SHADES];
    LookRuns coolings;
    Star *stars;      // the flying ones, or all that wait for the hole to form
    size_t stars_len;
} Blackhole;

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

static CharId idvec_remove0(IdVec *v) {
    CharId value = v->items[0];
    for (size_t i = 1; i < v->len; i++) {
        v->items[i - 1] = v->items[i];
    }
    v->len -= 1;
    return value;
}

static IdVec idvec_clone(const IdVec *src) {
    IdVec out;
    out.items = NULL;
    out.len = 0;
    out.cap = 0;
    if (src->len) {
        out.items = malloc(src->len * sizeof(CharId));
        memcpy(out.items, src->items, src->len * sizeof(CharId));
        out.len = src->len;
        out.cap = src->len;
    }
    return out;
}

static void idvec_free(IdVec *v) {
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

static int gradient_pair(Color a, Color b, int64_t steps, Gradient *out) {
    Color stops[2] = {a, b};
    return gradient_with_steps(stops, 2, steps, false, out);
}

static bool blackhole_contains(const Blackhole *st, CharId id) {
    return st->in_ring[id];
}

void blackhole_config_defaults(void *cfg_ptr) {
    BlackholeConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    color_from_hex("ffffff", &cfg->blackhole_color);
    const char *stars[6] = {"ffcc0d", "ff7326", "ff194d", "bf2669", "702a8c", "049dbf"};
    for (size_t i = 0; i < 6; i++) {
        push_color_default(&cfg->star_colors, stars[i]);
    }
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "ffffff");
    push_int_default(&cfg->final_gradient_steps, 9);
    cfg->final_gradient_direction = GRADIENT_DIAGONAL;
}

void blackhole_free_config(void *cfg_ptr) {
    BlackholeConfig *cfg = cfg_ptr;
    free(cfg->star_colors.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static int blackhole_stage_init(Blackhole *st, EngineCtx *ctx) {
    st->staged = true;
    ease_curve_init(&st->singularity_curve, easing_named(EASE_IN_EXPO));
    ease_curve_init(&st->nearby_curve, easing_named(EASE_OUT_EXPO));
    ease_curve_init(&st->drift_curve, easing_named(EASE_IN_CUBIC));
    stage_runs_init(&st->coolings, &ctx->terminal);
    size_t n = ctx->terminal.input_characters_len;
    st->stars = malloc((n + 1) * sizeof(Star));
    return st->stars && stage_init(&st->stage, &ctx->terminal, n) == 0 ? 0 : -1;
}

// A star's looks on its way into the hole: fading to black, then gone.
static const LookRun *consumed_looks(Blackhole *st, const Terminal *t, size_t symbol, const char *name, size_t shade,
                                     Color color, Color black) {
    LookRun **slot = &st->consumed[symbol * STAR_SHADES + shade];
    if (*slot) return *slot;
    Gradient fade;
    if (gradient_pair(color, black, 10, &fade) != 0) return NULL;
    LookRun *run = malloc(sizeof(*run) + (fade.len + 1) * sizeof(VisualHandle));
    if (run) {
        SymbolId id = strtab_handle(name);
        for (size_t i = 0; i < fade.len; i++) run->looks[i] = look_of(t, id, &fade.spectrum[i]);
        VisualParams blank;
        memset(&blank, 0, sizeof(blank));
        run->looks[fade.len] = visual_make(" ", &blank);
        run->len = fade.len + 1;
        *slot = run;
    }
    gradient_free(&fade);
    return run;
}

static int blackhole_prepare(Blackhole *st, EngineCtx *ctx, Effect *self) {
    static const char *star_symbols[STAR_SYMBOLS] = {"*", "'", "`", "¤", "•", "°", "·"};
    Color sc1, sc2;
    color_from_hex("#4a4a4d", &sc1);
    color_from_hex("#ffffff", &sc2);
    Color sf_stops[2] = {sc1, sc2};
    Gradient starfield;
    if (gradient_with_steps(sf_stops, 2, 6, false, &starfield) != 0) {
        return -1;
    }

    IdVec available;
    available.items = NULL;
    available.len = 0;
    available.cap = 0;
    for (size_t i = 0; i < ctx->terminal.input_characters_len; i++) {
        idvec_push(&available, ctx->terminal.input_characters[i]);
    }
    while ((int64_t)st->blackhole_chars.len < st->blackhole_radius * 3 && available.len > 0) {
        int64_t index = rng_randrange(&ctx->rng, 0, (int64_t)available.len);
        idvec_push(&st->blackhole_chars, available.items[index]);
        st->in_ring[available.items[index]] = true;
        for (size_t i = (size_t)index; i + 1 < available.len; i++) {
            available.items[i] = available.items[i + 1];
        }
        available.len -= 1;
    }
    idvec_free(&available);

    int64_t count = (int64_t)st->blackhole_chars.len;
    CoordVec ring = find_coords_on_circle(ctx->terminal.canvas.center, st->blackhole_radius, count, true);

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    int rc = 0;
    for (int64_t pi = 0; pi < count && rc == 0; pi++) {
        CharId id = st->blackhole_chars.items[pi];
        Coord starting_pos = ring.items[pi];
        const char *blackhole_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.7, true,
                            easing_named(EASE_IN_OUT_SINE), false, 0, 0, false, "blackhole",
                            &blackhole_path) != 0) {
            rc = -1;
            break;
        }
        Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, blackhole_path);
        Waypoint wp;
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(p, starting_pos, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        bool uses_pre = ctx->terminal.arena.items[id].uses_input_preexisting_colors;
        const char *blackhole_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                        SYNC_DISTANCE, false, no_ease, "blackhole", uses_pre);
        Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, blackhole_scn);
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        vp.colors.has_fg = true;
        vp.colors.fg = st->config.blackhole_color;
        if (scene_add_frame(scene, "*", 1, &vp) != 0) {
            rc = -1;
            break;
        }

        CallerKey caller;
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_PATH;
        caller.id = blackhole_path;
        EventAction action;
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_SET_LAYER;
        action.layer = 1;
        if (engine_register_event(ctx, id, EVENT_PATH_ACTIVATED, &caller, &action) != 0) {
            rc = -1;
            break;
        }

        const char *rotation_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.45, false, no_ease, false, 0, 0, true,
                            "blackhole_rotation", &rotation_path) != 0) {
            rc = -1;
            break;
        }
        Path *rp = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, rotation_path);
        for (int64_t k = 0; k < count; k++) {
            Coord coord = ring.items[(pi + k) % count];
            char waypoint_id[32];
            snprintf(waypoint_id, sizeof(waypoint_id), "%zu", rp->waypoints_len);
            memset(&wp, 0, sizeof(wp));
            if (path_new_waypoint(rp, coord, NULL, 0, waypoint_id, &wp) != 0) {
                waypoint_free(&wp);
                rc = -1;
                break;
            }
            waypoint_free(&wp);
        }
    }
    coordvec_free(&ring);
    if (rc != 0) {
        gradient_free(&starfield);
        return -1;
    }

    size_t characters_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &characters_len);
    Coord canvas_center = ctx->terminal.canvas.center;
    Color black;
    color_from_hex("#000000", &black);

    for (size_t i = 0; i < characters_len && rc == 0; i++) {
        CharId id = characters[i];
        terminal_set_character_visibility(&ctx->terminal, id, true);
        size_t star_symbol_index = rng_choice_index(&ctx->rng, STAR_SYMBOLS);
        const char *star_symbol = star_symbols[star_symbol_index];
        size_t star_color_index = rng_choice_index(&ctx->rng, starfield.len);
        Color star_color = starfield.spectrum[star_color_index];

        if (st->staged && !blackhole_contains(st, id)) {
            const EffectCharacter *ch = &ctx->terminal.arena.items[id];
            const LookRun *looks = consumed_looks(st, &ctx->terminal, star_symbol_index, star_symbol,
                                                  star_color_index, star_color, black);
            if (!looks) {
                rc = -1;
                break;
            }
            Coord at = canvas_random_coord(&ctx->terminal.canvas, &ctx->rng, false, false);
            Star *star = &st->stars[st->stars_len++];
            star->looks.consumed = looks;
            star->character_id = ch->character_id;
            glide_start(&star->path, &st->singularity_curve, rng_uniform(&ctx->rng, 0.17, 0.30), at, canvas_center);
            stage_settle(&st->stage, stage_cell(&st->stage, (int32_t)at.column, (int32_t)at.row),
                         stage_rank(0, star->character_id), looks->looks[0]);
            idvec_push(&st->awaiting_consumption, id);
            continue;
        }

        bool uses_pre = ctx->terminal.arena.items[id].uses_input_preexisting_colors;
        const char *starting_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                       SYNC_DISTANCE, false, no_ease, "", uses_pre);
        Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, starting_scn);
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        vp.colors.has_fg = true;
        vp.colors.fg = star_color;
        if (scene_add_frame(scene, star_symbol, 1, &vp) != 0) {
            rc = -1;
            break;
        }
        engine_activate_scene(ctx, self, id, starting_scn);

        if (!blackhole_contains(st, id)) {
            Coord starfield_coord = canvas_random_coord(&ctx->terminal.canvas, &ctx->rng, false, false);
            double speed = rng_uniform(&ctx->rng, 0.17, 0.30);
            motion_set_coordinate(&ctx->terminal.arena.items[id].motion, starfield_coord);
            const char *singularity_path = NULL;
            if (motion_new_path(&ctx->terminal.arena.items[id].motion, speed, true, easing_named(EASE_IN_EXPO),
                                false, 0, 0, false, "singularity", &singularity_path) != 0) {
                rc = -1;
                break;
            }
            Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, singularity_path);
            Waypoint wp;
            memset(&wp, 0, sizeof(wp));
            if (path_new_waypoint(p, canvas_center, NULL, 0, "", &wp) != 0) {
                waypoint_free(&wp);
                rc = -1;
                break;
            }
            waypoint_free(&wp);

            const char *consumed_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                           SYNC_DISTANCE, false, no_ease, "", uses_pre);
            scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, consumed_scn);
            Color gm_stops[2] = {star_color, black};
            Gradient gm;
            if (gradient_with_steps(gm_stops, 2, 10, false, &gm) != 0) {
                rc = -1;
                break;
            }
            for (size_t j = 0; j < gm.len; j++) {
                VisualParams fvp;
                memset(&fvp, 0, sizeof(fvp));
                fvp.has_colors = true;
                fvp.colors.has_fg = true;
                fvp.colors.fg = gm.spectrum[j];
                if (scene_add_frame(scene, star_symbol, 1, &fvp) != 0) {
                    rc = -1;
                    break;
                }
            }
            gradient_free(&gm);
            if (rc != 0) {
                break;
            }
            VisualParams dvp;
            memset(&dvp, 0, sizeof(dvp));
            if (scene_add_frame(scene, " ", 1, &dvp) != 0) {
                rc = -1;
                break;
            }
            scene_wake(scene);
            scene->has_sync = true;
            scene->sync = SYNC_DISTANCE;

            CallerKey caller;
            memset(&caller, 0, sizeof(caller));
            caller.kind = CALLER_PATH;
            caller.id = singularity_path;
            EventAction action;
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_SET_LAYER;
            action.layer = 2;
            if (engine_register_event(ctx, id, EVENT_PATH_ACTIVATED, &caller, &action) != 0) {
                rc = -1;
                break;
            }
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_ACTIVATE_SCENE;
            action.has_id = true;
            action.id = consumed_scn;
            if (engine_register_event(ctx, id, EVENT_PATH_ACTIVATED, &caller, &action) != 0) {
                rc = -1;
                break;
            }
            idvec_push(&st->awaiting_consumption, id);
        }
    }
    free(characters);
    gradient_free(&starfield);
    if (rc != 0) {
        return -1;
    }
    rng_shuffle(&ctx->rng, st->awaiting_consumption.items, st->awaiting_consumption.len, sizeof(CharId));
    return 0;
}

static int blackhole_build(Effect *self, EngineCtx *ctx) {
    Blackhole *st = self->state;
    BlackholeConfig *cfg = &st->config;

    int64_t rw = py_round_half_even((double)ctx->terminal.canvas.width * 0.3);
    int64_t rh = py_round_half_even((double)ctx->terminal.canvas.height * 0.20);
    int64_t radius = rw < rh ? rw : rh;
    if (radius < 3) {
        radius = 3;
    }
    st->blackhole_radius = radius;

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

    size_t characters_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &characters_len);
    size_t arena_len = ctx->terminal.arena.len;
    st->map_len = arena_len;
    st->character_final_color_map = calloc(arena_len ? arena_len : 1, sizeof(Color));
    st->character_final_present = calloc(arena_len ? arena_len : 1, sizeof(bool));
    for (size_t i = 0; i < characters_len; i++) {
        CharId id = characters[i];
        Coord input_coord = ctx->terminal.arena.items[id].input_coord;
        const Color *mapped = coordcolormap_get(&final_gradient_mapping, input_coord);
        if ((size_t)id < st->map_len && mapped) {
            st->character_final_color_map[id] = *mapped;
            st->character_final_present[id] = true;
        }
    }
    free(characters);

    st->in_ring = calloc(arena_len ? arena_len : 1, sizeof(bool));
    int rc = st->in_ring ? 0 : -1;
    if (rc == 0 && ctx->terminal.config.existing_color_handling == EXISTING_COLOR_IGNORE) {
        rc = blackhole_stage_init(st, ctx);
    }
    if (rc == 0) {
        rc = blackhole_prepare(st, ctx, self);
    }

    int64_t bh_len = (int64_t)st->blackhole_chars.len;
    int64_t divisor = bh_len > 0 ? bh_len : 1;
    int64_t formation = py_floor_div(100, divisor);
    if (formation < 6) {
        formation = 6;
    }
    st->formation_delay = formation;
    st->f_delay = formation;
    st->phase = BH_FORMING;
    st->awaiting_blackhole = idvec_clone(&st->blackhole_chars);

    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);
    return rc;
}

static void blackhole_rotate(Blackhole *st, EngineCtx *ctx, Effect *self) {
    IdVec snapshot = idvec_clone(&st->blackhole_chars);
    for (size_t i = 0; i < snapshot.len; i++) {
        engine_activate_path(ctx, self, snapshot.items[i], "blackhole_rotation");
        ac_insert(&ctx->active_characters, snapshot.items[i]);
    }
    idvec_free(&snapshot);
}

static int blackhole_collapse(Blackhole *st, EngineCtx *ctx, Effect *self) {
    static const char *unstable_symbols[7] = {"◦", "◎", "◉", "●", "◉", "◎", "◦"};
    int64_t count = (int64_t)st->blackhole_chars.len;
    Coord center = ctx->terminal.canvas.center;
    CoordVec ring = find_coords_on_circle(center, st->blackhole_radius + 3, count, true);
    bool point_char_made = false;

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    IdVec snapshot = idvec_clone(&st->blackhole_chars);
    int rc = 0;
    for (size_t i = 0; i < snapshot.len && rc == 0; i++) {
        CharId id = snapshot.items[i];
        Coord next_pos = ring.items[0];
        for (size_t j = 1; j < ring.len; j++) {
            ring.items[j - 1] = ring.items[j];
        }
        ring.len -= 1;

        const char *expand_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.2, true, easing_named(EASE_IN_EXPO), false,
                            0, 0, false, "", &expand_path) != 0) {
            rc = -1;
            break;
        }
        Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, expand_path);
        Waypoint wp;
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(p, next_pos, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        const char *collapse_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.3, true, easing_named(EASE_IN_EXPO), false,
                            0, 0, false, "", &collapse_path) != 0) {
            rc = -1;
            break;
        }
        p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, collapse_path);
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(p, center, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        CallerKey caller;
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_PATH;
        caller.id = expand_path;
        EventAction action;
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_ACTIVATE_PATH;
        action.has_id = true;
        action.id = collapse_path;
        if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
            rc = -1;
            break;
        }

        if (!point_char_made) {
            bool uses_pre = ctx->terminal.arena.items[id].uses_input_preexisting_colors;
            const char *point_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                        SYNC_DISTANCE, false, no_ease, "", uses_pre);
            Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, point_scn);
            for (int r = 0; r < 3 && rc == 0; r++) {
                for (int s = 0; s < 7; s++) {
                    Color color = st->config.star_colors.items[rng_choice_index(&ctx->rng,
                                                                                st->config.star_colors.len)];
                    VisualParams vp;
                    memset(&vp, 0, sizeof(vp));
                    vp.has_colors = true;
                    vp.colors.has_fg = true;
                    vp.colors.fg = color;
                    if (scene_add_frame(scene, unstable_symbols[s], 3, &vp) != 0) {
                        rc = -1;
                        break;
                    }
                }
            }
            if (rc == 0) {
                CallerKey pc;
                memset(&pc, 0, sizeof(pc));
                pc.kind = CALLER_PATH;
                pc.id = collapse_path;
                memset(&action, 0, sizeof(action));
                action.kind = ACTION_ACTIVATE_SCENE;
                action.has_id = true;
                action.id = point_scn;
                if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &pc, &action) != 0) {
                    rc = -1;
                }
                memset(&action, 0, sizeof(action));
                action.kind = ACTION_SET_LAYER;
                action.layer = 3;
                if (rc == 0 && engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &pc, &action) != 0) {
                    rc = -1;
                }
            }
            point_char_made = true;
        }

        if (rc == 0) {
            engine_activate_path(ctx, self, id, expand_path);
            ac_insert(&ctx->active_characters, id);
        }
    }
    idvec_free(&snapshot);
    coordvec_free(&ring);
    return rc;
}

static int blackhole_explode(Blackhole *st, EngineCtx *ctx, Effect *self) {
    Color star_colors[6];
    color_from_hex("#ffcc0d", &star_colors[0]);
    color_from_hex("#ff7326", &star_colors[1]);
    color_from_hex("#ff194d", &star_colors[2]);
    color_from_hex("#bf2669", &star_colors[3]);
    color_from_hex("#702a8c", &star_colors[4]);
    color_from_hex("#049dbf", &star_colors[5]);

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    size_t characters_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &characters_len);

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    int rc = 0;
    for (size_t i = 0; i < characters_len && rc == 0; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        Coord input_coord = ch->input_coord;
        bool has_input_fg = ch->animation.has_input_fg;
        Color input_fg = ch->animation.input_fg_color;
        bool has_input_bg = ch->animation.has_input_bg;
        Color input_bg = ch->animation.input_bg_color;
        bool uses_pre = ch->uses_input_preexisting_colors;
        const char *input_symbol = ch->input_symbol;

        CoordVec circle = find_coords_on_circle(input_coord, 3, 5, true);
        int64_t nearby_index = rng_randrange(&ctx->rng, 0, 5);
        Coord nearby_coord = circle.items[(size_t)nearby_index];
        coordvec_free(&circle);

        double nearby_speed = (double)rng_randint(&ctx->rng, 3, 4) / 10.0;
        const char *nearby_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, nearby_speed, true, easing_named(EASE_OUT_EXPO),
                            false, 0, 0, false, "", &nearby_path) != 0) {
            rc = -1;
            break;
        }
        Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, nearby_path);
        Waypoint wp;
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(p, nearby_coord, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        double input_speed = (double)rng_randint(&ctx->rng, 4, 6) / 100.0;
        const char *input_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, input_speed, true, easing_named(EASE_IN_CUBIC),
                            false, 0, 0, false, "", &input_path) != 0) {
            rc = -1;
            break;
        }
        p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, input_path);
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(p, input_coord, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        Color explode_star_color = star_colors[rng_choice_index(&ctx->rng, 6)];
        const char *explode_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                      SYNC_DISTANCE, false, no_ease, "", uses_pre);
        Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, explode_scn);
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        vp.colors.has_fg = true;
        vp.colors.fg = explode_star_color;
        if (scene_add_frame(scene, input_symbol, 1, &vp) != 0) {
            rc = -1;
            break;
        }

        const char *cooling_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                      SYNC_DISTANCE, false, no_ease, "", uses_pre);
        scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, cooling_scn);
        const char *syms[1] = {input_symbol};
        if (dynamic && ctx->preexisting_colors_present) {
            if (!has_input_fg && !has_input_bg) {
                VisualParams dvp;
                memset(&dvp, 0, sizeof(dvp));
                dvp.has_colors = true;
                if (scene_add_frame(scene, input_symbol, 1, &dvp) != 0) {
                    rc = -1;
                }
            } else {
                Gradient cooling_fg, cooling_bg;
                bool has_cooling_fg = false, has_cooling_bg = false;
                if (has_input_fg) {
                    if (gradient_pair(explode_star_color, input_fg, 10, &cooling_fg) != 0) {
                        rc = -1;
                    } else {
                        has_cooling_fg = true;
                    }
                }
                if (rc == 0 && has_input_bg) {
                    if (gradient_pair(explode_star_color, input_bg, 10, &cooling_bg) != 0) {
                        rc = -1;
                    } else {
                        has_cooling_bg = true;
                    }
                }
                if (rc == 0) {
                    if (scene_apply_gradient_to_symbols(scene, syms, 1, 20,
                                                        has_cooling_fg ? &cooling_fg : NULL,
                                                        has_cooling_bg ? &cooling_bg : NULL) != 0) {
                        rc = -1;
                    }
                }
                if (has_cooling_fg) {
                    gradient_free(&cooling_fg);
                }
                if (has_cooling_bg) {
                    gradient_free(&cooling_bg);
                }
            }
        } else {
            Color final_color = st->character_final_color_map[id];
            Gradient cooling;
            if (gradient_pair(explode_star_color, final_color, 10, &cooling) != 0) {
                rc = -1;
            } else {
                if (scene_apply_gradient_to_symbols(scene, syms, 1, 20, &cooling, NULL) != 0) {
                    rc = -1;
                }
                gradient_free(&cooling);
            }
        }

        if (rc == 0) {
            CallerKey caller;
            memset(&caller, 0, sizeof(caller));
            caller.kind = CALLER_PATH;
            caller.id = nearby_path;
            EventAction action;
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_ACTIVATE_PATH;
            action.has_id = true;
            action.id = input_path;
            if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
                rc = -1;
            }
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_ACTIVATE_SCENE;
            action.has_id = true;
            action.id = cooling_scn;
            if (rc == 0 && engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
                rc = -1;
            }
        }
        if (rc == 0) {
            engine_activate_scene(ctx, self, id, explode_scn);
            engine_activate_path(ctx, self, id, nearby_path);
            ac_insert(&ctx->active_characters, id);
        }

    }
    free(characters);
    return rc;
}

// blackhole_explode on the stage, with its random numbers in its order.
static int blackhole_explode_staged(Blackhole *st, EngineCtx *ctx) {
    static const char *const star_hex[6] = {"#ffcc0d", "#ff7326", "#ff194d", "#bf2669", "#702a8c", "#049dbf"};
    Color star_colors[6];
    for (size_t i = 0; i < 6; i++) color_from_hex(star_hex[i], &star_colors[i]);
    // find_coords_on_circle(home, 3, 5), of which each character uses one point.
    double arms[5][2];
    double angle_step = 2.0 * M_PI / 5.0;
    for (size_t i = 0; i < 5; i++) {
        arms[i][0] = 3.0 * cos(angle_step * (double)i);
        arms[i][1] = 3.0 * sin(angle_step * (double)i);
    }

    Terminal *t = &ctx->terminal;
    size_t n = 0;
    CharId *characters = terminal_get_characters(t, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);
    stage_clear(&st->stage);
    int rc = 0;
    st->stars_len = 0;
    for (size_t i = 0; i < n && rc == 0; i++) {
        CharId id = characters[i];
        const EffectCharacter *ch = &t->arena.items[id];
        Star *star = &st->stars[st->stars_len++];
        double home[2] = {(double)ch->input_coord.column, (double)ch->input_coord.row};
        Spot nearby = spot_on_circle(home, arms[rng_randrange(&ctx->rng, 0, 5)]);
        double nearby_speed = (double)rng_randint(&ctx->rng, 3, 4) / 10.0;
        star->speed = (double)rng_randint(&ctx->rng, 4, 6) / 100.0;
        const Color *color = &star_colors[rng_choice_index(&ctx->rng, 6)];
        star->looks.cooling = stage_runs_fade(&st->coolings, strtab_interned_handle(ch->input_symbol), color,
                                             &st->character_final_color_map[id], 10);
        if (!star->looks.cooling) rc = -1;
        star->character_id = ch->character_id;
        star->next = ch->input_coord;
        star->drifting = false;
        // The stars ended in the hole, above the ring's characters but for one.
        bool ring = blackhole_contains(st, id);
        star->layer = ring ? (uint32_t)ch->layer : 2;
        glide_start(&star->path, &st->nearby_curve, nearby_speed,
                    ring ? ch->motion.current_coord : t->canvas.center, coord_new(nearby.column, nearby.row));
    }
    free(characters);
    return rc;
}

// Stars on their way into the hole.
static void stars_fall(Blackhole *st) {
    Stage *s = &st->stage;
    for (size_t i = 0; i < st->stars_len;) {
        Star *star = &st->stars[i];
        const LookRun *looks = star->looks.consumed;
        Spot at = glide_step(&star->path);
        uint32_t cell = stage_cell(s, at.column, at.row);
        uint32_t rank = stage_rank(2, star->character_id);
        if (glide_over(&star->path)) {
            stage_settle(s, cell, rank, looks->looks[looks->len - 1]);
            stage_put(s, cell, rank, looks->looks[looks->len - 1]);
            *star = st->stars[--st->stars_len];
            continue;
        }
        stage_put(s, cell, rank, looks->looks[synced_frame(star->path.length, star->path.reached, looks->len)]);
        i++;
    }
}

// And out of it again.
static void stars_drift(Blackhole *st) {
    Stage *s = &st->stage;
    for (size_t i = 0; i < st->stars_len;) {
        Star *star = &st->stars[i];
        Spot at = glide_step(&star->path);
        uint32_t cell = stage_cell(s, at.column, at.row);
        uint32_t rank = stage_rank(star->layer, star->character_id);
        if (glide_over(&star->path)) {
            if (star->drifting) {
                stage_land(s, cell, rank, star->looks.cooling, COOL_TICKS, star->cooling_start);
                *star = st->stars[--st->stars_len];
                continue;
            }
            glide_start(&star->path, &st->drift_curve, star->speed, coord_new(at.column, at.row), star->next);
            star->cooling_start = s->now;
            star->drifting = true;
        }
        stage_put(s, cell, rank,
                  star->drifting ? look_run_at(star->looks.cooling, s->now - star->cooling_start, COOL_TICKS)
                                 : star->looks.cooling->looks[0]);
        i++;
    }
}

static void blackhole_draw(Blackhole *st, const EngineCtx *ctx) {
    Stage *s = &st->stage;
    stage_begin(s);
    if (st->phase == BH_COMPLETE) {
        stars_drift(st);
    } else {
        // Until the hole has formed the stars stand still.
        if (st->awaiting_consumption.len == 0) stars_fall(st);
        for (size_t i = 0; i < st->blackhole_chars.len; i++) {
            const EffectCharacter *ch = &ctx->terminal.arena.items[st->blackhole_chars.items[i]];
            Coord at = ch->motion.current_coord;
            stage_put(s, stage_cell(s, (int32_t)at.column, (int32_t)at.row),
                      stage_rank((uint32_t)ch->layer, ch->character_id), ch->animation.current_visual);
        }
    }
    stage_end(s);
}

static const char *blackhole_next_frame(Effect *self, EngineCtx *ctx) {
    Blackhole *st = self->state;
    if (!ac_is_empty(&ctx->active_characters) || st->phase != BH_COMPLETE || st->stars_len > 0 ||
        st->stage.fades_len > 0) {
        switch (st->phase) {
            case BH_FORMING:
                if (st->awaiting_blackhole.len > 0) {
                    if (st->f_delay == 0) {
                        CharId next_char = idvec_remove0(&st->awaiting_blackhole);
                        engine_activate_path(ctx, self, next_char, "blackhole");
                        engine_activate_scene(ctx, self, next_char, "blackhole");
                        ac_insert(&ctx->active_characters, next_char);
                        st->f_delay = st->formation_delay;
                    } else {
                        st->f_delay -= 1;
                    }
                } else if (ac_is_empty(&ctx->active_characters)) {
                    blackhole_rotate(st, ctx, self);
                    st->phase = BH_CONSUMING;
                }
                break;
            case BH_CONSUMING:
                if (st->staged) {
                    if (st->awaiting_consumption.len > 0) {
                        stage_clear(&st->stage);
                        st->awaiting_consumption.len = 0;
                    } else if (st->stars_len == 0) {
                        st->phase = BH_COLLAPSING;
                    }
                } else if (st->awaiting_consumption.len > 0) {
                    IdVec snapshot = idvec_clone(&st->awaiting_consumption);
                    for (size_t i = 0; i < snapshot.len; i++) {
                        engine_activate_path(ctx, self, snapshot.items[i], "singularity");
                        ac_insert(&ctx->active_characters, snapshot.items[i]);
                    }
                    idvec_free(&snapshot);
                    st->awaiting_consumption.len = 0;
                } else {
                    CharId *snapshot = NULL;
                    size_t snapshot_len = 0;
                    ac_snapshot(&ctx->active_characters, &snapshot, &snapshot_len);
                    bool all_blackhole = true;
                    for (size_t i = 0; i < snapshot_len; i++) {
                        if (!blackhole_contains(st, snapshot[i])) {
                            all_blackhole = false;
                            break;
                        }
                    }
                    free(snapshot);
                    if (all_blackhole) {
                        st->phase = BH_COLLAPSING;
                    }
                }
                break;
            case BH_COLLAPSING: {
                int rc = blackhole_collapse(st, ctx, self);
                if (rc != 0) {
                    return NULL;
                }
                st->phase = BH_EXPLODING;
                break;
            }
            case BH_EXPLODING: {
                bool all_done = true;
                for (size_t i = 0; i < st->blackhole_chars.len; i++) {
                    EffectCharacter *ch = &ctx->terminal.arena.items[st->blackhole_chars.items[i]];
                    if (ch->motion.active_path != NULL || ch->animation.active_scene != NULL) {
                        all_done = false;
                        break;
                    }
                }
                if (all_done) {
                    int rc = st->staged ? blackhole_explode_staged(st, ctx) : blackhole_explode(st, ctx, self);
                    if (rc != 0) {
                        return NULL;
                    }
                    st->phase = BH_COMPLETE;
                }
                break;
            }
            case BH_COMPLETE:
                break;
        }
        engine_update(ctx, self);
        if (st->staged) {
            blackhole_draw(st, ctx);
        }
        return engine_frame(ctx);
    }
    return NULL;
}

static void blackhole_destroy(Effect *self) {
    Blackhole *st = self->state;
    if (!st) {
        return;
    }
    idvec_free(&st->blackhole_chars);
    idvec_free(&st->awaiting_consumption);
    idvec_free(&st->awaiting_blackhole);
    free(st->character_final_color_map);
    free(st->character_final_present);
    free(st->in_ring);
    stage_free(&st->stage);
    ease_curve_free(&st->singularity_curve);
    ease_curve_free(&st->nearby_curve);
    ease_curve_free(&st->drift_curve);
    for (size_t i = 0; i < STAR_SYMBOLS * STAR_SHADES; i++) {
        free(st->consumed[i]);
    }
    stage_runs_free(&st->coolings);
    free(st->stars);
    free(st);
    free(self);
}

static const EffectOps BLACKHOLE_OPS = {blackhole_build, blackhole_next_frame, blackhole_destroy, NULL};

Effect *blackhole_make(const void *cfg) {
    Blackhole *st = calloc(1, sizeof(Blackhole));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const BlackholeConfig *)cfg;
    effect->ops = &BLACKHOLE_OPS;
    effect->state = st;
    return effect;
}

const EffectEntry blackhole_entry = {
    "blackhole",
    (const EffOptSpec[]){
        EF_SPEC("blackhole-color", 0, EF_COLOR, offsetof(BlackholeConfig, blackhole_color)),
        EF_SPEC("star-colors", 0, EF_COLOR_LIST, offsetof(BlackholeConfig, star_colors)),
        EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(BlackholeConfig, final_gradient_stops)),
        EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(BlackholeConfig, final_gradient_steps)),
        EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(BlackholeConfig, final_gradient_direction)),
    },
    5,
    sizeof(BlackholeConfig),
    blackhole_config_defaults,
    blackhole_free_config,
    blackhole_make,
};
