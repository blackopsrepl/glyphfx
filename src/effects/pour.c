#include "effects/pour.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/fliers.h"
#include "engine/terminal.h"
#include "utils/graphics.h"

typedef struct {
    PourConfig config;
    Fliers drops;       // one line of text after another
    FrameMemo *scenes;  // by symbol and final colour
    size_t *line_ends;
    size_t lines_len;
    size_t lines_head;  // lines taken up
    size_t poured;      // drops of the line in hand
    int64_t gap;
} Pour;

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

static int parse_pour_direction(const char *value, void *dst) {
    PourDirection *d = dst;
    if (strcmp(value, "up") == 0) {
        *d = POUR_UP;
    } else if (strcmp(value, "down") == 0) {
        *d = POUR_DOWN;
    } else if (strcmp(value, "left") == 0) {
        *d = POUR_LEFT;
    } else if (strcmp(value, "right") == 0) {
        *d = POUR_RIGHT;
    } else {
        return -1;
    }
    return 0;
}

void pour_config_defaults(void *cfg_ptr) {
    PourConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    cfg->pour_direction = POUR_DOWN;
    cfg->pour_speed = 2;
    cfg->movement_speed_range.start = 0.4;
    cfg->movement_speed_range.end = 0.6;
    cfg->gap = 1;
    color_from_hex("ffffff", &cfg->starting_color);
    push_color_default(&cfg->final_gradient_stops, "8A008A");
    push_color_default(&cfg->final_gradient_stops, "00D1FF");
    push_color_default(&cfg->final_gradient_stops, "FFFFFF");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_frames = 6;
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
    easing_parse("in_quad", &cfg->movement_easing);
}

void pour_free_config(void *cfg_ptr) {
    PourConfig *cfg = cfg_ptr;
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

// The character's gradient from the starting colour to its own. Frames depend
// only on the symbol and its final colour unless the input's colours come into it.
static int pour_scene(Pour *st, EngineCtx *ctx, const CoordColorMap *mapping, CharId id, FrameRun *out) {
    const PourConfig *cfg = &st->config;
    EffectCharacter *ch = &ctx->terminal.arena.items[id];
    ExistingColorHandling handling = ctx->terminal.config.existing_color_handling;
    bool dynamic = handling == EXISTING_COLOR_DYNAMIC;
    bool shared = !dynamic && !(handling == EXISTING_COLOR_ALWAYS && ch->uses_input_preexisting_colors);
    ColorPair final_colors;
    memset(&final_colors, 0, sizeof(final_colors));
    if (dynamic) {
        final_colors.has_fg = ch->animation.has_input_fg;
        final_colors.fg = ch->animation.input_fg_color;
        final_colors.has_bg = ch->animation.has_input_bg;
        final_colors.bg = ch->animation.input_bg_color;
    } else {
        const Color *cc = coordcolormap_get(mapping, ch->input_coord);
        final_colors.has_fg = true;
        if (cc) {
            final_colors.fg = *cc;
        }
    }
    if (shared) {
        const FrameRun *known = framemo_get_run(st->scenes, ch->input_symbol, final_colors.fg);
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
        const int64_t ten = 10;
        const int64_t *steps = dynamic ? &ten : cfg->final_gradient_steps.items;
        size_t n_steps = dynamic ? 1 : cfg->final_gradient_steps.len;
        Color fg_stops[2] = {cfg->starting_color, final_colors.fg};
        Color bg_stops[2] = {cfg->starting_color, final_colors.bg};
        Gradient fg = {NULL, 0};
        Gradient bg = {NULL, 0};
        const char *symbols[1] = {ch->input_symbol};
        if ((final_colors.has_fg && gradient_new(fg_stops, 2, steps, n_steps, false, false, &fg) != 0) ||
            (final_colors.has_bg && gradient_new(bg_stops, 2, steps, n_steps, false, false, &bg) != 0) ||
            scene_apply_gradient_to_symbols(scene, symbols, 1, cfg->final_gradient_frames,
                                            final_colors.has_fg ? &fg : NULL, final_colors.has_bg ? &bg : NULL) != 0) {
            rc = -1;
        }
        gradient_free(&fg);
        gradient_free(&bg);
    } else {
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        rc = scene_add_frame(scene, ch->input_symbol, cfg->final_gradient_frames, &vp);
    }
    if (rc == 0 && shared) rc = framemo_put(st->scenes, ch->input_symbol, final_colors.fg, scene);
    *out = scene_frame_run(scene);
    return rc;
}

static Coord pour_start(const Canvas *canvas, PourDirection direction, Coord input_coord) {
    switch (direction) {
        case POUR_DOWN:
            return coord_new(input_coord.column, canvas->top);
        case POUR_UP:
            return coord_new(input_coord.column, canvas->bottom);
        case POUR_LEFT:
            return coord_new(canvas->right, input_coord.row);
        case POUR_RIGHT:
        default:
            return coord_new(canvas->left, input_coord.row);
    }
}

static int pour_build(Effect *self, EngineCtx *ctx) {
    Pour *st = self->state;
    PourConfig *cfg = &st->config;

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

    CharacterGroup grouping;
    switch (cfg->pour_direction) {
        case POUR_DOWN:
            grouping = CG_ROW_BOTTOM_TO_TOP;
            break;
        case POUR_UP:
            grouping = CG_ROW_TOP_TO_BOTTOM;
            break;
        case POUR_LEFT:
            grouping = CG_COLUMN_LEFT_TO_RIGHT;
            break;
        case POUR_RIGHT:
        default:
            grouping = CG_COLUMN_RIGHT_TO_LEFT;
            break;
    }
    CharIdGrouping lines = terminal_get_characters_grouped(&ctx->terminal, character_filter_default(), grouping);
    size_t n = 0;
    for (size_t i = 0; i < lines.len; i++) n += lines.buckets[i].len;
    st->line_ends = malloc((lines.len + 1) * sizeof(size_t));
    st->scenes = framemo_new();
    int rc = st->line_ends && st->scenes ? 0 : -1;
    if (rc == 0) {
        rc = fliers_init(&st->drops, &ctx->terminal, n, cfg->movement_easing, FLIER_SCENE_AT_LAUNCH, false);
    }
    for (size_t i = 0; i < lines.len && rc == 0; i++) {
        const CharIdBucket *line = &lines.buckets[i];
        for (size_t k = 0; k < line->len && rc == 0; k++) {
            CharId id = line->items[k];
            const EffectCharacter *ch = &ctx->terminal.arena.items[id];
            Coord start = pour_start(&ctx->terminal.canvas, cfg->pour_direction, ch->input_coord);
            double speed =
                rng_uniform(&ctx->rng, cfg->movement_speed_range.start, cfg->movement_speed_range.end);
            FrameRun scene;
            rc = pour_scene(st, ctx, &mapping, id, &scene);
            if (rc == 0) rc = fliers_add(&st->drops, id, start, speed, ch->animation.current_visual, scene);
        }
        st->line_ends[st->lines_len++] = st->drops.len;
    }

    charidgrouping_free(&lines);
    coordcolormap_free(&mapping);
    gradient_free(&final_gradient);
    return rc;
}

static const char *pour_next_frame(Effect *self, EngineCtx *ctx) {
    Pour *st = self->state;
    size_t first = st->lines_head > 1 ? st->line_ends[st->lines_head - 2] : 0;
    size_t end = st->lines_head ? st->line_ends[st->lines_head - 1] : 0;
    if (first + st->poured == end) {
        if (st->lines_head < st->lines_len) {
            first = end;
            end = st->line_ends[st->lines_head++];
            st->poured = 0;
        } else if (!fliers_busy(&st->drops)) {
            return NULL;
        }
    }
    if (first + st->poured < end) {
        if (st->gap == 0) {
            // Every other line pours from its far end.
            bool reverse = st->lines_head % 2 == 0;
            for (int64_t i = 0; i < st->config.pour_speed && first + st->poured < end; i++) {
                fliers_launch(&st->drops, reverse ? end - 1 - st->poured : first + st->poured);
                st->poured++;
            }
            st->gap = st->config.gap;
        } else {
            st->gap -= 1;
        }
    }
    fliers_tick(&st->drops);
    return engine_frame(ctx);
}

static void pour_destroy(Effect *self) {
    Pour *st = self->state;
    if (!st) {
        return;
    }
    fliers_free(&st->drops);
    framemo_free(st->scenes);
    free(st->line_ends);
    free(st);
    free(self);
}

static const EffectOps POUR_OPS = {pour_build, pour_next_frame, pour_destroy, NULL};

Effect *pour_make(const void *cfg) {
    Pour *st = calloc(1, sizeof(Pour));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const PourConfig *)cfg;
    effect->ops = &POUR_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec pour_specs[] = {
    {"pour-direction", 0, EF_CUSTOM, offsetof(PourConfig, pour_direction), parse_pour_direction},
    EF_SPEC("pour-speed", 0, EF_POS_INT, offsetof(PourConfig, pour_speed)),
    EF_SPEC("movement-speed-range", 0, EF_FLOAT_RANGE, offsetof(PourConfig, movement_speed_range)),
    EF_SPEC("gap", 0, EF_NONNEG_INT, offsetof(PourConfig, gap)),
    EF_SPEC("starting-color", 0, EF_COLOR, offsetof(PourConfig, starting_color)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(PourConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(PourConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-frames", 0, EF_INT, offsetof(PourConfig, final_gradient_frames)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(PourConfig, final_gradient_direction)),
    EF_SPEC("movement-easing", 0, EF_EASING, offsetof(PourConfig, movement_easing)),
};

const EffectEntry pour_entry = {
    "pour",
    pour_specs,
    sizeof(pour_specs) / sizeof(pour_specs[0]),
    sizeof(PourConfig),
    pour_config_defaults,
    pour_free_config,
    pour_make,
};
