// The smallest and largest value a 32-bit whole number of a program can have, over all lanes and all groups, whether the lane is on or not. Starts from what is fixed: constants, the thread's
// place in its group (smaller than the group), and follows shifts, masks, sums and products as long as nothing can wrap. Of loops only the counted ones are followed (dxRangeCounted): a value that
// hangs on itself in any other way can be anything. Not followed: memory, floats.
// Used where one more fact ends a check: an address in group memory that cannot leave it (dxLdsInside), a number that is alike in all lanes (dxil_alone.h).
#pragma once
typedef struct { uint32_t lo, hi, bits; } DxRange;   // bits: those that can be set at all
static const DxRange kAnyRange = {0u, UINT32_MAX, UINT32_MAX};

static uint32_t dxRangeFill(uint32_t x) { x |= x >> 1; x |= x >> 2; x |= x >> 4; x |= x >> 8; return x | x >> 16; }
static DxRange dxRangeMake(uint32_t lo, uint32_t hi, uint32_t bits) {
  bits &= dxRangeFill(hi);
  if (hi > bits) hi = bits;
  return lo > hi ? (DxRange){0u, hi, bits} : lo == hi ? (DxRange){lo, lo, lo} : (DxRange){lo, hi, bits};
}
static DxRange dxRangeConst(uint32_t x) { return (DxRange){x, x, x}; }
static DxRange dxRangeAdd(DxRange a, DxRange b) { return (uint64_t)a.hi + b.hi > UINT32_MAX ? kAnyRange : dxRangeMake(a.lo + b.lo, a.hi + b.hi, UINT32_MAX); }
static DxRange dxRangeMul(DxRange a, DxRange b) { return (uint64_t)a.hi * b.hi > UINT32_MAX ? kAnyRange : dxRangeMake(a.lo * b.lo, a.hi * b.hi, UINT32_MAX); }
static DxRange dxRangeShl(DxRange a, DxRange n) {
  const uint32_t k = n.lo & 31u;
  return n.lo != n.hi || ((uint64_t)a.hi << k) > UINT32_MAX ? kAnyRange : dxRangeMake(a.lo << k, a.hi << k, a.bits << k);
}
static DxRange dxRangeShr(DxRange a, DxRange n) {
  if (n.hi > 31u) return dxRangeMake(0u, a.hi, UINT32_MAX);
  return dxRangeMake(a.lo >> n.hi, a.hi >> n.lo, n.lo == n.hi ? a.bits >> n.lo : UINT32_MAX);
}
static DxRange dxRangeAnd(DxRange a, DxRange b) { return a.lo == a.hi && b.lo == b.hi ? dxRangeConst(a.lo & b.lo) : dxRangeMake(0u, a.hi < b.hi ? a.hi : b.hi, a.bits & b.bits); }
static DxRange dxRangeOr(DxRange a, DxRange b) { return dxRangeMake(a.lo > b.lo ? a.lo : b.lo, a.bits | b.bits, a.bits | b.bits); }
static DxRange dxRangeJoin(DxRange a, DxRange b) { return dxRangeMake(a.lo < b.lo ? a.lo : b.lo, a.hi > b.hi ? a.hi : b.hi, a.bits | b.bits); }
static DxRange dxRangeMin(DxRange a, DxRange b) { return dxRangeMake(a.lo < b.lo ? a.lo : b.lo, a.hi < b.hi ? a.hi : b.hi, UINT32_MAX); }

static DxRange dxRangeOf(const V2Func *fn, V2Val v, unsigned depth, unsigned *work);

// The largest x may be on the way from block b to its successor `to`, from the compare that ends b; no: b's end says nothing about x. least: the smallest x can be, for "is not".
static int dxRangeBelow(const V2Func *fn, uint32_t b, uint32_t to, V2Val x, uint32_t least, unsigned depth, unsigned *work, uint32_t *most, int *is_signed) {
  static const uint8_t kNot[6] = {0, V2_CMP_GE, V2_CMP_LG, V2_CMP_GT, V2_CMP_LE, V2_CMP_LT}, kTurned[6] = {0, V2_CMP_GT, V2_CMP_EQ, V2_CMP_GE, V2_CMP_LT, V2_CMP_LE};
  const V2Block *bk = &fn->blocks[b];
  if (!bk->ninst || bk->nsucc != 2u || bk->succ[0] == bk->succ[1] || ((uint32_t)bk->succ[0] != to && (uint32_t)bk->succ[1] != to)) return 0;
  const V2Inst *br = &fn->insts[bk->insts[bk->ninst - 1u]];
  if (br->kind != V2_OP_BRANCH || !br->nargs || fn->args[br->arg_off] >= fn->nval) return 0;
  const V2Inst *c = &fn->insts[fn->def_inst[fn->args[br->arg_off]]];   // the lane's own compare, no question to the others
  int yes = ((uint32_t)bk->succ[0] == to) != (br->aux0 != 0u);
  while (c->kind == V2_OP_BOOL_NOT) { yes = !yes; c = &fn->insts[fn->def_inst[fn->args[c->arg_off]]]; }
  if (c->nargs != 2u) return 0;
  uint32_t op = V2_CMP_F;
  if (c->kind == V2_OP_CMP) {
    const uint32_t mods = (c->aux1 >> 8) & 0xfffu; const char type = (char)(c->aux1 & 0xffu);
    if ((mods && mods != 0xc30u) || (type != 'u' && type != 'i')) return 0;
    op = c->aux0 == V2_CMP_NE || c->aux0 == V2_CMP_NEQ ? (uint32_t)V2_CMP_LG : c->aux0; *is_signed = type == 'i';
  } else if (c->kind == V2_OP_SALU && !c->aux1 && c->aux0 < (uint32_t)V2_NSCALAR_ROWS) {
    static const struct { char nm[3]; uint8_t op; } kRow[6] = {{"eq", V2_CMP_EQ}, {"lg", V2_CMP_LG}, {"gt", V2_CMP_GT}, {"ge", V2_CMP_GE}, {"lt", V2_CMP_LT}, {"le", V2_CMP_LE}};
    const char *nm = v2ScalarRows[c->aux0].name;
    nm += !strncmp(nm, "s_cmp_", 6) ? 6 : !strncmp(nm, "s_cmpk_", 7) ? 7 : strlen(nm);
    for (unsigned k = 0; k < 6u; k++) if (!strncmp(nm, kRow[k].nm, 2) && (!strcmp(nm + 2, "_u32") || !strcmp(nm + 2, "_i32"))) { op = kRow[k].op; *is_signed = nm[3] == 'i'; }
  }
  const V2Val l = fn->args[c->arg_off], r = fn->args[c->arg_off + 1u];
  if ((l == x) == (r == x) || op < V2_CMP_LT || op > V2_CMP_LG) return 0;
  if (r == x && op != V2_CMP_LG) op = kTurned[op];
  if (!yes) op = op == V2_CMP_LG ? (uint32_t)V2_CMP_EQ : kNot[op];
  const DxRange e = dxRangeOf(fn, l == x ? r : l, depth, work);
  if (*is_signed && e.hi > INT32_MAX) return 0;
  switch (op) {
    case V2_CMP_LT: if (!e.hi) return 0; *most = e.hi - 1u; return 1;
    case V2_CMP_LE: case V2_CMP_EQ: *most = e.hi; return 1;
    case V2_CMP_LG: if (e.lo != e.hi || e.lo <= least) return 0; *most = e.lo; return 2;   // the caller knows whether x can jump over it
    default: return 0;
  }
}
// The join at the head of a loop that is a counter: it starts at a number, goes up by a fixed step, and the loop comes back only while the counter is below an end. By induction over the turns, in the
// thread's own steps: a lane that walks its own way (dxil_alone.h) or a wave that has ended early counts no further than this either.
static DxRange dxRangeCounted(const V2Func *fn, const V2Inst *phi, unsigned depth, unsigned *work) {
  if (phi->nargs != 2u) return kAnyRange;
  const V2Val *av = fn->args + phi->arg_off;
  for (unsigned way = 0; way < 2u; way++) {   // which of the two is the way back
    const V2Val next = av[way]; const uint32_t from = fn->phi_blks[phi->arg_off + way];
    if (next >= fn->nval || from >= fn->nblock) continue;
    const V2Inst *add = &fn->insts[fn->def_inst[next]];
    if (add->nargs < 2u || (add->flags & (V2_F_CLAMP | V2_F_OMOD_MASK))) continue;
    if (add->kind == V2_OP_SALU) { if (add->aux1 || add->aux0 >= (uint32_t)V2_NSCALAR_ROWS || (strcmp(v2ScalarRows[add->aux0].name, "s_add_i32") && strcmp(v2ScalarRows[add->aux0].name, "s_add_u32"))) continue; }
    else if (add->kind != V2_OP_VALU || add->aux0 >= (uint32_t)V2_NVECTOR_ROWS || strcmp(v2VectorRows[add->aux0].name, "v_add_nc_u32") || (add->aux1 & 0xfffu) != 0xc30u) continue;
    const V2Val p = fn->args[add->arg_off], q = fn->args[add->arg_off + 1u];
    if ((p == phi->dst) == (q == phi->dst)) continue;
    const DxRange step = dxRangeOf(fn, p == phi->dst ? q : p, depth, work), start = dxRangeOf(fn, av[1u - way], depth, work);
    if (step.lo != step.hi || !step.lo || step.lo > INT32_MAX || start.hi == UINT32_MAX) return kAnyRange;
    const uint32_t k = step.lo; const int whole = start.lo == start.hi;
    // From the end of the way back upwards, over the blocks every turn passes: the first compare that says how large the counter is.
    uint32_t to = phi->block;
    for (uint32_t b = from, n = 0; n < 64u; n++) {
      for (unsigned after = 0; after < 2u; after++) {   // the compare looks at the counter after the step, or before it
        uint32_t most = 0; int sgn = 0;
        const int says = dxRangeBelow(fn, b, to, after ? next : phi->dst, start.hi, depth, work, &most, &sgn);
        if (!says) continue;
        if (says == 2) {   // "is not the end": only if the counter comes by the end exactly
          if (!whole || (most - start.lo) % k) continue;
          most -= k;
        }
        uint64_t hi = !whole ? (uint64_t)most : most < start.lo ? (uint64_t)start.lo : (uint64_t)start.lo + (uint64_t)((most - start.lo) / k) * k;   // the largest x this way
        if (!after && !(whole && most < start.lo)) hi += k;
        if (hi < start.hi) hi = start.hi;
        if (hi + k > (sgn ? (uint64_t)INT32_MAX : (uint64_t)UINT32_MAX - 1u)) return kAnyRange;   // the step after the last must not wrap
        const uint32_t low = k & (0u - k);   // the counter keeps the start's bits below the step's lowest one
        return dxRangeMake(start.lo, (uint32_t)hi, whole ? (dxRangeFill((uint32_t)hi) & ~(low - 1u)) | (start.lo & (low - 1u)) : UINT32_MAX);
      }
      // One block up, if every way to b's end that belongs to this turn comes over it.
      const V2Block *bk = &fn->blocks[b];
      if (b == phi->block || bk->header || bk->idom < 0 || (uint32_t)bk->idom >= fn->nblock || (uint32_t)bk->idom == b) break;
      to = bk->npred == 1u && bk->preds[0] == (uint32_t)bk->idom ? b : UINT32_MAX;   // a join: what its ruler's end asked says nothing here
      b = (uint32_t)bk->idom;
    }
  }
  return kAnyRange;
}

static DxRange dxRangeOf(const V2Func *fn, V2Val v, unsigned depth, unsigned *work) {
  if (v >= fn->nval || !depth || !*work) return kAnyRange;
  --*work;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  const V2Val *av = fn->args + in->arg_off;
  const uint16_t odd = V2_F_CLAMP | V2_F_OMOD_MASK;
  DxRange a, b, c;
  if (in->type != V2_T_U32 && in->type != V2_T_I32 && in->type != V2_T_F32) return kAnyRange;
#define DX_R(i) dxRangeOf(fn, av[i], depth - 1u, work)
  switch (in->kind) {
    case V2_OP_CONST: return dxRangeConst((uint32_t)in->imm64);
    case V2_OP_COPY: case V2_OP_BITCAST: return DX_R(0);
    case V2_OP_PARAM: {
      const gpuProgram *p = fn->c->p;
      if (p->stage != GPU_COMPUTE || in->reg < 256u || in->reg >= 0x400u) return kAnyRange;
      const uint32_t g[3] = {p->group[0] ? p->group[0] - 1u : 0u, p->group[1] ? p->group[1] - 1u : 0u, p->group[2] ? p->group[2] - 1u : 0u};
      for (uint32_t k = 0; k < p->ninit; k++) {
        const gpuInit *t = &p->init[k];
        if (!t->vgpr || in->reg - 256u < t->reg || in->reg - 256u >= (uint32_t)t->reg + t->count) continue;
        const uint32_t axis = t->index + (in->reg - 256u - t->reg);
        if (t->kind == GPU_IN_LOCAL_ID && axis < 3u) return dxRangeMake(0u, g[axis], UINT32_MAX);
        if (t->kind == GPU_IN_LOCAL_ID_PACKED && (g[0] | g[1] | g[2]) < 1024u) return dxRangeMake(0u, g[0] | g[1] << 10 | g[2] << 20, dxRangeFill(g[0]) | dxRangeFill(g[1]) << 10 | dxRangeFill(g[2]) << 20);
        return kAnyRange;
      }
      return kAnyRange;
    }
    case V2_OP_PSEL:
      if (fn->insts[fn->def_inst[av[0]]].kind == V2_OP_NONHELPER && fn->c->p->stage == GPU_COMPUTE) return DX_R(1);   // on from the start, so always
      a = DX_R(1); return a.hi == UINT32_MAX ? kAnyRange : dxRangeJoin(a, DX_R(2));
    case V2_OP_SELECT: a = DX_R(1); return a.hi == UINT32_MAX ? kAnyRange : dxRangeJoin(a, DX_R(2));
    case V2_OP_PHI: {
      if (!in->nargs) return kAnyRange;
      if (fn->blocks[in->block].header) return dxRangeCounted(fn, in, depth - 1u, work);
      a = DX_R(0);
      for (uint32_t i = 1; i < in->nargs; i++) a = dxRangeJoin(a, DX_R(i));   // every way in, also after one that can be anything
      return a;
    }
    case V2_OP_MBCNT:
      if (!(in->aux0 & 2u)) return kAnyRange;
      return dxRangeAdd(dxRangeMake(0u, 32u, UINT32_MAX), DX_R(1));   // lanes below this one, 32 a half
    case V2_OP_SALU: {
      if (in->aux1) return kAnyRange;   // the carry
      if (in->aux0 == V2_SSUB_AND32) return dxRangeAnd(DX_R(0), DX_R(1));
      if (in->aux0 == V2_SSUB_OR32) return dxRangeOr(DX_R(0), DX_R(1));
      if (in->aux0 >= (uint32_t)V2_NSCALAR_ROWS) return kAnyRange;
      const char *nm = v2ScalarRows[in->aux0].name;
      if (!strcmp(nm, "s_lshl_b32")) return dxRangeShl(DX_R(0), DX_R(1));
      if (!strcmp(nm, "s_lshr_b32")) return dxRangeShr(DX_R(0), DX_R(1));
      if (!strcmp(nm, "s_add_u32") || !strcmp(nm, "s_add_i32")) return dxRangeAdd(DX_R(0), DX_R(1));
      if (!strcmp(nm, "s_mul_i32")) return dxRangeMul(DX_R(0), DX_R(1));
      if (!strcmp(nm, "s_min_u32")) return dxRangeMin(DX_R(0), DX_R(1));
      if (!strcmp(nm, "s_bfe_u32")) { b = DX_R(1); const uint32_t w = (b.lo >> 16) & 127u; return b.lo == b.hi && w < 32u ? dxRangeAnd(dxRangeShr(DX_R(0), dxRangeConst(b.lo & 31u)), dxRangeMake(0u, (1u << w) - 1u, UINT32_MAX)) : kAnyRange; }
      return kAnyRange;
    }
    case V2_OP_VALU: {
      if (in->aux0 >= (uint32_t)V2_NVECTOR_ROWS || (in->flags & odd)) return kAnyRange;
      const char *nm = v2VectorRows[in->aux0].name;
      for (unsigned k = 0; k < 3u && k < in->nargs; k++) if (((in->aux1 >> (6u * k)) & 63u) != 0x30u) return kAnyRange;   // the plain whole word
      if (in->type == V2_T_F32 && strcmp(nm, "v_mov_b32")) return kAnyRange;
      if (!strcmp(nm, "v_mov_b32")) return DX_R(0);
      if (!strcmp(nm, "v_lshlrev_b32")) return dxRangeShl(DX_R(1), DX_R(0));
      if (!strcmp(nm, "v_lshrrev_b32")) return dxRangeShr(DX_R(1), DX_R(0));
      if (!strcmp(nm, "v_and_b32")) return dxRangeAnd(DX_R(0), DX_R(1));
      if (!strcmp(nm, "v_or_b32")) return dxRangeOr(DX_R(0), DX_R(1));
      if (!strcmp(nm, "v_add_nc_u32")) return dxRangeAdd(DX_R(0), DX_R(1));
      if (!strcmp(nm, "v_min_u32")) return dxRangeMin(DX_R(0), DX_R(1));
      if (!strcmp(nm, "v_mul_lo_u32")) return dxRangeMul(DX_R(0), DX_R(1));
      if (!strcmp(nm, "v_mul_u32_u24")) { a = DX_R(0); b = DX_R(1); return a.hi >> 24 || b.hi >> 24 ? kAnyRange : dxRangeMul(a, b); }
      if (!strcmp(nm, "v_mad_u32_u24")) { a = DX_R(0); b = DX_R(1); c = DX_R(2); return a.hi >> 24 || b.hi >> 24 ? kAnyRange : dxRangeAdd(dxRangeMul(a, b), c); }
      if (!strcmp(nm, "v_lshl_add_u32")) return dxRangeAdd(dxRangeShl(DX_R(0), DX_R(1)), DX_R(2));
      if (!strcmp(nm, "v_add_lshl_u32")) return dxRangeShl(dxRangeAdd(DX_R(0), DX_R(1)), DX_R(2));
      if (!strcmp(nm, "v_add3_u32")) return dxRangeAdd(dxRangeAdd(DX_R(0), DX_R(1)), DX_R(2));
      if (!strcmp(nm, "v_lshl_or_b32")) return dxRangeOr(dxRangeShl(DX_R(0), DX_R(1)), DX_R(2));
      if (!strcmp(nm, "v_or3_b32")) return dxRangeOr(dxRangeOr(DX_R(0), DX_R(1)), DX_R(2));
      if (!strcmp(nm, "v_and_or_b32")) return dxRangeOr(dxRangeAnd(DX_R(0), DX_R(1)), DX_R(2));
      if (!strcmp(nm, "v_bfe_u32")) { a = DX_R(0); b = DX_R(1); c = DX_R(2); const uint32_t w = c.lo & 31u; return b.lo == b.hi && c.lo == c.hi ? dxRangeAnd(dxRangeShr(a, dxRangeConst(b.lo & 31u)), dxRangeMake(0u, (1u << w) - 1u, UINT32_MAX)) : kAnyRange; }
      return kAnyRange;
    }
    default: return kAnyRange;
  }
#undef DX_R
}
static DxRange dxRange(const V2Func *fn, V2Val v) { unsigned work = 600; return dxRangeOf(fn, v, 24u, &work); }
