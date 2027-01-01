// Operations across lanes. A lane's number is its thread's number in the wave; a shuffle runs where every lane of the wave comes.
#include "gpuc.h"
static const char *one(C *c, unsigned code, const char *what) { (void)what; return src(c, code); }
static const char *firstLane(C *c) { // the number of EXEC's first lane, 0 when it has none
  if (c->wave64) { const char *a = rdN(c, R_EXEC), *b = rdN(c, R_EXEC + 1); return tmp(c, "g_first(%s, %s)", a, b); }
  return tmp(c, "g_first(%s, 0u)", rdN(c, R_EXEC));
}
static const char *shuffle(C *c, const char *v, const char *lane) {
  c->crossLane = 1;
  if (c->trackSync) c->curHasSync = 1;
  if (c->pass == PASS_TEXT && c->wave64 && !c->dual && !c->tg64) c->needDual = 1;
  return tmp(c, "SHUFFLE(%s, %s)", v, lane);
}
static void spill(C *c, unsigned v, unsigned lane) {
  if (c->pass != PASS_TEXT || c->spilled[v] >> lane & 1) return;
  c->spilled[v] |= 1ull << lane;
  declare(c, "uint l%u_%u = 0u;\n", v, lane);
}
int lowerLanes(C *c) {
  const char *n = NAME(c);
  int e = c->now->i.row->enc, v3 = e == E_VOP3;
  unsigned vdst = v3 ? F_(0, 8) : F_(17, 8), s0 = v3 ? instField(&c->now->i, 32, 9) : F_(0, 9), s1 = instField(&c->now->i, 41, 9), s2 = instField(&c->now->i, 50, 9);
  if (!strcmp(n, "v_readfirstlane_b32")) {
    if (s0 < 256) { const char *a = src(c, s0); wrN(c, vdst, a); return 1; }
    if (s0 < 512 && rtLaneBlock(c)) { wrN(c, vdst, one(c, s0, n)); return 1; }   // the same in every lane that has this object
    if (c->pass == PASS_TEXT && !c->whole && !c->tg64 && c->hasUniform && s0 < 512 &&
        c->allAct[R_EXEC] && c->vuni[s0 - 256] == UNI_UNIF) {
      wrN(c, vdst, c->dual ? tmp(c, "%s[0]", vopRaw(c, s0 - 256)) : one(c, s0, n));
      return 1;
    }
    const int sync = c->curHasSync, judged = c->rtOwn && c->trackSync && c->askOps && !c->tg64 && !c->wave64 && !c->dual;   // judged: flow.c asks whether a lane is surely on here
    if (c->trackSync) c->curHasSync = 1;
    if (c->tg64 && !c->whole) {
      c->crossLane = 1;
      const char *em = rdM(c, R_EXEC), *v = one(c, s0, n);
      wrN(c, vdst, tmp(c, "RFL1(%s, %s)", v, em));
      return 1;
    }
    if (c->wave64 && !c->dual && !c->tg64 && !c->whole) {
      c->crossLane = 1;
      c->usesReadFirstLane = 1;
      const char *em = rdM(c, R_EXEC), *v = one(c, s0, n);
      wrN(c, vdst, tmp(c, "SHUFFLE(%s, g_first(BALLOT(%s), 0u))", v, em));
      return 1;
    }
    const char *l = firstLane(c), *v = c->dual ? vopRaw(c, s0 - 256) : one(c, s0, n);
    wrN(c, vdst, shuffle(c, v, l));
    if (judged) { c->curHasSync = sync; c->askOps[c->now - c->op] |= ASK_FIRST; }
    return 1;
  }
  // A vector register that only single lanes by number are written to and read from holds scalars (spilled ones): one variable for each lane
  uint32_t lane;
  if (!strcmp(n, "v_readlane_b32") && s0 >= 256 && srcConst(c, s1, &lane)) {
    c->laneOnly[s0 - 256] = 1;
    if (c->pass == PASS_REGS) { wrN(c, vdst, ""); return 1; }
    if (!c->usesV[s0 - 256]) { lane &= c->wave64 ? 63 : 31; spill(c, s0 - 256, lane); wrN(c, vdst, tmp(c, "l%u_%u", s0 - 256, lane)); return 1; }
    if (c->trackSync) c->curHasSync = 1;
  }
  if (!strcmp(n, "v_writelane_b32") && srcConst(c, s1, &lane)) {
    if (c->trackSync) c->curHasSync = 1;
    const char *a = src(c, s0);
    c->laneOnly[vdst] = 1;
    if (c->pass == PASS_REGS) return 1;
    if (!c->usesV[vdst]) { lane &= c->wave64 ? 63 : 31; spill(c, vdst, lane); emit(c, "l%u_%u = %s;", vdst, lane, a); return 1; }
  }
  if (!strcmp(n, "v_readlane_b32") && c->p->stage == GPU_VERTEX && c->redLabel && s0 == 256 + c->redReg &&
      (s1 == 128 || s1 == 160)) {
    uint32_t oi = (uint32_t)(c->now - c->op);
    if (oi >= c->redFrom + 6u && oi < c->redFrom + 10u) {
      wrN(c, vdst, c->pass == PASS_TEXT ? tmp(c, "red%d_", c->redLabel) : "");
      return 1;
    }
  }
  if (c->lossy && (!strcmp(n, "v_writelane_b32") || (!strcmp(n, "v_readlane_b32") && s0 >= 256))) {
    if (c->p->stage == GPU_PIXEL) c->pixelSimd = 1;
    else if (c->pass != PASS_REGS) refuse(c, "a lane by number in a wave whose lanes are not all there");
  }
  if (!strcmp(n, "v_readlane_b32") && c->pass == PASS_TEXT && c->p->stage == GPU_PIXEL && c->redLabel && s0 == 256 + c->redReg && (s1 == 128 || s1 == 160) && (uint32_t)(c->now - c->op) < c->redFrom + 10) {
    wrN(c, vdst, tmp(c, "red%d_", c->redLabel)); // lane 0 or 32
    return 1;
  }
  if (!strcmp(n, "v_readlane_b32")) {
    if (s1 >= 256 && c->tg64) c->needDual = 1; // safety guard: g_shuffle_tg requires uniform lane index
    const char *l = src(c, s1), *v = (c->dual && s0 >= 256) ? vopRaw(c, s0 - 256) : one(c, s0, n);
    wrN(c, vdst, s0 < 256 ? v : shuffle(c, v, tmp(c, "(%s & %uu)", l, c->wave64 ? 63 : 31)));
    return 1;
  }
  if (!strcmp(n, "v_writelane_b32")) {
    if (c->trackSync) c->curHasSync = 1;
    const char *a = src(c, s0), *l = src(c, s1), *v = vop(c, vdst);
    emitDual(c, "if (LANE == (%s & %uu)) %s = %s;", l, c->wave64 ? 63 : 31, v, a);
    return 1;
  }
  if (!strcmp(n, "v_mbcnt_lo_u32_b32") || !strcmp(n, "v_mbcnt_hi_u32_b32")) {
    int hi = n[8] == 'h';
    const char *b = src(c, s1), *v;
    if (s0 == 193) v = hi ? "(LANE > 32u ? LANE - 32u : 0u)" : "min(LANE, 32u)";
    else { const char *a = src(c, s0); v = hi ? tmp(c, "popcount(%s & (LANE >= 32u ? (1u << (LANE & 31u)) - 1u : 0u))", a) : tmp(c, "popcount(%s & (LANE >= 32u ? ~0u : (1u << (LANE & 31u)) - 1u))", a); }
    emitLane(c, "%s = %s + %s;", vop(c, vdst), v, b);
    return 1;
  }
  if (!strcmp(n, "v_permlane16_b32") || !strcmp(n, "v_permlanex16_b32")) {
    int x = n[10] == 'x', id = ++c->label;
    if (c->lossy) {
      if (c->p->stage == GPU_PIXEL) c->pixelSimd = 1;
      else refuse(c, "across a wave whose lanes are not all there");
    }
    unsigned fi = F_(11, 1), bc = F_(12, 1);
    if (F_(8, 3) || F_(61, 3) || F_(59, 2)) refuse(c, "modifiers");
    const char *lo = src(c, s1), *hi = src(c, s2), *v = one(c, s0, n), *e1 = rdM(c, R_EXEC);
    c->crossLane = 1;
    if (c->dual) {
      const char *d = vop(c, vdst);
      if (fi) {
        emitDual(c, "uint t%d_ = ((LANE & 8u ? %s : %s) >> ((LANE & 7u) * 4u)) & 15u, t%da_ = (LANE & 16u%s) | t%d_; uint t%db_ = LANES(%s, ushort(t%da_)); if (%s) %s = t%db_;", id, hi, lo, id, x ? " ^ 16u" : "", id, id, v, id, e1, d, id);
      } else {
        emitDual(c, "uint t%d_ = ((LANE & 8u ? %s : %s) >> ((LANE & 7u) * 4u)) & 15u, t%da_ = (LANE & 16u%s) | t%d_; uint t%db_ = LANES(%s, ushort(t%da_)); bool t%dc_ = LANES(ushort(%s), ushort(t%da_)) != 0; if (%s) { %s }", id, hi, lo, id, x ? " ^ 16u" : "", id, id, v, id, id, e1, id, e1, bc ? tmp(c, "%s = t%dc_ ? t%db_ : 0u;", d, id, id) : tmp(c, "if (t%dc_) %s = t%db_;", id, d, id));
      }
      return 1;
    }
    emit(c, "uint t%d_ = ((LANE & 8u ? %s : %s) >> ((LANE & 7u) * 4u)) & 15u, t%da_ = (LANE & 16u%s) | t%d_; uint t%db_ = LANES(%s, ushort(t%da_));", id, hi, lo, id, x ? " ^ 16u" : "", id, id, v, id);
    if (x) emit(c, "t%d_ = 0u;", id);
    if (fi) emitLane(c, "%s = t%db_;", vop(c, vdst), id);
    else {
      emit(c, "bool t%dc_ = LANES(ushort(%s), ushort(t%da_)) != 0;", id, e1, id);
      if (bc) emitLane(c, "%s = t%dc_ ? t%db_ : 0u;", vop(c, vdst), id, id); else emitLane(c, "if (t%dc_) %s = t%db_;", id, vop(c, vdst), id);
    }
    return 1;
  }
  if (!strcmp(n, "ds_swizzle_b32")) {
    unsigned o = F_(0, 16), a = instField(&c->now->i, 32, 8), d = instField(&c->now->i, 56, 8);
    const char *v, *e1 = rdM(c, R_EXEC), *sw;
    int id = ++c->label;
    if (F_(17, 1)) refuse(c, "GDS");
    if (c->lossy && (c->p->stage == GPU_VERTEX || !(o < 0xc000 && (o & 0x8000 || !(((o & 31) | ~28u) != ~0u || o >> 5 & 28 || o >> 10 & 28))))) {
      if (c->p->stage == GPU_PIXEL) c->pixelSimd = 1;
      else refuse(c, "across a wave whose lanes are not all there");
    }
    v = vop(c, a);
    c->crossLane = 1;
    const char *mv = tmp(c, "select(0u, %s, %s)", v, e1);
    int can_quad = !c->whole && (c->p->stage == GPU_COMPUTE || c->p->stage == GPU_MESH || c->p->stage == GPU_PIXEL);
    int can_simd = !c->whole && (c->p->stage == GPU_COMPUTE || c->p->stage == GPU_MESH || (c->p->stage == GPU_PIXEL && c->pixelSimd));
    if (o >= 0xc000) {
      if (o >= 0xe000) refuse(c, "FFT mode");
      const char *l = tmp(c, "((LANE & ~31u) | (((LANE & %uu) | ((LANE %c %uu) & %uu)) & 31u))", o & 31, o >> 10 & 1 ? '-' : '+', o >> 5 & 31, 31 & ~(o & 31));
      sw = tmp(c, "LANES(%s, ushort(%s & 31u))", mv, l);
    } else if (o & 0x8000) {
      unsigned q = o & 0xff;
      if (can_quad && (q == 0x00 || q == 0x55 || q == 0xaa || q == 0xff))
        sw = tmp(c, "quad_broadcast(%s, %uu)", mv, q & 3u);
      else if (can_quad && (q == 0xb1 || q == 0x4e || q == 0x1b))
        sw = tmp(c, "quad_shuffle_xor(%s, %uu)", mv, q == 0xb1 ? 1u : q == 0x4e ? 2u : 3u);
      else if (can_quad)
        sw = tmp(c, "quad_shuffle(%s, ushort((0x%xu >> ((LANE & 3u) * 2u)) & 3u))", mv, q);
      else
        sw = tmp(c, "LANES(%s, ushort(((LANE & ~3u) | ((0x%xu >> ((LANE & 3u) * 2u)) & 3u)) & 31u))", mv, q);
    } else {
      unsigned am = o & 31, om = o >> 5 & 31, xm = o >> 10 & 31;
      if (can_simd && am == 31 && om == 0)
        sw = tmp(c, "simd_shuffle_xor(%s, ushort(%uu))", mv, xm);
      else if (can_simd && am == 0)
        sw = tmp(c, "simd_broadcast(%s, ushort(%uu))", mv, om ^ xm);
      else
        sw = tmp(c, "LANES(%s, ushort(((((LANE & %uu) | %uu) ^ %uu)) & 31u))", mv, am, om, xm);
    }
    if (c->dual) {
      emitDual(c, "uint t%d_ = %s; if (%s) %s = t%d_;", id, sw, e1, vop(c, d), id);
      return 1;
    }
    emit(c, "uint t%d_ = %s;", id, sw);
    emitLane(c, "%s = t%d_;", vop(c, d), id);
    return 1;
  }
  if (!strcmp(n, "ds_bpermute_b32")) {
    unsigned o = F_(0, 16), a = instField(&c->now->i, 32, 8), v = instField(&c->now->i, 40, 8), d = instField(&c->now->i, 56, 8);
    const char *l = o ? tmp(c, "((%s + %uu) >> 2 & %uu)", vop(c, a), o, c->wave64 ? 63 : 31) : tmp(c, "(%s >> 2 & %uu)", vop(c, a), c->wave64 ? 63 : 31), *e1 = rdM(c, R_EXEC);
    int id = ++c->label;
    if (F_(17, 1)) refuse(c, "GDS");
    if (c->wave64 || (c->lossy && c->p->stage != GPU_PIXEL)) refuse(c, "across a wave of 64, or one whose lanes are not all there");
    if (c->lossy && c->p->stage == GPU_PIXEL) c->pixelSimd = 1;
    c->crossLane = 1;
    emit(c, "uint t%d_ = LANES(select(0u, %s, %s), ushort(%s));", id, vop(c, v), e1, l);
    emitLane(c, "%s = t%d_;", vop(c, d), id);
    return 1;
  }
  return 0;
}
