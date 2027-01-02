#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE  // sched_getaffinity
#elif defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE  // expose _SC_NPROCESSORS_ONLN under _POSIX_C_SOURCE
#endif

#include "engine/pipeline.h"

#if defined(_WIN32)

Pipeline *pipeline_start(Terminal *t, FILE *out, bool changes) {
    (void)t;
    (void)out;
    (void)changes;
    return NULL;
}
bool pipeline_submit(Pipeline *p, Terminal *t) {
    (void)p;
    (void)t;
    return false;
}
bool pipeline_finish(Pipeline *p) {
    (void)p;
    return false;
}

#else

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(__linux__)
#include <sched.h>
#endif

#define RING 64u   // frames in flight to a file or pipe
#define RING_TTY 8u  // and to a terminal, which an interrupt should stop soon
#define RING_BYTES ((size_t)1 << 19)  // what they may hold, or four whole frames
// Handing over costs more than a small frame does, so frames go over by the
// batch, and a sleeping writer is woken for half a ring of them.
#define SPIN 64u  // checks before a waiting side sleeps

// What a frame changed, packed in the ring's words: for each changed row its
// number and how many blocks of cells follow, each a place and its cells; or
// WHOLE_ROW and every cell.
#define WHOLE_ROW UINT32_MAX
typedef struct {
    _Alignas(64) size_t at;  // its first word
    size_t end;  // all words handed over up to here, skipped ones included
    size_t rows;
    size_t updates;
    uint32_t longest;  // the longest look so far
    bool all;      // format every row whole
    bool repaint;  // the terminal may show anything: draw every cell
} Packet;

struct Pipeline {
    Packet packets[RING];
    uint32_t *words;
    uint32_t *updates;
    size_t size;
    size_t whole;  // the most words a frame takes
    size_t width, height, stride;
    uint32_t limit;  // frames in flight, at most RING
    Terminal view;  // the writer's grid and row buffers
    FILE *out;
    pthread_t thread;
    // head counts frames handed over (effect's thread), done the frames
    // written (writer). Packet n % RING is the effect's while n - done < limit
    // is being checked, and the writer's while done <= n < head. Each side
    // counts ahead on its own and tells the other by the batch.
    _Alignas(64) _Atomic uint32_t head;
    _Alignas(64) _Atomic uint32_t done;
    // The effect's thread's own: frames made, words used, and the block bits.
    _Alignas(64) uint32_t made;
    size_t used;
    size_t told;  // used at the last hand-over
    uint64_t *bits;
    _Alignas(64) atomic_bool quit;
    atomic_bool failed;
    int error;  // the failed write's errno, set before `failed`
    atomic_bool writer_sleeping;
    atomic_bool effect_sleeping;
    _Atomic uint32_t wake_at;  // the done count that wakes the effect's thread
    pthread_mutex_t lock;
    pthread_cond_t frames;  // the writer waits here
    pthread_cond_t room;    // the effect's thread waits here
};

static inline void relax(void) {
#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
    __builtin_ia32_pause();
#endif
}

static long usable_cpus(void) {
#if defined(__linux__)
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        return CPU_COUNT(&set);
    }
#endif
    return sysconf(_SC_NPROCESSORS_ONLN);
}

static void wake(Pipeline *p, pthread_cond_t *cond) {
    pthread_mutex_lock(&p->lock);
    pthread_cond_signal(cond);
    pthread_mutex_unlock(&p->lock);
}

static void write_packet(Pipeline *p, const Packet *packet) {
    Terminal *v = &p->view;
    const uint32_t *from = p->words + packet->at;
    for (size_t k = 0; k < packet->updates; k += 2) {
        uint32_t cell = from[k];
        uint32_t row = cell / (uint32_t)p->width;
        uint32_t col = cell % (uint32_t)p->width;
        v->cell_visual[cell] = from[k + 1];
        if (v->row_masks) v->row_masks[row] |= UINT64_C(1) << (col / CELL_BLOCK);
        else v->block_dirty[row * p->stride + col / CELL_BLOCK] = 1;
        v->row_dirty[row] = 1;
    }
    for (size_t k = 0; k < packet->rows; k++) {
        size_t row = *from++;
        uint32_t blocks = *from++;
        VisualHandle *cells = v->cell_visual + row * p->width;
        uint8_t *dirty = v->block_dirty + row * p->stride;
        v->row_dirty[row] = 1;
        if (blocks == WHOLE_ROW) {
            memcpy(cells, from, p->width * sizeof(VisualHandle));
            if (v->row_masks) v->row_masks[row] = UINT64_MAX >> (64 - v->row_blocks);
            else memset(dirty, 1, v->row_blocks);
            from += p->width;
            continue;
        }
        for (; blocks; blocks--) {
            size_t block = *from++;
            memcpy(cells + block * CELL_BLOCK, from, CELL_BLOCK * sizeof(VisualHandle));
            if (v->row_masks) v->row_masks[row] |= UINT64_C(1) << block;
            else dirty[block] = 1;
            from += CELL_BLOCK;
        }
    }
    v->longest = packet->longest;
    if (packet->all) v->all_rows_dirty = true;
    if (packet->repaint) v->repaint = true;
    int rc;
    if (v->cells_only) {
        rc = terminal_emit_changes(v, p->out);
    } else {
        terminal_render_rows(v);
        rc = terminal_emit_frame(v, p->out);
    }
    if (rc != 0) {
        p->error = errno;
        atomic_store(&p->failed, true);
    }
}

static void *writer(void *arg) {
    Pipeline *p = arg;
    const uint32_t batch = p->limit / 8;
    uint32_t done = 0;
    unsigned spins = 0;
    for (;;) {
        // quit is read before head: once it is set, head is final.
        bool quit = atomic_load(&p->quit);
        uint32_t head = atomic_load_explicit(&p->head, memory_order_acquire);
        if (head == done) {
            if (quit) return NULL;
            if (spins++ < SPIN) {
                relax();
                continue;
            }
            spins = 0;
            pthread_mutex_lock(&p->lock);
            atomic_store(&p->writer_sleeping, true);
            if (atomic_load(&p->head) == done && !atomic_load(&p->quit)) {
                pthread_cond_wait(&p->frames, &p->lock);
            }
            atomic_store(&p->writer_sleeping, false);
            pthread_mutex_unlock(&p->lock);
            continue;
        }
        spins = 0;
        while (done != head) {
            // After a failed write the frames are only taken, so the effect's
            // thread never waits on a full ring.
            if (!atomic_load_explicit(&p->failed, memory_order_relaxed)) {
                write_packet(p, &p->packets[done % RING]);
            }
            done++;
            if (done != head && done % batch != 0) continue;
            atomic_store(&p->done, done);
            if (atomic_load(&p->effect_sleeping) && (int32_t)(done - atomic_load(&p->wake_at)) >= 0) {
                wake(p, &p->room);
            }
        }
    }
}

static void pipeline_free(Pipeline *p) {
    free(p->updates);
    free(p->view.row_masks);
    free(p->words);
    free(p->bits);
    p->view.move_cursor_to_top = NULL;  // borrowed
    terminal_free(&p->view);
    pthread_cond_destroy(&p->frames);
    pthread_cond_destroy(&p->room);
    pthread_mutex_destroy(&p->lock);
    free(p);
}

Pipeline *pipeline_start(Terminal *t, FILE *out, bool changes) {
    const char *threads = getenv("GLYPHFX_THREADS");
    if ((threads && (strcmp(threads, "0") == 0 || strcmp(threads, "1") == 0)) || usable_cpus() < 2) {
        return NULL;
    }
    size_t width = t->visible_right > 0 ? (size_t)t->visible_right : 0;
    size_t height = t->visible_top > 0 ? (size_t)t->visible_top : 0;
    if (!width || !height) return NULL;
    void *memory = NULL;
    if (posix_memalign(&memory, 64, sizeof(Pipeline)) != 0) return NULL;
    Pipeline *p = memory;
    memset(p, 0, sizeof(*p));
    pthread_mutex_init(&p->lock, NULL);
    pthread_cond_init(&p->frames, NULL);
    pthread_cond_init(&p->room, NULL);
    p->out = out;
    p->width = width;
    p->height = height;
    p->limit = changes ? RING_TTY : RING;
    p->view.cells_only = changes;
    p->view.move_cursor_to_top = t->move_cursor_to_top;
    terminal_view_init(&p->view, t->visible_right, t->visible_top);
    p->stride = p->view.dirty_stride;
    if (!changes && p->view.row_blocks <= 64) p->view.row_masks = calloc(height, sizeof(uint64_t));
    p->whole = height * (width + 3);  // a word more than WHOLE_ROW for rows of three blocks
    p->size = RING_BYTES / sizeof(uint32_t) > p->whole * 4 ? RING_BYTES / sizeof(uint32_t) : p->whole * 4;
    p->words = malloc(p->size * sizeof(uint32_t));
    p->bits = calloc(p->stride / 64 + 2, sizeof(uint64_t));
    if (!p->words || !p->bits || pthread_create(&p->thread, NULL, writer, p) != 0) {
        pipeline_free(p);
        return NULL;
    }
    if (t->sparse && width <= UINT32_MAX / height) {
        t->updates_cap = p->whole & ~(size_t)1;
        t->updates = p->updates = malloc(t->updates_cap * sizeof(uint32_t));
    }
    return p;
}

// Hands the frames made so far to the writer.
static void hand_over(Pipeline *p) {
    p->told = p->used;
    atomic_store(&p->head, p->made);
    uint32_t done = atomic_load_explicit(&p->done, memory_order_relaxed);
    bool worth = p->made - done >= p->limit / 2 ||
                 (p->made != done && p->used - p->packets[done % RING].end >= p->size / 4);
    if (worth && atomic_load(&p->writer_sleeping)) {
        wake(p, &p->frames);
    }
}

// Whether the ring has room for any frame once `done` are written; if so, its
// first word.
static bool frame_fits(Pipeline *p, uint32_t done, size_t *at) {
    if (p->made - done >= p->limit) return false;
    size_t start = p->used % p->size;
    size_t skip = start + p->whole > p->size ? p->size - start : 0;
    size_t written = p->made == done ? p->used : p->packets[(done - 1) % RING].end;
    if (p->used + skip + p->whole - written > p->size) return false;
    p->used += skip;
    *at = skip ? 0 : start;
    return true;
}

// Sleeps until half of the frames in flight are written.
static void wait_for_room(Pipeline *p) {
    hand_over(p);
    pthread_mutex_lock(&p->lock);
    uint32_t done = atomic_load(&p->done);
    uint32_t wake_at = done + (p->made - done + 1) / 2;
    atomic_store(&p->wake_at, wake_at);
    atomic_store(&p->effect_sleeping, true);
    if ((int32_t)(atomic_load(&p->done) - wake_at) < 0) {
        if (atomic_load(&p->writer_sleeping)) pthread_cond_signal(&p->frames);
        pthread_cond_wait(&p->room, &p->lock);
    }
    atomic_store(&p->effect_sleeping, false);
    pthread_mutex_unlock(&p->lock);
}

// Packs a changed row and returns the next free word.
static uint32_t *pack_row(const Pipeline *p, Terminal *t, size_t row, bool all, uint32_t *to) {
    const VisualHandle *cells = t->cell_visual + row * p->width;
    size_t blocks = cellrow_take_dirty(t->block_dirty + row * p->stride, p->stride, p->bits);
    *to++ = (uint32_t)row;
    // The writer formats a mostly changed row whole.
    if (all || blocks * 4 >= t->row_blocks * 3) {
        *to++ = WHOLE_ROW;
        memcpy(to, cells, p->width * sizeof(VisualHandle));
        return to + p->width;
    }
    *to++ = (uint32_t)blocks;
    for (size_t w = 0; blocks; w++) {
        for (uint64_t bits = p->bits[w]; bits; bits &= bits - 1, blocks--) {
            size_t block = w * 64 + (size_t)__builtin_ctzll(bits);
            *to++ = (uint32_t)block;
            memcpy(to, cells + block * CELL_BLOCK, CELL_BLOCK * sizeof(VisualHandle));
            to += CELL_BLOCK;
        }
    }
    return to;
}

bool pipeline_submit(Pipeline *p, Terminal *t) {
    size_t at;
    unsigned spins = 0;
    while (!frame_fits(p, atomic_load_explicit(&p->done, memory_order_acquire), &at)) {
        if (spins == 0) hand_over(p);
        if (spins++ < SPIN) {
            relax();
        } else {
            wait_for_room(p);
            spins = 1;
        }
    }
    bool all = t->all_rows_dirty || t->repaint;
    Packet *packet = &p->packets[p->made % RING];
    uint32_t *to = p->words + at;
    size_t rows = 0;
    packet->updates = 0;
    if (p->updates && !all) {
        packet->updates = t->updates_len;
        memcpy(to, p->updates, t->updates_len * sizeof(uint32_t));
        to += t->updates_len;
    } else {
        for (size_t row = 0; row < p->height; row++) {
            if (!t->row_dirty[row] && !all) continue;
            t->row_dirty[row] = 0;
            to = pack_row(p, t, row, all, to);
            rows++;
        }
    }
    t->updates_len = 0;
    p->used += (size_t)(to - (p->words + at));
    packet->at = at;
    packet->end = p->used;
    packet->rows = rows;
    packet->longest = t->longest;
    packet->all = all;
    packet->repaint = t->repaint;
    t->all_rows_dirty = false;
    t->repaint = false;
    p->made++;
    if (p->made - atomic_load_explicit(&p->head, memory_order_relaxed) >= p->limit / 8 ||
        p->used - p->told >= p->size / 8) {
        hand_over(p);
    }
    return !atomic_load_explicit(&p->failed, memory_order_relaxed);
}

bool pipeline_finish(Pipeline *p) {
    hand_over(p);
    atomic_store(&p->quit, true);
    wake(p, &p->frames);
    pthread_join(p->thread, NULL);
    bool ok = !atomic_load(&p->failed);
    int error = p->error;
    pipeline_free(p);
    if (!ok) errno = error;
    return ok;
}

#endif
