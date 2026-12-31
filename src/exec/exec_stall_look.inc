// Part of exec_metal.m: the GPU doesn't come back from a ticket. Which of its passes began, which ended, and which sizes from memory does
// it use? A ticket that never ends reports nothing by itself: its times are read here from the counter heap while it hangs. Asked by the
// stall watcher (xnative_run.m), on a thread of its own. XNATIVE_STALL_LOOK=1: every job and every mesh draw leaves a line in the ring of
// exec_hang_names.inc, not only the particles'. The times need XNATIVE_PASS_TRACE on that frame.
static ExecFrame *__strong g_sl_frame[EXEC_FLIGHT];   // written at the commit; a ticket that hangs keeps its frame, so its slot stays as it is
static __unsafe_unretained ExecMetal *g_sl_dev;
static void sl_committed(__unsafe_unretained ExecMetal *d, ExecFrame *f, uint64_t ticket) {
  if (!g_xn_stall_look) return;
  g_sl_dev = d;
  g_sl_frame[ticket & (EXEC_FLIGHT - 1)] = f;
}
static void sl_draw(const ExecDraw *x, const ExecObject *o, uint64_t ticket, uint32_t op) {
  HnJob *const r = atomic_load_explicit(&g_hn, memory_order_relaxed);
  if (!r) return;   // made by the first job
  HnJob *j = &r[g_hn_at++ & (HN_RING - 1u)];
  atomic_store_explicit(&j->ticket, 0ull, memory_order_relaxed); atomic_thread_fence(memory_order_release);
  memset((char *)j + sizeof j->ticket, 0, sizeof *j - sizeof j->ticket);
  j->ind = (x->flags & EXEC_DRAW_INDIRECT) != 0u; j->args = j->ind ? x->args_va : 0ull;
  j->key = o->key32; j->pipe = x->pipeline; j->op = op;
  for (int k = 0; k < 3; k++) j->count[k] = x->count[k];
  atomic_store_explicit(&j->ticket, ticket, memory_order_release);
}
static double sl_time(id<MTL4CounterHeap> heap, uint32_t at, double freq) {
  NSData *b = heap && at < kSlots ? [heap resolveCounterRange:NSMakeRange((NSUInteger)at, 1)] : nil;
  return b.length >= 8 && freq > 0.0 ? (double)*(const uint64_t *)b.bytes / freq : 0.0;
}
// The two tables a job of the depth reduction names (user words 4 and 5) and the first constants of the buffer each begins with: loop limits come from there.
static void sl_tables(__unsafe_unretained ExecMetal *d, const HnJob *j) {
  for (uint32_t u = 4; u < 6u && u < HN_WORDS; u++) {
    uint32_t t[32] = {0}, c[12] = {0};
    const uint64_t at = j->user[u];
    if (!at) continue;
    if (!hn_read(d->mem, at, t, sizeof t)) { fprintf(stderr, "[STALL_LOOK]     table %u at %" PRIx64 ": not readable\n", u, at); continue; }
    fprintf(stderr, "[STALL_LOOK]     table %u at %" PRIx64 ":", u, at);
    for (uint32_t i = 0; i < 32u; i++) fprintf(stderr, "%s%08x", i % 8u ? " " : " | ", t[i]);
    const uint64_t cb = (uint64_t)t[0] | (uint64_t)(t[1] & 0xffffu) << 32;
    if (!hn_read(d->mem, cb, c, sizeof c)) { fprintf(stderr, "\n[STALL_LOOK]     its constants at %" PRIx64 ": not readable\n", cb); continue; }
    fprintf(stderr, "\n[STALL_LOOK]     its constants at %" PRIx64 ":", cb);
    for (uint32_t i = 0; i < 12u; i++) { float x; memcpy(&x, &c[i], 4); fprintf(stderr, " %u/%g", c[i], (double)x); }
    fprintf(stderr, "\n");
  }
}
// Per shader of the ticket: how many jobs, the most groups in one and the largest user word 7 (the skinning shaders search as many records as it says; nothing limits it).
static void sl_counts(uint64_t ticket) {
  enum { KEYS = 24 };
  HnJob *const ring = atomic_load_explicit(&g_hn, memory_order_acquire);
  struct { uint32_t key, jobs, word7; uint64_t groups; } k[KEYS]; uint32_t n = 0, over = 0;
  if (!ring) return;
  for (uint32_t i = 0; i < HN_RING; i++) {
    const HnJob *j = &ring[i];
    if (atomic_load_explicit(&j->ticket, memory_order_acquire) != ticket) continue;
    uint32_t at = 0;
    while (at < n && k[at].key != j->key) at++;
    if (at == n) { if (n == KEYS) { over++; continue; } memset(&k[n], 0, sizeof k[n]); k[n++].key = j->key; }
    const uint64_t groups = j->ind ? 0ull : (uint64_t)j->count[0] * j->count[1] * j->count[2];   // sizes from memory: hnSay reads them
    k[at].jobs++; if (groups > k[at].groups) k[at].groups = groups; if (j->user[7] > k[at].word7) k[at].word7 = j->user[7];
  }
  for (uint32_t i = 0; i < n; i++) {
    uint64_t gh[3] = {0};
    (void)keymap_audit_get(k[i].key, gh);
    fprintf(stderr, "[STALL_LOOK]   ticket %" PRIu64 " shader %016" PRIx64 ": %u jobs, at most %" PRIu64 " groups in one, largest user word 7: %u\n", ticket, gh[0], k[i].jobs, k[i].groups, k[i].word7);
  }
  if (over) fprintf(stderr, "[STALL_LOOK]   %u jobs of further shaders left out\n", over);
}
void execStallLook(uint64_t ticket, const char *when) {
  ExecMetal *const d = g_sl_dev;
  const TicketDiag *td = &g_tdiag[ticket & (EXEC_FLIGHT - 1)];
  if (!d) return;
  @autoreleasepool {
    ExecFrame *const f = g_sl_frame[ticket & (EXEC_FLIGHT - 1)];
    const double now = (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9, commit = (double)td->commit_ns * 1e-9;
    if (!f || f->ticket != ticket || td->ticket != ticket) { fprintf(stderr, "[STALL_LOOK %s] ticket %" PRIu64 " is not here any more\n", when, ticket); return; }
    id<MTL4CounterHeap> heap = d->hw[f->heap_hw]->heap;
    const double freq = (double)d->frequency;
    fprintf(stderr, "[STALL_LOOK %s] ticket %" PRIu64 " queue %u, committed %.1f ms ago, %u passes timed\n", when, ticket, f->heap_hw, (now - commit) * 1e3, f->nObsTs);
    for (uint32_t i = 0; i < f->nObsTs; i++) {
      const ObsTsRec *r = &f->obsTs[i];
      if (r->slot0 == UINT32_MAX || r->slot1 == UINT32_MAX) { fprintf(stderr, "[STALL_LOOK]   pass %u: not timed\n", r->pass_index); continue; }
      const double a = sl_time(heap, r->slot0, freq), z = sl_time(heap, r->slot1, freq);
      char from[48], to[48], what[320];   // a value from before the commit is an older ticket's: not written yet
      if (a > commit) snprintf(from, sizeof from, "began %.3f ms after the commit", (a - commit) * 1e3); else snprintf(from, sizeof from, "NOT BEGUN");
      if (z > commit) snprintf(to, sizeof to, "took %.3f ms", (z - a) * 1e3); else snprintf(to, sizeof to, "NOT ENDED");
      if (!xnPassTraceWhat(ticket, r->pass_index, what, sizeof what)) what[0] = 0;
      fprintf(stderr, "[STALL_LOOK]   pass %u: %s, %s | %s\n", r->pass_index, from, to, what);
    }
    // A pass whose times go on changing is being run again and again: a job that does not end is interrupted and restarted, a whole
    // number of 60 Hz pictures apart.
    if (f->nObsTs) {
      const ObsTsRec *r = &f->obsTs[f->nObsTs - 1u];
      uint32_t began = 0u; double last = 0.0, first = 0.0;
      if (r->slot0 != UINT32_MAX) for (uint32_t k = 0; k < 400u; k++) {
        const double a = sl_time(heap, r->slot0, freq);
        if (a != last) { if (k) { began++; if (!first) first = a; if (began <= 12u) fprintf(stderr, "[STALL_LOOK]   last pass begun again: %.3f ms after the commit, its end stands at %.3f\n", (a - commit) * 1e3, (sl_time(heap, r->slot1, freq) - commit) * 1e3); } last = a; }
        usleep(2000);
      }
      fprintf(stderr, "[STALL_LOOK]   the last pass was begun again %u times in about %.0f ms\n", began, ((double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9 - now) * 1e3);
    }
    rs_say(ticket);
    sl_counts(ticket);
    HnJob *const ring = atomic_load_explicit(&g_hn, memory_order_acquire);
    if (ring) {   // the last jobs, by the game's own names
      uint32_t at[12], n = 0;
      for (uint32_t i = 0; i < HN_RING; i++) if (atomic_load_explicit(&ring[i].ticket, memory_order_acquire) == ticket) at[n++ % 12u] = i;
      for (uint32_t k = n > 12u ? n - 12u : 0u; k < n; k++) {
        const HnJob *j = &ring[at[k % 12u]];
        uint64_t gh[3] = {0};
        (void)keymap_audit_get(j->key, gh);
        fprintf(stderr, "[STALL_LOOK]   job %u of %u: op %u %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " size %u,%u,%u%s user", k, n, j->op, gh[0], gh[1], gh[2], j->count[0], j->count[1], j->count[2], j->ind ? " (from memory)" : "");
        for (uint32_t u = 0; u < HN_WORDS; u++) fprintf(stderr, " %x", j->user[u]);
        fprintf(stderr, " heaps %" PRIx64 " %" PRIx64 "\n", j->view_heap, j->sampler_heap);
        if (n - k <= 3u) sl_tables(d, j);
      }
    }
    if (ring) (void)hnSay(stderr, ring, ticket, hn_read, d->mem);
    fflush(stderr);
  }
}
