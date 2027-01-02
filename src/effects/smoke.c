// smoke, ported from the reference effects/smoke.rs.
#include "effects/smoke.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/canvas.h"
#include "engine/ctx.h"
#include "engine/grid_tree.h"
#include "engine/group_clock.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/graphics.h"
#include "utils/ordmap.h"
#include "utils/strtab.h"

typedef struct {
    uint32_t row;
    uint32_t column;
    const Frame *paint;
} SmokeCell;

// The layers of the tree that start on one frame.
typedef struct {
    size_t first;
    size_t end;
    GroupClock clock;
} SmokeGroup;

typedef struct {
    SmokeConfig config;
    TreeLayers layers;  // the smoke spreads one layer a frame
    size_t frames;
    // Every character plays the same smoke and then a paint scene with the same
    // timing: one clock a layer, and the cells are painted without characters.
    bool shared;
    SmokeCell *cells;   // the visible ones, in layer order
    SmokeGroup *groups;
    size_t groups_len;
    size_t groups_done;
    GroupRun run;
    Scene *smoke_template;  // borrowed: first shareable smoke scene
    FrameMemo *paint_runs;
} Smoke;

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

static Easing no_ease(void) {
    Easing e;
    memset(&e, 0, sizeof(e));
    return e;
}

void smoke_config_defaults(void *cfg_ptr) {
    SmokeConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    color_from_hex("7A7A7A", &cfg->starting_color);
    push_symbol_default(&cfg->smoke_symbols, "░");
    push_symbol_default(&cfg->smoke_symbols, "▒");
    push_symbol_default(&cfg->smoke_symbols, "▓");
    push_symbol_default(&cfg->smoke_symbols, "▒");
    push_symbol_default(&cfg->smoke_symbols, "░");
    push_color_default(&cfg->smoke_gradient_stops, "242424");
    push_color_default(&cfg->smoke_gradient_stops, "FFFFFF");
    cfg->use_whole_canvas = false;
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "FFFFFF");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void smoke_free_config(void *cfg_ptr) {
    SmokeConfig *cfg = cfg_ptr;
    free(cfg->smoke_symbols.items);
    free(cfg->smoke_gradient_stops.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

// A character's own colours: every final gradient stop, then its final colour.
static int smoke_paint_frames(const Smoke *st, Scene *scene, const char *symbol, Color final_fg) {
    const ColorList *stops = &st->config.final_gradient_stops;
    Color *paint_stops = malloc((stops->len + 1) * sizeof(Color));
    if (!paint_stops) return -1;
    if (stops->len) memcpy(paint_stops, stops->items, stops->len * sizeof(Color));
    paint_stops[stops->len] = final_fg;
    Gradient gradient;
    int rc = gradient_with_steps(paint_stops, stops->len + 1, 5, false, &gradient);
    if (rc == 0) {
        rc = scene_apply_gradient_to_symbols(scene, &symbol, 1, 5, &gradient, NULL);
        gradient_free(&gradient);
    }
    free(paint_stops);
    return rc;
}

static Scene *smoke_scene(EffectCharacter *ch, const char *name) {
    const char *id = animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease(), name, false);
    return id ? (Scene *)om_get(&ch->animation.scenes, id) : NULL;
}

// Resolves every look and takes the grid. Returns 1, with the grid untouched,
// when the characters have to play their own scenes after all.
static int smoke_build_shared(Smoke *st, EngineCtx *ctx, const CharId *characters, size_t n,
                              const CoordColorMap *mapping, const Gradient *smoke_gradient) {
    const SmokeConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;
    if (t->config.existing_color_handling == EXISTING_COLOR_DYNAMIC) return 1;
    // A character's own input colours override the looks it is given.
    for (size_t i = 0; i < n && t->config.existing_color_handling == EXISTING_COLOR_ALWAYS; i++) {
        if (t->arena.items[characters[i]].uses_input_preexisting_colors) return 1;
    }
    size_t reached = st->layers.ends[st->layers.layers - 1];
    const Frame **paint = calloc(t->arena.len + 1, sizeof(*paint));
    VisualHandle *base = malloc((n + 1) * sizeof(VisualHandle));
    st->cells = calloc(reached, sizeof(SmokeCell));
    st->groups = calloc(st->layers.layers, sizeof(SmokeGroup));
    int rc = paint && base && st->cells && st->groups ? 0 : -1;
    st->run.chained = true;
    ColorPair start;
    memset(&start, 0, sizeof(start));
    start.has_fg = true;
    start.fg = cfg->starting_color;
    Color black;
    color_from_hex("000000", &black);
    for (size_t i = 0; i < n && rc == 0; i++) {
        EffectCharacter *ch = &t->arena.items[characters[i]];
        const Color *mapped = coordcolormap_get(mapping, ch->input_coord);
        Color final = mapped ? *mapped : black;
        const FrameRun *run = framemo_get_run(st->paint_runs, ch->input_symbol, final);
        if (!run) {
            Scene *scene = smoke_scene(ch, "paint");
            if (!scene || smoke_paint_frames(st, scene, ch->input_symbol, final) != 0 ||
                framemo_put(st->paint_runs, ch->input_symbol, final, scene) != 0) {
                rc = -1;
                break;
            }
            run = framemo_get_run(st->paint_runs, ch->input_symbol, final);
            if (!group_looks_resolved(run->frames, run->len)) rc = 1;
        }
        paint[characters[i]] = run->frames;
        if (!st->run.common) {
            Scene *scene = smoke_scene(ch, "smoke");
            if (!scene || scene_apply_gradient_to_symbols(scene, (const char *const *)cfg->smoke_symbols.items,
                                                          cfg->smoke_symbols.len, 3, smoke_gradient, NULL) != 0) {
                rc = -1;
                break;
            }
            st->run.common = scene->all_frames;
            st->run.common_len = scene->all_frames_len;
            st->run.own = run->frames;
            st->run.own_len = run->len;
            if (!group_looks_resolved(st->run.common, st->run.common_len)) rc = 1;
        }
        base[i] = visual_make_appearance_symbol(ch->animation.input_symbol, &start, false, t->config.no_color,
                                                t->config.xterm_colors);
        if (!base[i]) rc = 1;
    }
    if (rc == 0) {
        terminal_take_grid(t);
        size_t row;
        size_t column;
        for (size_t i = 0; i < n; i++) {
            if (terminal_cell_at(t, t->arena.items[characters[i]].input_coord, &row, &column)) {
                terminal_paint(t, row, column, base[i]);
            }
        }
        for (size_t i = 0; i < reached; i++) {
            CharId id = st->layers.chars[i];
            if (terminal_cell_at(t, t->arena.items[id].input_coord, &row, &column)) {
                st->cells[i] = (SmokeCell){(uint32_t)row, (uint32_t)column, paint[id]};
            }
        }
        st->shared = true;
    }
    free(paint);
    free(base);
    return rc;
}

static int smoke_build(Effect *self, EngineCtx *ctx) {
    Smoke *st = self->state;
    SmokeConfig *cfg = &st->config;

    // SmokeIterator.__init__ order: PrimsWeighted (random starting coord +
    // per-character weights), then the BreadthFirst starting character. Nothing
    // else draws before the tree is grown, so it is grown here.
    if (grid_tree_weighted_layers(ctx, !cfg->use_whole_canvas, &st->layers) != 0) {
        return -1;
    }

    // SmokeIterator.build()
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
    Color blk;
    color_from_hex("000000", &blk);

    // Gradient(*smoke_gradient_stops, *final_gradient_stops[::-1], steps=(3, 4))
    size_t smoke_colors_len = cfg->smoke_gradient_stops.len + cfg->final_gradient_stops.len;
    Color *smoke_colors = malloc((smoke_colors_len ? smoke_colors_len : 1) * sizeof(Color));
    size_t sc = 0;
    for (size_t i = 0; i < cfg->smoke_gradient_stops.len; i++) {
        smoke_colors[sc++] = cfg->smoke_gradient_stops.items[i];
    }
    for (size_t i = cfg->final_gradient_stops.len; i > 0; i--) {
        smoke_colors[sc++] = cfg->final_gradient_stops.items[i - 1];
    }
    int64_t smoke_steps[2] = {3, 4};
    Gradient smoke_gradient;
    if (gradient_new(smoke_colors, smoke_colors_len, smoke_steps, 2, false, false, &smoke_gradient) != 0) {
        free(smoke_colors);
        coordcolormap_free(&final_gradient_mapping);
        gradient_free(&final_gradient);
        return -1;
    }
    free(smoke_colors);

    st->paint_runs = framemo_new();

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    CharacterFilter filter = {true, true, true, false};
    size_t chars_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, filter,
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &chars_len);
    Easing ease = no_ease();

    int rc = smoke_build_shared(st, ctx, characters, chars_len, &final_gradient_mapping, &smoke_gradient);
    bool shared = rc != 1;
    if (!shared) rc = 0;
    for (size_t i = 0; i < chars_len && rc == 0 && !shared; i++) {
        CharId id = characters[i];
        terminal_set_character_visibility(&ctx->terminal, id, true);
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        Coord input_coord = ch->input_coord;
        const char *input_symbol = ch->input_symbol;
        bool has_input_fg = ch->animation.has_input_fg;
        Color input_fg = ch->animation.input_fg_color;
        bool has_input_bg = ch->animation.has_input_bg;
        Color input_bg = ch->animation.input_bg_color;
        bool uses_pre = ch->uses_input_preexisting_colors;

        ColorPair map_colors;
        ColorPair base_colors;
        memset(&map_colors, 0, sizeof(map_colors));
        memset(&base_colors, 0, sizeof(base_colors));
        if (dynamic) {
            map_colors.has_fg = has_input_fg;
            map_colors.fg = input_fg;
            map_colors.has_bg = has_input_bg;
            map_colors.bg = input_bg;
            base_colors.has_fg = true;
            base_colors.fg = blk;
        } else {
            const Color *mapped = coordcolormap_get(&final_gradient_mapping, input_coord);
            map_colors.has_fg = true;
            map_colors.fg = mapped ? *mapped : blk;
            base_colors.has_fg = true;
            base_colors.fg = cfg->starting_color;
        }

        const char *paint_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                    SYNC_DISTANCE, false, ease, "paint", uses_pre);
        if (dynamic) {
            Scene *scene =
                paint_scn ? (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, paint_scn) : NULL;
            VisualParams vp;
            memset(&vp, 0, sizeof(vp));
            vp.has_colors = true;
            vp.colors = map_colors;
            if (!scene || scene_add_frame(scene, input_symbol, 5, &vp) != 0) {
                rc = -1;
            }
        } else {
            Color final_fg = map_colors.fg;
            Scene *scene =
                paint_scn ? (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, paint_scn) : NULL;
            bool shareable = scene && !scene->cold->has_preexisting_colors && !scene->cold->preexisting_bold;
            Scene *run = shareable ? framemo_get(st->paint_runs, input_symbol, final_fg) : NULL;
            if (run) {
                if (scene_append_frames(scene, run) != 0) {
                    rc = -1;
                }
            } else if (scene) {
                rc = smoke_paint_frames(st, scene, input_symbol, final_fg);
                if (rc == 0 && shareable) {
                    rc = framemo_put(st->paint_runs, input_symbol, final_fg, scene);
                }
            } else {
                rc = -1;
            }
        }
        if (rc != 0) {
            break;
        }

        const char *smoke_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                    SYNC_DISTANCE, false, ease, "smoke", uses_pre);
        Scene *smoke_scene =
            smoke_scn ? (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, smoke_scn) : NULL;
        if (dynamic) {
            for (size_t j = 0; j < cfg->smoke_symbols.len && rc == 0; j++) {
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                vp.colors = map_colors;
                if (!smoke_scene || scene_add_frame(smoke_scene, cfg->smoke_symbols.items[j], 10, &vp) != 0) {
                    rc = -1;
                }
            }
        } else if (smoke_scene && !smoke_scene->cold->has_preexisting_colors && !smoke_scene->cold->preexisting_bold) {
            // The smoke frames are identical for every character: the first
            // shareable scene applies the gradient and becomes the template;
            // the rest copy its frames (the asm engine keeps one template too).
            if (st->smoke_template) {
                if (scene_append_frames(smoke_scene, st->smoke_template) != 0) {
                    rc = -1;
                }
            } else {
                if (scene_apply_gradient_to_symbols(smoke_scene,
                                                    (const char *const *)cfg->smoke_symbols.items,
                                                    cfg->smoke_symbols.len, 3, &smoke_gradient, NULL) != 0) {
                    rc = -1;
                }
                st->smoke_template = smoke_scene;
            }
        } else {
            if (!smoke_scene ||
                scene_apply_gradient_to_symbols(smoke_scene,
                                                (const char *const *)cfg->smoke_symbols.items,
                                                cfg->smoke_symbols.len, 3, &smoke_gradient, NULL) != 0) {
                rc = -1;
            }
        }
        if (rc == 0) {
            CallerKey caller;
            memset(&caller, 0, sizeof(caller));
            caller.kind = CALLER_SCENE;
            caller.id = smoke_scn;
            EventAction action;
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_ACTIVATE_SCENE;
            action.has_id = true;
            action.id = paint_scn;
            if (engine_register_event(ctx, id, EVENT_SCENE_COMPLETE, &caller, &action) != 0) {
                rc = -1;
            }
        }
        if (rc == 0) {
            animation_set_appearance(&ctx->terminal.arena.items[id].animation, uses_pre, input_symbol,
                                     &base_colors);
        }
    }
    free(characters);

    gradient_free(&smoke_gradient);
    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);
    return rc;
}

// The layers that start on this frame: the first brings the starting character
// along, which the walk never reaches.
static size_t smoke_starting(const Smoke *st, size_t *first) {
    size_t layer = st->frames;
    size_t last = st->layers.layers - 1;
    *first = layer > 1 && layer <= last ? st->layers.ends[layer - 1] : 0;
    if (layer == 1) return st->layers.ends[last ? 1 : 0];
    return layer <= last ? st->layers.ends[layer] : *first;
}

// The walk ends on the step after the one that found nothing new.
static bool smoke_spreading(const Smoke *st) {
    return st->frames < st->layers.layers + 1;
}

static const char *smoke_next_shared(Smoke *st, EngineCtx *ctx) {
    if (!smoke_spreading(st) && st->groups_done == st->groups_len) {
        return NULL;
    }
    st->frames++;
    Terminal *t = &ctx->terminal;
    size_t first;
    size_t end = smoke_starting(st, &first);
    if (end > first) {
        st->groups[st->groups_len++] = (SmokeGroup){.first = first, .end = end};
    }
    for (size_t g = st->groups_done; g < st->groups_len; g++) {
        SmokeGroup *group = &st->groups[g];
        unsigned what = group_clock_tick(&group->clock, &st->run);
        if (what & GROUP_SHOW) {
            const SmokeCell *last = st->cells + group->end;
            for (const SmokeCell *cell = st->cells + group->first; cell < last; cell++) {
                if (cell->paint) {
                    terminal_paint(t, cell->row, cell->column, group_clock_look(&group->clock, &st->run, cell->paint));
                }
            }
        }
        // They all take equally long, so they end in the order they started.
        if (what & GROUP_DONE) st->groups_done++;
    }
    return engine_frame(ctx);
}

static const char *smoke_next_frame(Effect *self, EngineCtx *ctx) {
    Smoke *st = self->state;
    if (st->shared) {
        return smoke_next_shared(st, ctx);
    }
    if (smoke_spreading(st) || !ac_is_empty(&ctx->active_characters)) {
        st->frames++;
        size_t first;
        size_t end = smoke_starting(st, &first);
        for (size_t i = first; i < end; i++) {
            engine_activate_scene(ctx, self, st->layers.chars[i], "smoke");
            ac_insert(&ctx->active_characters, st->layers.chars[i]);
        }
        engine_update(ctx, self);
        return engine_frame(ctx);
    }
    return NULL;
}

static void smoke_callback(Effect *self, EngineCtx *ctx, CharId character, const EffectCallback *cb) {
    (void)self;
    (void)ctx;
    (void)character;
    (void)cb;
}

static void smoke_destroy(Effect *self) {
    Smoke *st = self->state;
    if (!st) {
        return;
    }
    tree_layers_free(&st->layers);
    free(st->cells);
    free(st->groups);
    framemo_free(st->paint_runs);
    free(st);
    free(self);
}

static const EffectOps SMOKE_OPS = {smoke_build, smoke_next_frame, smoke_destroy, smoke_callback};

Effect *smoke_make(const void *cfg) {
    Smoke *st = calloc(1, sizeof(Smoke));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const SmokeConfig *)cfg;
    effect->ops = &SMOKE_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec smoke_specs[] = {
    EF_SPEC("starting-color", 0, EF_COLOR, offsetof(SmokeConfig, starting_color)),
    {"smoke-symbols", 0, EF_STRING_LIST, offsetof(SmokeConfig, smoke_symbols), NULL},
    EF_SPEC("smoke-gradient-stops", 0, EF_COLOR_LIST, offsetof(SmokeConfig, smoke_gradient_stops)),
    EF_SPEC("use-whole-canvas", 0, EF_FLAG, offsetof(SmokeConfig, use_whole_canvas)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(SmokeConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(SmokeConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(SmokeConfig, final_gradient_direction)),
};

const EffectEntry smoke_entry = {
    "smoke",
    smoke_specs,
    sizeof(smoke_specs) / sizeof(smoke_specs[0]),
    sizeof(SmokeConfig),
    smoke_config_defaults,
    smoke_free_config,
    smoke_make,
};
