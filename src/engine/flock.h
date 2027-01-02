// A flock: the characters of an effect that only flies them to their places,
// fading from one colour to another. Nothing but the flock is on the screen, so
// it paints the grid itself and its characters never run through the engine.
//
// A flyer shows its fade by the distance covered, or frame by frame from its
// launch. Landed flyers wait in `home`, which every picture starts from.
#ifndef GLYPHFX_FLOCK_H
#define GLYPHFX_FLOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/ctx.h"
#include "utils/easing.h"

typedef struct {
    uint64_t key[2];  // symbol and final colour
    uint32_t run;     // 1 + its first look, 0 when empty
} FlockRun;

typedef struct {
    uint32_t order;
    uint32_t run;
    uint32_t cell;
    int64_t ticks;  // since its launch
} FlockRest;

// The flyers in flat arrays, so that a tick is arithmetic on a few of them at a
// time. A landed flyer's place is taken by the last one.
typedef struct {
    size_t len, cap;
    double *total;         // the distance
    const double **eased;  // the easing by step
    int32_t *step;
    int32_t *steps;  // it lands on the step that reaches this
    float *sx, *sy, *ex, *ey;  // from, to: whole numbers
    uint32_t *order;  // the highest is drawn
    uint32_t *run;    // its fade
    void *block;
} Flyers;

typedef struct {
    Flyers flyers;
    Easing ease;
    double **tables;  // the easing by step, by step count
    size_t tables_cap;
    bool synced;          // the fade follows the distance
    bool lifted;          // flyers are drawn over whatever has landed
    Color from;           // of every fade
    int64_t frame_ticks;  // each, when not synced
    uint32_t *frame_at;   // the frame by ticks since launch, when not synced
    // Fades, one after another, and where each character's starts.
    VisualHandle *looks;
    size_t looks_len, looks_cap;
    FlockRun *runs;
    size_t runs_len, runs_cap;
    uint32_t *run_of;
    // Per cell, and one more for everything off the screen: the painter order
    // in the high half and the look in the low one, so the largest is drawn.
    uint64_t *home, *air;
    VisualHandle *row;
    size_t cells;
    FlockRest *rest;  // landed, but still fading
    size_t rest_len, rest_cap;
} Flock;

// Whether a flock shows these characters as the engine would: no input colours
// override their looks, and no flight is so slow that its easing needs a table
// out of proportion.
bool flock_fits(const EngineCtx *ctx, const CharId *ids, size_t n, double speed);
// Takes the grid over. frame_ticks is 0 for a synced fade, and at most INT32_MAX.
// Only a synced flock may be lifted.
int flock_init(Flock *f, EngineCtx *ctx, const Easing *ease, Color from, int64_t frame_ticks, bool lifted);
void flock_free(Flock *f);
// Gives a character the fade from `from` to its colour.
int flock_dress(Flock *f, const EngineCtx *ctx, CharId id, const Color *to);
// The same without a fade, for a synced flock: it wears `from` throughout.
int flock_dress_plain(Flock *f, const EngineCtx *ctx, CharId id);
// Its first tick is the next flock_tick.
int flock_launch(Flock *f, CharId id, Coord from, Coord to, double speed);
// Clears the screen and starts over with other fades and another easing.
int flock_restart(Flock *f, const Easing *ease, int64_t frame_ticks);
static inline bool flock_busy(const Flock *f) {
    return f->flyers.len || f->rest_len;
}
// Paints the flyers where they start, in their first look.
void flock_show(Flock *f, EngineCtx *ctx);
// One tick for everyone, painted.
void flock_tick(Flock *f, EngineCtx *ctx);

#endif