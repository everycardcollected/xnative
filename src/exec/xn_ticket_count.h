// xn_ticket_count.h: why each ticket is handed over, with how many tickets in flight on its hardware queue, and how long the list of retired
// objects is that exec walks. Per 3D frame, XNATIVE_MEMGATE=1, lines [TICK_F] and [TICKETS] (exec.c, ticket_report).
#ifndef XN_TICKET_COUNT_H
#define XN_TICKET_COUNT_H
#include <stdatomic.h>
#include <stdint.h>
// The first ones are FlushReason's of exec.c, in its order. Its FENCE_SIG is split up, by the waiter that needs the cut most (the later one wins):
// ORDER: no waiter, or the order needs the cut anyway. SAME: a wait on the same hardware queue. HEAD: the signalling queue itself waits next.
// ALONE: a ticket outside a batch, as a rule a page edit.
enum { XN_TK_ORDER = 3, XN_TK_SAME = 13, XN_TK_HEAD, XN_TK_OTHER, XN_TK_CPU, XN_TK_LABEL_SAME, XN_TK_LABEL, XN_TK_ALONE, XN_TK_N };
#define XN_TK_NAMES {"dry", "hw_sw", "xwait", "f_order", "small_up", "idle", "map", "pres", "caps", "oth", "up_iso", "up_sync", "up_dry", \
                     "f_same", "f_head", "f_other", "f_cpu", "lbl_same", "lbl", "alone"}
enum { XN_TK_WALK_ITEM, XN_TK_WALK_TICKET, XN_TK_WALK_FINISH, XN_TK_WALKS };   // behind an item without a ticket, behind a handover, execFinish's own
typedef struct {
  _Atomic uint32_t why[3][XN_TK_N][3];   // hardware queue, reason, tickets in flight there before it: 0, 1, 2 or more. Frame 0 is the whole menu
  _Atomic uint32_t handed, prefix;       // counted by the device, apart from the reasons
  _Atomic uint32_t walks[XN_TK_WALKS], entries[XN_TK_WALKS], longest, walk_ns, finish_ns;   // the two: exec's thread and execFinish (looking and taking, not the drops), XNATIVE_MEMGATE=3
} XnTicketFrame;
static inline void xnTicketWhy(XnTicketFrame *f, uint32_t hw, uint32_t why, uint32_t flying) {
  atomic_fetch_add_explicit(&f->why[hw < 3u ? hw : 0u][why < XN_TK_N ? why : 9u][flying < 2u ? flying : 2u], 1, memory_order_relaxed);
}
static inline void xnTicketWalk(XnTicketFrame *f, uint32_t kind, uint32_t entries, uint32_t length) {
  atomic_fetch_add_explicit(&f->walks[kind], 1u, memory_order_relaxed);
  atomic_fetch_add_explicit(&f->entries[kind], entries, memory_order_relaxed);
  uint32_t was = atomic_load_explicit(&f->longest, memory_order_relaxed);
  while (was < length && !atomic_compare_exchange_weak_explicit(&f->longest, &was, length, memory_order_relaxed, memory_order_relaxed)) {}
}
#endif
