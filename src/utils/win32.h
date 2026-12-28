// Windows shims for the POSIX edges of glyphfx (pipe/console I/O, clocks,
// sleep, resize probe, entropy). Compiled only under _WIN32; every POSIX
// implementation keeps its original code path untouched.
//
// windows.h is included by the .c file only: this header stays includable
// from shared engine code.
#ifndef GLYPHFX_WIN32_H
#define GLYPHFX_WIN32_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// Monotonic seconds (QueryPerformanceCounter). Shared by clock.c and
// terminal.c so the two engines agree on one time base.
double win32_monotonic_seconds(void);

// Wall seconds since the Unix epoch (GetSystemTimePreciseAsFileTime).
double win32_wall_seconds(void);

// High-resolution sleep (one waitable timer, negative relative due time).
void win32_sleep(double seconds);

// True when f is attached to a real console (not a pipe or file).
bool win32_is_console(FILE *f);

// Visible console window size in cells (srWindow bounds, not scrollback).
// Returns false when f is not a console or the query fails.
bool win32_console_size(FILE *f, int64_t *cols, int64_t *rows);

// Enables ENABLE_VIRTUAL_TERMINAL_PROCESSING on a real console and switches
// the output code page to UTF-8. Returns an opaque saved-state token to pass
// to win32_restore_vt (NULL when f is not a console).
void *win32_enable_vt(FILE *f);

// Restores the console mode and code page captured by win32_enable_vt.
void win32_restore_vt(void *token, FILE *f);

// Raw binary write to the underlying handle of out (console, pipe or file).
// Handles partial writes; sets errno=EPIPE when the reader is gone and EIO
// for other failures. Returns 0 on success, -1 on error.
int win32_write_all(FILE *out, const void *buf, size_t len);

// Eight entropy bytes for RNG seeding (BCryptGenRandom, system preferred).
bool win32_random_bytes(uint8_t *buf8);

bool win32_have_avx2(void);
char *win32_utf8(const wchar_t *arg);
FILE *win32_open_input(const char *path);

#endif