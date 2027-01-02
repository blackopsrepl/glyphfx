#include "effects/print.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/looks.h"
#include "engine/motion.h"
#include "engine/terminal.h"
#include "utils/graphics.h"

// Only the returning print head runs in the engine. A typed character plays a
// scene whose looks are painted by age, and a row is kept as an image that moves
// up whole.
typedef struct {
    const Frame *frames;
    uint32_t frames_len;
    uint32_t row;      // 0 is typed first
    int32_t column;    // on the canvas
    bool is_fill;
} PrintChar;

typedef struct {
    size_t first, end;  // its characters
} PrintRow;

typedef struct {
    PrintConfig config;
    PrintChar *chars;
    PrintRow *rows;
    size_t rows_len;
    size_t current;       // the row being typed
    size_t next;          // its next character
    size_t *typed;        // characters in the order they were typed
    size_t typed_len;
    size_t typed_by[32];  // characters typed by the end of a frame, by frame number
    uint64_t frame;
    uint64_t busy_until;  // the last frame a typed character's scene plays in
    VisualHandle *images;  // a screen row per row, as if it were fully visible
    CharId typing_head;
    bool head_drawn;
    size_t head_row, head_column;
    bool typing;
    int64_t last_column;
    LookRuns runs;
} Print;

#define HEAD_TICKS 3   // of every look of a typed character
#define HEAD_LOOKS 10  // more than any has; the last ages must fit typed_by

#define SET_INVISIBLE_CALLBACK 0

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

void print_config_defaults(void *cfg_ptr) {
    PrintConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    cfg->print_head_return_speed = 1.5;
    cfg->print_speed = 2;
    easing_parse("in_out_quad", &cfg->print_head_easing);
    push_color_default(&cfg->final_gradient_stops, "02b8bd");
    push_color_default(&cfg->final_gradient_stops, "c1f0e3");
    push_color_default(&cfg->final_gradient_stops, "00ffa0");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_DIAGONAL;
}

void print_free_config(void *cfg_ptr) {
    PrintConfig *cfg = cfg_ptr;
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

static int fill_typed(Scene *scene, const char *symbol, const ColorPair *colors, void *arg) {
    (void)arg;
    const char *symbols[5] = {"█", "▓", "▒", "░", symbol};
    Color white;
    color_from_hex("ffffff", &white);
    if (colors->has_fg || colors->has_bg) {
        return look_fade(scene, symbols, 5, HEAD_TICKS, white, colors, 5);
    }
    ColorPair plain;
    memset(&plain, 0, sizeof(plain));
    plain.has_fg = true;
    plain.fg = white;
    if (look_fade(scene, symbols, 4, HEAD_TICKS, white, &plain, 4) != 0) return -1;
    VisualParams vp;
    memset(&vp, 0, sizeof(vp));
    vp.has_colors = true;
    return scene_add_frame(scene, symbol, HEAD_TICKS, &vp);
}

// The characters a row types: up to its last input character, or a single
// space for an empty row.
static int print_make_row(Print *st, EngineCtx *ctx, const CoordColorMap *mapping, int64_t row, size_t *used) {
    Terminal *t = &ctx->terminal;
    bool dynamic = t->config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    bool all_spaces = true;
    int64_t end = t->canvas.left;
    for (int64_t column = t->canvas.left; column <= t->canvas.right; column++) {
        CharId id = terminal_get_character_by_input_coord(t, coord_new(column, row));
        if (id == CHAR_ID_NONE) continue;
        const EffectCharacter *ch = &t->arena.items[id];
        if (strcmp(ch->input_symbol, " ") != 0) all_spaces = false;
        if (!ch->is_fill_character) end = column;
    }
    if (all_spaces) end = t->canvas.left;
    size_t at = st->rows_len;
    st->rows[at].first = *used;
    for (int64_t column = t->canvas.left; column <= end; column++) {
        CharId id = terminal_get_character_by_input_coord(t, coord_new(column, row));
        if (id == CHAR_ID_NONE) continue;
        EffectCharacter *ch = &t->arena.items[id];
        ColorPair colors;
        memset(&colors, 0, sizeof(colors));
        if (dynamic) {
            colors.has_fg = ch->animation.has_input_fg;
            colors.fg = ch->animation.input_fg_color;
            colors.has_bg = ch->animation.has_input_bg;
            colors.bg = ch->animation.input_bg_color;
        } else {
            const Color *mapped = coordcolormap_get(mapping, ch->input_coord);
            colors.has_fg = true;
            if (mapped) {
                colors.fg = *mapped;
            } else {
                color_from_hex("ffffff", &colors.fg);
            }
        }
        FrameRun run;
        if (look_runs_get(&st->runs, ch, &colors, fill_typed, NULL, &run) != 0) return -1;
        PrintChar *out = &st->chars[(*used)++];
        out->frames = run.frames;
        out->frames_len = (uint32_t)(run.len < HEAD_LOOKS ? run.len : HEAD_LOOKS);
        out->row = (uint32_t)at;
        out->column = (int32_t)column;
        out->is_fill = ch->is_fill_character;
    }
    st->rows[at].end = *used;
    if (*used > st->rows[at].first) st->rows_len++;
    return 0;
}

static int print_build(Effect *self, EngineCtx *ctx) {
    Print *st = self->state;
    PrintConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;

    st->typing_head = terminal_add_character(t, "█", coord_new(1, 1));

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

    size_t height = (size_t)t->canvas.top;
    size_t cells = height * (size_t)t->canvas.right;
    terminal_take_grid(t);
    st->chars = malloc((cells + 1) * sizeof(PrintChar));
    st->typed = malloc((cells + 1) * sizeof(size_t));
    st->rows = calloc(height + 1, sizeof(PrintRow));
    st->images = calloc(height * t->cache_width + 1, sizeof(VisualHandle));
    int rc = st->chars && st->typed && st->rows && st->images ? 0 : -1;
    size_t used = 0;
    for (int64_t row = t->canvas.top; row >= t->canvas.bottom && rc == 0; row--) {
        rc = print_make_row(st, ctx, &mapping, row, &used);
    }
    coordcolormap_free(&mapping);
    gradient_free(&final_gradient);
    st->typing = true;
    return rc;
}

static bool row_all_fill(const Print *st, const PrintRow *row) {
    for (size_t i = row->first; i < row->end; i++) {
        if (!st->chars[i].is_fill) return false;
    }
    return true;
}

// Between two rows with text only the text is typed, not the space around it.
static void row_trim(Print *st, PrintRow *row, int64_t text_right) {
    while (st->chars[row->first].is_fill) row->first++;
    while (row->end > row->first && st->chars[row->end - 1].column > text_right) row->end--;
}

static void start_carriage_return(Print *st, Effect *self, EngineCtx *ctx, int64_t target_column) {
    const PrintConfig *cfg = &st->config;
    EffectCharacter *head = &ctx->terminal.arena.items[st->typing_head];
    motion_set_coordinate(&head->motion, coord_new(st->last_column, 1));
    terminal_set_character_visibility(&ctx->terminal, st->typing_head, true);
    motion_clear_paths(&head->motion);
    if (motion_new_path(&head->motion, cfg->print_head_return_speed, true, cfg->print_head_easing, false, 0, 0,
                        false, "carriage_return_path", NULL) == 0) {
        Path *p = (Path *)om_get(&head->motion.paths, "carriage_return_path");
        Waypoint wp;
        memset(&wp, 0, sizeof(wp));
        (void)path_new_waypoint(p, coord_new(target_column, 1), NULL, 0, "", &wp);
        waypoint_free(&wp);
    }
    engine_activate_path(ctx, self, st->typing_head, "carriage_return_path");
    if (st->current == 1) {
        CallerKey caller;
        memset(&caller, 0, sizeof(caller));
        caller.kind = CALLER_PATH;
        caller.id = "carriage_return_path";
        EventAction action;
        memset(&action, 0, sizeof(action));
        action.kind = ACTION_CALLBACK;
        action.cb.id = SET_INVISIBLE_CALLBACK;
        (void)engine_register_event(ctx, st->typing_head, EVENT_PATH_COMPLETE, &caller, &action);
    }
    ac_insert(&ctx->active_characters, st->typing_head);
}

// Draws the rows typed so far, the current one on the canvas's bottom row.
static void paint_rows(const Print *st, Terminal *t) {
    for (size_t r = 0; r <= st->current; r++) {
        int64_t y = 1 + (int64_t)(st->current - r) + t->canvas_row_offset;
        if (y < t->visible_bottom || y > t->visible_top) continue;
        terminal_paint_row(t, (size_t)(y - 1), st->images + r * t->cache_width);
    }
}

// The looks that change this frame: a character shows its k-th from k * 3
// frames after it was typed.
static void paint_typed(Print *st, Terminal *t) {
    for (size_t k = 0; k < HEAD_LOOKS && k * HEAD_TICKS < st->frame; k++) {
        uint64_t started = st->frame - k * HEAD_TICKS;
        for (size_t i = st->typed_by[(started - 1) % 32]; i < st->typed_by[started % 32]; i++) {
            const PrintChar *ch = &st->chars[st->typed[i]];
            if (k >= ch->frames_len) continue;
            int64_t x = ch->column + t->canvas_column_offset;
            if (x < t->visible_left || x > t->visible_right) continue;
            size_t column = (size_t)(x - 1);
            VisualHandle look = ch->frames[k].visual;
            st->images[ch->row * t->cache_width + column] = look;
            int64_t y = 1 + (int64_t)(st->current - ch->row) + t->canvas_row_offset;
            if (y < t->visible_bottom || y > t->visible_top) continue;
            terminal_paint(t, (size_t)(y - 1), column, look);
        }
    }
}

static void paint_head(Print *st, Terminal *t) {
    const EffectCharacter *head = &t->arena.items[st->typing_head];
    size_t row;
    size_t column;
    if (st->head_drawn) {
        terminal_paint(t, st->head_row, st->head_column, st->images[st->current * t->cache_width + st->head_column]);
    }
    st->head_drawn = head->is_visible && terminal_cell_at(t, head->motion.current_coord, &row, &column);
    if (st->head_drawn) {
        st->head_row = row;
        st->head_column = column;
        terminal_paint(t, row, column, head->animation.current_visual);
    }
}

static const char *print_next_frame(Effect *self, EngineCtx *ctx) {
    Print *st = self->state;
    Terminal *t = &ctx->terminal;
    if (!st->typing && st->frame >= st->busy_until && ac_is_empty(&ctx->active_characters)) {
        return NULL;
    }
    st->frame++;
    const PrintRow *row = &st->rows[st->current];
    if (t->arena.items[st->typing_head].motion.active_path != NULL) {
        // print head is performing a carriage return
    } else if (st->typing && st->next < row->end) {
        for (int64_t i = 0; i < st->config.print_speed && st->next < row->end; i++) {
            const PrintChar *ch = &st->chars[st->next];
            st->typed[st->typed_len++] = st->next++;
            st->last_column = ch->column;
            uint64_t until = st->frame + ch->frames_len * HEAD_TICKS - 1;
            if (until > st->busy_until) st->busy_until = until;
        }
    } else if (st->current + 1 < st->rows_len) {
        PrintRow *following = &st->rows[++st->current];
        if (!row_all_fill(st, row) && !row_all_fill(st, following)) {
            row_trim(st, following, t->canvas.text_right);
        }
        st->next = following->first;
        paint_rows(st, t);
        start_carriage_return(st, self, ctx, st->chars[following->first].column);
    } else {
        st->typing = false;
    }
    st->typed_by[st->frame % 32] = st->typed_len;
    paint_typed(st, t);
    if (!ac_is_empty(&ctx->active_characters)) {
        engine_update(ctx, self);
        paint_head(st, t);
    }
    return engine_frame(ctx);
}

static void print_dispatch_callback(Effect *self, EngineCtx *ctx, CharId character, const EffectCallback *cb) {
    (void)self;
    if (cb->id == SET_INVISIBLE_CALLBACK) {
        terminal_set_character_visibility(&ctx->terminal, character, false);
    }
}

static void print_destroy(Effect *self) {
    Print *st = self->state;
    if (!st) {
        return;
    }
    look_runs_free(&st->runs);
    free(st->chars);
    free(st->rows);
    free(st->typed);
    free(st->images);
    free(st);
    free(self);
}

static const EffectOps PRINT_OPS = {print_build, print_next_frame, print_destroy, print_dispatch_callback};

Effect *print_make(const void *cfg) {
    Print *st = calloc(1, sizeof(Print));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const PrintConfig *)cfg;
    effect->ops = &PRINT_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec print_specs[] = {
    EF_SPEC("print-head-return-speed", 0, EF_FLOAT_POS, offsetof(PrintConfig, print_head_return_speed)),
    EF_SPEC("print-speed", 0, EF_POS_INT, offsetof(PrintConfig, print_speed)),
    EF_SPEC("print-head-easing", 0, EF_EASING, offsetof(PrintConfig, print_head_easing)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(PrintConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(PrintConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(PrintConfig, final_gradient_direction)),
};

const EffectEntry print_entry = {
    "print",
    print_specs,
    sizeof(print_specs) / sizeof(print_specs[0]),
    sizeof(PrintConfig),
    print_config_defaults,
    print_free_config,
    print_make,
};
