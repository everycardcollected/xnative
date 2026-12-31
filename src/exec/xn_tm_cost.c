// xn_tm_cost.c: what the texture memory owner's page protection costs (include/xn_tm_cost.h).
#include "xn_tm_cost.h"
#include "mem.h"
#include "xn_prof.h"
#include "xn_tm.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PAGE16 = 16384, NEAR = 4 * PAGE16, LISTS = 16, SPANS = 2048, LAST = 8 };
#define ADD(x, n) atomic_fetch_add_explicit(&(x), (n), memory_order_relaxed)
#define PEEK(x) atomic_load_explicit(&(x), memory_order_relaxed)

typedef struct { _Atomic uint64_t n, ns, max; } Clock;
static void clocked(Clock *c, uint64_t ns) {
  ADD(c->n, 1); ADD(c->ns, ns);
  uint64_t m = PEEK(c->max);
  while (ns > m && !atomic_compare_exchange_weak_explicit(&c->max, &m, ns, memory_order_relaxed, memory_order_relaxed)) {}
}

// The calls.
static Clock g_call[XN_COST_WHO], g_step[XN_COST_STEPS];
static _Atomic uint64_t g_pages[XN_COST_WHO], g_touching[XN_COST_WHO], g_near[XN_COST_WHO], g_unseen;
typedef struct { uint64_t va, end; int want; } Span;
typedef struct { _Atomic int taken; uint32_t n; Span at[SPANS]; } List;
static List g_list[LISTS];   // not per thread: a thread's own storage would be made in a fault handler
static _Thread_local struct { List *list; uint8_t who[4]; uint8_t depth, outer; } t_op;

// How many of these calls one call could have replaced: they give the same rights to pages next to each other (touching), or at most
// 64 KiB apart (near: an upper bound, the pages between may need other rights).
static void joins(int who, List *l) {
  static const uint32_t gaps[] = {701, 301, 132, 57, 23, 10, 4, 1};
  for (uint32_t k = 0; k < sizeof gaps / sizeof *gaps; k++)
    for (uint32_t gap = gaps[k], i = gap; i < l->n; i++) {
      const Span v = l->at[i];
      uint32_t j = i;
      for (; j >= gap && l->at[j - gap].va > v.va; j -= gap) l->at[j] = l->at[j - gap];
      l->at[j] = v;
    }
  uint64_t touching = 0, near = 0;
  for (uint32_t i = 1; i < l->n; i++) {
    const Span a = l->at[i - 1], b = l->at[i];
    if (a.want != b.want) continue;
    if (b.va <= a.end) touching++; else if (b.va - a.end <= NEAR) near++;
  }
  if (touching) ADD(g_touching[who], touching);
  if (near) ADD(g_near[who], near);
  l->n = 0;
}
static void c_open(int who) {
  if (t_op.depth < sizeof t_op.who) t_op.who[t_op.depth] = (uint8_t)who;
  if (!t_op.depth++) t_op.outer = (uint8_t)who;
  if (t_op.list || who == XN_COST_GRANT) return;
  for (uint32_t i = 0; i < LISTS; i++) {
    int no = 0;
    if (!PEEK(g_list[i].taken) && atomic_compare_exchange_strong_explicit(&g_list[i].taken, &no, 1, memory_order_acquire, memory_order_relaxed)) { t_op.list = &g_list[i]; return; }
  }
}
static void c_close(void) {
  if (--t_op.depth || !t_op.list) return;
  List *l = t_op.list;
  t_op.list = NULL;
  joins(t_op.outer, l);
  atomic_store_explicit(&l->taken, 0, memory_order_release);
}
static void c_call(uint64_t va, uint64_t n, int want, uint64_t ns) {
  const uint32_t d = t_op.depth;
  const int who = !d ? XN_COST_OTHER : t_op.who[d <= sizeof t_op.who ? d - 1 : sizeof t_op.who - 1];
  clocked(&g_call[who], ns);
  ADD(g_pages[who], n);
  if (who != XN_COST_GUARD && who != XN_COST_MARK) return;
  List *l = t_op.list;
  if (!l || who != t_op.outer) { ADD(g_unseen, 1); return; }
  if (l->n == SPANS) joins(who, l);
  l->at[l->n++] = (Span){va, va + n * PAGE16, want};
}

// Parts that are protected and written, over and over.
typedef struct { _Atomic uint32_t armed, seen; } Part;   // armed: the frame + 1; seen: frame << 8 | the last 8 frames, bit 0 = this one
static Part *g_part[XN_COST_WHO];                        // only what is protected takes memory
static _Atomic uint64_t g_armed[XN_COST_WHO], g_same[XN_COST_WHO], g_next[XN_COST_WHO], g_later[XN_COST_WHO], g_hot[XN_COST_WHO][LAST + 1];
static uint32_t frame(void) { return (uint32_t)xnProf3dFrame() & 0xffffffu; }

static void c_armed(int who, uint32_t page, uint32_t parts) {
  if (page >= MEM_PHYS_PAGES) return;
  const uint32_t f = frame();
  for (uint32_t p = 0; p < 4; p++) if (parts >> p & 1) { atomic_store_explicit(&g_part[who][page * 4ull + p].armed, f + 1, memory_order_relaxed); ADD(g_armed[who], 1); }
}
static void c_wrote(int who, uint32_t page, uint32_t parts) {
  if (page >= MEM_PHYS_PAGES) return;
  const uint32_t f = frame();
  for (uint32_t p = 0; p < 4; p++) {
    if (!(parts >> p & 1)) continue;
    Part *x = &g_part[who][page * 4ull + p];
    const uint32_t a = atomic_exchange_explicit(&x->armed, 0, memory_order_relaxed);
    if (!a) continue;
    if (f + 1 == a) ADD(g_same[who], 1); else if (f == a) ADD(g_next[who], 1); else { ADD(g_later[who], 1); continue; }
    const uint32_t s = PEEK(x->seen), by = f - (s >> 8);
    if (s && !by) continue;   // counted in this frame already
    const uint32_t seen = (s && by < LAST ? (s & 0xff) << by & 0xff : 0) | 1;
    atomic_store_explicit(&x->seen, f << 8 | seen, memory_order_relaxed);
    ADD(g_hot[who][__builtin_popcount(seen)], 1);
  }
}
static void c_step(int step, uint64_t ns) { clocked(&g_step[step], ns); }

void xnTmCostOn(void) {
  static const XnTmCost cost = {c_open, c_close, c_call, c_armed, c_wrote, c_step};
  if (xnTmCost()) return;
  for (int w = XN_COST_GUARD; w <= XN_COST_MARK; w++) if (!(g_part[w] = calloc(MEM_PHYS_PAGES * 4ull, sizeof(Part)))) return;
  atomic_store_explicit(&g_xn_tm_cost, &cost, memory_order_release);
}

// The lines.
typedef struct { uint64_t n, ns, max; } Seen;
static Seen take(Clock *c, Seen *last) {
  const Seen now = {PEEK(c->n), PEEK(c->ns), atomic_exchange_explicit(&c->max, 0, memory_order_relaxed)}, d = {now.n - last->n, now.ns - last->ns, now.max};
  *last = now;
  return d;
}
static uint64_t since(_Atomic uint64_t *x, uint64_t *last) { const uint64_t now = PEEK(*x), d = now - *last; *last = now; return d; }

int xnTmCostFormat(char *buf, size_t cap, uint64_t f3d, const XnTmTimes *now) {
  static uint64_t last_f; static XnTmTimes last; static Seen step[XN_COST_STEPS], call[XN_COST_WHO];
  static uint64_t pages[XN_COST_WHO], touching[XN_COST_WHO], near[XN_COST_WHO], unseen, armed[XN_COST_WHO], same[XN_COST_WHO], next[XN_COST_WHO], later[XN_COST_WHO], hot[XN_COST_WHO][LAST + 1];
  static const char *const steps[XN_TM_T_STEPS] = {"turn", "state", "plan", "protect", "convert", "earlier"};
  static const char *const names[XN_COST_STEPS] = {"held", "send", "hold", "report"};
  static const char *const who[XN_COST_WHO] = {"other", "guard", "mark", "grant"};
  const double fr = f3d > last_f ? (double)(f3d - last_f) : 1;
  size_t n = 0;
#define PUT(...) do { if (n < cap) n += (size_t)snprintf(buf + n, cap - n, __VA_ARGS__); } while (0)
  // Per frame: n, then ms/the longest one of each step.
  PUT("[TM_COST] f3d=%llu frames=%.0f", (unsigned long long)f3d, fr);
  for (int k = 0; now && k < 2; k++) {
    PUT(" %s=%.2f", k ? "other_syncs" : "submits", (double)(now->n[k] - last.n[k]) / fr);
    for (int i = 0; i < XN_TM_T_STEPS; i++) PUT(" %s%s=%.4f/%.3f", k ? "o_" : "", steps[i], (double)(now->ns[k][i] - last.ns[k][i]) / fr / 1e6, (double)now->max_ns[k][i] / 1e6);
  }
  if (now) last = *now;
  for (int i = 0; i < XN_COST_STEPS; i++) { const Seen d = take(&g_step[i], &step[i]); PUT(" %s=%.2f/%.4f/%.3f", names[i], (double)d.n / fr, (double)d.ns / fr / 1e6, (double)d.max / 1e6); }
  // Keep the old columns in the log.
  PUT(" surf_uses=0.00/0.0000/0.000 surf_before=0.00/0.0000/0.000 surf_after=0.00/0.0000/0.000 surf_report=0.00/0.0000/0.000 surf_late=0.00/0.0000/0.000");
  // Per frame: calls/16 KiB pages/ms/longest ms; of the calls, those that touching or near ones could have taken along.
  PUT("\n[TM_PROT] f3d=%llu frames=%.0f", (unsigned long long)f3d, fr);
  for (int w = 0; w < XN_COST_WHO; w++) {
    const Seen d = take(&g_call[w], &call[w]);
    PUT(" %s=%.1f/%.1f/%.4f/%.3f", who[w], (double)d.n / fr, (double)since(&g_pages[w], &pages[w]) / fr, (double)d.ns / fr / 1e6, (double)d.max / 1e6);
    if (w != XN_COST_GUARD && w != XN_COST_MARK) continue;
    PUT(" %s_touching=%.1f %s_near=%.1f", who[w], (double)since(&g_touching[w], &touching[w]) / fr, who[w], (double)since(&g_near[w], &near[w]) / fr);
    // 16 KiB parts protected; written after that in the same frame/the next one/later; the first two by how many of the last 8 frames had it.
    PUT(" %s_armed=%.1f %s_again=%.1f", who[w], (double)since(&g_armed[w], &armed[w]) / fr, who[w], (double)since(&g_same[w], &same[w]) / fr);
    PUT("/%.1f", (double)since(&g_next[w], &next[w]) / fr);
    PUT("/%.1f %s_of8=", (double)since(&g_later[w], &later[w]) / fr, who[w]);
    for (int i = 1; i <= LAST; i++) PUT("%s%.1f", i > 1 ? "/" : "", (double)since(&g_hot[w][i], &hot[w][i]) / fr);
  }
  PUT(" not_looked_at=%.1f", (double)since(&g_unseen, &unseen) / fr);
#undef PUT
  last_f = f3d;
  return (int)n;
}
