#include "engine/cellrow.h"

#include <string.h>

#include "engine/terminal.h"

#if defined(__x86_64__) && !defined(__ILP32__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define CELLROW_AVX2 1
#endif

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#define INLINE static inline __attribute__((always_inline))

// Looks lie in the pool at whole 32 bytes, and a row has CELL_OVERRUN bytes of
// room past its cells, so they are copied 32 bytes at a time.
INLINE char *put_cell(char *out, const char *pool, VisualHandle h) {
    const char *from = pool + (h & VISUAL_OFFSET_MASK);
    size_t len = cell_length(h);
    size_t at = 0;
    do {
        memcpy(out + at, from + at, 32);
        at += 32;
    } while (at < len);
    return out + len;
}

INLINE size_t format_cells(const VisualHandle *cells, size_t block, size_t end, char *dst, size_t len,
                           uint32_t *offs) {
    const char *pool = visual_bytes(0);
    char *out = dst + len;
    size_t c = block * CELL_BLOCK;
    for (; c + CELL_BLOCK <= end; c += CELL_BLOCK) {
        offs[block++] = (uint32_t)(out - dst);
        const VisualHandle *q = cells + c;
        if (((q[0] | q[1] | q[2] | q[3]) >> (VISUAL_LEN_SHIFT + 5)) == 0) {
            // All shorter than 32 bytes.
            for (unsigned i = 0; i < CELL_BLOCK; i++) {
                memcpy(out, pool + (q[i] & VISUAL_OFFSET_MASK), 32);
                out += cell_length(q[i]);
            }
        } else {
            for (unsigned i = 0; i < CELL_BLOCK; i++) out = put_cell(out, pool, q[i]);
        }
    }
    if (c < end) {
        offs[block] = (uint32_t)(out - dst);
        for (; c < end; c++) out = put_cell(out, pool, cells[c]);
    }
    return (size_t)(out - dst);
}

// ---- rows: formatted once, rebuilt by blocks of cells ----------------------
//
// A row keeps its bytes and the offset at which every block of CELL_BLOCK cells
// starts. A row with no changed block is left alone. One with a single run of
// changed blocks is patched in place; one with more is rebuilt into the spare
// buffer by copying the runs of clean blocks (one piece each) and formatting
// only the dirty ones (render.asm's row_rebuild). A clean gap shorter than
// MIN_GAP between dirty runs is formatted along with them, since a copy costs
// about as much as a few formatted cells.

#define MIN_GAP 4

INLINE size_t take_dirty(uint8_t *dirty, size_t n, uint64_t *bits) {
    size_t count = 0;
    size_t words = (n + 63) / 64;
    for (size_t w = 0; w < words; w++) {
        uint64_t word = 0;
        for (size_t k = 0; k < 64 && w * 64 + k < n; k += 16) {
            uint8_t *chunk = dirty + w * 64 + k;
#if defined(__SSE2__)
            __m128i zero = _mm_setzero_si128();
            __m128i v = _mm_loadu_si128((const __m128i *)(const void *)chunk);
            word |= (uint64_t)((uint32_t)_mm_movemask_epi8(_mm_cmpgt_epi8(v, zero))) << k;
            _mm_storeu_si128((__m128i *)(void *)chunk, zero);
#else
            for (size_t i = 0; i < 16; i++) word |= (uint64_t)(chunk[i] != 0) << (k + i);
            memset(chunk, 0, 16);
#endif
        }
        bits[w] = word;
        count += (size_t)__builtin_popcountll(word);
    }
    bits[words] = 0;
    return count;
}

size_t cellrow_take_dirty(uint8_t *dirty, size_t n, uint64_t *bits) {
    return take_dirty(dirty, n, bits);
}

// The first block >= b whose bit is set (a sentinel bit stops the scan).
INLINE size_t next_set(const uint64_t *bits, size_t b) {
    size_t w = b >> 6;
    uint64_t m = bits[w] & (~UINT64_C(0) << (b & 63));
    while (m == 0) m = bits[++w];
    return w << 6 | (size_t)__builtin_ctzll(m);
}

// The first block >= b whose bit is clear, at most limit.
INLINE size_t next_clear(const uint64_t *bits, size_t b, size_t limit) {
    size_t w = b >> 6;
    uint64_t m = ~bits[w] & (~UINT64_C(0) << (b & 63));
    while (m == 0) m = ~bits[++w];
    size_t at = w << 6 | (size_t)__builtin_ctzll(m);
    return at < limit ? at : limit;
}

// The end of the dirty run that starts at b, short clean gaps included; *next
// is the start of the one after it, `blocks` or more when it is the last.
INLINE size_t run_end(const uint64_t *bits, size_t b, size_t blocks, size_t *next) {
    for (;;) {
        size_t e = next_clear(bits, b, blocks);
        *next = e < blocks ? next_set(bits, e) : blocks;
        if (*next >= blocks || *next >= e + MIN_GAP) return e;
        b = *next;
    }
}

// Copy the clean blocks [from, to) of the previous buffer to `len` of the
// next, shifting their offsets; returns the new length.
INLINE size_t copy_clean(const char *prev, const uint32_t *prev_offs, char *next, uint32_t *next_offs, size_t from,
                         size_t to, size_t len) {
    if (from >= to) return len;
    size_t start = prev_offs[from];
    size_t run = prev_offs[to] - start;
    for (size_t i = from; i < to; i++) {
        next_offs[i] = (uint32_t)(prev_offs[i] - start + len);
    }
    memcpy(next + len, prev + start, run);
    return len + run;
}

INLINE size_t block_cell(size_t block, size_t width) {
    return block * CELL_BLOCK < width ? block * CELL_BLOCK : width;
}

// Full blocks of short visuals need exactly one load per cell.
INLINE size_t short_format(const VisualHandle *cells, size_t b, size_t e, char *out,
                           size_t len, uint32_t *offs, const Terminal *t) {
    if (t->longest > 32 || e * CELL_BLOCK > t->cache_width) {
        return format_cells(cells, b, block_cell(e, t->cache_width), out, len, offs);
    }
    const char *pool = visual_bytes(0);
    for (; b < e; b++) {
        offs[b] = (uint32_t)len;
        for (size_t j = 0; j < CELL_BLOCK; j++) {
            VisualHandle h = cells[b * CELL_BLOCK + j];
            memcpy(out + len, pool + (h & VISUAL_OFFSET_MASK), 32);
            len += cell_length(h);
        }
    }
    return len;
}

// A clean stretch may end partway through a vector. The following dirty
// block replaces any excess, or it lands in the row's padding.
INLINE size_t short_copy(const char *cur, const uint32_t *offs, char *out, uint32_t *next,
                         size_t from, size_t to, size_t len) {
    if (from == to) return len;
    size_t start = offs[from], bytes = offs[to] - start;
    for (size_t i = from; i < to; i += 8) {
        for (size_t j = 0; j < 8; j++) next[i+j] = (uint32_t)(offs[i+j] - start + len);
    }
    if (bytes <= 128) {
        for (size_t i = 0; i < bytes; i += 32) memcpy(out + len + i, cur + start + i, 32);
    } else memcpy(out + len, cur + start, bytes);
    return len + bytes;
}

// Short rows fit a single dirty mask. Patch isolated runs directly, and
// rebuild disjoint runs without scanning the clean gaps for set bits.
INLINE void short_row(Terminal *t, size_t row, uint64_t dirty) {
    size_t width = t->cache_width, blocks = t->row_blocks;
    const VisualHandle *cells = t->cell_visual + row * width;
    size_t slot = t->row_slot[row];
    char *cur = t->row_store + slot * t->row_room;
    uint32_t *offs = t->row_offs + slot * (blocks + 8);
    if (!dirty) return;
    size_t b = (size_t)__builtin_ctzll(dirty);
    size_t e = 64u - (unsigned)__builtin_clzll(dirty);
    if (e - b <= 3) {
        size_t end = block_cell(e, width);
        size_t start = offs[b], old = offs[e], len = t->row_lens[row];
        size_t n = 0;
        for (size_t c = b * CELL_BLOCK; c < end; c++) n += cell_length(cells[c]);
        if (start + n != old) {
            memmove(cur + start + n, cur + old, len + 1 - old);
            size_t shift = start + n - old;
            for (size_t i = e; i <= blocks; i += 8) {
                for (size_t j = 0; j < 8; j++) offs[i + j] += (uint32_t)shift;
            }
            t->row_lens[row] = len + shift;
        }
        char saved[CELL_OVERRUN];
        memcpy(saved, cur + start + n, sizeof(saved));
        short_format(cells, b, e, cur, start, offs, t);
        memcpy(cur + start + n, saved, sizeof(saved));
        return;
    }
    char *out = t->row_store + t->spare_slot * t->row_room;
    uint32_t *next = t->row_offs + t->spare_slot * (blocks + 8);
    size_t pos = 0, len = 0;
    uint64_t spread = dirty | (dirty << 1) | (dirty << 2) | (dirty << 3);
    uint64_t starts = dirty & ~(spread << 1);
    uint64_t ends = dirty & ~((dirty | (dirty >> 1) | (dirty >> 2) | (dirty >> 3)) >> 1);
    while (starts) {
        b = (size_t)__builtin_ctzll(starts);
        e = (size_t)__builtin_ctzll(ends) + 1;
        len = short_copy(cur, offs, out, next, pos, b, len);
        len = short_format(cells, b, e, out, len, next, t);
        pos = e;
        starts &= starts - 1;
        ends &= ends - 1;
    }
    len = short_copy(cur, offs, out, next, pos, blocks, len);
    next[blocks] = (uint32_t)len;
    if (row) out[len++] = '\n';
    out[len] = 0;
    t->row_slot[row] = t->spare_slot;
    t->spare_slot = (uint32_t)slot;
    t->row_lens[row] = len;
}

INLINE void render_row(Terminal *t, size_t row) {
    const size_t width = t->cache_width;
    const size_t blocks = t->row_blocks;
    const VisualHandle *cells = t->cell_visual + row * width;
    uint64_t *bits = t->block_bits;
    size_t count = take_dirty(t->block_dirty + row * t->dirty_stride, t->dirty_stride, bits);
    // A row never built, or mostly dirty, is formatted whole.
    bool full = t->all_rows_dirty || t->row_lens[row] == 0 || count * 4 >= blocks * 3;
    if (!full && count == 0) return;
#ifdef _WIN32
    if (row + 1 > t->repack_rows) t->repack_rows = row + 1;
#endif
    char *cur = t->row_store + t->row_slot[row] * t->row_room;
    uint32_t *cur_offs = t->row_offs + t->row_slot[row] * (blocks + 8);
    size_t b = 0;
    size_t e = 0;
    size_t next = 0;
    if (!full) {
        bits[blocks >> 6] |= UINT64_C(1) << (blocks & 63);  // sentinel
        b = next_set(bits, 0);
        e = run_end(bits, b, blocks, &next);
        if (next >= blocks) {
            // Patch in place. The tail moves only when the run's length
            // changed; formatting overruns its cells, so the tail's first
            // bytes are saved and put back.
            size_t end = block_cell(e, width);
            size_t n = 0;
            for (size_t c = b * CELL_BLOCK; c < end; c++) n += cell_length(cells[c]);
            size_t start = cur_offs[b];
            size_t old_end = cur_offs[e];
            size_t len = t->row_lens[row];
            if (start + n != old_end) {
                memmove(cur + start + n, cur + old_end, len + 1 - old_end);
                size_t shift = start + n - old_end;
                len += shift;
                for (size_t i = e; i <= blocks; i++) cur_offs[i] = (uint32_t)(cur_offs[i] + shift);
                t->row_lens[row] = len;
            }
            char saved[CELL_OVERRUN];
            memcpy(saved, cur + start + n, sizeof(saved));
            (void)format_cells(cells, b, end, cur, start, cur_offs);
            memcpy(cur + start + n, saved, sizeof(saved));
            return;
        }
    }
    char *out = t->row_store + t->spare_slot * t->row_room;
    uint32_t *out_offs = t->row_offs + t->spare_slot * (blocks + 8);
    size_t len = 0;
    if (full) {
        len = format_cells(cells, 0, width, out, 0, out_offs);
    } else {
        // Rebuild: copy each clean stretch, format each dirty run.
        size_t pos = 0;
        for (;;) {
            len = copy_clean(cur, cur_offs, out, out_offs, pos, b, len);
            len = format_cells(cells, b, block_cell(e, width), out, len, out_offs);
            pos = e;
            if (next >= blocks) break;
            b = next;
            e = run_end(bits, b, blocks, &next);
        }
        len = copy_clean(cur, cur_offs, out, out_offs, pos, blocks, len);
    }
    out_offs[blocks] = (uint32_t)len;
    if (row != 0) {
        out[len++] = '\n';
    }
    out[len] = '\0';
    uint32_t slot = t->spare_slot;
    t->spare_slot = t->row_slot[row];
    t->row_slot[row] = slot;
    t->row_lens[row] = len;
}

INLINE void render_rows(Terminal *t) {
    for (size_t row = t->cache_height; row-- > 0;) {
        if (!t->row_dirty[row] && !t->all_rows_dirty) continue;
        t->row_dirty[row] = 0;
        if (t->row_masks) {
            uint64_t mask = t->row_masks[row];
            t->row_masks[row] = 0;
            if (!t->all_rows_dirty && t->row_lens[row]) {
                short_row(t, row, mask);
                continue;
            }
        }
        render_row(t, row);
    }
    t->all_rows_dirty = false;
}

static void render_any(Terminal *t) {
    render_rows(t);
}

INLINE bool update_cells(uint8_t *dirty, VisualHandle *shown, const VisualHandle *looks, size_t from, size_t n,
                         bool keep) {
    uint32_t any = 0;
    for (size_t c = from; c < n; c += CELL_BLOCK) {
        uint32_t changed = 0;
        size_t end = c + CELL_BLOCK < n ? c + CELL_BLOCK : n;
        for (size_t i = c; i < end; i++) {
            changed |= shown[i] ^ looks[i];
            if (keep) shown[i] = looks[i];
        }
        dirty[c / CELL_BLOCK] |= changed != 0;
        any |= changed;
    }
    return any != 0;
}

static bool compare_any(uint8_t *dirty, const VisualHandle *now, const VisualHandle *was, size_t n) {
    return update_cells(dirty, (VisualHandle *)was, now, 0, n, false);
}

static bool replace_any(uint8_t *dirty, VisualHandle *shown, const VisualHandle *looks, size_t n) {
    return update_cells(dirty, shown, looks, 0, n, true);
}

#ifdef CELLROW_AVX2
#define AVX2 __attribute__((target("avx2,bmi,popcnt")))

AVX2 static void render_avx2(Terminal *t) {
    render_rows(t);
}

// Two blocks at a time.
AVX2 INLINE bool update_avx2(uint8_t *dirty, VisualHandle *shown, const VisualHandle *looks, size_t n, bool keep) {
    size_t c = 0;
    unsigned any = 0;
    for (; c + 2 * CELL_BLOCK <= n; c += 2 * CELL_BLOCK) {
        __m256i now = _mm256_loadu_si256((const __m256i *)(const void *)(looks + c));
        __m256i was = _mm256_loadu_si256((const __m256i *)(const void *)(shown + c));
        unsigned same = (unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(now, was)));
        if (keep) _mm256_storeu_si256((__m256i *)(void *)(shown + c), now);
        unsigned changed = same ^ 0xffu;
        dirty[c / CELL_BLOCK] |= (changed & 0xfu) != 0;
        dirty[c / CELL_BLOCK + 1] |= changed > 0xfu;
        any |= changed;
    }
    return update_cells(dirty, shown, looks, c, n, keep) || any;
}

AVX2 static bool compare_avx2(uint8_t *dirty, const VisualHandle *now, const VisualHandle *was, size_t n) {
    return update_avx2(dirty, (VisualHandle *)was, now, n, false);
}

AVX2 static bool replace_avx2(uint8_t *dirty, VisualHandle *shown, const VisualHandle *looks, size_t n) {
    return update_avx2(dirty, shown, looks, n, true);
}
#endif

const CellRowOps *cellrow_ops(void) {
#ifdef CELLROW_AVX2
    static const CellRowOps avx2 = {render_avx2, compare_avx2, replace_avx2};
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("popcnt")) {
        return &avx2;
    }
#endif
    static const CellRowOps any = {render_any, compare_any, replace_any};
    return &any;
}