// exec_rt_freed.h: what the title freed of its ray structures' memory (XNATIVE_RT_FREED, switch RT_FREED). Pure code: no Metal, no title.
// Tested by tests/unit/test_rt_freed.c (XN_RF_PLANT: its planted faults).
// Without it a structure stays until another is written over its memory or the limit throws it out by age, and the limit also throws out
// what the title still names (a gap in shadows and reflections: with XNATIVE_HW_RT=only nothing can build it again).
// Any thread of the title leaves a note: one address (its own free of structure memory), or a range (pages of the streaming pool it takes
// back). The encoding thread, which runs behind the title, reads them now and then. A note is about what lay there when it was left, so
// it must not hit a structure that was built there later but is encoded by now. Each record therefore keeps how many notes there were
// when it was last written (born); only a later note counts. A note between a build's recording and its encoding misses that build: it
// then stays until it is overwritten or thrown out. The other way round, dropping what is in use, cannot happen by order; and a structure
// that scenes still name after the note stays as long as they do (execRtFreedMayDrop).
#ifndef EXEC_RT_FREED_H
#define EXEC_RT_FREED_H
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t va, bytes, seq; } ExecRtFreedNote;   // bytes 0: the structure named at va; else all that begin in [va, va + bytes)
typedef struct {
  pthread_mutex_t mu;
  ExecRtFreedNote *at;
  uint32_t n, cap;
  _Atomic uint64_t count;   // notes so far, the last one's seq
  _Atomic uint64_t lost;    // no room: such a structure stays until it is overwritten
} ExecRtFreedQ;
enum { EXEC_RT_FREED_MOST = 1u << 18, EXEC_RT_FREED_EVERY = 32u, EXEC_RT_FREED_IDLE = 128u, EXEC_RT_FREED_AT_ONCE = 256u };   // notes held; scene builds between two readings; scene builds without a use before a drop; most drops a reading

static inline void execRtFreedNote(ExecRtFreedQ *q, uint64_t va, uint64_t bytes) {
  pthread_mutex_lock(&q->mu);
  if (q->n == q->cap && q->cap < EXEC_RT_FREED_MOST) {
    const uint32_t cap = q->cap ? q->cap * 2u : 1024u;
    ExecRtFreedNote *a = realloc(q->at, cap * sizeof *a);
    if (a) q->at = a, q->cap = cap;
  }
  const uint64_t seq = atomic_load_explicit(&q->count, memory_order_relaxed) + 1u;
  if (q->n < q->cap) q->at[q->n++] = (ExecRtFreedNote){va, bytes, seq};
  else atomic_fetch_add_explicit(&q->lost, 1u, memory_order_relaxed);
  atomic_store_explicit(&q->count, seq, memory_order_release);
  pthread_mutex_unlock(&q->mu);
}
// Takes all notes; the caller frees them.
static inline ExecRtFreedNote *execRtFreedTake(ExecRtFreedQ *q, uint32_t *n) {
  pthread_mutex_lock(&q->mu);
  ExecRtFreedNote *a = q->at;
  *n = q->n;
  q->at = NULL; q->n = q->cap = 0u;
  pthread_mutex_unlock(&q->mu);
  return a;
}
// For a record that is written now.
static inline uint64_t execRtFreedBorn(ExecRtFreedQ *q) { return atomic_load_explicit(&q->count, memory_order_acquire); }
static inline int execRtFreedApplies(uint64_t seq, uint64_t born) {
#if XN_RF_PLANT == 1   // planted: an old note hits the structure built there since
  (void)born; return seq != 0u;
#else
  return seq > born;
#endif
}

// The ranges by address, for one look at every record. Overlapping ranges keep the latest note of each start.
static inline int execRtFreedCmp(const void *x, const void *y) {
  const ExecRtFreedNote *a = x, *b = y;
  return a->va < b->va ? -1 : a->va > b->va ? 1 : a->seq < b->seq ? -1 : a->seq > b->seq;
}
// Moves the ranges to the front, cut into pages of 64 KiB, sorted, one entry a page with its latest note. Returns their number; *out is new memory.
static inline uint32_t execRtFreedPages(const ExecRtFreedNote *a, uint32_t n, ExecRtFreedNote **out) {
  uint64_t want = 0u;
  *out = NULL;
  for (uint32_t i = 0; i < n; i++) if (a[i].bytes) want += (a[i].va + a[i].bytes - 1u) / 65536u - a[i].va / 65536u + 1u;
  if (!want || want > 1u << 24) return 0u;
  ExecRtFreedNote *p = malloc(want * sizeof *p);
  if (!p) return 0u;
  uint32_t k = 0u, m = 0u;
  for (uint32_t i = 0; i < n; i++)
    if (a[i].bytes)
      for (uint64_t g = a[i].va / 65536u; g <= (a[i].va + a[i].bytes - 1u) / 65536u; g++) p[k++] = (ExecRtFreedNote){g * 65536u, 65536u, a[i].seq};
  qsort(p, k, sizeof *p, execRtFreedCmp);
  for (uint32_t i = 0; i < k; i++) {
    if (m && p[m - 1u].va == p[i].va) p[m - 1u] = p[i];   // same page, later note
    else p[m++] = p[i];
  }
  *out = p;
  return m;
}
// The latest note about the page va lies in; 0 = none.
static inline uint64_t execRtFreedSeqAt(const ExecRtFreedNote *p, uint32_t n, uint64_t va) {
  const uint64_t g = va / 65536u * 65536u;
  uint32_t lo = 0u, hi = n;
  while (lo < hi) {
    const uint32_t mid = (lo + hi) / 2u;
    if (p[mid].va < g) lo = mid + 1u; else hi = mid;
  }
  return lo < n && p[lo].va == g ? p[lo].seq : 0u;
}
// used: the scene build that last named it, or its own build if later.
static inline int execRtFreedMayDrop(uint32_t tlasSeq, uint32_t used) {
#if XN_RF_PLANT == 2   // planted: at once, also when the last scene still names it
  (void)tlasSeq; (void)used; return 1;
#else
  return used <= tlasSeq && tlasSeq - used >= EXEC_RT_FREED_IDLE;
#endif
}
#endif
