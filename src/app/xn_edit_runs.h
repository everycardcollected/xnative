// Page edits that are still pending, and who has to wait for them (xnative_run.m: rt_cpm_*). Pure, no locks: the caller holds cpm_mu.
#pragma once
#include <stdint.h>

static inline uint32_t xnEditRunEnd(const uint64_t *vas, uint32_t n, uint64_t page, uint32_t i) {
  while (++i < n && vas[i] == vas[i - 1] + page) {}
  return i;
}

// The runs of adjacent pages in a list of page addresses. lo and hi have room for as many as there are.
static inline uint32_t xnEditRuns(const uint64_t *vas, uint32_t n, uint64_t page, uint64_t *lo, uint64_t *hi) {
  uint32_t r = 0;
  for (uint32_t i = 0, j; i < n; i = j, r++) {
    j = xnEditRunEnd(vas, n, page, i);
    lo[r] = vas[i];
    hi[r] = vas[j - 1] + page;
  }
  return r;
}

// How [at, end) lies to an edit that reaches from lowest to highest and touches the runs [lo[i], hi[i]) in it.
// n == 0: the runs are not known, so all of it counts as edited.
enum { XN_EDIT_CLEAR = 0, XN_EDIT_GAP = 1, XN_EDIT_MEETS = 2 };
static inline int xnEditMeets(uint64_t lowest, uint64_t highest, const uint64_t *lo, const uint64_t *hi, uint32_t n, uint64_t at, uint64_t end) {
  if (!(at < highest && lowest < end)) return XN_EDIT_CLEAR;
  if (!n) return XN_EDIT_MEETS;
  for (uint32_t i = 0; i < n; i++) if (at < hi[i] && lo[i] < end) return XN_EDIT_MEETS;
  return XN_EDIT_GAP;
}
// exact 0: an address in a gap waits too.
static inline int xnEditHolds(int meets, int exact) { return meets == XN_EDIT_MEETS || (meets == XN_EDIT_GAP && !exact); }

// Totals of the calls that ask whether they must wait.
typedef struct {
  uint64_t waits, ns, longest_ns;   // calls that really waited
  uint64_t gap_waits, gap_ns;       // of these: only for a gap
  uint64_t gap_passed;              // calls that went on at once although their address lies in a gap
} XnEditWaits;
// One call is over. seen: the strongest XN_EDIT_* it met; from: when it began to wait, 0 if it did not.
static inline void xnEditDone(XnEditWaits *w, int seen, uint64_t from, uint64_t now) {
  if (!from) { w->gap_passed += seen == XN_EDIT_GAP; return; }
  const uint64_t ns = now - from;
  w->waits++;
  w->ns += ns;
  if (ns > w->longest_ns) w->longest_ns = ns;
  if (seen == XN_EDIT_GAP) { w->gap_waits++; w->gap_ns += ns; }
}
