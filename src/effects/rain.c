#include "effects/rain.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/cell_groups.h"
#include "engine/fliers.h"
#include "engine/terminal.h"
#include "utils/graphics.h"
#include "utils/strtab.h"

typedef struct {
    RainConfig config;
    Fliers drops;
    Frame *frames;
    FrameMemo **fades;  // by rain colour: the fades from it, by symbol and final colour
    uint32_t *order;    // the drops by row, lowest first
    size_t *row_ends;   // in order
    size_t rows_len;
    size_t rows_head;
    uint32_t *pending;  // what is left of the current row
    size_t pending_len;
} Rain;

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

static void push_symbol_default(RainSymbolList *list, const char *symbol) {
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

void rain_config_defaults(void *cfg_ptr) {
    RainConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    push_color_default(&cfg->rain_colors, "00315C");
    push_color_default(&cfg->rain_colors, "004C8F");
    push_color_default(&cfg->rain_colors, "0075DB");
    push_color_default(&cfg->rain_colors, "3F91D9");
    push_color_default(&cfg->rain_colors, "78B9F2");
    push_color_default(&cfg->rain_colors, "9AC8F5");
    push_color_default(&cfg->rain_colors, "B8D8F8");
    push_color_default(&cfg->rain_colors, "E3EFFC");
    cfg->movement_speed.start = 0.33;
    cfg->movement_speed.end = 0.57;
    push_symbol_default(&cfg->rain_symbols, "o");
    push_symbol_default(&cfg->rain_symbols, ".");
    push_symbol_default(&cfg->rain_symbols, ",");
    push_symbol_default(&cfg->rain_symbols, "*");
    push_symbol_default(&cfg->rain_symbols, "|");
    push_color_default(&cfg->final_gradient_stops, "488bff");
    push_color_default(&cfg->final_gradient_stops, "b2e7de");
    push_color_default(&cfg->final_gradient_stops, "57eaf7");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_DIAGONAL;
    easing_parse("in_quart", &cfg->movement_easing);
}

void rain_free_config(void *cfg_ptr) {
    RainConfig *cfg = cfg_ptr;
    free(cfg->rain_colors.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
    free(cfg->rain_symbols.items);
}

static ColorPair rain_final_colors(EngineCtx *ctx, CoordColorMap *mapping, bool dynamic, CharId id) {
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

// The character's fade from the drop's colour to its own. Frames depend only on
// the two colours and the symbol unless the input's colours come into it.
static int rain_fade(Rain *st, EngineCtx *ctx, CoordColorMap *mapping, CharId id, size_t drop, FrameRun *out) {
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    ExistingColorHandling handling = ctx->terminal.config.existing_color_handling;
    bool dynamic = handling == EXISTING_COLOR_DYNAMIC;
    bool shared = !dynamic && !(handling == EXISTING_COLOR_ALWAYS && ch->uses_input_preexisting_colors);
    ColorPair final_colors = rain_final_colors(ctx, mapping, dynamic, id);
    Color raindrop_color = st->config.rain_colors.items[drop];
    if (shared) {
        const FrameRun *known = framemo_get_run(st->fades[drop], ch->input_symbol, final_colors.fg);
        if (known) {
            *out = *known;
            return 0;
        }
    }
    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));
    const char *name = animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, "",
                                           ch->uses_input_preexisting_colors);
    Scene *scene = name ? (Scene *)om_get(&ch->animation.scenes, name) : NULL;
    if (!scene) return -1;
    int rc = 0;
    if (final_colors.has_fg || final_colors.has_bg) {
        Color fg_stops[2] = {raindrop_color, final_colors.fg};
        Color bg_stops[2] = {raindrop_color, final_colors.bg};
        Gradient fg = {NULL, 0};
        Gradient bg = {NULL, 0};
        const char *symbols[1] = {ch->input_symbol};
        if ((final_colors.has_fg && gradient_with_steps(fg_stops, 2, 7, false, &fg) != 0) ||
            (final_colors.has_bg && gradient_with_steps(bg_stops, 2, 7, false, &bg) != 0) ||
            scene_apply_gradient_to_symbols(scene, symbols, 1, 3, final_colors.has_fg ? &fg : NULL,
                                            final_colors.has_bg ? &bg : NULL) != 0) {
            rc = -1;
        }
        gradient_free(&fg);
        gradient_free(&bg);
    } else {
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        rc = scene_add_frame(scene, ch->input_symbol, 3, &vp);
    }
    if (rc == 0 && shared) rc = framemo_put(st->fades[drop], ch->input_symbol, final_colors.fg, scene);
    *out = scene_frame_run(scene);
    return rc;
}

typedef struct {
    const RainConfig *config;
    const Gradient *final;
} RainShades;

static int rain_shades(const void *source, size_t pair, Gradient *out) {
    const RainShades *s = source;
    Color stops[] = {s->config->rain_colors.items[pair / s->final->len],
                     s->final->spectrum[pair % s->final->len]};
    return gradient_with_steps(stops, 2, 7, false, out);
}

// A fade depends only on the two colours and symbol. Keep the frames
// stable for the flight calendar as the table of shared looks grows.
static int shared_drops(Rain *st, EngineCtx *ctx, TextGradient *map, const CharId *ids, size_t n) {
    Terminal *t = &ctx->terminal;
    const RainConfig *cfg = &st->config;
    size_t colors = map->gradient->len;
    RainShades shades = {cfg, map->gradient};
    LookRuns runs;
    int rc = group_runs_init(&runs, t, 8, colors * cfg->rain_colors.len, rain_shades, &shades);
    SymbolId *symbols = strtab_handles(cfg->rain_symbols.items, cfg->rain_symbols.len);
    st->frames = calloc(n + 1, 8 * sizeof(Frame));
    if (!symbols || !st->frames) rc = -1;
    for (size_t i = 0; i < n && !rc; i++) {
        EffectCharacter *ch = &t->arena.items[ids[i]];
        size_t drop = rng_choice_index(&ctx->rng, cfg->rain_colors.len);
        size_t symbol = rng_choice_index(&ctx->rng, cfg->rain_symbols.len);
        VisualHandle look = cell_look(t, symbols[symbol], &cfg->rain_colors.items[drop]);
        size_t end = text_gradient_at(map, ch->input_coord);
        uint32_t first;
        if (end == SIZE_MAX || group_runs_get(&runs, ch->animation.input_symbol, drop * colors + end, look, &first)) {
            rc = -1;
            break;
        }
        Frame *frames = st->frames + first;
        if (!frames->duration) {
            for (size_t k = 0; k < 8; k++) frames[k] = (Frame){runs.looks[first + k], 3};
        }
        double speed = rng_uniform(&ctx->rng, cfg->movement_speed.start, cfg->movement_speed.end);
        rc = fliers_add(&st->drops, ids[i], coord_new(ch->input_coord.column, t->canvas.top), speed, look,
                        (FrameRun){frames, 8, 24});
    }
    free(symbols);
    group_runs_free(&runs);
    return rc;
}

static int rain_build_drops(Rain *st, EngineCtx *ctx, CoordColorMap *mapping, const CharId *characters, size_t n) {
    const RainConfig *cfg = &st->config;
    SymbolId *symbols = strtab_handles(cfg->rain_symbols.items, cfg->rain_symbols.len);
    int rc = symbols ? 0 : -1;
    for (size_t i = 0; i < n && rc == 0; i++) {
        EffectCharacter *ch = &ctx->terminal.arena.items[characters[i]];
        size_t drop = rng_choice_index(&ctx->rng, cfg->rain_colors.len);
        size_t symbol = rng_choice_index(&ctx->rng, cfg->rain_symbols.len);
        ColorPair colors;
        memset(&colors, 0, sizeof(colors));
        colors.has_fg = true;
        colors.fg = cfg->rain_colors.items[drop];
        animation_set_appearance_symbol(&ch->animation, ch->uses_input_preexisting_colors, symbols[symbol], &colors);
        FrameRun fade;
        rc = rain_fade(st, ctx, mapping, characters[i], drop, &fade);
        if (rc != 0) break;
        double speed = rng_uniform(&ctx->rng, cfg->movement_speed.start, cfg->movement_speed.end);
        rc = fliers_add(&st->drops, characters[i], coord_new(ch->input_coord.column, ctx->terminal.canvas.top),
                        speed, ch->animation.current_visual, fade);
    }
    free(symbols);
    return rc;
}

static int rain_build(Effect *self, EngineCtx *ctx) {
    Rain *st = self->state;
    RainConfig *cfg = &st->config;

    Gradient final_gradient;
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len,
                     cfg->final_gradient_steps.items, cfg->final_gradient_steps.len, false, false,
                     &final_gradient) != 0) {
        return -1;
    }
    CoordColorMap mapping = {0};
    TextGradient map = {0};
    bool shared = cells_wear_looks(&ctx->terminal) &&
                  final_gradient.len && cfg->rain_colors.len <= 1024 / final_gradient.len &&
                  !text_gradient_init(&map, &final_gradient, &ctx->terminal.canvas, cfg->final_gradient_direction);
    if (!shared && gradient_build_coordinate_color_mapping(&final_gradient, ctx->terminal.canvas.text_bottom,
                                                ctx->terminal.canvas.text_top, ctx->terminal.canvas.text_left,
                                                ctx->terminal.canvas.text_right,
                                                cfg->final_gradient_direction, &mapping) != 0) {
        gradient_free(&final_gradient);
        return -1;
    }

    size_t n = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);
    st->order = malloc((n + 1) * sizeof(uint32_t));
    st->row_ends = malloc((n + 1) * sizeof(size_t));
    st->pending = malloc((n + 1) * sizeof(uint32_t));
    if (!shared) st->fades = calloc(cfg->rain_colors.len + 1, sizeof(FrameMemo *));
    int rc = characters && st->order && st->row_ends && st->pending && (shared || st->fades) ? 0 : -1;
    for (size_t i = 0; !shared && i < cfg->rain_colors.len && rc == 0; i++) {
        st->fades[i] = framemo_new();
        if (!st->fades[i]) rc = -1;
    }
    if (rc == 0) {
        rc = fliers_init(&st->drops, &ctx->terminal, n, cfg->movement_easing, FLIER_SCENE_ON_LANDING, false);
    }
    if (rc == 0) rc = shared ? shared_drops(st, ctx, &map, characters, n)
                              : rain_build_drops(st, ctx, &mapping, characters, n);
    text_gradient_free(&map);

    // The characters come top row first: the rows in turn, each in its order.
    size_t used = 0;
    for (size_t end = n; end > 0 && rc == 0;) {
        int64_t row = ctx->terminal.arena.items[characters[end - 1]].input_coord.row;
        size_t first = end - 1;
        while (first > 0 && ctx->terminal.arena.items[characters[first - 1]].input_coord.row == row) first--;
        for (size_t i = first; i < end; i++) st->order[used++] = (uint32_t)i;
        st->row_ends[st->rows_len++] = used;
        end = first;
    }

    free(characters);
    coordcolormap_free(&mapping);
    gradient_free(&final_gradient);
    return rc;
}

static const char *rain_next_frame(Effect *self, EngineCtx *ctx) {
    Rain *st = self->state;
    if (st->pending_len == 0 && st->rows_head < st->rows_len) {
        size_t first = st->rows_head ? st->row_ends[st->rows_head - 1] : 0;
        st->pending_len = st->row_ends[st->rows_head++] - first;
        memcpy(st->pending, st->order + first, st->pending_len * sizeof(uint32_t));
    }
    if (st->pending_len == 0 && !fliers_busy(&st->drops)) {
        return NULL;
    }
    if (st->pending_len > 0) {
        int64_t count = rng_randint(&ctx->rng, 1, 2);
        for (int64_t i = 0; i < count && st->pending_len > 0; i++) {
            size_t index = (size_t)rng_randint(&ctx->rng, 0, (int64_t)st->pending_len - 1);
            fliers_launch(&st->drops, st->pending[index]);
            st->pending_len--;
            memmove(&st->pending[index], &st->pending[index + 1], (st->pending_len - index) * sizeof(uint32_t));
        }
    }
    fliers_tick(&st->drops);
    return engine_frame(ctx);
}

static void rain_destroy(Effect *self) {
    Rain *st = self->state;
    if (!st) {
        return;
    }
    fliers_free(&st->drops);
    for (size_t i = 0; st->fades && i < st->config.rain_colors.len; i++) {
        framemo_free(st->fades[i]);
    }
    free(st->fades);
    free(st->frames);
    free(st->order);
    free(st->row_ends);
    free(st->pending);
    free(st);
    free(self);
}

static const EffectOps RAIN_OPS = {rain_build, rain_next_frame, rain_destroy, NULL};

Effect *rain_make(const void *cfg) {
    Rain *st = calloc(1, sizeof(Rain));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const RainConfig *)cfg;
    effect->ops = &RAIN_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec rain_specs[] = {
    EF_SPEC("rain-colors", 0, EF_COLOR_LIST, offsetof(RainConfig, rain_colors)),
    EF_SPEC("movement-speed", 0, EF_FLOAT_RANGE, offsetof(RainConfig, movement_speed)),
    {"rain-symbols", 0, EF_STRING_LIST, offsetof(RainConfig, rain_symbols), NULL},
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(RainConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(RainConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(RainConfig, final_gradient_direction)),
    EF_SPEC("movement-easing", 0, EF_EASING, offsetof(RainConfig, movement_easing)),
};

const EffectEntry rain_entry = {
    "rain",
    rain_specs,
    sizeof(rain_specs) / sizeof(rain_specs[0]),
    sizeof(RainConfig),
    rain_config_defaults,
    rain_free_config,
    rain_make,
};
