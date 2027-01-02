#include "effects/binarypath.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/render_log.h"
#include "engine/animation.h"
#include "engine/canvas.h"
#include "engine/character.h"
#include "engine/ctx.h"
#include "engine/motion.h"
#include "engine/paint_path.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/ordmap.h"
#include "utils/pycompat.h"
#include "utils/remaining.h"

typedef enum {
    BINARY_TRAVEL,
    BINARY_WIPE,
} BinaryPhase;

typedef enum {
    ORIENTATION_COL,
    ORIENTATION_ROW,
} BinaryOrientation;

typedef struct {
    CharId *items;
    size_t len;
    size_t cap;
} BpIdVec;

typedef struct {
    CharId character;
    BpIdVec binary_characters;
    size_t launched;
    Coord input_coord;
    bool is_active;
} BinaryRep;

// A code point has at most 21 bits.
#define BITS_MAX 21
#define TRAIL_CELLS 64

// A character's bits and the way they take: straight legs, along a column or a
// row, towards the character. A leg is its length, doubled, plus 1 for a row leg.
typedef struct {
    uint32_t first_leg, end_leg;
    uint32_t first_look;  // its bits' looks, leading bit first
    uint32_t bits;
    int32_t column, row;          // where the way starts
    int32_t to_column, to_row;    // where it ends: the character's place
    double length;
    uint32_t cell;
    uint32_t traveller;           // its BitTrail while the bits travel
    const Frame *collapse;
} BitRoute;

// Bits on their way. They follow each other one tick apart, so the first one
// walks and the others are where it was.
typedef struct {
    double step, max_steps;
    double passed;         // length of the legs behind the head
    double leg;            // length of the one it is on
    double from, to;       // that leg, on the axis it moves along
    int32_t across;        // and its place on the other axis
    bool by_row;
    uint32_t next_leg;
    uint64_t start;        // the frame the head appeared on
    uint64_t arrived;      // the one it reached the character on, 0 before
    uint32_t at;           // trail[at] is the head's cell, the older ones follow
    uint32_t trail[TRAIL_CELLS];
} BitTrail;

typedef struct {
    uint32_t cell;
    const Frame *brighten;
} WipeCell;

typedef struct {
    const BitRoute *route;
    uint64_t start;
} Collapse;

// The whole effect without characters in the engine: see bits_next_frame.
typedef struct {
    PaintView view;
    BitRoute *routes;      // in painter order
    size_t routes_len;
    uint32_t *legs;
    size_t legs_len, legs_cap;
    VisualHandle *looks;
    size_t looks_len, looks_cap;
    uint64_t *travelling;  // a bit per route
    BitTrail *trails;
    uint32_t *free_trails;
    size_t free_len;
    size_t trails_len;
    Collapse *collapsing;  // oldest first
    size_t collapsing_head, collapsing_len;
    const int32_t *collapse_shape;  // the frame each tick shows
    uint64_t collapse_ticks;
    size_t brighten_len;
    WipeCell *wipe;
    size_t *wipe_ends;
    size_t wipe_groups, wipe_head;
    uint64_t wipe_start;
    VisualHandle *base;    // the characters
    VisualHandle *frame;   // and the bits over them
    FrameMemo *collapses, *brightens;
    uint64_t now;          // the current frame, from 1
    uint64_t busy_until;   // the last frame on which something still plays
} Bits;

typedef struct {
    BinaryPathConfig config;
    Bits *painted;  // NULL when every character runs in the engine
    BinaryRep *pending;
    size_t pending_len;
    size_t pending_cap;
    Remaining pending_left;  // the pending entries not yet drawn
    ColorPair *final_colors;
    bool *final_present;
    size_t map_len;
    bool last_frame_provided;
    BinaryRep *active;
    size_t active_len;
    size_t active_cap;
    bool complete;
    BinaryPhase phase;
    BpIdVec *final_wipe;
    size_t final_wipe_len;
    size_t final_wipe_cap;
    int64_t max_active_binary_groups;
} BinaryPath;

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

static void bp_idvec_push(BpIdVec *v, CharId id) {
    if (v->len == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 8;
        CharId *grown = realloc(v->items, cap * sizeof(CharId));
        if (!grown) {
            return;
        }
        v->items = grown;
        v->cap = cap;
    }
    v->items[v->len++] = id;
}

static void bp_idvec_free(BpIdVec *v) {
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

static void binrep_free(BinaryRep *rep) {
    bp_idvec_free(&rep->binary_characters);
}

static void binrep_push(BinaryRep **arr, size_t *len, size_t *cap, BinaryRep rep) {
    if (*len == *cap) {
        size_t next = *cap ? *cap * 2 : 8;
        BinaryRep *grown = realloc(*arr, next * sizeof(BinaryRep));
        if (!grown) {
            return;
        }
        *arr = grown;
        *cap = next;
    }
    (*arr)[(*len)++] = rep;
}

// format!(ord(symbol), "08b"): minimum width 8, no upper truncation.
static void codepoint_binary(uint32_t cp, char *out) {
    char tmp[64];
    int len = 0;
    if (cp == 0) {
        tmp[len++] = '0';
    }
    while (cp) {
        tmp[len++] = (char)('0' + (cp & 1u));
        cp >>= 1;
    }
    while (len < 8) {
        tmp[len++] = '0';
    }
    for (int i = 0; i < len; i++) {
        out[i] = tmp[len - 1 - i];
    }
    out[len] = '\0';
}

static uint32_t first_codepoint(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    if (!p || p[0] == 0) {
        return 0;
    }
    if (p[0] < 0x80) {
        return p[0];
    }
    if ((p[0] & 0xE0) == 0xC0) {
        return ((uint32_t)(p[0] & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
    }
    if ((p[0] & 0xF0) == 0xE0) {
        return ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) |
               (uint32_t)(p[2] & 0x3F);
    }
    if ((p[0] & 0xF8) == 0xF0) {
        return ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
               ((uint32_t)(p[2] & 0x3F) << 6) | (uint32_t)(p[3] & 0x3F);
    }
    return 0;
}

void binarypath_config_defaults(void *cfg_ptr) {
    BinaryPathConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    push_color_default(&cfg->final_gradient_stops, "00d500");
    push_color_default(&cfg->final_gradient_stops, "007500");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_RADIAL;
    push_color_default(&cfg->binary_colors, "044E29");
    push_color_default(&cfg->binary_colors, "157e38");
    push_color_default(&cfg->binary_colors, "45bf55");
    push_color_default(&cfg->binary_colors, "95ed87");
    cfg->movement_speed = 1.0;
    cfg->active_binary_groups = 0.08;
}

void binarypath_free_config(void *cfg_ptr) {
    BinaryPathConfig *cfg = cfg_ptr;
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
    free(cfg->binary_colors.items);
}

static bool binary_rep_travel_complete(const EngineCtx *ctx, const BinaryRep *rep) {
    for (size_t i = 0; i < rep->binary_characters.len; i++) {
        if (!coord_eq(ctx->terminal.arena.items[rep->binary_characters.items[i]].motion.current_coord,
                      rep->input_coord)) {
            return false;
        }
    }
    return true;
}

static BpIdVec bp_group_remove0(BinaryPath *st) {
    BpIdVec value = st->final_wipe[0];
    for (size_t i = 1; i < st->final_wipe_len; i++) {
        st->final_wipe[i - 1] = st->final_wipe[i];
    }
    st->final_wipe_len -= 1;
    return value;
}

// Copy the geometry that path_new_waypoint produced for one coordinate
// sequence (waypoints, segments and the derived scalars) from tmpl into dst,
// so sibling paths skip per-waypoint re-construction. Safe at this call
// site: waypoint ids are interned (table-owned, shallow copy is enough),
// these paths carry no bezier allocations, and dst keeps the identity, path
// id, speed and ease that motion_new_path gave it. dst's current arrays are
// released; on failure dst is left empty and -1 is returned.
static int bp_clone_path_geometry(Path *dst, const Path *tmpl) {
    free(dst->waypoints);
    free(dst->segments);
    dst->waypoints = NULL;
    dst->segments = NULL;
    dst->waypoints_len = dst->waypoints_cap = 0;
    dst->segments_len = dst->segments_cap = 0;
    if (tmpl->waypoints_len) {
        dst->waypoints = malloc(tmpl->waypoints_len * sizeof(Waypoint));
        if (!dst->waypoints) {
            return -1;
        }
        memcpy(dst->waypoints, tmpl->waypoints, tmpl->waypoints_len * sizeof(Waypoint));
        dst->waypoints_len = tmpl->waypoints_len;
        dst->waypoints_cap = tmpl->waypoints_len;
    }
    if (tmpl->waypoints_len) {
        dst->segments = malloc(tmpl->waypoints_len * sizeof(Segment));
        if (!dst->segments) {
            free(dst->waypoints);
            dst->waypoints = NULL;
            dst->waypoints_len = dst->waypoints_cap = 0;
            return -1;
        }
        if (tmpl->segments_len) memcpy(dst->segments, tmpl->segments, tmpl->segments_len * sizeof(Segment));
        dst->segments_len = tmpl->segments_len;
        dst->segments_cap = tmpl->waypoints_len;
    }
    dst->total_distance = tmpl->total_distance;
    dst->max_steps = tmpl->max_steps;
    return 0;
}

static int grow_u32(uint32_t **items, size_t *cap, size_t need) {
    if (need <= *cap) return 0;
    size_t next = *cap ? *cap * 2 : 1024;
    while (next < need) next *= 2;
    uint32_t *grown = realloc(*items, next * sizeof(uint32_t));
    if (!grown) return -1;
    *items = grown;
    *cap = next;
    return 0;
}

static void bits_free(Bits *b) {
    if (!b) return;
    free(b->routes);
    free(b->legs);
    free(b->looks);
    free(b->travelling);
    free(b->trails);
    free(b->free_trails);
    free(b->collapsing);
    free(b->wipe);
    free(b->wipe_ends);
    free(b->base);
    free(b->frame);
    framemo_free(b->collapses);
    framemo_free(b->brightens);
    free(b);
}

// A scene that fades a character between two colours, for every character with
// its symbol and final colour.
static int bits_fade(FrameMemo *memo, EffectCharacter *ch, Color key, Color from, Color to, int64_t steps,
                     int64_t duration, const Easing *ease, Scene **out) {
    *out = framemo_get(memo, ch->input_symbol, key);
    if (*out) return 0;
    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));
    const char *name = animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, ease != NULL,
                                           ease ? *ease : no_ease, "", false);
    Scene *scene = name ? (Scene *)om_get(&ch->animation.scenes, name) : NULL;
    Color stops[2] = {from, to};
    Gradient gradient;
    if (!scene || gradient_with_steps(stops, 2, steps, false, &gradient) != 0) return -1;
    const char *symbols[1] = {ch->input_symbol};
    int rc = scene_apply_gradient_to_symbols(scene, symbols, 1, duration, &gradient, NULL);
    gradient_free(&gradient);
    *out = scene;
    return rc == 0 ? framemo_put(memo, ch->input_symbol, key, scene) : rc;
}

// The random way from outside the canvas to the character.
static int bits_route(Bits *b, EngineCtx *ctx, BitRoute *route, Coord target) {
    Rng *rng = &ctx->rng;
    const int64_t fifth = (int64_t)((double)ctx->terminal.canvas.right * 0.2);
    const int64_t row_cap = 10 > fifth ? 10 : fifth;
    Coord at = canvas_random_coord(&ctx->terminal.canvas, rng, true, false);
    BinaryOrientation last = (BinaryOrientation)rng_choice_index(rng, 2);
    route->column = (int32_t)at.column;
    route->row = (int32_t)at.row;
    route->to_column = (int32_t)target.column;
    route->to_row = (int32_t)target.row;
    int64_t columns = llabs(target.column - at.column);
    int64_t rows = llabs(target.row - at.row);
    // Lengths are whole numbers, a row counting double, so no sum is rounded.
    route->length = (double)(columns + 2 * rows);
    route->first_leg = (uint32_t)b->legs_len;
    if (grow_u32(&b->legs, &b->legs_cap, b->legs_len + (size_t)(columns + rows)) != 0) return -1;
    while (columns || rows) {
        if (last == ORIENTATION_COL && rows) {
            int64_t delta = rng_randint(rng, 1, rows < row_cap ? rows : row_cap);
            rows -= delta;
            b->legs[b->legs_len++] = (uint32_t)delta << 1 | 1u;
            last = ORIENTATION_ROW;
        } else if (last == ORIENTATION_ROW && columns) {
            int64_t delta = rng_randint(rng, 1, columns < 4 ? columns : 4);
            columns -= delta;
            b->legs[b->legs_len++] = (uint32_t)delta << 1;
            last = ORIENTATION_COL;
        } else {
            // Only one axis is left: straight on.
            b->legs[b->legs_len++] = rows ? (uint32_t)rows << 1 | 1u : (uint32_t)columns << 1;
            rows = columns = 0;
        }
    }
    route->end_leg = (uint32_t)b->legs_len;
    return 0;
}

static int bits_build_wipe(Bits *b, EngineCtx *ctx, size_t n, const Frame *const *brighten) {
    Terminal *t = &ctx->terminal;
    CharIdGrouping groups =
        terminal_get_characters_grouped(t, character_filter_default(), CG_DIAGONAL_TOP_RIGHT_TO_BOTTOM_LEFT);
    b->wipe = malloc((n + 1) * sizeof(WipeCell));
    b->wipe_ends = malloc((groups.len + 1) * sizeof(size_t));
    b->wipe_groups = groups.len;
    int rc = b->wipe && b->wipe_ends ? 0 : -1;
    size_t used = 0;
    for (size_t g = 0; g < groups.len && rc == 0; g++) {
        for (size_t k = 0; k < groups.buckets[g].len; k++) {
            CharId id = groups.buckets[g].items[k];
            Coord at = t->arena.items[id].input_coord;
            b->wipe[used++] =
                (WipeCell){paint_cell(&b->view, (int32_t)at.column, (int32_t)at.row), brighten[id]};
        }
        b->wipe_ends[g] = used;
    }
    charidgrouping_free(&groups);
    return rc;
}

static int bits_build(BinaryPath *st, EngineCtx *ctx, const CoordColorMap *mapping, const CharId *characters,
                      size_t n) {
    const BinaryPathConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;
    Bits *b = st->painted = calloc(1, sizeof(Bits));
    if (!b) return -1;
    terminal_take_grid(t);
    b->view = paint_view(t);
    b->routes = calloc(n + 1, sizeof(BitRoute));
    b->routes_len = n;
    b->collapsing = malloc((n + 1) * sizeof(Collapse));
    b->travelling = calloc(n / 64 + 1, sizeof(uint64_t));
    b->base = calloc((size_t)b->view.off + 1, sizeof(VisualHandle));
    b->frame = calloc((size_t)b->view.off + 1, sizeof(VisualHandle));
    b->collapses = framemo_new();
    b->brightens = framemo_new();
    const Frame **brighten = calloc(t->arena.len + 1, sizeof(*brighten));
    const size_t n_colors = cfg->binary_colors.len;
    VisualHandle *bit_looks = malloc((2 * n_colors + 1) * sizeof(VisualHandle));
    int rc = b->routes && b->collapsing && b->travelling && b->base && b->frame && b->collapses && b->brightens &&
                     brighten && bit_looks
                 ? 0
                 : -1;
    for (size_t i = 0; i < 2 * n_colors && rc == 0; i++) {
        ColorPair colors;
        memset(&colors, 0, sizeof(colors));
        colors.has_fg = true;
        colors.fg = cfg->binary_colors.items[i / 2];
        bit_looks[i] = visual_make_appearance(i % 2 ? "1" : "0", &colors, false, t->config.no_color,
                                              t->config.xterm_colors);
    }
    Color white;
    color_from_hex("ffffff", &white);
    const Easing in_quad = easing_named(EASE_IN_QUAD);
    for (size_t i = 0; i < n && rc == 0; i++) {
        EffectCharacter *ch = &t->arena.items[characters[i]];
        BitRoute *route = &b->routes[i];
        char binary[64];
        codepoint_binary(first_codepoint(ch->input_symbol), binary);
        rc = bits_route(b, ctx, route, ch->input_coord);
        route->bits = (uint32_t)strlen(binary);
        route->first_look = (uint32_t)b->looks_len;
        route->cell = paint_cell(&b->view, route->to_column, route->to_row);
        if (rc != 0 || grow_u32(&b->looks, &b->looks_cap, b->looks_len + route->bits) != 0) {
            rc = -1;
            break;
        }
        for (uint32_t k = 0; k < route->bits; k++) {
            b->looks[b->looks_len++] = bit_looks[2 * rng_choice_index(&ctx->rng, n_colors) + (binary[k] == '1')];
        }
        Color final;
        memset(&final, 0, sizeof(final));
        const Color *mapped = coordcolormap_get(mapping, ch->input_coord);
        if (mapped) final = *mapped;
        Scene *collapse = framemo_get(b->collapses, ch->input_symbol, final);
        Scene *bright = framemo_get(b->brightens, ch->input_symbol, final);
        if (!collapse || !bright) {
            Color dim = color_adjust_brightness(&final, 0.5);
            if (bits_fade(b->collapses, ch, final, white, dim, 7, 3, &in_quad, &collapse) != 0 ||
                bits_fade(b->brightens, ch, final, dim, final, 10, 2, NULL, &bright) != 0) {
                rc = -1;
                break;
            }
            // The same for all of them: two stops always give steps + 1 colours.
            b->collapse_shape = scene_easing_shape_seq(collapse);
            b->collapse_ticks = (uint64_t)collapse->cold->easing_total_steps;
            b->brighten_len = bright->all_frames_len;
            if (!b->collapse_shape) {
                rc = -1;
                break;
            }
        }
        route->collapse = collapse->all_frames;
        brighten[characters[i]] = bright->all_frames;
    }
    if (rc == 0) rc = bits_build_wipe(b, ctx, n, brighten);
    free(brighten);
    free(bit_looks);

    double groups = cfg->active_binary_groups * (double)n;
    b->trails_len = groups >= (double)n ? n : groups < 1.0 ? 1 : (size_t)groups;
    b->trails = malloc((b->trails_len + 1) * sizeof(BitTrail));
    b->free_trails = malloc((b->trails_len + 1) * sizeof(uint32_t));
    if (!b->trails || !b->free_trails) return -1;
    for (size_t i = 0; i < b->trails_len; i++) b->free_trails[b->free_len++] = (uint32_t)i;
    remaining_init(&st->pending_left, n);
    return rc;
}

static void bits_start(Bits *b, const BinaryPathConfig *cfg, size_t index) {
    BitRoute *route = &b->routes[index];
    route->traveller = b->free_trails[--b->free_len];
    b->travelling[index / 64] |= UINT64_C(1) << (index % 64);
    BitTrail *trail = &b->trails[route->traveller];
    trail->step = 0.0;
    trail->max_steps = (double)py_round_half_even(route->length / cfg->movement_speed);
    if (trail->max_steps < 1.0) trail->max_steps = 1.0;  // it jumps there on the first tick
    trail->passed = trail->leg = 0.0;
    trail->from = trail->to = 0.0;
    trail->across = 0;
    trail->by_row = false;
    trail->next_leg = route->first_leg;
    trail->start = b->now;
    trail->arrived = 0;
    trail->at = TRAIL_CELLS - BITS_MAX;
    for (size_t i = trail->at; i < TRAIL_CELLS; i++) trail->trail[i] = b->view.off;
    // The last bit walks on to its last step even when it is no longer shown.
    uint64_t last = b->now + route->bits - 2 + (uint64_t)trail->max_steps;
    if (last > b->busy_until) b->busy_until = last;
}

// Takes the head one tick further and returns its cell.
static inline uint32_t bits_step(const Bits *b, const BitRoute *route, BitTrail *trail, uint64_t now) {
    trail->step += 1.0;
    double travel = trail->step / trail->max_steps * route->length - trail->passed;
    while (travel > trail->leg) {
        if (trail->next_leg == route->end_leg) break;
        travel -= trail->leg;
        trail->passed += trail->leg;
        uint32_t leg = b->legs[trail->next_leg++];
        // What the last leg reached is where the next one starts, on the other
        // axis unless it goes straight on.
        int32_t column, row;
        if (trail->leg == 0.0) {
            column = route->column;
            row = route->row;
        } else {
            column = trail->by_row ? trail->across : (int32_t)trail->to;
            row = trail->by_row ? (int32_t)trail->to : trail->across;
        }
        int32_t length = (int32_t)(leg >> 1);
        trail->by_row = leg & 1u;
        int32_t from = trail->by_row ? row : column;
        int32_t end = trail->by_row ? route->to_row : route->to_column;
        trail->across = trail->by_row ? column : row;
        trail->from = (double)from;
        trail->to = (double)(end > from ? from + length : from - length);
        trail->leg = trail->by_row ? 2.0 * (double)length : (double)length;
    }
    double t = travel / trail->leg;
    int32_t along = paint_between(trail->from, trail->to, t < 1.0 ? t : 1.0);
    int32_t column = trail->by_row ? trail->across : along;
    int32_t row = trail->by_row ? along : trail->across;
    if (column == route->to_column && row == route->to_row) trail->arrived = now;
    return paint_cell(&b->view, column, row);
}

static void bits_travel(Bits *b) {
    memcpy(b->frame, b->base, (size_t)b->view.off * sizeof(VisualHandle));
    for (size_t w = 0; w <= b->routes_len / 64; w++) {
        for (uint64_t m = b->travelling[w]; m; m &= m - 1) {
            const BitRoute *route = &b->routes[w * 64 + (size_t)__builtin_ctzll(m)];
            BitTrail *trail = &b->trails[route->traveller];
            uint32_t cell = trail->arrived ? route->cell : bits_step(b, route, trail, b->now);
            if (trail->at == 0) {
                memcpy(trail->trail + TRAIL_CELLS - BITS_MAX, trail->trail, BITS_MAX * sizeof(uint32_t));
                trail->at = TRAIL_CELLS - BITS_MAX;
            }
            uint32_t *cells = &trail->trail[--trail->at];
            cells[0] = cell;
            // Later bits are drawn over earlier ones.
            const VisualHandle *looks = b->looks + route->first_look;
            for (uint32_t k = 0; k < route->bits; k++) b->frame[cells[k]] = looks[k];
        }
    }
}

static bool bits_travelling(const Bits *b) {
    return b->free_len < b->trails_len;
}

// A route whose bits have all arrived becomes its character, which collapses.
static void bits_collapse_arrived(Bits *b) {
    for (size_t w = 0; w <= b->routes_len / 64; w++) {
        for (uint64_t m = b->travelling[w]; m; m &= m - 1) {
            const BitRoute *route = &b->routes[w * 64 + (size_t)__builtin_ctzll(m)];
            const BitTrail *trail = &b->trails[route->traveller];
            if (!trail->arrived || b->now < trail->arrived + route->bits) continue;
            b->travelling[w] &= ~(m & (~m + 1));
            b->free_trails[b->free_len++] = route->traveller;
            b->collapsing[b->collapsing_len++] = (Collapse){route, b->now};
            uint64_t last = b->now + b->collapse_ticks - 1;
            if (last > b->busy_until) b->busy_until = last;
        }
    }
    for (size_t i = b->collapsing_head; i < b->collapsing_len; i++) {
        const Collapse *c = &b->collapsing[i];
        uint64_t age = b->now - c->start;
        if (age >= b->collapse_ticks) {
            b->collapsing_head = i + 1;
            continue;
        }
        int32_t at = b->collapse_shape[age];
        b->base[c->route->cell] = c->route->collapse[at < 0 ? 0 : at].visual;
    }
}

static void bits_wipe(BinaryPath *st) {
    Bits *b = st->painted;
    const uint64_t ticks = (uint64_t)b->brighten_len * 2;
    if (!b->wipe_start) b->wipe_start = b->now;
    for (int k = 0; k < 2; k++) {
        if (b->wipe_head < b->wipe_groups) {
            b->wipe_head++;
            b->busy_until = b->now + ticks - 1;
        } else {
            st->complete = true;
        }
    }
    // Two groups start on every frame, and each look lasts two.
    for (size_t g = b->wipe_head; g-- > 0;) {
        uint64_t age = b->now - b->wipe_start - g / 2;
        if (age >= ticks) break;
        if (age % 2) continue;
        for (size_t i = g ? b->wipe_ends[g - 1] : 0; i < b->wipe_ends[g]; i++) {
            b->base[b->wipe[i].cell] = b->wipe[i].brighten[age / 2].visual;
        }
    }
}

// The same frames as the engine's characters give. A route's bits appear one
// per frame from the one it is drawn on, and the character takes their place on
// the frame after the last has arrived.
static const char *bits_next_frame(BinaryPath *st, EngineCtx *ctx) {
    Bits *b = st->painted;
    uint64_t now = ++b->now;
    if (st->complete && b->busy_until < now) {
        if (st->last_frame_provided) return NULL;
        st->last_frame_provided = true;
        return engine_frame(ctx);
    }
    if (st->phase == BINARY_TRAVEL) {
        while (b->free_len > 0 && st->pending_left.len > 0) {
            int64_t index = rng_randrange(&ctx->rng, 0, (int64_t)st->pending_left.len);
            bits_start(b, &st->config, remaining_take(&st->pending_left, (size_t)index));
        }
        bits_collapse_arrived(b);
        if (!bits_travelling(b) && !st->pending_left.len && b->busy_until < now) st->phase = BINARY_WIPE;
    }
    if (st->phase == BINARY_WIPE) {
        bits_wipe(st);
        paint_grid(&ctx->terminal, b->base);
    } else {
        bits_travel(b);
        paint_grid(&ctx->terminal, b->frame);
    }
    return engine_frame(ctx);
}

static int binarypath_build(Effect *self, EngineCtx *ctx) {
    BinaryPath *st = self->state;
    BinaryPathConfig *cfg = &st->config;
    int rc = 0;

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

    // A character's own input colours can override or replace the looks.
    if (ctx->terminal.config.existing_color_handling == EXISTING_COLOR_IGNORE && paint_view_fits(&ctx->terminal)) {
        rc = bits_build(st, ctx, &final_gradient_mapping, characters, characters_len);
        free(characters);
        coordcolormap_free(&final_gradient_mapping);
        gradient_free(&final_gradient);
        return rc;
    }

    CharIdGrouping wipe = terminal_get_characters_grouped(&ctx->terminal, character_filter_default(),
                                                          CG_DIAGONAL_TOP_RIGHT_TO_BOTTOM_LEFT);
    st->final_wipe_len = wipe.len;
    st->final_wipe_cap = wipe.len;
    st->final_wipe = calloc(wipe.len ? wipe.len : 1, sizeof(BpIdVec));
    for (size_t i = 0; i < wipe.len; i++) {
        st->final_wipe[i].items = wipe.buckets[i].items;
        st->final_wipe[i].len = wipe.buckets[i].len;
        st->final_wipe[i].cap = wipe.buckets[i].len;
    }
    free(wipe.buckets);

    st->map_len = ctx->terminal.arena.len;
    st->final_colors = calloc(st->map_len ? st->map_len : 1, sizeof(ColorPair));
    st->final_present = calloc(st->map_len ? st->map_len : 1, sizeof(bool));

    for (size_t i = 0; i < characters_len; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        ColorPair final_colors;
        memset(&final_colors, 0, sizeof(final_colors));
        if (dynamic) {
            final_colors.has_fg = ch->animation.has_input_fg;
            final_colors.fg = ch->animation.input_fg_color;
            final_colors.has_bg = ch->animation.has_input_bg;
            final_colors.bg = ch->animation.input_bg_color;
        } else {
            const Color *mapped = coordcolormap_get(&final_gradient_mapping, ch->input_coord);
            final_colors.has_fg = true;
            if (mapped) {
                final_colors.fg = *mapped;
            }
        }
        if ((size_t)id < st->map_len) {
            st->final_colors[id] = final_colors;
            st->final_present[id] = true;
        }
    }

    for (size_t i = 0; i < characters_len; i++) {
        CharId id = characters[i];
        const char *symbol = visual_symbol(ctx->terminal.arena.items[id].animation.current_visual);
        Coord input_coord = ctx->terminal.arena.items[id].input_coord;
        uint32_t code_point = first_codepoint(symbol);
        char binary_string[64];
        codepoint_binary(code_point, binary_string);
        BinaryRep rep;
        memset(&rep, 0, sizeof(rep));
        rep.character = id;
        rep.input_coord = input_coord;
        for (size_t k = 0; binary_string[k] != '\0'; k++) {
            char one[2] = {binary_string[k], '\0'};
            CharId added = terminal_add_character(&ctx->terminal, one, coord_new(0, 0));
            bp_idvec_push(&rep.binary_characters, added);
        }
        binrep_push(&st->pending, &st->pending_len, &st->pending_cap, rep);
    }

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    for (size_t ri = 0; ri < st->pending_len && rc == 0; ri++) {
        BinaryRep *rep = &st->pending[ri];
        CoordVec path_coords;
        coordvec_init(&path_coords);
        Path *tmpl = NULL;  // per-rep path geometry template, freed below
        Coord starting_coord = canvas_random_coord(&ctx->terminal.canvas, &ctx->rng, true, false);
        coordvec_push(&path_coords, starting_coord);
        BinaryOrientation last_orientation = (BinaryOrientation)rng_choice_index(&ctx->rng, 2);
        Coord next_coord = starting_coord;
        Coord input_coord = rep->input_coord;
        while (!coord_eq(path_coords.items[path_coords.len - 1], input_coord)) {
            Coord last_coord = path_coords.items[path_coords.len - 1];
            int64_t column_direction = last_coord.column > input_coord.column
                                           ? -1
                                           : (last_coord.column == input_coord.column ? 0 : 1);
            int64_t row_direction = last_coord.row > input_coord.row
                                        ? -1
                                        : (last_coord.row == input_coord.row ? 0 : 1);
            int64_t max_column_distance = llabs(last_coord.column - input_coord.column);
            int64_t max_row_distance = llabs(last_coord.row - input_coord.row);
            if (last_orientation == ORIENTATION_COL && max_row_distance > 0) {
                int64_t fifth = (int64_t)((double)ctx->terminal.canvas.right * 0.2);
                int64_t cap = 10 > fifth ? 10 : fifth;
                int64_t limit = max_row_distance < cap ? max_row_distance : cap;
                int64_t delta = rng_randint(&ctx->rng, 1, limit);
                next_coord = coord_new(last_coord.column, last_coord.row + delta * row_direction);
                last_orientation = ORIENTATION_ROW;
            } else if (last_orientation == ORIENTATION_ROW && max_column_distance > 0) {
                int64_t cap = max_column_distance < 4 ? max_column_distance : 4;
                int64_t delta = rng_randint(&ctx->rng, 1, cap);
                next_coord = coord_new(last_coord.column + delta * column_direction, last_coord.row);
                last_orientation = ORIENTATION_COL;
            } else {
                next_coord = input_coord;
            }
            coordvec_push(&path_coords, next_coord);
        }
        coordvec_push(&path_coords, next_coord);
        coordvec_push(&path_coords, input_coord);

        for (size_t bi = 0; bi < rep->binary_characters.len && rc == 0; bi++) {
            CharId bin_char = rep->binary_characters.items[bi];
            const char *path_id = NULL;
            Motion *motion = &ctx->terminal.arena.items[bin_char].motion;
            motion_set_coordinate(motion, path_coords.items[0]);
            // Every bit starts one tick after its predecessor on the same
            // route. Only the head and tail need independent path clocks:
            // the tail keeps the active set live through the last step.
            if (bi == 0 || bi + 1 == rep->binary_characters.len) {
                if (motion_new_path(motion, cfg->movement_speed, false, no_ease, false, 0, 0, false, "",
                                    &path_id) != 0) {
                    rc = -1;
                    break;
                }
                Path *path = (Path *)om_get(&motion->paths, path_id);
                if (tmpl) {
                    // Sibling bit: same coordinate sequence, skip per-waypoint
                    // construction and clone the completed geometry instead.
                    if (bp_clone_path_geometry(path, tmpl) != 0) {
                        rc = -1;
                        break;
                    }
                } else {
                    for (size_t k = 0; k < path_coords.len; k++) {
                        Waypoint wp;
                        memset(&wp, 0, sizeof(wp));
                        if (path_new_waypoint(path, path_coords.items[k], NULL, 0, "", &wp) != 0) {
                            waypoint_free(&wp);
                            rc = -1;
                            break;
                        }
                        waypoint_free(&wp);
                    }
                    if (rc != 0) {
                        break;
                    }
                    // Snapshot into a locally-owned template: the pointer to
                    // bit 0's own Path must not outlive its activation, which
                    // can dispatch events.
                    tmpl = calloc(1, sizeof(Path));
                    if (!tmpl || bp_clone_path_geometry(tmpl, path) != 0) {
                        free(tmpl);
                        tmpl = NULL;
                        rc = -1;
                        break;
                    }
                }
                if (rc != 0) {
                    break;
                }
                engine_activate_path(ctx, self, bin_char, path_id);
            }
            ctx->terminal.arena.items[bin_char].layer = 1;
            renderer_layer(bin_char, 1);
            const Color *color =
                &cfg->binary_colors.items[rng_choice_index(&ctx->rng, cfg->binary_colors.len)];
            {
                EffectCharacter *ch = &ctx->terminal.arena.items[bin_char];
                // Interned (process lifetime): survives the scene growing.
                const char *symbol = visual_symbol(ch->animation.current_visual);
                bool uses_pre = ch->uses_input_preexisting_colors;
                const char *scene_name = animation_new_scene(
                    &ctx->terminal.arena.items[bin_char].animation, false, false, SYNC_DISTANCE, false,
                    no_ease, "", uses_pre);
                const char *scene_id = scene_name ? scene_name : "";
                Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[bin_char].animation.scenes,
                                               scene_id);
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                vp.colors.has_fg = true;
                vp.colors.fg = *color;
                if (scene_add_frame(scene, symbol, 1, &vp) != 0) {
                    rc = -1;
                }
                if (rc == 0) {
                    engine_activate_scene(ctx, self, bin_char, scene_id);
                }
            }
        }
        if (tmpl) {
            free(tmpl->waypoints);
            free(tmpl->segments);
            free(tmpl);
        }
        coordvec_free(&path_coords);
    }

    for (size_t i = 0; i < characters_len && rc == 0; i++) {
        CharId id = characters[i];
        const char *input_symbol = ctx->terminal.arena.items[id].input_symbol;
        bool uses_pre = ctx->terminal.arena.items[id].uses_input_preexisting_colors;
        ColorPair final_colors;
        memset(&final_colors, 0, sizeof(final_colors));
        if ((size_t)id < st->map_len && st->final_present[id]) {
            final_colors = st->final_colors[id];
        }
        bool has_final_fg = final_colors.has_fg;
        bool has_final_bg = final_colors.has_bg;
        Color final_fg = final_colors.fg;
        Color final_bg = final_colors.bg;
        bool has_dim_fg = has_final_fg;
        bool has_dim_bg = has_final_bg;
        Color dim_fg;
        Color dim_bg;
        memset(&dim_fg, 0, sizeof(dim_fg));
        memset(&dim_bg, 0, sizeof(dim_bg));
        if (has_dim_fg) {
            dim_fg = color_adjust_brightness(&final_fg, 0.5);
        }
        if (has_dim_bg) {
            dim_bg = color_adjust_brightness(&final_bg, 0.5);
        }
        Color white;
        color_from_hex("ffffff", &white);

        Gradient collapse_fg;
        Gradient collapse_bg;
        bool has_collapse_fg = false;
        bool has_collapse_bg = false;
        memset(&collapse_fg, 0, sizeof(collapse_fg));
        memset(&collapse_bg, 0, sizeof(collapse_bg));
        if (has_dim_fg) {
            Color stops[2] = {white, dim_fg};
            if (gradient_with_steps(stops, 2, 7, false, &collapse_fg) == 0) {
                has_collapse_fg = true;
            } else {
                rc = -1;
            }
        }
        if (rc == 0 && has_dim_bg) {
            Color stops[2] = {white, dim_bg};
            if (gradient_with_steps(stops, 2, 7, false, &collapse_bg) == 0) {
                has_collapse_bg = true;
            } else {
                rc = -1;
            }
        }

        if (rc == 0) {
            const char *collapse_name = animation_new_scene(
                &ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE, true,
                easing_named(EASE_IN_QUAD), "collapse_scn", uses_pre);
            (void)collapse_name;
            Scene *scene =
                (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "collapse_scn");
            if (has_collapse_fg || has_collapse_bg) {
                const char *syms[1] = {input_symbol};
                if (scene_apply_gradient_to_symbols(scene, syms, 1, 3,
                                                    has_collapse_fg ? &collapse_fg : NULL,
                                                    has_collapse_bg ? &collapse_bg : NULL) != 0) {
                    rc = -1;
                }
            } else {
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                if (scene_add_frame(scene, input_symbol, 3, &vp) != 0) {
                    rc = -1;
                }
            }
        }

        bool has_brighten_fg = has_dim_fg && has_final_fg;
        bool has_brighten_bg = has_dim_bg && has_final_bg;
        Gradient brighten_fg;
        Gradient brighten_bg;
        bool has_brighten_fg_gradient = false;
        bool has_brighten_bg_gradient = false;
        memset(&brighten_fg, 0, sizeof(brighten_fg));
        memset(&brighten_bg, 0, sizeof(brighten_bg));
        if (rc == 0 && has_brighten_fg) {
            Color stops[2] = {dim_fg, final_fg};
            if (gradient_with_steps(stops, 2, 10, false, &brighten_fg) == 0) {
                has_brighten_fg_gradient = true;
            } else {
                rc = -1;
            }
        }
        if (rc == 0 && has_brighten_bg) {
            Color stops[2] = {dim_bg, final_bg};
            if (gradient_with_steps(stops, 2, 10, false, &brighten_bg) == 0) {
                has_brighten_bg_gradient = true;
            } else {
                rc = -1;
            }
        }

        if (rc == 0) {
            const char *brighten_name = animation_new_scene(
                &ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE, false, no_ease,
                "brighten_scn", uses_pre);
            (void)brighten_name;
            Scene *scene =
                (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "brighten_scn");
            if (has_brighten_fg_gradient || has_brighten_bg_gradient) {
                const char *syms[1] = {input_symbol};
                if (scene_apply_gradient_to_symbols(scene, syms, 1, 2,
                                                    has_brighten_fg_gradient ? &brighten_fg : NULL,
                                                    has_brighten_bg_gradient ? &brighten_bg : NULL) != 0) {
                    rc = -1;
                }
            } else {
                VisualParams vp;
                memset(&vp, 0, sizeof(vp));
                vp.has_colors = true;
                if (scene_add_frame(scene, input_symbol, 2, &vp) != 0) {
                    rc = -1;
                }
            }
        }

        if (has_collapse_fg) {
            gradient_free(&collapse_fg);
        }
        if (has_collapse_bg) {
            gradient_free(&collapse_bg);
        }
        if (has_brighten_fg_gradient) {
            gradient_free(&brighten_fg);
        }
        if (has_brighten_bg_gradient) {
            gradient_free(&brighten_bg);
        }
    }

    st->max_active_binary_groups =
        (int64_t)(cfg->active_binary_groups * (double)st->pending_len);
    if (st->max_active_binary_groups < 1) {
        st->max_active_binary_groups = 1;
    }
    remaining_init(&st->pending_left, st->pending_len);

    free(characters);
    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);
    st->phase = BINARY_TRAVEL;
    return rc;
}

static const char *binarypath_next_frame(Effect *self, EngineCtx *ctx) {
    BinaryPath *st = self->state;
    if (st->painted) return bits_next_frame(st, ctx);
    if (!st->complete || !ac_is_empty(&ctx->active_characters)) {
        if (st->phase == BINARY_TRAVEL) {
            while ((int64_t)st->active_len < st->max_active_binary_groups && st->pending_left.len > 0) {
                int64_t index = rng_randrange(&ctx->rng, 0, (int64_t)st->pending_left.len);
                BinaryRep *drawn = &st->pending[remaining_take(&st->pending_left, (size_t)index)];
                BinaryRep next_rep = *drawn;
                memset(drawn, 0, sizeof(*drawn));  // its characters moved out with it
                next_rep.is_active = true;
                binrep_push(&st->active, &st->active_len, &st->active_cap, next_rep);
            }

            if (st->active_len > 0) {
                BinaryRep *active = st->active;
                size_t active_len = st->active_len;
                size_t active_cap = st->active_cap;
                st->active = NULL;
                st->active_len = 0;
                st->active_cap = 0;
                for (size_t i = 0; i < active_len; i++) {
                    BinaryRep *rep = &active[i];
                    size_t n = rep->binary_characters.len;
                    CharId *bits = rep->binary_characters.items;
                    if (rep->launched < n) {
                        CharId next_char = bits[rep->launched++];
                        if (rep->launched == 1 || rep->launched == n)
                            ac_insert(&ctx->active_characters, next_char);
                        terminal_set_character_visibility(&ctx->terminal, next_char, true);
                    } else if (binary_rep_travel_complete(ctx, rep)) {
                        for (size_t k = 0; k < rep->binary_characters.len; k++) {
                            terminal_set_character_visibility(
                                &ctx->terminal, rep->binary_characters.items[k], false);
                        }
                        rep->is_active = false;
                        terminal_set_character_visibility(&ctx->terminal, rep->character, true);
                        engine_activate_scene(ctx, self, rep->character, "collapse_scn");
                        ac_insert(&ctx->active_characters, rep->character);
                        continue;
                    }
                    // Intermediate bits have a fixed glyph and color, no
                    // callbacks, and no easing of their own. Read backwards
                    // before the head advances, so each takes the previous
                    // tick's position, including repeated rounded cells.
                    size_t end = rep->launched == n ? n - 1 : rep->launched;
                    for (size_t k = end; k > 1; --k) {
                        Motion *bit = &ctx->terminal.arena.items[bits[k - 1]].motion;
                        Coord next = ctx->terminal.arena.items[bits[k - 2]].motion.current_coord;
                        if (!coord_eq(next, bit->current_coord)) motion_set_coordinate(bit, next);
                    }
                }
                size_t keep = 0;
                for (size_t i = 0; i < active_len; i++) {
                    if (active[i].is_active) {
                        if (keep != i) {
                            active[keep] = active[i];
                        }
                        keep++;
                    } else {
                        binrep_free(&active[i]);
                    }
                }
                st->active = active;
                st->active_len = keep;
                st->active_cap = active_cap;
            }

            if (!st->active_len && !st->pending_left.len && ac_is_empty(&ctx->active_characters)) {
                st->phase = BINARY_WIPE;
            }
        }

        if (st->phase == BINARY_WIPE) {
            for (int k = 0; k < 2; k++) {
                if (st->final_wipe_len > 0) {
                    BpIdVec next_group = bp_group_remove0(st);
                    for (size_t j = 0; j < next_group.len; j++) {
                        CharId character = next_group.items[j];
                        engine_activate_scene(ctx, self, character, "brighten_scn");
                        terminal_set_character_visibility(&ctx->terminal, character, true);
                        ac_insert(&ctx->active_characters, character);
                    }
                    free(next_group.items);
                } else {
                    st->complete = true;
                }
            }
        }

        engine_update(ctx, self);
        return engine_frame(ctx);
    }

    if (!st->last_frame_provided) {
        st->last_frame_provided = true;
        return engine_frame(ctx);
    }

    return NULL;
}

static void binarypath_destroy(Effect *self) {
    BinaryPath *st = self->state;
    if (!st) {
        return;
    }
    for (size_t i = 0; i < st->pending_len; i++) {
        binrep_free(&st->pending[i]);
    }
    free(st->pending);
    remaining_free(&st->pending_left);
    for (size_t i = 0; i < st->active_len; i++) {
        binrep_free(&st->active[i]);
    }
    free(st->active);
    for (size_t i = 0; i < st->final_wipe_len; i++) {
        free(st->final_wipe[i].items);
    }
    free(st->final_wipe);
    free(st->final_colors);
    free(st->final_present);
    bits_free(st->painted);
    free(st);
    free(self);
}

static const EffectOps BINARYPATH_OPS = {binarypath_build, binarypath_next_frame, binarypath_destroy,
                                         NULL};

Effect *binarypath_make(const void *cfg) {
    BinaryPath *st = calloc(1, sizeof(BinaryPath));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const BinaryPathConfig *)cfg;
    st->phase = BINARY_TRAVEL;
    effect->ops = &BINARYPATH_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec binarypath_specs[] = {
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(BinaryPathConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(BinaryPathConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(BinaryPathConfig, final_gradient_direction)),
    EF_SPEC("binary-colors", 0, EF_COLOR_LIST, offsetof(BinaryPathConfig, binary_colors)),
    EF_SPEC("movement-speed", 0, EF_FLOAT_POS, offsetof(BinaryPathConfig, movement_speed)),
    EF_SPEC("active-binary-groups", 0, EF_RATIO_NONNEG, offsetof(BinaryPathConfig, active_binary_groups)),
};

const EffectEntry binarypath_entry = {
    "binarypath",
    binarypath_specs,
    sizeof(binarypath_specs) / sizeof(binarypath_specs[0]),
    sizeof(BinaryPathConfig),
    binarypath_config_defaults,
    binarypath_free_config,
    binarypath_make,
};