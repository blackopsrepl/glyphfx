#include "effects/spray.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/fliers.h"
#include "engine/terminal.h"
#include "utils/graphics.h"
#include "utils/pycompat.h"

typedef struct {
    SprayConfig config;
    Fliers drops;
    FrameMemo **scenes;  // by starting colour: the scenes from it, by symbol and final colour
    size_t scenes_len;
    uint32_t *pending;
    size_t pending_len;
    int64_t volume;
} Spray;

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

static int parse_spray_position(const char *value, void *dst) {
    SprayPosition *p = dst;
    if (strcmp(value, "n") == 0) {
        *p = SPRAY_N;
    } else if (strcmp(value, "ne") == 0) {
        *p = SPRAY_NE;
    } else if (strcmp(value, "e") == 0) {
        *p = SPRAY_E;
    } else if (strcmp(value, "se") == 0) {
        *p = SPRAY_SE;
    } else if (strcmp(value, "s") == 0) {
        *p = SPRAY_S;
    } else if (strcmp(value, "sw") == 0) {
        *p = SPRAY_SW;
    } else if (strcmp(value, "w") == 0) {
        *p = SPRAY_W;
    } else if (strcmp(value, "nw") == 0) {
        *p = SPRAY_NW;
    } else if (strcmp(value, "center") == 0) {
        *p = SPRAY_CENTER;
    } else {
        return -1;
    }
    return 0;
}

void spray_config_defaults(void *cfg_ptr) {
    SprayConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    cfg->spray_position = SPRAY_E;
    cfg->spray_volume = 0.005;
    cfg->movement_speed_range.start = 0.6;
    cfg->movement_speed_range.end = 1.4;
    easing_parse("out_expo", &cfg->movement_easing);
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "FFFFFF");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void spray_free_config(void *cfg_ptr) {
    SprayConfig *cfg = cfg_ptr;
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static ColorPair spray_final_colors(EngineCtx *ctx, CoordColorMap *mapping, bool dynamic, CharId id) {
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

static Coord spray_origin(const Canvas *canvas, SprayPosition position) {
    switch (position) {
        case SPRAY_CENTER:
            return canvas->center;
        case SPRAY_N:
            return coord_new(py_floor_div(canvas->right, 2), canvas->top);
        case SPRAY_NW:
            return coord_new(canvas->left, canvas->top);
        case SPRAY_W:
            return coord_new(canvas->left, py_floor_div(canvas->top, 2));
        case SPRAY_SW:
            return coord_new(canvas->left, canvas->bottom);
        case SPRAY_S:
            return coord_new(py_floor_div(canvas->right, 2), canvas->bottom);
        case SPRAY_SE:
            return coord_new(canvas->right - 1, canvas->bottom);
        case SPRAY_E:
            return coord_new(canvas->right - 1, py_floor_div(canvas->top, 2));
        case SPRAY_NE:
        default:
            return coord_new(canvas->right - 1, canvas->top);
    }
}

// The character's scene, from a random colour of the final gradient to its own.
// Frames depend only on the two colours and the symbol unless the input's
// colours come into it.
static int spray_scene(Spray *st, EngineCtx *ctx, const Gradient *final_gradient, CoordColorMap *mapping, CharId id,
                       FrameRun *out) {
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    ExistingColorHandling handling = ctx->terminal.config.existing_color_handling;
    bool dynamic = handling == EXISTING_COLOR_DYNAMIC;
    bool shared = !dynamic && !(handling == EXISTING_COLOR_ALWAYS && ch->uses_input_preexisting_colors);
    ColorPair final_colors = spray_final_colors(ctx, mapping, dynamic, id);
    size_t start = dynamic ? 0 : rng_choice_index(&ctx->rng, final_gradient->len);
    if (shared) {
        const FrameRun *known = framemo_get_run(st->scenes[start], ch->input_symbol, final_colors.fg);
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
    if (dynamic) {
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        vp.colors = final_colors;
        rc = scene_add_frame(scene, ch->input_symbol, 7 * 20, &vp);
    } else {
        Color stops[2] = {final_gradient->spectrum[start], final_colors.fg};
        const char *symbols[1] = {ch->input_symbol};
        Gradient gradient;
        if (gradient_with_steps(stops, 2, 7, false, &gradient) != 0) return -1;
        rc = scene_apply_gradient_to_symbols(scene, symbols, 1, 20, &gradient, NULL);
        gradient_free(&gradient);
    }
    if (rc == 0 && shared) rc = framemo_put(st->scenes[start], ch->input_symbol, final_colors.fg, scene);
    *out = scene_frame_run(scene);
    return rc;
}

static int spray_build(Effect *self, EngineCtx *ctx) {
    Spray *st = self->state;
    SprayConfig *cfg = &st->config;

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

    size_t n = 0;
    CharId *characters = terminal_get_characters(&ctx->terminal, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);
    st->pending = malloc((n + 1) * sizeof(uint32_t));
    st->scenes = calloc(final_gradient.len + 1, sizeof(FrameMemo *));
    int rc = characters && st->pending && st->scenes ? 0 : -1;
    for (size_t i = 0; i < final_gradient.len && rc == 0; i++) {
        st->scenes[i] = framemo_new();
        st->scenes_len = i + 1;
        if (!st->scenes[i]) rc = -1;
    }
    if (rc == 0) {
        rc = fliers_init(&st->drops, &ctx->terminal, n, cfg->movement_easing, FLIER_SCENE_AT_LAUNCH, true);
    }
    Coord origin = spray_origin(&ctx->terminal.canvas, cfg->spray_position);
    for (size_t i = 0; i < n && rc == 0; i++) {
        double speed = rng_uniform(&ctx->rng, cfg->movement_speed_range.start, cfg->movement_speed_range.end);
        FrameRun scene;
        rc = spray_scene(st, ctx, &final_gradient, &mapping, characters[i], &scene);
        if (rc == 0) {
            rc = fliers_add(&st->drops, characters[i], origin, speed,
                            ctx->terminal.arena.items[characters[i]].animation.current_visual, scene);
        }
        st->pending[i] = (uint32_t)i;
    }
    if (rc == 0) {
        st->pending_len = n;
        rng_shuffle(&ctx->rng, st->pending, n, sizeof(uint32_t));
        int64_t volume = (int64_t)((double)n * cfg->spray_volume);
        st->volume = volume < 1 ? 1 : volume;
    }

    free(characters);
    coordcolormap_free(&mapping);
    gradient_free(&final_gradient);
    return rc;
}

static const char *spray_next_frame(Effect *self, EngineCtx *ctx) {
    Spray *st = self->state;
    if (st->pending_len == 0 && !fliers_busy(&st->drops)) {
        return NULL;
    }
    if (st->pending_len > 0) {
        int64_t count = rng_randint(&ctx->rng, 1, st->volume);
        for (int64_t i = 0; i < count && st->pending_len > 0; i++) {
            fliers_launch(&st->drops, st->pending[--st->pending_len]);
        }
    }
    fliers_tick(&st->drops);
    return engine_frame(ctx);
}

static void spray_destroy(Effect *self) {
    Spray *st = self->state;
    if (!st) {
        return;
    }
    fliers_free(&st->drops);
    for (size_t i = 0; i < st->scenes_len; i++) {
        framemo_free(st->scenes[i]);
    }
    free(st->scenes);
    free(st->pending);
    free(st);
    free(self);
}

static const EffectOps SPRAY_OPS = {spray_build, spray_next_frame, spray_destroy, NULL};

Effect *spray_make(const void *cfg) {
    Spray *st = calloc(1, sizeof(Spray));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const SprayConfig *)cfg;
    effect->ops = &SPRAY_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec spray_specs[] = {
    {"spray-position", 0, EF_CUSTOM, offsetof(SprayConfig, spray_position), parse_spray_position},
    EF_SPEC("spray-volume", 0, EF_RATIO_POS, offsetof(SprayConfig, spray_volume)),
    EF_SPEC("movement-speed-range", 0, EF_FLOAT_RANGE, offsetof(SprayConfig, movement_speed_range)),
    EF_SPEC("movement-easing", 0, EF_EASING, offsetof(SprayConfig, movement_easing)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(SprayConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(SprayConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(SprayConfig, final_gradient_direction)),
};

const EffectEntry spray_entry = {
    "spray",
    spray_specs,
    sizeof(spray_specs) / sizeof(spray_specs[0]),
    sizeof(SprayConfig),
    spray_config_defaults,
    spray_free_config,
    spray_make,
};
