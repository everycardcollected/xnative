// xn_wait_count.h: how long queue 0 stood still for other queues, and how long it would have stood if uploads did not wait for shaders that
// cannot see the levels they fill. XNATIVE_MEMGATE=1, [WAIT_HIDDEN].
//
// Every ticket is run twice, in order: with the waits it had, and with `less` in their place. What it began late for other reasons and how
// long it ran stay the same, and so do the times of the commits. So a wait that shrinks on one queue moves the tickets of all queues behind it.
#pragma once
#include <stdint.h>
#include <string.h>
enum { XN_WC_TICKETS = 1024, XN_WC_QUEUES = 3 };
typedef struct { uint64_t t, f3d, wait[2][XN_WC_QUEUES]; double commit, start, end[2]; uint32_t hw, done; } XnWcTicket;   // [0]: as it was, [1]: with `less`
typedef struct { uint64_t frames, tickets, lost; double stood[2], sooner; } XnWcSums;   // sooner: by how much a frame's last ticket on queue 0 would have ended before
typedef struct { XnWcTicket at[XN_WC_TICKETS]; uint64_t next, last, f3d; double end[2][XN_WC_QUEUES], ahead; XnWcSums sum; } XnWaitCount;

static inline double xnWcMax(double a, double b) { return a > b ? a : b; }
static inline void xnWcStep_(XnWaitCount *w, XnWcTicket *k) {
  double ready[2], over[2] = {0, 0}, from[2];
  for (int v = 0; v < 2; v++) {
    ready[v] = xnWcMax(k->commit, w->end[v][k->hw]);
    for (uint32_t q = 0; q < XN_WC_QUEUES; q++) if (q != k->hw)   // the newest ticket of q up to the one that is waited for
      for (uint64_t t = k->wait[v][q]; t && t < k->t && t + XN_WC_TICKETS / 2 > k->t; t--) {
        const XnWcTicket *o = &w->at[t % XN_WC_TICKETS];
        if (o->t == t && o->hw == q) { over[v] = xnWcMax(over[v], o->end[v]); break; }
      }
    from[v] = xnWcMax(ready[v], over[v]);
  }
  const int ran = k->start > 0.0 && k->end[0] > k->start;
  const double late = ran ? k->start - from[0] : 0.0, ran_for = ran ? k->end[0] - k->start : 0.0;   // no work on the GPU: over when its waits are
  for (int v = 0; v < 2; v++) {
    const double begin = from[v] + late, stood = (over[v] < begin ? over[v] : begin) - ready[v];
    k->end[v] = w->end[v][k->hw] = xnWcMax(w->end[v][k->hw], begin + ran_for);
    if (!k->hw && ran && stood > 0.0) w->sum.stood[v] += stood;
  }
  if (k->hw || !ran) return;
  w->sum.tickets++;
  if (k->f3d != w->f3d) { w->sum.frames++; w->sum.sooner += w->ahead; w->f3d = k->f3d; }
  w->ahead = k->end[0] - k->end[1];
}
static inline void xnWcRun_(XnWaitCount *w) {
  for (; w->next <= w->last; w->next++) {
    XnWcTicket *k = &w->at[w->next % XN_WC_TICKETS];
    if (k->t != w->next) continue;   // never handed over
    if (!k->done) {
      if (w->last - w->next < XN_WC_TICKETS / 2) return;
      w->sum.lost++; k->start = 0.0;   // nobody said that it ended
    }
    xnWcStep_(w, k);
  }
}
// In the order of the tickets, when one is handed to its queue. wait, less: the ticket of each other queue it waits for.
static inline void xnWcCommit(XnWaitCount *w, uint64_t t, uint32_t hw, uint64_t f3d, double now, const uint64_t *wait, const uint64_t *less) {
  if (hw >= XN_WC_QUEUES) return;
  if (t <= w->last) memset(w, 0, sizeof *w);   // another device
  if (!w->last) w->next = t;
  XnWcTicket *k = &w->at[t % XN_WC_TICKETS];
  *k = (XnWcTicket){.t = t, .f3d = f3d, .commit = now, .hw = hw};
  for (uint32_t q = 0; q < XN_WC_QUEUES; q++) { k->wait[0][q] = wait[q]; k->wait[1][q] = less[q] < wait[q] ? less[q] : wait[q]; }
  w->last = t;
  xnWcRun_(w);
}
static inline void xnWcEnded(XnWaitCount *w, uint64_t t, double start, double end) {   // 0, 0: without times
  XnWcTicket *k = &w->at[t % XN_WC_TICKETS];
  if (k->t != t || k->done || t < w->next) return;
  k->start = start; k->end[0] = end; k->done = 1;
  xnWcRun_(w);
}
