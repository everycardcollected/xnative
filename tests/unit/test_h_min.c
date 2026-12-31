// src/exec/xn_h.c, the check that a texture and its guest memory agree, with a fake source of claims and a fake exec, CPU only. The fake twin's
// conversion is the identity, so a claimed part agrees exactly when guest == twin over it. Cases: agreement, H3 (wrong right after a copy), H1 (the
// twin moved, guest did not), H2 (guest moved, the twin did not), the filter for races, the skips for budget and ring, the round robin, the seeds.
#include "xn_h.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { NT = 4, TBYTES = 65536, PART = 16384 };

typedef struct {
  uint32_t handle;
  uint64_t va;
  uint8_t guest[TBYTES], twin[TBYTES];
  int claimed[4];
  uint64_t seq;
} Twin;

static Twin tw[NT];
static uint64_t g_ticket, g_seq_bump_handle;   // bump: the slot's seq changes between claim and compare (a race)
static uint8_t *g_ring;
static uint64_t g_ring_bytes;
static int fails;

#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static Twin *find(uint32_t handle) {
  for (int k = 0; k < NT; k++) if (tw[k].handle == handle) return &tw[k];
  return NULL;
}

static uint32_t f_handles(void *ctx, uint32_t after, uint32_t *out, uint32_t cap) {
  (void)ctx;
  uint32_t n = 0;
  for (int k = 0; k < NT && n < cap; k++) {
    int any = 0;
    for (int p = 0; p < 4; p++) any |= tw[k].claimed[p];
    if (any && tw[k].handle > after) out[n++] = tw[k].handle;   // tw[] is ascending by handle
  }
  return n;
}

static uint32_t f_claims(void *ctx, uint32_t handle, uint32_t first, XnHPart *out, uint32_t cap, int32_t *found) {
  (void)ctx;
  Twin *t = find(handle);
  *found = t != NULL;
  if (!t) return 0;
  uint32_t n = 0, w = 0;
  for (int p = 0; p < 4; p++) {
    if (!t->claimed[p]) continue;
    if (n++ < first) continue;
    if (w < cap) out[w++] = (XnHPart){t->va, (uint64_t)p * PART, (uint64_t)(p + 1) * PART, t->seq, 7, 0, (uint8_t)p, 0, {0}};
  }
  return n - first;
}

static uint64_t f_seq_now(void *ctx, uint32_t handle, uint32_t slot) {
  (void)ctx; (void)slot;
  Twin *t = find(handle);
  return t ? t->seq : 0;
}

static uint32_t f_jobs(void *ctx, uint32_t handle, uint64_t lo, uint64_t hi, GpuConvertJob *out, uint32_t max) {
  (void)ctx;
  Twin *t = find(handle);
  if (!t || !max) return 0;
  // Two jobs (the owner's jobs need not match the parts): [lo, mid) and [mid, hi).
  uint64_t mid = lo + ((hi - lo) / 2 & ~(uint64_t)63);
  uint32_t n = 0;
  if (mid > lo) out[n++] = (GpuConvertJob){.kernel = 2, .texture = handle, .to_title = 1, .va = lo, .bytes = mid - lo};
  if (n < max) out[n++] = (GpuConvertJob){.kernel = 2, .texture = handle, .to_title = 1, .va = mid, .bytes = hi - mid};
  return n;
}

static void *f_ring(void *ctx, uint64_t bytes) {
  (void)ctx;
  g_ring = calloc(1, bytes);
  g_ring_bytes = bytes;
  return g_ring;
}

static uint32_t g_last_probe_queue;
static uint64_t g_gone_lo, g_gone_hi;   // the executor leaves out jobs that start here: the texture has not got that level
static void f_probe(void *ctx, uint32_t queue, const GpuConvertJob *jobs, const XnHDst *dst, uint32_t n, void (*committed)(void *, uint64_t), void *cctx) {
  (void)ctx;
  g_last_probe_queue = queue;
  for (uint32_t k = 0; k < n; k++) {
    Twin *t = find(jobs[k].texture);
    CHECK(t && jobs[k].src_kind == XN_H_SRC_KIND && jobs[k].to_title == 1, "an H job: src_kind %u", jobs[k].src_kind);
    CHECK(dst[k].before_off + jobs[k].bytes <= g_ring_bytes && dst[k].after_off + jobs[k].bytes <= g_ring_bytes, "inside the ring");
    if (!t) continue;
    if (jobs[k].va >= g_gone_lo && jobs[k].va < g_gone_hi) *dst[k].left_out = 1;
    memcpy(g_ring + dst[k].before_off, t->guest + (jobs[k].va - t->va), jobs[k].bytes);
    memcpy(g_ring + dst[k].after_off, t->twin + (jobs[k].va - t->va), jobs[k].bytes);
  }
  if (g_seq_bump_handle) {
    Twin *t = find(g_seq_bump_handle);
    if (t) t->seq++;
  }
  committed(cctx, ++g_ticket);
}

static void f_wait(void *ctx, uint64_t ticket) { (void)ctx; (void)ticket; }

static void reset(void) {
  for (int k = 0; k < NT; k++) {
    tw[k].handle = 100 + 10 * (uint32_t)k;
    tw[k].va = 0x100000000ull + (uint64_t)k * TBYTES;
    for (int i = 0; i < TBYTES; i++) tw[k].guest[i] = tw[k].twin[i] = (uint8_t)(i * 7 + k);
    for (int p = 0; p < 4; p++) tw[k].claimed[p] = 1;
    tw[k].seq = 1;
  }
  g_seq_bump_handle = 0;
}

static XnH *make(uint32_t twins, uint64_t budget, uint64_t ring) {
  XnHConfig c = {twins, budget, ring, 1};
  XnHClaims cl = {NULL, f_handles, f_claims, f_seq_now, f_jobs, NULL, NULL, NULL};
  XnHExec ex = {NULL, f_ring, f_probe, f_wait, NULL};
  return xnHCreate(&c, &cl, &ex);
}

static XnHTotals step(XnH *h, uint64_t fno) {
  xnHFrame(h, fno);
  xnHDrain(h);
  XnHTotals t;
  xnHTotalsGet(h, &t);
  return t;
}

int main(void) {
  // 1. Agreement: every claimed part of every twin, no violation.
  reset();
  XnH *h = make(NT, 1u << 30, 64u << 20);
  CHECK(h, "create");
  XnHTotals t = step(h, 1);
  CHECK(t.probes == NT && t.parts == 4 * NT && t.agree == 4 * NT, "agree: probes %llu parts %llu agree %llu", (unsigned long long)t.probes,
        (unsigned long long)t.parts, (unsigned long long)t.agree);
  CHECK(!t.h0 && !t.h1 && !t.h2 && !t.h3 && !t.raced, "agree: no violation");

  // 2. H1: the twin moved since the last agreeing sample (a GPU write), guest did not.
  tw[0].twin[PART + 5] ^= 0xff;
  t = step(h, 2);
  CHECK(t.h1 == 1 && !t.h2 && !t.h3 && !t.h0, "H1: h1 %llu h2 %llu h3 %llu h0 %llu", (unsigned long long)t.h1, (unsigned long long)t.h2,
        (unsigned long long)t.h3, (unsigned long long)t.h0);
  tw[0].twin[PART + 5] ^= 0xff;
  t = step(h, 3);   // agree again (the history moves on)

  // 3. H2: guest moved, the twin did not (a missed import).
  tw[1].guest[3 * PART + 9] ^= 0x5a;
  t = step(h, 4);
  CHECK(t.h2 == 1 && t.h1 == 1, "H2: h2 %llu h1 %llu", (unsigned long long)t.h2, (unsigned long long)t.h1);
  tw[1].guest[3 * PART + 9] ^= 0x5a;
  t = step(h, 5);

  // The suspects of 2 and 3 were re-probed after their bytes were restored: cleared (agree), never confirmed.
  CHECK(t.cleared_agree == 2 && !t.conf_h1 && !t.conf_h2 && !t.conf_h3 && !t.conf_h0, "transient: cleared_agree %llu conf %llu",
        (unsigned long long)t.cleared_agree, (unsigned long long)(t.conf_h1 + t.conf_h2 + t.conf_h3 + t.conf_h0));
  xnHDestroy(h);

  // 4. The race filter: the slot's seq moves between claim and compare: raced, never a violation.
  reset();
  h = make(NT, 1u << 30, 64u << 20);
  tw[2].twin[0] ^= 1;
  g_seq_bump_handle = tw[2].handle;
  t = step(h, 1);
  CHECK(t.raced == 4 && !(t.h0 + t.h1 + t.h2 + t.h3), "race: raced %llu", (unsigned long long)t.raced);
  g_seq_bump_handle = 0;
  xnHDestroy(h);

  // 4b. The texture has not got the level of a job: no violation and no agreement there, the rest is compared.
  for (int all = 0; all < 2; all++) {
    reset();
    h = make(NT, 1u << 30, 64u << 20);
    tw[2].twin[0] ^= 1;   // in the first of its two jobs
    g_gone_lo = tw[2].va; g_gone_hi = tw[2].va + (all ? TBYTES : 1);
    t = step(h, 1);
    CHECK(t.unchecked == (all ? 4u : 2u) && !(t.h0 + t.h1 + t.h2 + t.h3) && t.agree == (all ? 4u * NT - 4u : 4u * NT - 2u), "left out %d: unchecked %llu agree %llu", all,
          (unsigned long long)t.unchecked, (unsigned long long)t.agree);
    g_gone_lo = g_gone_hi = 0;
    xnHDestroy(h);
  }

  // 4b. Confirmation: a persistent mismatch with the same counter is confirmed at its re-probe; one whose counter
  // moved in between is cleared (and seen again as a new suspect).
  reset();
  h = make(1, 1u << 30, 64u << 20);
  tw[0].twin[5] ^= 1;
  t = step(h, 1);
  CHECK(t.h0 == 1 && !t.conf_h0, "suspect: h0 %llu", (unsigned long long)t.h0);
  t = step(h, 2);   // the recheck (the only twin slot this frame)
  CHECK(t.conf_h0 == 1, "confirmed: conf_h0 %llu", (unsigned long long)t.conf_h0);
  tw[1].twin[5] ^= 1;
  t = step(h, 3);   // round robin reaches twin 1: a new suspect
  CHECK(t.h0 == 2, "second suspect: h0 %llu", (unsigned long long)t.h0);
  tw[1].seq++;      // the engine changes its slot before the second probe
  t = step(h, 4);
  CHECK(t.cleared_seq == 1 && t.conf_h0 == 1 && t.h0 == 3, "cleared_seq %llu conf_h0 %llu h0 %llu", (unsigned long long)t.cleared_seq,
        (unsigned long long)t.conf_h0, (unsigned long long)t.h0);
  xnHDestroy(h);

  // 5. H3: wrong right after a copy settled it (no history, a settled candidate).
  reset();
  h = make(1, 1u << 30, 64u << 20);
  tw[3].twin[2 * PART] ^= 1;
  xnHNoteSettled(h, tw[3].handle);
  t = step(h, 1);
  CHECK(t.probes == 1 && t.h3 == 1 && t.agree == 3, "H3: probes %llu h3 %llu agree %llu", (unsigned long long)t.probes,
        (unsigned long long)t.h3, (unsigned long long)t.agree);
  // The re-probe (first, the only twin slot): the same counter and still wrong -> confirmed H3.
  t = step(h, 2);
  CHECK(t.probes == 2 && t.conf_h3 == 1, "confirm H3: probes %llu conf_h3 %llu", (unsigned long long)t.probes,
        (unsigned long long)t.conf_h3);
  xnHDestroy(h);

  // 6. The round robin: one twin a frame visits every twin in NT frames.
  reset();
  h = make(1, 1u << 30, 64u << 20);
  for (uint64_t f = 1; f <= NT; f++) t = step(h, f);
  CHECK(t.probes == NT && t.parts == 4 * NT, "round robin: probes %llu parts %llu", (unsigned long long)t.probes, (unsigned long long)t.parts);
  xnHDestroy(h);

  // 7. The budget: 2 parts a frame -> each probe takes the twin's first 2 claimed parts; 0 parts fit -> skip_budget.
  reset();
  h = make(NT, 2 * PART, 64u << 20);
  t = step(h, 1);
  CHECK(t.parts == 2 && t.bytes == 2 * PART, "budget: parts %llu bytes %llu", (unsigned long long)t.parts, (unsigned long long)t.bytes);
  xnHDestroy(h);
  reset();
  h = make(NT, PART / 2, 64u << 20);
  t = step(h, 1);
  CHECK(t.probes == 0 && t.skip_budget >= 1, "budget: skip %llu", (unsigned long long)t.skip_budget);
  xnHDestroy(h);

  // 8. The ring: too small for any probe -> one skip_ring (the frame's sampling stops at the first full ring).
  reset();
  h = make(1, 1u << 30, 16384);
  t = step(h, 1);
  CHECK(t.probes == 0 && t.skip_ring == 1, "ring: probes %llu skip_ring %llu", (unsigned long long)t.probes, (unsigned long long)t.skip_ring);
  xnHDestroy(h);

  // 9. Seeds: handle-exact matching; an unrelated handle on the same VA must not count as sampled.
  xnHSeedConfigure("wb:1");
  reset();
  CHECK(!xnHSeedDrop(XN_H_SEED_UP, tw[0].handle, 0, 1), "an upload is not seeded by wb:N");
  CHECK(xnHSeedDrop(XN_H_SEED_WB, tw[0].handle, tw[0].va + PART, PART), "wb:1 drops a write-back");
  // A second seed on another handle (tw[1].handle) whose VA overlaps tw[0]'s: probing tw[0] must not sample tw[1]'s seed.
  CHECK(xnHSeedDrop(XN_H_SEED_WB, tw[1].handle, tw[0].va + PART, PART), "wb:1 drops on other handle same VA");
  h = make(1, 1u << 30, 64u << 20);
  tw[0].twin[PART + 1] ^= 1;   // the dropped write-back: the twin holds bytes guest never got
  xnHNoteSettledRange(h, tw[0].handle, tw[0].va + PART, tw[0].va + 2 * PART);
  t = step(h, 1);
  CHECK(t.h3 == 1 && t.seeded_hits == 1, "seed: h3 %llu seeded %llu", (unsigned long long)t.h3, (unsigned long long)t.seeded_hits);
  uint32_t sd = 0, ss = 0, snz = 0, sc = 0, scf = 0;
  xnHSeedStatsEx(&sd, &ss, &snz, &sc, &scf);
  CHECK(sd == 2 && ss == 1 && snz == 1 && sc == 1, "handle-exact seed stats: dropped %u sampled %u snz %u caught %u", sd, ss, snz, sc);
  // The probe in the lane of queue 2 catches it at once (confirmed without waiting a frame).
  tw[2].twin[2 * PART + 3] ^= 0x55;
  CHECK(xnHSeedDrop(XN_H_SEED_WB, tw[2].handle, tw[2].va + 2 * PART, PART), "wb:1 drops on tw[2]");
  xnHFrame(h, 2); // reset per-frame budget
  xnHDrain(h);
  xnHProbeInLane(h, 2, tw[2].handle, XN_H_CLS_USE, tw[2].va + 2 * PART, tw[2].va + 3 * PART);
  xnHDrain(h);
  xnHTotalsGet(h, &t);
  xnHSeedStatsEx(&sd, &ss, &snz, &sc, &scf);
  CHECK(g_last_probe_queue == 2 && t.inlane_probes >= 1 && t.inlane_viol == 1, "inlane: q %u probes %llu viol %llu", g_last_probe_queue,
        (unsigned long long)t.inlane_probes, (unsigned long long)t.inlane_viol);
  CHECK(sd == 3 && ss == 2 && sc == 2 && scf >= 1, "inlane seed: sd %u ss %u sc %u scf %u", sd, ss, sc, scf);
  xnHDestroy(h);

  // 10. Gone: an unknown candidate is skipped quietly.
  reset();
  h = make(1, 1u << 30, 64u << 20);
  for (int k = 0; k < NT; k++) for (int p = 0; p < 4; p++) tw[k].claimed[p] = 0;
  xnHNoteSettled(h, 999);
  t = step(h, 1);
  CHECK(t.probes == 0 && t.parts == 0, "gone: probes %llu", (unsigned long long)t.probes);
  xnHDestroy(h);

  printf("test_h_min: %s (%d failures)\n", fails ? "FAIL" : "pass", fails);
  return fails ? 1 : 0;
}
