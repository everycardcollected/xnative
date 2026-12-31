// xn_observer_hub.h: the observer hub's lifecycle and emit calls, for the executor and backend only. Slot capacity, ticket tokens and
// shutdown stay in src/exec so that they can change without touching include/xn_observer.h.
#ifndef XNATIVE_XN_OBSERVER_HUB_H
#define XNATIVE_XN_OBSERVER_HUB_H

#include "xn_observer.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  XN_OBSERVER_MAX = 16u,
};

// Per-ticket admission token owned by one backend frame/ticket (zero-init before Begin). Pins exact admitted slot mask, 56-bit slot
// generations, and snapshotted caps from Begin through Complete or Abort. Each admitted token has exactly one owner and one terminal op
// (consumed before the frame is recycled, with callbacks invoked outside pool/exec locks). Both Complete and Abort zero `*tok` so
// duplicate Abort is a safe no-op.
typedef struct {
  uint64_t slot_mask;
  uint32_t active_caps;
  uint32_t _pad0;
  uint64_t gens[XN_OBSERVER_MAX];
} XnObsTicketToken;

// Teardown in order (execDestroy): Close, Drain, Destroy.
XnObserverHub *xnObserverHubCreate(void);
// Step 1, does not block: close new Add (-ESHUTDOWN) and new TicketBegin (returns 0), while keeping existing admitted tokens valid so
// open/in-flight tickets finish without deadlock.
void           xnObserverHubClose(XnObserverHub *hub);
// Step 2, blocks; call it after the executor thread is joined and Metal is quiescent (finishQ): waits for all outstanding tickets,
// callbacks and concurrent Remove callers.
void           xnObserverHubDrain(XnObserverHub *hub);
// Step 3 (no other callers may be left): Close + Drain (if needed) and free.
void           xnObserverHubDestroy(XnObserverHub *hub);
// Non-blocking retirement for the executor encode thread: transitions the observer slot to
// RETIRING immediately (so future tickets no longer admit it or request timestamps) and frees
// the slot without blocking if inflight_tickets == 0 && inflight_callbacks == 0.
// Returns 1 if fully removed (safe to destroy observer context immediately), 0 if still draining
// prior in-flight tickets (caller must keep observer alive until a later TryRemove returns 1 or
// an external thread finishes removal via blocking xnObserverHubRemove / xnObserverHubDrain).
int            xnObserverHubTryRemove(XnObserverHub *hub, XnObserverId id);

// Emit calls. All callbacks run outside hub/exec/pool/profiler locks.
// Admits active observers for one ticket, stamps b->active_caps, fills *out_tok, and emits `ticket_begin`. Returns 1 if >=1 observer
// admitted (must be paired with Complete or Abort), 0 if none.
int  xnObserverHubTicketBegin(XnObserverHub *hub, XnObsTicketBegin *b, XnObsTicketToken *out_tok);
void xnObserverHubPassBegin(XnObserverHub *hub, const XnObsTicketToken *tok, const XnObsPassBegin *p);
void xnObserverHubPassEnd(XnObserverHub *hub, const XnObsTicketToken *tok, const XnObsPassEnd *p);
void xnObserverHubTicketEnd(XnObserverHub *hub, const XnObsTicketToken *tok, const XnObsTicketEnd *e);
// Emits `ticket_completed` to admitted observers, then releases ticket pins and zeroes *tok.
void xnObserverHubTicketComplete(XnObserverHub *hub, XnObsTicketToken *tok, const XnObsTicketDone *d);
// Emits terminal `ticket_completed` with `XN_OBS_DONE_FAILED | XN_OBS_DONE_ABORTED` (npass_times=0, pass_times=NULL, fault_count=0,
// fault_op=UINT32_MAX, wall_ms=0.0, zero GPU span) so admitted observers never leak per-ticket state on a fault, cancel or abort, then
// releases pins and zeroes *tok.
void xnObserverHubTicketAbort(XnObserverHub *hub, XnObsTicketToken *tok,
                              uint64_t ticket, uint64_t frame_3d, uint32_t hw_queue,
                              uint32_t npasses, const char *reason_text);

#ifdef __cplusplus
}
#endif

#endif // XNATIVE_XN_OBSERVER_HUB_H
