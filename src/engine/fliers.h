// Characters that each fly straight to their place on one eased path while one
// plain scene plays, painted without the engine.
//
// Few of them change in a frame: a slow one keeps its cell for many ticks and a
// look lasts its frame's duration. So each waits in a calendar for the tick at
// which it next shows something else, and a frame only visits those due.
#ifndef GLYPHFX_FLIERS_H
#define GLYPHFX_FLIERS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/terminal.h"
#include "utils/easing.h"

typedef enum {
    FLIER_SCENE_AT_LAUNCH,
    FLIER_SCENE_ON_LANDING,
} FlierScene;

typedef struct Flier Flier;
typedef struct FlierCell FlierCell;

typedef struct {
    Terminal *terminal;
    Easing ease;
    FlierScene scene;
    bool lifted;    // drawn over the landed ones until it lands itself
    Flier *items;
    size_t len;
    size_t cap;
    FlierCell *cells;
    int32_t *calendar;
    int64_t now;    // the tick the next fliers_tick runs
    int64_t last;   // the tick at which everything launched has ended
    double **tables;  // the easing by step, by step count
    size_t tables_cap;
    size_t table_values;
} Fliers;

// Takes the grid (terminal_take_grid). Room for `cap` characters. Returns -1
// when out of memory; fliers_free is safe either way.
int fliers_init(Fliers *f, Terminal *t, size_t cap, Easing ease, FlierScene scene, bool lifted);
void fliers_free(Fliers *f);
// Adds the next character, numbered from 0 in the order of the calls. `look`
// shows until the scene starts. Returns -1 when the path or the scene is not
// one the engine would accept.
int fliers_add(Fliers *f, CharId id, Coord start, double speed, VisualHandle look, FrameRun scene);
// The character makes its first step in the coming tick.
void fliers_launch(Fliers *f, size_t index);
void fliers_tick(Fliers *f);
// Whether any launched character is still moving or playing its scene.
static inline bool fliers_busy(const Fliers *f) {
    return f->last >= f->now;
}

#endif