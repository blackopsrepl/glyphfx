#include "effects/errorcorrect.h"

#include <float.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/looks.h"
#include "engine/terminal.h"
#include "utils/graphics.h"
#include "utils/pycompat.h"
#include "utils/remaining.h"
#include "utils/strtab.h"

static const char *const BLOCK_WIPE_START[8] = {"▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
static const char *const BLOCK_WIPE_END[7] = {"▇", "▆", "▅", "▄", "▃", "▂", "▁"};

#define WIPE_IN 8
#define WIPE_OUT 7
#define LOOK_TICKS 3  // of every look below
#define FLASHES 20    // the error scene: a block and the symbol by turns
#define ERROR_END (FLASHES * LOOK_TICKS)
#define DEPARTURE (ERROR_END + WIPE_IN * LOOK_TICKS)
#define WIPE_OUT_END (WIPE_OUT * LOOK_TICKS - 1)  // ticks after the landing

#define OFF_SCREEN UINT32_MAX

// A cell of the screen.
typedef struct {
    uint32_t row, column;  // row is OFF_SCREEN when it cannot be seen
} Place;

// What a swapped character shows besides its symbol.
typedef struct {
    VisualHandle error;
    VisualHandle wipe_in[WIPE_IN];
    VisualHandle wipe_out[WIPE_OUT];
    VisualHandle *correcting;  // along its way home
} Blocks;

typedef struct {
    uint32_t character_id;  // the higher one is drawn over the lower
    Coord from, to;
    Place from_place, to_place;
    Blocks blocks;
    VisualHandle flash;
    FrameRun final;
    Place at;  // while it flies
    VisualHandle look;
    bool flying;
} Mover;

// Both characters fly the same distance from the same tick.
typedef struct {
    Mover movers[2];
    double distance;
    int64_t steps;
    uint64_t started;
    uint64_t final_ticks;
} SwapPair;

// The text stands still except for the pairs being swapped, so only those are
// worked out each frame. A character at rest shows in `ground`; the ones in
// flight are drawn over it.
typedef struct {
    ErrorCorrectConfig config;
    SwapPair *pairs;
    size_t pairs_len;
    size_t next_pair;
    size_t *active;       // pairs started and not done
    size_t active_len;
    Mover **flying;       // by character_id
    size_t flying_len;
    size_t width;         // of the screen
    VisualHandle *ground;
    VisualHandle *over;   // the topmost flying character's look,
    uint64_t *over_frame; // in the frame given here
    Place *touched;       // cells to draw again this frame
    size_t touched_len;
    VisualHandle *correcting;  // the shared run, or one per character with its own colours
    size_t correcting_len;
    LookRuns finals;
    uint64_t frame;
    int64_t swap_delay;
} ErrorCorrect;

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

void errorcorrect_config_defaults(void *cfg_ptr) {
    ErrorCorrectConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    cfg->error_pairs = 0.1;
    cfg->swap_delay = 6;
    color_from_hex("e74c3c", &cfg->error_color);
    color_from_hex("45bf55", &cfg->correct_color);
    cfg->movement_speed = 0.9;
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "FFFFFF");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void errorcorrect_free_config(void *cfg_ptr) {
    ErrorCorrectConfig *cfg = cfg_ptr;
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static int fill_final(Scene *scene, const char *symbol, const ColorPair *colors, void *arg) {
    const ErrorCorrectConfig *cfg = arg;
    if (!colors->has_fg && !colors->has_bg) {
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        return scene_add_frame(scene, symbol, LOOK_TICKS, &vp);
    }
    return look_fade(scene, &symbol, 1, LOOK_TICKS, cfg->correct_color, colors, 10);
}

static Place place_of(const Terminal *t, Coord coord) {
    size_t row;
    size_t column;
    if (!terminal_cell_at(t, coord, &row, &column)) return (Place){OFF_SCREEN, 0};
    return (Place){(uint32_t)row, (uint32_t)column};
}

static void blocks_make(Blocks *out, const EffectCharacter *ch, const ErrorCorrectConfig *cfg,
                        const Gradient *correcting, VisualHandle *run) {
    out->error = look_make_fg(ch, strtab_handle("▓"), &cfg->error_color);
    for (size_t i = 0; i < WIPE_IN; i++) {
        out->wipe_in[i] = look_make_fg(ch, strtab_handle(BLOCK_WIPE_START[i]), &cfg->error_color);
    }
    for (size_t i = 0; i < WIPE_OUT; i++) {
        out->wipe_out[i] = look_make_fg(ch, strtab_handle(BLOCK_WIPE_END[i]), &cfg->correct_color);
    }
    out->correcting = run;
    for (size_t i = 0; i < correcting->len; i++) {
        run[i] = look_make_fg(ch, strtab_handle("█"), &correcting->spectrum[i]);
    }
}

static ColorPair final_colors(const EffectCharacter *ch, const CoordColorMap *mapping, bool dynamic) {
    ColorPair cp;
    memset(&cp, 0, sizeof(cp));
    if (dynamic) {
        cp.has_fg = ch->animation.has_input_fg;
        cp.fg = ch->animation.input_fg_color;
        cp.has_bg = ch->animation.has_input_bg;
        cp.bg = ch->animation.input_bg_color;
    } else {
        const Color *mapped = coordcolormap_get(mapping, ch->input_coord);
        cp.has_fg = true;
        if (mapped) {
            cp.fg = *mapped;
        }
    }
    return cp;
}

static int errorcorrect_build(Effect *self, EngineCtx *ctx) {
    ErrorCorrect *st = self->state;
    ErrorCorrectConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;

    Gradient final_gradient;
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len,
                     cfg->final_gradient_steps.items, cfg->final_gradient_steps.len, false, false,
                     &final_gradient) != 0) {
        return -1;
    }
    CoordColorMap mapping;
    if (gradient_build_coordinate_color_mapping(&final_gradient, t->canvas.text_bottom, t->canvas.text_top,
                                                t->canvas.text_left, t->canvas.text_right,
                                                cfg->final_gradient_direction, &mapping) != 0) {
        gradient_free(&final_gradient);
        return -1;
    }
    Color stops[2] = {cfg->error_color, cfg->correct_color};
    Gradient correcting;
    if (gradient_with_steps(stops, 2, 10, false, &correcting) != 0) {
        coordcolormap_free(&mapping);
        gradient_free(&final_gradient);
        return -1;
    }

    bool dynamic = t->config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    const CharId *characters = t->input_characters;
    size_t n = t->input_characters_len;
    terminal_take_grid(t);
    st->width = t->cache_width;
    size_t cells = t->cache_height * st->width;
    double wanted = cfg->error_pairs * (double)n;
    size_t pairs = wanted < (double)(n / 2) ? (size_t)wanted : n / 2;
    // Each character of a pair touches its two ends and the cells it leaves and
    // reaches, at most once each in a frame.
    st->pairs = malloc((pairs + 1) * sizeof(SwapPair));
    st->active = malloc((pairs + 1) * sizeof(size_t));
    st->flying = malloc((pairs * 2 + 1) * sizeof(Mover *));
    st->touched = malloc((pairs * 8 + 1) * sizeof(Place));
    st->ground = calloc(cells + 1, sizeof(VisualHandle));
    st->over = malloc((cells + 1) * sizeof(VisualHandle));
    st->over_frame = calloc(cells + 1, sizeof(uint64_t));
    st->correcting_len = correcting.len;
    // The shared run first, then room for characters that have their own.
    bool own = t->config.existing_color_handling == EXISTING_COLOR_ALWAYS;
    st->correcting = malloc((own ? pairs * 2 + 1 : 1) * correcting.len * sizeof(VisualHandle));
    int rc = st->pairs && st->active && st->flying && st->touched && st->ground && st->over && st->over_frame &&
                     st->correcting
                 ? 0
                 : -1;

    for (size_t i = 0; i < n && rc == 0; i++) {
        const EffectCharacter *ch = &t->arena.items[characters[i]];
        Place place = place_of(t, ch->input_coord);
        if (place.row == OFF_SCREEN) continue;
        ColorPair colors = final_colors(ch, &mapping, dynamic);
        st->ground[place.row * st->width + place.column] = look_make(ch, ch->animation.input_symbol, &colors);
    }

    Remaining unpaired;
    remaining_init(&unpaired, n);
    Blocks shared;
    bool have_shared = false;
    for (size_t p = 0; p < pairs && rc == 0; p++) {
        SwapPair *pair = &st->pairs[st->pairs_len++];
        memset(pair, 0, sizeof(*pair));
        EffectCharacter *chars[2];
        for (size_t k = 0; k < 2; k++) {
            int64_t index = rng_randrange(&ctx->rng, 0, (int64_t)unpaired.len);
            chars[k] = &t->arena.items[characters[remaining_take(&unpaired, (size_t)index)]];
        }
        for (size_t k = 0; k < 2 && rc == 0; k++) {
            EffectCharacter *ch = chars[k];
            Mover *mover = &pair->movers[k];
            mover->character_id = ch->character_id;
            mover->from = chars[1 - k]->input_coord;
            mover->to = ch->input_coord;
            mover->from_place = place_of(t, mover->from);
            mover->to_place = place_of(t, mover->to);
            if (look_is_own(ch)) {
                blocks_make(&mover->blocks, ch, cfg, &correcting, st->correcting + (p * 2 + k + 1) * correcting.len);
            } else {
                if (!have_shared) blocks_make(&shared, ch, cfg, &correcting, st->correcting);
                have_shared = true;
                mover->blocks = shared;
            }
            ColorPair colors = final_colors(ch, &mapping, dynamic);
            SymbolId symbol = ch->animation.input_symbol;
            if (dynamic) {
                mover->blocks.wipe_out[WIPE_OUT - 1] =
                    look_make(ch, strtab_handle(BLOCK_WIPE_END[WIPE_OUT - 1]), &colors);
            }
            Color white;
            color_from_hex("ffffff", &white);
            mover->flash = look_make_fg(ch, symbol, &white);
            rc = look_runs_get(&st->finals, ch, &colors, fill_final, cfg, &mover->final);
            uint64_t ticks = mover->final.len * LOOK_TICKS;
            if (ticks > pair->final_ticks) pair->final_ticks = ticks;
            if (mover->from_place.row != OFF_SCREEN) {
                st->ground[mover->from_place.row * st->width + mover->from_place.column] =
                    look_make_fg(ch, symbol, &cfg->error_color);
            }
        }
        pair->distance = find_length_of_line(pair->movers[0].from, pair->movers[0].to, true);
        pair->steps = py_round_half_even(pair->distance / cfg->movement_speed);
    }
    remaining_free(&unpaired);
    for (size_t row = 0; row < t->cache_height && rc == 0; row++) {
        terminal_paint_row(t, row, st->ground + row * st->width);
    }
    gradient_free(&correcting);
    coordcolormap_free(&mapping);
    gradient_free(&final_gradient);
    return rc;
}

static inline void touch(ErrorCorrect *st, Place place) {
    if (place.row != OFF_SCREEN) st->touched[st->touched_len++] = place;
}

static inline void set_ground(ErrorCorrect *st, Place place, VisualHandle look) {
    if (place.row == OFF_SCREEN) return;
    st->ground[place.row * st->width + place.column] = look;
    touch(st, place);
}

static void take_off(ErrorCorrect *st, Mover *mover) {
    size_t i = st->flying_len++;
    for (; i > 0 && st->flying[i - 1]->character_id > mover->character_id; i--) {
        st->flying[i] = st->flying[i - 1];
    }
    st->flying[i] = mover;
    mover->flying = true;
    mover->at = mover->from_place;
    mover->look = mover->blocks.correcting[0];
    set_ground(st, mover->from_place, 0);
}

// The engine's rounding of a coordinate or a frame index, none of them negative.
static inline int64_t round_small(double x) {
#if defined(FLT_EVAL_METHOD) && FLT_EVAL_METHOD == 0
    return (int64_t)((x + 0x1p52) - 0x1p52);
#else
    return py_round_half_even(x);
#endif
}

// A step on the way home, in the arithmetic of the engine's paths and of its
// scenes that are synced to them.
static void fly(ErrorCorrect *st, const Terminal *t, SwapPair *pair, int64_t step) {
    double distance = pair->distance;
    double reached = (double)step / (double)pair->steps * distance;
    double part = reached / distance;
    if (part > 1.0) part = 1.0;
    double total = distance > 1.0 ? distance : 1.0;
    double remaining = distance - reached;
    if (remaining < 1.0) remaining = 1.0;
    double done = total - remaining;
    if (done < 1.0) done = 1.0;
    int64_t last = (int64_t)st->correcting_len - 1;
    int64_t index = round_small((double)last * (done / total));
    if (index > last) index = last;
    for (size_t k = 0; k < 2; k++) {
        Mover *mover = &pair->movers[k];
        double x = (1.0 - part) * (double)mover->from.column + part * (double)mover->to.column;
        double y = (1.0 - part) * (double)mover->from.row + part * (double)mover->to.row;
        mover->at = place_of(t, coord_new(round_small(x), round_small(y)));
        mover->look = mover->blocks.correcting[index];
    }
}

// Shows a pair at its age, the first tick being 1. A scene shows each look for
// its ticks, and the next scene's first look replaces the last one on its last
// tick. False when the pair is done.
static bool pair_step(ErrorCorrect *st, const Terminal *t, SwapPair *pair) {
    uint64_t age = st->frame - pair->started + 1;
    if (age <= DEPARTURE) {
        if (age == DEPARTURE) {
            take_off(st, &pair->movers[0]);
            take_off(st, &pair->movers[1]);
        } else if (age == ERROR_END || age % LOOK_TICKS == 1) {
            size_t at = (size_t)(age / LOOK_TICKS);
            for (size_t k = 0; k < 2; k++) {
                const Mover *mover = &pair->movers[k];
                VisualHandle look = at >= FLASHES ? mover->blocks.wipe_in[at - FLASHES]
                                    : at % 2      ? mover->flash
                                                  : mover->blocks.error;
                set_ground(st, mover->from_place, look);
            }
        }
        return true;
    }
    uint64_t step = age - DEPARTURE;
    uint64_t landing = pair->steps > 1 ? (uint64_t)pair->steps : 1;
    if (step < landing) {
        fly(st, t, pair, (int64_t)step);
        return true;
    }
    uint64_t since = step - landing;
    for (size_t k = 0; k < 2; k++) {
        Mover *mover = &pair->movers[k];
        mover->flying = false;
        if (since < WIPE_OUT_END) {
            if (since % LOOK_TICKS == 0) set_ground(st, mover->to_place, mover->blocks.wipe_out[since / LOOK_TICKS]);
        } else if (since == WIPE_OUT_END || (since - WIPE_OUT_END) % LOOK_TICKS == 1) {
            size_t at = (size_t)((since - WIPE_OUT_END) / LOOK_TICKS);
            if (at < mover->final.len) set_ground(st, mover->to_place, mover->final.frames[at].visual);
        }
    }
    return since < WIPE_OUT_END + pair->final_ticks;
}

static const char *errorcorrect_next_frame(Effect *self, EngineCtx *ctx) {
    ErrorCorrect *st = self->state;
    Terminal *t = &ctx->terminal;
    st->frame++;
    if (st->next_pair < st->pairs_len && st->swap_delay == 0) {
        st->pairs[st->next_pair].started = st->frame;
        st->active[st->active_len++] = st->next_pair++;
        st->swap_delay = st->config.swap_delay;
    } else if (st->swap_delay != 0) {
        st->swap_delay -= 1;
    }
    if (!st->active_len) {
        return NULL;
    }
    st->touched_len = 0;
    for (size_t i = 0; i < st->flying_len; i++) touch(st, st->flying[i]->at);
    size_t kept = 0;
    for (size_t i = 0; i < st->active_len; i++) {
        size_t at = st->active[i];
        if (pair_step(st, t, &st->pairs[at])) st->active[kept++] = at;
    }
    st->active_len = kept;
    kept = 0;
    for (size_t i = 0; i < st->flying_len; i++) {
        Mover *mover = st->flying[i];
        if (!mover->flying) continue;
        st->flying[kept++] = mover;
        if (mover->at.row == OFF_SCREEN) continue;
        size_t cell = mover->at.row * st->width + mover->at.column;
        st->over[cell] = mover->look;
        st->over_frame[cell] = st->frame;
        touch(st, mover->at);
    }
    st->flying_len = kept;
    for (size_t i = 0; i < st->touched_len; i++) {
        Place place = st->touched[i];
        size_t cell = place.row * st->width + place.column;
        bool covered = st->over_frame[cell] == st->frame;
        terminal_paint(t, place.row, place.column, covered ? st->over[cell] : st->ground[cell]);
    }
    return engine_frame(ctx);
}

static void errorcorrect_destroy(Effect *self) {
    ErrorCorrect *st = self->state;
    if (!st) {
        return;
    }
    free(st->pairs);
    free(st->active);
    free(st->flying);
    free(st->ground);
    free(st->over);
    free(st->over_frame);
    free(st->touched);
    free(st->correcting);
    look_runs_free(&st->finals);
    free(st);
    free(self);
}

static const EffectOps ERRORCORRECT_OPS = {errorcorrect_build, errorcorrect_next_frame, errorcorrect_destroy, NULL};

Effect *errorcorrect_make(const void *cfg) {
    ErrorCorrect *st = calloc(1, sizeof(ErrorCorrect));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const ErrorCorrectConfig *)cfg;
    effect->ops = &ERRORCORRECT_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec errorcorrect_specs[] = {
    EF_SPEC("error-pairs", 0, EF_FLOAT_POS, offsetof(ErrorCorrectConfig, error_pairs)),
    EF_SPEC("swap-delay", 0, EF_POS_INT, offsetof(ErrorCorrectConfig, swap_delay)),
    EF_SPEC("error-color", 0, EF_COLOR, offsetof(ErrorCorrectConfig, error_color)),
    EF_SPEC("correct-color", 0, EF_COLOR, offsetof(ErrorCorrectConfig, correct_color)),
    EF_SPEC("movement-speed", 0, EF_FLOAT_POS, offsetof(ErrorCorrectConfig, movement_speed)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(ErrorCorrectConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(ErrorCorrectConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(ErrorCorrectConfig, final_gradient_direction)),
};

const EffectEntry errorcorrect_entry = {
    "errorcorrect",
    errorcorrect_specs,
    sizeof(errorcorrect_specs) / sizeof(errorcorrect_specs[0]),
    sizeof(ErrorCorrectConfig),
    errorcorrect_config_defaults,
    errorcorrect_free_config,
    errorcorrect_make,
};
