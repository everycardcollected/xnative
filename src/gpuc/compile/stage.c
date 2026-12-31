// What the stages share: the variables of the registers and the values they start with.
#include "gpuc.h"
void registers(C *c, Text *t) {
  regPut(&c->usesM, R_EXEC);
  int first = 1;
  for (int k = 0; k < R_SCC; k++) if (regHas(&c->usesS, k)) { textAdd(t, "%s s%d = 0u", first ? "uint" : ",", k); first = 0; }
  if (!first) textAdd(t, ";\n");
  first = 1;
  for (int k = 0; k < R_SCC; k++) if (regHas(&c->usesM, k)) { textAdd(t, c->dual ? "%s m%d[2] = {false, false}" : "%s m%d = false", first ? "bool" : ",", k); first = 0; }
  if (!first) textAdd(t, ";\n");
  if (c->tg64) {
    first = 1;
    for (int k = 0; k < R_SCC; k++) if (regHas(&c->usesU, k)) { textAdd(t, "%s u%d = false", first ? "bool" : ",", k); first = 0; }
    if (!first) textAdd(t, ";\n");
  }
  for (int k = 0; k < 256; k++) if (c->usesV[k]) textAdd(t, c->dual ? "uint v%d[2] = {0u, 0u};\n" : "uint v%d = 0u;\n", k);
  if (c->maxRow) {
    textAdd(t, "uint r0_ = 0u");
    for (unsigned k = 1; k < c->maxRow; k++) textAdd(t, ", r%u_ = 0u", k);
    if (c->usesViewCls) {
      for (unsigned k = 0; k < c->maxRow; k++) if (c->usesKrMask >> k & 1ull) textAdd(t, ", kr%u_ = 0u", k);
    }
    if (c->usesUavMark) {
      for (unsigned k = 0; k < c->maxRow; k++) if (c->usesMrMask >> k & 1ull) textAdd(t, ", mr%u_ = 0u", k);
    }
    textAdd(t, ";\n");
  }
  if (c->maxDwb) {
    textAdd(t, "WinBase dwb0_ = {}");
    for (unsigned k = 1; k < c->maxDwb; k++) textAdd(t, ", dwb%u_ = {}", k);
    textAdd(t, ";\n");
  }
  if (c->maxDbd) {
    textAdd(t, "BufDesc dbd0_ = {}");
    for (unsigned k = 1; k < c->maxDbd; k++) textAdd(t, ", dbd%u_ = {}", k);
    textAdd(t, ";\n");
  }
  textAdd(t, c->dual ? "uint _tu = 0u, _tm = 0u; ulong _tU = 0ul; bool _tb = false, _tb2[2] = {false, false};\n"
                     : "uint _tu = 0u, _tm = 0u; ulong _tU = 0ul; bool _tb = false;\n");
  textAdd(t, "bool scc = false, scc_ = false;%s\n", c->usesGo ? " int go = 0;" : "");
  if (c->usesBvh) {
    textAdd(t, "constant ulong *bvh_win_ = (constant ulong *)env.window;\n");
    if (c->rtNative) rtEmitSeen(c, t);
  }
}
void startValues(C *c, Text *t, const char *(*value)(C *, const gpuInit *, unsigned)) {
  const gpuProgram *p = c->p;
  for (uint32_t k = 0; k < p->ninit; k++) {
    const gpuInit *i = &p->init[k];
    for (unsigned n = 0; n < i->count; n++) {
      unsigned r = i->reg + n, x = i->index + n;
      if (i->vgpr ? r > 255 : r >= R_SCC) refuse(c, "a start value for register %u", r);
      if (i->vgpr && !c->usesV[r]) continue;
      if (!i->vgpr && !regHas(&c->usesS, r)) continue;
      const char *v = i->kind == GPU_IN_USER ? tmp(c, "((constant uint *)env.user)[%u]", x) : i->kind == GPU_IN_CONST ? tmp(c, "0x%xu", i->index) : value(c, i, i->index + n);
      if (!v) refuse(c, "a start value of kind %u", i->kind);
      if (c->dual && i->vgpr) for (int h = 0; h < 2; h++) textAdd(t, "{ constexpr uint h_ = %du; v%u[h_] = %s; }\n", h, r, v);
      else textAdd(t, "%c%u = %s;\n", i->vgpr ? 'v' : 's', r, v);
    }
  }
}
int lowerStage(C *c) { return c->p->stage == GPU_PIXEL ? lowerPixel(c) : c->p->stage == GPU_VERTEX ? lowerVertexStage(c) : c->p->stage == GPU_MESH ? lowerMesh(c) : 0; }
