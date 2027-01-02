// burn, ported from the reference effects/burn.rs.
#include "effects/burn.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/render_log.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/grid_tree.h"
#include "engine/group_clock.h"
#include "engine/motion.h"
#include "engine/particles.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/graphics.h"
#include "utils/ordmap.h"
#include "utils/pycompat.h"
#include "utils/strtab.h"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

/// Callback id: EventHandler.Callback(lambda c: self._emit_smoke(...)).
#define CB_EMIT_SMOKE 0u
/// Callback id: ParticlePool.reclaim_on_event's reclaim closure.
#define CB_RECLAIM_SMOKE 1u

#define SMOKE_SYMBOLS 6
#define SMOKE_PARTICLES 2000
#define SMOKE_LOOKS 10
#define SMOKE_LOOK_TICKS 10
#define SMOKE_TICKS (SMOKE_LOOKS * SMOKE_LOOK_TICKS)
#define SMOKE_WHEEL 128  // frames, a power of two above SMOKE_TICKS
#define MAX_LIT 4  // characters that can catch fire on one frame
#define OFF_SCREEN UINT32_MAX

static const char *const smoke_symbols[SMOKE_SYMBOLS] = {".", ",", "'", "`", "#", "*"};

// A character of the painted version, in the order the fire reaches them.
typedef struct {
    Coord origin;
    uint32_t cell;  // in the grid, or OFF_SCREEN
    const Frame *final;
} BurnCell;

// A change of look that every burning character goes through at the same age.
typedef struct {
    size_t age;  // in frames, 0 on the one it caught fire on
    size_t look;
    bool smoke;  // the fire has burned out here
} BurnChange;

// A frame on which a smoke particle moves to another cell or changes its look.
typedef struct {
    uint32_t cell;
    uint8_t age;
    uint8_t look;
} SmokeChange;

// The effect without characters: what a cell shows is the highest particle over
// it, or else its own text.
typedef struct {
    size_t frame;
    BurnCell *cells;
    size_t cells_len;
    size_t *lit;         // by frame: cells lit up to its end
    size_t lit_frames;
    GroupRun run;
    BurnChange *changes;
    size_t changes_len;
    size_t life;         // frames a character burns for
    size_t burned_out;   // the last frame on which one burns, so far
    const Frame **finals;  // by character
    VisualHandle *text;  // by cell: the character's look, 0 for none
    uint16_t *over;      // by cell: 1 + the highest particle there
    uint16_t *crowd;     // by cell: how many there are
    VisualHandle smoke_looks[SMOKE_SYMBOLS][SMOKE_LOOKS];
    uint8_t symbols[SMOKE_PARTICLES];
    uint16_t available[SMOKE_PARTICLES];  // a stack, as the particle pool's
    size_t available_len;
    size_t flying;
    // Each flying particle waits in the slot of the frame it changes on next.
    uint16_t due[SMOKE_WHEEL];  // 1 + the first one, 0 for none
    uint16_t next[SMOKE_PARTICLES];
    uint8_t at_change[SMOKE_PARTICLES];
    uint32_t place[SMOKE_PARTICLES];  // the cell, OFF_SCREEN when not flying
    SmokeChange flights[SMOKE_PARTICLES][SMOKE_TICKS + 1];
} BurnPaint;

typedef struct {
    BurnConfig config;
    BurnPaint *paint;  // NULL when the characters play their own scenes
    Color *character_final_color_map;
    size_t map_len;
    /// The spanning tree's link order, consumed FIFO in next_frame.
    CharId *char_link_order;
    size_t char_link_order_len;
    size_t char_link_order_head;
    ParticlePool smoke_particles;
    bool has_smoke_particles;
    int64_t emission_counter;
    FrameMemo *smoke_runs;  // (symbol, fixed first stop) -> template smoke scene
} Burn;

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

static Easing no_ease(void) {
    Easing e;
    memset(&e, 0, sizeof(e));
    return e;
}

void burn_config_defaults(void *cfg_ptr) {
    BurnConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    color_from_hex("837373", &cfg->starting_color);
    push_color_default(&cfg->burn_colors, "ffffff");
    push_color_default(&cfg->burn_colors, "fff75d");
    push_color_default(&cfg->burn_colors, "fe650d");
    push_color_default(&cfg->burn_colors, "8A003C");
    push_color_default(&cfg->burn_colors, "510100");
    cfg->smoke_chance = 0.5;
    push_color_default(&cfg->final_gradient_stops, "00c3ff");
    push_color_default(&cfg->final_gradient_stops, "ffff1c");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void burn_free_config(void *cfg_ptr) {
    BurnConfig *cfg = cfg_ptr;
    free(cfg->burn_colors.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

/// BurnIterator._make_smoke_pool's initialize_smoke: one reusable "smoke"
/// scene (10-frame 504F4F->C7C7C7 fade) and layer 2.
static void burn_initialize_smoke(void *user, EngineCtx *ctx, CharId id) {
    Burn *st = user;
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    const char *input_symbol = ch->input_symbol;
    bool uses_pre = ch->uses_input_preexisting_colors;

    Color stops[2];
    color_from_hex("504F4F", &stops[0]);
    color_from_hex("C7C7C7", &stops[1]);
    Easing ease = no_ease();
    ch = &ctx->terminal.arena.items[id];
    const char *smoke_scn = animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, ease, "smoke",
                                                uses_pre);
    Scene *scene = smoke_scn ? (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, smoke_scn) : NULL;
    // The 504F4F->C7C7C7 fade over the character's symbol is the same for
    // every particle with that symbol: build once, let the rest append (the
    // asm engine runs these frames through visual_run).
    bool shareable = scene && !scene->cold->has_preexisting_colors && !scene->cold->preexisting_bold;
    Scene *run = shareable ? framemo_get(st->smoke_runs, input_symbol, stops[0]) : NULL;
    if (run) {
        if (scene_append_frames(scene, run) != 0) {
            return;
        }
    } else if (scene) {
        Gradient gradient;
        if (gradient_with_steps(stops, 2, 9, false, &gradient) != 0) {
            return;
        }
        for (size_t i = 0; i < gradient.len; i++) {
            VisualParams vp;
            memset(&vp, 0, sizeof(vp));
            vp.has_colors = true;
            vp.colors.has_fg = true;
            vp.colors.fg = gradient.spectrum[i];
            scene_add_frame(scene, input_symbol, 10, &vp);
        }
        if (shareable) {
            (void)framemo_put(st->smoke_runs, input_symbol, stops[0], scene);
        }
        gradient_free(&gradient);
    }
    ctx->terminal.arena.items[id].layer = 2;
    renderer_layer(id, 2);
}

/// BurnIterator._emit_smoke.
typedef struct {
    Effect *self;
    Burn *st;
    Coord origin;
} BurnEmit;

/// emit's on_emit closure.
static void burn_on_emit(void *user, EngineCtx *ctx, CharId particle) {
    BurnEmit *e = user;
    EffectCharacter *ch = &ctx->terminal.arena.items[particle];
    Scene *scene = (Scene *)om_get(&ch->animation.scenes, "smoke");
    if (scene) {
        scene_reset(scene);
    }
    const char *smoke_path = NULL;
    Easing ease = no_ease();
    if (motion_new_path(&ctx->terminal.arena.items[particle].motion, 0.5, false, ease, false, 0, 0, false, "",
                        &smoke_path) != 0) {
        return;
    }
    int64_t rise_column = rng_randint(&ctx->rng, e->origin.column - 4, e->origin.column + 4);
    Coord rise_target_coord = coord_new(rise_column, ctx->terminal.canvas.top + 1);
    Path *p = (Path *)om_get(&ctx->terminal.arena.items[particle].motion.paths, smoke_path);
    Waypoint wp;
    memset(&wp, 0, sizeof(wp));
    (void)path_new_waypoint(p, rise_target_coord, NULL, 0, "", &wp);
    waypoint_free(&wp);
    engine_activate_path(ctx, e->self, particle, smoke_path);
    engine_activate_scene(ctx, e->self, particle, "smoke");

    CallerKey caller;
    memset(&caller, 0, sizeof(caller));
    caller.kind = CALLER_SCENE;
    caller.id = "smoke";
    EventAction action;
    memset(&action, 0, sizeof(action));
    action.kind = ACTION_CALLBACK;
    action.cb.id = CB_RECLAIM_SMOKE;
    (void)engine_register_event(ctx, particle, EVENT_SCENE_COMPLETE, &caller, &action);
}

static void burn_emit_smoke(Effect *self, EngineCtx *ctx, Coord origin) {
    Burn *st = self->state;
    if (rng_random(&ctx->rng) > st->config.smoke_chance) {
        return;
    }
    st->emission_counter += 1;
    BurnEmit emit_ctx;
    emit_ctx.self = self;
    emit_ctx.st = st;
    emit_ctx.origin = origin;
    ParticleReset reset = particle_reset_default();
    particle_pool_emit(&st->smoke_particles, ctx, origin, NULL, true, reset, burn_initialize_smoke, st,
                       burn_on_emit, &emit_ctx);
}

/// BurnIterator._has_input_colors.
static bool burn_has_input_colors(EngineCtx *ctx, CharId id) {
    Animation *anim = &ctx->terminal.arena.items[id].animation;
    return anim->has_input_fg || anim->has_input_bg;
}

/// BurnIterator._is_burnable.
static bool burn_is_burnable(EngineCtx *ctx, CharId id) {
    const char *symbol = ctx->terminal.arena.items[id].input_symbol;
    if (strcmp(symbol, " ") != 0) {
        return true;
    }
    return ctx->terminal.config.existing_color_handling != EXISTING_COLOR_IGNORE &&
           burn_has_input_colors(ctx, id);
}

/// The particle pool of the characters' version: 2000 choice() draws and an
/// initializer each.
static int burn_make_smoke(Burn *st, EngineCtx *ctx) {
    if (particle_pool_init(&st->smoke_particles, smoke_symbols, SMOKE_SYMBOLS, true, SMOKE_PARTICLES,
                           coord_new(0, 0)) != 0) {
        return -1;
    }
    st->has_smoke_particles = true;
    return particle_pool_preallocate(&st->smoke_particles, ctx, SMOKE_PARTICLES, burn_initialize_smoke, st);
}

static VisualHandle burn_look(const Terminal *t, SymbolId symbol, const Color *fg) {
    ColorPair colors;
    memset(&colors, 0, sizeof(colors));
    colors.has_fg = true;
    colors.fg = *fg;
    return visual_make_appearance_symbol(symbol, &colors, false, t->config.no_color, t->config.xterm_colors);
}

static const char *const burn_char_order[9] = {"'", ".", "▖", "▙", "█", "▜", "▀", "▝", "."};

static Scene *burn_scene(EffectCharacter *ch, const char *name) {
    const char *id = animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease(), name, false);
    return id ? (Scene *)om_get(&ch->animation.scenes, id) : NULL;
}

static void burn_free_paint(Burn *st) {
    BurnPaint *p = st->paint;
    if (!p) return;
    free(p->cells);
    free(p->lit);
    free(p->changes);
    free(p->finals);
    free(p->text);
    free(p->over);
    free(p->crowd);
    free(p);
    st->paint = NULL;
}

// The particles' symbols, drawn as the pool draws them, and their looks.
// Returns 1 when the visual pool is full.
static int burn_paint_particles(BurnPaint *p, EngineCtx *ctx) {
    const Terminal *t = &ctx->terminal;
    Color stops[2];
    color_from_hex("504F4F", &stops[0]);
    color_from_hex("C7C7C7", &stops[1]);
    Gradient fade;
    if (gradient_with_steps(stops, 2, SMOKE_LOOKS - 1, false, &fade) != 0) return -1;
    bool resolved = true;
    for (size_t i = 0; i < SMOKE_PARTICLES; i++) {
        size_t symbol = rng_choice_index(&ctx->rng, SMOKE_SYMBOLS);
        p->symbols[i] = (uint8_t)symbol;
        p->available[i] = (uint16_t)i;
        p->place[i] = OFF_SCREEN;
        if (p->smoke_looks[symbol][0]) continue;
        SymbolId handle = strtab_handle(smoke_symbols[symbol]);
        resolved = resolved && visual_make_symbol(handle, &(VisualParams){0});
        for (size_t k = 0; k < SMOKE_LOOKS; k++) {
            p->smoke_looks[symbol][k] = burn_look(t, handle, &fade.spectrum[k]);
            resolved = resolved && p->smoke_looks[symbol][k];
        }
    }
    p->available_len = SMOKE_PARTICLES;
    gradient_free(&fade);
    return resolved ? 0 : 1;
}

static int burn_paint_looks(Burn *st, EngineCtx *ctx, const CharId *characters, size_t n, const Gradient *fire) {
    BurnPaint *p = st->paint;
    Terminal *t = &ctx->terminal;
    p->finals = calloc(t->arena.len, sizeof(*p->finals));
    if (!p->finals) return -1;
    p->run.chained = true;
    for (size_t i = 0; i < n; i++) {
        EffectCharacter *ch = &t->arena.items[characters[i]];
        // Shown from the start, and read back when the grid is taken.
        VisualHandle look = burn_look(t, ch->animation.input_symbol, &st->config.starting_color);
        if (!look) return 1;
        animation_show_visual(&ch->animation, look);
        if (!p->run.common) {
            Scene *burn = burn_scene(ch, "burn");
            if (!burn || scene_apply_gradient_to_symbols(burn, burn_char_order, 9, 4, fire, NULL) != 0) return -1;
            p->run.common = burn->all_frames;
            p->run.common_len = burn->all_frames_len;
            if (!group_looks_resolved(p->run.common, p->run.common_len)) return 1;
        }
        Color final = st->character_final_color_map[characters[i]];
        const FrameRun *run = framemo_get_run(st->smoke_runs, ch->input_symbol, final);
        if (!run) {
            Color ends[2] = {fire->spectrum[fire->len - 1], final};
            Gradient gradient;
            if (gradient_with_steps(ends, 2, 8, false, &gradient) != 0) return -1;
            Scene *scene = burn_scene(ch, "final");
            int rc = scene ? scene_apply_gradient_to_symbols(scene, &ch->input_symbol, 1, 4, &gradient, NULL) : -1;
            gradient_free(&gradient);
            if (rc != 0 || framemo_put(st->smoke_runs, ch->input_symbol, final, scene) != 0) return -1;
            run = framemo_get_run(st->smoke_runs, ch->input_symbol, final);
            if (!group_looks_resolved(run->frames, run->len)) return 1;
            p->run.own = run->frames;
            p->run.own_len = run->len;
        }
        p->finals[characters[i]] = run->frames;
    }
    return 0;
}

// Lists the ages at which a burning character changes.
static int burn_time_changes(BurnPaint *p) {
    p->changes = malloc((p->run.common_len + p->run.own_len + 1) * sizeof(BurnChange));
    if (!p->changes) return -1;
    GroupClock clock = {0};
    unsigned what = 0;
    for (; p->run.common_len && !(what & GROUP_DONE); p->life++) {
        what = group_clock_tick(&clock, &p->run);
        if (what & GROUP_SHOW) {
            p->changes[p->changes_len++] = (BurnChange){p->life, clock.shown - 1, (what & GROUP_TURN) != 0};
        }
    }
    return 0;
}

// Takes the grid, draws the text and lines the cells up in link order.
static int burn_take_grid(BurnPaint *p, EngineCtx *ctx, const CharId *order, size_t len) {
    Terminal *t = &ctx->terminal;
    terminal_take_grid(t);
    size_t grid = t->cache_width * t->cache_height;
    p->text = calloc(grid + 1, sizeof(VisualHandle));
    p->over = calloc(grid + 1, sizeof(uint16_t));
    p->cells = calloc(len, sizeof(BurnCell));
    p->crowd = calloc(grid + 1, sizeof(uint16_t));
    p->lit = calloc(len + 1, sizeof(size_t));  // a frame lights one at least, or skips one
    if (!p->text || !p->over || !p->crowd || !p->cells || !p->lit) return -1;
    size_t row;
    size_t column;
    for (size_t i = 0; i < t->input_characters_len; i++) {
        const EffectCharacter *ch = &t->arena.items[t->input_characters[i]];
        if (terminal_cell_at(t, ch->input_coord, &row, &column)) {
            p->text[row * t->cache_width + column] = ch->animation.current_visual;
            terminal_paint(t, row, column, ch->animation.current_visual);
        }
    }
    for (size_t i = 0; i < len; i++) {
        if (!burn_is_burnable(ctx, order[i])) continue;
        Coord origin = t->arena.items[order[i]].input_coord;
        bool seen = terminal_cell_at(t, origin, &row, &column);
        p->cells[i] = (BurnCell){origin, seen ? (uint32_t)(row * t->cache_width + column) : OFF_SCREEN,
                                 p->finals[order[i]]};
    }
    return 0;
}

// Prepares the version without characters. Returns 1 when the characters have
// to play their own scenes after all; the generator is then where it was.
static int burn_build_paint(Burn *st, EngineCtx *ctx, Coord start, const CharId *characters, size_t n,
                            const Gradient *fire) {
    const Terminal *t = &ctx->terminal;
    if (t->config.existing_color_handling == EXISTING_COLOR_DYNAMIC) return 1;
    // A character's own input colours override the looks it is given.
    for (size_t i = 0; i < n && t->config.existing_color_handling == EXISTING_COLOR_ALWAYS; i++) {
        if (t->arena.items[characters[i]].uses_input_preexisting_colors) return 1;
    }
    Rng before = ctx->rng;
    st->paint = calloc(1, sizeof(BurnPaint));
    if (!st->paint) return -1;
    int rc = burn_paint_particles(st->paint, ctx);
    if (rc == 0) rc = burn_paint_looks(st, ctx, characters, n, fire);
    if (rc == 0) rc = grid_tree_link_order(ctx, start, &st->char_link_order, &st->char_link_order_len);
    if (rc == 0) rc = burn_time_changes(st->paint);
    if (rc == 0) rc = burn_take_grid(st->paint, ctx, st->char_link_order, st->char_link_order_len);
    if (rc == 1) {
        // The visual pool is full: a character then keeps its previous look.
        burn_free_paint(st);
        framemo_free(st->smoke_runs);
        st->smoke_runs = framemo_new();
        ctx->rng = before;
    }
    return rc;
}

static int burn_build(Effect *self, EngineCtx *ctx) {
    Burn *st = self->state;
    BurnConfig *cfg = &st->config;

    // BurnIterator.__init__ order: PrimsSimple (random starting coord), then
    // the pool preallocation (2000 choice() draws + initializer each).
    Coord start = canvas_random_coord(&ctx->terminal.canvas, &ctx->rng, false, true);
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

    CharacterFilter filter = character_filter_default();
    size_t chars_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, filter,
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &chars_len);
    st->map_len = ctx->terminal.arena.len;
    st->character_final_color_map = calloc(st->map_len ? st->map_len : 1, sizeof(Color));
    for (size_t i = 0; i < chars_len; i++) {
        CharId id = characters[i];
        Coord coord = ctx->terminal.arena.items[id].input_coord;
        const Color *mapped = coordcolormap_get(&final_gradient_mapping, coord);
        if ((size_t)id < st->map_len && mapped) {
            st->character_final_color_map[id] = *mapped;
        }
    }

    Gradient fire_gradient;
    if (gradient_with_steps(cfg->burn_colors.items, cfg->burn_colors.len, 10, false, &fire_gradient) != 0) {
        free(characters);
        coordcolormap_free(&final_gradient_mapping);
        gradient_free(&final_gradient);
        return -1;
    }

    int rc = burn_build_paint(st, ctx, start, characters, chars_len, &fire_gradient);
    bool painted = rc != 1;
    if (!painted) {
        rc = burn_make_smoke(st, ctx);
        if (rc == 0) rc = grid_tree_link_order(ctx, start, &st->char_link_order, &st->char_link_order_len);
    }

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    Easing ease = no_ease();
    for (size_t i = 0; i < chars_len && rc == 0 && !painted; i++) {
        CharId id = characters[i];
        terminal_set_character_visibility(&ctx->terminal, id, true);
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        const char *input_symbol = ch->input_symbol;
        bool has_input_fg = ch->animation.has_input_fg;
        Color input_fg = ch->animation.input_fg_color;
        bool has_input_bg = ch->animation.has_input_bg;
        Color input_bg = ch->animation.input_bg_color;
        bool uses_pre = ch->uses_input_preexisting_colors;

        ColorPair appearance;
        memset(&appearance, 0, sizeof(appearance));
        appearance.has_fg = true;
        appearance.fg = cfg->starting_color;
        animation_set_appearance(&ctx->terminal.arena.items[id].animation, uses_pre, input_symbol, &appearance);

        const char *burn_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                   SYNC_DISTANCE, false, ease, "burn", uses_pre);
        Scene *scene = burn_scn ? (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, burn_scn) : NULL;
        if (!scene || scene_apply_gradient_to_symbols(scene, burn_char_order, 9, 4, &fire_gradient, NULL) != 0) {
            rc = -1;
            break;
        }

        const char *final_color_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                          SYNC_DISTANCE, false, ease, "", uses_pre);
        Color fire_last = fire_gradient.spectrum[fire_gradient.len - 1];
        if (dynamic) {
            Gradient fg_gradient;
            Gradient bg_gradient;
            bool has_fg_gradient = false;
            bool has_bg_gradient = false;
            Color fstops[2] = {fire_last, input_fg};
            if (has_input_fg) {
                if (gradient_with_steps(fstops, 2, 8, false, &fg_gradient) != 0) {
                    rc = -1;
                } else {
                    has_fg_gradient = true;
                }
            }
            Color bstops[2] = {fire_last, input_bg};
            if (rc == 0 && has_input_bg) {
                if (gradient_with_steps(bstops, 2, 8, false, &bg_gradient) != 0) {
                    rc = -1;
                } else {
                    has_bg_gradient = true;
                }
            }
            if (rc == 0) {
                scene = final_color_scn
                            ? (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, final_color_scn)
                            : NULL;
                if (has_fg_gradient || has_bg_gradient) {
                    const char *syms[1] = {input_symbol};
                    if (!scene || scene_apply_gradient_to_symbols(scene, syms, 1, 4,
                                                                 has_fg_gradient ? &fg_gradient : NULL,
                                                                 has_bg_gradient ? &bg_gradient : NULL) != 0) {
                        rc = -1;
                    }
                } else {
                    VisualParams vp;
                    memset(&vp, 0, sizeof(vp));
                    vp.has_colors = true;
                    if (!scene || scene_add_frame(scene, input_symbol, 4, &vp) != 0) {
                        rc = -1;
                    }
                }
            }
            if (has_fg_gradient) {
                gradient_free(&fg_gradient);
            }
            if (has_bg_gradient) {
                gradient_free(&bg_gradient);
            }
        } else {
            Color final_color = st->character_final_color_map[id];
            Color cstops[2] = {fire_last, final_color};
            Gradient char_gradient;
            if (gradient_with_steps(cstops, 2, 8, false, &char_gradient) != 0) {
                rc = -1;
            } else {
                scene = final_color_scn
                            ? (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, final_color_scn)
                            : NULL;
                if (!scene) {
                    rc = -1;
                }
                for (size_t j = 0; j < char_gradient.len && rc == 0; j++) {
                    VisualParams vp;
                    memset(&vp, 0, sizeof(vp));
                    vp.has_colors = true;
                    vp.colors.has_fg = true;
                    vp.colors.fg = char_gradient.spectrum[j];
                    if (scene_add_frame(scene, input_symbol, 4, &vp) != 0) {
                        rc = -1;
                    }
                }
                gradient_free(&char_gradient);
            }
        }

        if (rc == 0) {
            CallerKey caller;
            memset(&caller, 0, sizeof(caller));
            caller.kind = CALLER_SCENE;
            caller.id = burn_scn;
            EventAction action;
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_ACTIVATE_SCENE;
            action.has_id = true;
            action.id = final_color_scn;
            if (engine_register_event(ctx, id, EVENT_SCENE_COMPLETE, &caller, &action) != 0) {
                rc = -1;
            }
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_CALLBACK;
            action.cb.id = CB_EMIT_SMOKE;
            if (rc == 0 && engine_register_event(ctx, id, EVENT_SCENE_COMPLETE, &caller, &action) != 0) {
                rc = -1;
            }
        }
    }
    free(characters);
    gradient_free(&fire_gradient);
    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);

    return rc;
}

static inline void burn_show(Terminal *t, uint32_t cell, VisualHandle look) {
    if (t->cell_visual[cell] != look) {
        uint32_t width = (uint32_t)t->cache_width;
        terminal_paint(t, cell / width, cell % width, look);
    }
}

// The cells of ticks 1 to n of an engine path of speed 0.5 and `steps` steps.
static void burn_trace(Coord from, Coord to, double distance, int64_t steps, int n, int32_t *columns, int32_t *rows) {
    int k = 1;
#if defined(__SSE2__)
    // Two ticks at a time: path_step and find_coord_on_line, which round half
    // to even as this conversion does.
    const __m128d one = _mm_set1_pd(1.0);
    const __m128d total = _mm_set1_pd(distance);
    const __m128d count = _mm_set1_pd((double)steps);
    const __m128d x0 = _mm_set1_pd((double)from.column);
    const __m128d y0 = _mm_set1_pd((double)from.row);
    const __m128d x1 = _mm_set1_pd((double)to.column);
    const __m128d y1 = _mm_set1_pd((double)to.row);
    for (; k + 1 <= n; k += 2) {
        __m128d ratio = _mm_div_pd(_mm_set_pd((double)(k + 1), (double)k), count);
        __m128d t = _mm_min_pd(_mm_div_pd(_mm_mul_pd(ratio, total), total), one);
        __m128d rest = _mm_sub_pd(one, t);
        __m128d x = _mm_add_pd(_mm_mul_pd(rest, x0), _mm_mul_pd(t, x1));
        __m128d y = _mm_add_pd(_mm_mul_pd(rest, y0), _mm_mul_pd(t, y1));
        _mm_storel_epi64((__m128i *)(void *)(columns + k), _mm_cvtpd_epi32(x));
        _mm_storel_epi64((__m128i *)(void *)(rows + k), _mm_cvtpd_epi32(y));
    }
#endif
    for (; k <= n; k++) {
        double t = (double)k / (double)steps * distance / distance;
        Coord at = find_coord_on_line(from, to, t < 1.0 ? t : 1.0);
        columns[k] = (int32_t)at.column;
        rows[k] = (int32_t)at.row;
    }
}

// Lists the frames on which a particle sent from one place to another changes.
static void burn_plan_flight(const Terminal *t, SmokeChange *flight, Coord from, Coord to) {
    double distance = find_length_of_line(from, to, true);
    int64_t steps = py_round_half_even(distance / 0.5);
    int32_t columns[SMOKE_TICKS];
    int32_t rows[SMOKE_TICKS];
    columns[0] = (int32_t)from.column;
    rows[0] = (int32_t)from.row;
    int n = steps < SMOKE_TICKS - 1 ? (int)steps : SMOKE_TICKS - 1;
    burn_trace(from, to, distance, steps, n, columns, rows);
    uint32_t cell = OFF_SCREEN;
    size_t len = 0;
    for (int age = 0; age < SMOKE_TICKS; age++) {
        bool moved = age == 0 || (age <= n && (columns[age] != columns[age - 1] || rows[age] != rows[age - 1]));
        // It shows its first look when it appears and for that look's ten ticks.
        bool turned = age > 1 && (age - 1) % SMOKE_LOOK_TICKS == 0;
        if (!moved && !turned) continue;
        if (moved) {
            size_t row;
            size_t column;
            bool seen = terminal_cell_at(t, coord_new(columns[age], rows[age]), &row, &column);
            cell = seen ? (uint32_t)(row * t->cache_width + column) : OFF_SCREEN;
        }
        flight[len++] = (SmokeChange){cell, (uint8_t)age, (uint8_t)(age ? (age - 1) / SMOKE_LOOK_TICKS : 0)};
    }
    flight[len] = (SmokeChange){OFF_SCREEN, SMOKE_TICKS, 0};
}

static void burn_wait(BurnPaint *p, size_t id, size_t frames) {
    uint16_t *slot = &p->due[(p->frame + frames) % SMOKE_WHEEL];
    p->next[id] = *slot;
    *slot = (uint16_t)(id + 1);
}

static void burn_send_smoke(Burn *st, EngineCtx *ctx, Coord origin) {
    BurnPaint *p = st->paint;
    if (rng_random(&ctx->rng) > st->config.smoke_chance || !p->available_len) {
        return;
    }
    size_t id = p->available[--p->available_len];
    int64_t column = rng_randint(&ctx->rng, origin.column - 4, origin.column + 4);
    burn_plan_flight(&ctx->terminal, p->flights[id], origin, coord_new(column, ctx->terminal.canvas.top + 1));
    p->at_change[id] = UINT8_MAX;  // its first change comes this frame
    p->flying++;
    burn_wait(p, id, 0);
}

static void burn_move_smoke(BurnPaint *p, size_t id, uint32_t to) {
    uint32_t from = p->place[id];
    p->place[id] = to;
    if (from != OFF_SCREEN) {
        p->crowd[from]--;
        if (p->over[from] == id + 1) {
            size_t below = p->crowd[from] ? id : 0;
            while (below && p->place[below - 1] != from) below--;
            p->over[from] = (uint16_t)below;
        }
    }
    if (to != OFF_SCREEN) {
        p->crowd[to]++;
        if (p->over[to] <= id) p->over[to] = (uint16_t)(id + 1);
    }
}

// What a cell shows once every particle is in its place.
static void burn_show_cell(const BurnPaint *p, Terminal *t, uint32_t cell) {
    if (cell == OFF_SCREEN) return;
    VisualHandle look = p->text[cell];
    if (p->over[cell]) {
        size_t id = p->over[cell] - 1u;
        look = p->smoke_looks[p->symbols[id]][p->flights[id][p->at_change[id]].look];
    }
    burn_show(t, cell, look);
}

static void burn_drift(BurnPaint *p, Terminal *t) {
    uint32_t touched[2 * SMOKE_PARTICLES];
    size_t touched_len = 0;
    uint16_t ended[MAX_LIT];
    size_t ended_len = 0;
    uint16_t *slot = &p->due[p->frame % SMOKE_WHEEL];
    size_t first = *slot;
    *slot = 0;
    while (first) {
        size_t id = first - 1;
        first = p->next[id];
        const SmokeChange *now = &p->flights[id][++p->at_change[id]];
        if (now->cell != p->place[id]) {
            touched[touched_len++] = p->place[id];
            burn_move_smoke(p, id, now->cell);
        }
        touched[touched_len++] = now->cell;
        if (now->age < SMOKE_TICKS) {
            burn_wait(p, id, (size_t)(now[1].age - now->age));
            continue;
        }
        // Particles that end together go back in id order.
        size_t k = ended_len++;
        for (; k && ended[k - 1] > id; k--) ended[k] = ended[k - 1];
        ended[k] = (uint16_t)id;
    }
    for (size_t k = 0; k < touched_len; k++) burn_show_cell(p, t, touched[k]);
    for (size_t k = 0; k < ended_len; k++) p->available[p->available_len++] = ended[k];
    p->flying -= ended_len;
}

static const char *burn_next_painted(Burn *st, EngineCtx *ctx) {
    BurnPaint *p = st->paint;
    Terminal *t = &ctx->terminal;
    bool spreading = st->char_link_order_head < st->char_link_order_len;
    if (!spreading && p->frame >= p->burned_out && !p->flying) {
        return NULL;
    }
    p->frame++;
    int64_t draws = rng_randint(&ctx->rng, 2, MAX_LIT);
    size_t first = p->cells_len;
    CharId lit[MAX_LIT];
    for (; draws > 0 && st->char_link_order_head < st->char_link_order_len; draws--) {
        size_t next = st->char_link_order_head++;
        if (!p->cells[next].final) continue;
        // The engine visits the characters of a frame by id. The fire has passed
        // this far, so the list is packed in place.
        CharId id = st->char_link_order[next];
        BurnCell cell = p->cells[next];
        size_t k = p->cells_len++ - first;
        for (; k && lit[k - 1] > id; k--) {
            lit[k] = lit[k - 1];
            p->cells[first + k] = p->cells[first + k - 1];
        }
        lit[k] = id;
        p->cells[first + k] = cell;
    }
    if (spreading) p->lit[++p->lit_frames] = p->cells_len;
    if (p->cells_len > first) p->burned_out = p->frame + p->life - 1;
    for (size_t c = 0; c < p->changes_len; c++) {
        const BurnChange change = p->changes[c];
        if (change.age >= p->frame) break;
        size_t lit_on = p->frame - change.age;
        if (lit_on > p->lit_frames) continue;
        for (size_t i = p->lit[lit_on - 1]; i < p->lit[lit_on]; i++) {
            const BurnCell *cell = &p->cells[i];
            if (cell->cell != OFF_SCREEN) {
                VisualHandle look = change.look < p->run.common_len
                                        ? p->run.common[change.look].visual
                                        : cell->final[change.look - p->run.common_len].visual;
                p->text[cell->cell] = look;
                if (!p->over[cell->cell]) burn_show(t, cell->cell, look);
            }
            if (change.smoke) burn_send_smoke(st, ctx, cell->origin);
        }
    }
    burn_drift(p, t);
    return engine_frame(ctx);
}


static const char *burn_next_frame(Effect *self, EngineCtx *ctx) {
    Burn *st = self->state;
    if (st->paint) {
        return burn_next_painted(st, ctx);
    }
    bool has_pending = st->char_link_order_head < st->char_link_order_len;
    if (has_pending || !ac_is_empty(&ctx->active_characters)) {
        int64_t draws = rng_randint(&ctx->rng, 2, 4);
        for (int64_t i = 0; i < draws; i++) {
            if (st->char_link_order_head < st->char_link_order_len) {
                CharId next_char = st->char_link_order[st->char_link_order_head++];
                if (!burn_is_burnable(ctx, next_char)) {
                    continue;
                }
                engine_activate_scene(ctx, self, next_char, "burn");
                ac_insert(&ctx->active_characters, next_char);
            }
        }
        engine_update(ctx, self);
        return engine_frame(ctx);
    }
    return NULL;
}

static void burn_callback(Effect *self, EngineCtx *ctx, CharId character, const EffectCallback *cb) {
    Burn *st = self->state;
    if (cb->id == CB_EMIT_SMOKE) {
        Coord origin = ctx->terminal.arena.items[character].input_coord;
        burn_emit_smoke(self, ctx, origin);
    } else if (cb->id == CB_RECLAIM_SMOKE) {
        particle_pool_reclaim(&st->smoke_particles, ctx, character, true, true);
    }
}

static void burn_destroy(Effect *self) {
    Burn *st = self->state;
    if (!st) {
        return;
    }
    if (st->has_smoke_particles) {
        particle_pool_free(&st->smoke_particles);
    }
    burn_free_paint(st);
    framemo_free(st->smoke_runs);
    free(st->character_final_color_map);
    free(st->char_link_order);
    free(st);
    free(self);
}

static const EffectOps BURN_OPS = {burn_build, burn_next_frame, burn_destroy, burn_callback};

Effect *burn_make(const void *cfg) {
    Burn *st = calloc(1, sizeof(Burn));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const BurnConfig *)cfg;
    st->smoke_runs = framemo_new();
    effect->ops = &BURN_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec burn_specs[] = {
    EF_SPEC("starting-color", 0, EF_COLOR, offsetof(BurnConfig, starting_color)),
    EF_SPEC("burn-colors", 0, EF_COLOR_LIST, offsetof(BurnConfig, burn_colors)),
    EF_SPEC("smoke-chance", 0, EF_RATIO_NONNEG, offsetof(BurnConfig, smoke_chance)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(BurnConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(BurnConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(BurnConfig, final_gradient_direction)),
};

const EffectEntry burn_entry = {
    "burn",
    burn_specs,
    sizeof(burn_specs) / sizeof(burn_specs[0]),
    sizeof(BurnConfig),
    burn_config_defaults,
    burn_free_config,
    burn_make,
};
