// exec_hw_contig.h: the newest HW0 ticket up to which every ticket completed without a failure. Pure C, no Metal.
#ifndef EXEC_HW_CONTIG_H
#define EXEC_HW_CONTIG_H

#include <stdint.h>

// Fixed-size tracker, no malloc. Unlike crumbHwDone[0], which takes failed and SubmissionsIgnored tickets too, contig_ok advances only
// across consecutive HW0 tickets that completed with failed == 0.
enum { XN_HW0_CONTIG_CAP = 4096u, XN_HW0_CONTIG_MASK = XN_HW0_CONTIG_CAP - 1u };

typedef struct {
  uint64_t ticket;
  uint8_t  status; // 0 = pending, 1 = completed ok, 2 = completed failed
} XnHw0ContigSlot;

typedef struct {
  XnHw0ContigSlot ring[XN_HW0_CONTIG_CAP];
  uint32_t head;
  uint32_t tail;
  uint64_t contig_ok;
  uint8_t  overflowed;
} XnHw0ContigTracker;

static inline void xnHw0ContigPush(XnHw0ContigTracker *tr, uint64_t ticket) {
  if ((uint32_t)(tr->tail - tr->head) >= XN_HW0_CONTIG_CAP) {
    tr->overflowed = 1u;
    return;
  }
  tr->ring[tr->tail & XN_HW0_CONTIG_MASK] = (XnHw0ContigSlot){ticket, 0u};
  tr->tail++;
}

static inline uint64_t xnHw0ContigComplete(XnHw0ContigTracker *tr, uint64_t ticket, int failed) {
  for (uint32_t i = tr->head; i != tr->tail; i++) {
    XnHw0ContigSlot *s = &tr->ring[i & XN_HW0_CONTIG_MASK];
    if (s->ticket == ticket) {
      s->status = failed ? 2u : 1u;
      break;
    }
  }
  while (!tr->overflowed && tr->head != tr->tail &&
         tr->ring[tr->head & XN_HW0_CONTIG_MASK].status == 1u) {
    tr->contig_ok = tr->ring[tr->head & XN_HW0_CONTIG_MASK].ticket;
    tr->head++;
  }
  return tr->contig_ok;
}

// Called after recover_swap_queue(hw0) confirmed hwOutstanding[0] == 0, so all earlier tickets have drained; clears failed/old slots and
// keeps contig_ok conservative.
static inline void xnHw0ContigResetAfterRecovery(XnHw0ContigTracker *tr) {
  tr->head = 0u;
  tr->tail = 0u;
  tr->overflowed = 0u;
}

#endif
