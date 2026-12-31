// test_barrier_rounds.c: dxilCountRetiredWaves (backend/dxil_bc.c) lets waves of a group end at times of their own although others still meet at barriers. CPU only.
// Random programs (barriers in loops, ifs and between them; every wave takes ways and turns of its own) go through it and are then run thread by thread, in a random order between two barriers.
//   Every thread must end (no one waits for a thread that has gone), a wave must pass exactly the barriers it passes alone, the program's own group memory must hold what each wave left there, and the group may
//   meet only two times more often than its busiest wave: one barrier for one of the game's.
//   test_barrier_rounds          the random programs, then each planted fault: at least one program must notice it
#include "../../src/gpuc/backend/dxil_bc.c"
#include "xn_rounds.h"
enum { OWN = 7, MAXW = 5, LANES = 2, STEPS = 400000, NFAULT = 9 };   // OWN: words of group memory the program itself has; LANES of the 32 are enough: the one that counts and one that does not
static uint32_t g_seed;
static uint32_t rnd(uint32_t n) { g_seed ^= g_seed << 13; g_seed ^= g_seed >> 17; g_seed ^= g_seed << 5; return n ? g_seed % n : 0u; }
#include "dxil_threads.h"
typedef struct { uint32_t var[3], wave; } Guest;   // allocas: a running number, how many barriers were passed, a loop counter's place

static DxVal add(DxilMod *m, DxVal a, DxVal b) { return dxilBinop(m, DX_TY_I32, DX_BIN_ADD, a, b, 0); }
static DxVal choice(DxilMod *m, Guest *g, uint32_t most) {   // a number below `most`, another one in every wave and every time, from the table and the running number
  const DxVal x = add(m, dxilBinop(m, DX_TY_I32, DX_BIN_MUL, dxilLoadI32(m, g->var[0]), dxilConstI32(m, 5u + rnd(9)), 0), g->wave);
  return dxilBinop(m, DX_TY_I32, DX_BIN_UREM, dxilRodataLoad(m, dxilBinop(m, DX_TY_I32, DX_BIN_AND, x, dxilConstI32(m, 63u), 0)), dxilConstI32(m, most), 0);
}
static void barrier(DxilMod *m, Guest *g) {
  const DxVal a[] = {dxilConstI32(m, 80u), dxilConstI32(m, rnd(2) ? 3u : 9u)};
  dxilCall(m, DX_FN_BARRIER, a, 2);
  dxilStoreI32(m, g->var[1], add(m, dxilLoadI32(m, g->var[1]), dxilConstI32(m, 1u)));
}
static void body(DxilMod *m, Guest *g, unsigned depth) {
  for (uint32_t n = 1u + rnd(3); n; --n) {
    dxilStoreI32(m, g->var[0], add(m, dxilLoadI32(m, g->var[0]), dxilConstI32(m, 1u + rnd(7))));
    const uint32_t what = depth ? rnd(5) : 0u;
    if (what == 0u) barrier(m, g);
    else if (what == 1u) {          // if
      const uint32_t in = dxilAddBlock(m), after = dxilAddBlock(m);
      dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, choice(m, g, 2), dxilConstI32(m, 0)), in, after);
      dxilSetBlock(m, in); body(m, g, depth - 1u); dxilBr(m, after); dxilSetBlock(m, after);
    } else if (what == 2u) {        // if, else; or the end of the wave in one arm
      const uint32_t in = dxilAddBlock(m), other = dxilAddBlock(m), after = dxilAddBlock(m);
      dxilCondBr(m, dxilCmp(m, DX_ICMP_EQ, choice(m, g, 3), dxilConstI32(m, 0)), in, other);
      dxilSetBlock(m, in); body(m, g, depth - 1u);
      if (rnd(3) == 0u) {
        dxilLdsStore(m, g->wave, dxilLoadI32(m, g->var[1])); dxilRetVoid(m);
      } else dxilBr(m, after);
      dxilSetBlock(m, other); if (rnd(2)) barrier(m, g); dxilBr(m, after); dxilSetBlock(m, after);
    } else if (what == 3u) {        // a loop with a number of turns of the wave's own, none too
      const uint32_t head = dxilAddBlock(m), in = dxilAddBlock(m), after = dxilAddBlock(m), before = dxilCurBlock(m);
      const DxVal turns = choice(m, g, 6);
      dxilBr(m, head); dxilSetBlock(m, head);
      const DxVal i = dxilPhi(m, DX_TY_I32);
      if (rnd(2)) barrier(m, g);
      dxilCondBr(m, dxilCmp(m, DX_ICMP_ULT, i, turns), in, after);
      dxilSetBlock(m, in); body(m, g, depth - 1u);
      const DxVal next = add(m, i, dxilConstI32(m, 1u)); const uint32_t last = dxilCurBlock(m);
      dxilBr(m, head); dxilPhiAdd(m, i, dxilConstI32(m, 0), before); dxilPhiAdd(m, i, next, last); dxilSetBlock(m, after);
    }
  }
}
static DxilMod *program(uint32_t waves, uint32_t *start) {
  DxilMod *m = dxilModCreate(32u * waves, 1, 1, 32);
  uint32_t t[64]; for (int i = 0; i < 64; i++) t[i] = rnd(0) >> 3;
  g_seed ^= t[0] * 2654435761u; if (!g_seed) g_seed = 1u;
  for (int i = 0; i < 64; i++) { rnd(1); t[i] = g_seed >> 3; }
  dxilSetRodata(m, t, 64); dxilSetLdsWords(m, OWN);
  *start = dxilAddBlock(m); const uint32_t first = dxilAddBlock(m);
  dxilSetBlock(m, *start);
  Guest g; const DxVal a[] = {dxilConstI32(m, 96u)};
  for (int i = 0; i < 2; i++) { g.var[i] = dxilAllocaI32(m); dxilStoreI32(m, g.var[i], dxilConstI32(m, 0)); }
  g.wave = dxilBinop(m, DX_TY_I32, DX_BIN_LSHR, dxilCall(m, DX_FN_FLAT_TID_IN_GROUP, a, 1), dxilConstI32(m, 5), 0);
  dxilBr(m, first); dxilSetBlock(m, first);
  body(m, &g, 3); barrier(m, &g);
  dxilLdsStore(m, g.wave, dxilLoadI32(m, g.var[1]));   // group memory of the program's own: how many barriers the wave passed
  dxilRetVoid(m);
  return m;
}
// 0: everything as it should be; else what went wrong. want: what each wave leaves in its word, NULL: write it there. alone: one wave, its barriers hold nobody.
static const char *run(const DxilMod *m, uint32_t start, uint32_t waves, uint32_t *want, uint32_t *met, int alone) {
  const uint32_t n = waves * LANES; Thread t[MAXW * LANES] = {0}; uint32_t lds[OWN + 2], left = STEPS, *mem = calloc((size_t)n * m->ninst * 2u + 1u, 4); const char *bad = NULL;
  for (uint32_t i = 0; i < OWN + 2; i++) lds[i] = 0xabad0000u + rnd(9999);   // group memory starts with anything
  for (uint32_t i = 0; i < n; i++) { t[i].bb = start; t[i].v = mem + (size_t)i * 2u * m->ninst; }
  *met = 0;
  for (; !bad;) {
    uint32_t open[MAXW * LANES], no = 0, ended = 0;
    for (uint32_t i = 0; i < n; i++) if (t[i].done) ended++; else open[no++] = i;
    if (!no) break;
    if (ended && !alone) { bad = "a thread has gone while others still meet"; break; }
    ++*met;
    while (no && !bad) {   // everybody up to the next barrier, one after the other in any order
      const uint32_t k = rnd(no), i = open[k]; open[k] = open[--no]; t[i].waits = 0;
      if (!step(m, &t[i], lds, i / LANES * 32u + i % LANES * 9u, t[i].v + m->ninst, &left)) bad = left ? "a step without meaning" : "it never ends";
    }
  }
  for (uint32_t w = 0; w < waves && !bad; w++) {
    if (alone) want[w] = lds[w];
    else if (want[w] != lds[w]) bad = "the program's own words are wrong";
  }
  free(mem);
  return bad;
}
static uint32_t *word(DxilMod *m, uint32_t block, uint32_t inst, uint32_t arg) { return &m->args[m->insts[m->blks[block].insts[inst]].arg_off + arg]; }
static int plant(DxilMod *m, int f, uint32_t waves, uint32_t blocks) {   // one thing wrong in what the pass wrote; 0: this program has no place for it
  const uint32_t init = blocks, retire = blocks + 1u, wait = blocks + 3u, turn = blocks + 4u; const DxVal zero = dxilConstI32(m, 0u);
  switch (f) {
    case 1:   // a barrier that does not turn the phase over
      for (uint32_t b = 0; b < blocks; b++) if (m->blks[b].ninst > 1u) {
        const uint32_t i = m->blks[b].ninst - 2u; const DxInst *in = &m->insts[m->blks[b].insts[i]];
        if (in->kind == IK_BINOP && in->op == DX_BIN_XOR) { *word(m, b, i, 1) = zero; return 1; }
      }
      return 0;
    case 2: m->insts[m->blks[init].insts[1]].kind = IK_BINOP; *word(m, init, 1, 0) = zero; return 1;   // the first word is not cleared
    case 3: { DxInst *in = &m->insts[m->blks[retire].insts[m->blks[retire].ninst - 1u]]; in->flags = in->op; return 1; }   // every lane counts
    case 4:   // the number of waves
      for (uint32_t i = 0; i < m->blks[wait].ninst; i++) if (m->insts[m->blks[wait].insts[i]].kind == IK_CMP) *word(m, wait, i, 1) = dxilConstI32(m, waves - 1u);
      return waves > 1u;
    case 5: *word(m, retire, 0, 1) = zero; return 1;                                                    // what others have counted is read from the wrong word
    case 6: *word(m, turn, 0, 1) = zero; return 1;                                                      // ended waves do not turn their phase over
    case 7:   // one end of the program stays an end
      for (uint32_t b = 0; b < blocks; b++) {
        DxInst *in = &m->insts[m->blks[b].insts[m->blks[b].ninst - 1u]];
        if (in->kind == IK_BR && in->op == retire) { in->kind = IK_RET; return waves > 1u; }
      }
      return 0;
    case 8:   // a value of the wrong way
      for (uint32_t b = 0; b < blocks; b++) {
        const DxInst *p = m->blks[b].nphi ? &m->insts[m->blks[b].phis[m->blks[b].nphi - 1u]] : NULL;
        if (p && p->nargs > 2u) { m->args[p->arg_off] = m->args[p->arg_off + 2u]; return 1; }
      }
      return 0;
    default: return 0;
  }
}
int main(void) {
  static const char *const name[NFAULT] = {"", "a phase not turned over", "a word not cleared", "every lane counts", "one wave too few", "the wrong word read", "ended waves stay in their phase", "one end left as it was", "a value of the wrong way"};
  uint32_t seen[NFAULT] = {0}, tried[NFAULT] = {0}, programs = 0, barriers = 0, uneven = 0, bad = 0;
  for (uint32_t s = 1; s <= 4000; s++) {
    const uint32_t waves = 1u + s % MAXW; uint32_t want[MAXW] = {0}, met = 0, most = 0, start, least = UINT32_MAX;
    for (int f = 0; f < NFAULT; f++) {
      if (f && s > 400u) break;
      g_seed = s * 7919u; DxilMod *m = program(waves, &start);
      const uint32_t blocks = m->nblk;
      if (!f) {
        const char *w = run(m, start, waves, want, &met, 1);
        if (w) { printf("program %u by itself: %s\n", s, w); return 1; }
        for (uint32_t i = 0; i < waves; i++) most = want[i] > most ? want[i] : most, least = want[i] < least ? want[i] : least;
        uneven += most != least; barriers += most; programs++;
      }
      if (!dxilCountRetiredWaves(m, start, waves, OWN)) { printf("program %u: refused\n", s); return 1; }
      if (f && !plant(m, f, waves, blocks)) { dxilModFree(m); continue; }
      const char *w = run(m, start, waves, want, &met, 0);
      if (!f && !w && met > most + 3u) w = "the group meets too often";   // the start, one for each barrier, the end, and what follows the last
      if (!f && w) { if (!bad++) printf("program %u, %u waves: %s\n", s, waves, w); }
      if (f) { tried[f]++; seen[f] += w != NULL; }
      dxilModFree(m);
    }
  }
  printf("test_barrier_rounds: %u programs, %u with waves that end at different times, %u barriers, %u wrong\n", programs, uneven, barriers, bad);
  for (int f = 1; f < NFAULT; f++) { printf("  planted: %-34s noticed in %u of %u\n", name[f], seen[f], tried[f]); bad += !seen[f]; }
  // Which code asks for half numbers from a sample (xnRoundsHalf): each word of {instruction, wanted} with one bit of the pattern taken away must not.
  const uint32_t mimg = 0x3cu << 26 | 1u << 3, half = 1u << 31, other = 0xbf810000u;
  const struct { uint32_t w[3]; size_t len; int want; } h[] = {{{other, mimg, half}, 12, 1}, {{mimg, half, other}, 12, 1}, {{mimg, 0, half}, 12, 0}, {{mimg ^ 1u << 3, half, 0}, 12, 0}, {{mimg | 1u << 4, half, 0}, 12, 0},
    {{mimg ^ 1u << 26, half, 0}, 12, 0}, {{other, other, mimg}, 12, 0}, {{mimg, half, 0}, 7, 0}, {{0}, 0, 0}};
  uint32_t hb = 0; for (size_t i = 0; i < sizeof h / sizeof *h; i++) hb += xnRoundsHalf(h[i].w, h[i].len) != h[i].want;
  printf("  half numbers from samples: %zu codes, %u wrong\n", sizeof h / sizeof *h, hb); bad += hb;
  return bad != 0u;
}
