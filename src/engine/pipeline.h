// A second thread that formats and writes frames.
//
// The effect's thread keeps the cell grid; formatting a frame needs only the
// winning visual of each cell and which cells changed. So an unpaced run hands
// over the changed rows of each frame through a ring and goes straight on to
// the next one, while the writer patches its own copy of the grid, formats the
// dirty blocks and writes the frame. Frames are written in order and all of
// them before pipeline_finish returns, so the bytes are those of a run on one
// thread.
//
// The writer reads visuals from the shared pool without a lock: the pool never
// moves during a run, a visual's bytes are written once, and the ring publishes
// them along with the first frame that shows them.
#ifndef GLYPHFX_PIPELINE_H
#define GLYPHFX_PIPELINE_H

#include <stdbool.h>
#include <stdio.h>

#include "engine/terminal.h"

typedef struct Pipeline Pipeline;

// Starts the writer, or returns NULL when the run should stay on one thread:
// fewer than two CPUs to run on, GLYPHFX_THREADS=0 or 1, no thread support, or
// no memory. `out` belongs to the writer until pipeline_finish.
// With `changes` the frames go to a terminal, which is sent changed cells only
// (terminal_emit_changes), and few wait, so that it keeps up with the effect.
Pipeline *pipeline_start(Terminal *t, FILE *out, bool changes);
// Hands over the frame terminal_render_rows just brought the grid up to date for. Returns
// false when a write has failed.
bool pipeline_submit(Pipeline *p, Terminal *t);
// Writes what was handed over, stops the writer and frees the pipeline.
// Returns false when a write failed, with errno as that write left it.
bool pipeline_finish(Pipeline *p);

#endif
