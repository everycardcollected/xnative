// test_rt_words.c: which hits a read of a ray shader asks (rt_words.c rtPlanFlow). CPU only.
// Random structured programs run for 32 lanes: moves, sums, shifts and selects of numbers, ifs, elses and loops, and reads of memory. One loop stands for a ray loop: whenever lanes come to its head,
// most of them are shown a hit of their own, its node written to v2 (an instance's) and v3 (a triangle's). Every value carries the hit it was made of. At each read of a hit's node the plan must name the hit: the
// one shown last (bit 0), or an earlier one, which can only be the one kept (bit 32). The numbers of the kept hits: loops written in another order than planned must still find their own by the header. Planted faults: each of the two is taken out of each read's plan once; the run must notice many.
#include "compile/gpuc.h"
#include <stdio.h>
#include <stdlib.h>
static uint64_t seed = 1;
static uint32_t rnd(void) { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(seed >> 33); }
enum { V = 10, S = 44 };   // vectors v0..v9 in use, scalars s40..s43 numbers, masks from s20
static uint32_t code[4096], n, rays;
// where: 0 all vectors alike. For the loop's top (topLive): v2 to v5 are used only by the lanes just shown a hit (2), v8 only by blocks the walk stands for (3), the others everywhere (1).
static int where; static uint32_t goneFrom, goneTo;
static unsigned vec(void) {
  static const uint8_t common[] = {0, 1, 6, 7, 9};
  const uint32_t k = rnd();
  return where == 2 && k % 2 ? 2u + (k >> 1) % 4u : where == 3 && k % 2 ? 8u : where ? common[(k >> 3) % 5u] : k % V;
}
static void w(uint32_t x) { if (n < 4000) code[n++] = x; }
static void sop1(unsigned op, unsigned d, unsigned a) { w(0xbe800000u | d << 16 | op << 8 | a); }
static void sop2(unsigned op, unsigned d, unsigned a, unsigned b) { w(0x80000000u | op << 23 | d << 16 | b << 8 | a); }
static void cmp(unsigned d) { w(0xd4000000u | (rnd() % 2 ? 0xc4u : 0xc2u) << 16 | d); w((256u + vec()) | (rnd() % 2 ? 256u + vec() : 128u + rnd() % 4u) << 9); }
static void load(void) { w(0xdc000000u | 0x0cu << 18 | 2u << 14); w(vec() | 0x7du << 16 | vec() << 24); }
static void line(void) {
  const unsigned d = vec(), a = vec(), b = vec();
  switch (rnd() % 12u) {
  case 0: case 1: case 2: w(0x7e000200u | d << 17 | (256u + a)); break;                       // v_mov_b32
  case 3: w(0x7e000200u | d << 17 | (128u + rnd() % 5u)); break;
  case 4: w(0x4a000000u | d << 17 | b << 9 | (rnd() % 3 ? 128u + rnd() % 5u : 256u + a)); break; // v_add_nc_u32
  case 5: w(0x34000000u | d << 17 | b << 9 | (128u + rnd() % 5u)); break;                     // v_lshlrev_b32
  case 6: w(0x02000000u | d << 17 | b << 9 | (rnd() % 4 ? 256u + a : 128u)); break;           // v_cndmask_b32, vcc
  case 7: cmp(106u); break;
  case 8: case 9: case 10: load(); break;
  case 11: w(0x38000000u | d << 17 | b << 9 | (176u)); break;                                 // v_or_b32 with 48
  }
}
static void jump(uint32_t at, unsigned op, uint32_t to) { code[at] = 0xbf800000u | op << 16 | (uint32_t)((int)to - (int)at - 1) % 65536u; }
static uint32_t rayAt;   // the word where the ray loop's head is
static void body(int level) {
  for (unsigned k = 1 + rnd() % 4u; k--;) {
    line(); line();
    if (level > 3 || n > 160) continue;
    const unsigned s = 20u + (unsigned)level;
    const uint32_t pick = rnd() % 10u;
    if (pick < 5) {            // if, with or without an else
      cmp(106u); sop1(0x3c, s, 106u); const uint32_t at = n; w(0); body(level + 1); jump(at, 8, n);
      if (rnd() % 2 == 0) { sop2(0x14, 126u, s, 126u); const uint32_t b = n; w(0); body(level + 1); jump(b, 8, n); }
      sop1(0x03, 126u, s);
    } else if (pick < 8) {     // round while lanes are on: at most three times, some lanes fewer
      const unsigned v = 12u + (unsigned)level, x = 28u + (unsigned)level;
      sop1(0x03, s, 126u); w(0x7e000200u | v << 17 | (rnd() % 2 ? 128u : 129u)); if (rnd() % 2) w(0x02000000u | v << 17 | v << 9 | 131u); const uint32_t top = n;
      if (!rayAt || (rnd() % 3 == 0 && !rays)) rayAt = top;
      if (rayAt == top) {   // the hit's test, by the lanes with a hit alone
        const int all = where;
        sop1(0x03, 126u, 50u); if (all) { where = 2; line(); line(); } body(level + 1); where = all; sop1(0x03, 126u, 51u);
        if (all) {   // a block the walk stands for
          cmp(106u); sop1(0x3c, 48u, 106u); const uint32_t at = n; w(0); goneFrom = n; where = 3; line(); line(); line(); line(); where = all; goneTo = n; jump(at, 8, n); sop1(0x03, 126u, 48u);
        }
      }
      body(level + 1);
      if (rnd() % 3 == 0) { cmp(x); sop2(0x14, 126u, 126u, x); }   // some lanes leave
      w(0x4a000000u | v << 17 | v << 9 | 129u); w(0xd4000000u | 0xc4u << 16 | 106u); w(131u | (256u + v) << 9);
      sop2(0x0e, 126u, 126u, 106u); const uint32_t at = n; w(0); jump(at, 9, top);
      sop1(0x03, 126u, s);
    }
  }
}
static void make(void) { n = 0; rayAt = 0; cmp(106u); body(0); body(0); body(0); for (int k = 0; k < 6; k++) load(); w(0xbf810000u); }

enum { MIXED = 0xffffu };   // made of two hits: the text may ask either
typedef struct { uint32_t mask[128], v[256][32]; uint16_t hit[256][32], shown[32]; uint32_t steps, hits; } Wave;
static const char *unknown;
static long reads, wrong, earlier;
static const uint64_t *dead;   // the vectors with a 0 here are overwritten in every lane each time the ray loop's head is reached (rtWalkLive)
static uint64_t trace;         // of all values the instructions read in the lanes at work
static void saw(uint32_t x) { trace = (trace ^ x) * 1099511628211ull; }

static uint32_t num(const Wave *x, unsigned f, int l) { return f >= 256u ? x->v[f - 256u][l] : f - 128u; }
static uint16_t tag(const Wave *x, unsigned f, int l) { return f >= 256u ? x->hit[f - 256u][l] : 0; }
static uint16_t both(uint16_t a, uint16_t b) { return !a ? b : !b || a == b ? a : MIXED; }
static void step(const C *c, Wave *x, uint32_t at, uint32_t skip, uint64_t bit) {
  const Op *o = &c->op[at];
  const Inst *i = &o->i; const char *nm = i->row->name; const int e = i->row->enc; const uint32_t ex = x->mask[126];
  const RtFollow *f = &c->rtFollow[at];
  if (e == E_VOP1 || e == E_VOP2) {
    const unsigned a = instField(i, 0, 9), b = 256u + instField(i, 9, 8), d = instField(i, 17, 8);
    const Wave *was = x; uint32_t r[32]; uint16_t t[32];
    for (int l = 0; l < 32; l++) {
      const uint32_t p = num(was, a, l), q = e == E_VOP2 ? num(was, b, l) : 0; if (ex >> l & 1u) saw(p), saw(q); const uint16_t g = tag(was, a, l), h = e == E_VOP2 ? tag(was, b, l) : 0; const int on = x->mask[106] >> l & 1u;
      if (!strcmp(nm, "v_mov_b32")) { r[l] = p; t[l] = g; }
      else if (!strcmp(nm, "v_add_nc_u32")) { r[l] = p + q; t[l] = both(g, h); }
      else if (!strcmp(nm, "v_or_b32")) { r[l] = p | q; t[l] = both(g, h); }
      else if (!strcmp(nm, "v_lshlrev_b32")) { r[l] = q << (p & 31u); t[l] = h; }
      else if (!strcmp(nm, "v_cndmask_b32")) { r[l] = on ? q : p; t[l] = on ? h : g; }
      else { unknown = nm; return; }
      if (f->two && t[l]) t[l] = MIXED;   // two nodes may be in it: which one is a guess (rt_words.c counts these)
    }
    for (int l = 0; l < 32; l++) if (ex >> l & 1u) { x->v[d][l] = r[l]; x->hit[d][l] = t[l]; }
    return;
  }
  if (!strncmp(nm, "v_cmp_", 6)) {
    uint32_t m = 0; const int gt = strstr(nm, "_gt_") != NULL;
    for (int l = 0; l < 32; l++) { const uint32_t a = num(x, instField(i, 32, 9), l) & 7u, b = num(x, instField(i, 41, 9), l) & 7u; if (ex >> l & 1u) saw(a), saw(b); if (ex >> l & 1u && (gt ? a > b : a == b)) m |= 1u << l; }
    x->mask[instField(i, 0, 8)] = m; return;
  }
  if (e == E_FLAT_GLBL) {
    const unsigned a = instField(i, 32, 8), d = instField(i, 56, 8);
    for (int l = 0; l < 32; l++) if (ex >> l & 1u) {
      const uint16_t t = x->hit[a][l]; saw(x->v[a][l]);
      if (t && t != MIXED) { reads++; const uint64_t need = t == x->shown[l] ? 1ull : 1ull << 32, src = at == skip ? f->src & ~bit : f->src; earlier += need != 1ull; if (f->a == RT_NO_REG || !(src & need)) wrong++; }
      x->v[d][l] = x->v[a][l] * 2654435761u >> 7; x->hit[d][l] = 0;
    }
    return;
  }
  const unsigned d = instField(i, 16, 7), a = instField(i, 0, 8), b = instField(i, 8, 8);
  if (!strcmp(nm, "s_mov_b32")) x->mask[d] = x->mask[a];
  else if (!strcmp(nm, "s_and_saveexec_b32")) { const uint32_t old = ex, m = x->mask[a]; x->mask[d] = old; x->mask[126] = old & m; }
  else if (!strcmp(nm, "s_and_b32")) x->mask[d] = x->mask[a] & x->mask[b];
  else if (!strcmp(nm, "s_andn2_b32")) x->mask[d] = x->mask[a] & ~x->mask[b];
  else unknown = nm;
}
static int run(const C *c, const RtLoop *ray, uint64_t s, uint32_t skip, uint64_t bit) {   // 1: every read named its hit
  static Wave x;
  const uint64_t keep = seed; seed = s;
  memset(&x, 0, sizeof x); trace = 1469598103934665603ull;
  for (int r = 0; r < 16; r++) for (int l = 0; l < 32; l++) x.v[r][l] = rnd() % 6u;
  x.mask[126] = rnd() % 3 ? ~0u : rnd() | 1u;
  const uint64_t after = keep;
  const long before = wrong;
  for (int b = 0; b >= 0;) {
    const Block *k = &c->block[b];
    int to = k->nnext ? k->next[0] : -1;
    if (b == ray->header) {
      x.hits++;
      if (dead) for (unsigned v = 0; v < 16u; v++) if (!(dead[0] >> v & 1u)) for (int l = 0; l < 32; l++) x.v[v][l] = 0x51ed270bu * (v + 3u) + (uint32_t)l, x.hit[v][l] = 0;
      x.mask[51] = x.mask[126]; x.mask[50] = x.mask[126] & (rnd() % 3 ? rnd() | rnd() : ~0u);
      for (int l = 0; l < 32; l++) if (x.mask[50] >> l & 1u) {
        const uint16_t id = (uint16_t)(x.hits * 32u + (unsigned)l);
        if (ray->resV) x.v[4][l] = id, x.v[5][l] = id & 7u, x.hit[4][l] = x.hit[5][l] = 0;
        x.v[2][l] = id * 8u; x.v[3][l] = id * 8u + 1u; x.hit[2][l] = x.hit[3][l] = x.shown[l] = id;
      }
    }
    for (uint32_t j = 0; j < k->count && !(ray->phase12Blocks && ray->phase12Blocks[b]); j++) {
      const Op *o = &c->op[k->first + j];
      if (++x.steps > 3000) { seed = after; return -1; }
      if (o->i.row->enc != E_SOPP) { step(c, &x, k->first + j, skip, bit); continue; }
      const unsigned op = o->i.row->op;
      if (op == 8u || op == 9u) to = (x.mask[126] == 0) == (op == 8u) ? k->next[0] : k->next[1];
    }
    b = to;
  }
  seed = after;
  return wrong == before;
}
static int numbers(void) {   // how many of the ways to number five loops anew give a loop another's kept hit
  C *c = calloc(1, sizeof *c);
  int bad = 0, byOrder = 0;
  const int head[5] = {30, 98, 290, 611, 165};   // as rtPlanFlow found them
  for (int l = 0; l < 5; l++) c->rtPlanOf[l] = head[l];
  for (uint32_t kept = 0; kept < 32u; kept++) for (int turn = 0; turn < 5; turn++) {
    c->rtKept = kept;
    for (int w = 0; w < 5; w++) {   // the w-th loop written is the plan's l-th
      const int l = (w + turn) % 5, want = kept >> l & 1u ? l : -1;
      bad += rtKeptNo(c, head[l]) != want;
      byOrder += (kept >> w & 1u ? w : -1) != want;   // the fault: the number it is written by
    }
    bad += rtKeptNo(c, 0) != -1;   // a loop no read asks, or none of the plan's
  }
  free(c);
  if (bad || !byOrder) printf("FAIL numbers of kept hits: %d wrong, %d by the order of writing\n", bad, byOrder);
  return bad || !byOrder;
}
// rtWalkLive: what it calls dead at the loop's head may hold anything there, in every lane; the plan made with it still names every hit. Planted: each vector it calls living taken for dead.
static int topLive(int programs) {
  long bad = 0, freed = 0, more = 0, waves = 0, faults = 0, noticed = 0, tops = 0;
  for (int p = 0; p < programs; p++) {
    seed = 990077u + (uint64_t)p * 1000003u; where = 1; make(); where = 0;
    if (!rayAt) continue;
    uint32_t text[4096]; memcpy(text, code, n * 4u);
    gpuProgram g = {.stage = GPU_COMPUTE, .code = text, .words = n, .flags = GPU_F_WAVE32, .sgprs = 104, .vgprs = 64, .group = {8, 4, 1}, .user_words = 16};
    C *c = calloc(1, sizeof *c); c->p = &g; c->rtNative = 1; c->rtBranch = 1;
    if (setjmp(c->fail)) { printf("refused: %s\n", c->why); return 1; }
    programRead(c); flow(c);
    int head = -1;
    for (int b = 0; b < c->nblock; b++) if (c->block[b].count && c->op[c->block[b].first].at == rayAt) head = b;
    if (head < 0 || !c->reducible) continue;
    RtLoop ray = {.header = head, .innerHeader = -1, .postMerge = -1, .triCheckBlock = head, .triMergeBlock = head, .phase2Block = -1, .resV = 2, .ntypeV = 2, .curNodeV = 3, .instNodeV = 2, .metaW0V = 2, .hasInstNode = 1, .triEntryM = 50, .tmaxV = 9};
    ray.phase12Blocks = calloc((size_t)c->nblock, 1); int gone = 0;
    for (int b = 0; b < c->nblock; b++) if (c->block[b].count && c->op[c->block[b].first].at >= goneFrom && c->op[c->block[b].first].at < goneTo) ray.phase12Blocks[b] = 1, gone++;
    if (!gone) continue;
    uint64_t was[4]; memset(was, 0, sizeof was);
    const uint32_t first = c->block[head].first; memcpy(was, c->opLiveV[first], sizeof was);   // behind the head's first instruction, which moves lanes only
    rtWalkLive(c, &ray, 1);
    if (!c->rtTopKnown) { bad++; continue; }
    rtPlanFlow(c, &ray, 1);
    uint64_t live = c->rtTopLive[0][0]; tops++;
    for (unsigned v = 0; v < 10u; v++) freed += !(live >> v & 1u), more += !(live >> v & 1u) && was[0] >> v & 1u;
    for (int t = 0; t < 12; t++) {
      const uint64_t s = 5u + (uint64_t)t * 7919u + (uint64_t)p;
      dead = NULL; const int r = run(c, &ray, s, ~0u, 0); const uint64_t want = trace;
      if (r < 0) continue;
      dead = &live; const int q = run(c, &ray, s, ~0u, 0); waves++;
      if (!r || !q || trace != want) { if (bad++ < 5) printf("FAIL loop's top: program %d, wave %d: %s\n", p, t, !r ? "a read without its hit" : "a dead vector was read"); }
    }
    for (unsigned v = 0; v < 10u; v++) if (live >> v & 1u) {
      uint64_t less = live & ~(1ull << v); faults++;
      for (int t = 0; t < 12; t++) {
        const uint64_t s = 5u + (uint64_t)t * 7919u + (uint64_t)p;
        dead = NULL; if (run(c, &ray, s, ~0u, 0) < 0) continue;
        const uint64_t want = trace; dead = &less; (void)run(c, &ray, s, ~0u, 0);
        if (trace != want) { noticed++; break; }
      }
    }
    dead = NULL;
  }
  wrong = reads = earlier = 0;
  const int fail = bad || waves < 1000 || more < 200 || noticed * 6 < faults;
  printf("%s a ray loop's top: %ld loops, %ld waves with every dead vector overwritten; %ld vectors dead there, %ld of them only without the walk's own blocks and old hits; %ld of %ld planted faults noticed\n", fail ? "FAIL" : "PASS", tops, waves, freed, more, noticed, faults);
  return fail;
}
int main(int argc, char **argv) {
  const int programs = argc > 1 ? atoi(argv[1]) : 4000;
  const int top = topLive(programs / 4);
  long bad = 0, asked = 0, copies = 0, noticed = 0, loads = 0, refused = 0, without = 0, waves = 0; int late = 0; long left[2] = {0};
  for (int p = 0; p < programs; p++) {
    seed = 77u + (uint64_t)p * 1000003u; make();
    if (!rayAt) { without++; continue; }
    uint32_t text[4096]; memcpy(text, code, n * 4u);
    gpuProgram g = {.stage = GPU_COMPUTE, .code = text, .words = n, .flags = GPU_F_WAVE32, .sgprs = 104, .vgprs = 64, .group = {8, 4, 1}, .user_words = 16};
    C *c = calloc(1, sizeof *c); c->p = &g; c->rtNative = 1; c->rtBranch = 1;
    if (setjmp(c->fail)) { refused++; if (refused < 4) printf("refused: %s\n", c->why); continue; }
    programRead(c); flow(c);
    int head = -1;
    for (int b = 0; b < c->nblock; b++) if (c->block[b].count && c->op[c->block[b].first].at == rayAt) head = b;
    if (head < 0 || !c->reducible) { without++; continue; }
    RtLoop ray = {.header = head, .innerHeader = -1, .postMerge = -1, .triCheckBlock = head, .triMergeBlock = head, .phase2Block = -1, .curNodeV = 3, .instNodeV = 2, .hasInstNode = 1, .triEntryM = 50};
    rtPlanFlow(c, &ray, 1);
    if (!c->rtWords) { printf("FAIL program %d has no plan\n", p); bad++; continue; }
    for (uint32_t k = 0; k < c->nop; k++) if (c->op[k].i.row->enc == E_FLAT_GLBL) { loads++; asked += c->rtFollow[k].a != RT_NO_REG; }
    for (int t = 0; t < 12; t++) { const int r = run(c, &ray, 5u + (uint64_t)t * 7919u + (uint64_t)p, ~0u, 0); if (r < 0) late++; else { waves++; if (!r && bad++ < 5) printf("FAIL program %d, wave %d\n", p, t); } }
    const long keepR = reads, keepW = wrong, keepE = earlier;
    for (uint32_t k = 0; k < c->nop; k++) if (c->op[k].i.row->enc == E_FLAT_GLBL && c->rtFollow[k].a != RT_NO_REG) for (int h = 0; h < 2; h++) {
      const uint64_t bit = h ? 1ull << 32 : 1ull;
      if (!(c->rtFollow[k].src & bit)) { left[h]++; continue; }
      copies++;
      for (int t = 0; t < 12; t++) if (!run(c, &ray, 5u + (uint64_t)t * 7919u + (uint64_t)p, k, bit)) { noticed++; break; }
    }
    earlier = keepE;
    reads = keepR; wrong = keepW;

  }
  if (unknown) printf("FAIL unknown: %s\n", unknown);
  const int fail = top || numbers() || bad || unknown || refused || wrong || reads < 1000 || noticed < 2000 || noticed * 50 < copies || earlier < 1000 || left[1] < 1000 || asked >= loads;
  printf("%s test_rt_words: %d programs (%ld without a loop), %ld waves, %ld reads of a hit's node (%ld of an earlier hit), %ld by a plan without it; %ld of %ld loads ask one; not asked: the shown one %ld, the kept one %ld; taken out %ld, noticed %ld; too long %d\n",
         fail ? "FAIL" : "PASS", programs, without, waves, reads, earlier, wrong, asked, loads, left[0], left[1], copies, noticed, late);
  return fail;
}
