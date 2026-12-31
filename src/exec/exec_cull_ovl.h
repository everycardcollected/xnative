// exec_cull_ovl.h: the model behind XNATIVE_CULL_OVERLAP, shared by exec_metal.m and test_exec_cull_overlap.c. Pure C, no Metal.
// It lets a compute / copy consumer C run without waiting for the render passes P still unwaited by compute (the render bits of
// prevDirtyForDisp / prevDirtyForBlit), when C provably cannot race any such P. It decides only whether the render part of a request may
// be dropped for one consumer; a request whose proof fails is handed back unchanged.
// Access sets (XnAcc). Buffers are guest-VA ranges, textures are storage-root keys. Each of {buf_r, buf_w, tex_r, tex_w} is exact (a
// list) or unbounded (*_all). Buffer overflow merges the two closest ranges (a superset, still sound); texture overflow sets the class's
// *_all bit.
// Proof for one unwaited pass P and consumer C (Bernstein):
// RAW  W(P) ∩ R(C) = ∅   exact sets; an unbounded side fails (inexact_p / inexact_c)
// WAW  W(P) ∩ W(C) = ∅   likewise
// WAR  R(P) ∩ W(C) = ∅   P's listed reads (indirect args, counts, indices) are always checked. Its unbounded part (bindless GLOBAL_HEAP /
// GPU-resolved descriptors) is waived only while P's window is open: no guest barrier ordered {G,P} before {C,COPY} since P. The console
// orders nothing then either. Once a guest barrier closes the window, it may protect a bindless read, so the unbounded part counts.
// U (the unwaited passes) holds up to XN_CO_U_CAP passes; overflow, an untracked producer (ticket edge, cross-queue sync, a deferred
// clear) or a jobs batch since P fails every proof.
// An XnCo belongs to one executor and is driven only on its encode thread (no shared state, no atomics).
#ifndef XNATIVE_EXEC_CULL_OVL_H
#define XNATIVE_EXEC_CULL_OVL_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Test-only negative controls. Production builds leave XN_CO_NEG at 0, so every branch below folds away.
#ifndef XN_CO_NEG
#define XN_CO_NEG 0u
#endif
enum {
  XN_CO_NEG_WAR = 1u, XN_CO_NEG_RAW = 2u, XN_CO_NEG_WAW = 4u, XN_CO_NEG_LBL = 8u,
  XN_CO_NEG_MERGE = 16u, // overflow drops the newest range instead of merging (unsound)
  XN_CO_NEG_TEX = 32u,   // ignore texture root-key hazards
  XN_CO_NEG_SL = 64u,    // ignore SharedLinear tex_*_all -> buf_*_all widening
  XN_CO_NEG_P_ALIAS = 128u, // ignore producer p->a.alias check in xn_co_prove_pass
  XN_CO_NEG_PLACE = 2048u,      // what is asked for in a skipped pass's place counts as the later barrier's own
};

#define XN_CO_U_CAP 16u
#define XN_CO_NRANGE 8u
#define XN_CO_NTEX 16u

typedef struct { uint64_t lo, hi; } XnCoRange; // [lo, hi)

typedef struct {
  uint8_t buf_r_all, buf_w_all, tex_r_all, tex_w_all; // unbounded classes
  uint8_t nbr, nbw, ntr, ntw;
  uint8_t alias;                                      // a range has no single backing (MULTI_VA / unbacked)
  uint8_t pad[7];
  XnCoRange br[XN_CO_NRANGE], bw[XN_CO_NRANGE];
  uint64_t tr[XN_CO_NTEX], tw[XN_CO_NTEX];
} XnAcc;

enum {
  XN_CO_OK = 0,
  XN_CO_F_WAR, XN_CO_F_RAW, XN_CO_F_WAW, XN_CO_F_INEXACT_P, XN_CO_F_INEXACT_C,
  XN_CO_F_ALIAS, XN_CO_F_JOBS, XN_CO_F_OVF,
  XN_CO_F_N
};

static inline void xn_acc_clear(XnAcc *a) { memset(a, 0, sizeof *a); }
static inline void xn_acc_set_all(XnAcc *a) { a->buf_r_all = a->buf_w_all = a->tex_r_all = a->tex_w_all = 1u; }
// A packed GLOBAL_HEAP dispatch counts as writing memory unless its global read-only proof holds.
static inline int xn_co_global_may_write(int is_global, int abi_may_write,
                                         int pack_runs, int pack_ro_proven, int split_on) {
  if (!is_global) return 0;
  if (pack_runs && !pack_ro_proven) return 1;
  return split_on ? abi_may_write : 1;
}

// Resolve a raw/structured/typed buffer V# into a bounded guest-VA range [va, va + bytes). Returns 1 on null descriptor (*bytes = 0) or
// provably bounded range; 0 on unbounded / invalid V# (caller must fail closed to buf_r_all / buf_w_all). Matches bd_coll_nb: rejects oob
// == 1 (OOB_SELECT_INDEX_ONLY: offset is unchecked, shader room = ~0u) unless idxen_only != 0 && stride != 0 (proven `0 idxen` D3D12
// typed buffer), rejects oob == 2 (OOB_SELECT_DISABLED), and rejects oob == 3 with stride != 0.
static inline int xn_co_vsharp_range_ex(const uint32_t w[4], int idxen_only, uint64_t *va, uint64_t *bytes) {
  *va = 0ull; *bytes = 0ull;
  if ((w[0] | w[1] | w[2] | w[3]) == 0u || w[2] == 0u) return 1;
  uint64_t bva = (uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32);
  uint32_t stride = (w[1] >> 16) & 0x3fffu, num_rec = w[2], oob = (w[3] >> 28) & 3u;
  if ((w[1] >> 31) || ((w[3] >> 23) & 1u) || oob == 2u ||
      (oob == 1u && (!idxen_only || stride == 0u)) || (oob == 3u && stride != 0u) || (bva & 3ull)) return 0;
  uint64_t m = bva & 0xffffffffffull;
  uint32_t band = (uint32_t)(m >> 30);
  if (((bva >> 40) & 0xffull) == 0xc5ull || (band - 512u) >= 508u) return 0;
  uint64_t total = stride ? (uint64_t)num_rec * (uint64_t)stride : (uint64_t)num_rec;
  if (total == 0ull || total > 0x7fffff00ull || total > 0xff00000000ull - m) return 0;
  *va = m; *bytes = (total + 3ull) & ~3ull;
  return 1;
}
static inline int xn_co_vsharp_range(const uint32_t w[4], uint64_t *va, uint64_t *bytes) {
  return xn_co_vsharp_range_ex(w, 0, va, bytes);
}

// Insert [lo, hi) into a sorted, disjoint list of at most cap ranges. Touching or overlapping ranges coalesce; when
// the list would exceed cap, the two closest neighbours merge (a superset). Never loses coverage.
static inline void xn_co_range_add(XnCoRange *v, uint8_t *n, uint32_t cap, uint64_t lo, uint64_t hi) {
  if (lo >= hi || cap == 0u) return;
  XnCoRange t[XN_CO_NRANGE + 1u];
  uint32_t k = 0u, m = *n;
  if (m > cap) m = cap;
  uint32_t i = 0u;
  while (i < m && v[i].lo < lo) t[k++] = v[i++];
  t[k++] = (XnCoRange){lo, hi};
  while (i < m) t[k++] = v[i++];
  // coalesce
  uint32_t w = 0u;
  for (uint32_t j = 0; j < k; j++) {
    if (w > 0u && t[j].lo <= t[w - 1u].hi) {
      if (t[j].hi > t[w - 1u].hi) t[w - 1u].hi = t[j].hi;
    } else {
      t[w++] = t[j];
    }
  }
  if (w > cap) {
    if (XN_CO_NEG & XN_CO_NEG_MERGE) {
      uint32_t d = 0u;
      for (uint32_t j = 0; j < w; j++) if (t[j].lo == lo && t[j].hi == hi) { d = j; break; }
      for (uint32_t j = d; j + 1u < w; j++) t[j] = t[j + 1u];
      w--;
    } else {
      uint32_t best = 0u;
      uint64_t gap = UINT64_MAX;
      for (uint32_t j = 0; j + 1u < w; j++) {
        uint64_t g = t[j + 1u].lo - t[j].hi;
        if (g < gap) { gap = g; best = j; }
      }
      t[best].hi = t[best + 1u].hi;
      for (uint32_t j = best + 1u; j + 1u < w; j++) t[j] = t[j + 1u];
      w--;
    }
  }
  memcpy(v, t, (size_t)w * sizeof *t);
  *n = (uint8_t)w;
}
static inline void xn_acc_buf_r(XnAcc *a, uint64_t lo, uint64_t hi) { xn_co_range_add(a->br, &a->nbr, XN_CO_NRANGE, lo, hi); }
static inline void xn_acc_buf_w(XnAcc *a, uint64_t lo, uint64_t hi) { xn_co_range_add(a->bw, &a->nbw, XN_CO_NRANGE, lo, hi); }
static inline void xn_co_key_add(uint64_t *v, uint8_t *n, uint8_t *all, uint64_t key) {
  for (uint32_t i = 0; i < *n; i++) if (v[i] == key) return;
  if (*n < XN_CO_NTEX) v[(*n)++] = key;
  else *all = 1u;
}
static inline void xn_acc_tex_r(XnAcc *a, uint64_t key) { xn_co_key_add(a->tr, &a->ntr, &a->tex_r_all, key); }
static inline void xn_acc_tex_w(XnAcc *a, uint64_t key) { xn_co_key_add(a->tw, &a->ntw, &a->tex_w_all, key); }
static inline void xn_acc_union(XnAcc *d, const XnAcc *s) {
  d->buf_r_all |= s->buf_r_all; d->buf_w_all |= s->buf_w_all; d->tex_r_all |= s->tex_r_all; d->tex_w_all |= s->tex_w_all;
  d->alias |= s->alias;
  for (uint32_t i = 0; i < s->nbr; i++) xn_acc_buf_r(d, s->br[i].lo, s->br[i].hi);
  for (uint32_t i = 0; i < s->nbw; i++) xn_acc_buf_w(d, s->bw[i].lo, s->bw[i].hi);
  for (uint32_t i = 0; i < s->ntr; i++) xn_acc_tex_r(d, s->tr[i]);
  for (uint32_t i = 0; i < s->ntw; i++) xn_acc_tex_w(d, s->tw[i]);
}

static inline int xn_co_ranges_hit(const XnCoRange *a, uint32_t na, const XnCoRange *b, uint32_t nb) {
  for (uint32_t i = 0; i < na; i++)
    for (uint32_t j = 0; j < nb; j++)
      if (a[i].lo < b[j].hi && b[j].lo < a[i].hi) return 1;
  return 0;
}
static inline int xn_co_keys_hit(const uint64_t *a, uint32_t na, const uint64_t *b, uint32_t nb) {
  for (uint32_t i = 0; i < na; i++)
    for (uint32_t j = 0; j < nb; j++)
      if (a[i] == b[j]) return 1;
  return 0;
}
// One class against another: 0 disjoint, 1 exact overlap, 2 the producer side is unbounded, 3 the consumer side is.
static inline int xn_co_cls_buf(const XnCoRange *p, uint32_t np, uint32_t pall, const XnCoRange *c, uint32_t nc, uint32_t call) {
  if (!(np || pall) || !(nc || call)) return 0;
  if (pall) return 2;
  if (call) return 3;
  return xn_co_ranges_hit(p, np, c, nc);
}
static inline int xn_co_cls_tex(const uint64_t *p, uint32_t np, uint32_t pall, const uint64_t *c, uint32_t nc, uint32_t call) {
  if (XN_CO_NEG & XN_CO_NEG_TEX) return 0;
  if (!(np || pall) || !(nc || call)) return 0;
  if (pall) return 2;
  if (call) return 3;
  return xn_co_keys_hit(p, np, c, nc);
}
static inline uint32_t xn_co_cls_reason(int k, uint32_t exact_reason) {
  return k == 1 ? exact_reason : k == 2 ? XN_CO_F_INEXACT_P : XN_CO_F_INEXACT_C;
}

// One unwaited render pass.
typedef struct {
  XnAcc a;          // R(P) / W(P). R(P)'s *_all bits are the pass's bindless reads (always set by the engine).
  uint8_t tracked;  // 0: W(P) unknown (an xnative render encoder, a deferred tail, an unanalysed pass)
  uint8_t window;   // 1 until a guest barrier orders {G,P} before {C,COPY}
  uint8_t jobs;     // a t_jobs batch ran since P (R6: it waits on every dirty stage, P included)
  uint8_t skip[2];  // per side: a consumer went ahead without waiting for P (xn_co_chain)
  uint8_t pad[3];
  uint64_t ticket;
  uint32_t op, pad2;
  uint64_t after[2]; // per side: compute / copy stages the game ordered before P (xn_co_note_to_draw)
  uint64_t lost[2];  // of these, what the note shared by all queues did not have (XnCoOwed)
} XnCoPass;

// The unbounded part of R(P) counts in the WAR test once the window is closed.
static inline int xn_co_pass_reads_count(const XnCoPass *p) {
  return !p->window;
}
static inline uint32_t xn_co_prove_pass_ex(const XnCoPass *p, const XnAcc *c, int sl_active) {
  if (!p->tracked) return XN_CO_F_INEXACT_P;
  if (p->a.alias && !(XN_CO_NEG & XN_CO_NEG_P_ALIAS)) return XN_CO_F_ALIAS;
  if (p->jobs) return XN_CO_F_JOBS;
  // When SharedLinear textures exist, an unbounded texture class (tex_r_all / tex_w_all, including XN_CO_NTEX overflow or unresolved T#)
  // may include a SharedLinear texture backed by guest buffer memory, so it also widens the corresponding buffer class.
  const int sl = sl_active && !(XN_CO_NEG & XN_CO_NEG_SL);
  const uint32_t p_bw_all = p->a.buf_w_all | (sl ? p->a.tex_w_all : 0u);
  const uint32_t p_br_all = p->a.buf_r_all | (sl ? p->a.tex_r_all : 0u);
  const uint32_t c_br_all = c->buf_r_all | (sl ? c->tex_r_all : 0u);
  const uint32_t c_bw_all = c->buf_w_all | (sl ? c->tex_w_all : 0u);
  int k;
  if (!(XN_CO_NEG & XN_CO_NEG_RAW)) {
    if ((k = xn_co_cls_buf(p->a.bw, p->a.nbw, p_bw_all, c->br, c->nbr, c_br_all))) return xn_co_cls_reason(k, XN_CO_F_RAW);
    if ((k = xn_co_cls_tex(p->a.tw, p->a.ntw, p->a.tex_w_all, c->tr, c->ntr, c->tex_r_all))) return xn_co_cls_reason(k, XN_CO_F_RAW);
  }
  if (!(XN_CO_NEG & XN_CO_NEG_WAW)) {
    if ((k = xn_co_cls_buf(p->a.bw, p->a.nbw, p_bw_all, c->bw, c->nbw, c_bw_all))) return xn_co_cls_reason(k, XN_CO_F_WAW);
    if ((k = xn_co_cls_tex(p->a.tw, p->a.ntw, p->a.tex_w_all, c->tw, c->ntw, c->tex_w_all))) return xn_co_cls_reason(k, XN_CO_F_WAW);
  }
  if (!(XN_CO_NEG & XN_CO_NEG_WAR)) {
    // Listed reads: always. The unbounded part: only once the window is closed.
    const int rc = xn_co_pass_reads_count(p);
    uint32_t pall_b = rc ? p_br_all : 0u, pall_t = rc ? p->a.tex_r_all : 0u;
    if ((k = xn_co_cls_buf(p->a.br, p->a.nbr, pall_b, c->bw, c->nbw, c_bw_all))) return k == 3 ? XN_CO_F_INEXACT_C : XN_CO_F_WAR;
    if ((k = xn_co_cls_tex(p->a.tr, p->a.ntr, pall_t, c->tw, c->ntw, c->tex_w_all))) return k == 3 ? XN_CO_F_INEXACT_C : XN_CO_F_WAR;
  }
  return XN_CO_OK;
}
static inline uint32_t xn_co_prove_pass(const XnCoPass *p, const XnAcc *c) {
  return xn_co_prove_pass_ex(p, c, 0);
}

// Diagnosis of an inexact failure; xn_co_prove never reads it. Every class of every pass is evaluated, so the mask says whether narrowing
// one side could ever prove the pair, or whether an exact overlap sits behind the inexact class that failed first. An empty side never
// fails a class: inexactness only fails a class whose other side is non-empty.
enum {
  XN_CO_D_RAW_B = 1u << 0,   // exact overlap W_buf(P) & R_buf(C)
  XN_CO_D_RAW_T = 1u << 1,   // exact overlap W_tex(P) & R_tex(C)
  XN_CO_D_WAW_B = 1u << 2,
  XN_CO_D_WAW_T = 1u << 3,
  XN_CO_D_WAR_B = 1u << 4,   // exact overlap of P's listed reads with W_buf(C)
  XN_CO_D_WAR_T = 1u << 5,
  XN_CO_D_P_BUFW = 1u << 6,  // P may store to any buffer (vs a non-empty C buffer class)
  XN_CO_D_P_TEXW = 1u << 7,  // P may store to any texture (vs a non-empty C texture class)
  XN_CO_D_P_RALL = 1u << 8,  // P's bindless reads, window closed (vs a non-empty W(C))
  XN_CO_D_C_BUFR = 1u << 9,  // C may read any buffer (vs a non-empty W_buf(P))
  XN_CO_D_C_TEXR = 1u << 10, // C may read any texture (vs W_tex(P), e.g. P's attachments)
  XN_CO_D_C_BUFW = 1u << 11, // C may write any buffer (vs W_buf(P) or P's reads)
  XN_CO_D_C_TEXW = 1u << 12, // C may write any texture
  XN_CO_D_P_UNTRACKED = 1u << 13, // U untracked, or a pass with W(P) unknown
  XN_CO_D_JOBS = 1u << 14,
  XN_CO_D_C_NULL = 1u << 15,      // the consumer has no access set
  XN_CO_D_N = 16u
};
#define XN_CO_D_EXACT (XN_CO_D_RAW_B | XN_CO_D_RAW_T | XN_CO_D_WAW_B | XN_CO_D_WAW_T | XN_CO_D_WAR_B | XN_CO_D_WAR_T)
#define XN_CO_D_P (XN_CO_D_P_BUFW | XN_CO_D_P_TEXW | XN_CO_D_P_RALL)
#define XN_CO_D_C (XN_CO_D_C_BUFR | XN_CO_D_C_TEXR | XN_CO_D_C_BUFW | XN_CO_D_C_TEXW)
static inline const char *xn_co_diag_name(uint32_t bit) {
  static const char *const n[XN_CO_D_N] = {"raw_b", "raw_t", "waw_b", "waw_t", "war_b", "war_t", "p_bufw", "p_texw",
                                           "p_rall", "c_bufr", "c_texr", "c_bufw", "c_texw", "p_untracked", "jobs", "c_null"};
  return bit < XN_CO_D_N ? n[bit] : "?";
}
// One class: both sides non-empty -> the unbounded side's bit(s), or the exact bit when both are exact and overlap.
static inline uint32_t xn_co_diag_cls(uint32_t np, uint32_t pall, uint32_t nc, uint32_t call, int exact_hit,
                                      uint32_t bit_exact, uint32_t bit_p, uint32_t bit_c) {
  if (!(np || pall) || !(nc || call)) return 0u;
  uint32_t m = 0u;
  if (pall) m |= bit_p;
  if (call) m |= bit_c;
  if (!pall && !call && exact_hit) m |= bit_exact;
  return m;
}
static inline uint32_t xn_co_diag_pass(const XnCoPass *p, const XnAcc *c) {
  if (!c) return XN_CO_D_C_NULL;
  uint32_t m = 0u;
  if (!p->tracked) m |= XN_CO_D_P_UNTRACKED;
  if (p->jobs) m |= XN_CO_D_JOBS;
  const XnAcc *a = &p->a;
  m |= xn_co_diag_cls(a->nbw, a->buf_w_all, c->nbr, c->buf_r_all, xn_co_ranges_hit(a->bw, a->nbw, c->br, c->nbr),
                      XN_CO_D_RAW_B, XN_CO_D_P_BUFW, XN_CO_D_C_BUFR);
  m |= xn_co_diag_cls(a->ntw, a->tex_w_all, c->ntr, c->tex_r_all, xn_co_keys_hit(a->tw, a->ntw, c->tr, c->ntr),
                      XN_CO_D_RAW_T, XN_CO_D_P_TEXW, XN_CO_D_C_TEXR);
  m |= xn_co_diag_cls(a->nbw, a->buf_w_all, c->nbw, c->buf_w_all, xn_co_ranges_hit(a->bw, a->nbw, c->bw, c->nbw),
                      XN_CO_D_WAW_B, XN_CO_D_P_BUFW, XN_CO_D_C_BUFW);
  m |= xn_co_diag_cls(a->ntw, a->tex_w_all, c->ntw, c->tex_w_all, xn_co_keys_hit(a->tw, a->ntw, c->tw, c->ntw),
                      XN_CO_D_WAW_T, XN_CO_D_P_TEXW, XN_CO_D_C_TEXW);
  const int rc = xn_co_pass_reads_count(p);
  const uint32_t rb = rc ? a->buf_r_all : 0u, rt = rc ? a->tex_r_all : 0u;
  m |= xn_co_diag_cls(a->nbr, rb, c->nbw, c->buf_w_all, xn_co_ranges_hit(a->br, a->nbr, c->bw, c->nbw),
                      XN_CO_D_WAR_B, XN_CO_D_P_RALL, XN_CO_D_C_BUFW);
  m |= xn_co_diag_cls(a->ntr, rt, c->ntw, c->tex_w_all, xn_co_keys_hit(a->tr, a->ntr, c->tw, c->ntw),
                      XN_CO_D_WAR_T, XN_CO_D_P_RALL, XN_CO_D_C_TEXW);
  return m;
}

typedef struct {
  XnCoPass p[XN_CO_U_CAP];
  uint32_t n;
  uint8_t ovf, untracked;         // ovf: a pass could not be recorded (fails every proof; unused while merging works)
  uint8_t pad[2];
  uint32_t merged;                // passes folded into the newest entry because U was full
} XnCoU;

static inline void xn_co_u_reset(XnCoU *u) {
  u->n = 0u; u->ovf = 0u; u->untracked = 0u; u->merged = 0u;
}
// A full U folds the new pass into its newest entry: the union of the access sets (a superset), the window open only if both were, jobs
// if either, tracked only if both. Proving against the union proves against each pass.
static inline void xn_co_u_push(XnCoU *u, const XnCoPass *p) {
  if (u->n < XN_CO_U_CAP) {
    u->p[u->n++] = *p;
    return;
  }
  if (u->n == 0u) { u->ovf = 1u; return; }
  XnCoPass *q = &u->p[u->n - 1u];
  xn_acc_union(&q->a, &p->a);
  q->window = (uint8_t)(q->window & p->window);
  q->jobs = (uint8_t)(q->jobs | p->jobs);
  q->tracked = (uint8_t)(q->tracked & p->tracked);
  q->skip[0] |= p->skip[0]; q->skip[1] |= p->skip[1];
  q->after[0] |= p->after[0]; q->after[1] |= p->after[1];
  q->lost[0] |= p->lost[0]; q->lost[1] |= p->lost[1];
  u->merged++;
}
static inline void xn_co_u_close_window(XnCoU *u) { for (uint32_t i = 0; i < u->n; i++) u->p[i].window = 0u; }
static inline void xn_co_u_jobs(XnCoU *u) { for (uint32_t i = 0; i < u->n; i++) u->p[i].jobs = 1u; }

// The OR of xn_co_diag_pass over U (and the U-level states), for a failed proof.
static inline uint32_t xn_co_diag(const XnCoU *u, const XnAcc *c) {
  if (!c) return XN_CO_D_C_NULL;
  uint32_t m = (u->untracked || u->ovf) ? XN_CO_D_P_UNTRACKED : 0u;
  for (uint32_t i = 0; i < u->n; i++) m |= xn_co_diag_pass(&u->p[i], c);
  return m;
}

// c == NULL: the consumer has no access set (one of our own kernels, or a stage outside a tracked op). Every pass of U is checked, and
// `untracked` fails the proof.
static inline uint32_t xn_co_prove_ex(const XnCoU *u, const XnAcc *c, int sl_active) {
  if (!c) return XN_CO_F_INEXACT_C;
  if (c->alias) return XN_CO_F_ALIAS;
  if (u->untracked) return XN_CO_F_INEXACT_P;
  if (u->ovf) return XN_CO_F_OVF;
  for (uint32_t i = 0; i < u->n; i++) {
    uint32_t r = xn_co_prove_pass_ex(&u->p[i], c, sl_active);
    if (r) return r;
  }
  return XN_CO_OK;
}
static inline uint32_t xn_co_prove(const XnCoU *u, const XnAcc *c) {
  return xn_co_prove_ex(u, c, 0);
}

// A non-clock label's own write (8 bytes at its VA) against C.
static inline uint32_t xn_co_prove_label_ex(const XnCoRange *l, uint32_t nl, const XnAcc *c, int sl_active) {
  if (!c) return XN_CO_F_INEXACT_C;
  if (c->alias) return XN_CO_F_ALIAS;
  if (XN_CO_NEG & XN_CO_NEG_LBL) return XN_CO_OK;
  const int sl = sl_active && !(XN_CO_NEG & XN_CO_NEG_SL);
  const uint32_t c_br_all = c->buf_r_all | (sl ? c->tex_r_all : 0u);
  const uint32_t c_bw_all = c->buf_w_all | (sl ? c->tex_w_all : 0u);
  int k;
  if ((k = xn_co_cls_buf(l, nl, 0u, c->br, c->nbr, c_br_all))) return xn_co_cls_reason(k, XN_CO_F_RAW);
  if ((k = xn_co_cls_buf(l, nl, 0u, c->bw, c->nbw, c_bw_all))) return xn_co_cls_reason(k, XN_CO_F_WAW);
  return XN_CO_OK;
}
static inline uint32_t xn_co_prove_label(const XnCoRange *l, uint32_t nl, const XnAcc *c) {
  return xn_co_prove_label_ex(l, nl, c, 0);
}

// Routing state (one per executor; the engine owns the stage masks).
typedef struct {
  uint64_t deferred_guest, deferred_impl, deferred_label;
  uint64_t proven, proven_label, resolved;
  uint64_t fail[XN_CO_F_N];
  // Diagnosis of the inexact_p / inexact_c render failures (xn_co_diag_note): real = an exact overlap exists (no narrowing can prove it);
  // fix_c / fix_p = only the consumer's / only the producer's unbounded classes block it; both = both sides' do; untracked / c_null /
  // jobs = U-level or consumer-level unknowns. bit[]: every mask bit.
  uint64_t dg_n, dg_real, dg_fix_c, dg_fix_p, dg_both, dg_untracked, dg_c_null, dg_jobs;
  uint64_t dg_bit[XN_CO_D_N];
  // xn_co_chain: guest barriers that took skipped waits over, by consumer (0 compute, 1 copy, 2 drawing); of the passes
  // that then drew: a listed access overlaps a skipped pass (chain_real), or none does and reads are not all known.
  uint64_t chain[3], chain_real, chain_unknown;
  uint64_t owed_kept;   // waits in a skipped pass's place that only the queue's own note knew (XnCoOwed)
} XnCoStats;
static inline void xn_co_diag_note(XnCoStats *st, uint32_t m) {
  if (!st) return;
  st->dg_n++;
  for (uint32_t b = 0; b < XN_CO_D_N; b++) if (m & (1u << b)) st->dg_bit[b]++;
  if (m & XN_CO_D_C_NULL) st->dg_c_null++;
  else if (m & XN_CO_D_P_UNTRACKED) st->dg_untracked++;
  else if (m & XN_CO_D_EXACT) st->dg_real++;
  else if (m & XN_CO_D_JOBS) st->dg_jobs++;
  else if ((m & XN_CO_D_P) && (m & XN_CO_D_C)) st->dg_both++;
  else if (m & XN_CO_D_C) st->dg_fix_c++;
  else if (m & XN_CO_D_P) st->dg_fix_p++;
}

// What drawing of one queue owes to earlier compute and copies, per side. The waits are kept per queue, so this is too: in a note shared
// by all queues (XnCo.to_draw) a wait of one queue wipes what another still owes.
typedef struct {
  uint64_t own[2];
  uint64_t guess[2];  // of these, bits set because the queue's state was unknown, not by a barrier: not counted
} XnCoOwed;
typedef struct {
  uint32_t mode;      // 0 off, 1 implicit edges, 2 dry run (shadow of mode 3), 3 implicit + guest + label
  uint64_t render;    // the render stage bits (kGeometry | Fragment)
  uint64_t lbl_bit;   // the label's producer stage bit (Blit)
  uint64_t to_draw[2]; // per side: compute / copy stages ordered before drawing by guest barriers (xn_co_note_to_draw), of all queues
  XnCoOwed owed;      // the same for the queue at work (xn_co_save, xn_co_load)
  uint8_t per_queue;  // passes take `owed`; 0: to_draw
  XnCoU u;
  // Diverted requests. side 0: Dispatch consumers, side 1: Blit consumers. impl is one-shot per op; guest and
  // label are sticky: each later consumer re-proves them (the producers stay dirty).
  uint64_t impl[2], guest[2], guest_sc; // guest_sc: the scoped (Device) part of guest[0]
  uint64_t lbl;
  XnCoRange lr[XN_CO_NRANGE];
  uint8_t nlr;
  uint8_t cur_valid, sl_active;
  uint8_t res_once[2]; // res_why[side] was found while a one-shot request was pending
  uint8_t pad[3];
  XnAcc cur;          // the consumer op's access set (valid between op_begin and op_end)
  uint64_t op_seq, res_seq[2], lres_seq;
  uint32_t res_why[2], lres_why;
  uint32_t last_why;            // the latest fresh evaluation
  uint32_t last_diag;           // its xn_co_diag mask when it failed inexact (else 0)
  uint8_t chain_draw;           // the next pass was given a skipped wait (xn_co_note_chain): counts chain_real
  XnCoStats *st;      // counters (the engine's are process-wide, read by the exit report)
} XnCo;

typedef struct { uint64_t pend, scoped; } XnCoAdd; // put back into pending / scoped (Dispatch side only)

static inline void xn_co_init(XnCo *co, uint32_t mode, uint64_t render, uint64_t lbl_bit, XnCoStats *st) {
  memset(co, 0, sizeof *co);
  co->st = st;
  co->mode = mode > 3u ? 0u : mode;
  co->render = render;
  co->lbl_bit = lbl_bit;
}
static inline int xn_co_diverts(const XnCo *co) { return co->mode == 1u || co->mode == 3u; }
static inline int xn_co_guest_on(const XnCo *co) { return co->mode >= 2u; }

// Drop every diverted request (both sides, the label too). *pd / *sd / *pb receive what the engine must put back
// into pendingForDisp / scopedDisp / pendingForBlit (all zero unless the mode diverts).
static inline void xn_co_fold(XnCo *co, uint64_t *pd, uint64_t *sd, uint64_t *pb) {
  *pd = *sd = *pb = 0ull;
  if (xn_co_diverts(co)) {
    *pd = ((co->impl[0] | co->guest[0]) & ~co->guest_sc) | co->lbl;
    *sd = co->guest_sc;
    *pb = co->impl[1] | co->guest[1];
  }
  co->impl[0] = co->impl[1] = co->guest[0] = co->guest[1] = co->guest_sc = co->lbl = 0ull;
  co->nlr = 0u;
}
static inline int xn_co_has_sticky(const XnCo *co) {
  return (co->guest[0] | co->guest[1] | co->guest_sc | co->lbl) != 0ull;
}
// Is any diverted request (implicit, guest, or label) waiting to be resolved?
static inline int xn_co_has_pending(const XnCo *co) {
  return (co->impl[0] | co->impl[1] | co->guest[0] | co->guest[1] | co->guest_sc | co->lbl) != 0ull;
}
// Whether a tracked dispatch / indirect-run op needs co_acc_* + co_op_begin/end. With no diverted request pending and no new implicit
// render->compute edge possible (non-indirect, or prev_dirty_disp has no render stage bits), co_resolve / co_impl / co_op_end would do
// nothing.
static inline int xn_co_needs_dispatch_acc(const XnCo *co, int may_divert_impl, uint64_t prev_dirty_disp) {
  if (xn_co_has_pending(co)) return 1;
  if (may_divert_impl && (prev_dirty_disp & co->render) != 0ull) return 1;
  return 0;
}

// A tracked consumer op begins / ends. op_begin sets the access set; xn_co_op_end (after xn_co_resolve) proves the
// op's one-shot implicit requests that none of its consumers resolved (e.g. the Dispatch half of a Blit-only copy),
// hands back what fails, and invalidates the access set.
static inline void xn_co_op_begin(XnCo *co, const XnAcc *a) {
  co->op_seq++;
  if (a) { co->cur = *a; co->cur_valid = 1u; }
  else co->cur_valid = 0u;
}

// An implicit render→compute edge (copy / clear prologue, indirect-run fold). Returns the bits still to request now.
static inline uint64_t xn_co_route_impl(XnCo *co, int side, uint64_t bits, uint64_t prev_dirty, int gate) {
  if (!co->mode || !gate || !co->cur_valid) return bits;
  uint64_t rp = bits & co->render & prev_dirty;
  if (!rp) return bits;
  co->impl[side] |= rp;
  // A result cached for this op without a one-shot request does not cover this one (exec_bd_co.h reads res_seq / res_why too): drop it.
  if (!co->res_once[side & 1]) co->res_seq[side & 1] = 0ull;
  co->st->deferred_impl++;
  return xn_co_diverts(co) ? (bits & ~rp) : bits;
}
// A guest barrier's render bits for a compute (side 0) or copy (side 1) consumer (mode 3; mode 2 shadows).
// The mirror of xn_co_chain, C1 -> P -> C2: going ahead without waiting for P also loses C1 -> C2, which only P carried.
// So what the game ordered before P is requested for C2 in P's place. An emitted barrier for compute from those stages
// that side ends it (xn_co_to_draw_done; only one that also publishes memory).
static inline void xn_co_note_to_draw(XnCo *co, uint64_t after) {
  after &= ~co->render;
  for (int k = 0; k < 2; k++) { co->to_draw[k] |= after; co->owed.own[k] |= after; co->owed.guess[k] &= ~after; }
}
static inline void xn_co_to_draw_done(XnCo *co, int side, uint64_t after) {
  co->to_draw[side] &= ~after; co->owed.own[side] &= ~after; co->owed.guess[side] &= ~after;
  for (uint32_t i = 0; i < co->u.n; i++) { co->u.p[i].after[side] &= ~after; co->u.p[i].lost[side] &= ~after; }
}
static inline uint64_t xn_co_before_drawing(const XnCo *co, int side) {
  uint64_t m = 0ull;
  for (uint32_t i = 0; i < co->u.n; i++) m |= co->u.p[i].after[side];
  return m;
}
// Of what is requested in the place of skipped passes: what the note of all queues would have left out.
static inline uint64_t xn_co_only_own(const XnCo *co, int side) {
  uint64_t known = 0ull, lost = 0ull;
  for (uint32_t i = 0; i < co->u.n; i++) { known |= co->u.p[i].after[side] & ~co->u.p[i].lost[side]; lost |= co->u.p[i].lost[side]; }
  return lost & ~known;
}
// The queue at work changes: its passes and what its drawing owes go with it. u NULL: nothing is known of them, then every open
// compute / copy stage counts as owed (open, per side: the engine's dirty stages).
static inline void xn_co_save(const XnCo *co, XnCoU *u, XnCoOwed *owed) { *u = co->u; *owed = co->owed; }
static inline void xn_co_load(XnCo *co, const XnCoU *u, const XnCoOwed *owed, const uint64_t open[2]) {
  if (u) { co->u = *u; co->owed = *owed; return; }
  xn_co_u_reset(&co->u);
  for (int k = 0; k < 2; k++) co->owed.own[k] = co->owed.guess[k] = open[k] & ~co->render;
}
// Returns what is left of the barrier's own bits. *in_place (added to): what is asked for in the place of the skipped passes. Those are other
// barriers' waits, whose kind this barrier does not know: a write behind a read needs order only, theirs may have to publish memory too. So
// they go into the full requests, never into the barrier's own kind.
static inline uint64_t xn_co_route_guest_ex(XnCo *co, int side, uint64_t md, uint64_t prev_dirty, int scoped, int gate, uint64_t *in_place) {
  if (!xn_co_guest_on(co) || !gate) return md;
  uint64_t rp = md & co->render & prev_dirty;
  if (!rp) return md;
  co->guest[side] |= rp;
  if (side == 0 && scoped) co->guest_sc |= rp;
  co->st->deferred_guest++;
  if (xn_co_diverts(co) && (xn_co_only_own(co, side) & prev_dirty & ~md)) co->st->owed_kept++;
  if (!xn_co_diverts(co)) return md;
  const uint64_t before = xn_co_before_drawing(co, side) & prev_dirty;
  if (XN_CO_NEG & XN_CO_NEG_PLACE) return (md & ~rp) | before;   // file them with the barrier's own
  *in_place |= before;
  return md & ~rp;
}
// Both together, for who asks for full waits anyway.
static inline uint64_t xn_co_route_guest(XnCo *co, int side, uint64_t md, uint64_t prev_dirty, int scoped, int gate) {
  uint64_t in_place = 0ull;
  const uint64_t left = xn_co_route_guest_ex(co, side, md, prev_dirty, scoped, gate, &in_place);
  return left | in_place;
}
// Only a non-clock label is deferrable; a clock label is a bottom-of-pipe point and stays a full edge.
static inline int xn_co_label_ok(int clock) { return !clock; }
// A non-clock label's pendingForDisp |= Blit. Returns 1 when the request was diverted (do not add it).
static inline int xn_co_route_label(XnCo *co, uint64_t lo, uint64_t hi, int gate) {
  if (!xn_co_guest_on(co) || !gate || lo >= hi) return 0;
  co->lbl |= co->lbl_bit;
  xn_co_range_add(co->lr, &co->nlr, XN_CO_NRANGE, lo, hi);
  co->st->deferred_label++;
  return xn_co_diverts(co);
}

// U or a window changed: a proof cached for the current op no longer holds.
static inline void xn_co_invalidate(XnCo *co) { co->res_seq[0] = co->res_seq[1] = co->lres_seq = 0ull; }
// An unwaited producer U cannot describe (ticket edge, cross-queue sync, a deferred clear's Fragment bit): every proof fails until reset.
static inline void xn_co_untracked(XnCo *co) { co->u.untracked = 1u; xn_co_invalidate(co); }
// A t_jobs batch waits on every dirty stage; count it against the passes it follows.
static inline void xn_co_jobs(XnCo *co) { xn_co_u_jobs(&co->u); xn_co_invalidate(co); }

// A render pass opens. render_clean: no render bit is dirty for Dispatch or Blit (every earlier pass was waited).
static inline void xn_co_count_chain(XnCo *co, const XnCoPass *x);
static inline void xn_co_note_pass(XnCo *co, int render_clean, const XnCoPass *p) {
  xn_co_count_chain(co, p);
  if (render_clean) {
    xn_co_u_reset(&co->u);
    // Requests on already-waited producers are moot.
    co->impl[0] = co->impl[1] = co->guest[0] = co->guest[1] = co->guest_sc = 0ull;
  }
  XnCoPass q;
  if (p) q = *p;
  else { memset(&q, 0, sizeof q); xn_acc_set_all(&q.a); }
  q.window = 1u;
  q.jobs = 0u;
  q.skip[0] = q.skip[1] = 0u;
  for (int k = 0; k < 2; k++) {
    q.after[k] = co->per_queue ? co->owed.own[k] : co->to_draw[k];
    q.lost[k] = co->owed.own[k] & ~co->owed.guess[k] & ~co->to_draw[k];
  }
  xn_co_u_push(&co->u, &q);
  xn_co_invalidate(co);
}

// A guest barrier: closes the window of every unwaited pass when it orders {G,P} before {C,COPY}.
static inline void xn_co_note_barrier(XnCo *co, int after_render, int before_work) {
  if (after_render && before_work) { xn_co_u_close_window(&co->u); xn_co_invalidate(co); }
}

// A guest barrier that starts from compute (after_disp) or copy (after_blit) also orders what those ops were ordered
// after. P -> C -> X: when C went ahead without waiting for P (its proof passed), the barrier C -> X alone does not
// order P before X, and X may touch what P wrote. Returns the render stages X has to wait for by itself: the engine
// requests them for X like a guest barrier's own (a compute or copy X proves them away again, a drawing X waits).
static inline uint64_t xn_co_chain(const XnCo *co, int after_disp, int after_blit) {
  if (!xn_co_diverts(co)) return 0ull;
  for (uint32_t i = 0; i < co->u.n; i++)
    if ((after_disp && co->u.p[i].skip[0]) || (after_blit && co->u.p[i].skip[1])) return co->render;
  return 0ull;
}
static inline void xn_co_note_chain(XnCo *co, uint32_t consumer) {
  co->st->chain[consumer < 3u ? consumer : 0u]++;
  if (consumer == 2u) co->chain_draw = 1u;
}
// The next pass draws under a request of xn_co_chain: does it touch what a skipped pass wrote? Counters only.
static inline void xn_co_count_chain(XnCo *co, const XnCoPass *x) {
  if (!co->chain_draw) return;
  co->chain_draw = 0u;
  if (x && x->tracked) {
    XnAcc a = x->a;
    a.buf_r_all = a.buf_w_all = a.tex_r_all = a.tex_w_all = 0u;
    for (uint32_t i = 0; i < co->u.n; i++) {
      const XnCoPass *p = &co->u.p[i];
      if (!(p->skip[0] | p->skip[1])) continue;
      if (xn_co_ranges_hit(p->a.bw, p->a.nbw, a.br, a.nbr) || xn_co_keys_hit(p->a.tw, p->a.ntw, a.tr, a.ntr) ||
          xn_co_ranges_hit(p->a.bw, p->a.nbw, a.bw, a.nbw) || xn_co_keys_hit(p->a.tw, p->a.ntw, a.tw, a.ntw)) { co->st->chain_real++; return; }
    }
  }
  co->st->chain_unknown++;
}

// Resolve the diverted requests of one consumer side against the current op. gate == 0 fails them (alias /
// map / ResourceState edges). Returns what the engine must put back before it emits.
static inline XnCoAdd xn_co_resolve(XnCo *co, int side, uint64_t prev_dirty, int gate) {
  XnCoAdd r = {0ull, 0ull};
  if (!co->mode) return r;
  uint64_t *impl = &co->impl[side], *guest = &co->guest[side];
  uint64_t rp = (*impl | *guest) & prev_dirty;
  if (!rp) {
    *impl = 0ull; *guest = 0ull;
    if (side == 0) co->guest_sc = 0ull;
  } else {
    uint32_t why;
    // A result cached without a one-shot implicit request never stands in for one that is pending now.
    const int once = (*impl & prev_dirty) != 0ull;
    int fresh = !(co->cur_valid && co->res_seq[side] == co->op_seq && (co->res_once[side] || !once));
    if (!fresh) why = co->res_why[side];
    else {
      const XnAcc *c = co->cur_valid ? &co->cur : (const XnAcc *)0;
      why = !gate ? XN_CO_F_ALIAS : xn_co_prove_ex(&co->u, c, co->sl_active);
      co->st->resolved++;
      if (why) co->st->fail[why < XN_CO_F_N ? why : 0]++;
      else co->st->proven++;
      co->last_why = why; co->last_diag = 0u;
      if (why == XN_CO_F_INEXACT_P || why == XN_CO_F_INEXACT_C) { // diagnosis only
        co->last_diag = xn_co_diag(&co->u, c);
        xn_co_diag_note(co->st, co->last_diag);
      }
      if (co->cur_valid) { co->res_seq[side] = co->op_seq; co->res_why[side] = why; co->res_once[side] = (uint8_t)once; }
    }
    if (!why) {
      if (xn_co_diverts(co))
        for (uint32_t i = 0; i < co->u.n; i++) co->u.p[i].skip[side] = 1u;
      *impl = 0ull;            // one-shot: proven for this op
      *guest &= prev_dirty;    // sticky: later consumers re-prove
      if (side == 0) co->guest_sc &= prev_dirty;
    } else {
      if (xn_co_diverts(co)) {
        uint64_t sc = side == 0 ? co->guest_sc : 0ull;
        r.pend |= (*impl | *guest) & ~sc;
        r.scoped |= sc;
      }
      *impl = 0ull; *guest = 0ull;
      if (side == 0) co->guest_sc = 0ull;
    }
  }
  if (side == 0 && co->lbl) {
    if (!(co->lbl & prev_dirty)) { co->lbl = 0ull; co->nlr = 0u; return r; }
    uint32_t why;
    int fresh = !(co->cur_valid && co->lres_seq == co->op_seq);
    if (!fresh) why = co->lres_why;
    else {
      why = !gate ? XN_CO_F_ALIAS : xn_co_prove_label_ex(co->lr, co->nlr, co->cur_valid ? &co->cur : (const XnAcc *)0, co->sl_active);
      co->st->resolved++;
      if (why) co->st->fail[why < XN_CO_F_N ? why : 0]++;
      else co->st->proven_label++;
      co->last_why = why; co->last_diag = 0u;
      if (co->cur_valid) { co->lres_seq = co->op_seq; co->lres_why = why; }
    }
    if (why) {
      if (xn_co_diverts(co)) r.pend |= co->lbl;
      co->lbl = 0ull; co->nlr = 0u;
    }
  }
  return r;
}

static inline void xn_co_op_end(XnCo *co, uint64_t prev_d, uint64_t prev_b, int gate, uint64_t *pd, uint64_t *sd, uint64_t *pb) {
  XnCoAdd a = {0ull, 0ull}, b = {0ull, 0ull};
  if (co->impl[0]) a = xn_co_resolve(co, 0, prev_d, gate);
  if (co->impl[1]) b = xn_co_resolve(co, 1, prev_b, gate);
  *pd = a.pend; *sd = a.scoped; *pb = b.pend;
  co->impl[0] = co->impl[1] = 0ull;
  co->cur_valid = 0u;
}

#ifdef __cplusplus
}
#endif
#endif
