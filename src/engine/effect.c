// Base-effect run loops (reference engine/effect.rs).
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine/ctx.h"
#include "engine/pipeline.h"
#include "utils/signals.h"

int effect_dump(Effect *effect, EngineCtx *ctx, bool has_max_frames, uint64_t max_frames) {
    if (effect->ops->build(effect, ctx) != 0) {
        return -1;
    }
    uint64_t count = 0;
    const char *frame;
    while ((frame = effect->ops->next_frame(effect, ctx)) != NULL) {
        size_t len = strlen(frame);
        printf("%zu\n", len);
        fwrite(frame, 1, len, stdout);
        fputc('\n', stdout);
        count++;
        if (has_max_frames && count >= max_frames) {
            break;
        }
    }
    fflush(stdout);
    fprintf(stderr, "frames=%llu\n", (unsigned long long)count);
    return 0;
}

static bool output_closed(void) {
    // EIO is the pty slave outliving its master; EPIPE means the reader is gone.
    return errno == EIO || errno == EPIPE;
}

static RunOutcome requested_stop(EngineCtx *ctx, bool stop_on_resize) {
    if (interrupted()) {
        return RUN_INTERRUPTED;
    }
    if (terminated()) {
        return RUN_TERMINATED;
    }
    if (stop_on_resize && terminal_resize_settled(&ctx->terminal)) {
        return RUN_RESIZED;
    }
    return RUN_COMPLETE;
}

int effect_run(Effect *effect, EngineCtx *ctx, bool tty_output, RunOutcome *out_outcome) {
    if (effect->ops->build(effect, ctx) != 0) {
        return -1;
    }
    ctx->terminal.frame_rows_mode = true;
    // Batch the whole frame (its embedded newlines would otherwise force a
    // write per line on a line-buffered tty); still flush once per frame.
    if (tty_output) {
        static char out_buffer[1 << 16];
        setvbuf(stdout, out_buffer, _IOFBF, sizeof(out_buffer));
    }
    RunOutcome outcome = RUN_COMPLETE;
    int write_error = 0;
    terminal_prep_canvas(&ctx->terminal, stdout);
    bool changes = false;
#ifndef _WIN32
    // A terminal keeps what was drawn, so it only needs the cells that change.
    // Not when the canvas may be larger than the window, where lines wrap or
    // scroll; nor on Windows, which does not report a resize to repaint after.
    changes = tty_output && !ctx->terminal.config.ignore_terminal_dimensions;
#endif
    // Paced frames are mostly waiting and wanted promptly: only an unpaced run
    // writes on a second thread.
    Pipeline *pipeline = NULL;
    if ((changes || !tty_output) && !(clock_is_real(&ctx->clock) && ctx->terminal.config.frame_rate != 0)) {
        pipeline = pipeline_start(&ctx->terminal, stdout, changes);
    }
    ctx->terminal.cells_only = pipeline || changes;
    for (;;) {
        RunOutcome stop = requested_stop(ctx, tty_output);
        if (stop != RUN_COMPLETE) {
            outcome = stop;
            break;
        }
        const char *frame = effect->ops->next_frame(effect, ctx);
        if (!frame) {
            break;
        }
        stop = requested_stop(ctx, tty_output);
        if (stop != RUN_COMPLETE) {
            outcome = stop;
            break;
        }
        (void)frame;
        if (pipeline) {
            if (!pipeline_submit(pipeline, &ctx->terminal)) break;
            continue;
        }
        int emitted = ctx->terminal.cells_only ? terminal_emit_changes(&ctx->terminal, stdout)
                                               : terminal_emit_frame(&ctx->terminal, stdout);
        if (emitted != 0 || ferror(stdout)) {
            write_error = 1;
            break;
        }
    }
    if (pipeline) {
        ctx->terminal.updates = NULL;
        ctx->terminal.cells_only = false;
        if (!pipeline_finish(pipeline)) write_error = 1;
    }
    if (outcome == RUN_RESIZED) {
        for (size_t i = 0; i < ctx->rng_consumed; i++) (void)rng_next_u64(&ctx->rng);
        terminal_reset_canvas_area(&ctx->terminal, stdout);
    } else {
        terminal_restore_cursor(&ctx->terminal, stdout, "\n");
    }
    if (fflush(stdout) != 0 || ferror(stdout)) {
        write_error = 1;
    }
    if (write_error) {
        if (tty_output && output_closed()) {
            if (out_outcome) {
                *out_outcome = RUN_OUTPUT_CLOSED;
            }
            return 0;
        }
        return -1;
    }
    if (out_outcome) {
        *out_outcome = outcome;
    }
    return 0;
}
