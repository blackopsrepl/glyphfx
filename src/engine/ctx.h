// EngineCtx: the mutable engine world (terminal + rng + clock + active
// characters) and every stepping routine that can fire events. Event dispatch
// is synchronous and inline at the emission point and may recurse.
#ifndef GLYPHFX_CTX_H
#define GLYPHFX_CTX_H

#include <stdbool.h>

#include "engine/active_characters.h"
#include "engine/doze.h"
#include "engine/effect.h"
#include "engine/input.h"
#include "engine/motion.h"
#include "engine/motion_batch.h"
#include "engine/terminal.h"
#include "utils/clock.h"
#include "utils/rng.h"

typedef struct EngineCtx {
    Terminal terminal;
    Rng rng;
    size_t rng_consumed;  // draws consumed in a buffered block, for resize restarts
    Clock clock;
    ActiveCharacters active_characters;
    Doze doze;  // characters parked through their pure ticks (engine/doze.h)
    MotionWord *motion_words;     // motion_slots / 64 of them
    uint64_t *motion_mirrored;    // the characters whose path a word owns
    size_t motion_slots;
    MotionBatch motion_batch;
    MotionEaseTable *motion_eases[MOTION_EASE_BUCKETS];
    size_t motion_ease_values;
    bool preexisting_colors_present;
} EngineCtx;

static inline bool engine_path_mirrored(const EngineCtx *ctx, CharId id) {
    return (size_t)id < ctx->motion_slots && ((ctx->motion_mirrored[(size_t)id >> 6] >> (id & 63)) & 1u);
}

int engine_ctx_init(EngineCtx *ctx, const char *input_data, const TerminalConfig *config, Rng rng, Clock clock,
                    PreprocessError *err);
void engine_ctx_free(EngineCtx *ctx);

void engine_activate_scene(EngineCtx *ctx, Effect *effect, CharId id, const char *scene_id);
void engine_deactivate_scene(EngineCtx *ctx, CharId id, const char *scene_id);
void engine_step_animation(EngineCtx *ctx, Effect *effect, CharId id);
void engine_motion_move(EngineCtx *ctx, Effect *effect, CharId id);
void engine_tick(EngineCtx *ctx, Effect *effect, CharId id);
void engine_update(EngineCtx *ctx, Effect *effect);
// Makes ctx the context whose dozes the engine's context-free hooks (scene and
// active-set calls, engine/doze.h) end; NULL unbinds. engine_update binds its
// own context. A host that interleaves several contexts in one process binds
// each one before calling into it (the Rust bridge does, in bind()).
void engine_bind(EngineCtx *ctx);
const char *engine_frame(EngineCtx *ctx);
void engine_handle_event(EngineCtx *ctx, Effect *effect, CharId id, Event event, const CallerKey *caller);
void engine_activate_path(EngineCtx *ctx, Effect *effect, CharId id, const char *path_id);
// The same by position: the order in which the character's paths or scenes were
// created. Skips the name lookup.
void engine_activate_path_slot(EngineCtx *ctx, Effect *effect, CharId id, size_t slot);
void engine_activate_scene_slot(EngineCtx *ctx, Effect *effect, CharId id, size_t slot);
// Builds the waypoint caller key used to register/match segment events.
void engine_caller_from_waypoint(const Waypoint *wp, CallerKey *out);
// Returns 0 on success, -1 on duplicate registration.
int engine_register_event(EngineCtx *ctx, CharId id, Event event, const CallerKey *caller, const EventAction *action);
int engine_chain_paths(EngineCtx *ctx, CharId id, const char *const *paths, size_t n_paths, bool loop);

int effect_dump(Effect *effect, EngineCtx *ctx, bool has_max_frames, uint64_t max_frames);
int effect_run(Effect *effect, EngineCtx *ctx, bool tty_output, RunOutcome *out_outcome);

#endif
