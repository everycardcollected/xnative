// Apply protection once per run after all page tables have been updated under the lock.
#ifndef XN_MEM_RUNS_H
#define XN_MEM_RUNS_H
#include <stdint.h>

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
static inline uint32_t memRunsFlush(uint32_t *g, uint32_t n, MemRunApply apply, void *ctx) {
    if (!n) return 0;
    memRunsSort(g, n);
    uint32_t runs = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t j = i + 1, len = 1;
        for (; j < n && (g[j] == g[j - 1] || g[j] == g[j - 1] + 1u); j++) len += g[j] != g[j - 1];
        apply(ctx, g[i], len);
        runs++;
        i = j;
    }
    return runs;
}
#endif
