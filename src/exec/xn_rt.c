// xn_rt.c: CPU side of the read-through buffer (include/xn_rt.h): entries (layout + the GF(2) inverse of the swizzle), the page bitmap
// with its summary, and the entry pool with its persistent radix tree. No Metal here.
#include "xn_rt.h"
#include "gpu_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int xnRtBuildEntry(const XnRtPlane *p, uint32_t fmt_class, XnRtTwin *out, char why[96]) {
  memset(out, 0, sizeof *out);
  if (why) why[0] = 0;
#define NO(...) do { if (why) snprintf(why, 96, __VA_ARGS__); return 0; } while (0)
  if (p->block != 1) NO("compressed (block %u)", p->block);
  if (p->planes != 1) NO("%u planes", p->planes);
  if (p->levels == 0 || p->levels > 15) NO("%u levels", p->levels);
  if (p->tail < p->levels) NO("level %u is in a mip tail", p->tail);
  if (p->e > 4 || p->log2 < p->e || p->log2 > 16 || !p->slab) NO("element 2^%u in block 2^%u", p->e, p->log2);
  out->at = p->at, out->slab = p->slab, out->e = p->e, out->log2 = p->log2, out->bw = p->bw, out->bh = p->bh, out->bd = p->bd;
  out->levels = p->levels, out->fmt = fmt_class, out->linear = p->eq == 255u;
  for (uint32_t k = 0; k < p->levels; k++) {
    if (p->lbytes[k] > 0xffffffffull) NO("level %u of %llu bytes", k, (unsigned long long)p->lbytes[k]);
    out->lbase[k] = p->lbase[k], out->lbytes[k] = (uint)p->lbytes[k], out->pitch[k] = p->pitch[k];
    out->w[k] = p->w[k], out->h[k] = p->h[k], out->d[k] = p->d[k];
    if (!p->pitch[k]) NO("level %u pitch 0", k);
  }
  if (out->linear) {
    if (p->bh || p->bd || p->bw + p->e != p->log2) NO("linear with a %ux%ux%u block", p->bw, p->bh, p->bd);
    return 1;
  }
  memcpy(out->ax, p->ax, sizeof out->ax), memcpy(out->ay, p->ay, sizeof out->ay), memcpy(out->az, p->az, sizeof out->az);
  // Gaussian elimination over GF(2): the coordinate bits inside a block (x below bw, y below bh, z below bd) each add a
  // mask of address bits; for every address bit j in [e, log2) find the coordinate bits whose masks add to exactly j.
  const uint32_t nbits = p->log2 - p->e, m = p->bw + p->bh + p->bd;
  if (m != nbits || p->bw > 12 || p->bh > 12 || p->bd > 8) NO("block %ux%ux%u for %u address bits", p->bw, p->bh, p->bd, nbits);
  uint32_t mask[32], code[32], n = 0;
  const uint32_t lo = ((1u << p->log2) - 1u) & ~((1u << p->e) - 1u);
  for (uint32_t i = 0; i < p->bw; i++) mask[n] = p->ax[i], code[n++] = 1u << i;
  for (uint32_t i = 0; i < p->bh; i++) mask[n] = p->ay[i], code[n++] = 1u << (12 + i);
  for (uint32_t i = 0; i < p->bd; i++) mask[n] = p->az[i], code[n++] = 1u << (24 + i);
  for (uint32_t c = 0; c < n; c++) if (mask[c] & ~lo) NO("in-block bit %u adds 0x%x outside the block", c, mask[c]);
  uint32_t row = 0;
  for (uint32_t j = p->e; j < p->log2; j++, row++) {
    uint32_t piv = row;
    while (piv < n && !(mask[piv] >> j & 1u)) piv++;
    if (piv == n) NO("singular equation at address bit %u", j);
    uint32_t tm = mask[piv], tc = code[piv];
    mask[piv] = mask[row], code[piv] = code[row], mask[row] = tm, code[row] = tc;
    for (uint32_t c = 0; c < n; c++)
      if (c != row && (mask[c] >> j & 1u)) mask[c] ^= mask[row], code[c] ^= code[row];
  }
  for (uint32_t r = 0, j = p->e; j < p->log2; j++, r++) {
    if (mask[r] != 1u << j) NO("inverse row %u not reduced (0x%x)", j, mask[r]);
    out->inv[j] = code[r];
  }
  return 1;
#undef NO
}

// Weak defaults; src/app/xn_config.c defines them strongly (binaries without it never turn read-through on).
__attribute__((weak)) int xnReadthroughFlag(void) { return 0; }
int xnRtFormatClass(uint32_t metal, uint32_t metal_uint, uint32_t bytes, uint32_t planes, uint32_t compressed) {
  if (compressed || planes != 1) return -1;
  if (metal_uint) return XN_RT_F_BITS;
  if (metal == 250u && bytes == 2) return XN_RT_F_D16;   // MTLPixelFormatDepth16Unorm
  if (metal == 252u && bytes == 4) return XN_RT_F_D32F;  // MTLPixelFormatDepth32Float
  return -1;
}
// The entry pool and the persistent radix tree.
#define TOP_VA (XN_RT_BASE_VA + ((uint64_t)XN_RT_PAGES << 12))
#define ALIVE UINT64_MAX
_Static_assert(XN_RT_SLOTS <= XN_RT_SLOT_MASK + 1u && XN_RT_SUBS <= 0x8000u && XN_RT_LEAVES < XN_RT_HUGE && XN_RT_NODES <= (1u << 23),
               "pool indices fit their words");
static const uint32_t kCap[XN_RT_P_KINDS] = {XN_RT_NODES, XN_RT_LEAVES, XN_RT_SUBS, XN_RT_SLOTS};
static const uint32_t kBytes[XN_RT_P_KINDS] = {2048u, 1024u, 32u, XN_RT_ENTRY_BYTES};
static const char *const kName[XN_RT_P_KINDS] = {"nodes", "leaves", "subs", "slots"};
static inline uint32_t *L1(XnRtState *s) { return s->words + XN_RT_L1_AT; }
static inline uint32_t *SUM(XnRtState *s) { return s->words + XN_RT_SUM_AT; }
static inline XnRtTwin *POOL(const XnRtState *s) { return (XnRtTwin *)((uint8_t *)s->words + XN_RT_ENT_OFF); }
static inline uint32_t *NODE(const XnRtState *s, uint32_t i) { return (uint32_t *)((uint8_t *)s->words + XN_RT_NODE_OFF) + ((size_t)i << 9); }
static inline uint16_t *LEAF(const XnRtState *s, uint32_t i) { return (uint16_t *)((uint8_t *)s->words + XN_RT_LEAF_OFF) + ((size_t)i << 9); }
static inline uint16_t *SUBP(const XnRtState *s, uint32_t i) { return (uint16_t *)((uint8_t *)s->words + XN_RT_SUB_OFF) + ((size_t)i << 4); }
static void *item(XnRtState *s, uint32_t k, uint32_t i) {
  return k == XN_RT_P_NODE ? (void *)NODE(s, i) : k == XN_RT_P_LEAF ? (void *)LEAF(s, i) : k == XN_RT_P_SUB ? (void *)SUBP(s, i) : (void *)(POOL(s) + i);
}
static int page_range(uint64_t va, uint64_t end, uint32_t *p0, uint32_t *p1) {  // [p0, p1) of aperture pages
  if (end <= va) return 0;
  uint64_t lo = va < XN_RT_BASE_VA ? XN_RT_BASE_VA : va, hi = end;
  if (hi > TOP_VA) hi = TOP_VA;
  if (lo >= hi) return 0;
  *p0 = (uint32_t)((lo - XN_RT_BASE_VA) >> 12), *p1 = (uint32_t)((hi - XN_RT_BASE_VA + 4095) >> 12);
  return 1;
}
void xnRtStateInit(XnRtState *s, void *mem) {
  memset(s, 0, sizeof *s);
  s->words = (uint32_t *)mem;
  int ok = 1;
  for (uint32_t k = 0; k < XN_RT_P_KINDS; k++) {
    s->cap[k] = kCap[k];
    s->free[k] = malloc((size_t)kCap[k] * 4), s->born[k] = calloc(kCap[k], 8), s->dead[k] = calloc(kCap[k], 8);
    if (!s->free[k] || !s->born[k] || !s->dead[k]) { ok = 0; continue; }
    for (uint32_t i = kCap[k] - 1; i >= 1; i--) s->free[k][s->nfree[k]++] = i;  // index 1 is taken first
  }
  uint32_t h = 1;
  while (h < 2u * XN_RT_SLOTS) h <<= 1;
  s->hid = calloc(h, 4), s->hslot = calloc(h, 4), s->gone = calloc(XN_RT_SLOTS, sizeof *s->gone);
  s->mark = calloc(XN_RT_SLOTS, 8), s->rm = calloc(XN_RT_SLOTS, 4), s->ns = calloc(XN_RT_SLOTS, 4);
  if (ok && s->hid && s->hslot && s->gone && s->mark && s->rm && s->ns) s->hcap = h;  // hcap 0: every apply is refused
}
void xnRtStateFree(XnRtState *s) {
  for (uint32_t k = 0; k < XN_RT_P_KINDS; k++) free(s->free[k]), free(s->born[k]), free(s->dead[k]);
  free(s->ret), free(s->hid), free(s->hslot), free(s->gone), free(s->mark), free(s->rm), free(s->ns);
  void *mem = s->words;
  memset(s, 0, sizeof *s);
  s->words = mem;
}
uint32_t xnRtInUse(const XnRtState *s, uint32_t kind) { return kind < XN_RT_P_KINDS && s->cap[kind] ? s->cap[kind] - 1u - s->nfree[kind] : 0; }

// id -> slot: linear probing, backward-shift delete.
static uint32_t hpos(const XnRtState *s, uint32_t id) { return (id * 2654435761u) & (s->hcap - 1u); }
uint32_t xnRtSlotOf(const XnRtState *s, uint32_t id) {
  if (!s->hcap) return 0;
  for (uint32_t i = hpos(s, id); s->hslot[i]; i = (i + 1u) & (s->hcap - 1u)) if (s->hid[i] == id) return s->hslot[i];
  return 0;
}
static void hput(XnRtState *s, uint32_t id, uint32_t slot) {
  uint32_t i = hpos(s, id);
  while (s->hslot[i] && s->hid[i] != id) i = (i + 1u) & (s->hcap - 1u);
  s->hid[i] = id, s->hslot[i] = slot;
}
static void hdel(XnRtState *s, uint32_t id) {
  const uint32_t m = s->hcap - 1u;
  uint32_t i = hpos(s, id);
  while (s->hslot[i] && s->hid[i] != id) i = (i + 1u) & m;
  if (!s->hslot[i]) return;
  s->hslot[i] = 0;
  for (uint32_t j = (i + 1u) & m; s->hslot[j]; j = (j + 1u) & m) {
    uint32_t k = hpos(s, s->hid[j]);
    if (((j - k) & m) >= ((j - i) & m)) { s->hid[i] = s->hid[j], s->hslot[i] = s->hslot[j], s->hslot[j] = 0, i = j; }  // k is not in (i, j]
  }
}
const XnRtTwin *xnRtSlotEntry(const XnRtState *s, uint32_t slot) { return slot && slot < XN_RT_SLOTS ? POOL(s) + slot : NULL; }
int xnRtFind(const XnRtState *s, uint32_t root, uint64_t va) {
  if (va < XN_RT_BASE_VA || va >= TOP_VA || root >= XN_RT_NODES) return -1;
  return xn_rt_find3(NODE(s, 0), LEAF(s, 0), SUBP(s, 0), POOL(s), root, va);
}

// Retire in GPU order.
void xnRtSetEnded(XnRtState *s, uint64_t ended) {
  if (ended > s->ended) s->ended = ended;
}
uint32_t xnRtStamp(XnRtState *s, uint64_t committed) {
  uint32_t n = 0;
  for (uint32_t k = 0; k < s->nret; k++)
    if (s->ret[k].ticket == XN_RT_UNSTAMPED) s->ret[k].ticket = committed, n++;
  return n;
}
static void push_free(XnRtState *s, uint32_t k, uint32_t i) {
  if (s->nfree[k] + 1u >= s->cap[k]) { s->overfree++; return; }
  s->free[k][s->nfree[k]++] = i;
}
static void prune(XnRtState *s) {  // a stamped item whose ticket ended is free
  uint32_t m = 0;
  for (uint32_t k = 0; k < s->nret; k++) {
    const XnRtRetired r = s->ret[k];
    if (r.ticket != XN_RT_UNSTAMPED && r.ticket <= s->ended) push_free(s, r.kind, r.idx);
    else s->ret[m++] = r;
  }
  s->nret = m;
}

// One apply: path copies under the working version V.
typedef struct {
  XnRtState *s;
  uint64_t V;
  uint32_t nret0, *jk, *ji, nj, capj, full;  // journal of allocations (rollback)
  char *why;
} Ap;
static int fresh(const Ap *a, uint32_t k, uint32_t i) { return a->s->born[k][i] == a->V && a->s->dead[k][i] == ALIVE; }
static uint32_t alloc(Ap *a, uint32_t k) {
  XnRtState *s = a->s;
  if (!s->nfree[k]) {
    if (!a->full) a->full = k + 1u;
    return 0;
  }
  if (a->nj == a->capj) {
    uint32_t c = a->capj ? a->capj * 2u : 256u, *jk = realloc(a->jk, (size_t)c * 4), *ji = jk ? realloc(a->ji, (size_t)c * 4) : NULL;
    if (jk) a->jk = jk;
    if (!jk || !ji) { if (!a->full) a->full = k + 1u; return 0; }
    a->ji = ji, a->capj = c;
  }
  uint32_t i = s->free[k][--s->nfree[k]];
  if (s->on_reuse) s->on_reuse(s->reuse_ctx, k, i, s->born[k][i], s->dead[k][i]);
  s->born[k][i] = a->V, s->dead[k][i] = ALIVE;
  a->jk[a->nj] = k, a->ji[a->nj++] = i;
  if (xnRtInUse(s, k) > s->used_hi[k]) s->used_hi[k] = xnRtInUse(s, k);
  return i;
}
// i stops being reachable in version V. A fresh item (never published) is free at once; an older one retires.
static int retire(Ap *a, uint32_t k, uint32_t i) {
  XnRtState *s = a->s;
  if (fresh(a, k, i)) { s->dead[k][i] = a->V; push_free(s, k, i); return 1; }
  s->dead[k][i] = a->V;
  if (s->nret == s->capret) {
    uint32_t c = s->capret ? s->capret * 2u : 1024u;
    XnRtRetired *r = realloc(s->ret, (size_t)c * sizeof *r);
    if (!r) { s->dead[k][i] = ALIVE; if (!a->full) a->full = k + 1u; return 0; }
    s->ret = r, s->capret = c;
  }
  s->ret[s->nret++] = (XnRtRetired){k, i, XN_RT_UNSTAMPED};
  return 1;
}
// *idx writable in V: 0 -> a zeroed fresh item; an older item -> a fresh copy (the older one retires).
static int cow(Ap *a, uint32_t k, uint32_t *idx) {
  if (*idx && fresh(a, k, *idx)) return 1;
  uint32_t n = alloc(a, k);
  if (!n) return 0;
  if (*idx) {
    memcpy(item(a->s, k, n), item(a->s, k, *idx), kBytes[k]);
    if (!retire(a, k, *idx)) return 0;
  } else memset(item(a->s, k, n), 0, kBytes[k]);
  a->s->copied += kBytes[k], a->s->copied_last += kBytes[k];
  *idx = n;
  return 1;
}
static int all_zero(const void *p, size_t bytes) {
  const uint64_t *q = p;
  for (size_t i = 0; i < bytes / 8; i++) if (q[i]) return 0;
  return 1;
}
static uint32_t blocks(uint64_t va, uint64_t end, uint32_t pg) {  // the 256 B blocks of page pg that [va, end) touches
  const uint64_t lo = XN_RT_BASE_VA + ((uint64_t)pg << 12);
  uint32_t m = 0;
  for (uint32_t b = 0; b < 16; b++) if (va < lo + 256u * (b + 1u) && lo + 256u * b < end) m |= 1u << b;
  return m;
}
static uint32_t leaf_slot(const XnRtState *s, uint32_t w) {  // a slot a non-zero leaf word names
  if (!(w & XN_RT_SHARED)) return w & XN_RT_SLOT_MASK;
  const uint16_t *b = SUBP(s, w & 0x7fffu);
  for (uint32_t i = 0; i < 16; i++) if (b[i]) return b[i];
  return 0;
}
static int conflict(Ap *a, uint32_t slot, uint32_t other) {
  const XnRtTwin *x = POOL(a->s) + slot, *y = POOL(a->s) + other;
  if (a->why)
    snprintf(a->why, 96, x->va < y->end && y->va < x->end ? "entries %u and %u overlap" : "entries %u and %u share a 256 B block", y->id, x->id);
  return 0;
}
static int tree_insert(Ap *a, uint32_t *root, uint32_t slot) {
  XnRtState *s = a->s;
  const uint64_t va = POOL(s)[slot].va, end = POOL(s)[slot].end;
  const uint32_t p0 = (uint32_t)((va - XN_RT_BASE_VA) >> 12), p1 = (uint32_t)((end - 1u - XN_RT_BASE_VA) >> 12);  // inclusive
  if (!cow(a, XN_RT_P_NODE, root)) return 0;
  for (uint32_t r = p0 >> 9; r <= p1 >> 9; r++) {  // 2 MiB regions
    uint32_t c = NODE(s, *root)[r >> 9];
    if (!cow(a, XN_RT_P_NODE, &c)) return 0;
    NODE(s, *root)[r >> 9] = c;
    uint32_t *w = &NODE(s, c)[r & 511u];
    const uint64_t rlo = XN_RT_BASE_VA + ((uint64_t)r << 21);
    if (va <= rlo && end >= rlo + (1u << 21)) {
      if (*w & XN_RT_HUGE) return conflict(a, slot, *w & XN_RT_SLOT_MASK);
      if (*w) for (uint32_t i = 0; i < 512; i++) if (LEAF(s, *w)[i]) return conflict(a, slot, leaf_slot(s, LEAF(s, *w)[i]));
      *w = XN_RT_HUGE | slot;
      continue;
    }
    if (*w & XN_RT_HUGE) return conflict(a, slot, *w & XN_RT_SLOT_MASK);
    uint32_t lf = *w;
    if (!cow(a, XN_RT_P_LEAF, &lf)) return 0;
    *w = lf;
    const uint32_t q0 = p0 > r << 9 ? p0 : r << 9, q1 = p1 < (r << 9) + 511u ? p1 : (r << 9) + 511u;
    for (uint32_t pg = q0; pg <= q1; pg++) {
      uint16_t *L = &LEAF(s, lf)[pg & 511u];
      const uint64_t plo = XN_RT_BASE_VA + ((uint64_t)pg << 12);
      if (va <= plo && end >= plo + 4096u) {  // the whole page
        if (*L) return conflict(a, slot, leaf_slot(s, *L));
        *L = (uint16_t)slot;
        continue;
      }
      if (!*L) { *L = (uint16_t)slot; continue; }  // the only twin on the page so far
      uint32_t sb = *L & XN_RT_SHARED ? *L & 0x7fffu : 0;
      if (!cow(a, XN_RT_P_SUB, &sb)) return 0;
      if (!(*L & XN_RT_SHARED)) {  // the page's single twin o becomes its blocks
        const uint32_t o = *L, m = blocks(POOL(s)[o].va, POOL(s)[o].end, pg);
        for (uint32_t b = 0; b < 16; b++) if (m >> b & 1u) SUBP(s, sb)[b] = (uint16_t)o;
      }
      *L = (uint16_t)(XN_RT_SHARED | sb);
      const uint32_t m = blocks(va, end, pg);
      for (uint32_t b = 0; b < 16; b++)
        if (m >> b & 1u) {
          if (SUBP(s, sb)[b]) return conflict(a, slot, SUBP(s, sb)[b]);
          SUBP(s, sb)[b] = (uint16_t)slot;
        }
    }
  }
  return 1;
}
static int tree_remove(Ap *a, uint32_t *root, uint32_t slot) {
  XnRtState *s = a->s;
  const uint64_t va = POOL(s)[slot].va, end = POOL(s)[slot].end;
  const uint32_t p0 = (uint32_t)((va - XN_RT_BASE_VA) >> 12), p1 = (uint32_t)((end - 1u - XN_RT_BASE_VA) >> 12);
  if (!*root) return 1;
  if (!cow(a, XN_RT_P_NODE, root)) return 0;
  for (uint32_t r = p0 >> 9; r <= p1 >> 9; r++) {
    uint32_t c = NODE(s, *root)[r >> 9];
    if (!c) continue;
    if (!cow(a, XN_RT_P_NODE, &c)) return 0;
    NODE(s, *root)[r >> 9] = c;
    uint32_t *w = &NODE(s, c)[r & 511u];
    if (*w & XN_RT_HUGE) {
      if ((*w & XN_RT_SLOT_MASK) == slot) *w = 0;
    } else if (*w) {
      uint32_t lf = *w;
      if (!cow(a, XN_RT_P_LEAF, &lf)) return 0;
      *w = lf;
      const uint32_t q0 = p0 > r << 9 ? p0 : r << 9, q1 = p1 < (r << 9) + 511u ? p1 : (r << 9) + 511u;
      for (uint32_t pg = q0; pg <= q1; pg++) {
        uint16_t *L = &LEAF(s, lf)[pg & 511u];
        if (*L == slot) { *L = 0; continue; }
        if (!(*L & XN_RT_SHARED)) continue;
        uint32_t sb = *L & 0x7fffu;
        if (!cow(a, XN_RT_P_SUB, &sb)) return 0;
        uint16_t *B = SUBP(s, sb);
        uint32_t one = 0, many = 0;
        for (uint32_t b = 0; b < 16; b++) {
          if (B[b] == slot) B[b] = 0;
          if (B[b] && one && B[b] != one) many = 1;
          if (B[b] && !one) one = B[b];
        }
        if (many) { *L = (uint16_t)(XN_RT_SHARED | sb); continue; }
        *L = (uint16_t)one;  // one twin left: it is the page's only twin again (0: none)
        if (!retire(a, XN_RT_P_SUB, sb)) return 0;
      }
      if (all_zero(LEAF(s, lf), 1024)) { *w = 0; if (!retire(a, XN_RT_P_LEAF, lf)) return 0; }
    }
    if (all_zero(NODE(s, c), 2048)) { NODE(s, *root)[r >> 9] = 0; if (!retire(a, XN_RT_P_NODE, c)) return 0; }
  }
  return 1;
}
static int page_used(const XnRtState *s, uint32_t root, uint32_t pg) {
  const uint32_t a = NODE(s, root)[pg >> 18], w = NODE(s, a)[(pg >> 9) & 511u];
  return (w & XN_RT_HUGE) || LEAF(s, w)[pg & 511u];
}
static void set_pages(XnRtState *s, uint64_t va, uint64_t end) {  // a word (32 pages) per store
  uint32_t p0, p1;
  if (!page_range(va, end, &p0, &p1)) return;
  for (uint32_t w = p0 >> 5; w <= (p1 - 1u) >> 5; w++) {
    const uint32_t lo = w << 5 > p0 ? w << 5 : p0, hi = (w << 5) + 32u < p1 ? (w << 5) + 32u : p1;
    const uint32_t m = (uint32_t)((hi - lo == 32u ? ~0ull : ((1ull << (hi - lo)) - 1u)) << (lo & 31u));
    __atomic_fetch_or(&L1(s)[w], m, __ATOMIC_RELAXED);
    __atomic_fetch_or(&SUM(s)[w >> 5], 1u << (w & 31u), __ATOMIC_RELEASE);
  }
}
static void clear_pages(XnRtState *s, uint32_t root, uint64_t va, uint64_t end) {  // except pages the tree still uses
  uint32_t p0, p1;
  if (!page_range(va, end, &p0, &p1)) return;
  for (uint32_t w = p0 >> 5; w <= (p1 - 1u) >> 5; w++) {
    const uint32_t lo = w << 5 > p0 ? w << 5 : p0, hi = (w << 5) + 32u < p1 ? (w << 5) + 32u : p1;
    uint32_t m = 0;
    for (uint32_t p = lo; p < hi; p++) if (!page_used(s, root, p)) m |= 1u << (p & 31u);
    if (m && !__atomic_and_fetch(&L1(s)[w], ~m, __ATOMIC_RELEASE))
      __atomic_fetch_and(&SUM(s)[w >> 5], ~(1u << (w & 31u)), __ATOMIC_RELEASE);
  }
}
uint32_t xnRtPagesSet(const XnRtState *s, uint64_t va, uint64_t end) {
  uint32_t p0, p1, n = 0;
  if (!page_range(va, end, &p0, &p1)) return 0;
  const uint32_t *l1 = s->words + XN_RT_L1_AT;
  for (uint32_t p = p0; p < p1; p++) n += (__atomic_load_n(&l1[p >> 5], __ATOMIC_RELAXED) >> (p & 31)) & 1u;
  return n;
}
uint32_t xnRtFlushed(XnRtState *s, const uint32_t *ids, uint32_t n) {
  uint32_t m = 0;
  for (uint32_t k = 0; k < n; k++) {
    const uint32_t slot = xnRtSlotOf(s, ids[k]);
    if (slot) __atomic_fetch_or(&XN_RT_FLAGS(&POOL(s)[slot]), XN_RT_FL_FLUSHED, __ATOMIC_RELEASE), m++;
  }
  return m;
}

int xnRtApply(XnRtState *s, const XnRtTwin *add, uint32_t nadd, const uint32_t *drop, uint32_t ndrop, int drop_all, char why[96]) {
  if (why) why[0] = 0;
  s->ngone = 0, s->copied_last = 0;
  if (!s->hcap) { if (why) snprintf(why, 96, "out of memory"); return 0; }
  for (uint32_t k = 0; k < nadd; k++) {
    if (add[k].end <= add[k].va) { if (why) snprintf(why, 96, "entry %u: empty range", add[k].id); return 0; }
    if (add[k].va < XN_RT_BASE_VA || add[k].end > TOP_VA) { if (why) snprintf(why, 96, "entry %u: outside the aperture", add[k].id); return 0; }
    for (uint32_t j = 0; j < k; j++)
      if (add[j].id == add[k].id) { if (why) snprintf(why, 96, "entry %u: added twice", add[k].id); return 0; }
  }
  if (s->gpu_order) prune(s);
  Ap a = {.s = s, .V = s->versions + 1u, .nret0 = s->nret, .why = why};
  uint32_t r = s->root, nrm = 0, nns = 0;
  // the entries this version drops or replaces
  if (drop_all) {
    for (uint32_t i = 0; i < s->hcap; i++) if (s->hslot[i]) s->mark[s->hslot[i]] = a.V, s->rm[nrm++] = s->hslot[i];
  } else {
    for (uint32_t pass = 0; pass < 2; pass++)
      for (uint32_t k = 0; k < (pass ? nadd : ndrop); k++) {
        const uint32_t slot = xnRtSlotOf(s, pass ? add[k].id : drop[k]);
        if (slot && s->mark[slot] != a.V) s->mark[slot] = a.V, s->rm[nrm++] = slot;
      }
  }
  int ok = 1;
  for (uint32_t k = 0; ok && k < nrm; k++) {  // the slot may be reused by an add below once retired (--neg rules): read it first
    const XnRtTwin *t = POOL(s) + s->rm[k];
    s->gone[s->ngone++] = (XnRtGone){t->id, t->tex, t->va, t->end};
    ok = tree_remove(&a, &r, s->rm[k]) && retire(&a, XN_RT_P_SLOT, s->rm[k]);
  }
  for (uint32_t k = 0; ok && k < nadd; k++) {
    const uint32_t slot = alloc(&a, XN_RT_P_SLOT);
    ok = slot != 0;
    if (!ok) break;
    POOL(s)[slot] = add[k];
    XN_RT_FLAGS(&POOL(s)[slot]) = 0;  // a fresh entry: not flushed
    s->copied += XN_RT_ENTRY_BYTES, s->copied_last += XN_RT_ENTRY_BYTES;
    s->ns[nns++] = slot;
    ok = tree_insert(&a, &r, slot);
  }
  if (ok && r && all_zero(NODE(s, r), 2048)) ok = retire(&a, XN_RT_P_NODE, r), r = 0;
  if (!ok) {  // nothing published: free what this apply allocated, un-retire what it retired
    for (uint32_t k = 0; k < a.nj; k++)
      if (fresh(&a, a.jk[k], a.ji[k])) s->dead[a.jk[k]][a.ji[k]] = a.V, push_free(s, a.jk[k], a.ji[k]);
    for (uint32_t k = a.nret0; k < s->nret; k++) s->dead[s->ret[k].kind][s->ret[k].idx] = ALIVE;
    s->nret = a.nret0;
    for (uint32_t k = 0; k < nrm; k++) s->mark[s->rm[k]] = 0;
    s->ngone = 0;
    if (a.full) {
      s->refused_full[a.full - 1u]++;
      if (why) snprintf(why, 96, "pool full: %s %u of %u in use (%u retiring, ended %llu)", kName[a.full - 1u], xnRtInUse(s, a.full - 1u),
                        kCap[a.full - 1u] - 1u, s->nret, (unsigned long long)s->ended);
    }
    free(a.jk), free(a.ji);
    s->copied -= s->copied_last, s->copied_last = 0;
    return 0;
  }
  free(a.jk), free(a.ji);
  __atomic_store_n(&s->root, r, __ATOMIC_RELEASE);  // the version every ticket encoded from now latches
  if (!s->gpu_order || s->neg_nodes) {  // the --neg rules: what this apply retired is free for the next one, unstamped
    uint32_t m = a.nret0;
    for (uint32_t k = a.nret0; k < s->nret; k++)
      if (!s->gpu_order || s->ret[k].kind != XN_RT_P_SLOT) push_free(s, s->ret[k].kind, s->ret[k].idx);
      else s->ret[m++] = s->ret[k];
    s->nret = m;
  }
  s->versions = a.V;
  if (s->copied_last > s->copied_max) s->copied_max = s->copied_last;
  for (uint32_t k = 0; k < s->ngone; k++) hdel(s, s->gone[k].id), s->live--, s->live_bytes -= s->gone[k].end - s->gone[k].va;
  for (uint32_t k = 0; k < nns; k++) {
    const XnRtTwin *t = POOL(s) + s->ns[k];
    hput(s, t->id, s->ns[k]);
    s->live++, s->live_bytes += t->end - t->va;
  }
  for (uint32_t k = 0; k < nns; k++) set_pages(s, POOL(s)[s->ns[k]].va, POOL(s)[s->ns[k]].end);
  for (uint32_t k = 0; k < s->ngone; k++) clear_pages(s, r, s->gone[k].va, s->gone[k].end);
  return 1;
}

// The poison fill's footprint and its jobs.
uint32_t xnRtPoisonRanges(const uint64_t *va, const uint64_t *bytes, uint32_t n, XnRtRange *out, uint32_t max, char why[96]) {
  if (why) why[0] = 0;
  XnRtRange *r = calloc((size_t)n + 1, sizeof *r);
  if (!r) { if (why) snprintf(why, 96, "out of memory"); return 0; }
  uint32_t m = 0;
  for (uint32_t k = 0; k < n; k++)
    if (bytes[k]) r[m++] = (XnRtRange){va[k], va[k] + bytes[k]};
  for (uint32_t i = 1; i < m; i++)  // insertion sort by va (a twin has few export jobs)
    for (uint32_t j = i; j > 0 && r[j].va < r[j - 1].va; j--) { XnRtRange t = r[j]; r[j] = r[j - 1], r[j - 1] = t; }
  uint32_t o = 0;
  for (uint32_t k = 0; k < m; k++) {
    if (o && r[k].va <= r[o - 1].end) { if (r[k].end > r[o - 1].end) r[o - 1].end = r[k].end; }
    else r[o++] = r[k];
  }
  if (!o && why) snprintf(why, 96, "no export bytes");
  for (uint32_t k = 0; k < o; k++)
    if (r[k].va % XN_RT_FILL_ALIGN || r[k].end % XN_RT_FILL_ALIGN) {
      if (why) snprintf(why, 96, "footprint [0x%llx, 0x%llx) is not 256 B aligned and sized", (unsigned long long)r[k].va,
                        (unsigned long long)r[k].end);
      o = 0;
      break;
    }
  for (uint32_t k = 0; k < o && k < max; k++) out[k] = r[k];
  free(r);
  return o;
}
uint32_t xnRtPoisonJobs(const XnRtRange *r, uint32_t n, uint32_t handle, void *out_jobs, uint32_t max) {
  GpuConvertJob *out = out_jobs;
  for (uint32_t k = 0; k < n && k < max; k++) {
    memset(&out[k], 0, sizeof out[k]);
    out[k].kernel = XN_RT_CONV_POISON, out[k].texture = handle, out[k].to_title = 1;
    out[k].va = r[k].va, out[k].bytes = r[k].end - r[k].va;
  }
  return n;
}

// The PX4 check.
static XnRtPx4Ent *px4_slot(XnRtPx4 *p, uint32_t id, int make) {
  const uint32_t key = id + 1u;  // 0 = never used
  uint32_t h = (key * 2654435761u) & (XN_RT_PX4_SLOTS - 1u), reuse = XN_RT_PX4_SLOTS;
  for (uint32_t k = 0; k < XN_RT_PX4_SLOTS; k++, h = (h + 1u) & (XN_RT_PX4_SLOTS - 1u)) {
    XnRtPx4Ent *e = &p->e[h];
    if (e->id == key) return e;
    if (reuse == XN_RT_PX4_SLOTS && !e->fill && !e->flush) reuse = h;  // an idle slot (its key may be stale)
    if (!e->id) break;
  }
  if (!make || reuse == XN_RT_PX4_SLOTS) return NULL;
  // Reusing an idle slot never empties a probe chain, so every live key stays reachable.
  p->e[reuse] = (XnRtPx4Ent){key, 0, 0};
  return &p->e[reuse];
}
uint32_t xnRtPx4Issue(XnRtPx4 *p, int kind, const uint32_t *ids, uint32_t n) {
  uint32_t v = 0;
  for (uint32_t k = 0; k < n; k++) {
    XnRtPx4Ent *e = px4_slot(p, ids[k], 1);
    if (!e) { p->overflow++; continue; }
    if (kind == XN_RT_PX4_FILL ? e->flush != 0 : e->fill != 0) {
      if (!p->violations) p->first_id = ids[k], p->first_kind = (uint32_t)kind;
      p->violations++, v++;
    }
    if (kind == XN_RT_PX4_FILL) e->fill++;
    else e->flush++;
  }
  return v;
}
void xnRtPx4Done(XnRtPx4 *p, int kind, const uint32_t *ids, uint32_t n) {
  for (uint32_t k = 0; k < n; k++) {
    XnRtPx4Ent *e = px4_slot(p, ids[k], 0);
    if (!e) continue;
    if (kind == XN_RT_PX4_FILL) { if (e->fill) e->fill--; }
    else if (e->flush) e->flush--;
  }
}
