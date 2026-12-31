#include "xnative_gpustall.h"
#include <stdarg.h>
#include <stdio.h>

typedef struct { char *out; size_t n, cap; } Text;
__attribute__((format(printf, 2, 3))) static void put(Text *t, const char *f, ...) {
  if (t->n >= t->cap) return;
  va_list a;
  va_start(a, f);
  const int w = vsnprintf(t->out + t->n, t->cap - t->n, f, a);
  va_end(a);
  if (w > 0) t->n += (size_t)w;
  if (t->n >= t->cap) t->n = t->cap ? t->cap - 1 : 0;
}
static double ms(uint64_t to, uint64_t from) { return to > from ? (double)(to - from) / 1e6 : 0.0; }
static double gb(uint64_t b) { return (double)b / 1073741824.0; }
static double mib(uint64_t b) { return (double)b / 1048576.0; }
static uint64_t least(uint64_t a, uint64_t b) { return a < b ? a : b; }
static const XnGpuStallSample *at(const XnGpuStall *g, uint64_t k) { return &g->ring[k % XN_GPU_STALL_RING]; }
static uint64_t oldest(const XnGpuStall *g) { return g->n > XN_GPU_STALL_RING ? g->n - XN_GPU_STALL_RING : 0; }

XnGpuStallEvent xnGpuStallStep(XnGpuStall *g, const XnGpuStallSample *s) {
  const uint64_t gap = g->n ? s->t_ns - at(g, g->n - 1)->t_ns : 0;
  const int moved = !g->n || s->ended != g->from.ended, idle = s->committed <= s->ended;
  g->ring[g->n++ % XN_GPU_STALL_RING] = *s;
  if (!moved || g->stuck) {   // the sample that shows the end belongs to the stall as well
    g->wired_min = least(g->wired_min, s->wired);
    g->free_min = least(g->free_min, s->free);
    if (gap > g->gap_max_ns) g->gap_max_ns = gap;
  }
  if (moved || idle) {
    const uint64_t was = g->stuck;
    if (was) {
      g->moved_ticket = was;
      g->moved_ns = s->t_ns - g->since_ns;
      g->moved_from = g->from;
      g->moved_wired_min = g->wired_min;
      g->moved_free_min = g->free_min;
      g->moved_gap_ns = g->gap_max_ns;
    }
    g->stuck = 0;
    g->since_ns = s->t_ns;
    g->from = *s;
    g->wired_min = s->wired;
    g->free_min = s->free;
    g->gap_max_ns = 0;
    return was ? XN_GS_MOVED : XN_GS_NONE;
  }
  if (g->stuck || s->t_ns - g->since_ns < XN_GPU_STALL_MS * 1000000ull) return XN_GS_NONE;
#if GPUSTALL_PLANT == 1
  if (s->free > 1ull << 30) return XN_GS_NONE;
#endif
  g->stuck = s->ended + 1;
  return XN_GS_STUCK;
}

static void put_mem(Text *t, const char *name, const XnGpuStallSample *s) {
  if (!s) put(t, " %s=n/a", name);
  else if (!s->wired) put(t, " %s=unread", name);
  else put(t, " %s(wired=%.2f free=%.2f inactive=%.2f compressed=%.2fGB)", name, gb(s->wired), gb(s->free), gb(s->inactive), gb(s->compressed));
}
static void put_changes(Text *t, const XnLedgerResidRec *r) {
  put(t, "listed=+%llu/%.1fMiB -%llu/%.1fMiB commits=%llu removal_only=%llu", (unsigned long long)r->added_n, mib(r->added_bytes),
      (unsigned long long)r->removed_n, mib(r->removed_bytes), (unsigned long long)r->commits, (unsigned long long)r->rm_only_commits);
}
// Where the static set's requests stood at `now`: in attached mode the last one can be long ago.
static void put_requests(Text *t, const XnLedgerResidWatch *w, int ledger_ok, uint64_t now) {
  const uint64_t run = w->running_since[XN_LEDGER_BUCKET_STATIC], dyn = w->running_since[XN_LEDGER_BUCKET_DYNAMIC];
  const XnLedgerResidRec *r = &w->last[XN_LEDGER_BUCKET_STATIC];
  if (run) put(t, " static_request=running for %.0fms", ms(now, run));
  else put(t, " static_request=none running");
  if (dyn) put(t, " dynamic_request=running for %.0fms", ms(now, dyn));
  if (w->set_commit_since) put(t, " set_commit=running for %.0fms", ms(now, w->set_commit_since));
  if (!ledger_ok) put(t, " last=unknown");
  else if (!r->end_ns) put(t, " last=never");
  else put(t, " last(ended=-%.0fms took=%.1fms entries=%llu)", ms(now, r->end_ns), ms(r->end_ns, r->start_ns), (unsigned long long)r->n_live);
}

size_t xnGpuStallStuckText(const XnGpuStall *g, const XnLedgerResidWatch *w, int ledger_ok, char *out, size_t cap) {
  Text t = {out, 0, cap};
  const XnGpuStallSample *s = at(g, g->n - 1);
  put(&t, "ticket=%llu no ticket finished for %.0f ms: behind it=%llu, committed meanwhile=%llu", (unsigned long long)g->stuck,
      ms(s->t_ns, g->since_ns), (unsigned long long)(s->committed - g->stuck), (unsigned long long)(s->committed - g->from.committed));
  put_mem(&t, "then", &g->from);
  put_mem(&t, "now", s);
  put(&t, " wired_min=%.2fGB swapped=%llu out, %llu in (pages) sample_gap_max=%.0fms", gb(g->wired_min),
      (unsigned long long)(s->swapouts - g->from.swapouts), (unsigned long long)(s->swapins - g->from.swapins), (double)g->gap_max_ns / 1e6);
  put_requests(&t, w, ledger_ok, s->t_ns);
  put(&t, " up_ms=%.0f", (double)s->t_ns / 1e6);
  return t.n;
}
size_t xnGpuStallMovedText(const XnGpuStall *g, const XnLedgerResidWatch *w, int ledger_ok, char *out, size_t cap) {
  Text t = {out, 0, cap};
  const XnGpuStallSample *s = at(g, g->n - 1);
  put(&t, "ticket=%llu finished after %.0f ms: finished=%llu committed meanwhile=%llu", (unsigned long long)g->moved_ticket,
      (double)g->moved_ns / 1e6, (unsigned long long)(s->ended - g->moved_from.ended), (unsigned long long)(s->committed - g->moved_from.committed));
  put_mem(&t, "then", &g->moved_from);
  put_mem(&t, "now", s);
  put(&t, " wired_min=%.2fGB free_min=%.2fGB swapped=%llu out, %llu in (pages) sample_gap_max=%.0fms", gb(g->moved_wired_min), gb(g->moved_free_min),
      (unsigned long long)(s->swapouts - g->moved_from.swapouts), (unsigned long long)(s->swapins - g->moved_from.swapins), (double)g->moved_gap_ns / 1e6);
  put_requests(&t, w, ledger_ok, s->t_ns);
  put(&t, " up_ms=%.0f", (double)s->t_ns / 1e6);
  return t.n;
}

int xnGpuStallRunning(XnGpuStall *g, const XnLedgerResidWatch *w, uint32_t bucket) {
  const uint64_t run = w->running_since[bucket], now = at(g, g->n - 1)->t_ns;
  if (!run || run == g->running[bucket] || now < run + XN_GPU_STALL_MS * 1000000ull) return 0;
  g->running[bucket] = run;
  return 1;
}
static const XnGpuStallSample *before(const XnGpuStall *g, uint64_t t_ns) {   // the last sample at or before it
  for (uint64_t k = g->n; k-- > oldest(g);)
    if (at(g, k)->t_ns <= t_ns) return at(g, k);
  return NULL;
}
static const XnGpuStallSample *after(const XnGpuStall *g, uint64_t t_ns) {    // the first one at or after it
  const XnGpuStallSample *s = NULL;
  for (uint64_t k = g->n; k-- > oldest(g) && at(g, k)->t_ns >= t_ns;) s = at(g, k);
  return s;
}
// `finished` as this sample saw it, and how long before `t_ns` a sample first saw it.
static void put_finished(Text *t, const char *name, const XnGpuStall *g, const XnGpuStallSample *s, uint64_t t_ns) {
  if (!s) { put(t, " %s=n/a", name); return; }
  uint64_t first = s->t_ns;
  for (uint64_t k = oldest(g); k < g->n; k++)
    if (at(g, k)->ended == s->ended) { first = at(g, k)->t_ns; break; }
  put(t, " %s(finished=%llu seen=%+.0fms unfinished=%llu)", name, (unsigned long long)s->ended, ((double)first - (double)t_ns) / 1e6,
      (unsigned long long)(s->committed - least(s->ended, s->committed)));
}
size_t xnGpuStallRequestText(const XnGpuStall *g, const XnLedgerResidRec *r, const XnLedgerResidRec *q, char *out, size_t cap) {
  static const char *const path[XN_LEDGER_REQ_PATH_COUNT] = {"commit", "timer", "startup"};
  Text t = {out, 0, cap};
  const XnGpuStallSample *a = before(g, r->start_ns), *b = after(g, r->end_ns);
  put(&t, "took=%.1fms set=%s path=%s up_ms=%.0f..%.0f entries=%llu", ms(r->end_ns, r->start_ns), r->bucket == XN_LEDGER_BUCKET_STATIC ? "static" : "dynamic",
      r->path < XN_LEDGER_REQ_PATH_COUNT ? path[r->path] : "?", (double)r->start_ns / 1e6, (double)r->end_ns / 1e6, (unsigned long long)r->n_live);
  if (r->prev_end_ns) put(&t, " since_last_request=%.0fms ", ms(r->start_ns, r->prev_end_ns));
  else put(&t, " since_last_request=first ");
  put_changes(&t, r);
  put_finished(&t, "start", g, a, r->start_ns);
  put_finished(&t, "end", g, b, r->end_ns);
  if (a && b) put(&t, " committed meanwhile=%llu", (unsigned long long)(b->committed - a->committed));
  put_mem(&t, "before", a);
  put_mem(&t, "after", b);
  if (q->end_ns) {
    put(&t, " | last quick one: ended=-%.0fms took=%.1fms ", ms(r->start_ns, q->end_ns), ms(q->end_ns, q->start_ns));
    put_changes(&t, q);
    put_mem(&t, "then", after(g, q->end_ns));
  } else {
    put(&t, " | last quick one: none");
  }
  return t.n;
}
size_t xnGpuStallRunningText(const XnGpuStall *g, const XnLedgerResidWatch *w, int ledger_ok, uint32_t bucket, char *out, size_t cap) {
  Text t = {out, 0, cap};
  const XnGpuStallSample *s = at(g, g->n - 1), *a = before(g, w->running_since[bucket]);
  put(&t, "set=%s not ended after %.0f ms up_ms=%.0f..", bucket == XN_LEDGER_BUCKET_STATIC ? "static" : "dynamic", ms(s->t_ns, w->running_since[bucket]),
      (double)w->running_since[bucket] / 1e6);
  put_finished(&t, "start", g, a, w->running_since[bucket]);
  put_finished(&t, "now", g, s, s->t_ns);
  put_mem(&t, "before", a);
  put_mem(&t, "now", s);
  put_requests(&t, w, ledger_ok, s->t_ns);
  return t.n;
}
