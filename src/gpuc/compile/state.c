// Scalar registers. One is held as a number (sK), as this lane's bit of a mask (mK; in wave64 a mask is the pair at an even K), or as both.
// A number from a mask is a ballot; a mask from a number is a bit test. Which of them exists where is worked out before any text (flow.c).
#include "gpuc.h"
#define HELD(r) (c->kind[r] == KIND_N || c->kind[r] == KIND_BOTH)
static void use(C *c, unsigned r) { if (c->pass == PASS_REGS && !regHas(&c->now->def, r)) regPut(&c->now->use, r); }
static void def(C *c, unsigned r) { c->full[r] = 0; c->sconstOk[r] = 0; c->version[r] = ++c->versions; if (c->pass == PASS_REGS) regPut(&c->now->def, r); }
int liveAfter(const C *c, unsigned r) { return c->pass == PASS_REGS || regHas(&c->now->after, r); }
static unsigned pairOf(const C *c, unsigned r) { return c->wave64 ? r & ~1u : r; }
static void check(C *c, unsigned r) { if (r >= R_SCC || (r > R_VCC + 1 && r < R_M0)) refuse(c, "scalar register %u", r); }
void markS(C *c, unsigned r) { if (c->pass == PASS_TEXT && r < R_SCC) regPut(&c->usesS, r); }
void markM(C *c, unsigned r) { if (c->pass == PASS_TEXT && r < R_SCC) regPut(&c->usesM, r); }
static void ballot(C *c, unsigned r) { // the number of a mask
  unsigned m = pairOf(c, r);
  c->crossLane = 1;
  if (c->trackSync) c->curHasSync = 1;
  if (c->pass == PASS_TEXT && c->wave64 && !c->dual && !c->tg64) c->needDual = 1;
  markM(c, m);
  markS(c, m);
  if (c->wave64) markS(c, m + 1);
  if (c->wave64) emit(c, "{ uint2 b_ = BALLOT64(m%u); s%u = b_.x; s%u = b_.y; }", m, m, m + 1), c->kind[m] = c->kind[m + 1] = KIND_BOTH;
  else emit(c, "s%u = BALLOT(m%u);", m, m), c->kind[m] = KIND_BOTH;
}
const char *rdN(C *c, unsigned r) {
  if (r == R_NULL) return "0u";
  check(c, r);
  use(c, r);
  if (c->pass == PASS_REGS && !c->inPolyOp) regPut(&c->wantNum, r);
  if (c->pass != PASS_REGS && c->kind[r] == KIND_M) ballot(c, r);
  markS(c, r);
  return tmp(c, "s%u", r);
}
static void toMask(C *c, unsigned m) {
  markM(c, m);
  markS(c, m);
  if (c->wave64) markS(c, m + 1);
  if (c->dual) emit(c, "m%u[0] = (bool)((s%u >> simd_) & 1u); m%u[1] = (bool)((s%u >> simd_) & 1u);", m, m, m, m + 1), c->kind[m] = c->kind[m + 1] = KIND_BOTH;
  else if (c->wave64) emit(c, "m%u = (bool)(((LANE < 32u ? s%u : s%u) >> (LANE & 31u)) & 1u);", m, m, m + 1), c->kind[m] = c->kind[m + 1] = KIND_BOTH;
  else emit(c, "m%u = (bool)((s%u >> LANE) & 1u);", m, m), c->kind[m] = KIND_BOTH;
}
const char *rdMRaw(C *c, unsigned r) {
  check(c, r);
  if (c->wave64 && r & 1) refuse(c, "a mask at an odd register");
  use(c, r);
  if (c->wave64) use(c, r + 1);
  if (c->pass == PASS_REGS && !c->inPolyOp) {
    regPut(&c->wantMask, r);
    regPut(&c->now->maskUse, r);
    if (c->wave64) { regPut(&c->wantMask, r + 1); regPut(&c->now->maskUse, r + 1); }
  }
  if (c->pass != PASS_REGS) {
    if (c->wave64 && c->kind[r] != c->kind[r + 1]) { if (c->kind[r] == KIND_M || c->kind[r + 1] == KIND_M) refuse(c, "half a mask"); c->kind[r] = c->kind[r + 1] = KIND_N; }
    if (c->kind[r] == KIND_N) toMask(c, r);
  }
  markM(c, r);
  return tmp(c, "m%u", r);
}
const char *rdM(C *c, unsigned r) {
  const char *m = rdMRaw(c, r);
  return c->dual ? tmp(c, "%s[h_]", m) : m;
}
void wrN(C *c, unsigned r, const char *e) {
  if (r == R_NULL) return;
  check(c, r);
  def(c, r);
  markS(c, r);
  if (c->pass != PASS_REGS && c->wave64) {
    unsigned o = r ^ 1;
    if (c->kind[o] == KIND_M && liveAfter(c, o) && !regHas(&c->now->def, o)) { char *k = strdup(e); ballot(c, r); emit(c, "s%u = %s;", r, k); free(k); c->kind[r] = c->kind[o] = KIND_N; goto both; }
    c->kind[o] = KIND_N;
  }
  emit(c, "s%u = %s;", r, e);
  c->kind[r] = KIND_N;
both:
  return;
}
void wrM(C *c, unsigned r, const char *e) {
  if (r == R_NULL) return;
  check(c, r);
  if (c->wave64 && r & 1) refuse(c, "a mask at an odd register");
  def(c, r);
  markM(c, r);
  c->kind[r] = KIND_M;
  if (c->wave64) def(c, r + 1), c->kind[r + 1] = KIND_M;
  if (c->dual) emitDual(c, "m%u[h_] = %s;", r, e);
  else emit(c, "m%u = %s;", r, e);
}
void wrMInGuard(C *c, unsigned r, const char *e) {
  if (r == R_NULL) return;
  check(c, r);
  if (c->wave64 && r & 1) refuse(c, "a mask at an odd register");
  def(c, r);
  markM(c, r);
  c->kind[r] = KIND_M;
  regPut(&c->guardDefS, r);
  if (c->wave64) { def(c, r + 1); c->kind[r + 1] = KIND_M; regPut(&c->guardDefS, r + 1); }
  const char *pre = c->dual ? tmp(c, "m%u[h_] = false;\n", r) : tmp(c, "m%u = false;\n", r);
  emitBeforeGuard(c, pre, strlen(pre));
  if (c->dual) emitLane(c, "m%u[h_] = (%s);", r, e);
  else emitLane(c, "m%u = (%s);", r, e);
}
int isMask(const C *c, unsigned r) { return c->pass != PASS_REGS && r < R_SCC && c->kind[r] == KIND_M; }
const char *rdScc(C *c) { use(c, R_SCC); return "scc"; }
int sccLive(const C *c) { return liveAfter(c, R_SCC); }
void wrScc(C *c, const char *e) { def(c, R_SCC); if (sccLive(c)) emit(c, "scc = %s;", e); }
const char *anyOf(C *c, const char *m) {
  c->anyMask = 1;
  if (c->trackSync) { if (c->askOps) c->askOps[c->now - c->op] |= ASK_ANY; else c->curHasSync = 1; }
  if (c->wave64 && c->dual) c->crossLane = 1;
  if (c->dual) return tmp(c, "(simd_any((%s)[0]) || simd_any((%s)[1]))", m, m);
  if (c->wave64 && c->p->stage != GPU_COMPUTE && c->p->stage != GPU_MESH) { c->crossLane = 1; return tmp(c, "any(BALLOT64(%s) != 0u)", m); }
  return tmp(c, "ANY(%s)", m);
}
const char *execMask(C *c) { return rdM(c, R_EXEC); }

int srcConst(C *c, unsigned k, uint32_t *v) {
  static const uint32_t f[9] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000, 0x40000000, 0xc0000000, 0x40800000, 0xc0800000, 0x3e22f983};
  if (k >= 128 && k <= 192) return *v = k - 128, 1;
  if (k >= 193 && k <= 208) return *v = 192 - k, 1;
  if (k >= 240 && k <= 248) return *v = f[k - 240], 1;
  if (k == 255) return *v = c->now->i.literal, 1;
  if (k == R_NULL) return *v = 0, 1;
  return 0;
}
const char *vopRaw(C *c, unsigned v) { c->usesV[v] = 1; if (c->rxMode) rxPNoteV(c, v); return tmp(c, "v%u", v); }
const char *vop(C *c, unsigned v) { c->usesV[v] = 1; if (c->rxMode) rxPNoteV(c, v); return tmp(c, c->dual ? "v%u[h_]" : "v%u", v); }
const char *src(C *c, unsigned k) {
  uint32_t v;
  if (k >= 256) return vop(c, k - 256);
  if (srcConst(c, k, &v)) return tmp(c, "0x%xu", v);
  if (k == 253) return tmp(c, "(uint)%s", rdScc(c));
  if (k < R_SCC) return rdN(c, k);
  refuse(c, "source operand %u", k);
}
const char *src64(C *c, unsigned k) {
  uint32_t v;
  if (k >= 256) return tmp(c, "as_type<ulong>(uint2(%s, %s))", vop(c, k - 256), vop(c, k - 255));
  if (k == 255) return tmp(c, "ulong(0x%xu)", c->now->i.literal);
  if (k >= 240 && k <= 248) refuse(c, "a 64-bit float constant");
  if (srcConst(c, k, &v)) return tmp(c, "as_type<ulong>(long(%d))", (int)v);
  if (k < R_SCC) { const char *a = rdN(c, k), *b = rdN(c, k + 1); return tmp(c, "as_type<ulong>(uint2(%s, %s))", a, b); }
  refuse(c, "source operand %u", k);
}
const char *src64f(C *c, unsigned k) {
  static const uint64_t f64c[9] = {
    0x3fe0000000000000ull, 0xbfe0000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
    0x4000000000000000ull, 0xc000000000000000ull, 0x4010000000000000ull, 0xc010000000000000ull,
    0x3fc45f306dc9c883ull
  };
  if (k >= 256) return tmp(c, "as_type<ulong>(uint2(%s, %s))", vop(c, k - 256), vop(c, k - 255));
  if (k == 255) return tmp(c, "(ulong(0x%xu) << 32)", c->now->i.literal);
  if (k >= 240 && k <= 248) return tmp(c, "0x%llxul", (unsigned long long)f64c[k - 240]);
  if (k == 128 || k == R_NULL) return "0ul";
  if (k < R_SCC) { const char *a = rdN(c, k), *b = rdN(c, k + 1); return tmp(c, "as_type<ulong>(uint2(%s, %s))", a, b); }
  refuse(c, "source operand %u", k);
}
int maskConst(const C *c, unsigned k) { (void)c; return k == 128 || k == 193; }
const char *srcM(C *c, unsigned k) {
  if (k == 128) return "false";
  if (k == 193) return "true";
  if (k < R_SCC && k != R_NULL) return rdM(c, k);
  uint32_t v;
  if (c->wave64 && k != 255) { const char *w = src64(c, k); return tmp(c, "(bool)((%s >> LANE) & 1ul)", w); }
  if (srcConst(c, k, &v)) return c->wave64 ? tmp(c, "(bool)((ulong(0x%xu) >> LANE) & 1ul)", v) : tmp(c, "(bool)((0x%xu >> LANE) & 1u)", v);
  refuse(c, "mask operand %u", k);
}
void needKind(C *c, unsigned r, int kind) {
  if (kind == KIND_BOTH || kind == c->kind[r] || c->kind[r] == KIND_BOTH) {
    if (kind == KIND_BOTH && c->kind[r] != KIND_BOTH) { if (c->kind[r] == KIND_M) ballot(c, r); else toMask(c, pairOf(c, r)); }
    return;
  }
  if (kind == KIND_N) ballot(c, r);
  else if (kind == KIND_M) toMask(c, pairOf(c, r));
}
void endBlock(C *c, int next) {
  Block *b = &c->block[next];
  for (unsigned r = 0; r < R_SCC; r++) if (regHas(&b->in, r)) needKind(c, r, b->kind[r]);
}
