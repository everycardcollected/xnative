// Proves that consecutive EXEC_RT_COPY_COMPACT / EXEC_RT_COPY_CLONE ops (skipping EXEC_OP_LIST markers) batch
// together iff pairwise disjoint on 256B-aligned VA keys (no WAW dst==dst, no WAR dst==src, no RAW src==dst,
// no self-copy dst==src, no null VA), while RAR (shared src to distinct dst) batches safely.
//
// --neg: each negative control plants one fault in exec_rt_copy_batch.h via EXEC_RT_COPY_BATCH_NEG; every mutant
// must fail at least one check. Exits 1 printing "NEG CONTROL DETECTED ALL 7/7".
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_neg, g_fail, g_checks;
#define EXEC_RT_COPY_BATCH_NEG(bit) ((g_neg & (bit)) != 0u)
#include "exec_rt_copy_batch.h"

#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; if (!g_neg) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

enum { MAXOP = 512 };
typedef struct {
  ExecOp ops[MAXOP];
  ExecCopyAS c[MAXOP];
  uint32_t nops, nc;
  ExecStream s;
} S;

static void s_init(S *x) { memset(x, 0, sizeof *x); }
static ExecStream *s_get(S *x) {
  memset(&x->s, 0, sizeof x->s);
  x->s.nops = x->nops; x->s.ops = x->ops;
  x->s.ncopy_as = x->nc; x->s.copy_as = x->c;
  return &x->s;
}
static void add_op(S *x, uint32_t op, uint32_t at) { x->ops[x->nops++] = (ExecOp){op, at}; }
static void add_copy(S *x, uint64_t src, uint64_t dst, uint32_t mode) {
  x->c[x->nc] = (ExecCopyAS){.dst_va = dst, .src_va = src, .mode = mode};
  add_op(x, EXEC_OP_COPY_AS, x->nc++);
}

static uint64_t K(uint64_t va) { return va & 0xffffffff00ull; }

// Independent oracle: verifies batch soundness AND maximality on stream [first, end).
static int oracle_copy(const ExecStream *s, uint32_t first, uint32_t end, uint32_t cap,
                       const ExecCopyAS *const *got, const uint32_t *op_idx, uint32_t n, uint32_t next) {
  if (cap > EXEC_RT_COPY_BATCH_CAP) cap = EXEC_RT_COPY_BATCH_CAP;
  const ExecCopyAS *ref[EXEC_RT_COPY_BATCH_CAP];
  uint32_t ref_idx[EXEC_RT_COPY_BATCH_CAP];
  uint32_t rn = 0u, rnx = first;
  for (uint32_t j = first; j < end; ++j) {
    ExecOp jo = s->ops[j];
    if (jo.op == EXEC_OP_LIST) {
      if (rn) { rnx = j + 1u; continue; }
      break;
    }
    if (jo.op != EXEC_OP_COPY_AS || jo.at >= s->ncopy_as || rn >= cap) break;
    const ExecCopyAS *c = &s->copy_as[jo.at];
    if (c->mode != EXEC_RT_COPY_COMPACT && c->mode != EXEC_RT_COPY_CLONE) break;
    uint64_t dk = K(c->dst_va), sk = K(c->src_va);
    if (!dk || !sk || dk == sk) break;
    int conflict = 0;
    for (uint32_t k = 0; k < rn; ++k) {
      uint64_t pd = K(ref[k]->dst_va), ps = K(ref[k]->src_va);
      if (dk == pd || dk == ps || sk == pd) { conflict = 1; break; }
    }
    if (conflict) break;
    ref[rn] = c;
    ref_idx[rn] = j;
    rn++;
    rnx = j + 1u;
  }
  if (n != rn || next != rnx) return 0;
  for (uint32_t k = 0; k < rn; ++k) {
    if (got[k] != ref[k] || op_idx[k] != ref_idx[k]) return 0;
  }
  return 1;
}

static uint64_t xorshift64(uint64_t *s) {
  uint64_t x = *s;
  x ^= x << 13; x ^= x >> 7; x ^= x << 17;
  *s = x;
  return x;
}

static void run_all(void) {
  const ExecCopyAS *out[EXEC_RT_COPY_BATCH_CAP];
  uint32_t idx[EXEC_RT_COPY_BATCH_CAP];
  uint32_t next = 0u;

  // 2. Disjoint consecutive COMPACT + CLONE + RAR + intervening EXEC_OP_LIST all batch together.
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_COMPACT);
    add_op(&x, EXEC_OP_LIST, 0);
    add_copy(&x, 0x101000, 0x201000, EXEC_RT_COPY_CLONE);
    add_copy(&x, 0x100000, 0x202000, EXEC_RT_COPY_COMPACT); // RAR: same src as #0, distinct dst -> allowed!
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 3u && next == 4u, "disjoint + RAR + LIST batches all 3 (n=%u next=%u)", n, next);
    CHECK(idx[0] == 0u && idx[1] == 2u && idx[2] == 3u, "op_idx tracks exact stream positions");
    CHECK(oracle_copy(s, 0, s->nops, EXEC_RT_COPY_BATCH_CAP, out, idx, n, next), "oracle matches disjoint+RAR");
  }

  // 3. WAW hazard (dst == prior.dst, including sub-256B offset alias) splits cleanly.
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_COMPACT);
    add_copy(&x, 0x101000, 0x200040, EXEC_RT_COPY_COMPACT); // same 256B key 0x200000 -> WAW
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 1u && next == 1u, "WAW splits before conflicting op (n=%u next=%u)", n, next);
  }

  // 4. WAR hazard (dst == prior.src) splits cleanly.
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_COMPACT);
    add_copy(&x, 0x101000, 0x100080, EXEC_RT_COPY_CLONE); // overwrites #0's src key 0x100000 -> WAR
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 1u && next == 1u, "WAR splits before conflicting op (n=%u next=%u)", n, next);
  }

  // 5. RAW hazard (src == prior.dst) splits cleanly.
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_COMPACT);
    add_copy(&x, 0x200020, 0x300000, EXEC_RT_COPY_CLONE); // reads #0's dst key 0x200000 -> RAW
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 1u && next == 1u, "RAW splits before conflicting op (n=%u next=%u)", n, next);
  }

  // 6. Self-copy (dst == src) and zero VA split/refuse.
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_COMPACT);
    add_copy(&x, 0x300000, 0x300010, EXEC_RT_COPY_COMPACT); // self-copy key
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 1u && next == 1u, "self-copy splits cleanly (n=%u next=%u)", n, next);
  }
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_COMPACT);
    add_copy(&x, 0x0, 0x300000, EXEC_RT_COPY_COMPACT);
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 1u && next == 1u, "zero src_va splits cleanly");
  }
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_COMPACT);
    add_copy(&x, 0x300000, 0x0, EXEC_RT_COPY_CLONE);
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 1u && next == 1u, "zero dst_va splits cleanly");
  }

  // 7. Non-batchable copy modes and other ops (EXEC_OP_BARRIER) split cleanly.
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_COMPACT);
    add_copy(&x, 0x101000, 0x201000, EXEC_RT_WRITE_COMPACT_SIZE);
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 1u && next == 1u, "WRITE_COMPACT_SIZE splits copy batch");
  }
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_CLONE);
    add_copy(&x, 0x101000, 0x201000, EXEC_RT_COPY_DESERIALIZE);
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 1u && next == 1u, "COPY_DESERIALIZE splits copy batch");
  }
  {
    S x; s_init(&x);
    add_copy(&x, 0x100000, 0x200000, EXEC_RT_COPY_COMPACT);
    add_op(&x, EXEC_OP_BARRIER, 0);
    add_copy(&x, 0x101000, 0x201000, EXEC_RT_COPY_COMPACT);
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
    CHECK(n == 1u && next == 1u, "EXEC_OP_BARRIER splits copy batch (n=%u next=%u)", n, next);
  }

  // 8. Cap enforcement.
  {
    S x; s_init(&x);
    for (uint32_t k = 0; k < 10u; ++k)
      add_copy(&x, 0x100000ull + (uint64_t)k * 0x1000ull, 0x200000ull + (uint64_t)k * 0x1000ull, EXEC_RT_COPY_COMPACT);
    ExecStream *s = s_get(&x);
    uint32_t n = execRtCopyRunCollect(s, 0, s->nops, out, idx, 4u, &next);
    CHECK(n == 4u && next == 4u, "cap=4 stops at 4");
  }

  // 9. Randomized stream fuzzing against independent soundness+maximality oracle.
  uint64_t rng = 0xc0ffee123456789bull;
  static const uint32_t modes[4] = {
    EXEC_RT_COPY_CLONE, EXEC_RT_COPY_COMPACT, EXEC_RT_WRITE_COMPACT_SIZE, EXEC_RT_COPY_DESERIALIZE
  };
  for (uint32_t t = 0; t < 2000u; ++t) {
    S x; s_init(&x);
    uint32_t len = 1u + (uint32_t)(xorshift64(&rng) % 16u);
    for (uint32_t j = 0; j < len; ++j) {
      uint64_t r = xorshift64(&rng);
      uint32_t pick = (uint32_t)(r % 12u);
      if (pick == 0u) {
        add_op(&x, EXEC_OP_LIST, 0);
      } else if (pick == 1u) {
        add_op(&x, EXEC_OP_BARRIER, 0);
      } else {
        uint64_t sa = ((r >> 4) % 10u) * 0x1000ull + ((r >> 12) & 0xf0u);
        uint64_t da = ((r >> 20) % 10u) * 0x1000ull + ((r >> 28) & 0xf0u);
        uint32_t md = modes[((r >> 36) % 10u) < 8u ? ((r >> 40) & 1u) : (2u + ((r >> 40) & 1u))];
        add_copy(&x, sa, da, md);
      }
    }
    ExecStream *s = s_get(&x);
    uint32_t pos = 0u;
    while (pos < s->nops) {
      uint32_t n = execRtCopyRunCollect(s, pos, s->nops, out, idx, EXEC_RT_COPY_BATCH_CAP, &next);
      CHECK(oracle_copy(s, pos, s->nops, EXEC_RT_COPY_BATCH_CAP, out, idx, n, next),
            "fuzz %u pos=%u oracle mismatch (n=%u next=%u)", t, pos, n, next);
      pos = (next > pos) ? next : (pos + 1u);
    }
  }
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    static const struct { uint32_t bit; const char *name; } negs[] = {
      {EXEC_RT_COPY_NEG_WAW,      "waw_dst_eq_dst"},
      {EXEC_RT_COPY_NEG_WAR,      "war_dst_eq_src"},
      {EXEC_RT_COPY_NEG_RAW,      "raw_src_eq_dst"},
      {EXEC_RT_COPY_NEG_SELF,     "self_copy"},
      {EXEC_RT_COPY_NEG_ZERO,     "zero_va"},
      {EXEC_RT_COPY_NEG_MODE,     "non_batchable_mode"},
      {EXEC_RT_COPY_NEG_OTHER_OP, "intervening_barrier"},
    };
    uint32_t caught = 0u, total = (uint32_t)(sizeof negs / sizeof negs[0]);
    for (uint32_t i = 0; i < total; ++i) {
      g_neg = negs[i].bit; g_fail = 0u; g_checks = 0u;
      run_all();
      if (g_fail) caught++;
      else printf("NEG MISSED: %s\n", negs[i].name);
    }
    if (caught == total) {
      printf("NEG CONTROL DETECTED ALL %u/%u\n", caught, total);
      return 1;
    }
    printf("NEG CONTROL MISSED %u/%u\n", total - caught, total);
    return 0;
  }
  g_neg = 0u; g_fail = 0u; g_checks = 0u;
  run_all();
  if (g_fail) {
    printf("FAILED %u / %u checks\n", g_fail, g_checks);
    return 1;
  }
  printf("PASS test_rt_copy_batch (%u checks)\n", g_checks);
  return 0;
}
