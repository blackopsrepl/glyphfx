// The looks a character would show, for effects that paint cells themselves
// (terminal_take_grid) and give most characters no scenes.
#ifndef GLYPHFX_LOOKS_H
#define GLYPHFX_LOOKS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/animation.h"
#include "engine/character.h"
#include "engine/terminal.h"

// True when the character's input colours replace every colour it is given, so
// its looks cannot be shared (--existing-color-handling always).
static inline bool look_is_own(const EffectCharacter *ch) {
    return ch->animation.existing_color_handling == EXISTING_COLOR_ALWAYS && ch->uses_input_preexisting_colors;
}
// What a scene frame of this symbol and these colours shows for the character.
VisualHandle look_make(const EffectCharacter *ch, SymbolId symbol, const ColorPair *colors);
VisualHandle look_make_fg(const EffectCharacter *ch, SymbolId symbol, const Color *fg);

// Frame runs by symbol and colours, each built for the first character that
// needs it. Zeroed is empty.
typedef struct {
    SymbolId symbol;  // 0 when empty
    ColorPair colors;
    FrameRun run;
} LookRun;
typedef struct {
    LookRun *slots;
    size_t cap;  // power of two
    size_t used;
} LookRuns;
// Adds the frames to a new scene of the character. Returns 0 on success.
typedef int (*LookFill)(Scene *scene, const char *symbol, const ColorPair *colors, void *arg);
// The run for the character's own symbol in these colours. Returns 0 on success.
int look_runs_get(LookRuns *runs, EffectCharacter *ch, const ColorPair *colors, LookFill fill, void *arg,
                  FrameRun *out);
void look_runs_free(LookRuns *runs);

// Fades the symbols from one colour to the given foreground and background,
// whichever there are. Returns 0 on success.
int look_fade(Scene *scene, const char *const *symbols, size_t n_symbols, int64_t duration, Color from,
              const ColorPair *to, int64_t steps);

// terminal_paint for a loop over many cells: the grid's pointers are held by
// value, so the stores cannot force them to be read again. Valid for one frame.
typedef struct {
    VisualHandle *shown;
    uint8_t *block_dirty;
    uint8_t *row_dirty;
    size_t width;
    size_t stride;
} CellPainter;
static inline CellPainter cell_painter(Terminal *t) {
    return (CellPainter){t->cell_visual, t->block_dirty, t->row_dirty, t->cache_width, t->dirty_stride};
}
static inline void cell_paint(const CellPainter *p, size_t row, size_t column, VisualHandle look) {
    size_t cell = row * p->width + column;
    if (p->shown[cell] == look) return;
    p->shown[cell] = look;
    p->block_dirty[row * p->stride + column / CELL_BLOCK] = 1;
    p->row_dirty[row] = 1;
}

#endif