// exec_rt_batch.h: plans batches of ray acceleration-structure ops. Pure C.
// BLAS run: a BUILD_AS(BLAS) op followed by more BLAS builds and EXEC_RT_WRITE_COMPACT_SIZE queries (LIST ops skipped, nothing else)
// collapses into one BLAS batch with every size query deferred to the end of the batch. A deferred query must name a build of this run
// (src key == that build's dst key, at most one query per build), so the executor writes it from the exact AS object of that build (post
// query, robust to cache eviction later in the run). Key-level hazards (40-bit 256B-aligned VA keys, as the RT registry keys native ASes)
// split the run:
// later build dst == earlier build dst (WAW) / earlier build src (WAR on a refit source) / pending query dst key,
// later build src == earlier build dst (RAW refit chain) / pending query dst key,
// query dst word overlaps another pending query word, or its key equals any build dst/src key in the run. Physical aliasing (two guest
// VAs on one page) is left to the caller's check callbacks.
// TLAS run: consecutive BUILD_AS(TLAS) ops (LIST skipped) with pairwise disjoint dst keys, no src/dst chaining, and no instance-array /
// dst-header overlap in either direction (the batch writes every header before any instance read).
#ifndef XNATIVE_EXEC_RT_BATCH_H
#define XNATIVE_EXEC_RT_BATCH_H

#include <stdint.h>
#include "exec.h"

// For tests/unit/test_rt_batch.c --neg; compiles to 0 in production.
#ifndef EXEC_RT_BATCH_NEG
#define EXEC_RT_BATCH_NEG(bit) 0
#endif
enum {
  EXEC_RT_NEG_WAW = 1u << 0, EXEC_RT_NEG_WAR_SRC = 1u << 1, EXEC_RT_NEG_RAW = 1u << 2,
  EXEC_RT_NEG_QDST_KEY = 1u << 4, EXEC_RT_NEG_QDST_OVL = 1u << 5, EXEC_RT_NEG_MODE = 1u << 6,
  EXEC_RT_NEG_OTHER_OP = 1u << 7, EXEC_RT_NEG_OWNER = 1u << 8, EXEC_RT_NEG_DUPQ = 1u << 9,
  EXEC_RT_NEG_BUILD_CB = 1u << 10, EXEC_RT_NEG_T_WAW = 1u << 11, EXEC_RT_NEG_T_CHAIN = 1u << 12,
  EXEC_RT_NEG_T_INST = 1u << 13, EXEC_RT_NEG_T_TYPE = 1u << 14, EXEC_RT_NEG_ENV = 1u << 15,
  EXEC_RT_NEG_J_BARRIER = 1u << 16, EXEC_RT_NEG_J_BUILD = 1u << 17, EXEC_RT_NEG_J_QUERY = 1u << 18, EXEC_RT_NEG_J_COPY = 1u << 19,
  EXEC_RT_NEG_J_CB = 1u << 20, EXEC_RT_NEG_J_OWNQ = 1u << 21
};

enum { EXEC_RT_BLAS_RUN_CAP = 256u, EXEC_RT_TLAS_RUN_CAP = 32u, EXEC_RT_TLAS_HDR_BYTES = 64u };

// The negative test checks that only the string "0" turns batching off.
static inline int execRtBatchExtParse(const char *v) { return EXEC_RT_BATCH_NEG(EXEC_RT_NEG_ENV) ? 1 : !(v && v[0] == '0' && !v[1]); }

static inline uint64_t execRtBatchKey(uint64_t va) { return va & 0xffffffff00ull; }

// Optional caller checks (NULL = accept). Return nonzero to accept the candidate.
typedef struct {
  void *ctx;
  // A BLAS build that would be encoded before already-deferred queries `pend` (npend >= 1).
  int (*build_ok)(void *ctx, const ExecBuildAS *b, const ExecCopyAS *const *pend, uint32_t npend);
  // A size query to defer behind builds[0..nb) and after the earlier deferred queries pend[0..npend).
  int (*compact_ok)(void *ctx, const ExecCopyAS *q, const ExecBuildAS *const *builds, uint32_t nb,
                    const ExecCopyAS *const *pend, uint32_t npend);
  // A TLAS joining prior[0..n) (n >= 1).
  int (*tlas_ok)(void *ctx, const ExecBuildAS *t, const ExecBuildAS *const *prior, uint32_t n);
} ExecRtBatchCheck;

typedef struct {
  uint32_t nb;     // builds collected
  uint32_t nc;     // size queries deferred
  uint32_t next;   // first op index NOT consumed (caller resumes there)
} ExecRtBlasRun;

static inline int execRtBlasSrcKey(const ExecBuildAS *b, uint64_t *src) {
  *src = execRtBatchKey(b->src_va);
  return *src != 0ull;
}

// builds[cap], compacts[cap], compact_build[cap] (index into builds of the build each query reads). Returns nb.
static inline uint32_t execRtBlasRunCollect(const ExecStream *s, uint32_t first, uint32_t end,
                                            const ExecBuildAS **builds, const ExecCopyAS **compacts,
                                            uint32_t *compact_build, uint32_t cap,
                                            const ExecRtBatchCheck *chk, ExecRtBlasRun *out) {
  ExecRtBlasRun r = {0u, 0u, first};
  uint8_t has_q[EXEC_RT_BLAS_RUN_CAP];
  if (cap > EXEC_RT_BLAS_RUN_CAP) cap = EXEC_RT_BLAS_RUN_CAP;
  if (!s || first >= end || end > s->nops || !cap) { if (out) *out = r; return 0u; }
  for (uint32_t j = first; j < end; ++j) {
    const ExecOp jo = s->ops[j];
    if (jo.op == EXEC_OP_LIST || (EXEC_RT_BATCH_NEG(EXEC_RT_NEG_OTHER_OP) && jo.op == EXEC_OP_BARRIER)) {
      if (r.nb) { r.next = j + 1u; continue; }
      break;
    }
    if (jo.op == EXEC_OP_BUILD_AS) {
      if (jo.at >= s->nbuild_as || r.nb >= cap) break;
      const ExecBuildAS *b = &s->build_as[jo.at];
      if (b->type != EXEC_RT_TYPE_BLAS) break;
      const uint64_t dst = execRtBatchKey(b->dst_va);
      uint64_t src = 0ull;
      const int has_src = execRtBlasSrcKey(b, &src);
      int bad = 0;
      for (uint32_t k = 0; k < r.nb && !bad; ++k) {
        const uint64_t pd = execRtBatchKey(builds[k]->dst_va);
        uint64_t ps = 0ull;
        const int p_src = execRtBlasSrcKey(builds[k], &ps);
        if (dst && dst == pd && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_WAW)) bad = 1;                     // WAW
        if (dst && p_src && dst == ps && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_WAR_SRC)) bad = 1;        // WAR on a refit source
        if (has_src && src == pd && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_RAW)) bad = 1;                 // RAW refit / clone chain
      }
      for (uint32_t c = 0; c < r.nc && !bad; ++c) {
        const uint64_t qd = execRtBatchKey(compacts[c]->dst_va);
        if (((dst && dst == qd) || (has_src && src == qd)) && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_QDST_KEY)) bad = 1;
        // The deferred query must read the build it followed. Implied by the WAW check (a query's src is a run build's dst); kept as a
        // guard.
        if (dst && dst == execRtBatchKey(compacts[c]->src_va)) bad = 1;
      }
      if (bad) break;
      if (r.nc && chk && chk->build_ok && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_BUILD_CB) &&
          !chk->build_ok(chk->ctx, b, compacts, r.nc)) break;
      has_q[r.nb] = 0u;
      builds[r.nb++] = b;
      r.next = j + 1u;
      continue;
    }
    if (jo.op == EXEC_OP_COPY_AS && r.nb) {
      if (jo.at >= s->ncopy_as || r.nc >= cap) break;
      const ExecCopyAS *q = &s->copy_as[jo.at];
      if ((q->mode != EXEC_RT_WRITE_COMPACT_SIZE && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_MODE)) || !q->dst_va || (q->dst_va & 7u) || q->dst_va > UINT64_MAX - 8u) break;
      const uint64_t qs = execRtBatchKey(q->src_va), qd = execRtBatchKey(q->dst_va);
      uint32_t owner = UINT32_MAX;
      int bad = !qs;
      for (uint32_t k = 0; k < r.nb && !bad; ++k) {
        const uint64_t pd = execRtBatchKey(builds[k]->dst_va);
        uint64_t ps = 0ull;
        const int p_src = execRtBlasSrcKey(builds[k], &ps);
        if ((qd == pd || (p_src && qd == ps)) && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_QDST_KEY)) bad = 1;
        if (pd == qs) owner = k;   // dst keys are unique within the run
      }
      for (uint32_t c = 0; c < r.nc && !bad; ++c) {
        const uint64_t od = compacts[c]->dst_va;
        if (q->dst_va < od + 8u && od < q->dst_va + 8u && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_QDST_OVL)) bad = 1;
      }
      if (bad) break;
      if (owner == UINT32_MAX) { if (!EXEC_RT_BATCH_NEG(EXEC_RT_NEG_OWNER)) break; owner = 0u; }
      if (has_q[owner] && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_DUPQ)) break;
      if (chk && chk->compact_ok && !chk->compact_ok(chk->ctx, q, builds, r.nb, compacts, r.nc)) break;
      has_q[owner] = 1u;
      compact_build[r.nc] = owner;
      compacts[r.nc++] = q;
      r.next = j + 1u;
      continue;
    }
    break;
  }
  if (out) *out = r;
  return r.nb;
}

// RT_JOIN: the title builds a batch, copies the size words of its queries out, and then builds a few more objects. Those later builds join
// the run in front of the copies when nothing between can touch them: only LISTs, small buffer copies and barriers. The caller applies those
// barriers in front of the joined batch as well; the copies stay where they are and run after it. A barrier behind drawing costs no extra wait:
// the first build waits for everything recorded before it anyway (encode(), "bottom-of-pipe ordering points"), and no drawing can stand between.
// Barriers of memory that changes hands (EXPLICIT_ALIAS) stop it unless alias_ok.
// Returns how many builds were added behind builds[0..run->nb); the ops in [*from, *to) that build are then done.
// tail_ok (required): physical checks of one later build against the run's queries and the copies in between.
enum { EXEC_RT_JOIN_COPIES = 64u, EXEC_RT_JOIN_BYTES = 256u };
typedef enum { EXEC_RT_JOIN_NONE, EXEC_RT_JOIN_DONE, EXEC_RT_JOIN_OTHER_OP, EXEC_RT_JOIN_BARRIER, EXEC_RT_JOIN_COPY, EXEC_RT_JOIN_HAZARD, EXEC_RT_JOIN_MEMORY, EXEC_RT_JOIN_WHYS } ExecRtJoinWhy;
typedef int (*ExecRtTailOk)(void *ctx, const ExecBuildAS *b, const ExecCopyAS *const *q, uint32_t nq, const ExecCopy *const *c, uint32_t nc);
static inline int execRtKeyHit(uint64_t va, uint64_t bytes, uint64_t key) {   // a byte range against the 256 bytes a key stands for
  const uint64_t a = va & 0xffffffffffull;
  return key && bytes && a < key + 256u && key < a + bytes;
}
static inline uint32_t execRtBlasTailCollect(const ExecStream *s, const ExecRtBlasRun *run, uint32_t end, const ExecBuildAS **builds,
                                             const ExecCopyAS *const *queries, uint32_t cap, ExecRtTailOk tail_ok, void *ctx, int alias_ok,
                                             uint32_t *from, uint32_t *to, ExecRtJoinWhy *why) {
  const ExecCopy *cp[EXEC_RT_JOIN_COPIES];
  uint32_t nc = 0u, n = 0u, j = run->next;
  int between = 0;
  *from = *to = 0u; *why = EXEC_RT_JOIN_NONE;
  if (!run->nb || !tail_ok || end > s->nops) return 0u;
  for (; j < end; ++j) {
    const ExecOp o = s->ops[j];
    if (o.op == EXEC_OP_LIST) continue;
    if (o.op == EXEC_OP_BARRIER) {
      const uint32_t a = s->barriers[o.at].after;
      if ((a & EXEC_BARRIER_EXPLICIT_ALIAS) && !alias_ok && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_J_BARRIER)) { *why = EXEC_RT_JOIN_BARRIER; return 0u; }
      between = 1;
      continue;
    }
    if (o.op == EXEC_OP_COPY) {
      const ExecCopy *c = &s->copies[o.at];
      if (c->kind != EXEC_COPY_MEMORY || !c->bytes || c->bytes > EXEC_RT_JOIN_BYTES || nc >= EXEC_RT_JOIN_COPIES) { *why = EXEC_RT_JOIN_COPY; return 0u; }
      cp[nc++] = c;
      between = 1;
      continue;
    }
    break;
  }
  if (j >= end) return 0u;
  if (s->ops[j].op != EXEC_OP_BUILD_AS || s->ops[j].at >= s->nbuild_as || s->build_as[s->ops[j].at].type != EXEC_RT_TYPE_BLAS) {
    if (s->ops[j].op != EXEC_OP_BUILD_AS) *why = EXEC_RT_JOIN_OTHER_OP;   // scene lists next: the usual end, nothing to join
    return 0u;
  }
  if (!between) { *why = EXEC_RT_JOIN_HAZARD; return 0u; }   // the run itself stopped at this build
  *from = j;
  for (; j < end; ++j) {
    const ExecOp o = s->ops[j];
    if (o.op == EXEC_OP_LIST) continue;
    if (o.op != EXEC_OP_BUILD_AS || o.at >= s->nbuild_as || run->nb + n >= cap) break;
    const ExecBuildAS *b = &s->build_as[o.at];
    if (b->type != EXEC_RT_TYPE_BLAS) break;
    const uint64_t dst = execRtBatchKey(b->dst_va);
    uint64_t src = 0ull;
    const int has_src = execRtBlasSrcKey(b, &src);
    int bad = !dst;
    for (uint32_t k = 0; k < run->nb + n && !bad; ++k) {
      const uint64_t pd = execRtBatchKey(builds[k]->dst_va);
      uint64_t ps = 0ull;
      const int p_src = execRtBlasSrcKey(builds[k], &ps);
      if ((dst == pd || (p_src && dst == ps) || (has_src && src == pd)) && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_J_BUILD)) bad = 1;
    }
    for (uint32_t k = 0; k < run->nc && !bad; ++k)
      if ((execRtKeyHit(queries[k]->dst_va, 8u, dst) || (has_src && execRtKeyHit(queries[k]->dst_va, 8u, src))) && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_J_QUERY)) bad = 1;
    for (uint32_t k = 0; k < nc && !bad; ++k)
      if ((execRtKeyHit(cp[k]->to_va, cp[k]->bytes, dst) || execRtKeyHit(cp[k]->from_va, cp[k]->bytes, dst) ||
           (has_src && execRtKeyHit(cp[k]->to_va, cp[k]->bytes, src))) && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_J_COPY)) bad = 1;
    if (bad) { if (!n) *why = EXEC_RT_JOIN_HAZARD; break; }
    if (!tail_ok(ctx, b, queries, run->nc, cp, nc) && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_J_CB)) { if (!n) *why = EXEC_RT_JOIN_MEMORY; break; }
    builds[run->nb + n++] = b;
    *to = j + 1u;
  }
  // A size query right behind them belongs to a batch with its build (deferred there, exact object): those builds keep their own.
  for (; n && j < end; ++j) {
    const ExecOp o = s->ops[j];
    if (o.op == EXEC_OP_LIST) continue;
    if (o.op == EXEC_OP_COPY_AS && o.at < s->ncopy_as && s->copy_as[o.at].mode == EXEC_RT_WRITE_COMPACT_SIZE && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_J_OWNQ)) { n = 0u; *why = EXEC_RT_JOIN_OTHER_OP; }
    break;
  }
  if (n) *why = EXEC_RT_JOIN_DONE; else *from = *to = 0u;
  return n;
}

static inline uint64_t execRtTlasInstBytes(const ExecBuildAS *t) {
  if (!t->instances_va || !t->instance_count) return 0ull;
  return (uint64_t)t->instance_count * (t->is_ptr_array ? 8ull : 64ull);
}
static inline int execRtRangesOverlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn) {
  if (!an || !bn) return 0;
  const uint64_t ae = a + an < a ? UINT64_MAX : a + an, be = b + bn < b ? UINT64_MAX : b + bn;
  return a < be && b < ae;
}

// Collects consecutive hazard-free TLAS builds starting at `first` into out[cap]; *next = first op not consumed.
static inline uint32_t execRtTlasRunCollect(const ExecStream *s, uint32_t first, uint32_t end,
                                            const ExecBuildAS **out, uint32_t cap,
                                            const ExecRtBatchCheck *chk, uint32_t *next) {
  uint32_t n = 0u, nx = first;
  if (cap > EXEC_RT_TLAS_RUN_CAP) cap = EXEC_RT_TLAS_RUN_CAP;
  if (s && first < end && end <= s->nops) {
    for (uint32_t j = first; j < end; ++j) {
      const ExecOp jo = s->ops[j];
      if (jo.op == EXEC_OP_LIST) { if (n) { nx = j + 1u; continue; } break; }
      if (jo.op != EXEC_OP_BUILD_AS || jo.at >= s->nbuild_as || n >= cap) break;
      const ExecBuildAS *t = &s->build_as[jo.at];
      if (t->type != EXEC_RT_TYPE_TLAS && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_T_TYPE)) break;
      const uint64_t dst = execRtBatchKey(t->dst_va), src = execRtBatchKey(t->src_va);
      if (!dst) break;
      const uint64_t ib = execRtTlasInstBytes(t);
      int bad = 0;
      for (uint32_t k = 0; k < n && !bad; ++k) {
        const ExecBuildAS *p = out[k];
        const uint64_t pd = execRtBatchKey(p->dst_va), ps = execRtBatchKey(p->src_va);
        if (dst == pd && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_T_WAW)) bad = 1;
        if (((src && src == pd) || (ps && dst == ps)) && !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_T_CHAIN)) bad = 1;
        if ((execRtRangesOverlap(t->instances_va, ib, p->dst_va, EXEC_RT_TLAS_HDR_BYTES) ||
             execRtRangesOverlap(p->instances_va, execRtTlasInstBytes(p), t->dst_va, EXEC_RT_TLAS_HDR_BYTES)) &&
            !EXEC_RT_BATCH_NEG(EXEC_RT_NEG_T_INST)) bad = 1;
      }
      if (bad) break;
      if (n && chk && chk->tlas_ok && !chk->tlas_ok(chk->ctx, t, out, n)) break;
      out[n++] = t;
      nx = j + 1u;
    }
  }
  if (next) *next = nx;
  return n;
}

#endif
