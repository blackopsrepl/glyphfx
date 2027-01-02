// laseretch, ported from the reference effects/laseretch.rs.
//
// Upstream quirk (effect_laseretch.py:404): the grouped-etch branch is dead
// code: --etch-pattern parses a CharacterGroup member but build() tests
// membership against the enum's NAME strings, which never matches. Only
// "algorithm" (the default) etches; grouped patterns leave pending_chars empty.
#include "effects/laseretch.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/render_log.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/flight.h"
#include "engine/motion.h"
#include "engine/particles.h"
#include "engine/overlay.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/graphics.h"
#include "utils/ordmap.h"
#include "utils/spanning_tree.h"

/// Callback id: sparks_pool.reclaim(spark, hide=True, deactivate=True).
#define CB_RECLAIM_SPARK 0u

typedef struct {
    Coord position;
    CharId *beam_chars;
    size_t beam_chars_len;
    size_t beam_chars_cap;
    Gradient spark_gradient;
    ParticlePool sparks_pool;
    bool has_sparks_pool;
} Laser;

#define SPARK_POOL 2000
#define SPAWN_DURATION 3
#define LASER_DURATION 3

// Everything in flight or cooling started a known number of ticks ago and runs
// for a fixed time, so each kind is a queue whose oldest end first.
typedef struct {
    uint32_t cell;
    int64_t age;
    const Frame *frames;
} EtchedCell;

typedef struct {
    uint32_t number;  // in the order of creation, which decides its rank
    int64_t age;
    Coord at;
} PaintedSpark;

typedef struct {
    Overlay stage;
    Flight flight;
    const Frame **spawn;  // by CharId
    size_t spawn_len;
    EtchedCell *etched;
    size_t etched_head, etched_len;
    PaintedSpark *sparks;
    size_t sparks_head, sparks_len, sparks_cap;
    // Sparks made when the pool ran out are never taken back: they burn down,
    // land and stay.
    PaintedSpark *strays;
    size_t strays_len, strays_cap;
    Flight stray_flight;
    bool strays_busy;
    uint8_t *spark_symbol;  // by spark number
    size_t sparks_made, sparks_made_cap;
    uint32_t *idle;  // a stack
    size_t idle_len, idle_cap;
    LookTable spark_looks;
    LookTable laser_looks;
    Gradient spark_gradient;
    Gradient laser_gradient;
    Scene *plain;  // stands for the scenes of sparks and beam
    size_t beam_len;
    Coord position;
    int64_t frames;
} EtchPaint;

typedef struct {
    LaserEtchConfig config;
    ColorPair *character_final_color_map;
    bool *final_present;
    size_t map_len;
    CharId *pending_chars;
    size_t pending_len;
    size_t pending_cap;
    size_t pending_head;
    int64_t char_delay;
    Laser *laser;
    FrameMemo *spark_runs;
    EtchPaint *paint;  // NULL when the characters run through the engine
} LaserEtch;

typedef struct {
    const Color *colors;
    size_t len;
    int64_t cooling_frames;
    FrameMemo *runs;  // (symbol, first spectrum color) -> template spark scene
} SparkInit;

typedef struct {
    Effect *self;
    Coord position;
} SparkEmit;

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

static void idvec_push(CharId **items, size_t *len, size_t *cap, CharId id) {
    if (*len == *cap) {
        size_t c = *cap ? *cap * 2 : 8;
        CharId *grown = realloc(*items, c * sizeof(CharId));
        if (!grown) {
            return;
        }
        *items = grown;
        *cap = c;
    }
    (*items)[(*len)++] = id;
}

static int parse_etch_pattern(const char *value, void *dst) {
    EtchPattern *out = dst;
    if (strcmp(value, "algorithm") == 0) {
        *out = ETCH_PATTERN_ALGORITHM;
        return 0;
    }
    static const char *groups[10] = {
        "column_left_to_right",          "column_right_to_left",
        "row_top_to_bottom",             "row_bottom_to_top",
        "diagonal_top_left_to_bottom_right", "diagonal_bottom_left_to_top_right",
        "diagonal_top_right_to_bottom_left", "diagonal_bottom_right_to_top_left",
        "center_to_outside",             "outside_to_center",
    };
    for (int i = 0; i < 10; i++) {
        if (strcmp(value, groups[i]) == 0) {
            *out = ETCH_PATTERN_GROUP;
            return 0;
        }
    }
    return -1;
}

void laseretch_config_defaults(void *cfg_ptr) {
    LaserEtchConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    cfg->etch_pattern = ETCH_PATTERN_ALGORITHM;
    cfg->etch_speed = 1;
    cfg->etch_delay = 1;
    push_color_default(&cfg->cool_gradient_stops, "ffe680");
    push_color_default(&cfg->cool_gradient_stops, "ff7b00");
    push_color_default(&cfg->laser_gradient_stops, "ffffff");
    push_color_default(&cfg->laser_gradient_stops, "376cff");
    push_color_default(&cfg->spark_gradient_stops, "ffffff");
    push_color_default(&cfg->spark_gradient_stops, "ffe680");
    push_color_default(&cfg->spark_gradient_stops, "ff7b00");
    push_color_default(&cfg->spark_gradient_stops, "1a0900");
    cfg->spark_cooling_frames = 7;
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "ffffff");
    push_int_default(&cfg->final_gradient_steps, 8);
    cfg->final_gradient_frames = 4;
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void laseretch_free_config(void *cfg_ptr) {
    LaserEtchConfig *cfg = cfg_ptr;
    free(cfg->cool_gradient_stops.items);
    free(cfg->laser_gradient_stops.items);
    free(cfg->spark_gradient_stops.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

/// Laser._make_sparks_pool initialize_sparks closure.
static void laseretch_initialize_spark(void *user, EngineCtx *ctx, CharId spark) {
    SparkInit *init = user;
    EffectCharacter *ch = &ctx->terminal.arena.items[spark];
    ch->layer = 2;
    renderer_layer(spark, 2);
    const char *input_symbol = ch->input_symbol;
    bool uses_pre = ch->uses_input_preexisting_colors;
    Easing ease;
    memset(&ease, 0, sizeof(ease));
    ch = &ctx->terminal.arena.items[spark];
    const char *spark_scn = animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, ease, "spark",
                                                uses_pre);
    Scene *scene = spark_scn ? (Scene *)om_get(&ctx->terminal.arena.items[spark].animation.scenes, spark_scn) : NULL;
    // The cooling gradient over the symbol is the same for every spark: the
    // first builds the frames, the rest append them (the asm engine's
    // le_init_spark runs them through visual_run).
    bool shareable = scene && !scene->cold->has_preexisting_colors && !scene->cold->preexisting_bold;
    Scene *run = shareable ? framemo_get(init->runs, input_symbol, init->colors[0]) : NULL;
    if (run) {
        if (scene_append_frames(scene, run) != 0) {
            return;
        }
    } else if (scene) {
        for (size_t i = 0; i < init->len; i++) {
            VisualParams vp;
            memset(&vp, 0, sizeof(vp));
            vp.has_colors = true;
            vp.colors.has_fg = true;
            vp.colors.fg = init->colors[i];
            scene_add_frame(scene, input_symbol, init->cooling_frames, &vp);
        }
        if (shareable) {
            (void)framemo_put(init->runs, input_symbol, init->colors[0], scene);
        }
    }
}

/// LaserEtchIterator._has_input_colors.
static bool laseretch_has_input_colors(EngineCtx *ctx, CharId id) {
    Animation *anim = &ctx->terminal.arena.items[id].animation;
    return anim->has_input_fg || anim->has_input_bg;
}

/// emit's setup_spark_path closure.
static void laseretch_setup_spark(void *user, EngineCtx *ctx, CharId spark) {
    SparkEmit *emit = user;
    motion_set_coordinate(&ctx->terminal.arena.items[spark].motion, emit->position);
    Easing ease = easing_named(EASE_OUT_SINE);
    const char *spark_path = NULL;
    if (motion_new_path(&ctx->terminal.arena.items[spark].motion, 0.3, true, ease, false, 0, 0, false, "",
                        &spark_path) != 0) {
        return;
    }
    int64_t fall_column = rng_randint(&ctx->rng, emit->position.column - 20, emit->position.column + 20);
    Coord fall_target_coord = coord_new(fall_column, ctx->terminal.canvas.bottom);
    Coord control = coord_new(fall_target_coord.column,
                              emit->position.row + rng_randint(&ctx->rng, -10, 20));
    Path *p = (Path *)om_get(&ctx->terminal.arena.items[spark].motion.paths, spark_path);
    Waypoint wp;
    memset(&wp, 0, sizeof(wp));
    (void)path_new_waypoint(p, fall_target_coord, &control, 1, "", &wp);
    waypoint_free(&wp);
    engine_activate_path(ctx, emit->self, spark, spark_path);
    engine_activate_scene(ctx, emit->self, spark, "spark");
}

/// Laser.emit_sparks (+ its setup_spark_path closure).
static void laseretch_emit_sparks(Effect *self, EngineCtx *ctx, Laser *laser, size_t spark_count) {
    LaserEtch *st = self->state;
    SparkInit init;
    init.colors = laser->spark_gradient.spectrum;
    init.len = laser->spark_gradient.len;
    init.cooling_frames = st->config.spark_cooling_frames;
    init.runs = st->spark_runs;
    for (size_t i = 0; i < spark_count; i++) {
        SparkEmit emit;
        emit.self = self;
        emit.position = laser->position;
        ParticleReset reset = particle_reset_default();
        particle_pool_emit(&laser->sparks_pool, ctx, laser->position, NULL, true, reset,
                           laseretch_initialize_spark, &init, laseretch_setup_spark, &emit);
    }
}

/// Laser.reposition.
static void laseretch_reposition(Effect *self, EngineCtx *ctx, Coord target) {
    LaserEtch *st = self->state;
    Laser *laser = st->laser;
    if (!laser) {
        return;
    }
    laser->position = target;
    int64_t row = target.row;
    int64_t col = target.column;
    for (size_t i = 0; i < laser->beam_chars_len; i++) {
        CharId char_id = laser->beam_chars[i];
        motion_set_coordinate(&ctx->terminal.arena.items[char_id].motion, coord_new(col, row));
        row += 1;
        col += 1;
    }
    laseretch_emit_sparks(self, ctx, laser, 1);
}

/// Laser.disable.
static void laseretch_disable(EngineCtx *ctx, Laser *laser) {
    for (size_t i = 0; i < laser->beam_chars_len; i++) {
        terminal_set_character_visibility(&ctx->terminal, laser->beam_chars[i], false);
    }
}

/// Laser.__init__ (+ _make_sparks_pool). The pool is created BEFORE the beam
/// characters, matching upstream's character_id allocation order.
static Laser *laseretch_make_laser(Effect *self, EngineCtx *ctx) {
    LaserEtch *st = self->state;
    Laser *laser = calloc(1, sizeof(Laser));
    if (!laser) {
        return NULL;
    }
    int64_t laser_steps[1] = {6};
    Gradient laser_gradient;
    if (gradient_new(st->config.laser_gradient_stops.items, st->config.laser_gradient_stops.len, laser_steps, 1,
                     true, true, &laser_gradient) != 0) {
        free(laser);
        return NULL;
    }
    int64_t spark_steps[2] = {3, 8};
    if (gradient_new(st->config.spark_gradient_stops.items, st->config.spark_gradient_stops.len, spark_steps, 2,
                     false, false, &laser->spark_gradient) != 0) {
        gradient_free(&laser_gradient);
        free(laser);
        return NULL;
    }

    static const char *spark_symbols[3] = {".", ",", "*"};
    if (particle_pool_init(&laser->sparks_pool, spark_symbols, 3, false, 0, coord_new(0, 0)) != 0) {
        gradient_free(&laser->spark_gradient);
        gradient_free(&laser_gradient);
        free(laser);
        return NULL;
    }
    laser->has_sparks_pool = true;
    SparkInit init;
    init.colors = laser->spark_gradient.spectrum;
    init.len = laser->spark_gradient.len;
    init.cooling_frames = st->config.spark_cooling_frames;
    init.runs = st->spark_runs;
    if (particle_pool_preallocate(&laser->sparks_pool, ctx, 2000, laseretch_initialize_spark, &init) != 0) {
        particle_pool_free(&laser->sparks_pool);
        gradient_free(&laser->spark_gradient);
        gradient_free(&laser_gradient);
        free(laser);
        return NULL;
    }
    for (size_t i = 0; i < laser->sparks_pool.particles_len; i++) {
        CharId spark = laser->sparks_pool.particles[i];
        CallerKey caller;
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_SCENE;
        caller.id = "spark";
        EventAction action;
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_CALLBACK;
        action.cb.id = CB_RECLAIM_SPARK;
        (void)engine_register_event(ctx, spark, EVENT_SCENE_COMPLETE, &caller, &action);
    }

    // beam characters up the diagonal from (0, 0)
    int64_t row = 0;
    int64_t col = 0;
    size_t rot = 0;
    size_t lg_len = laser_gradient.len;
    while (row <= ctx->terminal.canvas.top) {
        const char *symbol = laser->beam_chars_len == 0 ? "*" : "/";
        CharId char_id = terminal_add_character(&ctx->terminal, symbol, coord_new(col, row));
        ctx->terminal.arena.items[char_id].layer = 2;
        renderer_layer(char_id, 2);
        terminal_set_character_visibility(&ctx->terminal, char_id, true);
        row += 1;
        col += 1;
        idvec_push(&laser->beam_chars, &laser->beam_chars_len, &laser->beam_chars_cap, char_id);
        EffectCharacter *ch = &ctx->terminal.arena.items[char_id];
        const char *input_symbol = ch->input_symbol;
        bool uses_pre = ch->uses_input_preexisting_colors;
        Easing ease;
        memset(&ease, 0, sizeof(ease));
        const char *laser_scn = animation_new_scene(&ctx->terminal.arena.items[char_id].animation, true, false,
                                                    SYNC_DISTANCE, false, ease, "laser", uses_pre);
        Scene *scene =
            laser_scn ? (Scene *)om_get(&ctx->terminal.arena.items[char_id].animation.scenes, laser_scn) : NULL;
        if (scene && lg_len > 0) {
            for (size_t i = 0; i < lg_len; i++) {
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                vp.colors.has_fg = true;
                vp.colors.fg = laser_gradient.spectrum[(rot + i) % lg_len];
                scene_add_frame(scene, input_symbol, 3, &vp);
            }
        }
        if (lg_len > 0) {
            rot = (rot + 1) % lg_len;
        }
        engine_activate_scene(ctx, self, char_id, "laser");
    }
    laser->position = coord_new(0, 0);
    gradient_free(&laser_gradient);
    return laser;
}

static char *const SPARK_SYMBOLS[3] = {".", ",", "*"};
static char *const LASER_SYMBOLS[2] = {"*", "/"};

static void paint_free(EtchPaint *p) {
    if (!p) return;
    overlay_free(&p->stage);
    flight_free(&p->flight);
    flight_free(&p->stray_flight);
    free(p->strays);
    free(p->spawn);
    free(p->etched);
    free(p->sparks);
    free(p->spark_symbol);
    free(p->idle);
    look_table_free(&p->spark_looks);
    look_table_free(&p->laser_looks);
    gradient_free(&p->spark_gradient);
    gradient_free(&p->laser_gradient);
    free(p);
}

static void *paint_grow(void *items, size_t *cap, size_t need, size_t size) {
    if (need <= *cap) return items;
    while (*cap < need) *cap = *cap ? *cap * 2 : 256;
    void *grown = realloc(items, *cap * size);
    if (!grown) {
        fputs("glyphfx: out of memory (laseretch)\n", stderr);
        abort();
    }
    return grown;
}

static bool paint_possible(const EngineCtx *ctx, const CharId *characters, size_t n) {
    ExistingColorHandling handling = ctx->terminal.config.existing_color_handling;
    if (handling == EXISTING_COLOR_DYNAMIC || n == 0) return false;
    for (size_t i = 0; i < n && handling == EXISTING_COLOR_ALWAYS; i++) {
        if (ctx->terminal.arena.items[characters[i]].uses_input_preexisting_colors) return false;
    }
    return true;
}

// The frames of a fresh character: a caret, then its symbol cooling down.
static const FrameRun *paint_spawn(const LaserEtchConfig *cfg, EngineCtx *ctx, FrameMemo *memo, CharId id,
                                   Color final) {
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    const FrameRun *known = framemo_get_run(memo, ch->input_symbol, final);
    if (known) return known;
    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));
    animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, "spawn",
                        ch->uses_input_preexisting_colors);
    Scene *scene = (Scene *)om_get(&ch->animation.scenes, "spawn");
    size_t n = cfg->cool_gradient_stops.len;
    Color *stops = malloc((n + 1) * sizeof(Color));
    Gradient cooling;
    if (!scene || !stops) {
        free(stops);
        return NULL;
    }
    if (n) memcpy(stops, cfg->cool_gradient_stops.items, n * sizeof(Color));
    stops[n] = final;
    int rc = gradient_with_steps(stops, n + 1, 8, false, &cooling);
    free(stops);
    if (rc != 0) return NULL;
    VisualParams caret;
    memset(&caret, 0, sizeof(caret));
    caret.has_colors = true;
    caret.colors.has_fg = true;
    color_from_hex("ffe680", &caret.colors.fg);
    const char *symbols[1] = {ch->input_symbol};
    rc = scene_add_frame(scene, "^", SPAWN_DURATION, &caret);
    if (rc == 0) rc = scene_apply_gradient_to_symbols(scene, symbols, 1, SPAWN_DURATION, &cooling, NULL);
    gradient_free(&cooling);
    if (rc != 0 || framemo_put(memo, ch->input_symbol, final, scene) != 0) return NULL;
    return framemo_get_run(memo, ch->input_symbol, final);
}

static void paint_make_spark(EtchPaint *p, EngineCtx *ctx) {
    p->spark_symbol = paint_grow(p->spark_symbol, &p->sparks_made_cap, p->sparks_made + 1, sizeof(uint8_t));
    p->spark_symbol[p->sparks_made++] = (uint8_t)rng_choice_index(&ctx->rng, 3);
}

static void paint_idle(EtchPaint *p, uint32_t spark) {
    p->idle = paint_grow(p->idle, &p->idle_cap, p->idle_len + 1, sizeof(uint32_t));
    p->idle[p->idle_len++] = spark;
}

static int paint_build(LaserEtch *st, EngineCtx *ctx, const CoordColorMap *mapping, const CharId *characters,
                       size_t n) {
    const LaserEtchConfig *cfg = &st->config;
    EtchPaint *p = st->paint = calloc(1, sizeof(*p));
    FrameMemo *memo = framemo_new();
    if (!p || !memo) {
        framemo_free(memo);
        return -1;
    }
    Color white;
    color_from_hex("ffffff", &white);
    Easing sine = easing_named(EASE_OUT_SINE);
    flight_init(&p->flight, true, &sine);
    flight_init(&p->stray_flight, true, &sine);
    p->spawn = calloc(ctx->terminal.arena.len + 1, sizeof(Frame *));
    p->etched = malloc((ctx->terminal.arena.len + 1) * sizeof(EtchedCell));
    int rc = overlay_init(&p->stage, &ctx->terminal) == 0 && p->spawn && p->etched ? 0 : -1;
    for (size_t i = 0; i < n && rc == 0; i++) {
        const Color *mapped = coordcolormap_get(mapping, ctx->terminal.arena.items[characters[i]].input_coord);
        const FrameRun *run = paint_spawn(cfg, ctx, memo, characters[i], mapped ? *mapped : white);
        if (run) {
            p->spawn[characters[i]] = run->frames;
            p->spawn_len = run->len;
        } else {
            rc = -1;
        }
    }
    framemo_free(memo);
    Animation *first = &ctx->terminal.arena.items[characters[0]].animation;
    p->plain = (Scene *)om_get(&first->scenes, "spawn");
    return rc == 0 && p->plain ? 0 : -1;
}

static int paint_make_laser(LaserEtch *st, EngineCtx *ctx) {
    const LaserEtchConfig *cfg = &st->config;
    EtchPaint *p = st->paint;
    int64_t laser_steps[1] = {6};
    int64_t spark_steps[2] = {3, 8};
    if (gradient_new(cfg->laser_gradient_stops.items, cfg->laser_gradient_stops.len, laser_steps, 1, true, true,
                     &p->laser_gradient) != 0 ||
        gradient_new(cfg->spark_gradient_stops.items, cfg->spark_gradient_stops.len, spark_steps, 2, false, false,
                     &p->spark_gradient) != 0 ||
        look_table_init(&p->laser_looks, LASER_SYMBOLS, 2, p->laser_gradient.spectrum, p->laser_gradient.len) != 0 ||
        look_table_init(&p->spark_looks, SPARK_SYMBOLS, 3, p->spark_gradient.spectrum, p->spark_gradient.len) != 0) {
        return -1;
    }
    for (uint32_t k = 0; k < SPARK_POOL; k++) {
        paint_make_spark(p, ctx);
        paint_idle(p, k);
    }
    p->beam_len = (size_t)ctx->terminal.canvas.top + 1;
    return 0;
}

// Ranks follow the ids the characters would have: the text below everything,
// then the first sparks, the beam, and the sparks made when those ran out.
static uint32_t spark_rank(const EtchPaint *p, uint32_t spark) {
    return 2 + spark + (spark < SPARK_POOL ? 0 : (uint32_t)p->beam_len);
}

static void paint_emit(EtchPaint *p, EngineCtx *ctx) {
    uint32_t spark;
    if (p->idle_len) {
        spark = p->idle[--p->idle_len];
    } else {
        spark = (uint32_t)p->sparks_made;
        paint_make_spark(p, ctx);
    }
    int64_t column = rng_randint(&ctx->rng, p->position.column - 20, p->position.column + 20);
    Coord control = coord_new(column, p->position.row + rng_randint(&ctx->rng, -10, 20));
    Coord target = coord_new(column, ctx->terminal.canvas.bottom);
    PaintedSpark made = {.number = spark, .at = p->position};
    int rc;
    if (spark >= SPARK_POOL) {
        p->strays = paint_grow(p->strays, &p->strays_cap, p->strays_len + 1, sizeof(PaintedSpark));
        rc = flight_launch(&p->stray_flight, (uint32_t)p->strays_len, p->position, target, control, 0.3);
        p->strays[p->strays_len++] = made;
    } else {
        if (p->sparks_head > 1024 && p->sparks_head * 2 > p->sparks_len) {
            p->sparks_len -= p->sparks_head;
            memmove(p->sparks, p->sparks + p->sparks_head, p->sparks_len * sizeof(PaintedSpark));
            for (size_t k = 0; k < p->flight.len; k++) p->flight.tag[k] -= (uint32_t)p->sparks_head;
            p->sparks_head = 0;
        }
        p->sparks = paint_grow(p->sparks, &p->sparks_cap, p->sparks_len + 1, sizeof(PaintedSpark));
        rc = flight_launch(&p->flight, (uint32_t)p->sparks_len, p->position, target, control, 0.3);
        p->sparks[p->sparks_len++] = made;
    }
    if (rc != 0) {
        fputs("glyphfx: out of memory (laseretch)\n", stderr);
        abort();
    }
}

static int by_number(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void paint_strays(EtchPaint *p, int64_t cooling_frames) {
    Flight *f = &p->stray_flight;
    const int64_t life = (int64_t)p->spark_gradient.len * cooling_frames;
    flight_advance(f);
    for (size_t k = f->len; k-- > 0;) {
        p->strays[f->tag[k]].at = coord_new(f->column[k], f->row[k]);
        if (flight_over(f, k)) flight_remove(f, k);
    }
    p->strays_busy = f->len > 0;
    for (size_t k = 0; k < p->strays_len; k++) {
        PaintedSpark *spark = &p->strays[k];
        if (spark->age < life) spark->age++;
        if (spark->age < life) p->strays_busy = true;
        overlay_move(&p->stage, overlay_cell(&p->stage, spark->at.column, spark->at.row), spark_rank(p, spark->number),
                   look_table_get(&p->spark_looks, p->plain, p->spark_symbol[spark->number],
                                  (size_t)((spark->age - 1) / cooling_frames)));
    }
}

static void paint_sparks(EtchPaint *p, int64_t cooling_frames) {
    Flight *f = &p->flight;
    const int64_t life = (int64_t)p->spark_gradient.len * cooling_frames;
    flight_advance(f);
    for (size_t k = f->len; k-- > 0;) {
        PaintedSpark *spark = &p->sparks[f->tag[k]];
        spark->at = coord_new(f->column[k], f->row[k]);
        // Done moving, or burning out on this tick.
        if (flight_over(f, k) || spark->age + 1 == life) flight_remove(f, k);
    }
    size_t idle = p->idle_len;
    for (size_t k = p->sparks_head; k < p->sparks_len; k++) {
        PaintedSpark *spark = &p->sparks[k];
        if (++spark->age == life) {
            p->sparks_head = k + 1;
            paint_idle(p, spark->number);
            continue;
        }
        overlay_move(&p->stage, overlay_cell(&p->stage, spark->at.column, spark->at.row), spark_rank(p, spark->number),
                   look_table_get(&p->spark_looks, p->plain, p->spark_symbol[spark->number],
                                  (size_t)((spark->age - 1) / cooling_frames)));
    }
    // Sparks that burn out together become idle in the order of their ids.
    if (p->idle_len - idle > 1) qsort(p->idle + idle, p->idle_len - idle, sizeof(uint32_t), by_number);
}

static const char *paint_next_frame(LaserEtch *st, EngineCtx *ctx) {
    EtchPaint *p = st->paint;
    if (p->frames && st->pending_head >= st->pending_len && p->etched_head == p->etched_len &&
        p->sparks_head == p->sparks_len && !p->strays_busy) {
        return NULL;
    }
    p->frames++;
    if (st->char_delay == 0) {
        for (int64_t i = 0; i < st->config.etch_speed && st->pending_head < st->pending_len; i++) {
            CharId next = st->pending_chars[st->pending_head++];
            while (strcmp(ctx->terminal.arena.items[next].input_symbol, " ") == 0 &&
                   !laseretch_has_input_colors(ctx, next) && st->pending_head < st->pending_len) {
                next = st->pending_chars[st->pending_head++];
            }
            p->position = ctx->terminal.arena.items[next].input_coord;
            uint32_t cell = overlay_cell(&p->stage, p->position.column, p->position.row);
            if (p->spawn[next]) {
                p->etched[p->etched_len++] = (EtchedCell){.cell = cell, .frames = p->spawn[next]};
            } else {
                // The order can end on a filler cell, which just appears.
                overlay_rest(&p->stage, cell, 1, ctx->terminal.arena.items[next].animation.current_visual);
            }
            paint_emit(p, ctx);
        }
        st->char_delay = st->config.etch_delay;
    } else {
        st->char_delay -= 1;
    }
    const int64_t life = (int64_t)p->spawn_len * SPAWN_DURATION;
    for (size_t k = p->etched_head; k < p->etched_len; k++) {
        EtchedCell *etched = &p->etched[k];
        int64_t since = etched->age++;
        if (etched->age == life) p->etched_head = k + 1;
        if (since % SPAWN_DURATION == 0) {
            overlay_rest(&p->stage, etched->cell, 1, etched->frames[since / SPAWN_DURATION].visual);
        }
    }
    if (st->pending_head < st->pending_len) {
        size_t turn = (size_t)((p->frames - 1) / LASER_DURATION);
        for (size_t k = 0; k < p->beam_len; k++) {
            uint32_t cell = overlay_cell(&p->stage, p->position.column + (int64_t)k, p->position.row + (int64_t)k);
            if (cell == OVERLAY_NOWHERE) break;
            overlay_move(&p->stage, cell, 2 + SPARK_POOL + (uint32_t)k,
                       look_table_get(&p->laser_looks, p->plain, k > 0, (turn + k) % p->laser_gradient.len));
        }
    }
    paint_sparks(p, st->config.spark_cooling_frames);
    if (p->strays_len) paint_strays(p, st->config.spark_cooling_frames);
    overlay_show(&p->stage);
    return engine_frame(ctx);
}

static int laseretch_build(Effect *self, EngineCtx *ctx) {
    LaserEtch *st = self->state;
    LaserEtchConfig *cfg = &st->config;

    // LaserEtchIterator.build
    Gradient final_fg_gradient;
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len,
                     cfg->final_gradient_steps.items, cfg->final_gradient_steps.len, false, false,
                     &final_fg_gradient) != 0) {
        return -1;
    }
    CoordColorMap final_gradient_mapping;
    if (gradient_build_coordinate_color_mapping(&final_fg_gradient, ctx->terminal.canvas.text_bottom,
                                                ctx->terminal.canvas.text_top, ctx->terminal.canvas.text_left,
                                                ctx->terminal.canvas.text_right,
                                                cfg->final_gradient_direction, &final_gradient_mapping) != 0) {
        gradient_free(&final_fg_gradient);
        return -1;
    }
    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    CharacterFilter filter = character_filter_default();
    size_t chars_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, filter,
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &chars_len);
    st->map_len = ctx->terminal.arena.len;
    st->character_final_color_map = calloc(st->map_len ? st->map_len : 1, sizeof(ColorPair));
    st->final_present = calloc(st->map_len ? st->map_len : 1, sizeof(bool));

    Easing ease;
    memset(&ease, 0, sizeof(ease));
    Color white;
    color_from_hex("ffffff", &white);
    Color spawn_color;
    color_from_hex("ffe680", &spawn_color);

    int rc = 0;
    bool painted = paint_possible(ctx, characters, chars_len);
    if (painted) {
        rc = paint_build(st, ctx, &final_gradient_mapping, characters, chars_len);
    }
    for (size_t i = 0; i < chars_len && rc == 0 && !painted; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        Coord input_coord = ch->input_coord;
        const char *input_symbol = ch->input_symbol;
        bool has_input_fg = ch->animation.has_input_fg;
        Color input_fg = ch->animation.input_fg_color;
        bool has_input_bg = ch->animation.has_input_bg;
        Color input_bg = ch->animation.input_bg_color;
        bool uses_pre = ch->uses_input_preexisting_colors;

        ColorPair pair;
        memset(&pair, 0, sizeof(pair));
        Gradient cool_gradient;
        bool has_final_fg;
        bool has_final_bg;
        Color final_fg_color;
        Color final_bg_color;
        memset(&final_fg_color, 0, sizeof(final_fg_color));
        memset(&final_bg_color, 0, sizeof(final_bg_color));
        if (dynamic) {
            pair.has_fg = has_input_fg;
            pair.fg = input_fg;
            pair.has_bg = has_input_bg;
            pair.bg = input_bg;
            if (gradient_with_steps(cfg->cool_gradient_stops.items, cfg->cool_gradient_stops.len, 8, false,
                                    &cool_gradient) != 0) {
                rc = -1;
                break;
            }
            has_final_fg = pair.has_fg;
            final_fg_color = pair.fg;
            has_final_bg = pair.has_bg;
            final_bg_color = pair.bg;
        } else {
            const Color *mapped = coordcolormap_get(&final_gradient_mapping, input_coord);
            pair.has_fg = true;
            pair.fg = mapped ? *mapped : white;
            size_t stops_len = cfg->cool_gradient_stops.len + 1;
            Color *stops = malloc((stops_len ? stops_len : 1) * sizeof(Color));
            size_t si = 0;
            for (size_t j = 0; j < cfg->cool_gradient_stops.len; j++) {
                stops[si++] = cfg->cool_gradient_stops.items[j];
            }
            stops[si++] = pair.fg;
            int g_rc = gradient_with_steps(stops, stops_len, 8, false, &cool_gradient);
            free(stops);
            if (g_rc != 0) {
                rc = -1;
                break;
            }
            has_final_fg = pair.has_fg;
            final_fg_color = pair.fg;
            has_final_bg = pair.has_bg;
            final_bg_color = pair.bg;
        }
        if ((size_t)id < st->map_len) {
            st->character_final_color_map[id] = pair;
            st->final_present[id] = true;
        }

        Color cool_last = cool_gradient.spectrum[cool_gradient.len - 1];
        Gradient fg_gradient;
        Gradient bg_gradient;
        Gradient white_cooldown;
        bool has_fg_gradient = false;
        bool has_bg_gradient = false;
        bool has_white_cooldown = false;
        if (dynamic) {
            if (has_final_fg || has_final_bg) {
                if (has_final_fg) {
                    Color fstops[2] = {cool_last, final_fg_color};
                    if (gradient_with_steps(fstops, 2, 8, false, &fg_gradient) == 0) {
                        has_fg_gradient = true;
                    } else {
                        rc = -1;
                    }
                }
                if (rc == 0 && has_final_bg) {
                    Color bstops[2] = {cool_last, final_bg_color};
                    if (gradient_with_steps(bstops, 2, 8, false, &bg_gradient) == 0) {
                        has_bg_gradient = true;
                    } else {
                        rc = -1;
                    }
                }
            } else {
                Color wstops[2] = {cool_last, white};
                if (gradient_with_steps(wstops, 2, 8, false, &white_cooldown) == 0) {
                    has_white_cooldown = true;
                } else {
                    rc = -1;
                }
            }
        }
        if (rc == 0) {
            const char *spawn_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                        SYNC_DISTANCE, false, ease, "spawn", uses_pre);
            Scene *scene =
                spawn_scn ? (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, spawn_scn) : NULL;
            VisualParams hv;
            memset(&hv, 0, sizeof(hv));
            hv.has_colors = true;
            hv.colors.has_fg = true;
            hv.colors.fg = spawn_color;
            if (!scene || scene_add_frame(scene, "^", 3, &hv) != 0) {
                rc = -1;
            }
            for (size_t j = 0; j < cool_gradient.len && rc == 0; j++) {
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                vp.colors.has_fg = true;
                vp.colors.fg = cool_gradient.spectrum[j];
                if (scene_add_frame(scene, input_symbol, 3, &vp) != 0) {
                    rc = -1;
                }
            }
            if (rc == 0 && dynamic) {
                const char *syms[1] = {input_symbol};
                if (has_final_fg || has_final_bg) {
                    if (scene_apply_gradient_to_symbols(scene, syms, 1, 3,
                                                        has_fg_gradient ? &fg_gradient : NULL,
                                                        has_bg_gradient ? &bg_gradient : NULL) != 0) {
                        rc = -1;
                    }
                } else {
                    if (scene_apply_gradient_to_symbols(scene, syms, 1, 3,
                                                        has_white_cooldown ? &white_cooldown : NULL, NULL) != 0) {
                        rc = -1;
                    }
                    VisualParams dvp;
                    memset(&dvp, 0, sizeof(dvp));
                    dvp.has_colors = true;
                    if (rc == 0 && scene_add_frame(scene, input_symbol, 3, &dvp) != 0) {
                        rc = -1;
                    }
                }
            }
        }
        if (has_fg_gradient) {
            gradient_free(&fg_gradient);
        }
        if (has_bg_gradient) {
            gradient_free(&bg_gradient);
        }
        if (has_white_cooldown) {
            gradient_free(&white_cooldown);
        }
        gradient_free(&cool_gradient);

        if (rc == 0) {
            engine_activate_scene(ctx, self, id, "spawn");
        }
    }
    free(characters);
    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_fg_gradient);
    if (rc != 0) {
        return -1;
    }

    if (cfg->etch_pattern == ETCH_PATTERN_ALGORITHM) {
        RecursiveBacktracker algo;
        if (recursive_backtracker_new(&algo, ctx, false, CHAR_ID_NONE, true) != 0) {
            return -1;
        }
        while (!algo.complete) {
            recursive_backtracker_step(&algo, ctx);
        }
        st->pending_chars = algo.char_link_order;
        st->pending_len = algo.char_link_order_len;
        st->pending_head = 0;
        st->pending_cap = algo.char_link_order_len;
        algo.char_link_order = NULL;
        recursive_backtracker_free(&algo);
    } else {
        st->pending_chars = NULL;
        st->pending_len = 0;
        st->pending_head = 0;
        st->pending_cap = 0;
    }

    // LaserEtchIterator.__init__ tail
    st->char_delay = 0;
    if (painted) {
        return paint_make_laser(st, ctx);
    }
    Laser *laser = laseretch_make_laser(self, ctx);
    if (!laser) {
        return -1;
    }
    for (size_t i = 0; i < laser->beam_chars_len; i++) {
        ac_insert(&ctx->active_characters, laser->beam_chars[i]);
    }
    st->laser = laser;
    return 0;
}

static const char *laseretch_next_frame(Effect *self, EngineCtx *ctx) {
    LaserEtch *st = self->state;
    if (st->paint) {
        return paint_next_frame(st, ctx);
    }
    bool has_pending = st->pending_head < st->pending_len;
    if (!has_pending && ac_is_empty(&ctx->active_characters)) {
        return NULL;
    }
    if (st->char_delay == 0) {
        for (int64_t i = 0; i < st->config.etch_speed; i++) {
            if (st->pending_head >= st->pending_len) {
                break;
            }
            CharId next_char = st->pending_chars[st->pending_head++];
            while (strcmp(ctx->terminal.arena.items[next_char].input_symbol, " ") == 0 &&
                   !laseretch_has_input_colors(ctx, next_char)) {
                if (st->pending_head < st->pending_len) {
                    next_char = st->pending_chars[st->pending_head++];
                } else {
                    break;
                }
            }
            terminal_set_character_visibility(&ctx->terminal, next_char, true);
            ac_insert(&ctx->active_characters, next_char);
            Coord target = ctx->terminal.arena.items[next_char].input_coord;
            laseretch_reposition(self, ctx, target);
        }
        st->char_delay = st->config.etch_delay;
    } else {
        st->char_delay -= 1;
    }
    if (st->pending_head < st->pending_len) {
        if (st->laser) {
            for (size_t i = 0; i < st->laser->beam_chars_len; i++) {
                ac_insert(&ctx->active_characters, st->laser->beam_chars[i]);
            }
        }
    } else {
        if (st->laser) {
            laseretch_disable(ctx, st->laser);
        }
    }
    engine_update(ctx, self);
    return engine_frame(ctx);
}

static void laseretch_callback(Effect *self, EngineCtx *ctx, CharId character, const EffectCallback *cb) {
    LaserEtch *st = self->state;
    if (cb->id == CB_RECLAIM_SPARK) {
        if (st->laser) {
            particle_pool_reclaim(&st->laser->sparks_pool, ctx, character, true, true);
        }
    }
}

static void laseretch_destroy(Effect *self) {
    LaserEtch *st = self->state;
    if (!st) {
        return;
    }
    paint_free(st->paint);
    framemo_free(st->spark_runs);
    if (st->laser) {
        if (st->laser->has_sparks_pool) {
            particle_pool_free(&st->laser->sparks_pool);
        }
        gradient_free(&st->laser->spark_gradient);
        free(st->laser->beam_chars);
        free(st->laser);
    }
    free(st->character_final_color_map);
    free(st->final_present);
    free(st->pending_chars);
    free(st);
    free(self);
}

static const EffectOps LASERETCH_OPS = {laseretch_build, laseretch_next_frame, laseretch_destroy,
                                         laseretch_callback};

Effect *laseretch_make(const void *cfg) {
    LaserEtch *st = calloc(1, sizeof(LaserEtch));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const LaserEtchConfig *)cfg;
    st->spark_runs = framemo_new();
    effect->ops = &LASERETCH_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec laseretch_specs[] = {
    {"etch-pattern", 0, EF_CUSTOM, offsetof(LaserEtchConfig, etch_pattern), parse_etch_pattern},
    EF_SPEC("etch-speed", 0, EF_POS_INT, offsetof(LaserEtchConfig, etch_speed)),
    EF_SPEC("etch-delay", 0, EF_NONNEG_INT, offsetof(LaserEtchConfig, etch_delay)),
    EF_SPEC("cool-gradient-stops", 0, EF_COLOR_LIST, offsetof(LaserEtchConfig, cool_gradient_stops)),
    EF_SPEC("laser-gradient-stops", 0, EF_COLOR_LIST, offsetof(LaserEtchConfig, laser_gradient_stops)),
    EF_SPEC("spark-gradient-stops", 0, EF_COLOR_LIST, offsetof(LaserEtchConfig, spark_gradient_stops)),
    EF_SPEC("spark-cooling-frames", 0, EF_POS_INT, offsetof(LaserEtchConfig, spark_cooling_frames)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(LaserEtchConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(LaserEtchConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-frames", 0, EF_POS_INT, offsetof(LaserEtchConfig, final_gradient_frames)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(LaserEtchConfig, final_gradient_direction)),
};

const EffectEntry laseretch_entry = {
    "laseretch",
    laseretch_specs,
    sizeof(laseretch_specs) / sizeof(laseretch_specs[0]),
    sizeof(LaserEtchConfig),
    laseretch_config_defaults,
    laseretch_free_config,
    laseretch_make,
};
