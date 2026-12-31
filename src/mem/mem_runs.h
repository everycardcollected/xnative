/* memMark's protection changes in runs. Pure: no lock, no Mem, no syscall.
 *
 * memMark changes the tables of n pages, then the host protection of every CPU alias grain of them. Done grain by
 * grain that is one mprotect per page per alias (thousands in one call).
 * The caller instead collects the alias grains into a buffer; memRunsFlush sorts them, drops repeats and
 * hands each maximal run of consecutive grains to the caller's apply once (mem.m apply(m, g, len): the protection the
 * tables say, adjacent equal changes in one mprotect).
 *
 * Soundness: apply derives the protection from the tables only, so applying [g, g + len) once leaves every grain as
 * applying each grain alone would; a grain applied twice is a no-op the second time. The tables are all written
 * before the first apply and the caller holds mem's lock across both, so no grant or mark interleaves;
 * memMark returns only after the last run, which is all that pagetrack's order (protect, then take) relies on.
 *
 * MEM_RUNS_CUT_LAST (tests only, the --neg control): each run is applied without its last grain (a page left with
 * its old protection on one alias); the pt_mem stress invariants must catch it. */
#ifndef XN_MEM_RUNS_H
#define XN_MEM_RUNS_H
#include <stdint.h>

enum { MEM_RUNS_EXACT = 0, MEM_RUNS_PER_GRAIN = 1, MEM_RUNS_CUT_LAST = 2 };
typedef void (*MemRunApply)(void *ctx, uint32_t g, uint32_t len);

static inline void memRunsSort(uint32_t *g, uint32_t n) { /* shell sort: no allocation, no libc callback */
    static const uint32_t gaps[] = {701, 301, 132, 57, 23, 10, 4, 1};
    for (uint32_t k = 0; k < sizeof gaps / sizeof gaps[0]; k++)
        for (uint32_t gap = gaps[k], i = gap; i < n; i++) {
            const uint32_t v = g[i];
            uint32_t j = i;
            for (; j >= gap && g[j - gap] > v; j -= gap) g[j] = g[j - gap];
            g[j] = v;
        }
}
/* Sorts g[0..n) in place and applies each maximal run of consecutive distinct grains once. Returns the runs applied.
 * mode MEM_RUNS_PER_GRAIN: one apply per distinct grain (the bench's baseline). */
static inline uint32_t memRunsFlush(uint32_t *g, uint32_t n, MemRunApply apply, void *ctx, int mode) {
    if (!n) return 0;
    memRunsSort(g, n);
    uint32_t runs = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t j = i + 1, len = 1;
        for (; j < n && (g[j] == g[j - 1] || (mode != MEM_RUNS_PER_GRAIN && g[j] == g[j - 1] + 1u)); j++) len += g[j] != g[j - 1];
        const uint32_t use = mode == MEM_RUNS_CUT_LAST ? len - 1u : len;
        if (use) apply(ctx, g[i], use);
        runs++;
        i = j;
    }
    return runs;
}
#endif
