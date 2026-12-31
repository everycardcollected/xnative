// SHADER_FORM_FIRST (gpuc2FirstLane, first2.c) on small programs put together at random: every wave of a dispatch is worked out lane by lane before and after. What a lane reads has to be the same, for each group size,
// a dispatch cut off at any place, and waves with no lane on. --neg leaves one check of the rule out at a time and has to notice. CPU only.
#include "v2.h"
#include "tables2.h"
#include "compile/gpuc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rs = 7u;
static uint32_t rnd(uint32_t n) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return (rs >> 4) % n; }
static gpuProgram P; static C ctx; static V2Func fn;
static int row(const char *n) { for (int i = 0; v2ScalarRows[i].name; i++) if (!strcmp(v2ScalarRows[i].name, n)) return i; abort(); }
static V2Val ins(V2Kind k, V2Type t, unsigned a0, unsigned a1, V2Val a, V2Val b, V2Val c, unsigned n, int uni) {
  V2Val x[3] = { a, b, c }; uint32_t id = v2EmitInst(&fn, 0u, UINT32_MAX, k, t, 0u, 0u, x, (uint8_t)n);
  fn.insts[id].aux0 = a0; fn.insts[id].aux1 = a1; fn.insts[id].uni = (uint8_t)uni; return fn.insts[id].dst;
}
#define V(k, t, ...) ins(k, t, __VA_ARGS__)
static V2Val both(V2Val a, V2Val b) { V2Val m = V(V2_OP_BOOL_AND, V2_T_BOOL, 0, 0, a, b, 0, 2, V2_UNI_DIV); fn.val_bdd[m] = bddAnd(&fn.bdd, fn.val_bdd[a], fn.val_bdd[b]); return m; }

// One wave: what each value is in each lane. in[]: what comes from outside, the same before and after.
typedef struct { uint64_t v[64][160]; } Wave;
static uint64_t outside(uint32_t seed, V2Val v, int lane) { uint32_t h = seed * 2654435761u ^ v * 40503u ^ (uint32_t)lane * 9176u; h ^= h >> 15; h *= 0x85ebca6bu; h ^= h >> 13; return h; }
static void place(unsigned i, unsigned p[3]) {
  const unsigned x = P.group[0], y = P.group[1];
  if (fn.uses_quads && x % 2u == 0u && y % 2u == 0u) { p[0] = (i / 4u % (x / 2u)) * 2u + (i & 1u); p[1] = (i / (x * 2u) % (y / 2u)) * 2u + ((i >> 1) & 1u); }
  else { p[0] = i % x; p[1] = i / x % y; }
  p[2] = i / (x * y);
}
static void walk(Wave *w, unsigned first, const unsigned size[3], uint32_t seed) {
  const int n = fn.wave64 ? 64 : 32; const V2Block *b = &fn.blocks[0];
  for (uint32_t k = 0; k < b->ninst; k++) {
    const V2Inst *in = &fn.insts[b->insts[k]]; if ((in->flags & V2_F_DEAD) || in->dst >= 160u) continue;
    const V2Val *a = &fn.args[in->arg_off]; uint64_t set = 0;
    if (in->kind == V2_OP_BALLOT || in->kind == V2_OP_READFIRSTLANE) for (int l = 0; l < n; l++) if (w->v[l][a[in->kind == V2_OP_BALLOT ? 0 : 1]]) set |= 1ull << l;
    for (int l = 0; l < n; l++) {
      uint64_t r = 0; unsigned p[3];
      switch (in->kind) {
        case V2_OP_NONHELPER: place(first + (unsigned)l, p); r = first + (unsigned)l < P.group[0] * P.group[1] * P.group[2] && p[0] < size[0] && p[1] < size[1] && p[2] < size[2]; break;
        case V2_OP_PARAM: r = outside(seed, in->dst, in->uni >= V2_UNI_WAVE ? 0 : l); if (in->type == V2_T_BOOL) r &= 1u; else if (in->aux1 == 9u) r %= (unsigned)n; break;
        case V2_OP_CONST: r = in->imm64; break;
        case V2_OP_COPY: r = w->v[l][a[0]]; break;
        case V2_OP_BOOL_AND: r = w->v[l][a[0]] && w->v[l][a[1]]; break;
        case V2_OP_PSEL: r = w->v[l][a[0]] ? w->v[l][a[1]] : w->v[l][a[2]]; break;
        case V2_OP_BALLOT: r = set; break;
        case V2_OP_SALU: r = w->v[l][a[0]] ? (uint32_t)__builtin_ctzll(w->v[l][a[0]]) : 0xffffffffu; break;
        case V2_OP_MBCNT: r = ((in->aux0 & 1u) ? (l > 32 ? (unsigned)l - 32u : 0u) : (unsigned)(l < 32 ? l : 32)) + w->v[l][a[1]]; break;
        case V2_OP_CMP: r = in->aux0 == V2_CMP_EQ ? (uint32_t)w->v[l][a[0]] == (uint32_t)w->v[l][a[1]] : (uint32_t)w->v[l][a[0]] != (uint32_t)w->v[l][a[1]]; break;
        case V2_OP_READFIRSTLANE: r = w->v[set ? __builtin_ctzll(set) : 0][a[0]]; break;
        default: abort();
      }
      w->v[l][in->dst] = r;
    }
  }
}

static unsigned changed, looked, wrong;
static void one(uint32_t seed) {
  static const unsigned sizes[][3] = { {8,8,1}, {16,16,1}, {64,1,1}, {32,1,1}, {4,4,4}, {24,1,1}, {40,2,1}, {12,8,1}, {5,13,1}, {1,1,1}, {16,8,2}, {128,1,1}, {96,1,1}, {2,48,1} };
  rs = seed * 7919u + 1u; const unsigned *g = sizes[rnd(14)];
  memset(&P, 0, sizeof P); P.stage = GPU_COMPUTE; memcpy(P.group, g, sizeof P.group); memset(&ctx, 0, sizeof ctx); ctx.p = &P;
  v2FuncInit(&fn, &ctx); fn.wave64 = (int)rnd(4) != 0; fn.uses_quads = !rnd(4);
  fn.blocks = calloc(1, sizeof *fn.blocks); fn.nblock = 1; fn.blocks[0].reachable = 1; fn.blocks[0].idom = -1; fn.reducible = 1; fn.rpo = calloc(1, sizeof *fn.rpo); fn.nrpo = 1;
  const V2Val e = V(V2_OP_NONHELPER, V2_T_BOOL, 0, 0, 0, 0, 0, 0, V2_UNI_DIV); fn.val_bdd[e] = bddNewVar(&fn.bdd, BDD_VAR_NONHELP, e);
  const V2Val vp = V(V2_OP_PARAM, V2_T_U32, 0, 0, 0, 0, 0, 0, V2_UNI_DIV), sp = V(V2_OP_PARAM, V2_T_U32, 0, 9, 0, 0, 0, 0, V2_UNI_WAVE), vl = V(V2_OP_PARAM, V2_T_U32, 0, 9, 0, 0, 0, 0, V2_UNI_DIV);
  const V2Val ub = V(V2_OP_PARAM, V2_T_BOOL, 0, 0, 0, 0, 0, 0, V2_UNI_WAVE), lb = V(V2_OP_PARAM, V2_T_BOOL, 0, 0, 0, 0, 0, 0, V2_UNI_DIV);
  fn.val_bdd[ub] = bddNewVar(&fn.bdd, BDD_VAR_UNIFORM, ub); fn.val_bdd[lb] = bddNewVar(&fn.bdd, BDD_VAR_LANE, lb);
  const V2Val zero = v2ConstU32(&fn, 0, 0u), ones = v2ConstU32(&fn, 0, 0xffffffffu);
  V2Val sets[8] = { e, both(e, ub), both(e, lb), 0 }; int ns = 3; sets[ns++] = both(sets[1], lb); sets[ns++] = both(ub, sets[1]); sets[ns++] = lb;
  V2Val reads[8], rm[8]; int nr = 0;
  for (int k = 0; k < 4; k++) {
    const V2Val s = sets[rnd(3) ? rnd(2) : rnd((uint32_t)ns)], t = rnd(3) ? s : sets[rnd((uint32_t)ns)], q = rnd(4) ? s : sets[rnd((uint32_t)ns)];   // counted, looked at, where the number is right
    V2Val m = s;
    if (rnd(3)) {
      V2Val n = V(V2_OP_MBCNT, V2_T_U32, 2, 0, ones, rnd(8) ? zero : sp, 0, 2, V2_UNI_DIV);
      if (rnd(2)) n = V(V2_OP_PSEL, V2_T_U32, 0, 0, q, n, vl, 3, V2_UNI_DIV);
      if (fn.wave64 ? rnd(8) != 0u : !rnd(8)) n = V(V2_OP_MBCNT, V2_T_U32, 3, 0, ones, n, 0, 2, V2_UNI_DIV);
      if (!rnd(8)) n = vl;
      V2Val f = rnd(4) ? V(V2_OP_SALU, V2_T_U32, (unsigned)row(fn.wave64 ? "s_ff1_i32_b64" : "s_ff1_i32_b32"), 0, V(V2_OP_BALLOT, V2_T_U64, 0, 0, s, 0, 0, 1, V2_UNI_WAVE), 0, 0, 1, V2_UNI_WAVE) : rnd(3) ? sp : vl;
      const int turn = (int)rnd(2);
      const V2Val c = V(V2_OP_CMP, V2_T_BOOL, rnd(10) ? V2_CMP_EQ : V2_CMP_NE, 0xc3000u | (rnd(2) ? 'i' : 'u'), turn ? n : f, turn ? f : n, 0, 2, V2_UNI_DIV);
      fn.val_bdd[c] = bddNewVar(&fn.bdd, BDD_VAR_LANE, c); m = rnd(2) ? both(t, c) : both(c, t);
      if (!rnd(6)) (void)both(lb, c);   // read a second time, by lanes of another set
    }
    rm[nr] = m; reads[nr++] = V(V2_OP_READFIRSTLANE, V2_T_U32, 0, 0, vp, m, 0, 2, V2_UNI_WAVE);
  }
  free(fn.val_demand); fn.val_demand = malloc((fn.nval + 1u) * sizeof *fn.val_demand); fn.nval_demand = fn.nval;
  for (uint32_t v = 0; v < fn.nval; v++) fn.val_demand[v] = BDD_TRUE;
  int only[8]; for (int k = 0; k < nr; k++) { only[k] = (int)rnd(2); fn.val_demand[reads[k]] = only[k] ? fn.val_bdd[rm[k]] : BDD_TRUE; }
  static Wave a[4], b; const unsigned lanes = fn.wave64 ? 64u : 32u, all = g[0] * g[1] * g[2], nw = (all + lanes - 1u) / lanes < 4u ? (all + lanes - 1u) / lanes : 4u;
  const V2Val nv = fn.nval; if (nv >= 150u) abort();
  unsigned size[4][3]; for (int d = 0; d < 4; d++) for (int k = 0; k < 3; k++) size[d][k] = rnd(3) ? g[k] : rnd(g[k] + 1u);
  V2Func before = fn; (void)before;
  static uint64_t was[4][4][64][8], mask[4][4][64][8], bools[4][4][64][160];
  for (int d = 0; d < 4; d++) for (unsigned w = 0; w < nw; w++) {
    walk(&a[w], w * lanes, size[d], seed + (uint32_t)d);
    for (unsigned l = 0; l < lanes; l++) { for (int k = 0; k < nr; k++) { was[d][w][l][k] = a[w].v[l][reads[k]]; mask[d][w][l][k] = a[w].v[l][rm[k]]; } memcpy(bools[d][w][l], a[w].v[l], nv * 8u); }
  }
  const unsigned n = gpuc2FirstLane(&fn); changed += n;
  if (n) for (int d = 0; d < 4; d++) for (unsigned w = 0; w < nw; w++) {
    walk(&b, w * lanes, size[d], seed + (uint32_t)d);
    for (unsigned l = 0; l < lanes; l++) {
      for (int k = 0; k < nr; k++) if (!only[k] || mask[d][w][l][k]) { looked++; wrong += b.v[l][reads[k]] != was[d][w][l][k]; }
      for (V2Val v = 0; v < nv; v++) if (fn.insts[fn.def_inst[v]].kind == V2_OP_BOOL_AND) { looked++; wrong += b.v[l][v] != bools[d][w][l][v]; }   // every set of lanes, read by whomever
    }
  }
  v2FuncFree(&fn);
}

int main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); int bad = 0;
  for (v2FirstPlant = 0; v2FirstPlant <= (neg ? 5 : 0); v2FirstPlant++) {
    changed = looked = wrong = 0;
    for (uint32_t s = 1; s <= 20000u; s++) one(s);
    const int ok = v2FirstPlant ? wrong > 0u : !wrong && changed > 5000u; bad += !ok;
    printf("%s: 20000 programs, %u places changed, %u values compared, %u wrong%s\n", ok ? "PASS" : "FAIL", changed, looked, wrong, v2FirstPlant ? ", a check left out" : "");
  }
  return bad != 0;
}
