#include "engine/looks.h"

#include <stdlib.h>
#include <string.h>

#include "utils/graphics.h"
#include "utils/ordmap.h"

VisualHandle look_make(const EffectCharacter *ch, SymbolId symbol, const ColorPair *colors) {
    const Animation *anim = &ch->animation;
    if (!look_is_own(ch)) {
        return visual_make_appearance_symbol(symbol, colors, false, anim->no_color, anim->use_xterm_colors);
    }
    ColorPair own;
    memset(&own, 0, sizeof(own));
    own.has_fg = anim->has_input_fg;
    own.fg = anim->input_fg_color;
    own.has_bg = anim->has_input_bg;
    own.bg = anim->input_bg_color;
    return visual_make_appearance_symbol(symbol, &own, anim->input_bold, anim->no_color, anim->use_xterm_colors);
}

VisualHandle look_make_fg(const EffectCharacter *ch, SymbolId symbol, const Color *fg) {
    ColorPair colors;
    memset(&colors, 0, sizeof(colors));
    colors.has_fg = true;
    colors.fg = *fg;
    return look_make(ch, symbol, &colors);
}

static uint64_t color_key(bool has, const Color *c) {
    if (!has) return 0;
    uint64_t hex;
    memcpy(&hex, c->hex, sizeof(hex));
    return hex + ((uint64_t)c->xterm << 56) + c->hex_len + 1u;
}

static size_t run_hash(SymbolId symbol, const ColorPair *colors) {
    uint64_t h = (color_key(colors->has_fg, &colors->fg) ^ symbol) * UINT64_C(0x9e3779b97f4a7c15);
    h = (h ^ (h >> 32) ^ color_key(colors->has_bg, &colors->bg)) * UINT64_C(0x9e3779b97f4a7c15);
    return (size_t)(h >> 32);
}

static bool same_colors(const ColorPair *a, const ColorPair *b) {
    return a->has_fg == b->has_fg && a->has_bg == b->has_bg && (!a->has_fg || color_eq(&a->fg, &b->fg)) &&
           (!a->has_bg || color_eq(&a->bg, &b->bg));
}

static LookRun *run_slot(const LookRuns *runs, SymbolId symbol, const ColorPair *colors) {
    size_t i = run_hash(symbol, colors) & (runs->cap - 1);
    while (runs->slots[i].symbol &&
           (runs->slots[i].symbol != symbol || !same_colors(&runs->slots[i].colors, colors))) {
        i = (i + 1) & (runs->cap - 1);
    }
    return &runs->slots[i];
}

static int runs_grow(LookRuns *runs) {
    LookRuns grown = {NULL, runs->cap ? runs->cap * 2 : 256, runs->used};
    grown.slots = calloc(grown.cap, sizeof(LookRun));
    if (!grown.slots) return -1;
    for (size_t i = 0; i < runs->cap; i++) {
        const LookRun *from = &runs->slots[i];
        if (from->symbol) *run_slot(&grown, from->symbol, &from->colors) = *from;
    }
    free(runs->slots);
    *runs = grown;
    return 0;
}

int look_runs_get(LookRuns *runs, EffectCharacter *ch, const ColorPair *colors, LookFill fill, void *arg,
                  FrameRun *out) {
    Animation *anim = &ch->animation;
    LookRun *slot = NULL;
    if (!look_is_own(ch)) {
        if (runs->used * 2 >= runs->cap && runs_grow(runs) != 0) return -1;
        slot = run_slot(runs, anim->input_symbol, colors);
        if (slot->symbol) {
            *out = slot->run;
            return 0;
        }
    }
    Easing no_ease;
    memset(&no_ease, 0, sizeof(no_ease));
    const char *id = animation_new_scene(anim, false, false, SYNC_DISTANCE, false, no_ease, "",
                                         ch->uses_input_preexisting_colors);
    Scene *scene = id ? (Scene *)om_get(&anim->scenes, id) : NULL;
    if (!scene || fill(scene, ch->input_symbol, colors, arg) != 0) return -1;
    *out = scene_frame_run(scene);
    if (slot) {
        *slot = (LookRun){anim->input_symbol, *colors, *out};
        runs->used++;
    }
    return 0;
}

void look_runs_free(LookRuns *runs) {
    free(runs->slots);
    memset(runs, 0, sizeof(*runs));
}

int look_fade(Scene *scene, const char *const *symbols, size_t n_symbols, int64_t duration, Color from,
              const ColorPair *to, int64_t steps) {
    Gradient fg = {NULL, 0};
    Gradient bg = {NULL, 0};
    int rc = 0;
    if (to->has_fg) {
        Color stops[2] = {from, to->fg};
        rc = gradient_with_steps(stops, 2, steps, false, &fg);
    }
    if (rc == 0 && to->has_bg) {
        Color stops[2] = {from, to->bg};
        rc = gradient_with_steps(stops, 2, steps, false, &bg);
    }
    if (rc == 0) {
        rc = scene_apply_gradient_to_symbols(scene, symbols, n_symbols, duration, to->has_fg ? &fg : NULL,
                                             to->has_bg ? &bg : NULL);
    }
    gradient_free(&fg);
    gradient_free(&bg);
    return rc;
}