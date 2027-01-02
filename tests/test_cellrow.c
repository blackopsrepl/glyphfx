// Exercise the writer's single-word masks against a full format, including
// the last partial block, a change of row capacity and bit 63.
#include <string.h>

#include "engine/terminal.h"
#include "testutil.h"

static void check_width(size_t width) {
    Terminal view = {0};
    uint64_t masks[3] = {0};
    terminal_view_init(&view, (int64_t)width, 3);
    view.row_masks = masks;
    VisualParams plain = {0};
    VisualHandle looks[] = {0, visual_make("x", &plain), visual_make("abcdef", &plain),
                            visual_make("a long visual crossing the 32 byte boundary", &plain)};
    for (size_t tick = 0; tick < 96; tick++) {
        size_t row = tick % 3;
        size_t changes = tick % 4 == 0 ? 13 : 1;
        for (size_t i = 0; i < changes; i++) {
            size_t col = i == 0 && tick % 5 == 0 ? width - 1 : (tick * 17 + i * 31) % width;
            VisualHandle look = looks[(tick + i) % (tick < 48 ? 3 : 4)];
            view.cell_visual[row * width + col] = look;
            masks[row] |= UINT64_C(1) << (col / CELL_BLOCK);
            view.row_dirty[row] = 1;
            if (visual_len(look) > view.longest) view.longest = (uint32_t)visual_len(look);
        }
        terminal_render_rows(&view);
        for (size_t r = 0; r < 3; r++) {
            const char *bytes = view.row_store + view.row_slot[r] * view.row_room;
            size_t len = 0;
            for (size_t c = 0; c < width; c++) {
                VisualHandle h = view.cell_visual[r * width + c];
                CHECK(memcmp(bytes + len, visual_bytes(h), cell_length(h)) == 0);
                len += cell_length(h);
            }
            if (r) CHECK(bytes[len++] == '\n');
            CHECK(view.row_lens[r] == len && bytes[len] == '\0');
            CHECK(!masks[r]);
        }
    }
    view.row_masks = NULL;
    terminal_free(&view);
}

int main(void) {
    visual_init();
    const size_t widths[] = {1, 3, 4, 17, 200, 253, 256};
    for (size_t i = 0; i < sizeof(widths) / sizeof(*widths); i++) check_width(widths[i]);
    visual_free();
    return test_summary("test_cellrow");
}
