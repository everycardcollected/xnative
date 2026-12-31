// Leave GPU work out on purpose, to learn something. The picture is wrong meanwhile. Two developer tools:
// XNATIVE_NO_GPU=<first 3D frame>:<presents>   in that window no draw, dispatch or acceleration structure build is encoded. Clears, copies, page
// maps, labels, queries, fences and presents go on, so the title sees every event it waits for. The window's frame time is about what a free GPU and
// free encoding would give. The log says it, next to as many presents before. Script: "set NO_GPU <presents>", from now. End the run after the
// window: what the GPU should have written then is missing, and later work may read it.
// XNATIVE_SKIP_PIPELINES=<file>   the pipelines named in the file are not run. The file is read again when it changes, twice a second at most, so a
// glitch can be hunted in one running game. One item a line:
// 1a2b3c4d      a pipeline by the key32 that XNATIVE_PASS_PROF prints (the same in every run of one build)
// part 0 2      every pipeline whose key32 % 2 is 0: halve the suspects, then "part 0 4" and so on
// draws 0 2     the same, but only draws in passes with a depth image: prefer this. Without half of the dispatches the GPU can hang, and without the
// last full-screen pass the screen keeps the last whole picture, as if nothing had been left out. The same goes for the key of such a pass.
// # comment
// A bad line leaves the list as it was, and the log says so. An empty file skips nothing.
// Off, each point is a relaxed load and a branch. The state is a weak symbol, so nothing needs a new object file.
#ifndef XN_SKIP_H
#define XN_SKIP_H
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { XN_SKIP_KEYS = 256, XN_SKIP_PARTS = 32 };
typedef struct {
  uint32_t nkeys, nparts;
  uint32_t key[XN_SKIP_KEYS];
  struct { uint32_t k, n; bool draws; } part[XN_SKIP_PARTS];
  _Atomic uint64_t hits[XN_SKIP_KEYS + XN_SKIP_PARTS];   // work left out, by line; keys first
} XnSkipList;

typedef struct {
  _Atomic uint32_t no_gpu;                 // inside the window
  XnSkipList *_Atomic list;                // NULL: nothing is skipped. A list is never changed or freed once here
} XnSkip;
__attribute__((weak)) XnSkip g_xn_skip;

static inline bool xnNoGpu(void) { return __builtin_expect(atomic_load_explicit(&g_xn_skip.no_gpu, memory_order_relaxed) != 0, 0); }

__attribute__((noinline, unused)) static bool xnSkipFind(XnSkipList *l, uint32_t key, bool geometry) {
  for (uint32_t i = 0; i < l->nkeys; i++)
    if (l->key[i] == key) { atomic_fetch_add_explicit(&l->hits[i], 1, memory_order_relaxed); return true; }
  for (uint32_t i = 0; i < l->nparts; i++)
    if ((geometry || !l->part[i].draws) && key % l->part[i].n == l->part[i].k) { atomic_fetch_add_explicit(&l->hits[l->nkeys + i], 1, memory_order_relaxed); return true; }
  return false;
}
static inline bool xnSkipPipeline(uint32_t key, bool geometry) {
  XnSkipList *l = atomic_load_explicit(&g_xn_skip.list, memory_order_acquire);
  return __builtin_expect(l != NULL, 0) && xnSkipFind(l, key, geometry);
}

// The file's text into *l. 0, or the number of the first bad line (*l is then half filled: drop it).
__attribute__((unused)) static uint32_t xnSkipParse(const char *s, XnSkipList *l) {
  memset(l, 0, sizeof *l);
  for (uint32_t line = 1; *s; line++) {
    char t[96];
    const size_t len = strcspn(s, "\n");
    const char *at = s;
    s += len + (s[len] == '\n');
    size_t n = strcspn(at, "#\n");
    while (n && (at[n - 1] == ' ' || at[n - 1] == '\t' || at[n - 1] == '\r')) n--;
    while (n && (*at == ' ' || *at == '\t')) { at++; n--; }
    if (!n) continue;
    if (n >= sizeof t) return line;
    memcpy(t, at, n);
    t[n] = 0;
    uint32_t k, m;
    int end = 0;
    const bool draws = !strncmp(t, "draws ", 6);
    if (draws || !strncmp(t, "part ", 5)) {
      if (strchr(t, '-') || sscanf(t + (draws ? 6 : 5), "%u %u%n", &k, &m, &end) != 2 || t[(draws ? 6 : 5) + end] || !m || k >= m || l->nparts == XN_SKIP_PARTS) return line;
      l->part[l->nparts].k = k;
      l->part[l->nparts].draws = draws;
      l->part[l->nparts++].n = m;
    } else {
      if (n != 8 || strspn(t, "0123456789abcdefABCDEF") != 8 || l->nkeys == XN_SKIP_KEYS) return line;
      l->key[l->nkeys++] = (uint32_t)strtoul(t, NULL, 16);
    }
  }
  return 0;
}

// The window's tick, once per present by the presenting thread.
enum { XN_NO_GPU_MAX = 2000 };
typedef struct {
  uint64_t first, frames;                  // from the environment; frames 0: nothing asked
  uint32_t script;                         // presents a script asks for
  uint64_t left, want, last_ns, seen;
  uint32_t in[XN_NO_GPU_MAX], before[XN_NO_GPU_MAX];   // us
  uint32_t nin;
} XnNoGpu;

__attribute__((unused)) static bool xnNoGpuParse(const char *s, XnNoGpu *g) {
  char *end;
  if (*s < '0' || *s > '9') return false;
  const uint64_t first = strtoull(s, &end, 10);
  if (*end != ':' || end[1] < '1' || end[1] > '9') return false;
  const uint64_t n = strtoull(end + 1, &end, 10);
  if (*end || n > XN_NO_GPU_MAX) return false;
  g->first = first;
  g->frames = n;
  return true;
}
__attribute__((unused)) static int xnSkipCmp(const void *a, const void *b) {
  const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return (x > y) - (x < y);
}
__attribute__((unused)) static void xnNoGpuStat(uint32_t *v, uint32_t n, char *out, size_t cap) {
  uint64_t sum = 0;
  for (uint32_t i = 0; i < n; i++) sum += v[i];
  qsort(v, n, sizeof *v, xnSkipCmp);
  if (n) snprintf(out, cap, "mean %.2f median %.2f p95 %.2f ms of %u", (double)sum / n / 1000, v[n / 2] / 1000.0, v[(uint64_t)n * 95 / 100] / 1000.0, n);
  else snprintf(out, cap, "none");
}
// The length of the line written to out, 0 most of the time.
__attribute__((unused)) static size_t xnNoGpuTick(XnNoGpu *g, uint64_t f, uint64_t f3d, uint64_t now_ns, char *out, size_t cap) {
  const uint32_t us = g->last_ns ? (uint32_t)((now_ns - g->last_ns) / 1000) : 0;
  int n = 0;
  g->last_ns = now_ns;
  if (g->left) {
    // The first presents still show work encoded before: at most 3 frames are in flight.
    if (g->want - g->left >= 4 || g->want < 12) g->in[g->nin++] = us;
    if (!--g->left) {
      char a[96], b[96];
      atomic_store_explicit(&g_xn_skip.no_gpu, 0, memory_order_relaxed);
      xnNoGpuStat(g->in, g->nin, a, sizeof a);
      xnNoGpuStat(g->before, (uint32_t)g->seen, b, sizeof b);
      n = snprintf(out, cap, "[NO_GPU f=%llu f3d=%llu] end. Without draws and dispatches: %s presents. Before: %s\n", (unsigned long long)f, (unsigned long long)f3d, a, b);
      g->seen = 0;
    }
    return n > 0 ? (size_t)n : 0;
  }
  const uint32_t ask = __atomic_exchange_n(&g->script, 0, __ATOMIC_RELAXED);
  const uint64_t want = ask ? ask : g->frames && f3d && f3d >= g->first ? g->frames : 0;
  if (f3d && us) g->before[g->seen++ % XN_NO_GPU_MAX] = us;
  if (!want) return 0;
  if (!ask) g->frames = 0;
  const uint64_t have = g->seen < XN_NO_GPU_MAX ? g->seen : XN_NO_GPU_MAX, take = want < have ? want : have;
  for (uint64_t i = 0; i < take; i++) g->in[i] = g->before[(g->seen - take + i) % XN_NO_GPU_MAX];   // the newest
  memcpy(g->before, g->in, take * sizeof *g->in);
  g->seen = take;
  g->want = g->left = want;
  g->nin = 0;
  atomic_store_explicit(&g_xn_skip.no_gpu, 1, memory_order_relaxed);
  n = snprintf(out, cap, "[NO_GPU f=%llu f3d=%llu] start: %llu presents without draws and dispatches\n", (unsigned long long)f, (unsigned long long)f3d, (unsigned long long)want);
  return n > 0 ? (size_t)n : 0;
}
#endif
