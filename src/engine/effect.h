// Effect vtable and run loop (reference engine/effect.rs equivalents).
#ifndef GLYPHFX_EFFECT_H
#define GLYPHFX_EFFECT_H

#include "engine/character.h"
#include "engine/events.h"

struct EngineCtx;

typedef struct Effect Effect;

typedef struct {
    int (*build)(Effect *self, struct EngineCtx *ctx);
    // Returns a borrowed frame (empty for row output), or NULL when finished.
    const char *(*next_frame)(Effect *self, struct EngineCtx *ctx);
    void (*destroy)(Effect *self);
    void (*dispatch_callback)(Effect *self, struct EngineCtx *ctx, CharId character, const EffectCallback *cb);
} EffectOps;

struct Effect {
    const EffectOps *ops;
    void *state;
};

typedef enum {
    RUN_COMPLETE,
    RUN_INTERRUPTED,
    RUN_TERMINATED,
    RUN_RESIZED,
    RUN_OUTPUT_CLOSED,
} RunOutcome;

#endif
