// test_ask_once.c: dxilAskOnce (backend/dxil_bc.c) takes the second barrier of a question between the two halves of a 64-lane wave away. CPU only.
// Random programs (questions in loops, ifs and one after the other, between them the program's own group memory and barriers) are run as they were, then after the pass: both halves, each up to its next barrier,
// in any order, group memory full of anything at the start. Each half must end with the same numbers, a question must meet once (kept ones twice), and each planted fault must be noticed by some program.
#include "../../src/gpuc/backend/dxil_bc.c"
#include "dxil_threads.h"
enum { OWN = 5, MAXQ = 64, STEPS = 60000, NFAULT = 7 };   // OWN: the program's own words of group memory: one of each half, its last number, and one nobody writes
static uint32_t g_seed;
static uint32_t rnd(uint32_t n) { g_seed ^= g_seed << 13; g_seed ^= g_seed >> 17; g_seed ^= g_seed << 5; return n ? g_seed % n : 0u; }
typedef struct { DxVal half, start; uint32_t sum, turn; DxAsk q[MAXQ]; uint32_t n; } Prog;
static DxVal K(DxilMod *m, uint32_t v) { return dxilConstI32(m, v); }
static DxVal op(DxilMod *m, uint32_t o, DxVal a, DxVal b) { return dxilBinop(m, DX_TY_I32, o, a, b, 0); }
static void mix(DxilMod *m, Prog *p, DxVal v) { dxilStoreI32(m, p->sum, op(m, DX_BIN_ADD, op(m, DX_BIN_MUL, dxilLoadI32(m, p->sum), K(m, 31)), v)); }
static void sync(DxilMod *m, uint32_t mode) { const DxVal a[] = {K(m, 80), K(m, mode)}; dxilCall(m, DX_FN_BARRIER, a, 2); }
static DxVal turn(DxilMod *m, Prog *p, uint32_t k) {   // the same in both halves: which way both go
  const DxVal t = op(m, DX_BIN_ADD, dxilLoadI32(m, p->turn), K(m, k)); dxilStoreI32(m, p->turn, t); return op(m, DX_BIN_LSHR, op(m, DX_BIN_MUL, t, K(m, 2654435761u)), K(m, 20));
}
static void ask(DxilMod *m, Prog *p) {
  if (p->n == MAXQ) return;
  DxAsk q; const DxVal mine = op(m, DX_BIN_ADD, op(m, DX_BIN_MUL, dxilLoadI32(m, p->turn), K(m, 77)), op(m, DX_BIN_ADD, p->half, K(m, 1000u * p->n)));
  q.at = op(m, DX_BIN_ADD, p->half, K(m, OWN)); dxilLdsStore(m, q.at, mine);
  sync(m, 9); q.meet = dxilInstCount(m) - 1u;
  q.lo = dxilLdsLoad(m, K(m, OWN)); q.hi = dxilLdsLoad(m, K(m, OWN + 1));
  sync(m, 9); q.again = dxilInstCount(m) - 1u;
  mix(m, p, q.lo); mix(m, p, q.hi); p->q[p->n++] = q;
}
static void body(DxilMod *m, Prog *p, unsigned depth) {
  for (uint32_t n = 1u + rnd(4); n; --n) {
    const uint32_t what = rnd(depth ? 7 : 4);
    if (what < 2u) { (void)turn(m, p, 1u + rnd(9)); ask(m, p); }
    else if (what == 2u) {   // a word for the other half, which the question's one barrier must bring over
      dxilLdsStore(m, p->half, op(m, DX_BIN_ADD, dxilLoadI32(m, p->sum), p->half)); ask(m, p);
      mix(m, p, dxilLdsLoad(m, op(m, DX_BIN_XOR, p->half, K(m, 1)))); sync(m, 9);
    } else if (what == 3u) sync(m, rnd(2) ? 9 : 3);
    else if (what == 4u) {
      const uint32_t in = dxilAddBlock(m), other = dxilAddBlock(m), after = dxilAddBlock(m);
      dxilCondBr(m, dxilCmp(m, DX_ICMP_ULT, turn(m, p, 3), K(m, 2048)), in, other);
      dxilSetBlock(m, in); body(m, p, depth - 1u); dxilBr(m, after);
      dxilSetBlock(m, other); if (rnd(2)) body(m, p, depth - 1u);
      dxilBr(m, after); dxilSetBlock(m, after);
    } else {
      const uint32_t head = dxilAddBlock(m), in = dxilAddBlock(m), after = dxilAddBlock(m), before = dxilCurBlock(m); const uint32_t turns = 1u + rnd(3);
      dxilBr(m, head); dxilSetBlock(m, head); const DxVal i = dxilPhi(m, DX_TY_I32);
      dxilCondBr(m, dxilCmp(m, DX_ICMP_ULT, i, K(m, turns)), in, after);
      dxilSetBlock(m, in); body(m, p, depth - 1u);
      const DxVal next = op(m, DX_BIN_ADD, i, K(m, 1)); const uint32_t last = dxilCurBlock(m);
      dxilBr(m, head); dxilPhiAdd(m, i, K(m, 0), before); dxilPhiAdd(m, i, next, last); dxilSetBlock(m, after);
    }
  }
}
static DxilMod *program(uint32_t seed, Prog *p) {
  g_seed = seed * 7919u + 1u; for (int i = 0; i < 8; i++) rnd(0);
  memset(p, 0, sizeof *p); DxilMod *m = dxilModCreate(64, 1, 1, 32); dxilSetLdsWords(m, OWN + 2);
  p->start = dxilAddBlock(m); dxilSetBlock(m, p->start); const DxVal a[] = {K(m, 96)};
  p->sum = dxilAllocaI32(m); p->turn = dxilAllocaI32(m); dxilStoreI32(m, p->sum, K(m, 1)); dxilStoreI32(m, p->turn, K(m, rnd(1000)));
  p->half = op(m, DX_BIN_LSHR, dxilCall(m, DX_FN_FLAT_TID_IN_GROUP, a, 1), K(m, 5));
  body(m, p, 3); ask(m, p); dxilLdsStore(m, op(m, DX_BIN_ADD, p->half, K(m, 2)), dxilLoadI32(m, p->sum)); dxilRetVoid(m);
  return m;
}
static int run(const DxilMod *m, const Prog *p, uint32_t out[2], uint32_t *met) {   // 0: it did not end
  Thread t[2] = {0}; uint32_t left = STEPS, lds[OWN + 2 + 8], *mem = calloc(4ull * m->ninst + 1u, 4); int ok = m->lds_nwords <= sizeof lds / 4;
  for (uint32_t i = 0; i < sizeof lds / 4; i++) lds[i] = 0xabad0000u + rnd(9999);
  lds[4] = 5; *met = 0;
  for (int i = 0; i < 2; i++) t[i].bb = p->start, t[i].v = mem + 2ull * i * m->ninst;
  while (ok && !(t[0].done && t[1].done)) {
    if (t[0].done || t[1].done) { ok = 0; break; }
    const uint32_t f = rnd(2); ++*met;
    for (uint32_t k = 0; k < 2 && ok; k++) { const uint32_t i = f ^ k; ok = step(m, &t[i], lds, i * 32u, t[i].v + m->ninst, &left); }
  }
  out[0] = lds[2]; out[1] = lds[3]; ok &= lds[4] == 5; free(mem); return ok;
}
static uint32_t *arg(DxilMod *m, DxVal i, uint32_t n) { return &m->args[m->insts[i].arg_off + n]; }
static void drop(DxilMod *m, uint32_t id) { DxBlock *b = &m->blks[m->insts[id].bb]; uint32_t w = 0; for (uint32_t i = 0; i < b->ninst; i++) if (b->insts[i] != id) b->insts[w++] = b->insts[i]; b->ninst = w; }
int main(void) {
  static const char *const name[NFAULT] = {"", "all questions share two words", "a question after itself meets once", "the first barrier goes, too", "one half's word read twice", "a barrier for buffers alone counts", "the pairs lie on the program's own words"};
  uint32_t seen[NFAULT] = {0}, tried[NFAULT] = {0}, asks = 0, twice = 0, before = 0, after = 0, bad = 0, most = 0, ran = 0;
  for (uint32_t s = 1; s <= 6000; s++) for (int f = 0; f < NFAULT; f++) {
    if (f && s > 1500) break;
    static Prog p; uint32_t want[2], got[2], m0, m1, kept = 0; DxilMod *m = program(s, &p);
    if (!run(m, &p, want, &m0)) { dxilModFree(m); break; }   // too long, not looked at
    if (f == 5) for (uint32_t i = 0; i < m->ninst; i++) if (dxGroupSync(m, &m->insts[i]) && !dxGroupMemSync(m, &m->insts[i])) *arg(m, i, 1) = K(m, 9);
    const int used = dxilAskOnce(m, p.q, p.n, f == 6 ? 0 : OWN, &kept);
    if (!used) { printf("program %u: refused\n", s); return 1; }
    if (f == 1) for (uint32_t k = 0; k < p.n; k++) *arg(m, p.q[k].at, 1) = K(m, OWN), *arg(m, *arg(m, p.q[k].lo, 0), 1) = K(m, OWN), *arg(m, *arg(m, p.q[k].hi, 0), 1) = K(m, OWN + 1);
    if (f == 2) for (uint32_t k = 0; k < p.n; k++) drop(m, p.q[k].again);
    if (f == 3) drop(m, p.q[rnd(p.n)].meet);
    if (f == 4) { const uint32_t k = rnd(p.n); *arg(m, *arg(m, p.q[k].hi, 0), 1) = *arg(m, *arg(m, p.q[k].lo, 0), 1); }
    int wrong = 0;
    if (f == 5) {   // the pass must see such a barrier as none: the pairs it chose with it counted must differ from those without it
      Prog q; DxilMod *o = program(s, &q); uint32_t k2; dxilAskOnce(o, q.q, q.n, OWN, &k2);
      for (uint32_t k = 0; k < p.n; k++) wrong |= m->consts[*arg(m, p.q[k].at, 1) & ~DX_VAL_CONST].v0 != o->consts[*arg(o, q.q[k].at, 1) & ~DX_VAL_CONST].v0;
      dxilModFree(o);
    } else for (int r = 0; r < 4; r++) wrong |= !run(m, &p, got, &m1) || got[0] != want[0] || got[1] != want[1];
    if (!f) { ran++; asks += p.n; twice += kept; before += m0; after += m1; if ((uint32_t)used > most) most = (uint32_t)used; if (wrong && !bad++) printf("program %u: other numbers\n", s); }
    else { tried[f]++; seen[f] += wrong != 0; }
    dxilModFree(m);
  }
  printf("test_ask_once: %u programs, %u questions, %u still meet twice, at most %u pairs of words, the group met %u times, now %u, %u wrong\n", ran, asks, twice, most, before, after, bad);
  for (int f = 1; f < NFAULT; f++) { printf("  planted: %-42s noticed in %u of %u\n", name[f], seen[f], tried[f]); bad += !seen[f]; }
  return bad != 0u;
}
