// Check which failures allow a queue swap and how the replacement catches up.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec_mtl4_recover.h"

static uint32_t g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static XnMtl4Recover fresh(int enabled, uint32_t nq) {
  XnMtl4Recover r;
  xnMtl4RecoverInit(&r, enabled, nq);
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
    XnMtl4ErrKind k = xnMtl4ClassifyError(t[i].dom, t[i].code);
    CHECK(k == t[i].want, "xnMtl4ClassifyError(dom=%d, code=%ld) = %s, want %s", t[i].dom, t[i].code, xnMtl4ErrKindName(k),
          xnMtl4ErrKindName(t[i].want));
  }
}

static void test_state_machine(void) {
  XnMtl4Recover r = fresh(1, 1);
  CHECK(r.nq == 1 && r.gen[0] == 0 && !xnMtl4RecoverAnyPending(&r), "init");
  // First failure of gen 0 requests one swap.
  CHECK(xnMtl4RecoverOnError(&r, 0, 0, 100, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_RECOVER, "first timeout recovers");
  uint64_t pt = 0; uint32_t pk = 99;
  CHECK(xnMtl4RecoverPending(&r, 0, &pt, &pk) && pt == 100 && pk == XN_MTL4_ERR_TIMEOUT, "pending ticket/kind");
  // The rest of the work in flight on the same dead queue belongs to that failure: no second swap, nothing off the budget.
  CHECK(xnMtl4RecoverOnError(&r, 0, 0, 101, XN_MTL4_ERR_IGNORED, SEC(1)) == XN_MTL4_ACT_COALESCED, "knock-on coalesces");
  CHECK(xnMtl4RecoverOnError(&r, 0, 0, 102, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_COALESCED, "pending coalesces");
  CHECK(r.attempts == 1 && r.coalesced == 2, "attempts=%llu coalesced=%llu", (unsigned long long)r.attempts,
        (unsigned long long)r.coalesced);
  xnMtl4RecoverDone(&r, 0, 1);
  CHECK(r.gen[0] == 1 && !xnMtl4RecoverPending(&r, 0, NULL, NULL) && r.ok == 1 && !r.tripped, "swap done: gen 1");
  // A straggler committed on the retired queue still coalesces after the swap.
  CHECK(xnMtl4RecoverOnError(&r, 0, 0, 103, XN_MTL4_ERR_IGNORED, SEC(2)) == XN_MTL4_ACT_COALESCED, "retired-gen straggler");
  CHECK(r.attempts == 1, "straggler spent no budget");
  // A new failure on the new generation is a new recovery.
  CHECK(xnMtl4RecoverOnError(&r, 0, 1, 200, XN_MTL4_ERR_INTERNAL, SEC(3)) == XN_MTL4_ACT_RECOVER, "gen 1 failure recovers");
  xnMtl4RecoverDone(&r, 0, 1);
  CHECK(r.gen[0] == 2 && r.attempts == 2, "gen 2");
  // Fatal classes never consume budget nor request swaps.
  CHECK(xnMtl4RecoverOnError(&r, 0, 2, 300, XN_MTL4_ERR_FATAL, SEC(4)) == XN_MTL4_ACT_FATAL_CLASS, "fatal class");
  CHECK(!xnMtl4RecoverAnyPending(&r) && r.attempts == 2 && !r.tripped, "fatal class leaves state alone");
  // Out-of-range queue is fatal.
  CHECK(xnMtl4RecoverOnError(&r, 1, 0, 301, XN_MTL4_ERR_TIMEOUT, SEC(4)) == XN_MTL4_ACT_FATAL_CLASS, "q >= nq fatal");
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
  XnMtl4Act a = xnMtl4RecoverOnError(&r, 0, 0, 100, XN_MTL4_ERR_VICTIM, SEC(1));
  CHECK(a == XN_MTL4_ACT_KEEP && xnMtl4ActRecovered(a), "kept (got %s)", xnMtl4ActName(a));
  CHECK(!xnMtl4RecoverAnyPending(&r) && r.gen[0] == 0 && r.attempts == 0 && r.consec[0] == 0 && r.kept == 1, "no swap, no budget");
  CHECK(xnMtl4RecoverOnError(&r, 0, 0, 101, XN_MTL4_ERR_IGNORED, SEC(1)) == XN_MTL4_ACT_RECOVER, "the queue is dead after all: recovers");
  CHECK(xnMtl4RecoverOnError(&r, 0, 0, 102, XN_MTL4_ERR_VICTIM, SEC(1)) == XN_MTL4_ACT_COALESCED, "a victim behind a dead queue belongs to its swap");
}

static void test_multi_queue(void) {
  XnMtl4Recover r = fresh(1, 3);
  CHECK(xnMtl4RecoverOnError(&r, 0, 0, 10, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_RECOVER, "hw0 recovers");
  CHECK(xnMtl4RecoverOnError(&r, 1, 0, 11, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_RECOVER, "hw1 independent of hw0's pending");
  CHECK(xnMtl4RecoverOnError(&r, 2, 0, 12, XN_MTL4_ERR_REVOKED, SEC(1)) == XN_MTL4_ACT_RECOVER, "hw2 independent");
  CHECK(xnMtl4RecoverPending(&r, 0, NULL, NULL) && xnMtl4RecoverPending(&r, 1, NULL, NULL) &&
        xnMtl4RecoverPending(&r, 2, NULL, NULL), "three pending");
  xnMtl4RecoverDone(&r, 1, 1);
  CHECK(r.gen[0] == 0 && r.gen[1] == 1 && r.gen[2] == 0, "only hw1 bumped (gen=%u,%u,%u)", r.gen[0], r.gen[1], r.gen[2]);
  CHECK(xnMtl4RecoverPending(&r, 0, NULL, NULL) && !xnMtl4RecoverPending(&r, 1, NULL, NULL) &&
        xnMtl4RecoverPending(&r, 2, NULL, NULL), "hw0 / hw2 still pending");
  xnMtl4RecoverDone(&r, 2, 1);
  xnMtl4RecoverDone(&r, 0, 1);
  CHECK(r.gen[0] == 1 && r.gen[1] == 1 && r.gen[2] == 1 && r.per_q_ok[0] == 1 && r.per_q_ok[1] == 1 && r.per_q_ok[2] == 1,
        "each queue bumped once");
  CHECK(!xnMtl4RecoverAnyPending(&r), "none pending");
  // A late failure of hw1's earlier generation is ignored, hw2's of the new generation recovers.
  CHECK(xnMtl4RecoverOnError(&r, 1, 0, 13, XN_MTL4_ERR_IGNORED, SEC(2)) == XN_MTL4_ACT_COALESCED, "hw1 straggler");
  CHECK(xnMtl4RecoverOnError(&r, 2, 1, 14, XN_MTL4_ERR_TIMEOUT, SEC(2)) == XN_MTL4_ACT_RECOVER, "hw2 gen1 failure");
  CHECK(!xnMtl4RecoverPending(&r, 1, NULL, NULL) && xnMtl4RecoverPending(&r, 2, NULL, NULL), "only hw2 pending");
}

static void test_storm_window(void) {
  XnMtl4Recover r = fresh(1, 3);
  uint32_t gen[3] = {0, 0, 0};
  // 8 recoveries in 8 s spread over the queues, each followed by a successful ticket (no consecutive trip).
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_WINDOW_MAX; i++) {
    uint32_t q = i % 3u;
    CHECK(xnMtl4RecoverOnError(&r, q, gen[q], 1000 + i, XN_MTL4_ERR_TIMEOUT, SEC(i)) == XN_MTL4_ACT_RECOVER, "window recovery %u", i);
    xnMtl4RecoverDone(&r, q, 1);
    gen[q] = r.gen[q];
    xnMtl4RecoverOnSuccess(&r, q, gen[q]);
  }
  // The 9th within 60 s trips the guard: fail closed, latched.
  XnMtl4Act a = xnMtl4RecoverOnError(&r, 0, gen[0], 2000, XN_MTL4_ERR_TIMEOUT, SEC(30));
  CHECK(a == XN_MTL4_ACT_FATAL_STORM, "9th in window trips (got %s)", xnMtl4ActName(a));
  CHECK(r.tripped && r.storm_trip == 1 && !xnMtl4RecoverPending(&r, 0, NULL, NULL), "tripped, no swap requested");
  // Once the limit is reached everything is fatal, also what would have been ignored, and also much later.
  CHECK(xnMtl4RecoverOnError(&r, 1, 0, 2001, XN_MTL4_ERR_IGNORED, SEC(31)) == XN_MTL4_ACT_FATAL_TRIPPED, "tripped: straggler fatal");
  CHECK(xnMtl4RecoverOnError(&r, 2, gen[2], 2002, XN_MTL4_ERR_TIMEOUT, SEC(3600)) == XN_MTL4_ACT_FATAL_TRIPPED, "tripped for good");

  // Rolling: 8 at t = 0..7 s, the 9th at t = 61 s is allowed once the oldest two have aged out.
  XnMtl4Recover w = fresh(1, 3);
  uint32_t g2[3] = {0, 0, 0};
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_WINDOW_MAX; i++) {
    uint32_t q = i % 3u;
    (void)xnMtl4RecoverOnError(&w, q, g2[q], 10 + i, XN_MTL4_ERR_TIMEOUT, SEC(i));
    xnMtl4RecoverDone(&w, q, 1);
    g2[q] = w.gen[q];
    xnMtl4RecoverOnSuccess(&w, q, g2[q]);
  }
  CHECK(xnMtl4RecoverWindowPrune(&w, SEC(59)) == XN_MTL4_RECOVER_WINDOW_MAX, "nothing aged at 59 s");
  CHECK(xnMtl4RecoverOnError(&w, 0, g2[0], 99, XN_MTL4_ERR_TIMEOUT, SEC(61)) == XN_MTL4_ACT_RECOVER, "aged-out window allows");
  CHECK(!w.tripped && w.win_n == XN_MTL4_RECOVER_WINDOW_MAX - 1u, "window holds 7 (got %u)", w.win_n);
}

static void test_storm_consecutive(void) {
  XnMtl4Recover r = fresh(1, 3);
  // hw2 keeps dying right after each swap: no successful ticket of the new generation in between.
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_CONSEC_MAX; i++) {
    CHECK(xnMtl4RecoverOnError(&r, 2, r.gen[2], 10 + i, XN_MTL4_ERR_REVOKED, SEC(10 * i)) == XN_MTL4_ACT_RECOVER, "consec %u", i);
    xnMtl4RecoverDone(&r, 2, 1);
  }
  XnMtl4Act a = xnMtl4RecoverOnError(&r, 2, r.gen[2], 20, XN_MTL4_ERR_REVOKED, SEC(100));
  CHECK(a == XN_MTL4_ACT_FATAL_STORM && r.tripped, "4th consecutive on hw2 trips (got %s)", xnMtl4ActName(a));
  // A success of an old generation proves nothing; one of the newest does.
  XnMtl4Recover s = fresh(1, 2);
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_CONSEC_MAX; i++) {
    (void)xnMtl4RecoverOnError(&s, 1, s.gen[1], 10 + i, XN_MTL4_ERR_TIMEOUT, SEC(10 * i));
    xnMtl4RecoverDone(&s, 1, 1);
  }
  xnMtl4RecoverOnSuccess(&s, 1, 0);   // retired generation
  CHECK(s.consec[1] == XN_MTL4_RECOVER_CONSEC_MAX, "old-gen success does not reset (consec=%u)", s.consec[1]);
  xnMtl4RecoverOnSuccess(&s, 1, s.gen[1]);
  CHECK(s.consec[1] == 0, "newest-gen success resets");
  CHECK(xnMtl4RecoverOnError(&s, 1, s.gen[1], 30, XN_MTL4_ERR_TIMEOUT, SEC(100)) == XN_MTL4_ACT_RECOVER, "recovers again");
  // A success while a swap is pending does not reset either (the ticket ran on the queue being replaced).
  xnMtl4RecoverOnSuccess(&s, 1, s.gen[1]);
  CHECK(s.consec[1] == 1, "pending: success ignored (consec=%u)", s.consec[1]);
}

static void test_storm_total(void) {
  XnMtl4Recover r = fresh(1, 1);
  for (uint32_t i = 0; i < XN_MTL4_RECOVER_TOTAL_MAX; i++) {
    XnMtl4Act a = xnMtl4RecoverOnError(&r, 0, r.gen[0], 10 + i, XN_MTL4_ERR_TIMEOUT, SEC(20 * i));   // 3 per minute
    CHECK(a == XN_MTL4_ACT_RECOVER, "total %u (got %s)", i, xnMtl4ActName(a));
    xnMtl4RecoverDone(&r, 0, 1);
    xnMtl4RecoverOnSuccess(&r, 0, r.gen[0]);
  }
  CHECK(xnMtl4RecoverOnError(&r, 0, r.gen[0], 99, XN_MTL4_ERR_TIMEOUT, SEC(20 * XN_MTL4_RECOVER_TOTAL_MAX)) == XN_MTL4_ACT_FATAL_STORM,
        "run total cap trips");
  CHECK(r.tripped && r.gen[0] == XN_MTL4_RECOVER_TOTAL_MAX, "gen=%u", r.gen[0]);
}

static void test_failed_swap(void) {
  XnMtl4Recover r = fresh(1, 2);
  CHECK(xnMtl4RecoverOnError(&r, 1, 0, 5, XN_MTL4_ERR_TIMEOUT, SEC(1)) == XN_MTL4_ACT_RECOVER, "request");
  xnMtl4RecoverDone(&r, 1, 0);   // e.g. mapping edits not landed / newMTL4CommandQueue nil
  CHECK(r.tripped && r.fail == 1 && r.gen[1] == 0 && !xnMtl4RecoverAnyPending(&r), "failed swap latches, no gen bump");
  CHECK(xnMtl4RecoverOnError(&r, 0, 0, 6, XN_MTL4_ERR_TIMEOUT, SEC(2)) == XN_MTL4_ACT_FATAL_TRIPPED, "then everything is fatal");
}

static void test_disabled(void) {
  XnMtl4Recover r = fresh(0, 3);
  for (uint32_t q = 0; q < 3; q++) {
    XnMtl4Act a = xnMtl4RecoverOnError(&r, q, 0, 10 + q, XN_MTL4_ERR_TIMEOUT, SEC(1));
    CHECK(a == XN_MTL4_ACT_FATAL_OFF, "off: hw%u %s", q, xnMtl4ActName(a));
  }
  CHECK(!xnMtl4RecoverAnyPending(&r) && r.attempts == 0 && r.gen[0] == 0 && r.fatal_off == 3 && !r.tripped,
        "off: no state change");
}

static void test_catchup(void) {
  uint64_t last = 0;
  CHECK(xnMtl4CatchupValue(&last, 0, 0) == 0 && last == 0, "nothing owed");
  CHECK(xnMtl4CatchupValue(&last, 5, 3) == 5 && last == 5, "signaled wins");
  CHECK(xnMtl4CatchupValue(&last, 4, 5) == 0 && last == 5, "not above last: no signal");
  CHECK(xnMtl4CatchupValue(&last, 5, 9) == 9 && last == 9, "wait max wins");
  CHECK(xnMtl4CatchupValue(&last, 2, 1) == 0 && last == 9, "never regress");
  CHECK(xnMtl4CatchupValue(&last, UINT64_MAX - 1, 0) == UINT64_MAX - 1, "large");
  // Property: returned values strictly increase and always equal the running max of max(signaled, wait).
  uint64_t l2 = 0, run = 0, prev = 0, x = 0x9e3779b97f4a7c15ull;
  int ok = 1;
  for (int i = 0; i < 4096; i++) {
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    uint64_t s = (x >> 8) % 1000u, w = (x >> 32) % 1000u;
    uint64_t m = s > w ? s : w;
    uint64_t v = xnMtl4CatchupValue(&l2, s, w);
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
  for (uint64_t k = 1; k <= 49; k++) xnMtl4RecoverOnSuccess(&r, 0, commit_gen[k]);
  int recovered = 0;
  for (uint64_t k = 50; k <= 55; k++) {
    XnMtl4Act a = xnMtl4RecoverOnError(&r, 0, commit_gen[k], k, k == 50 ? xnMtl4ClassifyError(XN_MTL4_DOM_CB, 2) : xnMtl4ClassifyError(XN_MTL4_DOM_CB, 5), SEC(10));
    recovered += xnMtl4ActRecovered(a);
    uint64_t v = xnMtl4CatchupValue(&r.last_raise[0], last_commit[0], wait_max[0]);
    if (v) { CHECK(v > raised_max[0], "handler raise grows"); raised_max[0] = v; }
  }
  CHECK(recovered == 6 && r.attempts == 1 && r.coalesced == 5, "one swap for six failed tickets (rec=%d attempts=%llu)",
        recovered, (unsigned long long)r.attempts);
  CHECK(raised_max[0] == 55, "every committed value released (raised %llu)", (unsigned long long)raised_max[0]);
  // Exec thread: swap, then its own catch-up owes nothing new.
  CHECK(xnMtl4RecoverPending(&r, 0, NULL, NULL), "hw0 pending");
  xnMtl4RecoverDone(&r, 0, 1);
  CHECK(xnMtl4CatchupValue(&r.last_raise[0], last_commit[0], wait_max[0]) == 0, "nothing new owed at swap");
  for (t = 56; t <= 80; t++) { commit_gen[t] = r.gen[0]; last_commit[0] = t; xnMtl4RecoverOnSuccess(&r, 0, commit_gen[t]); }
  CHECK(r.consec[0] == 0 && r.gen[0] == 1, "hw0 healthy on gen 1");
  // hw1 storm: dies right after every swap.
  int fatal_seen = 0;
  for (uint32_t i = 0; i < 10 && !fatal_seen; i++) {
    XnMtl4Act a = xnMtl4RecoverOnError(&r, 1, r.gen[1], 100 + i, XN_MTL4_ERR_TIMEOUT, SEC(20 + i));
    if (a == XN_MTL4_ACT_RECOVER) xnMtl4RecoverDone(&r, 1, 1);
    else fatal_seen = (a == XN_MTL4_ACT_FATAL_STORM);
  }
  CHECK(fatal_seen && r.tripped && r.gen[1] == XN_MTL4_RECOVER_CONSEC_MAX, "hw1 storm fails closed after %u swaps (gen=%u)",
        (unsigned)XN_MTL4_RECOVER_CONSEC_MAX, r.gen[1]);
  CHECK(r.gen[0] == 1 && r.gen[2] == 0, "hw0 / hw2 generations untouched by hw1's storm");
}

// Hw0 unlanded mem edit / turn replay predicate + exit-drain failed-closed queue skip predicate.
static void test_mem_replay_and_exit_drain(void) {
  // Both landed -> nothing to replay.
  CHECK(xnMtl4MemReplayNeeded(0, 874684, 874684, 874682, 874682) == XN_MTL4_REPLAY_NONE, "landed: no replay");
  CHECK(xnMtl4MemReplayNeeded(0, 0, 0, 0, 0) == XN_MTL4_REPLAY_NONE, "zero tickets: no replay");
  // Exact f=35555 incident: banned hw0 left mem.event=874646 < 874684 and mem.turn=874640 < 874682.
  CHECK(xnMtl4MemReplayNeeded(0, 874684, 874646, 874682, 874640) == (XN_MTL4_REPLAY_EDITS | XN_MTL4_REPLAY_TURN),
        "f=35555 shape: replay both edits and turn");
  // Edits behind, turn caught up -> EDITS only.
  CHECK(xnMtl4MemReplayNeeded(0, 874684, 874646, 874682, 874682) == XN_MTL4_REPLAY_EDITS, "edits behind only");
  // Edits landed, turn behind -> TURN only.
  CHECK(xnMtl4MemReplayNeeded(0, 874684, 874684, 874682, 874640) == XN_MTL4_REPLAY_TURN, "turn behind only");
  // Non-hw0 queues never execute memGpuSubmit -> never replay.
  CHECK(xnMtl4MemReplayNeeded(1, 874684, 874646, 874682, 874640) == XN_MTL4_REPLAY_NONE, "hw1: never replay mem");
  CHECK(xnMtl4MemReplayNeeded(2, 874684, 874646, 874682, 874640) == XN_MTL4_REPLAY_NONE, "hw2: never replay mem");

  // Exit drain tail-marker skip: only skip when queue failed closed AND has 0 outstanding tickets.
  CHECK(xnMtl4ExitDrainShouldSkipHw(0, 0) == 0, "healthy drained queue: do not skip");
  CHECK(xnMtl4ExitDrainShouldSkipHw(0, 4) == 0, "healthy busy queue: do not skip");
  CHECK(xnMtl4ExitDrainShouldSkipHw(1, 2) == 0, "failed-closed queue with outstanding tickets: do not skip");
  CHECK(xnMtl4ExitDrainShouldSkipHw(1, 0) == 1, "failed-closed and drained queue: skip 5s tail marker wait");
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

int main(void) {
  run_all();
  if (g_fail) { printf("test_exec_mtl4_recover: %u/%u checks FAILED\n", g_fail, g_checks); return 1; }
  printf("test_exec_mtl4_recover: ALL %u CHECKS PASSED\n", g_checks);
  return 0;
}
