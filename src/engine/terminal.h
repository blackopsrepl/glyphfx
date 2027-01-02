// Terminal: config, canvas assembly, character queries, renderer, tty writer.
// Ported from the reference engine/terminal.py. A single Terminal owns both the
// simulation and the tty side.
#ifndef GLYPHFX_TERMINAL_H
#define GLYPHFX_TERMINAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "engine/animation.h"
#include "engine/canvas.h"
#include "engine/cellrow.h"
#include "engine/character.h"
#include "engine/input.h"
#include "utils/clock.h"
#include "utils/graphics.h"

typedef struct Terminal Terminal;

typedef struct TerminalConfig {
    int64_t tab_width;
    bool xterm_colors;
    bool no_color;
    Color terminal_background_color;
    ExistingColorHandling existing_color_handling;
    bool wrap_text;
    int64_t frame_rate;
    int64_t canvas_width;
    int64_t canvas_height;
    Anchor anchor_canvas;
    Anchor anchor_text;
    bool ignore_terminal_dimensions;
    bool reuse_canvas;
    bool no_eol;
    bool no_restore_cursor;
} TerminalConfig;

void terminal_config_default(TerminalConfig *config);

typedef enum {
    CS_RANDOM,
    CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT,
    CS_BOTTOM_TO_TOP_RIGHT_TO_LEFT,
    CS_BOTTOM_TO_TOP_LEFT_TO_RIGHT,
    CS_TOP_TO_BOTTOM_RIGHT_TO_LEFT,
    CS_OUTSIDE_ROW_TO_MIDDLE,
    CS_MIDDLE_ROW_TO_OUTSIDE,
} CharacterSort;

typedef struct {
    bool input_chars;
    bool inner_fill_chars;
    bool outer_fill_chars;
    bool added_chars;
} CharacterFilter;

typedef enum {
    CG_COLUMN_LEFT_TO_RIGHT,
    CG_COLUMN_RIGHT_TO_LEFT,
    CG_ROW_TOP_TO_BOTTOM,
    CG_ROW_BOTTOM_TO_TOP,
    CG_DIAGONAL_BOTTOM_LEFT_TO_TOP_RIGHT,
    CG_DIAGONAL_TOP_RIGHT_TO_BOTTOM_LEFT,
    CG_DIAGONAL_TOP_LEFT_TO_BOTTOM_RIGHT,
    CG_DIAGONAL_BOTTOM_RIGHT_TO_TOP_LEFT,
    CG_CENTER_TO_OUTSIDE,
    CG_OUTSIDE_TO_CENTER,
} CharacterGroup;

typedef enum {
    COLOR_SORT_LEAST_TO_MOST,
    COLOR_SORT_MOST_TO_LEAST,
    COLOR_SORT_RANDOM,
} ColorSort;

typedef struct {
    CharId *items;
    size_t len;
} CharIdBucket;

typedef struct {
    CharIdBucket *buckets;
    size_t len;
} CharIdGrouping;

// Compact per-character render record: the grid walk and the record replay
// read this instead of dereferencing the arena's record per character, and
// the hooks that feed the change log maintain it. Rebuilt from the arena when
// the arena grows or the render geometry changes.
typedef struct {
    Coord coord;
    int64_t layer;
    uint32_t character_id;
    VisualHandle vis;
    bool visible;
} RenderMirror;

void charidgrouping_free(CharIdGrouping *g);

CharacterFilter character_filter_default(void);
// Returns a malloc'd, ordered character list (caller frees).
CharId *terminal_get_characters(const Terminal *t, Rng *rng, CharacterFilter filter, CharacterSort sort,
                                size_t *out_len);
// Sorts by input row, ascending, keeping the given order within a row.
void terminal_sort_by_row(const Terminal *t, CharId *ids, size_t n);
CharIdGrouping terminal_get_characters_grouped(const Terminal *t, CharacterFilter filter, CharacterGroup grouping);
// Returns a malloc'd color list (caller frees).
Color *terminal_get_input_colors(const Terminal *t, Rng *rng, ColorSort sort, size_t *out_len);

typedef struct {
    int64_t canvas_height;
    int64_t canvas_width;
    int64_t column_offset;
    int64_t row_offset;
    int64_t visible_top;
    int64_t visible_bottom;
    int64_t visible_right;
    int64_t visible_left;
} Layout;

// render_cells of a cell nobody occupies; a CharId never collides with it (the
// arena is far smaller than 2^32).
#define RENDER_EMPTY UINT32_MAX

struct Terminal {
    TerminalConfig config;
    Canvas canvas;
    Arena arena;
    uint32_t next_character_id;
    ColorFrequency input_colors_frequency;
    int64_t terminal_width;
    int64_t terminal_height;
    Layout layout;
    int64_t *input_line_lengths;
    size_t input_line_lengths_len;
    int64_t canvas_column_offset;
    int64_t canvas_row_offset;
    int64_t visible_top;
    int64_t visible_bottom;
    int64_t visible_right;
    int64_t visible_left;
    CharId *input_characters;
    size_t input_characters_len;
    CharId *added_characters;
    size_t added_characters_len, added_characters_cap;
    // Dense coordinate map over [1..map_right] x [1..map_top]; CHAR_ID_NONE
    // when empty. The reference uses an unordered map, but its keys are always
    // in-canvas coordinates, so a dense table is behaviorally identical.
    CharId *coord_map;
    int64_t map_right;
    int64_t map_top;
    CharId *inner_fill_characters;
    size_t inner_fill_characters_len;
    CharId *outer_fill_characters;
    size_t outer_fill_characters_len;
    RenderMirror *render_mirror;  // per arena slot; see RenderMirror
    size_t render_mirror_len;
    CharId *visible_characters;
    size_t visible_characters_len, visible_characters_cap;
    uint32_t *visible_positions;  // per character: its place in there plus 1, or 0
    size_t visible_positions_len;
    // Incremental grid state: which character owns each cell, the characters
    // in it, and each character's place in those lists. When mutations are few,
    // the change log maintains it and the paint walk is skipped entirely. None
    // of it exists while an effect paints the grid itself.
    uint32_t *render_cells;  // per cell: the owner, or RENDER_EMPTY
    int32_t *cell_head;      // per cell: first occupant, or -1
    int32_t *cell_next;      // per character: next occupant in its cell
    int32_t *cell_prev;      // and the one before it, -1 for the first: effects
                             // pile thousands of characters on one cell
    int32_t *cell_of_char;   // per character: its cell, or -1
    size_t grid_chars_len;
    bool grid_ready;
    bool lists_valid;
    bool want_lists;
    bool grid_incremental;
    size_t walk_frames;
    size_t replay_run;  // frames replayed since the last overflow
    bool probing;
    // What each cell shows: a look, or 0 for a space. A write that changes one
    // marks its block of cells and its row, so the renderer finds what to format
    // without copying or rescanning the grid.
    VisualHandle *cell_visual;
    VisualHandle *previous_cell_visual;  // scratch grid for full-walk row comparison
    const CellRowOps *cell_ops;
    size_t cache_width;
    size_t cache_height;
    uint8_t *row_dirty;
    uint8_t *block_dirty;     // dirty_stride bytes a row, a multiple of 16
    size_t dirty_stride;
    bool all_rows_dirty;
#ifdef _WIN32
    size_t packed_prefix;
    size_t repack_rows;  // dirty suffix in top-to-bottom wire order
    bool packed_valid;
#endif
    // Each row's formatted bytes, kept until it changes. A row that is rebuilt
    // goes into the spare buffer, and its old one becomes the spare.
    char *row_store;          // cache_height + 1 buffers of row_room bytes
    size_t row_room;
    uint32_t row_longest;     // the longest look they have room for
    uint32_t longest;         // the longest the grid may hold
    uint32_t *row_offs;       // per buffer: where each block starts, and the end
    uint32_t *row_slot;       // per row: its buffer
    uint32_t spare_slot;
    size_t *row_lens;
    size_t row_blocks;
    uint64_t *block_bits;     // scratch: a row's dirty blocks
    bool frame_rows_mode;   // render into row buffers and emit with writev
    bool cells_only;        // frames stop at the cell grid: a pipeline formats them
    bool rows_only;         // the pipeline's side: format the grid as it stands
    // What a terminal shows, for terminal_emit_changes: per cell the handle last
    // drawn, 0 for a space, SHOWN_UNKNOWN before the first drawing.
    VisualHandle *shown;
    bool repaint;           // the window changed: draw every cell again
    bool painted;           // an effect draws the grid itself (terminal_take_grid)
    bool sparse;  // this painter only writes individual cells
    uint32_t *updates;  // pairs of cell index and look, borrowed from the pipeline
    size_t updates_len, updates_cap;
    uint64_t *row_masks;  // writer-only, for rows of at most 64 blocks
    StrBuf output_buffer;  // reused across frames
    struct iovec *frame_iov;
    size_t frame_iov_cap;
    char *move_cursor_to_top;
    int64_t frame_rate;
    double last_time_printed;
    Clock clock;
    bool resize_seen;
    double resize_seen_time;
};

// Builds the terminal (preprocess + canvas + fill + neighbors). Returns 0 on
// success, or a PreprocessError via *err. On success *err->status == OK.
int terminal_new(Terminal *t, const char *input_data, const TerminalConfig *config, PreprocessError *err);
void terminal_free(Terminal *t);

CharId terminal_get_character_by_input_coord(const Terminal *t, Coord coord);
CharId terminal_add_character(Terminal *t, const char *symbol, Coord coord);
void terminal_set_character_visibility(Terminal *t, CharId id, bool is_visible);

// Refreshes the cell buffer and returns the frame string (rows top-first,
// '\n'-joined). Caller frees.
const char *terminal_get_formatted_output_string(Terminal *t);

// --- painting without characters ---
// For an effect whose characters move or change look in groups: it takes the
// grid over and writes looks into it, and the characters are no longer drawn.
// Rows and columns count visible cells from the bottom left, from 0.
void terminal_take_grid(Terminal *t);
// The visible cell of a canvas coordinate; false when it is off the screen.
bool terminal_cell_at(const Terminal *t, Coord coord, size_t *row, size_t *column);
// Replaces a row: cache_width looks, 0 for an empty cell.
void terminal_paint_row(Terminal *t, size_t row, const VisualHandle *looks);
static inline void terminal_paint(Terminal *t, size_t row, size_t column, VisualHandle look) {
    size_t cell = row * t->cache_width + column;
    if (t->cell_visual[cell] == look) return;
    t->cell_visual[cell] = look;
    t->block_dirty[row * t->dirty_stride + column / CELL_BLOCK] = 1;
    t->row_dirty[row] = 1;
}

// Sparse painters already know which cells changed. Send that list directly
// instead of rediscovering the changed blocks by scanning whole rows.
static inline void terminal_paint_cell(Terminal *t, size_t cell, VisualHandle look) {
    if (t->cell_visual[cell] == look) return;
    if (!t->updates) {
        terminal_paint(t, cell / t->cache_width, cell % t->cache_width, look);
        return;
    }
    t->cell_visual[cell] = look;
    if (t->updates_len < t->updates_cap) {
        t->updates[t->updates_len++] = (uint32_t)cell;
        t->updates[t->updates_len++] = look;
    } else {
        t->all_rows_dirty = true;
    }
}

// --- tty side ---
void terminal_prep_canvas(Terminal *t, FILE *out);
void terminal_restore_cursor(Terminal *t, FILE *out, const char *end_symbol);
void terminal_print_frame(Terminal *t, FILE *out, const char *output_string);
// Render the frame into the per-row buffers (frame_rows_mode) and emit the
// rows with one writev, so the frame is never assembled into one string.
void terminal_render_rows(Terminal *t);
// An empty grid with row buffers and no characters, in a zeroed Terminal.
void terminal_view_init(Terminal *view, int64_t width, int64_t height);
int terminal_emit_frame(Terminal *t, FILE *out);
// Writes only the cells that differ from what the terminal shows, leaving the
// screen and cursor as the whole frame would. Needs cells_only frames. A symbol
// that may not be one column wide ends this for the run: that frame and the
// ones after it are written whole, and cells_only is cleared.
int terminal_emit_changes(Terminal *t, FILE *out);
void terminal_enforce_framerate(Terminal *t);
void terminal_reset_canvas_area(Terminal *t, FILE *out);
// True when a resize has settled and would move the layout (tty-only callers).
bool terminal_resize_settled(Terminal *t);

// shutil.get_terminal_size semantics: COLUMNS/LINES win; else the tty; else 80x24.
void terminal_get_dimensions(int64_t *width, int64_t *height);

#endif