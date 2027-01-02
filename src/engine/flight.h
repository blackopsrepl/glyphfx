// Characters on simple paths, for effects that paint the grid themselves.
//
// A flight is a set of characters that each fly one path with a single
// waypoint, straight or bent by one control point, all with the same easing.
// It gives the coordinates engine_update would, step for step, from flat
// arrays: no Path, no events, no active set.
#ifndef GLYPHFX_FLIGHT_H
#define GLYPHFX_FLIGHT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "utils/easing.h"
#include "utils/geometry.h"

typedef struct {
    size_t len;
    size_t cap;
    bool has_ease;
    bool curved;
    Easing ease;
    uint32_t *tag;  // the caller's name for the character
    int32_t *step;
    int32_t *steps;  // the path is over once step reaches this
    int32_t *column;  // where the last step put it
    int32_t *row;
    double *total, *factor;
    double *sx, *sy, *cx, *cy, *ex, *ey;  // start, control, end
    const double **eased;  // the easing by step
    double **tables;       // those, by step count
    size_t tables_cap;
    void *block;
} Flight;

void flight_init(Flight *f, bool curved, const Easing *ease);
void flight_free(Flight *f);
// Starts a character; control is read only by a curved flight. Returns -1 when
// out of memory.
int flight_launch(Flight *f, uint32_t tag, Coord start, Coord end, Coord control, double speed);
// Moves every character one step.
void flight_advance(Flight *f);
static inline bool flight_over(const Flight *f, size_t i) {
    return f->step[i] >= f->steps[i];
}
// Takes character i out; the last one takes its place.
void flight_remove(Flight *f, size_t i);

#endif