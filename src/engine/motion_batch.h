// Motion by the word.
//
// Most steps of most paths are pure: the character stays on the segment it is
// on, no event fires, and the step is arithmetic on a dozen numbers. While a
// character's path is in such a stretch it is mirrored: the numbers live in
// flat arrays, 64 characters to a MotionWord, and the arrays, not the Path,
// own current_step and last_distance_reached.
//
// engine_update prepares a word at a time. Preparing advances every mirrored
// lane in the arrays at once and sorts the lanes: an idle one keeps its cell
// and its visual, and is done without its character being looked at; the rest
// wait in the batch until their turn, in order, to be applied.
//
// Ownership goes back to the Path (motion_release) before anything else can
// touch it: the steps that end a segment or the path, activation,
// deactivation, a new waypoint, freeing the path. Code that only reads a
// mirrored path's progress calls motion_sync_path first.
//
// A callback may look at or change any character, so before one runs the lanes
// that have not had their turn are taken back (motion_settle).
#ifndef GLYPHFX_MOTION_BATCH_H
#define GLYPHFX_MOTION_BATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/charid.h"
#include "engine/motion.h"
#include "utils/easing.h"
#include "utils/geometry.h"

struct EngineCtx;

typedef struct MotionEaseTable {
    struct MotionEaseTable *next;
    Easing ease;
    int64_t steps;
    double factors[];
} MotionEaseTable;

#define MOTION_CUTS 5
#define MOTION_EASE_BUCKETS 1024u  // power of two, indexed by step count

typedef struct {
    double step[64], last[64];  // the path's current_step and last_distance_reached
    double max[64], total[64];
    double offset[64], limit[64];  // the distance before the segment, and the segment's
    // Deep lanes: more distances to take off after offset, one by one as the
    // walk does, because their sum would round differently. 0 in other lanes.
    double cuts[MOTION_CUTS][64];
    double sx[64], sy[64], cx[64], cy[64], ex[64], ey[64];  // start, control, end
    double column[64], row[64];  // where the character is
    // For a synced scene: its last frame's index, and the index shown (-1 unknown).
    double sync_last[64], shown[64];
    const double *factors[64];  // the easing by step, for eased lanes with a table
    Path *path[64];
    // One bit per lane.
    uint64_t eased;
    uint64_t tableless;  // eased without a table: stepped one at a time
    uint64_t deep;       // cuts apply
    uint64_t bounded;    // the distance must exceed the offset
    uint64_t over;       // past the last segment, which it extends
    uint64_t curved;
    uint64_t by_step;    // the synced scene follows steps, not distance
} MotionWord;

typedef struct {
    double x[64], y[64];  // the prepared coordinate
    double index[64];     // the prepared synced frame
    double old[64];       // last before the step, to take it back
    uint64_t ready;    // advanced in the arrays, not yet applied to the character
    uint64_t waiting;  // idle lanes whose turn has not passed
    uint64_t idle;     // every lane prepared as idle
    uint64_t still;    // the coordinate is unchanged
    size_t word;
} MotionBatch;

static inline uint64_t lane_bit(CharId id) {
    return UINT64_C(1) << ((unsigned)id & 63u);
}

// Mirrors the character's path, which has just stepped on segment k (or past
// the last segment, `over`). Does nothing where the arithmetic is not pure.
void motion_capture(struct EngineCtx *ctx, CharId id, Path *p, size_t k, bool over);
// Gives a mirrored path its progress back and ends the mirroring.
void motion_release(struct EngineCtx *ctx, CharId id);
// Brings Path's progress fields up to date; the arrays go on owning them.
void motion_sync_path(struct EngineCtx *ctx, CharId id);
// One pure step of a mirrored character. False, with nothing changed, when the
// next step is not pure.
bool motion_step_one(struct EngineCtx *ctx, CharId id, Coord *out);
// Advances the mirrored characters `lanes` of word w and sorts them (see above).
void motion_prepare(struct EngineCtx *ctx, size_t w, uint64_t lanes);
// Takes back the lanes after the character being ticked; they tick after all.
void motion_settle(struct EngineCtx *ctx);
// Finishes the idle lanes among `lanes`, whose turn has passed.
void motion_pass(struct EngineCtx *ctx, uint64_t lanes);
void motion_batch_free(struct EngineCtx *ctx);

// Hooks for motion.c, which has no context; they reach the bound one (see
// engine_bind). Before a path's progress or geometry changes:
void path_release_slow(Path *p);
static inline void path_release(Path *p) {
    if (p->mirrored_by >= 0) path_release_slow(p);
}
// After a character on a path was put somewhere else.
void engine_follow_coordinate(CharId id, Coord coord);

#endif
