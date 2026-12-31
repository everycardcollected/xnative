// The page insert without a lock (xnRpMark = the MSL g_rp_set protocol: relaxed load,
// CAS 0 -> key, append on win, four probes, else the 64 KiB coarse bit) under 16 threads x 10^6 inserts, then the drain.
// (no args) invariants: every inserted page is drained (none lost), drained once, any extra page only inside a coarse
// 64 KiB page that holds an inserted page; the coarse fallback is used iff four probes or the list were
// really exhausted; the set is all zero after the drain (ring reuse).
// The SIMD-group vote (g_rp_vote) emulated over random divergent/partial/helper groups loses no
// written page (helper side effects discarded or landing); prints the inserts per group (dedup ratio).
// 20 snapshots (xnRpSnapshotSlot) under 8 concurrent writers each hold every completed page.
// --neg a plain store instead of the CAS, a winner that skips the append, a clear that misses a key, and three
// vote faults (non-first pages dropped, lane-0 broadcast+insert while lane 0 is inactive, a helper leader):
// each must fail; prints "rawpages_stress --neg: all 6/6 planted faults caught", exit 1.
#include "xn_rawpages.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { THREADS = 16, PER = 1000000, HOT = 2000, OWN = 6000 };
static uint32_t *g_slot;
static int g_fault;
static _Atomic int g_go;

typedef struct { int id; uint32_t base; uint64_t rng; } Arg;
static uint32_t rnd(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return (uint32_t)(*s >> 16); }
// Keys: 80% from a hot set every thread shares (contention on the same keys and slots), 20% from the thread's own range.
static uint32_t key_of(Arg *a) { uint32_t r = rnd(&a->rng), v = rnd(&a->rng); return r % 5u ? 7u * (v % HOT) : a->base + v % OWN; }
static void *worker(void *p) {
  Arg *a = p;
  while (!atomic_load(&g_go)) {}
  for (int k = 0; k < PER; k++) xnRpMarkFault(g_slot, 0, key_of(a), g_fault);
  return NULL;
}

static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); g_bad++; } } while (0)

static int all_zero(const uint32_t *s) { for (size_t k = 0; k < XN_RP_SLOT_WORDS; k++) if (s[k]) return 0; return 1; }

// One concurrent round; returns the number of invariant failures. neg 3: the drain "misses" one key (restored after).
static int round_once(int neg) {
  int before = g_bad;
  if (neg) memset(g_slot, 0, XN_RP_SLOT_BYTES);  // positive rounds reuse the slot the previous drain left (all zero)
  g_fault = neg == 1 ? 1 : neg == 2 ? 2 : 0;
  pthread_t th[THREADS];
  Arg args[THREADS];
  atomic_store(&g_go, 0);
  for (int t = 0; t < THREADS; t++) {
    args[t] = (Arg){t, 1000000u + (uint32_t)t * 100000u, 0x9e3779b97f4a7c15ull * (uint64_t)(t + 1)};
    pthread_create(&th[t], NULL, worker, &args[t]);
  }
  atomic_store(&g_go, 1);
  for (int t = 0; t < THREADS; t++) pthread_join(th[t], NULL);
  // the expected set: replay every thread's key stream (deterministic per thread)
  uint8_t *want = calloc(XN_RP_PAGES / 8 + 1, 1);
  uint32_t nwant = 0;
  for (int t = 0; t < THREADS; t++) {
    Arg a = {t, 1000000u + (uint32_t)t * 100000u, 0x9e3779b97f4a7c15ull * (uint64_t)(t + 1)};
    for (int k = 0; k < PER; k++) { uint32_t p = key_of(&a); if (!(want[p >> 3] >> (p & 7) & 1)) { want[p >> 3] |= (uint8_t)(1u << (p & 7)); nwant++; } }
  }
  uint32_t *b = g_slot + XN_RP_HDR_WORDS;
  const uint32_t nco = b[1], cnt = b[0];
  // the list itself: each listed table index (and so each page) exactly once (a racing plain store appends twice)
  {
    uint8_t *seen = calloc(XN_RP_CAP, 1);
    uint32_t dupi = 0, n = cnt < XN_RP_LIST ? cnt : XN_RP_LIST;
    for (uint32_t k = 0; k < n; k++) { uint32_t i = b[2 + XN_RP_CAP + k] & (XN_RP_CAP - 1u); dupi += seen[i]; seen[i] = 1; }
    free(seen);
    CHECK(!dupi, "%u table indices listed twice (a page drained more than once from the list)", dupi);
  }
  uint32_t saved_i = 0, saved_key = 0;
  if (neg == 3 && cnt) { saved_i = b[2 + XN_RP_CAP + 0]; saved_key = b[2 + saved_i]; }
  XnRpRun *runs = malloc(XN_RP_MAX_RUNS * sizeof *runs);
  XnRpDrain d;
  xnRpDrainSlot(g_slot, runs, XN_RP_MAX_RUNS, &d);
  if (neg == 3 && saved_key) b[2 + saved_i] = saved_key;  // a clear that missed this key: stale for the next ticket
  uint8_t *got = calloc(XN_RP_PAGES / 8 + 1, 1);
  uint32_t ngot = 0, dup = 0, extra = 0;
  const uint32_t page0 = (uint32_t)(XN_RP_BASE >> XN_RP_PAGE_SHIFT);
  for (uint32_t r = 0; r < d.nruns; r++)
    for (uint32_t k = 0; k < (runs[r].pages & ~XN_RP_RUN_W); k++) {
      uint32_t p = runs[r].page - page0 + k;
      if (got[p >> 3] >> (p & 7) & 1) dup++;
      got[p >> 3] |= (uint8_t)(1u << (p & 7));
      ngot++;
      if (!(want[p >> 3] >> (p & 7) & 1)) extra++;
    }
  uint32_t lost = 0, bad_extra = 0;
  for (uint32_t p = 0; p < XN_RP_PAGES; p++) {
    const int w_ = want[p >> 3] >> (p & 7) & 1, g_ = got[p >> 3] >> (p & 7) & 1;
    if (w_ && !g_) lost++;
    if (g_ && !w_) {  // must lie in a 64 KiB coarse page holding an inserted page
      int ok = 0;
      for (uint32_t k = p & ~15u; k < (p & ~15u) + 16u; k++) ok |= want[k >> 3] >> (k & 7) & 1;
      bad_extra += !ok;
    }
  }
  CHECK(!lost && !dup && !bad_extra, "drained %u pages for %u inserted: lost %u, duplicate %u, extra outside coarse pages %u (extra %u)", ngot, nwant, lost, dup, bad_extra, extra);
  CHECK((nco != 0) == (d.coarse != 0) && (extra == 0 || d.coarse != 0), "coarse fallbacks %u, coarse pages drained %u, extra %u", nco, d.coarse, extra);
  CHECK(cnt + nco >= nwant && cnt <= nwant, "listed %u + fallbacks %u for %u distinct pages", cnt, nco, nwant);
  CHECK(all_zero(g_slot), "slot not all zero after the drain (a stale key for the next ticket)");
  if (!neg) printf("  %d threads x %d inserts: %u distinct pages (load %.2f), listed %u, coarse fallbacks %u (%u coarse pages), drained %u in %u runs\n", THREADS, PER, nwant, (double)nwant / XN_RP_CAP, cnt, nco, d.coarse, ngot, d.nruns);
  free(want); free(got); free(runs);
  return g_bad - before;
}

// Fallback iff exhausted: (a) one more distinct page than the list holds; (b) a fifth key on one home index.
static void overflow_checks(void) {
  memset(g_slot, 0, XN_RP_SLOT_BYTES);
  uint8_t *used = calloc(XN_RP_CAP, 1);
  uint32_t extra_key = 0;
  for (uint32_t p = 0, n = 0; n <= XN_RP_LIST && p < XN_RP_PAGES; p++) {
    uint32_t h = ((p + 1u) * 0x9E3779B1u) >> 14;
    if (used[h]) continue;
    used[h] = 1;
    if (n++ < XN_RP_LIST) xnRpMark(g_slot, 1, p); else extra_key = p;
  }
  free(used);
  uint32_t *w = g_slot + XN_RP_HDR_WORDS + XN_RP_SET_WORDS;
  CHECK(!w[1], "fallback at exactly %u listed pages", XN_RP_LIST);
  xnRpMark(g_slot, 1, extra_key);
  CHECK(w[1] == 1u, "no fallback at %u + 1 pages", XN_RP_LIST);
  XnRpRun *runs = malloc(XN_RP_MAX_RUNS * sizeof *runs);
  XnRpDrain d;
  xnRpDrainSlot(g_slot, runs, XN_RP_MAX_RUNS, &d);
  CHECK((d.overflow & 2) && d.coarse == 1, "list full: overflow %u coarse %u pages %u", d.overflow, d.coarse, d.npages_w);
  CHECK(all_zero(g_slot), "list full: slot not zero after the drain");
  uint32_t home = (1u * 0x9E3779B1u) >> 14, n = 0;
  for (uint32_t p = 0; n < XN_RP_PROBES + 1u && p < XN_RP_PAGES; p++)
    if ((((p + 1u) * 0x9E3779B1u) >> 14) == home) {
      xnRpMark(g_slot, 0, p);
      n++;
      if (n == XN_RP_PROBES) CHECK(!g_slot[XN_RP_HDR_WORDS + 1], "fallback before the probes were used up");
    }
  CHECK(n == XN_RP_PROBES + 1u && g_slot[XN_RP_HDR_WORDS + 1] == 1u, "no fallback for a fifth key on one home (%u keys)", n);
  xnRpDrainSlot(g_slot, runs, XN_RP_MAX_RUNS, &d);
  CHECK(d.coarse == 1 && d.npages_r >= XN_RP_PROBES + 1u && !d.trunc && all_zero(g_slot), "probe fallback: coarse %u pages %u trunc %u", d.coarse, d.npages_r, d.trunc);
  free(runs);
}

// SIMD-group emulation of the MSL vote (rawpages.c g_rp_vote / g_rp_mark_at)
// A group is 32 lanes with an active mask (divergence, partial groups), a helper mask (fragment helper threads) and a
// per-lane access (page of its first and last byte). Every lane, active or not, holds a register value, so a broadcast
// from an inactive lane sees a stale page (as on the GPU, where it is undefined). The emulation follows the MSL:
//   g_rp_mark_at: vote(p0) with every active lane; vote(p1) with the active lanes whose p1 != p0.
//   g_rp_vote: helpers (RP_HP) insert their own page; the rest: l = page of the first ACTIVE lane; lanes with page == l
//   leave and the first active lane of that branch inserts l; a second round; every lane left inserts its own page.
// Faults (--neg): 1 drops the non-first pages (no second round, no fallback); 2 broadcasts from lane 0 and lets lane 0
// insert (wrong when lane 0 is inactive); 3 lets helper threads vote and lead (their inserts discarded); 4
// the leader inserts its own 256 B block bits instead of the OR over its branch (simd_or).
// What is checked is 256 B blocks: every block a store writes must be in its page's drained mask (or the
// page reported whole); a masked page may report no block that no store wrote.
// The helper model: g_hdiscard 1 = Metal discards helper side effects (their inserts AND stores vanish), 0 = they land.
enum { SG = 32, SIMD_DOMAIN = 1u << 20, SIMD_HOT = 50000, SIMD_GROUPS = 60000 };  // HOT: pages stay in the hash (list 131,072)
static int g_vfault, g_hdiscard;
typedef struct { uint64_t lanes, inserts, groups; } VStat;
static void v_ins(uint32_t *slot, int set, uint32_t pg, uint32_t bits, int helper, VStat *st) {
  st->inserts++;
  if (helper && g_hdiscard) return;
  xnRpMarkBits(slot, set, pg, bits);  // ignores pg >= XN_RP_PAGES (UINT32_MAX: not in the aperture)
}
// The MSL g_rp_bits: 256 B blocks [a >> 8, z >> 8] of a page.
static uint32_t v_bits(uint32_t a, uint32_t z) { return (0xffffu >> (15u - (z >> 8))) & (0xffffu << (a >> 8)) & 0xffffu; }
static void v_vote(uint32_t *slot, int set, const uint32_t pg[SG], const uint32_t bits[SG], uint32_t active, uint32_t helper, VStat *st) {
  uint32_t s = active;
  if (g_vfault != 3) {  // helpers never vote: each inserts its own page
    for (uint32_t m = active & helper; m; m &= m - 1u) v_ins(slot, set, pg[__builtin_ctz(m)], bits[__builtin_ctz(m)], 1, st);
    s &= ~helper;
  }
  for (int round = 0; round < 2 && s; round++) {
    const uint32_t l = g_vfault == 2 ? pg[0] : pg[__builtin_ctz(s)];  // simd_broadcast_first: the first active lane
    uint32_t e = 0, or_ = 0;
    for (uint32_t m = s; m; m &= m - 1u) if (pg[__builtin_ctz(m)] == l) { e |= 1u << __builtin_ctz(m); or_ |= bits[__builtin_ctz(m)]; }
    if (e) {
      const uint32_t mb = g_vfault == 4 ? bits[__builtin_ctz(e)] : or_;  // simd_or over the branch
      if (g_vfault == 2) { if (e & 1u) v_ins(slot, set, l, mb, (helper & 1u) != 0, st); }
      else v_ins(slot, set, l, mb, (helper >> __builtin_ctz(e) & 1u) != 0, st);  // simd_is_first() inside the branch
    }
    s &= ~e;
    if (g_vfault == 1) return;  // fault: the lanes that did not match the first page are dropped
  }
  for (uint32_t m = s; m; m &= m - 1u) v_ins(slot, set, pg[__builtin_ctz(m)], bits[__builtin_ctz(m)], (helper >> __builtin_ctz(m) & 1u) != 0, st);
}
// Written 256 B blocks: bit (page * 16 + block) of a SIMD_DOMAIN * 16-bit bitmap.
static void want_blocks(uint8_t *want, uint32_t pg, uint32_t bits) {
  if (pg == UINT32_MAX) return;
  for (uint32_t k = 0; k < 16u; k++) if (bits >> k & 1u) { const uint32_t x = pg * 16u + k; want[x >> 3] |= (uint8_t)(1u << (x & 7)); }
}
static uint32_t v_page(uint64_t va) { return va >> 12 < SIMD_DOMAIN ? (uint32_t)(va >> 12) : UINT32_MAX; }
// One random group: an access pattern, then the two votes. Expected blocks go into `want` (blocks a store really writes).
static void v_group(uint32_t *slot, uint64_t *rng, uint8_t *want, VStat *st) {
  uint64_t va[SG];
  static const uint32_t spans[] = {4, 16, 1, 2, 772};  // dword, dwordx4, byte, short, swizzled dwordx4 (3 * 256 + 4)
  uint32_t span = spans[rnd(rng) % 5u], kind = rnd(rng) % 6u;
  const uint64_t base = (uint64_t)(rnd(rng) % SIMD_HOT) << 12 | (rnd(rng) & 0xffcu);
  static const uint32_t strides[] = {4, 8, 16, 64, 128, 256, 4096, 8192};
  const uint32_t stride = strides[rnd(rng) % 8u];
  for (int i = 0; i < SG; i++) {
    switch (kind) {
      case 0: case 1: va[i] = base + (uint64_t)i * stride; break;                              // coalesced
      case 2: va[i] = base + (uint64_t)(rnd(rng) % 4u) * 4096u + (rnd(rng) & 0xffcu); break;  // 4 pages, interleaved
      case 3: va[i] = base + (uint64_t)(i & 1) * 4096u * 7u + (uint64_t)i * 4u; break;         // two pages alternating
      case 4: va[i] = (uint64_t)(rnd(rng) % SIMD_HOT) << 12 | (rnd(rng) & 0xffcu); break;      // scattered
      default: va[i] = (rnd(rng) % 8u) ? base + (uint64_t)i * stride : ((uint64_t)SIMD_DOMAIN + 7u) << 12; break;  // some outside
    }
    if (kind != 5 && (i & 3) == 3 && !(rnd(rng) % 3u)) va[i] = base + 4090u;  // a span crossing a page boundary
  }
  uint32_t active;
  switch (rnd(rng) % 5u) {
    case 0: active = ~0u; break;
    case 1: active = (1u << (1u + rnd(rng) % 31u)) - 1u; break;  // a partial group (the grid's last group)
    case 2: active = 1u << (rnd(rng) % 32u); break;              // one lane
    default: active = rnd(rng) | rnd(rng) << 16; if (!active) active = 2u; break;  // divergent
  }
  const uint32_t helper = (rnd(rng) % 3u) ? 0u : (rnd(rng) | rnd(rng) << 16) & ~0x11111111u;  // quads keep a live lane
  uint32_t p0[SG], p1[SG], b0[SG], b1[SG], cross = 0;
  for (int i = 0; i < SG; i++) {  // as g_rp_mark_at
    p0[i] = v_page(va[i]);
    p1[i] = v_page(va[i] + span - 1u);
    const uint32_t a = (uint32_t)va[i] & 4095u, z = (uint32_t)(va[i] + span - 1u) & 4095u;
    b0[i] = v_bits(a, p1[i] != p0[i] ? 4095u : z);
    b1[i] = v_bits(0u, z);
    if (p1[i] != p0[i]) cross |= 1u << i;
    if (!((active >> i) & 1u) || (((helper >> i) & 1u) && g_hdiscard)) continue;  // a discarded helper's store never lands
    want_blocks(want, p0[i], b0[i]);
    if (p1[i] != p0[i]) want_blocks(want, p1[i], b1[i]);
  }
  st->lanes += (uint64_t)__builtin_popcount(active);
  st->groups++;
  v_vote(slot, 1, p0, b0, active, helper, st);
  if (active & cross) v_vote(slot, 1, p1, b1, active & cross, helper, st);
}
typedef struct { int id; uint64_t rng; uint8_t *want; VStat st; } VArg;
static void *v_worker(void *p) {
  VArg *a = p;
  while (!atomic_load(&g_go)) {}
  for (int k = 0; k < SIMD_GROUPS; k++) v_group(g_slot, &a->rng, a->want, &a->st);
  return NULL;
}
// One concurrent round (threads = THREADS, or 1 for --neg); returns lost pages (pages written, not drained).
static uint32_t simd_round(int threads, int quiet) {
  memset(g_slot, 0, XN_RP_SLOT_BYTES);
  pthread_t th[THREADS];
  VArg a[THREADS];
  atomic_store(&g_go, 0);
  for (int t = 0; t < threads; t++) {
    a[t] = (VArg){t, 0x2545F4914F6CDD1Dull * (uint64_t)(t + 7), calloc(SIMD_DOMAIN * 2u, 1), {0, 0, 0}};
    pthread_create(&th[t], NULL, v_worker, &a[t]);
  }
  atomic_store(&g_go, 1);
  VStat st = {0, 0, 0};
  uint8_t *want = calloc(SIMD_DOMAIN * 2u, 1);  // blocks
  for (int t = 0; t < threads; t++) {
    pthread_join(th[t], NULL);
    for (uint32_t k = 0; k < SIMD_DOMAIN * 2u; k++) want[k] |= a[t].want[k];
    st.lanes += a[t].st.lanes, st.inserts += a[t].st.inserts, st.groups += a[t].st.groups;
    free(a[t].want);
  }
  XnRpRun *runs = malloc(XN_RP_MAX_RUNS * sizeof *runs);
  XnRpMask *masks = malloc(XN_RP_MAX_MASKS * sizeof *masks);
  XnRpDrain d;
  xnRpDrainSlotM(g_slot, runs, XN_RP_MAX_RUNS, masks, XN_RP_MAX_MASKS, &d);
  // reported blocks: every W page whole, then each listed page narrowed to its mask
  uint8_t *got = calloc(SIMD_DOMAIN * 2u, 1), *masked = calloc(SIMD_DOMAIN / 8, 1);
  const uint32_t page0 = (uint32_t)(XN_RP_BASE >> XN_RP_PAGE_SHIFT);
  for (uint32_t r = 0; r < d.nruns; r++)
    for (uint32_t k = 0; k < (runs[r].pages & ~XN_RP_RUN_W); k++) { uint32_t p = runs[r].page - page0 + k; if (p < SIMD_DOMAIN) { got[p * 2u] = 0xff; got[p * 2u + 1u] = 0xff; } }
  uint32_t mask_not_w = 0;
  for (uint32_t k = 0; k < d.nmasks; k++) {
    const uint32_t p = masks[k].page - page0;
    if (p >= SIMD_DOMAIN || got[p * 2u] != 0xff || got[p * 2u + 1u] != 0xff) { mask_not_w++; continue; }
    got[p * 2u] = (uint8_t)masks[k].mask; got[p * 2u + 1u] = (uint8_t)(masks[k].mask >> 8);
    masked[p >> 3] |= (uint8_t)(1u << (p & 7));
  }
  uint64_t lost = 0, nwant = 0, extra_masked = 0, extra_whole = 0;
  for (uint32_t x = 0; x < SIMD_DOMAIN * 16u; x++) {
    const int w_ = want[x >> 3] >> (x & 7) & 1, g_ = got[x >> 3] >> (x & 7) & 1;
    nwant += (uint32_t)w_;
    if (w_ && !g_) lost++;
    if (g_ && !w_) { const uint32_t p = x >> 4; if (masked[p >> 3] >> (p & 7) & 1) extra_masked++; else extra_whole++; }
  }
  if (!quiet) {
    CHECK(!lost && !d.trunc && !extra_masked && !mask_not_w && !d.masks_dropped,
          "SIMD vote (helpers %s): %llu of %llu written blocks lost, %llu unwritten blocks in masks, %u masks off the W set, trunc %u, masks dropped %u",
          g_hdiscard ? "discarded" : "land", (unsigned long long)lost, (unsigned long long)nwant, (unsigned long long)extra_masked, mask_not_w, d.trunc, d.masks_dropped);
    CHECK(all_zero(g_slot), "SIMD vote: slot not all zero after the drain");
    printf("  SIMD vote, %d threads x %d groups (helpers %s): %llu written 256 B blocks, lost %llu; %u partial pages masked (exact), %llu unwritten blocks on whole pages; %llu lane marks -> %llu inserts (%.2f per group)\n",
           threads, SIMD_GROUPS, g_hdiscard ? "discarded" : "land", (unsigned long long)nwant, (unsigned long long)lost, d.nmasks,
           (unsigned long long)extra_whole, (unsigned long long)st.lanes, (unsigned long long)st.inserts, (double)st.inserts / (double)st.groups);
  }
  free(want); free(got); free(masked); free(runs); free(masks);
  return (uint32_t)(lost ? lost : 0);
}
// The dedup ratio for fixed patterns: one full group, 32 lanes, store of `span` bytes at base + lane * stride.
static void simd_ratio(void) {
  static const uint32_t strides[] = {4, 16, 64, 128, 256, 4096};
  printf("  inserts per full group (vs 32 lanes before), coalesced 16 B store at 64 random bases:");
  for (int s = 0; s < 6; s++) {
    VStat st = {0, 0, 0};
    uint64_t rng = 99;
    memset(g_slot, 0, XN_RP_SLOT_BYTES);
    for (int b = 0; b < 64; b++) {
      uint32_t p0[SG], p1[SG], full[SG], cross = 0;
      const uint64_t base = (uint64_t)(rnd(&rng) % 4096u) << 12 | (rnd(&rng) & 0xff0u);
      for (int i = 0; i < SG; i++) {
        p0[i] = v_page(base + (uint64_t)i * strides[s]);
        p1[i] = v_page(base + (uint64_t)i * strides[s] + 15u);
        full[i] = 0xffffu;
        if (p1[i] != p0[i]) cross |= 1u << i;
      }
      st.groups++;
      v_vote(g_slot, 1, p0, full, ~0u, 0u, &st);
      if (cross) v_vote(g_slot, 1, p1, full, cross, 0u, &st);
    }
    printf(" stride %u: %.2f", strides[s], (double)st.inserts / (double)st.groups);
  }
  printf("\n");
  XnRpRun *runs = malloc(XN_RP_MAX_RUNS * sizeof *runs);
  XnRpDrain d;
  xnRpDrainSlot(g_slot, runs, XN_RP_MAX_RUNS, &d);
  free(runs);
}

// The twin question against byte truth. 300 random groups (the v_vote emulation, spans 1..772 B) write
// pages 0..1023 of a fresh slot while a byte bitmap records every byte stored; then 20,000 random twins are judged by the
// consumer rule (twin_hit below): a twin whose start or end is not 256 B-aligned is judged at
// page granularity (fail closed, counted), an aligned one by 256 B blocks. Never a miss; aligned twins: no false hit
// either (blocks are exact for them); the false hits of page granularity are counted (what the masks remove).
enum { TP_PAGES = 1024 };
static uint8_t *g_bytes;  // TP_PAGES * 4096 bits
static int twin_hit(uint64_t start, uint64_t len, const uint8_t *blocks, const uint8_t *pages, uint32_t *unaligned) {
  const int al = !((start | len) & 255u);
  if (!al) (*unaligned)++;
  for (uint64_t x = start; x < start + len;) {
    const uint64_t pg = x >> 12;
    if (!al) { if (pages[pg >> 3] >> (pg & 7) & 1) return 1; x = (pg + 1) << 12; continue; }
    const uint64_t blk = x >> 8;
    if (blocks[blk >> 3] >> (blk & 7) & 1) return 1;
    x = (blk + 1) << 8;
  }
  return 0;
}
static int truth_hit(uint64_t start, uint64_t len) {
  for (uint64_t x = start; x < start + len; x++) if (g_bytes[x >> 3] >> (x & 7) & 1) return 1;
  return 0;
}
static void twin_precision(void) {
  memset(g_slot, 0, XN_RP_SLOT_BYTES);
  g_bytes = calloc(TP_PAGES * 4096u / 8u, 1);
  uint8_t *blocks = calloc(TP_PAGES * 16u / 8u, 1), *pages = calloc(TP_PAGES / 8u, 1);
  uint64_t r = 77;
  VStat st = {0, 0, 0};
  static const uint32_t spans[] = {4, 16, 1, 2, 772};
  for (int g = 0; g < 300; g++) {  // sparse: most pages partly written, many untouched
    uint64_t va[SG];
    const uint32_t span = spans[rnd(&r) % 5u], scattered = rnd(&r) % 4u == 0, stride = 4u << (rnd(&r) % 6u);
    const uint64_t base = (uint64_t)(rnd(&r) % (TP_PAGES - 2u)) << 12 | (rnd(&r) & 0xfffu);
    for (int i = 0; i < SG; i++) va[i] = scattered ? ((uint64_t)(rnd(&r) % (TP_PAGES - 1u)) << 12 | (rnd(&r) & 0xfffu)) : base + (uint64_t)i * stride;
    const uint32_t active = (rnd(&r) % 3u) ? ~0u : (rnd(&r) | 1u);
    uint32_t p0[SG], p1[SG], b0[SG], b1[SG], cross = 0;
    for (int i = 0; i < SG; i++) {
      if (va[i] + span > (uint64_t)TP_PAGES << 12) va[i] = 0;
      p0[i] = (uint32_t)(va[i] >> 12); p1[i] = (uint32_t)((va[i] + span - 1u) >> 12);
      const uint32_t a = (uint32_t)va[i] & 4095u, z = (uint32_t)(va[i] + span - 1u) & 4095u;
      b0[i] = v_bits(a, p1[i] != p0[i] ? 4095u : z); b1[i] = v_bits(0u, z);
      if (p1[i] != p0[i]) cross |= 1u << i;
      if (active >> i & 1u) for (uint64_t x = va[i]; x < va[i] + span; x++) g_bytes[x >> 3] |= (uint8_t)(1u << (x & 7));
    }
    v_vote(g_slot, 1, p0, b0, active, 0u, &st);
    if (active & cross) v_vote(g_slot, 1, p1, b1, active & cross, 0u, &st);
  }
  XnRpRun *runs = malloc(XN_RP_MAX_RUNS * sizeof *runs);
  XnRpMask *masks = malloc(XN_RP_MAX_MASKS * sizeof *masks);
  XnRpDrain d;
  xnRpDrainSlotM(g_slot, runs, XN_RP_MAX_RUNS, masks, XN_RP_MAX_MASKS, &d);
  const uint32_t page0 = (uint32_t)(XN_RP_BASE >> XN_RP_PAGE_SHIFT);
  for (uint32_t k = 0; k < d.nruns; k++)
    for (uint32_t q = 0; q < (runs[k].pages & ~XN_RP_RUN_W); q++) {
      const uint32_t pg = runs[k].page - page0 + q;
      pages[pg >> 3] |= (uint8_t)(1u << (pg & 7)); blocks[pg * 2u] = 0xff; blocks[pg * 2u + 1u] = 0xff;
    }
  for (uint32_t k = 0; k < d.nmasks; k++) { const uint32_t pg = masks[k].page - page0; blocks[pg * 2u] = (uint8_t)masks[k].mask; blocks[pg * 2u + 1u] = (uint8_t)(masks[k].mask >> 8); }
  uint32_t miss = 0, fh_al = 0, fh_page_al = 0, fh_un = 0, n_al = 0, n_un = 0, unal = 0, dummy = 0;
  for (int t = 0; t < 20000; t++) {
    const int al = t & 1;
    const uint64_t len = al ? 256u * (1u + rnd(&r) % 64u) : 16u * (1u + rnd(&r) % 1024u);
    uint64_t start = (uint64_t)(rnd(&r) % (TP_PAGES - 8u)) << 12 | (al ? (rnd(&r) & 0xf00u) : (rnd(&r) & 0xff0u));
    if (!al && !((start | len) & 255u)) start += 16u;  // keep it unaligned
    const int tr = truth_hit(start, len), hr = twin_hit(start, len, blocks, pages, &unal);
    const int hp = twin_hit(start | 0x1u, len, blocks, pages, &dummy);  // page granularity for comparison (unaligned path)
    miss += tr && !hr;
    if (al) { n_al++; fh_al += hr && !tr; fh_page_al += hp && !tr; }
    else { n_un++; fh_un += hr && !tr; }
  }
  // the lead's case: an unaligned twin [0x180, 0x380) of page 5 and a neighbour write [0x100, 0x110) of the same page
  memset(g_slot, 0, XN_RP_SLOT_BYTES);
  xnRpMarkBits(g_slot, 1, 5u, v_bits(0x100u, 0x10fu));
  xnRpDrainSlotM(g_slot, runs, XN_RP_MAX_RUNS, masks, XN_RP_MAX_MASKS, &d);
  memset(blocks, 0, TP_PAGES * 2u); memset(pages, 0, TP_PAGES / 8u);
  pages[0] |= 1u << 5; blocks[10] = (uint8_t)masks[0].mask; blocks[11] = (uint8_t)(masks[0].mask >> 8);
  uint32_t un2 = 0;
  const int lead_case = d.nmasks == 1 && masks[0].mask == 0x2u && twin_hit(5u * 4096u + 0x180u, 0x200u, blocks, pages, &un2) && un2 == 1;
  const int aligned_case = !twin_hit(5u * 4096u + 0x200u, 0x200u, blocks, pages, &un2);  // aligned twin [0x200, 0x400): no hit
  CHECK(!miss && !fh_al && lead_case && aligned_case,
        "twin rule: %u misses, %u false hits on 256 B-aligned twins; unaligned twin with a neighbour write in its partial block %s; aligned neighbour %s",
        miss, fh_al, lead_case ? "a hit" : "NOT a hit", aligned_case ? "no hit" : "a hit");
  printf("  twin rule vs byte truth: %u aligned twins: 0 misses, %u false hits by 256 B blocks vs %u at 4 KiB pages; %u unaligned twins (page granularity, counted %u): 0 misses, %u false hits\n",
         n_al, fh_al, fh_page_al, n_un, unal, fh_un);
  free(g_bytes); free(blocks); free(pages); free(runs); free(masks);
}

// XnRpSnapshotSlot while other threads keep marking (the overflow slot's non-last users): every page whose
// marks completed before the snapshot is in it, each of 20 snapshots, and the slot is unchanged by them (nothing cleared).
static _Atomic int g_snap_stop;
static void *snap_writer(void *p) {
  uint64_t r = 0x51ull * (uint64_t)(uintptr_t)p + 1u;
  while (!atomic_load(&g_snap_stop)) xnRpMark(g_slot, 1, 200000u + rnd(&r) % 60000u);
  return NULL;
}
static void snapshot_concurrent(void) {
  memset(g_slot, 0, XN_RP_SLOT_BYTES);
  enum { OWN_PAGES = 1000, WRITERS = 8 };
  for (uint32_t k = 0; k < OWN_PAGES; k++) xnRpMark(g_slot, 1, 7u * k);  // this ticket's marks: complete
  atomic_store(&g_snap_stop, 0);
  pthread_t th[WRITERS];
  for (int t = 0; t < WRITERS; t++) pthread_create(&th[t], NULL, snap_writer, (void *)(uintptr_t)(t + 1));
  XnRpRun *runs = malloc(XN_RP_MAX_RUNS * sizeof *runs);
  uint32_t missing = 0, cleared = 0;
  for (int k = 0; k < 20; k++) {
    XnRpDrain d;
    xnRpSnapshotSlot(g_slot, runs, XN_RP_MAX_RUNS, &d);
    cleared += (uint32_t)d.cleared_words;
    const uint32_t p0 = (uint32_t)(XN_RP_BASE >> XN_RP_PAGE_SHIFT);
    for (uint32_t q = 0, r = 0; q < OWN_PAGES; q++) {  // own pages ascending; runs sorted
      const uint32_t pg = p0 + 7u * q;
      while (r < d.nruns && runs[r].page + (runs[r].pages & ~XN_RP_RUN_W) <= pg) r++;
      missing += !(r < d.nruns && runs[r].page <= pg && (runs[r].pages & XN_RP_RUN_W));
    }
  }
  atomic_store(&g_snap_stop, 1);
  for (int t = 0; t < WRITERS; t++) pthread_join(th[t], NULL);
  CHECK(!missing && !cleared, "snapshot under %d writers: %u own pages missing over 20 snapshots, %u words cleared", WRITERS, missing, cleared);
  XnRpDrain d;
  xnRpDrainSlot(g_slot, runs, XN_RP_MAX_RUNS, &d);
  CHECK(all_zero(g_slot), "snapshot test: slot not zero after the final drain");
  printf("  snapshot under %d concurrent writers: 20 snapshots, %u own pages each present, nothing cleared; final drain %u W pages\n", WRITERS, OWN_PAGES, d.npages_w);
  free(runs);
}

int main(int argc, char **argv) {
  int neg = argc > 1 && !strcmp(argv[1], "--neg");
  g_slot = calloc(XN_RP_SLOT_WORDS, 4);
  if (!g_slot) return 2;
  if (neg) {
    int caught = 0;
    for (int m = 1; m <= 3; m++) {
      int hit = 0;
      for (int tries = 0; tries < 5 && !hit; tries++) hit = round_once(m) > 0;  // races: a few rounds to show the fault
      printf("  neg %d (%s): %s\n", m, m == 1 ? "plain store, no CAS" : m == 2 ? "win without append" : "clear misses a key", hit ? "caught" : "MISSED");
      caught += hit;
    }
    // The SIMD vote's faults lose written pages (deterministic: one thread)
    static const char *const vn[] = {"", "dedup drops the non-first pages", "broadcast from lane 0, lane 0 inserts (inactive)", "a helper thread leads the vote (discarded)",
                                     "the leader's own block bits, not the OR over its branch"};
    for (int m = 1; m <= 4; m++) {
      g_vfault = m;
      g_hdiscard = m == 3;
      uint32_t lost = simd_round(1, 1);
      printf("  neg %d (%s): %s (%u blocks lost)\n", 3 + m, vn[m], lost ? "caught" : "MISSED", lost);
      caught += lost != 0;
    }
    g_vfault = 0;
    if (caught == 7) { printf("rawpages_stress --neg: ALL 7/7 planted faults caught\n"); return 1; }
    printf("rawpages_stress --neg: only %d/7 caught\n", caught);
    return 0;
  }
  for (int r = 0; r < 2; r++) round_once(0);  // twice: the second round reuses the drained slot
  overflow_checks();
  for (g_hdiscard = 0; g_hdiscard <= 1; g_hdiscard++) simd_round(THREADS, 0);
  simd_ratio();
  snapshot_concurrent();
  twin_precision();
  printf("rawpages_stress: %s\n", g_bad ? "FAIL" : "PASS");
  return g_bad ? 1 : 0;
}
