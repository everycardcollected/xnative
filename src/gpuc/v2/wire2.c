// wire2.c: SHADER_MESH_FORM_WIRE, the game's overhead wires (mesh program fbaaa546233fbd52) for the pass that draws them after the upscaler (xn_wires_after.inc). Three changes to
// the program the game wrote, found by their shape and not by a place in it; a program that differs is refused, and the wires stay the game's.
//   1. Width: the ribbon is the wire's true width plus two pixels on each side, so that the pixel program has room for a soft edge. The game's own widens a thin wire to a pixel.
//   2. Position: without the shift the upscaler wants in each picture. The program reads the matrix from the world to the screen (byte 352 of the camera's constants); the shift stands by itself only in
//      the one from the camera to the screen, in the same constants: its third column c (byte 96) has c.xy = shift * c.w, so x -= c.x * w / c.w. The world matrix's third column is NOT that.
//   3. Attribute 0: metres from the wire's middle, half its width in metres, the game's fade with distance.
#include "v2.h"
#include "tables2.h"
#include <stdio.h>
#include <string.h>

enum { WORLD_TO_CLIP = 0x160, VIEW_TO_CLIP_COLUMN_2 = 0x60 };   // bytes in the camera's constants
static V2Inst *wConst(V2Func *fn, V2Val v, uint32_t bits) { V2Inst *in = v2MatchOp(fn, v, V2_OP_CONST, -1); return in && (uint32_t)in->imm64 == bits ? in : NULL; }
static V2Val wBehindSel(V2Func *fn, V2Val v) { V2Inst *in = v2MatchOp(fn, v, V2_OP_PSEL, -1); return in ? v2Arg(fn, in, 1u) : v; }   // the value the lanes with a wire take
static V2Val wNew(V2Func *fn, uint32_t blk, V2Kind kind, int row, uint32_t mods, uint16_t flags, uint16_t reg, V2Val a, V2Val b, V2Val c) {
  const V2Val v[3] = {a, b, c};
  const uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, kind, V2_T_U32, flags, reg, v, (uint8_t)(c != V2_VAL_NONE ? 3 : b != V2_VAL_NONE ? 2 : 1));
  if (id == UINT32_MAX) return V2_VAL_NONE;
  fn->insts[id].aux0 = (uint32_t)row; fn->insts[id].aux1 = mods;
  return fn->insts[id].dst;
}
// A new instruction like number `like`, with other operands.
static V2Val wLike(V2Func *fn, uint32_t blk, uint32_t like, const V2Val *from, uint8_t n) {
  const V2Inst was = fn->insts[like];
  const uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, was.kind, was.type, was.flags, was.reg, from, n);
  if (id == UINT32_MAX) return V2_VAL_NONE;
  V2Inst *in = &fn->insts[id];
  in->aux0 = was.aux0; in->aux1 = was.aux1; in->imm64 = was.imm64; in->uni = was.uni;
  return in->dst;
}
// The one operand of a join that is not from the way without a wire: the join has two, and the block both ways of a wire come from is the later one.
static uint32_t wJoinSlot(const V2Func *fn, const V2Inst *phi, uint32_t blk) {
  for (uint32_t k = 0; k < phi->nargs; k++) if (fn->phi_blks[phi->arg_off + k] == blk) return phi->arg_off + k;
  return UINT32_MAX;
}
#define NO(...) do { snprintf(why, 160, "wire form: " __VA_ARGS__); return 0; } while (0)

// 1: done. 0: the program is not the one described above, `why` says where.
int v2WireForm(V2Func *fn, char why[160]) {
  const int fma = v2FindVectorRow("v_fma_f32"), fmac = v2FindVectorRow("v_fmac_f32"), max = v2FindVectorRow("v_max_f32"), rcp = v2FindVectorRow("v_rcp_f32"), mul = v2FindVectorRow("v_mul_legacy_f32");
  if (fma < 0 || fmac < 0 || max < 0 || rcp < 0 || mul < 0) NO("an operation has no row");
  const uint32_t plain = v2PackMod(0, 0, 0, 6) | (v2PackMod(0, 0, 0, 6) << 6) | (v2PackMod(0, 0, 0, 6) << 12);
  // width = half * scale with scale = pixels a metre; (width + 0.5 * max(width, width)) / max(1e-8, scale) * side
  V2Inst *wide = NULL; V2Val half = V2_VAL_NONE, metres = V2_VAL_NONE, dist = V2_VAL_NONE;
  uint32_t found = 0, wblk = 0;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    V2Inst *in = &fn->insts[i];
    if (in->kind != V2_OP_MUL_LEGACY || (in->flags & V2_F_DEAD) || !fn->blocks[in->block].reachable) continue;
    const V2Inst *sum = v2MatchOp(fn, v2Arg(fn, in, 0), V2_OP_VALU, fmac), *inv = v2MatchOp(fn, v2Arg(fn, in, 1), V2_OP_VALU, rcp);
    if (!sum || !inv || !wConst(fn, v2Arg(fn, sum, 0), 0x3f000000u)) continue;
    const V2Inst *floor_ = v2MatchOp(fn, v2Arg(fn, inv, 0), V2_OP_VALU, max), *w = v2MatchOp(fn, v2Arg(fn, sum, 2), V2_OP_MUL_LEGACY, -1);
    if (!floor_ || !w || v2Arg(fn, floor_, 1) != v2Arg(fn, w, 1)) continue;
    // Twice in the program: once for this picture and once for the last one's place (motion). The first gives the position: its block comes before the join.
    found++;
    if (!wide || in->block < wblk) { wide = in; wblk = in->block; half = v2Arg(fn, w, 0); metres = v2Arg(fn, in, 1); }
  }
  if (found != 2u) NO("%u widths, two expected", found);
  for (uint32_t i = 0; i < fn->ninst; i++) { const V2Inst *in = &fn->insts[i]; if (in->kind == V2_OP_MUL_LEGACY && !(in->flags & V2_F_DEAD) && v2Arg(fn, in, 0) == wide->dst) { if (dist != V2_VAL_NONE) NO("the width is used twice"); dist = in->dst; } }
  if (dist == V2_VAL_NONE) NO("no use of the width");
  // The exports of position 0 and attribute 0.
  V2Inst *pos = NULL, *att = NULL;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    V2Inst *in = &fn->insts[i];
    if (in->kind != V2_OP_EXPORT || (in->flags & V2_F_DEAD) || !(in->aux0 & 0xf00u)) continue;   // one without any part: a wave that has no wire
    if ((in->aux0 & 0xffu) == 12u) { if (pos) NO("two positions"); pos = in; }
    if ((in->aux0 & 0xffu) == 32u) { if (att) NO("attribute 0 twice"); att = in; }
  }
  if (!pos || !att || (pos->aux0 & 0xf00u) != 0xf00u || (att->aux0 & 0xf00u) != 0xf00u) NO("no whole position or attribute 0");
  uint32_t ps[4], as[4], blk = UINT32_MAX;
  for (uint32_t k = 0; k < 4; k++) {
    const V2Inst *p = v2MatchOp(fn, v2Arg(fn, pos, k), V2_OP_PHI, -1), *a = v2MatchOp(fn, v2Arg(fn, att, k), V2_OP_PHI, -1);
    if (!p || !a || p->nargs != 2u || a->nargs != 2u) NO("an output is no join of two");
    if (!k) blk = fn->phi_blks[p->arg_off] > fn->phi_blks[p->arg_off + 1u] ? fn->phi_blks[p->arg_off] : fn->phi_blks[p->arg_off + 1u];
    ps[k] = wJoinSlot(fn, p, blk); as[k] = wJoinSlot(fn, a, blk);
    if (ps[k] == UINT32_MAX || as[k] == UINT32_MAX) NO("the outputs join from other blocks");
  }
  // x = m[3].x + (m[2].x * z + ...): the matrix is one load of 16 words, columns of four. It leads to the camera's constants.
  V2Val load = V2_VAL_NONE; uint32_t column = UINT32_MAX;
  for (uint32_t k = 0; k < 4; k++) {
    const V2Inst *add = v2Def(fn, wBehindSel(fn, fn->args[ps[k]]));
    if (!add || add->kind != V2_OP_VALU || add->nargs != 2u) NO("position %u is no sum", k);
    const V2Inst *dot = v2MatchOp(fn, v2Arg(fn, add, 1), V2_OP_VALU, fmac);
    if (!dot) dot = v2MatchOp(fn, v2Arg(fn, add, 0), V2_OP_VALU, fmac);
    const V2Inst *part = dot ? v2MatchOp(fn, v2Arg(fn, dot, 0), V2_OP_RESULT_PART, -1) : NULL;
    if (!part || part->aux0 != 8u + k || (load != V2_VAL_NONE && v2Arg(fn, part, 0) != load)) NO("position %u has no matrix column", k);
    load = v2Arg(fn, part, 0); column = part->id;
  }
  const V2Inst *mat = v2MatchOp(fn, load, V2_OP_CB_LOAD, -1);
  if (!mat || mat->nargs != 2u || (mat->aux0 & 0xffu) != 16u || mat->aux1 != 1u || mat->imm64 != WORLD_TO_CLIP) NO("the matrix is not the camera's");
  // The fade: attribute 0's w is max(0.5 * fade, ...).
  const V2Inst *mx = v2MatchOp(fn, wBehindSel(fn, fn->args[as[3]]), V2_OP_VALU, max), *h = mx ? v2MatchOp(fn, v2Arg(fn, mx, 0), V2_OP_MUL_LEGACY, -1) : NULL;
  if (!h || !wConst(fn, v2Arg(fn, h, 0), 0x3f000000u) || !v2MatchOp(fn, v2Arg(fn, h, 1), V2_OP_VALU, fma)) NO("no fade in attribute 0");
  const V2Val fade = v2Arg(fn, h, 1);

  // Nothing is changed before this line.
  const uint32_t mid = mat->id;
  V2Val c[4];   // the third column of the matrix from the camera to the screen
  {
    const V2Val from[2] = {v2Arg(fn, mat, 0), v2Arg(fn, mat, 1)};
    const V2Val four = wLike(fn, blk, mid, from, 2);
    if (four == V2_VAL_NONE) NO("no memory");
    V2Inst *in = &fn->insts[fn->def_inst[four]];
    in->aux0 = (in->aux0 & ~0xffu) | 4u; in->imm64 = VIEW_TO_CLIP_COLUMN_2;
    for (uint32_t k = 0; k < 4; k++) {
      if ((c[k] = wLike(fn, blk, column, &four, 1)) == V2_VAL_NONE) NO("no memory");
      fn->insts[fn->def_inst[c[k]]].aux0 = k;
    }
  }
  const uint32_t wid = wide->id;
  const uint16_t reg = wide->reg, pure = fn->insts[fn->def_inst[metres]].flags;
  const V2Val two = v2ConstU32(fn, 0u, 0x40000000u);
  // the width in place: fma(2, metres a pixel, half)
  if (two == V2_VAL_NONE) NO("no memory");
  if (!v2AppendArg(fn, wid, half)) NO("no memory");
  V2Inst *w = &fn->insts[wid];
  w->kind = V2_OP_VALU; w->aux0 = (uint32_t)fma; w->aux1 = plain; w->flags = pure;
  fn->args[w->arg_off] = two; fn->args[w->arg_off + 1u] = metres; fn->args[w->arg_off + 2u] = half;
  // the position, at the end of the block with the wire
  const V2Val over = wNew(fn, blk, V2_OP_VALU, rcp, plain, pure, reg, c[3], V2_VAL_NONE, V2_VAL_NONE), t = wNew(fn, blk, V2_OP_MUL_LEGACY, mul, plain, pure, reg, over, fn->args[ps[3]], V2_VAL_NONE);
  for (uint32_t k = 0; k < 2; k++) {
    const V2Val v = wNew(fn, blk, V2_OP_VALU, fma, plain | 1u, pure, reg, c[k], t, fn->args[ps[k]]);   // -a * b + c
    if (v == V2_VAL_NONE) NO("no memory");
    fn->args[ps[k]] = v;
  }
  fn->args[as[0]] = dist; fn->args[as[1]] = half; fn->args[as[2]] = fade;
  return fn->oom ? 0 : 1;
}
