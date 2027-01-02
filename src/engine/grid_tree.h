// Spanning trees over the canvas grid, for effects that only need the order in
// which characters join. They draw what PrimsSimple and PrimsWeighted
// (utils/spanning_tree.h) draw, on byte maps instead of the characters' records.
#ifndef GLYPHFX_GRID_TREE_H
#define GLYPHFX_GRID_TREE_H

#include <stdbool.h>
#include <stddef.h>

#include "engine/ctx.h"

// PrimsSimple's link order from `start`, within the text boundary. The start's
// own draws are the caller's. Returns -1 when out of memory; *order is malloc'd.
int grid_tree_link_order(EngineCtx *ctx, Coord start, CharId **order, size_t *len);

// A tree's characters by distance from one of them: layer d is
// chars[ends[d - 1]] up to chars[ends[d]].
typedef struct {
    CharId *chars;
    size_t *ends;
    size_t layers;
} TreeLayers;

// Builds PrimsWeighted's tree and walks it breadth first from a random
// character, all draws included.
int grid_tree_weighted_layers(EngineCtx *ctx, bool within_text_boundary, TreeLayers *out);
void tree_layers_free(TreeLayers *layers);

#endif