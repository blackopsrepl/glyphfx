#include "effects/rings.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/canvas.h"
#include "engine/ctx.h"
#include "engine/events.h"
#include "engine/motion.h"
#include "engine/paint_path.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/ordmap.h"
#include "utils/pycompat.h"

#define CB_SET_INVISIBLE 0u
#define CB_ORBIT_NEXT 1u    // the character reached its stop: on to the next one
#define CB_ORBIT_RESUME 2u  // it is back from a dispersal: on to the stop it left for

typedef enum {
    RINGS_START,
    RINGS_DISPERSE,
    RINGS_SPIN,
    RINGS_FINAL,
    RINGS_COMPLETE,
} RingsPhase;

typedef struct {
    CharId *items;
    size_t len;
    size_t cap;
} RingIdVec;

// Path lengths of a stop, kept between visits: activation adds the new distance
// and then takes off the old one, and that rounding shows in the step count.
typedef struct {
    double total;
    double origin;
} StopLength;

// A character's way around its ring. The reference gives it a path for every
// stop; it is only ever on one, so a single path moves from stop to stop.
typedef struct {
    Path *path;  // owned by the character's motion, NULL for non-ring characters
    const Coord *stops;
    size_t n_stops;
    size_t first;  // the stop it starts from
    size_t at;     // stops since then, modulo n_stops: the current one
    StopLength *lengths;
    const char *resume;  // the path a dispersal interrupted, NULL for the ring's
} Orbit;

typedef struct {
    int64_t radius;
    Coord origin;
    Coord *counter_clockwise;
    size_t cc_len;
    Coord *clockwise;
    size_t cw_len;
    int64_t ring_gap;
    Color ring_color;
    RingIdVec characters;
    double rotation_speed;
} Ring;

// --- rings without characters in the engine ---

// Every tick of a ring's way round, for all of its characters: they differ only
// in how far along they are.
typedef struct {
    uint32_t cell;
    int32_t column, row;
    uint32_t stop;  // the one this tick leads to
} TrackTick;

// A straight path, at an even speed or eased.
typedef struct {
    double from_x, from_y, to_x, to_y;
    double length;
    double step, max_steps;
    const Easing *ease;     // NULL: even
    const double *factors;  // the easing by step, NULL when it is not tabled
} LineWalk;

// The five random places a dispersed character goes round.
typedef struct {
    double x[6], y[6];  // where it came from, then the places
    double length[5];   // of the way to each place
    double total;
    double step, max_steps;
    uint32_t leg;
} Wander;

typedef enum {
    RW_REST,     // not yet dispersed
    RW_INITIAL,  // on a line to the first place, then wandering
    RW_WANDER,
    RW_CONDENSE,  // on a line back to its stop, then on the ring
    RW_TRACK,
} RingWalk;

typedef struct {
    uint32_t slot;
    uint8_t walk;          // RingWalk
    uint32_t stop;         // the stop it is on the way to, when not on its track
    uint32_t tick;         // its place on the track
    uint32_t track, track_end;
    uint32_t wait;         // ticks it stays at its stop before it goes on
    // A dispersal can interrupt the way back. The next way back then leads
    // through the interrupted ones, each of which takes a tick to end.
    uint32_t behind;       // interrupted ways after the current one
    uint32_t resume;       // those of the way the dispersal interrupted, plus 1
} RingMember;

#define EASES 3

typedef struct {
    PaintView view;
    size_t len;  // characters, in painter order
    int32_t *column, *row;            // where each is
    int32_t *home_column, *home_row;
    uint32_t *cell;
    VisualHandle *look;
    size_t members_len;
    RingMember *members;  // ring by ring
    const Frame **fades[2];  // per member: the looks of its two scenes
    LineWalk *member_lines;
    Wander *wanders;
    size_t others_len;    // the characters without a ring
    uint32_t *others;
    LineWalk *other_lines;
    LineWalk *home_lines;  // per character
    TrackTick *track;
    size_t track_len, track_cap;
    Easing eases[EASES];
    double **ease_tables[EASES];
    size_t ease_cap[EASES];
    // All ring characters play the same scene at the same time.
    struct {
        size_t frames;
        int64_t duration;
        size_t head;       // kept when the other scene interrupts it
        int64_t elapsed;
    } scenes[2];
    int scene;             // the one that plays, -1 for none
    bool recolor;          // it has just taken over
    bool moving;
    bool painted_once;
    size_t home_steps;     // ticks left of the way home
    VisualHandle *frame;
} PaintedRings;

enum { SCENE_GRADIENT, SCENE_DISPERSE };
enum { EASED_INITIAL, EASED_EXTERNAL, EASED_HOME };

typedef struct {
    RingsConfig config;
    PaintedRings *painted;  // NULL when every character runs in the engine
    Ring *rings;
    size_t rings_len;
    size_t rings_cap;
    RingIdVec non_ring_chars;
    Orbit *orbits;  // per character slot
    ColorPair *final_colors;
    bool *final_present;
    size_t map_len;
    RingsPhase phase;
    bool initial_disperse_complete;
    int64_t spin_time_remaining;
    int64_t disperse_time_remaining;
    int64_t cycles_remaining;
    int64_t initial_phase_time_remaining;
} Rings;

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

static void idvec_push(RingIdVec *v, CharId id) {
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

static void idvec_free(RingIdVec *v) {
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

static Coord orbit_stop(const Orbit *o) {
    return o->stops[(o->first + o->at) % o->n_stops];
}

// Sends the character to its current stop.
static void orbit_go(EngineCtx *ctx, Effect *self, CharId id, Orbit *o) {
    Path *p = o->path;
    StopLength *length = &o->lengths[o->at];
    p->waypoints[0].coord = orbit_stop(o);
    p->total_distance = length->total;
    p->origin_segment.distance = length->origin;
    p->last_distance_reached = 0.0;
    engine_activate_path(ctx, self, id, p->path_id);
    length->total = p->total_distance;
    length->origin = p->origin_segment.distance;
}

static int orbit_on_complete(EngineCtx *ctx, CharId id, const char *path_id, uint32_t callback) {
    CallerKey caller;
    memset(&caller, 0, sizeof(caller));
    caller.kind = CALLER_PATH;
    caller.id = path_id;
    EventAction action;
    memset(&action, 0, sizeof(action));
    action.kind = ACTION_CALLBACK;
    action.cb.id = callback;
    action.cb.own_character_only = true;
    return engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action);
}

static int gradient_pair(Color a, Color b, int64_t steps, Gradient *out) {
    Color stops[2] = {a, b};
    return gradient_with_steps(stops, 2, steps, false, out);
}

void rings_config_defaults(void *cfg_ptr) {
    RingsConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    push_color_default(&cfg->ring_colors, "ab48ff");
    push_color_default(&cfg->ring_colors, "e7b2b2");
    push_color_default(&cfg->ring_colors, "fffebd");
    cfg->ring_gap = 0.1;
    cfg->spin_duration = 200;
    cfg->spin_speed.start = 0.25;
    cfg->spin_speed.end = 1.0;
    cfg->disperse_duration = 200;
    cfg->spin_disperse_cycles = 3;
    push_color_default(&cfg->final_gradient_stops, "ab48ff");
    push_color_default(&cfg->final_gradient_stops, "e7b2b2");
    push_color_default(&cfg->final_gradient_stops, "fffebd");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void rings_free_config(void *cfg_ptr) {
    RingsConfig *cfg = cfg_ptr;
    free(cfg->ring_colors.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static Ring ring_new(EngineCtx *ctx, const RingsConfig *cfg, int64_t radius, Coord origin, CoordVec ring_coords,
                     int64_t ring_gap, Color ring_color) {
    Ring ring;
    memset(&ring, 0, sizeof(ring));
    ring.radius = radius;
    ring.origin = origin;
    ring.counter_clockwise = ring_coords.items;
    ring.cc_len = ring_coords.len;
    ring.clockwise = malloc((ring_coords.len ? ring_coords.len : 1) * sizeof(Coord));
    for (size_t i = 0; i < ring_coords.len; i++) {
        ring.clockwise[i] = ring_coords.items[ring_coords.len - 1 - i];
    }
    ring.cw_len = ring_coords.len;
    ring.ring_gap = ring_gap;
    ring.ring_color = ring_color;
    ring.rotation_speed = rng_uniform(&ctx->rng, cfg->spin_speed.start, cfg->spin_speed.end);
    return ring;
}

static void ring_free(Ring *ring) {
    free(ring->counter_clockwise);
    free(ring->clockwise);
    idvec_free(&ring->characters);
    ring->counter_clockwise = NULL;
    ring->clockwise = NULL;
}

static const char *ring_make_disperse_waypoints(EngineCtx *ctx, Ring *ring, CharId id, Coord origin) {
    CoordVec disperse_coords = find_coords_in_rect(origin, ring->ring_gap);
    Coord waypoint_coords[5];
    for (int i = 0; i < 5; i++) {
        int64_t index = rng_randrange(&ctx->rng, 0, (int64_t)disperse_coords.len);
        waypoint_coords[i] = disperse_coords.items[(size_t)index];
    }
    coordvec_free(&disperse_coords);

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));
    Motion *motion = &ctx->terminal.arena.items[id].motion;
    Path *existing = (Path *)om_get(&motion->paths, "disperse");
    if (existing) {
        path_free(existing);
        Path *fresh = path_new("disperse", 0.14, false, no_ease, false, 0, 0, false);
        if (!fresh) {
            return NULL;
        }
        om_insert(&motion->paths, "disperse", fresh);
    } else {
        const char *out_id = NULL;
        if (motion_new_path(motion, 0.14, false, no_ease, false, 0, 0, false, "disperse", &out_id) != 0) {
            return NULL;
        }
    }
    Path *path = (Path *)om_get(&motion->paths, "disperse");
    for (int i = 0; i < 5; i++) {
        Waypoint wp;
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(path, waypoint_coords[i], NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            return NULL;
        }
        waypoint_free(&wp);
    }
    // The reference creates this path with loop_=true. The shared engine's
    // loop reactivation reuses the freed active-path string (ctx.c:380), which
    // is a use-after-free; reproduce the loop here by re-activating on
    // PATH_COMPLETE instead. Duplicate registration is expected on re-creation.
    {
        CallerKey caller;
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_PATH;
        caller.id = "disperse";
        EventAction action;
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_ACTIVATE_PATH;
        action.has_id = true;
        action.id = "disperse";
        (void)engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action);
    }
    return "disperse";
}

static int ring_add_character(Rings *st, EngineCtx *ctx, Ring *ring, CharId id, bool clockwise) {
    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    const char *input_symbol = ch->input_symbol;
    bool uses_pre = ch->uses_input_preexisting_colors;

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));
    int rc = 0;

    const char *gradient_scn =
        animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE, false, no_ease,
                            "gradient", uses_pre);
    Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, gradient_scn);
    if (dynamic) {
        ColorPair colors;
        memset(&colors, 0, sizeof(colors));
        if ((size_t)id < st->map_len && st->final_present[id]) {
            colors = st->final_colors[id];
        }
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        vp.colors = colors;
        if (scene_add_frame(scene, input_symbol, 1, &vp) != 0) {
            rc = -1;
        }
    } else {
        Color final_fg;
        memset(&final_fg, 0, sizeof(final_fg));
        if ((size_t)id < st->map_len && st->final_present[id]) {
            final_fg = st->final_colors[id].fg;
        }
        Gradient char_gradient;
        if (gradient_pair(final_fg, ring->ring_color, 8, &char_gradient) != 0) {
            rc = -1;
        } else {
            const char *syms[1] = {input_symbol};
            if (scene_apply_gradient_to_symbols(scene, syms, 1, 3, &char_gradient, NULL) != 0) {
                rc = -1;
            }
            gradient_free(&char_gradient);
        }
    }

    Orbit *orbit = &st->orbits[id];
    if (rc == 0) {
        orbit->stops = clockwise ? ring->clockwise : ring->counter_clockwise;
        orbit->n_stops = clockwise ? ring->cw_len : ring->cc_len;
        orbit->first = ring->characters.len % orbit->n_stops;
        orbit->lengths = calloc(orbit->n_stops, sizeof(StopLength));
        const char *path_id = NULL;
        Motion *motion = &ctx->terminal.arena.items[id].motion;
        if (!orbit->lengths || motion_new_path(motion, ring->rotation_speed, false, no_ease, false, 0, 0, false,
                                               "ring", &path_id) != 0) {
            rc = -1;
        } else {
            orbit->path = (Path *)om_get(&motion->paths, path_id);
            Waypoint wp;
            memset(&wp, 0, sizeof(wp));
            rc = path_new_waypoint(orbit->path, orbit_stop(orbit), NULL, 0, "0", &wp);
            waypoint_free(&wp);
        }
    }

    if (rc == 0) {
        const char *disperse_scn =
            animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE, false,
                                no_ease, "disperse", uses_pre);
        // Scene ids are interned: look the scene up by the id itself.
        scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, disperse_scn);
        if (dynamic) {
            ColorPair colors;
            memset(&colors, 0, sizeof(colors));
            if ((size_t)id < st->map_len && st->final_present[id]) {
                colors = st->final_colors[id];
            }
            VisualParams vp;
            memset(&vp, 0, sizeof(vp));
            vp.has_colors = true;
            vp.colors = colors;
            if (scene_add_frame(scene, input_symbol, 1, &vp) != 0) {
                rc = -1;
            }
        } else {
            Color final_fg;
            memset(&final_fg, 0, sizeof(final_fg));
            if ((size_t)id < st->map_len && st->final_present[id]) {
                final_fg = st->final_colors[id].fg;
            }
            Gradient disperse_gradient;
            if (gradient_pair(ring->ring_color, final_fg, 8, &disperse_gradient) != 0) {
                rc = -1;
            } else {
                const char *syms[1] = {input_symbol};
                if (scene_apply_gradient_to_symbols(scene, syms, 1, 10, &disperse_gradient, NULL) != 0) {
                    rc = -1;
                }
                gradient_free(&disperse_gradient);
            }
        }
    }

    if (rc == 0) {
        // A ring of one stop has nowhere to go on to.
        if (orbit->n_stops > 1 && orbit_on_complete(ctx, id, orbit->path->path_id, CB_ORBIT_NEXT) != 0) {
            rc = -1;
        }
    }

    if (rc == 0) {
        idvec_push(&ring->characters, id);
    }

    return rc;
}

static int ring_disperse(Rings *st, EngineCtx *ctx, Effect *self, Ring *ring) {
    int rc = 0;
    for (size_t i = 0; i < ring->characters.len && rc == 0; i++) {
        CharId id = ring->characters.items[i];
        Motion *motion = &ctx->terminal.arena.items[id].motion;
        Orbit *orbit = &st->orbits[id];
        orbit->resume = motion->active_path == orbit->path->path_id ? NULL : motion->active_path;
        if (!motion->active_path) orbit->at = 0;
        Coord current_coord = motion->current_coord;
        const char *disperse_path = ring_make_disperse_waypoints(ctx, ring, id, current_coord);
        if (!disperse_path) {
            rc = -1;
            break;
        }
        engine_activate_path(ctx, self, id, disperse_path);
        engine_activate_scene(ctx, self, id, "disperse");
    }
    return rc;
}

static int ring_spin(Rings *st, EngineCtx *ctx, Effect *self, Ring *ring) {
    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));
    int rc = 0;
    for (size_t i = 0; i < ring->characters.len && rc == 0; i++) {
        CharId id = ring->characters.items[i];
        const Orbit *orbit = &st->orbits[id];
        Coord first_waypoint_coord = orbit_stop(orbit);
        if (orbit->resume) {
            const Path *last_path = (const Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, orbit->resume);
            if (!last_path || last_path->waypoints_len == 0) {
                rc = -1;
                break;
            }
            first_waypoint_coord = last_path->waypoints[0].coord;
        }
        const char *condense_path = NULL;
        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.1, false, no_ease, false, 0, 0, false, "",
                            &condense_path) != 0) {
            rc = -1;
            break;
        }
        Path *condense = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, condense_path);
        Waypoint wp;
        memset(&wp, 0, sizeof(wp));
        if (path_new_waypoint(condense, first_waypoint_coord, NULL, 0, "", &wp) != 0) {
            waypoint_free(&wp);
            rc = -1;
            break;
        }
        waypoint_free(&wp);

        if (orbit->resume) {
            const char *chain[2] = {condense_path, orbit->resume};
            rc = engine_chain_paths(ctx, id, chain, 2, false);
        } else {
            rc = orbit_on_complete(ctx, id, condense_path, CB_ORBIT_RESUME);
        }
        if (rc != 0) {
            break;
        }
        engine_activate_path(ctx, self, id, condense_path);
        engine_activate_scene(ctx, self, id, "gradient");
    }
    return rc;
}

// The rings that fit the canvas, smallest first.
static int rings_make_rings(Rings *st, EngineCtx *ctx, int64_t ring_gap) {
    const RingsConfig *cfg = &st->config;
    Coord center = ctx->terminal.canvas.center;
    int64_t radius_limit =
        ctx->terminal.canvas.right > ctx->terminal.canvas.top ? ctx->terminal.canvas.right : ctx->terminal.canvas.top;
    int64_t radius = 1;
    while (radius < radius_limit) {
        CoordVec ring_coords = find_coords_on_circle(center, radius, 7 * radius, true);
        size_t in_canvas_count = 0;
        for (size_t i = 0; i < ring_coords.len; i++) {
            if (canvas_coord_is_in_canvas(&ctx->terminal.canvas, ring_coords.items[i])) {
                in_canvas_count++;
            }
        }
        if (ring_coords.len == 0 || (double)in_canvas_count / (double)ring_coords.len < 0.25) {
            coordvec_free(&ring_coords);
            break;
        }
        if (st->rings_len == st->rings_cap) {
            size_t cap = st->rings_cap ? st->rings_cap * 2 : 8;
            Ring *grown = realloc(st->rings, cap * sizeof(Ring));
            if (!grown) {
                coordvec_free(&ring_coords);
                return -1;
            }
            st->rings = grown;
            st->rings_cap = cap;
        }
        Color ring_color = cfg->ring_colors.items[st->rings_len % cfg->ring_colors.len];
        st->rings[st->rings_len++] = ring_new(ctx, cfg, radius, center, ring_coords, ring_gap, ring_color);
        radius += ring_gap;
    }
    return 0;
}

static void painted_free(PaintedRings *p) {
    if (!p) return;
    free(p->column);
    free(p->row);
    free(p->home_column);
    free(p->home_row);
    free(p->cell);
    free(p->look);
    free(p->members);
    free(p->fades[0]);
    free(p->fades[1]);
    free(p->member_lines);
    free(p->wanders);
    free(p->others);
    free(p->other_lines);
    free(p->home_lines);
    free(p->track);
    for (size_t e = 0; e < EASES; e++) {
        for (size_t m = 0; m < p->ease_cap[e]; m++) free(p->ease_tables[e][m]);
        free(p->ease_tables[e]);
    }
    free(p->frame);
    free(p);
}

static double line_length(int32_t column, int32_t row, int32_t to_column, int32_t to_row) {
    return find_length_of_line(coord_new(column, row), coord_new(to_column, to_row), true);
}

// The easing at every step of a path of max_steps. Without memory for it the
// walk eases each step itself.
static const double *ease_factors(PaintedRings *p, size_t e, int64_t max_steps) {
    size_t steps = (size_t)max_steps;
    if (steps >= p->ease_cap[e]) {
        size_t cap = p->ease_cap[e] ? p->ease_cap[e] : 256;
        while (cap <= steps) cap *= 2;
        double **grown = realloc(p->ease_tables[e], cap * sizeof(double *));
        if (!grown) return NULL;
        for (size_t m = p->ease_cap[e]; m < cap; m++) grown[m] = NULL;
        p->ease_tables[e] = grown;
        p->ease_cap[e] = cap;
    }
    double **table = &p->ease_tables[e][steps];
    if (!*table && (*table = malloc((steps + 1) * sizeof(double)))) {
        for (size_t step = 0; step <= steps; step++) {
            (*table)[step] = easing_ease(&p->eases[e], (double)step / (double)steps);
        }
    }
    return *table;
}

// eased is an EASED_ constant, or -1 for an even speed.
static void line_start(PaintedRings *p, LineWalk *line, int32_t column, int32_t row, int32_t to_column,
                       int32_t to_row, double speed, int eased) {
    line->from_x = (double)column;
    line->from_y = (double)row;
    line->to_x = (double)to_column;
    line->to_y = (double)to_row;
    line->length = line_length(column, row, to_column, to_row);
    int64_t steps = py_round_half_even(line->length / speed);
    line->step = 0.0;
    line->max_steps = (double)steps;
    line->ease = eased < 0 ? NULL : &p->eases[eased];
    line->factors = eased < 0 || steps == 0 ? NULL : ease_factors(p, (size_t)eased, steps);
}

// One tick along the line; true on its last.
static inline bool line_step(LineWalk *line, int32_t *column, int32_t *row) {
    if (line->max_steps == 0.0) {
        *column = (int32_t)line->to_x;
        *row = (int32_t)line->to_y;
        return true;
    }
    line->step += 1.0;
    double t;
    if (line->factors) {
        t = line->factors[(size_t)line->step] * line->length;
    } else {
        double ratio = line->step / line->max_steps;
        t = (line->ease ? easing_ease(line->ease, ratio) : ratio) * line->length;
    }
    // Past the end the engine takes the length off and adds it again.
    if (t > line->length) t = t - line->length + line->length;
    t /= line->length;
    if (!line->ease && t > 1.0) t = 1.0;
    *column = paint_between(line->from_x, line->to_x, t);
    *row = paint_between(line->from_y, line->to_y, t);
    return line->step == line->max_steps;
}

// Five random places around a coordinate, and the lengths between them.
static void wander_plan(Wander *w, Rng *rng, int32_t column, int32_t row, int64_t gap) {
    const int64_t side = 2 * gap + 1;
    for (int i = 1; i < 6; i++) {
        int64_t at = rng_randrange(rng, 0, side * side);
        w->x[i] = (double)(column - gap + at / side);
        w->y[i] = (double)(row - gap + at % side);
    }
    w->total = 0.0;
    w->length[0] = 0.0;
    for (int i = 1; i < 5; i++) {
        w->length[i] = line_length((int32_t)w->x[i], (int32_t)w->y[i], (int32_t)w->x[i + 1], (int32_t)w->y[i + 1]);
        w->total += w->length[i];
    }
}

// Sets out for the first place. The engine adds the new way there to the total
// and takes the old one off, which leaves a rounding error that it keeps.
static void wander_start(Wander *w, int32_t column, int32_t row) {
    w->x[0] = (double)column;
    w->y[0] = (double)row;
    double length = line_length(column, row, (int32_t)w->x[1], (int32_t)w->y[1]);
    w->total += length;
    w->total -= w->length[0];
    w->length[0] = length;
    w->step = 0.0;
    w->max_steps = (double)py_round_half_even(w->total / 0.14);
    w->leg = 0;
}

static inline bool wander_step(Wander *w, int32_t *column, int32_t *row) {
    if (w->max_steps == 0.0) {
        *column = (int32_t)w->x[5];
        *row = (int32_t)w->y[5];
        return true;
    }
    w->step += 1.0;
    double travel = w->step / w->max_steps * w->total;
    // One by one, as the engine does: their sum would round differently.
    for (uint32_t i = 0; i < w->leg; i++) travel -= w->length[i];
    while (travel > w->length[w->leg]) {
        if (w->leg == 4) break;
        travel -= w->length[w->leg++];
    }
    double length = w->length[w->leg];
    if (travel > length) travel = travel - length + length;
    double t = length == 0.0 ? 0.0 : travel / length;
    if (t > 1.0) t = 1.0;
    *column = paint_between(w->x[w->leg], w->x[w->leg + 1], t);
    *row = paint_between(w->y[w->leg], w->y[w->leg + 1], t);
    return w->step == w->max_steps;
}

static int track_push(PaintedRings *p, int32_t column, int32_t row, size_t stop) {
    if (p->track_len == p->track_cap) {
        size_t cap = p->track_cap ? p->track_cap * 2 : 1024;
        TrackTick *grown = realloc(p->track, cap * sizeof(TrackTick));
        if (!grown) return -1;
        p->track = grown;
        p->track_cap = cap;
    }
    p->track[p->track_len++] = (TrackTick){paint_cell(&p->view, column, row), column, row, (uint32_t)stop};
    return 0;
}

static int track_build(PaintedRings *p, const Coord *stops, size_t n, double speed) {
    for (size_t k = 0; k < n; k++) {
        Coord from = stops[k ? k - 1 : n - 1];
        Coord to = stops[k];
        LineWalk line;
        line_start(p, &line, (int32_t)from.column, (int32_t)from.row, (int32_t)to.column, (int32_t)to.row, speed, -1);
        int32_t column;
        int32_t row;
        bool last;
        do {
            last = line_step(&line, &column, &row);
            if (track_push(p, column, row, k) != 0) return -1;
        } while (!last);
    }
    return 0;
}

// The two scenes of a ring character: to the ring's colour and back.
static int painted_fades(PaintedRings *p, EffectCharacter *ch, FrameMemo *const memos[2], size_t member,
                         Color final, Color ring_color) {
    static const int64_t durations[2] = {3, 10};
    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));
    for (int way = 0; way < 2; way++) {
        const FrameRun *run = framemo_get_run(memos[way], ch->input_symbol, final);
        if (!run) {
            const char *name = animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, "",
                                                   ch->uses_input_preexisting_colors);
            Scene *scene = name ? (Scene *)om_get(&ch->animation.scenes, name) : NULL;
            Gradient gradient;
            if (!scene || gradient_pair(way == SCENE_GRADIENT ? final : ring_color,
                                        way == SCENE_GRADIENT ? ring_color : final, 8, &gradient) != 0) {
                return -1;
            }
            const char *symbols[1] = {ch->input_symbol};
            int rc = scene_apply_gradient_to_symbols(scene, symbols, 1, durations[way], &gradient, NULL);
            gradient_free(&gradient);
            if (rc != 0 || framemo_put(memos[way], ch->input_symbol, final, scene) != 0) return -1;
            run = framemo_get_run(memos[way], ch->input_symbol, final);
            // Two stops always give steps + 1 colours, so all runs are alike.
            p->scenes[way].frames = run->len;
            p->scenes[way].duration = durations[way];
        }
        p->fades[way][member] = run->frames;
    }
    return 0;
}

// Whether the looks and the painter order are as simple as painted_build needs.
static bool painted_covers(const Rings *st, const EngineCtx *ctx) {
    const Terminal *t = &ctx->terminal;
    const FloatRange speed = st->config.spin_speed;
    // A track holds a cell per tick: no endless ones.
    if (t->config.existing_color_handling != EXISTING_COLOR_IGNORE || !paint_view_fits(t) ||
        !(speed.start >= 0.05 && speed.end >= 0.05)) {
        return false;
    }
    for (size_t id = 1; id < t->arena.len; id++) {
        if (t->arena.items[id].character_id <= t->arena.items[id - 1].character_id) return false;
    }
    return true;
}

static int painted_build(Rings *st, EngineCtx *ctx, const CoordColorMap *mapping, const CharId *characters, size_t n,
                         int64_t ring_gap) {
    Terminal *t = &ctx->terminal;
    PaintedRings *p = st->painted = calloc(1, sizeof(PaintedRings));
    if (!p) return -1;
    terminal_take_grid(t);
    p->view = paint_view(t);
    p->len = n;
    p->scene = -1;
    p->eases[EASED_INITIAL] = easing_named(EASE_OUT_CUBIC);
    p->eases[EASED_EXTERNAL] = easing_named(EASE_OUT_SINE);
    p->eases[EASED_HOME] = easing_named(EASE_OUT_QUAD);
    p->column = malloc((n + 1) * sizeof(int32_t));
    p->row = malloc((n + 1) * sizeof(int32_t));
    p->home_column = malloc((n + 1) * sizeof(int32_t));
    p->home_row = malloc((n + 1) * sizeof(int32_t));
    p->cell = malloc((n + 1) * sizeof(uint32_t));
    p->look = malloc((n + 1) * sizeof(VisualHandle));
    p->others = malloc((n + 1) * sizeof(uint32_t));
    p->frame = calloc((size_t)p->view.off + 1, sizeof(VisualHandle));
    CharId *pending = malloc((n + 1) * sizeof(CharId));
    uint32_t *slots = malloc((t->arena.len + 1) * sizeof(uint32_t));
    Color *finals = calloc(n + 1, sizeof(Color));
    bool *on_ring = calloc(n + 1, sizeof(bool));
    const size_t n_colors = st->config.ring_colors.len;
    FrameMemo **memos = calloc(2 * n_colors + 1, sizeof(FrameMemo *));
    int rc = p->column && p->row && p->home_column && p->home_row && p->cell && p->look && p->others && p->frame &&
                     pending && slots && finals && on_ring && memos
                 ? 0
                 : -1;
    for (size_t i = 0; i < 2 * n_colors && rc == 0; i++) {
        memos[i] = framemo_new();
        if (!memos[i]) rc = -1;
    }
    if (rc == 0) {
        for (size_t id = 0; id < t->arena.len; id++) slots[id] = UINT32_MAX;
        for (size_t i = 0; i < n; i++) slots[characters[i]] = 0;
        uint32_t next = 0;
        for (size_t id = 0; id < t->arena.len; id++) {
            if (slots[id] == UINT32_MAX) continue;
            const EffectCharacter *ch = &t->arena.items[id];
            uint32_t slot = slots[id] = next++;
            p->home_column[slot] = p->column[slot] = (int32_t)ch->input_coord.column;
            p->home_row[slot] = p->row[slot] = (int32_t)ch->input_coord.row;
            p->cell[slot] = paint_cell(&p->view, p->column[slot], p->row[slot]);
            const Color *mapped = coordcolormap_get(mapping, ch->input_coord);
            if (mapped) finals[slot] = *mapped;
            ColorPair colors;
            memset(&colors, 0, sizeof(colors));
            colors.has_fg = true;
            colors.fg = finals[slot];
            p->look[slot] = visual_make_appearance(ch->input_symbol, &colors, false, t->config.no_color,
                                                   t->config.xterm_colors);
        }
        memcpy(pending, characters, n * sizeof(CharId));
        rng_shuffle(&ctx->rng, pending, n, sizeof(CharId));
        rc = rings_make_rings(st, ctx, ring_gap);
    }
    if (rc == 0) {
        size_t room = 0;
        for (size_t r = 0; r < st->rings_len; r++) room += st->rings[r].cc_len;
        p->members_len = room < n ? room : n;
        p->others_len = n - p->members_len;
        p->members = calloc(p->members_len + 1, sizeof(RingMember));
        p->fades[0] = calloc(p->members_len + 1, sizeof(Frame *));
        p->fades[1] = calloc(p->members_len + 1, sizeof(Frame *));
        p->member_lines = malloc((p->members_len + 1) * sizeof(LineWalk));
        p->wanders = malloc((p->members_len + 1) * sizeof(Wander));
        p->other_lines = malloc((p->others_len + 1) * sizeof(LineWalk));
        if (!p->members || !p->fades[0] || !p->fades[1] || !p->member_lines || !p->wanders || !p->other_lines) {
            rc = -1;
        }
    }
    size_t placed = 0;
    for (size_t r = 0; r < st->rings_len && placed < p->members_len && rc == 0; r++) {
        const Ring *ring = &st->rings[r];
        size_t first = p->track_len;
        rc = track_build(p, r % 2 ? ring->clockwise : ring->counter_clockwise, ring->cc_len, ring->rotation_speed);
        for (size_t k = 0; k < ring->cc_len && placed < p->members_len && rc == 0; k++, placed++) {
            uint32_t slot = slots[pending[placed]];
            p->members[placed] = (RingMember){.slot = slot,
                                              .walk = RW_REST,
                                              .stop = (uint32_t)k,
                                              .track = (uint32_t)first,
                                              .track_end = (uint32_t)p->track_len};
            on_ring[slot] = true;
            rc = painted_fades(p, &t->arena.items[pending[placed]], memos + 2 * (r % n_colors), placed, finals[slot],
                               ring->ring_color);
        }
    }
    for (size_t i = 0, k = 0; i < n && rc == 0; i++) {
        uint32_t slot = slots[characters[i]];
        if (on_ring[slot]) continue;
        Coord to = canvas_random_coord(&t->canvas, &ctx->rng, true, false);
        line_start(p, &p->other_lines[k], p->column[slot], p->row[slot], (int32_t)to.column, (int32_t)to.row, 0.8,
                   EASED_EXTERNAL);
        p->others[k++] = slot;
    }
    for (size_t i = 0; memos && i < 2 * n_colors; i++) framemo_free(memos[i]);
    free(memos);
    free(on_ring);
    free(finals);
    free(slots);
    free(pending);
    return rc;
}

static const Coord *member_stop(const Rings *st, size_t ring, const RingMember *m) {
    return (ring % 2 ? st->rings[ring].clockwise : st->rings[ring].counter_clockwise) + m->stop;
}

// The ring of members[i], for a loop that goes through them in order.
static size_t ring_of(const Rings *st, size_t i, size_t *ring, size_t *end) {
    while (i >= *end) *end += st->rings[++*ring].cc_len;
    return *ring;
}

static void painted_play(PaintedRings *p, int scene) {
    if (!p->members_len) return;
    p->scene = scene;
    p->recolor = true;
}

static void painted_first_dispersal(Rings *st, EngineCtx *ctx) {
    PaintedRings *p = st->painted;
    size_t ring = 0;
    size_t end = st->rings_len ? st->rings[0].cc_len : 0;
    for (size_t i = 0; i < p->members_len; i++) {
        RingMember *m = &p->members[i];
        const size_t r = ring_of(st, i, &ring, &end);
        const Coord *stop = member_stop(st, r, m);
        Wander *w = &p->wanders[i];
        wander_plan(w, &ctx->rng, (int32_t)stop->column, (int32_t)stop->row, st->rings[r].ring_gap);
        line_start(p, &p->member_lines[i], p->column[m->slot], p->row[m->slot], (int32_t)w->x[1], (int32_t)w->y[1],
                   0.3, EASED_INITIAL);
        m->walk = RW_INITIAL;
    }
    p->moving = true;
    painted_play(p, SCENE_DISPERSE);
}

static void painted_disperse(Rings *st, EngineCtx *ctx) {
    PaintedRings *p = st->painted;
    size_t ring = 0;
    size_t end = st->rings_len ? st->rings[0].cc_len : 0;
    for (size_t i = 0; i < p->members_len; i++) {
        RingMember *m = &p->members[i];
        m->resume = 0;
        if (m->walk == RW_CONDENSE) {
            m->resume = m->behind + 1;
        } else if (m->wait > 1) {
            m->resume = m->wait - 1;
        } else if (m->wait == 0) {
            uint32_t next = m->tick + 1 == m->track_end ? m->track : m->tick + 1;
            m->stop = p->track[next].stop;
        }
        const size_t r = ring_of(st, i, &ring, &end);
        const int32_t column = p->column[m->slot];
        const int32_t row = p->row[m->slot];
        wander_plan(&p->wanders[i], &ctx->rng, column, row, st->rings[r].ring_gap);
        wander_start(&p->wanders[i], column, row);
        m->walk = RW_WANDER;
    }
    painted_play(p, SCENE_DISPERSE);
}

static void painted_condense(Rings *st) {
    PaintedRings *p = st->painted;
    size_t ring = 0;
    size_t end = st->rings_len ? st->rings[0].cc_len : 0;
    for (size_t i = 0; i < p->members_len; i++) {
        RingMember *m = &p->members[i];
        const Coord *stop = member_stop(st, ring_of(st, i, &ring, &end), m);
        line_start(p, &p->member_lines[i], p->column[m->slot], p->row[m->slot], (int32_t)stop->column,
                   (int32_t)stop->row, 0.1, -1);
        m->behind = m->resume;
        m->walk = RW_CONDENSE;
    }
    painted_play(p, SCENE_GRADIENT);
}

static int painted_go_home(PaintedRings *p) {
    p->home_lines = malloc((p->len + 1) * sizeof(LineWalk));
    if (!p->home_lines) return -1;
    double most = 1.0;
    for (size_t i = 0; i < p->len; i++) {
        line_start(p, &p->home_lines[i], p->column[i], p->row[i], p->home_column[i], p->home_row[i], 0.8,
                   EASED_HOME);
        if (p->home_lines[i].max_steps > most) most = p->home_lines[i].max_steps;
    }
    p->home_steps = (size_t)most;
    painted_play(p, SCENE_DISPERSE);
    return 0;
}

static inline void place(PaintedRings *p, uint32_t slot, int32_t column, int32_t row) {
    p->column[slot] = column;
    p->row[slot] = row;
    p->cell[slot] = paint_cell(&p->view, column, row);
}

static void member_step(PaintedRings *p, size_t i) {
    RingMember *m = &p->members[i];
    int32_t column = 0;
    int32_t row = 0;
    switch ((RingWalk)m->walk) {
        case RW_REST:
            return;
        case RW_TRACK: {
            if (m->wait) {
                m->wait--;
                return;
            }
            if (++m->tick == m->track_end) m->tick = m->track;
            const TrackTick *at = &p->track[m->tick];
            p->column[m->slot] = at->column;
            p->row[m->slot] = at->row;
            p->cell[m->slot] = at->cell;
            return;
        }
        case RW_WANDER:
            if (wander_step(&p->wanders[i], &column, &row)) wander_start(&p->wanders[i], column, row);
            break;
        case RW_INITIAL:
            if (line_step(&p->member_lines[i], &column, &row)) {
                wander_start(&p->wanders[i], column, row);
                m->walk = RW_WANDER;
            }
            break;
        case RW_CONDENSE:
            if (line_step(&p->member_lines[i], &column, &row)) {
                // The interrupted ways end at the same stop, and so does the
                // path to the stop it had left for.
                m->walk = RW_TRACK;
                m->wait = m->behind + 1;
                m->tick = m->track;
                while (p->track[m->tick].stop != m->stop) m->tick++;
                while (m->tick + 1 < m->track_end && p->track[m->tick + 1].stop == m->stop) m->tick++;
            }
            break;
    }
    place(p, m->slot, column, row);
}

// Plays the ring characters' scene for a tick.
static void painted_recolor(PaintedRings *p) {
    if (p->scene < 0) return;
    const int scene = p->scene;
    size_t head = p->scenes[scene].head;
    if (p->scenes[scene].elapsed == 0 || p->recolor) {
        const Frame *const *fades = p->fades[scene];
        for (size_t i = 0; i < p->members_len; i++) p->look[p->members[i].slot] = fades[i][head].visual;
        p->recolor = false;
    }
    if (++p->scenes[scene].elapsed == p->scenes[scene].duration) {
        p->scenes[scene].elapsed = 0;
        if (++p->scenes[scene].head == p->scenes[scene].frames) {
            p->scenes[scene].head = 0;
            p->scene = -1;
        }
    }
}

static void painted_tick(PaintedRings *p) {
    painted_recolor(p);
    if (p->home_lines) {
        if (!p->home_steps) return;
        p->home_steps--;
        for (size_t i = 0; i < p->len; i++) {
            LineWalk *line = &p->home_lines[i];
            if (line->max_steps < 0.0) continue;
            int32_t column;
            int32_t row;
            if (line_step(line, &column, &row)) line->max_steps = -1.0;
            place(p, (uint32_t)i, column, row);
        }
        return;
    }
    for (size_t i = 0; i < p->members_len; i++) member_step(p, i);
    for (size_t i = 0; i < p->others_len; i++) {
        LineWalk *line = &p->other_lines[i];
        if (line->max_steps < 0.0) continue;
        int32_t column;
        int32_t row;
        uint32_t slot = p->others[i];
        bool last = line_step(line, &column, &row);
        place(p, slot, column, row);
        if (last) {
            // Out of sight until it goes home.
            line->max_steps = -1.0;
            p->cell[slot] = p->view.off;
        }
    }
}

static const char *painted_next_frame(Rings *st, EngineCtx *ctx) {
    PaintedRings *p = st->painted;
    const RingsConfig *cfg = &st->config;
    switch (st->phase) {
        case RINGS_START:
            if (st->initial_phase_time_remaining == 0) {
                st->phase = RINGS_DISPERSE;
            } else {
                st->initial_phase_time_remaining -= 1;
            }
            break;
        case RINGS_DISPERSE:
            if (!st->initial_disperse_complete) {
                st->initial_disperse_complete = true;
                painted_first_dispersal(st, ctx);
            } else if (st->disperse_time_remaining == 0) {
                st->phase = RINGS_SPIN;
                st->cycles_remaining -= 1;
                st->spin_time_remaining = cfg->spin_duration;
                painted_condense(st);
            } else {
                st->disperse_time_remaining -= 1;
            }
            break;
        case RINGS_SPIN:
            if (st->spin_time_remaining != 0) {
                st->spin_time_remaining -= 1;
            } else if (st->cycles_remaining == 0) {
                st->phase = RINGS_FINAL;
                if (painted_go_home(p) != 0) return NULL;
            } else {
                st->disperse_time_remaining = cfg->disperse_duration;
                painted_disperse(st, ctx);
                st->phase = RINGS_DISPERSE;
            }
            break;
        case RINGS_FINAL:
            if (!p->home_steps && p->scene < 0) st->phase = RINGS_COMPLETE;
            break;
        case RINGS_COMPLETE:
            return NULL;
    }
    if (p->moving) painted_tick(p);
    if (p->moving || !p->painted_once) {
        p->painted_once = true;
        memset(p->frame, 0, (size_t)p->view.off * sizeof(VisualHandle));
        for (size_t i = 0; i < p->len; i++) p->frame[p->cell[i]] = p->look[i];
        paint_grid(&ctx->terminal, p->frame);
    }
    return engine_frame(ctx);
}

static int rings_build(Effect *self, EngineCtx *ctx) {
    Rings *st = self->state;
    RingsConfig *cfg = &st->config;
    int rc = 0;

    int64_t min_dim = ctx->terminal.canvas.top < ctx->terminal.canvas.right ? ctx->terminal.canvas.top
                                                                           : ctx->terminal.canvas.right;
    int64_t ring_gap = py_round_half_even((double)min_dim * cfg->ring_gap);
    if (ring_gap < 1) {
        ring_gap = 1;
    }

    Gradient final_gradient;
    memset(&final_gradient, 0, sizeof(final_gradient));
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len,
                     cfg->final_gradient_steps.items, cfg->final_gradient_steps.len, false, false,
                     &final_gradient) != 0) {
        return -1;
    }
    CoordColorMap final_gradient_mapping;
    memset(&final_gradient_mapping, 0, sizeof(final_gradient_mapping));
    if (gradient_build_coordinate_color_mapping(&final_gradient, ctx->terminal.canvas.text_bottom,
                                                ctx->terminal.canvas.text_top, ctx->terminal.canvas.text_left,
                                                ctx->terminal.canvas.text_right, cfg->final_gradient_direction,
                                                &final_gradient_mapping) != 0) {
        gradient_free(&final_gradient);
        return -1;
    }

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    CharacterFilter filter = character_filter_default();

    size_t characters_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, filter,
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &characters_len);

    st->phase = RINGS_START;
    st->initial_disperse_complete = false;
    st->spin_time_remaining = cfg->spin_duration;
    st->disperse_time_remaining = cfg->disperse_duration;
    st->cycles_remaining = cfg->spin_disperse_cycles;
    st->initial_phase_time_remaining = 100;

    if (painted_covers(st, ctx)) {
        rc = painted_build(st, ctx, &final_gradient_mapping, characters, characters_len, ring_gap);
        free(characters);
        coordcolormap_free(&final_gradient_mapping);
        gradient_free(&final_gradient);
        return rc;
    }

    st->map_len = ctx->terminal.arena.len;
    st->final_colors = calloc(st->map_len ? st->map_len : 1, sizeof(ColorPair));
    st->final_present = calloc(st->map_len ? st->map_len : 1, sizeof(bool));

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    RingIdVec pending;
    memset(&pending, 0, sizeof(pending));
    for (size_t i = 0; i < characters_len && rc == 0; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        Coord input_coord = ch->input_coord;
        const char *input_symbol = ch->input_symbol;
        bool uses_pre = ch->uses_input_preexisting_colors;
        ColorPair final_colors;
        memset(&final_colors, 0, sizeof(final_colors));
        if (dynamic) {
            final_colors.has_fg = ch->animation.has_input_fg;
            final_colors.fg = ch->animation.input_fg_color;
            final_colors.has_bg = ch->animation.has_input_bg;
            final_colors.bg = ch->animation.input_bg_color;
        } else {
            const Color *mapped = coordcolormap_get(&final_gradient_mapping, input_coord);
            final_colors.has_fg = true;
            if (mapped) {
                final_colors.fg = *mapped;
            }
        }
        if ((size_t)id < st->map_len) {
            st->final_colors[id] = final_colors;
            st->final_present[id] = true;
        }

        const char *start_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false,
                                                    SYNC_DISTANCE, false, no_ease, "", uses_pre);
        Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, start_scn);
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        vp.colors = final_colors;
        if (scene_add_frame(scene, input_symbol, 1, &vp) != 0) {
            rc = -1;
        }

        if (rc == 0) {
            const char *home_path = NULL;
            if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.8, true, easing_named(EASE_OUT_QUAD),
                                false, 0, 0, false, "home", &home_path) != 0) {
                rc = -1;
            } else {
                Path *path = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, home_path);
                Waypoint wp;
                memset(&wp, 0, sizeof(wp));
                if (path_new_waypoint(path, input_coord, NULL, 0, "", &wp) != 0) {
                    waypoint_free(&wp);
                    rc = -1;
                } else {
                    waypoint_free(&wp);
                }
            }
        }

        if (rc == 0) {
            engine_activate_scene(ctx, self, id, start_scn);
            terminal_set_character_visibility(&ctx->terminal, id, true);
            idvec_push(&pending, id);
        }
    }
    free(characters);

    if (rc != 0) {
        idvec_free(&pending);
        coordcolormap_free(&final_gradient_mapping);
        gradient_free(&final_gradient);
        return -1;
    }

    rng_shuffle(&ctx->rng, pending.items, pending.len, sizeof(CharId));

    rc = rings_make_rings(st, ctx, ring_gap);

    st->orbits = calloc(st->map_len ? st->map_len : 1, sizeof(Orbit));
    if (!st->orbits) rc = -1;
    bool *ring_chars = calloc(st->map_len ? st->map_len : 1, sizeof(bool));
    size_t pending_index = 0;
    for (size_t ring_count = 0; ring_count < st->rings_len && rc == 0; ring_count++) {
        Ring *ring = &st->rings[ring_count];
        for (size_t k = 0; k < ring->cc_len; k++) {
            if (pending_index < pending.len) {
                CharId next_character = pending.items[pending_index++];
                bool clockwise = ring_count % 2 == 1;
                if (ring_add_character(st, ctx, ring, next_character, clockwise) != 0) {
                    rc = -1;
                    break;
                }
                if ((size_t)next_character < st->map_len) {
                    ring_chars[next_character] = true;
                }
            }
        }
    }
    idvec_free(&pending);

    if (rc == 0) {
        size_t external_len = 0;
        CharId *external = terminal_get_characters(&ctx->terminal, &ctx->rng, filter,
                                                   CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &external_len);
        for (size_t i = 0; i < external_len && rc == 0; i++) {
            CharId id = external[i];
            if ((size_t)id < st->map_len && ring_chars[id]) {
                continue;
            }
            Coord external_coord = canvas_random_coord(&ctx->terminal.canvas, &ctx->rng, true, false);
            const char *external_path = NULL;
            if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.8, true, easing_named(EASE_OUT_SINE),
                                false, 0, 0, false, "external", &external_path) != 0) {
                rc = -1;
                break;
            }
            Path *path = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, external_path);
            Waypoint wp;
            memset(&wp, 0, sizeof(wp));
            if (path_new_waypoint(path, external_coord, NULL, 0, "", &wp) != 0) {
                waypoint_free(&wp);
                rc = -1;
                break;
            }
            waypoint_free(&wp);
            idvec_push(&st->non_ring_chars, id);

            CallerKey caller;
            memset(&caller, 0, sizeof(caller));
            caller.kind = CALLER_PATH;
            caller.id = "external";
            EventAction action;
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_CALLBACK;
            action.cb.id = CB_SET_INVISIBLE;
            action.cb.own_character_only = true;
            action.cb.args = NULL;
            action.cb.args_len = 0;
            if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
                rc = -1;
                break;
            }
        }
        free(external);
    }
    free(ring_chars);

    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);
    return rc != 0 ? -1 : 0;
}

static const char *rings_next_frame(Effect *self, EngineCtx *ctx) {
    Rings *st = self->state;
    RingsConfig *cfg = &st->config;
    if (st->painted) return painted_next_frame(st, ctx);
    if (st->phase == RINGS_COMPLETE) {
        return NULL;
    }
    switch (st->phase) {
        case RINGS_START:
            if (st->initial_phase_time_remaining == 0) {
                st->phase = RINGS_DISPERSE;
            } else {
                st->initial_phase_time_remaining -= 1;
            }
            break;
        case RINGS_DISPERSE:
            if (!st->initial_disperse_complete) {
                st->initial_disperse_complete = true;
                for (size_t ri = 0; ri < st->rings_len; ri++) {
                    Ring *ring = &st->rings[ri];
                    for (size_t ci = 0; ci < ring->characters.len; ci++) {
                        CharId id = ring->characters.items[ci];
                        Coord ring_start_coord = orbit_stop(&st->orbits[id]);
                        const char *disperse_path =
                            ring_make_disperse_waypoints(ctx, ring, id, ring_start_coord);
                        if (!disperse_path) {
                            return NULL;
                        }
                        Path *disperse = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, disperse_path);
                        Coord disperse_first_coord = disperse->waypoints[0].coord;
                        const char *initial_path = NULL;
                        if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.3, true,
                                            easing_named(EASE_OUT_CUBIC), false, 0, 0, false, "",
                                            &initial_path) != 0) {
                            return NULL;
                        }
                        Path *initial = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, initial_path);
                        Waypoint wp;
                        memset(&wp, 0, sizeof(wp));
                        if (path_new_waypoint(initial, disperse_first_coord, NULL, 0, "", &wp) != 0) {
                            waypoint_free(&wp);
                            return NULL;
                        }
                        waypoint_free(&wp);

                        CallerKey caller;
                        memset(&caller, 0, sizeof(caller));
                        caller.kind = CALLER_PATH;
                        caller.id = initial_path;
                        EventAction action;
                        memset(&action, 0, sizeof(action));
                        action.kind = ACTION_ACTIVATE_PATH;
                        action.has_id = true;
                        action.id = disperse_path;
                        if (engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &caller, &action) != 0) {
                            return NULL;
                        }
                        engine_activate_scene(ctx, self, id, "disperse");
                        engine_activate_path(ctx, self, id, initial_path);
                        ac_insert(&ctx->active_characters, id);
                    }
                }
                for (size_t i = 0; i < st->non_ring_chars.len; i++) {
                    CharId id = st->non_ring_chars.items[i];
                    engine_activate_path(ctx, self, id, "external");
                    ac_insert(&ctx->active_characters, id);
                }
            } else if (st->disperse_time_remaining == 0) {
                st->phase = RINGS_SPIN;
                st->cycles_remaining -= 1;
                st->spin_time_remaining = cfg->spin_duration;
                for (size_t ri = 0; ri < st->rings_len; ri++) {
                    if (ring_spin(st, ctx, self, &st->rings[ri]) != 0) {
                        return NULL;
                    }
                }
            } else {
                st->disperse_time_remaining -= 1;
            }
            break;
        case RINGS_SPIN:
            if (st->spin_time_remaining == 0) {
                if (st->cycles_remaining == 0) {
                    st->phase = RINGS_FINAL;
                    size_t characters_len = 0;
                    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng,
                                                                 character_filter_default(),
                                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &characters_len);
                    for (size_t i = 0; i < characters_len; i++) {
                        CharId id = characters[i];
                        terminal_set_character_visibility(&ctx->terminal, id, true);
                        engine_activate_path(ctx, self, id, "home");
                        ac_insert(&ctx->active_characters, id);
                        if (om_contains(&ctx->terminal.arena.items[id].motion.paths, "external")) {
                            continue;
                        }
                        engine_activate_scene(ctx, self, id, "disperse");
                    }
                    free(characters);
                } else {
                    st->disperse_time_remaining = cfg->disperse_duration;
                    for (size_t ri = 0; ri < st->rings_len; ri++) {
                        if (ring_disperse(st, ctx, self, &st->rings[ri]) != 0) {
                            return NULL;
                        }
                    }
                    st->phase = RINGS_DISPERSE;
                }
            } else {
                st->spin_time_remaining -= 1;
            }
            break;
        case RINGS_FINAL:
            if (ac_is_empty(&ctx->active_characters)) {
                st->phase = RINGS_COMPLETE;
            }
            break;
        case RINGS_COMPLETE:
            break;
    }
    engine_update(ctx, self);
    return engine_frame(ctx);
}

static void rings_callback(Effect *self, EngineCtx *ctx, CharId character, const EffectCallback *cb) {
    Rings *st = self->state;
    if (cb->id == CB_SET_INVISIBLE) {
        terminal_set_character_visibility(&ctx->terminal, character, false);
        return;
    }
    Orbit *orbit = &st->orbits[character];
    if (cb->id == CB_ORBIT_NEXT && ++orbit->at == orbit->n_stops) {
        orbit->at = 0;
    }
    orbit_go(ctx, self, character, orbit);
}

static void rings_destroy(Effect *self) {
    Rings *st = self->state;
    if (!st) {
        return;
    }
    for (size_t i = 0; i < st->rings_len; i++) {
        ring_free(&st->rings[i]);
    }
    free(st->rings);
    for (size_t i = 0; st->orbits && i < st->map_len; i++) {
        free(st->orbits[i].lengths);
    }
    free(st->orbits);
    idvec_free(&st->non_ring_chars);
    free(st->final_colors);
    free(st->final_present);
    painted_free(st->painted);
    free(st);
    free(self);
}

static const EffectOps RINGS_OPS = {rings_build, rings_next_frame, rings_destroy, rings_callback};

Effect *rings_make(const void *cfg) {
    Rings *st = calloc(1, sizeof(Rings));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const RingsConfig *)cfg;
    st->phase = RINGS_START;
    effect->ops = &RINGS_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec rings_specs[] = {
    EF_SPEC("ring-colors", 0, EF_COLOR_LIST, offsetof(RingsConfig, ring_colors)),
    EF_SPEC("ring-gap", 0, EF_FLOAT_POS, offsetof(RingsConfig, ring_gap)),
    EF_SPEC("spin-duration", 0, EF_POS_INT, offsetof(RingsConfig, spin_duration)),
    EF_SPEC("spin-speed", 0, EF_FLOAT_RANGE, offsetof(RingsConfig, spin_speed)),
    EF_SPEC("disperse-duration", 0, EF_POS_INT, offsetof(RingsConfig, disperse_duration)),
    EF_SPEC("spin-disperse-cycles", 0, EF_POS_INT, offsetof(RingsConfig, spin_disperse_cycles)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(RingsConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(RingsConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(RingsConfig, final_gradient_direction)),
};

const EffectEntry rings_entry = {
    "rings",
    rings_specs,
    sizeof(rings_specs) / sizeof(rings_specs[0]),
    sizeof(RingsConfig),
    rings_config_defaults,
    rings_free_config,
    rings_make,
};