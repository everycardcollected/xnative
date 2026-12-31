// cache_heavy.h: who may begin a big compile (cache.m buildCold1). At most `max` run at once; a compile nobody waits for (spec) begins
// only while fewer than `spec_max` run. If somebody starts to wait for it meanwhile (promoted() turns 1), it counts as any other from
// there on; else the game would stall behind builds that keep passing it. Pure: tests/unit/test_cache_heavy.c.
#ifndef XN_CACHE_HEAVY_H
#define XN_CACHE_HEAVY_H
#include <pthread.h>
#include <stdint.h>
#include <time.h>

static inline uint32_t cacheHeavyLimit(int spec, int promoted, uint32_t spec_max, uint32_t max) {
  return !spec ? max : promoted && max > spec_max ? max : spec_max;
}
// Under mu, which every end of a build takes before it broadcasts cv. promoted (may be NULL) is asked under mu, about the
// calling thread's own compile: atomic loads only.
static inline void cacheHeavyTake(pthread_mutex_t *mu, pthread_cond_t *cv, uint32_t *inflight, int spec, int (*promoted)(void),
                                  uint32_t spec_max, uint32_t max) {
  while (*inflight >= cacheHeavyLimit(spec, spec && promoted && promoted(), spec_max, max)) {
    if (spec && promoted) {   // nothing signals the promotion: look again every 5 ms
      const struct timespec ts = {.tv_sec = 0, .tv_nsec = 5 * 1000 * 1000};
      (void)pthread_cond_timedwait_relative_np(cv, mu, &ts);
    } else pthread_cond_wait(cv, mu);
  }
  ++*inflight;
}
#endif
