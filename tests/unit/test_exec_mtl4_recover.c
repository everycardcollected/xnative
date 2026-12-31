// When a failed MTL4CommandQueue of hw[0..2] is replaced (src/exec/exec_mtl4_recover.h), CPU only: which errors count (both Metal error domains), the
// state of each queue (generations, failures that follow from one, queues apart from each other), the limits that end it (a rolling window, in a row
// on one queue, in all, a failed swap), the bypass when not enabled, and the events that must catch up. One case plays all of it as exec_metal.m's
// completion handlers and exec's thread do. --neg plants one fault at a time in the wrappers below; each must fail a check. Exits 1 printing "NEG
// CONTROL DETECTED ALL N/N".
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_mtl4_recover.h"

enum {
  NEG_IGNORED_FATAL = 1u << 0,     // SubmissionsIgnored (CB code 5) classified fatal
  NEG_PAGEFAULT_RECOVER = 1u << 1, // PageFault (CB code 3) classified recoverable
  NEG_Q4_AS_CB = 1u << 2,          // MTL4CommandQueueErrorDomain codes read with the MTLCommandBufferError table
  NEG_NO_COALESCE = 1u << 3,       // a ticket of a retired generation requests a new swap
  NEG_NO_WINDOW = 1u << 4,         // rolling-window storm guard disabled
  NEG_NO_CONSEC = 1u << 5,         // per-queue consecutive cap disabled
  NEG_NO_GEN_BUMP = 1u << 6,       // a successful swap does not bump the generation
  NEG_CATCHUP_REGRESS = 1u << 7,   // catch-up ignores what was already raised (re-signals / regresses)
  NEG_OFF_IGNORED = 1u << 8,       // not enabled, still recovers
  NEG_SHARED_GEN = 1u << 9,        // swapping hw1/hw2 bumps hw0's generation instead (queues not independent)
  NEG_FAIL_NOT_LATCHED = 1u << 10, // a failed swap does not latch tripped (no fail-closed)
  NEG_NO_TOTAL = 1u << 12,         // run-total cap disabled
  NEG_REPLAY_NON_HW0 = 1u << 13,   // replay requested on non-hw0 queue
  NEG_SKIP_NOT_FAILED = 1u << 14,  // exit-drain skips a healthy (non-failed-closed) queue
};
static uint32_t g_neg, g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_neg) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

// wrappers (the only place negative controls are planted)
static XnMtl4ErrKind classify(int dom, long code) {
  if ((g_neg & NEG_Q4_AS_CB) && dom == XN_MTL4_DOM_Q4) dom = XN_MTL4_DOM_CB;
  XnMtl4ErrKind k = xnMtl4ClassifyError(dom, code);
  if ((g_neg & NEG_IGNORED_FATAL) && dom == XN_MTL4_DOM_CB && code == 5) k = XN_MTL4_ERR_FATAL;
  if ((g_neg & NEG_PAGEFAULT_RECOVER) && dom == XN_MTL4_DOM_CB && code == 3) k = XN_MTL4_ERR_TIMEOUT;
  return k;
}
static XnMtl4Act on_error(XnMtl4Recover *r, uint32_t q, uint32_t tgen, uint64_t t, XnMtl4ErrKind k, uint64_t now) {
  if (g_neg & NEG_OFF_IGNORED) r->enabled = 1u;
  if ((g_neg & NEG_NO_COALESCE) && q < r->nq && tgen < r->gen[q]) tgen = r->gen[q];
  if (g_neg & NEG_NO_WINDOW) r->win_n = 0u;
  if ((g_neg & NEG_NO_CONSEC) && q < r->nq) r->consec[q] = 0u;
  if (g_neg & NEG_NO_TOTAL) r->attempts = 0u;
  return xnMtl4RecoverOnError(r, q, tgen, t, k, now);
}
static void on_success(XnMtl4Recover *r, uint32_t q, uint32_t tgen) { xnMtl4RecoverOnSuccess(r, q, tgen); }
static void done(XnMtl4Recover *r, uint32_t q, int ok) {
  xnMtl4RecoverDone(r, q, ok);
  if ((g_neg & NEG_NO_GEN_BUMP) && ok && q < r->nq) r->gen[q]--;
  if ((g_neg & NEG_SHARED_GEN) && ok && q > 0u && q < r->nq) { r->gen[q]--; r->gen[0]++; }
  if ((g_neg & NEG_FAIL_NOT_LATCHED) && !ok) r->tripped = 0u;
}
static uint64_t catchup(uint64_t *last, uint64_t sig, uint64_t wait) {
  if (g_neg & NEG_CATCHUP_REGRESS) { uint64_t v = sig > wait ? sig : wait; *last = v; return v; }
  return xnMtl4CatchupValue(last, sig, wait);
}
static uint32_t replay_needed(uint32_t q, uint64_t last_ev, uint64_t ev_sig, uint64_t turn_want, uint64_t turn_sig) {
  if ((g_neg & NEG_REPLAY_NON_HW0) && q != 0u) q = 0u;
  return xnMtl4MemReplayNeeded(q, last_ev, ev_sig, turn_want, turn_sig);
}
static int exit_skip_hw(int failed_closed, int32_t outstanding) {
  if ((g_neg & NEG_SKIP_NOT_FAILED) && !failed_closed) failed_closed = 1;
  return xnMtl4ExitDrainShouldSkipHw(failed_closed, outstanding);
}
static XnMtl4Recover fresh(int enabled, uint32_t nq) {
  XnMtl4Recover r;
  xnMtl4RecoverInit(&r, enabled, nq);
  if (g_neg & NEG_OFF_IGNORED) r.enabled = 1u;
  return r;
}
#define SEC(x) ((uint64_t)(x) * 1000000000ull)

// tests
static void test_classify(void) {
  static const struct { int dom; long code; XnMtl4ErrKind want; } t[] = {
    {XN_MTL4_DOM_CB, 0, XN_MTL4_ERR_FATAL},   {XN_MTL4_DOM_CB, 1, XN_MTL4_ERR_INTERNAL},
    {XN_MTL4_DOM_CB, 2, XN_MTL4_ERR_TIMEOUT}, {XN_MTL4_DOM_CB, 3, XN_MTL4_ERR_FATAL},     // page fault: our bug
    {XN_MTL4_DOM_CB, 4, XN_MTL4_ERR_REVOKED}, {XN_MTL4_DOM_CB, 5, XN_MTL4_ERR_IGNORED},   // IOGPU SubmissionsIgnored
    {XN_MTL4_DOM_CB, 6, XN_MTL4_ERR_FATAL},   {XN_MTL4_DOM_CB, 7, XN_MTL4_ERR_FATAL},     // not permitted
    {XN_MTL4_DOM_CB, 8, XN_MTL4_ERR_FATAL},   {XN_MTL4_DOM_CB, 9, XN_MTL4_ERR_FATAL},     // OOM, invalid resource
    {XN_MTL4_DOM_CB, 10, XN_MTL4_ERR_FATAL},  {XN_MTL4_DOM_CB, 11, XN_MTL4_ERR_FATAL},
    {XN_MTL4_DOM_CB, 12, XN_MTL4_ERR_FATAL},  {XN_MTL4_DOM_CB, -1, XN_MTL4_ERR_FATAL},
    {XN_MTL4_DOM_Q4, 0, XN_MTL4_ERR_FATAL},   {XN_MTL4_DOM_Q4, 1, XN_MTL4_ERR_TIMEOUT},
    {XN_MTL4_DOM_Q4, 2, XN_MTL4_ERR_FATAL},   {XN_MTL4_DOM_Q4, 3, XN_MTL4_ERR_FATAL},     // not permitted, OOM
    {XN_MTL4_DOM_Q4, 4, XN_MTL4_ERR_FATAL},   {XN_MTL4_DOM_Q4, 5, XN_MTL4_ERR_REVOKED},
    {XN_MTL4_DOM_Q4, 6, XN_MTL4_ERR_INTERNAL}, {XN_MTL4_DOM_Q4, 7, XN_MTL4_ERR_FATAL},
    {XN_MTL4_DOM_OTHER, 2, XN_MTL4_ERR_FATAL}, {XN_MTL4_DOM_OTHER, 5, XN_MTL4_ERR_FATAL},
  };
  for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
    XnMtl4ErrKind k = classify(t[i].dom, t[i].code);
    CHECK(k == t[i].want, "classify(dom=%d, code=%ld) = %s, want %s", t[i].dom, t[i].code, xnMtl4ErrKindName(k),
          xnMtl4ErrKindName(t[i].want));
  }
}

static void test_state_machine(void) {
  XnMtl4Recover r = fresh(1, 1);
  CHECK(r.nq == 1 && r.gen[0] == 0 && !xnMtl4RecoverAnyPending(&r), "init");
  // First failure of gen 0 requests one swap.
  CHECK(on_error(&r, 0, 0, 100, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_RECOVER, "first timeout recovers");
  uint64_t pt = 0; uint32_t pk = 99;
  CHECK(xnMtl4RecoverPending(&r, 0, &pt, &pk) && pt == 100 && pk == XN_MTL4_ERR_TIMEOUT, "pending ticket/kind");
  // The rest of the work in flight on the same dead queue belongs to that failure: no second swap, nothing off the budget.
  CHECK(on_error(&r, 0, 0, 101, XN_MTL4_ERR_IGNORED, SEC(1)) == XN_MTL4_ACT_COALESCED, "knock-on coalesces");
  CHECK(on_error(&r, 0, 0, 102, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_COALESCED, "pending coalesces");
  CHECK(r.attempts == 1 && r.coalesced == 2, "attempts=%llu coalesced=%llu", (unsigned long long)r.attempts,
        (unsigned long long)r.coalesced);
  done(&r, 0, 1);
  CHECK(r.gen[0] == 1 && !xnMtl4RecoverPending(&r, 0, NULL, NULL) && r.ok == 1 && !r.tripped, "swap done: gen 1");
  // A straggler committed on the retired queue still coalesces after the swap.
  CHECK(on_error(&r, 0, 0, 103, XN_MTL4_ERR_IGNORED, SEC(2)) == XN_MTL4_ACT_COALESCED, "retired-gen straggler");
  CHECK(r.attempts == 1, "straggler spent no budget");
  // A new failure on the new generation is a new recovery.
  CHECK(on_error(&r, 0, 1, 200, XN_MTL4_ERR_INTERNAL, SEC(3)) == XN_MTL4_ACT_RECOVER, "gen 1 failure recovers");
  done(&r, 0, 1);
  CHECK(r.gen[0] == 2 && r.attempts == 2, "gen 2");
  // Fatal classes never consume budget nor request swaps.
  CHECK(on_error(&r, 0, 2, 300, XN_MTL4_ERR_FATAL, SEC(4)) == XN_MTL4_ACT_FATAL_CLASS, "fatal class");
  CHECK(!xnMtl4RecoverAnyPending(&r) && r.attempts == 2 && !r.tripped, "fatal class leaves state alone");
  // Out-of-range queue is fatal.
  CHECK(on_error(&r, 1, 0, 301, XN_MTL4_ERR_TIMEOUT, SEC(4)) == XN_MTL4_ACT_FATAL_CLASS, "q >= nq fatal");
  CHECK(xnMtl4ActRecovered(XN_MTL4_ACT_RECOVER) && xnMtl4ActRecovered(XN_MTL4_ACT_COALESCED) &&
        !xnMtl4ActRecovered(XN_MTL4_ACT_FATAL_STORM) && !xnMtl4ActRecovered(XN_MTL4_ACT_FATAL_OFF), "act predicate");
}

// A reset elsewhere can discard one ticket while the queue continues working.
static void test_victim(void) {
  static const char victim[] = "Error Domain=MTL4CommandQueueErrorDomain Code=1 \"Discarded (victim of GPU error/recovery) (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)\"";
  CHECK(xnMtl4OnlyVictim(victim), "a victim");
  CHECK(!xnMtl4OnlyVictim(NULL) && !xnMtl4OnlyVictim("") && !xnMtl4OnlyVictim("Error Domain=MTL4CommandQueueErrorDomain Code=1"), "a bare timeout is none");
  CHECK(!xnMtl4OnlyVictim("kIOGPUCommandBufferCallbackErrorHang"), "a hang is none");
  CHECK(!xnMtl4OnlyVictim("kIOGPUCommandBufferCallbackErrorInnocentVictim, kIOGPUCommandBufferCallbackErrorHang"), "nor a hang beside a victim");
  XnMtl4Recover r = fresh(1, 3);
  XnMtl4Act a = on_error(&r, 0, 0, 100, XN_MTL4_ERR_VICTIM, SEC(1));
  CHECK(a == XN_MTL4_ACT_KEEP && xnMtl4ActRecovered(a), "kept (got %s)", xnMtl4ActName(a));
  CHECK(!xnMtl4RecoverAnyPending(&r) && r.gen[0] == 0 && r.attempts == 0 && r.consec[0] == 0 && r.kept == 1, "no swap, no budget");
  CHECK(on_error(&r, 0, 0, 101, XN_MTL4_ERR_IGNORED, SEC(1)) == XN_MTL4_ACT_RECOVER, "the queue is dead after all: recovers");
  CHECK(on_error(&r, 0, 0, 102, XN_MTL4_ERR_VICTIM, SEC(1)) == XN_MTL4_ACT_COALESCED, "a victim behind a dead queue belongs to its swap");
}

static void test_multi_queue(void) {
  XnMtl4Recover r = fresh(1, 3);
  CHECK(on_error(&r, 0, 0, 10, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_RECOVER, "hw0 recovers");
  CHECK(on_error(&r, 1, 0, 11, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_RECOVER, "hw1 independent of hw0's pending");
  CHECK(on_error(&r, 2, 0, 12, XN_MTL4_ERR_REVOKED, SEC(1)) == XN_MTL4_ACT_RECOVER, "hw2 independent");
  CHECK(xnMtl4RecoverPending(&r, 0, NULL, NULL) && xnMtl4RecoverPending(&r, 1, NULL, NULL) &&
        xnMtl4RecoverPending(&r, 2, NULL, NULL), "three pending");
  done(&r, 1, 1);
  CHECK(r.gen[0] == 0 && r.gen[1] == 1 && r.gen[2] == 0, "only hw1 bumped (gen=%u,%u,%u)", r.gen[0], r.gen[1], r.gen[2]);
  CHECK(xnMtl4RecoverPending(&r, 0, NULL, NULL) && !xnMtl4RecoverPending(&r, 1, NULL, NULL) &&
        xnMtl4RecoverPending(&r, 2, NULL, NULL), "hw0 / hw2 still pending");
  done(&r, 2, 1);
  done(&r, 0, 1);
  CHECK(r.gen[0] == 1 && r.gen[1] == 1 && r.gen[2] == 1 && r.per_q_ok[0] == 1 && r.per_q_ok[1] == 1 && r.per_q_ok[2] == 1,
        "each queue bumped once");
  CHECK(!xnMtl4RecoverAnyPending(&r), "none pending");
  // A late failure of hw1's earlier generation is ignored, hw2's of the new generation recovers.
  CHECK(on_error(&r, 1, 0, 13, XN_MTL4_ERR_IGNORED, SEC(2)) == XN_MTL4_ACT_COALESCED, "hw1 straggler");
  CHECK(on_error(&r, 2, 1, 14, XN_MTL4_ERR_TIMEOUT, SEC(2)) == XN_MTL4_ACT_RECOVER, "hw2 gen1 failure");
  CHECK(!xnMtl4RecoverPending(&r, 1, NULL, NULL) && xnMtl4RecoverPending(&r, 2, NULL, NULL), "only hw2 pending");
}

static void test_storm_window(void) {
  XnMtl4Recover r = fresh(1, 3);
  uint32_t gen[3] = {0, 0, 0};
  // 8 recoveries in 8 s spread over the queues, each followed by a successful ticket (no consecutive trip).
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_WINDOW_MAX; i++) {
    uint32_t q = i % 3u;
    CHECK(on_error(&r, q, gen[q], 1000 + i, XN_MTL4_ERR_TIMEOUT, SEC(i)) == XN_MTL4_ACT_RECOVER, "window recovery %u", i);
    done(&r, q, 1);
    gen[q] = r.gen[q];
    on_success(&r, q, gen[q]);
  }
  // The 9th within 60 s trips the guard: fail closed, latched.
  XnMtl4Act a = on_error(&r, 0, gen[0], 2000, XN_MTL4_ERR_TIMEOUT, SEC(30));
  CHECK(a == XN_MTL4_ACT_FATAL_STORM, "9th in window trips (got %s)", xnMtl4ActName(a));
  CHECK(r.tripped && r.storm_trip == 1 && !xnMtl4RecoverPending(&r, 0, NULL, NULL), "tripped, no swap requested");
  // Once the limit is reached everything is fatal, also what would have been ignored, and also much later.
  CHECK(on_error(&r, 1, 0, 2001, XN_MTL4_ERR_IGNORED, SEC(31)) == XN_MTL4_ACT_FATAL_TRIPPED, "tripped: straggler fatal");
  CHECK(on_error(&r, 2, gen[2], 2002, XN_MTL4_ERR_TIMEOUT, SEC(3600)) == XN_MTL4_ACT_FATAL_TRIPPED, "tripped for good");

  // Rolling: 8 at t = 0..7 s, the 9th at t = 61 s is allowed once the oldest two have aged out.
  XnMtl4Recover w = fresh(1, 3);
  uint32_t g2[3] = {0, 0, 0};
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_WINDOW_MAX; i++) {
    uint32_t q = i % 3u;
    (void)on_error(&w, q, g2[q], 10 + i, XN_MTL4_ERR_TIMEOUT, SEC(i));
    done(&w, q, 1);
    g2[q] = w.gen[q];
    on_success(&w, q, g2[q]);
  }
  CHECK(xnMtl4RecoverWindowPrune(&w, SEC(59)) == XN_MTL4_RECOVER_WINDOW_MAX, "nothing aged at 59 s");
  CHECK(on_error(&w, 0, g2[0], 99, XN_MTL4_ERR_TIMEOUT, SEC(61)) == XN_MTL4_ACT_RECOVER, "aged-out window allows");
  CHECK(!w.tripped && w.win_n == XN_MTL4_RECOVER_WINDOW_MAX - 1u, "window holds 7 (got %u)", w.win_n);
}

static void test_storm_consecutive(void) {
  XnMtl4Recover r = fresh(1, 3);
  // hw2 keeps dying right after each swap: no successful ticket of the new generation in between.
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_CONSEC_MAX; i++) {
    CHECK(on_error(&r, 2, r.gen[2], 10 + i, XN_MTL4_ERR_REVOKED, SEC(10 * i)) == XN_MTL4_ACT_RECOVER, "consec %u", i);
    done(&r, 2, 1);
  }
  XnMtl4Act a = on_error(&r, 2, r.gen[2], 20, XN_MTL4_ERR_REVOKED, SEC(100));
  CHECK(a == XN_MTL4_ACT_FATAL_STORM && r.tripped, "4th consecutive on hw2 trips (got %s)", xnMtl4ActName(a));
  // A success of an old generation proves nothing; one of the newest does.
  XnMtl4Recover s = fresh(1, 2);
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_CONSEC_MAX; i++) {
    (void)on_error(&s, 1, s.gen[1], 10 + i, XN_MTL4_ERR_TIMEOUT, SEC(10 * i));
    done(&s, 1, 1);
  }
  on_success(&s, 1, 0);   // retired generation
  CHECK(s.consec[1] == XN_MTL4_RECOVER_CONSEC_MAX, "old-gen success does not reset (consec=%u)", s.consec[1]);
  on_success(&s, 1, s.gen[1]);
  CHECK(s.consec[1] == 0, "newest-gen success resets");
  CHECK(on_error(&s, 1, s.gen[1], 30, XN_MTL4_ERR_TIMEOUT, SEC(100)) == XN_MTL4_ACT_RECOVER, "recovers again");
  // A success while a swap is pending does not reset either (the ticket ran on the queue being replaced).
  on_success(&s, 1, s.gen[1]);
  CHECK(s.consec[1] == 1, "pending: success ignored (consec=%u)", s.consec[1]);
}

static void test_storm_total(void) {
  XnMtl4Recover r = fresh(1, 1);
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_TOTAL_MAX; i++) {
    XnMtl4Act a = on_error(&r, 0, r.gen[0], 10 + i, XN_MTL4_ERR_TIMEOUT, SEC(20 * i));   // 3 per minute
    CHECK(a == XN_MTL4_ACT_RECOVER, "total %u (got %s)", i, xnMtl4ActName(a));
    done(&r, 0, 1);
    on_success(&r, 0, r.gen[0]);
  }
  CHECK(on_error(&r, 0, r.gen[0], 99, XN_MTL4_ERR_TIMEOUT, SEC(20 * XN_MTL4_RECOVER_TOTAL_MAX)) == XN_MTL4_ACT_FATAL_STORM,
        "run total cap trips");
  CHECK(r.tripped && r.gen[0] == XN_MTL4_RECOVER_TOTAL_MAX, "gen=%u", r.gen[0]);
}

static void test_failed_swap(void) {
  XnMtl4Recover r = fresh(1, 2);
  CHECK(on_error(&r, 1, 0, 5, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_RECOVER, "request");
  done(&r, 1, 0);   // e.g. mapping edits not landed / newMTL4CommandQueue nil
  CHECK(r.tripped && r.fail == 1 && r.gen[1] == 0 && !xnMtl4RecoverAnyPending(&r), "failed swap latches, no gen bump");
  CHECK(on_error(&r, 0, 0, 6, XN_MTL4_ERR_TIMEOUT, SEC(2)) == XN_MTL4_ACT_FATAL_TRIPPED, "then everything is fatal");
}

static void test_disabled(void) {
  XnMtl4Recover r = fresh(0, 3);
  for (uint32_t q = 0; q < 3; q++) {
    XnMtl4Act a = on_error(&r, q, 0, 10 + q, XN_MTL4_ERR_TIMEOUT, SEC(1));
    CHECK(a == XN_MTL4_ACT_FATAL_OFF, "off: hw%u %s", q, xnMtl4ActName(a));
  }
  CHECK(!xnMtl4RecoverAnyPending(&r) && r.attempts == 0 && r.gen[0] == 0 && r.fatal_off == 3 && !r.tripped,
        "off: no state change");
}

static void test_catchup(void) {
  uint64_t last = 0;
  CHECK(catchup(&last, 0, 0) == 0 && last == 0, "nothing owed");
  CHECK(catchup(&last, 5, 3) == 5 && last == 5, "signaled wins");
  CHECK(catchup(&last, 4, 5) == 0 && last == 5, "not above last: no signal");
  CHECK(catchup(&last, 5, 9) == 9 && last == 9, "wait max wins");
  CHECK(catchup(&last, 2, 1) == 0 && last == 9, "never regress");
  CHECK(catchup(&last, UINT64_MAX - 1, 0) == UINT64_MAX - 1, "large");
  // Property: returned values strictly increase and always equal the running max of max(signaled, wait).
  uint64_t l2 = 0, run = 0, prev = 0, x = 0x9e3779b97f4a7c15ull;
  int ok = 1;
  for (int i = 0; i < 4096; i++) {
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    uint64_t s = (x >> 8) % 1000u, w = (x >> 32) % 1000u;
    uint64_t m = s > w ? s : w;
    uint64_t v = catchup(&l2, s, w);
    if (m > run) { if (v != m) ok = 0; run = m; }
    else if (v != 0) ok = 0;
    if (v && v <= prev) ok = 0;
    if (v) prev = v;
    if (l2 != run) ok = 0;
  }
  CHECK(ok, "catch-up is monotonic and exact");
}

// From end to end: hw0 times out at ticket 50 with 5 tickets behind it on the same queue; the swap comes at the next begin; the events catch up with
// every committed value; many faults on hw1 later end it, and the recoveries of hw0 and hw2 were right up to then.
static void test_scenario(void) {
  XnMtl4Recover r = fresh(1, 3);
  uint64_t last_commit[3] = {0}, wait_max[3] = {0}, raised_max[3] = {0};
  uint32_t commit_gen[200];
  uint64_t t = 0;
  for (t = 1; t <= 55; t++) { commit_gen[t] = r.gen[0]; last_commit[0] = t; if (t % 4 == 0) wait_max[0] = t - 1; }
  // Completion handlers: 1..49 ok, 50 timeout, 51..55 SubmissionsIgnored knock-ons.
  for (uint64_t k = 1; k <= 49; k++) on_success(&r, 0, commit_gen[k]);
  int recovered = 0;
  for (uint64_t k = 50; k <= 55; k++) {
    XnMtl4Act a = on_error(&r, 0, commit_gen[k], k, k == 50 ? classify(XN_MTL4_DOM_CB, 2) : classify(XN_MTL4_DOM_CB, 5), SEC(10));
    recovered += xnMtl4ActRecovered(a);
    uint64_t v = catchup(&r.last_raise[0], last_commit[0], wait_max[0]);
    if (v) { CHECK(v > raised_max[0], "handler raise grows"); raised_max[0] = v; }
  }
  CHECK(recovered == 6 && r.attempts == 1 && r.coalesced == 5, "one swap for six failed tickets (rec=%d attempts=%llu)",
        recovered, (unsigned long long)r.attempts);
  CHECK(raised_max[0] == 55, "every committed value released (raised %llu)", (unsigned long long)raised_max[0]);
  // Exec thread: swap, then its own catch-up owes nothing new.
  CHECK(xnMtl4RecoverPending(&r, 0, NULL, NULL), "hw0 pending");
  done(&r, 0, 1);
  CHECK(catchup(&r.last_raise[0], last_commit[0], wait_max[0]) == 0, "nothing new owed at swap");
  for (t = 56; t <= 80; t++) { commit_gen[t] = r.gen[0]; last_commit[0] = t; on_success(&r, 0, commit_gen[t]); }
  CHECK(r.consec[0] == 0 && r.gen[0] == 1, "hw0 healthy on gen 1");
  // hw1 storm: dies right after every swap.
  int fatal_seen = 0;
  for (uint32_t i = 0; i < 10 && !fatal_seen; i++) {
    XnMtl4Act a = on_error(&r, 1, r.gen[1], 100 + i, XN_MTL4_ERR_TIMEOUT, SEC(20 + i));
    if (a == XN_MTL4_ACT_RECOVER) done(&r, 1, 1);
    else fatal_seen = (a == XN_MTL4_ACT_FATAL_STORM);
  }
  CHECK(fatal_seen && r.tripped && r.gen[1] == XN_MTL4_RECOVER_CONSEC_MAX, "hw1 storm fails closed after %u swaps (gen=%u)",
        (unsigned)XN_MTL4_RECOVER_CONSEC_MAX, r.gen[1]);
  CHECK(r.gen[0] == 1 && r.gen[2] == 0, "hw0 / hw2 generations untouched by hw1's storm");
}

// Hw0 unlanded mem edit / turn replay predicate + exit-drain failed-closed queue skip predicate.
static void test_mem_replay_and_exit_drain(void) {
  // Both landed -> nothing to replay.
  CHECK(replay_needed(0, 874684, 874684, 874682, 874682) == XN_MTL4_REPLAY_NONE, "landed: no replay");
  CHECK(replay_needed(0, 0, 0, 0, 0) == XN_MTL4_REPLAY_NONE, "zero tickets: no replay");
  // Exact f=35555 incident: banned hw0 left mem.event=874646 < 874684 and mem.turn=874640 < 874682.
  CHECK(replay_needed(0, 874684, 874646, 874682, 874640) == (XN_MTL4_REPLAY_EDITS | XN_MTL4_REPLAY_TURN),
        "f=35555 shape: replay both edits and turn");
  // Edits behind, turn caught up -> EDITS only.
  CHECK(replay_needed(0, 874684, 874646, 874682, 874682) == XN_MTL4_REPLAY_EDITS, "edits behind only");
  // Edits landed, turn behind -> TURN only.
  CHECK(replay_needed(0, 874684, 874684, 874682, 874640) == XN_MTL4_REPLAY_TURN, "turn behind only");
  // Non-hw0 queues never execute memGpuSubmit -> never replay.
  CHECK(replay_needed(1, 874684, 874646, 874682, 874640) == XN_MTL4_REPLAY_NONE, "hw1: never replay mem");
  CHECK(replay_needed(2, 874684, 874646, 874682, 874640) == XN_MTL4_REPLAY_NONE, "hw2: never replay mem");

  // Exit drain tail-marker skip: only skip when queue failed closed AND has 0 outstanding tickets.
  CHECK(exit_skip_hw(0, 0) == 0, "healthy drained queue: do not skip");
  CHECK(exit_skip_hw(0, 4) == 0, "healthy busy queue: do not skip");
  CHECK(exit_skip_hw(1, 2) == 0, "failed-closed queue with outstanding tickets: do not skip");
  CHECK(exit_skip_hw(1, 0) == 1, "failed-closed and drained queue: skip 5s tail marker wait");
}

static void run_all(void) {
  test_classify();
  test_state_machine();
  test_victim();
  test_multi_queue();
  test_storm_window();
  test_storm_consecutive();
  test_storm_total();
  test_failed_swap();
  test_disabled();
  test_catchup();
  test_scenario();
  test_mem_replay_and_exit_drain();
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    static const struct { uint32_t bit; const char *name; } negs[] = {
      {NEG_IGNORED_FATAL, "IGNORED_FATAL"}, {NEG_PAGEFAULT_RECOVER, "PAGEFAULT_RECOVER"}, {NEG_Q4_AS_CB, "Q4_AS_CB"},
      {NEG_NO_COALESCE, "NO_COALESCE"}, {NEG_NO_WINDOW, "NO_WINDOW"}, {NEG_NO_CONSEC, "NO_CONSEC"},
      {NEG_NO_GEN_BUMP, "NO_GEN_BUMP"}, {NEG_CATCHUP_REGRESS, "CATCHUP_REGRESS"}, {NEG_OFF_IGNORED, "OFF_IGNORED"},
      {NEG_SHARED_GEN, "SHARED_GEN"}, {NEG_FAIL_NOT_LATCHED, "FAIL_NOT_LATCHED"},
      {NEG_NO_TOTAL, "NO_TOTAL"}, {NEG_REPLAY_NON_HW0, "REPLAY_NON_HW0"}, {NEG_SKIP_NOT_FAILED, "SKIP_NOT_FAILED"},
    };
    uint32_t caught = 0, total = (uint32_t)(sizeof negs / sizeof negs[0]);
    for (uint32_t k = 0; k < total; k++) {
      g_neg = negs[k].bit; g_fail = 0; g_checks = 0;
      run_all();
      printf("neg %-18s failed_checks=%u/%u -> %s\n", negs[k].name, g_fail, g_checks, g_fail ? "caught" : "MISSED");
      if (g_fail) caught++;
    }
    if (caught == total) { printf("test_exec_mtl4_recover --neg: NEG CONTROL DETECTED ALL %u/%u\n", caught, total); return 1; }
    printf("test_exec_mtl4_recover --neg: NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 2;
  }
  run_all();
  if (g_fail) { printf("test_exec_mtl4_recover: %u/%u checks FAILED\n", g_fail, g_checks); return 1; }
  printf("test_exec_mtl4_recover: ALL %u CHECKS PASSED\n", g_checks);
  return 0;
}
