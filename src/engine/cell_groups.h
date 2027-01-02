// Groups of cells that start together and then play a short run of looks in
// place, painted straight into the grid (terminal_take_grid) with no scene,
// event or active-set entry per character.
#ifndef GLYPHFX_CELL_GROUPS_H
#define GLYPHFX_CELL_GROUPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/animation.h"
#include "engine/terminal.h"
#include "utils/easing.h"
#include "utils/graphics.h"

// Whether every input character wears the looks an effect gives it: under
// dynamic handling, or always with input colours, they depend on the character.
bool cells_wear_looks(const Terminal *t);

// gradient_build_coordinate_color_mapping as positions in the spectrum, found
// as they are asked for. The gradient is borrowed.
typedef struct {
    const Gradient *gradient;
    GradientDirection direction;
    int64_t bottom, top, left, right;
    uint32_t *known;  // position + 1 by row, column or diagonal; 0 = not found yet
} TextGradient;

int text_gradient_init(TextGradient *m, const Gradient *gradient, const Canvas *canvas, GradientDirection direction);
void text_gradient_free(TextGradient *m);
// SIZE_MAX when the coordinate has no colour.
size_t text_gradient_at(TextGradient *m, Coord coord);

// The look of a symbol in a colour; 0 when it cannot be made.
VisualHandle cell_look(const Terminal *t, SymbolId symbol, const Color *color);

// The looks a symbol shows on its way to a final colour, made once for each
// (symbol, final colour). All runs have the same length. The colours on the way
// come from `shades`, for the final colour's position.
typedef int (*ShadesFn)(const void *from, size_t color, Gradient *out);

typedef struct {
    uint64_t key;  // symbol << 32 | colour; no symbol is 0
    uint32_t start;
} LookRunEntry;

typedef struct {
    const Terminal *terminal;
    ShadesFn shades;
    const void *from;
    size_t n_colors;
    VisualParams **params;  // by colour: one per step, resolved for the terminal
    size_t run_len;
    VisualHandle *looks;
    size_t used, cap;
    bool *changes;  // by step: some run looks different from the step before
    LookRunEntry *entries;
    size_t entries_len, entries_mask;
} LookRuns;

int group_runs_init(LookRuns *r, const Terminal *t, size_t run_len, size_t n_colors, ShadesFn shades,
                   const void *from);
void group_runs_free(LookRuns *r);
// Sets where the run starts in r->looks. `before` shows until the first look
// that could be made.
int group_runs_get(LookRuns *r, SymbolId symbol, size_t color, VisualHandle before, uint32_t *start);

// The run of every input character, in t->input_characters order, with its
// coordinate. The caller frees both lists, also after a failure.
int group_runs_for_input(LookRuns *r, TextGradient *colors, Coord **coords, uint32_t **starts);

typedef struct {
    uint32_t row, column;
    uint32_t at;  // the effect's own: where the cell's looks are
} PaintCell;

// The groups of terminal_get_characters_grouped, as cells. Characters off the
// screen count towards a group but have no cell.
typedef struct {
    PaintCell *cells;  // one group after another
    size_t *ends;
    size_t len;
} CellGroups;

// Coordinates lie in the canvas; at[i] becomes the i-th cell's `at`.
int cell_groups_init(CellGroups *g, const Terminal *t, const Coord *coords, const uint32_t *at, size_t n,
                     CharacterGroup grouping);
void cell_groups_free(CellGroups *g);
static inline const PaintCell *cell_groups_begin(const CellGroups *g, size_t group) {
    return g->cells + (group ? g->ends[group - 1] : 0);
}
static inline const PaintCell *cell_groups_end(const CellGroups *g, size_t group) {
    return g->cells + g->ends[group];
}

// How many of `len` groups an easing has reached, as sequence_easer_step counts.
static inline size_t eased_groups(EasingTracker *tracker, size_t len) {
    return (size_t)(int64_t)(easing_tracker_step(tracker) * (double)len);
}

// Plays each group's runs from the tick it starts, every look for `duration`
// ticks. Groups and runs are borrowed.
typedef struct {
    const CellGroups *groups;
    const LookRuns *runs;
    uint64_t duration;
    uint64_t now;
    uint64_t *started;  // by group: its first tick, 0 when it is not playing
    size_t first, end;  // the groups that may be playing
    size_t playing;
} GroupPlayer;

int group_player_init(GroupPlayer *p, const CellGroups *groups, const LookRuns *runs, int64_t duration);
void group_player_free(GroupPlayer *p);
// From the next tick on.
void group_player_start(GroupPlayer *p, size_t group);
// Stops the group and empties its cells.
void group_player_remove(GroupPlayer *p, Terminal *t, size_t group);
void group_player_tick(GroupPlayer *p, Terminal *t);

#endif