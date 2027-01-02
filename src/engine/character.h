// EffectCharacter storage. The arena keeps a character's slot index and its
// monotonic character_id distinct: the parser allocates an id for every parsed
// character, including ones later overwritten or cropped, so surviving
// characters have id gaps and id-ordered iteration depends on allocation order.
#ifndef GLYPHFX_CHARACTER_H
#define GLYPHFX_CHARACTER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "engine/animation.h"
#include "engine/charid.h"
#include "engine/events.h"
#include "engine/motion.h"
#include "utils/geometry.h"

typedef struct {
    Coord input_coord;
    const char *input_symbol;  // interned (strtab), process lifetime
    // Place the motion cursor next to the active scene, not its name map.
    Motion motion;
    Animation animation;
    uint32_t character_id;  // Python-compatible allocation id; ordering key
    uint32_t links_len;
    int64_t layer;
    EventHandler event_handler;
    CharId *links;  // ascending by id, owned
    char *input_ansi_fg_sequence;  // owned
    char *input_ansi_bg_sequence;  // owned
    bool is_visible;
    bool is_fill_character;
    bool uses_input_preexisting_colors;
    bool has_input_fg_seq;
    bool has_input_bg_seq;
} EffectCharacter;

void character_init(EffectCharacter *ch, uint32_t character_id, const char *symbol, int64_t column, int64_t row);
// character_init by copying one that was just initialised with the same symbol
// (character_template): most of a canvas is a few symbols over and over.
void character_template(EffectCharacter *fresh, const char *symbol);
static inline void character_copy(EffectCharacter *ch, const EffectCharacter *fresh, uint32_t character_id,
                                  int64_t column, int64_t row) {
    *ch = *fresh;
    ch->character_id = character_id;
    ch->motion.render_id = (int32_t)character_id;
    ch->animation.render_id = (int32_t)character_id;
    ch->input_coord = ch->motion.current_coord = coord_new(column, row);
}
void character_free(EffectCharacter *ch);
// Movement is complete while no path is active; then the animation decides.
bool character_is_active(const EffectCharacter *ch);

typedef struct {
    EffectCharacter *items;
    size_t len;
    size_t cap;
} Arena;

void arena_init(Arena *a);
void arena_free(Arena *a);
// Returns the index of a newly grown, uninitialized slot.
CharId arena_alloc(Arena *a);
// Room for n more slots at once; arena_alloc still grows by itself if it fails.
void arena_reserve(Arena *a, size_t n);

#endif