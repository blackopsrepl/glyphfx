#include "effects/decrypt.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "effects/registry.h"
#include "engine/animation.h"
#include "engine/ctx.h"
#include "engine/looks.h"
#include "engine/terminal.h"
#include "utils/graphics.h"
#include "utils/strtab.h"

typedef enum {
    DECRYPT_TYPING,
    DECRYPT_DECRYPTING,
} DecryptPhase;

#define TYPING_LOOKS 5       // four blocks and a symbol, two ticks each
#define TYPING_TICKS 9       // but the symbol plays for one
#define FAST_FRAMES 80
#define FAST_TICKS 2
#define SLOW_MAX 15          // slow frames of a character, at most
#define FOUND_TICKS 5
#define CALENDAR 64u         // more ticks than any look lasts
#define BLOCK 32u            // characters whose fast symbols lie together

// Every character plays the same scenes from the same tick, so there are no
// scenes: the random looks are kept as symbol numbers and painted by tick.
typedef struct {
    uint32_t row, column;
    uint32_t palette;  // its ciphertext colour's row in cipher_looks
    bool on_screen;
    bool own;          // input colours replace the palette
} CipherCell;

typedef struct {
    uint16_t symbol;
    uint16_t ticks;
} SlowFrame;

// The phases after the fast one, whose looks last a random time.
typedef struct {
    const Frame *found;
    uint32_t found_len;
    uint32_t slow_at;    // the next look: a slow frame,
    uint32_t slow_end;
    uint32_t found_at;   // then the discovered ones
    uint32_t next;       // in the same calendar day
    CharId id;
} CellLife;

typedef struct {
    DecryptConfig config;
    StringList encrypted_symbols;
    SymbolId *encrypted_handles;  // encrypted_symbols, interned once
    VisualHandle *cipher_looks;   // ciphertext colour x encrypted symbol, filled on first use
    SymbolId block_handles[4];    // the typing blocks
    DecryptPhase phase;
    CipherCell *cells;
    CellLife *lives;
    size_t len;
    VisualHandle *typing;  // TYPING_LOOKS per cell
    uint16_t *fast;        // blocks of BLOCK cells: FAST_FRAMES rows of their symbols
    SlowFrame *slow;
    LookRuns found;
    size_t typed;
    size_t typed_by[16];   // characters typed by the end of a frame, by frame number
    uint64_t frame;
    uint64_t typing_until;  // the last frame a typing scene plays in
    uint64_t tick;          // of the decrypting phase
    uint64_t last_tick;
    uint32_t days[CALENDAR];  // the first cell whose look changes then, plus one
} Decrypt;

static void push_color_default(ColorList *list, const char *hex) {
    if (list->len == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 4;
        Color *grown = realloc(list->items, cap * sizeof(Color));
        if (!grown) {
            return;
        }
        list->items = grown;
        list->cap = cap;
    }
    Color c;
    color_from_hex(hex, &c);
    list->items[list->len++] = c;
}

static void push_int_default(IntList *list, int64_t v) {
    if (list->len == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 4;
        int64_t *grown = realloc(list->items, cap * sizeof(int64_t));
        if (!grown) {
            return;
        }
        list->items = grown;
        list->cap = cap;
    }
    list->items[list->len++] = v;
}

static void push_symbol_default(StringList *list, const char *symbol) {
    if (list->len == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 64;
        char **grown = realloc(list->items, cap * sizeof(char *));
        if (!grown) {
            return;
        }
        list->items = grown;
        list->cap = cap;
    }
    list->items[list->len++] = (char *)strtab_intern(symbol);
}

static size_t utf8_encode(uint32_t cp, char *out) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static void decrypt_make_encrypted_symbols(Decrypt *st) {
    const uint32_t ranges[4][2] = {{33, 127}, {9608, 9632}, {9472, 9599}, {174, 452}};
    for (size_t r = 0; r < 4; r++) {
        for (uint32_t n = ranges[r][0]; n < ranges[r][1]; n++) {
            char buf[5];
            size_t len = utf8_encode(n, buf);
            buf[len] = '\0';
            push_symbol_default(&st->encrypted_symbols, buf);
        }
    }
}

void decrypt_config_defaults(void *cfg_ptr) {
    DecryptConfig *cfg = cfg_ptr;
    memset(cfg, 0, sizeof(*cfg));
    cfg->typing_speed = 2;
    push_color_default(&cfg->ciphertext_colors, "008000");
    push_color_default(&cfg->ciphertext_colors, "00cb00");
    push_color_default(&cfg->ciphertext_colors, "00ff00");
    push_color_default(&cfg->final_gradient_stops, "eda000");
    push_int_default(&cfg->final_gradient_steps, 12);
    cfg->final_gradient_direction = GRADIENT_VERTICAL;
}

void decrypt_free_config(void *cfg_ptr) {
    DecryptConfig *cfg = cfg_ptr;
    free(cfg->ciphertext_colors.items);
    free(cfg->final_gradient_stops.items);
    free(cfg->final_gradient_steps.items);
}

// Every character draws from the same few (colour, symbol) looks, so each is
// resolved once.
static inline VisualHandle cipher_look(Decrypt *st, const EngineCtx *ctx, size_t at, size_t symbol) {
    const CipherCell *cell = &st->cells[at];
    VisualHandle *look = &st->cipher_looks[cell->palette + symbol];
    if (*look && !cell->own) return *look;
    const Color *color = &st->config.ciphertext_colors.items[cell->palette / st->encrypted_symbols.len];
    VisualHandle made = look_make_fg(&ctx->terminal.arena.items[st->lives[at].id], st->encrypted_handles[symbol], color);
    if (!cell->own) *look = made;
    return made;
}

static inline void cell_show(Terminal *t, const CipherCell *cell, VisualHandle look) {
    if (cell->on_screen) terminal_paint(t, cell->row, cell->column, look);
}

static int fill_discovered(Scene *scene, const char *symbol, const ColorPair *colors, void *arg) {
    (void)arg;
    if (!colors->has_fg && !colors->has_bg) {
        VisualParams vp;
        memset(&vp, 0, sizeof(vp));
        vp.has_colors = true;
        return scene_add_frame(scene, symbol, FOUND_TICKS, &vp);
    }
    Color white;
    color_from_hex("ffffff", &white);
    return look_fade(scene, &symbol, 1, FOUND_TICKS, white, colors, 10);
}

static void decrypt_prepare_type(Decrypt *st, EngineCtx *ctx) {
    const ColorList *colors = &st->config.ciphertext_colors;
    VisualHandle *look = st->typing;
    for (size_t i = 0; i < st->len; i++) {
        const EffectCharacter *ch = &ctx->terminal.arena.items[st->lives[i].id];
        for (size_t b = 0; b < 4; b++) {
            const Color *color = &colors->items[rng_choice_index(&ctx->rng, colors->len)];
            *look++ = look_make_fg(ch, st->block_handles[b], color);
        }
        SymbolId symbol = st->encrypted_handles[rng_choice_index(&ctx->rng, st->encrypted_symbols.len)];
        *look++ = look_make_fg(ch, symbol, &colors->items[rng_choice_index(&ctx->rng, colors->len)]);
    }
}

// FAST_FRAMES draws of rng_choice_index(rng, len) for a len of 2 or more. About
// half are rejected at random, so that is counted instead of branched on.
static void draw_fast(Rng *rng, size_t len, uint16_t *out) {
    Rng local = *rng;
    int shift = __builtin_clzll((unsigned long long)(len - 1));
    for (size_t k = 0; k < FAST_FRAMES;) {
        uint64_t symbol = rng_next_u64(&local) >> shift;
        out[k * BLOCK] = (uint16_t)symbol;
        k += symbol < len;
    }
    *rng = local;
}

static void decrypt_prepare_decrypt(Decrypt *st, EngineCtx *ctx) {
    size_t symbols = st->encrypted_symbols.len;
    Rng *rng = &ctx->rng;
    uint32_t used = 0;
    for (size_t i = 0; i < st->len; i++) {
        CellLife *life = &st->lives[i];
        st->cells[i].palette = (uint32_t)(rng_choice_index(rng, st->config.ciphertext_colors.len) * symbols);
        draw_fast(rng, symbols, st->fast + i / BLOCK * BLOCK * FAST_FRAMES + i % BLOCK);
        int64_t count = rng_randint(rng, 1, SLOW_MAX);
        uint64_t ticks = FAST_FRAMES * FAST_TICKS + life->found_len * FOUND_TICKS;
        life->slow_at = used;
        for (int64_t k = 0; k < count; k++) {
            SlowFrame *slow = &st->slow[used++];
            slow->symbol = (uint16_t)rng_choice_index(rng, symbols);
            bool lingers = rng_randint(rng, 0, 100) <= 30;
            slow->ticks = (uint16_t)(lingers ? rng_randrange(rng, 35, 60) : rng_randrange(rng, 3, 6));
            ticks += slow->ticks;
        }
        life->slow_end = used;
        if (ticks > st->last_tick) st->last_tick = ticks;
    }
}

static int decrypt_build(Effect *self, EngineCtx *ctx) {
    Decrypt *st = self->state;
    DecryptConfig *cfg = &st->config;
    Terminal *t = &ctx->terminal;

    Gradient final_gradient;
    if (gradient_new(cfg->final_gradient_stops.items, cfg->final_gradient_stops.len,
                     cfg->final_gradient_steps.items, cfg->final_gradient_steps.len, false, false,
                     &final_gradient) != 0) {
        return -1;
    }
    CoordColorMap mapping;
    if (gradient_build_coordinate_color_mapping(&final_gradient, t->canvas.text_bottom, t->canvas.text_top,
                                                t->canvas.text_left, t->canvas.text_right,
                                                cfg->final_gradient_direction, &mapping) != 0) {
        gradient_free(&final_gradient);
        return -1;
    }

    bool dynamic = t->config.existing_color_handling == EXISTING_COLOR_DYNAMIC;
    size_t n = 0;
    CharId *characters = terminal_get_characters(t, &ctx->rng, character_filter_default(),
                                                 CS_TOP_TO_BOTTOM_LEFT_TO_RIGHT, &n);
    st->len = n;
    st->cipher_looks = calloc(cfg->ciphertext_colors.len * st->encrypted_symbols.len + 1, sizeof(VisualHandle));
    st->cells = calloc(n + 1, sizeof(CipherCell));
    st->lives = calloc(n + 1, sizeof(CellLife));
    st->typing = malloc((n + 1) * TYPING_LOOKS * sizeof(VisualHandle));
    st->fast = malloc((n / BLOCK + 1) * BLOCK * FAST_FRAMES * sizeof(uint16_t));
    st->slow = malloc((n + 1) * SLOW_MAX * sizeof(SlowFrame));
    int rc = st->cipher_looks && st->cells && st->lives && st->typing && st->fast && st->slow ? 0 : -1;
    for (size_t i = 0; i < n && rc == 0; i++) {
        EffectCharacter *ch = &t->arena.items[characters[i]];
        ColorPair colors;
        memset(&colors, 0, sizeof(colors));
        if (dynamic) {
            colors.has_fg = ch->animation.has_input_fg;
            colors.fg = ch->animation.input_fg_color;
            colors.has_bg = ch->animation.has_input_bg;
            colors.bg = ch->animation.input_bg_color;
        } else {
            const Color *mapped = coordcolormap_get(&mapping, ch->input_coord);
            colors.has_fg = true;
            if (mapped) {
                colors.fg = *mapped;
            }
        }
        FrameRun run;
        rc = look_runs_get(&st->found, ch, &colors, fill_discovered, NULL, &run);
        if (rc != 0) break;
        st->lives[i].id = characters[i];
        st->lives[i].found = run.frames;
        st->lives[i].found_len = (uint32_t)run.len;
        size_t row = 0;
        size_t column = 0;
        st->cells[i].on_screen = terminal_cell_at(t, ch->input_coord, &row, &column);
        st->cells[i].own = look_is_own(ch);
        st->cells[i].row = (uint32_t)row;
        st->cells[i].column = (uint32_t)column;
    }
    free(characters);
    coordcolormap_free(&mapping);
    gradient_free(&final_gradient);
    if (rc == 0) {
        decrypt_prepare_type(st, ctx);
        decrypt_prepare_decrypt(st, ctx);
        terminal_take_grid(t);
    }
    return rc;
}

static void paint_typing(Decrypt *st, Terminal *t) {
    for (size_t k = 0; k < TYPING_LOOKS && k * 2 < st->frame; k++) {
        uint64_t started = st->frame - k * 2;
        for (size_t i = st->typed_by[(started - 1) % 16]; i < st->typed_by[started % 16]; i++) {
            cell_show(t, &st->cells[i], st->typing[i * TYPING_LOOKS + k]);
        }
    }
}

static void paint_fast(Decrypt *st, EngineCtx *ctx, size_t frame) {
    const CellPainter painter = cell_painter(&ctx->terminal);
    const CipherCell *cells = st->cells;
    const VisualHandle *looks = st->cipher_looks;
    for (size_t first = 0; first < st->len; first += BLOCK) {
        const uint16_t *symbols = st->fast + (first * FAST_FRAMES + frame * BLOCK);
        size_t n = st->len - first < BLOCK ? st->len - first : BLOCK;
        for (size_t k = 0; k < n; k++) {
            const CipherCell *cell = &cells[first + k];
            if (!cell->on_screen) continue;
            VisualHandle look = looks[cell->palette + symbols[k]];
            if (!look || cell->own) look = cipher_look(st, ctx, first + k, symbols[k]);
            cell_paint(&painter, cell->row, cell->column, look);
        }
    }
}

// Shows the cell's next look and notes when the one after it is due. A look
// stays for its ticks after the one it appeared on, as a scene's first does; the
// scene's others appear a tick later and the next scene's on the last of them.
static void life_step(Decrypt *st, EngineCtx *ctx, uint32_t at) {
    CellLife *life = &st->lives[at];
    Terminal *t = &ctx->terminal;
    uint32_t wait;
    if (life->slow_at < life->slow_end) {
        const SlowFrame *slow = &st->slow[life->slow_at++];
        cell_show(t, &st->cells[at], cipher_look(st, ctx, at, slow->symbol));
        bool first = st->tick == FAST_FRAMES * FAST_TICKS;
        bool last = life->slow_at == life->slow_end;
        wait = slow->ticks + (first ? 1u : 0u) - (last ? 1u : 0u);
    } else {
        cell_show(t, &st->cells[at], life->found[life->found_at].visual);
        wait = life->found_at == 0 ? FOUND_TICKS + 1 : FOUND_TICKS;
        if (++life->found_at == life->found_len) return;
    }
    uint32_t *day = &st->days[(st->tick + wait) % CALENDAR];
    life->next = *day;
    *day = at + 1;
}

static const char *decrypt_next_frame(Effect *self, EngineCtx *ctx) {
    Decrypt *st = self->state;
    if (st->phase == DECRYPT_TYPING) {
        if (st->typed < st->len || st->frame < st->typing_until) {
            st->frame++;
            if (st->typed < st->len && rng_randint(&ctx->rng, 0, 100) <= 75) {
                size_t left = st->len - st->typed;
                st->typed += (uint64_t)st->config.typing_speed < left ? (size_t)st->config.typing_speed : left;
                st->typing_until = st->frame + TYPING_TICKS - 1;
            }
            st->typed_by[st->frame % 16] = st->typed;
            paint_typing(st, &ctx->terminal);
            return engine_frame(ctx);
        }
        st->phase = DECRYPT_DECRYPTING;
    }
    if (st->tick == st->last_tick) {
        return NULL;
    }
    st->tick++;
    if (st->tick < FAST_FRAMES * FAST_TICKS) {
        if (st->tick % FAST_TICKS == 1) paint_fast(st, ctx, (size_t)(st->tick / FAST_TICKS));
    } else if (st->tick == FAST_FRAMES * FAST_TICKS) {
        for (size_t i = 0; i < st->len; i++) life_step(st, ctx, (uint32_t)i);
    } else {
        uint32_t *day = &st->days[st->tick % CALENDAR];
        uint32_t at = *day;
        *day = 0;
        while (at) {
            uint32_t next = st->lives[at - 1].next;
            life_step(st, ctx, at - 1);
            at = next;
        }
    }
    return engine_frame(ctx);
}

static void decrypt_destroy(Effect *self) {
    Decrypt *st = self->state;
    if (!st) {
        return;
    }
    free(st->encrypted_symbols.items);
    free(st->encrypted_handles);
    free(st->cipher_looks);
    free(st->cells);
    free(st->lives);
    free(st->typing);
    free(st->fast);
    free(st->slow);
    look_runs_free(&st->found);
    free(st);
    free(self);
}

static const EffectOps DECRYPT_OPS = {decrypt_build, decrypt_next_frame, decrypt_destroy, NULL};

Effect *decrypt_make(const void *cfg) {
    Decrypt *st = calloc(1, sizeof(Decrypt));
    Effect *effect = calloc(1, sizeof(Effect));
    if (!st || !effect) {
        free(st);
        free(effect);
        return NULL;
    }
    st->config = *(const DecryptConfig *)cfg;
    st->phase = DECRYPT_TYPING;
    decrypt_make_encrypted_symbols(st);
    st->encrypted_handles = strtab_handles(st->encrypted_symbols.items, st->encrypted_symbols.len);
    static const char *const blocks[4] = {"▉", "▓", "▒", "░"};
    for (size_t b = 0; b < 4; b++) {
        st->block_handles[b] = strtab_handle(blocks[b]);
    }
    if (!st->encrypted_handles) {
        effect->state = st;
        effect->ops = &DECRYPT_OPS;
        decrypt_destroy(effect);
        return NULL;
    }
    effect->ops = &DECRYPT_OPS;
    effect->state = st;
    return effect;
}

static const EffOptSpec decrypt_specs[] = {
    EF_SPEC("typing-speed", 0, EF_POS_INT, offsetof(DecryptConfig, typing_speed)),
    EF_SPEC("ciphertext-colors", 0, EF_COLOR_LIST, offsetof(DecryptConfig, ciphertext_colors)),
    EF_SPEC("final-gradient-stops", 0, EF_COLOR_LIST, offsetof(DecryptConfig, final_gradient_stops)),
    EF_SPEC("final-gradient-steps", 0, EF_INT_LIST, offsetof(DecryptConfig, final_gradient_steps)),
    EF_SPEC("final-gradient-direction", 0, EF_DIRECTION, offsetof(DecryptConfig, final_gradient_direction)),
};

const EffectEntry decrypt_entry = {
    "decrypt",
    decrypt_specs,
    sizeof(decrypt_specs) / sizeof(decrypt_specs[0]),
    sizeof(DecryptConfig),
    decrypt_config_defaults,
    decrypt_free_config,
    decrypt_make,
};
