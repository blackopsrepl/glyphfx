// Arithmetic for effects that walk characters along paths themselves and paint
// the result (terminal_take_grid): the same numbers as engine/motion.c, without
// a path, a character or a call per step.
#ifndef GLYPHFX_PAINT_PATH_H
#define GLYPHFX_PAINT_PATH_H

#include <float.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/terminal.h"

// The visible part of the canvas as cell numbers, row by row from the bottom
// left. Everything outside it is one more cell, `off`: grids have room for it,
// so it can be written like any other, and it is never shown.
typedef struct {
    int32_t left, bottom;  // the canvas coordinate of the first visible cell
    uint32_t columns, rows;
    uint32_t first;
    uint32_t stride;
    uint32_t off;
} PaintView;

// Call after terminal_take_grid.
static inline PaintView paint_view(const Terminal *t) {
    PaintView v = {0};
    v.stride = (uint32_t)t->cache_width;
    v.off = (uint32_t)(t->cache_width * t->cache_height);
    if (t->visible_bottom > t->visible_top || t->visible_left > t->visible_right) return v;
    v.left = (int32_t)(t->visible_left - t->canvas_column_offset);
    v.bottom = (int32_t)(t->visible_bottom - t->canvas_row_offset);
    v.columns = (uint32_t)(t->visible_right - t->visible_left + 1);
    v.rows = (uint32_t)(t->visible_top - t->visible_bottom + 1);
    v.first = (uint32_t)(t->visible_bottom - 1) * v.stride + (uint32_t)(t->visible_left - 1);
    return v;
}

// Whether coordinates and cell numbers fit the 32 bits used here.
static inline bool paint_view_fits(const Terminal *t) {
    const int64_t most = 1 << 14;
    return t->canvas.right <= most && t->canvas.top <= most && t->visible_right <= most && t->visible_top <= most;
}

static inline uint32_t paint_cell(const PaintView *v, int32_t column, int32_t row) {
    uint32_t x = (uint32_t)column - (uint32_t)v->left;
    uint32_t y = (uint32_t)row - (uint32_t)v->bottom;
    return x < v->columns && y < v->rows ? v->first + y * v->stride + x : v->off;
}

// py_round_half_even for values well inside 32 bits. Adding 1.5 * 2^52 leaves
// no bits for a fraction, so the addition itself rounds half to even; that
// needs doubles that are not computed in a wider format.
static inline int32_t paint_round(double x) {
#if FLT_EVAL_METHOD == 0
    return (int32_t)((x + 0x1.8p52) - 0x1.8p52);
#else
    return (int32_t)nearbyint(x);
#endif
}

// One axis of find_coord_on_line.
static inline int32_t paint_between(double from, double to, double t) {
    return paint_round((1.0 - t) * from + t * to);
}

// Shows a grid of cache_width * cache_height looks.
static inline void paint_grid(Terminal *t, const VisualHandle *grid) {
    for (size_t row = 0; row < t->cache_height; row++) {
        terminal_paint_row(t, row, grid + row * t->cache_width);
    }
}

#endif