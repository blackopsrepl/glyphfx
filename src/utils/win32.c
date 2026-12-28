#include "utils/win32.h"

#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#ifndef PF_AVX2_INSTRUCTIONS_AVAILABLE
#define PF_AVX2_INSTRUCTIONS_AVAILABLE 40
#endif

#include <errno.h>
#include <io.h>
#include <stdlib.h>

// One time base for the whole program: cache the QPC frequency inverse so
// each read is one counter load and a multiply.
static double qpc_inv_freq(void) {
    static double inv;
    static bool ready;
    if (!ready) {
        LARGE_INTEGER f;
        if (!QueryPerformanceFrequency(&f) || f.QuadPart <= 0) {
            f.QuadPart = 10000000;  // never expected; keeps math defined
        }
        inv = 1.0 / (double)f.QuadPart;
        ready = true;
    }
    return inv;
}

double win32_monotonic_seconds(void) {
    LARGE_INTEGER now;
    // QPC cannot realistically fail on Win11; fall back to GetTickCount64
    // (millisecond resolution) if it ever did.
    if (!QueryPerformanceCounter(&now)) {
        return (double)GetTickCount64() / 1000.0;
    }
    return (double)now.QuadPart * qpc_inv_freq();
}

// FILETIME is 100ns intervals since 1601-01-01; Unix epoch starts at
// 11644473600 seconds later.
double win32_wall_seconds(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return ((double)u.QuadPart - 116444736000000000.0) / 10000000.0;
}

char *win32_utf8(const wchar_t *arg) {
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, arg, -1, NULL, 0, NULL, NULL);
    if (!n) return NULL;
    char *buf = malloc((size_t)n);
    if (!buf || !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, arg, -1, buf, n, NULL, NULL)) {
        free(buf);
        return NULL;
    }
    return buf;
}

FILE *win32_open_input(const char *path) {
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (!n) { errno = EINVAL; return NULL; }
    wchar_t *wide = malloc((size_t)n * sizeof(*wide));
    if (!wide) return NULL;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, n);
    FILE *f = _wfopen(wide, L"rb");
    free(wide);
    return f;
}

static HANDLE timer;
static void timer_free(void) { CloseHandle(timer); }

void win32_sleep(double seconds) {
    if (seconds <= 0) return;
    if (!timer) {
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(NULL, FALSE, NULL);
        if (timer) atexit(timer_free);
    }
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)(seconds * 10000000.0 + 1);
    if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
        WaitForSingleObject(timer, INFINITE);
    } else {
        Sleep((DWORD)(seconds * 1000.0));
    }
}

static HANDLE handle_of(FILE *f) {
    return (HANDLE)_get_osfhandle(_fileno(f));
}

bool win32_is_console(FILE *f) {
    DWORD mode = 0;
    return handle_of(f) != INVALID_HANDLE_VALUE && GetConsoleMode(handle_of(f), &mode);
}

bool win32_console_size(FILE *f, int64_t *cols, int64_t *rows) {
    HANDLE h = handle_of(f);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!GetConsoleScreenBufferInfo(h, &info)) {
        return false;
    }
    // srWindow is inclusive; visible window, not the scrollback buffer.
    int64_t width = (int64_t)info.srWindow.Right - (int64_t)info.srWindow.Left + 1;
    int64_t height = (int64_t)info.srWindow.Bottom - (int64_t)info.srWindow.Top + 1;
    if (width <= 0 || height <= 0) {
        return false;
    }
    *cols = width;
    *rows = height;
    return true;
}

static UINT g_old_output_cp;
static bool g_cp_changed;

void *win32_enable_vt(FILE *f) {
    HANDLE h = handle_of(f);
    if (h == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    DWORD old_mode = 0;
    if (!GetConsoleMode(h, &old_mode)) {
        return NULL;  // pipe or file: nothing to enable
    }
    DWORD mode = old_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    // Pre-conhost flag: if it is unsupported the console cannot do VT at all.
    if (!SetConsoleMode(h, mode)) {
        return NULL;
    }
    if (!g_cp_changed) {
        g_old_output_cp = GetConsoleOutputCP();
        if (SetConsoleOutputCP(65001)) {
            g_cp_changed = true;
        }
    }
    // Token = the previous mode; restore_vt writes it back.
    return (void *)((uintptr_t)old_mode + 1);
}

void win32_restore_vt(void *token, FILE *f) {
    if (!token) {
        return;
    }
    HANDLE h = handle_of(f);
    if (h != INVALID_HANDLE_VALUE) {
        SetConsoleMode(h, (DWORD)((uintptr_t)token - 1));
    }
    if (g_cp_changed) {
        SetConsoleOutputCP(g_old_output_cp);
        g_cp_changed = false;
    }
}

int win32_write_all(FILE *out, const void *buf, size_t len) {
    HANDLE h = handle_of(out);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    const uint8_t *p = buf;
    while (len > 0) {
        // DWORD-sized chunks; 64 MiB keeps the arithmetic far from any limit.
        DWORD chunk = len > (size_t)(64 << 20) ? (DWORD)(64 << 20) : (DWORD)len;
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, NULL)) {
            DWORD err = GetLastError();
            errno = (err == ERROR_NO_DATA || err == ERROR_BROKEN_PIPE) ? EPIPE : EIO;
            return -1;
        }
        if (written == 0) {  // no progress possible
            errno = EIO;
            return -1;
        }
        p += written;
        len -= written;
    }
    return 0;
}

bool win32_random_bytes(uint8_t *buf8) {
    return BCryptGenRandom(NULL, buf8, 8, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

bool win32_have_avx2(void) {
    // The OS checks processor support and enabled extended register state.
    static int available = -1;
    if (available < 0) available = IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE) != 0;
    return available != 0;
}
#endif