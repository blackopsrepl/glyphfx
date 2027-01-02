// The clock of a group of cells that start together and play the same timing.
//
// A group shows a common run of looks and then one of its own per cell. This
// follows a scene exactly: a frame of duration d is shown on d ticks. When the
// own looks are a second scene, started by the first one's completion, its
// first look already shows on the tick the common run ends, and plays its full
// duration after that.
#ifndef GLYPHFX_GROUP_CLOCK_H
#define GLYPHFX_GROUP_CLOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/animation.h"

typedef struct {
    const Frame *common;
    size_t common_len;
    const Frame *own;  // any cell's: they only differ in their looks
    size_t own_len;
    bool chained;  // the own looks are a scene of their own
} GroupRun;

// Zeroed at the start; the first tick belongs to the frame the group starts on.
typedef struct {
    size_t shown;  // looks shown so far: the current one is shown - 1
    int64_t left;  // ticks it still has
} GroupClock;

enum {
    GROUP_SHOW = 1,  // the look changed
    GROUP_TURN = 2,  // a chained run passed from the common to the own looks
    GROUP_DONE = 4,  // this was the last tick
};

static inline void group_clock_next(GroupClock *c, const GroupRun *run) {
    size_t at = c->shown++;
    c->left = at < run->common_len ? run->common[at].duration : run->own[at - run->common_len].duration;
}

static inline unsigned group_clock_tick(GroupClock *c, const GroupRun *run) {
    unsigned what = 0;
    if (!c->left) {
        group_clock_next(c, run);
        what = GROUP_SHOW;
    }
    if (--c->left) return what;
    if (run->chained && c->shown == run->common_len) {
        group_clock_next(c, run);
        return GROUP_SHOW | GROUP_TURN;
    }
    return c->shown == run->common_len + run->own_len ? what | GROUP_DONE : what;
}

// The look a cell with these own looks shows now.
static inline VisualHandle group_clock_look(const GroupClock *c, const GroupRun *run, const Frame *own) {
    size_t at = c->shown - 1;
    return at < run->common_len ? run->common[at].visual : own[at - run->common_len].visual;
}

// False when the visual pool ran out while the run was built: a character keeps
// its previous look there, which only the engine reproduces.
static inline bool group_looks_resolved(const Frame *frames, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (!frames[i].visual) return false;
    }
    return true;
}

#endif