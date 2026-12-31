// Exercise src/exec/xn_rt.c with a model of the Metal executor.
// Draws must keep their original tree and views until their tickets end, even if a twin is replaced or dropped.
// Check lookups, pool exhaustion, flushes and the exact byte ranges written by each export.
// The --neg run must catch every planted fault and exit with status 1.
#include "gpu_abi.h"
#include "xn_rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
#define FAIL(...) do { g_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } while (0)
static uint64_t g_rng = 0x2545f4914f6cdd1dull;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 11); }
static XnRtTwin ent(uint32_t id, uint64_t va, uint64_t bytes, uint64_t tex) {
  XnRtTwin t; memset(&t, 0, sizeof t); t.id = id, t.va = va, t.end = va + bytes, t.tex = tex; return t;
}

enum { NEG_NONE = 0, NEG_RULE_RTGPU, NEG_STAMP_EARLY, NEG_VIEW_AT_DROP, NEG_STAMP_COMMITTED, NEG_NODE_FREED, NEG_LAST = NEG_NODE_FREED };
#define TW 64u        // twin ids 0..TW-1, each a fixed VA range
#define VIEWS (1u << 20) // view (tex) ids: state 0 unused, 1 live, 2 retiring, 3 freed
#define LATCH 8u      // roots one ticket latches (one per encoded draw that saw a new root)
// What a latched root reaches: every node / leaf / sub with its bytes, every slot's (id, va, end, tex). A ticket reads
// exactly this until it ends.
typedef struct { uint32_t n, cap; size_t bytes, bcap; uint32_t *kind, *idx; size_t *off; uint8_t *data; } Snap;
static uint32_t g_seen[XN_RT_SLOTS], g_seen_gen;  // slots already in the snapshot being taken
static const uint32_t kSz[4] = {2048, 1024, 32, 32};
static uint8_t *pool_item(void *mem, uint32_t k, uint32_t i) {
  static const unsigned long long off[4] = {XN_RT_NODE_OFF, XN_RT_LEAF_OFF, XN_RT_SUB_OFF, XN_RT_ENT_OFF};
  return (uint8_t *)mem + off[k] + (uint64_t)i * (k == 3 ? XN_RT_ENTRY_BYTES : kSz[k]);
}
static void snap_add(Snap *s, void *mem, uint32_t k, uint32_t i) {
  if (k == 3) { if (g_seen[i] == g_seen_gen) return; g_seen[i] = g_seen_gen; }
  if (s->n == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 64;
    s->kind = realloc(s->kind, s->cap * 4), s->idx = realloc(s->idx, s->cap * 4), s->off = realloc(s->off, s->cap * sizeof *s->off);
  }
  if (s->bytes + 2048 > s->bcap) s->bcap = s->bcap ? s->bcap * 2 : 65536, s->data = realloc(s->data, s->bcap);
  uint8_t *d = s->data + s->bytes;
  s->off[s->n] = s->bytes, s->bytes += kSz[k];
  if (k == 3) { const XnRtTwin *t = (const XnRtTwin *)pool_item(mem, 3, i); uint64_t v[4] = {t->id, t->va, t->end, t->tex}; memcpy(d, v, 32); }
  else memcpy(d, pool_item(mem, k, i), kSz[k]);
  s->kind[s->n] = k, s->idx[s->n++] = i;
}
static void snap_take(Snap *s, void *mem, uint32_t root) {
  s->n = 0, s->bytes = 0, g_seen_gen++;
  if (!root) return;
  const uint32_t *R = (const uint32_t *)pool_item(mem, 0, root);
  snap_add(s, mem, 0, root);
  for (uint32_t i0 = 0; i0 < 512; i0++) {
    if (!R[i0]) continue;
    snap_add(s, mem, 0, R[i0]);
    const uint32_t *N = (const uint32_t *)pool_item(mem, 0, R[i0]);
    for (uint32_t i1 = 0; i1 < 512; i1++) {
      if (N[i1] & XN_RT_HUGE) { snap_add(s, mem, 3, N[i1] & XN_RT_SLOT_MASK); continue; }
      if (!N[i1]) continue;
      snap_add(s, mem, 1, N[i1]);
      const uint16_t *L = (const uint16_t *)pool_item(mem, 1, N[i1]);
      for (uint32_t p = 0; p < 512; p++) {
        if (!(L[p] & XN_RT_SHARED)) { if (L[p]) snap_add(s, mem, 3, L[p]); continue; }
        snap_add(s, mem, 2, L[p] & 0x7fffu);
        const uint16_t *B = (const uint16_t *)pool_item(mem, 2, L[p] & 0x7fffu);
        for (uint32_t b = 0; b < 16; b++) if (B[b]) snap_add(s, mem, 3, B[b]);
      }
    }
  }
}
// 0: intact; 1: an item it reaches was written; 2: a slot's view was freed
static int snap_check(const Snap *s, void *mem, const uint8_t *vstate) {
  for (uint32_t k = 0; k < s->n; k++) {
    const uint8_t *d = s->data + s->off[k];
    if (s->kind[k] == 3) {
      const XnRtTwin *t = (const XnRtTwin *)pool_item(mem, 3, s->idx[k]);
      uint64_t v[4] = {t->id, t->va, t->end, t->tex};
      if (memcmp(d, v, 32)) return 1;
      if (vstate[t->tex] == 3) return 2;
    } else if (memcmp(d, pool_item(mem, s->kind[k], s->idx[k]), kSz[s->kind[k]])) return 1;
  }
  return 0;
}
typedef struct { uint64_t ticket, hold; uint32_t nl, roots[LATCH]; Snap snap[LATCH]; } Tk;
typedef struct {
  void *mem; XnRtState *s;
  uint64_t committed, ended, steps;
  Tk tk[66]; uint32_t ntk;          // [0, ntk): committed, not ended, in ticket order; tk[ntk] is the open ticket if `open`
  int open;
  uint8_t vstate[VIEWS]; uint64_t vstamp[VIEWS]; uint64_t next_tex;
  int live[TW];                     // the model: twin id has a live entry
  uint64_t overwrites, freed_reads, superset, r4, lookup_bad, applies, refused, latches;
  int neg;
} Emu;
static uint64_t twin_va(uint32_t id) {
  if (id == 55) return 0x8b00000000ull;  // 256 B right below twin 56, on its first page
  if (id >= 56) return 0x8b00000100ull + (uint64_t)(id - 56) * 0x2000000ull;
  return 0x8a00000000ull + (uint64_t)id * 0x3000 + (id % 3) * 0x100;
}
static uint64_t twin_bytes(uint32_t id) {
  if (id == 55) return 0x100;
  if (id >= 56) return (uint64_t)(id - 55) * 0x280000ull + 0x300;  // 2.5 .. 20 MiB: whole 2 MiB regions, shared edge pages
  return 0x1000 + (uint64_t)(id % 5) * 0x700;
}
static void exec_free(Emu *x) {  // rt_free_ended_locked
  xnRtSetEnded(x->s, x->ended);
  for (uint64_t t = 1; t < x->next_tex; t++)
    if (x->vstate[t] == 2 && x->vstamp[t] <= x->ended) x->vstate[t] = 3;
}
static void exec_after(Emu *x, uint64_t stamp_c) {  // rt_after_apply_locked
  xnRtStamp(x->s, stamp_c);
  for (uint32_t k = 0; k < x->s->ngone; k++) {
    uint64_t t = x->s->gone[k].tex;
    if (x->vstate[t] != 1) continue;
    x->vstate[t] = x->neg == NEG_VIEW_AT_DROP ? 3 : 2, x->vstamp[t] = stamp_c;
  }
}
static uint64_t retire_ticket(const Emu *x) { return x->open ? x->tk[x->ntk].ticket : x->committed; }  // execRetireTicket
static void tk_check(Emu *x, const Tk *t) {
  for (uint32_t i = 0; i < t->nl; i++) {
    int r = snap_check(&t->snap[i], x->mem, x->vstate);
    if (r == 1) { x->overwrites++; return; }
    if (r == 2) { x->freed_reads++; return; }
  }
}
static void latch(Emu *x) {  // a draw is encoded into the open ticket (opened if none): it latches the current root
  if (!x->open) {
    if (x->ntk >= 64) return;
    Tk *t = &x->tk[x->ntk];
    t->ticket = x->committed + 1, t->hold = 0, t->nl = 0, x->open = 1;
  }
  Tk *t = &x->tk[x->ntk];
  const uint32_t root = xnRtRoot(x->s);
  if (t->nl && t->roots[t->nl - 1] == root) return;
  if (t->nl == LATCH) return;
  t->roots[t->nl] = root;
  snap_take(&t->snap[t->nl++], x->mem, root);
  x->latches++;
}
static void commit(Emu *x) {
  if (!x->open) return;
  Tk *t = &x->tk[x->ntk++];
  x->committed = t->ticket, x->open = 0;
  if (rnd() % 64 == 0) t->hold = x->steps + 300 + rnd() % 4000;  // a long ticket: runs over hundreds of applies
}
static void end_one(Emu *x) {
  if (!x->ntk || x->steps < x->tk[0].hold) return;
  tk_check(x, &x->tk[0]);
  x->ended = x->tk[0].ticket;
  Tk done = x->tk[0];
  memmove(&x->tk[0], &x->tk[1], (size_t)(x->ntk - 1 + x->open) * sizeof x->tk[0]);  // the open ticket moves down too
  x->ntk--;
  x->tk[x->ntk + x->open] = done;  // keep its snapshot buffers for reuse
}
static int model_at(const Emu *x, uint64_t va) {  // the live twin id holding va, or -1
  for (uint32_t id = 0; id < TW; id++) if (x->live[id] && va >= twin_va(id) && va < twin_va(id) + twin_bytes(id)) return (int)id;
  return -1;
}
static void check_tree(Emu *x) {  // the published tree against the model (lookups at every twin's edges and at random)
  const uint32_t root = xnRtRoot(x->s);
  for (uint32_t id = 0; id < TW; id++) {
    const uint64_t a = twin_va(id), b = a + twin_bytes(id);
    const uint64_t probe[6] = {a, b - 1, a - 1, b, a + (b - a) / 2, (a & ~0x1fffffull) + 0x200000};
    for (int k = 0; k < 6; k++) {
      int f = xnRtFind(x->s, root, probe[k]), m = model_at(x, probe[k]);
      const XnRtTwin *e = f >= 0 ? xnRtSlotEntry(x->s, (uint32_t)f) : NULL;
      if ((m < 0) != (f < 0) || (e && e->id != (uint32_t)m)) x->lookup_bad++;
    }
  }
  if (x->s->live != 0 && !root) x->lookup_bad++;
}
static void apply(Emu *x) {
  XnRtTwin add[8]; uint32_t nadd = 0, drop[8], ndrop = 0;
  int all = rnd() % 97 == 0;
  if (rnd() % 2) {
    uint32_t want = 1 + rnd() % 6;
    for (uint32_t k = 0; k < want; k++) {
      uint32_t id = rnd() % TW, dup = 0;
      for (uint32_t i = 0; i < nadd; i++) dup |= add[i].id == id;
      if (dup) continue;
      add[nadd++] = ent(id, twin_va(id), twin_bytes(id), x->next_tex++);
    }
  } else {
    for (uint32_t k = 0, want = 1 + rnd() % 4; k < want; k++) drop[ndrop++] = rnd() % TW;
  }
  exec_free(x);
  uint64_t stamp_c = retire_ticket(x);
  if (x->neg == NEG_STAMP_EARLY && rnd() % 2) latch(x);  // a draw encoded between the read and the publish
  char why[96];
  const uint32_t root0 = xnRtRoot(x->s);
  if (!xnRtApply(x->s, add, nadd, drop, ndrop, all, why)) {
    x->refused++;
    if (xnRtRoot(x->s) != root0) FAIL("retire: a refused apply changed the root");
    for (uint32_t i = 0; i < nadd; i++) x->vstate[add[i].tex] = 0;
    return;
  }
  x->applies++;
  if (all) memset(x->live, 0, sizeof x->live);
  for (uint32_t i = 0; i < ndrop; i++) x->live[drop[i]] = 0;
  for (uint32_t i = 0; i < nadd; i++) x->vstate[add[i].tex] = 1, x->live[add[i].id] = 1;
  if (x->neg != NEG_STAMP_EARLY) stamp_c = x->neg == NEG_STAMP_COMMITTED ? x->committed : retire_ticket(x);  // read after the publish
  exec_after(x, stamp_c);
  check_tree(x);
  // superset: every live entry's pages have their bit (a big twin: its 2 first and last pages; all of it every 256
  // applies); R4: the pages of a twin this apply dropped are clear unless a live one covers them (a big twin: its edges
  // and every 61st page)
  const int full = x->applies % 256 == 0;
  for (uint32_t id = 0; id < TW; id++) {
    const uint64_t a = twin_va(id), b = a + twin_bytes(id), a0 = a & ~0xfffull, b1 = (b + 0xfff) & ~0xfffull;
    if (!x->live[id]) continue;
    if (full || b1 - a0 <= 0x4000) {
      if (xnRtPagesSet(x->s, a, b) != (uint32_t)((b1 - a0) >> 12)) x->superset++;
    } else if (xnRtPagesSet(x->s, a, a0 + 0x2000) != 2 || xnRtPagesSet(x->s, b1 - 0x2000, b) != 2) x->superset++;
  }
  for (uint32_t k = 0; k < x->s->ngone; k++) {
    const uint32_t id = x->s->gone[k].id;
    if (x->live[id]) continue;  // replaced, not dropped
    const uint64_t a = twin_va(id), b = a + twin_bytes(id), a0 = a & ~0xfffull, b1 = (b + 0xfff) & ~0xfffull;
    for (uint64_t p = a0, i = 0; p < b; p += 0x1000, i++) {
      if (p >= a0 + 0x2000 && p + 0x2000 < b1 && i % 61) continue;
      int covered = 0;
      for (uint32_t j = 0; j < TW; j++) covered |= x->live[j] && twin_va(j) < p + 0x1000 && p < twin_va(j) + twin_bytes(j);
      if (!covered && xnRtPagesSet(x->s, p, p + 1)) x->r4++;
    }
  }
}
static void retire(int neg) {
  Emu *x = calloc(1, sizeof *x);
  x->mem = calloc(1, (size_t)XN_RT_BUF_BYTES), x->s = calloc(1, sizeof *x->s), x->neg = neg, x->next_tex = 1;
  xnRtStateInit(x->s, x->mem);
  x->s->gpu_order = neg != NEG_RULE_RTGPU;
  x->s->neg_nodes = neg == NEG_NODE_FREED;
  g_rng = 0x2545f4914f6cdd1dull + (uint64_t)neg;
  for (uint32_t step = 0; step < 300000 && x->next_tex < VIEWS - 16; step++) {
    x->steps = step;
    uint32_t r = rnd() % 100;
    if (r < 30) apply(x);
    else if (r < 52) latch(x);
    else if (r < 67) commit(x);
    else if (r < 95 || x->ntk > 40) end_one(x);
    else for (uint32_t i = 0; i < x->ntk + x->open; i++) tk_check(x, &x->tk[i]);
    if (r % 7 == 0) for (uint32_t i = 0; i < x->ntk + x->open; i++) tk_check(x, &x->tk[i]);
  }
  commit(x);
  for (uint32_t i = 0; i < x->ntk; i++) x->tk[i].hold = 0;
  while (x->ntk) end_one(x);
  static const char *const nn[NEG_LAST + 1] = {"", " (neg a: RT-GPU rule)", " (neg b: stamp before publish)", " (neg c: view freed at drop)",
                                               " (neg d: stamp = committed under an open ticket)", " (neg e: a node freed while a latched root reaches it)"};
  printf("retire%s: %llu applies (%llu refused), %llu latches, %llu tickets; in use high: slots %u nodes %u leaves %u subs %u; copied max %llu B/apply; "
         "overwritten %llu, freed views read %llu, superset %llu, R4 %llu, lookups wrong %llu\n",
         nn[neg], (unsigned long long)x->applies, (unsigned long long)x->refused, (unsigned long long)x->latches, (unsigned long long)x->committed,
         x->s->used_hi[XN_RT_P_SLOT], x->s->used_hi[XN_RT_P_NODE], x->s->used_hi[XN_RT_P_LEAF], x->s->used_hi[XN_RT_P_SUB],
         (unsigned long long)x->s->copied_max, (unsigned long long)x->overwrites, (unsigned long long)x->freed_reads,
         (unsigned long long)x->superset, (unsigned long long)x->r4, (unsigned long long)x->lookup_bad);
  uint64_t bad = x->overwrites + x->freed_reads;
  if (x->s->overfree) FAIL("retire: %llu items freed twice", (unsigned long long)x->s->overfree);
  if (x->superset || x->r4 || x->lookup_bad)
    FAIL("retire: bitmap superset %llu / R4 %llu / lookup %llu violations", (unsigned long long)x->superset, (unsigned long long)x->r4, (unsigned long long)x->lookup_bad);
  if (!neg && bad) FAIL("retire: a ticket saw an item it latched overwritten or a freed view");
  if (!neg && (x->applies < 40000 || !x->s->used_hi[XN_RT_P_SUB])) FAIL("retire: only %llu applies / no shared page", (unsigned long long)x->applies);
  if (neg && !bad) FAIL("retire neg %d: not caught", neg);
  for (uint32_t i = 0; i < 66; i++)
    for (uint32_t j = 0; j < LATCH; j++) free(x->tk[i].snap[j].kind), free(x->tk[i].snap[j].idx), free(x->tk[i].snap[j].off), free(x->tk[i].snap[j].data);
  xnRtStateFree(x->s);
  free(x->mem), free(x->s), free(x);
}

// ---- 2. pool full, refusal leaves everything as it was ------------------------------------------------------------
static void pool_full(void) {
  void *mem = calloc(1, (size_t)XN_RT_BUF_BYTES);
  XnRtState *s = calloc(1, sizeof *s);
  xnRtStateInit(s, mem);
  s->gpu_order = 1;
  char why[96];
  static XnRtTwin add[201];
  const uint32_t fit = (XN_RT_SLOTS - 1u) / 200u;
  uint32_t ok = 0, root = 0;
  for (uint32_t v = 0; v < fit + 5; v++) {  // replace_all of 200 entries each time, never ended: SLOTS / 200 fit
    for (uint32_t i = 0; i < 200; i++) add[i] = ent(v * 1000 + i, 0x8a00000000ull + (uint64_t)i * 0x2000, 0x1000, 1 + v * 1000 + i);
    root = xnRtRoot(s);
    if (!xnRtApply(s, add, 200, NULL, 0, 1, why)) break;
    xnRtStamp(s, 10 + v);
    ok++;
  }
  if (ok != fit) FAIL("pool full: %u applies fit, want %u", ok, fit);
  if (s->refused_full[XN_RT_P_SLOT] != 1 || xnRtRoot(s) != root) FAIL("pool full: refusal counted %llu, root %u vs %u",
                                                                       (unsigned long long)s->refused_full[XN_RT_P_SLOT], xnRtRoot(s), root);
  if (s->live != 200 || xnRtSlotOf(s, (ok - 1) * 1000) == 0 || xnRtSlotOf(s, ok * 1000) != 0) FAIL("pool full: the live entries changed");
  printf("pool full: %u versions of 200 fit, refusal: %s\n", ok, why);
  // a refused apply part-way (the last add overlaps): root, pools, retiring items, bits unchanged
  uint32_t use[4], nret = s->nret;
  for (uint32_t k = 0; k < 4; k++) use[k] = xnRtInUse(s, k);
  const uint32_t bits = xnRtPagesSet(s, 0x8a00000000ull, 0x8a00000000ull + 0x200000);
  xnRtSetEnded(s, 10 + ok);  // every superseded version ended (freed at the next apply)
  for (uint32_t i = 0; i < 4; i++) add[i] = ent(90000 + i, 0x8c00000000ull + (uint64_t)i * 0x300000, 0x280000, 9);
  add[4] = ent(90004, 0x8a00000000ull + 0x800, 0x100, 9);  // inside a live entry
  root = xnRtRoot(s);
  if (xnRtApply(s, add, 5, NULL, 0, 0, why)) FAIL("pool full: an overlapping add accepted");
  for (uint32_t k = 0; k < 4; k++) if (xnRtInUse(s, k) > use[k]) FAIL("pool full: refused apply leaked %u %u", k, xnRtInUse(s, k) - use[k]);
  if (xnRtRoot(s) != root || s->nret > nret || xnRtPagesSet(s, 0x8a00000000ull, 0x8a00000000ull + 0x200000) != bits ||
      xnRtPagesSet(s, 0x8c00000000ull, 0x8c00000000ull + 0xc00000))
    FAIL("pool full: a refused apply changed the root, the retire list or the bits");
  printf("refused part-way: %s; nothing changed\n", why);
  if (!xnRtApply(s, add, 4, NULL, 0, 0, why)) FAIL("pool full: apply after the tickets ended refused: %s", why);
  if (s->overfree) FAIL("pool full: %llu items freed twice", (unsigned long long)s->overfree);
  xnRtStateFree(s);
  free(mem), free(s);
}

// ---- 3. flushed state -------------------------------------------------------------------------------------------
static int flushed_of(XnRtState *s, uint32_t id) {
  const XnRtTwin *e = xnRtSlotEntry(s, xnRtSlotOf(s, id));
  return e ? (int)(XN_RT_FLAGS(e) & XN_RT_FL_FLUSHED) : -1;
}
static void flushed(void) {
  void *mem = calloc(1, (size_t)XN_RT_BUF_BYTES);
  XnRtState *s = calloc(1, sizeof *s);
  xnRtStateInit(s, mem);
  s->gpu_order = 1;
  char why[96];
  const uint64_t B = 0x8a00000000ull;
  XnRtTwin a[3] = {ent(1, B, 0x1000, 1), ent(2, B + 0x1000, 0x1000, 2), ent(3, B + 0x4000, 0x1000, 3)};
  xnRtApply(s, a, 3, NULL, 0, 0, why);
  uint32_t ids[2] = {2, 9};
  if (xnRtFlushed(s, ids, 2) != 1) FAIL("flushed: marked count");
  if (flushed_of(s, 2) != 1 || flushed_of(s, 1) != 0 || flushed_of(s, 3) != 0) FAIL("flushed: wrong entries marked");
  XnRtTwin b = ent(4, B + 0x8000, 0x1000, 4);
  xnRtApply(s, &b, 1, NULL, 0, 0, why);  // a later version carries it
  if (flushed_of(s, 2) != 1 || flushed_of(s, 4) != 0) FAIL("flushed: not carried to the next version");
  uint32_t d1 = 1;
  xnRtApply(s, NULL, 0, &d1, 1, 0, why);
  if (flushed_of(s, 2) != 1) FAIL("flushed: lost at a clear of another twin");
  XnRtTwin again = ent(2, B + 0x1000, 0x1000, 5);  // re-deferral (px_redefer): a fresh entry
  xnRtApply(s, &again, 1, NULL, 0, 0, why);
  if (flushed_of(s, 2) != 0) FAIL("flushed: a re-set entry is still flushed");
  printf("flushed: marked, carried, cleared at re-set\n");
  xnRtStateFree(s);
  free(mem), free(s);
}

// ---- 6. tree shape: huge words, shared pages and their collapse, path-copy size, 256 B straddles ----------------
static void shape(int neg) {
  void *mem = aligned_alloc(4096, ((size_t)XN_RT_BUF_BYTES + 4095) & ~(size_t)4095);  // 4 KiB aligned, as the env word needs
  memset(mem, 0, (size_t)XN_RT_BUF_BYTES);
  XnRtState *s = calloc(1, sizeof *s);
  xnRtStateInit(s, mem);
  s->gpu_order = 1;
  char why[96];
  const uint64_t B = 0x9000000000ull;
  // A: 0x100 .. 6 MiB + 0x300 (2 whole 2 MiB regions, partial first and last); C: the 256 B block right below A (shares
  // A's first page); D: right after A's end on A's last page; E: a separate 3-page twin.
  XnRtTwin t[4] = {ent(1, B + 0x100, 0x600200, 11), ent(2, B, 0x100, 12), ent(3, B + 0x600300, 0x500, 13), ent(4, B + 0x10000000, 0x3000, 14)};
  if (!xnRtApply(s, t, 4, NULL, 0, 0, why)) FAIL("shape: apply %s", why);
  const uint32_t root = xnRtRoot(s);
  uint32_t huge = 0, bad = 0;
  const uint32_t *N0 = (const uint32_t *)pool_item(mem, 0, root);
  const uint32_t *N1 = (const uint32_t *)pool_item(mem, 0, N0[(uint32_t)((B - XN_RT_BASE_VA) >> 30)]);
  for (uint32_t i = 0; i < 512; i++) huge += (N1[i] & XN_RT_HUGE) != 0;
  if (huge != 2) FAIL("shape: %u huge words, want 2", huge);
  for (uint64_t va = B - 0x1000; va < B + 0x602000; va += 0x80) {  // every half block of A, C, D and around them
    int f = xnRtFind(s, root, va), want = -1;
    for (int k = 0; k < 3; k++) if (va >= t[k].va && va < t[k].end) want = (int)t[k].id;
    const XnRtTwin *e = f >= 0 ? xnRtSlotEntry(s, (uint32_t)f) : NULL;
    if ((want < 0) != (f < 0) || (e && e->id != (uint32_t)want)) bad++;
  }
  if (bad) FAIL("shape: %u lookups wrong", bad);
  if (xnRtInUse(s, XN_RT_P_SUB) != 2) FAIL("shape: %u subs, want 2 (A's first and last pages)", xnRtInUse(s, XN_RT_P_SUB));
  // (iii) straddles: 16 B at C's last 8 bytes reaches A; 8 B at A's end reaches D
  int f[2];
  const uint64_t at[2] = {B + 0xf8, B + 0x6002fc};
  const uint32_t want0[2] = {2, 1}, want1[2] = {1, 3};
  uint32_t straddle_bad = 0;
  for (int k = 0; k < 2; k++) {
    if (neg) { f[0] = xnRtFind(s, root, at[k]); f[1] = f[0]; }  // planted: the first byte's lookup only
    else xn_rt_find_span((const uint *)pool_item(mem, 0, 0), (const ushort *)pool_item(mem, 1, 0), (const ushort *)pool_item(mem, 2, 0),
                         (const XnRtTwin *)pool_item(mem, 3, 0), root, at[k], k ? 8u : 16u, f);
    const XnRtTwin *e0 = f[0] >= 0 ? xnRtSlotEntry(s, (uint32_t)f[0]) : NULL, *e1 = f[1] >= 0 ? xnRtSlotEntry(s, (uint32_t)f[1]) : NULL;
    if (!e0 || !e1 || e0->id != want0[k] || e1->id != want1[k]) straddle_bad++;
  }
  printf("shape%s: 2 huge words, 2 shared pages, lookups ok; straddles wrong %u of 2\n", neg ? " (neg f: first byte only)" : "", straddle_bad);
  if (!neg && straddle_bad) FAIL("shape: straddle lookups wrong");
  // The env word (exec_metal env(): the buffer address | the root) unpacked as readthrough.c g_rx_find2 does: the
  // pointers from rt & ~0xfff plus the *_OFF_N constants the MSL text bakes in, the root from rt & 0xfff.
  if (!neg) {
    const uint64_t rt = (uint64_t)(uintptr_t)mem | root, b = rt & ~0xfffull;
    uint32_t pack_bad = (uint64_t)(uintptr_t)mem & 0xfffu ? 1u : 0u;
    for (int k = 0; k < 2; k++) {
      int g[2];
      xn_rt_find_span((const uint *)(uintptr_t)(b + XN_RT_NODE_OFF_N), (const ushort *)(uintptr_t)(b + XN_RT_LEAF_OFF_N),
                      (const ushort *)(uintptr_t)(b + XN_RT_SUB_OFF_N), (const XnRtTwin *)(uintptr_t)(b + XN_RT_ENT_OFF_N),
                      (uint)(rt & 0xfffu), at[k], k ? 8u : 16u, g);
      const XnRtTwin *e0 = g[0] >= 0 ? xnRtSlotEntry(s, (uint32_t)g[0]) : NULL, *e1 = g[1] >= 0 ? xnRtSlotEntry(s, (uint32_t)g[1]) : NULL;
      if (!e0 || !e1 || e0->id != want0[k] || e1->id != want1[k]) pack_bad++;
    }
    printf("shape: env word 0x%llx (root %u) unpacked as the MSL does: straddles wrong %u of 2\n", (unsigned long long)rt, root, pack_bad);
    if (pack_bad || root > 0xfffu) FAIL("shape: the env-word root/base packing does not round-trip");
  }
  if (neg) {
    if (!straddle_bad) FAIL("shape neg: the first-byte lookup was not caught");
    xnRtStateFree(s), free(mem), free(s);
    return;
  }
  // a small change copies one path: root + L1 + leaf + the new entry
  XnRtTwin g = ent(5, B + 0x10004000, 0x1000, 15);
  xnRtApply(s, &g, 1, NULL, 0, 0, why);
  if (s->copied_last != 2048 + 2048 + 1024 + XN_RT_ENTRY_BYTES) FAIL("shape: a one-page add copied %llu B", (unsigned long long)s->copied_last);
  // drop C and D: A's shared pages collapse back to A's slot (no sub left once the old versions end)
  uint32_t cd[2] = {2, 3};
  xnRtApply(s, NULL, 0, cd, 2, 0, why);
  xnRtStamp(s, 1), xnRtSetEnded(s, 1);
  xnRtApply(s, NULL, 0, NULL, 0, 0, why);  // frees what ended
  if (xnRtInUse(s, XN_RT_P_SUB) != 0) FAIL("shape: %u subs after the collapse", xnRtInUse(s, XN_RT_P_SUB));
  if (xnRtFind(s, xnRtRoot(s), B + 0x80) != -1 || xnRtFind(s, xnRtRoot(s), B + 0x100) < 0) FAIL("shape: lookups after the collapse");
  // drop everything: the tree is empty and, once ended, every pool is back to 0
  xnRtApply(s, NULL, 0, NULL, 0, 1, why);
  xnRtStamp(s, 2), xnRtSetEnded(s, 2);
  xnRtApply(s, NULL, 0, NULL, 0, 0, why);
  if (xnRtRoot(s) || xnRtInUse(s, 0) || xnRtInUse(s, 1) || xnRtInUse(s, 2) || xnRtInUse(s, 3) || s->live)
    FAIL("shape: after drop_all: root %u, in use %u %u %u %u", xnRtRoot(s), xnRtInUse(s, 0), xnRtInUse(s, 1), xnRtInUse(s, 2), xnRtInUse(s, 3));
  if (xnRtPagesSet(s, B - 0x1000, B + 0x10010000)) FAIL("shape: bits left after drop_all");
  printf("shape: one-page add copies %u B; shared pages collapse; drop_all empties every pool\n", 2048 + 2048 + 1024 + XN_RT_ENTRY_BYTES);
  xnRtStateFree(s);
  free(mem), free(s);
}

// ---- 4. poison footprint ----------------------------------------------------------------------------------------
static void footprint(int neg) {
  uint32_t trials = 0, refused = 0, bad = 0;
  enum { W = 64 * 1024 };
  static uint8_t want[W], got[W];
  for (uint32_t t = 0; t < 20000; t++) {
    uint64_t va[12], by[12];
    uint32_t n = 1 + rnd() % 12, aligned = rnd() % 4 != 0;
    for (uint32_t k = 0; k < n; k++) {
      uint64_t a = rnd() % (W - 8192), b = 1 + rnd() % 4096;
      if (aligned) a &= ~255ull, b = (b + 255) & ~255ull;
      if (rnd() % 5 == 0 && k && va[k - 1] - 0x8a00000000ull + by[k - 1] + b < W) a = va[k - 1] - 0x8a00000000ull + by[k - 1];  // touching
      va[k] = 0x8a00000000ull + a, by[k] = b;
    }
    memset(want, 0, W), memset(got, 0, W);
    int ok_rule = 1;
    for (uint32_t k = 0; k < n; k++) for (uint64_t b = 0; b < by[k]; b++) want[va[k] - 0x8a00000000ull + b] = 1;
    for (uint32_t i = 0; i < W; i++)  // the rule on the union: every boundary 256 B aligned
      if ((i == 0 ? want[i] : want[i] != want[i - 1]) && i % 256) ok_rule = 0;
    XnRtRange r[12];
    char why[96];
    uint32_t m = xnRtPoisonRanges(va, by, n, r, 12, why);
    trials++;
    if (!m) { refused++; if (ok_rule) bad++; continue; }
    if (!ok_rule) { bad++; continue; }
    for (uint32_t k = 0; k < m; k++) {
      uint64_t lo = r[k].va, hi = r[k].end;
      if (neg) lo &= ~4095ull, hi = (hi + 4095) & ~4095ull;  // planted: rounded outward (to a page)
      for (uint64_t b = lo; b < hi && b - 0x8a00000000ull < W; b++) got[b - 0x8a00000000ull] = 1;
      if (k && r[k].va <= r[k - 1].end) bad++;  // merged: sorted, disjoint, not touching
    }
    if (memcmp(want, got, W)) bad++;
  }
  GpuConvertJob j[2];
  XnRtRange rr[2] = {{0x8a00000100ull, 0x8a00000300ull}, {0x8a00001000ull, 0x8a00002000ull}};
  if (xnRtPoisonJobs(rr, 2, 77, j, 2) != 2 || j[1].kernel != XN_RT_CONV_POISON || j[1].texture != 77 || j[1].to_title != 1 ||
      j[0].va != 0x8a00000100ull || j[0].bytes != 0x200 || j[1].bytes != 0x1000)
    FAIL("footprint: poison job fields");
  printf("footprint%s: %u trials, %u refused (256 B rule), %u wrong\n", neg ? " (neg d: rounded outward)" : "", trials, refused, bad);
  if (!neg && bad) FAIL("footprint: %u trials wrong", bad);
  if (neg && !bad) FAIL("footprint neg: not caught");
}

// ---- 5. PX4 -----------------------------------------------------------------------------------------------------
static void px4(int neg) {
  XnRtPx4 *p = calloc(1, sizeof *p);
  uint32_t t = 7, u = 8, caught = 0;
  xnRtPx4Issue(p, XN_RT_PX4_FILL, &t, 1);
  if (neg) xnRtPx4Done(p, XN_RT_PX4_FILL, &t, 1);  // planted: done reported at issue
  caught += xnRtPx4Issue(p, XN_RT_PX4_FLUSH, &t, 1) == 1;
  if (!neg) xnRtPx4Done(p, XN_RT_PX4_FILL, &t, 1);
  xnRtPx4Done(p, XN_RT_PX4_FLUSH, &t, 1);
  xnRtPx4Issue(p, XN_RT_PX4_FLUSH, &u, 1);
  caught += xnRtPx4Issue(p, XN_RT_PX4_FILL, &u, 1) == 1;
  xnRtPx4Done(p, XN_RT_PX4_FLUSH, &u, 1), xnRtPx4Done(p, XN_RT_PX4_FILL, &u, 1);
  if (xnRtPx4Issue(p, XN_RT_PX4_FLUSH, &t, 1)) FAIL("px4: a flush after the fill's done is a violation");
  xnRtPx4Done(p, XN_RT_PX4_FLUSH, &t, 1);
  // random issue/done against a reference count; ids up to 3000 live at once in 4096 slots, slot reuse
  static uint32_t rf[100000][2];
  memset(rf, 0, sizeof rf);
  uint64_t v0 = p->violations, want = 0;
  for (uint32_t s = 0; s < 400000; s++) {
    uint32_t id = rnd() % 3000 + (s / 100000) * 3000, k = rnd() % 2;
    if (rnd() % 2) { want += rf[id][!k] != 0; rf[id][k]++; xnRtPx4Issue(p, (int)k, &id, 1); }
    else if (rf[id][k]) { rf[id][k]--; xnRtPx4Done(p, (int)k, &id, 1); }
    if (s % 100000 == 99999)  // drain this id band (its slots go idle and are reused by the next band)
      for (uint32_t i = (s / 100000) * 3000; i < (s / 100000) * 3000 + 3000; i++)
        for (int q = 0; q < 2; q++) while (rf[i][q]) { rf[i][q]--; xnRtPx4Done(p, q, &i, 1); }
  }
  if (p->violations - v0 != want || p->overflow) FAIL("px4: %llu violations vs reference %llu, overflow %llu",
                                                       (unsigned long long)(p->violations - v0), (unsigned long long)want, (unsigned long long)p->overflow);
  printf("px4%s: fill/flush overlaps caught %u/2, random %llu violations = reference\n", neg ? " (neg e: done at issue)" : "", caught,
         (unsigned long long)want);
  if (!neg && caught != 2) FAIL("px4: %u/2 overlaps caught", caught);
  if (neg && caught == 2) FAIL("px4 neg: not caught");  // a neg FAIL means the planted fault went unnoticed
  free(p);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  int neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (!neg) {
    retire(NEG_NONE), pool_full(), flushed(), footprint(0), px4(0), shape(0);
    printf(g_fail ? "rt_live: FAIL (%d failures)\n" : "rt_live: PASS (%d failures)\n", g_fail);
    return g_fail != 0;
  }
  int caught = 0, total = 0;
  for (int k = NEG_RULE_RTGPU; k <= NEG_LAST; k++) { int f = g_fail; retire(k); caught += g_fail == f; total++; }
  { int f = g_fail; footprint(1); caught += g_fail == f; total++; }
  { int f = g_fail; px4(1); caught += g_fail == f; total++; }
  { int f = g_fail; shape(1); caught += g_fail == f; total++; }
  if (caught == total) printf("rt_live --neg: ALL %d/%d planted faults caught\n", caught, total);
  else printf("rt_live --neg: %d/%d planted faults caught\n", caught, total);
  return 1;
}
