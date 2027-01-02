// Dozing: skip the ticks that cannot be observed.
//
// Most ticks of most characters only count down. A character with no active
// path whose active scene is a plain or eased (not synced, not looping) scene
// usually spends its tick advancing a frame counter while it keeps showing the
// visual it already shows: no movement, no new visual, no event. Such a tick
// is pure, and so is a run of them, up to (not including) the tick that would
// change the visual or complete the scene.
//
// After engine_update ticks a character, doze_try counts the pure ticks ahead
// (k) and parks the character for the next k updates: it stays in the active
// set (it is active, and nothing about that can change while it dozes) but out
// of the update snapshots. Its scene counters are left as they are and settled
// lazily: on the update that takes it back, or as soon as anything could
// observe or change its playback state (doze_wake), the owed pure ticks are
// applied at once. Applying them is exact because a pure tick only advances
// ticks_elapsed/head (plain) or the eased step, never past the scene's end.
//
// The rule that keeps this byte-exact: every path that reads or rewrites a
// character's playback state, gives it a path, or ticks it outside
// engine_update calls doze_wake first. Inside the engine those are scene
// activation and deactivation, path activation, set_appearance, scene_reset,
// adding frames, clearing scenes, particle reset/reclaim, and removing from or
// clearing the active set. An effect that writes Scene fields directly must
// call scene_wake on that scene first.
//
// A character woken during engine_update ahead of the character being ticked
// rejoins this update's snapshot, so it ticks exactly where an engine without
// dozing would tick it. Arena slot == character_id (both allocated in
// lockstep), so Animation.render_id names the slot.
//
// The hooks without a context reach the dozes of the bound context (g_doze,
// see engine_bind). An effect's next_frame changes scenes before its
// engine_update binds, so a host interleaving contexts must bind first: a hook
// that reached another context would miss a wake here.
#ifndef GLYPHFX_DOZE_H
#define GLYPHFX_DOZE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/charid.h"

struct EngineCtx;

typedef struct {
    uint64_t *bits;      // dozing characters
    uint64_t *snapshot;  // the running update's snapshot of the active set
    // Mirrored characters (engine/motion_batch.h) whose animation does nothing
    // on a pure step, or only follows the path's progress.
    uint64_t *calm;
    uint64_t *synced;
    size_t nwords;       // words in each of the bitmaps
    size_t snapshot_words;  // words of the running update's snapshot
    uint32_t *until;     // the last update the doze covers
    struct Scene **scene;  // the scene the doze counts down in (pooled, stable)
    size_t nslots;
    size_t live;         // dozing, calm and synced characters, so the wake check
                         // is one load when there are none
    uint32_t count;      // updates started
    bool in_update;
    CharId cursor;       // the character being ticked by engine_update
    struct EngineCtx *ctx;
} Doze;

// The longest doze computed at once. A doze re-arms on the tick that ends it,
// so the cap only bounds the look-ahead walk, not the skipped work. Builds may
// lower it (-DDOZE_MAX_TICKS=1) to exercise many more doze boundaries.
#ifndef DOZE_MAX_TICKS
#define DOZE_MAX_TICKS 4096
#endif

extern Doze *g_doze;

void doze_init(Doze *d, struct EngineCtx *ctx);
void doze_free(Doze *d);
// Room for `slots` characters; false on allocation failure.
bool doze_grow(Doze *d, size_t slots);
// Sleeping lanes whose inclusive deadline covers now. `until` has 64 entries.
uint64_t doze_pending_word(const uint32_t *until, uint32_t now, uint64_t dozing);
// Schedule from the scene/visual already resolved by animation stepping.
void doze_schedule(Doze *d, CharId id, struct Scene *scene, uint32_t shown);
// Settle a doze: apply the owed pure ticks. engine_update calls this for a
// character whose doze ran out; doze_wake for every other end.
void doze_settle(Doze *d, CharId id);

void doze_wake_slow(CharId id);
// End every doze (the active set is being cleared).
void doze_wake_all(void);

static inline bool doze_is_dozing(const Doze *d, CharId id) {
    return (size_t)id < d->nslots && ((d->bits[(size_t)id >> 6] >> (id & 63)) & 1u);
}

// The character's animation is to be looked at again on its next tick.
static inline void doze_forget_lane(Doze *d, CharId id) {
    size_t w = (size_t)id >> 6;
    uint64_t bit = UINT64_C(1) << (id & 63);
    if ((size_t)id < d->nslots && ((d->calm[w] | d->synced[w]) & bit)) {
        d->calm[w] &= ~bit;
        d->synced[w] &= ~bit;
        d->live--;
    }
}

// End `id`'s doze, calm or syncing, if any, before its playback state is read
// or changed.
static inline void doze_wake(CharId id) {
    if (g_doze && g_doze->live && id >= 0) {
        // A dozer has no path, so it is neither calm nor synced.
        if (doze_is_dozing(g_doze, id)) {
            doze_wake_slow(id);
        } else {
            doze_forget_lane(g_doze, id);
        }
    }
}

#endif
