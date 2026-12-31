// Check how the executor groups BLAS and TLAS builds and defers size queries without changing their results.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_neg, g_fail, g_checks;
#define EXEC_RT_BATCH_NEG(bit) ((g_neg & (bit)) != 0u)
#include "exec_rt_batch.h"
#include "exec_rt_prebuild.h"

#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_neg) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

// ---- stream builder ----
enum { MAXOP = 512 };
typedef struct {
  ExecOp ops[MAXOP];
  ExecBuildAS b[MAXOP];
  ExecCopyAS c[MAXOP];
  uint32_t nops, nb, nc;
  ExecStream s;
} S;
static void s_init(S *x) { memset(x, 0, sizeof *x); }
static ExecStream *s_get(S *x) {
  memset(&x->s, 0, sizeof x->s);
  x->s.nops = x->nops; x->s.ops = x->ops;
  x->s.nbuild_as = x->nb; x->s.build_as = x->b;
  x->s.ncopy_as = x->nc; x->s.copy_as = x->c;
  return &x->s;
}
static void op(S *x, uint32_t kind, uint32_t at) { x->ops[x->nops++] = (ExecOp){kind, at}; }
static void blas(S *x, uint64_t dst, uint64_t src) {
  x->b[x->nb] = (ExecBuildAS){.dst_va = dst, .src_va = src, .type = EXEC_RT_TYPE_BLAS,
                              .flags = src ? EXEC_RT_BUILD_PERFORM_UPDATE | EXEC_RT_BUILD_ALLOW_UPDATE : 0u,
                              .geom_count = 1u};
  op(x, EXEC_OP_BUILD_AS, x->nb++);
}
static void query(S *x, uint64_t src, uint64_t dst, uint32_t mode) {
  x->c[x->nc] = (ExecCopyAS){.dst_va = dst, .src_va = src, .mode = mode};
  op(x, EXEC_OP_COPY_AS, x->nc++);
}
static void tlas(S *x, uint64_t dst, uint64_t src, uint64_t inst, uint32_t count, uint32_t ptr) {
  x->b[x->nb] = (ExecBuildAS){.dst_va = dst, .src_va = src, .type = EXEC_RT_TYPE_TLAS, .instances_va = inst,
                              .instance_count = count, .is_ptr_array = ptr};
  op(x, EXEC_OP_BUILD_AS, x->nb++);
}

// ---- planner wrappers ----
typedef struct { uint32_t nb, nc, next; const ExecBuildAS *b[EXEC_RT_BLAS_RUN_CAP]; const ExecCopyAS *q[EXEC_RT_BLAS_RUN_CAP]; uint32_t qb[EXEC_RT_BLAS_RUN_CAP]; } Plan;
static int cb_poison(void *ctx, const ExecBuildAS *b, const ExecCopyAS *const *pend, uint32_t npend) {
  (void)ctx; (void)pend;
  return npend && b->first_geom != 99u;
}
static int cb_qpoison(void *ctx, const ExecCopyAS *q, const ExecBuildAS *const *b, uint32_t nb, const ExecCopyAS *const *p, uint32_t np) {
  (void)ctx; (void)b; (void)nb; (void)p; (void)np;
  return q->pad != 99u;
}
static int cb_tpoison(void *ctx, const ExecBuildAS *t, const ExecBuildAS *const *prior, uint32_t n) {
  (void)ctx; (void)prior;
  return n && t->first_geom != 99u;
}
static const ExecRtBatchCheck g_chk = {NULL, cb_poison, cb_qpoison, cb_tpoison};
static Plan plan_blas(S *x, uint32_t first, uint32_t cap) {
  Plan p; memset(&p, 0, sizeof p);
  ExecRtBlasRun r;
  ExecStream *s = s_get(x);
  uint32_t nb = execRtBlasRunCollect(s, first, s->nops, p.b, p.q, p.qb, cap, &g_chk, &r);
  p.nb = r.nb; p.nc = r.nc; p.next = r.next;
  CHECK(nb == r.nb, "return value == run.nb");
  return p;
}
static uint32_t plan_tlas(S *x, uint32_t first, const ExecBuildAS **out, uint32_t *next) {
  ExecStream *s = s_get(x);
  return execRtTlasRunCollect(s, first, s->nops, out, EXEC_RT_TLAS_RUN_CAP, &g_chk, next);
}

// ---- independent oracle ----
// Batched execution: all builds of the plan run concurrently, then all queries concurrently. The plan is valid iff it
// is equivalent to executing ops [first, next) one by one. Model (registry keys, guest words):
//   build: writes key(dst); reads key(src) when nonzero.  query: reads key(src) (must be produced by an earlier build
//   of the run: the exact-AS contract), writes word [dst, dst+8), and nothing may touch key(dst) later.
static uint64_t K(uint64_t va) { return va & 0xffffffff00ull; }
static int oracle_blas(const ExecStream *s, uint32_t first, uint32_t next, const Plan *p) {
  const ExecBuildAS *B[MAXOP]; const ExecCopyAS *Q[MAXOP]; uint32_t pos_b[MAXOP], pos_q[MAXOP], nb = 0, nc = 0;
  for (uint32_t i = first; i < next; ++i) {
    ExecOp o = s->ops[i];
    if (o.op == EXEC_OP_LIST) continue;
    if (o.op == EXEC_OP_BUILD_AS && s->build_as[o.at].type == EXEC_RT_TYPE_BLAS) { pos_b[nb] = i; B[nb++] = &s->build_as[o.at]; continue; }
    if (o.op == EXEC_OP_COPY_AS && s->copy_as[o.at].mode == EXEC_RT_WRITE_COMPACT_SIZE) { pos_q[nc] = i; Q[nc++] = &s->copy_as[o.at]; continue; }
    return 0;   // anything else inside a run
  }
  if (!nb || nb != p->nb || nc != p->nc) return 0;
  for (uint32_t k = 0; k < nb; ++k) if (p->b[k] != B[k]) return 0;
  for (uint32_t k = 0; k < nc; ++k) if (p->q[k] != Q[k] || p->qb[k] >= nb || p->b[p->qb[k]] != B[p->qb[k]]) return 0;
  for (uint32_t a = 0; a < nb; ++a) for (uint32_t b = a + 1; b < nb; ++b) {
    if (K(B[a]->dst_va) == K(B[b]->dst_va)) return 0;
    if (B[b]->src_va && K(B[b]->src_va) == K(B[a]->dst_va)) return 0;
    if (B[a]->src_va && K(B[a]->src_va) == K(B[b]->dst_va)) return 0;
  }
  for (uint32_t q = 0; q < nc; ++q) {
    // producer: the build the query names is an earlier build of the run with dst key == query src key
    uint32_t prod = p->qb[q];
    if (!(pos_b[prod] < pos_q[q]) || K(B[prod]->dst_va) != K(Q[q]->src_va) || !K(Q[q]->src_va)) return 0;
    for (uint32_t o = 0; o < q; ++o) if (p->qb[o] == prod) return 0;
    for (uint32_t b = 0; b < nb; ++b) {
      if (pos_b[b] > pos_q[q] && K(B[b]->dst_va) == K(Q[q]->src_va)) return 0;      // later overwrite of the read
      if (K(B[b]->dst_va) == K(Q[q]->dst_va) || (B[b]->src_va && K(B[b]->src_va) == K(Q[q]->dst_va))) return 0;
    }
    if (!Q[q]->dst_va || (Q[q]->dst_va & 7u)) return 0;
    for (uint32_t o = 0; o < q; ++o)
      if (Q[q]->dst_va < Q[o]->dst_va + 8u && Q[o]->dst_va < Q[q]->dst_va + 8u) return 0;
  }
  return 1;
}
// Maximal: the op at `next` could not have joined (non-run op, a hazard, or the cap).
static int oracle_blas_maximal(const ExecStream *s, uint32_t first, const Plan *p, uint32_t cap) {
  if (p->next >= s->nops) return 1;
  ExecOp o = s->ops[p->next];
  if (o.op == EXEC_OP_BUILD_AS && s->build_as[o.at].type == EXEC_RT_TYPE_BLAS && p->nb >= cap) return 1;
  if (o.op == EXEC_OP_COPY_AS && p->nc >= cap) return 1;
  Plan q = *p;
  if (o.op == EXEC_OP_BUILD_AS && s->build_as[o.at].type == EXEC_RT_TYPE_BLAS) {
    if (s->build_as[o.at].first_geom == 99u && p->nc) return 1;   // callback veto
    q.b[q.nb++] = &s->build_as[o.at];
  } else if (o.op == EXEC_OP_COPY_AS && s->copy_as[o.at].mode == EXEC_RT_WRITE_COMPACT_SIZE) {
    if (s->copy_as[o.at].pad == 99u) return 1;
    uint32_t owner = UINT32_MAX;
    for (uint32_t k = 0; k < p->nb; ++k) if (K(p->b[k]->dst_va) == K(s->copy_as[o.at].src_va)) owner = k;
    if (owner == UINT32_MAX) return 1;
    q.qb[q.nc] = owner; q.q[q.nc++] = &s->copy_as[o.at];
  } else {
    return 1;
  }
  return !oracle_blas(s, first, p->next + 1u, &q);
}
static int oracle_tlas(const ExecStream *s, uint32_t first, uint32_t next, const ExecBuildAS *const *t, uint32_t n) {
  uint32_t m = 0;
  for (uint32_t i = first; i < next; ++i) {
    ExecOp o = s->ops[i];
    if (o.op == EXEC_OP_LIST) continue;
    if (o.op != EXEC_OP_BUILD_AS || s->build_as[o.at].type != EXEC_RT_TYPE_TLAS || m >= n || t[m] != &s->build_as[o.at]) return 0;
    m++;
  }
  if (m != n) return 0;
  for (uint32_t a = 0; a < n; ++a) for (uint32_t b = 0; b < n; ++b) {
    if (a == b) continue;
    if (K(t[a]->dst_va) == K(t[b]->dst_va)) return 0;
    if (t[b]->src_va && K(t[b]->src_va) == K(t[a]->dst_va)) return 0;
    uint64_t ib = (uint64_t)t[b]->instance_count * (t[b]->is_ptr_array ? 8u : 64u);
    if (t[b]->instances_va && ib && t[b]->instances_va < t[a]->dst_va + 64u && t[a]->dst_va < t[b]->instances_va + ib) return 0;
  }
  return 1;
}

// ---- tests ----
static void t_r32377(void) {
  // ops 120..166 of t=32377: 6B Q 1B Q 9B Q 1B Q 14B Q 11B, each query reading the last build before it.
  static const uint32_t runs[] = {6, 1, 9, 1, 14, 11};
  S x; s_init(&x);
  op(&x, EXEC_OP_BARRIER, 0);
  uint64_t va = 0x100000000ull, qva = 0x7000000000ull;
  for (uint32_t r = 0; r < 6; ++r) {
    for (uint32_t k = 0; k < runs[r]; ++k) { blas(&x, va, 0); va += 0x10000; }
    if (r < 5) { query(&x, va - 0x10000, qva, EXEC_RT_WRITE_COMPACT_SIZE); qva += 8; }
  }
  op(&x, EXEC_OP_BARRIER, 1);
  Plan p = plan_blas(&x, 1, EXEC_RT_BLAS_RUN_CAP);
  CHECK(p.nb == 42u && p.nc == 5u, "t=32377: 1 batch of 42 BLAS + 5 deferred queries (got %u + %u)", p.nb, p.nc);
  CHECK(p.next == 48u, "t=32377: run ends at the trailing barrier (next=%u)", p.next);
  CHECK(oracle_blas(s_get(&x), 1, p.next, &p), "t=32377: plan valid under the oracle");
  CHECK(p.nc == 5u && p.qb[0] == 5u && p.qb[1] == 6u && p.qb[4] == 30u, "t=32377: queries map to their builds");
  // Same shape with LIST markers between ops still forms one run.
  S y; s_init(&y);
  for (uint32_t r = 0; r < 6; ++r) {
    for (uint32_t k = 0; k < runs[r]; ++k) { blas(&y, 0x200000000ull + (uint64_t)y.nb * 0x100, 0); op(&y, EXEC_OP_LIST, 0); }
    if (r < 5) query(&y, 0x200000000ull + (uint64_t)(y.nb - 1) * 0x100, 0x7100000000ull + 8ull * y.nc, EXEC_RT_WRITE_COMPACT_SIZE);
  }
  p = plan_blas(&y, 0, EXEC_RT_BLAS_RUN_CAP);
  CHECK(p.nb == 42u && p.nc == 5u && p.next == y.nops, "LISTs skipped: 42 + 5, whole stream consumed");
}

static void t_blas_hazards(void) {
  const uint64_t A = 0x1000, B = 0x2000, C = 0x3000, W = 0x900000;
  Plan p;
  S x;
  // WAW
  s_init(&x); blas(&x, A, 0); blas(&x, B, 0); blas(&x, A, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 2u && p.next == 2u, "WAW: later dst == earlier dst splits (nb=%u)", p.nb);
  // WAW through the 256B key (low bits differ)
  s_init(&x); blas(&x, A, 0); blas(&x, A + 0x40, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u, "WAW: same 256B key splits");
  // RAW refit chain
  s_init(&x); blas(&x, A, 0); blas(&x, B, A);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u, "RAW: later src == earlier dst splits");
  // in-place refit of an untouched key is fine
  s_init(&x); blas(&x, A, 0); blas(&x, B, B);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 2u, "in-place refit of another key batches");
  // WAR on an earlier refit source
  s_init(&x); blas(&x, B, A); blas(&x, A, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u, "WAR: later dst == earlier src splits");
  // WAR on a deferred query's source
  s_init(&x); blas(&x, A, 0); query(&x, A, W, EXEC_RT_WRITE_COMPACT_SIZE); blas(&x, B, 0); blas(&x, A, 0);
  p = plan_blas(&x, 0, 256);
  CHECK(p.nb == 2u && p.nc == 1u && p.next == 3u, "WAR: later dst == deferred query src splits (nb=%u nc=%u)", p.nb, p.nc);
  // query dst word overlaps a build key
  s_init(&x); blas(&x, A, 0); blas(&x, B, 0); query(&x, A, B + 8, EXEC_RT_WRITE_COMPACT_SIZE);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 2u && p.nc == 0u && p.next == 2u, "query dst on a build dst key splits");
  s_init(&x); blas(&x, B, C); query(&x, B, C, EXEC_RT_WRITE_COMPACT_SIZE);
  p = plan_blas(&x, 0, 256); CHECK(p.nc == 0u, "query dst on a build src key splits");
  // later build on a pending query's dst key
  s_init(&x); blas(&x, A, 0); query(&x, A, W, EXEC_RT_WRITE_COMPACT_SIZE); blas(&x, W, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u && p.nc == 1u && p.next == 2u, "later build dst == pending query dst key splits");
  s_init(&x); blas(&x, A, 0); query(&x, A, W, EXEC_RT_WRITE_COMPACT_SIZE); blas(&x, B, W);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u && p.next == 2u, "later build src == pending query dst key splits");
  // two queries writing the same / overlapping word
  s_init(&x); blas(&x, A, 0); blas(&x, B, 0); query(&x, A, W, EXEC_RT_WRITE_COMPACT_SIZE); query(&x, B, W, EXEC_RT_WRITE_COMPACT_SIZE);
  p = plan_blas(&x, 0, 256); CHECK(p.nc == 1u && p.next == 3u, "query dst == earlier query dst splits");
  s_init(&x); blas(&x, A, 0); blas(&x, B, 0); query(&x, A, W, EXEC_RT_WRITE_COMPACT_SIZE); query(&x, B, W + 8, EXEC_RT_WRITE_COMPACT_SIZE);
  p = plan_blas(&x, 0, 256); CHECK(p.nc == 2u, "adjacent query words batch");
  // misaligned query word
  s_init(&x); blas(&x, A, 0); query(&x, A, W + 4, EXEC_RT_WRITE_COMPACT_SIZE);
  p = plan_blas(&x, 0, 256); CHECK(p.nc == 0u && p.next == 1u, "misaligned query word stays sequential");
  // query of a BLAS outside the run
  s_init(&x); blas(&x, A, 0); query(&x, C, W, EXEC_RT_WRITE_COMPACT_SIZE); blas(&x, B, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u && p.nc == 0u && p.next == 1u, "query of a BLAS not built in the run splits");
  // two queries of one build
  s_init(&x); blas(&x, A, 0); query(&x, A, W, EXEC_RT_WRITE_COMPACT_SIZE); query(&x, A, W + 8, EXEC_RT_WRITE_COMPACT_SIZE);
  p = plan_blas(&x, 0, 256); CHECK(p.nc == 1u && p.next == 2u, "second query of one build splits");
  // non-compact copies, barriers, TLAS, other ops break
  static const uint32_t modes[] = {EXEC_RT_COPY_CLONE, EXEC_RT_COPY_COMPACT, EXEC_RT_COPY_DESERIALIZE};
  for (uint32_t m = 0; m < 3; ++m) {
    s_init(&x); blas(&x, A, 0); query(&x, A, W, modes[m]); blas(&x, B, 0);
    p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u && p.nc == 0u && p.next == 1u, "copy mode %u breaks the run", modes[m]);
  }
  static const uint32_t kinds[] = {EXEC_OP_BARRIER, EXEC_OP_PASS, EXEC_OP_DISPATCH, EXEC_OP_COPY, EXEC_OP_LABEL, EXEC_OP_CLEAR};
  for (uint32_t k = 0; k < sizeof kinds / sizeof kinds[0]; ++k) {
    s_init(&x); blas(&x, A, 0); op(&x, kinds[k], 0); blas(&x, B, 0);
    p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u && p.next == 1u, "op kind %u breaks the run", kinds[k]);
  }
  s_init(&x); blas(&x, A, 0); tlas(&x, B, 0, 0, 0, 0); blas(&x, C, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u && p.next == 1u, "TLAS build breaks the BLAS run");
  // start on a non-BLAS op: nothing
  s_init(&x); tlas(&x, A, 0, 0, 0, 0); blas(&x, B, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 0u && p.next == 0u, "TLAS first: no BLAS run");
  s_init(&x); op(&x, EXEC_OP_LIST, 0); blas(&x, B, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 0u, "leading LIST is not part of a BLAS run");
  // callbacks: physical vetoes split exactly there
  s_init(&x); blas(&x, A, 0); query(&x, A, W, EXEC_RT_WRITE_COMPACT_SIZE); blas(&x, B, 0); x.b[1].first_geom = 99u; blas(&x, C, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u && p.nc == 1u && p.next == 2u, "build_ok veto after a pending query splits");
  s_init(&x); blas(&x, A, 0); x.b[0].first_geom = 99u; blas(&x, B, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 2u, "build_ok not consulted without pending queries");
  s_init(&x); blas(&x, A, 0); query(&x, A, W, EXEC_RT_WRITE_COMPACT_SIZE); x.c[0].pad = 99u; blas(&x, B, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 1u && p.nc == 0u && p.next == 1u, "compact_ok veto splits");
  // cap
  s_init(&x); for (uint32_t k = 0; k < 300; ++k) blas(&x, 0x100000ull + 0x100ull * k, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 256u && p.next == 256u, "cap 256 builds");
  p = plan_blas(&x, 10, 4); CHECK(p.nb == 4u && p.next == 14u, "caller cap honoured mid-stream");
  // trailing query is absorbed
  s_init(&x); blas(&x, A, 0); blas(&x, B, 0); query(&x, B, W, EXEC_RT_WRITE_COMPACT_SIZE); op(&x, EXEC_OP_BARRIER, 0);
  p = plan_blas(&x, 0, 256); CHECK(p.nb == 2u && p.nc == 1u && p.next == 3u, "trailing query deferred into the batch");
}

static void t_tlas(void) {
  const ExecBuildAS *t[EXEC_RT_TLAS_RUN_CAP];
  uint32_t next = 0, n;
  S x;
  const uint64_t T = 0x40000000ull, I = 0x50000000ull;
  s_init(&x);
  for (uint32_t k = 0; k < 4; ++k) tlas(&x, T + 0x10000ull * k, (k & 1) ? T + 0x10000ull * k : 0, I + 0x100000ull * k, 6434u, 0);
  op(&x, EXEC_OP_BARRIER, 0);
  n = plan_tlas(&x, 0, t, &next);
  CHECK(n == 4u && next == 4u, "4 disjoint TLAS -> 1 batch of 4 (n=%u)", n);
  CHECK(oracle_tlas(s_get(&x), 0, next, t, n), "4 TLAS plan valid under the oracle");
  // dst alias
  s_init(&x); tlas(&x, T, 0, I, 4, 0); tlas(&x, T + 0x10000, 0, I + 0x1000, 4, 0); tlas(&x, T + 0x80, 0, I + 0x2000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 2u && next == 2u, "TLAS dst key alias splits");
  // src chain both ways
  s_init(&x); tlas(&x, T, 0, I, 4, 0); tlas(&x, T + 0x10000, T, I + 0x1000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 1u, "TLAS refit from an earlier dst splits");
  s_init(&x); tlas(&x, T + 0x10000, T, I, 4, 0); tlas(&x, T, 0, I + 0x1000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 1u, "TLAS overwriting an earlier refit source splits");
  // instance array overlaps another dst header (both directions), and ptr-array sizing
  s_init(&x); tlas(&x, T, 0, I, 4, 0); tlas(&x, I + 0x80, 0, I + 0x1000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 1u, "later dst inside earlier instance array splits");
  s_init(&x); tlas(&x, T, 0, I, 4, 0); tlas(&x, T + 0x10000, 0, T + 0x20, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 1u, "later instances over earlier dst header splits");
  s_init(&x); tlas(&x, T, 0, I, 4, 1); tlas(&x, I + 0x40, 0, I + 0x1000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 2u, "ptr array is 8B/instance: header past it batches");
  s_init(&x); tlas(&x, T, 0, I, 4, 0); tlas(&x, I + 0xc0, 0, I + 0x1000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 1u, "desc array is 64B/instance: header inside it splits");
  // BLAS / barrier / copy end the run; LIST is skipped
  s_init(&x); tlas(&x, T, 0, I, 4, 0); blas(&x, T + 0x10000, 0); tlas(&x, T + 0x20000, 0, I + 0x1000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 1u && next == 1u, "BLAS ends a TLAS run");
  s_init(&x); tlas(&x, T, 0, I, 4, 0); op(&x, EXEC_OP_BARRIER, 0); tlas(&x, T + 0x20000, 0, I + 0x1000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 1u && next == 1u, "barrier ends a TLAS run");
  s_init(&x); tlas(&x, T, 0, I, 4, 0); op(&x, EXEC_OP_LIST, 0); tlas(&x, T + 0x20000, 0, I + 0x1000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 2u && next == 3u, "LIST inside a TLAS run is skipped");
  // callback + cap + zero dst
  s_init(&x); tlas(&x, T, 0, I, 4, 0); tlas(&x, T + 0x20000, 0, I + 0x1000, 4, 0); x.b[1].first_geom = 99u;
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 1u, "tlas_ok veto splits");
  s_init(&x); for (uint32_t k = 0; k < 40; ++k) tlas(&x, T + 0x10000ull * k, 0, I + 0x100000ull * k, 1, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 32u && next == 32u, "TLAS cap 32");
  s_init(&x); tlas(&x, 0, 0, I, 4, 0); tlas(&x, T, 0, I + 0x1000, 4, 0);
  n = plan_tlas(&x, 0, t, &next); CHECK(n == 0u, "null TLAS dst is not batched");
}

static void t_env(void) {
  CHECK(execRtBatchExtParse(NULL) == 1, "XNATIVE_RT_BATCH_EXT unset -> on");
  CHECK(execRtBatchExtParse("1") == 1 && execRtBatchExtParse("") == 1, "1 / empty -> on");
  CHECK(execRtBatchExtParse("0") == 0, "XNATIVE_RT_BATCH_EXT=0 -> off (exact old path)");
}

static void t_fast_trace(void) {
  const uint32_t AU = EXEC_RT_BUILD_ALLOW_UPDATE;
  const uint32_t AC = EXEC_RT_BUILD_ALLOW_COMPACTION;
  const uint32_t FT = EXEC_RT_BUILD_PREFER_FAST_TRACE;
  const uint32_t FB = EXEC_RT_BUILD_PREFER_FAST_BUILD;
  const uint32_t MM = EXEC_RT_BUILD_MINIMIZE_MEMORY;
  const uint32_t PU = EXEC_RT_BUILD_PERFORM_UPDATE;

  const uint32_t U_NONE = EXEC_RT_USAGE_NONE;
  const uint32_t U_REFIT = EXEC_RT_USAGE_REFIT;
  const uint32_t U_FB = EXEC_RT_USAGE_PREFER_FAST_BUILD;
  const uint32_t U_FI = EXEC_RT_USAGE_PREFER_FAST_INTERSECTION;

  // 1. Env parser & cached mode
  CHECK(execRtFastTraceParse(NULL) == 1, "XNATIVE_RT_FAST_TRACE unset -> default 1");
  CHECK(execRtFastTraceParse("") == 1, "XNATIVE_RT_FAST_TRACE empty -> default 1");
  CHECK(execRtFastTraceParse("abc") == 1, "XNATIVE_RT_FAST_TRACE invalid -> default 1");
  CHECK(execRtFastTraceParse("0") == 0 && execRtFastTraceParse("-3") == 0, "0 / negative -> mode 0");
  CHECK(execRtFastTraceParse("1") == 1, "1 -> mode 1");
  CHECK(execRtFastTraceParse("2") == 2 && execRtFastTraceParse("7") == 2, "2 / >2 -> clamped to mode 2");
  int envMode = execRtFastTraceMode();
  CHECK(envMode == execRtFastTraceParse(getenv("XNATIVE_RT_FAST_TRACE")),
        "execRtFastTraceMode() matches env (got %d)", envMode);
  CHECK(execRtFastTraceMode() == envMode, "execRtFastTraceMode() cached consistently");

  // 2. Exhaustive BLAS matrix over all 64 flag combos x static {0,1} x mode {0,1,2}
  for (int mode = 0; mode <= 2; ++mode) {
    for (int is_static = 0; is_static <= 1; ++is_static) {
      for (uint32_t f = 0; f < 64u; ++f) {
        uint32_t got = execRtBlasUsageBits(f, is_static, mode);
        uint32_t want = U_NONE;
        if (is_static) {
          want = (mode >= 1) ? U_FI : U_NONE;
        } else {
          if (f & AU) want |= U_REFIT;
          if (f & FB) want |= U_FB;
          if (mode >= 1 && !(f & FB) && ((f & FT) || !(f & (AU | PU)))) want |= U_FI;
        }
        CHECK(got == want, "BLAS usage f=0x%x static=%d mode=%d got=0x%x want=0x%x", f, is_static, mode, got, want);
        // Never emit PreferFastIntersection in mode 0.
        if (mode == 0) CHECK((got & U_FI) == 0u, "mode 0 must never set PreferFastIntersection");
        // Never combine PreferFastBuild and PreferFastIntersection.
        CHECK(!((got & U_FB) && (got & U_FI)), "PreferFastBuild and PreferFastIntersection must never coexist");
      }
    }
  }

  // Spot-checks on key real-world BLAS descriptors:
  // Static BLAS (extracted guest BVH)
  CHECK(execRtBlasUsageBits(0u, 1, 0) == U_NONE, "static BLAS mode 0 -> None");
  CHECK(execRtBlasUsageBits(0u, 1, 1) == U_FI, "static BLAS mode 1 -> PreferFastIntersection");
  CHECK(execRtBlasUsageBits(0u, 1, 2) == U_FI, "static BLAS mode 2 -> PreferFastIntersection");
  // Rehydrated static world mesh (PREFER_FAST_TRACE | MINIMIZE_MEMORY)
  CHECK(execRtBlasUsageBits(FT | MM, 0, 0) == U_NONE, "rehydrate mode 0 -> None");
  CHECK(execRtBlasUsageBits(FT | MM, 0, 1) == U_FI, "rehydrate mode 1 -> PreferFastIntersection");
  // Non-update, non-fast-build dynamic BLAS (flags=0 or ALLOW_COMPACTION)
  CHECK(execRtBlasUsageBits(0u, 0, 1) == U_FI, "non-update BLAS flags=0 mode 1 -> PreferFastIntersection");
  CHECK(execRtBlasUsageBits(AC, 0, 1) == U_FI, "non-update BLAS ALLOW_COMPACTION mode 1 -> PreferFastIntersection");
  // Fast-build dynamic BLAS (even if PREFER_FAST_TRACE is also erroneously set)
  CHECK(execRtBlasUsageBits(FB, 0, 1) == U_FB, "PREFER_FAST_BUILD -> PreferFastBuild only");
  CHECK(execRtBlasUsageBits(FB | FT, 0, 1) == U_FB, "FAST_BUILD|FAST_TRACE -> PreferFastBuild only");
  CHECK(execRtBlasUsageBits(FB | AU, 0, 1) == (U_REFIT | U_FB), "FAST_BUILD|ALLOW_UPDATE -> Refit|PreferFastBuild");
  // Updateable BLAS without vs with PREFER_FAST_TRACE, and refit flag invariance (initial build == PERFORM_UPDATE)
  CHECK(execRtBlasUsageBits(AU, 0, 1) == U_REFIT, "ALLOW_UPDATE alone -> Refit only");
  CHECK(execRtBlasUsageBits(AU | PU, 0, 1) == U_REFIT, "ALLOW_UPDATE|PERFORM_UPDATE -> Refit only");
  CHECK(execRtBlasUsageBits(AU | FT, 0, 1) == (U_REFIT | U_FI), "ALLOW_UPDATE|FAST_TRACE -> Refit|PreferFastIntersection");
  CHECK(execRtBlasUsageBits(AU | FT | PU, 0, 1) == (U_REFIT | U_FI), "ALLOW_UPDATE|FAST_TRACE|PERFORM_UPDATE parity");
  CHECK(execRtBlasUsageBits(PU, 0, 1) == U_NONE, "PERFORM_UPDATE alone does not force PreferFastIntersection");

  // 3. Exhaustive TLAS matrix over all 64 flag combos x counts x wide {0,1} x mode {0,1,2}
  static const uint32_t kTlasCounts[] = {0u, 1u, 63u, 64u, 731u, 6434u};
  for (int mode = 0; mode <= 2; ++mode) {
    for (int wide = 0; wide <= 1; ++wide) {
      for (size_t ci = 0; ci < sizeof(kTlasCounts) / sizeof(kTlasCounts[0]); ++ci) {
        uint32_t n = kTlasCounts[ci];
        for (uint32_t f = 0; f < 64u; ++f) {
          uint32_t got = execRtTlasUsageBits(f, n, wide, mode);
          uint32_t want = U_NONE;
          if (execRtTlasRefitUsageW(f, n, wide)) want |= U_REFIT;
          if (f & FB) want |= U_FB;
          if (!(f & FB) && (mode >= 2 || (mode >= 1 && (f & FT)))) want |= U_FI;
          CHECK(got == want, "TLAS usage f=0x%x n=%u wide=%d mode=%d got=0x%x want=0x%x", f, n, wide, mode, got, want);
          if (mode == 0) CHECK((got & U_FI) == 0u, "TLAS must not set PreferFastIntersection in mode 0");
          if (mode == 1 && !(f & FT)) CHECK((got & U_FI) == 0u, "TLAS without explicit FT must not set FI in mode 1");
          CHECK(!((got & U_FB) && (got & U_FI)), "TLAS must never combine PreferFastBuild and PreferFastIntersection");
          // Parity between execRtPrebuild (instCount) and prepTlas (capCount) when capCount is padded for isUpdate.
          uint32_t cap = execRtTlasCapCountForOp(n, 0u, f, (f & PU) ? 1 : 0, wide, 1);
          uint32_t gotCap = execRtTlasUsageBits(f, cap, wide, mode);
          CHECK(gotCap == got, "TLAS prebuild/build usage parity f=0x%x n=%u cap=%u wide=%d mode=%d", f, n, cap, wide, mode);
        }
      }
    }
  }
  CHECK(execRtTlasUsageBits(FT, 6434u, 1, 0) == U_REFIT, "TLAS big FT mode 0 -> Refit only");
  CHECK(execRtTlasUsageBits(0u, 6434u, 1, 1) == U_REFIT, "TLAS big flags=0 mode 1 -> Refit only");
  CHECK(execRtTlasUsageBits(FT, 6434u, 1, 1) == (U_REFIT | U_FI), "TLAS big FT mode 1 -> Refit|PreferFastIntersection");
  CHECK(execRtTlasUsageBits(FT, 32u, 1, 1) == U_FI, "TLAS small FT mode 1 -> PreferFastIntersection");
  CHECK(execRtTlasUsageBits(AU | FT, 6434u, 1, 1) == (U_REFIT | U_FI), "TLAS AU|FT mode 1 -> Refit|PreferFastIntersection");
  CHECK(execRtTlasUsageBits(AU | FT | PU, 6434u, 1, 1) == (U_REFIT | U_FI), "TLAS AU|FT|PU mode 1 parity");
  CHECK(execRtTlasUsageBits(FT | FB, 6434u, 1, 1) == U_FB, "TLAS FT|FB mode 1 -> PreferFastBuild only");
  CHECK(execRtTlasUsageBits(0u, 6434u, 1, 2) == (U_REFIT | U_FI), "TLAS big flags=0 mode 2 -> Refit|PreferFastIntersection");
  CHECK(execRtTlasUsageBits(FT, 6434u, 1, 2) == (U_REFIT | U_FI), "TLAS big FT mode 2 -> Refit|PreferFastIntersection");
  CHECK(execRtTlasUsageBits(FB, 6434u, 1, 2) == (U_REFIT | U_FB), "TLAS big FB mode 2 -> Refit|PreferFastBuild");
}

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(uint32_t n) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng % n); }
static void t_fuzz(void) {
  uint32_t runs = 0, deferred = 0, tl = 0;
  for (uint32_t it = 0; it < 4000; ++it) {
    S x; s_init(&x);
    uint32_t len = 4 + rnd(40);
    for (uint32_t k = 0; k < len; ++k) {
      uint32_t r = rnd(100);
      uint64_t key = 0x10000ull + 0x100ull * rnd(10);
      if (r < 50) blas(&x, key + rnd(2) * 0x10, rnd(4) == 0 ? 0x10000ull + 0x100ull * rnd(10) : 0);
      else if (r < 72) query(&x, 0x10000ull + 0x100ull * rnd(10), (rnd(3) ? 0x10000ull + 0x100ull * rnd(12) : 0x900000ull) + 8ull * rnd(4) + (rnd(20) ? 0 : 4),
                             rnd(8) ? EXEC_RT_WRITE_COMPACT_SIZE : EXEC_RT_COPY_CLONE);
      else if (r < 77) op(&x, EXEC_OP_LIST, 0);
      else if (r < 82) op(&x, EXEC_OP_BARRIER, 0);
      else tlas(&x, key, rnd(3) ? 0 : 0x10000ull + 0x100ull * rnd(10), 0x10000ull + 0x100ull * rnd(12), 1 + rnd(3), rnd(2));
      if (x.nb && rnd(30) == 0) x.b[x.nb - 1].first_geom = 99u;
      if (x.nc && rnd(30) == 0) x.c[x.nc - 1].pad = 99u;
    }
    ExecStream *s = s_get(&x);
    for (uint32_t i = 0; i < s->nops; ++i) {
      ExecOp o = s->ops[i];
      if (o.op != EXEC_OP_BUILD_AS) continue;
      if (s->build_as[o.at].type == EXEC_RT_TYPE_BLAS) {
        uint32_t cap = rnd(4) ? 256u : 1u + rnd(6);
        Plan p = plan_blas(&x, i, cap);
        runs++; deferred += p.nc;
        CHECK(p.nb >= 1u && p.next > i, "fuzz %u@%u: a BLAS starts a run", it, i);
        CHECK(oracle_blas(s, i, p.next, &p), "fuzz %u@%u: plan (nb=%u nc=%u next=%u) invalid", it, i, p.nb, p.nc, p.next);
        CHECK(oracle_blas_maximal(s, i, &p, cap), "fuzz %u@%u: run stopped early at %u", it, i, p.next);
      } else {
        const ExecBuildAS *t[EXEC_RT_TLAS_RUN_CAP]; uint32_t next = 0;
        uint32_t n = plan_tlas(&x, i, t, &next);
        tl += n > 1u;
        CHECK(n >= 1u && oracle_tlas(s, i, next, t, n), "fuzz %u@%u: TLAS plan n=%u invalid", it, i, n);
        if (next < s->nops && n < EXEC_RT_TLAS_RUN_CAP && s->ops[next].op == EXEC_OP_BUILD_AS &&
            s->build_as[s->ops[next].at].type == EXEC_RT_TYPE_TLAS && s->build_as[s->ops[next].at].first_geom != 99u) {
          t[n] = &s->build_as[s->ops[next].at];
          CHECK(!oracle_tlas(s, i, next + 1u, t, n + 1u), "fuzz %u@%u: TLAS run stopped early at %u", it, i, next);
        }
      }
    }
  }
  CHECK(runs > 10000u && deferred > 1000u && tl > 1000u, "fuzz coverage runs=%u deferred=%u tlas_batches=%u", runs, deferred, tl);
}

// ---- RT_JOIN: builds behind the copies of the size words ----
typedef struct { S x; ExecCopy cp[MAXOP]; ExecBarrier br[MAXOP]; uint32_t ncp, nbr; } J;
static void j_copy(J *j, uint64_t from, uint64_t to, uint64_t bytes, uint32_t kind) {
  j->cp[j->ncp] = (ExecCopy){.kind = kind, .from_va = from, .to_va = to, .bytes = bytes};
  op(&j->x, EXEC_OP_COPY, j->ncp++);
}
static void j_bar(J *j, uint32_t after) { j->br[j->nbr] = (ExecBarrier){.after = after, .before = EXEC_STAGE_COMPUTE}; op(&j->x, EXEC_OP_BARRIER, j->nbr++); }
static int cb_tail(void *ctx, const ExecBuildAS *b, const ExecCopyAS *const *q, uint32_t nq, const ExecCopy *const *c, uint32_t nc) {
  (void)ctx; (void)q; (void)nq; (void)c; (void)nc;
  return b->first_geom != 99u;
}
static int g_alias_ok;
typedef struct { Plan p; uint32_t more, from, to; ExecRtJoinWhy why; } Join;
static Join j_plan(J *j, uint32_t first) {
  Join r; memset(&r, 0, sizeof r);
  ExecStream *s = s_get(&j->x);
  s->copies = j->cp; s->ncopies = j->ncp; s->barriers = j->br; s->nbarriers = j->nbr;
  r.p = plan_blas(&j->x, first, EXEC_RT_BLAS_RUN_CAP);
  s = s_get(&j->x);
  s->copies = j->cp; s->ncopies = j->ncp; s->barriers = j->br; s->nbarriers = j->nbr;
  ExecRtBlasRun run = {r.p.nb, r.p.nc, r.p.next};
  r.more = execRtBlasTailCollect(s, &run, s->nops, r.p.b, r.p.q, EXEC_RT_BLAS_RUN_CAP, cb_tail, NULL, g_alias_ok, &r.from, &r.to, &r.why);
  return r;
}
static J *j_base(void) {   // 2 builds with queries, a barrier, their 2 words copied out, a barrier
  static J j; memset(&j, 0, sizeof j);
  blas(&j.x, 0x10000, 0); query(&j.x, 0x10000, 0x900000, EXEC_RT_WRITE_COMPACT_SIZE);
  blas(&j.x, 0x20000, 0x28000); query(&j.x, 0x20000, 0x900008, EXEC_RT_WRITE_COMPACT_SIZE);
  j_bar(&j, EXEC_STAGE_COMPUTE);
  j_copy(&j, 0x900000, 0xa00000, 8, EXEC_COPY_MEMORY); j_copy(&j, 0x900008, 0xa00008, 8, EXEC_COPY_MEMORY);
  j_bar(&j, EXEC_STAGE_COPY);
  return &j;
}
static int hit(uint64_t a, uint64_t an, uint64_t b, uint64_t bn) { return an && bn && a < b + bn && b < a + an; }
static void t_join(void) {
  J *j = j_base();
  blas(&j->x, 0x30000, 0); op(&j->x, EXEC_OP_LIST, 0); blas(&j->x, 0x40000, 0x48000); tlas(&j->x, 0x50000, 0, 0x60000, 1, 0);
  Join r = j_plan(j, 0);
  CHECK(r.more == 2u && r.p.nb == 2u && r.p.nc == 2u && r.why == EXEC_RT_JOIN_DONE, "join: both later builds taken (%u, why %u)", r.more, r.why);
  CHECK(r.from == 8u && r.to == 11u && r.p.b[2] == &j->x.b[2] && r.p.b[3] == &j->x.b[3], "join: range %u..%u", r.from, r.to);
  j = j_base(); tlas(&j->x, 0x50000, 0, 0x60000, 1, 0); r = j_plan(j, 0);
  CHECK(!r.more && !r.to && r.why == EXEC_RT_JOIN_NONE, "join: scene list next, nothing to take");
  j = j_base(); j_bar(j, EXEC_STAGE_PIXEL | EXEC_STAGE_COMPUTE); blas(&j->x, 0x30000, 0); r = j_plan(j, 0);
  CHECK(r.more == 1u && r.from == 9u, "join: a barrier behind drawing does not stop it");
  j = j_base(); j_bar(j, EXEC_STAGE_COMPUTE | EXEC_BARRIER_EXPLICIT_ALIAS); blas(&j->x, 0x30000, 0); r = j_plan(j, 0);
  CHECK(!r.more && r.why == EXEC_RT_JOIN_BARRIER, "join: memory that changes hands stops it");
  g_alias_ok = 1; r = j_plan(j, 0); g_alias_ok = 0;
  CHECK(r.more == 1u, "join: or not, in mode 2");
  j = j_base(); op(&j->x, EXEC_OP_DISPATCH, 0); blas(&j->x, 0x30000, 0); r = j_plan(j, 0);
  CHECK(!r.more && r.why == EXEC_RT_JOIN_OTHER_OP, "join: a dispatch between stops it");
  j = j_base(); j_copy(j, 0x900000, 0xb00000, 4096, EXEC_COPY_MEMORY); blas(&j->x, 0x30000, 0); r = j_plan(j, 0);
  CHECK(!r.more && r.why == EXEC_RT_JOIN_COPY, "join: a large copy stops it");
  j = j_base(); j_copy(j, 0, 0xb00000, 8, EXEC_COPY_FILL); blas(&j->x, 0x30000, 0); r = j_plan(j, 0);
  CHECK(!r.more && r.why == EXEC_RT_JOIN_COPY, "join: another kind of copy stops it");
  static const struct { uint64_t dst, src; const char *n; } bad[] = {
    {0x10000, 0, "same object as a first build"}, {0x28000, 0, "source of a first update"}, {0x30000, 0x20000, "updates a first build"},
    {0x900000, 0, "owns a query's word"}, {0x30000, 0x900000, "reads a query's word"}, {0xa00000, 0, "owns a copied word"}, {0x30000, 0xa00000, "reads a copied word"}};
  for (uint32_t k = 0; k < sizeof bad / sizeof bad[0]; ++k) {
    j = j_base(); blas(&j->x, bad[k].dst, bad[k].src); r = j_plan(j, 0);
    CHECK(!r.more && r.why == EXEC_RT_JOIN_HAZARD, "join: %s", bad[k].n);
    j = j_base(); blas(&j->x, 0x30000, 0); blas(&j->x, bad[k].dst, bad[k].src == 0x20000 ? 0x30000 : bad[k].src); r = j_plan(j, 0);
    CHECK(r.more == 1u && r.to == 9u, "join: the first is taken, the second not: %s", bad[k].n);
  }
  j = j_base(); blas(&j->x, 0x30000, 0); j->x.b[j->x.nb - 1].first_geom = 99u; r = j_plan(j, 0);
  CHECK(!r.more && r.why == EXEC_RT_JOIN_MEMORY, "join: shared memory");
  j = j_base(); blas(&j->x, 0x30000, 0); op(&j->x, EXEC_OP_LIST, 0); query(&j->x, 0x30000, 0x910000, EXEC_RT_WRITE_COMPACT_SIZE); r = j_plan(j, 0);
  CHECK(!r.more && !r.to && r.why == EXEC_RT_JOIN_OTHER_OP, "join: a later build with a size query of its own keeps its batch");
}
static void t_join_fuzz(void) {
  uint32_t took = 0, left = 0;
  for (uint32_t it = 0; it < 6000; ++it) {
    static J j; memset(&j, 0, sizeof j);
    const uint32_t a = 1 + rnd(4), c = rnd(4), t = 1 + rnd(4);
#define VA (0x10000ull + 0x100ull * rnd(24))
    for (uint32_t k = 0; k < a; ++k) { blas(&j.x, VA, rnd(3) ? 0 : VA); if (rnd(2)) query(&j.x, j.x.b[j.x.nb - 1].dst_va, VA + 8 * rnd(4), EXEC_RT_WRITE_COMPACT_SIZE); }
    if (rnd(3)) j_bar(&j, rnd(12) ? EXEC_STAGE_COMPUTE | (rnd(2) ? EXEC_STAGE_GEOMETRY : 0u) : EXEC_BARRIER_EXPLICIT_ALIAS);
    for (uint32_t k = 0; k < c; ++k) j_copy(&j, VA + 8 * rnd(4), VA + 8 * rnd(4), 8u << rnd(3), rnd(20) ? EXEC_COPY_MEMORY : EXEC_COPY_FILL);
    if (rnd(3)) j_bar(&j, EXEC_STAGE_COPY);
    for (uint32_t k = 0; k < t; ++k) { blas(&j.x, VA, rnd(3) ? 0 : VA); if (rnd(20) == 0) j.x.b[j.x.nb - 1].first_geom = 99u; }
    const Join r = j_plan(&j, 0);
    if (!r.more) { left++; continue; }
    took++;
    uint32_t seen = 0; int ok = r.from >= r.p.next && r.to > r.from;
    for (uint32_t i = r.p.next; i < r.from; ++i) if (j.x.ops[i].op == EXEC_OP_BARRIER && (j.br[j.x.ops[i].at].after & EXEC_BARRIER_EXPLICIT_ALIAS)) ok = 0;
    for (uint32_t i = r.from; i < r.to; ++i) if (j.x.ops[i].op == EXEC_OP_BUILD_AS) ok &= r.p.b[r.p.nb + seen++] == &j.x.b[j.x.ops[i].at];
    ok &= seen == r.more;
    for (uint32_t k = r.p.nb; k < r.p.nb + r.more; ++k) {
      const uint64_t d = K(r.p.b[k]->dst_va), f = K(r.p.b[k]->src_va), fn = r.p.b[k]->src_va ? 256 : 0;
      if (r.p.b[k]->first_geom == 99u) ok = 0;
      for (uint32_t e = 0; e < k; ++e) {
        const uint64_t pd = K(r.p.b[e]->dst_va), pf = K(r.p.b[e]->src_va), pn = r.p.b[e]->src_va ? 256 : 0;
        if (hit(d, 256, pd, 256) || hit(d, 256, pf, pn) || hit(f, fn, pd, 256)) ok = 0;
      }
      for (uint32_t q = 0; q < r.p.nc; ++q) if (hit(r.p.q[q]->dst_va, 8, d, 256) || hit(r.p.q[q]->dst_va, 8, f, fn)) ok = 0;
      for (uint32_t i = r.p.next; i < r.from; ++i) if (j.x.ops[i].op == EXEC_OP_COPY) {
        const ExecCopy *y = &j.cp[j.x.ops[i].at];
        if (y->kind != EXEC_COPY_MEMORY || hit(y->to_va, y->bytes, d, 256) || hit(y->to_va, y->bytes, f, fn) || hit(y->from_va, y->bytes, d, 256)) ok = 0;
      }
    }
    CHECK(ok, "join fuzz %u: %u builds taken over something they touch", it, r.more);
  }
  CHECK(took > 1000u && left > 500u, "join fuzz: took %u left %u", took, left);
}

static void run_all(void) { t_r32377(); t_blas_hazards(); t_tlas(); t_env(); t_join(); g_rng = 0x51ed270b2f6ce1d3ull; t_join_fuzz(); t_fast_trace(); g_rng = 0x9e3779b97f4a7c15ull; t_fuzz(); }

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) {
    static const struct { uint32_t bit; const char *name; } negs[] = {
      {EXEC_RT_NEG_WAW, "WAW"}, {EXEC_RT_NEG_WAR_SRC, "WAR_SRC"}, {EXEC_RT_NEG_RAW, "RAW"},
      {EXEC_RT_NEG_QDST_KEY, "QDST_KEY"}, {EXEC_RT_NEG_QDST_OVL, "QDST_OVL"},
      {EXEC_RT_NEG_MODE, "MODE"}, {EXEC_RT_NEG_OTHER_OP, "OTHER_OP"}, {EXEC_RT_NEG_OWNER, "OWNER"},
      {EXEC_RT_NEG_DUPQ, "DUPQ"}, {EXEC_RT_NEG_BUILD_CB, "BUILD_CB"}, {EXEC_RT_NEG_T_WAW, "T_WAW"},
      {EXEC_RT_NEG_T_CHAIN, "T_CHAIN"}, {EXEC_RT_NEG_T_INST, "T_INST"}, {EXEC_RT_NEG_T_TYPE, "T_TYPE"},
      {EXEC_RT_NEG_ENV, "ENV"}, {EXEC_RT_NEG_J_BARRIER, "J_BARRIER"}, {EXEC_RT_NEG_J_BUILD, "J_BUILD"},
      {EXEC_RT_NEG_J_QUERY, "J_QUERY"}, {EXEC_RT_NEG_J_COPY, "J_COPY"}, {EXEC_RT_NEG_J_CB, "J_CB"}, {EXEC_RT_NEG_J_OWNQ, "J_OWNQ"},
    };
    uint32_t caught = 0, total = (uint32_t)(sizeof negs / sizeof negs[0]);
    for (uint32_t k = 0; k < total; k++) {
      g_neg = negs[k].bit; g_fail = 0; g_checks = 0;
      run_all();
      printf("neg %-10s failed_checks=%u/%u -> %s\n", negs[k].name, g_fail, g_checks, g_fail ? "caught" : "MISSED");
      caught += g_fail != 0;
    }
    if (caught == total) { printf("test_rt_batch --neg: NEG CONTROL DETECTED ALL %u/%u\n", caught, total); return 1; }
    printf("test_rt_batch --neg: NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 2;
  }
  run_all();
  if (g_fail) { printf("test_rt_batch: FAIL %u/%u checks\n", g_fail, g_checks); return 1; }
  printf("test_rt_batch: OK %u checks\n", g_checks);
  return 0;
}
