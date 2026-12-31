// gpuCompile: the passes in order, and the text helpers they share.
#include "gpuc.h"
#include "ir.h"
#include "../v2/v2.h"
#include "shader.h"
#include "xn_between.h"
#include <ctype.h>
void textAddV(Text *t, const char *f, va_list a) {
  va_list b;
  va_copy(b, a);
  size_t n = (size_t)vsnprintf(0, 0, f, b);
  va_end(b);
  if (t->n + n + 1 > t->room) t->room = 2 * t->room + n + 4096, t->p = realloc(t->p, t->room);
  vsnprintf(t->p + t->n, n + 1, f, a);
  t->n += n;
}
void textAdd(Text *t, const char *f, ...) { va_list a; va_start(a, f); textAddV(t, f, a); va_end(a); }
void refuse(C *c, const char *f, ...) {
  char s[128];
  va_list a;
  va_start(a, f), vsnprintf(s, sizeof s, f, a), va_end(a);
  if (c->now) snprintf(c->why, sizeof c->why, "0x%04x %s: %s", c->now->at * 4, c->now->i.row->name, s);
  else snprintf(c->why, sizeof c->why, "%s", s);
  longjmp(c->fail, 1);
}
char *tmp(C *c, const char *f, ...) {
  char *s;
  va_list a;
  va_start(a, f), vasprintf(&s, f, a), va_end(a);
  if (c->nscratch == 4096) { fprintf(stderr, "gpu: abort compiler-bug scratch\n"); abort(); }
  return c->scratch[c->nscratch++] = s;
}
static void freeScratch(C *c) { while (c->nscratch) free(c->scratch[--c->nscratch]); }
// The vector registers a line writes ("vN ="), for the stage whose start values must be known to be untouched
static void noteWrites(C *c, const char *f, va_list a) {
  char *s;
  if (c->p->stage != GPU_PIXEL) return;
  vasprintf(&s, f, a);
  for (char *p = s; (p = strchr(p, 'v')); p++) {
    if (p > s && (p[-1] == '_' || (p[-1] >= '0' && p[-1] <= '9') || (p[-1] >= 'A' && p[-1] <= 'z'))) continue;
    char *e;
    unsigned long n = strtoul(p + 1, &e, 10);
    if (e > p + 1 && n < 256 && e[0] == ' ' && e[1] == '=' && e[2] != '=') c->written[n >> 6] |= 1ull << (n & 63), c->p1[n] = 0, c->bary[n] = 0;
  }
  free(s);
}
static void openIsland(C *c) {
  c->inIsland = 1;
  c->islandOps = 0;
  c->islandAt = c->body.n;
  memset(&c->guardReadS, 0, sizeof c->guardReadS);
  memset(&c->guardDefS, 0, sizeof c->guardDefS);
  c->guardWroteMem = 0;
}
static void insertAt(Text *t, size_t pos, const char *s, size_t len) {
  if (!len) return;
  if (t->n + len + 1 > t->room) t->room = 2 * t->room + len + 4096, t->p = realloc(t->p, t->room);
  memmove(t->p + pos + len, t->p + pos, t->n - pos + 1);
  memcpy(t->p + pos, s, len);
  t->n += len;
}
void emitBeforeGuard(C *c, const char *s, size_t len) {
  insertAt(&c->body, c->guardAt, s, len);
  c->guardAt += len;
}
void emitBeforeIsland(C *c, const char *s, size_t len) {
  insertAt(&c->body, c->islandAt, s, len);
  c->islandAt += len;
  if (c->guarded) c->guardAt += len;
}
void closeGuard(C *c) {
  if (!c->guarded) return;
  c->guarded = 0;
  textAdd(&c->body, "}\n");
}
void closeIsland(C *c) {
  if (c->guarded) closeGuard(c);
  if (!c->inIsland) return;
  c->inIsland = 0;
  if (!c->dual) return;
  // Unroll both halves explicitly with constexpr uint h_ = 0u/1u so Apple's AGX compiler never
  // sees a loop-indexed thread-local array store and can schedule h_=0 and h_=1 sequentially (D2S).
  char *one = strdup(c->body.p + c->islandAt);
  c->body.n = c->islandAt;
  c->body.p[c->body.n] = 0;
  textAdd(&c->body, "{ constexpr uint h_ = 0u;\n%s}\n{ constexpr uint h_ = 1u;\n%s}\n", one, one);
  free(one);
}
void emit(C *c, const char *f, ...) {
  va_list w;
  va_start(w, f), noteWrites(c, f, w), va_end(w);
  if (c->pass != PASS_TEXT) return;
  if (c->emitTarget) {
    va_list a;
    va_start(a, f), textAddV(c->emitTarget, f, a), va_end(a);
    textAdd(c->emitTarget, "\n");
    return;
  }
  if (c->inIsland) closeIsland(c);
  else if (c->guarded) closeGuard(c);
  va_list a;
  va_start(a, f), textAddV(&c->body, f, a), va_end(a);
  textAdd(&c->body, "\n");
}
void emitDual(C *c, const char *f, ...) {
  va_list w;
  va_start(w, f), noteWrites(c, f, w), va_end(w);
  if (c->pass != PASS_TEXT) return;
  if (c->guarded) closeGuard(c);
  if (c->dual && !c->inIsland) openIsland(c);
  va_list a;
  va_start(a, f), textAddV(&c->body, f, a), va_end(a);
  textAdd(&c->body, "\n");
}
void emitLane(C *c, const char *f, ...) {
  const char *e = execMask(c);
  va_list w;
  va_start(w, f), noteWrites(c, f, w), va_end(w);
  if (c->pass != PASS_TEXT) return;
  if (c->dual && !c->inIsland) openIsland(c);
  int unguard = !c->dual && !c->redLabel && !c->rtLoop &&
                (c->execTrue || (c->opPureUnguard && c->opPureUnguard[c->now - c->op]));
  if (unguard) {
    if (c->guarded) closeGuard(c);
  } else if (!c->guarded) {
    if (!c->dual) {
      memset(&c->guardReadS, 0, sizeof c->guardReadS);
      memset(&c->guardDefS, 0, sizeof c->guardDefS);
      c->guardWroteMem = 0;
    }
    c->guardAt = c->body.n;
    textAdd(&c->body, "if (%s) {\n", e);
    c->guarded = 1;
  }
  size_t lineAt = c->body.n;
  va_list a;
  va_start(a, f), textAddV(&c->body, f, a), va_end(a);
  textAdd(&c->body, "\n");
  if (c->tg64) {
    const char *s = c->body.p + lineAt;
    if (strstr(s, "BALLOT64(") || strstr(s, "ANY(") || strstr(s, "SHUFFLE") || strstr(s, "RFL"))
      c->needDual = 1;
  }
}
void declare(C *c, const char *f, ...) {
  if (c->pass != PASS_TEXT) return;
  va_list a;
  va_start(a, f), textAddV(&c->decl, f, a), va_end(a);
}
static int isMemWriteOp(const C *c) {
  int enc = c->now->i.row->enc;
  if (enc == E_DS) return strncmp(NAME(c), "ds_read", 7) != 0;
  if (enc == E_MUBUF || enc == E_MTBUF || enc == E_FLAT || enc == E_FLAT_GLBL || enc == E_FLAT_SCRATCH || enc == E_MIMG) {
    const char *n = NAME(c);
    if (strstr(n, "store") || strstr(n, "atomic") || strstr(n, "wbinvl1")) return 1;
  }
  return 0;
}
static int isIslandBarrierOp(const C *c) {
  if (c->p->stage == GPU_MESH && c->p->vgprs > 160) return 1; // avoid AGX backend ICE on huge dual=1 mesh shaders (193-196 VGPRs)
  int enc = c->now->i.row->enc;
  if (enc == E_DS) return strncmp(NAME(c), "ds_read", 7) != 0;
  if (isMemWriteOp(c)) return 1;
  if (enc == E_MIMG) {
    const char *n = NAME(c);
    // dualQuad compute image_sample emits its own { constexpr uint h_ = 0u/1u; } wrapper
    if (c->quads && strstr(n, "sample") && !strstr(n, "_l") && !strstr(n, "_d")) return 1;
  }
  return 0;
}
static int canHoistScalar(const C *c) {
  const Op *o = c->now;
  int enc = o->i.row->enc;
  if (enc == E_SMEM) {
    if (c->guardWroteMem) return 0;
    const char *n = NAME(c);
    if (strncmp(n, "s_load_dword", 12) && strncmp(n, "s_buffer_load_dword", 19)) return 0;
    if (instField(&o->i, 14, 1) || instField(&o->i, 16, 1)) return 0;
  } else if (enc != E_SOP1 && enc != E_SOP2 && enc != E_SOPC && enc != E_SOPK) {
    return 0;
  }
  if (isBranch(&o->i) || isSetpc(&o->i)) return 0;
  const char *n = NAME(c);
  if (!strncmp(n, "s_waitcnt", 9)) return 0; // s_waitcnt_vscnt is SOPK and emits FENCE; never hoist above guarded stores
  if (!strcmp(n, "s_getpc_b64") || !strcmp(n, "s_swappc_b64") || !strncmp(n, "s_setreg", 8) || !strncmp(n, "s_getreg", 8)) return 0;
  if (!strncmp(n, "s_wqm_", 6)) return 0;
  unsigned pdst = 0, ps0 = 0, ps1 = 0; int pns = 0, psv = 0;
  if (isPolyMaskOp(c, o, &pdst, &ps0, &ps1, &pns, &psv)) {
    if (psv || c->tg64) return 0;
    if (pdst < R_SCC && (regHas(&c->wantMask, pdst) || (c->wave64 && pdst + 1 < R_SCC && regHas(&c->wantMask, pdst + 1)))) return 0;
    if (!strncmp(n, "s_cselect_", 10) && maskConst(c, ps0) && maskConst(c, ps1)) return 0;
  }
  if (regHas(&o->def, R_EXEC) || regHas(&o->def, R_EXEC + 1)) return 0;
  for (int w = 0; w < 3; w++) {
    if (o->use.w[w] & c->guardDefS.w[w]) return 0;
    if (o->def.w[w] & (c->guardReadS.w[w] | c->guardDefS.w[w])) return 0;
  }
  for (unsigned r = 0; r < R_SCC; r++) {
    if (regHas(&o->use, r) && (c->kind[r] == KIND_M || c->kind[r] == KIND_BOTH)) return 0;
    if (regHas(&o->def, r)) {
      if (c->kind[r] == KIND_M || c->kind[r] == KIND_BOTH) return 0;
      if (c->wave64 && (c->kind[r ^ 1] == KIND_M || c->kind[r ^ 1] == KIND_BOTH)) return 0;
    }
  }
  return 1;
}
void lower(C *c) {
  c->pureLane = 0;
  int active = c->pass == PASS_TEXT && (c->dual ? c->inIsland : c->guarded);
  if (active && canHoistScalar(c)) {
    Text hoist = {0};
    c->emitTarget = &hoist;
    if (!lowerScalar(c) && !lowerMemory(c)) refuse(c, "not supported");
    c->emitTarget = NULL;
    if (hoist.n) {
      if (c->dual) emitBeforeIsland(c, hoist.p, hoist.n);
      else emitBeforeGuard(c, hoist.p, hoist.n);
    }
    free(hoist.p);
    if (c->hasUniform) uniStep(c, c->now, c->uni, c->uniMask, c->allAct, c->entryExec, c->vuni);
    freeScratch(c);
    return;
  }
  int barrier = c->dual && c->pass == PASS_TEXT && isIslandBarrierOp(c);
  if (barrier && c->inIsland) closeIsland(c);
  if (!waveSum(c) && !lowerScalar(c) && !lowerLanes(c) && !lowerMemory(c) && !lowerLds(c) && !lowerImage(c) && !lowerStage(c) && !lowerVector(c)) refuse(c, "not supported");
  if (barrier && c->inIsland) closeIsland(c);
  if (c->dual && c->pass == PASS_TEXT && c->inIsland) {
    c->islandOps++;
    // Huge dual=1 mesh shaders (>160 VGPRs, e.g. 193-196) trigger Apple AGX backend ICEs unless islands stay 1-op;
    // medium-high (>128..160) mesh shaders compile cleanly with 16-op islands.
    if (c->p->stage == GPU_MESH && (c->p->vgprs > 160 || (c->p->vgprs > 128 && c->islandOps >= 16))) closeIsland(c);
  }
  if (c->pass == PASS_TEXT && (c->dual ? c->inIsland : c->guarded)) {
    for (int w = 0; w < 3; w++) {
      c->guardReadS.w[w] |= c->now->use.w[w];
      c->guardDefS.w[w] |= c->now->def.w[w];
    }
    if (isMemWriteOp(c)) c->guardWroteMem = 1;
  }
  if (c->pass == PASS_TEXT && c->hasUniform) uniStep(c, c->now, c->uni, c->uniMask, c->allAct, c->entryExec, c->vuni);
  freeScratch(c);
}
// Pixel-wave reduction: four DPP steps + v_permlanex16 + op + v_readlane(0/32).
// Metal pixel waves only guarantee active pixel lanes, so use Metal's native simd_* reduction.
static const char *const REDUCE[][3] = {
  {"v_min_u32", "simd_min", "uint"}, {"v_max_u32", "simd_max", "uint"},
  {"v_min_i32", "simd_min", "int"},  {"v_max_i32", "simd_max", "int"},
  {"v_or_b32", "simd_or", "uint"},   {"v_and_b32", "simd_and", "uint"},
  {"v_xor_b32", "simd_xor", "uint"}, {"v_add_nc_u32", "simd_sum", "uint"},
  {"v_min_f32", "simd_min", "float"},{"v_max_f32", "simd_max", "float"}
};
static int reduction(C *c, const Block *b, uint32_t k) {
  int is_vs = (c->p->stage == GPU_VERTEX);
  if (c->p->stage != GPU_PIXEL && !is_vs) return 0;
  if (!is_vs && c->pass != PASS_TEXT) return 0;
  if (k + 6 > b->count || (k && c->redLabel && b->first + k < c->redFrom + 6)) return 0;
  const Op *o = &c->op[b->first + k];
  const Inst *i = &o->i;
  if (i->row->enc != E_VOP2 || (i->form != FORM_DPP8 && i->form != FORM_DPP16)) return 0;
  unsigned x = instField(i, 17, 8), r = 0;
  while (r < sizeof REDUCE / sizeof *REDUCE && strcmp(REDUCE[r][0], i->row->name)) r++;
  if (r == sizeof REDUCE / sizeof *REDUCE) return 0;
  for (uint32_t s = 0; s < 4; s++) {
    const Inst *j = &c->op[b->first + k + s].i;
    if (j->row != i->row || (j->form != FORM_DPP8 && j->form != FORM_DPP16) || instField(j, 17, 8) != x || instField(j, 9, 8) != x || (j->word[1] & 255) != x) return 0;
  }
  const Inst *p = &c->op[b->first + k + 4].i, *q = &c->op[b->first + k + 5].i;
  if (strcmp(p->row->name, "v_permlanex16_b32") || instField(p, 32, 9) != 256 + x || q->row != i->row) return 0;
  unsigned y = instField(p, 0, 8);
  if (instField(q, 17, 8) != x || !((instField(q, 0, 9) == 256 + y && instField(q, 9, 8) == x) || (instField(q, 0, 9) == 256 + x && instField(q, 9, 8) == y))) return 0;
  if (is_vs) {
    // R86-69 (Bug 3B): 1-lane vertex wave reduction identity (WaveActiveOp(x) == x).
    // Only the matched 6-op ladder is folded & skipped; any unmatched vertex cross-lane op stays refused.
    c->redReg = x;
    c->redFrom = b->first + k;
    if (c->pass == PASS_TEXT) {
      c->redLabel = ++c->label;
      emit(c, "uint red%d_ = %s;", c->redLabel, vop(c, x));
    } else {
      c->redLabel = 1;
      (void)vop(c, x);
      c->written[x >> 6] |= 1ull << (x & 63);
    }
    return 1;
  }
  c->redLabel = ++c->label, c->redReg = x, c->redFrom = b->first + k;
  c->pixelSimd = 1, c->crossLane = 1;
  const char *v = vop(c, x);
  if (!strcmp(REDUCE[r][2], "uint")) emit(c, "uint red%d_ = %s(%s);", c->redLabel, REDUCE[r][1], v);
  else emit(c, "uint red%d_ = as_type<uint>(%s(as_type<%s>(%s)));", c->redLabel, REDUCE[r][1], REDUCE[r][2], v);
  return 0;
}
static unsigned memWriteDwords(const Inst *i);
unsigned gpucMemWriteDwords(const Inst *i) { return memWriteDwords(i); }
static void invalidateVFloat(C *c, const Op *op) {
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (!strcmp(nm, "s_setreg_b32") || !strcmp(nm, "s_setreg_imm32_b32") ||
      !strcmp(nm, "s_denorm_mode") || !strcmp(nm, "s_round_mode")) {
    memset(c->vfb, 255, sizeof c->vfb); memset(c->vfnz, 0, sizeof c->vfnz); return;
  }
  if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) {
    int shrinks = (e <= E_SOPP && (!strcmp(nm, "s_and_saveexec_b64") ||
                  (!strcmp(nm, "s_and_b64") && instField(i, 16, 7) == R_EXEC && (instField(i, 0, 8) == R_EXEC || instField(i, 8, 8) == R_EXEC)) ||
                  (!strcmp(nm, "s_andn2_b64") && instField(i, 16, 7) == R_EXEC && instField(i, 0, 8) == R_EXEC))) ||
                  !strncmp(nm, "v_cmpx_", 7);
    if (!shrinks) { memset(c->vfb, 255, sizeof c->vfb); memset(c->vfnz, 0, sizeof c->vfnz); return; }
  }
  if (c->vfUpdated) return;
  if (e == E_VOP1 || e == E_VOP2 || e == E_VOP3 || e == E_VOP3P) {
    if (!strncmp(nm, "v_movrel", 8)) { memset(c->vfb, 255, sizeof c->vfb); memset(c->vfnz, 0, sizeof c->vfnz); return; }
    if (!strcmp(nm, "v_swap_b32")) {
      unsigned d = instField(i, 17, 8), s0 = instField(i, 0, 9);
      if (d < 256) c->vfb[d] = 255, c->vfnz[d] = 0;
      if (s0 >= 256 && s0 < 512) c->vfb[s0 - 256] = 255, c->vfnz[s0 - 256] = 0;
      return;
    }
    if (strncmp(nm, "v_cmp", 5) && strcmp(nm, "v_readfirstlane_b32") && strcmp(nm, "v_readlane_b32")) {
      unsigned vd = (e == E_VOP3 || e == E_VOP3P) ? instField(i, 0, 8) : instField(i, 17, 8);
      if (vd < 256) c->vfb[vd] = 255, c->vfnz[vd] = 0;
      if (vd + 1 < 256 && (strstr(nm, "_f64") || strstr(nm, "_b64") || strstr(nm, "_i64") || strstr(nm, "_u64")))
        c->vfb[vd + 1] = 255, c->vfnz[vd + 1] = 0;
    }
  } else if (e == E_VINTRP) {
    unsigned vd = instField(i, 18, 8);
    if (vd < 256) c->vfb[vd] = 255, c->vfnz[vd] = 0;
  } else if (e == E_MUBUF || e == E_MTBUF || e == E_FLAT || e == E_FLAT_GLBL || e == E_FLAT_SCRATCH || e == E_MIMG || e == E_DS) {
    unsigned nw = memWriteDwords(i);
    unsigned vd = (e == E_MUBUF || e == E_MTBUF || e == E_MIMG) ? instField(i, 40, 8) : instField(i, 56, 8);
    for (unsigned j = 0; j < nw && vd + j < 256; j++) c->vfb[vd + j] = 255, c->vfnz[vd + j] = 0;
  }
}
void lowerBlock(C *c, int n) {
  c->cur = n;
  Block *b = &c->block[n];
  if (c->p->stage == GPU_PIXEL) {
    memcpy(c->bary, b->bary, sizeof c->bary);
    memset(c->p1, 0, sizeof c->p1);
  }
  if (c->pass == PASS_TEXT && c->reducible && n != 0) {
    // Inherit dominating block's view/sampler row cache; invalidate any SGPR clobbered since idom exit.
    for (unsigned r = 0; r < R_SCC; r++) {
      if (regHas(&b->clobberFromIdom, r)) c->version[r] = ++c->versions;
    }
    for (unsigned k = 0; k < c->nrow; k++) {
      if (c->row[k].reg == ~0u) continue;
      unsigned rn = c->row[k].sampler ? 4u : 8u, mv = 0;
      for (unsigned j = 0; j < rn; j++) if (c->version[c->row[k].reg + j] > mv) mv = c->version[c->row[k].reg + j];
      if (mv != c->row[k].version) c->row[k].reg = ~0u;
    }
    for (unsigned k = 0; k < c->ndmem; k++) {
      if (c->dmem[k].reg == ~0u) continue;
      unsigned rn = c->dmem[k].isBuf ? 4u : 2u, mv = 0;
      for (unsigned j = 0; j < rn; j++) if (c->version[c->dmem[k].reg + j] > mv) mv = c->version[c->dmem[k].reg + j];
      if (mv != c->dmem[k].version) c->dmem[k].reg = ~0u;
    }
  } else {
    c->nrow = 0;
    c->ndmem = 0;
  }
  c->nbmem = 0;
  c->row[62].reg = ~0u;
  c->row[63].reg = ~0u;
  memset(c->p1, 0, sizeof c->p1);
  // Propagate constant SGPR values across already-lowered predecessors (for inline static samplers).
  // For reducible loop headers (unlowered back-edges dominated by n), keep any constant SGPR
  // that is never written anywhere in the loop body.
  memset(c->sconstOk, 0, sizeof c->sconstOk);
  if (c->pass == PASS_TEXT && b->nprev > 0) {
    int first = -1, has_back = 0;
    for (int p = 0; p < b->nprev; p++) {
      int pr = b->prev[p];
      if (c->block[pr].loweredConst) {
        if (first < 0) {
          first = pr;
          memcpy(c->sconst, c->block[pr].exitConst, sizeof c->sconst);
          memcpy(c->sconstOk, c->block[pr].exitConstOk, sizeof c->sconstOk);
        } else {
          for (int r = 0; r < R_COUNT; r++)
            if (c->sconstOk[r] && (!c->block[pr].exitConstOk[r] || c->block[pr].exitConst[r] != c->sconst[r]))
              c->sconstOk[r] = 0;
        }
      } else {
        has_back = 1;
      }
    }
    if (first >= 0 && has_back) {
      uint8_t *vis = calloc((size_t)c->nblock, 1);
      int *q = malloc((size_t)c->nblock * sizeof *q);
      if (!vis || !q) {
        memset(c->sconstOk, 0, sizeof c->sconstOk);
      } else {
        int qh = 0, qt = 0, irreducible = 0;
        vis[n] = 1;
        for (int p = 0; p < b->nprev; p++) {
          int pr = b->prev[p];
          if (!c->block[pr].loweredConst && !vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
        }
        while (qh < qt && !irreducible) {
          int u = q[qh++];
          if (u == 0) { irreducible = 1; break; }
          for (int p = 0; p < c->block[u].nprev; p++) {
            int pr = c->block[u].prev[p];
            if (!vis[pr]) { vis[pr] = 1; q[qt++] = pr; }
          }
        }
        if (irreducible) {
          memset(c->sconstOk, 0, sizeof c->sconstOk);
        } else {
          Regs loopDef = {{0}};
          for (int u = 0; u < c->nblock; u++) {
            if (!vis[u]) continue;
            Block *bu = &c->block[u];
            for (uint32_t k = 0; k < bu->count; k++)
              for (int w = 0; w < 3; w++) loopDef.w[w] |= c->op[bu->first + k].def.w[w];
          }
          for (int r = 0; r < R_COUNT; r++)
            if (c->sconstOk[r] && regHas(&loopDef, (unsigned)r)) c->sconstOk[r] = 0;
        }
      }
      free(vis);
      free(q);
    }
  }
  if (c->pass == PASS_TEXT) {
    if (c->blkInUniMask && c->blkInAllAct && c->blkInEntryExec && c->blkInVuni) {
      memcpy(c->uniMask, c->blkInUniMask + (size_t)n * R_COUNT, R_COUNT);
      memcpy(c->allAct, c->blkInAllAct + (size_t)n * R_COUNT, R_COUNT);
      memcpy(c->entryExec, c->blkInEntryExec + (size_t)n * R_COUNT, R_COUNT);
      memcpy(c->vuni, c->blkInVuni + (size_t)n * 256u, 256u);
    } else {
      memset(c->uniMask, 0, sizeof c->uniMask);
      memset(c->allAct, 0, sizeof c->allAct);
      memset(c->entryExec, 0, sizeof c->entryExec);
      memset(c->vuni, UNI_DIV, sizeof c->vuni);
    }
    if (c->blkInVfb && c->blkInVfl) {
      memcpy(c->vfb, c->blkInVfb + (size_t)n * 256u, 256u);
      memcpy(c->vfnz, c->blkInVfl + (size_t)n * 256u, 256u);
    } else {
      memset(c->vfb, 255, sizeof c->vfb);
      memset(c->vfnz, 0, sizeof c->vfnz);
    }
    if (b->nprev == 0) {
      c->fencePending = 0;
      c->ldsPending = 0;
    } else {
      c->fencePending = b->inFence;
      c->ldsPending = b->inLds;
    }
    if (c->tg64 && c->hasTgLocalVcc && !c->whole && c->reducible) {
      c->tgUnifMask = b->unifMaskIn;
      c->tgSubExec = b->subExecIn;
    }
  } else if (!c->trackSync) {
    c->ldsPending = b->nprev ? 7 : 0;
  }
  if (c->p->stage == GPU_VERTEX) c->redLabel = 0;
  for (uint32_t k = 0; k < b->count; k++) {
    c->now = &c->op[b->first + k];
    if (c->pass == PASS_TEXT && c->execTrue &&
        (c->kind[R_EXEC] != KIND_M || regHas(&c->now->def, R_EXEC) ||
         (c->wave64 && regHas(&c->now->def, R_EXEC + 1))))
      c->execTrue = 0;
    if (c->rxPn) rxPBefore(c);  // MC2-RT-GPU POISON-COMPARE: close the open cluster unless c->now leaves it alone
    if (reduction(c, b, k)) { freeScratch(c); k += 5; continue; }
    if (!isBranch(&c->now->i)) {
      // tg64: coalesce 2..4 consecutive v_readfirstlane_b32 or same-lane v_readlane_b32 into 1 barrier.
      if (c->pass == PASS_TEXT && c->tg64 && !c->whole) {
        const Inst *i0 = &c->now->i;
        const char *nm0 = i0->row->name;
        if (!strcmp(nm0, "v_readfirstlane_b32")) {
          unsigned vr[4], ds[4];
          int cnt = 0;
          for (uint32_t j = k; j < b->count && cnt < 4; j++) {
            const Inst *ij = &c->op[b->first + j].i;
            if (strcmp(ij->row->name, "v_readfirstlane_b32")) break;
            int v3 = ij->row->enc == E_VOP3;
            unsigned s0 = v3 ? instField(ij, 32, 9) : instField(ij, 0, 9);
            unsigned dd = v3 ? instField(ij, 0, 8) : instField(ij, 17, 8);
            if (s0 < 256 || dd >= R_SCC || dd == R_NULL || dd == R_EXEC || dd == R_EXEC + 1) break;
            if (c->kind[dd ^ 1] == KIND_M) break;
            vr[cnt] = s0 - 256u; ds[cnt] = dd; cnt++;
          }
          if (cnt >= 2) {
            c->crossLane = 1;
            const char *em = execMask(c);
            int bid = ++c->label;
            if (cnt == 2) emit(c, "uint2 rfl%d_ = RFL2(uint2(%s, %s), %s);", bid, vop(c, vr[0]), vop(c, vr[1]), em);
            else if (cnt == 3) emit(c, "uint3 rfl%d_ = RFL3(uint3(%s, %s, %s), %s);", bid, vop(c, vr[0]), vop(c, vr[1]), vop(c, vr[2]), em);
            else emit(c, "uint4 rfl%d_ = RFL4(uint4(%s, %s, %s, %s), %s);", bid, vop(c, vr[0]), vop(c, vr[1]), vop(c, vr[2]), vop(c, vr[3]), em);
            static const char *const comp[4] = {"x", "y", "z", "w"};
            for (int j = 0; j < cnt; j++) {
              c->now = &c->op[b->first + k + (uint32_t)j];
              wrN(c, ds[j], tmp(c, "rfl%d_.%s", bid, comp[j]));
              if (c->hasUniform) uniStep(c, c->now, c->uni, c->uniMask, c->allAct, c->entryExec, c->vuni);
              if (c->hasTgLocalVcc && c->reducible) tg64StepUnifMask(c, c->now, &c->tgUnifMask, &c->tgSubExec, NULL, 1);
            }
            freeScratch(c);
            k += (uint32_t)(cnt - 1);
            continue;
          }
        } else if (!strcmp(nm0, "v_readlane_b32")) {
          int v3_0 = i0->row->enc == E_VOP3;
          unsigned lane0 = instField(i0, 41, 9);
          uint32_t lit0 = i0->literal;
          if (v3_0 && lane0 < 256) {
            unsigned vr[4], ds[4];
            int cnt = 0;
            for (uint32_t j = k; j < b->count && cnt < 4; j++) {
              const Inst *ij = &c->op[b->first + j].i;
              if (strcmp(ij->row->name, "v_readlane_b32") || ij->row->enc != E_VOP3) break;
              unsigned s0 = instField(ij, 32, 9), s1 = instField(ij, 41, 9), dd = instField(ij, 0, 8);
              if (s0 < 256 || !c->usesV[s0 - 256] || s1 != lane0 || (lane0 == 255 && ij->literal != lit0)) break;
              if (dd >= R_SCC || dd == R_NULL || dd == R_EXEC || dd == R_EXEC + 1) break;
              if (c->kind[dd ^ 1] == KIND_M) break;
              int clobbers_lane = (lane0 < R_SCC && dd == lane0);
              vr[cnt] = s0 - 256u; ds[cnt] = dd; cnt++;
              if (clobbers_lane) break;
            }
            if (cnt >= 2) {
              c->crossLane = 1;
              const char *l = src(c, lane0);
              int bid = ++c->label;
              if (cnt == 2) emit(c, "uint2 shf%d_ = SHUFFLE2(uint2(%s, %s), (%s & 63u));", bid, vop(c, vr[0]), vop(c, vr[1]), l);
              else if (cnt == 3) emit(c, "uint3 shf%d_ = SHUFFLE3(uint3(%s, %s, %s), (%s & 63u));", bid, vop(c, vr[0]), vop(c, vr[1]), vop(c, vr[2]), l);
              else emit(c, "uint4 shf%d_ = SHUFFLE4(uint4(%s, %s, %s, %s), (%s & 63u));", bid, vop(c, vr[0]), vop(c, vr[1]), vop(c, vr[2]), vop(c, vr[3]), l);
              static const char *const comp[4] = {"x", "y", "z", "w"};
              for (int j = 0; j < cnt; j++) {
                c->now = &c->op[b->first + k + (uint32_t)j];
                wrN(c, ds[j], tmp(c, "shf%d_.%s", bid, comp[j]));
                if (c->hasUniform) uniStep(c, c->now, c->uni, c->uniMask, c->allAct, c->entryExec, c->vuni);
                if (c->hasTgLocalVcc && c->reducible) tg64StepUnifMask(c, c->now, &c->tgUnifMask, &c->tgSubExec, NULL, 1);
              }
              freeScratch(c);
              k += (uint32_t)(cnt - 1);
              continue;
            }
          }
        }
      }
      c->inPolyOp = (c->pass == PASS_REGS) && isPolyMaskOp(c, c->now, NULL, NULL, NULL, NULL, NULL);
      c->vfUpdated = 0;
      const Inst *i = &c->now->i;
      int copy = c->p->stage == GPU_PIXEL && i->row->enc == E_VOP1 && i->form == FORM_PLAIN &&
                 !strcmp(i->row->name, "v_mov_b32") && instField(i, 0, 9) >= 256 && c->full[R_EXEC];
      uint8_t tag = copy ? c->bary[instField(i, 0, 8)] : 0;
      lower(c);
      if (copy) c->bary[instField(i, 17, 8)] = tag;
      c->inPolyOp = 0;
      if (c->pass == PASS_TEXT && c->fastMath) invalidateVFloat(c, c->now);
      if (c->pass == PASS_TEXT && c->tg64 && c->hasTgLocalVcc && !c->whole && c->reducible) {
        tg64StepUnifMask(c, c->now, &c->tgUnifMask, &c->tgSubExec, NULL, 1);
        freeScratch(c);
      }
    }
  }
  rxPFlush(c);  // MC2-RT-GPU POISON-COMPARE: a cluster ends with its block
  if (c->pass == PASS_TEXT) {
    if (c->inIsland) closeIsland(c); else if (c->guarded) closeGuard(c);
    prehoistBlockExitMem(c, n);
  }
  if (c->pass == PASS_TEXT) {
    memcpy(b->exitConst, c->sconst, sizeof b->exitConst);
    memcpy(b->exitConstOk, c->sconstOk, sizeof b->exitConstOk);
    b->loweredConst = 1;
    b->exitFence = (uint8_t)c->fencePending;
    b->loweredFence = 1;
    b->exitLds = (uint8_t)c->ldsPending;
    b->loweredLds = 1;
  }
}
const char *branchIf(C *c, int n) {
  Block *b = &c->block[n];
  c->now = &c->op[b->first + b->count - 1];
  freeScratch(c);
  if (!isBranch(&c->now->i) || (c->now->i.row->enc == E_SOPP && c->now->i.row->op == 2) || isSetpc(&c->now->i)) return "true";
  int zero = 0;
  unsigned r;
  switch (c->now->i.row->op) {
  case 4: return tmp(c, "!%s", rdScc(c));
  case 5: return rdScc(c);
  case 6: zero = 1; r = R_VCC; break;
  case 7: r = R_VCC; break;
  case 8: zero = 1; r = R_EXEC; break;
  case 9: r = R_EXEC; break;
  default: refuse(c, "branch");
  }
  const char *any;
  if (c->pass == PASS_REGS) any = rdM(c, r);
  else if (c->kind[r] == KIND_M) {
    if (c->pass == PASS_TEXT && !c->whole && !c->dual && (!c->rtLoop || c->rtBranch) && !c->readthrough && !c->rawpages &&
        r == R_EXEC && b->laneExecBranch)
      any = rdM(c, r);
    else if (c->pass == PASS_TEXT && c->tg64 && r == R_EXEC && b->localExecBranch)
      any = tmp(c, "simd_any(%s)", rdM(c, r));
    else if (c->pass == PASS_TEXT && c->tg64 && r == R_VCC && b->localVccBranch == 1) {
      regPut(&c->usesU, R_VCC);
      any = "u106";
    } else if (c->pass == PASS_TEXT && c->tg64 && r == R_VCC && b->localVccBranch == 2) {
      // u106 is proven wave-uniform (identical across both SIMD32 halves), so short-circuiting
      // ANY(m126) when u106 == false skips the barrier identically on both SIMDs and keeps xp_ in lockstep.
      regPut(&c->usesU, R_VCC);
      c->anyMask = 1;
      any = tmp(c, "(u106 && ANY(%s))", execMask(c));
    } else if (c->pass == PASS_TEXT && !c->whole && !c->tg64 && c->hasUniform &&
               (r == R_VCC || r == R_EXEC) && c->uniMask[r]) {
      any = c->dual ? tmp(c, "%s[0]", rdMRaw(c, r)) : rdM(c, r);
    } else
      any = anyOf(c, c->dual ? rdMRaw(c, r) : rdM(c, r));
  }
  else { const char *a = rdN(c, r); any = c->wave64 ? tmp(c, "(%s | %s) != 0u", a, rdN(c, r + 1)) : tmp(c, "%s != 0u", a); }
  return zero ? tmp(c, "!(%s)", any) : tmp(c, "%s", any);
}
static void modeOk(C *c) {
  uint32_t m = c->p->float_mode;
  if (m & ~255u || m & 3 || ((m >> 4 & 3) != 0 && (m >> 4 & 3) != 3)) refuse(c, "float mode 0x%02x: f32 rounding or denormals", m);
  if ((m >> 6 & 3) != 3) refuse(c, "float mode 0x%02x: f16 denormals", m);
  if (c->p->flags & GPU_F_IEEE) refuse(c, "IEEE mode");
  if (!(c->p->flags & GPU_F_DX10_CLAMP)) refuse(c, "DX10_CLAMP off");
}
void setMode(C *c, uint32_t value, unsigned at, unsigned width) {
  if (c->pass == PASS_REGS) return;
  if (at + width > 8) refuse(c, "a mode field past the float bits");
  uint32_t mask = ((1u << width) - 1) << at;
  uint32_t m = ((uint32_t)c->mode & ~(mask | mask << 8)) | (value << at & mask);
  if (m & 3 || (!(m >> 8 & 0x30) && (m >> 4 & 3) != 0 && (m >> 4 & 3) != 3) || (m >> 6 & 3) != 3) refuse(c, "float mode 0x%02x", m & 255);
  c->mode = (int)m;
}
static void assemble(C *c, Text *t) {
  rtDropLds(c);
  rtMoreAll(c);
  if (c->rtNative) {   // the counts stand in the text, so a dump says what was rewritten and why the rest was not
    textAdd(t, "// rt rule: reads guessed: instance %d, triangle %d; left to the look-up: scalar address %d, not a node's word %d, before a loop %d\n", c->rtHits.taken[0], c->rtHits.taken[1],
            c->rtHits.kept[RT_HIT_BASE], c->rtHits.kept[RT_HIT_WORD], c->rtHits.kept[RT_HIT_EARLY]);
    // The second trace after a refused hit stays: the first is widened below the ray's start and the program may refuse by distance, and which of several triangles at one distance comes first isn't defined.
    textAdd(t, "// rt rule: loops %u, second trace after a refusal kept in %u\n", c->usesHwRt, c->usesHwRt);
  }
  // Proven-uniform values (strict draw-uniform in PS/VS, wave-uniform in CS/MS) are already
  // dynamically uniform across the simdgroup; emitting simd_broadcast_first() injects hundreds
  // of un-folded convergent barriers on Metal 4 / AGX (measured +82% regression on pipe=129873).
  if (c->p->stage == GPU_VERTEX) {
    textAdd(t, "#define XN_VERTEX_STAGE 1\n#define G_IS_FIRST true\n");
  } else {
    textAdd(t, "#define G_IS_FIRST simd_is_first()\n");
  }
  textAdd(t, "%s", (c->body.n < 512u * 1024u && !c->usesCode) ? "#define XN_AI __attribute__((always_inline))\n" : "#define XN_AI\n");
  textAdd(t, "%s%s", gpucApprox, gpucPrelude);
  if (c->usesCode && c->usesMemory) {
    textAdd(t, "#define CODE %uu\nconstant uint code_[] = {", c->p->words);
    for (uint32_t k = 0; k < c->p->words; k++) textAdd(t, "%s0x%x", k % 16 ? "," : k ? ",\n" : "\n", c->p->code[k]);
    textAdd(t, "};\n");
  }
  if (c->rawpages && c->usesRawMark)  // RP_HP: a fragment helper thread never leads a mark vote (rawpages.c g_rp_vote)
    textAdd(t, "#define RP_HP %s\n%s", c->p->stage == GPU_PIXEL ? "simd_is_helper_thread()" : "false", gpucRawpages);
  if (c->usesMemory) {
    int inline_buf = (c->body.n < 2048u * 1024u);
    int const_smem = c->hasUniform && !c->r.stores_memory && !c->coherent;
    int pure_ro = !c->coherent && !c->shared && !c->r.stores_memory;
    int leaf_inline = (c->body.n < 512u * 1024u && c->p->stage != GPU_MESH && !c->usesCode && !c->readthrough);
    if (const_smem) textAdd(t, "#define XN_CONST_SMEM 1\n");
    if (inline_buf && !c->usesCode) textAdd(t, "#define XN_NOSLOW_SMEM 1\n");
    if (leaf_inline) textAdd(t, "#define XN_LEAF_INLINE 1\n");
    if (c->p->stage == GPU_MESH && c->body.n >= 512u * 1024u) textAdd(t, "#define XN_INLINE_BLOAD_SLOW 1\n");
    textAdd(t, "#define SLOAD_PTR const device uint *\n#define SLOAD_UPTR %s\n#define SLOAD_ATTR inline\n#define BUF_ATTR %s\n#define BLOAD_ATTR %s\n#define BSTORE_ATTR %s\n",
            const_smem ? "const constant uint *" : "const device uint *",
            inline_buf ? "inline" : "__attribute__((noinline, pure)) static",
            inline_buf ? "inline" : (pure_ro ? "__attribute__((noinline, pure)) static" : "__attribute__((noinline)) static"),
            inline_buf ? "inline" : "__attribute__((noinline)) static");
    textAdd(t, "%s", gpucMemory);
    if (c->r.stores_memory) {
      // Strict 64-bit write/atomic address translation: NEVER apply descriptor-heap addr_hi[0]
      // redirect to stores and NEVER write into the shared nowhere zero page. Stray 32-bit/null
      // stores return 0 (skipped); stray atomics sink into the dedicated 64B tail of w.fault+144.
      textAdd(t,
        "inline ulong g_host_w(ulong t, constant gpuEnv &w) {\n"
        "  t &= 0xfffffffffful;\n"
        "  uint band = uint(t >> 30);\n"
        "  if (__builtin_expect((band - 512u) >= 508u, 0)) {\n"
        "#ifdef XN_FAULT_TRAP\n"
        "    if (t != 0ul) {\n"
        "      device atomic_uint *fc = (device atomic_uint *)w.fault + 24;\n"
        "      if (atomic_fetch_add_explicit(fc, 1u, memory_order_relaxed) == 0u) {\n"
        "        device uint *f = (device uint *)w.fault + 24;\n"
        "        f[1] = w.tag;\n"
        "        *(device ulong *)(f + 2) = t;\n"
        "      }\n"
        "    }\n"
        "#endif\n"
        "    return 0ul;\n"
        "  }\n"
        "  return t + ((constant ulong *)w.window)[band];\n"
        "}\n"
        "#ifdef XN_LEAF_INLINE\n"
        "#define XN_W_SLOW inline\n"
        "#else\n"
        "#define XN_W_SLOW __attribute__((noinline)) static\n"
        "#endif\n"
        "XN_W_SLOW ulong g_host_w_slow(ulong t, constant gpuEnv &w) { return g_host_w(t, w); }\n"
        "inline ulong g_host_w_wb(thread const WinBase &wb, ulong off, ulong amask, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(off < ulong(wb.wlimit), 1)) return (wb.host + off) & amask;\n"
        "  return g_host_w_slow((wb.base + off) & amask, w);\n"
        "}\n"
        "inline void g_storew(Buf b, uint k, uint v, constant gpuEnv &w) { if (4u * k + 4u <= b.room) { ulong p = g_host_w((b.at + k * b.step) & ~3ul, w); if (p) *(device uint *)p = v; } }\n"
        "inline void g_storew_h(BufH b, uint k, uint v, constant gpuEnv &w) {\n"
        "  if (4u * k + 4u <= b.room) {\n"
        "    if (__builtin_expect(b.fast, 1)) *(device uint *)((b.host + 4ul * k) & ~3ul) = v;\n"
        "    else { ulong p = g_host_w_slow((b.at + k * b.step) & ~3ul, w); if (p) *(device uint *)p = v; }\n"
        "  }\n"
        "}\n"
        "inline void g_storew_coh(Buf b, uint k, uint v, constant gpuEnv &w) { if (4u * k + 4u <= b.room) { ulong p = g_host_w((b.at + k * b.step) & ~3ul, w); if (p) *(coherent(device) device uint *)p = v; } }\n"
        "inline void g_storew_coh_h(BufH b, uint k, uint v, constant gpuEnv &w) {\n"
        "  if (4u * k + 4u <= b.room) {\n"
        "    if (__builtin_expect(b.fast, 1)) *(coherent(device) device uint *)((b.host + 4ul * k) & ~3ul) = v;\n"
        "    else { ulong p = g_host_w_slow((b.at + k * b.step) & ~3ul, w); if (p) *(coherent(device) device uint *)p = v; }\n"
        "  }\n"
        "}\n"
        "XN_W_SLOW void g_storew_x2_slow(Buf b, uint2 v, constant gpuEnv &w) { g_storew(b, 0u, v.x, w); g_storew(b, 1u, v.y, w); }\n"
        "XN_W_SLOW void g_storew_x3_slow(Buf b, uint3 v, constant gpuEnv &w) { g_storew(b, 0u, v.x, w); g_storew(b, 1u, v.y, w); g_storew(b, 2u, v.z, w); }\n"
        "XN_W_SLOW void g_storew_x4_slow(Buf b, uint4 v, constant gpuEnv &w) { g_storew(b, 0u, v.x, w); g_storew(b, 1u, v.y, w); g_storew(b, 2u, v.z, w); g_storew(b, 3u, v.w, w); }\n"
        "inline void g_storew_x2(Buf b, uint2 v, constant gpuEnv &w) {\n"
        "  if (b.step == 4u && 8u <= b.room && g_in_aperture(b.at + 4ul)) {\n"
        "    ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; }\n"
        "  } else g_storew_x2_slow(b, v, w);\n"
        "}\n"
        "inline void g_storew_x3(Buf b, uint3 v, constant gpuEnv &w) {\n"
        "  if (b.step == 4u && 12u <= b.room && g_in_aperture(b.at + 8ul)) {\n"
        "    ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; }\n"
        "  } else g_storew_x3_slow(b, v, w);\n"
        "}\n"
        "inline void g_storew_x4(Buf b, uint4 v, constant gpuEnv &w) {\n"
        "  if (b.step == 4u && 16u <= b.room && g_in_aperture(b.at + 12ul)) {\n"
        "    ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; }\n"
        "  } else g_storew_x4_slow(b, v, w);\n"
        "}\n"
        "inline void g_storew_x2_h(BufH b, uint2 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(b.fast && 8u <= b.room, 1)) { device uint *p = (device uint *)(b.host & ~3ul); p[0] = v.x; p[1] = v.y; }\n"
        "  else g_storew_x2_slow(g_as_buf(b), v, w);\n"
        "}\n"
        "inline void g_storew_x3_h(BufH b, uint3 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(b.fast && 12u <= b.room, 1)) { device uint *p = (device uint *)(b.host & ~3ul); p[0] = v.x; p[1] = v.y; p[2] = v.z; }\n"
        "  else g_storew_x3_slow(g_as_buf(b), v, w);\n"
        "}\n"
        "inline void g_storew_x4_h(BufH b, uint4 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(b.fast && 16u <= b.room, 1)) { device uint *p = (device uint *)(b.host & ~3ul); p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; }\n"
        "  else g_storew_x4_slow(g_as_buf(b), v, w);\n"
        "}\n"
        "inline void g_storew_x2_coh(Buf b, uint2 v, constant gpuEnv &w) {\n"
        "  if (b.step == 4u && 8u <= b.room && g_in_aperture(b.at + 4ul)) {\n"
        "    ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; }\n"
        "  } else { g_storew_coh(b, 0u, v.x, w); g_storew_coh(b, 1u, v.y, w); }\n"
        "}\n"
        "inline void g_storew_x3_coh(Buf b, uint3 v, constant gpuEnv &w) {\n"
        "  if (b.step == 4u && 12u <= b.room && g_in_aperture(b.at + 8ul)) {\n"
        "    ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; }\n"
        "  } else { g_storew_coh(b, 0u, v.x, w); g_storew_coh(b, 1u, v.y, w); g_storew_coh(b, 2u, v.z, w); }\n"
        "}\n"
        "inline void g_storew_x4_coh(Buf b, uint4 v, constant gpuEnv &w) {\n"
        "  if (b.step == 4u && 16u <= b.room && g_in_aperture(b.at + 12ul)) {\n"
        "    ulong pa = g_host_w(b.at & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; }\n"
        "  } else { g_storew_coh(b, 0u, v.x, w); g_storew_coh(b, 1u, v.y, w); g_storew_coh(b, 2u, v.z, w); g_storew_coh(b, 3u, v.w, w); }\n"
        "}\n"
        "inline void g_storew_x2_coh_h(BufH b, uint2 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(b.fast && 8u <= b.room, 1)) { coherent(device) device uint *p = (coherent(device) device uint *)(b.host & ~3ul); p[0] = v.x; p[1] = v.y; }\n"
        "  else g_storew_x2_coh(g_as_buf(b), v, w);\n"
        "}\n"
        "inline void g_storew_x3_coh_h(BufH b, uint3 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(b.fast && 12u <= b.room, 1)) { coherent(device) device uint *p = (coherent(device) device uint *)(b.host & ~3ul); p[0] = v.x; p[1] = v.y; p[2] = v.z; }\n"
        "  else g_storew_x3_coh(g_as_buf(b), v, w);\n"
        "}\n"
        "inline void g_storew_x4_coh_h(BufH b, uint4 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(b.fast && 16u <= b.room, 1)) { coherent(device) device uint *p = (coherent(device) device uint *)(b.host & ~3ul); p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; }\n"
        "  else g_storew_x4_coh(g_as_buf(b), v, w);\n"
        "}\n"
        "XN_W_SLOW void g_bstore1_bd_slow(uint4 d, uint i, uint o, uint s, uint l, uint v, constant gpuEnv &w) { g_storew(g_buf_in(d, i, o, s, l), 0u, v, w); }\n"
        "XN_W_SLOW void g_bstore2_bd_slow(uint4 d, uint i, uint o, uint s, uint l, uint2 v, constant gpuEnv &w) { g_storew_x2(g_buf_in(d, i, o, s, l), v, w); }\n"
        "XN_W_SLOW void g_bstore3_bd_slow(uint4 d, uint i, uint o, uint s, uint l, uint3 v, constant gpuEnv &w) { g_storew_x3(g_buf_in(d, i, o, s, l), v, w); }\n"
        "XN_W_SLOW void g_bstore4_bd_slow(uint4 d, uint i, uint o, uint s, uint l, uint4 v, constant gpuEnv &w) { g_storew_x4(g_buf_in(d, i, o, s, l), v, w); }\n"
        "BSTORE_ATTR void g_bstore1_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, uint v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 4ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
        "    ulong rel = ulong(i) * bd.stride + o;\n"
        "    ((device uint *)(bd.host & ~3ul))[(uint(rel) + (uint(bd.host) & 3u)) >> 2] = v; return;\n"
        "  }\n"
        "  g_bstore1_bd_slow(bd.d, i, o, s, l, v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore2_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, uint2 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 8ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
        "    ulong rel = ulong(i) * bd.stride + o;\n"
        "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2); p[0] = v.x; p[1] = v.y; return;\n"
        "  }\n"
        "  g_bstore2_bd_slow(bd.d, i, o, s, l, v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore3_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, uint3 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 12ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
        "    ulong rel = ulong(i) * bd.stride + o;\n"
        "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2); p[0] = v.x; p[1] = v.y; p[2] = v.z; return;\n"
        "  }\n"
        "  g_bstore3_bd_slow(bd.d, i, o, s, l, v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore4_bd(thread const BufDesc &bd, uint i, uint o, uint s, uint l, uint4 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(i < bd.fast_cnt && ulong(o) + 16ul <= ulong(bd.fast_olim) && s == 0u, 1)) {\n"
        "    ulong rel = ulong(i) * bd.stride + o;\n"
        "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((uint(rel) + (uint(bd.host) & 3u)) >> 2); p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; return;\n"
        "  }\n"
        "  g_bstore4_bd_slow(bd.d, i, o, s, l, v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore1_bd(thread const BufDesc &bd, uint o, uint s, uint l, uint v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 4ul <= ulong(bd.fast_olim), 1)) {\n"
        "    uint rel = s + o;\n"
        "    ((device uint *)(bd.host & ~3ul))[(rel + (uint(bd.host) & 3u)) >> 2] = v; return;\n"
        "  }\n"
        "  g_bstore1_bd_slow(bd.d, 0u, o, s, l, v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore2_bd(thread const BufDesc &bd, uint o, uint s, uint l, uint2 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 8ul <= ulong(bd.fast_olim), 1)) {\n"
        "    uint rel = s + o;\n"
        "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((rel + (uint(bd.host) & 3u)) >> 2); p[0] = v.x; p[1] = v.y; return;\n"
        "  }\n"
        "  g_bstore2_bd_slow(bd.d, 0u, o, s, l, v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore3_bd(thread const BufDesc &bd, uint o, uint s, uint l, uint3 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 12ul <= ulong(bd.fast_olim), 1)) {\n"
        "    uint rel = s + o;\n"
        "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((rel + (uint(bd.host) & 3u)) >> 2); p[0] = v.x; p[1] = v.y; p[2] = v.z; return;\n"
        "  }\n"
        "  g_bstore3_bd_slow(bd.d, 0u, o, s, l, v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore4_bd(thread const BufDesc &bd, uint o, uint s, uint l, uint4 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect((bd.fast_cnt == 0u || s == 0u) && ulong(s) + ulong(o) + 16ul <= ulong(bd.fast_olim), 1)) {\n"
        "    uint rel = s + o;\n"
        "    device uint *p = ((device uint *)(bd.host & ~3ul)) + ((rel + (uint(bd.host) & 3u)) >> 2); p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; return;\n"
        "  }\n"
        "  g_bstore4_bd_slow(bd.d, 0u, o, s, l, v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore1_coh_bd(thread const BufDesc &bd, uint index, uint offset, uint soffset, uint lane, uint v, constant gpuEnv &w) {\n"
        "  BufH b = g_buf_h(bd, index, offset, soffset, lane);\n"
        "  if (4u <= b.room) { if (__builtin_expect(b.fast, 1)) *(coherent(device) device uint *)(b.host & ~3ul) = v; else { ulong p = g_host_w_slow(b.at & ~3ul, w); if (p) *(coherent(device) device uint *)p = v; } }\n"
        "}\n"
        "BSTORE_ATTR void g_bstore2_coh_bd(thread const BufDesc &bd, uint index, uint offset, uint soffset, uint lane, uint2 v, constant gpuEnv &w) {\n"
        "  g_storew_x2_coh_h(g_buf_h(bd, index, offset, soffset, lane), v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore3_coh_bd(thread const BufDesc &bd, uint index, uint offset, uint soffset, uint lane, uint3 v, constant gpuEnv &w) {\n"
        "  g_storew_x3_coh_h(g_buf_h(bd, index, offset, soffset, lane), v, w);\n"
        "}\n"
        "BSTORE_ATTR void g_bstore4_coh_bd(thread const BufDesc &bd, uint index, uint offset, uint soffset, uint lane, uint4 v, constant gpuEnv &w) {\n"
        "  g_storew_x4_coh_h(g_buf_h(bd, index, offset, soffset, lane), v, w);\n"
        "}\n"
        "inline void g_vstorew2(ulong t, uint2 v, constant gpuEnv &w) {\n"
        "  if (g_in_aperture(t + 4ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; } }\n"
        "  else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(device uint *)p1 = v.y; }\n"
        "}\n"
        "inline void g_vstorew3(ulong t, uint3 v, constant gpuEnv &w) {\n"
        "  if (g_in_aperture(t + 8ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; } }\n"
        "  else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(device uint *)p1 = v.y; ulong p2 = g_host_w((t + 8ul) & ~3ul, w); if (p2) *(device uint *)p2 = v.z; }\n"
        "}\n"
        "inline void g_vstorew4(ulong t, uint4 v, constant gpuEnv &w) {\n"
        "  if (g_in_aperture(t + 12ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { device uint *p = (device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; } }\n"
        "  else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(device uint *)p1 = v.y; ulong p2 = g_host_w((t + 8ul) & ~3ul, w); if (p2) *(device uint *)p2 = v.z; ulong p3 = g_host_w((t + 12ul) & ~3ul, w); if (p3) *(device uint *)p3 = v.w; }\n"
        "}\n"
        "XN_W_SLOW void g_vstorew2_slow(ulong t, uint2 v, constant gpuEnv &w) { g_vstorew2(t, v, w); }\n"
        "XN_W_SLOW void g_vstorew3_slow(ulong t, uint3 v, constant gpuEnv &w) { g_vstorew3(t, v, w); }\n"
        "XN_W_SLOW void g_vstorew4_slow(ulong t, uint4 v, constant gpuEnv &w) { g_vstorew4(t, v, w); }\n"
        "inline void g_vstorew2_h(thread const WinBase &wb, ulong off, uint2 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(off < ulong(wb.wlimit), 1)) { device uint *p = (device uint *)((wb.host + off) & ~3ul); p[0] = v.x; p[1] = v.y; }\n"
        "  else g_vstorew2_slow(wb.base + off, v, w);\n"
        "}\n"
        "inline void g_vstorew3_h(thread const WinBase &wb, ulong off, uint3 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(off < ulong(wb.wlimit), 1)) { device uint *p = (device uint *)((wb.host + off) & ~3ul); p[0] = v.x; p[1] = v.y; p[2] = v.z; }\n"
        "  else g_vstorew3_slow(wb.base + off, v, w);\n"
        "}\n"
        "inline void g_vstorew4_h(thread const WinBase &wb, ulong off, uint4 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(off < ulong(wb.wlimit), 1)) { device uint *p = (device uint *)((wb.host + off) & ~3ul); p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; }\n"
        "  else g_vstorew4_slow(wb.base + off, v, w);\n"
        "}\n"
        "inline void g_vstorew2_coh(ulong t, uint2 v, constant gpuEnv &w) {\n"
        "  if (g_in_aperture(t + 4ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; } }\n"
        "  else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(coherent(device) device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(coherent(device) device uint *)p1 = v.y; }\n"
        "}\n"
        "inline void g_vstorew3_coh(ulong t, uint3 v, constant gpuEnv &w) {\n"
        "  if (g_in_aperture(t + 8ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; } }\n"
        "  else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(coherent(device) device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(coherent(device) device uint *)p1 = v.y; ulong p2 = g_host_w((t + 8ul) & ~3ul, w); if (p2) *(coherent(device) device uint *)p2 = v.z; }\n"
        "}\n"
        "inline void g_vstorew4_coh(ulong t, uint4 v, constant gpuEnv &w) {\n"
        "  if (g_in_aperture(t + 12ul)) { ulong pa = g_host_w(t & ~3ul, w); if (pa) { coherent(device) device uint *p = (coherent(device) device uint *)pa; p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; } }\n"
        "  else { ulong p0 = g_host_w(t & ~3ul, w); if (p0) *(coherent(device) device uint *)p0 = v.x; ulong p1 = g_host_w((t + 4ul) & ~3ul, w); if (p1) *(coherent(device) device uint *)p1 = v.y; ulong p2 = g_host_w((t + 8ul) & ~3ul, w); if (p2) *(coherent(device) device uint *)p2 = v.z; ulong p3 = g_host_w((t + 12ul) & ~3ul, w); if (p3) *(coherent(device) device uint *)p3 = v.w; }\n"
        "}\n"
        "inline void g_vstorew2_coh_h(thread const WinBase &wb, ulong off, uint2 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(off < ulong(wb.wlimit), 1)) { coherent(device) device uint *p = (coherent(device) device uint *)((wb.host + off) & ~3ul); p[0] = v.x; p[1] = v.y; }\n"
        "  else g_vstorew2_coh(wb.base + off, v, w);\n"
        "}\n"
        "inline void g_vstorew3_coh_h(thread const WinBase &wb, ulong off, uint3 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(off < ulong(wb.wlimit), 1)) { coherent(device) device uint *p = (coherent(device) device uint *)((wb.host + off) & ~3ul); p[0] = v.x; p[1] = v.y; p[2] = v.z; }\n"
        "  else g_vstorew3_coh(wb.base + off, v, w);\n"
        "}\n"
        "inline void g_vstorew4_coh_h(thread const WinBase &wb, ulong off, uint4 v, constant gpuEnv &w) {\n"
        "  if (__builtin_expect(off < ulong(wb.wlimit), 1)) { coherent(device) device uint *p = (coherent(device) device uint *)((wb.host + off) & ~3ul); p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; }\n"
        "  else g_vstorew4_coh(wb.base + off, v, w);\n"
        "}\n"
        "inline void g_storew1(Buf b, uint v, constant gpuEnv &w) { if (1u <= b.room) { ulong p = g_host_w(b.at, w); if (p) *(device uchar *)p = uchar(v); } }\n"
        "inline void g_storew2(Buf b, uint v, constant gpuEnv &w) { if (2u <= b.room) { ulong p = g_host_w(b.at & ~1ul, w); if (p) *(device ushort *)p = ushort(v); } }\n"
        "inline void g_storew1_h(BufH b, uint v, constant gpuEnv &w) {\n"
        "  if (1u <= b.room) { if (__builtin_expect(b.fast, 1)) *(device uchar *)b.host = uchar(v); else { ulong p = g_host_w_slow(b.at, w); if (p) *(device uchar *)p = uchar(v); } }\n"
        "}\n"
        "inline void g_storew2_h(BufH b, uint v, constant gpuEnv &w) {\n"
        "  if (2u <= b.room) { if (__builtin_expect(b.fast, 1)) *(device ushort *)(b.host & ~1ul) = ushort(v); else { ulong p = g_host_w_slow(b.at & ~1ul, w); if (p) *(device ushort *)p = ushort(v); } }\n"
        "}\n"
        "inline void g_storew1_coh(Buf b, uint v, constant gpuEnv &w) { if (1u <= b.room) { ulong p = g_host_w(b.at, w); if (p) *(coherent(device) device uchar *)p = uchar(v); } }\n"
        "inline void g_storew2_coh(Buf b, uint v, constant gpuEnv &w) { if (2u <= b.room) { ulong p = g_host_w(b.at & ~1ul, w); if (p) *(coherent(device) device ushort *)p = ushort(v); } }\n"
        "inline void g_storew1_coh_h(BufH b, uint v, constant gpuEnv &w) {\n"
        "  if (1u <= b.room) { if (__builtin_expect(b.fast, 1)) *(coherent(device) device uchar *)b.host = uchar(v); else { ulong p = g_host_w_slow(b.at, w); if (p) *(coherent(device) device uchar *)p = uchar(v); } }\n"
        "}\n"
        "inline void g_storew2_coh_h(BufH b, uint v, constant gpuEnv &w) {\n"
        "  if (2u <= b.room) { if (__builtin_expect(b.fast, 1)) *(coherent(device) device ushort *)(b.host & ~1ul) = ushort(v); else { ulong p = g_host_w_slow(b.at & ~1ul, w); if (p) *(coherent(device) device ushort *)p = ushort(v); } }\n"
        "}\n");
    }
    if (c->usesBvh) {
      textAdd(t, "#define BVH_ATTR %s\n",
              (c->body.n < 2048u * 1024u) ? "inline" : "__attribute__((noinline)) static");
      textAdd(t,
        "inline bool g_bvh_slab(float3 lo, float3 hi, float3 orig, float3 id, float tmax_in, thread float &tmin_out) {\n"
        "  float3 t0 = (lo - orig) * id, t1 = (hi - orig) * id;\n"
        "  float3 l = precise::min(t0, t1), h = precise::max(t0, t1);\n"
        "  float tmin = precise::max(max3(l.x, l.y, l.z), 0.0f);\n"
        "  float tmax = precise::min(min3(h.x, h.y, h.z), tmax_in);\n"
        "  tmin_out = tmin;\n"
        "  return tmin <= tmax;\n"
        "}\n"
        "inline uint4 g_bvh_finish(uint4 ch, float4 td, uint mask, bool sort) {\n"
        "  if (mask == 0u) return uint4(0xffffffffu);\n"
        "  if (!sort) return ch;\n"
        "  if ((mask & (mask - 1u)) == 0u) {\n"
        "    uint h0 = (mask & 1u) ? ch.x : (mask & 2u) ? ch.y : (mask & 4u) ? ch.z : ch.w;\n"
        "    return uint4(h0, 0xffffffffu, 0xffffffffu, 0xffffffffu);\n"
        "  }\n"
        "  #define BVH_SW(A, B) { bool s_ = td.A > td.B; float ft_ = select(td.A, td.B, s_); td.B = select(td.B, td.A, s_); td.A = ft_; uint ct_ = select(ch.A, ch.B, s_); ch.B = select(ch.B, ch.A, s_); ch.A = ct_; }\n"
        "  BVH_SW(x, y); BVH_SW(z, w);\n"
        "  BVH_SW(x, z); BVH_SW(y, w);\n"
        "  BVH_SW(y, z);\n"
        "  #undef BVH_SW\n"
        "  return ch;\n"
        "}\n"
        "BVH_ATTR uint4 g_bvh_box16(device const uint4 *p4, float tmax_in, float3 orig, float3 inv_dir, bool sort) {\n"
        "  uint4 ch = p4[0];\n"
        "  if (all(ch == uint4(0xffffffffu))) return ch;\n"
        "  uint4 q1 = p4[1], q2 = p4[2], q3 = p4[3];\n"
        "  half4 h0 = as_type<half4>(q1.xy), h1 = as_type<half4>(q1.zw), h2 = as_type<half4>(q2.xy);\n"
        "  half4 h3 = as_type<half4>(q2.zw), h4 = as_type<half4>(q3.xy), h5 = as_type<half4>(q3.zw);\n"
        "  half3 lo0 = h0.xyz, hi0 = half3(h0.w, h1.xy);\n"
        "  half3 lo1 = half3(h1.zw, h2.x), hi1 = h2.yzw;\n"
        "  half3 lo2 = h3.xyz, hi2 = half3(h3.w, h4.xy);\n"
        "  half3 lo3 = half3(h4.zw, h5.x), hi3 = h5.yzw;\n"
        "  float t0_ = INFINITY, t1_ = INFINITY, t2_ = INFINITY, t3_ = INFINITY;\n"
        "  bool m0 = (ch.x != 0xffffffffu) && all(lo0 <= hi0) && g_bvh_slab(float3(lo0), float3(hi0), orig, inv_dir, tmax_in, t0_);\n"
        "  bool m1 = (ch.y != 0xffffffffu) && all(lo1 <= hi1) && g_bvh_slab(float3(lo1), float3(hi1), orig, inv_dir, tmax_in, t1_);\n"
        "  bool m2 = (ch.z != 0xffffffffu) && all(lo2 <= hi2) && g_bvh_slab(float3(lo2), float3(hi2), orig, inv_dir, tmax_in, t2_);\n"
        "  bool m3 = (ch.w != 0xffffffffu) && all(lo3 <= hi3) && g_bvh_slab(float3(lo3), float3(hi3), orig, inv_dir, tmax_in, t3_);\n"
        "  uint4 out = select(uint4(0xffffffffu), ch, bool4(m0, m1, m2, m3));\n"
        "  float4 td = select(float4(INFINITY), float4(t0_, t1_, t2_, t3_), bool4(m0, m1, m2, m3));\n"
        "  uint mask = (m0 ? 1u : 0u) | (m1 ? 2u : 0u) | (m2 ? 4u : 0u) | (m3 ? 8u : 0u);\n"
        "  return g_bvh_finish(out, td, mask, sort);\n"
        "}\n"
        "BVH_ATTR uint4 g_bvh_box32(device const uint4 *p4, float tmax_in, float3 orig, float3 inv_dir, bool sort) {\n"
        "  uint4 ch = p4[0];\n"
        "  if (all(ch == uint4(0xffffffffu))) return ch;\n"
        "  uint4 out = uint4(0xffffffffu); float4 td = float4(INFINITY); uint mask = 0u;\n"
        "  if ((ch.x & ch.y) != 0xffffffffu) {\n"
        "    uint4 q1 = p4[1], q2 = p4[2], q3 = p4[3];\n"
        "    float3 lo0 = as_type<float3>(q1.xyz), hi0 = as_type<float3>(uint3(q1.w, q2.xy));\n"
        "    float3 lo1 = as_type<float3>(uint3(q2.zw, q3.x)), hi1 = as_type<float3>(q3.yzw);\n"
        "    float t0_ = INFINITY, t1_ = INFINITY;\n"
        "    bool m0 = (ch.x != 0xffffffffu) && all(lo0 <= hi0) && g_bvh_slab(lo0, hi0, orig, inv_dir, tmax_in, t0_);\n"
        "    bool m1 = (ch.y != 0xffffffffu) && all(lo1 <= hi1) && g_bvh_slab(lo1, hi1, orig, inv_dir, tmax_in, t1_);\n"
        "    out.x = select(0xffffffffu, ch.x, m0); td.x = select(INFINITY, t0_, m0);\n"
        "    out.y = select(0xffffffffu, ch.y, m1); td.y = select(INFINITY, t1_, m1);\n"
        "    mask |= (m0 ? 1u : 0u) | (m1 ? 2u : 0u);\n"
        "  }\n"
        "  if ((ch.z & ch.w) != 0xffffffffu) {\n"
        "    uint4 q4 = p4[4], q5 = p4[5], q6 = p4[6];\n"
        "    float3 lo2 = as_type<float3>(q4.xyz), hi2 = as_type<float3>(uint3(q4.w, q5.xy));\n"
        "    float3 lo3 = as_type<float3>(uint3(q5.zw, q6.x)), hi3 = as_type<float3>(q6.yzw);\n"
        "    float t2_ = INFINITY, t3_ = INFINITY;\n"
        "    bool m2 = (ch.z != 0xffffffffu) && all(lo2 <= hi2) && g_bvh_slab(lo2, hi2, orig, inv_dir, tmax_in, t2_);\n"
        "    bool m3 = (ch.w != 0xffffffffu) && all(lo3 <= hi3) && g_bvh_slab(lo3, hi3, orig, inv_dir, tmax_in, t3_);\n"
        "    out.z = select(0xffffffffu, ch.z, m2); td.z = select(INFINITY, t2_, m2);\n"
        "    out.w = select(0xffffffffu, ch.w, m3); td.w = select(INFINITY, t3_, m3);\n"
        "    mask |= (m2 ? 4u : 0u) | (m3 ? 8u : 0u);\n"
        "  }\n"
        "  return g_bvh_finish(out, td, mask, sort);\n"
        "}\n"
        "BVH_ATTR uint4 g_bvh_tri(device const uint4 *p4, uint ntype, float tmax_in, float3 orig, float3 dir) {\n"
        "  uint4 q0 = p4[0], q1 = p4[1], q2 = p4[2], q3 = p4[3];\n"
        "  float3 a0 = as_type<float3>(q0.xyz), a1 = as_type<float3>(uint3(q0.w, q1.xy));\n"
        "  float3 a2 = as_type<float3>(uint3(q1.zw, q2.x)), a3 = as_type<float3>(q2.yzw), a4 = as_type<float3>(q3.xyz);\n"
        "  float3 v0 = (ntype == 0u) ? a0 : (ntype == 1u) ? a1 : a2;\n"
        "  float3 v1 = (ntype == 0u) ? a1 : (ntype <= 2u) ? a3 : a4;\n"
        "  float3 v2 = (ntype <= 1u) ? a2 : (ntype == 2u) ? a4 : a0;\n"
        "  float3 e1 = v1 - v0, e2 = v2 - v0, s = orig - v0;\n"
        "  float3 p3 = cross(dir, e2);\n"
        "  float det = dot(e1, p3), u = dot(s, p3);\n"
        "  uint sb = as_type<uint>(det) & 0x80000000u;\n"
        "  float ad = as_type<float>(as_type<uint>(det) ^ sb), su = as_type<float>(as_type<uint>(u) ^ sb);\n"
        "  if (ad > 0.0f && su >= 0.0f && su <= ad) {\n"
        "    float3 q = cross(s, e1);\n"
        "    float v = dot(dir, q), t = dot(e2, q);\n"
        "    float sv = as_type<float>(as_type<uint>(v) ^ sb), st = as_type<float>(as_type<uint>(t) ^ sb);\n"
        "    if (sv >= 0.0f && (su + sv) <= ad && st >= 0.0f && st <= tmax_in * ad) {\n"
        "      uint id = q3.w >> (8u * ntype), b0 = id & 3u, b1 = (id >> 2u) & 3u;\n"
        "      float w0 = det - u - v;\n"
        "      float r0 = b0 == 0u ? w0 : b0 == 1u ? u : b0 == 2u ? v : 0.0f;\n"
        "      float r1 = b1 == 0u ? w0 : b1 == 1u ? u : b1 == 2u ? v : 0.0f;\n"
        "      return as_type<uint4>(float4(t, det, r0, r1));\n"
        "    }\n"
        "  }\n"
        "  return as_type<uint4>(float4(INFINITY, 1.0f, 0.0f, 0.0f));\n"
        "}\n"
        "inline uint4 g_bvh_intersect(ulong node_ptr, ulong base, bool sort, float tmax_in, float3 orig, float3 dir, float3 inv_dir, constant ulong *win) {\n"
        "  uint ntype = uint(node_ptr & 7ul);\n"
        "  if (ntype >= 6u) return uint4(0xffffffffu);\n"
        "  ulong addr = (base + ((node_ptr & ~7ul) << 3)) & 0xfffffffffful;\n"
        "  uint band = uint(addr >> 30);\n"
        "  if (band < 4u) return ntype < 4u ? as_type<uint4>(float4(INFINITY, 1.0f, 0.0f, 0.0f)) : uint4(0xffffffffu);\n"
        "  device const uint4 *p4 = (device const uint4 *)(addr + win[band]);\n"
        "  if (ntype == 4u) return g_bvh_box16(p4, tmax_in, orig, inv_dir, sort);\n"
        "  if (ntype == 5u) return g_bvh_box32(p4, tmax_in, orig, inv_dir, sort);\n"
        "  return g_bvh_tri(p4, ntype, tmax_in, orig, dir);\n"
        "}\n");
    }
    if (c->usesDesc32Smem) {
      // Unhoisted inline 32-bit descriptor-heap fast-path loaders strictly for CFG-proven s_hi == 0
      // non-coherent uniform s_load_dword* (eliminating noinline g_host_32bit calls). Dereferences
      // strictly through SLOAD_UPTR: const constant uint * ONLY on read-only shaders (!stores_memory
      // && !coherent), and const device uint * on all storing shaders (K2 alias soundness against
      // full-width g_host_w() stores). Any boundary/OOB/40-bit/CODE(0xc5) address falls back to slow.
      textAdd(t,
        "inline ulong g_host_desc32(ulong a, uint bytes, constant gpuEnv &w) {\n"
        "  if (__builtin_expect((a >> 32) != 0ul || a < 0x1000ul, 0)) return 0ul;\n"
        "  bool hs = (w.addr_hi[1] != 0u && w.pad1 != 0u && w.addr_hi[1] != w.addr_hi[0]);\n"
        "  if (__builtin_expect(hs && (w.pad1 & 3u) != 0u, 0)) return 0ul;\n"
        "  ulong slo = ulong(w.pad1), shi = (slo + 0x10000ul < 0x100000000ul) ? (slo + 0x10000ul) : 0x100000000ul;\n"
        "  bool is = hs && a >= slo && a < shi;\n"
        "  uint hi = is ? w.addr_hi[1] : w.addr_hi[0];\n"
        "  if (__builtin_expect(hi == 0u || hi >= 0x100u, 0)) return 0ul;\n"
        "  ulong end32 = is ? shi : ((hs && a < slo) ? slo : 0x100000000ul);\n"
        "  if (__builtin_expect(ulong(bytes) > end32 - a || ulong(bytes) > 0x40000000ul - (a & 0x3ffffffful), 0)) return 0ul;\n"
        "  ulong m2 = a | (ulong(hi) << 32); uint b2 = uint(m2 >> 30);\n"
        "  if (__builtin_expect((b2 - 512u) >= 508u, 0)) return 0ul;\n"
        "  return m2 + ((constant ulong *)w.window)[b2];\n"
        "}\n"
        "SLOAD_ATTR uint g_sload1_d32u(ulong a, constant gpuEnv &w) {\n"
        "  a = G_UNIF64(a) & ~3ul;\n"
        "  ulong h = g_host_desc32(a, 4u, w);\n"
        "#if defined(XN_NOSLOW_SMEM) && !defined(CODE)\n"
        "  return *(SLOAD_UPTR)(__builtin_expect(h != 0ul, 1) ? h : g_host(a, w));\n"
        "#else\n"
        "  return __builtin_expect(h != 0ul, 1) ? *(SLOAD_UPTR)h : g_word_slow(a, w);\n"
        "#endif\n"
        "}\n"
        "SLOAD_ATTR uint2 g_sload2_d32u(ulong a, constant gpuEnv &w) {\n"
        "  a = G_UNIF64(a) & ~3ul;\n"
        "  ulong h = g_host_desc32(a, 8u, w);\n"
        "#if defined(XN_NOSLOW_SMEM) && !defined(CODE)\n"
        "  SLOAD_UPTR p = (SLOAD_UPTR)(__builtin_expect(h != 0ul, 1) ? h : g_host(a, w));\n"
        "  return uint2(p[0], p[1]);\n"
        "#else\n"
        "  if (__builtin_expect(h != 0ul, 1)) { SLOAD_UPTR p = (SLOAD_UPTR)h; return uint2(p[0], p[1]); }\n"
        "  return g_sload2_slow(a, w);\n"
        "#endif\n"
        "}\n"
        "SLOAD_ATTR uint4 g_sload4_d32u(ulong a, constant gpuEnv &w) {\n"
        "  a = G_UNIF64(a) & ~3ul;\n"
        "  ulong h = g_host_desc32(a, 16u, w);\n"
        "#if defined(XN_NOSLOW_SMEM) && !defined(CODE)\n"
        "  SLOAD_UPTR p = (SLOAD_UPTR)(__builtin_expect(h != 0ul, 1) ? h : g_host(a, w));\n"
        "  return uint4(p[0], p[1], p[2], p[3]);\n"
        "#else\n"
        "  if (__builtin_expect(h != 0ul, 1)) { SLOAD_UPTR p = (SLOAD_UPTR)h; return uint4(p[0], p[1], p[2], p[3]); }\n"
        "  return g_sload4_slow(a, w);\n"
        "#endif\n"
        "}\n"
        "SLOAD_ATTR U4x2 g_sload8_d32u(ulong a, constant gpuEnv &w) {\n"
        "  a = G_UNIF64(a) & ~3ul;\n"
        "  ulong h = g_host_desc32(a, 32u, w);\n"
        "#if defined(XN_NOSLOW_SMEM) && !defined(CODE)\n"
        "  SLOAD_UPTR p = (SLOAD_UPTR)(__builtin_expect(h != 0ul, 1) ? h : g_host(a, w));\n"
        "  return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])};\n"
        "#else\n"
        "  if (__builtin_expect(h != 0ul, 1)) { SLOAD_UPTR p = (SLOAD_UPTR)h; return U4x2{uint4(p[0], p[1], p[2], p[3]), uint4(p[4], p[5], p[6], p[7])}; }\n"
        "  return g_sload8_slow(a, w);\n"
        "#endif\n"
        "}\n");
    }
    // Without a lowered loop, or with a variant the native helpers do not cover, a made-up root would send a software walk into an empty structure
    if (c->rtNative && (!c->usesHwRt || c->dual || c->readthrough || c->rawpages)) refuse(c, "rt-native: %s", !c->usesHwRt ? "no lowered ray loop" : "unsupported variant");
    if (c->usesHwRt) {
      if (c->readthrough && !c->rxCount)  // MC2-RT-GPU: g_rt_fill_cand checks its candidate read (rawpages.c rpRt); defined with the rx helpers
        textAdd(t, "__attribute__((noinline)) static void g_rx_bvh(ulong va, uint span, constant gpuEnv &w);\n");
      rtEmitHelpers(c, t);
    }
  }
  if (c->usesFormats) {
    int inline_fmt = (c->body.n < 2048u * 1024u);
    int pure_ro = !c->coherent && !c->shared && !c->r.stores_memory;
    textAdd(t, "#define FMT_ATTR %s\n#define FMT_WATTR %s\n%s",
            inline_fmt ? "inline" : (pure_ro ? "__attribute__((noinline, pure)) static" : "__attribute__((noinline)) static"),
            inline_fmt ? "inline" : "__attribute__((noinline)) static",
            c->rtNative || c->putDirect ? "" : gpucFormats);
    if (c->rtNative || c->putDirect) rtQuickPut(c, t);
  }
  rxEmitHelpers(c, t);  // MC2-RT-GPU: no text unless the variant is on and a raw read site called rx*
  if (c->usesViews || c->usesSamplers) {
    int img_pure = !c->coherent && !c->shared && !c->r.stores_image;
    int leaf_inline_img = (c->body.n < 512u * 1024u && c->p->stage != GPU_MESH && !c->usesCode && !c->readthrough);
    textAdd(t, "#define COMMA ,\n#define VIEW_ATTR inline\n#define IMG_LD_ATTR %s\n%s",
            leaf_inline_img ? "inline" : (img_pure ? "__attribute__((noinline, pure)) static" : "__attribute__((noinline)) static"),
            gpucImages);
  }
  switch (c->p->stage) {
  case GPU_COMPUTE: computePrologue(c, t), computeEpilogue(c, t); break;
  case GPU_PIXEL: pixelPrologue(c, t), pixelEpilogue(c, t); break;
  case GPU_VERTEX: vertexPrologue(c, t), vertexEpilogue(c, t); break;
  case GPU_MESH: meshPrologue(c, t), meshEpilogue(c, t); break;
  default: refuse(c, "a stage that is not built yet");
  }
}
static void freeC(C *c) {
  laneTreeFree(c);
  freeScratch(c);
  for (int k = 0; k < c->nblock; k++) free(c->block[k].prev);
  free(c->block), free(c->op), free(c->order), free(c->body.p), free(c->decl.p), free(c->more.p), free(c->opLiveFence), free(c->opBarFlags), free(c->opSmemDesc32), free(c->opStated), free(c->opPureUnguard), free(c->rtFollow), free(c->opLiveV), free(c->opKillsV), free(c->opV), free(c->blkInVfb), free(c->blkInVfl), free(c->blkInUniMask), free(c->blkInAllAct), free(c->blkInEntryExec), free(c->blkInVuni);
}
int loadWaitsPlant;   // only for the unit test: leaves one check out (1 loads beside stores, 2 pictures read beside written, 3 atomics with an answer, 4 the wait for stores)
int atomicReturns(const Inst *i) {
  if (loadWaitsPlant == 3) return 0;
  int e = i->row->enc;
  return e == E_MUBUF || e == E_MTBUF ? (int)instField(i, 14, 1) : e == E_MIMG ? (int)instField(i, 13, 1) : (int)instField(i, 16, 1);
}
// Which memory work a wait looks at (RDNA2): vmcnt counts loads and atomics that return a value, vscnt stores and atomics that don't. A plain s_waitcnt therefore says only "my loads are
// here"; it never orders a store against another lane. That is the business of s_waitcnt_vscnt and s_barrier, which keep their fences. A lane's own writes stay in order for itself.
// So a write alone needs no fence at a plain wait. The one way to tell: the lanes of a console wave go in step, and a program (336fafeb moves memory) may read what a neighbour in its wave
// has just written, without saying so. Hence only programs that never read back what they store: no way through the program leads from a buffer store to a buffer load, none from an image write to an
// image load. (Metal also wants a fence before a thread reads an image it wrote; those programs keep theirs with this.) Only where asked for: GPU_F_PROVEN, not in the ray shaders of the Metal scene.
enum { WROTE_BUFFER = 1, WROTE_IMAGE = 2, READS_BUFFER = 4, READS_IMAGE = 8 };
static int storeOrLoad(const Inst *i) {
  const char *n = i->row->name;
  const int e = i->row->enc;
  if (e == E_MIMG) {
    if (!strncmp(n, "image_atomic_", 13)) return WROTE_IMAGE | (atomicReturns(i) ? READS_IMAGE : 0);
    return !strncmp(n, "image_store", 11) ? WROTE_IMAGE : !strncmp(n, "image_load", 10) ? READS_IMAGE : 0;
  }
  if ((e != E_MUBUF && e != E_MTBUF && e != E_FLAT_GLBL && e != E_FLAT) || strstr(n, "atomic_")) return 0;
  return strstr(n, "store_") ? WROTE_BUFFER : strstr(n, "load_") ? READS_BUFFER : 0;
}
static int waitsForLoadsOnly(const C *c) {
  if (!(c->p->flags & GPU_F_PROVEN) || (c->p->stage != GPU_COMPUTE && c->p->stage != GPU_PIXEL) || c->rtNative) return 0;
  uint8_t *out = calloc((size_t)c->nblock + 1u, 1);   // what has been written where a block ends
  int ok = out != NULL;
  for (int more = 1; ok && more;) {
    more = 0;
    for (int oi = 0; ok && oi < c->norder; oi++) {
      const Block *b = &c->block[c->order[oi]];
      uint8_t w = 0;
      for (int p = 0; p < b->nprev; p++) w |= out[b->prev[p]];
      for (uint32_t k = 0; ok && k < b->count; k++) {
        const int m = storeOrLoad(&c->op[b->first + k].i);
        ok = !(m >> 2 & w) || (loadWaitsPlant == 1 && m == READS_BUFFER) || (loadWaitsPlant == 2 && m == READS_IMAGE);
        w |= (uint8_t)(m & 3);
      }
      if (w != out[c->order[oi]]) { out[c->order[oi]] = w; more = 1; }
      if (ok && !b->nnext && b->count && isSetpc(&c->op[b->first + b->count - 1u].i)) ok = !w;   // the program goes on where we do not see it
    }
  }
  free(out);
  return ok;
}
static void fenceOpEffects(const C *c, const Inst *i, uint8_t *gen, uint8_t *kill, uint8_t *use) {
  *gen = 0; *kill = 0; *use = 0;
  int e = i->row->enc;
  const char *n = i->row->name;
  if (e == E_MUBUF || e == E_MTBUF) {
    unsigned glc = instField(i, 14, 1), dlc = instField(i, 15, 1);
    if (strstr(n, "atomic_")) { *gen |= (uint8_t)atomicPends(c, i); *use |= 3; }
    else if (strstr(n, "store_")) {
      if (glc || dlc) { *gen |= 1; *use |= 3; }
      else if (c->shared) { *gen |= 1; *use |= 2; }
    } else if (strstr(n, "load_")) {
      if (glc || dlc) { *gen |= 2; *use |= 2; }
      else if (c->shared) { *use |= 2; }
    }
  } else if (e == E_FLAT_GLBL) {
    unsigned glc = instField(i, 16, 1), dlc = instField(i, 12, 1);
    if (strstr(n, "atomic_")) { *gen |= (uint8_t)atomicPends(c, i); *use |= 3; }
    else if (strstr(n, "store_")) {
      if (glc || dlc) { *gen |= 1; *use |= 3; }
      else if (c->shared) { *gen |= 1; *use |= 2; }
    } else if (strstr(n, "load_")) {
      if (glc || dlc) { *gen |= 2; *use |= 2; }
      else if (c->shared) { *use |= 2; }
    }
  } else if (e == E_FLAT) {
    unsigned glc = instField(i, 16, 1), dlc = instField(i, 12, 1);
    if (strstr(n, "atomic_")) { *gen |= (uint8_t)atomicPends(c, i); *use |= 3; }
    else if (strstr(n, "store_")) {
      if (glc || dlc) { *gen |= 1; *use |= 3; }
      else if (c->shared) { *gen |= 1; *use |= 2; }
    } else if (strstr(n, "load_")) {
      if (glc || dlc) { *gen |= 2; *use |= 2; }
      else if (c->shared) { *use |= 2; }
    }
  } else if (e == E_SMEM) {
    unsigned glc = instField(i, 16, 1), dlc = instField(i, 14, 1);
    if (strstr(n, "load")) {
      if (glc || dlc) { *gen |= 2; *use |= 2; }
      else if (c->shared) { *use |= 2; }
    }
  } else if (e == E_MIMG) {
    unsigned glc = instField(i, 13, 1), dlc = instField(i, 7, 1);
    if (!strncmp(n, "image_atomic_", 13)) { *gen |= (uint8_t)(4 | atomicPends(c, i)); *use |= 7; }
    else if (!strcmp(n, "image_store")) {
      *gen |= (uint8_t)(4 | ((c->shared || glc || dlc) ? 1 : 0));
      if (glc || dlc) *use |= 3;
      else if (c->shared) *use |= 2;
    } else if (!strcmp(n, "image_load") || !strcmp(n, "image_load_mip")) { if (glc || dlc) *gen |= 2; *use |= 6; }
    else if (!strncmp(n, "image_sample", 12) || !strncmp(n, "image_gather", 12)) { *use |= 6; }
  } else if (e == E_SOPP) {
    if (!strcmp(n, "s_barrier")) *use |= 4;
    else if (!strcmp(n, "s_waitcnt")) { unsigned w = instField(i, 0, 16); if (!(w & 15) && !(w >> 14 & 3)) *kill |= (uint8_t)waitCovers(c); }
  } else if (e == E_SOPK) {
    if (!strcmp(n, "s_waitcnt_vscnt") && !instField(i, 0, 16)) *kill |= 5;
  }
}
static int smemSrcIsZero(unsigned s, uint32_t lit, const uint8_t z[R_VCC]) {
  if (s == 128u || s == R_NULL) return 1;
  if (s == 255u) return lit == 0u;
  return s < R_VCC && z[s] == 1u;
}
static void smemZeroStep(const Op *op, uint8_t z[R_VCC]) {
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (e == E_SOP1) {
    unsigned d = instField(i, 16, 7), s0 = instField(i, 0, 8);
    if (!strcmp(nm, "s_mov_b32")) {
      if (d < R_VCC) z[d] = smemSrcIsZero(s0, i->literal, z) ? 1u : 2u;
      return;
    }
    if (!strcmp(nm, "s_mov_b64")) {
      if (d + 1u < R_VCC) {
        if (s0 == 128u || s0 == R_NULL) { z[d] = 1u; z[d + 1u] = 1u; }
        else if (s0 + 1u < R_VCC) { uint8_t a = z[s0], b = z[s0 + 1u]; z[d] = a; z[d + 1u] = b; }
        else { z[d] = 2u; z[d + 1u] = 2u; }
        return;
      }
      // Straddling R_VCC (e.g. d == 105 writing s105:s106): fall through to op->def kill!
    }
    if (!strcmp(nm, "s_cmov_b32")) {
      if (d < R_VCC) z[d] = (z[d] == 1u && smemSrcIsZero(s0, i->literal, z)) ? 1u : 2u;
      return;
    }
    if (!strcmp(nm, "s_cmov_b64")) {
      if (d + 1u < R_VCC) {
        uint8_t a = (s0 == 128u || s0 == R_NULL) ? 1u : (s0 + 1u < R_VCC ? z[s0] : 2u);
        uint8_t b = (s0 == 128u || s0 == R_NULL) ? 1u : (s0 + 1u < R_VCC ? z[s0 + 1u] : 2u);
        z[d] = (z[d] == 1u && a == 1u) ? 1u : 2u;
        z[d + 1u] = (z[d + 1u] == 1u && b == 1u) ? 1u : 2u;
        return;
      }
      // Straddling R_VCC (e.g. d == 105): fall through to op->def kill!
    }
  } else if (e == E_SOPK && !strcmp(nm, "s_movk_i32")) {
    unsigned d = instField(i, 16, 7);
    if (d < R_VCC) z[d] = (instField(i, 0, 16) == 0u) ? 1u : 2u;
    return;
  } else if (e == E_SOP2) {
    unsigned d = instField(i, 16, 7), s0 = instField(i, 0, 8), s1 = instField(i, 8, 8);
    int z0 = smemSrcIsZero(s0, i->literal, z), z1 = smemSrcIsZero(s1, i->literal, z);
    if (!strcmp(nm, "s_and_b32") || !strcmp(nm, "s_mul_i32")) {
      if (d < R_VCC) z[d] = (z0 || z1) ? 1u : 2u;
      return;
    }
    if (!strcmp(nm, "s_or_b32") || !strcmp(nm, "s_xor_b32") || !strcmp(nm, "s_cselect_b32") ||
        !strcmp(nm, "s_add_u32") || !strcmp(nm, "s_add_i32") || !strcmp(nm, "s_sub_u32") || !strcmp(nm, "s_sub_i32")) {
      if (d < R_VCC) z[d] = (z0 && z1) ? 1u : 2u;
      return;
    }
    if (!strcmp(nm, "s_lshl_b32") || !strcmp(nm, "s_lshr_b32") || !strcmp(nm, "s_ashr_i32")) {
      if (d < R_VCC) z[d] = z0 ? 1u : 2u;
      return;
    }
  }
  for (unsigned r = 0; r < R_VCC; r++) if (regHas(&op->def, r)) z[r] = 2u;
}
// Exact 3-state (0=UNREACH, 1=ZERO, 2=UNKNOWN) forward CFG fixpoint proving per-op s_hi == 0
// for non-coherent s_load_dword* (32-bit D3D12 descriptor-heap loads via env.addr_hi[0/1]).
static void computeSmemZeroFlow(C *c) {
  int nb = c->nblock;
  if (c->whole || !c->hasUniform || c->coherent || nb <= 0 || !c->nop) return;
  int hasPlain = 0;
  for (uint32_t k = 0; k < c->nop; k++) {
    const Inst *i = &c->op[k].i;
    if (i->row->enc != E_SMEM) continue;
    const char *nm = i->row->name;
    if (!strcmp(nm, "s_dcache_inv") || !strcmp(nm, "s_gl1_inv")) return;
    if (!strncmp(nm, "s_load_dword", 12)) hasPlain = 1;
  }
  if (!hasPlain) return;
  uint8_t (*inZ)[R_VCC] = calloc((size_t)nb, R_VCC);
  uint8_t (*outZ)[R_VCC] = calloc((size_t)nb, R_VCC);
  uint8_t *vis = calloc((size_t)nb, 1);
  c->opSmemDesc32 = calloc(c->nop, 1);
  if (!inZ || !outZ || !vis || !c->opSmemDesc32) {
    free(inZ); free(outZ); free(vis); free(c->opSmemDesc32); c->opSmemDesc32 = NULL;
    return;
  }
  for (int chg = 1; chg;) {
    chg = 0;
    for (int oi = 0; oi < c->norder; oi++) {
      int bi = c->order[oi];
      const Block *b = &c->block[bi];
      uint8_t z[R_VCC];
      if (bi == 0 || b->nprev == 0) {
        memset(z, 2, sizeof z);
      } else {
        memset(z, 0, sizeof z);
        int anyPred = 0;
        for (int pr = 0; pr < b->nprev; pr++) {
          int pb = b->prev[pr];
          if (!vis[pb]) continue;
          anyPred = 1;
          for (unsigned r = 0; r < R_VCC; r++) {
            uint8_t pv = outZ[pb][r];
            if (pv > z[r]) z[r] = pv;
          }
        }
        if (!anyPred) continue;
      }
      uint8_t cz[R_VCC];
      memcpy(cz, z, sizeof cz);
      for (uint32_t k = 0; k < b->count; k++) smemZeroStep(&c->op[b->first + k], cz);
      if (!vis[bi] || memcmp(z, inZ[bi], sizeof z) || memcmp(cz, outZ[bi], sizeof cz)) {
        vis[bi] = 1;
        memcpy(inZ[bi], z, sizeof z);
        memcpy(outZ[bi], cz, sizeof cz);
        chg = 1;
      }
    }
  }
  for (int oi = 0; oi < c->norder; oi++) {
    int bi = c->order[oi];
    if (!vis[bi]) continue;
    const Block *b = &c->block[bi];
    uint8_t cz[R_VCC];
    memcpy(cz, inZ[bi], sizeof cz);
    for (uint32_t k = 0; k < b->count; k++) {
      uint32_t idx = b->first + k;
      const Op *op = &c->op[idx];
      const Inst *i = &op->i;
      if (i->row->enc == E_SMEM && !strncmp(i->row->name, "s_load_dword", 12)) {
        int coh = (instField(i, 16, 1) || instField(i, 14, 1)) ? 1 : 0;
        unsigned base = instField(i, 0, 6) * 2u;
        if (!coh && base + 1u < R_VCC && cz[base + 1u] == 1u) c->opSmemDesc32[idx] = 1u;
      }
      smemZeroStep(op, cz);
    }
  }
  free(inZ); free(outZ); free(vis);
}
static int vfConstSrc(unsigned k, uint32_t lit, const uint32_t sc[R_COUNT], const uint8_t scOk[R_COUNT], uint32_t *w) {
  static const uint32_t f[9] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000, 0x40000000, 0xc0000000, 0x40800000, 0xc0800000, 0x3e22f983};
  if (k >= 128 && k <= 192) { *w = k - 128; return 1; }
  if (k >= 193 && k <= 208) { *w = 192 - k; return 1; }
  if (k >= 240 && k <= 248) { *w = f[k - 240]; return 1; }
  if (k == 255) { *w = lit; return 1; }
  if (k == R_NULL) { *w = 0; return 1; }
  if (k < R_VCC && scOk[k] == 1u) { *w = sc[k]; return 1; }
  return 0;
}
static void vfSconstStep(const Op *op, uint32_t sc[R_COUNT], uint8_t scOk[R_COUNT]) {
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (e == E_SOP1 && !strcmp(nm, "s_mov_b32")) {
    unsigned d = instField(i, 16, 7), s0 = instField(i, 0, 8);
    if (d < R_VCC) {
      uint32_t w = 0;
      if (vfConstSrc(s0, i->literal, sc, scOk, &w)) { sc[d] = w; scOk[d] = 1u; }
      else scOk[d] = 2u;
      return;
    }
  } else if (e == E_SOPK && !strcmp(nm, "s_movk_i32")) {
    unsigned d = instField(i, 16, 7);
    if (d < R_VCC) { sc[d] = (uint32_t)(int32_t)(int16_t)instField(i, 0, 16); scOk[d] = 1u; return; }
  } else if (e == E_SOP1 && !strcmp(nm, "s_mov_b64")) {
    unsigned d = instField(i, 16, 7), s0 = instField(i, 0, 8);
    if (d + 1u < R_VCC) {
      if (s0 == 128u || s0 == R_NULL) { sc[d] = 0u; sc[d + 1u] = 0u; scOk[d] = 1u; scOk[d + 1u] = 1u; }
      else if (s0 + 1u < R_VCC) {
        uint32_t a = sc[s0], b = sc[s0 + 1u]; uint8_t oa = scOk[s0], ob = scOk[s0 + 1u];
        sc[d] = a; sc[d + 1u] = b; scOk[d] = (oa == 1u) ? 1u : 2u; scOk[d + 1u] = (ob == 1u) ? 1u : 2u;
      } else { scOk[d] = 2u; scOk[d + 1u] = 2u; }
      return;
    }
  }
  for (unsigned r = 0; r < R_VCC; r++) if (regHas(&op->def, r)) scOk[r] = 2u;
}
// L3b-2d: Whole-CFG whole-wave sound VGPR float-finiteness propagation over verified GpucIr.
// Populates c->blkInVfb / c->blkInVfl [nblock * 256] so g_mulleg/g_madleg eliminate redundant
// zero-checks across basic-block boundaries without breaking inactive-lane or loop soundness.
static void computeVFloatFlow(C *c, const GpucIr *ir) {
  if (c->whole || !c->fastMath || !ir || ir->n_mulleg == 0u || ir->nblock == 0u || ir->nrpo == 0u) return;
  uint32_t nb = ir->nblock;
  if ((int)nb != c->nblock) return;
  int hasWqm = 0;
  for (uint32_t k = 0; k < c->nop; k++) {
    const char *nm = c->op[k].i.row->name;
    if (!strncmp(nm, "s_wqm_", 6) || !strncmp(nm, "s_quadmask_", 11)) { hasWqm = 1; break; }
  }
  uint8_t (*inEb)[256]  = malloc((size_t)nb * 256u);
  uint8_t (*outEb)[256] = malloc((size_t)nb * 256u);
  uint8_t (*inFl)[256]  = malloc((size_t)nb * 256u);
  uint8_t (*outFl)[256] = malloc((size_t)nb * 256u);
  uint32_t (*outSc)[R_COUNT] = calloc((size_t)nb, sizeof *outSc);
  uint8_t  (*outScOk)[R_COUNT] = calloc((size_t)nb, sizeof *outScOk);
  uint8_t *vis = calloc((size_t)nb, 1);
  if (!inEb || !outEb || !inFl || !outFl || !outSc || !outScOk || !vis) {
    free(inEb); free(outEb); free(inFl); free(outFl); free(outSc); free(outScOk); free(vis);
    return;
  }
  memset(inEb, 255, (size_t)nb * 256u);
  memset(outEb, 255, (size_t)nb * 256u);
  memset(inFl, 0, (size_t)nb * 256u);
  memset(outFl, 0, (size_t)nb * 256u);
  // Entry VGPR state: non-init VGPRs start as 0u (+0.0f: eb=0, VF_NN); p->init VGPRs start unknown (255, 0).
  uint8_t entryEb[256], entryFl[256];
  memset(entryEb, 0, sizeof entryEb);
  memset(entryFl, VF_NN, sizeof entryFl);
  uint32_t entrySc[R_COUNT] = {0};
  uint8_t entryScOk[R_COUNT];
  memset(entryScOk, 2, sizeof entryScOk);
  for (uint32_t k = 0; k < c->p->ninit; k++) {
    const gpuInit *in = &c->p->init[k];
    for (unsigned j = 0; j < in->count; j++) {
      unsigned r = in->reg + j;
      if (in->vgpr) {
        if (r < 256u) { entryEb[r] = 255u; entryFl[r] = 0u; }
      } else if (in->kind == GPU_IN_CONST && r < R_VCC) {
        entrySc[r] = in->index; entryScOk[r] = 1u;
      }
    }
  }
  int chg = 1;
  for (int iter = 0; chg && iter < 16; iter++) {
    chg = 0;
    for (uint32_t ri = 0; ri < ir->nrpo; ri++) {
      uint32_t bi = ir->rpo_order[ri];
      const IrBlock *ib = &ir->blocks[bi];
      const Block *b = &c->block[bi];
      uint8_t eb[256], fl[256], scOk[R_COUNT];
      uint32_t sc[R_COUNT];
      if (bi == 0u || ib->npred == 0u) {
        memcpy(eb, entryEb, 256u);
        memcpy(fl, entryFl, 256u);
        memcpy(sc, entrySc, sizeof sc);
        memcpy(scOk, entryScOk, sizeof scOk);
      } else {
        int anyPred = 0;
        memset(sc, 0, sizeof sc);
        memset(scOk, 0, sizeof scOk);
        for (uint32_t p = 0; p < ib->npred; p++) {
          uint32_t pb = (uint32_t)ir->pred_pool[ib->pred_off + p];
          if (pb >= nb || !vis[pb]) continue;
          if (!anyPred) {
            memcpy(eb, outEb[pb], 256u);
            memcpy(fl, outFl[pb], 256u);
            memcpy(sc, outSc[pb], sizeof sc);
            memcpy(scOk, outScOk[pb], sizeof scOk);
            anyPred = 1;
          } else {
            for (unsigned v = 0; v < 256u; v++) {
              if (outEb[pb][v] > eb[v]) eb[v] = outEb[pb][v];
              fl[v] = eb[v] <= 128u ? (uint8_t)(fl[v] & outFl[pb][v]) : 0u;
            }
            for (unsigned r = 0; r < R_VCC; r++) {
              if (scOk[r] == 0u) { scOk[r] = outScOk[pb][r]; sc[r] = outSc[pb][r]; }
              else if (scOk[r] == 1u && (outScOk[pb][r] != 1u || outSc[pb][r] != sc[r])) scOk[r] = 2u;
            }
          }
        }
        if (!anyPred) continue;
        // Loop-header widening after pass 2 guarantees fast bounded convergence on cyclic VGPR bounds.
        if (ib->header && vis[bi] && iter >= 2) {
          for (unsigned v = 0; v < 256u; v++) {
            if (eb[v] > inEb[bi][v]) { eb[v] = 255u; fl[v] = 0u; }
            else if (fl[v] != inFl[bi][v]) fl[v] = 0u;
          }
          for (unsigned r = 0; r < R_VCC; r++) if (scOk[r] == 1u) scOk[r] = 2u;
        }
      }
      uint8_t ceb[256], cfl[256], cscOk[R_COUNT];
      uint32_t csc[R_COUNT];
      memcpy(ceb, eb, 256u); memcpy(cfl, fl, 256u);
      memcpy(csc, sc, sizeof csc); memcpy(cscOk, scOk, sizeof cscOk);
      int fullExec = (!hasWqm && b->full[R_EXEC]) ? 1 : 0;
      int curMode = b->mode;
      for (uint32_t k = 0; k < ib->ninst; k++) {
        const IrInst *in = &ir->insts[ir->blk_insts[ib->inst_off + k]];
        if (in->src_op >= c->nop) continue;
        const Op *op = &c->op[in->src_op];
        if (isBranch(&op->i)) continue;
        const char *nm = op->i.row->name;
        if (!strcmp(nm, "s_setreg_b32") || !strcmp(nm, "s_setreg_imm32_b32") ||
            !strcmp(nm, "s_denorm_mode") || !strcmp(nm, "s_round_mode")) curMode = -1;
        vfSconstStep(op, csc, cscOk);
        if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) fullExec = 0;
        vFloatStepOp(c, op, curMode, fullExec, csc, cscOk, ceb, cfl);
      }
      if (!vis[bi] || memcmp(eb, inEb[bi], 256u) || memcmp(fl, inFl[bi], 256u) ||
          memcmp(ceb, outEb[bi], 256u) || memcmp(cfl, outFl[bi], 256u) ||
          memcmp(cscOk, outScOk[bi], R_VCC) || memcmp(csc, outSc[bi], R_VCC * sizeof(uint32_t))) {
        vis[bi] = 1;
        memcpy(inEb[bi], eb, 256u); memcpy(inFl[bi], fl, 256u);
        memcpy(outEb[bi], ceb, 256u); memcpy(outFl[bi], cfl, 256u);
        memcpy(outSc[bi], csc, sizeof csc); memcpy(outScOk[bi], cscOk, sizeof cscOk);
        chg = 1;
      }
    }
  }
  if (chg) {
    // Fail-closed if fixpoint did not converge within iteration cap.
    free(inEb); free(inFl);
  } else {
    c->blkInVfb = &inEb[0][0];
    c->blkInVfl = &inFl[0][0];
  }
  free(outEb); free(outFl); free(outSc); free(outScOk); free(vis);
}
static void computeFenceFlow(C *c) {
  int nb = c->nblock;
  if (nb <= 0 || !c->nop) return;
  c->plainWaits = (uint8_t)waitsForLoadsOnly(c);
  // Pre-scan c->shared before dataflow so release stores preceding atomics/glc in RPO are tracked.
  for (uint32_t k = 0; k < c->nop; k++) {
    const Inst *i = &c->op[k].i;
    int e = i->row->enc;
    const char *n = i->row->name;
    if (e == E_MUBUF || e == E_MTBUF) {
      if (instField(i, 14, 1) || instField(i, 15, 1) || strstr(n, "atomic_")) c->shared = 1;
    } else if (e == E_FLAT_GLBL || e == E_FLAT) {
      if (instField(i, 16, 1) || instField(i, 12, 1) || strstr(n, "atomic_")) c->shared = 1;
    } else if (e == E_MIMG) {
      if (instField(i, 13, 1) || instField(i, 7, 1) || !strncmp(n, "image_atomic_", 13)) c->shared = 1;
    } else if (e == E_SMEM) {
      if (instField(i, 16, 1) || instField(i, 14, 1)) c->shared = 1;
    }
  }
  for (int b = 0; b < nb; b++) {
    c->block[b].inFence = 0; c->block[b].exitFence = 0;
    c->block[b].inLiveFence = 0; c->block[b].outLiveFence = 0;
  }
  // 1. Exact forward reachability fixpoint for pending fence bits (0=dev-rel, 1=dev-acq, 2=img-store).
  for (int chg = 1; chg;) {
    chg = 0;
    for (int oi = 0; oi < c->norder; oi++) {
      int bi = c->order[oi];
      Block *b = &c->block[bi];
      uint8_t in = 0;
      for (int p = 0; p < b->nprev; p++) in |= c->block[b->prev[p]].exitFence;
      uint8_t fp = in;
      for (uint32_t k = 0; k < b->count; k++) {
        uint8_t g, kl, u;
        fenceOpEffects(c, &c->op[b->first + k].i, &g, &kl, &u);
        fp = (uint8_t)((fp & ~kl) | g);
      }
      if (in != b->inFence || fp != b->exitFence) { b->inFence = in; b->exitFence = fp; chg = 1; }
    }
  }
  // 2. Exact backward liveness fixpoint for fence sinks (0=rel sink, 1=acq read, 2=img read).
  for (int chg = 1; chg;) {
    chg = 0;
    for (int oi = c->norder - 1; oi >= 0; oi--) {
      int bi = c->order[oi];
      Block *b = &c->block[bi];
      uint8_t out = 0;
      for (int s = 0; s < b->nnext; s++) out |= c->block[b->next[s]].inLiveFence;
      if (b->nnext == 0) {
        if (b->count && isSetpc(&c->op[b->first + b->count - 1].i)) out = 7;
      }
      uint8_t lv = out;
      for (uint32_t k = b->count; k-- > 0;) {
        uint8_t g, kl, u;
        fenceOpEffects(c, &c->op[b->first + k].i, &g, &kl, &u);
        lv |= u;
      }
      if (out != b->outLiveFence || lv != b->inLiveFence) { b->outLiveFence = out; b->inLiveFence = lv; chg = 1; }
    }
  }
  c->opLiveFence = calloc(c->nop, 1);
  if (!c->opLiveFence) return;
  for (int bi = 0; bi < nb; bi++) {
    Block *b = &c->block[bi];
    uint8_t lv = b->outLiveFence;
    for (uint32_t k = b->count; k-- > 0;) {
      uint32_t idx = b->first + k;
      c->opLiveFence[idx] = lv;
      uint8_t g, kl, u;
      fenceOpEffects(c, &c->op[idx].i, &g, &kl, &u);
      lv |= u;
    }
  }
}
// Classify global/texture memory operations for sound per-site s_barrier mem_flags scoping:
// bit 0: device write, bit 1: device read, bit 2: texture write, bit 3: texture read.
static uint8_t barrierMemEffect(const Inst *i) {
  int e = i->row->enc;
  const char *n = i->row->name;
  if (e == E_MUBUF || e == E_MTBUF || e == E_FLAT || e == E_FLAT_GLBL || e == E_FLAT_SCRATCH) {
    if (strstr(n, "atomic_")) return 3u;
    if (strstr(n, "store_")) return 1u;
    if (strstr(n, "load_")) return 2u;
  } else if (e == E_SMEM) {
    if (strstr(n, "load")) return 2u;
  } else if (e == E_MIMG) {
    if (!strncmp(n, "image_atomic_", 13)) return 12u;
    if (!strcmp(n, "image_store")) return 4u;
    if (strstr(n, "bvh")) return 2u;
    if (strstr(n, "load") || strstr(n, "sample") || strstr(n, "gather")) return 8u;
  }
  return 0u;
}
// Exact CFG forward/backward dataflow for per-site s_barrier mem_device / mem_texture scoping.
// A barrier needs mem_device iff a reachable prior device write meets a reachable subsequent device
// read/write (RAW/WAW), OR a reachable prior device read meets a reachable subsequent device write (WAR).
// Same for mem_texture. Clearing a barrier that has no hazard never introduces a downstream hazard:
// if a prior read/write is not hazardous at B, no hazardous consumer is reachable from B either.
static void computeBarrierFlow(C *c) {
  int nb = c->nblock;
  // MSC requests whole-register liveness for Wave32. It still has a complete
  // control-flow graph and needs per-site device and texture hazards.
  if (c->p->stage != GPU_COMPUTE || nb <= 0 || !c->nop) return;
  int hasBar = 0;
  for (uint32_t k = 0; k < c->nop; k++) {
    if (c->op[k].i.row->enc == E_SOPP && !strcmp(c->op[k].i.row->name, "s_barrier")) { hasBar = 1; break; }
  }
  if (!hasBar) return;
  uint8_t *bwdIn = calloc((size_t)nb, 1), *bwdOut = calloc((size_t)nb, 1);
  uint8_t *fwdIn = calloc((size_t)nb, 1), *fwdOut = calloc((size_t)nb, 1);
  uint8_t *opBwd = calloc(c->nop, 1);
  c->opBarFlags = calloc(c->nop, 1);
  if (!bwdIn || !bwdOut || !fwdIn || !fwdOut || !opBwd || !c->opBarFlags) {
    free(bwdIn); free(bwdOut); free(fwdIn); free(fwdOut); free(opBwd);
    free(c->opBarFlags); c->opBarFlags = NULL;
    return;
  }
  // 1. Backward reachability of device/texture reads & writes (never killed at barriers).
  for (int chg = 1; chg;) {
    chg = 0;
    for (int oi = c->norder - 1; oi >= 0; oi--) {
      int bi = c->order[oi];
      Block *b = &c->block[bi];
      uint8_t out = 0;
      for (int s = 0; s < b->nnext; s++) out |= bwdIn[b->next[s]];
      if (b->nnext == 0) {
        if (!b->count || strcmp(c->op[b->first + b->count - 1].i.row->name, "s_endpgm")) out = 0x0fu;
      }
      uint8_t cur = out;
      for (uint32_t k = b->count; k-- > 0;) cur |= barrierMemEffect(&c->op[b->first + k].i);
      if (out != bwdOut[bi] || cur != bwdIn[bi]) { bwdOut[bi] = out; bwdIn[bi] = cur; chg = 1; }
    }
  }
  for (int bi = 0; bi < nb; bi++) {
    Block *b = &c->block[bi];
    uint8_t cur = bwdOut[bi];
    for (uint32_t k = b->count; k-- > 0;) {
      uint32_t idx = b->first + k;
      opBwd[idx] = cur;
      cur |= barrierMemEffect(&c->op[idx].i);
    }
  }
  // 2. Forward reachability of device/texture reads & writes (killed at s_barrier).
  for (int chg = 1; chg;) {
    chg = 0;
    for (int oi = 0; oi < c->norder; oi++) {
      int bi = c->order[oi];
      Block *b = &c->block[bi];
      uint8_t in = 0;
      for (int pr = 0; pr < b->nprev; pr++) in |= fwdOut[b->prev[pr]];
      uint8_t cur = in;
      for (uint32_t k = 0; k < b->count; k++) {
        const Inst *i = &c->op[b->first + k].i;
        if (i->row->enc == E_SOPP && !strcmp(i->row->name, "s_barrier")) cur = 0;
        else cur |= barrierMemEffect(i);
      }
      if (in != fwdIn[bi] || cur != fwdOut[bi]) { fwdIn[bi] = in; fwdOut[bi] = cur; chg = 1; }
    }
  }
  uint8_t unionCur = 0, unionBwd = 0;
  for (int oi = 0; oi < c->norder; oi++) {
    int bi = c->order[oi];
    Block *b = &c->block[bi];
    uint8_t cur = fwdIn[bi];
    for (uint32_t k = 0; k < b->count; k++) {
      uint32_t idx = b->first + k;
      const Inst *i = &c->op[idx].i;
      if (i->row->enc == E_SOPP && !strcmp(i->row->name, "s_barrier")) {
        uint8_t bwd = opBwd[idx];
        unionCur |= cur;
        unionBwd |= bwd;
        int dev_pure = ((cur & 1u) && (bwd & 3u)) || ((cur & 2u) && (bwd & 1u));
        int need_dev = dev_pure;
        int need_tex = ((cur & 4u) && (bwd & 12u)) || ((cur & 8u) && (bwd & 4u));
        int cross = ((cur & 4u) && (bwd & 3u)) || ((cur & 8u) && (bwd & 1u)) ||
                    ((cur & 1u) && (bwd & 12u)) || ((cur & 2u) && (bwd & 4u));
        if (cross) need_dev = need_tex = 1;
        int tex_pre_wr = (cur & 4u) != 0u;
        c->opBarFlags[idx] = (uint8_t)((need_dev ? 1u : 0u) | (need_tex ? 2u : 0u) |
                                       (tex_pre_wr ? 4u : 0u) | (dev_pure ? 8u : 0u));
        cur = 0;
      } else {
        cur |= barrierMemEffect(i);
      }
    }
  }
  {
    int udev_pure = ((unionCur & 1u) && (unionBwd & 3u)) || ((unionCur & 2u) && (unionBwd & 1u));
    int udev = udev_pure;
    int utex = ((unionCur & 4u) && (unionBwd & 12u)) || ((unionCur & 8u) && (unionBwd & 4u));
    int ucross = ((unionCur & 4u) && (unionBwd & 3u)) || ((unionCur & 8u) && (unionBwd & 1u)) ||
                 ((unionCur & 1u) && (unionBwd & 12u)) || ((unionCur & 2u) && (unionBwd & 4u));
    if (ucross) udev = utex = 1;
    int utex_pre_wr = (unionCur & 4u) != 0u;
    c->opBarUnion = (uint8_t)((udev ? 1u : 0u) | (utex ? 2u : 0u) |
                              (utex_pre_wr ? 4u : 0u) | (udev_pure ? 8u : 0u));
  }
  free(bwdIn); free(bwdOut); free(fwdIn); free(fwdOut); free(opBwd);
}
static int ldsOpClass(const Inst *i) {
  if (i->row->enc != E_DS) return 0;
  const char *nm = i->row->name;
  if (!strcmp(nm, "ds_swizzle_b32") || !strcmp(nm, "ds_bpermute_b32")) return 0;
  const char *us = strchr(nm, '_');
  if (!us) return 0;
  const char *rest = us + 1;
  return !strncmp(rest, "read", 4) ? 1 : !strncmp(rest, "write", 5) ? 2 : 4;
}
void computeLdsFlow(C *c) {
  int nb = c->nblock;
  if (nb <= 0 || !c->nop) return;
  for (int b = 0; b < nb; b++) c->block[b].inLds = 0, c->block[b].exitLds = 0;
  for (int chg = 1; chg;) {
    chg = 0;
    for (int oi = 0; oi < c->norder; oi++) {
      int bi = c->order[oi];
      Block *b = &c->block[bi];
      uint8_t in = 0;
      for (int p = 0; p < b->nprev; p++) in |= c->block[b->prev[p]].exitLds;
      uint8_t cur = in;
      for (uint32_t k = 0; k < b->count; k++) {
        const Inst *i = &c->op[b->first + k].i;
        if (i->row->enc == E_SOPP && !strcmp(i->row->name, "s_barrier")) cur = 0;
        else {
          int kind = ldsOpClass(i);
          if (kind) cur = (uint8_t)kind; // ((cur & ~kind) ? 0 : cur) | kind == kind
        }
      }
      if (in != b->inLds || cur != b->exitLds) { b->inLds = in; b->exitLds = cur; chg = 1; }
    }
  }
}
static uint8_t umax2(uint8_t a, uint8_t b) { return a > b ? a : b; }
static uint8_t ubitWidth(uint32_t limit) { return limit <= 1u ? 0u : (uint8_t)(32 - __builtin_clz(limit - 1u)); }
static unsigned loadDwords(const char *nm) {
  if (strstr(nm, "d16")) return strstr(nm, "xyz") ? 2u : 1u;
  if (strstr(nm, "x4") || strstr(nm, "xyzw") || strstr(nm, "b128")) return 4u;
  if (strstr(nm, "x3") || strstr(nm, "xyz") || strstr(nm, "b96")) return 3u;
  if (strstr(nm, "x2") || strstr(nm, "xy") || strstr(nm, "b64")) return 2u;
  return 1u;
}
static unsigned memWriteDwords(const Inst *i) {
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (e == E_MIMG) {
    if (!strncmp(nm, "image_bvh", 9)) return 4u;
    if (!strncmp(nm, "image_store", 11)) return 0u;
    unsigned dm = instField(i, 8, 4), d16 = instField(i, 63, 1);
    if (!strncmp(nm, "image_atomic_", 13)) {
      if (!instField(i, 13, 1)) return 0u;
      unsigned n = (unsigned)__builtin_popcount(dm);
      return n ? n : 1u;
    }
    if (!strncmp(nm, "image_gather4", 13)) return d16 ? 2u : 4u;
    unsigned n = (unsigned)__builtin_popcount(dm);
    if (d16) n = (n + 1u) / 2u;
    return n;
  }
  if (e == E_DS) {
    int has_vdst = i->row->fields > 0 && i->row->field[0].at == 56;
    if (!has_vdst) return 0u;
    if (!strcmp(nm, "ds_read_b128")) return 4u;
    if (!strcmp(nm, "ds_read_b96")) return 3u;
    if (!strncmp(nm, "ds_read2", 8) || !strncmp(nm, "ds_wrxchg2", 10))
      return strstr(nm, "_b64") ? 4u : 2u;
    if (!strncmp(nm, "ds_read", 7))
      return strstr(nm, "_b64") ? 2u : 1u;
    if (strstr(nm, "_rtn_"))
      return (strstr(nm, "_b64") || strstr(nm, "_u64") || strstr(nm, "_i64") || strstr(nm, "_f64")) ? 2u : 1u;
    if (!strcmp(nm, "ds_swizzle_b32") || !strcmp(nm, "ds_bpermute_b32") || !strcmp(nm, "ds_permute_b32") ||
        !strcmp(nm, "ds_append") || !strcmp(nm, "ds_consume") || !strcmp(nm, "ds_ordered_count") ||
        !strcmp(nm, "ds_read_addtid_b32")) return 1u;
    return 4u;
  }
  if (strstr(nm, "store") || strstr(nm, "wbinvl1")) return 0u;
  if (strstr(nm, "atomic")) {
    unsigned glc = (e == E_MUBUF || e == E_MTBUF) ? instField(i, 14, 1) : instField(i, 16, 1);
    return glc ? loadDwords(nm) : 0u;
  }
  if (strstr(nm, "load")) return loadDwords(nm);
  return 4u;
}
static int isWaterfallCmpEq(const Inst *i, unsigned sreg, unsigned vreg, int *is_cmpx) {
  const char *nm = i->row->name;
  int cmpx = !strcmp(nm, "v_cmpx_eq_u32") || !strcmp(nm, "v_cmpx_eq_i32") || !strcmp(nm, "v_cmpx_eq_u64") || !strcmp(nm, "v_cmpx_eq_i64");
  if (!cmpx && strcmp(nm, "v_cmp_eq_u32") && strcmp(nm, "v_cmp_eq_i32") && strcmp(nm, "v_cmp_eq_u64") && strcmp(nm, "v_cmp_eq_i64"))
    return 0;
  int e = i->row->enc;
  unsigned s0, v1;
  if (e == E_VOPC) { s0 = instField(i, 0, 9); v1 = instField(i, 9, 8); }
  else if (e == E_VOP3) { s0 = instField(i, 32, 9); v1 = instField(i, 41, 9); if (v1 >= 256) v1 -= 256; else return 0; }
  else return 0;
  int w64 = strstr(nm, "64") != NULL;
  if ((s0 == sreg && v1 == vreg) || (s0 == 256u + vreg && v1 == sreg)) { *is_cmpx = cmpx; return 1; }
  if (w64 && ((s0 + 1u == sreg && v1 + 1u == vreg) || (s0 + 1u == 256u + vreg && v1 + 1u == sreg))) { *is_cmpx = cmpx; return 1; }
  return 0;
}
// Step 3-state Wave64 active-lane uniformity + highest possibly-divergent bit dh[256] (0..32)
// + fullS (SGPR pairs proven equal to full-wave active mask, i.e. all 64 lanes active):
//   0 = ALL_UNIF (identical across all live lanes of the Wave64)
//   1 = ACT_UNIF (identical across all currently-active lanes; inactive lanes may differ)
//   2 = DIV      (may differ across active lanes; bits [dh[v]..31] are identical across active lanes)
static int isFullS(const Regs *fullS, unsigned r) {
  return r == 193u || (r + 1u < R_SCC && r != R_NULL && !(r & 1u) && regHas(fullS, r) && regHas(fullS, r + 1u));
}
static void setFullS(Regs *fullS, unsigned r, int val) {
  if (r + 1u >= R_SCC || r == R_NULL || (r & 1u)) return;
  if (val) { regPut(fullS, r); regPut(fullS, r + 1u); }
  else { fullS->w[r >> 6] &= ~(1ull << (r & 63)); fullS->w[(r + 1u) >> 6] &= ~(1ull << ((r + 1u) & 63)); }
}
static unsigned rflSrc0(const Inst *i) {
  return (i->row->enc == E_VOP3) ? instField(i, 32, 9) : instField(i, 0, 9);
}
static unsigned rflDst(const Inst *i) {
  return (i->row->enc == E_VOP3) ? instField(i, 0, 8) : instField(i, 17, 8);
}
static uint8_t srcUnif(unsigned s, const uint8_t cs[R_COUNT], uint8_t execDiv) {
  if (s < R_SCC) return (s == R_NULL) ? 0u : cs[s];
  if (s == 253u) return cs[R_SCC];                  // SCC
  if (s == 251u) return cs[R_VCC] == 0u ? 0u : 2u;  // VCCZ
  if (s == 252u) return execDiv ? 2u : 0u;          // EXECZ
  if ((s >= 128u && s <= 208u) || (s >= 235u && s <= 248u) || s == 255u) return 0u;
  return 2u;
}
static void demoteExecWiden(uint8_t cv[256], uint8_t dh[256], uint8_t cs[R_COUNT], int oldFullExec, uint8_t oldExecDiv) {
  for (int r = 0; r < 256; r++) {
    if (cv[r] == 1) { cv[r] = 2; dh[r] = 32; }
    else if (cv[r] == 2 && (oldExecDiv || !oldFullExec)) dh[r] = 32;
  }
  for (int r = 0; r < R_COUNT; r++) if (cs[r] == 1) cs[r] = 2;
}
static void stepHalfNe(const Op *op, Regs *neS, uint8_t *execNE) {
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  if (e <= E_SOPP) {
    int wr_exec = regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1);
    unsigned dst = instField(i, 16, 7);
    int is_saveexec = (e == E_SOP1 && strstr(nm, "_saveexec_b64") != NULL);
    int oldNE = *execNE;
    if (is_saveexec && dst + 1u < R_SCC && dst != R_NULL && !(dst & 1u)) setFullS(neS, dst, oldNE);
    if (wr_exec) {
      unsigned a = instField(i, 0, 8), b = (e == E_SOP2) ? instField(i, 8, 8) : 0u;
      int na = (a == 193u) || (a == R_EXEC && oldNE) || (a + 1u < R_SCC && a != R_NULL && !(a & 1u) && regHas(neS, a) && regHas(neS, a + 1u));
      int nb = (b == 193u) || (b == R_EXEC && oldNE) || (b + 1u < R_SCC && b != R_NULL && !(b & 1u) && regHas(neS, b) && regHas(neS, b + 1u));
      if (e == E_SOP1 && !strcmp(nm, "s_mov_b64")) *execNE = (uint8_t)na;
      else if (e == E_SOP2 && !strcmp(nm, "s_or_b64")) *execNE = (uint8_t)(na || nb);
      else if (e == E_SOP2 && !strcmp(nm, "s_cselect_b64")) *execNE = (uint8_t)(na && nb);
      else if (e == E_SOP1 && !strcmp(nm, "s_or_saveexec_b64")) *execNE = (uint8_t)(oldNE || na);
      else *execNE = 0;
      setFullS(neS, R_EXEC, *execNE);
      if (e == E_SOP1 && strstr(nm, "_wrexec_b64") && dst + 1u < R_SCC && dst != R_NULL && !(dst & 1u))
        setFullS(neS, dst, *execNE);
      return;
    }
    if (dst + 1u < R_SCC && dst != R_NULL && !(dst & 1u)) {
      unsigned a = instField(i, 0, 8), b = (e == E_SOP2) ? instField(i, 8, 8) : 0u;
      int na = (a == 193u) || (a == R_EXEC && oldNE) || (a + 1u < R_SCC && a != R_NULL && !(a & 1u) && regHas(neS, a) && regHas(neS, a + 1u));
      int nb = (b == 193u) || (b == R_EXEC && oldNE) || (b + 1u < R_SCC && b != R_NULL && !(b & 1u) && regHas(neS, b) && regHas(neS, b + 1u));
      if (e == E_SOP1 && !strcmp(nm, "s_mov_b64")) { setFullS(neS, dst, na); return; }
      if (e == E_SOP2 && !strcmp(nm, "s_or_b64")) { setFullS(neS, dst, na || nb); return; }
      if (e == E_SOP2 && !strcmp(nm, "s_cselect_b64")) { setFullS(neS, dst, na && nb); return; }
    }
  } else if (!strncmp(nm, "v_cmpx_", 7)) {
    *execNE = 0;
    setFullS(neS, R_EXEC, 0);
    return;
  }
  if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) {
    *execNE = 0;
    setFullS(neS, R_EXEC, 0);
  }
  for (unsigned r = 0; r < R_SCC; r++) {
    if (r == R_EXEC || r == R_EXEC + 1) continue;
    if (regHas(&op->def, r)) setFullS(neS, r & ~1u, 0);
  }
}
static void stepW64Unif(const Op *op, uint8_t cv[256], uint8_t dh[256], uint8_t cs[R_COUNT], Regs *fullS, uint8_t *execDiv, uint8_t halfNE) {
  const Inst *i = &op->i;
  int e = i->row->enc;
  const char *nm = i->row->name;
  int oldFullExec = isFullS(fullS, R_EXEC);
  uint8_t oldExecDiv = *execDiv;
  int execPartial = (*execDiv || !oldFullExec);
  if (e <= E_SOPP) {
    int wr_exec = regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1);
    int is_saveexec = (e == E_SOP1 && strstr(nm, "_saveexec_b64") != NULL);
    int newFullExec = oldFullExec;
    if (wr_exec) {
      int shrinks_only = !strcmp(nm, "s_and_saveexec_b64") ||
                         (!strcmp(nm, "s_and_b64") && instField(i, 16, 7) == R_EXEC && (instField(i, 0, 8) == R_EXEC || instField(i, 8, 8) == R_EXEC)) ||
                         (!strcmp(nm, "s_andn2_b64") && instField(i, 16, 7) == R_EXEC && instField(i, 0, 8) == R_EXEC);
      int sets_all = (!strcmp(nm, "s_mov_b64") && instField(i, 16, 7) == R_EXEC && isFullS(fullS, instField(i, 0, 8))) ||
                     (!strcmp(nm, "s_or_b64") && instField(i, 16, 7) == R_EXEC && (isFullS(fullS, instField(i, 0, 8)) || isFullS(fullS, instField(i, 8, 8)))) ||
                     (!strcmp(nm, "s_or_saveexec_b64") && isFullS(fullS, instField(i, 0, 8)));
      if (!shrinks_only) demoteExecWiden(cv, dh, cs, oldFullExec, oldExecDiv);
      if (sets_all) {
        *execDiv = 0;
        newFullExec = 1;
      } else if (shrinks_only) {
        int still_full = 0;
        if (!strcmp(nm, "s_and_saveexec_b64")) still_full = oldFullExec && isFullS(fullS, instField(i, 0, 8));
        else if (!strcmp(nm, "s_and_b64")) still_full = isFullS(fullS, instField(i, 0, 8)) && isFullS(fullS, instField(i, 8, 8));
        newFullExec = still_full;
        if (!still_full) {
          for (unsigned r = 0; r < R_COUNT; r++)
            if (r != R_EXEC && r != R_EXEC + 1 && regHas(&op->use, r) && cs[r] >= 1) *execDiv = 1;
        }
      } else {
        *execDiv = 1;
        newFullExec = 0;
      }
    }
    int is_mask_op = !strncmp(nm, "s_and_", 6) || !strncmp(nm, "s_or_", 5) || !strncmp(nm, "s_xor_", 6) ||
                     !strncmp(nm, "s_andn2_", 8) || !strncmp(nm, "s_orn2_", 7) || !strncmp(nm, "s_not_", 6) ||
                     !strncmp(nm, "s_nand_", 7) || !strncmp(nm, "s_nor_", 6) || !strncmp(nm, "s_xnor_", 7) ||
                     !strncmp(nm, "s_cselect_b64", 13) || !strncmp(nm, "s_mov_b64", 9) || !strncmp(nm, "s_wqm_", 6);
    uint8_t d = 0;
    for (unsigned r = 0; r < R_COUNT; r++) {
      if (!regHas(&op->use, r)) continue;
      if (is_mask_op && (r == R_EXEC || r == R_EXEC + 1)) {
        if (oldExecDiv) d = umax2(d, 1);
      } else {
        d = umax2(d, cs[r]);
      }
    }
    if (!strcmp(nm, "s_mov_b64") && (instField(i, 0, 8) == 193 || instField(i, 0, 8) == 128)) d = 0;
    // Update fullS for scalar pair defs.
    int dstFull = 0;
    unsigned dst = instField(i, 16, 7);
    if (is_saveexec) dstFull = oldFullExec;
    else if (e == E_SOP1 && !strcmp(nm, "s_mov_b64")) dstFull = isFullS(fullS, instField(i, 0, 8));
    else if (e == E_SOP2 && !strcmp(nm, "s_or_b64")) dstFull = isFullS(fullS, instField(i, 0, 8)) || isFullS(fullS, instField(i, 8, 8));
    else if (e == E_SOP2 && !strcmp(nm, "s_and_b64")) dstFull = isFullS(fullS, instField(i, 0, 8)) && isFullS(fullS, instField(i, 8, 8));
    for (int w = 0; w < 3; w++) fullS->w[w] &= ~op->def.w[w];
    if (dstFull && dst != R_EXEC) setFullS(fullS, dst, 1);
    if (wr_exec) setFullS(fullS, R_EXEC, newFullExec);
    for (unsigned r = 0; r < R_COUNT; r++) {
      if (!regHas(&op->def, r)) continue;
      if (r == R_SCC && is_mask_op) cs[r] = (*execDiv || d == 2) ? 2 : 0;
      else if (is_saveexec && (r == dst || r == dst + 1u)) cs[r] = oldExecDiv ? 1u : 0u;
      else cs[r] = d;
    }
  } else if (e == E_SMEM) {
    if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) {
      demoteExecWiden(cv, dh, cs, oldFullExec, oldExecDiv);
      *execDiv = 1;
      setFullS(fullS, R_EXEC, 0);
    }
    uint8_t d = 0;
    for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->use, r)) d = umax2(d, cs[r]);
    for (int w = 0; w < 3; w++) fullS->w[w] &= ~op->def.w[w];
    for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->def, r)) cs[r] = d;
  } else if (!strcmp(nm, "v_readfirstlane_b32")) {
    unsigned s0 = rflSrc0(i);
    uint8_t d = (s0 >= 256) ? cv[s0 - 256] : srcUnif(s0, cs, oldExecDiv);
    int wr_exec = regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1);
    // When cv==1 (ACT_UNIF) and halfNE==1 (this SIMD32 half is proven to have >=1 active lane),
    // v_readfirstlane_b32 reads an active lane holding the wave-uniform value, so the scalar result
    // is ALL_UNIF (0) for every half reaching this point (not invalidated by later EXEC widening).
    if (s0 >= 256 && d == 1 && halfNE && !wr_exec) d = 0;
    if (wr_exec) {
      demoteExecWiden(cv, dh, cs, oldFullExec, oldExecDiv);
      *execDiv = 1;
      setFullS(fullS, R_EXEC, 0);
    }
    for (int w = 0; w < 3; w++) fullS->w[w] &= ~op->def.w[w];
    for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->def, r)) cs[r] = d;
  } else if (!strcmp(nm, "v_readlane_b32")) {
    if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) {
      demoteExecWiden(cv, dh, cs, oldFullExec, oldExecDiv);
      *execDiv = 1;
      setFullS(fullS, R_EXEC, 0);
    }
    for (int w = 0; w < 3; w++) fullS->w[w] &= ~op->def.w[w];
    for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->def, r)) cs[r] = 2;
  } else if (e == E_VOP1 || e == E_VOP2 || e == E_VOP3 || e == E_VOP3P || e == E_VOPC) {
    int v3 = (e == E_VOP3 || e == E_VOP3P);
    uint8_t d = 0;
    if (!strcmp(nm, "v_mbcnt_lo_u32_b32") || !strcmp(nm, "v_mbcnt_hi_u32_b32") ||
        !strcmp(nm, "v_permlane16_b32") || !strcmp(nm, "v_permlanex16_b32") ||
        !strcmp(nm, "v_writelane_b32") ||
        i->form == FORM_DPP8 || i->form == FORM_DPP16) {
      d = 2;
    } else {
      if (i->form == FORM_SDWA) {
        unsigned sr0 = instField(i, 32, 8), s0s = instField(i, 32 + 23, 1);
        d = umax2(d, s0s ? srcUnif(sr0, cs, oldExecDiv) : cv[sr0]);
      } else if (i->row->fields > 0) {
        unsigned s0 = v3 ? instField(i, 32, 9) : instField(i, 0, 9);
        d = umax2(d, s0 >= 256 ? cv[s0 - 256] : srcUnif(s0, cs, oldExecDiv));
      }
      if (e == E_VOP2 || e == E_VOPC) {
        if (i->form == FORM_SDWA) {
          unsigned sr1 = instField(i, 9, 8), s1s = instField(i, 32 + 31, 1);
          d = umax2(d, s1s ? srcUnif(sr1, cs, oldExecDiv) : cv[sr1]);
        } else {
          d = umax2(d, cv[instField(i, 9, 8)]);
        }
      } else if (v3) {
        for (unsigned fi = 0; fi < i->row->fields; fi++) {
          unsigned at = i->row->field[fi].at;
          if (at == 41 || at == 50) {
            unsigned sv = instField(i, at, 9);
            d = umax2(d, sv >= 256 ? cv[sv - 256] : srcUnif(sv, cs, oldExecDiv));
          }
        }
      }
      for (unsigned r = 0; r < R_COUNT; r++)
        if (r != R_EXEC && r != R_EXEC + 1 && regHas(&op->use, r)) d = umax2(d, cs[r]);
      if (execPartial && d == 0) d = 1;
    }
    if (e == E_VOPC || !strncmp(nm, "v_cmp", 5)) {
      if (!strncmp(nm, "v_cmpx", 6)) {
        setFullS(fullS, R_EXEC, 0);
        if (d >= 1) *execDiv = 1;
      } else if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) {
        demoteExecWiden(cv, dh, cs, oldFullExec, oldExecDiv);
        *execDiv = 1;
        setFullS(fullS, R_EXEC, 0);
      }
      for (int w = 0; w < 3; w++) fullS->w[w] &= ~op->def.w[w];
      for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->def, r)) cs[r] = d;
    } else {
      unsigned vdst = v3 ? instField(i, 0, 8) : instField(i, 17, 8);
      uint8_t dhb = (d < 2) ? 0u : 32u;
      if (d == 2 && i->form == FORM_PLAIN && vdst < 256) {
        unsigned s0 = v3 ? instField(i, 32, 9) : instField(i, 0, 9);
        if (!strcmp(nm, "v_mov_b32") && s0 >= 256) {
          dhb = dh[s0 - 256];
        } else if (v3 && (!strcmp(nm, "v_lshl_add_u32") || !strcmp(nm, "v_lshl_or_b32"))) {
          unsigned s1 = instField(i, 41, 9), s2 = instField(i, 50, 9);
          uint8_t u0 = (s0 >= 256) ? cv[s0 - 256] : srcUnif(s0, cs, oldExecDiv);
          if (u0 <= 1 && s1 >= 128 && s1 <= 159 && s2 >= 256 && dh[s2 - 256] <= (s1 - 128u))
            dhb = dh[s2 - 256];
        } else if (!strcmp(nm, "v_or_b32") && (e == E_VOP2 || e == E_VOP3)) {
          unsigned s1 = v3 ? instField(i, 41, 9) : (256u + instField(i, 9, 8));
          uint8_t u0 = (s0 >= 256) ? cv[s0 - 256] : srcUnif(s0, cs, oldExecDiv);
          uint8_t u1 = (s1 >= 256) ? cv[s1 - 256] : srcUnif(s1, cs, oldExecDiv);
          if (u0 <= 1 && s1 >= 256 && dh[s1 - 256] < 32) dhb = dh[s1 - 256];
          else if (u1 <= 1 && s0 >= 256 && dh[s0 - 256] < 32) dhb = dh[s0 - 256];
        } else if (!strcmp(nm, "v_lshrrev_b32") && (e == E_VOP2 || e == E_VOP3)) {
          unsigned s1 = v3 ? instField(i, 41, 9) : (256u + instField(i, 9, 8));
          if (s0 >= 128 && s0 <= 159 && s1 >= 256) {
            unsigned sh = s0 - 128u;
            uint8_t b1 = dh[s1 - 256];
            if (b1 <= sh) { d = execPartial ? 1u : 0u; dhb = 0u; }
            else if (b1 < 32) dhb = (uint8_t)(b1 - sh);
          }
        } else if (!strcmp(nm, "v_and_b32") && (e == E_VOP2 || e == E_VOP3)) {
          unsigned s1 = v3 ? instField(i, 41, 9) : (256u + instField(i, 9, 8));
          uint32_t mask = 0; int hasM = 0; unsigned vr = 0;
          if (s1 >= 256 && ((s0 >= 128 && s0 <= 208) || s0 == 255)) {
            mask = (s0 == 255) ? i->literal : (s0 <= 192 ? s0 - 128u : (uint32_t)(192 - (int)s0));
            hasM = 1; vr = s1 - 256u;
          } else if (s0 >= 256 && s1 >= 128 && s1 <= 208) {
            mask = s1 <= 192 ? s1 - 128u : (uint32_t)(192 - (int)s1);
            hasM = 1; vr = s0 - 256u;
          }
          if (hasM && dh[vr] < 32) {
            uint64_t low = (1ull << dh[vr]) - 1ull;
            if (((uint64_t)mask & low) == 0ull) { d = execPartial ? 1u : 0u; dhb = 0u; }
            else if (mask) {
              uint8_t top = (uint8_t)(32 - __builtin_clz(mask));
              dhb = top < dh[vr] ? top : dh[vr];
            }
          }
        } else if (v3 && !strcmp(nm, "v_bfe_u32")) {
          unsigned s1 = instField(i, 41, 9), s2 = instField(i, 50, 9);
          if (s0 >= 256 && s1 >= 128 && s1 <= 159 && s2 >= 128 && s2 <= 160 && dh[s0 - 256] <= (s1 - 128u)) {
            d = execPartial ? 1u : 0u; dhb = 0u;
          }
        }
      }
      if (vdst < 256) { cv[vdst] = d; dh[vdst] = dhb; }
      if (strstr(nm, "_f64") || strstr(nm, "_b64") || strstr(nm, "_i64") || strstr(nm, "_u64"))
        if (vdst + 1 < 256) { cv[vdst + 1] = d; dh[vdst + 1] = (d < 2) ? 0u : 32u; }
      if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) {
        demoteExecWiden(cv, dh, cs, oldFullExec, oldExecDiv);
        *execDiv = 1;
        setFullS(fullS, R_EXEC, 0);
      }
      for (int w = 0; w < 3; w++) fullS->w[w] &= ~op->def.w[w];
      for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&op->def, r)) cs[r] = d;
    }
  } else if (e == E_MUBUF || e == E_MTBUF || e == E_FLAT || e == E_FLAT_GLBL || e == E_FLAT_SCRATCH || e == E_MIMG || e == E_DS) {
    unsigned nw = memWriteDwords(i);
    if (!nw) return;
    int is_load = strstr(nm, "load") && !strstr(nm, "atomic") && !strstr(nm, "store");
    uint8_t d = 2;
    if (is_load && (e == E_MUBUF || e == E_MTBUF || e == E_FLAT_GLBL)) {
      unsigned glc = (e == E_FLAT_GLBL) ? instField(i, 16, 1) : instField(i, 14, 1);
      unsigned dlc = (e == E_FLAT_GLBL) ? instField(i, 12, 1) : instField(i, 15, 1);
      if (!glc && !dlc) {
        d = 0;
        for (unsigned r = 0; r < R_COUNT; r++)
          if (r != R_EXEC && r != R_EXEC + 1 && regHas(&op->use, r)) d = umax2(d, cs[r]);
        if (e == E_MUBUF || e == E_MTBUF) {
          unsigned idxen = instField(i, 13, 1), offen = instField(i, 12, 1), vaddr = instField(i, 32, 8);
          if (idxen) d = umax2(d, cv[vaddr]);
          if (offen) d = umax2(d, cv[vaddr + idxen]);
        } else {
          unsigned saddr = instField(i, 48, 7), vaddr = instField(i, 32, 8);
          d = umax2(d, cv[vaddr]);
          if (saddr == R_NULL) d = umax2(d, cv[vaddr + 1]);
        }
        if (execPartial && d == 0) d = 1;
      }
    }
    unsigned vdst = (e == E_MUBUF || e == E_MTBUF || e == E_MIMG) ? instField(i, 40, 8) : instField(i, 56, 8);
    uint8_t dhb = (d < 2) ? 0u : 32u;
    for (unsigned j = 0; j < nw && vdst + j < 256; j++) { cv[vdst + j] = d; dh[vdst + j] = dhb; }
  }
}
// Prove that a v_readfirstlane_b32 on an ACT_UNIF (cv==1) VGPR is 100% unobservable in an all-inactive
// SIMD32 half (m126==0 for all 32 lanes): tainted SGPRs derived from sdst may ONLY feed pure scalar ALU
// or guarded VALU ops, and must be completely dead before any exec widening, branch, SMEM/VMEM/MIMG/DS/EXP,
// or s_sendmsg.
static int rflActUnifSafe(const C *c, int startBi, uint32_t startK, unsigned sdst) {
  if (sdst >= R_SCC || sdst == R_NULL) return 1;
  int nb = c->nblock;
  Regs *tIn = calloc((size_t)nb, sizeof(Regs));
  uint8_t *inq = calloc((size_t)nb, 1);
  int *q = malloc((size_t)nb * sizeof(int));
  if (!tIn || !inq || !q) { free(tIn); free(inq); free(q); return 0; }
  int ok = 1, qh = 0, qt = 0, qcap = nb + 1;
  free(q);
  q = malloc((size_t)qcap * sizeof(int));
  if (!q) { free(tIn); free(inq); return 0; }
  Regs initCur = {{0}};
  if (regHas(&c->op[c->block[startBi].first + startK].after, sdst)) regPut(&initCur, sdst);
  // Step from startK + 1 to end of startBi; then BFS over successors.
  int firstPass = 1;
  int bi = startBi;
  for (;;) {
    const Block *b = &c->block[bi];
    Regs cur = firstPass ? initCur : tIn[bi];
    uint32_t k0 = firstPass ? (startK + 1u) : 0u;
    firstPass = 0;
    for (uint32_t k = k0; k < b->count && ok; k++) {
      const Op *op = &c->op[b->first + k];
      const Inst *i = &op->i;
      int e = i->row->enc;
      const char *nm = i->row->name;
      int hasTaint = (cur.w[0] | cur.w[1] | cur.w[2]) != 0ull;
      if (!hasTaint) break;
      // Any non-shrinking exec write (including non-SOP ops like v_cmp_*_e64 exec / v_readfirstlane / SMEM) is unsafe.
      if (regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) {
        int shrinks_only = (e <= E_SOPP) && (
                           !strcmp(nm, "s_and_saveexec_b64") ||
                           (!strcmp(nm, "s_and_b64") && instField(i, 16, 7) == R_EXEC && (instField(i, 0, 8) == R_EXEC || instField(i, 8, 8) == R_EXEC)) ||
                           (!strcmp(nm, "s_andn2_b64") && instField(i, 16, 7) == R_EXEC && instField(i, 0, 8) == R_EXEC));
        if (!shrinks_only) { ok = 0; break; }
      }
      int usesTaint = ((op->use.w[0] & cur.w[0]) | (op->use.w[1] & cur.w[1]) | (op->use.w[2] & cur.w[2])) != 0ull;
      if (usesTaint) {
        if (isBranch(i) || isSetpc(i)) { ok = 0; break; }
        if (e == E_SOP1 || e == E_SOP2 || e == E_SOPC || e == E_SOPK) {
          if (!strncmp(nm, "s_waitcnt", 9) || !strncmp(nm, "s_setreg", 8) || !strncmp(nm, "s_getreg", 8) ||
              regHas(&op->def, R_EXEC) || regHas(&op->def, R_EXEC + 1)) { ok = 0; break; }
          for (int w = 0; w < 3; w++) cur.w[w] |= op->def.w[w];
        } else if (e == E_VOP1 || e == E_VOP2 || e == E_VOP3 || e == E_VOP3P || e == E_VOPC) {
          if (!strcmp(nm, "v_readfirstlane_b32") || !strcmp(nm, "v_readlane_b32") || !strcmp(nm, "v_writelane_b32") ||
              !strcmp(nm, "v_permlane16_b32") || !strcmp(nm, "v_permlanex16_b32") || !strncmp(nm, "v_cmpx", 6)) {
            ok = 0; break;
          }
          // Conservative: propagate taint to any scalar def of VALU (e.g. carry/vcc) so it cannot leak to branches.
          for (int w = 0; w < 3; w++) cur.w[w] |= op->def.w[w];
        } else {
          ok = 0; break;
        }
      } else {
        for (int w = 0; w < 3; w++) cur.w[w] &= ~op->def.w[w];
      }
      for (int w = 0; w < 3; w++) cur.w[w] &= op->after.w[w];
    }
    if (!ok) break;
    if ((cur.w[0] | cur.w[1] | cur.w[2]) != 0ull) {
      if (b->nnext == 0) { ok = 0; break; }
      for (int s = 0; s < b->nnext; s++) {
        int nx = b->next[s];
        if (nx < 0 || nx >= nb) { ok = 0; break; }
        int added = 0;
        for (int w = 0; w < 3; w++) {
          uint64_t nv = tIn[nx].w[w] | (cur.w[w] & c->block[nx].in.w[w]);
          if (nv != tIn[nx].w[w]) { tIn[nx].w[w] = nv; added = 1; }
        }
        if (added && !inq[nx]) { inq[nx] = 1; q[qt] = nx; qt = (qt + 1) % qcap; }
      }
    }
    if (!ok || qh == qt) break;
    bi = q[qh];
    qh = (qh + 1) % qcap;
    inq[bi] = 0;
  }
  free(tIn); free(inq); free(q);
  return ok;
}
// Exact CFG post-dominator & Wave64 uniformity proof for single-lane W=1 promotion and barrier rounds.
static void analyzeWave64Single(C *c, int check_single) {
  int nb = c->nblock;
  if (nb <= 0 || !c->nop) return;
  int hasBar = 0, hasLds = 0, hasStoreMem = 0, hasStoreImg = 0, hasAtomic = 0, hasRfl = 0, hasMbVar = 0, hasSetExecAll = 0;
  uint8_t *blockHasBar = calloc((size_t)nb, 1);
  if (!blockHasBar) { if (check_single) c->needDual = 1; c->hasDivBarrier = 1; return; }
  for (int b = 0; b < nb; b++) {
    const Block *bk = &c->block[b];
    for (uint32_t k = bk->first; k < bk->first + bk->count; k++) {
      const Inst *i = &c->op[k].i;
      int e = i->row->enc;
      const char *nm = i->row->name;
      if (e == E_SOPP && !strcmp(nm, "s_barrier")) { hasBar = 1; blockHasBar[b] = 1; }
      if (ldsOpClass(i)) { hasLds = 1; if (ldsOpClass(i) == 4) hasAtomic = 1; }
      if (e == E_MUBUF || e == E_MTBUF || e == E_FLAT || e == E_FLAT_GLBL || e == E_FLAT_SCRATCH || e == E_SMEM) {
        if (strstr(nm, "store")) hasStoreMem = 1;
        if (strstr(nm, "atomic")) { hasStoreMem = 1; hasAtomic = 1; }
      } else if (e == E_MIMG) {
        if (strstr(nm, "store")) hasStoreImg = 1;
        if (strstr(nm, "atomic")) { hasStoreImg = 1; hasAtomic = 1; }
      }
      if (!strcmp(nm, "v_readfirstlane_b32") && rflSrc0(i) >= 256) hasRfl = 1;
      if ((!strcmp(nm, "v_mbcnt_lo_u32_b32") || !strcmp(nm, "v_mbcnt_hi_u32_b32")) && instField(i, 32, 9) != 193) hasMbVar = 1;
      if (!strcmp(nm, "s_mov_b64") && instField(i, 16, 7) == R_EXEC && instField(i, 0, 8) == 193) hasSetExecAll = 1;
    }
  }
  if (!hasBar && (!check_single || (!hasRfl && !hasMbVar))) { free(blockHasBar); return; }

  // 1. Compute exact post-dominators (node nb = virtual EXIT) on reverse CFG.
  int N = nb + 1;
  int *rdeg = calloc((size_t)N, sizeof(int));
  int *roff = malloc((size_t)(N + 1) * sizeof(int));
  int *rcur = calloc((size_t)N, sizeof(int));
  int *stk = malloc((size_t)N * sizeof(int));
  int *sidx = calloc((size_t)N, sizeof(int));
  int *post = malloc((size_t)N * sizeof(int));
  uint8_t *vis = calloc((size_t)N, 1);
  int *rev_order = malloc((size_t)N * sizeof(int));
  int *rev_rpo = malloc((size_t)N * sizeof(int));
  int *ipdom = malloc((size_t)N * sizeof(int));
  int *radj = NULL;
  if (!rdeg || !roff || !rcur || !stk || !sidx || !post || !vis || !rev_order || !rev_rpo || !ipdom) {
    if (check_single) c->needDual = 1;
    if (hasBar) c->hasDivBarrier = 1;
    goto done_pdom;
  }
  for (int b = 0; b < nb; b++) {
    if (c->block[b].nnext == 0) rdeg[nb]++;
    else for (int s = 0; s < c->block[b].nnext; s++) rdeg[c->block[b].next[s]]++;
  }
  roff[0] = 0;
  for (int i = 0; i < N; i++) roff[i + 1] = roff[i] + rdeg[i];
  radj = malloc((size_t)(roff[N] + 1) * sizeof(int));
  if (!radj) { if (check_single) c->needDual = 1; if (hasBar) c->hasDivBarrier = 1; goto done_pdom; }
  for (int b = 0; b < nb; b++) {
    if (c->block[b].nnext == 0) radj[roff[nb] + rcur[nb]++] = b;
    else for (int s = 0; s < c->block[b].nnext; s++) {
      int nx = c->block[b].next[s];
      radj[roff[nx] + rcur[nx]++] = b;
    }
  }
  int top = 0, npost = 0;
  stk[top++] = nb; vis[nb] = 1;
  while (top) {
    int u = stk[top - 1], k = sidx[u]++;
    if (k >= rdeg[u]) { post[npost++] = u; top--; continue; }
    int v = radj[roff[u] + k];
    if (!vis[v]) { vis[v] = 1; stk[top++] = v; }
  }
  for (int i = 0; i < N; i++) rev_rpo[i] = -1, ipdom[i] = -1;
  for (int i = 0; i < npost; i++) { rev_order[i] = post[npost - 1 - i]; rev_rpo[rev_order[i]] = i; }
  ipdom[nb] = nb;
  for (int chg = 1; chg;) {
    chg = 0;
    for (int i = 1; i < npost; i++) {
      int b = rev_order[i], d = -1;
      if (c->block[b].nnext == 0) d = nb;
      else for (int s = 0; s < c->block[b].nnext; s++) {
        int x = c->block[b].next[s];
        if (ipdom[x] < 0) continue;
        if (d < 0) { d = x; continue; }
        while (x != d) {
          while (rev_rpo[x] > rev_rpo[d]) x = ipdom[x];
          while (rev_rpo[d] > rev_rpo[x]) d = ipdom[d];
        }
      }
      if (d != ipdom[b]) { ipdom[b] = d; chg = 1; }
    }
  }

  // If we only need hasDivBarrier (for non-single-lane barrier rounds), check all conditional branches directly.
  if (!check_single) {
    uint8_t *seen = malloc((size_t)nb);
    int *q = malloc((size_t)nb * sizeof(int));
    if (!seen || !q) { c->hasDivBarrier = 1; free(seen); free(q); goto done_pdom; }
    for (int b = 0; b < nb && !c->hasDivBarrier; b++) {
      const Block *bk = &c->block[b];
      if (bk->nnext != 2) continue;
      int P = ipdom[b];
      if (P < 0) { c->hasDivBarrier = 1; break; }
      memset(seen, 0, (size_t)nb);
      int qh = 0, qt = 0;
      for (int s = 0; s < 2; s++) {
        int nx = bk->next[s];
        if (nx != P && nx >= 0 && nx < nb && !seen[nx]) { seen[nx] = 1; q[qt++] = nx; }
      }
      while (qh < qt) {
        int u = q[qh++];
        if (blockHasBar[u]) { c->hasDivBarrier = 1; break; }
        for (int s = 0; s < c->block[u].nnext; s++) {
          int nx = c->block[u].next[s];
          if (nx != P && nx >= 0 && nx < nb && !seen[nx]) { seen[nx] = 1; q[qt++] = nx; }
        }
      }
    }
    free(seen); free(q);
    goto done_pdom;
  }

  // 2a. Exact per-SIMD32-half non-empty EXEC greatest fixpoint (depends only on CFG + s_cbranch_execz/nz + EXEC ops).
  // A half reaching block bi with inHalfNE[bi]==1 is proven to satisfy simd_any(m126)==true at block entry.
  Regs *inHalfNeS = calloc((size_t)nb, sizeof(Regs));
  Regs *outHalfNeS = calloc((size_t)nb, sizeof(Regs));
  uint8_t *inHalfNE = calloc((size_t)nb, 1);
  uint8_t (*outHalfNE)[2] = calloc((size_t)nb, 2);
  uint8_t *neVis = calloc((size_t)nb, 1);

  // 2. Joint fixpoint: 3-state Wave64 uniformity + half-divergent branch control-dependence tainting.
  uint8_t (*inV)[256] = calloc((size_t)nb, 256);
  uint8_t (*outV)[256] = calloc((size_t)nb, 256);
  uint8_t (*inDh)[256] = calloc((size_t)nb, 256);
  uint8_t (*outDh)[256] = calloc((size_t)nb, 256);
  uint8_t (*inS)[R_COUNT] = calloc((size_t)nb, R_COUNT);
  uint8_t (*outS)[R_COUNT] = calloc((size_t)nb, R_COUNT);
  Regs *inFullS = calloc((size_t)nb, sizeof(Regs));
  Regs *outFullS = calloc((size_t)nb, sizeof(Regs));
  uint8_t (*taintV)[256] = calloc((size_t)nb, 256);
  uint8_t (*taintS)[R_COUNT] = calloc((size_t)nb, R_COUNT);
  uint8_t *inE = calloc((size_t)nb, 1), *outE = calloc((size_t)nb, 1);
  uint8_t *bvis = calloc((size_t)nb, 1), *divBr = calloc((size_t)nb, 1);
  uint8_t *seen = malloc((size_t)nb), *seen1 = malloc((size_t)nb);
  int *q = malloc((size_t)nb * sizeof(int));
  if (!inHalfNeS || !outHalfNeS || !inHalfNE || !outHalfNE || !neVis ||
      !inV || !outV || !inDh || !outDh || !inS || !outS || !inFullS || !outFullS || !taintV || !taintS || !inE || !outE || !bvis || !divBr || !seen || !seen1 || !q) {
    c->needDual = 1; if (hasBar) c->hasDivBarrier = 1;
    goto done_unif;
  }
  for (int chg = 1; chg;) {
    chg = 0;
    for (int oi = 0; oi < c->norder; oi++) {
      int bi = c->order[oi];
      const Block *b = &c->block[bi];
      Regs neS = {{0}};
      uint8_t ne = 0;
      if (bi != 0) {
        int first = 1;
        for (int pr = 0; pr < b->nprev; pr++) {
          int pb = b->prev[pr];
          if (!neVis[pb]) continue;
          const Block *bp = &c->block[pb];
          uint8_t edgeNE = 1;
          int matched = 0;
          for (int sx = 0; sx < bp->nnext; sx++) {
            if (bp->next[sx] == bi) { edgeNE &= outHalfNE[pb][sx]; matched = 1; }
          }
          if (!matched) edgeNE = 0;
          if (first) { neS = outHalfNeS[pb]; ne = edgeNE; first = 0; }
          else {
            for (int w = 0; w < 3; w++) neS.w[w] &= outHalfNeS[pb].w[w];
            ne &= edgeNE;
          }
        }
        setFullS(&neS, R_EXEC, ne);
      }
      Regs cnes = neS;
      uint8_t cne = ne;
      for (uint32_t k = 0; k < b->count; k++) {
        const Op *op = &c->op[b->first + k];
        if (!isBranch(&op->i)) stepHalfNe(op, &cnes, &cne);
      }
      uint8_t e0 = cne, e1 = cne;
      if (b->count && b->nnext == 2 && b->exitKind[R_EXEC] == KIND_M) {
        const Inst *br = &c->op[b->first + b->count - 1].i;
        if (isBranch(br) && br->row->enc == E_SOPP) {
          if (br->row->op == 8) { e0 = 0; e1 = 1; }      // s_cbranch_execz: next[0]=zero, next[1]=non-zero
          else if (br->row->op == 9) { e0 = 1; e1 = 0; } // s_cbranch_execnz: next[0]=non-zero, next[1]=zero
        }
      }
      if (!neVis[bi] || ne != inHalfNE[bi] || memcmp(&neS, &inHalfNeS[bi], sizeof neS) ||
          memcmp(&cnes, &outHalfNeS[bi], sizeof cnes) || e0 != outHalfNE[bi][0] || e1 != outHalfNE[bi][1]) {
        neVis[bi] = 1;
        inHalfNE[bi] = ne; inHalfNeS[bi] = neS;
        outHalfNeS[bi] = cnes; outHalfNE[bi][0] = e0; outHalfNE[bi][1] = e1;
        chg = 1;
      }
    }
  }

  // Precompute per-block defined VGPRs & SGPRs for fast control-dependence tainting.
  uint64_t (*blkDefV)[4] = calloc((size_t)nb, 4 * sizeof(uint64_t));
  Regs *blkDefS = calloc((size_t)nb, sizeof(Regs));
  if (!blkDefV || !blkDefS) {
    c->needDual = 1; if (hasBar) c->hasDivBarrier = 1;
    free(blkDefV); free(blkDefS);
    goto done_unif;
  }
  for (int b = 0; b < nb; b++) {
    const Block *bk = &c->block[b];
    for (uint32_t k = 0; k < bk->count; k++) {
      const Op *op = &c->op[bk->first + k];
      for (int w = 0; w < 3; w++) blkDefS[b].w[w] |= op->def.w[w];
      const Inst *i = &op->i;
      int e = i->row->enc;
      if (e == E_VOP1 || e == E_VOP2 || e == E_VOP3 || e == E_VOP3P) {
        if (strncmp(i->row->name, "v_cmp", 5) && strcmp(i->row->name, "v_readfirstlane_b32") && strcmp(i->row->name, "v_readlane_b32")) {
          unsigned vd = (e == E_VOP3 || e == E_VOP3P) ? instField(i, 0, 8) : instField(i, 17, 8);
          if (vd < 256) blkDefV[b][vd >> 6] |= 1ull << (vd & 63);
          if (vd + 1 < 256 && (strstr(i->row->name, "_f64") || strstr(i->row->name, "_b64") || strstr(i->row->name, "_i64") || strstr(i->row->name, "_u64")))
            blkDefV[b][(vd + 1) >> 6] |= 1ull << ((vd + 1) & 63);
        }
      } else if (e == E_MUBUF || e == E_MTBUF || e == E_FLAT || e == E_FLAT_GLBL || e == E_FLAT_SCRATCH || e == E_MIMG || e == E_DS) {
        unsigned nw = memWriteDwords(i);
        unsigned vd = (e == E_MUBUF || e == E_MTBUF || e == E_MIMG) ? instField(i, 40, 8) : instField(i, 56, 8);
        for (unsigned j = 0; j < nw && vd + j < 256; j++) blkDefV[b][(vd + j) >> 6] |= 1ull << ((vd + j) & 63);
      }
    }
  }

  unsigned g0 = c->p->group[0] ? c->p->group[0] : 1u;
  unsigned g1 = c->p->group[1] ? c->p->group[1] : 1u;
  unsigned g2 = c->p->group[2] ? c->p->group[2] : 1u;
  unsigned gthr = g0 * g1 * g2;

  int hasUnreachLoop = 0;
  for (int chg = 1; chg;) {
    chg = 0;
    for (int oi = 0; oi < c->norder; oi++) {
      int bi = c->order[oi];
      const Block *b = &c->block[bi];
      uint8_t v[256] = {0}, dh[256] = {0}, s[R_COUNT] = {0}, ed = 0;
      Regs fs = {{0}};
      int haveFs = 0;
      if (bi == 0) {
        if ((gthr % 64u) != 0u || c->p->stage == GPU_MESH) ed = 1;
        else setFullS(&fs, R_EXEC, 1);
        haveFs = 1;
        for (uint32_t k = 0; k < c->p->ninit; k++) {
          const gpuInit *in = &c->p->init[k];
          if (!in->vgpr || in->kind == GPU_IN_VERTEX_ID || in->kind == GPU_IN_CONST) continue;
          for (unsigned j = 0; j < in->count && in->reg + j < 256; j++) {
            uint8_t bw = 32u;
            if (in->kind == GPU_IN_LOCAL_ID) {
              unsigned dim = (in->index + j) % 3u;
              unsigned gl = dim == 0 ? g0 : dim == 1 ? g1 : g2;
              bw = ubitWidth(gl);
            } else if (in->kind == GPU_IN_LOCAL_ID_PACKED) {
              bw = g2 > 1u ? (uint8_t)(20u + ubitWidth(g2)) : g1 > 1u ? (uint8_t)(10u + ubitWidth(g1)) : ubitWidth(g0);
              if (bw > 32u) bw = 32u;
            }
            if (bw > 0u) { v[in->reg + j] = 2; dh[in->reg + j] = bw; }
          }
        }
      }
      for (int pr = 0; pr < b->nprev; pr++) {
        int pb = b->prev[pr];
        if (!bvis[pb]) continue;
        for (int r = 0; r < 256; r++) {
          v[r] = umax2(v[r], outV[pb][r]);
          dh[r] = umax2(dh[r], outDh[pb][r]);
        }
        for (int r = 0; r < R_COUNT; r++) s[r] = umax2(s[r], outS[pb][r]);
        if (!haveFs) { fs = outFullS[pb]; haveFs = 1; }
        else for (int w = 0; w < 3; w++) fs.w[w] &= outFullS[pb].w[w];
        ed |= outE[pb];
      }
      for (int r = 0; r < 256; r++) {
        v[r] = umax2(v[r], taintV[bi][r]);
        if (taintV[bi][r] >= 2) dh[r] = 32;
      }
      for (int r = 0; r < R_COUNT; r++) {
        s[r] = umax2(s[r], taintS[bi][r]);
        if (taintS[bi][r] >= 2) fs.w[r >> 6] &= ~(1ull << (r & 63));
      }
      uint8_t cv[256], cdh[256], cs[R_COUNT], ced = ed, cne = inHalfNE[bi];
      Regs cfs = fs, cnes = inHalfNeS[bi];
      memcpy(cv, v, 256); memcpy(cdh, dh, 256); memcpy(cs, s, R_COUNT);
      for (uint32_t k = 0; k < b->count; k++) {
        const Op *op = &c->op[b->first + k];
        stepW64Unif(op, cv, cdh, cs, &cfs, &ced, cne);
        if (!isBranch(&op->i)) stepHalfNe(op, &cnes, &cne);
      }
      if (!bvis[bi] || memcmp(v, inV[bi], 256) || memcmp(cv, outV[bi], 256) ||
          memcmp(dh, inDh[bi], 256) || memcmp(cdh, outDh[bi], 256) ||
          memcmp(s, inS[bi], R_COUNT) || memcmp(cs, outS[bi], R_COUNT) ||
          memcmp(&fs, &inFullS[bi], sizeof fs) || memcmp(&cfs, &outFullS[bi], sizeof cfs) ||
          ed != inE[bi] || ced != outE[bi]) {
        bvis[bi] = 1;
        memcpy(inV[bi], v, 256); memcpy(outV[bi], cv, 256);
        memcpy(inDh[bi], dh, 256); memcpy(outDh[bi], cdh, 256);
        memcpy(inS[bi], s, R_COUNT); memcpy(outS[bi], cs, R_COUNT);
        inFullS[bi] = fs; outFullS[bi] = cfs;
        inE[bi] = ed; outE[bi] = ced;
        chg = 1;
      }
      // Check if terminating conditional branch may diverge across Wave64 halves.
      if (b->nnext == 2 && b->count) {
        const Inst *br = &c->op[b->first + b->count - 1].i;
        if (isBranch(br)) {
          int op = br->row->op;
          // For barrier safety, conservatively treat all mask branches (vcc/exec) and divergent scc branches as potentially half-divergent.
          int isBarDiv = (op == 6 || op == 7 || op == 8 || op == 9 || ((op == 4 || op == 5) && cs[R_SCC] == 2));
          // For value uniformity tainting, a vcc/exec branch with ALL_UNIF condition (cs[R_VCC]==0 / ced==0) agrees across all halves that have active lanes.
          int isValDiv = (hasSetExecAll && c->p->stage == GPU_COMPUTE) ? isBarDiv :
                         (((op == 6 || op == 7) && cs[R_VCC] != 0) ||
                          ((op == 8 || op == 9) && ced != 0) ||
                          ((op == 4 || op == 5) && cs[R_SCC] == 2));
          if (isBarDiv && hasBar && !c->hasDivBarrier) {
            int P = ipdom[bi];
            if (P < 0) {
              c->hasDivBarrier = 1;
            } else {
              memset(seen, 0, (size_t)nb);
              int qh = 0, qt = 0;
              for (int sx = 0; sx < 2; sx++) {
                int nx = b->next[sx];
                if (nx != P && nx >= 0 && nx < nb && !seen[nx]) { seen[nx] = 1; q[qt++] = nx; }
              }
              while (qh < qt) {
                int u = q[qh++];
                if (blockHasBar[u]) { c->hasDivBarrier = 1; break; }
                for (int sx = 0; sx < c->block[u].nnext; sx++) {
                  int nx = c->block[u].next[sx];
                  if (nx != P && nx >= 0 && nx < nb && !seen[nx]) { seen[nx] = 1; q[qt++] = nx; }
                }
              }
            }
          }
          if (isValDiv && !divBr[bi]) {
            divBr[bi] = 1;
            int P = ipdom[bi];
            if (P < 0) {
              hasUnreachLoop = 1;
              if (hasBar) c->hasDivBarrier = 1;
            } else {
              uint64_t dv[4] = {0}; Regs ds = {{0}};
              uint8_t *armSeen[2] = {seen, seen1};
              for (int sx = 0; sx < 2; sx++) {
                memset(armSeen[sx], 0, (size_t)nb);
                int qh = 0, qt = 0;
                int nx = b->next[sx];
                if (nx != P && nx >= 0 && nx < nb) { armSeen[sx][nx] = 1; q[qt++] = nx; }
                while (qh < qt) {
                  int u = q[qh++];
                  if (blockHasBar[u]) c->hasDivBarrier = 1;
                  for (int w = 0; w < 4; w++) dv[w] |= blkDefV[u][w];
                  for (int w = 0; w < 3; w++) ds.w[w] |= blkDefS[u].w[w];
                  for (int s2 = 0; s2 < c->block[u].nnext; s2++) {
                    int n2 = c->block[u].next[s2];
                    if (n2 != P && n2 >= 0 && n2 < nb && !armSeen[sx][n2]) { armSeen[sx][n2] = 1; q[qt++] = n2; }
                  }
                }
              }
              if (P < nb) {
                for (int r = 0; r < 256; r++) if ((dv[r >> 6] >> (r & 63) & 1ull) && taintV[P][r] < 2) { taintV[P][r] = 2; chg = 1; }
                for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&ds, r) && taintS[P][r] < 2) { taintS[P][r] = 2; chg = 1; }
              }
              // Taint every interior reconvergence block reachable from BOTH arms without passing through P.
              for (int u = 0; u < nb; u++) {
                if (!(seen[u] && seen1[u])) continue;
                for (int r = 0; r < 256; r++) if ((dv[r >> 6] >> (r & 63) & 1ull) && taintV[u][r] < 2) { taintV[u][r] = 2; chg = 1; }
                for (unsigned r = 0; r < R_COUNT; r++) if (regHas(&ds, r) && taintS[u][r] < 2) { taintS[u][r] = 2; chg = 1; }
              }
            }
          }
        }
      }
    }
  }

  // 3. Check barrier uniformity.
  if (hasBar && c->hasDivBarrier) {
    if (c->p->stage == GPU_COMPUTE) c->needDual = 1;
    else if (c->p->stage == GPU_MESH && (hasLds || hasStoreMem || hasStoreImg)) c->needDual = 1;
  }
  if (hasUnreachLoop && (hasBar || hasRfl)) c->needDual = 1;

  // 4. Verify every v_readfirstlane_b32 (VGPR src) and v_mbcnt (var mask).
  if (!c->needDual && (hasRfl || hasMbVar)) {
    // Track which SGPRs defined in block b would escape a half-divergent branch region into ipdom[B].
    Regs *escapeMask = calloc((size_t)nb, sizeof(Regs));
    if (!escapeMask) { c->needDual = 1; }
    else {
      for (int b = 0; b < nb; b++) {
        if (!divBr[b]) continue;
        int P = ipdom[b];
        if (P < 0 || P >= nb) continue;
        memset(seen, 0, (size_t)nb);
        int qh = 0, qt = 0;
        for (int sx = 0; sx < 2; sx++) {
          int nx = c->block[b].next[sx];
          if (nx != P && nx >= 0 && nx < nb && !seen[nx]) { seen[nx] = 1; q[qt++] = nx; }
        }
        while (qh < qt) {
          int u = q[qh++];
          for (int w = 0; w < 3; w++) escapeMask[u].w[w] |= c->block[P].in.w[w];
          for (int sx = 0; sx < c->block[u].nnext; sx++) {
            int nx = c->block[u].next[sx];
            if (nx != P && nx >= 0 && nx < nb && !seen[nx]) { seen[nx] = 1; q[qt++] = nx; }
          }
        }
      }
      for (int oi = 0; oi < c->norder && !c->needDual; oi++) {
        int bi = c->order[oi];
        const Block *b = &c->block[bi];
        uint8_t cv[256], cdh[256], cs[R_COUNT], ced = inE[bi], cne = inHalfNE[bi];
        Regs cfs = inFullS[bi], cnes = inHalfNeS[bi];
        memcpy(cv, inV[bi], 256); memcpy(cdh, inDh[bi], 256); memcpy(cs, inS[bi], R_COUNT);
        for (uint32_t k = 0; k < b->count && !c->needDual; k++) {
          const Op *op = &c->op[b->first + k];
          const Inst *i = &op->i;
          const char *nm = i->row->name;
          if (!strcmp(nm, "v_readfirstlane_b32") && rflSrc0(i) >= 256) {
            unsigned vreg = rflSrc0(i) - 256u, sdst = rflDst(i);
            int escapes = 0;
            if (sdst < R_SCC && regHas(&escapeMask[bi], sdst)) {
              // Exact def-free liveness check: does this specific definition of sdst reach block exit and an enclosing divBr's ipdom?
              int liveEnd = 1;
              for (uint32_t j = k; j < b->count; j++) {
                if (j > k && regHas(&c->op[b->first + j].def, sdst)) { liveEnd = 0; break; }
                if (!regHas(&c->op[b->first + j].after, sdst)) { liveEnd = 0; break; }
              }
              if (liveEnd) {
                // Check if sdst is live-in along a def-free path from bi to any P = ipdom[B] where bi in Region(B).
                for (int db = 0; db < nb && !escapes; db++) {
                  if (!divBr[db]) continue;
                  int P = ipdom[db];
                  if (P < 0 || P >= nb || !regHas(&c->block[P].in, sdst)) continue;
                  // Check if bi is in Region(db)
                  memset(seen, 0, (size_t)nb);
                  int qh = 0, qt = 0, inReg = 0;
                  for (int sx = 0; sx < 2; sx++) {
                    int nx = c->block[db].next[sx];
                    if (nx != P && nx >= 0 && nx < nb && !seen[nx]) { seen[nx] = 1; q[qt++] = nx; }
                  }
                  while (qh < qt) {
                    int u = q[qh++];
                    if (u == bi) { inReg = 1; break; }
                    for (int sx = 0; sx < c->block[u].nnext; sx++) {
                      int nx = c->block[u].next[sx];
                      if (nx != P && nx >= 0 && nx < nb && !seen[nx]) { seen[nx] = 1; q[qt++] = nx; }
                    }
                  }
                  if (!inReg) continue;
                  // BFS from bi's successors along live, def-free paths for sdst to see if P is reachable.
                  memset(seen, 0, (size_t)nb);
                  qh = 0; qt = 0;
                  for (int sx = 0; sx < b->nnext; sx++) {
                    int nx = b->next[sx];
                    if (nx == P) { escapes = 1; break; }
                    if (nx >= 0 && nx < nb && !seen[nx] && regHas(&c->block[nx].in, sdst)) { seen[nx] = 1; q[qt++] = nx; }
                  }
                  while (qh < qt && !escapes) {
                    int u = q[qh++];
                    if (regHas(&blkDefS[u], sdst)) continue;
                    for (int sx = 0; sx < c->block[u].nnext; sx++) {
                      int nx = c->block[u].next[sx];
                      if (nx == P) { escapes = 1; break; }
                      if (nx >= 0 && nx < nb && !seen[nx] && regHas(&c->block[nx].in, sdst)) { seen[nx] = 1; q[qt++] = nx; }
                    }
                  }
                }
              }
            }
            if ((cv[vreg] == 0 || (cv[vreg] == 1 && (cne || rflActUnifSafe(c, bi, k, sdst)))) && !escapes) {
              // Proven ALL_UNIF across all live lanes, or ACT_UNIF with proven non-empty SIMD32 half (cne),
              // or ACT_UNIF whose result is provably unobservable in an empty half.
            } else if (!hasAtomic && !escapes) {
              // Verify waterfall loop: v_cmp_eq(sdst, vreg) followed by s_and_saveexec_b64 (or v_cmpx_eq) in this block.
              int cmp_at = -1, has_save = 0;
              for (uint32_t j = k + 1; j < b->count; j++) {
                const Inst *ij = &c->op[b->first + j].i;
                int cmpx = 0;
                if (cmp_at < 0 && isWaterfallCmpEq(ij, sdst, vreg, &cmpx)) {
                  cmp_at = (int)j;
                  if (cmpx) { has_save = 1; break; }
                } else if (cmp_at >= 0 && !strcmp(ij->row->name, "s_and_saveexec_b64")) { has_save = 1; break; }
              }
              if (!has_save) c->needDual = 1;
            } else {
              c->needDual = 1;
            }
          } else if ((!strcmp(nm, "v_mbcnt_lo_u32_b32") || !strcmp(nm, "v_mbcnt_hi_u32_b32"))) {
            unsigned s0 = instField(i, 32, 9);
            if (s0 != 193 && (s0 >= 256 || (s0 < R_SCC && cs[s0] == 2))) c->needDual = 1;
          }
          stepW64Unif(op, cv, cdh, cs, &cfs, &ced, cne);
          if (!isBranch(&op->i)) stepHalfNe(op, &cnes, &cne);
        }
      }
      free(escapeMask);
    }
  }

  free(blkDefV); free(blkDefS);
done_unif:
  free(inHalfNeS); free(outHalfNeS); free(inHalfNE); free(outHalfNE); free(neVis);
  free(inV); free(outV); free(inDh); free(outDh); free(inS); free(outS); free(inFullS); free(outFullS); free(taintV); free(taintS);
  free(inE); free(outE); free(bvis); free(divBr); free(seen); free(seen1); free(q);
done_pdom:
  free(radj); free(rdeg); free(roff); free(rcur); free(stk); free(sidx);
  free(post); free(vis); free(rev_order); free(rev_rpo); free(ipdom);
  free(blockHasBar);
}
static void coherentText(Text *t) {
  static const char *const what[] = {
    "device const uint *", "const device uint *", "device uint *",
    "device const uchar *", "device uchar *", "device const ushort *", "device ushort *",
    "device const char *", "device const short *",
    "device packed_uint", "device const packed_uint", "const device packed_uint"
  };
  Text o = {0};
  const char *s = t->p;
  while (*s) {
    size_t n = 0;
    for (unsigned k = 0; k < sizeof what / sizeof *what && !n; k++) {
      if (!strncmp(s, what[k], strlen(what[k])) && (s == t->p || !isalnum((unsigned char)s[-1]))) n = strlen(what[k]);
    }
    if (n) {
      int already = (s - t->p >= 17 && !memcmp(s - 17, "coherent(device) ", 17));
      if (already) textAdd(&o, "%.*s", (int)n, s);
      else textAdd(&o, "coherent(device) %.*s", (int)n, s);
      s += n; continue;
    }
    const char *e = s + 1;
    while (*e && *e != 'd' && *e != 'c') e++;
    textAdd(&o, "%.*s", (int)(e - s), s);
    s = e;
  }
  free(t->p);
  *t = o;
}
static gpuOptions resolveGpuOptions(const gpuOptions *o) {
  gpuOptions eff = {0};
  if (o) eff = *o;
  if (!eff.env_resolved) {
    uint32_t f = shaderEnvFlags();
    eff.tg64_mode = (f & SHADER_OPT_TG64_ON) ? 2u : (f & SHADER_OPT_TG64_OFF) ? 1u : 0u;
    eff.force_dual = (f & SHADER_OPT_FORCE_DUAL) ? 1u : 0u;
    eff.gpu_tripwires = (f & SHADER_OPT_GPU_TRIPWIRES) ? 1u : 0u;
    eff.disable_hw_rt = (f & SHADER_OPT_NO_HW_RT) ? 1u : 0u;
    eff.rawpages = (f & SHADER_OPT_RAWPAGES) ? ((f & SHADER_OPT_RAWPAGES_W) ? 2u : 1u) : 0u;
    eff.readthrough = (f & SHADER_OPT_READTHROUGH) ? ((f & SHADER_OPT_READTHROUGH_COUNT) ? 2u : 1u) : 0u;
    if ((f & SHADER_OPT_READTHROUGH) && (f & SHADER_OPT_READTHROUGH_DESC)) eff.rx_mode |= RX_M_DESC;
    if ((f & SHADER_OPT_READTHROUGH) && (f & SHADER_OPT_READTHROUGH_POISON)) eff.rx_mode |= RX_M_POISON;
    eff.env_resolved = 1u;
  }
  return eff;
}
// Prove a negative on the decoded program, before either MSL path discards its CFG.
// Only pure read-only MIMG opcodes are exempted; any write or unknown MIMG opcode stays conservative.
static uint16_t csNo1d(const C *c) {
  if (c->p->stage != GPU_COMPUTE) return 0;
  for (uint32_t j = 0; j < c->nop; ++j) {
    const Inst *i = &c->op[j].i;
    if (!i->row) return 0;
    if (i->row->enc == E_MIMG) {
      unsigned dim = instField(i, 3, 3);
      if (dim == 0u || dim == 4u) {
        const char *nm = i->row->name;
        if (strncmp(nm, "image_load", 10) != 0 &&
            strncmp(nm, "image_sample", 12) != 0 &&
            strncmp(nm, "image_gather", 12) != 0 &&
            strncmp(nm, "image_get_", 10) != 0 &&
            strncmp(nm, "image_bvh", 9) != 0)
          return 0;
      }
    }
  }
  return 1;
}

// programRead follows branches for both emitters. Look before any store can be folded away.
// memWritten is never set. The page checks can make atomic marks of their own.
int gpuOnlyMark(const C *c) {
  if (c->p->stage != GPU_PIXEL || !(c->p->flags & GPU_F_CONST_READS) || c->rawpages || c->readthrough) return 0;
  int picture = 0;
  for (uint32_t j = 0; j < c->nop; j++) {
    const Inst *i = &c->op[j].i;
    const char *n = i->row->name;
    if (i->row->enc == E_MIMG) picture |= (storeOrLoad(i) & WROTE_IMAGE) != 0;
    else if ((barrierMemEffect(i) & 1u) || !strcmp(n, "ds_append") || !strcmp(n, "ds_consume") || !strcmp(n, "ds_ordered_count")) return 0;
  }
  return picture;
}
static void textFacts(const C *c, gpuReflect *r) {
  r->cs_no_1d = csNo1d(c);
  r->const_reads = gpuOnlyMark(c);
}
// mode: 0 = try single-lane W=1 (zero cross-lane barriers), 1 = try tg64 W=1 (2 SIMD32s/wave, half VGPRs), 2 = force dual W=2
static gpuErr gpuTranslateOptsDual(const gpuProgram *p, const gpuOptions *o, int mode, char **text, size_t *n, gpuReflect *r, char why[160]) {
  C *c = calloc(1, sizeof *c);
  Text t = {0};
  int w64 = !(p->flags & GPU_F_WAVE32);
  unsigned threads = p->group[0] * p->group[1] * p->group[2];
  uint32_t tg_mode = o ? o->tg64_mode : 0u;
  int force_dual = (mode >= 2) || (o && o->force_dual != 0u);
  unsigned split = (w64 && p->stage == GPU_COMPUTE && threads > 64u && threads <= 512u && (threads % 64u) == 0u && p->lds_bytes == 0u)
                     ? (threads / 64u) : 1u;
  int can_tg64 = !force_dual && w64 && p->stage == GPU_COMPUTE &&
                 ((threads > 32 && threads <= 64 && p->lds_bytes <= 32684u) || split > 1u) &&
                 ((mode == 1) || tg_mode == 2u);
  int try_single = !force_dual && w64 && (p->stage == GPU_COMPUTE || (p->stage == GPU_MESH && p->vgprs <= 160)) && threads > 0 && threads <= 512 && p->lds_bytes <= 32764u;
  c->p = p, c->wave64 = w64, c->tg64 = can_tg64, c->tg64Forced = (tg_mode == 2u), c->waveSplit = (can_tg64 && split > 1u) ? split : 1u, c->dual = w64 && ((p->stage == GPU_COMPUTE || p->stage == GPU_MESH) && !try_single), c->lossy = p->stage != GPU_COMPUTE && p->stage != GPU_MESH;
  c->compatRtz = o && o->compat_fp16_rtz ? 1 : 0;
  c->fastMath = o && o->fast_math ? 1 : 0;
  c->disableHwRt = o && o->disable_hw_rt ? 1 : 0;
  c->rtNative = o && o->rt_native && p->stage == GPU_COMPUTE ? 1 : 0;
  c->rtBranch = c->rtNative && o->rt_native == 2u && !(c->p->forms & SHADER_FORM_RT_ALL); rtChoose(c);
  c->rawpages = o ? (int)o->rawpages : 0;  // 0 off, 1 R+W, 2 W only
  c->readthrough = o && o->readthrough ? 1 : 0;  // MC2-RT-GPU
  c->rxCount = o && o->readthrough == 2u;      // the counting measurement form
  if (o) c->rxKinds = o->rx_kinds, c->rxLo = o->rx_lo, c->rxHi = o->rx_hi, c->rxMode = o->rx_mode;
  c->dualSourceBlend = o && o->dual_source_blend ? 1 : 0;
  c->compactAttrs = o && o->compact_attrs ? 1 : 0;
  c->uintTargets = o ? o->uint_targets : 0u;
  c->sintTargets = o ? o->sint_targets : 0u;
  c->extraAttrMask = o ? o->extra_attr_mask : 0u;
  c->extraAttrLMask = o ? o->extra_attr_l_mask : 0u;
  c->extraAttrHMask = o ? o->extra_attr_h_mask : 0u;
  c->attrWidthA = o ? o->attr_width_a : 0ull;
  c->hasPsRtMask = o && o->has_ps_rt_mask ? 1u : 0u;
  c->psRtChanMask = o ? o->ps_rt_chan_mask : 0u;
  if (o && o->has_vfetch_map) {
    c->hasVfetchMap = 1;
    memcpy(c->vfetchSlot, o->vfetch_slot, sizeof c->vfetchSlot);
    memcpy(c->vfetchInst, o->vfetch_instanced, sizeof c->vfetchInst);
    memcpy(c->vfetchStep, o->vfetch_step, sizeof c->vfetchStep);
  }
  why[0] = 0;
  gpuErr e = GPU_OK;
  int next_mode = -1;
  if (setjmp(c->fail)) { strcpy(why, c->why); e = GPU_REFUSED; free(t.p), t = (Text){0}; }
  else {
    modeOk(c);
    programRead(c);
    flow(c);
    // P2-4: Only suppress code_[] emission for farGetpc when the SGPR pair is NOT live out of s_setpc_b64.
    for (int bi = 0; bi < c->nblock; bi++) {
      Block *bk = &c->block[bi];
      if (!bk->count) continue;
      Op *last = &c->op[bk->first + bk->count - 1];
      if (!isSetpc(&last->i)) continue;
      unsigned reg = instField(&last->i, 0, 8);
      if (regHas(&bk->out, reg) || regHas(&bk->out, reg + 1)) {
        for (uint32_t oi = bk->first; oi < bk->first + bk->count; oi++) c->op[oi].farGetpc = 0;
      }
    }
    computeFenceFlow(c);
    computeSmemZeroFlow(c), statedFlow(c);
    computeBarrierFlow(c);
    computeLdsFlow(c);
    if (c->tg64 && c->waveSplit > 1u && (c->usesLds || c->barriers)) c->needDual = 1;
    if (p->stage == GPU_COMPUTE || p->stage == GPU_MESH)
      analyzeWave64Single(c, try_single && !c->tg64);
    if (c->rtNative && try_single && !c->tg64) c->needDual = 1;   // 64 lanes: the native ray text has only the form with one thread per lane (rtAnalyzeLoop)
    if (!(try_single && c->needDual) && !c->dual && gpuc2Enabled(p, o)) {
      char v2_why[160] = "";
      int v2_rc = gpuc2TranslateFromCtx(c, text, n, r, v2_why);
      if (v2_rc == GPU2_OK) {
        textFacts(c, r);
        freeC(c); free(c);
        return GPU_OK;
      }
      if (v2_rc == GPU2_NEED_DUAL) {
        c->needDual = 1;
      } else {
        const char *strict = getenv("XNATIVE_GPUC2_STRICT");
        if (strict && strict[0] && strcmp(strict, "0") != 0) {
          snprintf(why, 160, "gpuc2 strict: %s", v2_why[0] ? v2_why : "fallback");
          freeC(c); free(c);
          return GPU_REFUSED;
        }
      }
    }
    if (!(try_single && c->needDual)) {
      GpucIr ir;
      char ir_err[160] = "";
      if (gpucIrBuild(c, &ir) != 0 || gpucIrVerify(&ir, ir_err, sizeof ir_err) != 0) {
        gpucIrFree(&ir);
        refuse(c, "ir verify failed: %s", ir_err[0] ? ir_err : "oom");
      }
      computeVFloatFlow(c, &ir);
      gpucIrFree(&ir);
      structure(c);
    }
    if (try_single && c->needDual) {
      // Single-lane failed because of Wave64 cross-lane ops.
      // For high-VGPR 1-wave Wave64 shaders (>= 56 VGPRs), try tg64 first to halve register pressure
      // and avoid AGX spills; low-VGPR shaders use zero-barrier hardware-SIMD dual mode.
      unsigned nvgpr = 0;
      for (int vk = 0; vk < 256; vk++) nvgpr += c->usesV[vk] ? 1u : 0u;
      unsigned tg64_min_vgpr = gpuc2Enabled(p, o) || c->rtNative ? 0u : 56u;
      int can_split_now = (split > 1u && !c->usesLds && !c->barriers);
      if (!c->tg64 && p->stage == GPU_COMPUTE && nvgpr >= tg64_min_vgpr &&
          ((threads > 32 && threads <= 64 && p->lds_bytes <= 32684u) || can_split_now) && tg_mode != 1u) {
        next_mode = 1;
      } else {
        next_mode = 2;
      }
    } else {
      c->now = 0;
      assemble(c, &t);
      if (c->coherent) coherentText(&t);
      *text = t.p, *n = t.n, *r = c->r;
      textFacts(c, r);
    }
  }
  freeC(c), free(c);
  if (next_mode >= 0) return gpuTranslateOptsDual(p, o, next_mode, text, n, r, why);
  return e;
}
gpuErr gpuTranslateOpts(const gpuProgram *p, const gpuOptions *o, char **text, size_t *n, gpuReflect *r, char why[160]) {
  gpuOptions eff = resolveGpuOptions(o);
  return gpuTranslateOptsDual(p, &eff, 0, text, n, r, why);
}
// the text alone, for the tool and for reading; the caller frees it
gpuErr gpuTranslate(const gpuProgram *p, char **text, size_t *n, gpuReflect *r, char why[160]) {
  return gpuTranslateOpts(p, 0, text, n, r, why);
}
int gpuBuildIr(const void *gpu_prog, const void *gpu_opts, GpucIr *ir, char why[160]) {
  const gpuProgram *p = (const gpuProgram *)gpu_prog;
  const gpuOptions *o = (const gpuOptions *)gpu_opts;
  memset(ir, 0, sizeof *ir);
  why[0] = 0;
  if (!p) { snprintf(why, 160, "null program"); return GPU_REFUSED; }
  gpuOptions eff = resolveGpuOptions(o);
  C *c = calloc(1, sizeof *c);
  if (!c) { snprintf(why, 160, "oom"); return GPU_REFUSED; }
  c->p = p;
  c->wave64 = !(p->flags & GPU_F_WAVE32);
  c->lossy = p->stage != GPU_COMPUTE && p->stage != GPU_MESH;
  c->fastMath = eff.fast_math ? 1 : 0;
  c->compactAttrs = eff.compact_attrs ? 1 : 0;
  int rc = GPU_OK;
  if (setjmp(c->fail)) {
    snprintf(why, 160, "%s", c->why);
    rc = GPU_REFUSED;
  } else {
    modeOk(c);
    programRead(c);
    flow(c);
    computeFenceFlow(c);
    computeSmemZeroFlow(c), statedFlow(c);
    if (gpucIrBuild(c, ir) != 0) {
      snprintf(why, 160, "gpucIrBuild failed");
      rc = GPU_REFUSED;
    } else if (gpucIrVerify(ir, why, 160) != 0) {
      gpucIrFree(ir);
      rc = GPU_REFUSED;
    }
  }
  freeC(c); free(c);
  return rc;
}
static gpuErr gpuTranslateBoundOpts(const gpuProgram *p, const gpuOptions *o, const void *variant_proof,
                             char **text, size_t *n, gpuReflect *r, void *bind_plan_out, char why[160]) {
  const VariantProof *vp = (const VariantProof *)variant_proof;
  BindPlan *bp_out = (BindPlan *)bind_plan_out;
  if (why) why[0] = 0;
  if (bp_out) gpuc2BindPlanInit(bp_out);
  if (!p || !text || !n || !r) { if (why) snprintf(why, 160, "null args"); return GPU_BAD; }
  gpuOptions eff = resolveGpuOptions(o);
  int w64 = !(p->flags & GPU_F_WAVE32);
  unsigned threads = p->group[0] * p->group[1] * p->group[2];
  uint32_t tg_mode = eff.tg64_mode;
  int force_dual = (eff.force_dual != 0u);
  unsigned split = (w64 && p->stage == GPU_COMPUTE && threads > 64u && threads <= 512u && (threads % 64u) == 0u && p->lds_bytes == 0u)
                     ? (threads / 64u) : 1u;

  for (int mode = 0; mode <= 1; mode++) {
    int can_tg64 = !force_dual && w64 && p->stage == GPU_COMPUTE &&
                   ((threads > 32 && threads <= 64 && p->lds_bytes <= 32684u) || split > 1u) &&
                   ((mode == 1) || tg_mode == 2u);
    if (mode == 1 && !can_tg64) break;
    int try_single = !force_dual && w64 && (p->stage == GPU_COMPUTE || (p->stage == GPU_MESH && p->vgprs <= 160)) &&
                     threads > 0 && threads <= 512 && p->lds_bytes <= 32764u;
    C *c = calloc(1, sizeof *c);
    if (!c) { if (why) snprintf(why, 160, "oom"); return GPU_REFUSED; }
    c->p = p;
    c->wave64 = w64;
    c->tg64 = can_tg64;
    c->tg64Forced = (tg_mode == 2u);
    c->waveSplit = (can_tg64 && split > 1u) ? split : 1u;
    c->dual = w64 && ((p->stage == GPU_COMPUTE || p->stage == GPU_MESH) && !try_single);
    c->lossy = p->stage != GPU_COMPUTE && p->stage != GPU_MESH;
    c->compatRtz = eff.compat_fp16_rtz ? 1 : 0;
    c->fastMath = eff.fast_math ? 1 : 0;
    c->disableHwRt = eff.disable_hw_rt ? 1 : 0;
    c->rtNative = eff.rt_native && p->stage == GPU_COMPUTE ? 1 : 0;
    c->rtBranch = c->rtNative && eff.rt_native == 2u && !(c->p->forms & SHADER_FORM_RT_ALL); rtChoose(c);
    c->rawpages = (int)eff.rawpages;
    c->readthrough = eff.readthrough ? 1 : 0;
    c->rxCount = (eff.readthrough == 2u);
    c->rxKinds = eff.rx_kinds;
    c->rxLo = eff.rx_lo;
    c->rxHi = eff.rx_hi;
    c->rxMode = eff.rx_mode;
    c->dualSourceBlend = eff.dual_source_blend ? 1 : 0;
    c->compactAttrs = eff.compact_attrs ? 1 : 0;
    c->uintTargets = eff.uint_targets;
    c->sintTargets = eff.sint_targets;
    c->extraAttrMask = eff.extra_attr_mask;
    c->extraAttrLMask = eff.extra_attr_l_mask;
    c->extraAttrHMask = eff.extra_attr_h_mask;
    c->attrWidthA = eff.attr_width_a;
    c->hasPsRtMask = eff.has_ps_rt_mask ? 1u : 0u;
    c->psRtChanMask = eff.ps_rt_chan_mask;
    if (eff.has_vfetch_map) {
      c->hasVfetchMap = 1;
      memcpy(c->vfetchSlot, eff.vfetch_slot, sizeof c->vfetchSlot);
      memcpy(c->vfetchInst, eff.vfetch_instanced, sizeof c->vfetchInst);
      memcpy(c->vfetchStep, eff.vfetch_step, sizeof c->vfetchStep);
    }
    int v2_rc = GPU2_FALLBACK;
    if (setjmp(c->fail)) {
      if (why) snprintf(why, 160, "%s", c->why);
      freeC(c); free(c);
      return GPU_REFUSED;
    }
    modeOk(c);
    programRead(c);
    flow(c);
    // P2-4: Only suppress code_[] emission for farGetpc when the SGPR pair is NOT live out of s_setpc_b64.
    for (int bi = 0; bi < c->nblock; bi++) {
      Block *bk = &c->block[bi];
      if (!bk->count) continue;
      Op *last = &c->op[bk->first + bk->count - 1];
      if (!isSetpc(&last->i)) continue;
      unsigned reg = instField(&last->i, 0, 8);
      if (regHas(&bk->out, reg) || regHas(&bk->out, reg + 1)) {
        for (uint32_t oi = bk->first; oi < bk->first + bk->count; oi++) c->op[oi].farGetpc = 0;
      }
    }
    computeFenceFlow(c);
    computeSmemZeroFlow(c), statedFlow(c);
    computeBarrierFlow(c);
    computeLdsFlow(c);
    if (c->tg64 && c->waveSplit > 1u && (c->usesLds || c->barriers)) c->needDual = 1;
    if (p->stage == GPU_COMPUTE || p->stage == GPU_MESH)
      analyzeWave64Single(c, try_single && !c->tg64);
    if (!(try_single && c->needDual) && !c->dual) {
      v2_rc = gpuc2TranslateBoundFromCtx(c, vp, text, n, r, bp_out, why);
      if (v2_rc == GPU2_OK) textFacts(c, r);
    } else if (try_single && c->needDual) {
      v2_rc = GPU2_NEED_DUAL;
    }
    freeC(c); free(c);
    if (v2_rc == GPU2_OK) return GPU_OK;
    if (v2_rc == GPU2_NEED_DUAL && mode == 0 && tg_mode != 1u) continue;
    break;
  }
  return GPU_REFUSED;
}

// R86-47a: every GPU_REFUSED below sets r->why (none is left blank or the generic "msc refused").
static gpuErr gpuCompileMscOpts(const gpuProgram *p, const gpuOptions *o, gpuResult *r) {
  if (!p || (p->stage != GPU_COMPUTE && p->stage != GPU_PIXEL && p->stage != GPU_MESH && p->stage != GPU_VERTEX)) {
    snprintf(r->why, sizeof r->why, "msc: stage %d not supported", p ? (int)p->stage : -1);
    return GPU_REFUSED;
  }
  if (!gpuc2Enabled(p, o) || !gpuc2MscEnabled(p, o)) {
    snprintf(r->why, sizeof r->why, "msc: %s off for this stage", gpuc2Enabled(p, o) ? "MSC" : "gpuc2");
    return GPU_REFUSED;
  }
  gpuOptions eff = resolveGpuOptions(o);
  int raster = p->stage == GPU_PIXEL || p->stage == GPU_VERTEX;
  int w64 = !(p->flags & GPU_F_WAVE32);
  if (!raster) {
    unsigned threads = (p->group[0] ? p->group[0] : 1u) * (p->group[1] ? p->group[1] : 1u) * (p->group[2] ? p->group[2] : 1u);
    if (w64 && (eff.force_dual || threads == 0u || threads > 1024u || p->lds_bytes > 32764u)) {
      snprintf(r->why, sizeof r->why, "msc: wave64 gate (force_dual %u, %u threads, %u LDS bytes)", eff.force_dual, threads, p->lds_bytes);
      return GPU_REFUSED;
    }
  }
  C *c = calloc(1, sizeof *c);
  if (!c) { snprintf(r->why, sizeof r->why, "msc: out of memory"); return GPU_REFUSED; }
  c->p = p;
  c->whole = raster ? 0 : !w64;
  c->wave64 = w64;
  c->lossy = raster ? 1 : 0;
  c->compatRtz = eff.compat_fp16_rtz ? 1 : 0;
  c->fastMath = eff.fast_math ? 1 : 0;
  c->disableHwRt = 1;
  c->rawpages = 0;
  c->readthrough = 0;
  c->dualSourceBlend = eff.dual_source_blend ? 1 : 0;
  if (p->stage == GPU_VERTEX && eff.has_vfetch_map) {
    c->hasVfetchMap = 1;
    memcpy(c->vfetchSlot, eff.vfetch_slot, sizeof c->vfetchSlot);
    memcpy(c->vfetchInst, eff.vfetch_instanced, sizeof c->vfetchInst);
    memcpy(c->vfetchStep, eff.vfetch_step, sizeof c->vfetchStep);
  }
  if (p->stage == GPU_MESH || p->stage == GPU_VERTEX) {
    c->extraAttrMask = eff.extra_attr_mask;
    c->extraAttrLMask = eff.extra_attr_l_mask;
    c->extraAttrHMask = eff.extra_attr_h_mask;
    c->attrWidthA = eff.attr_width_a;
  }
  c->compactAttrs = eff.compact_attrs ? 1 : 0;
  c->uintTargets = eff.uint_targets;
  c->sintTargets = eff.sint_targets;
  c->hasPsRtMask = eff.has_ps_rt_mask ? 1u : 0u;
  c->psRtChanMask = eff.ps_rt_chan_mask;
  int v2_rc = GPU2_FALLBACK;
  BindPlan bp;
  gpuc2BindPlanInit(&bp);
  uint8_t *mlib = NULL;
  size_t mlib_len = 0;
  void *abi = NULL;
  uint32_t abi_bytes = 0;
  char why[160] = "";
  if (setjmp(c->fail)) {
    snprintf(r->why, sizeof r->why, "%s", c->why);
    freeC(c); free(c);
    gpuc2BindPlanFree(&bp);
    return GPU_REFUSED;
  }
  modeOk(c);
  programRead(c);
  flow(c);
  for (int bi = 0; bi < c->nblock; bi++) {
    Block *bk = &c->block[bi];
    if (!bk->count) continue;
    Op *last = &c->op[bk->first + bk->count - 1];
    if (!isSetpc(&last->i)) continue;
    unsigned reg = instField(&last->i, 0, 8);
    if (regHas(&bk->out, reg) || regHas(&bk->out, reg + 1)) {
      for (uint32_t oi = bk->first; oi < bk->first + bk->count; oi++) c->op[oi].farGetpc = 0;
    }
  }
  computeFenceFlow(c);
  computeSmemZeroFlow(c), statedFlow(c);
  computeBarrierFlow(c);
  computeLdsFlow(c);
  if (!raster && w64) analyzeWave64Single(c, 1);
  v2_rc = (c->needDual || (!raster && w64 && p->group[0] * p->group[1] * p->group[2] > 512u)) ? GPU2_NEED_DUAL :
      gpuc2CompileMscFromCtx(c, (const VariantProof *)eff.variant_proof, &mlib, &mlib_len,
                             &abi, &abi_bytes, &r->reflect, &bp, why);
  if (v2_rc == GPU2_NEED_DUAL && !raster && w64 && (p->group[0] * p->group[1] * p->group[2]) % 64u == 0u) {
    // Rebuild before optimization. A SIMD32-uniform value may differ between halves.
    c->needDual = 0;
    c->tg64 = 1;
    c->waveSplit = 1;
    v2_rc = gpuc2CompileMscFromCtx(c, (const VariantProof *)eff.variant_proof, &mlib, &mlib_len,
                                   &abi, &abi_bytes, &r->reflect, &bp, why);
  }
  freeC(c); free(c);
  if (v2_rc != GPU2_OK || !mlib || !mlib_len || !abi) {
    free(mlib); free(abi); gpuc2BindPlanFree(&bp);
    // gpuCompile's gpuFree clears it again
    if (why[0]) snprintf(r->why, sizeof r->why, "%s", why);
    else if (v2_rc == GPU2_NEED_DUAL)
      snprintf(r->why, sizeof r->why, "msc: needs dual wave64 (%s, group %ux%ux%u)", raster ? "raster" : !w64 ? "wave32" : "group not a multiple of 64 or > 512",
               p->group[0], p->group[1], p->group[2]);
    else snprintf(r->why, sizeof r->why, "msc: gpuc2 rc %d without a library (%zu bytes, abi %s)", v2_rc, mlib_len, abi ? "set" : "none");
    return GPU_REFUSED;
  }
  if (eff.simd && r->reflect.simd && eff.simd != r->reflect.simd) {
    free(mlib); free(abi); gpuc2BindPlanFree(&bp);
    snprintf(r->why, sizeof r->why, "msc: SIMD width %u, pipeline wants %u", r->reflect.simd, eff.simd);
    return GPU_REFUSED;
  }
  if (bp.nslots > 0u && bp.nslots <= 4096u) {
    BindSlotDesc *slots = (BindSlotDesc *)calloc(bp.nslots, sizeof *slots);
    if (!slots || gpuc2BindPlanExtractSlots(&bp, slots, bp.nslots) != bp.nslots) {
      free(slots); free(mlib); free(abi); gpuc2BindPlanFree(&bp);
      snprintf(r->why, sizeof r->why, "msc: bind slot extraction (%u slots)%s", bp.nslots, slots ? "" : " out of memory");
      return GPU_REFUSED;
    }
    r->bind_slots = slots;
    r->nbind_slots = bp.nslots;
    r->bind_plan_hash = bp.plan_hash64;
  }
  // R86-24b (L2): the proof is about the slot table exec gets: none attached while the plan has slots -> unknown.
  if (bp.nslots > 0u && !r->bind_slots) r->reflect.img_wr_static = 0u;
  r->reflect.rb_slot_mark = 0u;   // MSC (DXIL) stage: marks its slot through the MSC descriptor, never env.tag
  gpuc2BindPlanFree(&bp);
  r->lib = mlib;
  r->bytes = mlib_len;
  r->msc_abi = abi;
  r->msc_abi_bytes = abi_bytes;
  return GPU_OK;
}
// One straight run of instructions as a scope of its own, for tests of single operations: registers come from IN_S(r) and IN_V(r), where r counts
// the vector registers in `vregs` (those the run names), and go to OUT_S and OUT_V. The caller writes the kernel around it.
gpuErr gpuFragment(const gpuProgram *p, char **text, uint8_t vregs[256], char why[160]) {
  C *c = calloc(1, sizeof *c);
  Text t = {0};
  c->p = p, c->wave64 = !(p->flags & GPU_F_WAVE32), c->whole = 1;
  gpuErr e = GPU_OK;
  if (setjmp(c->fail)) { strcpy(why, c->why); e = GPU_REFUSED; free(t.p), t = (Text){0}; }
  else {
    modeOk(c);
    programRead(c);
    flow(c);
    // P2-4: Only suppress code_[] emission for farGetpc when the SGPR pair is NOT live out of s_setpc_b64.
    for (int bi = 0; bi < c->nblock; bi++) {
      Block *bk = &c->block[bi];
      if (!bk->count) continue;
      Op *last = &c->op[bk->first + bk->count - 1];
      if (!isSetpc(&last->i)) continue;
      unsigned reg = instField(&last->i, 0, 8);
      if (regHas(&bk->out, reg) || regHas(&bk->out, reg + 1)) {
        for (uint32_t oi = bk->first; oi < bk->first + bk->count; oi++) c->op[oi].farGetpc = 0;
      }
    }
    computeFenceFlow(c);
    computeSmemZeroFlow(c), statedFlow(c);
    // The surrounding kernel is unknown. Keep the full BARRIER_FLAGS scope.
    computeLdsFlow(c);
    structure(c);
    int n = 0;
    textAdd(&t, "#define BARRIER_FLAGS (mem_flags::mem_device | mem_flags::mem_threadgroup | mem_flags::mem_texture)\n{\nuint _tu = 0u, _tm = 0u; ulong _tU = 0ul; bool _tb = false, _tb2[2] = {false, false}; (void)_tu; (void)_tm; (void)_tU; (void)_tb; (void)_tb2; bool scc = IN_S(128) & 1u, scc_ = false; int go = 0;\n");
    for (unsigned rk = 0; rk < c->maxRow; rk++) textAdd(&t, "uint r%u_ = 0u, kr%u_ = 0u, mr%u_ = 0u; ", rk, rk, rk);
    if (c->maxRow) textAdd(&t, "\n");
    if (c->usesBvh) textAdd(&t, "constant ulong *bvh_win_ = (constant ulong *)env.window; uint bvh_slot_ = ~0u; ulong bvh_delta_ = 0ul;\n");
    Regs all = {{0}};
    for (uint32_t k = 0; k < c->nop; k++) for (int w = 0; w < 3; w++) all.w[w] |= c->op[k].use.w[w] | c->op[k].def.w[w];
    for (int k = 0; k < 64; k++) if (regHas(&all, 2 * k) || regHas(&all, 2 * k + 1) || k == 63) all.w[k / 32] |= 3ull << (2 * k & 63);
    regPut(&c->usesM, R_EXEC);
    for (int k = 0; k < R_SCC; k++) if (regHas(&all, k)) {
      if (regHas(&c->usesM, k)) textAdd(&t, "uint s%d = IN_S(%d); bool m%d = false;\n", k, k, k);
      else textAdd(&t, "uint s%d = IN_S(%d);\n", k, k);
    }
    textAdd(&t, c->wave64 ? "m126 = (LANE < 32u ? s126 : s127) >> (LANE & 31u) & 1u;\n" : "m126 = s126 >> LANE & 1u;\n");
    memcpy(vregs, c->usesV, 256);
    for (int k = 0; k < 256; k++) if (vregs[k]) textAdd(&t, "uint v%d = IN_V(%d);\n", k, n++);
    char *b = c->body.p ? c->body.p : "", *x = strstr(b, "END");
    textAdd(&t, "%s%.*s", c->decl.p ? c->decl.p : "", (int)(x ? x - b : (long)strlen(b)), b);
    for (int k = 0; k < R_SCC; k++) if (regHas(&all, k)) textAdd(&t, "OUT_S(%d, s%d);\n", k, k);
    textAdd(&t, "OUT_S(128, uint(scc));\n");
    n = 0;
    for (int k = 0; k < 256; k++) if (vregs[k]) textAdd(&t, "OUT_V(%d, v%d);\n", n++, k);
    textAdd(&t, "}\n");
    *text = t.p;
  }
  freeC(c), free(c);
  return e;
}
const char *shaderGpucLookDir(void) {
  const char *d = getenv("GPUC_LOOK");
  return (d && d[0]) ? d : NULL;
}
// The light beams of lamps (pixel shader ca29e9772ae6cf15), rewritten in the finished text. Three things, the first and the last 1.3 to 1.4 ms of 7.2 ms facing the lamps at night
// (flights beams-live-3 and beams-live-4, 22 Dec 2026):
//  - The full fences in its loops. The game's code has none: we make them after the image atomics, whose results nobody reads. A fence for the own thread stays.
//  - The read of the image of whole numbers (slot 12, which lamps touch a spot) is in line. As a function call at every step it cost 2.6 of 3.5 ms at night, 1.0 of 1.3 at dusk
//    (flight beam-inline-1, 23 Dec 2026): everything the shader holds is saved around a call.
//  - The address table ns_ is read as constant memory: once a draw, not once a pixel. The CPU writes it anew for every bind (exec_native_bind.c), and no shader writes it.
// Not for shaders in general: with 96 table entries or more, constant memory overflowed the preload (exec_native_bind.c), and the fences were not looked at elsewhere.
// Any change to this text needs a higher BEAMS_VER in gfx_pso.c, because same_output.txt keeps the build id.
int gpucLightBeams(const gpuProgram *p) {
  if (!p->code || p->stage != GPU_PIXEL || p->words != 2144u) return 0;
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < (size_t)p->words * 4u; i++) h = (h ^ ((const uint8_t *)p->code)[i]) * 0x100000001b3ull;
  return h == 0x699477ee55d9b408ull;
}
// The address table ns_ read as constant memory, in a finished text; with beams also the two other changes above. NULL: nothing to change, or no memory.
static char *slotTableText(const char *text, size_t n, size_t *out_n, int beams) {
  static const char FENCE_ALL[] = "#define FENCE atomic_thread_fence(mem_flags::mem_device | mem_flags::mem_texture, memory_order_seq_cst, thread_scope_device);\n";
  static const char FENCE_OWN[] = "#define FENCE atomic_thread_fence(mem_flags::mem_texture, memory_order_seq_cst, thread_scope_thread);\n";
  static const char CALL[] = "#define IMG_LD_ATTR __attribute__((noinline)) static\n", LINE[] = "#define IMG_LD_ATTR XN_AI inline\n";
  static const char SLOT[] = "const device NativeSlot", SLOT_C[] = "constant NativeSlot", ENTRY[] = " *)&ns_[";
  static const char *const FROM[] = {"device const texture", "device const depth", "device const sampler"}, *const TO[] = {"constant texture", "constant depth", "constant sampler"};
  if ((beams && !strstr(text, FENCE_ALL)) || !strstr(text, "const device NativeSlot *ns_")) return NULL;
  char *out = malloc(n + 1u), *w = out;   // every replacement is shorter
  if (!out) return NULL;
  for (const char *s = text; *s;) {
    if (beams && !strncmp(s, FENCE_ALL, sizeof FENCE_ALL - 1u)) { memcpy(w, FENCE_OWN, sizeof FENCE_OWN - 1u); w += sizeof FENCE_OWN - 1u; s += sizeof FENCE_ALL - 1u; continue; }
    if (beams && !strncmp(s, CALL, sizeof CALL - 1u)) { memcpy(w, LINE, sizeof LINE - 1u); w += sizeof LINE - 1u; s += sizeof CALL - 1u; continue; }
    if (!strncmp(s, SLOT, sizeof SLOT - 1u)) { memcpy(w, SLOT_C, sizeof SLOT_C - 1u); w += sizeof SLOT_C - 1u; s += sizeof SLOT - 1u; continue; }
    for (unsigned k = 0; k < sizeof FROM / sizeof *FROM; k++) {   // a texture, depth picture or sampler read through the table: the cast itself, or a reference made from it on the same line
      const size_t fn = strlen(FROM[k]), tn = strlen(TO[k]);
      if (strncmp(s, FROM[k], fn)) continue;
      const char *end = s + (k == 2u ? fn : strcspn(s, ">\n") + 1u);   // a sampler has no <...>
      int table = (k == 2u || end[-1] == '>') && !strncmp(end, ENTRY, sizeof ENTRY - 1u);
      if (k != 2u && end[-1] == '>' && !strncmp(end, " &_", 3)) { const char *e2 = end + strcspn(end, ">\n"); table = *e2 == '>' && !strncmp(e2 + 1, ENTRY, sizeof ENTRY - 1u); }
      if (table) { memcpy(w, TO[k], tn); w += tn; s += fn; break; }
    }
    *w++ = *s++;
  }
  *w = 0; *out_n = (size_t)(w - out);
  return out;
}
// A new text, or NULL when something is not as expected: then the text stays as it is, which draws the same picture, only slower.
char *gpucLightBeamsText(const char *text, size_t n, size_t *out_n) { return slotTableText(text, n, out_n, 1); }
// SHADER_FORM_SLOTS: a compute program reads its address table as constant memory. Exact for every program with a slot-bound text: the CPU writes the table anew for every bind (exec_native_bind.c), nothing writes it
// while the GPU runs, and the same bytes come from either kind of memory. Whether it pays differs, so rows of xn_heavy.h ask for it. Tables of 96 entries and more stay device memory (the preload, as above).
enum { SLOTS_CONST_MAX = 96u };
char *gpucSlotsConstText(const char *text, size_t n, uint32_t nslots, size_t *out_n) { return nslots && nslots < SLOTS_CONST_MAX ? slotTableText(text, n, out_n, 0) : NULL; }
// The text gpuCompile gives Apple's compiler, with the fingerprint and options it compiles under; the caller frees *out_text.
static gpuErr metalSource(const gpuProgram *p, const gpuOptions *o, gpuResult *r, char **out_text, size_t *out_n,
                          XnShaderFingerprint *out_fp, int *out_preserve_inv) {
  char *text;
  size_t n;
  memset(r, 0, sizeof *r);
  gpuOptions eff = resolveGpuOptions(o);
  gpuErr e;
  if (eff.native_bind && !eff.rt_native) {   // the slot-bound text is always v2's, which has no Metal ray loops (gpuc2Enabled)
    VariantProof default_vp;
    memset(&default_vp, 0, sizeof default_vp);
    default_vp.enabled = 1u;
    const void *vp_arg = eff.variant_proof ? eff.variant_proof : (const void *)&default_vp;
    BindPlan bp;
    gpuc2BindPlanInit(&bp);
    e = gpuTranslateBoundOpts(p, &eff, vp_arg, &text, &n, &r->reflect, &bp, r->why);
    // R86-24b (L2): img_wr_static stands only with the whole slot table attached (set again below once extracted).
    const uint32_t img_static = r->reflect.img_wr_static;
    if (bp.nslots > 0u) r->reflect.img_wr_static = 0u;
    if (e == GPU_OK && bp.nslots > 0u && bp.nslots <= 4096u) {
      BindSlotDesc *slots = (BindSlotDesc *)calloc(bp.nslots, sizeof *slots);
      if (slots) {
        uint32_t got = gpuc2BindPlanExtractSlots(&bp, slots, bp.nslots);
        if (got == bp.nslots) {
          r->bind_slots = slots;
          r->nbind_slots = got;
          r->bind_plan_hash = bp.plan_hash64;
          r->reflect.img_wr_static = img_static;
        } else {
          free(slots);
        }
      }
    }
    gpuc2BindPlanFree(&bp);
    if (e != GPU_OK && !eff.variant_proof) {
      // Shaders requiring Wave64 dual mode or gpuc1 fallback compile cleanly without native_bind slots.
      memset(r, 0, sizeof *r);
      e = gpuTranslateOpts(p, &eff, &text, &n, &r->reflect, r->why);
    }
  } else {
    e = gpuTranslateOpts(p, &eff, &text, &n, &r->reflect, r->why);
  }
  if (e) return e;
  if (gpucLightBeams(p)) {
    size_t bn = 0;
    char *beams = gpucLightBeamsText(text, n, &bn);
    if (beams) { free(text); text = beams; n = bn; }
    else fprintf(stderr, "[GPUC] light beam shader: the text looks different than expected, so it stays slow\n");
  } else if (p->stage == GPU_COMPUTE && (p->forms & SHADER_FORM_SLOTS)) {
    size_t sn = 0;
    char *t = gpucSlotsConstText(text, n, r->nbind_slots, &sn);
    if (t) { free(text); text = t; n = sn; }
  }
  // R86-24b (L5): this build's legacy MSL (gpuc1 images.metal g_mark_uav*, gpuc2 emit2 v2_mark_uav) marks the ticket's
  // RB-1b slot row at every image store / atomic when env.tag carries a slot (XN_ENV_TAG_SLOT_SHIFT).
  r->reflect.rb_slot_mark = 1u;
  if (eff.simd && r->reflect.simd && eff.simd != r->reflect.simd) { free(text); snprintf(r->why, sizeof r->why, "host-limit: SIMD width %u, needed %u", eff.simd, r->reflect.simd); return GPU_REFUSED; }
  int gpu_tw = eff.gpu_tripwires ? 1 : 0;
  if (gpu_tw || eff.fault_trap || eff.fast_math) {
    char def[128] = {0};
    if (eff.fault_trap) strcat(def, "#define XN_FAULT_TRAP 1\n");
    if (eff.fast_math) strcat(def, "#define XN_FAST_MATH 1\n");
    if (gpu_tw) strcat(def, "#define XN_GPU_TRIPWIRES 1\n");
    size_t dn = strlen(def);
    char *t2 = malloc(dn + n + 1);
    memcpy(t2, def, dn); memcpy(t2 + dn, text, n + 1);
    free(text); text = t2; n += dn;
  }
  const char *dump_dir = getenv("XNATIVE_DUMP_MSL");
  if (dump_dir && dump_dir[0]) {
    static unsigned g_msl_n = 0;
    unsigned idx = __atomic_fetch_add(&g_msl_n, 1u, __ATOMIC_RELAXED);
    if (idx < 48u) {
      char dp[256];
      snprintf(dp, sizeof dp, "%s/msl_%02u_s%d.metal", dump_dir, idx, (int)p->stage);
      FILE *df = fopen(dp, "wb");
      if (df) { fwrite(text, 1, n, df); fclose(df); }
    }
  }
  const char *look_dir = shaderGpucLookDir();
  if (look_dir && p->code && p->words) {
    uint32_t fnv = 2166136261u;
    const uint8_t *cb = (const uint8_t *)p->code;
    for (size_t i = 0; i < (size_t)p->words * 4u; i++) fnv = (fnv ^ cb[i]) * 16777619u;
    char lp[512];
    snprintf(lp, sizeof lp, "%s/%08x.override.metal", look_dir, fnv);
    FILE *of = fopen(lp, "rb");
    if (of) {
      fseek(of, 0, SEEK_END); long osz = ftell(of); fseek(of, 0, SEEK_SET);
      if (osz > 0) {
        char *ov = malloc((size_t)osz + 1u);
        if (ov && fread(ov, 1, (size_t)osz, of) == (size_t)osz) {
          ov[osz] = 0; free(text); text = ov; n = (size_t)osz;
          r->reflect.cs_no_1d = 0; // Source override may be unrelated to the guest CFG.
          r->reflect.img_wr_static = 0u;   // R86-24b: nor its image writes / slot marks
          r->reflect.rb_slot_mark = 0u;
          fprintf(stderr, "[GPUC_LOOK] HOT-SWAP override %s (%ld bytes)\n", lp, osz);
        } else free(ov);
      }
      fclose(of);
    } else {
      snprintf(lp, sizeof lp, "%s/%08x_s%d.metal", look_dir, fnv, (int)p->stage);
      FILE *df = fopen(lp, "wb");
      if (df) { fwrite(text, 1, n, df); fclose(df); }
    }
  }
  XnShaderFingerprint fp;
  memset(&fp, 0, sizeof fp);
  xnShaderCopyBounded(fp.gpuc_build_id, sizeof fp.gpuc_build_id, shaderGpucBuildId());
  xnShaderCopyBounded(fp.toolchain_version, sizeof fp.toolchain_version, shaderToolchainVersion());
  fp.tripwire_mode = eff.gpu_tripwires ? 1u : 0u;
  fp.tg64_mode = (eff.tg64_mode == 2u) ? 2u : (eff.tg64_mode == 1u) ? 1u : 0u;
  fp.force_dual = eff.force_dual ? 1u : 0u;
  fp.fast_math = eff.fast_math ? 1u : 0u;
  fp.fault_trap = eff.fault_trap ? 1u : 0u;
  fp.rt_compile = eff.rt_native ? XN_RT_NATIVE_TEXT | (eff.rt_native == 2u ? 0x80u : 0u) : eff.disable_hw_rt ? 0u : 1u;
  fp.rawpages = (uint8_t)eff.rawpages;
  if (eff.readthrough) fp.rawpages |= XN_SHADER_FP_READTHROUGH;
  if (eff.readthrough == 2u) fp.rawpages |= XN_SHADER_FP_RT_COUNT;
  if (eff.readthrough && (eff.rx_mode & RX_M_INLINE)) fp.rawpages |= XN_SHADER_FP_RT_INLINE;
  if (eff.readthrough && (eff.rx_mode & RX_M_DESC)) fp.rawpages |= XN_SHADER_FP_RT_DESC;
  if (eff.readthrough && (eff.rx_mode & RX_M_POISON)) fp.rawpages |= XN_SHADER_FP_RT_COUNT | XN_SHADER_FP_RT_DESC;
  int preserve_inv = (p->stage == GPU_VERTEX || p->stage == GPU_MESH);
  *out_text = text, *out_n = n, *out_fp = fp, *out_preserve_inv = preserve_inv;
  return GPU_OK;
}
// Tests (CPU corpus checks): the native-bind MSC route alone, without the MSL fallback gpuCompile takes when MSC
// refuses. GPU_REFUSED (r->why: the refusal) when MSC does not take the stage.
gpuErr gpuCompileMscOnly(const gpuProgram *p, const gpuOptions *o, gpuResult *r) {
  memset(r, 0, sizeof *r);
  gpuOptions eff = resolveGpuOptions(o);
  if (!eff.native_bind || !p || !gpuc2MscEnabled(p, &eff)) { snprintf(r->why, sizeof r->why, "msc not enabled"); return GPU_REFUSED; }
  return gpuCompileMscOpts(p, &eff, r);
}
gpuErr gpuCompile(const gpuProgram *p, const gpuOptions *o, gpuResult *r) {
  memset(r, 0, sizeof *r);
  {
    gpuOptions eff = resolveGpuOptions(o);
    if (eff.native_bind && p && (p->stage == GPU_COMPUTE || p->stage == GPU_PIXEL || p->stage == GPU_MESH || p->stage == GPU_VERTEX) && gpuc2MscEnabled(p, &eff)) {
      if (gpuCompileMscOpts(p, &eff, r) == GPU_OK) return GPU_OK;
      gpuFree(r);
    }
  }
  char *text;
  size_t n;
  XnShaderFingerprint fp;
  int preserve_inv;
  gpuErr e = metalSource(p, o, r, &text, &n, &fp, &preserve_inv);
  if (e) return e;
  // Apple's `metal` compiler turns the text into a library as a child process: up to 15 s for a large pixel shader.
  // Nothing of the converter is in it and nothing two translations share without a lock of its own: the text is this
  // translation's, the compile has its own temporary folder, the library table its own lock (metal.c). A caller that
  // holds the converter lock for this translation may give it up for the stretch (xn_between.h); the translator goes
  // on only after the second call has returned.
  xnBetween(XN_BETWEEN_OUTSIDE_BEGIN);
  int ok = shaderCompileMetalWithFingerprint(text, n, &fp, preserve_inv, &r->lib, &r->bytes, r->why);
  if (ok && r->reflect.const_reads && r->reflect.rb_slot_mark) gpuConstReads(&r->lib, &r->bytes, 1);
  xnBetween(XN_BETWEEN_OUTSIDE_END);
  free(text);
  return ok ? GPU_OK : GPU_REFUSED;
}
gpuErr gpuMetalKey(const gpuProgram *p, const gpuOptions *o, gpuResult *r, uint8_t key[32], char fp_hex[65],
                   char **out_text, size_t *out_n) {
  char *text;
  size_t n;
  XnShaderFingerprint fp;
  int preserve_inv;
  gpuErr e = metalSource(p, o, r, &text, &n, &fp, &preserve_inv);
  if (e) return e;
  shaderMetallibKey(&fp, text, n, preserve_inv, key);
  if (fp_hex) shaderFingerprintHex(&fp, fp_hex);
  if (out_text) *out_text = text, *out_n = n;
  else free(text);
  return GPU_OK;
}
void gpuFree(gpuResult *r) { free(r->lib); free(r->bind_slots); free(r->msc_abi); memset(r, 0, sizeof *r); }
const char *gpuApproxSource(void) { return gpucApprox; }
