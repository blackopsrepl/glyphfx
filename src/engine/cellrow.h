// The inner loops over rows of cells: comparing, replacing and formatting them.
// Each has an AVX2 build, chosen when the CPU has it, and a portable one.
//
// A cell holds the handle of the look it shows, or 0 for a blank. Cells are
// formatted in blocks of CELL_BLOCK, and a byte per block says whether one of
// its cells changed.
#ifndef GLYPHFX_CELLROW_H
#define GLYPHFX_CELLROW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/visual.h"

#define CELL_BLOCK 4u
// Bytes formatting may write past the cells it formats.
#define CELL_OVERRUN 32u

struct Terminal;

typedef struct {
    // Brings the bytes of every dirty row up to date with its cells.
    void (*render)(struct Terminal *t);
    // Marks the blocks in which now and was differ; returns whether any do.
    bool (*compare)(uint8_t *dirty, const VisualHandle *now, const VisualHandle *was, size_t n);
    // The same, and puts looks in the place of shown.
    bool (*replace)(uint8_t *dirty, VisualHandle *shown, const VisualHandle *looks, size_t n);
} CellRowOps;

const CellRowOps *cellrow_ops(void);

// Gathers a row's dirty bytes into one bit per block and clears them; returns
// the number of dirty blocks. n is a multiple of 16, and bits has room for a
// word more than it takes, which is zeroed.
size_t cellrow_take_dirty(uint8_t *dirty, size_t n, uint64_t *bits);

// The bytes a cell takes: a blank is a space.
static inline size_t cell_length(VisualHandle h) {
    return visual_len(h) + (h == 0);
}

#endif