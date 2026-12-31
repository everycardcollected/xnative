// [TICK_F] (src/exec/xn_ticket_count.h) on the mock device of test_exec_async_compute.c. The mock counts the tickets that it was
// handed, exec their reasons: both must be equal. Then one small case for each way a fence is cut, tickets in flight, and the list of retired objects.
#define main async_compute_main
#include "test_exec_async_compute.c"
#undef main
static MockDev D;
static int bad;
#define WANT(what, is, want) do { const uint64_t i_ = (is), w_ = (want); if (i_ != w_) { printf("FAIL %s: %llu instead of %llu\n", what, (unsigned long long)i_, (unsigned long long)w_); bad = 1; } } while (0)
static uint64_t why(uint32_t hw, uint32_t r) { const XnTicketFrame *f = &xnBurstFrame()->tk; return f->why[hw][r][0] + f->why[hw][r][1] + f->why[hw][r][2]; }
static uint64_t reasons(void) { uint64_t n = 0; for (uint32_t h = 0; h < 3; h++) for (uint32_t r = 0; r < XN_TK_N; r++) n += why(h, r); return n; }
static void settled(Exec *e) { execDrain(e); mock_settled(&D); }
static Exec *start(int manual) {
  Exec *e = make_exec(&D, EXEC_HW_QUEUES, manual);
  for (uint32_t h = 0; h < EXEC_HW_QUEUES; h++) atomic_store(&D.fake_hw_out[h], 2u);   // never idle, or that would be the reason
  memset(&xnBurstFrame()->tk, 0, sizeof(XnTicketFrame));
  return e;
}
static void note(void *ctx) { (void)ctx; }
static void mixed(void) {   // draws, fences, uploads and page edits on all queues
  Exec *e = start(0);
  ExecHandle pipe = make_compute_pipe(e), t0 = make_tex(e), t1 = make_tex(e);
  SimpleStream draw, copy;
  init_disp_stream(&draw, pipe); init_copy_stream(&copy, t0, t1, EXEC_COPY_TEXTURE);
  uint64_t cell[3] = {0}, value[3] = {0};
  ExecFence *f[3];
  for (uint32_t k = 0; k < 3; k++) f[k] = execFence(e, &cell[k]);
  uint32_t rng = 0x2468ace1u;
  for (uint32_t round = 0; round < 400; round++) {
    execBatchBegin(e);
    for (uint32_t j = 0; j < 5; j++) {
      rng = rng * 1664525u + 1013904223u;
      const uint32_t q = (rng >> 8) % 4u, to = (rng >> 12) % 4u, k = (rng >> 4) % 3u, op = (rng >> 16) % 8u;
      if (op == 7u) { const GpuConvertJob job = {.texture = t0, .va = 0x8000000000ull, .bytes = 4096}; execConvert(e, &job, 1); continue; }
      assert(execSubmit(e, q, q == 2u ? &copy.s : &draw.s));
      if (op >= 4u) { execSignal(e, q, f[k], ++value[k]); execWait(e, to, f[k], value[k]); }
    }
    execBatchEnd(e);
    if (round % 8u == 7u) {
      const ExecMap m = {.va = 0x8000010000ull + (round & 15u) * 65536ull, .first_page = 0, .pages = 1};
      const uint32_t page = 0;
      assert(execMapSync(e, &m, 1, &page, 1) == 1);
    }
  }
  settled(e);
  WANT("mixed: reasons against tickets", reasons(), D.total_commits);
  if (D.total_commits < 400 || !(why(0, XN_TK_ALONE) + why(1, XN_TK_ALONE) + why(2, XN_TK_ALONE))) { printf("FAIL mixed: too little happened\n"); bad = 1; }
  uint64_t t = 0;
  for (uint32_t k = 0; k < XN_TK_WALKS - 1u; k++) t += xnBurstFrame()->tk.walks[k];
  if (t < D.total_commits) { printf("FAIL mixed: fewer walks than tickets\n"); bad = 1; }
  execDestroy(e);
}
static void fences(void) {
  Exec *e = start(0);
  ExecHandle pipe = make_compute_pipe(e);
  SimpleStream s;
  init_disp_stream(&s, pipe);
  uint64_t cell[2] = {0};
  ExecFence *f = execFence(e, &cell[0]), *g = execFence(e, &cell[1]);
  // Queues 0 and 3 share hardware queue 0, queue 1 has its own.
  execGate(e, 1); assert(execSubmit(e, 0, &s.s)); execSignal(e, 0, f, 1); execWait(e, 1, f, 1); assert(execSubmit(e, 1, &s.s)); execGate(e, 0); settled(e);
  WANT("a wait on another hardware queue", why(0, XN_TK_OTHER), 1);
  execGate(e, 1); assert(execSubmit(e, 0, &s.s)); execSignal(e, 0, f, 2); execWait(e, 3, f, 2); assert(execSubmit(e, 3, &s.s)); execGate(e, 0); settled(e);
  WANT("a wait on the same one", why(0, XN_TK_SAME), 1);
  execGate(e, 1); assert(execSubmit(e, 0, &s.s)); execSignal(e, 0, f, 3); assert(execSubmit(e, 3, &s.s)); execSignal(e, 3, f, 4); execGate(e, 0); settled(e);
  WANT("two queues signal one fence", why(0, XN_TK_ORDER), 1);
  execFenceNotify(f, 5, note, NULL);
  execGate(e, 1); assert(execSubmit(e, 0, &s.s)); execSignal(e, 0, f, 5); execWait(e, 1, f, 5); execGate(e, 0); settled(e);
  WANT("the CPU waits", why(0, XN_TK_CPU), 1);
  execGate(e, 1); assert(execSubmit(e, 0, &s.s)); execSignal(e, 0, f, 6); execWait(e, 0, g, 1); assert(execSubmit(e, 1, &s.s)); execSignal(e, 1, g, 1); execGate(e, 0); settled(e);
  WANT("the signalling queue waits itself", why(0, XN_TK_HEAD), 1);
  WANT("fences: reasons against tickets", reasons(), D.total_commits);
  WANT("none started an empty queue", xnBurstFrame()->tk.why[0][XN_TK_SAME][2], 1);
  atomic_store(&D.fake_hw_out[1], 0u);
  uint64_t was = 0, now = 0;
  for (uint32_t r = 0; r < XN_TK_N; r++) was += xnBurstFrame()->tk.why[1][r][0];
  assert(execSubmit(e, 1, &s.s)); settled(e);
  for (uint32_t r = 0; r < XN_TK_N; r++) now += xnBurstFrame()->tk.why[1][r][0];
  WANT("one started an empty queue", now - was, 1);
  execDestroy(e);
}
static void retired(void) {   // seven objects that an unfinished ticket holds: the next one does not look at them
  Exec *e = start(1);
  ExecHandle pipe = make_compute_pipe(e), t[7];
  for (uint32_t k = 0; k < 7; k++) t[k] = make_tex(e);
  SimpleStream s;
  init_disp_stream(&s, pipe);
  assert(execSubmit(e, 0, &s.s)); wait_log_count(&D, 1); mock_settled(&D);
  for (uint32_t k = 0; k < 7; k++) execReleaseAfterQueued(e, t[k]);
  assert(execSubmit(e, 0, &s.s)); wait_log_count(&D, 2); mock_settled(&D);
  const XnTicketFrame *f = &xnBurstFrame()->tk;
  WANT("the longest list", f->longest, 7);
  WANT("walks behind a handover", f->walks[XN_TK_WALK_TICKET], 2);
  WANT("entries that cannot be due", f->entries[XN_TK_WALK_TICKET], 0);
  execTicketEnded(e, 1, 0, NULL, 0, 0); execTicketEnded(e, 2, 0, NULL, 0, 0);
  execDrain(e);
  WANT("execFinish takes all seven", f->entries[XN_TK_WALK_FINISH] >= 7, 1);
  execDestroy(e);
}
// --cost: what one count costs. hot: always the same frame. cold: another frame each time, so that every count misses the caches; the game lies between.
// Not in it: the kernel hands out the counters' memory, one page of 16 KB for several frames.
enum { TIMES = 1000000, COLD = 16384, NODES = 1000 };
typedef struct Node { struct Node *next; uint64_t ticket; int deferred; } Node;
static double ns_of(uint64_t from, uint64_t times) { return (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / (double)times; }
static uint64_t clock_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static int cost(void) {
  setenv("XNATIVE_MEMGATE", "3", 1);
  Exec *e = make_exec(&D, EXEC_HW_QUEUES, 0);
  XnTicketFrame *many = calloc(COLD, sizeof *many);
  Node *node = calloc(NODES, sizeof *node);
  assert(many && node && xnJobsFrame());
  for (uint32_t k = 0; k < COLD; k++) many[k].prefix = 1;
  for (uint32_t k = 0; k < NODES; k++) { node[k * 7u % NODES].ticket = ~0ull; node[k * 7u % NODES].next = k + 1u < NODES ? &node[(k + 1u) * 7u % NODES] : NULL; }
  double best[7];
  for (uint32_t k = 0; k < 7; k++) best[k] = 1e9;
  for (uint32_t round = 0; round < 7; round++) {
    double v[7];
    uint64_t t = clock_now();
    for (uint32_t k = 0; k < TIMES; k++) { XnBurstFrame *f = xnBurstFrame(); if (f) xnTicketWhy(&f->tk, k & 1u, k % XN_TK_N, m_hw_outstanding(&D, 0)); f = xnBurstFrame(); if (f) XN_BURST_ADD(f, tk.handed, 1); }
    v[0] = ns_of(t, TIMES); t = clock_now();
    for (uint32_t k = 0; k < TIMES; k++) { XnBurstFrame *f = xnJobsFrame(); if (f) f = xnBurstFrame(); if (f) xnTicketWalk(&f->tk, k & 1u, k, 100); }
    v[1] = ns_of(t, TIMES); t = clock_now();
    for (uint32_t k = 0; k < TIMES; k++) { XnTicketFrame *f = &many[k * 7919u % COLD]; xnTicketWhy(f, k & 1u, k % XN_TK_N, 1); atomic_fetch_add_explicit(&f->handed, 1u, memory_order_relaxed); }
    v[2] = ns_of(t, TIMES); t = clock_now();
    for (uint32_t k = 0; k < TIMES; k++) xnTicketWalk(&many[k * 7919u % COLD], k & 1u, k, 100 + k % 7u);
    v[3] = ns_of(t, TIMES); t = clock_now();
    for (uint32_t k = 0; k < TIMES; k++) { const uint64_t t0 = clock_now(); XN_BURST_ADD(xnBurstFrame(), tk.walk_ns, clock_now() - t0); }
    v[4] = ns_of(t, TIMES);
    for (uint32_t counted = 0; counted < 2; counted++) {   // one entry of the list, without and with the count
      uint32_t length = 0;
      t = clock_now();
      for (uint32_t k = 0; k < TIMES / NODES; k++)
        for (Node *g = node; g; g = g->next) { if (counted) { length++; __asm__ volatile("" : "+r"(length)); } if (g->deferred || g->ticket < k) abort(); }
      v[5 + counted] = ns_of(t, TIMES);
    }
    for (uint32_t k = 0; k < 7; k++) if (v[k] < best[k]) best[k] = v[k];
  }
  printf("fastest of 7, ns: a handover %.1f hot, %.1f cold | a walk %.1f hot, %.1f cold | its time, at 3 only, %.1f more | an entry of the list %.2f, counted %.2f | %zu bytes a frame\n",
         best[0], best[2], best[1], best[3], best[4], best[5], best[6], sizeof(XnTicketFrame));
  free(many); free(node); execDestroy(e);
  return 0;
}
int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  alarm(60);
  setenv("XNATIVE_MEMGATE", "1", 1);
  g_mock_hw_out_on = 1;
  if (argc == 2 && !strcmp(argv[1], "--cost")) return cost();
  mixed(); fences(); retired();
  xnBurstReport();
  setenv("XNATIVE_MEMGATE", "0", 1);
  Exec *e = make_exec(&D, EXEC_HW_QUEUES, 0);
  if (xnBurstFrame()) { printf("FAIL it counts although it is off\n"); bad = 1; }
  execDestroy(e);
  printf("test_ticket_count: %s\n", bad ? "FAILED" : "right");
  return bad;
}
