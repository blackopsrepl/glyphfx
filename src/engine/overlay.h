// A painted grid with characters at rest and others moving over them.
//
// For effects that took the grid over (terminal_take_grid). Each visible cell
// remembers what rests there; movers are put on again every frame. The highest
// rank in a cell is drawn, so give ranks in the order of (layer, character_id),
// from 1. Only cells that changed or held a mover are looked at.
#ifndef GLYPHFX_OVERLAY_H
#define GLYPHFX_OVERLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/terminal.h"

#define OVERLAY_NOWHERE UINT32_MAX

typedef struct {
    uint32_t rank;  // 0 when nothing is here
    VisualHandle look;
} OverlayCell;

typedef struct {
    Terminal *terminal;
    uint32_t width;         // of the grid's rows
    uint32_t columns, rows;  // the part of the grid the canvas shows in
    uint32_t first;          // its first cell, and that cell's canvas coordinate
    int64_t left, bottom;
    OverlayCell *rest;
    OverlayCell *moving;  // this frame's
    bool *listed;
    uint32_t *changed;  // the cells to look at in overlay_show
    size_t changed_len;
} Overlay;

// Takes the grid over. Returns -1 when out of memory.
int overlay_init(Overlay *s, Terminal *t);
void overlay_free(Overlay *s);
// Draws the frame and lifts the movers off.
void overlay_show(Overlay *s);

static inline uint32_t overlay_cell(const Overlay *s, int64_t column, int64_t row) {
    uint64_t x = (uint64_t)(column - s->left);
    uint64_t y = (uint64_t)(row - s->bottom);
    return x < s->columns && y < s->rows ? s->first + (uint32_t)y * s->width + (uint32_t)x : OVERLAY_NOWHERE;
}

static inline void overlay_touch(Overlay *s, uint32_t cell) {
    if (!s->listed[cell]) {
        s->listed[cell] = true;
        s->changed[s->changed_len++] = cell;
    }
}

// What rests in the cell from now on; rank 0 for nothing.
static inline void overlay_rest(Overlay *s, uint32_t cell, uint32_t rank, VisualHandle look) {
    if (cell == OVERLAY_NOWHERE) return;
    s->rest[cell] = (OverlayCell){rank, look};
    overlay_touch(s, cell);
}

static inline void overlay_move(Overlay *s, uint32_t cell, uint32_t rank, VisualHandle look) {
    if (cell == OVERLAY_NOWHERE || s->moving[cell].rank > rank) return;
    s->moving[cell] = (OverlayCell){rank, look};
    overlay_touch(s, cell);
}

#endif