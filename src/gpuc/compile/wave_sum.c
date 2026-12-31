// wave_sum.c: a sum over the wave that the program works out by swapping lanes (native ray text only).
// A console program has no instruction for "add this up over all lanes": it switches all lanes on, takes 0 where a lane was off, and adds neighbours, pairs of neighbours and so on, with v_mov or
// v_add over DPP and v_permlane, 32 bits or 64 with the carry; then it reads one lane. Here those instructions are followed lane by lane: which lanes' numbers each lane's register is the sum of.
// Where a lane that is read holds every lane's exactly once, the result is the wave's sum, in whatever order it was added up, and Metal's own sum (or a count of bits for a constant) says it.
#include "gpuc.h"

static void vmPut(uint64_t m[4], unsigned v) { m[v >> 6 & 3u] |= 1ull << (v & 63u); }
static int vmHas(const uint64_t m[4], unsigned v) { return v < 256u && m[v >> 6] >> (v & 63u) & 1u; }

typedef struct { uint8_t known, half; int16_t reg, pair; uint32_t of[32]; } Sum;   // half 1: the high half, with the carries of pair's low half; reg -1: nothing yet, all lanes 0
static int constOf(const Inst *i, unsigned code, uint32_t *v) {
  if (code >= 128u && code <= 192u) *v = code - 128u; else if (code >= 193u && code <= 208u) *v = 192u - code; else if (code == 255u) *v = i->literal; else return 0;
  return 1;
}
// a + b, or 0 when some lane's number would be in it twice.
static int added(Sum *r, const Sum *a, const Sum *b) {
  if (!a->known || !b->known) return 0;
  if (a->reg >= 0 && b->reg >= 0 && (a->reg != b->reg || a->half != b->half)) return 0;
  Sum s = a->reg >= 0 ? *a : *b;
  for (int l = 0; l < 32; l++) { if (a->of[l] & b->of[l]) return 0; s.of[l] = a->of[l] | b->of[l]; }
  *r = s;
  return 1;
}
static int lanesOf(const Inst *i, unsigned from[32]) {   // source 0 of a DPP instruction: which lane each lane takes
  const uint32_t w = i->word[1];
  if (i->form == FORM_DPP8) { for (unsigned l = 0; l < 32; l++) from[l] = (l & ~7u) | (w >> (8u + 3u * (l & 7u)) & 7u); return 1; }
  const unsigned k = w >> 8 & 511u;
  if (w >> 24 != 0xffu || (w >> 20 & 15u)) return 0;
  for (unsigned l = 0; l < 32; l++) {
    if (k < 0x100u) from[l] = (l & ~3u) | (k >> (2u * (l & 3u)) & 3u);
    else if (k == 0x140u) from[l] = l ^ 15u;
    else if (k == 0x141u) from[l] = l ^ 7u;
    else if (k > 0x120u && k < 0x130u) from[l] = (l & ~15u) | ((l - (k & 15u)) & 15u);
    else if (k >= 0x150u && k < 0x160u) from[l] = (l & ~15u) | (k & 15u);
    else if (k >= 0x160u && k < 0x170u) from[l] = l ^ (k & 15u);
    else return 0;
  }
  return 1;
}
// An instruction that takes its first source from other lanes, run with all lanes on: 1 when every lane gets a value, so none keeps the old one; use: the registers it reads.
int waveSwapWhole(const Inst *i, uint64_t use[4]) {
  const char *n = i->row->name;
  const int e = i->row->enc, perm = e == E_VOP3 && (!strcmp(n, "v_permlane16_b32") || !strcmp(n, "v_permlanex16_b32")), dpp = i->form == FORM_DPP8 || i->form == FORM_DPP16;
  unsigned from[32];
  if (!perm && !(dpp && ((e == E_VOP1 && !strcmp(n, "v_mov_b32")) || (e == E_VOP2 && !strcmp(n, "v_add_nc_u32"))) && lanesOf(i, from))) return 0;
  const unsigned a = perm ? instField(i, 32, 9) : 256u + (i->word[1] & 255u);
  memset(use, 0, 4 * sizeof *use);
  if (a >= 256u) vmPut(use, a - 256u);
  if (e == E_VOP2) vmPut(use, instField(i, 9, 8));
  return 1;
}
static void moved(Sum *r, const Sum *a, const unsigned from[32]) { Sum s = *a; for (int l = 0; l < 32; l++) s.of[l] = a->of[from[l]]; *r = s; }
static int deadMask(const C *c, int block, uint32_t at, unsigned r) {   // nobody reads mask r behind instruction at
  const Block *b = &c->block[block];
  for (uint32_t k = at + 1; k < b->first + b->count; k++) { if (regHas(&c->op[k].use, r)) return 0; if (regHas(&c->op[k].def, r)) return 1; }
  for (int s = 0; s < b->nnext; s++) if (regHas(&c->block[b->next[s]].in, r)) return 0;
  return 1;
}
// at: a s_or_saveexec_b32 of all lanes. 1: p says what the lanes read behind it are.
int waveSumPlan(const C *c, int block, uint32_t at, WaveSum *p) {
  const Block *b = &c->block[block];
  const Inst *i0 = &c->op[at].i;
  memset(p, 0, sizeof *p);
  if (c->wave64 || !c->opLiveV || strcmp(i0->row->name, "s_or_saveexec_b32") || instField(i0, 0, 8) != 193u) return 0;
  const unsigned M = instField(i0, 16, 7);
  if (M >= R_VCC) return 0;
  Sum *v = calloc(256, sizeof *v), cl = {0}, ch = {0};   // cl, ch: the two low halves whose carries the mask in `carry` holds
  if (!v) return 0;
  uint64_t wrote[4] = {0};
  uint8_t masks[R_COUNT] = {0};
  int carry = -1, ok = 1, lo = -1, hi = -1;
  uint32_t last = at, k = at + 1;
  for (; ok && k < b->first + b->count && p->n < WAVE_SUM_READS; k++) {
    const Inst *i = &c->op[k].i;
    const char *n = i->row->name;
    const int e = i->row->enc, v3 = e == E_VOP3, dpp = i->form == FORM_DPP8 || i->form == FORM_DPP16;
    if (e == E_SOPP && (!strcmp(n, "s_nop") || !strcmp(n, "s_waitcnt"))) continue;
    if ((e != E_VOP1 && e != E_VOP2 && !v3) || (i->form != FORM_PLAIN && !dpp)) break;
    const unsigned s0 = v3 ? instField(i, 32, 9) : dpp ? 256u + (i->word[1] & 255u) : instField(i, 0, 9), s1 = v3 ? instField(i, 41, 9) : 256u + instField(i, 9, 8), d = v3 ? instField(i, 0, 8) : instField(i, 17, 8);
    if (v3 && (instField(i, 59, 5) || instField(i, 15, 1))) break;   // negated, scaled or clamped
    unsigned from[32];
    if (dpp && !lanesOf(i, from)) break;
    Sum a = {0}, y = {0}, r = {0};
    if (s0 >= 256u) a = v[s0 - 256u]; else { uint32_t z; if (constOf(i, s0, &z) && !z) a = (Sum){.known = 1, .reg = -1, .pair = -1}; }
    if (s1 >= 256u) y = v[s1 - 256u]; else { uint32_t z; if (constOf(i, s1, &z) && !z) y = (Sum){.known = 1, .reg = -1, .pair = -1}; }
    if (dpp && a.known) moved(&a, &a, from);
    if (!strcmp(n, "v_readlane_b32")) {
      uint32_t lane;
      const unsigned to = d;
      if (s0 < 256u || !constOf(i, s1, &lane) || to >= R_VCC || to == M) { ok = p->n > 0; break; }
      const Sum *s = &v[s0 - 256u];
      if (!s->known || s->reg < 0 || s->of[lane & 31u] != ~0u) { ok = 0; break; }
      if (!s->half ? lo >= 0 && lo != s->reg : (hi >= 0 && hi != s->reg) || (lo >= 0 && lo != s->pair) || s->pair < 0) { ok = 0; break; }
      if (s->half) hi = s->reg, lo = s->pair; else lo = s->reg;
      p->read[p->n] = k; p->high[p->n++] = s->half;
      last = k;
      continue;
    }
    if (p->n && c->op[k].i.row->enc != E_SOPP) break;   // the sum is read; what follows is the program's again
    if (!strcmp(n, "v_mov_b32")) r = a;
    else if (!strcmp(n, "v_cndmask_b32") && !dpp) {
      if (v3 && instField(i, 8, 3)) break;
      if ((v3 ? instField(i, 50, 9) : R_VCC) != M || !a.known || a.reg >= 0 || s1 < 256u || vmHas(wrote, s1 - 256u)) { ok = 0; break; }
      r = (Sum){.known = 1, .reg = (int16_t)(s1 - 256u), .pair = -1};
      for (int l = 0; l < 32; l++) r.of[l] = 1u << l;
    } else if (!strcmp(n, "v_add_nc_u32")) {
      if ((v3 && instField(i, 8, 3)) || !added(&r, &a, &y) || r.half) { ok = 0; break; }
    } else if (!strcmp(n, "v_add_co_u32") && v3) {
      if (!added(&r, &a, &y) || r.half || r.reg < 0) { ok = 0; break; }
      cl = a; ch = y; carry = (int)instField(i, 8, 7);
      if (carry == (int)M || carry >= R_EXEC) { ok = 0; break; }
      masks[carry] = 1;
    } else if (!strcmp(n, "v_add_co_ci_u32")) {
      const unsigned in = v3 ? instField(i, 50, 9) : R_VCC, out = v3 ? instField(i, 8, 7) : R_VCC;
      int same = carry == (int)in && a.known && y.known && added(&r, &a, &y) && r.reg >= 0, x = 1, z = 1;
      const int lowReg = cl.reg >= 0 ? cl.reg : ch.reg;
      for (int l = 0; l < 32 && same; l++) { x &= a.of[l] == cl.of[l] && y.of[l] == ch.of[l]; z &= a.of[l] == ch.of[l] && y.of[l] == cl.of[l]; }
      for (int t = 0; t < 2 && same; t++) {   // each half made so far must carry the same low half's carries, or be one lane's number
        const Sum *s = t ? &y : &a;
        if (s->reg < 0) continue;
        if (s->half ? s->pair != lowReg : 0) same = 0;
        if (!s->half) for (int l = 0; l < 32; l++) if (s->of[l] & (s->of[l] - 1u)) same = 0;
      }
      if (!same || (!x && !z) || r.reg == lowReg || out == M || out >= R_EXEC) { ok = 0; break; }
      r.half = 1; r.pair = (int16_t)lowReg;
      masks[out] = 1; carry = -1;
    } else if (!strcmp(n, "v_permlane16_b32") || !strcmp(n, "v_permlanex16_b32")) {
      uint32_t lowSel, highSel;
      if (s0 < 256u || !constOf(i, s1, &lowSel) || !constOf(i, instField(i, 50, 9), &highSel) || instField(i, 8, 3) || !a.known) { ok = 0; break; }
      for (unsigned l = 0; l < 32; l++) from[l] = ((l & 16u) ^ (n[10] == 'x' ? 16u : 0u)) | ((l & 8u ? highSel : lowSel) >> (4u * (l & 7u)) & 15u);
      moved(&r, &a, from);
    } else break;
    if (!r.known) { ok = 0; break; }
    v[d] = r; vmPut(wrote, d);
    last = k;
  }
  // The numbers summed must still stand in their registers, what was written must be read by nobody but the reads above, the carries by nobody.
  ok = ok && p->n && last == p->read[p->n - 1] && lo >= 0 && !vmHas(wrote, (unsigned)lo) && (hi < 0 || !vmHas(wrote, (unsigned)hi));
  for (int w = 0; ok && w < 4; w++) if (wrote[w] & c->opLiveV[last][w]) ok = 0;
  for (unsigned r = 0; ok && r < R_COUNT; r++) if (masks[r] && !deadMask(c, block, last, r)) ok = 0;
  free(v);
  p->from = at + 1; p->to = last; p->mask = M; p->lo = lo; p->hi = hi;
  if (!ok) p->n = 0;
  return ok;
}
// Which constant register v holds in every lane that was on before instruction at: the last write to it in the block, by the same lanes.
static int constBefore(const C *c, int block, uint32_t at, int v, uint32_t *x) {
  const Block *b = &c->block[block];
  uint64_t use[4], def[4];
  for (uint32_t k = at; k-- > b->first;) {
    const Op *o = &c->op[k];
    if (regHas(&o->def, R_EXEC) || regHas(&o->def, R_EXEC + 1)) return 0;
    memset(use, 0, sizeof use); memset(def, 0, sizeof def);
    if (!rtVgprs(&o->i, use, def)) return 0;
    if (!vmHas(def, (unsigned)v)) continue;
    return o->i.form == FORM_PLAIN && o->i.row->enc == E_VOP1 && !strcmp(o->i.row->name, "v_mov_b32") && constOf(&o->i, instField(&o->i, 0, 9), x);
  }
  return 0;
}
// At each instruction of the text: 1 when a sum found before stands for it.
int waveSum(C *c) {
  if (!c->rtBranch || c->pass != PASS_TEXT || c->whole || c->dual) return 0;
  const uint32_t at = (uint32_t)(c->now - c->op);
  WaveSum *p = &c->waveSum;
  if (!p->n || at > p->to || at < p->from) {
    if (strcmp(c->now->i.row->name, "s_or_saveexec_b32")) return 0;
    if (waveSumPlan(c, c->cur, at, p)) p->label = 0;
    return 0;   // the switch itself is written as ever
  }
  if (!p->label) {
    uint32_t x = 0, y = 0;
    p->label = ++c->label;
    c->crossLane = 1;
    const char *m = rdM(c, p->mask);
    const int one = constBefore(c, c->cur, p->from - 1u, p->lo, &x) && (p->hi < 0 || constBefore(c, c->cur, p->from - 1u, p->hi, &y));
    if (one) emit(c, "ulong ws%d_ = ulong(popcount(BALLOT(%s))) * 0x%xul + (ulong(popcount(BALLOT(%s)) * 0x%xu) << 32);", p->label, m, x, m, y);
    else if (p->hi < 0) emit(c, "ulong ws%d_ = ulong(simd_sum(select(0u, %s, %s)));", p->label, vop(c, (unsigned)p->lo), m);
    else emit(c, "ulong ws%d_ = ulong(simd_sum(select(0u, %s & 0xffffu, %s))) + (ulong(simd_sum(select(0u, %s >> 16u, %s))) << 16) + (ulong(simd_sum(select(0u, %s, %s))) << 32);", p->label,
              vop(c, (unsigned)p->lo), m, vop(c, (unsigned)p->lo), m, vop(c, (unsigned)p->hi), m);
  }
  for (int k = 0; k < p->n; k++) if (p->read[k] == at) wrN(c, instField(&c->now->i, 0, 8), tmp(c, p->high[k] ? "uint(ws%d_ >> 32)" : "uint(ws%d_)", p->label));
  return 1;
}
