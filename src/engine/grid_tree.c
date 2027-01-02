#include "engine/grid_tree.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define WEIGHTS 100

// A rectangle of the canvas with a border of closed cells around it, so a
// neighbour needs no bounds test.
typedef struct {
    int64_t left, bottom;
    size_t width, height;
    size_t stride;
    size_t cells;
    uint8_t *closed;  // the border, and every cell that joined the tree
    ptrdiff_t toward[4];  // north, east, south, west: the order neighbours are listed in
} Grid;

typedef struct {
    uint32_t from, to;
} Link;

typedef struct {
    Link *items;
    size_t len, cap;
} LinkBucket;

static int grid_init(Grid *g, const Canvas *c, bool within_text_boundary) {
    g->left = within_text_boundary ? c->text_left : c->left;
    g->bottom = within_text_boundary ? c->text_bottom : c->bottom;
    g->width = (size_t)((within_text_boundary ? c->text_right : c->right) - g->left + 1);
    g->height = (size_t)((within_text_boundary ? c->text_top : c->top) - g->bottom + 1);
    g->stride = g->width + 2;
    g->cells = g->stride * (g->height + 2);
    g->closed = malloc(g->cells);
    if (!g->closed) return -1;
    memset(g->closed, 1, g->cells);
    for (size_t row = 1; row <= g->height; row++) {
        memset(g->closed + row * g->stride + 1, 0, g->width);
    }
    g->toward[0] = (ptrdiff_t)g->stride;
    g->toward[1] = 1;
    g->toward[2] = -(ptrdiff_t)g->stride;
    g->toward[3] = -1;
    return 0;
}

static uint32_t grid_cell(const Grid *g, Coord coord) {
    return (uint32_t)((size_t)(coord.row - g->bottom + 1) * g->stride + (size_t)(coord.column - g->left + 1));
}

static CharId grid_char(const Grid *g, const Terminal *t, uint32_t cell) {
    int64_t row = (int64_t)(cell / g->stride) - 1 + g->bottom;
    int64_t column = (int64_t)(cell % g->stride) - 1 + g->left;
    return terminal_get_character_by_input_coord(t, coord_new(column, row));
}

static size_t open_neighbors(const Grid *g, uint32_t cell, uint32_t out[4]) {
    size_t n = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t next = (uint32_t)((ptrdiff_t)cell + g->toward[i]);
        out[n] = next;
        n += !g->closed[next];
    }
    return n;
}

int grid_tree_link_order(EngineCtx *ctx, Coord start, CharId **order, size_t *len) {
    Grid g;
    if (grid_init(&g, &ctx->terminal.canvas, true) != 0) return -1;
    size_t n = g.width * g.height;
    CharId *out = malloc(n * sizeof(CharId));
    uint32_t *edges = malloc(n * sizeof(uint32_t));  // a cell is listed at most once
    if (!out || !edges) {
        free(out);
        free(edges);
        free(g.closed);
        return -1;
    }
    size_t linked = 0;
    size_t edges_len = 1;
    edges[0] = grid_cell(&g, start);
    g.closed[edges[0]] = 1;
    out[linked++] = grid_char(&g, &ctx->terminal, edges[0]);
    while (edges_len) {
        size_t at = (size_t)rng_randrange(&ctx->rng, 0, (int64_t)edges_len);
        uint32_t cell = edges[at];
        edges_len--;
        memmove(edges + at, edges + at + 1, (edges_len - at) * sizeof(uint32_t));
        uint32_t open[4];
        size_t count = open_neighbors(&g, cell, open);
        if (!count) continue;
        uint32_t next = open[rng_randrange(&ctx->rng, 0, (int64_t)count)];
        g.closed[next] = 1;
        out[linked++] = grid_char(&g, &ctx->terminal, next);
        if (count > 1) edges[edges_len++] = cell;
        if (open_neighbors(&g, next, open)) edges[edges_len++] = next;
    }
    free(edges);
    free(g.closed);
    *order = out;
    *len = linked;
    return 0;
}

// Lowers *lowest to the lightest link added.
static int add_links(const Grid *g, const uint8_t *weights, LinkBucket *buckets, uint32_t cell, size_t *lowest) {
    uint32_t open[4];
    size_t count = open_neighbors(g, cell, open);
    for (size_t i = 0; i < count; i++) {
        size_t weight = weights[open[i]];
        LinkBucket *b = &buckets[weight];
        if (weight < *lowest) *lowest = weight;
        if (b->len == b->cap) {
            size_t cap = b->cap ? b->cap * 2 : 32;
            Link *grown = realloc(b->items, cap * sizeof(Link));
            if (!grown) return -1;
            b->items = grown;
            b->cap = cap;
        }
        b->items[b->len++] = (Link){cell, open[i]};
    }
    return 0;
}

// Joins every cell to the tree; joined[] gets a bit per direction a cell is
// linked in.
static int grow_weighted(Grid *g, Rng *rng, const uint8_t *weights, uint32_t start, uint8_t *joined) {
    LinkBucket buckets[WEIGHTS];
    memset(buckets, 0, sizeof(buckets));
    g->closed[start] = 1;
    size_t lowest = WEIGHTS;
    int rc = add_links(g, weights, buckets, start, &lowest);
    while (rc == 0) {
        while (lowest < WEIGHTS && !buckets[lowest].len) lowest++;
        if (lowest == WEIGHTS) break;
        LinkBucket *b = &buckets[lowest];
        size_t at = (size_t)rng_randrange(rng, 0, (int64_t)b->len);
        Link link = b->items[at];
        b->len--;
        memmove(b->items + at, b->items + at + 1, (b->len - at) * sizeof(Link));
        if (g->closed[link.to]) continue;
        g->closed[link.to] = 1;
        for (int i = 0; i < 4; i++) {
            if ((uint32_t)((ptrdiff_t)link.from + g->toward[i]) == link.to) {
                joined[link.from] |= (uint8_t)(1 << i);
                joined[link.to] |= (uint8_t)(1 << (i ^ 2));
                break;
            }
        }
        rc = add_links(g, weights, buckets, link.to, &lowest);
    }
    for (size_t i = 0; i < WEIGHTS; i++) free(buckets[i].items);
    return rc;
}

int grid_tree_weighted_layers(EngineCtx *ctx, bool within_text_boundary, TreeLayers *out) {
    const Canvas *canvas = &ctx->terminal.canvas;
    memset(out, 0, sizeof(*out));
    Grid g;
    if (grid_init(&g, canvas, within_text_boundary) != 0) return -1;
    size_t n = g.width * g.height;
    uint8_t *weights = malloc(g.cells);
    uint8_t *joined = calloc(g.cells, 1);
    uint32_t *queue = malloc(n * sizeof(uint32_t));
    out->chars = malloc(n * sizeof(CharId));
    out->ends = malloc(n * sizeof(size_t));
    int rc = weights && joined && queue && out->chars && out->ends ? 0 : -1;
    if (rc == 0) {
        uint32_t start = grid_cell(&g, canvas_random_coord(canvas, &ctx->rng, false, within_text_boundary));
        // Every character of the canvas draws a weight, in reading order.
        for (int64_t row = canvas->top; row >= canvas->bottom; row--) {
            bool inside = row >= g.bottom && row < g.bottom + (int64_t)g.height;
            for (int64_t column = canvas->left; column <= canvas->right; column++) {
                uint8_t weight = (uint8_t)rng_randint(&ctx->rng, 0, WEIGHTS - 1);
                if (inside && column >= g.left && column < g.left + (int64_t)g.width) {
                    weights[grid_cell(&g, coord_new(column, row))] = weight;
                }
            }
        }
        queue[0] = grid_cell(&g, canvas_random_coord(canvas, &ctx->rng, false, within_text_boundary));
        rc = grow_weighted(&g, &ctx->rng, weights, start, joined);
    }
    if (rc == 0) {
        size_t len = 1;
        size_t at = 0;
        while (at < len) {
            size_t end = len;
            for (; at < end; at++) {
                uint32_t cell = queue[at];
                out->chars[at] = grid_char(&g, &ctx->terminal, cell);
                for (int i = 0; i < 4; i++) {
                    if (!(joined[cell] >> i & 1)) continue;
                    uint32_t next = (uint32_t)((ptrdiff_t)cell + g.toward[i]);
                    joined[next] &= (uint8_t)~(1 << (i ^ 2));  // not back again
                    queue[len++] = next;
                }
            }
            out->ends[out->layers++] = end;
        }
    }
    free(weights);
    free(joined);
    free(queue);
    free(g.closed);
    if (rc != 0) tree_layers_free(out);
    return rc;
}

void tree_layers_free(TreeLayers *layers) {
    free(layers->chars);
    free(layers->ends);
    memset(layers, 0, sizeof(*layers));
}