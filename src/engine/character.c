#include "engine/character.h"

#include <stdlib.h>
#include <string.h>

#include "utils/strtab.h"

void character_template(EffectCharacter *fresh, const char *symbol) {
    memset(fresh, 0, sizeof(*fresh));
    fresh->input_symbol = strtab_intern(symbol);
    motion_init(&fresh->motion, coord_new(0, 0));
    animation_init(&fresh->animation, fresh->input_symbol);
    fresh->animation.render_id = -1;
}

void character_init(EffectCharacter *ch, uint32_t character_id, const char *symbol, int64_t column, int64_t row) {
    EffectCharacter fresh;
    character_template(&fresh, symbol);
    character_copy(ch, &fresh, character_id, column, row);
}

void character_free(EffectCharacter *ch) {
    free(ch->input_ansi_fg_sequence);
    free(ch->input_ansi_bg_sequence);
    animation_free(&ch->animation);
    event_handler_free(&ch->event_handler);
    free(ch->links);
    motion_free(&ch->motion);
    memset(ch, 0, sizeof(*ch));
}

bool character_is_active(const EffectCharacter *ch) {
    if (!motion_movement_is_complete(&ch->motion)) {
        return true;
    }
    return !animation_active_scene_is_complete(&ch->animation);
}

void arena_init(Arena *a) {
    a->items = NULL;
    a->len = 0;
    a->cap = 0;
}

void arena_free(Arena *a) {
    for (size_t i = 0; i < a->len; i++) {
        character_free(&a->items[i]);
    }
    free(a->items);
    arena_init(a);
}

void arena_reserve(Arena *a, size_t n) {
    if (n <= a->cap - a->len || n > SIZE_MAX / sizeof(EffectCharacter) - a->len) {
        return;
    }
    EffectCharacter *grown = realloc(a->items, (a->len + n) * sizeof(EffectCharacter));
    if (grown) {
        a->items = grown;
        a->cap = a->len + n;
    }
}

CharId arena_alloc(Arena *a) {
    if (a->len == a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 64;
        EffectCharacter *grown = realloc(a->items, cap * sizeof(EffectCharacter));
        if (!grown) {
            return CHAR_ID_NONE;
        }
        a->items = grown;
        a->cap = cap;
    }
    CharId id = (CharId)a->len;
    a->len++;
    return id;
}