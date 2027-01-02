#include "engine/overlay.h"

#include <stdlib.h>
#include <string.h>

int overlay_init(Overlay *s, Terminal *t) {
    memset(s, 0, sizeof(*s));
    terminal_take_grid(t);
    size_t cells = t->cache_width * t->cache_height;
    s->terminal = t;
    s->width = (uint32_t)t->cache_width;
    if (t->visible_left <= t->visible_right && t->visible_bottom <= t->visible_top) {
        s->columns = (uint32_t)(t->visible_right - t->visible_left + 1);
        s->rows = (uint32_t)(t->visible_top - t->visible_bottom + 1);
        s->first = (uint32_t)(t->visible_bottom - 1) * s->width + (uint32_t)(t->visible_left - 1);
    }
    s->left = t->visible_left - t->canvas_column_offset;
    s->bottom = t->visible_bottom - t->canvas_row_offset;
    s->rest = calloc(cells + 1, sizeof(OverlayCell));
    s->moving = calloc(cells + 1, sizeof(OverlayCell));
    s->listed = calloc(cells + 1, sizeof(bool));
    s->changed = malloc((cells + 1) * sizeof(uint32_t));
    return s->rest && s->moving && s->listed && s->changed ? 0 : -1;
}

void overlay_free(Overlay *s) {
    free(s->rest);
    free(s->moving);
    free(s->listed);
    free(s->changed);
    memset(s, 0, sizeof(*s));
}

void overlay_show(Overlay *s) {
    size_t again = 0;
    for (size_t i = 0; i < s->changed_len; i++) {
        uint32_t cell = s->changed[i];
        OverlayCell top = s->rest[cell];
        OverlayCell *mover = &s->moving[cell];
        if (mover->rank) {
            if (mover->rank > top.rank) top = *mover;
            *mover = (OverlayCell){0, 0};
            s->changed[again++] = cell;  // to be drawn without it next time
        } else {
            s->listed[cell] = false;
        }
        terminal_paint(s->terminal, cell / s->width, cell % s->width, top.look);
    }
    s->changed_len = again;
}