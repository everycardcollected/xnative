// exec_rt_copy_batch.h: batches consecutive disjoint EXEC_RT_COPY_COMPACT / EXEC_RT_COPY_CLONE ops. Pure C.
// Consecutive AS copies (skipping EXEC_OP_LIST markers after the first copy) with disjoint keys run back-to-back on one
// MTL4ComputeCommandEncoder behind one pre-copy barrier (AS|Blit|Dispatch -> AS|Blit) and one post-copy barrier (AS|Blit -> AS|Dispatch).
// Key-level hazards (40-bit 256B-aligned VA keys, matching exec_rt.m kRtVaMask) split the batch before the conflicting op:
// - dst == 0 || src == 0 || dst == src (degenerate / self-copy)
// - dst == prior.dst (WAW)
// - dst == prior.src (WAR)
// - src == prior.dst (RAW)
// The same source with distinct destinations is safe and stays in the batch.
#ifndef XNATIVE_EXEC_RT_COPY_BATCH_H
#define XNATIVE_EXEC_RT_COPY_BATCH_H

#include <stdint.h>
#include "exec.h"

// For tests/unit/test_rt_copy_batch.c --neg; compiles to 0 in production.
#ifndef EXEC_RT_COPY_BATCH_NEG
#define EXEC_RT_COPY_BATCH_NEG(bit) 0
#endif

enum {
  EXEC_RT_COPY_NEG_WAW      = 1u << 1,
  EXEC_RT_COPY_NEG_WAR      = 1u << 2,
  EXEC_RT_COPY_NEG_RAW      = 1u << 3,
  EXEC_RT_COPY_NEG_SELF     = 1u << 4,
  EXEC_RT_COPY_NEG_ZERO     = 1u << 5,
  EXEC_RT_COPY_NEG_MODE     = 1u << 6,
  EXEC_RT_COPY_NEG_OTHER_OP = 1u << 7,
};

enum { EXEC_RT_COPY_BATCH_CAP = 256u };

static inline uint64_t execRtCopyKey(uint64_t va) { return va & 0xffffffff00ull; }

static inline int execRtCopyModeBatchable(uint32_t mode) {
  if (mode == EXEC_RT_COPY_COMPACT || mode == EXEC_RT_COPY_CLONE) return 1;
  if (EXEC_RT_COPY_BATCH_NEG(EXEC_RT_COPY_NEG_MODE)) return 1;
  return 0;
}

// Returns 1 iff `cand` can safely join `prior[0..n)` without WAW, WAR, RAW, self-copy, or null-VA hazards.
static inline int execRtCopyCanJoin(const ExecCopyAS *cand, const ExecCopyAS *const *prior, uint32_t n) {
  if (!cand || !execRtCopyModeBatchable(cand->mode)) return 0;
  const uint64_t dst = execRtCopyKey(cand->dst_va);
  const uint64_t src = execRtCopyKey(cand->src_va);
  if ((!dst || !src) && !EXEC_RT_COPY_BATCH_NEG(EXEC_RT_COPY_NEG_ZERO)) return 0;
  if (dst == src && !EXEC_RT_COPY_BATCH_NEG(EXEC_RT_COPY_NEG_SELF)) return 0;
  for (uint32_t k = 0; k < n; ++k) {
    const uint64_t pd = execRtCopyKey(prior[k]->dst_va);
    const uint64_t ps = execRtCopyKey(prior[k]->src_va);
    if (dst == pd && !EXEC_RT_COPY_BATCH_NEG(EXEC_RT_COPY_NEG_WAW)) return 0;
    if (dst == ps && !EXEC_RT_COPY_BATCH_NEG(EXEC_RT_COPY_NEG_WAR)) return 0;
    if (src == pd && !EXEC_RT_COPY_BATCH_NEG(EXEC_RT_COPY_NEG_RAW)) return 0;
  }
  return 1;
}

// Collects consecutive disjoint EXEC_RT_COPY_COMPACT / EXEC_RT_COPY_CLONE ops starting at `first` into `out[cap]`. If `op_idx` is
// non-NULL, records the stream op index of each collected copy, so a partial batch can resume where markers were skipped. Sets `*next` to
// the first unconsumed op index.
static inline uint32_t execRtCopyRunCollect(const ExecStream *s, uint32_t first, uint32_t end,
                                            const ExecCopyAS **out, uint32_t *op_idx, uint32_t cap,
                                            uint32_t *next) {
  uint32_t n = 0u, nx = first;
  if (cap > EXEC_RT_COPY_BATCH_CAP) cap = EXEC_RT_COPY_BATCH_CAP;
  if (s && out && first < end && end <= s->nops && cap) {
    for (uint32_t j = first; j < end; ++j) {
      const ExecOp jo = s->ops[j];
      if (jo.op == EXEC_OP_LIST || (EXEC_RT_COPY_BATCH_NEG(EXEC_RT_COPY_NEG_OTHER_OP) && jo.op == EXEC_OP_BARRIER)) {
        if (n) { nx = j + 1u; continue; }
        break;
      }
      if (jo.op != EXEC_OP_COPY_AS || jo.at >= s->ncopy_as || n >= cap) break;
      const ExecCopyAS *c = &s->copy_as[jo.at];
      if (!execRtCopyCanJoin(c, out, n)) break;
      out[n] = c;
      if (op_idx) op_idx[n] = j;
      ++n;
      nx = j + 1u;
    }
  }
  if (next) *next = nx;
  return n;
}

#endif
