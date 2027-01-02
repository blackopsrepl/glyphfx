#include "effects/colorshift.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/terminal.h"
#include "utils/geometry.h"
#include "utils/graphics.h"
#include "utils/strtab.h"

typedef struct {
    size_t at;                // the cell in the frame
    const VisualHandle *run;  // the spectrum from this cell's own shift on
    const VisualHandle *final;
} ShiftCell;

typedef struct {
    ColorShiftConfig config;
    // Every character plays the same number of looks with the same timing, so
    // one clock drives them all and a change repaints whole rows.
    bool shared;
    ShiftCell *cells;
    size_t cells_len;
    VisualHandle **runs;   // by symbol: the spectrum twice, so every shift is one span
    size_t runs_len;
    VisualHandle *finals;
    VisualHandle *frame;
    size_t run_len;
    size_t final_len;
    size_t step;           // the look playing
    size_t painted;        // 1 + the look on the screen, counting on into the final ones
    int64_t ticks;         // ticks it has shown
    int64_t cycle;
    bool in_final;
    bool over;
    // Dense CharId -> final gradient color (reference HashMap; key reads only).
    Color *final_colors;
    size_t final_colors_len;
    // Dense CharId -> loop count (reference HashMap; key reads only).
    int64_t *loop_tracker;
    bool *loop_tracker_present;
    size_t loop_tracker_len;
} ColorShift;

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

void colorshift_config_defaults(void *cfg_ptr) {
    ColorShiftConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    const char *stops[7] = {"e81416", "ffa500", "faeb36", "79c314", "487de7", "4b369d", "70369d"};
    for (size_t i = 0; i < 7; i++) {
        push_color_default(&cfg->gradient_stops, stops[i]);
    }
    push_int_default(&cfg->gradient_steps, 12);
    cfg->gradient_frames = 2;
    cfg->no_travel = false;
    cfg->travel_direction = GRADIENT_RADIAL;
    cfg->reverse_travel_direction = false;
    cfg->no_loop = false;
    cfg->cycles = 3;
    cfg->skip_final_gradient = false;
    for (size_t i = 0; i < 7; i++) {
        push_color_default(&cfg->final_gradient_stops, stops[i]);
    }
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void colorshift_free_config(void *cfg_ptr) {
    ColorShiftConfig *cfg = cfg_ptr;
    free(cfg->gradient_stops.items);
    free(cfg->gradient_steps.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

// ColorShiftIterator.loop_tracker.
static void colorshift_callback(Effect *self, EngineCtx *ctx, CharId character, const EffectCallback *cb) {
    (void)cb;
    ColorShift *st = self->state;
    int64_t count = 0;
    if ((size_t)character < st->loop_tracker_len) {
        if (!st->loop_tracker_present[character]) {
            st->loop_tracker_present[character] = true;
            st->loop_tracker[character] = 0;
        }
        st->loop_tracker[character] += 1;
        count = st->loop_tracker[character];
    }
    if (st->config.cycles == 0 || count < st->config.cycles) {
        engine_activate_scene(ctx, self, character, "gradient");
    } else if (!st->config.skip_final_gradient) {
        engine_activate_scene(ctx, self, character, "final_gradient");
    }
}

// How far into the spectrum of `len` colours a character starts.
static int colorshift_shift(const EngineCtx *ctx, const ColorShiftConfig *cfg, size_t spectrum_len, Coord at,
                            size_t *shift) {
    const Canvas *canvas = &ctx->terminal.canvas;
    double direction_index;
    if (cfg->travel_direction == GRADIENT_HORIZONTAL) {
        direction_index = (double)at.column / (double)canvas->right;
    } else if (cfg->travel_direction == GRADIENT_VERTICAL) {
        direction_index = (double)at.row / (double)canvas->top;
    } else if (cfg->travel_direction == GRADIENT_DIAGONAL) {
        direction_index = (double)(at.row + at.column) / (double)(canvas->right + canvas->top);
    } else if (find_normalized_distance_from_center(canvas->text_bottom, canvas->text_top, canvas->text_left,
                                                    canvas->text_right, at, &direction_index) != 0) {
        return -1;
    }
    int64_t len = (int64_t)spectrum_len;
    int64_t distance = (int64_t)((double)spectrum_len * direction_index);
    if (cfg->reverse_travel_direction) {
        distance *= -1;
    }
    if (distance < 0) {
        *shift = len + distance < 0 ? 0 : (size_t)(len + distance);
    } else {
        *shift = distance < len ? (size_t)distance : (size_t)len;
    }
    return 0;
}

static VisualHandle colorshift_look(const Terminal *t, SymbolId symbol, const Color *fg) {
    ColorPair colors;
    memset(&colors, 0, sizeof(colors));
    colors.has_fg = true;
    colors.fg = *fg;
    return visual_make_appearance_symbol(symbol, &colors, false, t->config.no_color, t->config.xterm_colors);
}

// Resolves every look and takes the grid. Returns 1, with the grid untouched,
// when the characters have to play their own scenes after all.
static int colorshift_build_shared(ColorShift *st, EngineCtx *ctx, const CharId *characters, size_t n,
                                   const Gradient *gradient) {
    const ColorShiftConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;
    size_t len = gradient->len;
    if (t->config.existing_color_handling == EXISTING_COLOR_DYNAMIC || !len || len > (size_t)(INT64_MAX / 2) ||
        cfg->gradient_frames > INT64_MAX / (2 * (int64_t)len)) {
        return 1;
    }
    // A character's own input colours override the looks it is given.
    for (size_t i = 0; i < n && t->config.existing_color_handling == EXISTING_COLOR_ALWAYS; i++) {
        if (t->arena.items[characters[i]].uses_input_preexisting_colors) return 1;
    }
    st->run_len = len;
    st->runs_len = g_strtab_used + 1;
    st->runs = calloc(st->runs_len, sizeof(*st->runs));
    st->cells = malloc((n + 1) * sizeof(ShiftCell));
    if (!st->runs || !st->cells) return -1;
    for (size_t i = 0; i < n; i++) {
        const EffectCharacter *ch = &t->arena.items[characters[i]];
        SymbolId symbol = ch->animation.input_symbol;
        size_t shift = 0;
        if (!cfg->no_travel && colorshift_shift(ctx, cfg, len, ch->input_coord, &shift) != 0) return -1;
        VisualHandle *run = st->runs[symbol];
        if (!run) {
            run = malloc(2 * len * sizeof(VisualHandle));
            if (!run) return -1;
            st->runs[symbol] = run;
            for (size_t k = 0; k < len; k++) {
                run[k] = run[len + k] = colorshift_look(t, symbol, &gradient->spectrum[k]);
                if (!run[k]) return 1;
            }
        }
        Color stops[2] = {gradient->spectrum[(shift + len - 1) % len], st->final_colors[characters[i]]};
        Gradient final;
        if (gradient_with_steps(stops, 2, 8, false, &final) != 0) return -1;
        if (!st->finals) {
            st->final_len = final.len;
            st->finals = malloc(n * final.len * sizeof(VisualHandle));
            if (!st->finals) {
                gradient_free(&final);
                return -1;
            }
        }
        VisualHandle *looks = st->finals + i * st->final_len;
        bool resolved = true;
        for (size_t k = 0; k < final.len; k++) {
            looks[k] = colorshift_look(t, symbol, &final.spectrum[k]);
            resolved = resolved && looks[k];
        }
        gradient_free(&final);
        if (!resolved) return 1;  // the pool is full: a character then keeps its previous look
        size_t row;
        size_t column;
        if (terminal_cell_at(t, ch->input_coord, &row, &column)) {
            st->cells[st->cells_len++] = (ShiftCell){row * (size_t)t->visible_right + column, run + shift, looks};
        }
    }
    terminal_take_grid(t);
    st->frame = calloc(t->cache_width * t->cache_height + 1, sizeof(VisualHandle));
    if (!st->frame) return -1;
    st->shared = true;
    st->over = n == 0;
    return 0;
}

static const char *colorshift_next_shared(ColorShift *st, EngineCtx *ctx) {
    if (st->over) return NULL;
    const ColorShiftConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;
    size_t show = st->step;
    if (++st->ticks == cfg->gradient_frames) {
        st->ticks = 0;
        st->step++;
        if (st->in_final) {
            st->over = st->step == st->final_len;
        } else if (st->step == st->run_len) {
            // The next pass, or the final gradient, shows from this tick on.
            st->cycle++;
            bool again = cfg->cycles == 0 || st->cycle < cfg->cycles;
            st->in_final = !again && !cfg->skip_final_gradient;
            st->over = !again && cfg->skip_final_gradient;
            if (!st->over) show = st->step = 0;
        }
    }
    size_t look = 1 + show + (st->in_final ? st->run_len : 0);
    if (look != st->painted) {
        st->painted = look;
        VisualHandle *frame = st->frame;
        const ShiftCell *end = st->cells + st->cells_len;
        if (st->in_final) {
            for (const ShiftCell *c = st->cells; c < end; c++) frame[c->at] = c->final[show];
        } else {
            for (const ShiftCell *c = st->cells; c < end; c++) frame[c->at] = c->run[show];
        }
        for (size_t row = 0; row < t->cache_height; row++) {
            terminal_paint_row(t, row, frame + row * t->cache_width);
        }
    }
    return engine_frame(ctx);
}

static int colorshift_build(Effect *self, EngineCtx *ctx) {
    ColorShift *st = self->state;
    ColorShiftConfig *cfg = &st->config;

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

    size_t arena_len = ctx->terminal.arena.len;
    st->final_colors_len = arena_len;
    st->final_colors = calloc(arena_len ? arena_len : 1, sizeof(Color));
    for (size_t i = 0; i < n; i++) {
        CharId id = characters[i];
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        const Color *mapped = coordcolormap_get(&mapping, ch->input_coord);
        if ((size_t)id < st->final_colors_len) {
            if (mapped) {
                st->final_colors[id] = *mapped;
            }
        }
    }

    Gradient gradient;
    if (gradient_new(cfg->gradient_stops.items, cfg->gradient_stops.len, cfg->gradient_steps.items,
                     cfg->gradient_steps.len, false, !cfg->no_loop, &gradient) != 0) {
        free(characters);
        coordcolormap_free(&mapping);
        gradient_free(&final_gradient);
        return -1;
    }

    bool dynamic = ctx->terminal.config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    int shared = colorshift_build_shared(st, ctx, characters, n, &gradient);
    if (shared != 1) {
        free(characters);
        coordcolormap_free(&mapping);
        gradient_free(&gradient);
        gradient_free(&final_gradient);
        return shared;
    }

    st->loop_tracker_len = arena_len;
    st->loop_tracker = calloc(arena_len ? arena_len : 1, sizeof(int64_t));
    st->loop_tracker_present = calloc(arena_len ? arena_len : 1, sizeof(bool));

    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));

    FrameMemo *gradient_runs = framemo_new();
    Color run_key = {0};
    int rc = gradient_runs ? 0 : -1;
    for (size_t i = 0; i < n && rc == 0; i++) {
        CharId id = characters[i];
        terminal_set_character_visibility(&ctx->terminal, id, true);
        EffectCharacter *ch = &ctx->terminal.arena.items[id];
        bool has_input_fg = ch->animation.has_input_fg;
        Color input_fg = ch->animation.input_fg_color;
        bool has_input_bg = ch->animation.has_input_bg;
        Color input_bg = ch->animation.input_bg_color;
        Coord input_coord = ch->input_coord;
        bool uses_pre = ch->uses_input_preexisting_colors;
        const char *input_symbol = ch->input_symbol;

        size_t shift = 0;
        size_t colors_len = gradient.len;
        if (!cfg->no_travel) {
            if (colorshift_shift(ctx, cfg, gradient.len, input_coord, &shift) != 0) {
                rc = -1;
                break;
            }
        }

        ch = &ctx->terminal.arena.items[id];
        animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, "gradient", uses_pre);
        Scene *gradient_scene = (Scene *)om_get(&ch->animation.scenes, "gradient");
        if (!gradient_scene) {
            rc = -1;
            break;
        }
        bool shareable = !gradient_scene->cold->has_preexisting_colors &&
                         !gradient_scene->cold->preexisting_bold && colors_len > 0 &&
                         colors_len <= (size_t)(INT64_MAX / 2) &&
                         cfg->gradient_frames <= INT64_MAX / (2 * (int64_t)colors_len);
        const FrameRun *run = shareable ? framemo_get_run(gradient_runs, input_symbol, run_key) : NULL;
        if (!run) {
            VisualParams vp = {0};
            vp.has_colors = true;
            vp.colors.has_fg = true;
            for (size_t j = 0; j < colors_len; j++) {
                // Shared runs are canonical; each character selects its own
                // rotation below. Input-specific styles keep their own frames.
                size_t at = shareable ? j : (shift + j) % colors_len;
                vp.colors.fg = gradient.spectrum[at];
                if (scene_add_frame(gradient_scene, input_symbol, cfg->gradient_frames, &vp) != 0) {
                    rc = -1;
                    break;
                }
            }
            if (rc == 0 && shareable) {
                // Two copies contain every rotation as one contiguous window.
                // The memo captures the immutable span before this scene narrows
                // to its own window and starts independent playback.
                if (scene_append_frames(gradient_scene, gradient_scene) != 0 ||
                    framemo_put(gradient_runs, input_symbol, run_key, gradient_scene) != 0) {
                    rc = -1;
                } else {
                    run = framemo_get_run(gradient_runs, input_symbol, run_key);
                }
            }
        }
        if (rc == 0 && run) {
            FrameRun rotated;
            if (frame_run_slice(*run, shift, colors_len, &rotated) != 0 ||
                scene_set_frame_run(gradient_scene, rotated) != 0) rc = -1;
        }
        if (rc != 0) {
            break;
        }

        ch = &ctx->terminal.arena.items[id];
        animation_new_scene(&ch->animation, false, false, SYNC_DISTANCE, false, no_ease, "final_gradient", uses_pre);
        Color last_color = gradient.spectrum[(shift + colors_len - 1) % colors_len];

        if (dynamic) {
            Gradient fg_grad;
            Gradient bg_grad;
            bool has_fg_grad = false;
            bool has_bg_grad = false;
            if (has_input_fg) {
                Color stops[2] = {last_color, input_fg};
                if (gradient_with_steps(stops, 2, 8, false, &fg_grad) == 0) {
                    has_fg_grad = true;
                } else {
                    rc = -1;
                }
            }
            if (rc == 0 && has_input_bg) {
                Color stops[2] = {last_color, input_bg};
                if (gradient_with_steps(stops, 2, 8, false, &bg_grad) == 0) {
                    has_bg_grad = true;
                } else {
                    rc = -1;
                }
            }
            if (rc == 0) {
                Scene *scene =
                    (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "final_gradient");
                if (has_fg_grad || has_bg_grad) {
                    const char *symbols[1] = {input_symbol};
                    if (scene_apply_gradient_to_symbols(scene, symbols, 1, cfg->gradient_frames,
                                                        has_fg_grad ? &fg_grad : NULL,
                                                        has_bg_grad ? &bg_grad : NULL) != 0) {
                        rc = -1;
                    }
                } else {
                    VisualParams vp;
                    memset(&vp, 0, sizeof(vp));
                    vp.has_colors = true;
                    if (scene_add_frame(scene, input_symbol, cfg->gradient_frames, &vp) != 0) {
                        rc = -1;
                    }
                }
            }
            if (has_fg_grad) {
                gradient_free(&fg_grad);
            }
            if (has_bg_grad) {
                gradient_free(&bg_grad);
            }
        } else {
            Color final_color = st->final_colors[id];
            Color stops[2] = {last_color, final_color};
            Gradient final_scene_gradient;
            if (gradient_with_steps(stops, 2, 8, false, &final_scene_gradient) != 0) {
                rc = -1;
            } else {
                Scene *scene =
                    (Scene *)om_get(&ctx->terminal.arena.items[id].animation.scenes, "final_gradient");
                for (size_t j = 0; j < final_scene_gradient.len; j++) {
                    VisualParams vp;
                    memset(&vp, 0, sizeof(vp));
                    vp.has_colors = true;
                    vp.colors.has_fg = true;
                    vp.colors.fg = final_scene_gradient.spectrum[j];
                    if (scene_add_frame(scene, input_symbol, cfg->gradient_frames, &vp) != 0) {
                        rc = -1;
                        break;
                    }
                }
                gradient_free(&final_scene_gradient);
            }
        }
        if (rc != 0) {
            break;
        }

        engine_activate_scene(ctx, self, id, "gradient");
        ac_insert(&ctx->active_characters, id);

        CallerKey caller;
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_SCENE;
        caller.id = "gradient";
        EventAction callback_action;
        memset(&callback_action, 0, sizeof(callback_action));
        callback_action.kind = ACTION_CALLBACK;
        callback_action.cb.id = 0;
        if (engine_register_event(ctx, id, EVENT_SCENE_COMPLETE, &caller, &callback_action) != 0) {
            rc = -1;
            break;
        }
    }

    framemo_free(gradient_runs);
    free(characters);
    coordcolormap_free(&mapping);
    gradient_free(&gradient);
    gradient_free(&final_gradient);
    return rc;
}

static const char *colorshift_next_frame(Effect *self, EngineCtx *ctx) {
    ColorShift *st = self->state;
    if (st->shared) {
        return colorshift_next_shared(st, ctx);
    }
    if (!ac_is_empty(&ctx->active_characters)) {
        engine_update(ctx, self);
        return engine_frame(ctx);
    }
    return NULL;
}

static void colorshift_destroy(Effect *self) {
    ColorShift *st = self->state;
    if (!st) {
        return;
    }
    for (size_t i = 0; i < st->runs_len && st->runs; i++) {
        free(st->runs[i]);
    }
    free(st->runs);
    free(st->cells);
    free(st->finals);
    free(st->frame);
    free(st->final_colors);
    free(st->loop_tracker);
    free(st->loop_tracker_present);
    free(st);
    free(self);
}

static const EffectOps COLORSHIFT_OPS = {colorshift_build, colorshift_next_frame, colorshift_destroy,
                                         colorshift_callback};

Effect *colorshift_make(const void *cfg) {
    ColorShift *st = calloc(1, sizeof(ColorShift));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const ColorShiftConfig *)cfg;
    effect->ops = &COLORSHIFT_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec colorshift_specs[] = {
    EF_SPEC("gradient-stops", 0, EF_COLOR_LIST, offsetof(ColorShiftConfig, gradient_stops)),
    EF_SPEC("gradient-steps", 0, EF_INT_LIST, offsetof(ColorShiftConfig, gradient_steps)),
    EF_SPEC("gradient-frames", 0, EF_POS_INT, offsetof(ColorShiftConfig, gradient_frames)),
    EF_SPEC("no-travel", 0, EF_FLAG, offsetof(ColorShiftConfig, no_travel)),
    EF_SPEC("travel-direction", 0, EF_DIRECTION, offsetof(ColorShiftConfig, travel_direction)),
    EF_SPEC("reverse-travel-direction", 0, EF_FLAG, offsetof(ColorShiftConfig, reverse_travel_direction)),
    EF_SPEC("no-loop", 0, EF_FLAG, offsetof(ColorShiftConfig, no_loop)),
    EF_SPEC("cycles", 0, EF_POS_INT, offsetof(ColorShiftConfig, cycles)),
    EF_SPEC("skip-final-gradient", 0, EF_FLAG, offsetof(ColorShiftConfig, skip_final_gradient)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(ColorShiftConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(ColorShiftConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(ColorShiftConfig, final_gradient_direction)),
};

const EffectEntry colorshift_entry = {
    "colorshift",
    colorshift_specs,
    sizeof(colorshift_specs) / sizeof(colorshift_specs[0]),
    sizeof(ColorShiftConfig),
    colorshift_config_defaults,
    colorshift_free_config,
    colorshift_make,
};
