// test_rt_branch.c: the branches of a native ray text that a lane may take for itself (flow.c, computeLaneExecBranches). CPU only.
// Random structured programs of ifs, elses, loops, masks and questions to the wave run twice for 32 lanes: as the console does it (a branch asks whether any lane is on), and as the text does it
// where the rule allows (a lane that is off leaves alone, and every question inside is asked without it). What each lane stores must be the same. Planted faults: each branch the rule refuses
// is allowed by force; the run must see a difference in many of them, or it proves nothing. Loops that lanes leave one by one (laneLoopAt) are run and planted the same way. The ray loops themselves and group memory aren't in these programs.
#include "compile/gpuc.h"
#include <stdio.h>
#include <stdlib.h>
static uint64_t seed = 1;
static uint32_t rnd(void) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(seed >> 33); }
static uint32_t mix(uint32_t h, uint32_t x) { h ^= x; h *= 0x9e3779b1u; h ^= h >> 15; h *= 0x85ebca6bu; return h ^ h >> 13; }

// ---- programs: masks s20..s27, vcc and exec; numbers s40..s43; vectors v0..v7; saved masks from s30 up, one for each level
static uint32_t code[4096], n;
static void w(uint32_t x) { if (n < 4000) code[n++] = x; }
static unsigned maskReg(void) { return rnd() % 4 ? 20u + rnd() % 8u : 106u; }
static void sop1(unsigned op, unsigned d, unsigned a) { w(0xbe800000u | d << 16 | op << 8 | a); }
static void sop2(unsigned op, unsigned d, unsigned a, unsigned b) { w(0x80000000u | op << 23 | d << 16 | b << 8 | a); }
static void cmp(unsigned d) { w(0xd4000000u | (rnd() % 2 ? 0xc4u : 0xc2u) << 16 | d); w((256u + rnd() % 8u) | (rnd() % 2 ? 256u + rnd() % 8u : 128u + rnd() % 4u) << 9); }
static void store(void) { w(0xe0000000u | 0x1cu << 18 | 1u << 12); w(rnd() % 8u | (rnd() % 8u) << 8 | 2u << 16 | 0x80000000u); }
static const unsigned logic[] = {0x0e, 0x10, 0x12, 0x14};
static void line(void) {
  switch (rnd() % 16u) {
  case 0: case 1: case 2: w(0x7e000200u | (rnd() % 8u) << 17 | (rnd() % 3 ? 256u + rnd() % 8u : 128u + rnd() % 5u)); break;
  case 3: case 4: case 5: w(0x4a000000u | (rnd() % 8u) << 17 | (rnd() % 8u) << 9 | (rnd() % 2 ? 256u + rnd() % 8u : 129u + rnd() % 3u)); break;
  case 6: case 7: cmp(maskReg()); break;
  case 8: case 9: store(); break;
  case 10: sop2(logic[rnd() % 4u], maskReg(), rnd() % 3 ? maskReg() : 126u, maskReg()); break;
  case 11: sop1(0x03, maskReg(), rnd() % 3 ? maskReg() : 128u); break;
  case 12: if (rnd() % 4 == 0) sop2(0x00, 40u + rnd() % 4u, maskReg(), 129u); else store(); break;          // a mask read as a number
  case 13: if (rnd() % 4 == 0) w(0x7e000400u | (40u + rnd() % 4u) << 17 | (256u + rnd() % 8u)); else cmp(106u); break;   // the first lane's value
  case 14: w(0x7e000200u | (rnd() % 8u) << 17 | (40u + rnd() % 4u)); break;
  case 15: sop2(0x0a, maskReg(), maskReg(), 128u); break;
  }
}
static void jump(uint32_t at, unsigned op, uint32_t to) { code[at] = 0xbf800000u | op << 16 | (uint32_t)((int)to - (int)at - 1) % 65536u; }
static void body(int level) {
  for (unsigned k = 1 + rnd() % 4u; k--;) {
    line();
    if (level > 3 || n > 200) continue;
    const unsigned s = 30u + (unsigned)level;
    const uint32_t pick = rnd() % 14u;
    if (pick < 4) {            // if, with or without an else
      cmp(106u); sop1(0x3c, s, 106u); const uint32_t at = n; w(0); body(level + 1); jump(at, 8, n);
      if (rnd() % 3 == 0) { sop2(0x14, 126u, s, rnd() % 2 ? 126u : 106u); const uint32_t b = n; w(0); body(level + 1); jump(b, 8, n); }
      sop1(0x03, 126u, s);
    } else if (pick < 6) {     // a question to the wave about a mask, a part of exec or not
      sop2(logic[rnd() % 4u], maskReg(), rnd() % 2 ? 126u : maskReg(), maskReg()); const uint32_t at = n; w(0); body(level + 1); jump(at, rnd() % 4 ? 4 : 5, n);
    } else if (pick == 6) {    // round while lanes are on
      const unsigned v = 8u + (unsigned)level;   // its own counter: at most three times, some lanes fewer
      sop1(0x03, s, 126u); w(0x7e000200u | v << 17 | (rnd() % 2 ? 128u : 256u + rnd() % 8u)); const uint32_t top = n; body(level + 1);
      w(0x4a000000u | v << 17 | v << 9 | 129u); w(0xd4000000u | 0xc4u << 16 | 106u); w(131u | (256u + v) << 9); if (rnd() % 3 == 0) store();
      sop2(0x0e, 126u, 126u, 106u); const uint32_t at = n; w(0); jump(at, 9, top);
      sop1(0x03, 126u, s);
    } else if (pick == 8) {    // round while a mask has lanes left, as a walk's loop ends: done lanes stay asleep in it
      const unsigned v = 12u + (unsigned)level % 4u, left = 34u + (unsigned)level;
      sop1(0x03, left, 126u); sop1(0x03, s, 126u); w(0x7e000200u | v << 17 | 128u); const uint32_t top = n;
      sop2(0x0e, 126u, s, left); body(level + 1);
      if (rnd() % 4 == 0) { cmp(106u); sop2(0x0e, 126u, 126u, 106u); }
      if (rnd() % 6) sop2(0x0e, 126u, s, left);
      w(0x4a000000u | v << 17 | v << 9 | 129u); w(0xd4000000u | 0xc4u << 16 | 106u); w(131u | (256u + v) << 9);
      if (rnd() % 2) sop2(0x0e, left, left, 106u); else { cmp(29u); sop2(0x0e, 106u, 106u, 29u); sop2(0x14, 29u, s, 106u); sop2(0x14, left, left, 29u); }
      const uint32_t at = n; w(0); jump(at, 5, top);
      if (rnd() % 8) sop1(0x03, 126u, s);
    } else if (pick == 10) {   // one value after the other: the first lane's, by the lanes that have it, then the others
      const unsigned num = 40u + rnd() % 4u, v = rnd() % 8u, left = 34u + (unsigned)level;
      const int skip = rnd() % 4 != 0; uint32_t over = n; if (skip) w(0);   // without the skip no lane may be on
      sop1(0x03, s, 126u); sop1(0x03, left, 126u); const uint32_t top = n;
      w(0x7e000400u | num << 17 | (256u + v)); w(0x7da40000u | (v) << 9 | num);
      for (unsigned j = rnd() % 3u; j--;) { if (rnd() % 2) store(); else w(0x7e000200u | (8u + (unsigned)level) << 17 | num); }
      sop1(71u, left, rnd() % 8 ? left : maskReg()); const uint32_t at = n; w(0); jump(at, 9, top); sop1(0x03, 126u, s);
      if (skip) jump(over, 8, n);
    } else if (pick == 12) {   // the first lane's value asked where no lane may be on, and read when lanes are on again
      const unsigned num = 40u + rnd() % 4u, v = rnd() % 8u;
      sop1(0x03, s, 126u); if (rnd() % 2) { cmp(106u); sop2(0x0e, 126u, 126u, 106u); } else sop1(0x03, 126u, rnd() % 2 ? 126u : 128u);
      w(0x7e000400u | num << 17 | (256u + v)); if (rnd() % 4) sop1(0x03, 126u, s);
      w(0x7e000200u | (rnd() % 8u) << 17 | num); store(); sop1(0x03, 126u, s);
    } else if (pick == 11) {   // a question about vcc
      if (rnd() % 3) { cmp(rnd() % 2 ? 106u : 29u); sop2(0x0e, 106u, 126u, rnd() % 2 ? 106u : 29u); } else if (rnd() % 2) cmp(106u); else sop2(logic[rnd() % 4u], 106u, maskReg(), maskReg());
      const uint32_t at = n; w(0); body(level + 1); jump(at, 6u + rnd() % 2u, n);
    } else if (pick == 7) {    // a branch about exec with nothing done to it before
      const uint32_t at = n; w(0); body(level + 1); jump(at, 8, n);
    }
  }
}
static void make(void) {
  n = 0;
  for (unsigned r = 20; r < 28; r++) cmp(r);
  cmp(106u);
  for (unsigned r = 40; r < 44; r++) sop1(0x03, r, r - 40u);
  sop2(0x0e, 27u, 126u, 26u);
  body(0); body(0);
  for (unsigned v = 0; v < 8; v++) { w(0xe0000000u | 0x1cu << 18 | 1u << 12); w(v | v << 8 | 2u << 16 | 0x80000000u); }
  w(0xbf810000u);
}

// ---- both ways
typedef struct { uint32_t mask[128], made[128], num[128][32], v[16][32], log[32]; uint8_t scc[32]; int steps, split; } Wave;
static const char *unknown;
static const Op *base;
static int isMaskReg(unsigned r) { return (r >= 20u && r < 40u) || r == 106u || r == 126u; }
static uint32_t val(Wave *x, unsigned f, int l, uint32_t on) {
  if (f >= 256u) return x->v[f - 256u][l];
  if (f >= 128u && f <= 192u) return f - 128u;
  // A mask as a number is made at the first such read, by the lanes that are here then, and stays until the mask is written again (KIND_BOTH in the text).
  if (isMaskReg(f) && on & ~x->made[f]) { for (int k = 0; k < 32; k++) if (on >> k & 1u) x->num[f][k] = x->mask[f] & on; x->made[f] |= on; }
  return x->num[f][l];
}
static uint32_t maskSrc(const Wave *x, unsigned f) { if (f == 128u) return 0u; if (!isMaskReg(f)) unknown = "a mask from elsewhere"; return x->mask[f & 127u]; }
static void put(Wave *x, unsigned r, uint32_t v, uint32_t on) { x->mask[r] = (x->mask[r] & ~on) | (v & on); x->made[r] &= ~on; }
static void step(Wave *x, const Op *o, uint32_t on) {   // on: the lanes that are at this line
  const Inst *i = &o->i; const char *nm = i->row->name; const int e = i->row->enc; const uint32_t ex = x->mask[126] & on;
  if (e == E_VOP1 && !strcmp(nm, "v_mov_b32")) { for (int l = 0; l < 32; l++) if (ex >> l & 1u) x->v[instField(i, 17, 8)][l] = val(x, instField(i, 0, 9), l, on); return; }
  if (!strcmp(nm, "v_readfirstlane_b32")) { const int l = ex ? __builtin_ctz(ex) : 0; const uint32_t a = on >> l & 1u ? val(x, instField(i, 0, 9), l, on) : 0x5a5a5a5au;   // a lane that has left gives nothing sound
    for (int k = 0; k < 32; k++) if (on >> k & 1u) x->num[instField(i, 17, 8)][k] = a; return; }
  if (e == E_VOP2) { uint32_t r[32]; for (int l = 0; l < 32; l++) r[l] = val(x, instField(i, 0, 9), l, on) + x->v[instField(i, 9, 8)][l]; for (int l = 0; l < 32; l++) if (ex >> l & 1u) x->v[instField(i, 17, 8)][l] = r[l]; return; }
  if (!strcmp(nm, "v_cmpx_eq_u32")) {
    uint32_t m = 0;
    for (int l = 0; l < 32; l++) if (ex >> l & 1u && val(x, instField(i, 0, 9), l, on) == x->v[instField(i, 9, 8)][l]) m |= 1u << l;
    put(x, 126, m, on); return;
  }
  if (!strncmp(nm, "v_cmp_", 6)) {
    uint32_t m = 0; const int gt = strstr(nm, "_gt_") != NULL;
    for (int l = 0; l < 32; l++) { const uint32_t a = val(x, instField(i, 32, 9), l, on) & 7u, b = val(x, instField(i, 41, 9), l, on) & 7u; if (ex >> l & 1u && (gt ? a > b : a == b)) m |= 1u << l; }
    put(x, instField(i, 0, 8), m, on); return;
  }
  if (e == E_MUBUF) { for (int l = 0; l < 32; l++) if (ex >> l & 1u) x->log[l] = mix(mix(mix(x->log[l], (uint32_t)(o - base)), x->v[instField(i, 32, 8)][l]), x->v[instField(i, 40, 8)][l]); return; }
  const unsigned d = instField(i, 16, 7), a = instField(i, 0, 8), b = instField(i, 8, 8);
  uint32_t r;
  if (e == E_SOP1) {
    if (!strcmp(nm, "s_mov_b32")) { if (isMaskReg(d)) put(x, d, maskSrc(x, a), on); else for (int l = 0; l < 32; l++) if (on >> l & 1u) x->num[d][l] = val(x, a, l, on); return; }
    if (!strcmp(nm, "s_and_saveexec_b32")) { const uint32_t old = x->mask[126]; r = old & maskSrc(x, a); put(x, d, old, on); put(x, 126, r, on); goto scc; }
  }
  if (e == E_SOP1 && !strcmp(nm, "s_andn2_wrexec_b32")) { r = maskSrc(x, a) & ~x->mask[126]; put(x, d, r, on); put(x, 126, r, on); goto scc; }
  if (e == E_SOP2) {
    if (!strncmp(nm, "s_add", 5)) { const uint32_t t = val(x, a, 0, on) + 1u; for (int l = 0; l < 32; l++) if (on >> l & 1u) { x->num[d][l] = t; x->scc[l] = !t; } return; }
    if (!strcmp(nm, "s_cselect_b32")) { const uint32_t p = maskSrc(x, a), q = maskSrc(x, b); r = 0; for (int l = 0; l < 32; l++) r |= (x->scc[l] ? p : q) & 1u << l; put(x, d, r, on); return; }
    const uint32_t p = maskSrc(x, a), q = maskSrc(x, b);
    r = !strcmp(nm, "s_and_b32") ? p & q : !strcmp(nm, "s_or_b32") ? p | q : !strcmp(nm, "s_xor_b32") ? p ^ q : !strcmp(nm, "s_andn2_b32") ? p & ~q : (unknown = nm, 0u);
    put(x, d, r, on); goto scc;
  }
  unknown = nm; return;
scc:
  for (int l = 0; l < 32; l++) if (on >> l & 1u) x->scc[l] = (r & on) != 0;
}

// What the next blocks hold as a number is made at a block's end, before its branch, by all lanes that are here (needKind in the text).
static void numbers(const C *c, Wave *x, const Block *k, uint32_t on) {
  for (int s = 0; s < k->nnext; s++) for (unsigned r = 20; r < 127u; r++) if (isMaskReg(r) && r != 126u && regHas(&c->block[k->next[s]].in, r) && (c->block[k->next[s]].kind[r] == KIND_N || c->block[k->next[s]].kind[r] == KIND_BOTH)) (void)val(x, r, 0, on);
}
static void go(const C *c, Wave *x, int b, int stop, uint32_t on, int alone) {
  while (b != stop) {
    const Block *k = &c->block[b];
    for (uint32_t j = 0; j < k->count; j++) {
      const Op *o = &c->op[k->first + j];
      if (++x->steps > 1500) return;
      if (o->i.row->enc != E_SOPP) { step(x, o, on); continue; }
      const unsigned op = o->i.row->op;
      if (op < 4u || op > 9u) continue;
      numbers(c, x, k, on);
      if (op == 4u || op == 5u) {
        uint32_t s = 0; for (int l = 0; l < 32; l++) s |= (uint32_t)x->scc[l] << l;
        s &= on;
        if (alone && k->laneLoopAt) {   // the lanes that go round do it alone, the others wait behind the loop
          const int stay = k->next[op == 5u ? 0 : 1], out = k->next[op == 5u ? 1 : 0]; const uint32_t in = x->mask[instField(&c->op[k->laneLoopAt].i, 16, 7)] & on;
          if (in) go(c, x, stay, out, in, alone); if (x->split || x->steps > 1500) return; b = out; goto next;
        }
        if (s && s != on) { x->split = 1; return; }
        b = (s != 0) == (op == 5u) ? k->next[0] : k->next[1]; goto next;
      }
      if (op == 6u || op == 7u) { b = ((x->mask[106] & on) != 0) == (op == 7u) ? k->next[0] : k->next[1]; goto next; }
      const int ez = op == 8u, zero = ez ? k->next[0] : k->next[1], nz = ez ? k->next[1] : k->next[0];
      const uint32_t in = x->mask[126] & on;
      if (alone && k->laneExecBranch) { if (in) go(c, x, nz, zero, in, alone); if (x->split || x->steps > 1500) return; b = zero; }
      else b = in ? nz : zero;
      goto next;
    }
    if (!k->nnext) return;
    numbers(c, x, k, on);
    b = k->next[0];
  next:;
  }
}
static int same(const C *c, uint64_t s, int *late) {   // -1: a loop that doesn't end
  static Wave a, d;
  const uint64_t keep = seed; seed = s;
  memset(&a, 0, sizeof a);
  for (int r = 0; r < 8; r++) for (int l = 0; l < 32; l++) a.v[r][l] = rnd() % 6u;
  for (int r = 0; r < 44; r++) { const uint32_t t = rnd() % 6u; for (int l = 0; l < 32; l++) a.num[r][l] = t; }
  a.mask[126] = rnd() % 3 ? ~0u : rnd() | 1u;
  seed = keep; d = a;
  go(c, &a, 0, -1, ~0u, 0);
  if (a.steps > 1500) { ++*late; return -1; }
  go(c, &d, 0, -1, ~0u, 1);
  return !d.split && d.steps <= 1500 && !memcmp(a.log, d.log, sizeof a.log);
}
int main(int argc, char **argv) {
  const int programs = argc > 1 ? atoi(argv[1]) : 4000;
  long loops = 0, loopsAlone = 0, loopsForced = 0, loopsSeen = 0;
  long branches = 0, before = 0, taken = 0, wrong = 0, runs = 0, planted = 0, seen = 0, refused = 0; int late = 0;
  for (int p = 0; p < programs; p++) {
    seed = 77u + (uint64_t)p * 1000003u; make();
    uint32_t text[4096]; memcpy(text, code, n * 4u);
    gpuProgram g = {.stage = GPU_COMPUTE, .code = text, .words = n, .flags = GPU_F_WAVE32, .sgprs = 104, .vgprs = 64, .group = {8, 4, 1}, .user_words = 16};
    for (int way = 0; way < 2; way++) {
      C *c = calloc(1, sizeof *c); c->p = &g; c->rtNative = 1; c->rtBranch = c->rtOwn = way;
      if (setjmp(c->fail)) { refused++; if (refused < 4) printf("refused: %s\n", c->why); break; }
      programRead(c); flow(c); base = c->op;
      for (int b = 0; b < c->nblock; b++) {
        const Block *k = &c->block[b]; if (!k->count) continue;
        const Inst *i = &c->op[k->first + k->count - 1].i;
        if (i->row->enc != E_SOPP || i->row->op < 8 || i->row->op > 9 || k->nnext != 2 || k->next[0] == k->next[1]) continue;
        if (!way) { before += k->laneExecBranch; continue; }
        branches++; taken += k->laneExecBranch;
      }
      if (!way) continue;
      for (int t = 0; t < 12; t++) { const int r = same(c, 5u + (uint64_t)t * 7919u + (uint64_t)p, &late); if (r >= 0) { runs++; if (!r) { wrong++; if (wrong < 6) printf("FAIL program %d, wave %d\n", p, t); } } }
      for (int b = 0; b < c->nblock; b++) {   // the loops, and those refused by force
        Block *k = &c->block[b]; if (k->count < 2 || k->nnext != 2 || k->next[0] == k->next[1]) continue;
        const Inst *i = &c->op[k->first + k->count - 1].i, *q = &c->op[k->first + k->count - 2].i;
        if (i->row->enc != E_SOPP || i->row->op != 5 || q->row->enc != E_SOP2 || c->block[k->next[0]].rpo > k->rpo || !isMaskReg(instField(q, 16, 7))) continue;
        loops++; if (k->laneLoopAt) { loopsAlone++; continue; }
        k->laneLoopAt = k->first + k->count - 2u; loopsForced++;
        for (int t = 0; t < 40; t++) if (!same(c, 5u + (uint64_t)t * 7919u + (uint64_t)p, &late)) { loopsSeen++; break; }
        k->laneLoopAt = 0;
      }
      for (int b = 0; b < c->nblock; b++) {
        Block *k = &c->block[b]; if (!k->count || k->laneExecBranch) continue;
        const Inst *i = &c->op[k->first + k->count - 1].i;
        if (i->row->enc != E_SOPP || i->row->op < 8 || i->row->op > 9 || k->nnext != 2 || k->next[0] == k->next[1]) continue;
        k->laneExecBranch = 1; planted++;
        for (int t = 0; t < 40; t++) if (!same(c, 5u + (uint64_t)t * 7919u + (uint64_t)p, &late)) { seen++; break; }
        k->laneExecBranch = 0;
      }
    }
  }
  printf("loops %ld, left one by one %ld; refused and allowed by force %ld, seen as wrong %ld\n", loops, loopsAlone, loopsForced, loopsSeen);
  if (unknown) printf("FAIL unknown: %s\n", unknown);
  const int bad = wrong || loopsAlone < 100 || loopsSeen < 100 || unknown || refused || taken <= before || seen * 8 < planted   /* most refusals are only cautious */;
  printf("%s test_rt_branch: %d programs, %ld branches, a lane's own %ld (old rule %ld); %ld waves run both ways, %ld differ; refused and allowed by force %ld, seen as wrong %ld; programs not read %ld, waves without an end %d\n",
         bad ? "FAIL" : "PASS", programs, branches, taken, before, runs, wrong, planted, seen, refused, late);
  return bad;
}
