// xn_rawpages.c: pages that shaders write by raw GPU writes: slot bitsets, drain and the per-ticket slot ring (include/xn_rawpages.h).
#include "xn_rawpages.h"
#include "xn_mc2rec.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

__attribute__((weak)) int xnRawpagesFlag(void) { return 0; }
// Tests (--neg) only: 1 drain the overflow slot at every completion, 2 only its last user gets the set, 3 keep the mask of a page that
// also went to the coarse fallback (under-reports the blocks the coarse write covered)
static int g_rp_fault;

// 1 present or inserted, 2 list full (key in the table, unlisted), 0 occupied by another key: the MSL g_rp_try.
static uint32_t rp_try(_Atomic uint32_t *b, uint32_t key, uint32_t i, int fault) {
  _Atomic uint32_t *tab = b + 2;
  uint32_t v = atomic_load_explicit(&tab[i], memory_order_relaxed);
  if (v == key) return 1u;
  if (v != 0u) return 0u;
  uint32_t e = 0u;
  int won;
  if (fault == 1) { atomic_store_explicit(&tab[i], key, memory_order_relaxed); won = 1; }  // --neg: no CAS
  else won = atomic_compare_exchange_weak_explicit(&tab[i], &e, key, memory_order_relaxed, memory_order_relaxed);
  if (won) {
    if (fault == 2) return 1u;  // --neg: the winner does not append
    uint32_t c = atomic_fetch_add_explicit(&b[0], 1u, memory_order_relaxed);
    if (c < XN_RP_LIST) { atomic_store_explicit(&tab[XN_RP_CAP + c], i, memory_order_relaxed); return 1u; }
    return 2u;
  }
  return e == key ? 1u : 0u;
}
// The key's mask at index j gains `bits` (relaxed load, fetch_or only if some are missing).
static void mark(uint32_t *slot, int set, uint32_t page, uint32_t bits, int fault) {
  if (!slot || page >= XN_RP_PAGES) return;
  _Atomic uint32_t *b = (_Atomic uint32_t *)(slot + XN_RP_HDR_WORDS + (uint32_t)(set ? 1 : 0) * XN_RP_SET_WORDS);
  const uint32_t key = page + 1u, i = (key * 0x9E3779B1u) >> 14;
  uint32_t j = i, r = rp_try(b, key, j, fault);
  if (r == 0u) { j = (i + 1u) & (XN_RP_CAP - 1u); r = rp_try(b, key, j, fault); }
  if (r == 0u) { j = (i + 2u) & (XN_RP_CAP - 1u); r = rp_try(b, key, j, fault); }
  if (r == 0u) { j = (i + 3u) & (XN_RP_CAP - 1u); r = rp_try(b, key, j, fault); }
  if (r == 1u) {
    _Atomic uint32_t *mk = b + XN_RP_MSK + (j >> 1);
    const uint32_t mb = (bits & 0xffffu) << ((j & 1u) << 4);
    if ((atomic_load_explicit(mk, memory_order_relaxed) & mb) != mb) atomic_fetch_or_explicit(mk, mb, memory_order_relaxed);
    return;
  }
  atomic_fetch_add_explicit(&b[1], 1u, memory_order_relaxed);
  _Atomic uint32_t *cb = b + 2 + XN_RP_CAP + XN_RP_LIST;
  const uint32_t q = page >> 4, ci = q >> 5, cbit = 1u << (q & 31u);
  if (atomic_load_explicit(&cb[ci], memory_order_relaxed) & cbit) return;
  atomic_fetch_or_explicit(&cb[ci], cbit, memory_order_relaxed);
  _Atomic uint32_t *cs = cb + XN_RP_COARSE;
  const uint32_t g = ci >> 5, gb = 1u << (g & 31u);
  if (!(atomic_load_explicit(&cs[g >> 5], memory_order_relaxed) & gb)) atomic_fetch_or_explicit(&cs[g >> 5], gb, memory_order_relaxed);
}
void xnRpMarkFault(uint32_t *slot, int set, uint32_t page, int fault) { mark(slot, set, page, 0xffffu, fault); }
void xnRpMark(uint32_t *slot, int set, uint32_t page) { mark(slot, set, page, 0xffffu, 0); }
void xnRpMarkBits(uint32_t *slot, int set, uint32_t page, uint32_t bits) { mark(slot, set, page, bits, 0); }

uint32_t xnRpPageOfVa(uint64_t va) {
  va &= 0xffffffffffull;
  if (va < XN_RP_BASE || va >= XN_RP_BASE + ((uint64_t)XN_RP_PAGES << XN_RP_PAGE_SHIFT)) return UINT32_MAX;
  return (uint32_t)((va - XN_RP_BASE) >> XN_RP_PAGE_SHIFT);
}

static int cmp_u32(const void *a, const void *b) {
  uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return x < y ? -1 : x > y;
}
// One set: its listed pages and its coarse pages (16 each), sorted and deduplicated into runs (page numbers VA >> 12, `wbit` on pages);
// exactly the listed table words, the summary-named coarse words and the counters are cleared. An overflowed set clears its whole table
// and is reported (its pages are unknown).
// destructive 0 = a snapshot of a slot other tickets may still be marking (the overflow slot): every table word is scanned (a racing
// insert's key is in the table before its list entry), nothing is cleared.
static uint32_t ld(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_RELAXED); }
// `pm` (W set, when masks are wanted): (page << 16 | mask) of every key whose mask is partial; the masks of the keys taken are cleared
// with them (the whole mask array with an overflowed table).
static uint32_t key_mask(const uint32_t *msk, uint32_t i) { return ld(&msk[i >> 1]) >> ((i & 1u) << 4) & 0xffffu; }
static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return x < y ? -1 : x > y;
}
static void drain_set(uint32_t *b, XnRpRun *runs, uint32_t cap, uint32_t wbit, XnRpDrain *o, uint32_t *npages, uint32_t *scratch, int set, int destructive, uint64_t *pm, uint32_t *npm) {
  uint32_t *tab = b + 2, *lst = b + 2 + XN_RP_CAP, *cl0 = b + 2 + XN_RP_CAP + XN_RP_LIST, *cs = cl0 + XN_RP_COARSE, *msk = b + XN_RP_MSK;
  const uint32_t cnt = ld(&b[0]);
  const uint32_t n = cnt < XN_RP_LIST ? cnt : XN_RP_LIST;
  uint32_t m = 0, q = 0;
  if (!destructive) {
    for (uint32_t i = 0; i < XN_RP_CAP; i++) {  // m <= XN_RP_CAP
      const uint32_t key = ld(&tab[i]);
      if (!key) continue;
      scratch[m++] = key - 1u;
      const uint32_t mk = key_mask(msk, i);
      if (pm && mk != 0xffffu) pm[q++] = (uint64_t)(key - 1u) << 16 | mk;
    }
  } else {
    for (uint32_t k = 0; k < n; k++) {
      const uint32_t i = lst[k] & (XN_RP_CAP - 1u);
      const uint32_t key = tab[i];
      if (key) {
        scratch[m++] = key - 1u;
        const uint32_t mk = key_mask(msk, i);
        if (pm && mk != 0xffffu) pm[q++] = (uint64_t)(key - 1u) << 16 | mk;
        tab[i] = 0;
        msk[i >> 1] &= ~(0xffffu << ((i & 1u) << 4));
        o->cleared_words++;
      }
      lst[k] = 0;
    }
    if (cnt > XN_RP_LIST) {  // keys past the list are in the table only (their pages went to the coarse bits): clear all
      memset(tab, 0, XN_RP_CAP * sizeof *tab);
      memset(msk, 0, XN_RP_CAP / 2u * sizeof *msk);
      o->overflow |= 1u << set;
    }
  }
  // A page that also went to the coarse fallback is whole: drop its mask (before the coarse words are cleared).
  if (pm && g_rp_fault == 3) *npm = q;
  else if (pm) {
    uint32_t k2 = 0;
    for (uint32_t k = 0; k < q; k++) {
      const uint32_t pg = (uint32_t)(pm[k] >> 16), cq = pg >> 4;
      if (!(ld(&cl0[cq >> 5]) >> (cq & 31u) & 1u)) pm[k2++] = pm[k];
    }
    *npm = k2;
  }
  for (uint32_t sw = 0; sw < XN_RP_CSUM; sw++) {
    uint32_t w = ld(&cs[sw]);
    if (!w) continue;
    if (destructive) { cs[sw] = 0; o->cleared_words++; }
    while (w) {
      const uint32_t g = sw * 32u + (uint32_t)__builtin_ctz(w);
      w &= w - 1;
      for (uint32_t ci = g * 32u; ci < g * 32u + 32u; ci++) {
        uint32_t x = ld(&cl0[ci]);
        if (!x) continue;
        if (destructive) { cl0[ci] = 0; o->cleared_words++; }
        while (x) {
          const uint32_t q = ci * 32u + (uint32_t)__builtin_ctz(x);
          x &= x - 1;
          o->coarse++;
          for (uint32_t k = 0; k < 16u; k++) {
            if (m < XN_RP_SCRATCH) scratch[m++] = q * 16u + k;
            else o->trunc = 1;
          }
        }
      }
    }
  }
  if (destructive) { b[0] = 0; b[1] = 0; }
  qsort(scratch, m, sizeof *scratch, cmp_u32);
  const uint32_t page0 = (uint32_t)(XN_RP_BASE >> XN_RP_PAGE_SHIFT);
  int open = 0;
  for (uint32_t k = 0; k < m; k++) {
    if (k && scratch[k] == scratch[k - 1]) continue;  // a listed page inside a coarse page
    const uint32_t page = page0 + scratch[k];
    (*npages)++;
    if (open && runs[o->nruns - 1].page + (runs[o->nruns - 1].pages & ~XN_RP_RUN_W) == page) runs[o->nruns - 1].pages++;
    else if (o->nruns < cap) { runs[o->nruns++] = (XnRpRun){page, 1u | wbit}; open = 1; }
    else { o->trunc = 1; open = 0; }
  }
}

static void drain_slot(uint32_t *slot, XnRpRun *runs, uint32_t cap, XnRpDrain *out, int destructive, XnRpMask *masks, uint32_t mcap) {
  memset(out, 0, sizeof *out);
  if (!slot) return;
  static _Thread_local uint32_t *scratch;
  static _Thread_local uint64_t *pm;
  if (!scratch) scratch = malloc(XN_RP_SCRATCH * sizeof *scratch);
  if (masks && !pm) pm = malloc(XN_RP_CAP * sizeof *pm);
  if (!scratch || (masks && !pm)) { out->trunc = 1; out->overflow = 3; return; }
  out->flags = ld(&slot[0]);
  if (destructive) for (uint32_t k = 0; k < XN_RP_HDR_WORDS; k++) slot[k] = 0;
  // A snapshot in W-only mode (XNATIVE_RAWPAGES=w) skips the R set: no shader marks it (R = ALL), and the table scan is
  // the snapshot's cost.
  if (destructive || xnRawpagesFlag() != 2) drain_set(slot + XN_RP_HDR_WORDS, runs, cap, 0u, out, &out->npages_r, scratch, 0, destructive, NULL, NULL);
  out->nruns_r = out->nruns;
  uint32_t npm = 0;
  drain_set(slot + XN_RP_HDR_WORDS + XN_RP_SET_WORDS, runs, cap, XN_RP_RUN_W, out, &out->npages_w, scratch, 1, destructive, masks ? pm : NULL, &npm);
  if (masks) {  // sorted by page; past mcap the pages stay whole (no entry)
    qsort(pm, npm, sizeof *pm, cmp_u64);
    const uint32_t page0 = (uint32_t)(XN_RP_BASE >> XN_RP_PAGE_SHIFT);
    for (uint32_t k = 0; k < npm; k++) {
      if (out->nmasks < mcap) masks[out->nmasks++] = (XnRpMask){page0 + (uint32_t)(pm[k] >> 16), (uint32_t)(pm[k] & 0xffffu)};
      else out->masks_dropped++;
    }
  }
}
void xnRpDrainSlot(uint32_t *slot, XnRpRun *runs, uint32_t cap, XnRpDrain *out) { drain_slot(slot, runs, cap, out, 1, NULL, 0); }
void xnRpSnapshotSlot(uint32_t *slot, XnRpRun *runs, uint32_t cap, XnRpDrain *out) { drain_slot(slot, runs, cap, out, 0, NULL, 0); }
void xnRpDrainSlotM(uint32_t *slot, XnRpRun *runs, uint32_t cap, XnRpMask *masks, uint32_t mcap, XnRpDrain *out) { drain_slot(slot, runs, cap, out, 1, masks, mcap); }
void xnRpSnapshotSlotM(uint32_t *slot, XnRpRun *runs, uint32_t cap, XnRpMask *masks, uint32_t mcap, XnRpDrain *out) { drain_slot(slot, runs, cap, out, 0, masks, mcap); }

// The ticket's UAV rows. As the MSL g_rp_row_at (rawpages.c): the row word's bit, then the summary bit of that word (each a relaxed load
// first, fetch_or only if missing). A drain runs after every mark of the slot's tickets completed, so the summary names every nonzero
// word.
void xnRpMarkRow(uint32_t *slot, uint32_t row) {
  if (!slot || row >= XN_RP_ROWS) return;
  _Atomic uint32_t *rw = (_Atomic uint32_t *)(slot + XN_RP_ROW_AT), *sm = rw + XN_RP_ROW_WORDS;
  const uint32_t wi = row >> 5, bit = 1u << (row & 31u), g = wi >> 5, gb = 1u << (g & 31u);
  if (!(atomic_load_explicit(&rw[wi], memory_order_relaxed) & bit)) atomic_fetch_or_explicit(&rw[wi], bit, memory_order_relaxed);
  if (!(atomic_load_explicit(&sm[g >> 5], memory_order_relaxed) & gb)) atomic_fetch_or_explicit(&sm[g >> 5], gb, memory_order_relaxed);
}
static uint32_t rows_of_word(uint32_t wi, uint32_t x, uint32_t *rows, uint32_t cap, uint32_t n, uint32_t *trunc) {
  while (x) {
    const uint32_t r = wi * 32u + (uint32_t)__builtin_ctz(x);
    x &= x - 1u;
    if (n < cap) rows[n++] = r;
    else if (trunc) *trunc = 1;
  }
  return n;
}
uint32_t xnRpRows(uint32_t *slot, uint32_t *rows, uint32_t cap, int destructive, uint32_t *trunc, uint64_t *cleared) {
  if (trunc) *trunc = 0;
  if (!slot) return 0;
  uint32_t *rw = slot + XN_RP_ROW_AT, *sm = rw + XN_RP_ROW_WORDS, n = 0;
  uint64_t cl = 0;
  if (!destructive) {
    for (uint32_t wi = 0; wi < XN_RP_ROW_WORDS; wi++) {
      const uint32_t x = ld(&rw[wi]);
      if (x) n = rows_of_word(wi, x, rows, cap, n, trunc);
    }
  } else {
    for (uint32_t sw = 0; sw < XN_RP_ROW_SUM; sw++) {
      uint32_t w = ld(&sm[sw]);
      if (!w) continue;
      if (g_rp_fault != 4) { sm[sw] = 0; cl++; }
      while (w) {
        const uint32_t g = sw * 32u + (uint32_t)__builtin_ctz(w);
        w &= w - 1u;
        for (uint32_t wi = g * 32u; wi < g * 32u + 32u; wi++) {
          const uint32_t x = ld(&rw[wi]);
          if (!x) continue;
          if (g_rp_fault != 4) { rw[wi] = 0; cl++; }
          n = rows_of_word(wi, x, rows, cap, n, trunc);
        }
      }
    }
  }
  if (cleared) *cleared = cl;
  return n;
}

// Which ops wrote each row. As the MSL g_rp_row_at (rawpages.c) after the row bit: the row's entry (claim an empty key with a CAS, or
// find it), then the op's bit (a relaxed load first, fetch_or only if missing). Four fixed probes; none free: the overflow word.
static uint32_t opt_home(uint32_t key) { return (key * 0x9E3779B1u) >> 20; }
void xnRpMarkRowOp(uint32_t *slot, uint32_t row, uint32_t ord1) {
  if (!slot || row >= XN_RP_ROWS) return;
  xnRpMarkRow(slot, row);
  if (ord1 == 0u) return;   // no ordinal: no entry, the row reads all-ones
  _Atomic uint32_t *t = (_Atomic uint32_t *)(slot + XN_RP_OPT_AT);
  const uint32_t key = row + 1u, bit = 1u << (ord1 - 1u < 31u ? ord1 - 1u : 31u), h = opt_home(key);
  for (uint32_t i = 0; i < XN_RP_PROBES; i++) {
    const uint32_t e = (h + i) & (XN_RP_OPT - 1u);
    uint32_t k = atomic_load_explicit(&t[2u * e], memory_order_relaxed);
    if (k == 0u && !atomic_compare_exchange_strong_explicit(&t[2u * e], &k, key, memory_order_relaxed, memory_order_relaxed) && k != key) continue;
    if (k != 0u && k != key) continue;
    if ((atomic_load_explicit(&t[2u * e + 1u], memory_order_relaxed) & bit) != bit) atomic_fetch_or_explicit(&t[2u * e + 1u], bit, memory_order_relaxed);
    return;
  }
  atomic_fetch_add_explicit(&t[2u * XN_RP_OPT], 1u, memory_order_relaxed);
}
uint32_t xnRpRowMasks(uint32_t *slot, const uint32_t *rows, uint32_t *masks, uint32_t n, int destructive, uint64_t *cleared) {
  uint64_t cl = 0;
  if (!slot) { for (uint32_t i = 0; i < n; i++) masks[i] = 0xffffffffu; if (cleared) *cleared = 0; return 0; }
  uint32_t *t = slot + XN_RP_OPT_AT;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t key = rows[i] + 1u, h = opt_home(key);
    uint32_t m = 0xffffffffu;
    for (uint32_t p = 0; p < XN_RP_PROBES; p++) {   // every probe (an earlier entry may be cleared already)
      const uint32_t e = (h + p) & (XN_RP_OPT - 1u);
      if (ld(&t[2u * e]) != key) continue;
      m = ld(&t[2u * e + 1u]);
      if (m == 0u) m = 0xffffffffu;   // claimed, its bit not set yet: cannot happen after completion; stay safe
      if (destructive && g_rp_fault != 6) { t[2u * e] = 0; t[2u * e + 1u] = 0; cl += 2; }
      break;
    }
    masks[i] = m;
  }
  const uint32_t ovf = ld(&t[2u * XN_RP_OPT]);
  if (destructive && ovf) { t[2u * XN_RP_OPT] = 0; cl++; }
  if (cleared) *cleared = cl;
  return ovf;
}

// The ring. Its last XN_RP_OVF slots are overflow slots, allocated at init. A ticket that finds every regular slot owned joins the
// current overflow slot instead of running without one (NOSLOT): the slot accumulates the marks of all its users and has a user count. At
// a user's completion:
// - other users still in flight: a snapshot (every table word read, nothing cleared) is that ticket's set, a superset of its own pages
//   (its GPU work is done; the others' marks only add pages), flag MERGED;
// - the last user: the slot is drained (no writer is left) into that ticket's set, flag MERGED, and is clean again.
// A draining overflow slot takes no new users: the next ticket joins the other overflow slot. NOSLOT remains only when both are
// unavailable (unallocated or draining) or the user table is full; counted as ovf_busy.
static struct {
  pthread_mutex_t mu;
  uint32_t n, nreg;               // slots, regular slots (n - XN_RP_OVF when the ring has room for overflow slots)
  XnRpAllocFn alloc;
  void *ctx;
  XnRpMem mem[XN_RP_SLOTS];
  uint64_t owner[XN_RP_SLOTS];  // ticket holding a regular slot (0: free)
  uint32_t ovf_users[XN_RP_OVF], ovf_draining[XN_RP_OVF], ovf_cur;
  struct { uint64_t ticket; uint32_t k, nops, ep0; } users[XN_RP_OVF_USERS];  // tickets in flight on an overflow slot (ops noted, the
                                                                              // first's epoch)
  uint32_t nusers;
  XnRpRun *runs;
  XnRpMask *masks;                // the drained ticket's W partial pages
  uint32_t *rows, *rows_prev;     // the drained ticket's UAV rows (the previous ticket's: --neg 5)
  uint32_t nrows_prev;
  uint32_t *masks_rows, *masks_prev;   // their opmasks
  uint32_t op_ep[XN_RP_SLOTS][XN_RP_ORDS], nops[XN_RP_SLOTS];   // a regular slot's ticket's op epochs
  XnRpEpochFn epoch; void *epoch_ctx;
  uint64_t note_ticket; uint32_t note_slot, note_user;   // the last xnRpNoteOp's (a cache)
  XnRpRowSink sink;
  void *sink_ctx;
  XnRpWriteSink wsink;
  void *wsink_ctx;
  XnRpCounters c;
  int config_done;
} R = {.mu = PTHREAD_MUTEX_INITIALIZER};
static _Atomic int g_ring_on;
void xnRpTestFault(int f) { g_rp_fault = f; }

static int slot_mem(uint32_t i) {  // R.mu held
  if (R.mem[i].cpu) return 1;
  if (!R.alloc || !R.alloc(R.ctx, i, &R.mem[i]) || !R.mem[i].cpu) { R.mem[i] = (XnRpMem){0}; R.c.alloc_failed++; return 0; }
  R.c.allocated++;
  return 1;
}
void xnRpRingInit(uint32_t nslots, XnRpAllocFn alloc, void *ctx) {
  pthread_mutex_lock(&R.mu);
  R.n = nslots > XN_RP_SLOTS ? XN_RP_SLOTS : nslots;
  R.nreg = R.n > XN_RP_OVF ? R.n - XN_RP_OVF : R.n;
  R.alloc = alloc;
  R.ctx = ctx;
  for (uint32_t k = 0; R.nreg < R.n && k < XN_RP_OVF; k++) (void)slot_mem(R.nreg + k);  // with the ring, not on demand
  if (!R.runs) R.runs = malloc(XN_RP_MAX_RUNS * sizeof *R.runs);
  if (!R.masks) R.masks = malloc(XN_RP_MAX_MASKS * sizeof *R.masks);
  if (!R.rows) R.rows = malloc(XN_RP_ROWS * sizeof *R.rows);
  if (!R.rows_prev) R.rows_prev = malloc(XN_RP_ROWS * sizeof *R.rows_prev);
  if (!R.masks_rows) R.masks_rows = malloc(XN_RP_ROWS * sizeof *R.masks_rows);
  if (!R.masks_prev) R.masks_prev = malloc(XN_RP_ROWS * sizeof *R.masks_prev);
  R.note_ticket = 0;
  pthread_mutex_unlock(&R.mu);
  atomic_store_explicit(&g_ring_on, R.n && R.runs && R.masks && R.rows && R.rows_prev && R.masks_rows && R.masks_prev ? 1 : 0, memory_order_release);
}
int xnRpRingOn(void) { return atomic_load_explicit(&g_ring_on, memory_order_acquire); }
void xnRpSetEpochFn(XnRpEpochFn fn, void *ctx) {
  pthread_mutex_lock(&R.mu);
  R.epoch = fn;
  R.epoch_ctx = fn ? ctx : NULL;
  pthread_mutex_unlock(&R.mu);
}
static _Atomic int g_sink_on;   // a row sink is installed: without one xnRpNoteOp returns early, lock-free
uint32_t xnRpNoteOp(uint64_t ticket) {
  if (!xnRpRingOn() || !ticket || !atomic_load_explicit(&g_sink_on, memory_order_relaxed)) return 0;
  pthread_mutex_lock(&R.mu);
  if (!R.sink) { pthread_mutex_unlock(&R.mu); return 0; }   // no row sink: no op masks, no WSOPMAP
  const uint32_t ep = R.epoch ? R.epoch(R.epoch_ctx) : 0u;
  uint32_t slot = UINT32_MAX, user = UINT32_MAX;
  if (R.note_ticket == ticket) {
    if (R.note_slot < R.nreg && R.owner[R.note_slot] == ticket) slot = R.note_slot;
    else if (R.note_user < R.nusers && R.users[R.note_user].ticket == ticket) user = R.note_user;
  }
  for (uint32_t i = 0; slot == UINT32_MAX && user == UINT32_MAX && i < R.nreg; i++) if (R.owner[i] == ticket) slot = i;
  for (uint32_t u = 0; slot == UINT32_MAX && user == UINT32_MAX && u < R.nusers; u++) if (R.users[u].ticket == ticket) user = u;
  uint32_t k = 0;
  if (slot != UINT32_MAX) {
    k = R.nops[slot]++;
    if (k < XN_RP_ORDS) R.op_ep[slot][k] = ep;
  } else if (user != UINT32_MAX) {
    k = R.users[user].nops++;
    if (k == 0) R.users[user].ep0 = ep;
  }
  R.note_ticket = ticket; R.note_slot = slot; R.note_user = user;
  if (slot != UINT32_MAX || user != UINT32_MAX) R.c.ops_noted++;
  pthread_mutex_unlock(&R.mu);
  return slot == UINT32_MAX && user == UINT32_MAX ? 0u : k + 1u;
}
int xnRpRebind(uint32_t *mask, uint32_t seq, const uint32_t *ops, uint32_t nops) {
  if (!nops || seq == 0u) return 0;
  const uint32_t m = *mask;
  for (uint32_t k = 0; k < nops && k < XN_RP_ORDS; k++) {
    if (!(m & (1u << k))) continue;
    // ops are noted in order, so the lowest ordinal in the mask is its earliest op; epochs wrap (u32)
    if ((int32_t)(seq - ops[k]) > 0) { *mask = 0xffffffffu; return 1; }
    return 0;
  }
  return 0;
}
void xnRpSetRowSink(XnRpRowSink fn, void *ctx) {
  pthread_mutex_lock(&R.mu);
  R.sink = fn;
  R.sink_ctx = fn ? ctx : NULL;
  atomic_store_explicit(&g_sink_on, fn != NULL, memory_order_relaxed);
  pthread_mutex_unlock(&R.mu);
}
void xnRpSetWriteSink(XnRpWriteSink fn, void *ctx) {
  pthread_mutex_lock(&R.mu);
  R.wsink = fn;
  R.wsink_ctx = fn ? ctx : NULL;
  pthread_mutex_unlock(&R.mu);
}

uint64_t xnRpAcquire(uint64_t ticket) {
  if (!xnRpRingOn() || !ticket) return 0;
  pthread_mutex_lock(&R.mu);
  uint64_t gpu = 0;
  for (uint32_t k = 0; k < R.nreg; k++) {
    const uint32_t i = (uint32_t)((ticket + k) % R.nreg);
    if (R.owner[i] || !slot_mem(i)) continue;
    R.owner[i] = ticket;
    R.nops[i] = 0;
    gpu = R.mem[i].gpu;
    break;
  }
  if (!gpu && R.nreg < R.n && R.nusers < XN_RP_OVF_USERS) {  // every regular slot owned: join an overflow slot
    for (uint32_t j = 0; j < XN_RP_OVF && !gpu; j++) {
      const uint32_t k = (R.ovf_cur + j) % XN_RP_OVF;
      if (R.ovf_draining[k] || !slot_mem(R.nreg + k)) continue;
      R.ovf_cur = k;
      R.ovf_users[k]++;
      R.users[R.nusers].ticket = ticket;
      R.users[R.nusers].nops = R.users[R.nusers].ep0 = 0;
      R.users[R.nusers++].k = k;
      R.c.merged++;
      gpu = R.mem[R.nreg + k].gpu;
    }
    if (!gpu) R.c.ovf_busy++;
  } else if (!gpu && R.nreg < R.n) R.c.ovf_busy++;
  if (!gpu) R.c.noslot++;
  pthread_mutex_unlock(&R.mu);
  return gpu;
}

// RAWMASK records (xn_mc2rec.h) for a ticket's W partial pages, right before its RAWPAGES set.
static void rawmask_records(uint64_t ticket, const XnRpMask *m, uint32_t n) {
  _Static_assert(sizeof(XnRpMask) == sizeof(XnrecRmEnt), "mask layouts");
  struct { XnrecRmHdr h; XnrecRmEnt e[XNREC_RM_MAX]; } rec;
  for (uint32_t done = 0; done < n;) {
    const uint32_t k = n - done < XNREC_RM_MAX ? n - done : XNREC_RM_MAX;
    rec.h = (XnrecRmHdr){ticket, done, k, done + k == n ? XNREC_RP_LAST : 0u, 0u};
    memcpy(rec.e, m + done, k * sizeof rec.e[0]);
    xnrecEmit(XNREC_RAWMASK, &rec, (uint32_t)(sizeof rec.h + k * sizeof rec.e[0]));
    done += k;
  }
}
// Runs on the completion thread (gfxEnded, one at a time). The slot stays owned while it drains, outside the lock, so
// t_begin (xnRpAcquire) never waits on a drain: it only takes the lock for its short slot search.
void xnRpEnded(uint64_t ticket, int failed) {
  if (!xnRpRingOn()) return;
  struct timespec t0, t1;
  clock_gettime(CLOCK_UPTIME_RAW, &t0);
  pthread_mutex_lock(&R.mu);
  uint32_t slot = UINT32_MAX, ovf = UINT32_MAX;
  int last = 0;
  uint32_t ops[XN_RP_ORDS], nops = 0;
  for (uint32_t i = 0; i < R.nreg; i++) if (R.owner[i] == ticket) { slot = i; break; }
  if (slot != UINT32_MAX) { nops = R.nops[slot] < XN_RP_ORDS ? R.nops[slot] : XN_RP_ORDS; memcpy(ops, R.op_ep[slot], nops * sizeof ops[0]); }
  if (slot == UINT32_MAX)
    for (uint32_t u = 0; u < R.nusers; u++)
      if (R.users[u].ticket == ticket) {
        if (R.users[u].nops) { ops[0] = R.users[u].ep0; nops = 1; }   // masks are all-ones; the first op's epoch
        ovf = R.users[u].k;
        R.users[u] = R.users[--R.nusers];
        last = --R.ovf_users[ovf] == 0;
        if (last) R.ovf_draining[ovf] = 1;  // no new users until it is clean
        slot = R.nreg + ovf;
        break;
      }
  uint32_t *cpu = slot == UINT32_MAX ? NULL : R.mem[slot].cpu;
  const uint32_t nslots = R.n;
  const XnRpRowSink sink = R.sink;
  void *const sink_ctx = R.sink_ctx;
  const XnRpWriteSink wsink = R.wsink;
  void *const wsink_ctx = R.wsink_ctx;
  const int config = !R.config_done && xnrecOn();
  if (config) R.config_done = 1;
  pthread_mutex_unlock(&R.mu);
  XnRpDrain d;
  memset(&d, 0, sizeof d);
  uint32_t flags = failed ? XNREC_RP_FAILED : 0u;
  uint32_t nrows = 0;
  uint64_t row_words = 0;
  if (!cpu) flags |= XNREC_RP_NOSLOT;
  else {
    const int destructive = ovf == UINT32_MAX || last || g_rp_fault == 1;
    if (destructive) xnRpDrainSlotM(cpu, R.runs, XN_RP_MAX_RUNS, R.masks, XN_RP_MAX_MASKS, &d);
    else if (g_rp_fault != 2) xnRpSnapshotSlotM(cpu, R.runs, XN_RP_MAX_RUNS, R.masks, XN_RP_MAX_MASKS, &d);
    // The UAV rows, by the same rule as the pages (the overflow slot: a snapshot until its last user drains it).
    if (destructive || g_rp_fault != 2) nrows = xnRpRows(cpu, R.rows, XN_RP_ROWS, destructive, NULL, &row_words);
    if (ovf != UINT32_MAX) flags |= XNREC_RP_MERGED;
    if (d.trunc) flags |= XNREC_RP_TRUNC;
    if (d.flags & XN_RP_F_UNMEASURED) flags |= XNREC_RP_UNMEASURED;
    if (d.coarse) flags |= XNREC_RP_COARSE;
  }
  if (wsink && d.npages_w && d.nruns) {
    wsink(wsink_ctx, ticket, R.runs, d.nruns);
  }
  if (xnrecOn()) {
    if (config) {
      XnrecRpHdr h = {0, (uint32_t)ticket, 0, XNREC_RP_CONFIG | XNREC_RP_LAST | (xnRawpagesFlag() == 2 ? XNREC_RP_WONLY : 0u), XN_RP_PAGE_SHIFT, nslots, 0};
      xnrecEmit(XNREC_RAWPAGES, &h, sizeof h);
    }
    _Static_assert(sizeof(XnRpRun) == sizeof(XnrecRpRun) && XN_RP_RUN_W == XNREC_RP_RUN_W, "run layouts");
    if (d.nmasks) rawmask_records(ticket, R.masks, d.nmasks);  // before the set: a reader has them when the set completes
    xnrecRawpages(ticket, flags, d.npages_r, d.npages_w, (const XnrecRpRun *)R.runs, d.nruns);
  }
  // The rows' op masks: a regular slot's from its table; an overflow slot's are all-ones (its table mixes tickets' ordinals), and its
  // last user clears the table.
  uint32_t opt_ovf = 0, ticket_level = 0;
  uint64_t opt_words = 0;
  if (cpu && ovf == UINT32_MAX) opt_ovf = xnRpRowMasks(cpu, R.rows, R.masks_rows, nrows, 1, &opt_words);
  else {
    if (cpu && (last || g_rp_fault == 1)) opt_ovf = xnRpRowMasks(cpu, R.rows, R.masks_rows, nrows, 1, &opt_words);
    for (uint32_t i = 0; i < nrows; i++) R.masks_rows[i] = 0xffffffffu;
  }
  for (uint32_t i = 0; i < nrows; i++) ticket_level += R.masks_rows[i] == 0xffffffffu;
  row_words += opt_words;
  if (sink) {  // the ticket's rows, after its RAWPAGES set and before the ended callback (gfxEnded)
    const uint32_t wsf = (flags & XNREC_RP_NOSLOT ? XNREC_WS_NOSLOT : 0u) | (flags & XNREC_RP_MERGED ? XNREC_WS_MERGED : 0u) |
                         (failed ? XNREC_WS_FAILED : 0u);
    if (g_rp_fault == 5) sink(sink_ctx, ticket, wsf, R.rows_prev, R.masks_prev, R.nrows_prev, ops, nops);  // --neg: another ticket's rows
    else sink(sink_ctx, ticket, wsf, R.rows, R.masks_rows, nrows, ops, nops);
    memcpy(R.rows_prev, R.rows, nrows * sizeof *R.rows);
    memcpy(R.masks_prev, R.masks_rows, nrows * sizeof *R.masks_rows);
    R.nrows_prev = nrows;
  }
  clock_gettime(CLOCK_UPTIME_RAW, &t1);
  pthread_mutex_lock(&R.mu);
  if (ovf != UINT32_MAX) {
    if (last) { R.ovf_draining[ovf] = 0; R.c.ovf_drains++; }
    else R.c.ovf_snapshots++;
  } else if (cpu) R.owner[slot] = 0;
  R.c.tickets++;
  if (d.trunc) R.c.trunc++;
  if (flags & XNREC_RP_UNMEASURED) R.c.unmeasured++;
  if (flags & XNREC_RP_COARSE) R.c.coarse++;
  R.c.runs += d.nruns;
  R.c.pages_r += d.npages_r;
  R.c.pages_w += d.npages_w;
  R.c.cleared_words += d.cleared_words;
  R.c.masks += d.nmasks;
  R.c.masks_dropped += d.masks_dropped;
  R.c.rows += nrows;
  R.c.row_ops += nrows - ticket_level;
  R.c.row_ticket_level += ticket_level;
  R.c.opt_overflow += opt_ovf;
  R.c.row_words += row_words;
  R.c.drain_ns += (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000ll + (t1.tv_nsec - t0.tv_nsec));
  pthread_mutex_unlock(&R.mu);
}

XnRpCounters xnRpCounters(void) {
  pthread_mutex_lock(&R.mu);
  XnRpCounters c = R.c;
  pthread_mutex_unlock(&R.mu);
  return c;
}

void xnRpRingReset(void) {
  atomic_store_explicit(&g_ring_on, 0, memory_order_release);
  pthread_mutex_lock(&R.mu);
  R.n = R.nreg = 0;
  memset(R.mem, 0, sizeof R.mem);
  memset(R.owner, 0, sizeof R.owner);
  memset(R.ovf_users, 0, sizeof R.ovf_users);
  memset(R.ovf_draining, 0, sizeof R.ovf_draining);
  R.ovf_cur = R.nusers = 0;
  g_rp_fault = 0;
  memset(&R.c, 0, sizeof R.c);
  R.config_done = 0;
  R.sink = NULL;
  R.sink_ctx = NULL;
  atomic_store_explicit(&g_sink_on, 0, memory_order_relaxed);
  R.epoch = NULL;
  R.epoch_ctx = NULL;
  R.note_ticket = 0;
  R.nrows_prev = 0;
  pthread_mutex_unlock(&R.mu);
}
