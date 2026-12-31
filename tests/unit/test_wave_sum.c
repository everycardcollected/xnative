// test_wave_sum.c: sums over the wave a program works out by swapping lanes (wave_sum.c waveSumPlan). CPU only.
// Ladders of random swaps and additions, 32 and 64 bits, many of them spoilt in one place, are run for 32 lanes; where the rule says "the sum of these lanes", the numbers the program reads must be it.
// Most ladders that do add up everything must be found, and the plan must never cover an instruction whose result is read later.
#include "compile/gpuc.h"
#include <stdio.h>
#include <stdlib.h>
static uint64_t seed = 1;
static uint32_t rnd(void) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(seed >> 33); }
static uint32_t code[512], n, first;
static void w(uint32_t x) { code[n++] = x; }
static void vop3(unsigned op, unsigned d, unsigned sd, unsigned a, unsigned b, unsigned c) { w(0xd4000000u | op << 16 | sd << 8 | d); w(a | b << 9 | c << 18); }
enum { MOV = 1, ADD = 0x25, ADDC = 0x28, CND = 0x101, ADDCO = 0x30f, READ = 0x360, PERM = 0x377, PERMX = 0x378 };
static void swap8(uint32_t *way) { uint32_t s = 0; const unsigned x = 1u << (rnd() % 3u); for (unsigned l = 0; l < 8; l++) s |= (l ^ x) << (3u * l); *way = s; }
static int kind; static uint32_t how;
static void swapped(unsigned op, int vop1, unsigned d, unsigned from, unsigned b) {   // v_mov or v_add with its first source from another lane, the way chosen before
  const uint32_t head = vop1 ? 0x7e000000u | d << 17 | op << 9 : op << 25 | d << 17 | b << 9;
  if (kind == 0) { w(head | 233u); w(from | how << 8); } else { w(head | 250u); w(from | how << 8 | 0xff000000u); }
}
static int wide, spoil;
static void choose(int step) {
  kind = 1; how = step == 0 ? 0xb1u : step == 1 ? 0x4eu : step == 2 ? 0x141u : 0x140u;   // neighbours, pairs, fours, eights; the last two turn the row round
  if (step == 2 && rnd() % 2) how = 0x164u; if (step == 3 && rnd() % 2) how = 0x168u;
  if (step < 3 && rnd() % 2) { kind = 0; uint32_t s = 0; for (unsigned l = 0; l < 8; l++) s |= (l ^ (1u << step)) << (3u * l); how = s; }
  if (spoil == 1) { if (rnd() % 2) { kind = 0; swap8(&how); } else { kind = 1; how = 0x140u + (rnd() % 3 ? rnd() % 2u : 0x20u + rnd() % 16u); } }
}
static void make(void) {
  n = 0; wide = rnd() % 2; spoil = 0;
  const int bad = rnd() % 3 == 0, where = (int)(rnd() % 5u), what = 1 + (int)(rnd() % 6u);
  w(0x7e000200u | 7u << 17 | (rnd() % 2 ? 129u : 256u + 9u)); w(0x7e000200u | 8u << 17 | (rnd() % 2 ? 128u : 256u + 10u));
  first = n;
  w(0xbe800000u | 20u << 16 | 0x3du << 8 | 193u);
  w(0x7e000200u | 1u << 17 | 128u); w(0x7e000200u | 2u << 17 | 128u);
  vop3(CND, 1, 0, 256u + 1u, 256u + 7u, 20u); if (wide) vop3(CND, 2, 0, 256u + 2u, 256u + 8u, bad && what == 5 && where == 0 ? 21u : 20u);
  for (int s = 0; s < 5; s++) {
    spoil = bad && where == s ? what : 0;
    if (s < 4) {
      if (spoil != 6) choose(s);
      if (!wide && rnd() % 2) { swapped(ADD, 0, 1, 1, 1); continue; }
      swapped(MOV, 1, 3, 1, 0); if (spoil == 2) choose((int)(rnd() % 4u)); if (wide) swapped(MOV, 1, 4, 2, 0);
    } else { const unsigned a = spoil == 3 ? 128u + rnd() % 3u : 128u; vop3(spoil == 1 ? PERM : PERMX, 3, 0, 257u, 128u, 128u); if (wide) vop3(PERMX, 4, 0, 258u, a, 128u); }
    if (!wide) { w(ADD << 25 | 1u << 17 | 1u << 9 | (256u + 3u)); continue; }
    const int turn = rnd() % 2;
    vop3(ADDCO, 1, 106u, 256u + (turn ? 1u : 3u), 256u + (turn ? 3u : 1u), 0);
    if (spoil == 4) { vop3(ADDCO, 5, 106u, 257u, 259u, 0); }
    w(ADDC << 25 | 2u << 17 | (spoil == 3 && s < 4 ? 4u : 2u) << 9 | 260u);
  }
  vop3(READ, 40u, 0, 257u, 128u + rnd() % 32u, 0); if (wide) vop3(READ, 41u, 0, 258u, 128u + rnd() % 32u, 0);
  w(0xbe800300u | 126u << 16 | 20u);
  if (rnd() % 8 == 0) w(0x7e000200u | 11u << 17 | (257u + rnd() % 4u));   // somebody reads what is left
  if (rnd() % 8 == 0) w(0x02000000u | 11u << 17 | 9u << 9 | 128u);       // or the last carries
  w(0x7e000200u | 11u << 17 | 40u); w(0xdc000000u | 0x1cu << 18 | 2u << 14); w(9u | 11u << 8 | 0x7du << 16);
  w(0x7e000200u | 11u << 17 | 41u); w(0xdc000000u | 0x1cu << 18 | 2u << 14); w(9u | 11u << 8 | 0x7du << 16);
  w(0xbf810000u);
}
typedef struct { uint32_t v[16][32], s[128]; } Wave;
static uint32_t num(const Wave *x, const Inst *i, unsigned f, int l) { return f >= 256u ? x->v[f - 256u][l] : f >= 193u && f < 209u ? 192u - f : f >= 128u ? f - 128u : f == 255u ? i->literal : x->s[f]; }
static unsigned laneFrom(const Inst *i, int l) {   // written anew from the manual, not shared with the rule
  const uint32_t q = i->word[1], u = (uint32_t)l;
  if (i->form == FORM_DPP8) return (u / 8u) * 8u + (q >> (8u + 3u * (u % 8u))) % 8u;
  const uint32_t k = q >> 8 & 0x1ffu;
  if (k < 256u) return (u / 4u) * 4u + (k >> (2u * (u % 4u))) % 4u;
  if (k == 0x140u) return (u / 16u) * 16u + (15u - u % 16u);
  if (k == 0x141u) return (u / 8u) * 8u + (7u - u % 8u);
  if (k >= 0x160u) return (u / 16u) * 16u + ((u % 16u) ^ (k - 0x160u));
  return ~0u;
}
static int step(Wave *x, const Inst *i) {
  const char *m = i->row->name; const int e = i->row->enc, v3 = e == E_VOP3, dpp = i->form == FORM_DPP8 || i->form == FORM_DPP16;
  if (e == E_SOP1) { const unsigned d = instField(i, 16, 7); const uint32_t was = x->s[126]; if (strstr(m, "saveexec")) { x->s[126] = ~0u; x->s[d] = was; } else x->s[d] = x->s[instField(i, 0, 8)]; return 1; }
  if (e != E_VOP1 && e != E_VOP2 && !v3) return 1;
  const unsigned a = v3 ? instField(i, 32, 9) : dpp ? 256u + (i->word[1] & 255u) : instField(i, 0, 9), b = v3 ? instField(i, 41, 9) : 256u + instField(i, 9, 8), c3 = v3 ? instField(i, 50, 9) : 106u, d = v3 ? instField(i, 0, 8) : instField(i, 17, 8);
  if (!strcmp(m, "v_readlane_b32")) { x->s[d] = x->v[a - 256u][num(x, i, b, 0) & 31u]; return 1; }
  uint32_t r[32], out = 0;
  for (int l = 0; l < 32; l++) {
    const int from = dpp ? (int)laneFrom(i, l) : l; if (from > 31 || from < 0) return 0;
    const uint32_t p = num(x, i, a, from), q = e == E_VOP1 ? 0 : num(x, i, b, l);
    if (!strcmp(m, "v_mov_b32")) r[l] = p;
    else if (!strcmp(m, "v_cndmask_b32")) r[l] = x->s[c3] >> l & 1u ? q : p;
    else if (!strcmp(m, "v_add_nc_u32")) r[l] = p + q;
    else if (!strcmp(m, "v_add_co_u32")) { r[l] = p + q; out |= (uint32_t)(r[l] < p) << l; }
    else if (!strcmp(m, "v_add_co_ci_u32")) { const uint64_t t = (uint64_t)p + q + (x->s[c3] >> l & 1u); r[l] = (uint32_t)t; out |= (uint32_t)(t >> 32) << l; }
    else if (!strncmp(m, "v_permlane", 10)) { const uint32_t sel = num(x, i, l % 16 < 8 ? b : c3, 0) >> (4 * (l % 8)) & 15u; r[l] = x->v[a - 256u][((l / 16) ^ (m[10] == 'x')) * 16 + (int)sel]; }
    else return 0;
  }
  if (strstr(m, "_co_")) x->s[v3 ? instField(i, 8, 7) : 106u] = out;
  for (int l = 0; l < 32; l++) if (x->s[126] >> l & 1u) x->v[d][l] = r[l];
  return 1;
}
int main(void) {
  const int programs = 60000;
  long found = 0, right = 0, wrong = 0, missed = 0, lost = 0, notRead = 0;
  for (int p = 0; p < programs; p++) {
    seed = 77u + (uint64_t)p * 1000003u; make();
    uint32_t text[512]; memcpy(text, code, n * 4u);
    gpuProgram g = {.stage = GPU_COMPUTE, .code = text, .words = n, .flags = GPU_F_WAVE32, .sgprs = 104, .vgprs = 64, .group = {8, 4, 1}, .user_words = 16};
    C *c = calloc(1, sizeof *c); c->p = &g; c->rtNative = 1; c->rtBranch = 1;
    if (setjmp(c->fail)) { if (notRead++ < 3) printf("refused: %s\n", c->why); continue; }
    programRead(c); flow(c);
    uint32_t at = 0; int block = -1;
    for (int b = 0; b < c->nblock; b++) for (uint32_t k = 0; k < c->block[b].count; k++) if (c->op[c->block[b].first + k].at == first) { at = c->block[b].first + k; block = b; }
    WaveSum plan;
    const int yes = block >= 0 && waveSumPlan(c, block, at, &plan);
    int all = 1, reads = wide ? 2 : 1;   // does the program itself add everything up, for several numbers?
    uint64_t was = seed;
    for (int t = 0; t < 6; t++) {
      Wave x; for (int v = 0; v < 16; v++) for (int l = 0; l < 32; l++) x.v[v][l] = rnd() * 2u + (rnd() & 1u); memset(x.s, 0, sizeof x.s); x.s[126] = t ? rnd() * 2u + (rnd() & 1u) : ~0u; x.s[21] = rnd();
      uint32_t k = 0; for (; k < at; k++) if (!step(&x, &c->op[k].i)) notRead++;
      const Wave y = x; uint64_t sum = 0; for (int l = 0; l < 32; l++) if (y.s[126] >> l & 1u) sum += (wide ? (uint64_t)y.v[8][l] << 32 : 0) + y.v[7][l];
      for (; k < c->nop; k++) if (!step(&x, &c->op[k].i)) { notRead++; break; }
      if (x.s[40] != (uint32_t)sum || (wide && x.s[41] != (uint32_t)(sum >> 32))) all = 0;
      if (yes) {
        uint64_t mine = 0; for (int l = 0; l < 32; l++) if (y.s[126] >> l & 1u) mine += (plan.hi >= 0 ? (uint64_t)y.v[plan.hi][l] << 32 : 0) + y.v[plan.lo][l];
        for (int q = 0; q < plan.n; q++) { const Inst *i = &c->op[plan.read[q]].i; const uint32_t say = plan.high[q] ? (uint32_t)(mine >> 32) : (uint32_t)mine; if (x.s[instField(i, 0, 8)] != say) { if (wrong++ < 3) printf("FAIL program %d: read %d is %x, the rule says %x\n", p, q, x.s[instField(i, 0, 8)], say); } else right++; }
      }
    }
    seed = was;
    if (yes) { found++; 
      uint64_t mine = 0, u[4], d[4];   // the registers the covered instructions write
      for (uint32_t k = plan.from; k < c->nop; k++) { memset(u, 0, sizeof u); memset(d, 0, sizeof d); rtVgprs(&c->op[k].i, u, d); if (k <= plan.to) mine |= d[0]; else { if (u[0] & mine) { lost++; break; } mine &= ~d[0]; } }
    }
    else missed += all;
    (void)reads;
    free(c->block); free(c->op); free(c->order); free(c->opLiveV); free(c->opKillsV); free(c->opPureUnguard); free(c);
  }
  const int fail = wrong || lost || notRead || found < programs / 4 || missed > found;
  printf("%s test_wave_sum: %d programs, %ld sums found, %ld numbers right, %ld wrong; %ld whole sums not found, %ld plans over a value read later, %ld instructions not run\n", fail ? "FAIL" : "PASS", programs, found, right, wrong, missed, lost, notRead);
  return fail;
}
