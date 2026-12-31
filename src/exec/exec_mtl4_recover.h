// exec_mtl4_recover.h: policy for live MTL4CommandQueue recovery of exec_metal's hw[0..2] queues. Pure C; tested by
// tests/unit/test_exec_mtl4_recover.c.
// exec_metal.m owns the Metal side (queue creation, residency re-attachment, event catch-up); this header owns the decisions:
// * error classification (MTLCommandBufferErrorDomain and MTL4CommandQueueErrorDomain codes) into recoverable kinds;
// * the per-queue state machine: a failed ticket of hw[q]'s current generation requests one swap; tickets committed on an older
//   generation, or while that swap is pending, coalesce onto it (their SubmissionsIgnored knock-ons);
// * the storm guard: at most XN_MTL4_RECOVER_WINDOW_MAX new recoveries per rolling XN_MTL4_RECOVER_WINDOW_NS, XN_MTL4_RECOVER_CONSEC_MAX
//   per queue without a successful ticket of the new generation in between, XN_MTL4_RECOVER_TOTAL_MAX per run. A trip, or a failed swap,
//   latches `tripped`: every later error takes the device-lost path;
// * monotonic event catch-up values (never signal a value at or below one already raised).
// Not thread-safe by itself: exec_metal.m serializes every call on one XnMtl4Recover with its os_unfair_lock (a leaf lock: nothing else
// is taken while it is held). gen[q] is written only by the exec thread (xnMtl4RecoverDone).
#ifndef XNATIVE_EXEC_MTL4_RECOVER_H
#define XNATIVE_EXEC_MTL4_RECOVER_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  XN_MTL4_RECOVER_QUEUES = 3,       // == EXEC_HW_QUEUES (static-asserted in exec_metal.m)
  XN_MTL4_RECOVER_WINDOW_MAX = 8,   // new recoveries allowed per rolling window (all queues together)
  XN_MTL4_RECOVER_CONSEC_MAX = 3,   // per queue, without a successful ticket of its newest generation in between
  XN_MTL4_RECOVER_TOTAL_MAX = 32,   // per run (each retired queue is kept alive until teardown)
};
#define XN_MTL4_RECOVER_WINDOW_NS (60ull * 1000000000ull)

// Error domains (exec_metal.m maps NSError.domain onto these).
enum { XN_MTL4_DOM_OTHER = 0, XN_MTL4_DOM_CB = 1 /* MTLCommandBufferErrorDomain */, XN_MTL4_DOM_Q4 = 2 /* MTL4CommandQueueErrorDomain */ };

typedef enum {
  XN_MTL4_ERR_FATAL = 0,     // not recoverable by a queue swap: page fault, OOM, not permitted, unknown domain/code
  XN_MTL4_ERR_TIMEOUT = 1,   // the GPU watchdog killed the command buffer
  XN_MTL4_ERR_INTERNAL = 2,  // driver/framework internal error
  XN_MTL4_ERR_REVOKED = 3,   // AccessRevoked: the queue / process got too many timeouts
  XN_MTL4_ERR_IGNORED = 4,   // IOGPU SubmissionsIgnored (Code=5 in MTLCommandBufferErrorDomain): the queue is dead
  XN_MTL4_ERR_VICTIM = 5,    // IOGPU InnocentVictim: discarded by a GPU reset that something else caused; the queue lives on
} XnMtl4ErrKind;

static inline const char *xnMtl4ErrKindName(XnMtl4ErrKind k) {
  switch (k) {
  case XN_MTL4_ERR_TIMEOUT: return "timeout";
  case XN_MTL4_ERR_INTERNAL: return "internal";
  case XN_MTL4_ERR_REVOKED: return "access-revoked";
  case XN_MTL4_ERR_IGNORED: return "submissions-ignored";
  case XN_MTL4_ERR_VICTIM: return "victim";
  default: return "fatal";
  }
}

// MTLCommandBufferError: Internal 1, Timeout 2, PageFault 3, AccessRevoked(=Blacklisted) 4, [5 = IOGPU
// SubmissionsIgnored, not in the SDK enum], NotPermitted 7, OutOfMemory 8, InvalidResource 9, Memoryless 10,
// DeviceRemoved 11, StackOverflow 12. MTL4CommandQueueError: Timeout 1, NotPermitted 2, OutOfMemory 3,
// DeviceRemoved 4, AccessRevoked 5, Internal 6. A page fault is a correctness bug of ours (a bad GPU VA): recovering
// would hide it, so it stays fatal, as does everything not listed.
static inline XnMtl4ErrKind xnMtl4ClassifyError(int domain, long code) {
  if (domain == XN_MTL4_DOM_CB) {
    switch (code) {
    case 1: return XN_MTL4_ERR_INTERNAL;
    case 2: return XN_MTL4_ERR_TIMEOUT;
    case 4: return XN_MTL4_ERR_REVOKED;
    case 5: return XN_MTL4_ERR_IGNORED;
    default: return XN_MTL4_ERR_FATAL;
    }
  }
  if (domain == XN_MTL4_DOM_Q4) {
    switch (code) {
    case 1: return XN_MTL4_ERR_TIMEOUT;
    case 5: return XN_MTL4_ERR_REVOKED;
    case 6: return XN_MTL4_ERR_INTERNAL;
    default: return XN_MTL4_ERR_FATAL;
    }
  }
  return XN_MTL4_ERR_FATAL;
}

// 1 when every GPU error named in the text is InnocentVictim. Metal gives a victim the outer code Timeout, so the code alone cannot tell it from a hang.
static inline int xnMtl4OnlyVictim(const char *text) {
  static const char k[] = "CallbackError", v[] = "InnocentVictim";
  int n = 0;
  for (const char *p = text; p && (p = strstr(p, k)); n++) {
    p += sizeof k - 1;
    if (strncmp(p, v, sizeof v - 1)) return 0;
  }
  return n > 0;
}

typedef enum {
  XN_MTL4_ACT_RECOVER = 0,        // new swap requested for hw[q] (exec thread performs it at its next ticket begin)
  XN_MTL4_ACT_COALESCED = 1,      // ticket of a retired generation, or a swap already pending: recovered, no new swap
  XN_MTL4_ACT_FATAL_OFF = 2,      // not enabled: device-lost path
  XN_MTL4_ACT_FATAL_CLASS = 3,    // the error is not recoverable by a queue swap
  XN_MTL4_ACT_FATAL_STORM = 4,    // this request tripped the storm guard (latches tripped)
  XN_MTL4_ACT_FATAL_TRIPPED = 5,  // an earlier trip / failed swap: fail closed for good
  XN_MTL4_ACT_KEEP = 6,           // a victim: its work is lost, but the queue goes on and signals for itself. No swap, and no
                                  // event raised: that would let the other queues run ahead of work still to come.
} XnMtl4Act;

static inline int xnMtl4ActRecovered(XnMtl4Act a) { return a == XN_MTL4_ACT_RECOVER || a == XN_MTL4_ACT_COALESCED || a == XN_MTL4_ACT_KEEP; }
static inline const char *xnMtl4ActName(XnMtl4Act a) {
  static const char *const n[] = {"recover", "coalesced", "fatal-off", "fatal-class", "fatal-storm", "fatal-tripped", "keep"};
  return (unsigned)a < 7u ? n[a] : "?";
}

typedef struct {
  uint32_t enabled, nq;
  uint32_t gen[XN_MTL4_RECOVER_QUEUES];          // generation of hw[q]'s current MTL4CommandQueue (0 = the original)
  uint32_t pending[XN_MTL4_RECOVER_QUEUES];      // a swap of gen[q] is requested and not yet done
  uint64_t pend_ticket[XN_MTL4_RECOVER_QUEUES];  // the failed ticket that requested it
  uint32_t pend_kind[XN_MTL4_RECOVER_QUEUES];    // its XnMtl4ErrKind
  uint32_t consec[XN_MTL4_RECOVER_QUEUES];       // recoveries of q since a successful ticket of q's newest generation
  uint64_t win_ns[XN_MTL4_RECOVER_WINDOW_MAX];   // ring of the newest new-request times (rolling window)
  uint32_t win_head, win_n;
  uint32_t tripped;                              // fail-closed latch
  uint64_t last_raise[XN_MTL4_RECOVER_QUEUES];   // highest hw[q] event value raised by recovery (monotonic)
  uint64_t p2_raise;                             // highest p2StartEvent value raised by recovery (monotonic)
  // Counters ([MTL4_RECOVER_SUM]).
  uint64_t attempts;          // new swap requests (XN_MTL4_ACT_RECOVER)
  uint64_t ok, fail;          // swaps done / failed (xnMtl4RecoverDone)
  uint64_t storm_trip;        // requests refused by the storm guard
  uint64_t kept;              // victims: neither swap nor raise
  uint64_t coalesced;         // failed tickets folded onto a pending or completed swap
  uint64_t fatal_class, fatal_off, fatal_tripped;
  uint64_t events_raised;     // catch-up signals issued (xnMtl4CatchupValue returned non-zero)
  uint64_t per_q_ok[XN_MTL4_RECOVER_QUEUES];
} XnMtl4Recover;

static inline void xnMtl4RecoverInit(XnMtl4Recover *r, int enabled, uint32_t nq) {
  memset(r, 0, sizeof *r);
  r->enabled = enabled ? 1u : 0u;
  r->nq = nq < 1u ? 1u : (nq > XN_MTL4_RECOVER_QUEUES ? XN_MTL4_RECOVER_QUEUES : nq);
}

// Drops window entries older than now - XN_MTL4_RECOVER_WINDOW_NS; returns how many remain.
static inline uint32_t xnMtl4RecoverWindowPrune(XnMtl4Recover *r, uint64_t now_ns) {
  while (r->win_n) {
    uint32_t oldest = (r->win_head + XN_MTL4_RECOVER_WINDOW_MAX - r->win_n) % XN_MTL4_RECOVER_WINDOW_MAX;
    uint64_t t = r->win_ns[oldest];
    if (now_ns >= t && now_ns - t < XN_MTL4_RECOVER_WINDOW_NS) break;   // newer ones are newer still
    r->win_n--;
  }
  return r->win_n;
}

// A ticket committed on hw[q] at generation ticket_gen failed with `kind`. Decides its fate (see XnMtl4Act).
static inline XnMtl4Act xnMtl4RecoverOnError(XnMtl4Recover *r, uint32_t q, uint32_t ticket_gen, uint64_t ticket,
                                             XnMtl4ErrKind kind, uint64_t now_ns) {
  if (!r->enabled) { r->fatal_off++; return XN_MTL4_ACT_FATAL_OFF; }
  if (r->tripped) { r->fatal_tripped++; return XN_MTL4_ACT_FATAL_TRIPPED; }
  if (q >= r->nq || kind == XN_MTL4_ERR_FATAL) { r->fatal_class++; return XN_MTL4_ACT_FATAL_CLASS; }
  // Committed on a queue that was already replaced, or the swap for this generation is already requested: the error
  // is the knock-on of the failure being recovered (SubmissionsIgnored, or the rest of the in-flight work).
  if (ticket_gen < r->gen[q] || (ticket_gen == r->gen[q] && r->pending[q])) { r->coalesced++; return XN_MTL4_ACT_COALESCED; }
  if (kind == XN_MTL4_ERR_VICTIM) { r->kept++; return XN_MTL4_ACT_KEEP; }
  if (r->attempts >= XN_MTL4_RECOVER_TOTAL_MAX || r->consec[q] >= XN_MTL4_RECOVER_CONSEC_MAX ||
      xnMtl4RecoverWindowPrune(r, now_ns) >= XN_MTL4_RECOVER_WINDOW_MAX) {
    r->storm_trip++;
    r->tripped = 1u;
    return XN_MTL4_ACT_FATAL_STORM;
  }
  r->win_ns[r->win_head] = now_ns;
  r->win_head = (r->win_head + 1u) % XN_MTL4_RECOVER_WINDOW_MAX;
  r->win_n++;
  r->consec[q]++;
  r->attempts++;
  r->pending[q] = 1u;
  r->pend_ticket[q] = ticket;
  r->pend_kind[q] = (uint32_t)kind;
  return XN_MTL4_ACT_RECOVER;
}

// A ticket committed on hw[q] at ticket_gen completed without error: a recovered queue that runs work again resets the
// consecutive-failure count (only its newest generation counts: an old-generation success proves nothing new).
static inline void xnMtl4RecoverOnSuccess(XnMtl4Recover *r, uint32_t q, uint32_t ticket_gen) {
  if (q < r->nq && ticket_gen == r->gen[q] && !r->pending[q]) r->consec[q] = 0u;
}

// Exec thread: 1 when a swap of hw[q] is pending (it stays pending until xnMtl4RecoverDone).
static inline int xnMtl4RecoverPending(const XnMtl4Recover *r, uint32_t q, uint64_t *ticket, uint32_t *kind) {
  if (q >= r->nq || !r->pending[q]) return 0;
  if (ticket) *ticket = r->pend_ticket[q];
  if (kind) *kind = r->pend_kind[q];
  return 1;
}
static inline int xnMtl4RecoverAnyPending(const XnMtl4Recover *r) {
  for (uint32_t q = 0; q < r->nq; q++) if (r->pending[q]) return 1;
  return 0;
}

// Exec thread, after the swap attempt: ok bumps the generation (tickets committed before it now coalesce);
// a failure latches tripped (fail closed: the caller takes the device-lost path).
static inline void xnMtl4RecoverDone(XnMtl4Recover *r, uint32_t q, int ok) {
  if (q >= r->nq) return;
  r->pending[q] = 0u;
  if (ok) { r->gen[q]++; r->ok++; r->per_q_ok[q]++; }
  else { r->fail++; r->tripped = 1u; }
}

// Monotonic catch-up: the value to signal so every waiter on values up to max(signaled, wait_max) is released, or 0
// when nothing above *last_raised is owed (never re-signal, never regress what recovery already raised).
static inline uint64_t xnMtl4CatchupValue(uint64_t *last_raised, uint64_t signaled, uint64_t wait_max) {
  uint64_t v = signaled > wait_max ? signaled : wait_max;
  if (!v || v <= *last_raised) return 0;
  *last_raised = v;
  return v;
}

// What an hw0 queue replacement must replay onto the new MTL4CommandQueue. Other queues never execute memGpuSubmit, so they always return
// XN_MTL4_REPLAY_NONE.
enum {
  XN_MTL4_REPLAY_NONE = 0u,
  XN_MTL4_REPLAY_EDITS = 1u << 0, // mem.event < last_event_ticket: replay unlanded updateBufferMappings + signal event
  XN_MTL4_REPLAY_TURN = 1u << 1,  // mem.turn  < turn_want:         catch up mem.turn signal
};
static inline uint32_t xnMtl4MemReplayNeeded(uint32_t q, uint64_t last_event_ticket, uint64_t event_signaled,
                                             uint64_t turn_want, uint64_t turn_signaled) {
  if (q != 0u) return XN_MTL4_REPLAY_NONE;
  uint32_t need = XN_MTL4_REPLAY_NONE;
  if (last_event_ticket && event_signaled < last_event_ticket) need |= XN_MTL4_REPLAY_EDITS;
  if (turn_want && turn_signaled < turn_want) need |= XN_MTL4_REPLAY_TURN;
  return need;
}

// 1 when hw[q] already failed closed (banned) and has 0 outstanding tickets: execUnblockAndDrain then skips its tail marker instead of
// waiting the drain timeout for a dead queue.
static inline int xnMtl4ExitDrainShouldSkipHw(int failed_closed, int32_t outstanding) {
  return failed_closed != 0 && outstanding <= 0;
}

#ifdef __cplusplus
}
#endif

#endif // XNATIVE_EXEC_MTL4_RECOVER_H
