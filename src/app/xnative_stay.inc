// On Series X, together with xnative_pool.inc: pages of the streaming pool keep their address
// after the game unmaps them, and mapping the address again edits nothing. The logic and its rules: xn_stay.h. The pool may
// grow by 1024 MiB for it: from there on, and whenever the Mac is short of memory, old pages are taken back instead of adding new ones. Included once by xnative_pool.inc.
//
// One batch at a time (mu), from its first command to the end of the game's own function: so no other batch sees a page
// between its old and its new place. Lock order: mu, then the game's pool lock. The pool lock is held only while the
// game's table and queue are changed, never while pages are mapped.
#include "xn_stay.h"

enum { STAY_FN_SET = 0x55aa6a0, STAY_FN_DROP = 0xe8890, STAY_TABLE = 0x71bfb08, STAY_TABLE_N = 0x71bfb18,
       STAY_VIEW_A = 0x9e1dac0, STAY_VIEW_B = 0x9e1dad0, STAY_TIGHT_S = 10 };
static struct {
  int on, dead;              // on: the signatures fit. dead: something was not as expected, everything as without the switch
  int ready;
  pthread_mutex_t mu;        // all below
  XnStay s;
  XnStayClock clock;
  uint64_t a, b, table;      // the two windows and the game's table
  uint32_t cap;              // pages
  _Atomic int tight;         // seconds left in which the pool must not grow for kept pages: the Mac is or was short of memory
  uint64_t errors, ns, body_ns, wait_ns, longest_ns, bodies, edits_a, edits_b;
} g_stay = {.mu = PTHREAD_MUTEX_INITIALIZER};

static int rt_phys_scatter(void *ctx, const uint64_t *vas, const uint32_t *pages, uint32_t n, uint32_t rights);
static int rt_gpu_map_scatter_async(XnRuntime *rt, const uint64_t *vas, const uint32_t *pages, uint32_t n);
static void rt_cpm_wait_va(XnRuntime *rt, uint64_t va, uint64_t bytes);

static uint64_t stay_guest(XnRuntime *rt, uint32_t fn, uint64_t a0, uint64_t a1, int n) {
  uint64_t in[2] = {a0, a1}, ret = 0;
  if (rt_cpu_call(rt, m30GlueHostRt(rt->glue), rt->title_base + fn, in, n, &ret)) { g_stay.errors++; return UINT64_MAX; }
  return ret;
}
static uint32_t stay_unmap(void *ctx, uint32_t v) {   // +0x221ba60 without its last call
  HostRt *h = m30GlueHostRt(((XnRuntime *)ctx)->glue);
  const uint64_t at = g_stay.table + 8ull * v;
  uint64_t w = 0;
  if (hostRead(h, at, &w, 8)) { g_stay.errors++; return XN_STAY_NONE; }
  const uint32_t p = (uint32_t)(w >> 20) & XN_POOL_END;
  if (!(w & 0x7fff) || p >= g_pool.p.pages) return XN_STAY_NONE;
  w |= (uint64_t)XN_POOL_END << 20;
  if (hostWrite(h, at, &w, 8)) g_stay.errors++;
  return p;
}
static void stay_drop(void *ctx, uint32_t v) { (void)stay_guest(ctx, STAY_FN_DROP, v, 0, 1); }
static void stay_set(void *ctx, uint32_t v, uint32_t p) { (void)stay_guest(ctx, STAY_FN_SET, v, p, 2); }
static uint32_t stay_get(void *ctx, uint32_t v) {
  uint64_t w = 0;
  if (hostRead(m30GlueHostRt(((XnRuntime *)ctx)->glue), g_stay.table + 8ull * v, &w, 8)) { g_stay.errors++; return XN_STAY_NONE; }
  const uint32_t p = (uint32_t)(w >> 20) & XN_POOL_END;
  return p == XN_POOL_END ? XN_STAY_NONE : p;
}
static int stay_proven(void *ctx, uint32_t epoch) { (void)ctx; return xnStayProven(&g_stay.clock, epoch); }
static int stay_ready(void *ctx, uint64_t arrival, uint64_t *ticket) { return execMapsEpochReady(((XnRuntime *)ctx)->exec, arrival, ticket); }
static int stay_ended(void *ctx, uint64_t ticket) { return execMapsEpochEnded(((XnRuntime *)ctx)->exec, ticket); }

static int stay_start(XnRuntime *rt) {   // mu; the pool's view is mapped, so the game's start has made its tables
  if (g_stay.ready) return 1;
  HostRt *h = m30GlueHostRt(rt->glue);
  uint32_t n = 0;
  if (hostRead(h, rt->title_base + STAY_TABLE, &g_stay.table, 8) || hostRead(h, rt->title_base + STAY_TABLE_N, &n, 4) ||
      hostRead(h, rt->title_base + STAY_VIEW_A, &g_stay.a, 8) || hostRead(h, rt->title_base + STAY_VIEW_B, &g_stay.b, 8) ||
      !g_stay.table || !g_stay.a || !g_stay.b || !n || n > 0x200000u || !xnStayInit(&g_stay.s, n, g_pool.p.pages)) {
    g_stay.dead = 1;
    rt_log("[STAY] not used: the pager's tables are not as expected (%u addresses)", n);
    return 0;
  }
  rt_log("[STAY] pages stay at their address: %u addresses, windows 0x%llx and 0x%llx, up to %u MiB kept", n,
         (unsigned long long)g_stay.a, (unsigned long long)g_stay.b, g_stay.cap / 16);
  return g_stay.ready = 1;
}

static int stay_cmp(const void *x, const void *y) {
  const uint32_t a = ((const XnStayEdit *)x)->v, b = ((const XnStayEdit *)y)->v;
  return a < b ? -1 : a > b;
}
// The sides in the list are mapped (to the pages they name) or unmapped, in the order of their addresses.
static void stay_edit(XnRuntime *rt, XnStayList *l, int map) {
  if (!l->n) return;
  qsort(l->at, l->n, sizeof *l->at, stay_cmp);
  uint64_t *va = malloc(l->n * sizeof *va);
  uint32_t *pg = malloc(l->n * sizeof *pg);
  for (int side = XN_STAY_A; va && pg && side <= XN_STAY_B; side++) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < l->n; i++) if (l->at[i].side & side) {
      va[n] = (side == XN_STAY_A ? g_stay.a : g_stay.b) + (uint64_t)l->at[i].v * MEM_PAGE;
      pg[n++] = map ? g_pool.pages[l->at[i].phys] : MEM_NONE;
    }
    if (!n) continue;
    if (side == XN_STAY_A) {
      g_stay.edits_a += n;
      if (rt_phys_scatter(rt, va, map ? pg : NULL, n, OS_R | OS_W)) g_stay.errors++;
    } else {   // as rt_phys_scatter does it: not before an edit of the same addresses that a queue of the game still has
      g_stay.edits_b += n;
      for (uint32_t i = 0, j; i < n; i = j) {
        for (j = i + 1; j < n && va[j] == va[j - 1] + MEM_PAGE; j++) {}
        rt_cpm_wait_va(rt, va[i], (uint64_t)(j - i) * MEM_PAGE);
      }
      int cap_h = rt_cap_v2_submit_enter(rt);
      if (rt_gpu_map_scatter_async(rt, va, map ? pg : NULL, n)) g_stay.errors++;
      rt_cap_v2_submit_leave(rt, cap_h);
    }
  }
  if (!va || !pg) g_stay.errors++;
  free(va); free(pg);
}

// (L) The pages of s->out go to the back of the game's queue.
static void stay_give_back(XnPoolQ *q, const XnPoolLinks *io) {
  for (uint32_t i = 0; i < g_stay.s.out.n; i++) {
    const uint32_t p = g_stay.s.out.at[i].phys;
    if (p >= g_pool.p.pages) { g_stay.errors++; continue; }
    io->set_next(io->ctx, p, XN_POOL_END);
    if (q->front == XN_POOL_END) q->front = p; else io->set_next(io->ctx, q->back, p);
    q->back = p;
    q->free++;
  }
}

// Row M of the pass trace, before the game's own function runs: r = taken back, a = side added, 0 to 5 = the game's kinds. The first 60 runs.
static void stay_note(const XnStay *s, uint64_t t0) {
  char text[2048] = "";
  size_t at = 0;
  uint32_t pages = 0, runs = 0;
  const XnStayList *const l[2] = {&s->out, &s->add};
  for (int k = 0; k < 2; k++) for (uint32_t i = 0, j; i < l[k]->n; i = j, runs++) {
    for (j = i + 1; j < l[k]->n && l[k]->at[j].v == l[k]->at[j - 1].v + 1; j++) {}
    pages += j - i;
    if (runs < 60) at += (size_t)snprintf(text + at, sizeof text - at, " %c:%u+%u", k ? 'a' : 'r', l[k]->at[i].v, j - i);
  }
  for (uint32_t i = 0; i < s->ncmd; i++, runs++) {
    const uint32_t c = s->cmd[i], n = (c & 0xff) + 1;
    pages += n;
    if (runs < 60) at += (size_t)snprintf(text + at, sizeof text - at, " %u:%u+%u", c >> 29, c >> 8 & 0x1fffff, n);
  }
  if (pages) xnPassTraceMaps(t0, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), pages, text);
}

// The whole batch. 0: nothing was done, the caller goes the usual way.
static int rt_stay_batch(XnRuntime *rt, uint64_t batch, uint64_t begin, uint64_t end) {
  if (!g_stay.on || !atomic_load(&g_pool.live) || atomic_load(&g_pool.broken)) return 0;
  const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pthread_mutex_lock(&g_stay.mu);
  const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  HostRt *h = m30GlueHostRt(rt->glue);
  XnStay *s = &g_stay.s;
  const uint64_t lock = rt->title_base + POOL_LOCK, body = rt->title_base + POOL_FN_BODY;
  const uint32_t n = (uint32_t)((end - begin) / 4);
  const XnStayIo io = {rt, stay_unmap, stay_drop, stay_set, stay_get, stay_proven};
  uint32_t *cmd = malloc(4ull * n);
  XnPoolQ q;
  PoolLinks l = {h, 0};
  const XnPoolLinks links = {&l, pool_set_next};
  uint32_t first = 0, more = 0, need = 0;
  int done = 0;
  if (!cmd || g_stay.dead || hostRead(h, begin, cmd, 4ull * n) || !stay_start(rt) ||
      hostRead(h, rt->title_base + POOL_LINKS, &l.links, 8) || !l.links ||
      rt_cpu_call(rt, h, rt->title_base + POOL_FN_LOCK, &lock, 1, NULL)) goto out;
  if (!g_pool.started) {
    if (!hostRead(h, rt->title_base + POOL_QUEUE, &q, sizeof q) && (g_pool.started = xnPoolStart(&g_pool.p, &q)))
      (void)hostWrite(h, rt->title_base + POOL_QUEUE, &q, sizeof q);
  }
  if (!g_pool.started) { (void)rt_cpu_call(rt, h, rt->title_base + POOL_FN_UNLOCK, &lock, 1, NULL); goto out; }

  xnStayPump(&g_stay.clock, &(XnStayGpu){rt, stay_ready, stay_ended});
  int unmaps = 0;
  for (uint32_t i = 0; i < n && !unmaps; i++) unmaps = cmd[i] >> 29 >= 3;
  const uint32_t epoch = unmaps ? xnStayEpochOpen(&g_stay.clock, execArrivals(rt->exec)) : g_stay.clock.next - 1;
  done = xnStayBatch(s, &io, cmd, n, 1, epoch);
  if (!done) {
    g_stay.errors++;
    (void)rt_cpu_call(rt, h, rt->title_base + POOL_FN_UNLOCK, &lock, 1, NULL);
    goto out;
  }
  need = s->need;
  if (hostRead(h, rt->title_base + POOL_QUEUE, &q, sizeof q)) { g_stay.errors++; q.free = need; }
  if (q.free + s->out.n < need)
    xnStayReclaim(s, xnStayTakeBack(s->nkept, g_stay.cap, atomic_load(&g_stay.tight) > 0, need - q.free - s->out.n, g_pool.p.pages - atomic_load(&g_pool.p.added_pages)));
  (void)rt_cpu_call(rt, h, rt->title_base + POOL_FN_UNLOCK, &lock, 1, NULL);

  stay_edit(rt, &s->out, 0);   // before anyone can be handed these pages
  if (s->out.n || need) {
    (void)rt_cpu_call(rt, h, rt->title_base + POOL_FN_LOCK, &lock, 1, NULL);
    if (hostRead(h, rt->title_base + POOL_QUEUE, &q, sizeof q)) g_stay.errors++;
    else {
      stay_give_back(&q, &links);
      if (need) more = xnPoolReserveView(&g_pool.p, &q, &links, need, pool_late, rt, &first);
      if (hostWrite(h, rt->title_base + POOL_QUEUE, &q, sizeof q)) g_stay.errors++;
    }
    (void)rt_cpu_call(rt, h, rt->title_base + POOL_FN_UNLOCK, &lock, 1, NULL);
  }
  rt_pool_view_gpu(rt, first, more);
  if (need) rt_pool_wake();
  stay_edit(rt, &s->add, 1);
  if (__builtin_expect(g_xn_span != NULL, 0)) stay_note(s, t1);

  // What is left runs in the game's own function, in pieces no longer than the list it came in.
  struct { uint64_t begin, end; } range = {begin, begin};
  uint32_t zero[3] = {0};
  if (!s->ncmd && (hostWrite(h, batch, &range, sizeof range) || hostWrite(h, batch + 0x18, zero, sizeof zero))) g_stay.errors++;
  const uint64_t t2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  for (uint32_t at = 0; at < s->ncmd; at += n) {
    const uint32_t k = s->ncmd - at < n ? s->ncmd - at : n;
    uint32_t counts[3];
    xnStayCounts(s->cmd + at, k, counts);
    range.end = begin + 4ull * k;
    if (hostWrite(h, begin, s->cmd + at, 4ull * k) || hostWrite(h, batch, &range, sizeof range) || hostWrite(h, batch + 0x18, counts, sizeof counts)) g_stay.errors++;
    (void)rt_cpu_call(rt, h, body, &batch, 1, NULL);
    g_stay.bodies++;
  }
  g_stay.body_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t2;
  if (need) xnPoolTaken(&g_pool.p, need);
  xnStayRan(s, &io);
  if (s->failed) g_stay.errors++;
  atomic_fetch_add_explicit(&g_pool.batches, 1, memory_order_relaxed);
  xnSpanEnd("stay_body", s->ncmd, s->ncmd ? t2 : 0);
out:;
  const uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t1;
  g_stay.wait_ns += t1 - t0;
  if (__builtin_expect(g_xn_span != NULL, 0)) { g_xn_span("stay_wait", 0, t0, t1); g_xn_span("stay_batch", 0, t1, t1 + ns); }
  g_stay.ns += ns;
  if (ns > g_stay.longest_ns) g_stay.longest_ns = ns;
  pthread_mutex_unlock(&g_stay.mu);
  free(cmd);
  return done;
}

// Once a second, from the pool's worker; all counts are totals since the start. Pages, but for MiB and ms.
static void rt_stay_line(void) {
  if (!g_stay.on) return;
  const int level = xnMemGuardVmPressureLevel(), was = atomic_load(&g_stay.tight);   // 2 warn, 4 critical
  atomic_store(&g_stay.tight, level >= 2 ? STAY_TIGHT_S : was ? was - 1 : 0);
  if (level >= 2 && !was) rt_log("[STAY] the Mac is short of memory (level %d): the pool no longer grows for kept pages", level);
  if (!g_stay.on || pthread_mutex_trylock(&g_stay.mu)) return;
  const XnStayStats *t = &g_stay.s.s;
  if (g_stay.ready)
    rt_log("[STAY 1S] f3d=%llu on=1 kept_MiB=%u maps=%llu hits=%llu gpu_not_done=%llu fresh=%llu sides_added=%llu unmaps=%llu kept=%llu passed=%llu taken_back=%llu "
           "holds=%u odd=%llu refused=%llu batches=%llu empty=%llu bodies=%llu edits_a=%llu edits_b=%llu open_epochs=%u ms=%.1f body_ms=%.1f wait_ms=%.1f longest_ms=%.1f errors=%llu",
           (unsigned long long)xnProf3dFrame(), g_stay.s.nkept / 16, (unsigned long long)t->maps, (unsigned long long)t->hits, (unsigned long long)t->unproven,
           (unsigned long long)t->fresh, (unsigned long long)t->sides_added, (unsigned long long)t->unmaps, (unsigned long long)t->kept, (unsigned long long)t->passed,
           (unsigned long long)t->reclaimed, g_stay.s.ndrop, (unsigned long long)t->odd, (unsigned long long)t->refused, (unsigned long long)t->batches, (unsigned long long)t->empty,
           (unsigned long long)g_stay.bodies, (unsigned long long)g_stay.edits_a, (unsigned long long)g_stay.edits_b, g_stay.clock.next - g_stay.clock.done,
           (double)g_stay.ns / 1e6, (double)g_stay.body_ns / 1e6, (double)g_stay.wait_ns / 1e6, (double)g_stay.longest_ns / 1e6, (unsigned long long)g_stay.errors);
  pthread_mutex_unlock(&g_stay.mu);
}

static void rt_stay_install(XnRuntime *rt) {   // after the pool's own hook is in
  if (!g_xn_config.stay_put) return;
  static const struct { uint32_t rva; const char *b; uint32_t n; } sig[] = {
    {STAY_FN_SET, "\x4c\x8b\x05\x61\x54\xc1\x01\x89\xc8\x49\xb9\xff\xff\x0f\x00\x00\xfe\xff\xff\x89\xd1\x81\xe1\xff\xff\x1f\x00\x48\xc1\xe1\x14", 31},
    {0x221ba60, "\x56\x48\x83\xec\x20\xb8\xff\xff\xff\xff\x39\x0d\xa8\x40\xfa\x04\x76\x56\x48\x8b\x15\x8f\x40\xfa\x04", 25},
    {STAY_FN_DROP, "\x48\x8b\x15\x71\x72\x0d\x07\x89\xc8\x89\xc9\x41\xb8\x0f\x05\x00\x00", 17},   // what it calls
  };
  for (size_t i = 0; i < sizeof sig / sizeof *sig; i++)
    if (!scale_signature(rt, sig[i].rva, sig[i].b, sig[i].n)) { rt_log("[STAY] signature mismatch at +0x%x, not installed", sig[i].rva); return; }
  g_stay.cap = 16u * 1024u;
  g_stay.on = 1;
  rt_log("[STAY] the choice of addresses stays the game's");
  rt_log("[STAY] armed");
}
