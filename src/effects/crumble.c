#include "effects/crumble.h"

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
#include "engine/flight.h"
#include "engine/motion.h"
#include "engine/overlay.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/pycompat.h"
#include "utils/strtab.h"

typedef enum {
    CRUMBLE_FALLING,
    CRUMBLE_VACUUMING,
    CRUMBLE_RESETTING,
    CRUMBLE_COMPLETE,
} CrumbleStage;

typedef struct {
    CharId *items;
    size_t len;
    size_t cap;
} IdVec;

#define DUST_FRAMES 5
#define SCENE_DURATION 4

// A character of the painted run: everything it ever looks like.
typedef struct {
    Coord home;
    VisualHandle look;  // when it does not play one of the lists
    VisualHandle dust[DUST_FRAMES];
    const Frame *weaken;
    const Frame *flash;
    const Frame *strengthen;
} Crumb;

// Characters that started the same list on the same tick.
typedef struct {
    size_t first, end;  // in the order they started
    size_t age;
} CrumbGroup;

typedef struct {
    CrumbGroup *items;
    size_t head, len, cap;
} CrumbGroups;

// Without input colours to honour, the characters are painted: each is at
// rest, in a group playing a list of looks in place, or flying. They are known
// by their place in reading order, which is also the order of their ids.
typedef struct {
    Crumb *crumbs;
    size_t n;
    size_t weaken_len, flash_len, strengthen_len;
    Overlay stage;
    Flight fall;
    Flight rise;
    Flight home;
    CrumbGroups weakening;  // in order of `falling`
    CrumbGroups flashing;   // in order of `arrived`
    uint32_t *falling;
    size_t falling_head;
    uint32_t *rising;
    size_t rising_head;
    uint32_t *arrived;
    size_t arrived_len;
    // The characters piled up on the bottom row, per column: below pile_top
    // none is left, and those gone are marked.
    uint32_t *column_first;  // the column's characters in by_column, in order
    uint32_t *by_column;
    uint32_t *pile_top;      // one past the highest that may be in the pile
    bool *piled;
} CrumblePaint;

typedef struct {
    CrumbleConfig config;
    IdVec pending;
    Color *character_final_color_map;
    bool *character_final_present;
    size_t map_len;
    int64_t fall_delay;
    int64_t max_fall_delay;
    int64_t min_fall_delay;
    bool reset;
    int64_t fall_group_maxsize;
    CrumbleStage stage;
    IdVec unvacuumed;
    CrumblePaint *paint;  // NULL when the characters run through the engine
} Crumble;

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

void crumble_config_defaults(void *cfg_ptr) {
    CrumbleConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    push_color_default(&cfg->final_gradient_stops, "5CE1FF");
    push_color_default(&cfg->final_gradient_stops, "FF8C00");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_DIAGONAL;
}

void crumble_free_config(void *cfg_ptr) {
    CrumbleConfig *cfg = cfg_ptr;
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static void paint_free(CrumblePaint *p) {
    if (!p) return;
    free(p->crumbs);
    overlay_free(&p->stage);
    flight_free(&p->fall);
    flight_free(&p->rise);
    flight_free(&p->home);
    free(p->weakening.items);
    free(p->flashing.items);
    free(p->falling);
    free(p->rising);
    free(p->arrived);
    free(p->column_first);
    free(p->by_column);
    free(p->pile_top);
    free(p->piled);
    free(p);
}

static void out_of_memory(void) {
    fputs("glyphfx: out of memory (crumble)\n", stderr);
    abort();
}

static bool paint_possible(const EngineCtx *ctx, const CharId *characters, size_t n) {
    ExistingColorHandling handling = ctx->terminal.config.existing_color_handling;
    if (handling == EXISTING_COLOR_DYNAMIC || n != ctx->terminal.input_characters_len) return false;
    for (size_t i = 0; i < n; i++) {
        if (i && characters[i] <= characters[i - 1]) return false;
        if (handling == EXISTING_COLOR_ALWAYS &&
            ctx->terminal.arena.items[characters[i]].uses_input_preexisting_colors) return false;
    }
    return true;
}

// The frames of a gradient over the character's symbol, made once for each
// symbol and final colour. The first character to need them holds the scene.
static const Frame *paint_frames(EngineCtx *ctx, FrameMemo *memo, CharId id, const char *name, Color key,
                                 const Gradient *gradient, size_t *len) {
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    const FrameRun *run = framemo_get_run(memo, ch->input_symbol, key);
    if (!run) {
        Easing no_ease;
        memset(&no_ease, 0, sizeof(no_ease));
        animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, name,
                            ch->uses_input_preexisting_colors);
        Scene *scene = (Scene *)om_get(&ch->animation.scenes, name);
        const char *symbols[1] = {ch->input_symbol};
        if (!scene || scene_apply_gradient_to_symbols(scene, symbols, 1, SCENE_DURATION, gradient, NULL) != 0 ||
            framemo_put(memo, ch->input_symbol, key, scene) != 0) {
            return NULL;
        }
        run = framemo_get_run(memo, ch->input_symbol, key);
    }
    *len = run->len;
    return run->frames;
}

static VisualHandle paint_look(const Animation *anim, SymbolId symbol, Color color) {
    ColorPair pair;
    memset(&pair, 0, sizeof(pair));
    pair.has_fg = true;
    pair.fg = color;
    return visual_make_appearance_symbol(symbol, &pair, false, anim->no_color, anim->use_xterm_colors);
}

// What the characters of one final colour share.
typedef struct {
    Color final;
    Color weak;
    VisualHandle dust[3];
    Gradient weaken, flash, strengthen;
    bool made;
} Shade;

static void shade_free(Shade *s) {
    if (!s->made) return;
    gradient_free(&s->weaken);
    gradient_free(&s->flash);
    gradient_free(&s->strengthen);
    s->made = false;
}

static int shade_make(Shade *s, const Animation *anim, Color final) {
    static const char *const symbols[3] = {"*", ".", ","};
    Color white;
    color_from_hex("#ffffff", &white);
    shade_free(s);
    s->final = final;
    s->weak = color_adjust_brightness(&final, 0.65);
    Color dust = color_adjust_brightness(&final, 0.55);
    for (size_t k = 0; k < 3; k++) s->dust[k] = paint_look(anim, strtab_handle(symbols[k]), dust);
    memset(&s->weaken, 0, sizeof(s->weaken));
    memset(&s->flash, 0, sizeof(s->flash));
    memset(&s->strengthen, 0, sizeof(s->strengthen));
    s->made = true;
    return gradient_pair(s->weak, dust, 9, &s->weaken) != 0 || gradient_pair(final, white, 6, &s->flash) != 0 ||
                   gradient_pair(white, final, 9, &s->strengthen) != 0
               ? -1
               : 0;
}

static int paint_build(Crumble *st, EngineCtx *ctx, const CoordColorMap *mapping, const CharId *characters, size_t n) {
    Terminal *t = &ctx->terminal;
    CrumblePaint *p = st->paint = calloc(1, sizeof(*p));
    if (!p) return -1;
    size_t columns = (size_t)t->canvas.right + 2;
    p->n = n;
    p->crumbs = calloc(n + 1, sizeof(Crumb));
    p->falling = malloc((n + 1) * sizeof(uint32_t));
    p->rising = malloc((n + 1) * sizeof(uint32_t));
    p->arrived = malloc((n + 1) * sizeof(uint32_t));
    p->column_first = calloc(columns + 1, sizeof(uint32_t));
    p->by_column = malloc((n + 1) * sizeof(uint32_t));
    p->pile_top = calloc(columns, sizeof(uint32_t));
    p->piled = calloc(n + 1, sizeof(bool));
    Easing bounce = easing_named(EASE_OUT_BOUNCE);
    Easing quint = easing_named(EASE_OUT_QUINT);
    flight_init(&p->fall, false, &bounce);
    flight_init(&p->rise, true, &quint);
    flight_init(&p->home, false, NULL);
    if (overlay_init(&p->stage, t) != 0 || !p->crumbs || !p->falling || !p->rising || !p->arrived ||
        !p->column_first || !p->by_column || !p->pile_top || !p->piled) {
        return -1;
    }
    FrameMemo *memos[3] = {framemo_new(), framemo_new(), framemo_new()};
    Shade shade;
    memset(&shade, 0, sizeof(shade));
    int rc = memos[0] && memos[1] && memos[2] ? 0 : -1;
    for (size_t i = 0; i < n && rc == 0; i++) {
        const EffectCharacter *ch = &t->arena.items[characters[i]];
        Crumb *crumb = &p->crumbs[i];
        Color final;
        memset(&final, 0, sizeof(final));
        const Color *mapped = coordcolormap_get(mapping, ch->input_coord);
        if (mapped) final = *mapped;
        if ((!shade.made || !color_eq(&shade.final, &final)) && shade_make(&shade, &ch->animation, final) != 0) {
            rc = -1;
            break;
        }
        crumb->home = ch->input_coord;
        crumb->look = paint_look(&ch->animation, ch->animation.input_symbol, shade.weak);
        crumb->weaken = paint_frames(ctx, memos[0], characters[i], "weaken", final, &shade.weaken, &p->weaken_len);
        crumb->flash = paint_frames(ctx, memos[1], characters[i], "flash", final, &shade.flash, &p->flash_len);
        crumb->strengthen =
            paint_frames(ctx, memos[2], characters[i], "strengthen", final, &shade.strengthen, &p->strengthen_len);
        if (!crumb->weaken || !crumb->flash || !crumb->strengthen) rc = -1;
        for (size_t k = 0; k < DUST_FRAMES; k++) crumb->dust[k] = shade.dust[rng_choice_index(&ctx->rng, 3)];
        overlay_rest(&p->stage, overlay_cell(&p->stage, crumb->home.column, crumb->home.row), (uint32_t)i + 1,
                   crumb->look);
        p->column_first[crumb->home.column + 1]++;
        p->falling[i] = (uint32_t)i;
    }
    shade_free(&shade);
    for (size_t k = 0; k < 3; k++) framemo_free(memos[k]);
    if (rc != 0) return rc;
    for (size_t c = 0; c < columns; c++) p->column_first[c + 1] += p->column_first[c];
    for (size_t i = 0; i < n; i++) {
        // pile_top counts the column's characters here; it starts over below.
        size_t column = (size_t)p->crumbs[i].home.column;
        p->by_column[p->column_first[column] + p->pile_top[column]++] = (uint32_t)i;
    }
    memset(p->pile_top, 0, columns * sizeof(uint32_t));
    rng_shuffle(&ctx->rng, p->falling, n, sizeof(uint32_t));
    for (size_t i = 0; i < n; i++) {
        CharId id = t->input_characters[i];
        size_t low = 0;
        size_t high = n;
        while (high - low > 1) {
            size_t middle = (low + high) / 2;
            if (characters[middle] <= id) low = middle;
            else high = middle;
        }
        p->rising[i] = (uint32_t)low;
    }
    rng_shuffle(&ctx->rng, p->rising, n, sizeof(uint32_t));
    return 0;
}

static void groups_push(CrumbGroups *g, size_t first, size_t end) {
    if (first == end) return;
    if (g->len == g->cap) {
        size_t cap = g->cap ? g->cap * 2 : 64;
        CrumbGroup *grown = realloc(g->items, cap * sizeof(CrumbGroup));
        if (!grown) out_of_memory();
        g->items = grown;
        g->cap = cap;
    }
    g->items[g->len++] = (CrumbGroup){first, end, 0};
}

// Falling characters are on the layer above those still in place.
static uint32_t loose_rank(const CrumblePaint *p, uint32_t i) {
    return (uint32_t)p->n + i + 1;
}

static uint32_t home_cell(const CrumblePaint *p, uint32_t i) {
    return overlay_cell(&p->stage, p->crumbs[i].home.column, p->crumbs[i].home.row);
}

static void pile_add(CrumblePaint *p, uint32_t i, int64_t bottom) {
    int64_t column = p->crumbs[i].home.column;
    const uint32_t *list = p->by_column + p->column_first[column];
    uint32_t at = 0;
    while (list[at] != i) at++;
    p->piled[i] = true;
    uint32_t cell = overlay_cell(&p->stage, column, bottom);
    if (at >= p->pile_top[column]) {
        p->pile_top[column] = at + 1;
        overlay_rest(&p->stage, cell, loose_rank(p, i), p->crumbs[i].dust[DUST_FRAMES - 1]);
    }
}

static void pile_take(CrumblePaint *p, uint32_t i, int64_t bottom) {
    int64_t column = p->crumbs[i].home.column;
    const uint32_t *list = p->by_column + p->column_first[column];
    uint32_t top = p->pile_top[column];
    p->piled[i] = false;
    if (list[top - 1] != i) return;
    while (top && !p->piled[list[top - 1]]) top--;
    p->pile_top[column] = top;
    uint32_t cell = overlay_cell(&p->stage, column, bottom);
    if (top) {
        overlay_rest(&p->stage, cell, loose_rank(p, list[top - 1]), p->crumbs[list[top - 1]].dust[DUST_FRAMES - 1]);
    } else {
        overlay_rest(&p->stage, cell, 0, 0);
    }
}

// The dust a falling character shows follows the distance it has come, as
// step_synced_scene works it out.
static size_t dust_at(const Flight *f, size_t i) {
    double travelled = f->factor[i] * f->total[i];
    double total = f->total[i] > 1.0 ? f->total[i] : 1.0;
    double remaining = f->total[i] - travelled;
    if (remaining < 1.0) remaining = 1.0;
    double reached = total - remaining;
    if (reached < 1.0) reached = 1.0;
    int64_t at = py_round_half_even((double)(DUST_FRAMES - 1) * (reached / total));
    return at < 0 ? 0 : at > DUST_FRAMES - 1 ? DUST_FRAMES - 1 : (size_t)at;
}

static void paint_falling(CrumblePaint *p, int64_t bottom) {
    Flight *f = &p->fall;
    flight_advance(f);
    for (size_t k = f->len; k-- > 0;) {
        uint32_t i = f->tag[k];
        if (flight_over(f, k)) {
            pile_add(p, i, bottom);
            flight_remove(f, k);
        } else {
            overlay_move(&p->stage, overlay_cell(&p->stage, f->column[k], f->row[k]), loose_rank(p, i),
                       p->crumbs[i].dust[dust_at(f, k)]);
        }
    }
    CrumbGroups *g = &p->weakening;
    size_t life = p->weaken_len * SCENE_DURATION;
    for (size_t k = g->head; k < g->len; k++) {
        CrumbGroup *group = &g->items[k];
        size_t age = ++group->age;
        if (age == life) {
            // Weakened: it comes loose where it is and falls from the next tick.
            for (size_t at = group->first; at < group->end; at++) {
                uint32_t i = p->falling[at];
                const Crumb *crumb = &p->crumbs[i];
                uint32_t cell = home_cell(p, i);
                Coord to = coord_new(crumb->home.column, bottom);
                // A pile may already lie where a character of the bottom row was.
                if (cell != OVERLAY_NOWHERE && p->stage.rest[cell].rank == i + 1) overlay_rest(&p->stage, cell, 0, 0);
                overlay_move(&p->stage, cell, loose_rank(p, i), crumb->dust[0]);
                if (flight_launch(f, i, crumb->home, to, to, 0.65) != 0) out_of_memory();
            }
            g->head = k + 1;
        } else if ((age - 1) % SCENE_DURATION == 0) {
            for (size_t at = group->first; at < group->end; at++) {
                uint32_t i = p->falling[at];
                uint32_t cell = home_cell(p, i);
                if (cell != OVERLAY_NOWHERE && p->stage.rest[cell].rank <= i + 1) {
                    overlay_rest(&p->stage, cell, i + 1, p->crumbs[i].weaken[(age - 1) / SCENE_DURATION].visual);
                }
            }
        }
    }
}

static void paint_rising(CrumblePaint *p, int64_t top) {
    Flight *f = &p->rise;
    flight_advance(f);
    for (size_t k = f->len; k-- > 0;) {
        uint32_t i = f->tag[k];
        uint32_t cell = overlay_cell(&p->stage, f->column[k], f->row[k]);
        uint32_t rank = loose_rank(p, i);
        VisualHandle look = p->crumbs[i].dust[DUST_FRAMES - 1];
        overlay_move(&p->stage, cell, rank, look);
        if (flight_over(f, k)) {
            uint32_t rest = overlay_cell(&p->stage, p->crumbs[i].home.column, top);
            if (rest != OVERLAY_NOWHERE && p->stage.rest[rest].rank < rank) overlay_rest(&p->stage, rest, rank, look);
            flight_remove(f, k);
        }
    }
}

static void paint_returning(CrumblePaint *p) {
    Flight *f = &p->home;
    flight_advance(f);
    size_t before = p->arrived_len;
    for (size_t k = f->len; k-- > 0;) {
        uint32_t i = f->tag[k];
        if (flight_over(f, k)) {
            p->arrived[p->arrived_len++] = i;
            flight_remove(f, k);
        } else {
            overlay_move(&p->stage, overlay_cell(&p->stage, f->column[k], f->row[k]), loose_rank(p, i),
                       p->crumbs[i].dust[DUST_FRAMES - 1]);
        }
    }
    groups_push(&p->flashing, before, p->arrived_len);
    // The strengthening list starts on the tick the flash ends, and its first
    // look then lasts one tick more than the others.
    CrumbGroups *g = &p->flashing;
    size_t flash = p->flash_len * SCENE_DURATION;
    size_t life = flash + p->strengthen_len * SCENE_DURATION;
    for (size_t k = g->head; k < g->len; k++) {
        CrumbGroup *group = &g->items[k];
        size_t age = ++group->age;
        if (age == life) g->head = k + 1;
        bool flashes = age < flash;
        size_t since = flashes ? age : age - flash;
        size_t at = since ? (since - 1) / SCENE_DURATION : 0;
        if (flashes ? (since - 1) % SCENE_DURATION != 0
                    : since != 0 && (since == 1 || (since - 1) % SCENE_DURATION != 0)) continue;
        for (size_t c = group->first; c < group->end; c++) {
            uint32_t i = p->arrived[c];
            const Crumb *crumb = &p->crumbs[i];
            overlay_rest(&p->stage, home_cell(p, i), loose_rank(p, i),
                       (flashes ? crumb->flash : crumb->strengthen)[at].visual);
        }
    }
}

static const char *paint_next_frame(Crumble *st, EngineCtx *ctx) {
    CrumblePaint *p = st->paint;
    const Canvas *canvas = &ctx->terminal.canvas;
    bool active = p->weakening.head < p->weakening.len || p->fall.len || p->rise.len || p->home.len ||
                  p->flashing.head < p->flashing.len;
    switch (st->stage) {
        case CRUMBLE_FALLING:
            if (p->falling_head < p->n) {
                if (st->fall_delay == 0) {
                    size_t count = (size_t)rng_randint(&ctx->rng, 1, st->fall_group_maxsize);
                    size_t left = p->n - p->falling_head;
                    size_t first = p->falling_head;
                    p->falling_head += count < left ? count : left;
                    groups_push(&p->weakening, first, p->falling_head);
                    active = true;
                    st->fall_delay = rng_randint(&ctx->rng, st->min_fall_delay, st->max_fall_delay);
                    if (rng_randint(&ctx->rng, 1, 10) > 4) {
                        st->fall_group_maxsize += 1;
                        st->min_fall_delay = st->min_fall_delay > 1 ? st->min_fall_delay - 1 : 0;
                        st->max_fall_delay = st->max_fall_delay > 1 ? st->max_fall_delay - 1 : 0;
                    }
                } else {
                    st->fall_delay -= 1;
                }
            }
            if (p->falling_head == p->n && !active) st->stage = CRUMBLE_VACUUMING;
            paint_falling(p, canvas->bottom);
            break;
        case CRUMBLE_VACUUMING:
            if (p->rising_head < p->n) {
                int64_t count = rng_randint(&ctx->rng, 3, 10);
                for (; count > 0 && p->rising_head < p->n; count--) {
                    uint32_t i = p->rising[p->rising_head++];
                    int64_t column = p->crumbs[i].home.column;
                    pile_take(p, i, canvas->bottom);
                    if (flight_launch(&p->rise, i, coord_new(column, canvas->bottom), coord_new(column, canvas->top),
                                      coord_new(canvas->center_column, canvas->center_row), 1.0) != 0) {
                        out_of_memory();
                    }
                    active = true;
                }
            }
            if (!active) st->stage = CRUMBLE_RESETTING;
            paint_rising(p, canvas->top);
            break;
        case CRUMBLE_RESETTING:
            if (!st->reset) {
                for (size_t i = 0; i < p->n; i++) {
                    Coord home = p->crumbs[i].home;
                    if (flight_launch(&p->home, (uint32_t)i, coord_new(home.column, canvas->top), home, home, 1.0) !=
                        0) {
                        out_of_memory();
                    }
                }
                for (int64_t column = canvas->left; column <= canvas->right; column++) {
                    overlay_rest(&p->stage, overlay_cell(&p->stage, column, canvas->top), 0, 0);
                }
                st->reset = true;
                active = p->n > 0;
            }
            if (!active) st->stage = CRUMBLE_COMPLETE;
            paint_returning(p);
            break;
        case CRUMBLE_COMPLETE:
            return NULL;
    }
    overlay_show(&p->stage);
    return engine_frame(ctx);
}

static int crumble_build(Effect *self, EngineCtx *ctx) {
    Crumble *st = self->state;
    CrumbleConfig *cfg = &st->config;

    Color dynamic_neutral_gray;
    color_from_hex("#808080", &dynamic_neutral_gray);
    Color white;
    color_from_hex("#ffffff", &white);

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

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    size_t characters_len = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &characters_len);
    int64_t canvas_bottom = ctx->terminal.canvas.bottom;
    int64_t canvas_top = ctx->terminal.canvas.top;
    int64_t canvas_center_column = ctx->terminal.canvas.center_column;
    int64_t canvas_center_row = ctx->terminal.canvas.center_row;

    size_t arena_len = ctx->terminal.arena.len;
    st->map_len = arena_len;
    st->character_final_color_map = calloc(arena_len ? arena_len : 1, sizeof(Color));
    st->character_final_present = calloc(arena_len ? arena_len : 1, sizeof(bool));

    static const char *dust_symbols[3] = {"*", ".", ","};

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    int rc = 0;
    bool painted = paint_possible(ctx, characters, characters_len);
    if (painted) {
        rc = paint_build(st, ctx, &final_gradient_mapping, characters, characters_len);
    }
    for (size_t i = 0; i < characters_len && rc == 0 && !painted; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        Coord input_coord = ch->input_coord;
        bool has_input_fg = ch->animation.has_input_fg;
        Color input_fg = ch->animation.input_fg_color;
        bool has_input_bg = ch->animation.has_input_bg;
        Color input_bg = ch->animation.input_bg_color;
        bool uses_pre = ch->uses_input_preexisting_colors;
        const char *input_symbol = ch->input_symbol;

        const Color *mapped = coordcolormap_get(&final_gradient_mapping, input_coord);
        Color final_color;
        if (mapped) {
            final_color = *mapped;
        } else {
            memset(&final_color, 0, sizeof(final_color));
        }
        if ((size_t)id < st->map_len) {
            st->character_final_color_map[id] = final_color;
            st->character_final_present[id] = true;
        }

        Color weak_fg, weak_bg, dust_fg, dust_bg;
        bool has_weak_fg = false, has_weak_bg = false, has_dust_fg = false, has_dust_bg = false;
        Gradient flash_fg, flash_bg, str_fg, str_bg;
        bool has_flash_fg = false, has_flash_bg = false, has_str_fg = false, has_str_bg = false;

        if (dynamic) {
            bool has_existing = has_input_fg || has_input_bg;
            if (has_input_fg) {
                weak_fg = color_adjust_brightness(&input_fg, 0.65);
                has_weak_fg = true;
            } else if (!has_input_bg) {
                weak_fg = color_adjust_brightness(&dynamic_neutral_gray, 0.65);
                has_weak_fg = true;
            }
            if (has_input_bg) {
                weak_bg = color_adjust_brightness(&input_bg, 0.65);
                has_weak_bg = true;
            }
            if (has_input_fg) {
                dust_fg = color_adjust_brightness(&input_fg, 0.55);
                has_dust_fg = true;
            } else if (!has_input_bg) {
                dust_fg = color_adjust_brightness(&dynamic_neutral_gray, 0.55);
                has_dust_fg = true;
            }
            if (has_input_bg) {
                dust_bg = color_adjust_brightness(&input_bg, 0.55);
                has_dust_bg = true;
            }
            if (has_input_fg) {
                if (gradient_pair(input_fg, white, 6, &flash_fg) != 0) {
                    rc = -1;
                } else {
                    has_flash_fg = true;
                }
            } else if (!has_existing) {
                if (gradient_pair(dynamic_neutral_gray, white, 6, &flash_fg) != 0) {
                    rc = -1;
                } else {
                    has_flash_fg = true;
                }
            }
            if (rc == 0 && has_input_bg) {
                if (gradient_pair(input_bg, white, 6, &flash_bg) != 0) {
                    rc = -1;
                } else {
                    has_flash_bg = true;
                }
            }
            if (rc == 0 && has_input_fg) {
                if (gradient_pair(white, input_fg, 9, &str_fg) != 0) {
                    rc = -1;
                } else {
                    has_str_fg = true;
                }
            }
            if (rc == 0 && has_input_bg) {
                if (gradient_pair(white, input_bg, 9, &str_bg) != 0) {
                    rc = -1;
                } else {
                    has_str_bg = true;
                }
            }
        } else {
            weak_fg = color_adjust_brightness(&final_color, 0.65);
            has_weak_fg = true;
            dust_fg = color_adjust_brightness(&final_color, 0.55);
            has_dust_fg = true;
            if (gradient_pair(final_color, white, 6, &flash_fg) != 0) {
                rc = -1;
            } else {
                has_flash_fg = true;
            }
            if (rc == 0) {
                if (gradient_pair(white, final_color, 9, &str_fg) != 0) {
                    rc = -1;
                } else {
                    has_str_fg = true;
                }
            }
        }

        Gradient weaken_fg, weaken_bg;
        bool has_weaken_fg = false, has_weaken_bg = false;
        if (rc == 0 && has_weak_fg && has_dust_fg) {
            if (gradient_pair(weak_fg, dust_fg, 9, &weaken_fg) != 0) {
                rc = -1;
            } else {
                has_weaken_fg = true;
            }
        }
        if (rc == 0 && has_weak_bg && has_dust_bg) {
            if (gradient_pair(weak_bg, dust_bg, 9, &weaken_bg) != 0) {
                rc = -1;
            } else {
                has_weaken_bg = true;
            }
        }

        if (rc != 0) {
            break;
        }

        terminal_set_character_visibility(&ctx->terminal, id, true);

        const char *initial_scn =
            animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE, false,
                                no_ease, "", uses_pre);
        Scene *scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, initial_scn);
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        vp.colors.has_fg = has_weak_fg;
        vp.colors.fg = weak_fg;
        vp.colors.has_bg = has_weak_bg;
        vp.colors.bg = weak_bg;
        if (scene_add_frame(scene, input_symbol, 1, &vp) != 0) {
            rc = -1;
        }
        if (rc == 0) {
            engine_activate_scene(ctx, self, id, initial_scn);
        }

        const char *fall_path = NULL;
        if (rc == 0) {
            if (motion_new_path(&ctx->terminal.arena.items[id].motion, 0.65, true, easing_named(EASE_OUT_BOUNCE),
                                false, 0, 0, false, "", &fall_path) != 0) {
                rc = -1;
            } else {
                Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, fall_path);
                Waypoint wp;
                memset(&wp, 0, sizeof(wp));
                if (path_new_waypoint(p, coord_new(input_coord.column, canvas_bottom), NULL, 0, "", &wp) != 0) {
                    waypoint_free(&wp);
                    rc = -1;
                } else {
                    waypoint_free(&wp);
                }
            }
        }

        const char *weaken_scn = NULL;
        if (rc == 0) {
            weaken_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE,
                                             false, no_ease, "weaken", uses_pre);
            scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, weaken_scn);
            const char *syms[1] = {input_symbol};
            if (scene_apply_gradient_to_symbols(scene, syms, 1, 4, has_weaken_fg ? &weaken_fg : NULL,
                                                has_weaken_bg ? &weaken_bg : NULL) != 0) {
                rc = -1;
            }
        }

        if (rc == 0) {
            const char *top_path = NULL;
            if (motion_new_path(&ctx->terminal.arena.items[id].motion, 1.0, true, easing_named(EASE_OUT_QUINT),
                                false, 0, 0, false, "top", &top_path) != 0) {
                rc = -1;
            } else {
                Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, "top");
                Coord bez[1] = {coord_new(canvas_center_column, canvas_center_row)};
                Waypoint wp;
                memset(&wp, 0, sizeof(wp));
                if (path_new_waypoint(p, coord_new(input_coord.column, canvas_top), bez, 1, "", &wp) != 0) {
                    waypoint_free(&wp);
                    rc = -1;
                } else {
                    waypoint_free(&wp);
                }
            }
        }

        if (rc == 0) {
            if (motion_new_path(&ctx->terminal.arena.items[id].motion, 1.0, false, no_ease, false, 0, 0, false,
                                "input", NULL) != 0) {
                rc = -1;
            } else {
                Path *p = (Path *)om_get(&ctx->terminal.arena.items[id].motion.paths, "input");
                Waypoint wp;
                memset(&wp, 0, sizeof(wp));
                if (path_new_waypoint(p, input_coord, NULL, 0, "", &wp) != 0) {
                    waypoint_free(&wp);
                    rc = -1;
                } else {
                    waypoint_free(&wp);
                }
            }
        }

        const char *flash_scn = NULL;
        if (rc == 0) {
            flash_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE,
                                            false, no_ease, "", uses_pre);
            scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, flash_scn);
            const char *syms[1] = {input_symbol};
            if (scene_apply_gradient_to_symbols(scene, syms, 1, 4, has_flash_fg ? &flash_fg : NULL,
                                                has_flash_bg ? &flash_bg : NULL) != 0) {
                rc = -1;
            }
        }

        const char *str_scn = NULL;
        if (rc == 0) {
            str_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, false, SYNC_DISTANCE,
                                          false, no_ease, "", uses_pre);
            scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, str_scn);
            if (dynamic && !has_input_fg && !has_input_bg) {
                VisualParams dvp;
                memset(&dvp, 0, sizeof(dvp));
                dvp.has_colors = true;
                if (scene_add_frame(scene, input_symbol, 4, &dvp) != 0) {
                    rc = -1;
                }
            } else {
                const char *syms[1] = {input_symbol};
                if (scene_apply_gradient_to_symbols(scene, syms, 1, 4, has_str_fg ? &str_fg : NULL,
                                                    has_str_bg ? &str_bg : NULL) != 0) {
                    rc = -1;
                }
            }
        }

        const char *dust_scn = NULL;
        if (rc == 0) {
            dust_scn = animation_new_scene(&ctx->terminal.arena.items[id].animation, false, true, SYNC_DISTANCE,
                                           false, no_ease, "", uses_pre);
            scene = (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, dust_scn);
            for (int k = 0; k < 5 && rc == 0; k++) {
                const char *symbol = dust_symbols[rng_choice_index(&ctx->rng, 3)];
                VisualParams dvp;
                memset(&dvp, 0, sizeof(dvp));
                dvp.has_colors = true;
                dvp.colors.has_fg = has_dust_fg;
                dvp.colors.fg = dust_fg;
                dvp.colors.has_bg = has_dust_bg;
                dvp.colors.bg = dust_bg;
                if (scene_add_frame(scene, symbol, 1, &dvp) != 0) {
                    rc = -1;
                }
            }
        }

        if (rc == 0) {
            CallerKey caller;
            memset(&caller, 0, sizeof(caller));
            caller.kind = CALLER_SCENE;
            caller.id = "weaken";
            EventAction action;
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_ACTIVATE_PATH;
            action.has_id = true;
            action.id = fall_path;
            if (engine_register_event(ctx, id, EVENT_SCENE_COMPLETE, &caller, &action) != 0) {
                rc = -1;
            }
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_SET_LAYER;
            action.layer = 1;
            if (rc == 0 && engine_register_event(ctx, id, EVENT_SCENE_COMPLETE, &caller, &action) != 0) {
                rc = -1;
            }
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_ACTIVATE_SCENE;
            action.has_id = true;
            action.id = dust_scn;
            if (rc == 0 && engine_register_event(ctx, id, EVENT_SCENE_COMPLETE, &caller, &action) != 0) {
                rc = -1;
            }

            CallerKey path_caller;
            memset(&path_caller, 0, sizeof(path_caller));
            path_caller.kind = CALLER_PATH;
            path_caller.id = "input";
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_ACTIVATE_SCENE;
            action.has_id = true;
            action.id = flash_scn;
            if (rc == 0 && engine_register_event(ctx, id, EVENT_PATH_COMPLETE, &path_caller, &action) != 0) {
                rc = -1;
            }

            CallerKey flash_caller;
            memset(&flash_caller, 0, sizeof(flash_caller));
            flash_caller.kind = CALLER_SCENE;
            flash_caller.id = flash_scn;
            memset(&action, 0, sizeof(action));
            action.kind = ACTION_ACTIVATE_SCENE;
            action.has_id = true;
            action.id = str_scn;
            if (rc == 0 && engine_register_event(ctx, id, EVENT_SCENE_COMPLETE, &flash_caller, &action) != 0) {
                rc = -1;
            }
        }

        if (rc == 0) {
            idvec_push(&st->pending, id);
        }

        if (has_weaken_fg) gradient_free(&weaken_fg);
        if (has_weaken_bg) gradient_free(&weaken_bg);
        if (has_flash_fg) gradient_free(&flash_fg);
        if (has_flash_bg) gradient_free(&flash_bg);
        if (has_str_fg) gradient_free(&str_fg);
        if (has_str_bg) gradient_free(&str_bg);
    }

    free(characters);
    coordcolormap_free(&final_gradient_mapping);
    gradient_free(&final_gradient);
    if (rc != 0) {
        return -1;
    }

    if (!painted) rng_shuffle(&ctx->rng, st->pending.items, st->pending.len, sizeof(CharId));
    st->fall_delay = 12;
    st->max_fall_delay = 12;
    st->min_fall_delay = 9;
    st->reset = false;
    st->fall_group_maxsize = 1;
    st->stage = CRUMBLE_FALLING;
    if (painted) return 0;
    for (size_t i = 0; i < ctx->terminal.input_characters_len; i++) {
        idvec_push(&st->unvacuumed, ctx->terminal.input_characters[i]);
    }
    rng_shuffle(&ctx->rng, st->unvacuumed.items, st->unvacuumed.len, sizeof(CharId));
    return 0;
}

static const char *crumble_next_frame(Effect *self, EngineCtx *ctx) {
    Crumble *st = self->state;
    if (st->paint) {
        return paint_next_frame(st, ctx);
    }
    if (st->stage != CRUMBLE_COMPLETE) {
        switch (st->stage) {
            case CRUMBLE_FALLING:
                if (st->pending.len > 0) {
                    if (st->fall_delay == 0) {
                        int64_t fall_group_size = rng_randint(&ctx->rng, 1, st->fall_group_maxsize);
                        for (int64_t i = 0; i < fall_group_size; i++) {
                            if (st->pending.len > 0) {
                                CharId next_char = idvec_remove0(&st->pending);
                                engine_activate_scene(ctx, self, next_char, "weaken");
                                ac_insert(&ctx->active_characters, next_char);
                            }
                        }
                        st->fall_delay = rng_randint(&ctx->rng, st->min_fall_delay, st->max_fall_delay);
                        if (rng_randint(&ctx->rng, 1, 10) > 4) {
                            st->fall_group_maxsize += 1;
                            st->min_fall_delay = st->min_fall_delay - 1 > 0 ? st->min_fall_delay - 1 : 0;
                            st->max_fall_delay = st->max_fall_delay - 1 > 0 ? st->max_fall_delay - 1 : 0;
                        }
                    } else {
                        st->fall_delay -= 1;
                    }
                }
                if (st->pending.len == 0 && ac_is_empty(&ctx->active_characters)) {
                    st->stage = CRUMBLE_VACUUMING;
                }
                break;
            case CRUMBLE_VACUUMING:
                if (st->unvacuumed.len > 0) {
                    int64_t count = rng_randint(&ctx->rng, 3, 10);
                    for (int64_t i = 0; i < count; i++) {
                        if (st->unvacuumed.len > 0) {
                            CharId next_char = idvec_remove0(&st->unvacuumed);
                            engine_activate_path(ctx, self, next_char, "top");
                            ac_insert(&ctx->active_characters, next_char);
                        }
                    }
                }
                if (ac_is_empty(&ctx->active_characters)) {
                    st->stage = CRUMBLE_RESETTING;
                }
                break;
            case CRUMBLE_RESETTING: {
                if (!st->reset) {
                    size_t n = 0;
                    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng,
                                                                 character_filter_default(),
                                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);
                    for (size_t i = 0; i < n; i++) {
                        engine_activate_path(ctx, self, characters[i], "input");
                        ac_insert(&ctx->active_characters, characters[i]);
                    }
                    free(characters);
                    st->reset = true;
                }
                if (ac_is_empty(&ctx->active_characters)) {
                    st->stage = CRUMBLE_COMPLETE;
                }
                break;
            }
            case CRUMBLE_COMPLETE:
                break;
        }
        engine_update(ctx, self);
        return engine_frame(ctx);
    }
    return NULL;
}

static void crumble_destroy(Effect *self) {
    Crumble *st = self->state;
    if (!st) {
        return;
    }
    paint_free(st->paint);
    idvec_free(&st->pending);
    idvec_free(&st->unvacuumed);
    free(st->character_final_color_map);
    free(st->character_final_present);
    free(st);
    free(self);
}

static const EffectOps CRUMBLE_OPS = {crumble_build, crumble_next_frame, crumble_destroy, NULL};

Effect *crumble_make(const void *cfg) {
    Crumble *st = calloc(1, sizeof(Crumble));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const CrumbleConfig *)cfg;
    effect->ops = &CRUMBLE_OPS;
    effect->state = st;
    return effect;
}

const EffectEntry crumble_entry = {
    "crumble",
    (const EffOptSpec[]){
        EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(CrumbleConfig, final_gradient_stops)),
        EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(CrumbleConfig, final_gradient_steps)),
        EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(CrumbleConfig, final_gradient_direction)),
    },
    3,
    sizeof(CrumbleConfig),
    crumble_config_defaults,
    crumble_free_config,
    crumble_make,
};
