// test_half_pairs.c: dxilSplitHalves (backend/dxil_bc.c) makes a select or phi of 32 bits that only carries two 16-bit halves once for each half. CPU only.
// Random programs (numbers packed from two halves, chosen between, carried round loops, read by halves and now and then whole) are run as they were and after the pass and must end with the same number;
// what is not written yet holds anything, so a number read before it is made shows. Every planted fault must be noticed by some program, and programs without such numbers must stay as they are.
#include "../../src/gpuc/backend/dxil_bc.c"
#include "dxil_threads.h"
enum { MAXV = 48, STEPS = 60000, NFAULT = 6 };
static uint32_t g_seed;
static uint32_t rnd(uint32_t n) { g_seed ^= g_seed << 13; g_seed ^= g_seed >> 17; g_seed ^= g_seed << 5; return n ? g_seed % n : 0u; }
static uint32_t word(void) { rnd(1); return g_seed; }
typedef struct { DxVal sum, v[MAXV]; uint32_t n, whole, start; } Prog;   // v: the packed numbers in scope
static DxVal K(DxilMod *m, uint32_t v) { return dxilConstI32(m, v); }
static DxVal op(DxilMod *m, uint32_t o, DxVal a, DxVal b) { return dxilBinop(m, DX_TY_I32, o, a, b, 0); }
static void mix(DxilMod *m, Prog *p, DxVal v) { dxilStoreI32(m, p->sum, op(m, DX_BIN_ADD, op(m, DX_BIN_MUL, dxilLoadI32(m, p->sum), K(m, 31)), v)); }
static DxVal any(DxilMod *m, Prog *p) { return op(m, DX_BIN_XOR, op(m, DX_BIN_MUL, dxilLoadI32(m, p->sum), K(m, 2654435761u)), K(m, word())); }
static DxVal yes(DxilMod *m, Prog *p) { return dxilCmp(m, DX_ICMP_ULT, any(m, p), K(m, 0x80000000u)); }
static void keep(Prog *p, DxVal v) { p->v[p->n < MAXV ? p->n++ : rnd(MAXV)] = v; }
static DxVal pick(DxilMod *m, Prog *p) { return rnd(5) ? p->v[rnd(p->n)] : rnd(4) ? K(m, word()) : dxilConstUndef(m, DX_TY_I32); }
static void read(DxilMod *m, Prog *p, DxVal v) {
  switch (rnd(p->whole ? 8 : 7)) {
    case 0: mix(m, p, dxilCast(m, DX_TY_I32, DX_CAST_ZEXT, dxilCast(m, DX_TY_I16, DX_CAST_TRUNC, v))); break;
    case 1: mix(m, p, op(m, DX_BIN_LSHR, v, K(m, 16u + rnd(16)))); break;
    case 2: mix(m, p, op(m, DX_BIN_SHL, v, K(m, 16u + rnd(16)))); break;
    case 3: mix(m, p, op(m, DX_BIN_ASHR, v, K(m, 16u + rnd(16)))); break;
    case 4: mix(m, p, op(m, DX_BIN_AND, v, K(m, word() & 0xffffu))); break;
    case 5: mix(m, p, op(m, DX_BIN_AND, K(m, word() & 0xffff0000u), v)); break;
    case 6: (void)op(m, DX_BIN_ADD, v, K(m, 1)); break;   // dead: must not count as a reader
    default: mix(m, p, v); break;
  }
}
static void body(DxilMod *m, Prog *p, unsigned depth) {
  for (uint32_t n = 2u + rnd(5); n; --n) {
    const uint32_t what = rnd(depth ? 8 : 5);
    if (what == 0u) keep(p, any(m, p));
    else if (what == 1u) keep(p, op(m, DX_BIN_OR, op(m, DX_BIN_AND, any(m, p), K(m, 0xffff)), op(m, DX_BIN_SHL, any(m, p), K(m, 16))));
    else if (what < 4u) { const DxVal c = yes(m, p), a = pick(m, p), b = pick(m, p); keep(p, dxilSelect(m, DX_TY_I32, c, a, b)); }
    else if (what == 4u) read(m, p, p->v[rnd(p->n)]);
    else if (what < 7u) {
      const uint32_t in = dxilAddBlock(m), other = dxilAddBlock(m), after = dxilAddBlock(m), had = p->n; DxVal l[3], r[3];
      dxilCondBr(m, yes(m, p), in, other);
      dxilSetBlock(m, in); body(m, p, depth - 1u); for (int i = 0; i < 3; i++) l[i] = pick(m, p); const uint32_t a = dxilCurBlock(m); dxilBr(m, after); p->n = had;
      dxilSetBlock(m, other); if (rnd(2)) body(m, p, depth - 1u);
      for (int i = 0; i < 3; i++) r[i] = pick(m, p);
      const uint32_t b = dxilCurBlock(m); dxilBr(m, after); p->n = had; dxilSetBlock(m, after);
      for (int i = 0; i < 3; i++) { const DxVal f = dxilPhi(m, DX_TY_I32); dxilPhiAdd(m, f, l[i], a); dxilPhiAdd(m, f, r[i], b); keep(p, f); }
    } else {
      const uint32_t head = dxilAddBlock(m), in = dxilAddBlock(m), after = dxilAddBlock(m), before = dxilCurBlock(m); DxVal c[2], f[2];
      for (int i = 0; i < 2; i++) c[i] = pick(m, p);
      dxilBr(m, head); dxilSetBlock(m, head); const DxVal i = dxilPhi(m, DX_TY_I32);
      for (int k = 0; k < 2; k++) { f[k] = dxilPhi(m, DX_TY_I32); dxilPhiAdd(m, f[k], c[k], before); keep(p, f[k]); }
      const uint32_t had = p->n; dxilCondBr(m, dxilCmp(m, DX_ICMP_ULT, i, K(m, 1u + rnd(3))), in, after);
      dxilSetBlock(m, in); body(m, p, depth - 1u); const DxVal next = op(m, DX_BIN_ADD, i, K(m, 1)); for (int k = 0; k < 2; k++) c[k] = rnd(4) ? pick(m, p) : f[k ^ 1];   // also two that change places
      const uint32_t last = dxilCurBlock(m); dxilBr(m, head); dxilPhiAdd(m, i, K(m, 0), before); dxilPhiAdd(m, i, next, last);
      for (int k = 0; k < 2; k++) dxilPhiAdd(m, f[k], c[k], last);
      p->n = had; dxilSetBlock(m, after);
    }
  }
}
static DxilMod *program(uint32_t seed, Prog *p) {
  g_seed = seed * 7919u + 1u; for (int i = 0; i < 8; i++) rnd(1);
  memset(p, 0, sizeof *p); DxilMod *m = dxilModCreate(32, 1, 1, 32); dxilSetLdsWords(m, 1);
  p->start = dxilAddBlock(m); dxilSetBlock(m, p->start); p->sum = dxilAllocaI32(m); dxilStoreI32(m, p->sum, K(m, word())); p->whole = seed & 1u;
  keep(p, any(m, p)); keep(p, any(m, p)); body(m, p, 3); for (uint32_t i = 0; i < 6; i++) read(m, p, p->v[rnd(p->n)]);
  dxilLdsStore(m, K(m, 0), dxilLoadI32(m, p->sum)); dxilRetVoid(m); return m;
}
static int run(const DxilMod *m, const Prog *p, uint32_t *out) {
  uint32_t left = STEPS, lds[1] = {0}, *mem = malloc(8ull * m->ninst + 8u); Thread t = {.bb = p->start, .v = mem};
  for (uint32_t i = 0; i < 2u * m->ninst; i++) mem[i] = 0xdead0000u + i * 40503u;
  const int ok = step(m, &t, lds, 0, mem + m->ninst, &left) && t.done; *out = lds[0]; free(mem); return ok;
}
static uint32_t *arg(DxilMod *m, uint32_t i, uint32_t n) { return &m->args[m->insts[i].arg_off + n]; }
int main(void) {
  static const char *const name[NFAULT] = {"", "the halves change places", "the upper half shifted by 15", "one half chosen the other way round", "a phi's half with a constant for a value", "the numbers behind a packed one stand in front of it"};
  uint32_t seen[NFAULT] = {0}, tried[NFAULT] = {0}, bad = 0, ran = 0, with = 0, split = 0, same = 0;
  for (uint32_t s = 1; s <= 8000; s++) for (int f = 0; f < NFAULT; f++) {
    if (f && s > 1500) break;
    Prog p; uint32_t want, got = 0; DxilMod *m = program(s, &p); const uint32_t ni = m->ninst, nc = m->nconst, na = m->nargs;
    if (!run(m, &p, &want)) { dxilModFree(m); break; }
    const int n = dxilSplitHalves(m); if (n < 0) { printf("program %u: refused\n", s); return 1; }
    if (!f) { ran++; with += n > 0; split += (uint32_t)n; if (!n) { same++; if (m->ninst != ni || m->nconst != nc || m->nargs != na) { bad++; printf("program %u: changed without a number to split\n", s); } } }
    int put = 0; const uint32_t from = rnd(m->ninst - ni + 1u);
    for (uint32_t k = 0; f && k < m->ninst - ni && !put; k++) {
      const uint32_t i = ni + (from + k) % (m->ninst - ni); DxInst *in = &m->insts[i];
      if (f == 1 && in->kind == IK_BINOP && in->op == DX_BIN_OR) { uint32_t *a = arg(m, *arg(m, i, 0), 0), *b = arg(m, *arg(m, *arg(m, i, 1), 0), 0), t = *a; *a = *b; *b = t; put = 1; }
      if (f == 2 && in->kind == IK_BINOP && in->op == DX_BIN_LSHR) { const DxVal c = K(m, 15); *arg(m, i, 1) = c; put = 1; }
      if (f == 3 && in->kind == IK_SELECT) { uint32_t *a = arg(m, i, 0), t = a[0]; a[0] = a[1]; a[1] = t; put = 1; }
      if (f == 4 && in->kind == IK_PHI) { const DxVal c = dxilConstI16(m, 0x5a5a); *arg(m, i, 0) = c; put = 1; }
      if (f == 5 && in->kind == IK_CAST && in->op == DX_CAST_TRUNC) { DxBlock *b = &m->blks[in->bb]; for (uint32_t j = 1; j < b->ninst && !put; j++) if (b->insts[j] == i) { b->insts[j] = b->insts[j - 1]; b->insts[j - 1] = i; put = 1; } }
    }
    if (!f || put) { const int wrong = !run(m, &p, &got) || got != want; if (!f) { if (wrong && !bad++) printf("program %u: %08x, now %08x\n", s, want, got); } else tried[f]++, seen[f] += wrong != 0; }
    dxilModFree(m);
  }
  printf("test_half_pairs: %u programs, %u numbers split in %u of them, %u left as they were, %u wrong\n", ran, split, with, same, bad);
  for (int f = 1; f < NFAULT; f++) { printf("  planted: %-52s noticed in %u of %u\n", name[f], seen[f], tried[f]); bad += !seen[f]; }
  return bad != 0u;
}
