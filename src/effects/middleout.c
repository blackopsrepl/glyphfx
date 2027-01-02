#include "effects/middleout.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/flock.h"
#include "engine/terminal.h"
#include "utils/graphics.h"

typedef enum {
    MIDDLEOUT_PHASE_CENTER,
    MIDDLEOUT_PHASE_FULL,
} MiddleoutPhase;

typedef struct {
    MiddleoutConfig config;
    MiddleoutPhase phase;
    // In the centre phase everyone bound for the same column (row, when
    // expanding horizontally) is always on the same cell, so only the one drawn
    // on top travels; the rest stay hidden and join it when the phase ends.
    CharId *leader;  // per column or row, or CHAR_ID_NONE
    size_t n_leaders;
    bool flocking;  // the characters fly as a flock, not through the engine
    Flock flock;
    CharId *characters;
    Color *colors;  // the final ones, by place in characters
    size_t n;
} Middleout;

#define MIDDLEOUT_FULL_DURATION 6

static size_t middleout_line(const Middleout *st, const EffectCharacter *ch) {
    return (size_t)(st->config.expand_direction == MIDDLEOUT_VERTICAL ? ch->input_coord.column
                                                                      : ch->input_coord.row);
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

static int parse_middleout_direction(const char *value, void *dst) {
    MiddleoutExpandDirection *d = dst;
    if (strcmp(value, "vertical") == 0) {
        *d = MIDDLEOUT_VERTICAL;
    } else if (strcmp(value, "horizontal") == 0) {
        *d = MIDDLEOUT_HORIZONTAL;
    } else {
        return -1;
    }
    return 0;
}

void middleout_config_defaults(void *cfg_ptr) {
    MiddleoutConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    color_from_hex("ffffff", &cfg->starting_color);
    cfg->expand_direction = MIDDLEOUT_VERTICAL;
    cfg->center_movement_speed = 0.6;
    cfg->full_movement_speed = 0.6;
    easing_parse("in_out_sine", &cfg->center_easing);
    easing_parse("in_out_sine", &cfg->full_easing);
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "FFFFFF");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void middleout_free_config(void *cfg_ptr) {
    MiddleoutConfig *cfg = cfg_ptr;
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static ColorPair middleout_final_colors(EngineCtx *ctx, CoordColorMap *mapping, bool dynamic, CharId id) {
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    ColorPair fc;
    memset(&fc, 0, sizeof(fc));
    if (dynamic) {
        fc.has_fg = ch->animation.has_input_fg;
        fc.fg = ch->animation.input_fg_color;
        fc.has_bg = ch->animation.has_input_bg;
        fc.bg = ch->animation.input_bg_color;
    } else {
        const Color *cc = coordcolormap_get(mapping, ch->input_coord);
        fc.has_fg = true;
        if (cc) {
            fc.fg = *cc;
        }
    }
    return fc;
}

// Where everyone bound for a character's line meets at the end of the centre phase.
static Coord middleout_meeting(const Middleout *st, const Canvas *canvas, Coord home) {
    return st->config.expand_direction == MIDDLEOUT_VERTICAL ? coord_new(home.column, canvas->center_row)
                                                             : coord_new(canvas->center_column, home.row);
}

static int middleout_flock_center(Middleout *st, EngineCtx *ctx, CoordColorMap *mapping) {
    const MiddleoutConfig *cfg = &st->config;
    const Terminal *t = &ctx->terminal;
    st->flocking = true;
    st->colors = malloc((st->n + 1) * sizeof(Color));
    if (!st->colors || flock_init(&st->flock, ctx, &cfg->center_easing, cfg->starting_color, 0, false) != 0) return -1;
    for (size_t i = 0; i < st->n; i++) {
        CharId id = st->characters[i];
        const EffectCharacter *ch = &t->arena.items[id];
        st->colors[i] = middleout_final_colors(ctx, mapping, false, id).fg;
        if (st->leader[middleout_line(st, ch)] != id) continue;
        Coord meeting = middleout_meeting(st, &t->canvas, ch->input_coord);
        if (flock_dress_plain(&st->flock, ctx, id) != 0 ||
            flock_launch(&st->flock, id, t->canvas.center, meeting, cfg->center_movement_speed) != 0) {
            return -1;
        }
    }
    return 0;
}

static int middleout_flock_full(Middleout *st, EngineCtx *ctx) {
    const MiddleoutConfig *cfg = &st->config;
    const Terminal *t = &ctx->terminal;
    if (flock_restart(&st->flock, &cfg->full_easing, MIDDLEOUT_FULL_DURATION) != 0) return -1;
    for (size_t i = 0; i < st->n; i++) {
        CharId id = st->characters[i];
        Coord home = t->arena.items[id].input_coord;
        if (flock_dress(&st->flock, ctx, id, &st->colors[i]) != 0 ||
            flock_launch(&st->flock, id, middleout_meeting(st, &t->canvas, home), home, cfg->full_movement_speed) != 0) {
            return -1;
        }
    }
    return 0;
}

static const char *middleout_next_flock(Middleout *st, EngineCtx *ctx) {
    if (st->phase == MIDDLEOUT_PHASE_CENTER && !flock_busy(&st->flock)) {
        st->phase = MIDDLEOUT_PHASE_FULL;
        if (middleout_flock_full(st, ctx) != 0) {
            fputs("glyphfx: out of memory (middleout)\n", stderr);
            abort();
        }
    }
    if (!flock_busy(&st->flock)) return NULL;
    flock_tick(&st->flock, ctx);
    return engine_frame(ctx);
}

static int middleout_build(Effect *self, EngineCtx *ctx) {
    Middleout *st = self->state;
    MiddleoutConfig *cfg = &st->config;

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

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    int rc = 0;
    int64_t lines = ctx->terminal.canvas.right > ctx->terminal.canvas.top ? ctx->terminal.canvas.right
                                                                          : ctx->terminal.canvas.top;
    st->n_leaders = (size_t)lines + 1;
    st->leader = malloc(st->n_leaders * sizeof(CharId));
    if (!st->leader) {
        n = 0;
        rc = -1;
    }
    for (size_t i = 0; st->leader && i < st->n_leaders; i++) {
        st->leader[i] = CHAR_ID_NONE;
    }
    for (size_t i = 0; i < n; i++) {
        // All are on one layer, where the highest character_id is on top.
        const EffectCharacter *ch = &ctx->terminal.arena.items[characters[i]];
        CharId *leader = &st->leader[middleout_line(st, ch)];
        if (*leader == CHAR_ID_NONE || ctx->terminal.arena.items[*leader].character_id < ch->character_id) {
            *leader = characters[i];
        }
    }
    double slowest = cfg->center_movement_speed < cfg->full_movement_speed ? cfg->center_movement_speed
                                                                           : cfg->full_movement_speed;
    if (rc == 0 && flock_fits(ctx, characters, n, slowest)) {
        st->characters = characters;
        st->n = n;
        rc = middleout_flock_center(st, ctx, &mapping);
        coordcolormap_free(&mapping);
        gradient_free(&final_gradient);
        return rc;
    }
    // Neighbours mostly share a final colour: keep the last gradient made.
    Gradient full_gradient;
    Color full_color;
    bool has_full_gradient = false;
    for (size_t i = 0; i < n && rc == 0; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        Coord input_coord = ch->input_coord;
        bool uses_pre = ch->uses_input_preexisting_colors;
        const char *input_symbol = ch->input_symbol;

        ColorPair final_colors = middleout_final_colors(ctx, &mapping, dynamic, id);

        Coord center = ctx->terminal.canvas.center;
        motion_set_coordinate(&ctx->terminal.arena.items[id].motion, center);

        const bool leads = st->leader[middleout_line(st, ch)] == id;
        const char *center_path_id = NULL;
        Waypoint wp;
        if (leads) {
            if (motion_new_path(&ctx->terminal.arena.items[id].motion, cfg->center_movement_speed, true,
                                cfg->center_easing, false, 0, 0, false, "", &center_path_id) != 0) {
                rc = -1;
                break;
            }
            Path *center_path = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, center_path_id);
            memset(&wp, 0, sizeof(wp));
            if (path_new_waypoint(center_path, middleout_meeting(st, &ctx->terminal.canvas, input_coord), NULL, 0, "",
                                  &wp) != 0) {
                waypoint_free(&wp);
                rc = -1;
                break;
            }
            waypoint_free(&wp);
        }

        const char *full_path_id = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, cfg->full_movement_speed, true,
                            cfg->full_easing, false, 0, 0, false, "full", &full_path_id) != 0) {
            rc = -1;
            break;
        }
        Path *full_path = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, full_path_id);
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(full_path, input_coord, NULL, 0, "full", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        ch = &ctx->terminal.arena.items[id];
        const char *scene_id =
            animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, "full", uses_pre);
        Scene *scene = (Scene *)om_get(&ch->animation.scenes, scene_id);
        const char *symbols[1] = {input_symbol};

        if (dynamic) {
            Gradient fg_grad;
            Gradient bg_grad;
            bool has_fg_grad = false;
            bool has_bg_grad = false;
            if (final_colors.has_fg) {
                Color stops[2] = {cfg->starting_color, final_colors.fg};
                if (gradient_with_steps(stops, 2, 10, false, &fg_grad) == 0) {
                    has_fg_grad = true;
                } else {
                    rc = -1;
                }
            }
            if (rc == 0 && final_colors.has_bg) {
                Color stops[2] = {cfg->starting_color, final_colors.bg};
                if (gradient_with_steps(stops, 2, 10, false, &bg_grad) == 0) {
                    has_bg_grad = true;
                } else {
                    rc = -1;
                }
            }
            if (rc == 0 && (has_fg_grad || has_bg_grad)) {
                if (scene_apply_gradient_to_symbols(scene, symbols, 1, MIDDLEOUT_FULL_DURATION,
                                                    has_fg_grad ? &fg_grad : NULL,
                                                    has_bg_grad ? &bg_grad : NULL) != 0) {
                    rc = -1;
                }
            } else if (rc == 0) {
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                if (scene_add_frame(scene, input_symbol, MIDDLEOUT_FULL_DURATION, &vp) != 0) {
                    rc = -1;
                }
            }
            if (has_fg_grad) {
                gradient_free(&fg_grad);
            }
            if (has_bg_grad) {
                gradient_free(&bg_grad);
            }
        } else {
            if (!has_full_gradient || memcmp(&full_color, &final_colors.fg, sizeof(Color)) != 0) {
                Color stops[2] = {cfg->starting_color, final_colors.fg};
                if (has_full_gradient) gradient_free(&full_gradient);
                has_full_gradient = gradient_with_steps(stops, 2, 10, false, &full_gradient) == 0;
                full_color = final_colors.fg;
            }
            if (!has_full_gradient ||
                scene_apply_gradient_to_symbols(scene, symbols, 1, MIDDLEOUT_FULL_DURATION, &full_gradient, NULL) != 0) {
                rc = -1;
            }
        }

        if (rc == 0) {
            if (leads) engine_activate_path(ctx, self, id, center_path_id);

            ch = &ctx->terminal.arena.items[id];
            ColorPair start_colors;
            memset(&start_colors, 0, sizeof(start_colors));
            start_colors.has_fg = true;
            start_colors.fg = cfg->starting_color;
            animation_set_appearance(&ch->animation, uses_pre, ch->input_symbol, &start_colors);
            if (leads) {
                terminal_set_character_visibility(&ctx->terminal, id, true);
                ac_insert(&ctx->active_characters, id);
            }
        }

    }

    if (has_full_gradient) gradient_free(&full_gradient);
    free(characters);
    coordcolormap_free(&mapping);
    gradient_free(&final_gradient);
    return rc;
}

static const char *middleout_next_frame(Effect *self, EngineCtx *ctx) {
    Middleout *st = self->state;
    if (st->flocking) return middleout_next_flock(st, ctx);
    if (st->phase == MIDDLEOUT_PHASE_CENTER && ac_is_empty(&ctx->active_characters)) {
        st->phase = MIDDLEOUT_PHASE_FULL;
        size_t n = 0;
        CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                     CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);
        ac_clear(&ctx->active_characters);
        ac_extend(&ctx->active_characters, characters, n);
        free(characters);

        CharId *ordered = NULL;
        size_t ordered_len = 0;
        ac_snapshot(&ctx->active_characters, &ordered, &ordered_len);
        for (size_t i = 0; i < ordered_len; i++) {
            CharId id = ordered[i];
            EffectCharacter *ch = &ctx->terminal.arena.items[id];
            CharId leader = st->leader[middleout_line(st, ch)];
            if (leader != id) {
                motion_set_coordinate(&ch->motion, ctx->terminal.arena.items[leader].motion.current_coord);
                terminal_set_character_visibility(&ctx->terminal, id, true);
            }
            engine_activate_path(ctx, self, id, "full");
            engine_activate_scene(ctx, self, id, "full");
        }
        free(ordered);
    }
    if (!ac_is_empty(&ctx->active_characters)) {
        engine_update(ctx, self);
        return engine_frame(ctx);
    }
    return NULL;
}

static void middleout_destroy(Effect *self) {
    Middleout *st = self->state;
    if (!st) {
        return;
    }
    free(st->leader);
    flock_free(&st->flock);
    free(st->characters);
    free(st->colors);
    free(st);
    free(self);
}

static const EffectOps MIDDLEOUT_OPS = {middleout_build, middleout_next_frame, middleout_destroy, NULL};

Effect *middleout_make(const void *cfg) {
    Middleout *st = calloc(1, sizeof(Middleout));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const MiddleoutConfig *)cfg;
    st->phase = MIDDLEOUT_PHASE_CENTER;
    effect->ops = &MIDDLEOUT_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec middleout_specs[] = {
    EF_SPEC("starting-color", 0, EF_COLOR, offsetof(MiddleoutConfig, starting_color)),
    {"expand-direction", 0, EF_CUSTOM, offsetof(MiddleoutConfig, expand_direction), parse_middleout_direction},
    EF_SPEC("center-movement-speed", 0, EF_FLOAT_POS, offsetof(MiddleoutConfig, center_movement_speed)),
    EF_SPEC("full-movement-speed", 0, EF_FLOAT_POS, offsetof(MiddleoutConfig, full_movement_speed)),
    EF_SPEC("center-easing", 0, EF_EASING, offsetof(MiddleoutConfig, center_easing)),
    EF_SPEC("full-easing", 0, EF_EASING, offsetof(MiddleoutConfig, full_easing)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(MiddleoutConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(MiddleoutConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(MiddleoutConfig, final_gradient_direction)),
};

const EffectEntry middleout_entry = {
    "middleout",
    middleout_specs,
    sizeof(middleout_specs) / sizeof(middleout_specs[0]),
    sizeof(MiddleoutConfig),
    middleout_config_defaults,
    middleout_free_config,
    middleout_make,
};
