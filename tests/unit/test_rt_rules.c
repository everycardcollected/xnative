// test_rt_rules.c: what the native ray text recognises by form, and each reason to leave a place as it is (CPU only).
//   rt.c rtLaneTest: when all lanes may test their hits at once (random programs, run both ways).
//   rt.c rtNearLimit: with which register the program refuses hits that are too near, so that the ray can start there. That such a ray loses nothing is checked by test_rt_native_gpu.
//   rt.c rtStateMask: which lane mask says that a lane goes on, in a 64-lane loop without a state register.
//   rt.c rtMaskAbove: which objects a comparison with the mask word lets through.
//   rt.c rtHitGuess: which word of a hit's node a read asks for. That a wrong guess can't change a value is checked on the GPU by test_rt_native_gpu.
#include "compile/gpuc.h"
#include "shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int fails, checks;
#define CHECK(x, ...) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

enum { VOP3 = 0xd4000000 };
static C *shader(uint32_t *code, int n, int split) {   // split: the read stands in a second block, the first dominates it
  C *c = calloc(1, sizeof *c);
  c->op = calloc((size_t)n, sizeof *c->op); c->block = calloc(2, sizeof *c->block);
  int k = 0;
  for (int w = 0; w < n && code[w]; k++) { if (!instDecode(code + w, (uint32_t)(n - w), &c->op[k].i)) { CHECK(0, "word %d %08x", w, code[w]); break; }
    const int e = c->op[k].i.row->enc; if (e == E_SOP1 || e == E_SOP2) regPut(&c->op[k].def, instField(&c->op[k].i, 16, 7));
    w += (int)c->op[k].i.words; }
  c->nop = (uint32_t)k; c->nblock = split ? 2 : 1;
  c->block[0] = (Block){.first = 0, .count = (uint32_t)(split ? k - 1 : k), .idom = 0};
  if (split) c->block[1] = (Block){.first = (uint32_t)(k - 1), .count = 1, .idom = 0};
  c->now = &c->op[k - 1];
  return c;
}
static void guess(const char *name, uint32_t *code, int n, unsigned sa, int off, unsigned words, int want, int wantTri, int wantWhy) {
  for (int split = 0; split < 2; split++) {
    C *c = shader(code, n, split);
    int tri = 0, why = -1;
    const int k = rtHitGuess(c, 1, sa, off, words, &tri, &why);
    CHECK(k == want && (!k || tri == wantTri) && (k || why == wantWhy), "%s: word %d, triangle %d, reason %d", name, k, tri, why);
    free(c->op); free(c->block); free(c);
  }
}
static void guesses(void) {
#define OR(d, imm, s) (0x1cu << 25 | (d) << 17 | (s) << 9 | (128u + (imm)))
#define ADD(d, imm, s) (0x25u << 25 | (d) << 17 | (s) << 9 | (128u + (imm)))
#define ORS(d, s, imm) (0x88000000u | (d) << 16 | 255u << 8 | (s)), (imm)
#define ADDS(d, s, v) (0x25u << 25 | (d) << 17 | (v) << 9 | (s))
#define MOV(d, src) (0x7e000200u | (d) << 17 | (src))
#define SHL64(d, by, s) (VOP3 | 0x2ffu << 16 | (d)), ((128u + (by)) | (256u + (s)) << 9)
#define END 0xbf800000u   /* s_nop, where the read stands */
#define G(name, sa, off, words, k, tri, why, ...) do { uint32_t x[] = {__VA_ARGS__, END, 0u}; guess(name, x, (int)(sizeof x / 4) - 1, sa, off, words, k, tri, why); } while (0)
  G("instance 0x34", R_NULL, 0, 1, 13, 0, 0, OR(1u, 0x34u, 4u));
  G("instance 0x30, four words", R_NULL, 0, 4, 12, 0, 0, OR(1u, 0x30u, 4u));
  G("through moves and sums", R_NULL, 12, 1, 15, 0, 0, ADD(5u, 0x10u, 4u), MOV(6u, 256u + 5u), OR(1u, 0x20u, 6u));
  G("index by the read's offset", R_NULL, 0x70, 1, 28, 0, 0, MOV(1u, 256u + 9u));
  G("triangle", R_NULL, 0, 1, 12, 1, 0, SHL64(4u, 8u, 2u), ADD(5u, 0x0u, 4u), OR(1u, 0x30u, 5u));
  G("a base from a scalar", R_NULL, 0, 1, 15, 0, 0, MOV(2u, 6u), MOV(3u, 256u + 2u), SHL64(4u, 8u, 3u), OR(1u, 0x3cu, 4u));
  G("a word worked out, base from a scalar", R_NULL, 0, 1, 0, 0, RT_HIT_WORD, MOV(2u, 6u), SHL64(4u, 8u, 2u), 0x25u << 25 | 1u << 17 | 4u << 9 | (256u + 7u));
  G("index in the lane's own offset", R_NULL, 0, 1, 28, 0, 0, 0x1cu << 25 | 5u << 17 | 4u << 9 | 255u, 0x70u, 0x25u << 25 | 1u << 17 | 7u << 9 | (256u + 5u));
  G("another number in the lane's offset", R_NULL, 0, 1, 0, 0, RT_HIT_WORD, 0x1cu << 25 | 5u << 17 | 4u << 9 | 255u, 0x74u, 0x25u << 25 | 1u << 17 | 7u << 9 | (256u + 5u));
  G("shift by another number", R_NULL, 0, 1, 12, 0, 0, SHL64(4u, 6u, 2u), OR(1u, 0x30u, 4u));
  G("not a node's word", R_NULL, 0, 1, 0, 0, RT_HIT_WORD, OR(1u, 0x20u, 4u));
  G("past the node's end", R_NULL, 0, 2, 0, 0, RT_HIT_WORD, OR(1u, 0x3cu, 4u));
  G("index, two words", R_NULL, 0x70, 2, 0, 0, RT_HIT_WORD, MOV(1u, 256u + 9u));
  G("not a whole word", R_NULL, 2, 1, 0, 0, RT_HIT_WORD, OR(1u, 0x30u, 4u));
  G("scalar base with the index in it", R_NULL, 0, 1, 28, 0, 0, ORS(6u, 20u, 0x70u), ADDS(1u, 6u, 9u));
  G("scalar base with a word in it, then more", R_NULL, 4, 1, 13, 0, 0, ORS(6u, 20u, 0x30u), ADDS(5u, 6u, 9u), MOV(1u, 256u + 5u));
  G("scalar base that says nothing", R_NULL, 0, 1, 0, 0, RT_HIT_WORD, ADDS(1u, 6u, 9u));
  G("scalar base written by a move", R_NULL, 0, 1, 0, 0, RT_HIT_WORD, 0xbe800300u | 6u << 16 | (128u + 0x30u), ADDS(1u, 6u, 9u));
  G("a triangle's word worked out", R_NULL, 0, 1, 16, 1, 0, SHL64(4u, 8u, 2u), 0x25u << 25 | 5u << 17 | 4u << 9 | (256u + 7u), MOV(1u, 256u + 5u));
  G("two words at a place worked out", R_NULL, 0, 2, 0, 0, RT_HIT_WORD, SHL64(4u, 8u, 2u), 0x25u << 25 | 1u << 17 | 4u << 9 | (256u + 7u));
  G("a place worked out, no triangle", R_NULL, 0, 1, 0, 0, RT_HIT_WORD, SHL64(4u, 6u, 2u), 0x25u << 25 | 1u << 17 | 4u << 9 | (256u + 7u));
  G("a scalar address", R_NULL, 0, 1, 0, 0, RT_HIT_BASE, MOV(1u, 5u));
  G("a scalar base", 8, 0, 1, 0, 0, RT_HIT_BASE, OR(1u, 0x30u, 4u));
}
// The test of a hit as the game writes it: distance v34 = word 0 / word 1 of the result v35..v38, refused if nearer than v7, facing away (s1) or not nearer than v8; state v29, kept triangle v14.
#define V(r) (256u + (r))
#define VOP1(op, d, s) (0x7e000000u | (d) << 17 | (op) << 9 | (s))
#define VOP2(op, d, s0, s1) ((op) << 25 | (d) << 17 | (s1) << 9 | (s0))
#define VOPC(op, s0, s1) (0x7c000000u | (op) << 17 | (s1) << 9 | (s0))
#define V3(op, d, s0, s1, s2) (VOP3 | (op) << 16 | (d)), ((s0) | (s1) << 9 | (s2) << 18)
#define OR32(d, a, b) (0x88000000u | (d) << 16 | (b) << 8 | (a))
#define AND32(d, a, b) (0x87000000u | (d) << 16 | (b) << 8 | (a))
#define SMOV(d, s) (0xbe800300u | (d) << 16 | (s))
#define RCP VOP1(42u, 29u, V(36u))
#define DIST VOP2(7u, 34u, V(29u), 35u)
#define NEAR V3(1u, 0u, V(34u), V(7u), 0u)
#define FAR VOPC(6u, V(34u), 8u)
#define JOIN OR32(0u, 0u, 1u), FAR, OR32(106u, 106u, 0u)
#define STATE V3(0x101u, 29u, 128u, 131u, 106u)
#define KEEP VOP2(1u, 14u, V(13u), 14u)
#define TMAX VOP2(1u, 8u, V(34u), 8u)
static unsigned nearLimit(const uint32_t *front, int nf, const uint32_t *code, int n, uint32_t later) {   // later: an instruction elsewhere in the loop
  C *c = calloc(1, sizeof *c);
  uint32_t all[96] = {0};
  int from[4], m = 0, k = 0;
  c->op = calloc(96, sizeof *c->op); c->block = calloc(3, sizeof *c->block); c->nblock = 3;
  const uint32_t *part[3] = {front, code, &later}; const int len[3] = {nf, n, 1};
  for (int b = 0; b < 3; b++) {
    from[b] = k; memcpy(all, part[b], (size_t)len[b] * 4);
    for (m = 0; m < len[b]; k++) {
      Op *o = &c->op[k];
      if (!instDecode(all + m, (uint32_t)(len[b] - m), &o->i)) { CHECK(0, "block %d word %d %08x", b, m, all[m]); break; }
      m += (int)o->i.words;
      const int e = o->i.row->enc, isCmp = !strncmp(o->i.row->name, "v_cmp", 5);
      const unsigned d = e == E_SOP1 || e == E_SOP2 ? instField(&o->i, 16, 7) : e == E_VOPC ? R_VCC : e == E_VOP3 && isCmp ? instField(&o->i, 0, 7) : R_COUNT;
      if (d < R_COUNT) regPut(&o->def, d);
      if (e == E_SOP2) regPut(&o->def, R_SCC);
    }
    c->block[b] = (Block){.first = (uint32_t)from[b], .count = (uint32_t)(k - from[b]), .nnext = 1, .next = {(b + 1) % 3}};
  }
  const uint8_t inLoop[3] = {1, 1, 1};
  uint64_t live[4] = {1ull << 14 | 1ull << 29 | 1ull << 31 | 1ull << 8 | 1ull << 20}, fresh[4] = {1ull << 29 | 1ull << 31};
  Regs liveS = {{0}}, freshS = {{0}};
  regPut(&liveS, 1u); regPut(&liveS, 5u); regPut(&freshS, R_VCC); regPut(&freshS, R_SCC);
  const unsigned v = rtNearLimit(c, inLoop, 0, 1, 2, 8u, 35u, 29u, live, &liveS, fresh, &freshS);
  free(c->op); free(c->block); free(c);
  return v;
}
static void nearLimits(void) {
  const uint32_t nop = END, front[] = {MOV(29u, 131u), SMOV(1u, 126u)};
#define NL(name, want, later, ...) do { const uint32_t x[] = {__VA_ARGS__}; const unsigned v = nearLimit(front, 2, x, (int)(sizeof x / 4), later); CHECK(v == (want), "%s: v%u", name, v); } while (0)
  NL("the game's test", 7u, nop, RCP, DIST, NEAR, JOIN, STATE, KEEP, TMAX);
  NL("limit > distance", 7u, nop, RCP, DIST, V3(4u, 0u, V(7u), V(34u), 0u), JOIN, STATE, KEEP, TMAX);
  NL("a register written anew for each hit", 7u, nop, RCP, DIST, NEAR, JOIN, STATE, MOV(31u, 128u), KEEP, TMAX);
  // each of these must be left alone
  NL("distance > limit", 256u, nop, RCP, DIST, V3(4u, 0u, V(34u), V(7u), 0u), JOIN, STATE, KEEP, TMAX);
  NL("limit changes in the loop", 256u, MOV(7u, 128u), RCP, DIST, NEAR, JOIN, STATE, KEEP, TMAX);
  NL("limit changes in the test", 256u, nop, RCP, DIST, NEAR, JOIN, STATE, KEEP, TMAX, MOV(7u, 128u));
  NL("and instead of or", 256u, nop, RCP, DIST, NEAR, AND32(0u, 0u, 1u), FAR, OR32(106u, 106u, 0u), STATE, KEEP, TMAX);
  NL("the mask is written over", 256u, nop, RCP, DIST, NEAR, SMOV(0u, 5u), JOIN, STATE, KEEP, TMAX);
  NL("state 0", 256u, nop, RCP, DIST, NEAR, JOIN, V3(0x101u, 29u, 131u, 128u, 106u), KEEP, TMAX);
  NL("no state", 256u, nop, RCP, DIST, NEAR, JOIN, KEEP, TMAX);
  NL("another triangle kept", 256u, nop, RCP, DIST, NEAR, JOIN, STATE, VOP2(1u, 14u, V(14u), 13u), TMAX);
  NL("a needed register written", 256u, nop, RCP, DIST, NEAR, JOIN, STATE, KEEP, TMAX, MOV(20u, 128u));
  NL("a needed scalar written", 256u, nop, RCP, DIST, NEAR, JOIN, STATE, KEEP, TMAX, SMOV(5u, 128u));
  NL("the farthest distance shrinks", 256u, nop, RCP, DIST, NEAR, JOIN, STATE, KEEP, TMAX, MOV(8u, V(34u)));
  NL("not the distance", 256u, nop, RCP, VOP2(7u, 34u, V(29u), 37u), NEAR, JOIN, STATE, KEEP, TMAX);
  NL("1 / another word", 256u, nop, VOP1(42u, 29u, V(37u)), DIST, NEAR, JOIN, STATE, KEEP, TMAX);
  NL("the distance is changed", 256u, nop, RCP, DIST, VOP2(3u, 34u, V(20u), 34u), NEAR, JOIN, STATE, KEEP, TMAX);
  NL("-limit", 256u, nop, RCP, DIST, (VOP3 | 1u << 16), (V(34u) | V(7u) << 9 | 1u << 30), JOIN, STATE, KEEP, TMAX);
  NL("the lane mask changes", 256u, nop, RCP, DIST, NEAR, JOIN, STATE, KEEP, TMAX, SMOV(126u, 0u));
  NL("a memory read", 256u, nop, RCP, DIST, NEAR, JOIN, STATE, KEEP, TMAX, 0xdc308000u, 0x1f7d0002u);
  { const uint32_t bad[] = {MOV(29u, 131u), MOV(20u, 128u)}, x[] = {RCP, DIST, NEAR, JOIN, STATE, KEEP, TMAX}; CHECK(nearLimit(bad, 2, x, (int)(sizeof x / 4), nop) == 256u, "a needed register written before the test"); }
}
// rtLaneTest: may every lane test its own hit at once instead of one object after the other? Random tests of a hit (six blocks, two of them skipped if no lane needs them) are run both ways
// by the small machine below, 8 lanes and up to 4 objects. Whatever rtLaneTest accepts must leave the same vector registers. Of what it refuses many differ, which shows that the machine sees faults.
enum { LN = 8, NV = 6 };
enum { M_SMOV, M_SAND, M_SOR, M_SANDN2, M_SAVE, M_SADD, M_SCMP, M_SEL, M_VMOV, M_VADD, M_VCMP, M_VCMPX, M_VCND, M_FIRST, M_BRANCH, M_COUNT };
typedef struct { int op; unsigned d, a, b; } Mini;    // a, b: 0..127 a scalar, 128..136 the numbers 0..8, 256.. a vector register
static const char *const MINI[M_COUNT] = {"s_mov_b32", "s_and_b32", "s_or_b32", "s_andn2_b32", "s_and_saveexec_b32", "s_add_u32", "s_cmp_lg_u32", "s_cselect_b32", "v_mov_b32", "v_add_nc_u32",
                                          "v_cmp_ne_u32", "v_cmpx_ne_u32", "v_cndmask_b32", "v_readfirstlane_b32", "s_cbranch_execz"};
static uint32_t miniWord(const Mini *m) {
  switch (m->op) {
  case M_SMOV: return SMOV(m->d, m->a);
  case M_SAND: return AND32(m->d, m->a, m->b);
  case M_SOR: return OR32(m->d, m->a, m->b);
  case M_SANDN2: return 0x8a000000u | m->d << 16 | m->b << 8 | m->a;
  case M_SAVE: return 0xbe803c00u | m->d << 16 | m->a;
  case M_SADD: return 0x80000000u | m->d << 16 | m->b << 8 | m->a;
  case M_SCMP: return 0xbf070000u | m->b << 8 | m->a;
  case M_SEL: return 0x85000000u | m->d << 16 | m->b << 8 | m->a;
  case M_VMOV: return MOV(m->d, m->a);
  case M_VADD: return VOP2(0x25u, m->d, m->a, m->b - 256u);
  case M_VCMP: return VOPC(0xc5u, m->a, m->b - 256u);
  case M_VCMPX: return VOPC(0xd5u, m->a, m->b - 256u);
  case M_VCND: return VOP2(1u, m->d, m->a, m->b - 256u);
  case M_FIRST: return VOP1(2u, m->d, m->a);
  default: return 0xbf880001u;
  }
}
typedef struct { Mini m[6][16]; int n[6]; } Prog;      // 0 check, 1 body, 2 skipped, 3 join, 4 skipped, 5 join and end
static const int NEXT[6][2] = {{-1, 1}, {3, 2}, {3, -1}, {5, 4}, {5, -1}, {-1, -1}}, IDOM[7] = {0, 0, 1, 1, 3, 3, 0};
static int accepted(const Prog *p) {
  C *c = calloc(1, sizeof *c);
  gpuProgram *g = calloc(1, sizeof *g);
  int order[7] = {0, 1, 2, 3, 4, 5, 6}, k = 0;
  g->stage = GPU_COMPUTE; c->p = g; c->op = calloc(80, sizeof *c->op); c->block = calloc(7, sizeof *c->block); c->nblock = c->norder = 7; c->order = order;
  for (int b = 0; b < 7; b++) {
    Block *q = &c->block[b];
    q->first = (uint32_t)k; q->idom = IDOM[b]; q->rpo = b;
    for (int j = 0; b < 6 && j < p->n[b]; j++, k++) {
      const Mini *m = &p->m[b][j];
      const uint32_t w[2] = {miniWord(m), 0};
      Op *o = &c->op[k];
      if (!instDecode(w, 2, &o->i) || strcmp(o->i.row->name, MINI[m->op])) { CHECK(0, "%s decodes as %s", MINI[m->op], o->i.row ? o->i.row->name : "nothing"); break; }
      const int vec = m->op >= M_VMOV && m->op <= M_FIRST;
      if (m->op != M_BRANCH) { if (m->a < 128u) regPut(&o->use, m->a); if ((m->op == M_SAND || m->op == M_SOR || m->op == M_SANDN2 || m->op == M_SADD || m->op == M_SCMP || m->op == M_SEL) && m->b < 128u) regPut(&o->use, m->b); }
      if (vec || m->op == M_SAVE || m->op == M_BRANCH) regPut(&o->use, R_EXEC);
      if (m->op == M_VCND) regPut(&o->use, R_VCC);
      if (m->op == M_SEL) regPut(&o->use, R_SCC);
      if (m->op <= M_SADD || m->op == M_SEL || m->op == M_FIRST) regPut(&o->def, m->d);
      if (m->op == M_VCMP) regPut(&o->def, R_VCC);
      if (m->op == M_VCMPX || m->op == M_SAVE) regPut(&o->def, R_EXEC);
      if (m->op >= M_SAND && m->op <= M_SCMP) regPut(&o->def, R_SCC);
    }
    q->count = (uint32_t)k - q->first;
    if (b < 6) for (int e = 0; e < 2; e++) { const int nx = b == 0 && e == 0 ? 6 : b == 5 ? (e == 0 ? 6 : -1) : NEXT[b][e]; if (nx >= 0) q->next[q->nnext++] = nx; }
  }
  Regs own = {{0}};
  regPut(&own, 2u);
  regPut(&c->block[0].in, 2u); regPut(&c->block[0].in, 7u); regPut(&c->block[6].in, 1u);
  for (unsigned r = 0; r < R_COUNT; r++) c->block[0].kind[r] = KIND_N;
  const int ok = rtLaneTest(c, 0, 6, &own);
  free(c->op); free(c->block); free(g); free(c);
  return ok;
}
// One way through the test. together: all lanes at once, each with its own scalars; else the lanes of one object, as on the console. Sets of lanes are numbers whose bit is the lane's own.
static void run(const Prog *p, uint32_t v[NV][LN], const uint32_t object[LN], uint32_t lanes) {
  uint32_t s[LN][R_COUNT] = {{0}};
  uint8_t set[R_COUNT] = {0};
  for (int l = 0; l < LN; l++) { s[l][2] = object[l] * 3u; s[l][7] = 5u; s[l][R_EXEC] = lanes; }
  if (!lanes) return;
  if (__builtin_popcount(lanes) && lanes) for (int l = 0; l < LN; l++) if (!(lanes >> l & 1u)) s[l][2] = object[__builtin_ctz(lanes)] * 3u;
  set[R_EXEC] = 1;
  for (int b = 0; b < 6;) {
    int to = b + 1;
    for (int j = 0; j < p->n[b]; j++) {
      const Mini *m = &p->m[b][j];
      const uint32_t exec = s[0][R_EXEC];
      uint32_t A[LN], B[LN], R[LN] = {0}, carry[LN] = {0};
      for (int l = 0; l < LN; l++) {
        A[l] = m->a >= 256u ? v[m->a - 256u][l] : m->a >= 128u ? m->a - 128u : s[l][m->a];
        B[l] = m->b >= 256u ? v[m->b - 256u][l] : m->b >= 128u ? m->b - 128u : s[l][m->b];
      }
      if (m->op == M_BRANCH) { if (!exec) to = b == 0 ? 6 : NEXT[b][0]; continue; }
      if (m->op >= M_VMOV) {
        uint32_t bits = 0;
        const int first = exec ? __builtin_ctz(exec) : 0;
        for (int l = 0; l < LN; l++) {
          const int on = exec >> l & 1u;
          if (m->op == M_VCMP || m->op == M_VCMPX) bits |= (uint32_t)(on && A[l] != B[l]) << l;
          if (m->op == M_FIRST) R[l] = lanes == 0xffu ? A[l] : A[first];   // together: the lane's own
        }
        if (m->op == M_VCMP || m->op == M_VCMPX) { const unsigned d = m->op == M_VCMP ? R_VCC : R_EXEC; for (int l = 0; l < LN; l++) s[l][d] = bits; set[d] = 1; }
        else if (m->op == M_FIRST) { for (int l = 0; l < LN; l++) s[l][m->d] = R[l]; set[m->d] = 0; }
        else for (int l = 0; l < LN; l++) if (exec >> l & 1u) v[m->d][l] = m->op == M_VMOV ? A[l] : m->op == M_VADD ? A[l] + B[l] : s[l][R_VCC] >> l & 1u ? B[l] : A[l];
        continue;
      }
      if (m->op == M_SCMP) { for (int l = 0; l < LN; l++) s[l][R_SCC] = A[l] != B[l]; continue; }
      for (int l = 0; l < LN; l++) {
        R[l] = m->op == M_SMOV ? A[l] : m->op == M_SAND ? A[l] & B[l] : m->op == M_SOR ? A[l] | B[l] : m->op == M_SANDN2 ? A[l] & ~B[l] : m->op == M_SAVE ? A[l] & exec : m->op == M_SADD ? A[l] + B[l] : s[l][R_SCC] ? A[l] : B[l];
        carry[l] = m->op == M_SADD ? R[l] < A[l] : R[l] != 0u;
      }
      const int isSet = m->op == M_SAVE || (m->a < 128u && set[m->a]) || (m->op != M_SMOV && m->b < 128u && set[m->b]);
      const unsigned d = m->op == M_SAVE ? R_EXEC : m->d;
      if (m->op == M_SAVE) { for (int l = 0; l < LN; l++) s[l][m->d] = exec; set[m->d] = 1; }
      if (isSet || d == R_EXEC) { uint32_t bits = 0; for (int l = 0; l < LN; l++) bits |= (R[l] >> l & 1u) << l; for (int l = 0; l < LN; l++) R[l] = bits; }
      for (int l = 0; l < LN; l++) { s[l][d] = R[l]; if (m->op != M_SMOV && m->op != M_SEL) s[l][R_SCC] = carry[l]; }
      set[d] = (uint8_t)isSet;
    }
    b = to;
  }
}
static uint32_t seed = 1;
static uint32_t rnd(uint32_t n) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed % n; }
static int differs(const Prog *p) {
  for (int t = 0; t < 24; t++) {
    uint32_t start[NV][LN], a[NV][LN], b[NV][LN], object[LN];
    for (int l = 0; l < LN; l++) { object[l] = rnd(4); for (int k = 0; k < NV; k++) start[k][l] = rnd(6); }
    memcpy(a, start, sizeof a); memcpy(b, start, sizeof b);
    for (uint32_t o = 0; o < 4; o++) { uint32_t lanes = 0; for (int l = 0; l < LN; l++) lanes |= (uint32_t)(object[l] == o) << l; if (lanes == 0xffu) goto next; run(p, a, object, lanes); }
    run(p, b, object, 0xffu);
    if (memcmp(a, b, sizeof a)) return 1;
  next:;
  }
  return 0;
}
static Mini mini(int op, unsigned d, unsigned a, unsigned b) { return (Mini){op, d, a, b}; }
static unsigned anyS(void) { static const unsigned r[] = {0, 1, 2, 3, 4, 5, 6, 7, R_VCC, R_EXEC}; return r[rnd(10)]; }
static unsigned anyV(void) { return 256u + rnd(NV); }
static unsigned anyA(void) { return rnd(3) ? anyV() : rnd(2) ? anyS() : 128u + rnd(3); }
static Prog program(void) {   // the frame of a real test, with random work in every block; now and then a piece of the frame is changed too
  Prog p = {0};
  for (int b = 0; b < 6; b++) {
    Mini *m = p.m[b];
    int n = 0;
    if (b == 0) m[n++] = mini(M_SMOV, 1, R_EXEC, 0);
    const int early = b == 3 && !rnd(6);   // a value of the object's made before the lane mask gets wider, read after it
    if (early) m[n++] = mini(M_VMOV, 5, 2, 0);
    if (b == 3) m[n++] = mini(M_SMOV, R_EXEC, rnd(12) ? 0u : anyS(), 0);
    if (early) { m[n++] = mini(M_FIRST, 6, 261, 0); m[n++] = mini(M_VMOV, 4, 6, 0); }
    if (b == 5) m[n++] = rnd(3) ? mini(M_SMOV, R_EXEC, 3, 0) : mini(M_SANDN2, R_EXEC, rnd(12) ? 3u : anyS(), R_EXEC);
    for (int k = (int)rnd(4); k-- > 0;) {
      const uint32_t w = rnd(16);
      const unsigned d = rnd(5) ? 4u + rnd(3) : rnd(4) ? R_VCC : anyS();
      m[n++] = w < 1 ? mini(M_SMOV, d, anyS(), 0) : w < 2 ? mini(M_SAND, d, anyS(), anyS()) : w < 3 ? mini(rnd(2) ? M_SOR : M_SANDN2, d, anyS(), anyS()) : w < 5 ? mini(M_SADD, d, rnd(2) ? 2u : anyS(), 128u + rnd(4))
             : w < 6 ? mini(M_SCMP, 0, anyS(), 128u + rnd(4)) : w < 7 ? mini(M_SEL, d, anyS(), rnd(2) ? 128u : anyS()) : w < 9 ? mini(M_VMOV, rnd(NV), anyA(), 0) : w < 11 ? mini(M_VADD, rnd(NV), anyA(), anyV())
             : w < 12 ? mini(M_VCMP, 0, anyA(), anyV()) : w < 13 ? mini(M_VCND, rnd(NV), anyA(), anyV()) : w < 14 ? mini(M_VCMPX, 0, anyA(), anyV()) : mini(M_FIRST, 4u + rnd(3), anyV(), 0);
      if (m[n - 1].op == M_FIRST && n < 5 && rnd(4)) { m[n] = m[n - 1]; m[n - 1] = mini(M_VMOV, m[n].a - 256u, rnd(3) ? 2u : anyA(), 0); n++; }   // mostly of a value of the object's
    }
    if (b == 0) m[n++] = mini(M_VCMPX, 0, 128u + rnd(3), anyV());
    if (b == 1) { m[n++] = mini(M_VCMP, 0, anyA(), anyV()); m[n++] = mini(M_SAVE, 0, R_VCC, 0); }
    if (b == 3) { m[n++] = mini(M_SMOV, 3, R_EXEC, 0); m[n++] = mini(M_VCMPX, 0, anyA(), anyV()); }
    if (b == 0 || b == 1 || b == 3) m[n++] = mini(M_BRANCH, 0, 0, 0);
    p.n[b] = n;
  }
  return p;
}
static void laneTests(void) {
  long yes = 0, first = 0, wrong = 0, no = 0, seen = 0;
  for (int k = 0; k < 700000; k++) {
    const Prog p = program();
    const int ok = accepted(&p), bad = (ok || k < 40000) && differs(&p);
    if (ok) { yes++; wrong += bad; for (int b = 0; b < 6; b++) for (int j = 0; j < p.n[b]; j++) if (p.m[b][j].op == M_FIRST) { first++; b = 6; break; } }
    else if (k < 40000) { no++; seen += bad; }
    if (ok && bad && wrong < 3) for (int b = 0; b < 6; b++) for (int j = 0; j < p.n[b]; j++) printf("  B%d %s d%u a%u b%u\n", b, MINI[p.m[b][j].op], p.m[b][j].d, p.m[b][j].a, p.m[b][j].b);
  }
  printf("lane by lane: %ld programs accepted (%ld with a first-lane read), %ld of them wrong; of %ld refused ones %ld differ\n", yes, first, wrong, no, seen);
  CHECK(!wrong, "%ld accepted programs differ", wrong);
  CHECK(yes > 5000 && first > 1000 && seen > 2000, "too few cases");
}
// The 64-lane loop whose end asks a lane mask (CS_DeferredGather): block 0 the header, 1 the guard, 2 the node test, 3 the loop's end, 4 what follows. Each arm but the first changes one thing.
static uint32_t sop1(int op, unsigned d, unsigned s) { return 0xbe800000u | d << 16 | (uint32_t)op << 8 | s; }
static uint32_t sop2(int op, unsigned d, unsigned a, unsigned b) { return 0x80000000u | (uint32_t)op << 23 | d << 16 | b << 8 | a; }
static int opOf(const char *name, int enc) {   // the number of an instruction, asked of the decoder
  for (int op = 0; op < (enc == E_SOPP ? 128 : enc == E_SOP2 ? 96 : 256); op++) {
    const uint32_t w[2] = {enc == E_SOP1 ? sop1(op, 0u, 0u) : enc == E_SOP2 ? sop2(op, 0u, 0u, 0u) : 0xbf800000u | (uint32_t)op << 16, 0u};
    Inst i;
    if (instDecode(w, 2u, &i) && (int)i.row->enc == enc && !strcmp(i.row->name, name)) return op;
  }
  CHECK(0, "no %s", name);
  return 0;
}
static unsigned stateMask(uint32_t guard0, const uint32_t node, const uint32_t *tail, int n, int wide) {
  C *c = calloc(1, sizeof *c);
  c->op = calloc(32, sizeof *c->op); c->block = calloc(5, sizeof *c->block); c->nblock = 5; c->wave64 = wide;
  const uint32_t nop = END, guard[2] = {guard0, 0xbf800000u | (uint32_t)opOf("s_cbranch_execz", E_SOPP) << 16};
  const uint32_t *part[5] = {&nop, guard, &node, tail, &nop};
  const int len[5] = {1, 2, 1, n, 1}, idom[5] = {0, 0, 1, 1, 3};
  int k = 0;
  for (int b = 0; b < 5; b++) {
    c->block[b] = (Block){.first = (uint32_t)k, .count = (uint32_t)len[b], .idom = idom[b]};
    for (int m = 0; m < len[b]; m++, k++) {
      Op *o = &c->op[k];
      if (!instDecode(part[b] + m, 1u, &o->i)) { CHECK(0, "block %d word %d", b, m); break; }
      const int e = o->i.row->enc;
      if (e == E_SOP1 || e == E_SOP2) { const unsigned d = instField(&o->i, 16, 7); regPut(&o->def, d); if (strstr(o->i.row->name, "b64")) regPut(&o->def, d + 1u); if (strstr(o->i.row->name, "saveexec")) { regPut(&o->def, R_EXEC); regPut(&o->def, R_EXEC + 1); } }
    }
  }
  const uint8_t inLoop[5] = {1, 1, 1, 1, 0};
  const unsigned m = rtStateMask(c, inLoop, 1, 3, 38u);
  free(c->op); free(c->block); free(c);
  return m;
}
static void stateMasks(void) {
  const int mov = opOf("s_mov_b64", E_SOP1), mov32 = opOf("s_mov_b32", E_SOP1), save = opOf("s_and_saveexec_b64", E_SOP1), orsave = opOf("s_or_saveexec_b64", E_SOP1), xor = opOf("s_xor_b64", E_SOP2), andn = opOf("s_andn2_b64", E_SOP2),
            and = opOf("s_and_b64", E_SOP2);
  const uint32_t nop = END, again = 0xbf800000u | (uint32_t)opOf("s_cbranch_scc1", E_SOPP) << 16, none = 0xbf800000u | (uint32_t)opOf("s_cbranch_scc0", E_SOPP) << 16;
  const uint32_t guard = sop1(save, 38u, 106u), back = sop1(mov, 126u, 38u), inv = sop2(xor, 0u, 106u, 193u), take = sop1(save, 0u, 0u), drop = sop2(andn, 36u, 36u, 126u);
#define SM(name, want, g, node, ...) do { const uint32_t x[] = {__VA_ARGS__}; const unsigned v = stateMask(g, node, x, (int)(sizeof x / 4), 1); CHECK(v == (want), "%s: s%u", name, v); } while (0)
  SM("the game's loop", 106u, guard, nop, back, inv, take, nop, drop, again);
  SM("without the nop", 106u, guard, nop, back, inv, take, drop, again);
  // each of these must be left alone
  SM("the node test writes the mask", R_COUNT, guard, sop1(mov, 106u, 2u), back, inv, take, drop, again);
  SM("it writes the lower half", R_COUNT, guard, sop1(mov32, 106u, 2u), back, inv, take, drop, again);
  SM("it writes the upper half", R_COUNT, guard, sop1(mov32, 107u, 2u), back, inv, take, drop, again);
  SM("the end writes the mask", R_COUNT, guard, nop, back, sop2(xor, 106u, 106u, 193u), sop1(save, 0u, 106u), drop, again);
  SM("the end asks another mask", R_COUNT, guard, nop, back, sop2(xor, 0u, 104u, 193u), take, drop, again);
  SM("the mask itself, not its opposite", R_COUNT, guard, nop, back, sop2(xor, 0u, 106u, 128u), take, drop, again);
  SM("and instead of xor", R_COUNT, guard, nop, back, sop2(and, 0u, 106u, 193u), take, drop, again);
  SM("other lanes come back", R_COUNT, guard, nop, sop1(mov, 126u, 40u), inv, take, drop, again);
  SM("the lanes are not put back", R_COUNT, guard, nop, inv, take, drop, again);
  SM("lanes are added, not taken", R_COUNT, guard, nop, back, inv, sop1(orsave, 0u, 0u), drop, again);
  SM("other lanes leave", R_COUNT, guard, nop, back, inv, take, sop2(andn, 36u, 36u, 40u), again);
  SM("nobody leaves", R_COUNT, guard, nop, back, inv, take, nop, again);
  SM("goes on when none is left", R_COUNT, guard, nop, back, inv, take, drop, none);
  SM("something more at the end", R_COUNT, guard, nop, back, inv, take, drop, sop1(mov, 40u, 42u), again);
  SM("the guard keeps the lanes elsewhere", R_COUNT, sop1(save, 40u, 106u), nop, back, inv, take, drop, again);
  SM("the guard adds lanes", R_COUNT, sop1(orsave, 38u, 106u), nop, back, inv, take, drop, again);
  const uint32_t x[] = {back, inv, take, drop, again};
  CHECK(stateMask(guard, nop, x, 5, 0) == R_COUNT, "32 lanes");
}
// "limit < word" against "an object bit of the mask is set", for every top byte and the ends of the rest.
static void maskAbove(void) {
  int some = 0;
  for (uint32_t top = 0; top < 256u; top++) for (uint32_t low = 0; low < 3u; low++) {
    const uint32_t limit = top << 24 | (low == 0u ? 0u : low == 1u ? 0xfffffeu : 0xffffffu), mask = rtMaskAbove(limit);
    int same = 1;
    for (uint32_t w = 0; w < 256u; w++) for (uint32_t k = 0; k < 2u; k++) if ((limit < (w << 24 | (k ? 0xffffffu : 0u))) != ((w & mask) != 0u)) same = 0;
    if (mask) { some++; CHECK(same, "limit %08x, mask %02x", limit, mask); }
  }
  CHECK(some == 8 && rtMaskAbove(0x3fffffffu) == 0xc0u && rtMaskAbove(0xffffffu) == 0xffu && !rtMaskAbove(0xffffffffu) && !rtMaskAbove(0u), "%d limits known", some);
}
int main(void) {
  stateMasks();
  maskAbove();
  laneTests();
  guesses();
  nearLimits();
  printf("%s test_rt_rules: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
  return fails != 0;
}
