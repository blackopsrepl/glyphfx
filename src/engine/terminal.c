#include "engine/terminal.h"
#include "engine/render_log.h"

#include <math.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#if defined(_WIN32)
#include "utils/win32.h"
#else
#include <sys/uio.h>
#endif
#include <time.h>
#include <unistd.h>

#if defined(__linux__) || defined(__APPLE__)
#include <sys/ioctl.h>
#endif

#include "utils/pycompat.h"
#include "utils/signals.h"
#include "utils/strtab.h"

static void mirror_fill(Terminal *t, CharId id);
static void grid_free(Terminal *t);

void terminal_config_default(TerminalConfig *config) {
    memset(config, 0, sizeof(*config));
    config->tab_width = 4;
    config->frame_rate = 60;
    config->canvas_width = -1;
    config->canvas_height = -1;
    config->anchor_canvas = ANCHOR_SW;
    config->anchor_text = ANCHOR_SW;
    (void)color_from_hex("000000", &config->terminal_background_color);
    config->existing_color_handling = EXISTING_COLOR_IGNORE;
}

static double monotonic_seconds(void) {
#if defined(_WIN32)
    return win32_monotonic_seconds();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

// --- coordinate map -------------------------------------------------------

static CharId map_get(const Terminal *t, Coord coord) {
    if (coord.column < 1 || coord.row < 1 || coord.column > t->map_right || coord.row > t->map_top) {
        return CHAR_ID_NONE;
    }
    return t->coord_map[(size_t)coord.row * (size_t)(t->map_right + 1) + (size_t)coord.column];
}

static void map_set(Terminal *t, Coord coord, CharId id) {
    if (coord.column < 1 || coord.row < 1 || coord.column > t->map_right || coord.row > t->map_top) {
        return;
    }
    t->coord_map[(size_t)coord.row * (size_t)(t->map_right + 1) + (size_t)coord.column] = id;
}

// --- layout ---------------------------------------------------------------

static int64_t wrapped_line_count(const int64_t *line_lengths, size_t n, int64_t width) {
    int64_t count = 0;
    for (size_t i = 0; i < n; i++) {
        int64_t remaining = line_lengths[i];
        while (remaining > width) {
            count += 1;
            remaining -= width;
        }
        count += 1;
    }
    return count;
}

static void get_canvas_dimensions(const TerminalConfig *config, const int64_t *line_lengths, size_t n_lines,
                                  int64_t terminal_width, int64_t terminal_height, int64_t *out_height,
                                  int64_t *out_width) {
    int64_t canvas_width;
    if (config->canvas_width > 0) {
        canvas_width = config->canvas_width;
    } else if (config->canvas_width == 0) {
        canvas_width = terminal_width;
    } else {
        int64_t input_width = 0;
        for (size_t i = 0; i < n_lines; i++) {
            if (line_lengths[i] > input_width) {
                input_width = line_lengths[i];
            }
        }
        canvas_width = config->ignore_terminal_dimensions ? input_width
                                                          : (terminal_width < input_width ? terminal_width : input_width);
    }
    int64_t canvas_height;
    if (config->canvas_height > 0) {
        canvas_height = config->canvas_height;
    } else if (config->canvas_height == 0) {
        canvas_height = terminal_height;
    } else {
        int64_t input_height = (int64_t)n_lines;
        if (config->ignore_terminal_dimensions) {
            canvas_height = input_height;
        } else if (config->wrap_text) {
            int64_t wrapped = wrapped_line_count(line_lengths, n_lines, canvas_width);
            canvas_height = terminal_height < wrapped ? terminal_height : wrapped;
        } else {
            canvas_height = terminal_height < input_height ? terminal_height : input_height;
        }
    }
    *out_height = canvas_height;
    *out_width = canvas_width;
}

static void calc_canvas_offsets(const TerminalConfig *config, const Canvas *canvas, int64_t terminal_width,
                                int64_t terminal_height, int64_t *out_col, int64_t *out_row) {
    int64_t column_offset = 0;
    int64_t row_offset = 0;
    switch (config->anchor_canvas) {
        case ANCHOR_S:
        case ANCHOR_N:
        case ANCHOR_C:
            column_offset = py_floor_div(terminal_width, 2) - py_floor_div(canvas->width, 2);
            break;
        case ANCHOR_SE:
        case ANCHOR_E:
        case ANCHOR_NE:
            column_offset = terminal_width - canvas->width;
            break;
        default:
            break;
    }
    switch (config->anchor_canvas) {
        case ANCHOR_W:
        case ANCHOR_E:
        case ANCHOR_C:
            row_offset = py_floor_div(terminal_height, 2) - py_floor_div(canvas->height, 2);
            break;
        case ANCHOR_NW:
        case ANCHOR_N:
        case ANCHOR_NE:
            row_offset = terminal_height - canvas->height;
            break;
        default:
            break;
    }
    *out_col = column_offset;
    *out_row = row_offset;
}

static Layout compute_layout(const TerminalConfig *config, const int64_t *line_lengths, size_t n_lines,
                             int64_t terminal_width, int64_t terminal_height) {
    Layout layout;
    get_canvas_dimensions(config, line_lengths, n_lines, terminal_width, terminal_height,
                          &layout.canvas_height, &layout.canvas_width);
    Canvas canvas = canvas_new(layout.canvas_height, layout.canvas_width);
    int64_t width = terminal_width;
    int64_t height = terminal_height;
    int64_t col_off = 0;
    int64_t row_off = 0;
    if (!config->ignore_terminal_dimensions) {
        calc_canvas_offsets(config, &canvas, width, height, &col_off, &row_off);
    } else {
        width = canvas.right;
        height = canvas.top;
    }
    layout.column_offset = col_off;
    layout.row_offset = row_off;
    layout.visible_top = (canvas.top + row_off) < height ? (canvas.top + row_off) : height;
    layout.visible_bottom = (canvas.bottom + row_off) > 1 ? (canvas.bottom + row_off) : 1;
    layout.visible_right = (canvas.right + col_off) < width ? (canvas.right + col_off) : width;
    layout.visible_left = (canvas.left + col_off) > 1 ? (canvas.left + col_off) : 1;
    return layout;
}

// --- input character setup ------------------------------------------------

static CharIdRows wrap_lines(CharIdRows *in, int64_t width) {
    CharIdRows out;
    out.rows = NULL;
    out.len = 0;
    size_t cap = 0;
    for (size_t i = 0; i < in->len; i++) {
        CharIdRow src = in->rows[i];
        size_t start = 0;
        while ((int64_t)(src.len - start) > width) {
            if (out.len == cap) {
                cap = cap ? cap * 2 : 8;
                out.rows = realloc(out.rows, cap * sizeof(CharIdRow));
            }
            CharIdRow piece;
            piece.len = (size_t)width;
            piece.items = malloc(piece.len * sizeof(CharId));
            memcpy(piece.items, src.items + start, piece.len * sizeof(CharId));
            out.rows[out.len++] = piece;
            start += (size_t)width;
        }
        if (out.len == cap) {
            cap = cap ? cap * 2 : 8;
            out.rows = realloc(out.rows, cap * sizeof(CharIdRow));
        }
        CharIdRow tail;
        tail.len = src.len - start;
        tail.items = malloc((tail.len ? tail.len : 1) * sizeof(CharId));
        memcpy(tail.items, src.items + start, tail.len * sizeof(CharId));
        out.rows[out.len++] = tail;
    }
    return out;
}

// Returns the anchored input characters (malloc'd). On failure returns NULL.
static CharId *setup_input_characters(const TerminalConfig *config, Canvas *canvas, Arena *arena, CharIdRows *lines,
                                      size_t *out_n) {
    CharIdRows formatted = *lines;
    bool wrapped_alloc = false;
    if (config->wrap_text) {
        formatted = wrap_lines(lines, canvas->right);
        wrapped_alloc = true;
    }
    int64_t input_height = (int64_t)formatted.len;
    size_t total_chars = 0;
    for (size_t r = 0; r < formatted.len; r++) {
        total_chars += formatted.rows[r].len;
    }
    CharId *input_characters = malloc((total_chars ? total_chars : 1) * sizeof(CharId));
    const char *space = strtab_intern(" ");
    size_t n = 0;
    for (size_t r = 0; r < formatted.len; r++) {
        CharIdRow *line = &formatted.rows[r];
        for (size_t c = 0; c < line->len; c++) {
            CharId id = line->items[c];
            EffectCharacter *ch = &arena->items[id];
            ch->input_coord = coord_new((int64_t)c + 1, input_height - (int64_t)r);
            if (ch->input_symbol != space || ch->animation.has_input_fg || ch->animation.has_input_bg) {
                input_characters[n++] = id;
            }
        }
    }
    if (wrapped_alloc) {
        for (size_t r = 0; r < formatted.len; r++) {
            free(formatted.rows[r].items);
        }
        free(formatted.rows);
    }
    CharId *kept = NULL;
    size_t kept_n = 0;
    if (canvas_anchor_text(canvas, arena, input_characters, n, config->anchor_text, &kept, &kept_n) != 0) {
        free(input_characters);
        return NULL;
    }
    free(input_characters);
    *out_n = kept_n;
    return kept;
}

// --- Terminal -------------------------------------------------------------

void terminal_get_dimensions(int64_t *width, int64_t *height) {
    const char *env_c = getenv("COLUMNS");
    const char *env_l = getenv("LINES");
    bool has_c = false;
    bool has_l = false;
    int64_t col_env = 0;
    int64_t line_env = 0;
    if (env_c) {
        char *endp = NULL;
        long long v = strtoll(env_c, &endp, 10);
        if (endp && *endp == '\0') {
            col_env = (int64_t)v;
            has_c = true;
        }
    }
    if (env_l) {
        char *endp = NULL;
        long long v = strtoll(env_l, &endp, 10);
        if (endp && *endp == '\0') {
            line_env = (int64_t)v;
            has_l = true;
        }
    }
    if (has_c && has_l) {
        *width = col_env;
        *height = line_env;
        return;
    }
    int64_t qw = 0;
    int64_t qh = 0;
    bool queried = false;
#if defined(TIOCGWINSZ)
    int fds[3] = {STDOUT_FILENO, STDERR_FILENO, STDIN_FILENO};
    for (int i = 0; i < 3; i++) {
        struct winsize ws;
        if (ioctl(fds[i], TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
            qw = ws.ws_col;
            qh = ws.ws_row;
            queried = true;
            break;
        }
    }
#elif defined(_WIN32)
    if (win32_console_size(stdout, &qw, &qh)) {
        queried = true;
    }
#endif
    if (queried) {
        *width = has_c ? col_env : qw;
        *height = has_l ? line_env : qh;
    } else {
        *width = has_c ? col_env : 80;
        *height = has_l ? line_env : 24;
    }
}

int terminal_new(Terminal *t, const char *input_data, const TerminalConfig *config, PreprocessError *err) {
    memset(t, 0, sizeof(*t));
    t->config = *config;
    t->frame_rate = config->frame_rate;
    arena_init(&t->arena);
    colorfreq_init(&t->input_colors_frequency);
    t->next_character_id = 0;

    const char *data = input_data[0] == '\0' ? "No Input." : input_data;
    CharIdRows lines;
    memset(&lines, 0, sizeof(lines));
    if (preprocess_input(&t->arena, &t->next_character_id, &t->input_colors_frequency, config, data, &lines,
                         err) != 0) {
        arena_free(&t->arena);
        colorfreq_free(&t->input_colors_frequency);
        return -1;
    }

    t->input_line_lengths_len = lines.len;
    t->input_line_lengths = malloc((lines.len ? lines.len : 1) * sizeof(int64_t));
    for (size_t i = 0; i < lines.len; i++) {
        t->input_line_lengths[i] = (int64_t)lines.rows[i].len;
    }

    terminal_get_dimensions(&t->terminal_width, &t->terminal_height);
    t->layout = compute_layout(config, t->input_line_lengths, lines.len, t->terminal_width, t->terminal_height);
    t->canvas = canvas_new(t->layout.canvas_height, t->layout.canvas_width);
    t->canvas_column_offset = t->layout.column_offset;
    t->canvas_row_offset = t->layout.row_offset;
    t->visible_top = t->layout.visible_top;
    t->visible_bottom = t->layout.visible_bottom;
    t->visible_right = t->layout.visible_right;
    t->visible_left = t->layout.visible_left;

    size_t input_n = 0;
    CharId *input_chars = setup_input_characters(config, &t->canvas, &t->arena, &lines, &input_n);
    for (size_t i = 0; i < lines.len; i++) {
        free(lines.rows[i].items);
    }
    free(lines.rows);
    if (!input_chars) {
        arena_free(&t->arena);
        colorfreq_free(&t->input_colors_frequency);
        free(t->input_line_lengths);
        return -1;
    }
    t->input_characters = input_chars;
    t->input_characters_len = input_n;

    // coord map over the canvas
    t->map_right = t->canvas.right;
    t->map_top = t->canvas.top;
    size_t map_cells = (size_t)(t->map_right + 1) * (size_t)(t->map_top + 1);
    t->coord_map = malloc(map_cells * sizeof(CharId));
    size_t mapped = 0;
    if (t->coord_map) memset(t->coord_map, 0xFF, map_cells * sizeof(CharId));  // CHAR_ID_NONE
    for (size_t i = 0; i < t->input_characters_len; i++) {
        CharId id = t->input_characters[i];
        Coord c = t->arena.items[id].input_coord;
        if (c.row <= t->canvas.top && c.column <= t->canvas.right) {
            mapped += map_get(t, c) == CHAR_ID_NONE;
            map_set(t, c, id);
        }
    }

    // move_cursor_to_top
    {
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, ANSI_DEC_RESTORE_CURSOR);
        sb_puts(&sb, ANSI_DEC_SAVE_CURSOR);
        ansi_move_cursor_up(&sb, t->visible_top > 0 ? t->visible_top : 0);
        t->move_cursor_to_top = sb_take(&sb);
    }

    // make fill characters
    size_t canvas_cells = (size_t)t->canvas.top * (size_t)t->canvas.right;
    size_t fills = canvas_cells - mapped;
    size_t text_cells = (size_t)(t->canvas.text_right - t->canvas.text_left + 1) *
                        (size_t)(t->canvas.text_top - t->canvas.text_bottom + 1);
    size_t inner = text_cells < fills ? text_cells : fills;
    t->inner_fill_characters = malloc((inner + 1) * sizeof(CharId));
    t->outer_fill_characters = malloc((fills + 1) * sizeof(CharId));
    if (!t->coord_map || !t->inner_fill_characters || !t->outer_fill_characters) {
        fputs("glyphfx: out of memory (canvas)\n", stderr);
        abort();
    }
    arena_reserve(&t->arena, fills);
    EffectCharacter space;
    character_template(&space, " ");
    space.is_fill_character = true;
    space.animation.no_color = config->no_color;
    space.animation.use_xterm_colors = config->xterm_colors;
    space.animation.existing_color_handling = config->existing_color_handling;
    for (int64_t row = 1; row <= t->canvas.top; row++) {
        CharId *cells = t->coord_map + (size_t)row * (size_t)(t->map_right + 1);
        bool text_row = t->canvas.text_bottom <= row && row <= t->canvas.text_top;
        for (int64_t column = 1; column <= t->canvas.right; column++) {
            if (cells[column] != CHAR_ID_NONE) {
                continue;
            }
            CharId id = arena_alloc(&t->arena);
            if (id == CHAR_ID_NONE) {
                fputs("glyphfx: out of memory (canvas)\n", stderr);
                abort();
            }
            character_copy(&t->arena.items[id], &space, t->next_character_id, column, row);
            t->next_character_id++;
            cells[column] = id;
            if (text_row && t->canvas.text_left <= column && column <= t->canvas.text_right) {
                t->inner_fill_characters[t->inner_fill_characters_len++] = id;
            } else {
                t->outer_fill_characters[t->outer_fill_characters_len++] = id;
            }
        }
    }

    t->last_time_printed = monotonic_seconds();
    return 0;
}

void terminal_free(Terminal *t) {
    render_log_release(t);
    arena_free(&t->arena);
    colorfreq_free(&t->input_colors_frequency);
    free(t->input_line_lengths);
    free(t->input_characters);
    free(t->added_characters);
    free(t->coord_map);
    free(t->inner_fill_characters);
    free(t->outer_fill_characters);
    free(t->visible_characters);
    free(t->visible_positions);
    grid_free(t);
    free(t->move_cursor_to_top);
    free(t->shown);
    free(t->frame_iov);
    sb_free(&t->output_buffer);
    memset(t, 0, sizeof(*t));
}

CharId terminal_get_character_by_input_coord(const Terminal *t, Coord coord) {
    return map_get(t, coord);
}

static void append_character(CharId **items, size_t *len, size_t *cap, CharId id) {
    if (*len == *cap) {
        size_t next = *cap ? *cap * 2 : 64;
        CharId *grown = realloc(*items, next * sizeof(CharId));
        if (!grown) abort();
        *items = grown;
        *cap = next;
    }
    (*items)[(*len)++] = id;
}

CharId terminal_add_character(Terminal *t, const char *symbol, Coord coord) {
    g_rlog.structural = true;
    CharId id = arena_alloc(&t->arena);
    EffectCharacter *ch = &t->arena.items[id];
    character_init(ch, t->next_character_id, symbol, coord.column, coord.row);
    t->next_character_id++;
    ch->animation.no_color = t->config.no_color;
    ch->animation.use_xterm_colors = t->config.xterm_colors;
    ch->animation.existing_color_handling = t->config.existing_color_handling;
    ch->uses_input_preexisting_colors = false;
    // Spare capacity is not initialized storage: a character added below the
    // current capacity will not be visited by grid_grow_chars again.
    if ((size_t)id < t->render_mirror_len) {
        mirror_fill(t, id);
    }
    append_character(&t->added_characters, &t->added_characters_len, &t->added_characters_cap, id);
    return id;
}

__attribute__((noinline)) static void change_visibility(Terminal *t, CharId id, bool is_visible) {
    size_t index = (size_t)id;
    t->arena.items[index].is_visible = is_visible;
    if ((size_t)index < t->render_mirror_len) {
        t->render_mirror[index].visible = is_visible;
    }
    renderer_move(id, t->arena.items[index].motion.current_coord);
    if (index >= t->visible_positions_len) {
        size_t old = t->visible_positions_len;
        size_t len = old * 2 > t->arena.len ? old * 2 : t->arena.len;
        uint32_t *grown = realloc(t->visible_positions, len * sizeof(*grown));
        if (!grown) abort();
        memset(grown + old, 0, (len - old) * sizeof(*grown));
        t->visible_positions = grown;
        t->visible_positions_len = len;
    }
    if (is_visible) {
        append_character(&t->visible_characters, &t->visible_characters_len, &t->visible_characters_cap, id);
        t->visible_positions[index] = (uint32_t)t->visible_characters_len;
    } else {
        uint32_t position = t->visible_positions[index];
        t->visible_positions[index] = 0;
        if (position == 0) {
            return;
        }
        size_t last = t->visible_characters_len - 1;
        if (position - 1 < last) {
            CharId moved = t->visible_characters[last];
            t->visible_characters[position - 1] = moved;
            t->visible_positions[moved] = position;
        }
        t->visible_characters_len--;
    }
}

void terminal_set_character_visibility(Terminal *t, CharId id, bool is_visible) {
    if (t->arena.items[id].is_visible != is_visible) change_visibility(t, id, is_visible);
}

// GLYPHFX_RENDER_VERIFY=1 re-serializes rows the cache deemed clean and aborts
// on a mismatch: a cheap proof that the version grid catches every content
// change, run over the parity suite and full-size workloads.
static bool g_render_verify;

// Replayed frames after which one overflow is a burst, not a trend: its walk
// has just rebuilt the lists, so replay carries on with the next frame.
#define REPLAY_ESTABLISHED 64
// Grid cells whose clear and compare in a walk cost as much as one replayed
// record. Swept over none, 64, 32, 16 and 8: 64 helps the effects that overflow
// often with few characters visible, and lower values cost the dense ones.
#define REPLAY_CELLS_PER_RECORD 64

static void row_cache_ensure(Terminal *t, size_t width, size_t height);
static void grid_grow_chars(Terminal *t);

// A cell whose winning handle changed: its block's dirty byte, and its row's.
static inline void mark_cell(Terminal *t, int64_t cell, size_t width) {
    size_t row = (uint32_t)cell / (uint32_t)width;
    t->block_dirty[row * t->dirty_stride + ((size_t)cell - row * width) / CELL_BLOCK] = 1;
    t->row_dirty[row] = 1;
}

// --- incremental grid -----------------------------------------------------

// Painter order: (layer, character_id) maximum wins a contested cell. The
// mirror keeps both next to the coordinate.
static inline bool grid_beats(const Terminal *t, CharId a, CharId b) {
    const RenderMirror *ma = &t->render_mirror[a];
    const RenderMirror *mb = &t->render_mirror[b];
    return ma->layer > mb->layer ||
           (ma->layer == mb->layer && ma->character_id > mb->character_id);
}

// Fill one slot's mirror from the arena record.
static void mirror_fill(Terminal *t, CharId id) {
    EffectCharacter *ch = &t->arena.items[id];
    RenderMirror *m = &t->render_mirror[id];
    m->coord = ch->motion.current_coord;
    m->layer = ch->layer;
    m->character_id = ch->character_id;
    m->vis = ch->animation.current_visual;
    m->visible = ch->is_visible;
}

// Re-picks a cell's owner among its occupants (one left, appeared, or changed
// layer) and refreshes the version the row cache compares.
static void cell_rewin(Terminal *t, int64_t cell, size_t width) {
    (void)width;
    int32_t best = -1;
    for (int32_t o = t->cell_head[cell]; o >= 0; o = t->cell_next[o]) {
        if (best < 0 || grid_beats(t, (CharId)o, (CharId)best)) {
            best = o;
        }
    }
    uint32_t owner = best < 0 ? RENDER_EMPTY : (uint32_t)best;
    if (t->render_cells[cell] == owner) {
        return;
    }
    t->render_cells[cell] = owner;
    VisualHandle vis = owner == RENDER_EMPTY ? 0 : t->render_mirror[owner].vis;
    if (t->cell_visual[cell] != vis) {
        t->cell_visual[cell] = vis;
        mark_cell(t, cell, width);
    }
}

// MOVE record: leave the old cell (rewinning it when it was owned) and join
// the new one.
static void grid_move(Terminal *t, CharId id, int32_t new_cell, size_t width) {
    int32_t old = t->cell_of_char[id];
    if (old == new_cell) {
        return;
    }
    if (old >= 0) {
        int32_t next = t->cell_next[id];
        int32_t prev = t->cell_prev[id];
        if (next >= 0) t->cell_prev[next] = prev;
        if (prev >= 0) {
            t->cell_next[prev] = next;
        } else {
            t->cell_head[old] = next;
        }
        if (t->render_cells[old] == (uint32_t)id) {
            cell_rewin(t, old, width);
        }
    }
    t->cell_of_char[id] = new_cell;
    if (new_cell >= 0) {
        int32_t first = t->cell_head[new_cell];
        t->cell_next[id] = first;
        t->cell_prev[id] = -1;
        if (first >= 0) t->cell_prev[first] = (int32_t)id;
        t->cell_head[new_cell] = (int32_t)id;
        uint32_t *owner = &t->render_cells[new_cell];
        if (*owner == RENDER_EMPTY || grid_beats(t, id, (CharId)*owner)) {
            *owner = (uint32_t)id;
            VisualHandle vis = t->render_mirror[id].vis;
            if (t->cell_visual[new_cell] != vis) {
                t->cell_visual[new_cell] = vis;
                mark_cell(t, new_cell, width);
            }
        }
    }
}

// Replay the frame's records in order, each carrying the value at the moment
// of the mutation.
static void grid_replay(Terminal *t, size_t width) {
    for (uint32_t i = 0; i < g_rlog.len; i++) {
        uint64_t rec = g_rlog.buf[i];
        uint32_t slot = (uint32_t)(rec & RLOG_SLOT_MASK);
        uint32_t kind = (uint32_t)((rec >> 30) & 3u);
        uint32_t value = (uint32_t)(rec >> 32);
        if ((size_t)slot >= t->arena.len) {
            continue;
        }
        CharId id = (CharId)slot;
        if (kind == RLOG_MOVE) {
            grid_move(t, id, (int32_t)value, width);
        } else if (kind == RLOG_HANDLE) {
            int32_t cell = t->cell_of_char[id];
            if (cell >= 0 && t->render_cells[cell] == slot) {
                VisualHandle vis = t->render_mirror[id].vis;
                if (t->cell_visual[cell] != vis) {
                    t->cell_visual[cell] = vis;
                    mark_cell(t, cell, width);
                }
            }
        } else {
            int32_t cell = t->cell_of_char[id];
            if (cell >= 0) {
                cell_rewin(t, cell, width);
            }
        }
    }
}

// Full repaint from the arena. `lists` also rebuilds the occupant lists and
// per-character mirrors the replay needs.
static void grid_walk(Terminal *t, size_t width, size_t height, bool lists) {
    size_t cell_count = width * height;
    memset(t->render_cells, 0xFF, cell_count * sizeof(uint32_t));
    VisualHandle *previous = t->cell_visual;
    t->cell_visual = t->previous_cell_visual;
    t->previous_cell_visual = previous;
    memset(t->cell_visual, 0, cell_count * sizeof(VisualHandle));
    if (lists) {
        memset(t->cell_head, 0xFF, cell_count * sizeof(int32_t));
        for (size_t id = 0; id < t->arena.len; id++) {
            t->cell_of_char[id] = -1;
        }
    }
    // Locals, because the grids hold the same integer types as Terminal's own
    // fields: through t, every store would force all of these to be reloaded.
    const CharId *visible = t->visible_characters;
    const size_t visible_len = t->visible_characters_len;
    const RenderMirror *mirror = t->render_mirror;
    uint32_t *cells = t->render_cells;
    VisualHandle *visuals = t->cell_visual;
    int32_t *cell_head = t->cell_head;
    int32_t *cell_next = t->cell_next;
    int32_t *cell_prev = t->cell_prev;
    int32_t *cell_of_char = t->cell_of_char;
    // A coordinate is visible when its distance from the lower bound, taken
    // unsigned, is within the span; an empty span shows nothing.
    const bool any = t->visible_bottom <= t->visible_top && t->visible_left <= t->visible_right;
    const uint64_t row_base = (uint64_t)t->visible_bottom - (uint64_t)t->canvas_row_offset;
    const uint64_t column_base = (uint64_t)t->visible_left - (uint64_t)t->canvas_column_offset;
    const uint64_t row_span = (uint64_t)t->visible_top - (uint64_t)t->visible_bottom;
    const uint64_t column_span = (uint64_t)t->visible_right - (uint64_t)t->visible_left;
    const size_t first_cell = any ? (size_t)(t->visible_bottom - 1) * width + (size_t)(t->visible_left - 1) : 0;
    for (size_t i = 0; any && i < visible_len; i++) {
        CharId id = visible[i];
        const RenderMirror *rec = &mirror[id];
        uint64_t row = (uint64_t)rec->coord.row - row_base;
        uint64_t column = (uint64_t)rec->coord.column - column_base;
        if (row > row_span || column > column_span) {
            continue;
        }
        size_t cell = first_cell + (size_t)row * width + (size_t)column;
        if (lists) {
            cell_of_char[id] = (int32_t)cell;
            int32_t first = cell_head[cell];
            cell_next[id] = first;
            cell_prev[id] = -1;
            if (first >= 0) cell_prev[first] = (int32_t)id;
            cell_head[cell] = (int32_t)id;
        }
        uint32_t owner = cells[cell];
        if (owner != RENDER_EMPTY) {
            const RenderMirror *held = &mirror[owner];
            if (rec->layer < held->layer ||
                (rec->layer == held->layer && rec->character_id < held->character_id)) {
                continue;
            }
        }
        cells[cell] = (uint32_t)id;
        visuals[cell] = rec->vis;
    }
    // Repainting owners does not imply that their bytes changed. Compare
    // contiguous visual rows, including cells that became empty; a changed
    // cell marks its block.
    for (size_t row = 0; row < height; row++) {
        size_t start = row * width;
        if (t->cell_ops->compare(t->block_dirty + row * t->dirty_stride, t->cell_visual + start, previous + start, width)) {
            t->row_dirty[row] = 1;
        }
    }
    t->grid_ready = true;
}

// Characters may be added mid-run; the per-character arrays are arena-dense.
static void grid_grow_chars(Terminal *t) {
    if (t->arena.len <= t->grid_chars_len) {
        return;
    }
    size_t cap = t->grid_chars_len * 2 > t->arena.len ? t->grid_chars_len * 2 : t->arena.len;
    int32_t *next = realloc(t->cell_next, cap * sizeof(int32_t));
    if (!next) {
        return;
    }
    t->cell_next = next;
    int32_t *prev = realloc(t->cell_prev, cap * sizeof(int32_t));
    if (!prev) {
        return;
    }
    t->cell_prev = prev;
    int32_t *of = realloc(t->cell_of_char, cap * sizeof(int32_t));
    if (!of) {
        return;
    }
    t->cell_of_char = of;
    RenderMirror *mrec = realloc(t->render_mirror, cap * sizeof(RenderMirror));
    if (mrec) {
        t->render_mirror = mrec;
        t->render_mirror_len = cap;
    }
    for (size_t id = t->grid_chars_len; id < cap; id++) {
        t->cell_next[id] = -1;
        t->cell_prev[id] = -1;
        t->cell_of_char[id] = -1;
        if (id < t->arena.len) {
            mirror_fill(t, (CharId)id);
        }
    }
    t->grid_chars_len = cap;
    t->grid_ready = false;
    t->lists_valid = false;
    g_rlog.on = false;
}

void terminal_take_grid(Terminal *t) {
    size_t width = t->visible_right > 0 ? (size_t)t->visible_right : 0;
    size_t height = t->visible_top > 0 ? (size_t)t->visible_top : 0;
    row_cache_ensure(t, width, height);
    // From here on the screen is what gets painted.
    memset(t->cell_visual, 0, width * height * sizeof(VisualHandle));
    t->all_rows_dirty = true;
    t->painted = true;
    // Characters an effect still runs through the engine draw nothing.
    render_log_bind(t);
    g_rlog.on = false;
}

bool terminal_cell_at(const Terminal *t, Coord coord, size_t *row, size_t *column) {
    int64_t y = coord.row + t->canvas_row_offset;
    int64_t x = coord.column + t->canvas_column_offset;
    if (y < t->visible_bottom || y > t->visible_top || x < t->visible_left || x > t->visible_right) return false;
    *row = (size_t)(y - 1);
    *column = (size_t)(x - 1);
    return true;
}

void terminal_paint_row(Terminal *t, size_t row, const VisualHandle *looks) {
    size_t width = t->cache_width;
    if (t->cell_ops->replace(t->block_dirty + row * t->dirty_stride, t->cell_visual + row * width, looks, width)) {
        t->row_dirty[row] = 1;
    }
}

// The grid's side that tracks characters, which a painted or packed one lacks.
static void grid_track_chars(Terminal *t, size_t cells) {
    t->render_cells = malloc((cells + 1) * sizeof(uint32_t));
    t->cell_head = malloc((cells + 1) * sizeof(int32_t));
    t->previous_cell_visual = calloc(cells + CELL_BLOCK, sizeof(VisualHandle));
    if (!t->render_cells || !t->cell_head || !t->previous_cell_visual) {
        fputs("glyphfx: out of memory (grid)\n", stderr);
        abort();
    }
}

static void update_render_cells(Terminal *t, size_t *out_width, size_t *out_height) {
    size_t width = t->visible_right > 0 ? (size_t)t->visible_right : 0;
    size_t height = t->visible_top > 0 ? (size_t)t->visible_top : 0;
    size_t cell_count = width * height;
    row_cache_ensure(t, width, height);
    if (!t->render_cells) grid_track_chars(t, cell_count);
    grid_grow_chars(t);
    render_log_bind(t);
    bool overflow = g_rlog.overflow;
    if (t->grid_incremental && t->grid_ready && t->lists_valid && overflow && !g_rlog.structural) {
        // Only handles changed, including the unrecorded tail. Ownership and
        // collision lists are intact; read the final winner once per cell.
        for (size_t row = 0; row < height; row++) {
            size_t start = row * width;
            uint8_t *dirty = t->block_dirty + row * t->dirty_stride;
            for (size_t col = 0; col < width; col++) {
                size_t i = start + col;
                uint32_t owner = t->render_cells[i];
                VisualHandle vis = owner == RENDER_EMPTY ? 0 : t->render_mirror[owner].vis;
                if (t->cell_visual[i] != vis) {
                    t->cell_visual[i] = vis;
                    dirty[col / CELL_BLOCK] = 1;
                    t->row_dirty[row] = 1;
                }
            }
        }
        overflow = false;
    } else if (t->grid_incremental && t->grid_ready && t->lists_valid && !overflow) {
        // Few mutations: the change log keeps the grid current and the paint
        // walk is skipped entirely (the asm renderer's log replay).
        grid_replay(t, width);
    } else {
        bool lists = t->grid_incremental || t->want_lists;
        grid_walk(t, width, height, lists);
        t->lists_valid = lists;
        t->want_lists = false;
    }
    g_rlog.len = 0;
    g_rlog.overflow = false;
    g_rlog.structural = false;
    // Mode selection. A frame that overflowed the log while replaying shows the
    // grid is changing faster than a log can carry it, so the walk takes over.
    // From the walk, one cheap probe frame (small cap, no list rebuild) decides
    // whether replaying would pay; heavy effects pay only that probe.
    if (t->grid_incremental) {
        if (overflow) {
            if (t->replay_run < REPLAY_ESTABLISHED) {
                t->grid_incremental = false;
                t->lists_valid = false;
                t->walk_frames = 0;
            }
            t->replay_run = 0;
        } else {
            t->replay_run++;
        }
    } else if (t->probing) {
        t->probing = false;
        if (!overflow) {
            t->grid_incremental = true;
            t->want_lists = true;
        } else {
            t->walk_frames = 0;
        }
    } else if (++t->walk_frames >= 32) {
        t->probing = true;
    }
    g_rlog.on = t->probing || (t->grid_incremental && t->lists_valid);
    // A walk costs about as much per visible character as a quarter of a
    // record, plus a clear and a compare of the whole grid.
    uint32_t limit = (uint32_t)(t->visible_characters_len / 4 + cell_count / REPLAY_CELLS_PER_RECORD + 64);
    g_rlog.limit = limit;
    while (g_rlog.cap < limit) {
        uint32_t before = g_rlog.cap;
        render_log_grow();
        if (before == g_rlog.cap) break;
    }
    *out_width = width;
    *out_height = height;
}

static inline char *row_bytes(const Terminal *t, size_t row) {
    return t->row_store + t->row_slot[row] * t->row_room;
}

static void grid_free(Terminal *t) {
    free(t->render_cells);
    free(t->cell_visual);
    free(t->previous_cell_visual);
    free(t->row_dirty);
    free(t->block_dirty);
    free(t->block_bits);
    free(t->cell_head);
    free(t->cell_next);
    free(t->cell_prev);
    free(t->cell_of_char);
    free(t->render_mirror);
    free(t->row_store);
    free(t->row_offs);
    free(t->row_slot);
    free(t->row_lens);
    t->render_cells = NULL;
    t->previous_cell_visual = NULL;
    t->cell_head = NULL;
    t->cell_next = NULL;
    t->cell_prev = NULL;
    t->cell_of_char = NULL;
    t->grid_chars_len = 0;
    t->render_mirror = NULL;
    t->render_mirror_len = 0;
    t->row_store = NULL;
    t->row_room = 0;
    t->row_longest = 0;
}

static void row_cache_ensure(Terminal *t, size_t width, size_t height) {
    if (t->cache_width == width && t->cache_height == height && t->cell_visual) {
        return;
    }
    grid_free(t);
    size_t cells = width * height;
    size_t blocks = (width + CELL_BLOCK - 1) / CELL_BLOCK;
    t->row_blocks = blocks;
    t->dirty_stride = (blocks + 15) / 16 * 16;
    t->cell_ops = cellrow_ops();
    t->block_dirty = calloc(height * t->dirty_stride + 1, 1);
    t->block_bits = calloc(blocks / 64 + 2, sizeof(uint64_t));
    t->row_offs = calloc((height + 1) * (blocks + 8), sizeof(uint32_t));
    t->row_slot = malloc((height + 1) * sizeof(uint32_t));
    t->row_lens = calloc(height + 1, sizeof(size_t));
    t->row_dirty = calloc(height + 1, sizeof(uint8_t));
    t->cell_visual = calloc(cells + CELL_BLOCK, sizeof(VisualHandle));  // whole blocks are copied
    if (!t->block_dirty || !t->block_bits || !t->row_offs || !t->row_slot || !t->row_lens || !t->row_dirty ||
        !t->cell_visual) {
        fputs("glyphfx: out of memory (rows)\n", stderr);
        abort();
    }
    for (size_t row = 0; row <= height; row++) t->row_slot[row] = (uint32_t)row;
    t->spare_slot = (uint32_t)height;
#ifdef _WIN32
    t->packed_valid = false;
#endif
    t->all_rows_dirty = true;
    t->grid_ready = false;
    t->lists_valid = false;
    t->want_lists = false;
    // Walk first and let the probe decide: effects whose early frames pile
    // many characters onto one cell pay more per replayed record (each one
    // walks that cell's occupant list) than for the whole-grid walk, and
    // starting incremental spends the first 32 frames replaying them
    // (expand +3.4%, middleout +1.7%).
    t->grid_incremental = false;
    t->walk_frames = 0;
    t->replay_run = 0;
    t->probing = false;
    t->cache_width = width;
    t->cache_height = height;
    const char *verify = getenv("GLYPHFX_RENDER_VERIFY");
    g_render_verify = verify && verify[0] && verify[0] != '0';
}

// Room in every row buffer for the longest look.
static void fit_rows(Terminal *t) {
    if (t->longest <= t->row_longest && t->row_store) return;
    uint32_t cell = 32;
    while (cell < t->longest) cell *= 2;
    // Every cell at its longest, newline and terminator, overrun.
    size_t room = (t->cache_width * cell + 2 + CELL_OVERRUN + 63) / 64 * 64;
    size_t height = t->cache_height;
    char *store = malloc((height + 1) * room);
    if (!store) {
        fputs("glyphfx: out of memory (row buffers)\n", stderr);
        abort();
    }
    for (size_t row = 0; t->row_store && row < height; row++) {
        if (t->row_lens[row]) memcpy(store + t->row_slot[row] * room, row_bytes(t, row), t->row_lens[row] + 1);
    }
    free(t->row_store);
    t->row_store = store;
    t->row_room = room;
    t->row_longest = cell;
}

// The rows the cache holds must equal a whole-row format of the grid.
static void verify_row(const Terminal *t, size_t row, const VisualHandle *cells) {
    size_t width = t->cache_width;
    StrBuf check;
    sb_init(&check);
    for (size_t col = 0; col < width; col++) {
        sb_append(&check, visual_bytes(cells[col]), cell_length(cells[col]));
    }
    if (row != 0) {
        sb_push(&check, '\n');
    }
    if (check.len != t->row_lens[row] || (check.len && memcmp(check.data, row_bytes(t, row), check.len) != 0)) {
        fprintf(stderr, "render-verify: row %zu holds wrong bytes\n", row);
        abort();
    }
    sb_free(&check);
}

// Renders the frame into the per-row buffers. With a pipeline the two halves run
// on different threads: the effect's terminal stops at the cell grid
// (cells_only), and the writer's view has no characters to update its grid
// from (rows_only).
void terminal_render_rows(Terminal *t) {
    size_t width = t->cache_width;
    size_t height = t->cache_height;
    if (!t->rows_only) {
        if (!t->painted) update_render_cells(t, &width, &height);
        t->longest = visual_longest();
        if (t->cells_only) return;
    }
    fit_rows(t);
    t->cell_ops->render(t);
    for (size_t row = 0; g_render_verify && row < height; row++) {
        verify_row(t, row, t->cell_visual + row * width);
    }
}

void terminal_view_init(Terminal *view, int64_t width, int64_t height) {
    view->rows_only = true;
    view->visible_right = width;
    view->visible_top = height;
    row_cache_ensure(view, (size_t)width, (size_t)height);
}

const char *terminal_get_formatted_output_string(Terminal *t) {
    terminal_render_rows(t);
    size_t height = t->visible_top > 0 ? (size_t)t->visible_top : 0;
    StrBuf *sb = &t->output_buffer;
#ifdef _WIN32
    t->packed_valid = false;
#endif
    sb_clear(sb);
    for (size_t row_index = height; row_index-- > 0;) {
        sb_append(sb, row_bytes(t, row_index), t->row_lens[row_index]);
    }
    return sb->data ? sb->data : "";
}

// Emit the rendered rows to the output stream: cursor prefix plus one row
// per segment, so the frame is never assembled into a single string. rows
// already carry their joining newline.
int terminal_emit_frame(Terminal *t, FILE *out) {
    size_t height = t->visible_top > 0 ? (size_t)t->visible_top : 0;
    if (height == 0) {
        return 0;
    }
    if (fflush(out) != 0) {
        return -1;
    }
    const char *prefix = t->move_cursor_to_top ? t->move_cursor_to_top : "";
#if defined(_WIN32)
    // No writev here: assemble into the reused output buffer (already used
    // by the string path) and issue one raw write. The buffer is ours, so
    // the caller never sees a partial frame.
    StrBuf *sb = &t->output_buffer;
    size_t prefix_len = strlen(prefix);
    size_t row = height;
    if (t->packed_valid && t->packed_prefix == prefix_len &&
        (!prefix_len || !memcmp(sb->data, prefix, prefix_len))) {
        size_t keep = prefix_len;
        while (row > t->repack_rows) keep += t->row_lens[--row];
        sb->len = keep;
    } else {
        sb_clear(sb);
        sb_append(sb, prefix, prefix_len);
    }
    while (row) {
        --row;
        sb_append(sb, row_bytes(t, row), t->row_lens[row]);
    }
    t->packed_valid = true;
    t->packed_prefix = prefix_len;
    t->repack_rows = 0;
    if (win32_write_all(out, sb->data, sb->len) != 0) {
        return -1;
    }
#else
    size_t need = height + 1;
    if (t->frame_iov_cap < need) {
        struct iovec *grown = realloc(t->frame_iov, need * sizeof(struct iovec));
        if (!grown) {
            return -1;
        }
        t->frame_iov = grown;
        t->frame_iov_cap = need;
    }
    t->frame_iov[0].iov_base = (void *)prefix;
    t->frame_iov[0].iov_len = strlen(prefix);
    size_t n = 1;
    for (size_t row = height; row-- > 0;) {
        t->frame_iov[n].iov_base = row_bytes(t, row);
        t->frame_iov[n].iov_len = t->row_lens[row];
        n++;
    }
    int fd = fileno(out);
    size_t max_iov = 1024;
#ifdef IOV_MAX
    max_iov = IOV_MAX;
#endif
    if (max_iov < 1) {
        max_iov = 1;
    }
    size_t i = 0;
    while (i < n) {
        size_t chunk = n - i;
        if (chunk > max_iov) {
            chunk = max_iov;
        }
        ssize_t written;
        do {
            written = writev(fd, &t->frame_iov[i], (int)chunk);
        } while (written < 0 && errno == EINTR);
        if (written < 0) {
            return -1;
        }
        size_t consumed = (size_t)written;
        while (i < n && consumed >= t->frame_iov[i].iov_len) {
            consumed -= t->frame_iov[i].iov_len;
            i++;
        }
        if (i < n && consumed > 0) {
            t->frame_iov[i].iov_base = (char *)t->frame_iov[i].iov_base + consumed;
            t->frame_iov[i].iov_len -= consumed;
        }
    }
#endif
    return 0;
}

// --- changed cells --------------------------------------------------------

#define SHOWN_UNKNOWN UINT32_MAX

// Whether every terminal draws the symbol as exactly one column: one code point
// from blocks with no combining, control, wide or emoji-presentation
// characters. Anything else is merely not known to be.
static bool single_column(const char *symbol) {
    const unsigned char *s = (const unsigned char *)symbol;
    uint32_t cp;
    size_t n;
    if (s[0] < 0x80) {
        cp = s[0];
        n = 1;
    } else if ((s[0] & 0xe0) == 0xc0 && s[1]) {
        cp = (uint32_t)(s[0] & 0x1f) << 6 | (s[1] & 0x3fu);
        n = 2;
    } else if ((s[0] & 0xf0) == 0xe0 && s[1] && s[2]) {
        cp = (uint32_t)(s[0] & 0x0f) << 12 | (uint32_t)(s[1] & 0x3f) << 6 | (s[2] & 0x3fu);
        n = 3;
    } else {
        return false;
    }
    if (s[n]) return false;
    static const uint16_t NARROW[][2] = {
        {0x0020, 0x007e}, {0x00a1, 0x00ac}, {0x00ae, 0x02ff}, {0x0370, 0x0377}, {0x037a, 0x037f},
        {0x0384, 0x0482}, {0x048a, 0x052f}, {0x1e00, 0x1eff}, {0x2010, 0x2027}, {0x2030, 0x205e},
        {0x2070, 0x209c}, {0x20a0, 0x20bf}, {0x2100, 0x2319}, {0x231c, 0x2328}, {0x232b, 0x23e8},
        {0x2400, 0x2426}, {0x2460, 0x25fc}, {0x25ff, 0x2613}, {0x2768, 0x2794}, {0x2798, 0x27af},
        {0x27b1, 0x27be}, {0x27c0, 0x2b1a}, {0xff61, 0xff9f},
    };
    for (size_t i = 0; i < sizeof(NARROW) / sizeof(NARROW[0]); i++) {
        if (cp >= NARROW[i][0] && cp <= NARROW[i][1]) return true;
    }
    return false;
}

static void push_csi(StrBuf *sb, size_t n, char final) {
    char code[32];
    int len = snprintf(code, sizeof(code), "\x1b[%zu%c", n, final);
    sb_append(sb, code, (size_t)len);
}

static void push_cell(StrBuf *sb, VisualHandle h) {
    if (h) {
        sb_append(sb, visual_bytes(h), visual_len(h));
    } else {
        sb_push(sb, ' ');
    }
}

static inline VisualHandle cell_shows(const Terminal *t, size_t cell) {
    return t->cell_visual[cell];
}

// Collects the changes in output_buffer; false when a symbol's width is unsure.
static bool collect_changes(Terminal *t, size_t width, size_t height) {
    StrBuf *sb = &t->output_buffer;
    sb_clear(sb);
    size_t cursor_line = 0;
    size_t cursor_col = 0;
    bool any = false;
    for (size_t line = 0; line < height; line++) {
        size_t row = height - 1 - line;
        if (!t->row_dirty[row] && !t->all_rows_dirty) continue;
        t->row_dirty[row] = 0;
        size_t first = row * width;
        for (size_t col = 0; col < width;) {
            if (cell_shows(t, first + col) == t->shown[first + col]) {
                col++;
                continue;
            }
            if (!any) {
                const char *top = t->move_cursor_to_top ? t->move_cursor_to_top : "";
                sb_append(sb, top, strlen(top));
                any = true;
            }
            if (line > cursor_line) push_csi(sb, line - cursor_line, 'B');
            push_csi(sb, col + 1, 'G');
            for (; col < width; col++) {
                VisualHandle h = cell_shows(t, first + col);
                if (h == t->shown[first + col]) break;
                if (h && (!visual_len(h) || !single_column(visual_symbol(h)))) {
                    return false;
                }
                push_cell(sb, h);
                t->shown[first + col] = h;
            }
            cursor_line = line;
            cursor_col = col;
        }
    }
    t->all_rows_dirty = false;
    // A whole frame leaves the cursor behind its last cell, so draw that again.
    if (any && (cursor_line + 1 != height || cursor_col != width)) {
        if (cursor_line + 1 < height) push_csi(sb, height - 1 - cursor_line, 'B');
        push_csi(sb, width, 'G');
        push_cell(sb, cell_shows(t, width - 1));
    }
    return true;
}

int terminal_emit_changes(Terminal *t, FILE *out) {
    size_t width = t->cache_width;
    size_t height = t->cache_height;
    if (!width || !height) return 0;
    if (!t->shown) {
        t->shown = malloc(width * height * sizeof(VisualHandle));
        if (!t->shown) return -1;
        t->repaint = true;
    }
    if (t->repaint) {
        for (size_t i = 0; i < width * height; i++) t->shown[i] = SHOWN_UNKNOWN;
        t->all_rows_dirty = true;
        t->repaint = false;
    }
    if (!collect_changes(t, width, height)) {
        t->cells_only = false;
        t->all_rows_dirty = true;
        bool rows_only = t->rows_only;
        t->rows_only = true;  // the grid is current: only format it
        terminal_render_rows(t);
        t->rows_only = rows_only;
        return terminal_emit_frame(t, out);
    }
    const StrBuf *sb = &t->output_buffer;
    if (sb->len && fwrite(sb->data, 1, sb->len, out) != sb->len) return -1;
    return fflush(out) != 0 ? -1 : 0;
}

// --- tty side -------------------------------------------------------------

void terminal_prep_canvas(Terminal *t, FILE *out) {
    fputs(ANSI_HIDE_CURSOR, out);
    if (t->config.reuse_canvas) {
        fputs(t->move_cursor_to_top, out);
    }
    int64_t blank = t->visible_right > 0 ? t->visible_right : 0;
    for (int64_t i = 0; i < t->visible_top; i++) {
        for (int64_t j = 0; j < blank; j++) {
            fputc(' ', out);
        }
        fputc('\n', out);
    }
    fputs(ANSI_DEC_SAVE_CURSOR, out);
}

void terminal_restore_cursor(Terminal *t, FILE *out, const char *end_symbol) {
    const char *symbol = t->config.no_eol ? "" : end_symbol;
    if (!t->config.no_restore_cursor) {
        fputs(ANSI_SHOW_CURSOR, out);
    }
    fputs(symbol, out);
}

void terminal_print_frame(Terminal *t, FILE *out, const char *output_string) {
    fputs(t->move_cursor_to_top, out);
    fputs(output_string, out);
    fflush(out);
}

void terminal_reset_canvas_area(Terminal *t, FILE *out) {
    fputs(ANSI_DEC_RESTORE_CURSOR, out);
    if (t->visible_top > 0) {
        StrBuf sb;
        sb_init(&sb);
        ansi_move_cursor_up(&sb, t->visible_top);
        fputs(sb.data, out);
        sb_free(&sb);
    }
    fputs(ANSI_CLEAR_TO_END_OF_SCREEN, out);
}

void terminal_enforce_framerate(Terminal *t) {
    if (t->frame_rate == 0) {
        return;
    }
    double frame_delay = 1.0 / (double)t->frame_rate;
    double elapsed = monotonic_seconds() - t->last_time_printed;
    if (elapsed < frame_delay) {
        double remaining = frame_delay - elapsed;
#if defined(_WIN32)
        win32_sleep(remaining);
#else
        struct timespec ts;
        ts.tv_sec = (time_t)remaining;
        ts.tv_nsec = (long)((remaining - (double)ts.tv_sec) * 1e9);
        nanosleep(&ts, NULL);
#endif
    }
    t->last_time_printed = monotonic_seconds();
}

// --- character queries ----------------------------------------------------

CharacterFilter character_filter_default(void) {
    CharacterFilter filter;
    filter.input_chars = true;
    filter.inner_fill_chars = false;
    filter.outer_fill_chars = false;
    filter.added_chars = false;
    return filter;
}

static int sort_key_compare(const Arena *arena, CharId a, CharId b, int mode) {
    Coord ca = arena->items[a].input_coord;
    Coord cb = arena->items[b].input_coord;
    if (mode == 0) {
        // (-row, column)
        if (ca.row != cb.row) return ca.row > cb.row ? -1 : 1;
        if (ca.column != cb.column) return ca.column < cb.column ? -1 : 1;
    } else if (mode == 1) {
        // (row, column)
        if (ca.row != cb.row) return ca.row < cb.row ? -1 : 1;
        if (ca.column != cb.column) return ca.column < cb.column ? -1 : 1;
    } else {
        // (row)
        if (ca.row != cb.row) return ca.row < cb.row ? -1 : 1;
    }
    return 0;
}

// Puts the rows in order, each keeping its own order; false, with nothing
// changed, when that does not sort the characters by the whole key.
static bool rows_sort(CharId *ids, size_t n, const Arena *arena, int mode, CharId *tmp) {
    int64_t low = INT64_MAX;
    int64_t high = INT64_MIN;
    for (size_t i = 0; i < n; i++) {
        int64_t row = arena->items[ids[i]].input_coord.row;
        if (row < low) low = row;
        if (row > high) high = row;
    }
    uint64_t rows = (uint64_t)high - (uint64_t)low + 1;
    if (rows == 0 || rows > n) return false;
    size_t *at = calloc((size_t)rows + 1, sizeof(size_t));
    if (!at) return false;
    for (size_t i = 0; i < n; i++) {
        int64_t row = arena->items[ids[i]].input_coord.row;
        at[(mode == 0 ? high - row : row - low) + 1]++;
    }
    for (size_t r = 1; r <= rows; r++) at[r] += at[r - 1];
    for (size_t i = 0; i < n; i++) {
        int64_t row = arena->items[ids[i]].input_coord.row;
        tmp[at[mode == 0 ? high - row : row - low]++] = ids[i];
    }
    free(at);
    for (size_t i = 1; i < n; i++) {
        if (sort_key_compare(arena, tmp[i], tmp[i - 1], mode) < 0) return false;
    }
    memcpy(ids, tmp, n * sizeof(CharId));
    return true;
}

// Stable merge sort over the (mode) key. Ties keep their input order, matching
// the reference's stable sort_by_key.
static void stable_sort_ids(CharId *ids, size_t n, const Arena *arena, int mode) {
    if (n < 2) {
        return;
    }
    // Characters are usually queried in the order they were created, which is
    // reading order: nothing to do.
    size_t sorted = 1;
    while (sorted < n && sort_key_compare(arena, ids[sorted], ids[sorted - 1], mode) >= 0) {
        sorted++;
    }
    if (sorted == n) {
        return;
    }
    CharId *tmp = malloc(n * sizeof(CharId));
    if (!tmp) {
        return;
    }
    // Otherwise the rows are usually only in the wrong order.
    if (rows_sort(ids, n, arena, mode, tmp)) {
        free(tmp);
        return;
    }
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * width) {
            size_t mid = lo + width < n ? lo + width : n;
            size_t hi = lo + 2 * width < n ? lo + 2 * width : n;
            size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (sort_key_compare(arena, ids[j], ids[i], mode) < 0) {
                    tmp[k++] = ids[j++];
                } else {
                    tmp[k++] = ids[i++];
                }
            }
            while (i < mid) tmp[k++] = ids[i++];
            while (j < hi) tmp[k++] = ids[j++];
        }
        memcpy(ids, tmp, n * sizeof(CharId));
    }
    free(tmp);
}

void terminal_sort_by_row(const Terminal *t, CharId *ids, size_t n) {
    stable_sort_ids(ids, n, &t->arena, 2);
}

CharId *terminal_get_characters(const Terminal *t, Rng *rng, CharacterFilter filter, CharacterSort sort,
                                size_t *out_len) {
    size_t cap = 0;
    if (filter.input_chars) cap += t->input_characters_len;
    if (filter.inner_fill_chars) cap += t->inner_fill_characters_len;
    if (filter.outer_fill_chars) cap += t->outer_fill_characters_len;
    if (filter.added_chars) cap += t->added_characters_len;
    CharId *all = malloc((cap ? cap : 1) * sizeof(CharId));
    size_t n = 0;
    // With every fill included the coordinate map already has reading order.
    if (filter.input_chars && filter.inner_fill_chars && filter.outer_fill_chars && !filter.added_chars &&
        sort == CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT && cap == (size_t)t->map_right * (size_t)t->map_top) {
        size_t width = (size_t)t->map_right;
        for (size_t row = (size_t)t->map_top; row; row--) {
            memcpy(all + n, t->coord_map + row * (width + 1) + 1, width * sizeof(CharId));
            n += width;
        }
        *out_len = n;
        return all;
    }
    if (filter.input_chars && t->input_characters_len) {
        memcpy(all + n, t->input_characters, t->input_characters_len * sizeof(CharId));
        n += t->input_characters_len;
    }
    if (filter.inner_fill_chars && t->inner_fill_characters_len) {
        memcpy(all + n, t->inner_fill_characters, t->inner_fill_characters_len * sizeof(CharId));
        n += t->inner_fill_characters_len;
    }
    if (filter.outer_fill_chars && t->outer_fill_characters_len) {
        memcpy(all + n, t->outer_fill_characters, t->outer_fill_characters_len * sizeof(CharId));
        n += t->outer_fill_characters_len;
    }
    if (filter.added_chars && t->added_characters_len) {
        memcpy(all + n, t->added_characters, t->added_characters_len * sizeof(CharId));
        n += t->added_characters_len;
    }
    stable_sort_ids(all, n, &t->arena, 0);
    switch (sort) {
        case CS_RANDOM:
            rng_shuffle(rng, all, n, sizeof(CharId));
            break;
        case CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT:
            break;
        case CS_BOTTOM_TO_TOP_RIGHT_TO_LEFT:
            for (size_t i = 0; i < n / 2; i++) {
                CharId tmp = all[i];
                all[i] = all[n - 1 - i];
                all[n - 1 - i] = tmp;
            }
            break;
        case CS_BOTTOM_TO_TOP_LEFT_TO_RIGHT:
        case CS_TOP_TO_BOTTOM_RIGHT_TO_LEFT:
            stable_sort_ids(all, n, &t->arena, 1);
            if (sort == CS_TOP_TO_BOTTOM_RIGHT_TO_LEFT) {
                for (size_t i = 0; i < n / 2; i++) {
                    CharId tmp = all[i];
                    all[i] = all[n - 1 - i];
                    all[n - 1 - i] = tmp;
                }
            }
            break;
        case CS_OUTSIDE_ROW_TO_MIDDLE:
        case CS_MIDDLE_ROW_TO_OUTSIDE: {
            CharId *interleaved = malloc((n ? n : 1) * sizeof(CharId));
            size_t lo = 0, hi = n, k = 0;
            bool from_front = true;
            while (lo < hi) {
                interleaved[k++] = from_front ? all[lo++] : all[--hi];
                from_front = !from_front;
            }
            memcpy(all, interleaved, n * sizeof(CharId));
            free(interleaved);
            if (sort == CS_MIDDLE_ROW_TO_OUTSIDE) {
                for (size_t i = 0; i < n / 2; i++) {
                    CharId tmp = all[i];
                    all[i] = all[n - 1 - i];
                    all[n - 1 - i] = tmp;
                }
            }
            break;
        }
    }
    *out_len = n;
    return all;
}

// --- grouped queries ------------------------------------------------------

void charidgrouping_free(CharIdGrouping *g) {
    for (size_t i = 0; i < g->len; i++) {
        free(g->buckets[i].items);
    }
    free(g->buckets);
    g->buckets = NULL;
    g->len = 0;
}

static CharIdGrouping ordered_buckets(const CharId *chars, size_t n, int64_t first_key, int64_t last_key,
                                      const int64_t *keys) {
    CharIdGrouping out;
    out.buckets = NULL;
    out.len = 0;
    if (first_key > last_key) {
        return out;
    }
    int64_t span = last_key - first_key + 1;
    size_t bucket_count = (size_t)span;
    CharIdBucket *buckets = calloc(bucket_count, sizeof(CharIdBucket));
    if (!buckets) {
        return out;
    }
    for (size_t i = 0; i < n; i++) {
        if (keys[i] >= first_key && keys[i] <= last_key) {
            buckets[keys[i] - first_key].len++;
        }
    }
    for (size_t b = 0; b < bucket_count; b++) {
        if (buckets[b].len) {
            buckets[b].items = malloc(buckets[b].len * sizeof(CharId));
            if (!buckets[b].items) abort();
            buckets[b].len = 0;
        }
    }
    for (size_t i = 0; i < n; i++) {
        if (keys[i] >= first_key && keys[i] <= last_key) {
            CharIdBucket *bucket = &buckets[keys[i] - first_key];
            bucket->items[bucket->len++] = chars[i];
        }
    }
    for (size_t b = 0; b < bucket_count; b++) {
        if (buckets[b].len) buckets[out.len++] = buckets[b];
    }
    if (!out.len) {
        free(buckets);
        return out;
    }
    out.buckets = buckets;
    return out;
}

CharIdGrouping terminal_get_characters_grouped(const Terminal *t, CharacterFilter filter, CharacterGroup grouping) {
    size_t n = 0;
    CharId *all = terminal_get_characters(t, NULL, filter, CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);
    // reference re-sorts by (row, column) here, replacing the default (-row,col)
    stable_sort_ids(all, n, &t->arena, 1);
    int64_t *keys = malloc((n ? n : 1) * sizeof(int64_t));
    CharIdGrouping out;
    out.buckets = NULL;
    out.len = 0;
    switch (grouping) {
        case CG_COLUMN_LEFT_TO_RIGHT:
        case CG_COLUMN_RIGHT_TO_LEFT:
            for (size_t i = 0; i < n; i++) keys[i] = t->arena.items[all[i]].input_coord.column;
            out = ordered_buckets(all, n, 0, t->canvas.right, keys);
            if (grouping == CG_COLUMN_RIGHT_TO_LEFT) {
                for (size_t i = 0; i < out.len / 2; i++) {
                    CharIdBucket tmp = out.buckets[i];
                    out.buckets[i] = out.buckets[out.len - 1 - i];
                    out.buckets[out.len - 1 - i] = tmp;
                }
            }
            break;
        case CG_ROW_BOTTOM_TO_TOP:
        case CG_ROW_TOP_TO_BOTTOM:
            for (size_t i = 0; i < n; i++) keys[i] = t->arena.items[all[i]].input_coord.row;
            out = ordered_buckets(all, n, 0, t->canvas.top, keys);
            if (grouping == CG_ROW_TOP_TO_BOTTOM) {
                for (size_t i = 0; i < out.len / 2; i++) {
                    CharIdBucket tmp = out.buckets[i];
                    out.buckets[i] = out.buckets[out.len - 1 - i];
                    out.buckets[out.len - 1 - i] = tmp;
                }
            }
            break;
        case CG_DIAGONAL_BOTTOM_LEFT_TO_TOP_RIGHT:
        case CG_DIAGONAL_TOP_RIGHT_TO_BOTTOM_LEFT:
            for (size_t i = 0; i < n; i++) {
                Coord c = t->arena.items[all[i]].input_coord;
                keys[i] = c.row + c.column;
            }
            out = ordered_buckets(all, n, 0, t->canvas.top + t->canvas.right, keys);
            if (grouping == CG_DIAGONAL_TOP_RIGHT_TO_BOTTOM_LEFT) {
                for (size_t i = 0; i < out.len / 2; i++) {
                    CharIdBucket tmp = out.buckets[i];
                    out.buckets[i] = out.buckets[out.len - 1 - i];
                    out.buckets[out.len - 1 - i] = tmp;
                }
            }
            break;
        case CG_DIAGONAL_TOP_LEFT_TO_BOTTOM_RIGHT:
        case CG_DIAGONAL_BOTTOM_RIGHT_TO_TOP_LEFT:
            for (size_t i = 0; i < n; i++) {
                Coord c = t->arena.items[all[i]].input_coord;
                keys[i] = c.column - c.row;
            }
            out = ordered_buckets(all, n, t->canvas.left - t->canvas.top, t->canvas.right - t->canvas.bottom, keys);
            if (grouping == CG_DIAGONAL_BOTTOM_RIGHT_TO_TOP_LEFT) {
                for (size_t i = 0; i < out.len / 2; i++) {
                    CharIdBucket tmp = out.buckets[i];
                    out.buckets[i] = out.buckets[out.len - 1 - i];
                    out.buckets[out.len - 1 - i] = tmp;
                }
            }
            break;
        case CG_CENTER_TO_OUTSIDE:
        case CG_OUTSIDE_TO_CENTER: {
            int64_t max_distance = -1;
            for (size_t i = 0; i < n; i++) {
                Coord c = t->arena.items[all[i]].input_coord;
                int64_t d = llabs(c.column - t->canvas.text_center.column) +
                            llabs(c.row - t->canvas.text_center.row);
                keys[i] = d;
                if (d > max_distance) max_distance = d;
            }
            size_t dense_limit = n * 4 > 256 ? n * 4 : 256;
            if (max_distance >= 0 && (size_t)max_distance <= dense_limit) {
                out = ordered_buckets(all, n, 0, max_distance, keys);
            } else {
                // sparse: bucket by distinct distance, ascending
                for (size_t i = 1; i < n; i++) {
                    int64_t k = keys[i];
                    CharId id = all[i];
                    size_t j = i;
                    while (j > 0 && keys[j - 1] > k) {
                        keys[j] = keys[j - 1];
                        all[j] = all[j - 1];
                        j--;
                    }
                    keys[j] = k;
                    all[j] = id;
                }
                size_t cap = 0;
                for (size_t i = 0; i < n;) {
                    size_t j = i;
                    while (j < n && keys[j] == keys[i]) j++;
                    if (out.len == cap) {
                        cap = cap ? cap * 2 : 8;
                        out.buckets = realloc(out.buckets, cap * sizeof(CharIdBucket));
                    }
                    CharIdBucket bucket;
                    bucket.len = j - i;
                    bucket.items = malloc(bucket.len * sizeof(CharId));
                    memcpy(bucket.items, all + i, bucket.len * sizeof(CharId));
                    out.buckets[out.len++] = bucket;
                    i = j;
                }
            }
            if (grouping == CG_OUTSIDE_TO_CENTER) {
                for (size_t i = 0; i < out.len / 2; i++) {
                    CharIdBucket tmp = out.buckets[i];
                    out.buckets[i] = out.buckets[out.len - 1 - i];
                    out.buckets[out.len - 1 - i] = tmp;
                }
            }
            break;
        }
    }
    free(keys);
    free(all);
    return out;
}

Color *terminal_get_input_colors(const Terminal *t, Rng *rng, ColorSort sort, size_t *out_len) {
    size_t n = t->input_colors_frequency.len;
    ColorFreqEntry *entries = malloc((n ? n : 1) * sizeof(ColorFreqEntry));
    memcpy(entries, t->input_colors_frequency.items, n * sizeof(ColorFreqEntry));
    if (sort == COLOR_SORT_RANDOM) {
        rng_shuffle(rng, entries, n, sizeof(ColorFreqEntry));
    } else {
        bool desc = sort == COLOR_SORT_MOST_TO_LEAST;
        // stable insertion sort by count, descending or ascending
        for (size_t i = 1; i < n; i++) {
            ColorFreqEntry e = entries[i];
            size_t j = i;
            while (j > 0 && (desc ? entries[j - 1].count < e.count : entries[j - 1].count > e.count)) {
                entries[j] = entries[j - 1];
                j--;
            }
            entries[j] = e;
        }
    }
    Color *out = malloc((n ? n : 1) * sizeof(Color));
    for (size_t i = 0; i < n; i++) {
        out[i] = entries[i].color;
    }
    free(entries);
    *out_len = n;
    return out;
}

bool terminal_resize_settled(Terminal *t) {
    const double QUIET = 0.05;
    if (take_terminal_resize()) {
        t->repaint = true;
        t->resize_seen = true;
        t->resize_seen_time = monotonic_seconds();
    }
    if (!t->resize_seen) {
        return false;
    }
    if (monotonic_seconds() - t->resize_seen_time >= QUIET) {
        t->resize_seen = false;
    } else {
        return false;
    }
    if (t->config.ignore_terminal_dimensions) {
        return false;
    }
    int64_t width = 0;
    int64_t height = 0;
    terminal_get_dimensions(&width, &height);
    if (width == t->terminal_width && height == t->terminal_height) {
        return false;
    }
    Layout next = compute_layout(&t->config, t->input_line_lengths, t->input_line_lengths_len, width, height);
    return next.canvas_height != t->layout.canvas_height || next.canvas_width != t->layout.canvas_width ||
           next.column_offset != t->layout.column_offset || next.row_offset != t->layout.row_offset ||
           next.visible_top != t->layout.visible_top || next.visible_bottom != t->layout.visible_bottom ||
           next.visible_right != t->layout.visible_right || next.visible_left != t->layout.visible_left;
}