#include "utils/signals.h"

#include <signal.h>
#include <stdlib.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "utils/win32.h"
#endif

// SIGWINCH is BSD/Linux and is 28 on both; strict C17 hides it on macOS.
#ifndef SIGWINCH
#define SIGWINCH 28
#endif

static volatile sig_atomic_t g_interrupted = 0;
static volatile sig_atomic_t g_terminated = 0;
static volatile sig_atomic_t g_resized = 0;

static void handle_sigint(int sig) {
    (void)sig;
    g_interrupted = 1;
}

static void handle_sigterm(int sig) {
    (void)sig;
    g_terminated = 1;
}

#ifndef _WIN32
static void handle_sigwinch(int sig) {
    (void)sig;
    g_resized = 1;
}

#else
static volatile LONG ctrl_interrupt, ctrl_terminate;
static BOOL WINAPI handle_ctrl(DWORD type) {
    // Set flags only; cleanup happens on the main loop, not handler context.
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        InterlockedExchange(&ctrl_interrupt, 1);
        return TRUE;
    }
    // Console close, logoff, shutdown: the process is going away regardless.
    InterlockedExchange(&ctrl_terminate, 1);
    return FALSE;
}
#endif

void install_sigint_handler(void) {
    signal(SIGINT, handle_sigint);
#if defined(_WIN32)
    static bool installed;
    if (!installed) installed = SetConsoleCtrlHandler(handle_ctrl, TRUE) != 0;
#endif
}

void install_sigterm_handler(void) {
    signal(SIGTERM, handle_sigterm);
}

void install_sigwinch_handler(void) {
#ifndef _WIN32
    signal(SIGWINCH, handle_sigwinch);
#endif
}

void restore_sigpipe(void) {
#if defined(SIGPIPE)
    signal(SIGPIPE, SIG_DFL);
#endif
}

bool interrupted(void) {
#ifdef _WIN32
    if (InterlockedCompareExchange(&ctrl_interrupt, 0, 0)) return true;
#endif
    return g_interrupted != 0;
}

bool terminated(void) {
#ifdef _WIN32
    if (InterlockedCompareExchange(&ctrl_terminate, 0, 0)) return true;
#endif
    return g_terminated != 0;
}

bool take_terminal_resize(void) {
#if defined(_WIN32)
    // No SIGWINCH on Windows: poll the console viewport and signal once per
    // new size. Files and pipes report no size, so this stays quiet when
    // output is redirected.
    static int64_t last_cols;
    static int64_t last_rows;
    static bool have_last;
    int64_t cols = 0;
    int64_t rows = 0;
    if (win32_console_size(stdout, &cols, &rows)) {
        if (have_last && (cols != last_cols || rows != last_rows)) {
            g_resized = 1;
        }
        last_cols = cols;
        last_rows = rows;
        have_last = true;
    } else {
        have_last = false;
    }
#endif
    // Cleared only once seen: a signal after the clear is a new resize, and one
    // before it is covered by the size the caller is about to read.
    if (!g_resized) return false;
    g_resized = 0;
    return true;
}

void die_from_sigterm(void) {
    signal(SIGTERM, SIG_DFL);
    raise(SIGTERM);
    _Exit(1);
}
