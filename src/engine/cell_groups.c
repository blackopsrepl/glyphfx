#include "engine/cell_groups.h"

#include <stdlib.h>
#include <string.h>

#include "utils/hexterm.h"

bool cells_wear_looks(const Terminal *t) {
    if (t->config.existing_color_handling != EXISTING_COLOR_ALWAYS) {
        return t->config.existing_color_handling == EXISTING_COLOR_IGNORE;
    }
    for (size_t i = 0; i < t->input_characters_len; i++) {
        if (t->arena.items[t->input_characters[i]].uses_input_preexisting_colors) return false;
    }
    return true;
}

// --- colours --------------------------------------------------------------

int text_gradient_init(TextGradient *m, const Gradient *gradient, const Canvas *canvas, GradientDirection direction) {
    memset(m, 0, sizeof(*m));
    m->gradient = gradient;
    m->direction = direction;
    m->bottom = canvas->text_bottom;
    m->top = canvas->text_top;
    m->left = canvas->text_left;
    m->right = canvas->text_right;
    if (!gradient->len || m->bottom < 1 || m->left < 1 || m->bottom > m->top || m->left > m->right) return -1;
    size_t keys = (size_t)(m->top - m->bottom + 1) * 2 + (size_t)(m->right - m->left + 1) + 1;
    m->known = calloc(keys, sizeof(uint32_t));
    return m->known ? 0 : -1;
}

void text_gradient_free(TextGradient *m) {
    free(m->known);
    m->known = NULL;
}

size_t text_gradient_at(TextGradient *m, Coord coord) {
    if (coord.row < m->bottom || coord.row > m->top || coord.column < m->left || coord.column > m->right) {
        return SIZE_MAX;
    }
    int64_t row = coord.row - (m->bottom - 1);
    int64_t column = coord.column - (m->left - 1);
    int64_t rows = m->top - (m->bottom - 1);
    int64_t columns = m->right - (m->left - 1);
    int64_t key = 0;
    int64_t last = 1;
    switch (m->direction) {
        case GRADIENT_VERTICAL:
            key = row;
            last = rows;
            break;
        case GRADIENT_HORIZONTAL:
            key = column;
            last = columns;
            break;
        case GRADIENT_DIAGONAL:
            key = row * 2 + column;
            last = rows * 2 + columns;
            break;
        case GRADIENT_RADIAL: {
            double distance = 0.0;
            if (find_normalized_distance_from_center(m->bottom, m->top, m->left, m->right, coord, &distance) != 0) {
                return SIZE_MAX;
            }
            const Color *color = gradient_get_color_at_fraction(m->gradient, distance);
            return color ? (size_t)(color - m->gradient->spectrum) : SIZE_MAX;
        }
    }
    if (!m->known[key]) {
        const Color *color = gradient_get_color_at_fraction(m->gradient, (double)key / (double)last);
        if (!color) return SIZE_MAX;
        m->known[key] = (uint32_t)(color - m->gradient->spectrum) + 1;
    }
    return m->known[key] - 1;
}

VisualHandle cell_look(const Terminal *t, SymbolId symbol, const Color *color) {
    ColorPair pair;
    memset(&pair, 0, sizeof(pair));
    pair.has_fg = true;
    pair.fg = *color;
    return visual_make_appearance_symbol(symbol, &pair, false, t->config.no_color, t->config.xterm_colors);
}

// --- runs of looks --------------------------------------------------------

int group_runs_init(LookRuns *r, const Terminal *t, size_t run_len, size_t n_colors, ShadesFn shades,
                   const void *from) {
    memset(r, 0, sizeof(*r));
    r->terminal = t;
    r->shades = shades;
    r->from = from;
    r->run_len = run_len;
    r->n_colors = n_colors;
    r->params = calloc(n_colors ? n_colors : 1, sizeof(VisualParams *));
    r->changes = calloc(run_len ? run_len : 1, sizeof(bool));
    r->entries = calloc(256, sizeof(LookRunEntry));
    r->entries_mask = 255;
    return r->params && r->changes && r->entries ? 0 : -1;
}

void group_runs_free(LookRuns *r) {
    for (size_t i = 0; r->params && i < r->n_colors; i++) free(r->params[i]);
    free(r->params);
    free(r->looks);
    free(r->changes);
    free(r->entries);
    memset(r, 0, sizeof(*r));
}

// What visual_make_appearance resolves for each symbol, once for all of them.
static VisualParams *resolve_shades(const LookRuns *r, size_t color) {
    Gradient shades;
    if (r->shades(r->from, color, &shades) != 0) return NULL;
    VisualParams *params = shades.len == r->run_len ? calloc(shades.len ? shades.len : 1, sizeof(VisualParams)) : NULL;
    const TerminalConfig *config = &r->terminal->config;
    for (size_t i = 0; params && i < shades.len; i++) {
        const Color *shade = &shades.spectrum[i];
        params[i].has_colors = true;
        params[i].colors.has_fg = true;
        params[i].colors.fg = *shade;
        if (config->no_color) continue;
        params[i].has_fg_code = true;
        params[i].fg_code = config->xterm_colors
                                ? colorcode_xterm(shade->is_xterm ? shade->xterm : hex_to_xterm(shade->hex))
                                : colorcode_rgb(shade->hex);
    }
    gradient_free(&shades);
    return params;
}

static size_t entry_slot(const LookRunEntry *entries, size_t mask, uint64_t key) {
    size_t slot = (size_t)((key * UINT64_C(0x9E3779B97F4A7C15)) >> 32) & mask;
    while (entries[slot].key && entries[slot].key != key) slot = (slot + 1) & mask;
    return slot;
}

static int entries_grow(LookRuns *r) {
    size_t mask = r->entries_mask * 2 + 1;
    LookRunEntry *grown = calloc(mask + 1, sizeof(LookRunEntry));
    if (!grown) return -1;
    for (size_t i = 0; i <= r->entries_mask; i++) {
        if (r->entries[i].key) grown[entry_slot(grown, mask, r->entries[i].key)] = r->entries[i];
    }
    free(r->entries);
    r->entries = grown;
    r->entries_mask = mask;
    return 0;
}

int group_runs_get(LookRuns *r, SymbolId symbol, size_t color, VisualHandle before, uint32_t *start) {
    uint64_t key = (uint64_t)symbol << 32 | (uint32_t)color;
    size_t slot = entry_slot(r->entries, r->entries_mask, key);
    if (r->entries[slot].key) {
        *start = r->entries[slot].start;
        return 0;
    }
    if (!symbol || color >= r->n_colors) return -1;
    if (!r->params[color] && !(r->params[color] = resolve_shades(r, color))) return -1;
    if (r->cap - r->used < r->run_len) {
        size_t cap = r->cap * 2 + r->run_len * 64;
        VisualHandle *grown = cap <= UINT32_MAX ? realloc(r->looks, cap * sizeof(VisualHandle)) : NULL;
        if (!grown) return -1;
        r->looks = grown;
        r->cap = cap;
    }
    VisualHandle *looks = r->looks + r->used;
    for (size_t i = 0; i < r->run_len; i++) {
        VisualHandle look = visual_make_symbol(symbol, &r->params[color][i]);
        looks[i] = look ? look : before;
        if (looks[i] != before) r->changes[i] = true;
        before = looks[i];
    }
    *start = (uint32_t)r->used;
    r->used += r->run_len;
    r->entries[slot] = (LookRunEntry){key, *start};
    return ++r->entries_len * 2 > r->entries_mask ? entries_grow(r) : 0;
}

int group_runs_for_input(LookRuns *r, TextGradient *colors, Coord **coords, uint32_t **starts) {
    const Terminal *t = r->terminal;
    size_t n = t->input_characters_len;
    *coords = malloc((n ? n : 1) * sizeof(Coord));
    *starts = malloc((n ? n : 1) * sizeof(uint32_t));
    if (!*coords || !*starts) return -1;
    for (size_t i = 0; i < n; i++) {
        const EffectCharacter *ch = &t->arena.items[t->input_characters[i]];
        (*coords)[i] = ch->input_coord;
        size_t color = text_gradient_at(colors, ch->input_coord);
        if (group_runs_get(r, ch->animation.input_symbol, color, ch->animation.current_visual, &(*starts)[i]) != 0) {
            return -1;
        }
    }
    return 0;
}

// --- groups ---------------------------------------------------------------

static int64_t group_key(const Canvas *canvas, Coord c, CharacterGroup grouping) {
    switch (grouping) {
        case CG_COLUMN_LEFT_TO_RIGHT:
        case CG_COLUMN_RIGHT_TO_LEFT:
            return c.column;
        case CG_ROW_TOP_TO_BOTTOM:
        case CG_ROW_BOTTOM_TO_TOP:
            return c.row;
        case CG_DIAGONAL_BOTTOM_LEFT_TO_TOP_RIGHT:
        case CG_DIAGONAL_TOP_RIGHT_TO_BOTTOM_LEFT:
            return c.row + c.column;
        case CG_DIAGONAL_TOP_LEFT_TO_BOTTOM_RIGHT:
        case CG_DIAGONAL_BOTTOM_RIGHT_TO_TOP_LEFT:
            return c.column - c.row + canvas->top;
        case CG_CENTER_TO_OUTSIDE:
        case CG_OUTSIDE_TO_CENTER:
            return llabs(c.column - canvas->text_center.column) + llabs(c.row - canvas->text_center.row);
    }
    return 0;
}

int cell_groups_init(CellGroups *g, const Terminal *t, const Coord *coords, const uint32_t *at, size_t n,
                     CharacterGroup grouping) {
    memset(g, 0, sizeof(*g));
    // No key exceeds the canvas's width and height together.
    size_t keys = (size_t)t->canvas.top + (size_t)t->canvas.right + 1;
    bool reversed = grouping == CG_COLUMN_RIGHT_TO_LEFT || grouping == CG_ROW_TOP_TO_BOTTOM ||
                    grouping == CG_DIAGONAL_TOP_RIGHT_TO_BOTTOM_LEFT ||
                    grouping == CG_DIAGONAL_BOTTOM_RIGHT_TO_TOP_LEFT || grouping == CG_OUTSIDE_TO_CENTER;
    uint32_t *key_of = malloc((n ? n : 1) * sizeof(uint32_t));
    uint8_t *used = calloc(keys, 1);
    size_t *next = calloc(keys, sizeof(size_t));  // visible cells of a key, then where its next one goes
    g->cells = malloc((n ? n : 1) * sizeof(PaintCell));
    g->ends = malloc(keys * sizeof(size_t));
    int rc = key_of && used && next && g->cells && g->ends ? 0 : -1;
    size_t row;
    size_t column;
    for (size_t i = 0; i < n && rc == 0; i++) {
        int64_t key = group_key(&t->canvas, coords[i], grouping);
        key_of[i] = (uint32_t)(reversed ? (int64_t)keys - 1 - key : key);
        used[key_of[i]] = 1;
        next[key_of[i]] += terminal_cell_at(t, coords[i], &row, &column);
    }
    size_t total = 0;
    for (size_t key = 0; key < keys && rc == 0; key++) {
        size_t count = next[key];
        next[key] = total;
        total += count;
        if (used[key]) g->ends[g->len++] = total;
    }
    for (size_t i = 0; i < n && rc == 0; i++) {
        if (terminal_cell_at(t, coords[i], &row, &column)) {
            g->cells[next[key_of[i]]++] = (PaintCell){(uint32_t)row, (uint32_t)column, at[i]};
        }
    }
    free(key_of);
    free(used);
    free(next);
    return rc;
}

void cell_groups_free(CellGroups *g) {
    free(g->cells);
    free(g->ends);
    memset(g, 0, sizeof(*g));
}

// --- playing --------------------------------------------------------------

int group_player_init(GroupPlayer *p, const CellGroups *groups, const LookRuns *runs, int64_t duration) {
    memset(p, 0, sizeof(*p));
    p->groups = groups;
    p->runs = runs;
    p->duration = (uint64_t)duration;
    p->started = calloc(groups->len + 1, sizeof(uint64_t));
    return p->started ? 0 : -1;
}

void group_player_free(GroupPlayer *p) {
    free(p->started);
    p->started = NULL;
}

void group_player_start(GroupPlayer *p, size_t group) {
    if (!p->playing) {
        p->first = group;
        p->end = group + 1;
    }
    if (group < p->first) p->first = group;
    if (group >= p->end) p->end = group + 1;
    p->started[group] = p->now + 1;
    p->playing++;
}

void group_player_remove(GroupPlayer *p, Terminal *t, size_t group) {
    if (p->started[group]) {
        p->started[group] = 0;
        p->playing--;
    }
    const PaintCell *end = cell_groups_end(p->groups, group);
    for (const PaintCell *cell = cell_groups_begin(p->groups, group); cell < end; cell++) {
        terminal_paint(t, cell->row, cell->column, 0);
    }
}

void group_player_tick(GroupPlayer *p, Terminal *t) {
    const LookRuns *runs = p->runs;
    p->now++;
    while (p->first < p->end && !p->started[p->first]) p->first++;
    for (size_t g = p->first; g < p->end; g++) {
        if (!p->started[g]) continue;
        uint64_t age = p->now - p->started[g];
        size_t step = (size_t)(age / p->duration);
        // The first step also shows a cell that was empty.
        if (age % p->duration == 0 && (step == 0 || runs->changes[step])) {
            const VisualHandle *looks = runs->looks + step;
            const PaintCell *end = cell_groups_end(p->groups, g);
            for (const PaintCell *cell = cell_groups_begin(p->groups, g); cell < end; cell++) {
                terminal_paint(t, cell->row, cell->column, looks[cell->at]);
            }
        }
        if (age + 1 == p->duration * runs->run_len) {
            p->started[g] = 0;
            p->playing--;
        }
    }
}