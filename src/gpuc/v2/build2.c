// gpuc2 Braun-style all-register SSA builder over gpuc's decoded RDNA2 CFG.
// Converts SGPRs (dual numeric + per-lane mask views), VCC, M0, EXEC, SCC, and VGPRs
// into strict verified SSA with explicit V2_OP_PSEL predicated vector writes.
#include "v2.h"
#include "tables2.h"
#include "../../../include/shader.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  B2_NUM_SCALAR = R_COUNT,   // 0..128 (R_SCC == 128)
  B2_NUM_MASK   = R_SCC,     // 0..127 (per-lane bool masks, paired at even reg when wave64)
  B2_NUM_VGPR   = 256,
  B2_SLOTS_BASE = B2_NUM_SCALAR + B2_NUM_MASK + B2_NUM_VGPR, // 513 base slots per block
};

static inline uint32_t slotS(unsigned r) { return r; }
static inline uint32_t slotM(unsigned r) { return B2_NUM_SCALAR + r; }
static inline uint32_t slotV(unsigned v) { return B2_NUM_SCALAR + B2_NUM_MASK + v; }

typedef struct {
  V2Func  *fn;
  const C *c;
  uint32_t nblk;
  uint32_t n_slots;
  uint16_t *spill_keys; // (vgpr << 6) | lane for laneOnly SGPR-spill VGPRs
  uint32_t n_spills, cap_spills;
  V2Val   *cur;        // cur[blk * n_slots + slot]
  uint8_t *sealed;
  uint8_t *filled;
  struct { uint32_t inst, blk, slot; } *inc;
  uint32_t n_inc, cap_inc;
  V2Val   *fwd;
  uint32_t cap_fwd;
  // Pixel barycentric tracking (same contract as pixel.c)
  uint64_t v_written[4];
  uint32_t p1_key[256];   // v_interp_p1ll_f16: 1 + index in p1s of the last P1 (build order) that wrote the VGPR
  // R86-47a: v_interp_p1ll_f16 / v_interp_p2_f16 are paired and their barycentric sources resolved after sealing
  // (b2ResolveInterpF16): during the build, a loop header's phis are still incomplete.
  struct { V2Val tok, bary, exec; uint32_t key; } *p1s;
  uint32_t n_p1, cap_p1;
  struct { uint32_t inst, p1; V2Val bary, exec, src2; } *p2s;
  uint32_t n_p2, cap_p2;
  // Every v_interp_p1/p2_f32 with the EXEC value it ran under, for b2ResolveInterpF32 (LEAN_PAIRS).
  struct { uint32_t inst; V2Val exec; } *f32s;
  uint32_t n_f32, cap_f32;
  uint8_t *blk_fence_out;
  uint8_t  fence_pending;
  uint8_t  has_img_store;
  uint8_t *blk_lds_out;
  uint8_t  lds_both;
  uint8_t  lds_pending;
  V2Val    red_val;
  uint32_t red_reg;
  uint32_t red_from;
  int      mode;
  int      fallback;
} Bld2;

static void b2Fail(Bld2 *b, const char *fmt, ...) {
  if (b->fallback) return;
  b->fallback = 1;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b->fn->fallback_why, sizeof b->fn->fallback_why, fmt, ap);
  va_end(ap);
}

static V2Val b2Resolve(Bld2 *b, V2Val v) {
  if (v == V2_VAL_NONE || v >= b->cap_fwd) return v;
  V2Val r = v;
  while (b->fwd[r] != r) r = b->fwd[r];
  while (b->fwd[v] != r) { V2Val nx = b->fwd[v]; b->fwd[v] = r; v = nx; }
  return r;
}

static void b2EnsureFwd(Bld2 *b) {
  if (b->fn->nval <= b->cap_fwd) return;
  uint32_t nc = b->cap_fwd ? b->cap_fwd * 2u : 512u;
  while (nc < b->fn->nval) nc *= 2u;
  V2Val *nf = (V2Val *)realloc(b->fwd, (size_t)nc * sizeof *nf);
  if (!nf) { b->fn->oom = 1; return; }
  for (uint32_t i = b->cap_fwd; i < nc; i++) nf[i] = i;
  b->fwd = nf;
  b->cap_fwd = nc;
}

static uint32_t b2Emit(Bld2 *b, uint32_t blk, uint32_t src_op, V2Kind kind, V2Type type,
                       uint16_t flags, uint16_t reg, const V2Val *args, uint8_t nargs) {
  V2Val ra[24];
  if (nargs > 24u) { b2Fail(b, "nargs > 24"); return UINT32_MAX; }
  for (uint8_t k = 0; k < nargs; k++) ra[k] = b2Resolve(b, args[k]);
  uint32_t id = v2EmitInst(b->fn, blk, src_op, kind, type, flags, reg, ra, nargs);
  b2EnsureFwd(b);
  return id;
}

static inline V2Val b2GetSlot(Bld2 *b, uint32_t blk, uint32_t slot) {
  return b2Resolve(b, b->cur[(size_t)blk * b->n_slots + slot]);
}

static inline void b2SetSlot(Bld2 *b, uint32_t blk, uint32_t slot, V2Val v) {
  b->cur[(size_t)blk * b->n_slots + slot] = b2Resolve(b, v);
}

static int b2ConstLane(const Inst *inst, unsigned code, uint32_t *out) {
  if (code >= 128u && code <= 192u) { *out = code - 128u; return 1; }
  if (code >= 193u && code <= 208u) { *out = (uint32_t)(192 - (int)code); return 1; }
  if (code == 255u) { *out = inst->literal; return 1; }
  return 0;
}

static uint32_t b2FindSpillSlot(const Bld2 *b, unsigned v, uint32_t lane) {
  uint16_t key = (uint16_t)((v << 6) | (lane & 63u));
  for (uint32_t i = 0; i < b->n_spills; i++) {
    if (b->spill_keys[i] == key) return B2_SLOTS_BASE + i;
  }
  return UINT32_MAX;
}

static uint32_t b2AddSpillKey(Bld2 *b, unsigned v, uint32_t lane) {
  uint16_t key = (uint16_t)((v << 6) | (lane & 63u));
  for (uint32_t i = 0; i < b->n_spills; i++) if (b->spill_keys[i] == key) return i;
  if (b->n_spills >= b->cap_spills) {
    uint32_t nc = b->cap_spills ? b->cap_spills * 2u : 32u;
    uint16_t *np = (uint16_t *)realloc(b->spill_keys, (size_t)nc * sizeof *np);
    if (!np) { b->fn->oom = 1; return 0u; }
    b->spill_keys = np; b->cap_spills = nc;
  }
  b->spill_keys[b->n_spills] = key;
  return b->n_spills++;
}

static V2Type b2SlotType(uint32_t slot) {
  if (slot == slotS(R_SCC)) return V2_T_BOOL;
  if (slot >= B2_NUM_SCALAR && slot < B2_NUM_SCALAR + B2_NUM_MASK) return V2_T_BOOL;
  return V2_T_U32;
}

static uint16_t b2SlotReg(uint32_t slot) {
  if (slot < B2_NUM_SCALAR) return (uint16_t)slot;
  if (slot < B2_NUM_SCALAR + B2_NUM_MASK) return (uint16_t)(slot - B2_NUM_SCALAR);
  if (slot < B2_SLOTS_BASE) return (uint16_t)(256u + (slot - B2_NUM_SCALAR - B2_NUM_MASK));
  return (uint16_t)(0x400u + (slot - B2_SLOTS_BASE));
}

static V2Val b2ReadSlot(Bld2 *b, uint32_t blk, uint32_t slot);

static V2Val b2TryRemoveTrivialPhi(Bld2 *b, uint32_t phi_id) {
  V2Val self = b->fn->insts[phi_id].dst;
  uint32_t nargs = b->fn->insts[phi_id].nargs;
  uint32_t arg_off = b->fn->insts[phi_id].arg_off;
  uint8_t ty = b->fn->insts[phi_id].type;
  V2Val same = V2_VAL_NONE;
  for (uint32_t k = 0; k < nargs; k++) {
    V2Val op = b2Resolve(b, b->fn->args[arg_off + k]);
    b->fn->args[arg_off + k] = op;
    if (op == self || op == same) continue;
    if (same != V2_VAL_NONE) return self;
    same = op;
  }
  if (same == V2_VAL_NONE) {
    // Self-referential unreachable cycle: synthesize zero/false constant in block 0
    same = (ty == V2_T_BOOL) ? v2ConstBool(b->fn, 0u, false) : v2ConstU32(b->fn, 0u, 0u);
    b2EnsureFwd(b);
  }
  b->fn->insts[phi_id].flags |= V2_F_DEAD;
  b->fwd[self] = same;
  return same;
}

static V2Val b2ReadNum(Bld2 *b, uint32_t blk, unsigned r);
static V2Val b2ReadMask(Bld2 *b, uint32_t blk, unsigned r);

static inline uint8_t b2BlkKind(const Bld2 *b, uint32_t blk, unsigned r) {
  if (blk >= b->nblk || r >= R_SCC) return KIND_N;
  return b->filled[blk] ? b->c->block[blk].exitKind[r] : b->c->block[blk].kind[r];
}

static V2Val b2AddPhiOperands(Bld2 *b, uint32_t blk, uint32_t slot, uint32_t phi_id) {
  uint32_t npred = b->fn->blocks[blk].npred;
  uint32_t arg_off = b->fn->insts[phi_id].arg_off;
  for (uint32_t k = 0; k < npred; k++) {
    uint32_t pb = b->fn->blocks[blk].preds[k];
    V2Val pv = b2ReadSlot(b, pb, slot);
    b->fn->args[arg_off + k] = pv;
    b->fn->phi_blks[arg_off + k] = pb;
  }
  return b2TryRemoveTrivialPhi(b, phi_id);
}

static V2Val b2ReadSlot(Bld2 *b, uint32_t blk, uint32_t slot) {
  V2Val cur = b2GetSlot(b, blk, slot);
  if (cur != V2_VAL_NONE) return cur;
  // Never walk past a local definition in the dual (numeric <-> mask) view of the same scalar register!
  if (slot < B2_NUM_SCALAR && slot != R_SCC) {
    unsigned mr = (b->c->wave64 && slot != R_NULL) ? (slot & ~1u) : slot;
    if (b2GetSlot(b, blk, slotM(mr)) != V2_VAL_NONE)
      return b2ReadNum(b, blk, slot);
  } else if (slot >= B2_NUM_SCALAR && slot < B2_NUM_SCALAR + B2_NUM_MASK) {
    unsigned mr = slot - B2_NUM_SCALAR;
    if (b2GetSlot(b, blk, slotS(mr)) != V2_VAL_NONE ||
        (b->c->wave64 && mr + 1u < R_SCC && b2GetSlot(b, blk, slotS(mr + 1u)) != V2_VAL_NONE))
      return b2ReadMask(b, blk, mr);
  }
  const V2Block *bk = &b->fn->blocks[blk];
  V2Val val;
  if (!b->sealed[blk]) {
    uint32_t pid = v2EmitPhi(b->fn, blk, b2SlotType(slot), b2SlotReg(slot), NULL, bk->preds, bk->npred);
    b2EnsureFwd(b);
    if (pid == UINT32_MAX || b->fn->oom) return V2_VAL_NONE;
    val = b->fn->insts[pid].dst;
    if (b->n_inc >= b->cap_inc) {
      uint32_t nc = b->cap_inc ? b->cap_inc * 2u : 64u;
      void *np = realloc(b->inc, (size_t)nc * sizeof *b->inc);
      if (!np) { b->fn->oom = 1; return V2_VAL_NONE; }
      b->inc = np;
      b->cap_inc = nc;
    }
    b->inc[b->n_inc++] = (typeof(b->inc[0])){ .inst = pid, .blk = blk, .slot = slot };
  } else if (bk->npred == 1u) {
    val = b2ReadSlot(b, bk->preds[0], slot);
  } else if (bk->npred == 0u) {
    // Entry block uninitialized register -> emit PARAM in block 0
    uint16_t reg = b2SlotReg(slot);
    V2Type ty = b2SlotType(slot);
    if (slot == slotM(R_EXEC)) {
      val = v2ConstBool(b->fn, 0u, true);
      if (b->c->p->stage == GPU_PIXEL) {
        uint32_t id = b2Emit(b, 0u, UINT32_MAX, V2_OP_NONHELPER, V2_T_BOOL, 0u, R_EXEC, NULL, 0u);
        val = (id != UINT32_MAX) ? b->fn->insts[id].dst : val;
      }
    } else if (slot == slotS(R_SCC)) {
      val = v2ConstBool(b->fn, 0u, false);
    } else if (slot >= B2_NUM_SCALAR && slot < B2_NUM_SCALAR + B2_NUM_MASK) {
      val = v2ConstBool(b->fn, 0u, false);
    } else {
      uint32_t id = b2Emit(b, 0u, UINT32_MAX, V2_OP_PARAM, ty, V2_F_UNIFORM_OP, reg, NULL, 0u);
      val = (id != UINT32_MAX) ? b->fn->insts[id].dst : V2_VAL_NONE;
      if (id != UINT32_MAX && reg >= 256u && reg < 512u) {
        b->fn->insts[id].flags &= (uint16_t)~V2_F_UNIFORM_OP;
        b->fn->uses_v[reg - 256u] = 1u;
      }
    }
    b2EnsureFwd(b);
  } else {
    uint32_t pid = v2EmitPhi(b->fn, blk, b2SlotType(slot), b2SlotReg(slot), NULL, bk->preds, bk->npred);
    b2EnsureFwd(b);
    if (pid == UINT32_MAX || b->fn->oom) return V2_VAL_NONE;
    val = b->fn->insts[pid].dst;
    b2SetSlot(b, blk, slot, val); // break cycles before reading preds
    val = b2AddPhiOperands(b, blk, slot, pid);
  }
  b2SetSlot(b, blk, slot, val);
  return val;
}

// High-level register accessors bridging dual numeric + mask views
static inline unsigned b2MaskReg(const Bld2 *b, unsigned r) {
  return (b->c->wave64 && r < R_SCC && r != R_NULL) ? (r & ~1u) : r;
}

static int b2HasMask(Bld2 *b, uint32_t blk, unsigned r) {
  if (r >= R_SCC || r == R_NULL) return 0;
  unsigned mr = b2MaskReg(b, r);
  if (mr == R_EXEC || mr == R_VCC) return 1;
  if (b2GetSlot(b, blk, slotM(mr)) != V2_VAL_NONE) return 1;
  if (b2GetSlot(b, blk, slotS(mr)) != V2_VAL_NONE) return 0;
  if (b->c->wave64 && mr + 1u < R_SCC && b2GetSlot(b, blk, slotS(mr + 1u)) != V2_VAL_NONE) return 0;
  return b2BlkKind(b, blk, mr) == KIND_M;
}

static V2Val b2ReadNum(Bld2 *b, uint32_t blk, unsigned r) {
  if (r == R_NULL) return v2ConstU32(b->fn, blk, 0u);
  if (r >= R_SCC) { b2Fail(b, "readNum bad reg %u", r); return v2ConstU32(b->fn, blk, 0u); }
  V2Val cur = b2GetSlot(b, blk, slotS(r));
  if (cur != V2_VAL_NONE) return cur;
  // If this register currently holds a local mask view, materialize numeric via BALLOT
  unsigned mr = b2MaskReg(b, r);
  V2Val mv = b2GetSlot(b, blk, slotM(mr));
  if (mv != V2_VAL_NONE) {
    if (b->c->wave64 && b->c->p->stage != GPU_PIXEL && mr + 1u < R_SCC) {
      // Single 64-bit BALLOT64 produces both lo & hi SGPRs in one barrier!
      uint32_t bid = b2Emit(b, blk, UINT32_MAX, V2_OP_BALLOT, V2_T_U64, V2_F_UNIFORM_OP, (uint16_t)mr, &mv, 1u);
      if (bid != UINT32_MAX) {
        V2Val b64 = b->fn->insts[bid].dst;
        uint32_t lid = b2Emit(b, blk, UINT32_MAX, V2_OP_EXTRACT_LO, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)mr, &b64, 1u);
        uint32_t hid = b2Emit(b, blk, UINT32_MAX, V2_OP_EXTRACT_HI, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)(mr + 1u), &b64, 1u);
        V2Val lv = (lid != UINT32_MAX) ? b->fn->insts[lid].dst : v2ConstU32(b->fn, blk, 0u);
        V2Val hv = (hid != UINT32_MAX) ? b->fn->insts[hid].dst : v2ConstU32(b->fn, blk, 0u);
        b2SetSlot(b, blk, slotS(mr), lv);
        b2SetSlot(b, blk, slotS(mr + 1u), hv);
        return (r & 1u) ? hv : lv;
      }
    }
    uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_BALLOT, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)r, &mv, 1u);
    if (id != UINT32_MAX) {
      b->fn->insts[id].aux0 = (b->c->wave64 && (r & 1u)) ? 1u : 0u; // hi/lo 32 bits of ballot
      V2Val v = b->fn->insts[id].dst;
      b2SetSlot(b, blk, slotS(r), v);
      return v;
    }
  }
  return b2ReadSlot(b, blk, slotS(r));
}

static V2Val b2ReadMask(Bld2 *b, uint32_t blk, unsigned r) {
  if (r == R_NULL || r == 128u) return v2ConstBool(b->fn, blk, false);
  if (r == 193u) return v2ConstBool(b->fn, blk, true);
  if (r >= R_SCC) { b2Fail(b, "readMask bad reg %u", r); return v2ConstBool(b->fn, blk, false); }
  unsigned mr = b2MaskReg(b, r);
  V2Val cur = b2GetSlot(b, blk, slotM(mr));
  if (cur != V2_VAL_NONE) return cur;
  // If numeric view exists locally, extract this lane's bit (cross-block defs handled inside b2ReadSlot)
  int has_local_num = (b2GetSlot(b, blk, slotS(mr)) != V2_VAL_NONE) ||
                      (b->c->wave64 && mr + 1u < R_SCC && b2GetSlot(b, blk, slotS(mr + 1u)) != V2_VAL_NONE);
  if (has_local_num) {
    if (b->c->wave64 && b->c->p->stage != GPU_PIXEL && mr + 1u < R_SCC) {
      V2Val args[2] = { b2ReadSlot(b, blk, slotS(mr)), b2ReadSlot(b, blk, slotS(mr + 1u)) };
      uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_MASK_BIT, V2_T_BOOL, 0u, (uint16_t)mr, args, 2u);
      if (id != UINT32_MAX) {
        V2Val v = b->fn->insts[id].dst;
        b2SetSlot(b, blk, slotM(mr), v);
        return v;
      }
    } else {
      V2Val nv = b2ReadSlot(b, blk, slotS(mr));
      uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_MASK_BIT, V2_T_BOOL, 0u, (uint16_t)mr, &nv, 1u);
      if (id != UINT32_MAX) {
        V2Val v = b->fn->insts[id].dst;
        b2SetSlot(b, blk, slotM(mr), v);
        return v;
      }
    }
  }
  return b2ReadSlot(b, blk, slotM(mr));
}

static void b2WriteNum(Bld2 *b, uint32_t blk, unsigned r, V2Val v) {
  if (r == R_NULL || r >= R_SCC) return;
  b2SetSlot(b, blk, slotS(r), v);
  b2SetSlot(b, blk, slotM(b2MaskReg(b, r)), V2_VAL_NONE);
}

static void b2WriteMask(Bld2 *b, uint32_t blk, unsigned r, V2Val mv) {
  if (r == R_NULL || r >= R_SCC) return;
  unsigned mr = b2MaskReg(b, r);
  b2SetSlot(b, blk, slotM(mr), mv);
  b2SetSlot(b, blk, slotS(mr), V2_VAL_NONE);
  if (b->c->wave64 && mr + 1u < R_SCC) b2SetSlot(b, blk, slotS(mr + 1u), V2_VAL_NONE);
}

static V2Val b2ReadScc(Bld2 *b, uint32_t blk) { return b2ReadSlot(b, blk, slotS(R_SCC)); }
static void  b2WriteScc(Bld2 *b, uint32_t blk, V2Val v) { b2SetSlot(b, blk, slotS(R_SCC), v); }

static V2Val b2ReadV(Bld2 *b, uint32_t blk, unsigned vgpr) {
  if (vgpr < 256u) b->fn->uses_v[vgpr] = 1u;
  return b2ReadSlot(b, blk, slotV(vgpr));
}

static void b2WriteVPred(Bld2 *b, uint32_t blk, uint32_t src_op, unsigned vgpr, V2Val newv, V2Val pred) {
  if (vgpr >= 256u) return;
  b->fn->uses_v[vgpr] = 1u;
  b->v_written[vgpr >> 6] |= 1ull << (vgpr & 63u);
  V2Val oldv = b2ReadSlot(b, blk, slotV(vgpr));
  // If pred is literally constant TRUE, skip psel immediately
  if (pred < b->fn->nval && b->fn->insts[b->fn->def_inst[pred]].kind == V2_OP_CONST &&
      b->fn->insts[b->fn->def_inst[pred]].imm64 == 1ull) {
    b2SetSlot(b, blk, slotV(vgpr), newv);
    return;
  }
  V2Val args[3] = { pred, newv, oldv };
  uint32_t id = b2Emit(b, blk, src_op, V2_OP_PSEL, V2_T_U32, 0u, (uint16_t)(256u + vgpr), args, 3u);
  b->fn->stat_psel_in++;
  if (id != UINT32_MAX) b2SetSlot(b, blk, slotV(vgpr), b->fn->insts[id].dst);
}

static void b2WriteV(Bld2 *b, uint32_t blk, uint32_t src_op, unsigned vgpr, V2Val newv) {
  b2WriteVPred(b, blk, src_op, vgpr, newv, b2ReadMask(b, blk, R_EXEC));
}

static V2Val b2Src32(Bld2 *b, uint32_t blk, const Inst *inst, unsigned code);

static V2Val b2Src32H(Bld2 *b, uint32_t blk, const Inst *inst, unsigned code) {
  if (code >= 240u && code <= 248u) return v2ConstU32(b->fn, blk, (uint32_t)v2HalfConsts[code - 240u]);
  return b2Src32(b, blk, inst, code);
}

static const uint64_t v2DoubleConsts[9] = {
  0x3fe0000000000000ull, 0xbfe0000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
  0x4000000000000000ull, 0xc000000000000000ull, 0x4010000000000000ull, 0xc010000000000000ull,
  0x3fc45f306dc9c883ull
};

static V2Val b2Src64F(Bld2 *b, uint32_t blk, const Inst *inst, unsigned code) {
  if (code >= 240u && code <= 248u) return v2ConstU64(b->fn, blk, v2DoubleConsts[code - 240u]);
  if (code == 255u) return v2ConstU64(b->fn, blk, (uint64_t)inst->literal << 32);
  // Fall through to normal 64-bit operand decode
  if (code == 128u || code == R_NULL) return v2ConstU64(b->fn, blk, 0ull);
  if (code == 193u) return v2ConstU64(b->fn, blk, ~0ull);
  if (code >= 129u && code <= 192u) return v2ConstU64(b->fn, blk, (uint64_t)(code - 128u));
  if (code >= 194u && code <= 208u) return v2ConstU64(b->fn, blk, (uint64_t)(int64_t)(192 - (int)code));
  if (code + 1u < R_SCC) {
    V2Val a[2] = { b2ReadNum(b, blk, code), b2ReadNum(b, blk, code + 1u) };
    uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_PACK2, V2_T_U64, V2_F_UNIFORM_OP, 0u, a, 2u);
    return id != UINT32_MAX ? b->fn->insts[id].dst : v2ConstU64(b->fn, blk, 0ull);
  }
  if (code >= 256u && code + 1u < 512u) {
    V2Val a[2] = { b2ReadV(b, blk, code - 256u), b2ReadV(b, blk, code - 255u) };
    uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_PACK2, V2_T_U64, 0u, 0u, a, 2u);
    return id != UINT32_MAX ? b->fn->insts[id].dst : v2ConstU64(b->fn, blk, 0ull);
  }
  b2Fail(b, "unsupported src64f code %u", code);
  return v2ConstU64(b->fn, blk, 0ull);
}

static int b2EmitDpp(Bld2 *b, uint32_t blk, uint32_t oi, const Inst *inst, int is_pred_out,
                     V2Val *out_val, V2Val *out_valid) {
  if (b->c->p->stage == GPU_VERTEX) { b2Fail(b, "unmatched vertex DPP"); return 0; }
  int eight = (inst->form == FORM_DPP8);
  uint32_t w = inst->word[1];
  unsigned vgpr = w & 255u;
  int fi = eight ? ((instField(inst, 0, 9) & 1u) == 0u) : (int)((w >> 18) & 1u);
  int bc = eight ? 1 : (int)((w >> 19) & 1u);
  int has_en = (!eight && (w >> 24) != 0xffu);
  if (has_en && is_pred_out) { b2Fail(b, "DPP lane mask with predicate"); return 0; }
  if (!eight) {
    unsigned k = (w >> 8) & 511u;
    if (!(k < 0x130u || k == 0x140u || k == 0x141u || (k >= 0x150u && k < 0x170u))) {
      b2Fail(b, "DPP ctrl 0x%x", k);
      return 0;
    }
  }
  if (b->c->p->stage == GPU_PIXEL && (eight || ((w >> 8) & 511u) >= 0x100u)) {
    int wide_dpp = !eight;
    for (unsigned k = 0; eight && k < 8u; k++)
      if ((((w >> (8u + 3u * k)) & 7u) >> 2) != (k >> 2)) wide_dpp = 1;
    if (wide_dpp) b->fn->pixel_simd = 1;
  }
  V2Val dargs[2] = { b2ReadV(b, blk, vgpr), b2ReadMask(b, blk, R_EXEC) };
  uint32_t aux1 = (eight ? 1u : 0u) | (fi ? 2u : 0u) | (bc ? 4u : 0u) | (has_en ? 8u : 0u);
  uint32_t did = b2Emit(b, blk, oi, V2_OP_DPP, V2_T_U32, 0u, (uint16_t)(256u + vgpr), dargs, 2u);
  if (did == UINT32_MAX) return 0;
  b->fn->insts[did].aux0 = w;
  b->fn->insts[did].aux1 = aux1;
  *out_val = b->fn->insts[did].dst;
  *out_valid = V2_VAL_NONE;
  if (!bc || has_en) {
    V2Val ex = b2ReadMask(b, blk, R_EXEC);
    uint32_t vid = b2Emit(b, blk, oi, V2_OP_DPP_VALID, V2_T_BOOL, 0u, 0u, &ex, 1u);
    if (vid == UINT32_MAX) return 0;
    b->fn->insts[vid].aux0 = w;
    b->fn->insts[vid].aux1 = aux1;
    *out_valid = b->fn->insts[vid].dst;
  }
  return 1;
}

static int b2LdsClass(const char *rest) {
  return !strncmp(rest, "read", 4) ? 1 : !strncmp(rest, "write", 5) ? 2 : 4;
}

static void b2OrderedLds(Bld2 *b, uint32_t blk, uint32_t oi, int cls) {
  if (!b->lds_both) return;
  if (b->lds_pending & ~cls) {
    uint32_t id = b2Emit(b, blk, oi, V2_OP_BARRIER, V2_T_VOID, V2_F_SIDE_FX, 0u, NULL, 0u);
    if (id != UINT32_MAX) b->fn->insts[id].aux0 = 0x101u; // intra-simdgroup threadgroup barrier
    b->lds_pending = 0u;
  }
  b->lds_pending |= (uint8_t)cls;
}

static int b2TryPixelReduce(Bld2 *b, uint32_t blk, const Block *cb, uint32_t oi) {
  int is_vs = (b->c->p->stage == GPU_VERTEX);
  if (b->c->p->stage != GPU_PIXEL && !is_vs) return 0;
  if (oi + 6u > cb->first + cb->count) return 0;
  if (b->red_val != V2_VAL_NONE && oi < b->red_from + 6u) return 0;
  static const char *const kRed[10] = {
    "v_min_u32", "v_max_u32", "v_min_i32", "v_max_i32", "v_or_b32",
    "v_and_b32", "v_xor_b32", "v_add_nc_u32", "v_min_f32", "v_max_f32"
  };
  const Inst *i0 = &b->c->op[oi].i;
  if (i0->row->enc != E_VOP2 || (i0->form != FORM_DPP8 && i0->form != FORM_DPP16)) return 0;
  int ridx = -1;
  for (int k = 0; k < 10; k++) if (!strcmp(kRed[k], i0->row->name)) { ridx = k; break; }
  if (ridx < 0) return 0;
  unsigned x = instField(i0, 17, 8);
  for (uint32_t s = 0; s < 4u; s++) {
    const Inst *j = &b->c->op[oi + s].i;
    if (j->row != i0->row || (j->form != FORM_DPP8 && j->form != FORM_DPP16) ||
        instField(j, 17, 8) != x || instField(j, 9, 8) != x || (j->word[1] & 255u) != x) return 0;
  }
  const Inst *p = &b->c->op[oi + 4u].i, *q = &b->c->op[oi + 5u].i;
  if (strcmp(p->row->name, "v_permlanex16_b32") || instField(p, 32, 9) != 256u + x || q->row != i0->row) return 0;
  unsigned y = instField(p, 0, 8);
  if (instField(q, 17, 8) != x || !((instField(q, 0, 9) == 256u + y && instField(q, 9, 8) == x) ||
                                    (instField(q, 0, 9) == 256u + x && instField(q, 9, 8) == y))) return 0;
  V2Val srcv = b2ReadV(b, blk, x);
  if (is_vs) {
    // R86-69 (Neon #4 Bug 3B): 1-lane vertex wave reduction identity (WaveActiveOp(x) == x).
    // Fold the 6-op ladder directly to srcv without pixel_simd or V2_OP_DPP/PERMLANE so MSC compiles cleanly!
    unsigned p_fi = instField(p, 11, 1), p_bc = instField(p, 12, 1);
    if (y != x) {
      if (p_fi) b2WriteV(b, blk, oi + 4u, y, srcv);
      else if (p_bc) b2WriteV(b, blk, oi + 4u, y, v2ConstU32(b->fn, blk, 0u));
    }
    b2WriteV(b, blk, oi + 5u, x, srcv);
    b->red_val = srcv;
    b->red_reg = x;
    b->red_from = oi;
    return 1;
  }
  b->fn->pixel_simd = 1;
  uint32_t rid = b2Emit(b, blk, oi, V2_OP_PIXEL_REDUCE, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)(256u + x), &srcv, 1u);
  if (rid != UINT32_MAX) {
    b->fn->insts[rid].aux0 = (uint32_t)ridx;
    b->red_val = b->fn->insts[rid].dst;
    b->red_reg = x;
    b->red_from = oi;
  }
  return 0;
}

// Decode a 9-bit RDNA2 source operand (SGPR, inline int/float constant, literal, or VGPR)
static V2Val b2Src32(Bld2 *b, uint32_t blk, const Inst *inst, unsigned code) {
  if (code >= 256u && code < 512u) return b2ReadV(b, blk, code - 256u);
  if (code >= 128u && code <= 192u) return v2ConstU32(b->fn, blk, code - 128u);
  if (code >= 193u && code <= 208u) return v2ConstU32(b->fn, blk, (uint32_t)(192 - (int)code));
  if (code >= 240u && code <= 248u) return v2ConstU32(b->fn, blk, v2FloatConsts[code - 240u]);
  if (code == 255u) return v2ConstU32(b->fn, blk, inst->literal);
  if (code == R_NULL) return v2ConstU32(b->fn, blk, 0u);
  if (code == 253u) { // SCC as 0/1
    V2Val scc = b2ReadScc(b, blk);
    V2Val one = v2ConstU32(b->fn, blk, 1u), zero = v2ConstU32(b->fn, blk, 0u);
    V2Val a[3] = { scc, one, zero };
    uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_SELECT, V2_T_U32, V2_F_UNIFORM_OP, 0u, a, 3u);
    return id != UINT32_MAX ? b->fn->insts[id].dst : zero;
  }
  if (code < R_SCC) return b2ReadNum(b, blk, code);
  b2Fail(b, "unsupported src32 code %u", code);
  return v2ConstU32(b->fn, blk, 0u);
}

static V2Val b2Src64(Bld2 *b, uint32_t blk, const Inst *inst, unsigned code) {
  if (code == 128u || code == R_NULL) return v2ConstU64(b->fn, blk, 0ull);
  if (code == 193u) return v2ConstU64(b->fn, blk, ~0ull);
  if (code >= 129u && code <= 192u) return v2ConstU64(b->fn, blk, (uint64_t)(code - 128u));
  if (code >= 194u && code <= 208u) return v2ConstU64(b->fn, blk, (uint64_t)(int64_t)(192 - (int)code));
  if (code == 255u) return v2ConstU64(b->fn, blk, (uint64_t)inst->literal);
  if (code + 1u < R_SCC) {
    V2Val a[2] = { b2ReadNum(b, blk, code), b2ReadNum(b, blk, code + 1u) };
    uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_PACK2, V2_T_U64, V2_F_UNIFORM_OP, 0u, a, 2u);
    return id != UINT32_MAX ? b->fn->insts[id].dst : v2ConstU64(b->fn, blk, 0ull);
  }
  if (code >= 256u && code + 1u < 512u) {
    V2Val a[2] = { b2ReadV(b, blk, code - 256u), b2ReadV(b, blk, code - 255u) };
    uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_PACK2, V2_T_U64, 0u, 0u, a, 2u);
    return id != UINT32_MAX ? b->fn->insts[id].dst : v2ConstU64(b->fn, blk, 0ull);
  }
  b2Fail(b, "unsupported src64 code %u", code);
  return v2ConstU64(b->fn, blk, 0ull);
}

static V2Val b2SrcMask(Bld2 *b, uint32_t blk, const Inst *inst, unsigned code) {
  if (code == 128u || code == R_NULL) return v2ConstBool(b->fn, blk, false);
  if (code == 193u) return v2ConstBool(b->fn, blk, true);
  if (code == 255u || (code >= 129u && code <= 208u)) {
    V2Val c32 = b2Src32(b, blk, inst, code);
    if (b->c->wave64 && b->c->p->stage != GPU_PIXEL) {
      V2Val hi = v2ConstU32(b->fn, blk, (code >= 194u && code <= 208u) ? ~0u : 0u);
      V2Val a[2] = { c32, hi };
      uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_MASK_BIT, V2_T_BOOL, 0u, 0u, a, 2u);
      return id != UINT32_MAX ? b->fn->insts[id].dst : v2ConstBool(b->fn, blk, false);
    }
    uint32_t id = b2Emit(b, blk, UINT32_MAX, V2_OP_MASK_BIT, V2_T_BOOL, 0u, 0u, &c32, 1u);
    return id != UINT32_MAX ? b->fn->insts[id].dst : v2ConstBool(b->fn, blk, false);
  }
  if (code < R_SCC) return b2ReadMask(b, blk, code);
  b2Fail(b, "unsupported srcMask code %u", code);
  return v2ConstBool(b->fn, blk, false);
}

static int b2IsMaskConst(unsigned code) { return code == 128u || code == 193u || code == R_NULL; }

// Follow only provable copies. EXEC can change between two writes, so
// taking the new side of a PSEL is valid only under that same predicate.
// Incomplete loop phis and ambiguous joins use the numeric path.
static int b2BaryOf(Bld2 *b, V2Val v, V2Val exec, unsigned part, unsigned budget) {
  v = b2Resolve(b, v);
  if (!budget || v >= b->fn->nval) return -1;
  const V2Inst *i = &b->fn->insts[b->fn->def_inst[v]];
  if (i->kind == V2_OP_PARAM) {
    for (unsigned k = 0; k < b->c->p->ninit; k++) {
      const gpuInit *g = &b->c->p->init[k];
      if (g->kind == GPU_IN_BARY && g->vgpr && g->index < 7 && g->index != 3 &&
          i->reg == 256u + g->reg + part && part < g->count) return (int)g->index;
    }
    return -1;
  }
  if (!i->nargs) return -1;
  const V2Val *a = b->fn->args + i->arg_off;
  if (i->kind == V2_OP_COPY)
    return b2BaryOf(b, a[0], exec, part, budget - 1);
  unsigned begin = 0;
  if (i->kind == V2_OP_PSEL) {
    if (b2Resolve(b, a[0]) == exec) return b2BaryOf(b, a[1], exec, part, budget - 1);
    begin = 1;
  } else if (i->kind != V2_OP_PHI) return -1;
  int mode = -1;
  for (unsigned k = begin; k < i->nargs; k++) {
    int m = b2BaryOf(b, a[k], exec, part, (budget - 1) / (i->nargs - begin));
    if (m < 0 || (mode >= 0 && mode != m)) return -1;
    mode = m;
  }
  return mode;
}

static uint32_t b2InterpKey(unsigned a, unsigned chan, int mode, int half) {
  return 1u + a + 64u * chan + 256u * (unsigned)mode + 4096u * (unsigned)half;
}

// ---- R86-47a: barycentric provenance after sealing ----------------------------------------------------------------
// A lattice over SSA values, per component part (0: the I VGPR, 1: the J VGPR of a pair): 0 Unknown (not yet seen),
// 1 + mode = Bary(mode) (the value is that component of barycentric mode `mode` in every lane), 0xff Conflict.
// PARAM seeds Bary from the program's GPU_IN_BARY inits; COPY passes; PHI and PSEL meet their incoming values (a PSEL
// keeps the old value in the lanes its predicate leaves out, so both sides must agree); every other definition is
// Conflict. Optimistic: a loop-carried PHI that only ever receives one Bary (and itself) keeps it; a cycle no seed
// reaches stays Unknown and is rejected like a Conflict.
enum { B2_BARY_UNKNOWN = 0, B2_BARY_CONFLICT = 0xff };
static uint8_t b2BaryMeet(uint8_t x, uint8_t y) {
  if (x == B2_BARY_UNKNOWN) return y;
  if (y == B2_BARY_UNKNOWN) return x;
  return x == y ? x : (uint8_t)B2_BARY_CONFLICT;
}
static int b2BaryParam(const C *c, uint32_t reg, unsigned part) {
  for (unsigned k = 0; k < c->p->ninit; k++) {
    const gpuInit *g = &c->p->init[k];
    if (g->kind == GPU_IN_BARY && g->vgpr && g->index < 7 && g->index != 3 && reg == 256u + g->reg + part && part < g->count)
      return (int)g->index;
  }
  return -1;
}
// st[part][v] for every value of the (sealed, operand-resolved) function. 0 ok, -1 oom.
static int b2BaryLattice(const V2Func *fn, const C *c, uint8_t *st[2]) {
  for (unsigned part = 0; part < 2u; part++) {
    uint8_t *s = st[part];
    memset(s, B2_BARY_CONFLICT, fn->nval);
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || in->dst == V2_VAL_NONE || in->dst >= fn->nval) continue;
      if (in->kind == V2_OP_PARAM) {
        int m = b2BaryParam(c, in->reg, part);
        s[in->dst] = m >= 0 ? (uint8_t)(1 + m) : (uint8_t)B2_BARY_CONFLICT;
      } else if (in->kind == V2_OP_COPY || in->kind == V2_OP_PHI || in->kind == V2_OP_PSEL) {
        s[in->dst] = B2_BARY_UNKNOWN;
      }
    }
    // Descending fixed point: each value only moves Unknown -> Bary -> Conflict, so this ends.
    for (int changed = 1; changed;) {
      changed = 0;
      for (uint32_t i = 0; i < fn->ninst; i++) {
        const V2Inst *in = &fn->insts[i];
        if ((in->flags & V2_F_DEAD) || in->dst == V2_VAL_NONE || in->dst >= fn->nval) continue;
        if (in->kind != V2_OP_COPY && in->kind != V2_OP_PHI && in->kind != V2_OP_PSEL) continue;
        const V2Val *a = fn->args + in->arg_off;
        uint32_t k0 = in->kind == V2_OP_PSEL ? 1u : 0u, k1 = in->kind == V2_OP_COPY ? 1u : in->nargs;
        if (in->kind == V2_OP_PSEL && in->nargs != 3u) k1 = 0u;
        uint8_t m = (k0 < k1) ? (uint8_t)B2_BARY_UNKNOWN : (uint8_t)B2_BARY_CONFLICT;
        for (uint32_t k = k0; k < k1; k++)
          m = b2BaryMeet(m, a[k] < fn->nval ? s[a[k]] : (uint8_t)B2_BARY_CONFLICT);
        if (m != s[in->dst]) { s[in->dst] = m; changed = 1; }
      }
    }
  }
  return 0;
}
// The mode of v as an interpolation instruction under EXEC value `exec` sees it, or -1. A PSEL whose predicate is that
// same EXEC gives its new value in every lane the instruction uses (directly only: not across a PHI, where the
// predicate may be another iteration's).
static int b2BaryQuery(Bld2 *b, uint8_t *st[2], V2Val v, V2Val exec, unsigned part) {
  const V2Func *fn = b->fn;
  exec = b2Resolve(b, exec);
  for (int hops = 0; hops < 64; hops++) {
    v = b2Resolve(b, v);
    if (v >= fn->nval) return -1;
    const V2Inst *in = &fn->insts[fn->def_inst[v]];
    if (in->flags & V2_F_DEAD) return -1;
    const V2Val *a = fn->args + in->arg_off;
    if (in->kind == V2_OP_COPY && in->nargs == 1u) { v = a[0]; continue; }
    if (in->kind == V2_OP_PSEL && in->nargs == 3u && b2Resolve(b, a[0]) == exec) { v = a[1]; continue; }
    uint8_t m = st[part][v];
    return (m == B2_BARY_UNKNOWN || m == B2_BARY_CONFLICT) ? -1 : (int)m - 1;
  }
  return -1;
}

// LEAN_PAIRS (XNATIVE_LEAN bit 262144, and every GPU_F_SHORT_PIXEL program unless XNATIVE_NATIVE_PAIRS=0): the check of the f32 pairs again after sealing. While the function is built, the phis of a loop
// header have no operands yet, so an attribute read behind a loop looks unpaired and is worked out by hand from its slopes.
static int b2PairsLate(const C *c) {
  static int v = -1, own = -1;
  if (own < 0) { const char *t = getenv("XNATIVE_NATIVE_PAIRS"); own = !(t && *t == '0'); }   // gfx_pso.c reads the same for the cache key
  if (v < 0) { const char *t = getenv("XNATIVE_LEAN"); v = t ? (atoi(t) >> 18) & 1 : 0; }
  return c->p->stage == GPU_PIXEL && !(c->p->forms & SHADER_PIXEL_FORM_HAND) && (v || (own && (c->p->flags & GPU_F_SHORT_PIXEL)));
}
// A P2 becomes the rasterizer's own interpolation only under the rules of b2ResolveInterpF16: its old value is exactly its P1's result in every lane
// it uses, attribute and channel agree, and I and J belong to one barycentric mode. Every other pair stays as it is.
static void b2ResolveInterpF32(Bld2 *b) {
  V2Func *fn = b->fn;
  if (!b->n_f32 || b->fallback || fn->oom) return;
  uint32_t nv = fn->nval ? fn->nval : 1u, native = 0u, kept = 0u;
  uint8_t *st[2] = { (uint8_t *)malloc(nv), (uint8_t *)malloc(nv) };
  if (!st[0] || !st[1]) { free(st[0]); free(st[1]); fn->oom = 1; return; }
  b2BaryLattice(fn, b->c, st);
  for (uint32_t k = 0; k < b->n_f32; k++) {
    V2Inst *p2 = &fn->insts[b->f32s[k].inst];
    if ((p2->flags & V2_F_DEAD) || p2->kind != V2_OP_INTERP || p2->nargs != 2u) continue;
    kept++;
    V2Val ex2 = b2Resolve(b, b->f32s[k].exec), s2 = b2Resolve(b, fn->args[p2->arg_off + 1u]);
    if (s2 >= fn->nval) continue;
    const V2Inst *p1 = &fn->insts[fn->def_inst[s2]];
    if (!(p1->flags & V2_F_DEAD) && p1->kind == V2_OP_PSEL && p1->nargs == 3u && b2Resolve(b, fn->args[p1->arg_off]) == ex2) {
      s2 = b2Resolve(b, fn->args[p1->arg_off + 1u]);
      if (s2 >= fn->nval) continue;
      p1 = &fn->insts[fn->def_inst[s2]];
    }
    if ((p1->flags & V2_F_DEAD) || p1->kind != V2_OP_INTERP || p1->nargs != 1u || p1->aux0 != p2->aux0 ||
        ((p1->aux1 ^ p2->aux1) & 3u) || ((p1->aux1 | p2->aux1) & ~0x3fu)) continue;
    V2Val ex1 = V2_VAL_NONE;
    for (uint32_t j = 0; j < b->n_f32; j++) if (b->f32s[j].inst == fn->def_inst[s2]) { ex1 = b->f32s[j].exec; break; }
    if (ex1 == V2_VAL_NONE) continue;
    int m1 = b2BaryQuery(b, st, fn->args[p1->arg_off], ex1, 0u), m2 = b2BaryQuery(b, st, fn->args[p2->arg_off], ex2, 1u);
    if (m1 < 0 || m1 != m2) continue;
    p2->nargs = 0u;
    p2->aux1 = (p2->aux1 & 3u) | ((unsigned)m1 << 2);
    if (p2->aux0 < 32u) fn->attr_modes[p2->aux0] |= 1u << (unsigned)m1;
    native++; kept--;
  }
  const char *say = getenv("XNATIVE_PAIRS_SAY");
  if (say && *say == '1') fprintf(stderr, "[LEAN_PAIRS] %u pairs made native after the loops, %u stay by hand\n", native, kept);
  free(st[0]); free(st[1]);
}

// After sealing: give every v_interp_p2_f16 its mode, or fail. A pair is native (the INTERP reads the attribute the
// rasterizer interpolated) only if
//   * P2's src2 VGPR holds exactly its P1's token in every lane P2 uses (so that P1 dominates P2 and nothing wrote the
//     register between them on any path: the token itself, or P1's own EXEC write of it under P2's EXEC);
//   * P1's I source and P2's J source are the I and J of one barycentric mode (b2BaryLattice / b2BaryQuery: across
//     loops and joins too; an overwritten source is a Conflict); attribute, channel and half were checked when P2 was
//     built.
// The tokens stay in the function (divergent, pure, no operands) through gpuc2Optimize; gpuc2FinalizeInterpF16 then
// checks that nothing observes them and replaces them.
static void b2ResolveInterpF16(Bld2 *b) {
  V2Func *fn = b->fn;
  if (!b->n_p1 || b->fallback || fn->oom) return;
  uint32_t nv = fn->nval ? fn->nval : 1u;
  uint8_t *st[2] = { (uint8_t *)malloc(nv), (uint8_t *)malloc(nv) };
  if (!st[0] || !st[1]) { free(st[0]); free(st[1]); fn->oom = 1; return; }
  b2BaryLattice(fn, b->c, st);
  for (uint32_t k = 0; k < b->n_p2 && !b->fallback; k++) {
    const typeof(b->p2s[0]) *q = &b->p2s[k];
    const typeof(b->p1s[0]) *r = &b->p1s[q->p1];
    V2Val tok = b2Resolve(b, r->tok), s2 = b2Resolve(b, q->src2), ex2 = b2Resolve(b, q->exec);
    int paired = (s2 == tok);
    if (!paired && s2 < fn->nval) {
      const V2Inst *d = &fn->insts[fn->def_inst[s2]];
      const V2Val *a = fn->args + d->arg_off;
      paired = d->kind == V2_OP_PSEL && d->nargs == 3u && !(d->flags & V2_F_DEAD) && b2Resolve(b, a[0]) == ex2 &&
               b2Resolve(b, a[1]) == tok;
    }
    if (!paired) { b2Fail(b, "interp_f16 p2 without its p1"); break; }
    int m1 = b2BaryQuery(b, st, r->bary, r->exec, 0u), m2 = b2BaryQuery(b, st, q->bary, q->exec, 1u);
    if (m1 < 0 || m1 != m2) { b2Fail(b, "interp_f16 bary/attr"); break; }
    V2Inst *in = &fn->insts[q->inst];
    unsigned half = (in->aux1 >> 6) & 3u;
    in->aux1 = (in->aux1 & ~(0xfu << 2)) | ((unsigned)m1 << 2);
    if (in->aux0 < 32u) fn->attr_modes[in->aux0] |= 1u << ((unsigned)m1 + 8u * half);
  }
  free(st[0]); free(st[1]);
}

// Bits of operand k of `in` that its result or effect may depend on (the return value), and bits of operand k that
// pass unchanged into its result (*keep: a preserved half). Mirrors what emit2 / dxil_emit read (e2FmtModOp's and
// dxModOp's sel, the FMA_MIX and packed op_sel / op_sel_hi, the preserved half of 16-bit results); anything not listed
// demands every bit.
static uint32_t b2OperandBits(char t, int sel) {   // e2FmtModOp / dxModOp: the bits a typed, sel-modified operand reads
  if (t == 'm' || t == 'D' || t == 'U' || t == 'L') return 0xffffffffu;
  if (sel < 4) return 0xffu << (8 * sel);
  if (sel == 5) return 0xffff0000u;
  if (t == 'h' || t == 'w' || t == 's' || sel == 4) return 0x0000ffffu;
  return 0xffffffffu;
}
static uint32_t b2DemandBits(const V2Inst *in, uint32_t k, uint32_t *keep) {
  *keep = 0u;
  if (in->kind == V2_OP_INTERP && (in->aux1 & V2_INTERP_P1_TOKEN)) return 0u;   // stands for P1's result: reads nothing
  if (in->kind == V2_OP_CMP && in->nargs == 2u && k < 2u) {   // emit2 / dxil_emit V2_OP_CMP operand formatting
    char tc = (char)(in->aux1 & 0xffu);
    if (in->aux0 == V2_CMP_CLASS) return 0xffffffffu;
    return b2OperandBits(tc, v2ModSel(in->aux1 >> 8, (int)k));
  }
  if (in->kind == V2_OP_INTERP && !(in->aux1 & V2_INTERP_P1_TOKEN) && in->nargs == 1u && ((in->aux1 >> 6) & 3u) != 0u) {
    *keep = ((in->aux1 >> 8) & 1u) ? 0x0000ffffu : 0xffff0000u;   // f16 P2: old dst, only its other half survives
    return 0u;
  }
  if (in->kind != V2_OP_VALU) return 0xffffffffu;
  if (in->aux0 >= V2_VSUB_FMA_MIX_F32 && in->aux0 <= V2_VSUB_FMA_MIXHI_F16) {
    unsigned sel = in->aux1 & 7u, selHi = (in->aux1 >> 3) & 7u;
    if (k < 3u) return ((selHi >> k) & 1u) ? (((sel >> k) & 1u) ? 0xffff0000u : 0x0000ffffu) : 0xffffffffu;
    if (k == 3u && in->aux0 != V2_VSUB_FMA_MIX_F32) { *keep = in->aux0 == V2_VSUB_FMA_MIXLO_F16 ? 0xffff0000u : 0x0000ffffu; return 0u; }
    return 0xffffffffu;
  }
  if (in->aux0 >= V2_VSUB_PK_BASE && in->aux0 < V2_VSUB_PK_BASE + (uint32_t)V2_NPK_ROWS) {
    const V2PkRow *pr = &v2PkRows[in->aux0 - V2_VSUB_PK_BASE];
    unsigned sel = in->aux1 & 7u, selHi = (in->aux1 >> 3) & 7u;
    if (k >= (uint32_t)pr->n) return 0xffffffffu;
    return (((sel >> k) & 1u) ? 0xffff0000u : 0x0000ffffu) | (((selHi >> k) & 1u) ? 0xffff0000u : 0x0000ffffu);
  }
  if (in->aux0 >= (uint32_t)V2_NVECTOR_ROWS) return 0xffffffffu;
  const V2VectorRow *vr = &v2VectorRows[in->aux0];
  uint32_t n = (uint32_t)strlen(vr->type) - 1u;
  char rt = vr->type[0];
  int r16 = rt == 'h' || rt == 'w' || rt == 's';
  if (k < n && k < 3u) {
    return b2OperandBits(vr->type[1u + k], v2ModSel(in->aux1, (int)k));
  }
  int is_sdwa = ((in->imm64 >> 12) & 1u) != 0u, has_old = ((in->imm64 >> 13) & 1u) != 0u;
  unsigned dstSel = (unsigned)(in->imm64 & 0xfu), dstUnused = (unsigned)((in->imm64 >> 4) & 0xfu), opsel = (unsigned)((in->imm64 >> 8) & 0xfu);
  if (k == n && has_old && rt != 'U' && rt != 'L' && rt != 'D') {
    if (is_sdwa && dstSel != 6u) {
      int lo = dstSel < 4u ? (int)(8u * dstSel) : dstSel == 5u ? 16 : 0;
      uint32_t m = (dstSel < 4u ? 0xffu : 0xffffu) << lo;
      if (dstUnused == 2u) *keep = ~m;   // else the old value is not read
      return 0u;
    }
    if (r16 && !is_sdwa) { *keep = (opsel & 8u) ? 0x0000ffffu : 0xffff0000u; return 0u; }
  }
  return 0xffffffffu;
}

// R86-47a, after gpuc2Optimize: the v_interp_p1ll_f16 tokens leave the function. P1's f32 partial (P0 + I * P10, which
// the hardware leaves in P1's VGPR and in the half of P2's dst that P2 keeps when dst is that VGPR) is computed by no
// route: Metal gives the interpolant, not the plane. gpuc1 (pixel.c) and HEAD gpuc2 let P1 write nothing; so does the
// default here (b2ForwardP1Tokens: each token becomes its register's previous value), and the routing is unchanged.
// XNATIVE_INTERP_F16_STRICT=1 is the audit: refuse gpuc2 (why "interp_f16 p1 result read (reader)") when any lane of
// any bit of a token can be observed:
//   1. Forward bit taint (lane-blind): which bits of which values may hold a token's bits. Tokens: all 32; PSEL / PHI /
//      COPY the union of their operands'; the preserved halves of b2DemandBits pass theirs on.
//   2. Backward demanded lanes per value (b2LanePass: the EXEC BDD algebra opt2's PSEL elimination uses, recomputed on
//      the final function: a PSEL's new value is observed on dst-demand & p, its old value on dst-demand & ~p; an
//      operand of an EXEC-predicated instruction on its EXEC & dst-demand; loop back edges abstract loop-variant vars).
//   3. Backward observed taint: every non-propagator operand whose demanded bits meet its taint seeds (bits, lanes);
//      PSEL splits the lanes by its predicate, PHI / COPY pass them (back edges abstracted), preserved halves pass the
//      bits they keep. A token reached with any bit on a non-empty lane set is read: refuse.
// 0: ok; -1: refused (why).
static BddId b2Bdd(const V2Func *fn, V2Val v) {
  return (fn->val_bdd && v < fn->nval) ? fn->val_bdd[v] : BDD_NONE;
}
static BddId b2LaneOr(BddTab *t, BddId cur, BddId add) {
  if (cur == BDD_TRUE || add == BDD_TRUE || add == BDD_NONE || cur == BDD_NONE) return BDD_TRUE;
  if (add == BDD_FALSE || cur == add) return cur;
  if (cur == BDD_FALSE) return add;
  uint32_t before = t->nnodes;
  BddId r = bddOr(t, cur, add);
  if (r == BDD_NONE || t->nnodes > before + 64u) {   // widen (an over-approximation) instead of growing without bound
    BddId w = bddOr(t, bddWidenDepth(t, cur, 5), bddWidenDepth(t, add, 5));
    return w == BDD_NONE ? BDD_TRUE : bddWidenDepth(t, w, 5);
  }
  return r;
}
static BddId b2LaneAnd(BddTab *t, BddId a, BddId p, int neg) {   // a & p (or a & ~p); unknown p keeps a
  if (a == BDD_FALSE) return BDD_FALSE;
  if (p == BDD_NONE || a == BDD_NONE) return a == BDD_NONE ? BDD_TRUE : a;
  BddId r = neg ? bddAndNot(t, a, p) : bddAnd(t, a, p);
  return r == BDD_NONE ? a : r;
}
// Lanes of operand k of `in` that matter given the demanded lanes of its result (opt2 Step B's rule, conservative where
// it is clever: cross-lane / uniform-producing ops demand every lane of every operand).
static BddId b2ArgLanes(V2Func *fn, const V2Inst *in, uint32_t k, BddId d_out) {
  const V2Val *a = fn->args + in->arg_off;
  switch (in->kind) {
    case V2_OP_PSEL:
      if (in->nargs == 3u && k) return b2LaneAnd(&fn->bdd, d_out, b2Bdd(fn, a[0]), k == 2u);
      return d_out;
    case V2_OP_SELECT:
      if (in->nargs == 3u && k) return b2LaneAnd(&fn->bdd, d_out, b2Bdd(fn, a[0]), k == 2u);
      return d_out;
    case V2_OP_BOOL_AND: case V2_OP_BOOL_ANDN2:
      return (in->nargs == 2u && k == 1u) ? b2LaneAnd(&fn->bdd, d_out, b2Bdd(fn, a[0]), 0) : d_out;
    case V2_OP_BOOL_OR:
      return (in->nargs == 2u && k == 1u) ? b2LaneAnd(&fn->bdd, d_out, b2Bdd(fn, a[0]), 1) : d_out;
    case V2_OP_COPY: case V2_OP_PHI:
      return d_out;
    case V2_OP_BRANCH: case V2_OP_ANY: case V2_OP_BALLOT: case V2_OP_READFIRSTLANE: case V2_OP_READLANE:
    case V2_OP_WRITELANE: case V2_OP_PERMLANE: case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_PIXEL_REDUCE:
    case V2_OP_MBCNT: case V2_OP_WQM: case V2_OP_LOAD_WB: case V2_OP_WB_LOAD: case V2_OP_LOAD_CB: case V2_OP_CB_LOAD:
    case V2_OP_LOAD_BD: case V2_OP_RESOLVE_VIEW: case V2_OP_RESOLVE_SAMP: case V2_OP_LDS_OP:
      return BDD_TRUE;
    default: break;
  }
  if (in->kind == V2_OP_SMEM_LOAD && !(in->flags & V2_F_HAS_EXEC)) return BDD_TRUE;
  if (!(in->flags & V2_F_HAS_EXEC) || !in->nargs) return (in->dst < fn->nval && !(in->flags & V2_F_SIDE_FX)) ? d_out : BDD_TRUE;
  if (in->kind == V2_OP_IMG_OP) {   // implicit-LOD sampling / get_lod read all 4 quad lanes
    const char *nm = fn->c->op[in->aux0].i.row->name;
    if (!strcmp(nm, "image_get_lod") ||
        (!strncmp(nm, "image_sample", 12) && !strstr(nm, "_lz") && !strstr(nm, "_l") && !strstr(nm, "_d")))
      return BDD_TRUE;
  }
  BddId eb = b2Bdd(fn, a[in->nargs - 1u]);
  if (eb == BDD_NONE) eb = BDD_TRUE;
  if (in->dst < fn->nval && !(in->flags & V2_F_SIDE_FX)) return b2LaneAnd(&fn->bdd, eb, d_out, 0);
  return eb;
}
// One backward lane pass over the function. seed(): extra demand an instruction's operand gets (used by step 3).
// lanes[v] grows monotonically; returns 1 when converged, 0 otherwise (the caller refuses).
typedef struct {
  BddId *lanes; uint32_t *bits; const uint32_t *taint; const BddId *demand; uint32_t *var_rpo; int taint_mode;
  uint32_t *orig;   // taint mode: the reader (inst index | operand << 24) whose observation first reached the value
} B2Lane;
static int b2LanePass(V2Func *fn, B2Lane *L) {
  int max_it = (int)fn->nrpo + 16;
  if (max_it < 64) max_it = 64;
  for (int it = 0; it < max_it; it++) {
    int changed = 0;
    for (int ri = (int)fn->nrpo - 1; ri >= 0; ri--) {
      uint32_t b = fn->rpo[ri];
      const V2Block *bk = &fn->blocks[b];
      for (int kk = (int)bk->ninst - 1 + (int)bk->nphi; kk >= 0; kk--) {
        int is_phi = kk < (int)bk->nphi;
        uint32_t ii = is_phi ? bk->phis[kk] : bk->insts[kk - (int)bk->nphi];
        const V2Inst *in = &fn->insts[ii];
        if (in->flags & V2_F_DEAD) continue;
        const V2Val *a = fn->args + in->arg_off;
        int prop = in->kind == V2_OP_PSEL || in->kind == V2_OP_PHI || in->kind == V2_OP_COPY;
        BddId d_out = in->dst < fn->nval ? L->lanes[in->dst] : BDD_TRUE;
        uint32_t b_out = in->dst < fn->nval && L->taint_mode ? L->bits[in->dst] : 0u;
        int back = 0;
        if (is_phi) {
          back = bk->header ? 1 : 0;
          for (uint32_t j = 0; j < in->nargs && !back; j++) {
            uint32_t pb = fn->phi_blks[in->arg_off + j];
            if (pb >= fn->nblock || fn->blocks[pb].rpo >= bk->rpo) back = 1;
          }
        }
        for (uint32_t j = 0; j < in->nargs; j++) {
          V2Val av = a[j];
          if (av >= fn->nval) continue;
          BddId add = BDD_FALSE;
          uint32_t addb = 0u, from = UINT32_MAX;
          if (!L->taint_mode) {
            if (d_out == BDD_FALSE && in->dst < fn->nval && !(in->flags & V2_F_SIDE_FX)) continue;
            add = b2ArgLanes(fn, in, j, d_out);
          } else {
            if (!L->taint[av]) continue;
            if (prop && !(in->kind == V2_OP_PSEL && j == 0u)) {
              if (!b_out || d_out == BDD_FALSE) continue;
              add = b2ArgLanes(fn, in, j, d_out);
              addb = b_out;
              from = L->orig[in->dst];
            } else {
              uint32_t keep, dm = b2DemandBits(in, j, &keep);
              BddId own = BDD_FALSE;
              if (dm & L->taint[av]) {   // a real read: the lanes this operand is demanded on
                BddId dd = in->dst < fn->nval ? L->demand[in->dst] : BDD_TRUE;
                own = b2ArgLanes(fn, in, j, dd);
              }
              if (own != BDD_FALSE) { add = own; addb = dm & L->taint[av]; from = ii | (j << 24); }
              if ((keep & b_out) && d_out != BDD_FALSE) {   // a preserved half carries its taint on into dst (every lane)
                add = b2LaneOr(&fn->bdd, add, d_out);
                addb |= keep & b_out;
                if (from == UINT32_MAX) from = L->orig[in->dst];
              }
              if (!addb) continue;
            }
          }
          if (is_phi && back) {
            uint32_t pb = fn->phi_blks[in->arg_off + j];
            if ((pb >= fn->nblock || fn->blocks[pb].rpo >= bk->rpo) && add != BDD_FALSE && add != BDD_TRUE)
              add = L->var_rpo ? bddExistsGe(&fn->bdd, add, L->var_rpo, (uint32_t)bk->rpo) : BDD_TRUE;
            if (add == BDD_NONE) add = BDD_TRUE;
          }
          BddId nl = b2LaneOr(&fn->bdd, L->lanes[av], add);
          if (nl != L->lanes[av]) { L->lanes[av] = nl; changed = 1; }
          if (L->taint_mode && (L->bits[av] | addb) != L->bits[av]) { L->bits[av] |= addb; changed = 1; }
          if (L->taint_mode && L->orig[av] == UINT32_MAX && add != BDD_FALSE && addb) L->orig[av] = from;
        }
      }
    }
    if (!changed) return 1;
  }
  return 0;
}

static int b2ForwardP1Tokens(V2Func *fn);
int gpuc2FinalizeInterpF16(V2Func *fn, char why[160]) {
  if (!fn || fn->oom) return 0;
  uint32_t ntok = 0u;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!(in->flags & V2_F_DEAD) && in->kind == V2_OP_INTERP && (in->aux1 & V2_INTERP_P1_TOKEN)) ntok++;
  }
  if (!ntok) return 0;
  const char *se = getenv("XNATIVE_INTERP_F16_STRICT");
  if (!se || !se[0] || !strcmp(se, "0")) return b2ForwardP1Tokens(fn);
  uint32_t nv = fn->nval ? fn->nval : 1u;
  uint32_t *taint = (uint32_t *)calloc(nv, sizeof *taint), *obits = (uint32_t *)calloc(nv, sizeof *obits);
  uint32_t *orig = (uint32_t *)malloc(nv * sizeof *orig);
  BddId *demand = (BddId *)malloc(nv * sizeof *demand), *obs = (BddId *)malloc(nv * sizeof *obs);
  uint32_t *var_rpo = (uint32_t *)calloc(fn->bdd.nvars ? fn->bdd.nvars : 1u, sizeof *var_rpo);
  int rc = 0;
  if (!taint || !obits || !orig || !demand || !obs || !var_rpo) {
    fn->oom = 1;
    if (why) snprintf(why, 160, "interp_f16: out of memory");
    rc = -1;
    goto out;
  }
  // 1. forward bit taint
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (!(in->flags & V2_F_DEAD) && in->kind == V2_OP_INTERP && (in->aux1 & V2_INTERP_P1_TOKEN) && in->dst < fn->nval) taint[in->dst] = 0xffffffffu;
  }
  for (int changed = 1; changed;) {   // taint only grows: this ends
    changed = 0;
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || in->dst == V2_VAL_NONE || in->dst >= fn->nval) continue;
      const V2Val *a = fn->args + in->arg_off;
      uint32_t t = 0u;
      if (in->kind == V2_OP_PSEL || in->kind == V2_OP_PHI || in->kind == V2_OP_COPY) {
        for (uint32_t j = (in->kind == V2_OP_PSEL ? 1u : 0u); j < in->nargs; j++) if (a[j] < fn->nval) t |= taint[a[j]];
      } else {
        for (uint32_t j = 0; j < in->nargs; j++) {
          if (a[j] >= fn->nval || !taint[a[j]]) continue;
          uint32_t keep;
          (void)b2DemandBits(in, j, &keep);
          t |= taint[a[j]] & keep;
        }
      }
      if ((taint[in->dst] | t) != taint[in->dst]) { taint[in->dst] |= t; changed = 1; }
    }
  }
  for (uint32_t v = 0; v < fn->bdd.nvars; v++) {
    V2Val sv = fn->bdd.vars[v].val;
    if (sv < fn->nval) {
      uint32_t db = fn->insts[fn->def_inst[sv]].block;
      var_rpo[v] = (db < fn->nblock && fn->blocks[db].rpo >= 0) ? (uint32_t)fn->blocks[db].rpo : 0u;
    }
  }
  // 2. demanded lanes, 3. observed taint
  for (uint32_t v = 0; v < nv; v++) { demand[v] = BDD_FALSE; obs[v] = BDD_FALSE; orig[v] = UINT32_MAX; }
  B2Lane L2 = { demand, NULL, NULL, NULL, var_rpo, 0, NULL };
  B2Lane L3 = { obs, obits, taint, demand, var_rpo, 1, orig };
  if (!b2LanePass(fn, &L2) || !b2LanePass(fn, &L3) || fn->bdd.oom) {
    if (why) snprintf(why, 160, "interp_f16: lane analysis did not converge");
    rc = -1;
    goto out;
  }
  uint32_t culprit = UINT32_MAX;
  for (uint32_t i = 0; i < fn->ninst && !rc; i++) {
    const V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_INTERP || !(in->aux1 & V2_INTERP_P1_TOKEN) || in->dst >= fn->nval) continue;
    if (obits[in->dst] && obs[in->dst] != BDD_FALSE) { rc = -1; culprit = orig[in->dst]; }
  }
  if (rc) {   // name the reader whose observation reached the token
    const V2Inst *rd = (culprit != UINT32_MAX && (culprit & 0xffffffu) < fn->ninst) ? &fn->insts[culprit & 0xffffffu] : NULL;
    uint32_t rj = culprit == UINT32_MAX ? 0u : culprit >> 24;
    const Op *o = (rd && fn->c && rd->src_op < fn->c->nop) ? &fn->c->op[rd->src_op] : NULL;
    if (why) snprintf(why, 160, "interp_f16 p1 result read (%s at 0x%04x, operand %u)", o ? o->i.row->name : "internal",
                      o ? o->at * 4u : 0u, rj);
    goto out;
  }
  rc = b2ForwardP1Tokens(fn);
out:
  free(taint); free(obits); free(orig); free(demand); free(obs); free(var_rpo);
  return rc;
}

// Every token becomes what P1's register held before P1 (its operand): gpuc2 does not compute P1's f32 partial, and
// neither does gpuc1 (pixel.c: P1 writes nothing), so a later reader of that register sees its previous value in both.
// P2 itself reads the rasterizer's interpolant; the pairing was proven at build time (b2ResolveInterpF16).
static int b2ForwardP1Tokens(V2Func *fn) {
  uint32_t nv = fn->nval ? fn->nval : 1u;
  V2Val *rep = (V2Val *)malloc(nv * sizeof *rep);
  if (!rep) { fn->oom = 1; return -1; }
  for (uint32_t v = 0; v < nv; v++) rep[v] = (V2Val)v;
  for (uint32_t i = 0; i < fn->ninst; i++) {
    V2Inst *in = &fn->insts[i];
    if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_INTERP || !(in->aux1 & V2_INTERP_P1_TOKEN)) continue;
    if (in->nargs == 1u && in->dst < fn->nval) rep[in->dst] = fn->args[in->arg_off];
    in->flags |= V2_F_DEAD;
  }
  // Forward, then fold what the forwarding made trivial (P1's EXEC write PSEL(e, tok, prev) is now PSEL(e, prev, prev);
  // a join of it with prev is PHI(prev, prev)), until nothing changes: what HEAD built when P1 wrote nothing.
  for (int changed = 1, rounds = 0; changed && rounds < 64; rounds++) {
    changed = 0;
    for (uint32_t v = 0; v < fn->nval; v++) {   // a token's operand may be an earlier token (P1 twice into one VGPR)
      V2Val r = rep[v];
      for (int hops = 0; hops < 64 && r < fn->nval && rep[r] != r; hops++) r = rep[r];
      rep[v] = r;
    }
    for (uint32_t i = 0; i < fn->ninst; i++) {
      V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) continue;
      V2Val *a = fn->args + in->arg_off;
      for (uint32_t j = 0; j < in->nargs; j++) if (a[j] < fn->nval) a[j] = rep[a[j]];
      if (in->dst >= fn->nval) continue;
      V2Val same = V2_VAL_NONE;
      if (in->kind == V2_OP_PSEL && in->nargs == 3u && a[1] == a[2]) same = a[1];
      if (in->kind == V2_OP_PHI && in->nargs) {   // every operand is one value (or the PHI itself)
        same = a[0] == in->dst && in->nargs > 1u ? a[1] : a[0];
        for (uint32_t j = 0; j < in->nargs && same != V2_VAL_NONE; j++) if (a[j] != same && a[j] != in->dst) same = V2_VAL_NONE;
        if (same == in->dst) same = V2_VAL_NONE;
      }
      if (same != V2_VAL_NONE && same < fn->nval) { rep[in->dst] = same; in->flags |= V2_F_DEAD; changed = 1; }
    }
  }
  free(rep);
  // optRecomputeStageMasks may have counted a live token as an attribute read: recount from the INTERPs left.
  const C *c = fn->c;
  if (c && c->p && c->p->stage == GPU_PIXEL && c->hasPsRtMask) {
    memset(fn->attr_modes, 0, sizeof fn->attr_modes);
    memset(fn->attr_chan, 0, sizeof fn->attr_chan);
    for (uint32_t i = 0; i < fn->ninst; i++) {
      const V2Inst *in = &fn->insts[i];
      if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_INTERP) continue;
      unsigned at = in->aux0, chan = in->aux1 & 3u, mode = (in->aux1 >> 2) & 0xfu, half = (in->aux1 >> 6) & 3u;
      if (at < 32u) {
        fn->attr_modes[at] |= 1u << (mode + 8u * half);
        if (half == 0u) fn->attr_chan[at] |= (uint8_t)(1u << chan);
      }
    }
  }
  return 0;
}

// Lower a single decoded RDNA2 instruction into V2 SSA ops
static void b2LowerOp(Bld2 *b, uint32_t blk, uint32_t oi) {
  const Op *op = &b->c->op[oi];
  const Inst *inst = &op->i;
  const char *nm = inst->row->name;
  int enc = inst->row->enc;

  // 1. Trivial no-ops & waitcnt/prefetch
  if (!strcmp(nm, "s_nop") || !strcmp(nm, "v_nop") || !strcmp(nm, "s_code_end") ||
      !strcmp(nm, "s_inst_prefetch") || !strcmp(nm, "s_waitcnt_depctr") ||
      !strcmp(nm, "s_clause") || !strcmp(nm, "s_sleep") || !strcmp(nm, "s_ttracedata")) {
    return;
  }
  if (!strcmp(nm, "s_waitcnt")) {
    unsigned w = instField(inst, 0, 16);
    if (!(w & 15u) && !((w >> 14) & 3u)) {
      uint8_t live = b->c->opLiveFence ? b->c->opLiveFence[oi] : 7u;
      uint8_t need = (uint8_t)(b->fence_pending & waitCovers(b->c) & live);
      if (need) {
        uint32_t id = b2Emit(b, blk, oi, V2_OP_FENCE, V2_T_VOID, V2_F_SIDE_FX, 0u, NULL, 0u);
        if (id != UINT32_MAX) b->fn->insts[id].aux0 = need;
      }
      b->fence_pending &= (uint8_t)~waitCovers(b->c);
    }
    return;
  }
  if (!strcmp(nm, "s_waitcnt_vscnt")) {
    if (!instField(inst, 0, 16)) {
      uint8_t live = b->c->opLiveFence ? b->c->opLiveFence[oi] : 7u;
      uint8_t need = (uint8_t)(b->fence_pending & 5u & live);
      if (loadWaitsPlant == 4) need = 0u;
      if (need) {
        uint32_t id = b2Emit(b, blk, oi, V2_OP_FENCE, V2_T_VOID, V2_F_SIDE_FX, 0u, NULL, 0u);
        if (id != UINT32_MAX) b->fn->insts[id].aux0 = need;
      }
      b->fence_pending &= (uint8_t)~5u;
    }
    return;
  }
  if (!strcmp(nm, "s_waitcnt_lgkmcnt") || !strcmp(nm, "s_waitcnt_vmcnt") || !strcmp(nm, "s_waitcnt_expcnt")) {
    return;
  }

  // 2. Terminators (branches / endpgm)
  if (!strcmp(nm, "s_endpgm")) {
    b2Emit(b, blk, oi, V2_OP_END, V2_T_VOID, V2_F_SIDE_FX, 0u, NULL, 0u);
    return;
  }
  if (!strcmp(nm, "s_branch") || !strcmp(nm, "s_setpc_b64")) {
    b2Emit(b, blk, oi, V2_OP_JUMP, V2_T_VOID, 0u, 0u, NULL, 0u);
    return;
  }
  if (!strcmp(nm, "s_cbranch_scc0") || !strcmp(nm, "s_cbranch_scc1")) {
    V2Val cond = b2ReadScc(b, blk);
    uint32_t id = b2Emit(b, blk, oi, V2_OP_BRANCH, V2_T_VOID, 0u, 0u, &cond, 1u);
    if (id != UINT32_MAX) b->fn->insts[id].aux0 = (!strcmp(nm, "s_cbranch_scc0")) ? 1u : 0u;
    return;
  }
  if (!strcmp(nm, "s_cbranch_execz") || !strcmp(nm, "s_cbranch_execnz") ||
      !strcmp(nm, "s_cbranch_vccz")  || !strcmp(nm, "s_cbranch_vccnz")) {
    unsigned reg = (!strncmp(nm, "s_cbranch_exec", 14)) ? R_EXEC : R_VCC;
    int inv = (nm[strlen(nm) - 1] == 'z' && nm[strlen(nm) - 2] != 'n');
    V2Val m = b2ReadMask(b, blk, reg);
    uint32_t aid = b2Emit(b, blk, oi, V2_OP_ANY, V2_T_BOOL, V2_F_UNIFORM_OP, (uint16_t)reg, &m, 1u);
    V2Val anyv = (aid != UINT32_MAX) ? b->fn->insts[aid].dst : v2ConstBool(b->fn, blk, false);
    uint32_t bid = b2Emit(b, blk, oi, V2_OP_BRANCH, V2_T_VOID, 0u, 0u, &anyv, 1u);
    if (bid != UINT32_MAX) b->fn->insts[bid].aux0 = (uint32_t)inv;
    return;
  }
  if (!strcmp(nm, "s_swappc_b64") && b->c->p->stage == GPU_VERTEX) {
    unsigned src0 = instField(inst, 0, 8);
    if (src0 >= R_SCC || src0 == R_NULL || (src0 & 1u)) { b2Fail(b, "vfetch bad sgpr %u", src0); return; }
    const gpuProgram *p = b->c->p;
    if (p->nvfetch == 0u) return;
    int has_mem = 0;
    for (unsigned k = 0; k < p->nvfetch; k++) {
      unsigned row = p->vfetch[k].row, mask = p->vfetch[k].mask & 0xfu;
      if (!mask) continue;
      unsigned slot = (b->c->hasVfetchMap && row < 32u) ? b->c->vfetchSlot[row] : row;
      if (slot != 0xffu) { has_mem = 1; break; }
    }
    if (!has_mem) {
      for (unsigned k = 0; k < p->nvfetch; k++) {
        unsigned mask = p->vfetch[k].mask & 0xfu, vgpr = p->vfetch[k].vgpr;
        if (!mask) continue;
        for (unsigned ch = 0; ch < 4u; ch++)
          if (((mask >> ch) & 1u) && vgpr + ch < 256u)
            b2WriteV(b, blk, oi, vgpr + ch, v2ConstU32(b->fn, blk, ch == 3u ? 0x3f800000u : 0u));
      }
      return;
    }
    b->fn->uses_memory = 1;
    b->fn->uses_formats = 1;
    V2Val args[3] = { b2ReadNum(b, blk, src0), b2ReadNum(b, blk, src0 + 1u), b2ReadMask(b, blk, R_EXEC) };
    unsigned ntot = 0u;
    for (unsigned k = 0; k < p->nvfetch; k++) {
      unsigned mask = p->vfetch[k].mask & 0xfu, vgpr = p->vfetch[k].vgpr;
      for (unsigned ch = 0; ch < 4u; ch++) if (((mask >> ch) & 1u) && vgpr + ch < 256u) ntot++;
    }
    if (ntot == 0u) return;
    uint32_t vid = b2Emit(b, blk, oi, V2_OP_VFETCH, V2_T_U32, V2_F_HAS_EXEC, 0u, args, 3u);
    if (vid != UINT32_MAX) {
      b->fn->insts[vid].aux0 = ntot;
      V2Val base_v = b->fn->insts[vid].dst;
      unsigned idx = 0u;
      for (unsigned k = 0; k < p->nvfetch; k++) {
        unsigned mask = p->vfetch[k].mask & 0xfu, vgpr = p->vfetch[k].vgpr;
        for (unsigned ch = 0; ch < 4u; ch++) {
          if (!((mask >> ch) & 1u) || vgpr + ch >= 256u) continue;
          if (idx == 0u) {
            b2WriteV(b, blk, oi, vgpr + ch, base_v);
          } else {
            uint32_t pid = b2Emit(b, blk, oi, V2_OP_RESULT_PART, V2_T_U32, 0u, (uint16_t)(256u + vgpr + ch), &base_v, 1u);
            if (pid != UINT32_MAX) {
              b->fn->insts[pid].aux0 = idx;
              b2WriteV(b, blk, oi, vgpr + ch, b->fn->insts[pid].dst);
            }
          }
          idx++;
        }
      }
    }
    return;
  }
  if (enc == E_SOPP && !strcmp(nm, "s_sendmsg") && b->c->p->stage == GPU_MESH) {
    if (instField(inst, 0, 16) != 9u) { b2Fail(b, "mesh sendmsg 0x%x", instField(inst, 0, 16)); return; }
    V2Val m0 = b2ReadNum(b, blk, R_M0);
    b2Emit(b, blk, oi, V2_OP_SENDMSG, V2_T_VOID, V2_F_SIDE_FX, 0u, &m0, 1u);
    return;
  }
  if (!strcmp(nm, "s_barrier")) {
    b->fn->uses_barriers = 1;
    b->lds_pending = 0u;
    uint32_t id = b2Emit(b, blk, oi, V2_OP_BARRIER, V2_T_VOID, V2_F_SIDE_FX, 0u, NULL, 0u);
    if (id != UINT32_MAX && b->c->opBarFlags) b->fn->insts[id].aux0 = b->c->opBarFlags[oi];
    return;
  }
  if (!strcmp(nm, "s_setreg_imm32_b32") || !strcmp(nm, "s_denorm_mode") || !strcmp(nm, "s_round_mode")) {
    // Track MODE register conservatively (most shaders stay at default 0xc0)
    if (!strcmp(nm, "s_setreg_imm32_b32")) {
      unsigned hw = instField(inst, 0, 6);
      if (hw != 1u) return; // non-MODE hwreg (e.g. trap/status) ignored like gpuc1
      unsigned off = instField(inst, 6, 5), sz = instField(inst, 11, 5) + 1u;
      if (off < 8u) {
        uint32_t mask = ((1u << sz) - 1u) << off;
        uint32_t val = (inst->literal << off) & mask;
        b->mode = (b->mode & (int)~mask) | (int)(val & 0xffu);
      }
    }
    return;
  }

  // 3. Scalar moves, cselect, wqm, getpc, logical & saveexec
  if (!strcmp(nm, "s_mov_b32") || !strcmp(nm, "s_mov_b64")) {
    int wide = (nm[7] == '6');
    int lanes = (wide == b->c->wave64);
    unsigned dst = instField(inst, 16, 7), s = instField(inst, 0, 8);
    if (lanes && dst != R_NULL && !(wide && (dst & 1u)) &&
        (dst == R_EXEC || dst == R_VCC || b2IsMaskConst(s) || b2HasMask(b, blk, s))) {
      V2Val mv = b2SrcMask(b, blk, inst, s);
      b2WriteMask(b, blk, dst, mv);
      // If constant 0 or -1, retain BOTH mask and numeric views cleanly (matches gpuc1 KIND_BOTH)!
      if (b2IsMaskConst(s)) {
        uint32_t cv = (s == 193u) ? ~0u : 0u;
        b2SetSlot(b, blk, slotS(dst), v2ConstU32(b->fn, blk, cv));
        if (wide && dst + 1u < R_SCC) b2SetSlot(b, blk, slotS(dst + 1u), v2ConstU32(b->fn, blk, cv));
      }
    } else if (!wide) {
      b2WriteNum(b, blk, dst, b2Src32(b, blk, inst, s));
    } else {
      V2Val v64 = b2Src64(b, blk, inst, s);
      uint32_t lo = b2Emit(b, blk, oi, V2_OP_EXTRACT_LO, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)dst, &v64, 1u);
      uint32_t hi = b2Emit(b, blk, oi, V2_OP_EXTRACT_HI, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)(dst + 1u), &v64, 1u);
      if (lo != UINT32_MAX) b2WriteNum(b, blk, dst, b->fn->insts[lo].dst);
      if (hi != UINT32_MAX && dst + 1u < R_SCC) b2WriteNum(b, blk, dst + 1u, b->fn->insts[hi].dst);
    }
    return;
  }
  if (!strcmp(nm, "s_movk_i32")) {
    unsigned dst = instField(inst, 16, 7);
    int32_t v = (int32_t)(int16_t)instField(inst, 0, 16);
    b2WriteNum(b, blk, dst, v2ConstU32(b->fn, blk, (uint32_t)v));
    return;
  }
  if (!strcmp(nm, "s_getpc_b64")) {
    unsigned dst = instField(inst, 16, 7);
    uint64_t pc = 0xc50000000000ull + (uint64_t)(op->at + inst->words) * 4ull;
    if (!op->farGetpc) b->fn->has_getpc = 1;
    b2WriteNum(b, blk, dst, v2ConstU32(b->fn, blk, (uint32_t)pc));
    if (dst + 1u < R_SCC) b2WriteNum(b, blk, dst + 1u, v2ConstU32(b->fn, blk, (uint32_t)(pc >> 32)));
    return;
  }
  if (!strcmp(nm, "s_cselect_b32") || !strcmp(nm, "s_cselect_b64")) {
    int wide = (nm[11] == '6');
    int lanes = (wide == b->c->wave64);
    unsigned dst = instField(inst, 16, 7), sa = instField(inst, 0, 8), sb = instField(inst, 8, 8);
    V2Val scc = b2ReadScc(b, blk);
    if (lanes && dst != R_NULL && !(wide && (dst & 1u)) &&
        (dst == R_EXEC || dst == R_VCC || (b2IsMaskConst(sa) && b2IsMaskConst(sb)) ||
         b2HasMask(b, blk, sa) || b2HasMask(b, blk, sb))) {
      V2Val a[3] = { scc, b2SrcMask(b, blk, inst, sa), b2SrcMask(b, blk, inst, sb) };
      uint32_t id = b2Emit(b, blk, oi, V2_OP_SELECT, V2_T_BOOL, 0u, (uint16_t)dst, a, 3u);
      if (id != UINT32_MAX) b2WriteMask(b, blk, dst, b->fn->insts[id].dst);
      if (b2IsMaskConst(sa) && b2IsMaskConst(sb)) {
        uint32_t ca = (sa == 193u) ? ~0u : 0u, cb = (sb == 193u) ? ~0u : 0u;
        V2Val na[3] = { scc, v2ConstU32(b->fn, blk, ca), v2ConstU32(b->fn, blk, cb) };
        uint32_t nid = b2Emit(b, blk, oi, V2_OP_SELECT, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)dst, na, 3u);
        if (nid != UINT32_MAX) {
          b2SetSlot(b, blk, slotS(dst), b->fn->insts[nid].dst);
          if (wide && dst + 1u < R_SCC) b2SetSlot(b, blk, slotS(dst + 1u), b->fn->insts[nid].dst);
        }
      }
    } else if (!wide) {
      V2Val a[3] = { scc, b2Src32(b, blk, inst, sa), b2Src32(b, blk, inst, sb) };
      uint32_t id = b2Emit(b, blk, oi, V2_OP_SELECT, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)dst, a, 3u);
      if (id != UINT32_MAX) b2WriteNum(b, blk, dst, b->fn->insts[id].dst);
    } else {
      V2Val a[3] = { scc, b2Src64(b, blk, inst, sa), b2Src64(b, blk, inst, sb) };
      uint32_t id = b2Emit(b, blk, oi, V2_OP_SELECT, V2_T_U64, V2_F_UNIFORM_OP, (uint16_t)dst, a, 3u);
      if (id != UINT32_MAX) {
        V2Val r64 = b->fn->insts[id].dst;
        uint32_t lo = b2Emit(b, blk, oi, V2_OP_EXTRACT_LO, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)dst, &r64, 1u);
        uint32_t hi = b2Emit(b, blk, oi, V2_OP_EXTRACT_HI, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)(dst + 1u), &r64, 1u);
        if (lo != UINT32_MAX) b2WriteNum(b, blk, dst, b->fn->insts[lo].dst);
        if (hi != UINT32_MAX && dst + 1u < R_SCC) b2WriteNum(b, blk, dst + 1u, b->fn->insts[hi].dst);
      }
    }
    return;
  }
  if (!strcmp(nm, "s_wqm_b32") || !strcmp(nm, "s_wqm_b64")) {
    int wide = (nm[7] == '6');
    if (wide != b->c->wave64) { b2Fail(b, "mismatched s_wqm width"); return; }
    unsigned dst = instField(inst, 16, 7), sa = instField(inst, 0, 8);
    V2Val m = b2SrcMask(b, blk, inst, sa);
    uint32_t id = b2Emit(b, blk, oi, V2_OP_WQM, V2_T_BOOL, V2_F_WQM, (uint16_t)dst, &m, 1u);
    if (id != UINT32_MAX) {
      V2Val wv = b->fn->insts[id].dst;
      b2WriteMask(b, blk, dst, wv);
      uint32_t aid = b2Emit(b, blk, oi, V2_OP_ANY, V2_T_BOOL, V2_F_UNIFORM_OP, R_SCC, &wv, 1u);
      if (aid != UINT32_MAX) b2WriteScc(b, blk, b->fn->insts[aid].dst);
    }
    return;
  }
  if (!strcmp(nm, "s_not_b32") || !strcmp(nm, "s_not_b64")) {
    int wide = (nm[7] == '6');
    int lanes = (wide == b->c->wave64);
    unsigned dst = instField(inst, 16, 7), sa = instField(inst, 0, 8);
    if (lanes && (dst == R_EXEC || dst == R_VCC || b2HasMask(b, blk, sa))) {
      V2Val m = b2SrcMask(b, blk, inst, sa);
      uint32_t id = b2Emit(b, blk, oi, V2_OP_BOOL_NOT, V2_T_BOOL, 0u, (uint16_t)dst, &m, 1u);
      if (id != UINT32_MAX) {
        V2Val r = b->fn->insts[id].dst;
        b2WriteMask(b, blk, dst, r);
        uint32_t aid = b2Emit(b, blk, oi, V2_OP_ANY, V2_T_BOOL, V2_F_UNIFORM_OP, R_SCC, &r, 1u);
        if (aid != UINT32_MAX) b2WriteScc(b, blk, b->fn->insts[aid].dst);
      }
    } else if (!wide) {
      V2Val x = b2Src32(b, blk, inst, sa);
      uint32_t id = b2Emit(b, blk, oi, V2_OP_SALU, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)dst, &x, 1u);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = V2_SSUB_NOT32;
        V2Val r = b->fn->insts[id].dst;
        b2WriteNum(b, blk, dst, r);
        V2Val z = v2ConstU32(b->fn, blk, 0u);
        V2Val ca[2] = { r, z };
        uint32_t cid = b2Emit(b, blk, oi, V2_OP_CMP, V2_T_BOOL, V2_F_UNIFORM_OP, R_SCC, ca, 2u);
        if (cid != UINT32_MAX) { b->fn->insts[cid].aux0 = V2_CMP_NE; b->fn->insts[cid].aux1 = (uint32_t)'u' | (v2PackMod(0,0,0,6) << 8) | (v2PackMod(0,0,0,6) << 14); b2WriteScc(b, blk, b->fn->insts[cid].dst); }
      }
    } else {
      V2Val x = b2Src64(b, blk, inst, sa);
      uint32_t id = b2Emit(b, blk, oi, V2_OP_SALU, V2_T_U64, V2_F_UNIFORM_OP, (uint16_t)dst, &x, 1u);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = V2_SSUB_NOT64;
        V2Val r = b->fn->insts[id].dst;
        uint32_t lo = b2Emit(b, blk, oi, V2_OP_EXTRACT_LO, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)dst, &r, 1u);
        uint32_t hi = b2Emit(b, blk, oi, V2_OP_EXTRACT_HI, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)(dst + 1u), &r, 1u);
        if (lo != UINT32_MAX) b2WriteNum(b, blk, dst, b->fn->insts[lo].dst);
        if (hi != UINT32_MAX && dst + 1u < R_SCC) b2WriteNum(b, blk, dst + 1u, b->fn->insts[hi].dst);
        V2Val z = v2ConstU64(b->fn, blk, 0ull);
        V2Val ca[2] = { r, z };
        uint32_t cid = b2Emit(b, blk, oi, V2_OP_CMP, V2_T_BOOL, V2_F_UNIFORM_OP, R_SCC, ca, 2u);
        if (cid != UINT32_MAX) { b->fn->insts[cid].aux0 = V2_CMP_NE; b->fn->insts[cid].aux1 = (uint32_t)'U' | (v2PackMod(0,0,0,6) << 8) | (v2PackMod(0,0,0,6) << 14); b2WriteScc(b, blk, b->fn->insts[cid].dst); }
      }
    }
    return;
  }

  // 4. Scalar logical + saveexec / wrexec
  {
    char lop[16] = {0};
    unsigned wide = 0;
    int is_exec = 0, is_wrexec = 0;
    if (sscanf(nm, "s_%15[a-z0-9]_saveexec_b%u", lop, &wide) == 2) is_exec = 1;
    else if (sscanf(nm, "s_%15[a-z0-9]_wrexec_b%u", lop, &wide) == 2) is_exec = is_wrexec = 1;
    else if (sscanf(nm, "s_%15[a-z0-9]_b%u", lop, &wide) == 2) is_exec = 0;
    if (wide == 32u || wide == 64u) {
      static const char *const kOps[] = {"and", "or", "xor", "andn2", "orn2", "nand", "nor", "xnor", "andn1", "orn1"};
      int lk = -1;
      for (int k = 0; k < 10; k++) if (!strcmp(lop, kOps[k])) { lk = k; break; }
      if (lk >= 0 && (is_exec || lk <= 7)) {
        int w64 = (wide == 64u);
        int lanes = (w64 == b->c->wave64);
        unsigned dst = instField(inst, 16, 7);
        unsigned sa = instField(inst, 0, 8);
        unsigned sb = is_exec ? R_EXEC : instField(inst, 8, 8);
        unsigned to = is_exec ? R_EXEC : dst;
        int as_mask = lanes && (is_exec || to == R_EXEC || to == R_VCC || b2HasMask(b, blk, sa) || b2HasMask(b, blk, sb));
        if (as_mask) {
          V2Val ma = b2SrcMask(b, blk, inst, sa);
          V2Val mb = b2SrcMask(b, blk, inst, sb);
          V2Val old_exec = is_exec ? b2ReadMask(b, blk, R_EXEC) : V2_VAL_NONE;
          V2Kind bk = V2_OP_BOOL_AND;
          V2Val args[2] = { ma, mb };
          switch (lk) {
            case 0: bk = V2_OP_BOOL_AND;   break;
            case 1: bk = V2_OP_BOOL_OR;    break;
            case 2: bk = V2_OP_BOOL_XOR;   break;
            case 3: bk = V2_OP_BOOL_ANDN2; break;
            case 4: bk = V2_OP_BOOL_ORN2;  break;
            case 5: bk = V2_OP_BOOL_NAND;  break;
            case 6: bk = V2_OP_BOOL_NOR;   break;
            case 7: bk = V2_OP_BOOL_XNOR;  break;
            case 8: bk = V2_OP_BOOL_ANDN2; args[0] = mb; args[1] = ma; break; // ~a & b = b & ~a
            case 9: bk = V2_OP_BOOL_ORN2;  args[0] = mb; args[1] = ma; break; // ~a | b = b | ~a
          }
          uint32_t id = b2Emit(b, blk, oi, bk, V2_T_BOOL, 0u, (uint16_t)to, args, 2u);
          if (id != UINT32_MAX) {
            V2Val res = b->fn->insts[id].dst;
            if (is_exec && !is_wrexec) b2WriteMask(b, blk, dst, old_exec);
            b2WriteMask(b, blk, to, res);
            if (is_wrexec) b2WriteMask(b, blk, dst, res);
            uint32_t aid = b2Emit(b, blk, oi, V2_OP_ANY, V2_T_BOOL, V2_F_UNIFORM_OP, R_SCC, &res, 1u);
            if (aid != UINT32_MAX) b2WriteScc(b, blk, b->fn->insts[aid].dst);
          }
        } else if (!w64 && !is_exec && lk <= 7) {
          V2Val args[2] = { b2Src32(b, blk, inst, sa), b2Src32(b, blk, inst, sb) };
          uint32_t id = b2Emit(b, blk, oi, V2_OP_SALU, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)to, args, 2u);
          if (id != UINT32_MAX) {
            b->fn->insts[id].aux0 = V2_SSUB_AND32 + (uint32_t)lk;
            V2Val res = b->fn->insts[id].dst;
            b2WriteNum(b, blk, to, res);
            V2Val z = v2ConstU32(b->fn, blk, 0u);
            V2Val ca[2] = { res, z };
            uint32_t cid = b2Emit(b, blk, oi, V2_OP_CMP, V2_T_BOOL, V2_F_UNIFORM_OP, R_SCC, ca, 2u);
            if (cid != UINT32_MAX) { b->fn->insts[cid].aux0 = V2_CMP_NE; b->fn->insts[cid].aux1 = (uint32_t)'u' | (v2PackMod(0,0,0,6) << 8) | (v2PackMod(0,0,0,6) << 14); b2WriteScc(b, blk, b->fn->insts[cid].dst); }
          }
        } else if (w64 && !is_exec && lk <= 7) {
          V2Val args[2] = { b2Src64(b, blk, inst, sa), b2Src64(b, blk, inst, sb) };
          uint32_t id = b2Emit(b, blk, oi, V2_OP_SALU, V2_T_U64, V2_F_UNIFORM_OP, (uint16_t)to, args, 2u);
          if (id != UINT32_MAX) {
            b->fn->insts[id].aux0 = V2_SSUB_AND64 + (uint32_t)lk;
            V2Val res = b->fn->insts[id].dst;
            uint32_t lo = b2Emit(b, blk, oi, V2_OP_EXTRACT_LO, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)to, &res, 1u);
            uint32_t hi = b2Emit(b, blk, oi, V2_OP_EXTRACT_HI, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)(to + 1u), &res, 1u);
            if (lo != UINT32_MAX) b2WriteNum(b, blk, to, b->fn->insts[lo].dst);
            if (hi != UINT32_MAX && to + 1u < R_SCC) b2WriteNum(b, blk, to + 1u, b->fn->insts[hi].dst);
            V2Val z = v2ConstU64(b->fn, blk, 0ull);
            V2Val ca[2] = { res, z };
            uint32_t cid = b2Emit(b, blk, oi, V2_OP_CMP, V2_T_BOOL, V2_F_UNIFORM_OP, R_SCC, ca, 2u);
            if (cid != UINT32_MAX) { b->fn->insts[cid].aux0 = V2_CMP_NE; b->fn->insts[cid].aux1 = (uint32_t)'U' | (v2PackMod(0,0,0,6) << 8) | (v2PackMod(0,0,0,6) << 14); b2WriteScc(b, blk, b->fn->insts[cid].dst); }
          }
        } else {
          b2Fail(b, "scalar logical %s (unsupported)", nm);
        }
        return;
      }
    }
  }

  // 5. Shared scalar.inc table ops (66 scalar ops!)
  {
    int srow = v2FindScalarRow(nm);
    if (srow >= 0) {
      const V2ScalarRow *sr = &v2ScalarRows[srow];
      int sopk = (enc == E_SOPK);
      int uses_d = (sr->expr && strstr(sr->expr, "d ") == sr->expr);
      int wide_out = (sr->type[0] == 'U' || sr->type[0] == 'L');
      unsigned dst = instField(inst, 16, 7);
      unsigned n = (unsigned)strlen(sr->type) - 1u;
      unsigned code[2] = { sopk ? dst : instField(inst, 0, 8), (enc == E_SOP2 || enc == E_SOPC) ? instField(inst, 8, 8) : 0u };
      V2Val args[4];
      uint8_t nargs = 0;
      for (unsigned k = 0; k < n; k++) {
        char ty = sr->type[1 + k];
        if (sopk && k == 1u) {
          int32_t iv = (int32_t)(int16_t)instField(inst, 0, 16);
          if (ty == 'u') iv &= 0xffff;
          args[nargs++] = v2ConstU32(b->fn, blk, (uint32_t)iv);
        } else if (ty == 'U' || ty == 'L') {
          args[nargs++] = b2Src64(b, blk, inst, code[k]);
        } else {
          args[nargs++] = b2Src32(b, blk, inst, code[k]);
        }
      }
      if (uses_d && !sopk) args[nargs++] = b2ReadNum(b, blk, dst);
      if (sr->expr && strstr(sr->expr, "scc")) args[nargs++] = b2ReadScc(b, blk);
      if (!sr->expr && sr->scc) {
        // Pure scalar compare -> V2_OP_SALU returning V2_T_BOOL into SCC
        uint32_t id = b2Emit(b, blk, oi, V2_OP_SALU, V2_T_BOOL, V2_F_UNIFORM_OP, R_SCC, args, nargs);
        if (id != UINT32_MAX) { b->fn->insts[id].aux0 = (uint32_t)srow; b2WriteScc(b, blk, b->fn->insts[id].dst); }
      } else {
        V2Type rt = wide_out ? V2_T_U64 : V2_T_U32;
        uint32_t id = b2Emit(b, blk, oi, V2_OP_SALU, rt, V2_F_UNIFORM_OP, (uint16_t)dst, args, nargs);
        if (id != UINT32_MAX) {
          b->fn->insts[id].aux0 = (uint32_t)srow;
          V2Val r = b->fn->insts[id].dst;
          if (wide_out) {
            uint32_t lo = b2Emit(b, blk, oi, V2_OP_EXTRACT_LO, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)dst, &r, 1u);
            uint32_t hi = b2Emit(b, blk, oi, V2_OP_EXTRACT_HI, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)(dst + 1u), &r, 1u);
            if (lo != UINT32_MAX) b2WriteNum(b, blk, dst, b->fn->insts[lo].dst);
            if (hi != UINT32_MAX && dst + 1u < R_SCC) b2WriteNum(b, blk, dst + 1u, b->fn->insts[hi].dst);
          } else {
            b2WriteNum(b, blk, dst, r);
          }
          if (sr->scc) {
            // Companion SCC def from SALU result (aux1=1 marks SCC extraction)
            V2Val sargs[4];
            uint8_t sn = nargs;
            for (uint8_t k = 0; k < nargs; k++) sargs[k] = args[k];
            sargs[sn++] = r;
            uint32_t sid = b2Emit(b, blk, oi, V2_OP_SALU, V2_T_BOOL, V2_F_UNIFORM_OP, R_SCC, sargs, sn);
            if (sid != UINT32_MAX) {
              b->fn->insts[sid].aux0 = (uint32_t)srow;
              b->fn->insts[sid].aux1 = 1u; // emit sr->scc
              b2WriteScc(b, blk, b->fn->insts[sid].dst);
            }
          }
        }
      }
      return;
    }
  }

  // 6. SMEM loads (s_load_dword* and s_buffer_load_dword*)
  if (enc == E_SMEM) {
    int is_buf = !strncmp(nm, "s_buffer_load_dword", 19);
    int is_plain = !strncmp(nm, "s_load_dword", 12);
    if (!is_buf && !is_plain) { b2Fail(b, "unsupported SMEM %s", nm); return; }
    const char *xp = strrchr(nm, 'x');
    unsigned cnt = xp ? (unsigned)atoi(xp + 1) : 1u;
    unsigned base = instField(inst, 0, 6) * 2u;
    unsigned dst = instField(inst, 6, 7);
    unsigned so = instField(inst, 57, 7);
    int32_t off = (int32_t)(instField(inst, 32, 21) << 11) >> 11;
    int coh = (instField(inst, 16, 1) || instField(inst, 14, 1)) ? 1 : 0;
    b->fn->uses_memory = 1;
    V2Val args[5];
    uint8_t nargs = 0;
    if (is_buf) {
      for (unsigned k = 0; k < 4u; k++) args[nargs++] = b2ReadNum(b, blk, base + k);
    } else {
      args[nargs++] = b2ReadNum(b, blk, base);
      args[nargs++] = b2ReadNum(b, blk, base + 1u);
    }
    args[nargs++] = (so == R_NULL) ? v2ConstU32(b->fn, blk, 0u) : b2Src32(b, blk, inst, so);
    uint16_t fl = V2_F_UNIFORM_OP | (coh ? V2_F_COHERENT : 0u);
    if (coh && b->c->shared) b->fence_pending |= 2u;
    uint32_t id = b2Emit(b, blk, oi, V2_OP_SMEM_LOAD, V2_T_U32, fl, (uint16_t)dst, args, nargs);
    if (id != UINT32_MAX) {
      b->fn->insts[id].aux0 = cnt | (is_buf ? 0x100u : 0u);
      b->fn->insts[id].aux1 = (so == R_NULL) ? 1u : 0u; // 1 = static offset only
      b->fn->insts[id].imm64 = (uint64_t)(int64_t)off;
      V2Val base_val = b->fn->insts[id].dst;
      b2WriteNum(b, blk, dst, base_val);
      for (unsigned k = 1u; k < cnt; k++) {
        uint32_t pid = b2Emit(b, blk, oi, V2_OP_RESULT_PART, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)(dst + k), &base_val, 1u);
        if (pid != UINT32_MAX) {
          b->fn->insts[pid].aux0 = k;
          b2WriteNum(b, blk, dst + k, b->fn->insts[pid].dst);
        }
      }
    }
    return;
  }

  // 7. Cross-lane ops (v_readfirstlane / v_readlane / v_writelane / v_mbcnt / v_permlane)
  if (!strcmp(nm, "v_readfirstlane_b32")) {
    unsigned dst = instField(inst, 17, 7), src0 = instField(inst, 0, 9);
    V2Val args[2] = { b2Src32(b, blk, inst, src0), b2ReadMask(b, blk, R_EXEC) };
    uint32_t id = b2Emit(b, blk, oi, V2_OP_READFIRSTLANE, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)dst, args, 2u);
    if (id != UINT32_MAX) b2WriteNum(b, blk, dst, b->fn->insts[id].dst);
    return;
  }
  if (!strcmp(nm, "v_readlane_b32")) {
    unsigned dst = instField(inst, 0, 8), src0 = instField(inst, 32, 9), src1 = instField(inst, 41, 9);
    uint32_t clane = 0u;
    if (src0 >= 256u && b->c->laneOnly[src0 - 256u] && !b->c->usesV[src0 - 256u] && b2ConstLane(inst, src1, &clane)) {
      uint32_t sp = b2FindSpillSlot(b, src0 - 256u, clane & (b->c->wave64 ? 63u : 31u));
      if (sp != UINT32_MAX) {
        b2WriteNum(b, blk, dst, b2ReadSlot(b, blk, sp));
        return;
      }
    }
    if ((b->c->p->stage == GPU_PIXEL || b->c->p->stage == GPU_VERTEX) && b->red_val != V2_VAL_NONE &&
        src0 == 256u + b->red_reg && (src1 == 128u || src1 == 160u) &&
        oi >= b->red_from + 6u && oi < b->red_from + 10u) {
      b2WriteNum(b, blk, dst, b->red_val);
      return;
    }
    if (b->c->p->stage == GPU_VERTEX && src0 >= 256u) { b2Fail(b, "unmatched vertex readlane"); return; }
    if (b->c->p->stage == GPU_PIXEL && src0 >= 256u) b->fn->pixel_simd = 1;
    V2Val args[2] = { b2Src32(b, blk, inst, src0), b2Src32(b, blk, inst, src1) };
    uint32_t id = b2Emit(b, blk, oi, V2_OP_READLANE, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)dst, args, 2u);
    if (id != UINT32_MAX) b2WriteNum(b, blk, dst, b->fn->insts[id].dst);
    return;
  }
  if (!strcmp(nm, "v_writelane_b32")) {
    unsigned dst = instField(inst, 0, 8), src0 = instField(inst, 32, 9), src1 = instField(inst, 41, 9);
    uint32_t clane = 0u;
    if (b->c->laneOnly[dst] && !b->c->usesV[dst] && b2ConstLane(inst, src1, &clane)) {
      uint32_t sp = b2FindSpillSlot(b, dst, clane & (b->c->wave64 ? 63u : 31u));
      if (sp != UINT32_MAX) {
        b2SetSlot(b, blk, sp, b2Src32(b, blk, inst, src0));
        return;
      }
    }
    if (b->c->p->stage == GPU_VERTEX) { b2Fail(b, "unmatched vertex writelane"); return; }
    if (b->c->p->stage == GPU_PIXEL) b->fn->pixel_simd = 1;
    V2Val args[3] = { b2Src32(b, blk, inst, src0), b2Src32(b, blk, inst, src1), b2ReadV(b, blk, dst) };
    uint32_t id = b2Emit(b, blk, oi, V2_OP_WRITELANE, V2_T_U32, 0u, (uint16_t)(256u + dst), args, 3u);
    if (id != UINT32_MAX) {
      b->v_written[dst >> 6] |= 1ull << (dst & 63u);
      b2SetSlot(b, blk, slotV(dst), b->fn->insts[id].dst); // v_writelane ignores EXEC!
    }
    return;
  }
  if (!strcmp(nm, "v_mbcnt_lo_u32_b32") || !strcmp(nm, "v_mbcnt_hi_u32_b32")) {
    int hi = (nm[8] == 'h');
    unsigned dst = instField(inst, 0, 8), src0 = instField(inst, 32, 9), src1 = instField(inst, 41, 9);
    V2Val args[2] = { b2Src32(b, blk, inst, src0), b2Src32(b, blk, inst, src1) };
    uint32_t id = b2Emit(b, blk, oi, V2_OP_MBCNT, V2_T_U32, 0u, (uint16_t)(256u + dst), args, 2u);
    if (id != UINT32_MAX) {
      b->fn->insts[id].aux0 = (hi ? 1u : 0u) | ((src0 == 193u) ? 2u : 0u);
      b2WriteV(b, blk, oi, dst, b->fn->insts[id].dst);
    }
    return;
  }
  if (!strcmp(nm, "v_permlane16_b32") || !strcmp(nm, "v_permlanex16_b32")) {
    if (b->c->p->stage == GPU_VERTEX) { b2Fail(b, "unmatched vertex permlane"); return; }
    if (instField(inst, 8, 3) || instField(inst, 61, 3) || instField(inst, 59, 2)) { b2Fail(b, "permlane mods"); return; }
    int is_x = (nm[10] == 'x');
    unsigned dst = instField(inst, 0, 8), src0 = instField(inst, 32, 9), src1 = instField(inst, 41, 9), src2 = instField(inst, 50, 9);
    unsigned fi = instField(inst, 11, 1), bc = instField(inst, 12, 1);
    if (b->c->p->stage == GPU_PIXEL) b->fn->pixel_simd = 1;
    V2Val args[5] = {
      b2Src32(b, blk, inst, src0), b2Src32(b, blk, inst, src1), b2Src32(b, blk, inst, src2),
      b2ReadMask(b, blk, R_EXEC), b2ReadV(b, blk, dst)
    };
    uint32_t id = b2Emit(b, blk, oi, V2_OP_PERMLANE, V2_T_U32, 0u, (uint16_t)(256u + dst), args, 5u);
    if (id != UINT32_MAX) {
      b->fn->insts[id].aux0 = (is_x ? 1u : 0u) | (fi ? 2u : 0u) | (bc ? 4u : 0u);
      b2WriteV(b, blk, oi, dst, b->fn->insts[id].dst);
    }
    return;
  }

  // 8. Pixel interpolation & exports (including v_interp_p1ll_f16 / v_interp_p2_f16)
  if (!strcmp(nm, "v_interp_p1ll_f16") || !strcmp(nm, "v_interp_p2_f16")) {
    int p1 = !strcmp(nm, "v_interp_p1ll_f16");
    unsigned dst = instField(inst, 0, 8), s = instField(inst, 32, 9), v = instField(inst, 41, 9), v2 = instField(inst, 50, 9);
    unsigned a = s & 63u, chan = (s >> 6) & 3u, half = 1u + (s >> 8);
    if (instField(inst, 8, 3) || instField(inst, 61, 3) || instField(inst, 59, 2) || instField(inst, 15, 1) || v < 256u) {
      b2Fail(b, "interp_f16 mods"); return;
    }
    if (a >= b->c->p->nattr) { b2Fail(b, "interp_f16 bary/attr"); return; }
    // The barycentric mode and the pairing are settled after sealing (b2ResolveInterpF16): here a loop header's phis
    // may still be incomplete. Never assume v0 / v1 hold the barycentrics by register number.
    V2Val bary = b2ReadV(b, blk, v - 256u), ex = b2ReadMask(b, blk, R_EXEC);
    uint32_t key = b2InterpKey(a, chan, 0, (int)half);
    if (p1) {
      V2Val prev = b2ReadV(b, blk, dst);   // the token's one operand: what the register held (gpuc2FinalizeInterpF16)
      uint32_t tid = b2Emit(b, blk, oi, V2_OP_INTERP, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst), &prev, 1u);
      if (tid == UINT32_MAX) return;
      b->fn->insts[tid].aux0 = a;
      b->fn->insts[tid].aux1 = chan | (half << 6) | V2_INTERP_P1_TOKEN;
      V2Val tok = b->fn->insts[tid].dst;
      b2WriteV(b, blk, oi, dst, tok);
      if (b->n_p1 >= b->cap_p1) {
        uint32_t nc = b->cap_p1 ? b->cap_p1 * 2u : 32u;
        void *np = realloc(b->p1s, (size_t)nc * sizeof *b->p1s);
        if (!np) { b->fn->oom = 1; return; }
        b->p1s = np; b->cap_p1 = nc;
      }
      b->p1s[b->n_p1++] = (typeof(b->p1s[0])){ .tok = tok, .bary = bary, .exec = ex, .key = key };
      b->p1_key[dst] = b->n_p1;
      return;
    }
    if (v2 < 256u || !b->p1_key[v2 - 256u] || b->p1s[b->p1_key[v2 - 256u] - 1u].key != key) { b2Fail(b, "interp_f16 p2 mismatch"); return; }
    int rnd = b->mode & 12;
    if (rnd && rnd != 12) { b2Fail(b, "interp_f16 rounding"); return; }
    V2Val src2 = b2ReadV(b, blk, v2 - 256u);   // checked against P1's token after sealing; not an operand
    V2Val old_dst = b2ReadV(b, blk, dst);
    uint32_t id = b2Emit(b, blk, oi, V2_OP_INTERP, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst), &old_dst, 1u);
    if (id != UINT32_MAX) {
      b->fn->insts[id].aux0 = a;
      b->fn->insts[id].aux1 = chan | (half << 6) | (instField(inst, 14, 1) << 8) | ((rnd == 12 ? 1u : 0u) << 9);  // mode: later
      b2WriteV(b, blk, oi, dst, b->fn->insts[id].dst);
      if (b->n_p2 >= b->cap_p2) {
        uint32_t nc = b->cap_p2 ? b->cap_p2 * 2u : 32u;
        void *np = realloc(b->p2s, (size_t)nc * sizeof *b->p2s);
        if (!np) { b->fn->oom = 1; return; }
        b->p2s = np; b->cap_p2 = nc;
      }
      b->p2s[b->n_p2++] = (typeof(b->p2s[0])){ .inst = id, .p1 = b->p1_key[v2 - 256u] - 1u, .bary = bary, .exec = ex, .src2 = src2 };
    }
    return;
  }
  if (enc == E_VINTRP) {
    unsigned src = instField(inst, 0, 8), chan = instField(inst, 8, 2), a = instField(inst, 10, 6), dst = instField(inst, 18, 8);
    if (!strcmp(nm, "v_interp_mov_f32")) {
      if (src != 2u || a >= b->c->p->nattr || !b->c->p->attr[a].flat) { b2Fail(b, "interp_mov"); return; }
      b->fn->attr_modes[a] |= 1u << 7; // FLAT
      b->fn->attr_chan[a]  |= (uint8_t)(1u << chan);
      uint32_t id = b2Emit(b, blk, oi, V2_OP_INTERP, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst), NULL, 0u);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = a;
        b->fn->insts[id].aux1 = chan | (7u << 2);
        b2WriteV(b, blk, oi, dst, b->fn->insts[id].dst);
      }
      return;
    }
    int p2 = !strcmp(nm, "v_interp_p2_f32");
    if (a >= b->c->p->nattr || b->c->p->attr[a].flat) { b2Fail(b, "interp attr"); return; }
    V2Val ex = b2ReadMask(b, blk, R_EXEC);
    V2Val args[2] = { b2ReadV(b, blk, src), V2_VAL_NONE };
    int mode = b2BaryOf(b, args[0], ex, (unsigned)p2, 64);
    unsigned n = p2 ? 2 : 1;
    if (p2) {
      args[1] = b2ReadV(b, blk, dst);
      V2Val v = args[1];
      if (v < b->fn->nval) {
        const V2Inst *i = &b->fn->insts[b->fn->def_inst[v]];
        const V2Val *av = b->fn->args + i->arg_off;
        if (i->kind == V2_OP_PSEL && b2Resolve(b, av[0]) == ex)
          i = &b->fn->insts[b->fn->def_inst[b2Resolve(b, av[1])]];
        // Only erase the dependence on P1 when this exact definition
        // and both barycentric components form a native pair.
        if (mode >= 0 && i->kind == V2_OP_INTERP && i->nargs == 1 && i->aux0 == a &&
            i->aux1 == chan + ((unsigned)mode << 2) &&
            b2BaryOf(b, b->fn->args[i->arg_off], ex, 0, 64) == mode) n = 0;
      }
    }
    if (mode < 0 || (p2 && n)) mode = b->c->p->attr[a].linear ? 5 : 1;
    b->fn->attr_modes[a] |= 1u << (unsigned)mode;
    b->fn->attr_chan[a] |= (uint8_t)(1u << chan);
    uint32_t id = b2Emit(b, blk, oi, V2_OP_INTERP, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst), args, n);
    if (id != UINT32_MAX) {
      b->fn->insts[id].aux0 = a;
      b->fn->insts[id].aux1 = chan | ((unsigned)mode << 2);
      b2WriteV(b, blk, oi, dst, b->fn->insts[id].dst);
      if (n && b2PairsLate(b->c)) {
        if (b->n_f32 >= b->cap_f32) {
          uint32_t nc = b->cap_f32 ? b->cap_f32 * 2u : 64u;
          void *np = realloc(b->f32s, (size_t)nc * sizeof *b->f32s);
          if (!np) { b->fn->oom = 1; return; }
          b->f32s = np; b->cap_f32 = nc;
        }
        b->f32s[b->n_f32++] = (typeof(b->f32s[0])){ .inst = id, .exec = ex };
      }
    }
    return;
  }
  if (enc == E_EXP) {
    unsigned en = instField(inst, 0, 4), tgt = instField(inst, 4, 6), compr = instField(inst, 10, 1), vm = instField(inst, 12, 1);
    if (b->c->p->stage == GPU_PIXEL) {
      V2Val args[5];
      for (unsigned k = 0; k < 4u; k++) args[k] = b2ReadV(b, blk, instField(inst, 32 + 8 * k, 8));
      args[4] = b2ReadMask(b, blk, R_EXEC);
      if (tgt < 8u) b->fn->exported_mask |= 1u << tgt;
      else if (tgt == 8u) {
        if (en & 1u) b->fn->depth_out = 1;
        if (en & 2u) b->fn->stencil_out = 1;
        if (en & 4u) b->fn->coverage_out = 1;
      }
      uint32_t id = b2Emit(b, blk, oi, V2_OP_EXPORT, V2_T_VOID, V2_F_SIDE_FX | V2_F_HAS_EXEC, 0u, args, 5u);
      if (id != UINT32_MAX) b->fn->insts[id].aux0 = tgt | (en << 8) | (compr << 12) | (vm << 13);
      if (vm) {
        V2Val ex = b2ReadMask(b, blk, R_EXEC);
        b2Emit(b, blk, oi, V2_OP_KILL, V2_T_VOID, V2_F_SIDE_FX | V2_F_HAS_EXEC, 0u, &ex, 1u);
      }
      return;
    }
    if (b->c->p->stage == GPU_VERTEX || b->c->p->stage == GPU_MESH) {
      if (compr) { b2Fail(b, "vs/ms exp compr"); return; }
      if (tgt == 20u && b->c->p->stage == GPU_VERTEX) return;
      if (tgt == 20u && b->c->p->stage == GPU_MESH && !(en & 1u)) { b2Fail(b, "mesh prim no en"); return; }
      if (tgt >= 32u) {
        unsigned p = tgt - 32u;
        if (p >= b->c->p->nattr) return;
        b->fn->exported_mask |= 1u << p;
      } else if (tgt != 12u && !(tgt >= 13u && tgt <= 15u) && tgt != 20u) {
        b2Fail(b, "vs/ms exp tgt %u", tgt); return;
      }
      V2Val args[5];
      for (unsigned k = 0; k < 4u; k++) args[k] = b2ReadV(b, blk, instField(inst, 32 + 8 * k, 8));
      args[4] = b2ReadMask(b, blk, R_EXEC);
      uint32_t id = b2Emit(b, blk, oi, V2_OP_EXPORT, V2_T_VOID, V2_F_SIDE_FX | V2_F_HAS_EXEC, 0u, args, 5u);
      if (id != UINT32_MAX) b->fn->insts[id].aux0 = tgt | (en << 8);
      return;
    }
    b2Fail(b, "unsupported stage exp");
    return;
  }

  // 9. Vector comparisons (v_cmp_* / v_cmpx_*, including DPP8/16 & u64/i64!)
  if (!strncmp(nm, "v_cmp_", 6) || !strncmp(nm, "v_cmpx_", 7)) {
    int is_x = (nm[5] == 'x');
    const char *rest = nm + (is_x ? 7 : 6);
    char kind[12] = {0};
    if (sscanf(rest, "%11[a-z]_%*s", kind) != 1) { b2Fail(b, "bad cmp %s", nm); return; }
    const char *ty = strrchr(rest, '_') + 1;
    char tcode = !strcmp(ty, "f32") ? 'f' : !strcmp(ty, "f16") ? 'h' : !strcmp(ty, "i32") ? 'i'
               : !strcmp(ty, "u32") ? 'u' : !strcmp(ty, "u16") ? 'w' : !strcmp(ty, "i16") ? 's'
               : !strcmp(ty, "u64") ? 'U' : !strcmp(ty, "i64") ? 'L' : 0;
    if (!tcode) { b2Fail(b, "cmp type %s", ty); return; }
    static const char *const kCmp[] = {"f","lt","eq","le","gt","ge","lg","o","u","nge","nlg","ngt","nle","neq","nlt","ne","tru","class"};
    int ck = -1;
    for (int k = 0; k < 18; k++) if (!strcmp(kind, kCmp[k])) { ck = k; break; }
    if (ck < 0 && !strcmp(kind, "t")) ck = V2_CMP_TRU;
    if (ck < 0) { b2Fail(b, "cmp kind %s", kind); return; }
    unsigned c0, c1, to = R_VCC;
    uint32_t mods = v2PackMod(0,0,0,6) | (v2PackMod(0,0,0,6) << 6);
    if (enc == E_VOP3) {
      to = instField(inst, 0, 8);
      c0 = instField(inst, 32, 9);
      c1 = instField(inst, 41, 9);
      unsigned neg = instField(inst, 61, 3), abs_ = instField(inst, 8, 3), opsel = instField(inst, 11, 4);
      int sel0 = ((tcode=='h'||tcode=='w'||tcode=='s') && (opsel & 1u)) ? 5 : 6;
      int sel1 = ((tcode=='h'||tcode=='w'||tcode=='s') && (opsel & 2u)) ? 5 : 6;
      mods = v2PackMod(neg&1, abs_&1, 0, sel0) | (v2PackMod((neg>>1)&1, (abs_>>1)&1, 0, sel1) << 6);
    } else {
      c0 = instField(inst, 0, 9);
      c1 = 256u + instField(inst, 9, 8);
      if (inst->form == FORM_SDWA) {
        uint32_t w = inst->word[1];
        c0 = (w & 255u) | ((w >> 23 & 1u) ? 0u : 256u);
        if (w >> 31) c1 &= 255u;
        if (w >> 15 & 1u) to = (w >> 8) & 127u;
        mods = v2PackMod((w>>20)&1, (w>>21)&1, (w>>19)&1, (w>>16)&7)
             | (v2PackMod((w>>28)&1, (w>>29)&1, (w>>27)&1, (w>>24)&7) << 6);
      } else if (inst->form == FORM_DPP16) {
        uint32_t w = inst->word[1];
        mods = v2PackMod((w>>20)&1, (w>>21)&1, 0, 6) | (v2PackMod((w>>22)&1, (w>>23)&1, 0, 6) << 6);
      }
    }
    if (is_x) to = R_EXEC;
    V2Val args[2];
    if (tcode == 'U' || tcode == 'L') {
      if (inst->form == FORM_DPP8 || inst->form == FORM_DPP16) { b2Fail(b, "64-bit cmp DPP"); return; }
      args[0] = b2Src64(b, blk, inst, c0);
      args[1] = b2Src64(b, blk, inst, c1);
    } else {
      if (inst->form == FORM_DPP8 || inst->form == FORM_DPP16) {
        V2Val dpp_valid = V2_VAL_NONE;
        if (!b2EmitDpp(b, blk, oi, inst, 1, &args[0], &dpp_valid)) return;
      } else {
        args[0] = (tcode == 'h' && ck != V2_CMP_CLASS) ? b2Src32H(b, blk, inst, c0) : b2Src32(b, blk, inst, c0);
      }
      args[1] = (tcode == 'h' && ck != V2_CMP_CLASS) ? b2Src32H(b, blk, inst, c1) : b2Src32(b, blk, inst, c1);
    }
    uint32_t cid = b2Emit(b, blk, oi, V2_OP_CMP, V2_T_BOOL, V2_F_PURE_ALU, (uint16_t)to, args, 2u);
    if (cid != UINT32_MAX) {
      b->fn->insts[cid].aux0 = (uint32_t)ck;
      b->fn->insts[cid].aux1 = (uint32_t)(uint8_t)tcode | (mods << 8);
      V2Val cmpv = b->fn->insts[cid].dst;
      V2Val exec = b2ReadMask(b, blk, R_EXEC);
      V2Val aa[2] = { exec, cmpv };
      uint32_t aid = b2Emit(b, blk, oi, V2_OP_BOOL_AND, V2_T_BOOL, 0u, (uint16_t)to, aa, 2u);
      if (aid != UINT32_MAX) b2WriteMask(b, blk, to, b->fn->insts[aid].dst);
    }
    return;
  }

  // 10. VOP3P (v_fma_mix* + v_pk_*_f16/u16/i16/b16), carry add/sub, v_mad_u64_u32, v_swap_b32
  if (enc == E_VOP3P && !strncmp(nm, "v_fma_mix", 9)) {
    unsigned dst = instField(inst, 0, 8), sel = instField(inst, 11, 3), selHi = instField(inst, 59, 2) | (instField(inst, 14, 1) << 2);
    unsigned neg = instField(inst, 61, 3), negHi = instField(inst, 8, 3), clamp = instField(inst, 15, 1);
    unsigned c[3] = { instField(inst, 32, 9), instField(inst, 41, 9), instField(inst, 50, 9) };
    int is_lo = !strcmp(nm, "v_fma_mixlo_f16"), is_hi = !strcmp(nm, "v_fma_mixhi_f16");
    V2Val args[4];
    for (int k = 0; k < 3; k++)
      args[k] = ((selHi >> k) & 1u) ? b2Src32H(b, blk, inst, c[k]) : b2Src32(b, blk, inst, c[k]);
    uint8_t nargs = 3u;
    if (is_lo || is_hi) args[nargs++] = b2ReadV(b, blk, dst);
    int rtz = (((b->mode & 12) == 12) || b->c->compatRtz) ? 1 : 0;
    uint16_t fl = V2_F_PURE_ALU | (clamp ? V2_F_CLAMP : 0u);
    uint32_t id = b2Emit(b, blk, oi, V2_OP_VALU, V2_T_U32, fl, (uint16_t)(256u + dst), args, nargs);
    if (id != UINT32_MAX) {
      b->fn->insts[id].aux0 = is_lo ? V2_VSUB_FMA_MIXLO_F16 : is_hi ? V2_VSUB_FMA_MIXHI_F16 : V2_VSUB_FMA_MIX_F32;
      b->fn->insts[id].aux1 = sel | (selHi << 3) | (neg << 6) | (negHi << 9) | ((unsigned)rtz << 12);
      b2WriteV(b, blk, oi, dst, b->fn->insts[id].dst);
    }
    return;
  }
  if (enc == E_VOP3P) {
    int pk = v2FindPkRow(nm);
    if (pk >= 0) {
      const V2PkRow *pr = &v2PkRows[pk];
      unsigned dst = instField(inst, 0, 8), sel = instField(inst, 11, 3), selHi = instField(inst, 59, 2) | (instField(inst, 14, 1) << 2);
      unsigned neg = instField(inst, 61, 3), negHi = instField(inst, 8, 3), clamp = instField(inst, 15, 1);
      unsigned c[3] = { instField(inst, 32, 9), instField(inst, 41, 9), instField(inst, 50, 9) };
      int is_fl = (pr->ty[0] == 'h');
      int rtz = (is_fl && (b->mode & 12) == 12) ? 1 : 0;
      V2Val args[3];
      for (int k = 0; k < pr->n; k++) {
        args[k] = is_fl ? b2Src32H(b, blk, inst, c[k]) : b2Src32(b, blk, inst, c[k]);
      }
      uint16_t fl = V2_F_PURE_ALU | (clamp ? V2_F_CLAMP : 0u);
      uint32_t id = b2Emit(b, blk, oi, V2_OP_VALU, V2_T_U32, fl, (uint16_t)(256u + dst), args, (uint8_t)pr->n);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = V2_VSUB_PK_BASE + (uint32_t)pk;
        b->fn->insts[id].aux1 = sel | (selHi << 3) | (neg << 6) | (negHi << 9) | ((unsigned)rtz << 12);
        b2WriteV(b, blk, oi, dst, b->fn->insts[id].dst);
      }
      return;
    }
  }
  // v_movrels_b32 / v_movreld_b32 / v_movrelsd_b32 / v_movrelsd_2_b32 (indirect VGPR indexing via M0)
  if (!strcmp(nm, "v_movreld_b32") || !strcmp(nm, "v_movrels_b32") ||
      !strcmp(nm, "v_movrelsd_b32") || !strcmp(nm, "v_movrelsd_2_b32")) {
    if (inst->form) { b2Fail(b, "movrel form"); return; }
    int kind = !strcmp(nm, "v_movreld_b32") ? 1 : !strcmp(nm, "v_movrels_b32") ? 2
             : !strcmp(nm, "v_movrelsd_b32") ? 3 : 4;
    unsigned dst = (enc == E_VOP3) ? instField(inst, 0, 8) : instField(inst, 17, 8);
    unsigned s0  = (enc == E_VOP3) ? instField(inst, 32, 9) : instField(inst, 0, 9);
    unsigned maxv = (b->c->p->vgprs > 0u && b->c->p->vgprs <= 256u) ? (b->c->p->vgprs - 1u) : 255u;
    V2Val m0 = b2ReadNum(b, blk, R_M0);
    V2Val mask_s = v2ConstU32(b->fn, blk, kind == 4 ? 0x3ffu : 0xffu);
    V2Val aa[2] = { m0, mask_s };
    uint32_t sid_idx = b2Emit(b, blk, oi, V2_OP_SALU, V2_T_U32, V2_F_UNIFORM_OP, 0u, aa, 2u);
    V2Val sidx = (sid_idx != UINT32_MAX) ? b->fn->insts[sid_idx].dst : m0;
    if (sid_idx != UINT32_MAX) b->fn->insts[sid_idx].aux0 = V2_SSUB_AND32;
    V2Val didx = sidx;
    if (kind == 4) {
      int sh_row = v2FindScalarRow("s_lshr_b32");
      V2Val sh_a[2] = { m0, v2ConstU32(b->fn, blk, 16u) };
      uint32_t sh_id = b2Emit(b, blk, oi, V2_OP_SALU, V2_T_U32, V2_F_UNIFORM_OP, 0u, sh_a, 2u);
      V2Val shr = (sh_id != UINT32_MAX) ? b->fn->insts[sh_id].dst : m0;
      if (sh_id != UINT32_MAX && sh_row >= 0) b->fn->insts[sh_id].aux0 = (uint32_t)sh_row;
      V2Val da[2] = { shr, mask_s };
      uint32_t did = b2Emit(b, blk, oi, V2_OP_SALU, V2_T_U32, V2_F_UNIFORM_OP, 0u, da, 2u);
      if (did != UINT32_MAX) { b->fn->insts[did].aux0 = V2_SSUB_AND32; didx = b->fn->insts[did].dst; }
    }
    V2Val val = V2_VAL_NONE;
    if (kind == 1) {
      val = b2Src32(b, blk, inst, s0);
    } else {
      if (s0 < 256u) { b2Fail(b, "movrels non-vgpr"); return; }
      unsigned sb = s0 - 256u;
      val = v2ConstU32(b->fn, blk, 0u);
      for (unsigned k = sb; k <= maxv; k++) {
        V2Val ca[2] = { sidx, v2ConstU32(b->fn, blk, k - sb) };
        uint32_t cid = b2Emit(b, blk, oi, V2_OP_CMP, V2_T_BOOL, V2_F_UNIFORM_OP, 0u, ca, 2u);
        if (cid == UINT32_MAX) break;
        b->fn->insts[cid].aux0 = V2_CMP_EQ;
        b->fn->insts[cid].aux1 = (uint32_t)'u' | (v2PackMod(0,0,0,6) << 8) | (v2PackMod(0,0,0,6) << 14);
        V2Val sa[3] = { b->fn->insts[cid].dst, b2ReadV(b, blk, k), val };
        uint32_t sel_id = b2Emit(b, blk, oi, V2_OP_SELECT, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst), sa, 3u);
        if (sel_id != UINT32_MAX) val = b->fn->insts[sel_id].dst;
      }
    }
    if (kind == 2) {
      b2WriteV(b, blk, oi, dst, val);
    } else {
      V2Val exec = b2ReadMask(b, blk, R_EXEC);
      for (unsigned k = dst; k <= maxv; k++) {
        V2Val ca[2] = { didx, v2ConstU32(b->fn, blk, k - dst) };
        uint32_t cid = b2Emit(b, blk, oi, V2_OP_CMP, V2_T_BOOL, V2_F_UNIFORM_OP, 0u, ca, 2u);
        if (cid == UINT32_MAX) break;
        b->fn->insts[cid].aux0 = V2_CMP_EQ;
        b->fn->insts[cid].aux1 = (uint32_t)'u' | (v2PackMod(0,0,0,6) << 8) | (v2PackMod(0,0,0,6) << 14);
        V2Val pa[2] = { exec, b->fn->insts[cid].dst };
        uint32_t pid = b2Emit(b, blk, oi, V2_OP_BOOL_AND, V2_T_BOOL, 0u, 0u, pa, 2u);
        if (pid != UINT32_MAX) b2WriteVPred(b, blk, oi, k, val, b->fn->insts[pid].dst);
      }
    }
    return;
  }
  // Carry add/sub (v_add_co_u32 / v_sub_co_u32 / v_subrev_co_u32 / *_ci_*)
  {
    static const struct { const char *n; int ci, rev, sub; } kCo[6] = {
      {"v_add_co_u32", 0, 0, 0}, {"v_sub_co_u32", 0, 0, 1}, {"v_subrev_co_u32", 0, 1, 1},
      {"v_add_co_ci_u32", 1, 0, 0}, {"v_sub_co_ci_u32", 1, 0, 1}, {"v_subrev_co_ci_u32", 1, 1, 1}
    };
    int cf = -1;
    for (int k = 0; k < 6; k++) if (!strcmp(kCo[k].n, nm)) { cf = k; break; }
    if (cf >= 0) {
      unsigned dst, sdst, c0, c1, c2 = R_VCC;
      if (enc == E_VOP3) {
        dst = instField(inst, 0, 8); sdst = instField(inst, 8, 7);
        c0 = instField(inst, 32, 9); c1 = instField(inst, 41, 9); c2 = instField(inst, 50, 9);
      } else {
        dst = instField(inst, 17, 8); sdst = R_VCC;
        c0 = instField(inst, 0, 9); c1 = 256u + instField(inst, 9, 8);
        if (inst->form == FORM_SDWA) {
          uint32_t w = inst->word[1];
          c0 = (w & 255u) | ((w >> 23 & 1u) ? 0u : 256u);
          if (w >> 31) c1 &= 255u;
        }
      }
      V2Val va, vb, dpp_valid = V2_VAL_NONE;
      if (inst->form == FORM_DPP8 || inst->form == FORM_DPP16) {
        if (!b2EmitDpp(b, blk, oi, inst, 1, &va, &dpp_valid)) return;
      } else {
        va = b2Src32(b, blk, inst, c0);
      }
      vb = b2Src32(b, blk, inst, c1);
      if (kCo[cf].rev) { V2Val t = va; va = vb; vb = t; }
      V2Val args[3] = { va, vb, V2_VAL_NONE };
      uint8_t nargs = 2u;
      if (kCo[cf].ci) args[nargs++] = b2SrcMask(b, blk, inst, c2);
      V2Kind ck = kCo[cf].sub ? V2_OP_CARRY_SUB : V2_OP_CARRY_ADD;
      uint32_t rid = b2Emit(b, blk, oi, ck, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst), args, nargs);
      if (rid != UINT32_MAX) {
        b->fn->insts[rid].aux0 = (uint32_t)kCo[cf].ci;
        V2Val res = b->fn->insts[rid].dst;
        V2Val exec = b2ReadMask(b, blk, R_EXEC);
        V2Val wpred = exec;
        if (dpp_valid != V2_VAL_NONE) {
          V2Val pa[2] = { exec, dpp_valid };
          uint32_t pid = b2Emit(b, blk, oi, V2_OP_BOOL_AND, V2_T_BOOL, 0u, 0u, pa, 2u);
          if (pid != UINT32_MAX) wpred = b->fn->insts[pid].dst;
        }
        b2WriteVPred(b, blk, oi, dst, res, wpred);
        V2Val cargs[4] = { va, vb, res, kCo[cf].ci ? args[2] : V2_VAL_NONE };
        uint32_t cid = b2Emit(b, blk, oi, V2_OP_CARRY_OUT, V2_T_BOOL, V2_F_PURE_ALU, (uint16_t)sdst, cargs, kCo[cf].ci ? 4u : 3u);
        if (cid != UINT32_MAX) {
          b->fn->insts[cid].aux0 = (kCo[cf].sub ? 1u : 0u) | (kCo[cf].ci ? 2u : 0u);
          V2Val ca[2] = { exec, b->fn->insts[cid].dst };
          uint32_t aid = b2Emit(b, blk, oi, V2_OP_BOOL_AND, V2_T_BOOL, 0u, (uint16_t)sdst, ca, 2u);
          if (aid != UINT32_MAX) b2WriteMask(b, blk, sdst, b->fn->insts[aid].dst);
        }
      }
      return;
    }
  }
  if (!strcmp(nm, "v_mad_u64_u32")) {
    unsigned dst = instField(inst, 0, 8), sdst = instField(inst, 8, 7);
    V2Val va = b2Src32(b, blk, inst, instField(inst, 32, 9));
    V2Val vb = b2Src32(b, blk, inst, instField(inst, 41, 9));
    V2Val vd = b2Src64(b, blk, inst, instField(inst, 50, 9));
    V2Val args[3] = { va, vb, vd };
    uint32_t id = b2Emit(b, blk, oi, V2_OP_VALU, V2_T_U64, V2_F_PURE_ALU, (uint16_t)(256u + dst), args, 3u);
    if (id != UINT32_MAX) {
      b->fn->insts[id].aux0 = V2_VSUB_MAD_U64_U32;
      V2Val r64 = b->fn->insts[id].dst;
      uint32_t lo = b2Emit(b, blk, oi, V2_OP_EXTRACT_LO, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst), &r64, 1u);
      uint32_t hi = b2Emit(b, blk, oi, V2_OP_EXTRACT_HI, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst + 1u), &r64, 1u);
      if (lo != UINT32_MAX) b2WriteV(b, blk, oi, dst, b->fn->insts[lo].dst);
      if (hi != UINT32_MAX && dst + 1u < 256u) b2WriteV(b, blk, oi, dst + 1u, b->fn->insts[hi].dst);
      V2Val cargs[3] = { va, vb, r64 };
      uint32_t cid = b2Emit(b, blk, oi, V2_OP_CARRY_OUT, V2_T_BOOL, V2_F_PURE_ALU, (uint16_t)sdst, cargs, 3u);
      if (cid != UINT32_MAX) {
        b->fn->insts[cid].aux0 = V2_VSUB_MAD_U64_U32;
        V2Val exec = b2ReadMask(b, blk, R_EXEC);
        V2Val ca[2] = { exec, b->fn->insts[cid].dst };
        uint32_t aid = b2Emit(b, blk, oi, V2_OP_BOOL_AND, V2_T_BOOL, 0u, (uint16_t)sdst, ca, 2u);
        if (aid != UINT32_MAX) b2WriteMask(b, blk, sdst, b->fn->insts[aid].dst);
      }
    }
    return;
  }
  if (!strcmp(nm, "v_swap_b32")) {
    unsigned d = instField(inst, 17, 8), s0 = instField(inst, 0, 9);
    if (s0 < 256u) { b2Fail(b, "v_swap non-vgpr"); return; }
    V2Val vd = b2ReadV(b, blk, d), vs = b2ReadV(b, blk, s0 - 256u);
    b2WriteV(b, blk, oi, d, vs);
    b2WriteV(b, blk, oi, s0 - 256u, vd);
    return;
  }

  // 11. Shared vector.inc table ops (105 vector ALU ops, including DPP8/16 & 64-bit VALU!)
  {
    int vrow = v2FindVectorRow(nm);
    if (vrow >= 0) {
      const V2VectorRow *vr = &v2VectorRows[vrow];
      char rt = vr->type[0];
      int is64r = (rt == 'U' || rt == 'L' || rt == 'D');
      unsigned n = (unsigned)strlen(vr->type) - 1u;
      int uses_d = 0;
      for (const char *p = vr->expr; *p; p++)
        if (*p == 'd' && (p == vr->expr || !isalnum((unsigned char)p[-1])) && !isalnum((unsigned char)p[1]) && p[1] != '_') uses_d = 1;
      unsigned dst = 0, clamp = 0, omod = 0, opsel = 0, code[3] = {0};
      int dstSel = 6, dstUnused = 0;
      uint32_t mods = v2PackMod(0,0,0,6) | (v2PackMod(0,0,0,6)<<6) | (v2PackMod(0,0,0,6)<<12);
      if (enc == E_VOP3) {
        dst = instField(inst, 0, 8); clamp = instField(inst, 15, 1); omod = instField(inst, 59, 2);
        code[0] = instField(inst, 32, 9); code[1] = instField(inst, 41, 9); code[2] = instField(inst, 50, 9);
        unsigned neg = instField(inst, 61, 3), abs_ = instField(inst, 8, 3);
        opsel = instField(inst, 11, 4);
        mods = 0u;
        for (unsigned k = 0; k < 3u; k++) {
          int is16t = (k < n) && (vr->type[1+k]=='h' || vr->type[1+k]=='w' || vr->type[1+k]=='s');
          int sel = (is16t && ((opsel >> k) & 1u)) ? 5 : 6;
          mods |= v2PackMod((neg>>k)&1, (abs_>>k)&1, 0, sel) << (k * 6u);
        }
      } else {
        dst = instField(inst, 17, 8);
        code[0] = instField(inst, 0, 9);
        code[1] = 256u + instField(inst, 9, 8);
        code[2] = R_VCC;
        if (!strcmp(nm, "v_fmaak_f32") || !strcmp(nm, "v_madak_f32")) code[2] = 255u;
        else if (!strcmp(nm, "v_fmamk_f32") || !strcmp(nm, "v_madmk_f32")) code[2] = 255u;
        if (inst->form == FORM_SDWA) {
          uint32_t w = inst->word[1];
          code[0] = (w & 255u) | ((w >> 23 & 1u) ? 0u : 256u);
          if (w >> 31) code[1] &= 255u;
          mods = v2PackMod((w>>20)&1, (w>>21)&1, (w>>19)&1, (w>>16)&7)
               | (v2PackMod((w>>28)&1, (w>>29)&1, (w>>27)&1, (w>>24)&7) << 6)
               | (v2PackMod(0,0,0,6) << 12);
          dstSel = (int)((w >> 8) & 7u);
          dstUnused = (int)((w >> 11) & 3u);
          clamp = (w >> 13) & 1u;
          omod  = (w >> 14) & 3u;
        } else if (inst->form == FORM_DPP16) {
          uint32_t w = inst->word[1];
          mods = v2PackMod((w>>20)&1, (w>>21)&1, 0, 6)
               | (v2PackMod((w>>22)&1, (w>>23)&1, 0, 6) << 6)
               | (v2PackMod(0,0,0,6) << 12);
        }
      }
      V2Val args[4];
      uint8_t nargs = 0;
      V2Val dpp_valid = V2_VAL_NONE;
      for (unsigned k = 0; k < n; k++) {
        char tk = vr->type[1 + k];
        if (k == 0u && (inst->form == FORM_DPP8 || inst->form == FORM_DPP16)) {
          if (tk == 'U' || tk == 'L' || tk == 'D') { b2Fail(b, "64-bit VALU DPP %s", nm); return; }
          V2Val dv = V2_VAL_NONE;
          if (!b2EmitDpp(b, blk, oi, inst, 0, &dv, &dpp_valid)) return;
          args[nargs++] = dv;
          continue;
        }
        if (tk == 'm') args[nargs++] = b2SrcMask(b, blk, inst, code[k]);
        else if (tk == 'D') args[nargs++] = b2Src64F(b, blk, inst, code[k]);
        else if (tk == 'U' || tk == 'L') args[nargs++] = b2Src64(b, blk, inst, code[k]);
        else if (tk == 'h') args[nargs++] = b2Src32H(b, blk, inst, code[k]);
        else args[nargs++] = b2Src32(b, blk, inst, code[k]);
      }
      int is16r = (rt == 'h' || rt == 'w' || rt == 's');
      int need_old = uses_d || (inst->form == FORM_SDWA && dstSel != 6 && dstUnused == 2) || (is16r && inst->form != FORM_SDWA);
      if (need_old) args[nargs++] = b2ReadV(b, blk, dst);
      // Select '@' alternate expression when f16 RTZ or f32 denorm-keep mode is active
      int use_alt = 0;
      if (strchr(vr->expr, '@')) {
        if (rt == 'h') use_alt = ((b->mode & 12) == 12) || (b->c->compatRtz && !strcmp(nm, "v_cvt_f16_f32"));
        else if (rt == 'f' && vr->type[1] == 'D') use_alt = ((b->mode & 3) == 3);
        else if (rt == 'f') use_alt = ((b->mode & 0x30) != 0);
      }
      uint16_t fl = V2_F_PURE_ALU | (clamp ? V2_F_CLAMP : 0u) | (uint16_t)((omod & 3u) << V2_F_OMOD_SHIFT);
      if (b->c->p->stage == GPU_PIXEL && inst->form == FORM_PLAIN && enc == E_VOP1 && !strcmp(nm, "v_mov_b32")) {
        b2WriteV(b, blk, oi, dst, args[0]);
        return;
      }
      V2Kind kind = V2_OP_VALU;
      if (!strcmp(nm, "v_mul_legacy_f32") && inst->form != FORM_SDWA) {
        kind = V2_OP_MUL_LEGACY;
        b->fn->stat_mulleg_in++;
      } else if ((!strcmp(nm, "v_mad_legacy_f32") || !strcmp(nm, "v_mac_legacy_f32")) && inst->form != FORM_SDWA) {
        kind = V2_OP_MAD_LEGACY;
        b->fn->stat_mulleg_in++;
      }
      uint32_t id = b2Emit(b, blk, oi, kind, is64r ? V2_T_U64 : V2_T_U32, fl, (uint16_t)(256u + dst), args, nargs);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = (uint32_t)vrow;
        b->fn->insts[id].aux1 = mods;
        b->fn->insts[id].imm64 = (uint64_t)((unsigned)dstSel | ((unsigned)dstUnused << 4) | (opsel << 8) |
                                            ((inst->form == FORM_SDWA ? 1u : 0u) << 12) | ((need_old ? 1u : 0u) << 13) |
                                            ((use_alt ? 1u : 0u) << 14) |
                                            ((strchr(vr->type, 'D') && (b->mode & 12) ? 1u : 0u) << 15));   // a 64-bit float not rounded to nearest: no route does it
        V2Val wpred = b2ReadMask(b, blk, R_EXEC);
        if (dpp_valid != V2_VAL_NONE) {
          V2Val pa[2] = { wpred, dpp_valid };
          uint32_t pid = b2Emit(b, blk, oi, V2_OP_BOOL_AND, V2_T_BOOL, 0u, 0u, pa, 2u);
          if (pid != UINT32_MAX) wpred = b->fn->insts[pid].dst;
        }
        if (is64r) {
          V2Val r64 = b->fn->insts[id].dst;
          uint32_t lo = b2Emit(b, blk, oi, V2_OP_EXTRACT_LO, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst), &r64, 1u);
          uint32_t hi = b2Emit(b, blk, oi, V2_OP_EXTRACT_HI, V2_T_U32, V2_F_PURE_ALU, (uint16_t)(256u + dst + 1u), &r64, 1u);
          if (lo != UINT32_MAX) b2WriteVPred(b, blk, oi, dst, b->fn->insts[lo].dst, wpred);
          if (hi != UINT32_MAX && dst + 1u < 256u) b2WriteVPred(b, blk, oi, dst + 1u, b->fn->insts[hi].dst, wpred);
        } else {
          b2WriteVPred(b, blk, oi, dst, b->fn->insts[id].dst, wpred);
        }
      }
      return;
    }
  }

  // 12. Buffer loads/stores/atomics (MUBUF / MTBUF)
  if (enc == E_MUBUF || enc == E_MTBUF) {
    int typed = (enc == E_MTBUF);
    const char *rest = strchr(nm, '_') + 1;
    if (instField(inst, 55, 1) || (!typed && instField(inst, 16, 1))) { b2Fail(b, "buf tfe/lds %s", nm); return; }
    unsigned offen = instField(inst, 12, 1), idxen = instField(inst, 13, 1);
    unsigned glc = instField(inst, 14, 1), dlc = instField(inst, 15, 1);
    unsigned vaddr = instField(inst, 32, 8), v = instField(inst, 40, 8), rs = instField(inst, 48, 5) * 4u, so = instField(inst, 56, 8);
    int is_load = !strncmp(rest, "load_", 5);
    int is_store = !strncmp(rest, "store_", 6);
    int is_atom = !strncmp(rest, "atomic_", 7);
    if (!is_load && !is_store && !is_atom) { b2Fail(b, "buf op %s", nm); return; }
    b->fn->uses_memory = 1;
    if (strstr(rest, "format_")) b->fn->uses_formats = 1;
    if (is_load && b->fn->has_getpc) b->fn->rodata_full = 1;
    V2Val args[16];
    uint8_t nargs = 0;
    for (unsigned k = 0; k < 4u; k++) args[nargs++] = b2ReadNum(b, blk, rs + k);
    args[nargs++] = idxen ? b2ReadV(b, blk, vaddr) : v2ConstU32(b->fn, blk, 0u);
    args[nargs++] = offen ? b2ReadV(b, blk, vaddr + idxen) : v2ConstU32(b->fn, blk, 0u);
    args[nargs++] = b2Src32(b, blk, inst, so);
    if (is_atom) {
      int is_cas = !strcmp(rest + 7, "cmpswap");
      args[nargs++] = b2ReadV(b, blk, v);
      if (is_cas) args[nargs++] = b2ReadV(b, blk, v + 1u);
      args[nargs++] = b2ReadMask(b, blk, R_EXEC);
      b->fence_pending |= (uint8_t)atomicPends(b->c, inst);
      uint16_t fl = V2_F_SIDE_FX | V2_F_HAS_EXEC | V2_F_COHERENT;
      uint32_t id = b2Emit(b, blk, oi, V2_OP_BUF_ATOMIC, glc ? V2_T_U32 : V2_T_VOID, fl, (uint16_t)(256u + v), args, nargs);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = oi;
        b->fn->insts[id].aux1 = (glc ? 1u : 0u) | (is_cas ? 2u : 0u);
        if (glc) b2WriteV(b, blk, oi, v, b->fn->insts[id].dst);
      }
      return;
    }
    int is_d16 = (strstr(rest, "format_d16_") != NULL);
    unsigned cnt = 1u;
    if (strstr(rest, "dwordx2")) cnt = 2u;
    else if (strstr(rest, "dwordx3")) cnt = 3u;
    else if (strstr(rest, "dwordx4")) cnt = 4u;
    else if (strstr(rest, "_xyzw")) cnt = 4u;
    else if (strstr(rest, "_xyz")) cnt = 3u;
    else if (strstr(rest, "_xy")) cnt = 2u;
    else if (strstr(rest, "_x")) cnt = 1u;
    unsigned nregs = is_d16 ? ((cnt + 1u) / 2u) : cnt;
    if (is_store) {
      for (unsigned k = 0; k < nregs; k++) args[nargs++] = b2ReadV(b, blk, v + k);
      args[nargs++] = b2ReadMask(b, blk, R_EXEC);
      uint16_t fl = V2_F_SIDE_FX | V2_F_HAS_EXEC | ((glc || dlc) ? V2_F_COHERENT : 0u);
      if (b->c->shared || glc || dlc) b->fence_pending |= 1u;
      uint32_t id = b2Emit(b, blk, oi, V2_OP_BUF_STORE, V2_T_VOID, fl, 0u, args, nargs);
      if (id != UINT32_MAX) { b->fn->insts[id].aux0 = oi; b->fn->insts[id].aux1 = cnt | (is_d16 ? 0x100u : 0u); }
    } else {
      int has_old_d16 = is_d16 && ((cnt & 1u) != 0u);
      if (has_old_d16) args[nargs++] = b2ReadV(b, blk, v + nregs - 1u);
      args[nargs++] = b2ReadMask(b, blk, R_EXEC);
      uint16_t fl = V2_F_HAS_EXEC | ((glc || dlc) ? V2_F_COHERENT : 0u);
      if (b->c->shared && (glc || dlc)) b->fence_pending |= 2u;
      uint32_t id = b2Emit(b, blk, oi, V2_OP_BUF_LOAD, V2_T_U32, fl, (uint16_t)(256u + v), args, nargs);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = oi;
        b->fn->insts[id].aux1 = cnt | (is_d16 ? 0x100u : 0u) | (has_old_d16 ? 0x200u : 0u);
        V2Val r0 = b->fn->insts[id].dst;
        b2WriteV(b, blk, oi, v, r0);
        for (unsigned k = 1u; k < nregs; k++) {
          uint32_t pid = b2Emit(b, blk, oi, V2_OP_RESULT_PART, V2_T_U32, 0u, (uint16_t)(256u + v + k), &r0, 1u);
          if (pid != UINT32_MAX) {
            b->fn->insts[pid].aux0 = k;
            b2WriteV(b, blk, oi, v + k, b->fn->insts[pid].dst);
          }
        }
      }
    }
    return;
  }

  // 12b. Global memory loads/stores/atomics (E_FLAT_GLBL)
  if (enc == E_FLAT_GLBL) {
    if (instField(inst, 13, 1)) { b2Fail(b, "global lds %s", nm); return; }
    const char *rest = nm + 7;
    unsigned a = instField(inst, 32, 8), v = instField(inst, 40, 8), sa = instField(inst, 48, 7), dst = instField(inst, 56, 8);
    unsigned glc = instField(inst, 16, 1), slc = instField(inst, 12, 1);
    int coh = (glc || slc) ? 1 : 0;
    int is_load = !strncmp(rest, "load_", 5);
    int is_store = !strncmp(rest, "store_", 6);
    int is_atom = !strncmp(rest, "atomic_", 7);
    if (!is_load && !is_store && !is_atom) { b2Fail(b, "global op %s", nm); return; }
    b->fn->uses_memory = 1;
    if (is_load && b->fn->has_getpc) b->fn->rodata_full = 1;
    V2Val args[12];
    uint8_t nargs = 0;
    if (sa == R_NULL) {
      V2Val pa[2] = { b2ReadV(b, blk, a), b2ReadV(b, blk, a + 1u) };
      uint32_t pid = b2Emit(b, blk, oi, V2_OP_PACK2, V2_T_U64, 0u, 0u, pa, 2u);
      args[nargs++] = (pid != UINT32_MAX) ? b->fn->insts[pid].dst : v2ConstU64(b->fn, blk, 0ull);
      args[nargs++] = v2ConstU32(b->fn, blk, 0u);
    } else {
      V2Val pa[2] = { b2ReadNum(b, blk, sa), b2ReadNum(b, blk, sa + 1u) };
      uint32_t pid = b2Emit(b, blk, oi, V2_OP_PACK2, V2_T_U64, V2_F_UNIFORM_OP, 0u, pa, 2u);
      args[nargs++] = (pid != UINT32_MAX) ? b->fn->insts[pid].dst : v2ConstU64(b->fn, blk, 0ull);
      args[nargs++] = b2ReadV(b, blk, a);
    }
    unsigned has_saddr = (sa != R_NULL) ? 0x100u : 0u;
    if (is_atom) {
      int is_cas = !strcmp(rest + 7, "cmpswap");
      args[nargs++] = b2ReadV(b, blk, v);
      if (is_cas) args[nargs++] = b2ReadV(b, blk, v + 1u);
      args[nargs++] = b2ReadMask(b, blk, R_EXEC);
      b->fence_pending |= (uint8_t)atomicPends(b->c, inst);
      uint16_t fl = V2_F_SIDE_FX | V2_F_HAS_EXEC | V2_F_COHERENT;
      uint32_t id = b2Emit(b, blk, oi, V2_OP_GLOBAL_ATOMIC, glc ? V2_T_U32 : V2_T_VOID, fl, (uint16_t)(256u + dst), args, nargs);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = oi;
        b->fn->insts[id].aux1 = has_saddr | (glc ? 1u : 0u) | (is_cas ? 2u : 0u);
        if (glc) b2WriteV(b, blk, oi, dst, b->fn->insts[id].dst);
      }
      return;
    }
    unsigned cnt = 1u;
    if (strstr(rest, "dwordx2")) cnt = 2u;
    else if (strstr(rest, "dwordx3")) cnt = 3u;
    else if (strstr(rest, "dwordx4")) cnt = 4u;
    if (is_store) {
      for (unsigned k = 0; k < cnt; k++) args[nargs++] = b2ReadV(b, blk, v + k);
      args[nargs++] = b2ReadMask(b, blk, R_EXEC);
      uint16_t fl = V2_F_SIDE_FX | V2_F_HAS_EXEC | (coh ? V2_F_COHERENT : 0u);
      if (b->c->shared || coh) b->fence_pending |= 1u;
      uint32_t id = b2Emit(b, blk, oi, V2_OP_GLOBAL_STORE, V2_T_VOID, fl, 0u, args, nargs);
      if (id != UINT32_MAX) { b->fn->insts[id].aux0 = oi; b->fn->insts[id].aux1 = cnt | has_saddr; }
    } else {
      args[nargs++] = b2ReadMask(b, blk, R_EXEC);
      uint16_t fl = V2_F_HAS_EXEC | (coh ? V2_F_COHERENT : 0u);
      if (b->c->shared && coh) b->fence_pending |= 2u;
      uint32_t id = b2Emit(b, blk, oi, V2_OP_GLOBAL_LOAD, V2_T_U32, fl, (uint16_t)(256u + dst), args, nargs);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = oi;
        b->fn->insts[id].aux1 = cnt | has_saddr;
        V2Val r0 = b->fn->insts[id].dst;
        b2WriteV(b, blk, oi, dst, r0);
        for (unsigned k = 1u; k < cnt; k++) {
          uint32_t pid = b2Emit(b, blk, oi, V2_OP_RESULT_PART, V2_T_U32, 0u, (uint16_t)(256u + dst + k), &r0, 1u);
          if (pid != UINT32_MAX) {
            b->fn->insts[pid].aux0 = k;
            b2WriteV(b, blk, oi, dst + k, b->fn->insts[pid].dst);
          }
        }
      }
    }
    return;
  }

  // 12c. DS ops: ds_swizzle_b32, ds_bpermute_b32, and LDS read/write/atomic!
  if (enc == E_DS) {
    if (instField(inst, 17, 1)) { b2Fail(b, "GDS %s", nm); return; }
    if (!strcmp(nm, "ds_swizzle_b32")) {
      if (b->c->p->stage == GPU_VERTEX) { b2Fail(b, "unmatched vertex ds_swizzle"); return; }
      unsigned o = instField(inst, 0, 16), a = instField(inst, 32, 8), d = instField(inst, 56, 8);
      if (o >= 0xe000u) { b2Fail(b, "ds_swizzle FFT"); return; }
      if (b->c->p->stage == GPU_PIXEL &&
          !(o < 0xc000u && ((o & 0x8000u) || !((((o & 31u) | ~28u) != ~0u) || ((o >> 5) & 28u) || ((o >> 10) & 28u))))) {
        b->fn->pixel_simd = 1;
      }
      V2Val args[2] = { b2ReadV(b, blk, a), b2ReadMask(b, blk, R_EXEC) };
      uint32_t id = b2Emit(b, blk, oi, V2_OP_LDS_OP, V2_T_U32, 0u, (uint16_t)(256u + d), args, 2u);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = oi;
        b->fn->insts[id].aux1 = 1u; // ds_swizzle
        b2WriteV(b, blk, oi, d, b->fn->insts[id].dst);
      }
      return;
    }
    if (!strcmp(nm, "ds_bpermute_b32")) {
      if (b->c->wave64) { b2Fail(b, "ds_bpermute wave64"); return; }
      unsigned a = instField(inst, 32, 8), v = instField(inst, 40, 8), d = instField(inst, 56, 8);
      if (b->c->p->stage == GPU_VERTEX) { b2Fail(b, "unmatched vertex ds_bpermute"); return; }
      if (b->c->p->stage == GPU_PIXEL) b->fn->pixel_simd = 1;
      V2Val args[3] = { b2ReadV(b, blk, a), b2ReadV(b, blk, v), b2ReadMask(b, blk, R_EXEC) };
      uint32_t id = b2Emit(b, blk, oi, V2_OP_LDS_OP, V2_T_U32, 0u, (uint16_t)(256u + d), args, 3u);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = oi;
        b->fn->insts[id].aux1 = 2u; // ds_bpermute
        b2WriteV(b, blk, oi, d, b->fn->insts[id].dst);
      }
      return;
    }
    if (b->c->p->stage != GPU_COMPUTE && b->c->p->stage != GPU_MESH) { b2Fail(b, "LDS outside compute"); return; }
    if (b->c->p->lds_bytes > 32768u) { b2Fail(b, "LDS > 32KiB"); return; }
    unsigned a = instField(inst, 32, 8), d0 = instField(inst, 40, 8), d1 = instField(inst, 48, 8), dst = instField(inst, 56, 8);
    const char *rest = nm + 3;
    int pair = !strncmp(rest, "read2", 5) || !strncmp(rest, "write2", 6);
    int wide = (strlen(rest) >= 2 && !strcmp(rest + strlen(rest) - 2, "64"));
    b->fn->uses_lds = 1;
    b2OrderedLds(b, blk, oi, b2LdsClass(rest));
    if (!strncmp(rest, "read", 4) && !strstr(rest, "addtid")) {
      int d16 = strstr(rest, "_d16") != NULL;   // read_{u8,i8,u16}_d16[_hi]: args addr, dst's old value, exec
      unsigned nres = (d16 || !strcmp(rest, "read_u16") || !strcmp(rest, "read_i16") || !strcmp(rest, "read_u8") || !strcmp(rest, "read_i8"))
                      ? 1u : (unsigned)((pair ? 2 : 1) * (wide ? 2 : 1));
      V2Val args[3];
      uint8_t nargs = 0u;
      args[nargs++] = b2ReadV(b, blk, a);
      if (d16) args[nargs++] = b2ReadV(b, blk, dst);
      args[nargs++] = b2ReadMask(b, blk, R_EXEC);
      uint32_t id = b2Emit(b, blk, oi, V2_OP_LDS_OP, V2_T_U32, V2_F_HAS_EXEC, (uint16_t)(256u + dst), args, nargs);
      if (id != UINT32_MAX) {
        b->fn->insts[id].aux0 = oi;
        b->fn->insts[id].aux1 = (nres << 12);
        V2Val r0 = b->fn->insts[id].dst;
        b2WriteV(b, blk, oi, dst, r0);
        for (unsigned k = 1u; k < nres; k++) {
          uint32_t pid = b2Emit(b, blk, oi, V2_OP_RESULT_PART, V2_T_U32, 0u, (uint16_t)(256u + dst + k), &r0, 1u);
          if (pid != UINT32_MAX) {
            b->fn->insts[pid].aux0 = k;
            b2WriteV(b, blk, oi, dst + k, b->fn->insts[pid].dst);
          }
        }
      }
      return;
    }
    if (!strncmp(rest, "write", 5)) {
      V2Val args[8];
      uint8_t nargs = 0;
      args[nargs++] = b2ReadV(b, blk, a);
      if (!strcmp(rest, "write_b8") || !strcmp(rest, "write_b16") || !strcmp(rest, "write_b8_d16_hi") || !strcmp(rest, "write_b16_d16_hi")) {
        // Narrow stores. The _d16_hi forms pass the whole data dword: the emitters take its high half (>> 16) once.
        b->fn->lds_atomic = 1;
        args[nargs++] = b2ReadV(b, blk, d0);
      } else {
        unsigned w = wide ? 2u : 1u;
        for (unsigned k = 0; k < w; k++) args[nargs++] = b2ReadV(b, blk, d0 + k);
        if (pair) for (unsigned k = 0; k < w; k++) args[nargs++] = b2ReadV(b, blk, d1 + k);
      }
      args[nargs++] = b2ReadMask(b, blk, R_EXEC);
      uint32_t id = b2Emit(b, blk, oi, V2_OP_LDS_OP, V2_T_VOID, V2_F_SIDE_FX | V2_F_HAS_EXEC, 0u, args, nargs);
      if (id != UINT32_MAX) { b->fn->insts[id].aux0 = oi; b->fn->insts[id].aux1 = 0u; }
      return;
    }
    // LDS atomics (cmpst / wrxchg / add / sub / min / max / and / or / xor)
    b->fn->lds_atomic = 1;
    int is_cmpst = !strcmp(rest, "cmpst_rtn_b32") || !strcmp(rest, "cmpst_b32");
    int is_rtn = (strstr(rest, "_rtn_") != NULL);
    V2Val args[4];
    uint8_t nargs = 0;
    args[nargs++] = b2ReadV(b, blk, a);
    args[nargs++] = b2ReadV(b, blk, d0);
    if (is_cmpst) args[nargs++] = b2ReadV(b, blk, d1);
    args[nargs++] = b2ReadMask(b, blk, R_EXEC);
    uint32_t id = b2Emit(b, blk, oi, V2_OP_LDS_OP, is_rtn ? V2_T_U32 : V2_T_VOID, V2_F_SIDE_FX | V2_F_HAS_EXEC,
                         (uint16_t)(256u + dst), args, nargs);
    if (id != UINT32_MAX) {
      b->fn->insts[id].aux0 = oi;
      b->fn->insts[id].aux1 = (is_rtn ? 0x1000u : 0u);
      if (is_rtn) b2WriteV(b, blk, oi, dst, b->fn->insts[id].dst);
    }
    return;
  }

  // 13. Image ops (image_bvh*_intersect_ray, image_sample*, image_gather*, image_load*, image_store, image_atomic*, image_get_resinfo/lod)
  if (enc == E_MIMG) {
    if (!strncmp(nm, "image_bvh", 9)) {
      int is64 = !strcmp(nm, "image_bvh64_intersect_ray");
      if (!is64 && strcmp(nm, "image_bvh_intersect_ray")) { b2Fail(b, "MIMG %s", nm); return; }
      unsigned a16 = instField(inst, 62, 1), d16 = instField(inst, 63, 1);
      if (instField(inst, 16, 2) || a16 || d16) { b2Fail(b, "MIMG bvh mods %s", nm); return; }
      unsigned dmask = instField(inst, 8, 4), nsa = instField(inst, 1, 2);
      unsigned vaddr = instField(inst, 32, 8), vdata = instField(inst, 40, 8);
      unsigned rs = instField(inst, 48, 5) * 4u;
      b->fn->uses_memory = 1;
      b->fn->uses_bvh = 1;
      unsigned naddr = is64 ? 12u : 11u;
      V2Val bargs[16];
      uint8_t nba = 0u;
      bargs[nba++] = b2ReadNum(b, blk, rs);
      bargs[nba++] = b2ReadNum(b, blk, rs + 1u);
      for (unsigned k = 0; k < naddr; k++) {
        unsigned vr = (!nsa || k == 0u) ? (vaddr + k) : ((inst->word[2 + (k - 1u) / 4u] >> (8u * ((k - 1u) % 4u))) & 255u);
        bargs[nba++] = b2ReadV(b, blk, vr);
      }
      bargs[nba++] = b2ReadMask(b, blk, R_EXEC);
      unsigned nch = 0u;
      for (unsigned k = 0; k < 4u; k++) if ((dmask >> k) & 1u) nch++;
      uint32_t bid = b2Emit(b, blk, oi, V2_OP_BVH_INTERSECT, nch > 0u ? V2_T_U32 : V2_T_VOID, V2_F_HAS_EXEC,
                            (uint16_t)(256u + vdata), bargs, nba);
      if (bid != UINT32_MAX) {
        b->fn->insts[bid].aux0 = (is64 ? 1u : 0u) | (dmask << 8);
        b->fn->insts[bid].aux1 = nch;
        if (nch > 0u) {
          V2Val r0 = b->fn->insts[bid].dst;
          b2WriteV(b, blk, oi, vdata, r0);
          for (unsigned k = 1u; k < nch; k++) {
            uint32_t pid = b2Emit(b, blk, oi, V2_OP_RESULT_PART, V2_T_U32, 0u, (uint16_t)(256u + vdata + k), &r0, 1u);
            if (pid != UINT32_MAX) {
              b->fn->insts[pid].aux0 = k;
              b2WriteV(b, blk, oi, vdata + k, b->fn->insts[pid].dst);
            }
          }
        }
      }
      return;
    }
    if (!strncmp(nm, "image_msaa", 10)) {
      b2Fail(b, "MIMG %s", nm); return;
    }
    if (instField(inst, 16, 2) || instField(inst, 15, 1)) { b2Fail(b, "MIMG tfe/lwe/r128 %s", nm); return; }
    unsigned dmask = instField(inst, 8, 4), dim = instField(inst, 3, 3);
    unsigned a16 = instField(inst, 62, 1), d16 = instField(inst, 63, 1), nsa = instField(inst, 1, 2);
    unsigned vaddr = instField(inst, 32, 8), vdata = instField(inst, 40, 8);
    unsigned rs = instField(inst, 48, 5) * 4u, ss = instField(inst, 53, 5) * 4u;
    if (dim > 5u) { b2Fail(b, "MIMG dim %u", dim); return; }
    int is_store = !strcmp(nm, "image_store");
    int is_load = !strcmp(nm, "image_load") || !strcmp(nm, "image_load_mip");
    int is_atom = !strncmp(nm, "image_atomic_", 13);
    int is_resinfo = !strcmp(nm, "image_get_resinfo");
    int is_lod = !strcmp(nm, "image_get_lod");
    int is_gather = !strncmp(nm, "image_gather4", 13);
    int is_sample = !strncmp(nm, "image_sample", 12);
    if (!is_store && !is_load && !is_atom && !is_resinfo && !is_lod && !is_gather && !is_sample) {
      b2Fail(b, "MIMG %s", nm); return;
    }
    if ((is_store || is_atom) && d16) { b2Fail(b, "MIMG store/atomic d16 %s", nm); return; }
    if (is_atom && dim == 3u) { b2Fail(b, "MIMG atomic cube"); return; }
    int has_samp = is_sample || is_gather || is_lod;
    b->fn->uses_views = 1;
    // Resolve View (8 SGPRs -> V2_T_VIEW)
    V2Val vargs[8];
    for (unsigned k = 0; k < 8u; k++) vargs[k] = b2ReadNum(b, blk, rs + k);
    int need_cls = is_load || is_store || is_gather || (is_resinfo && d16);
    uint32_t vid = b2Emit(b, blk, oi, V2_OP_RESOLVE_VIEW, V2_T_VIEW, V2_F_UNIFORM_OP, (uint16_t)rs, vargs, 8u);
    V2Val view_v = (vid != UINT32_MAX) ? b->fn->insts[vid].dst : V2_VAL_NONE;
    if (vid != UINT32_MAX) b->fn->insts[vid].aux0 = (uint32_t)need_cls;

    V2Val samp_v = V2_VAL_NONE;
    if (has_samp) {
      b->fn->uses_samplers = 1;
      V2Val sargs[4];
      for (unsigned k = 0; k < 4u; k++) sargs[k] = b2ReadNum(b, blk, ss + k);
      int is_cmp = is_sample && (strstr(nm + 12, "_c") != NULL && strncmp(strstr(nm + 12, "_c"), "_cl", 3) != 0);
      if (is_sample) {
        is_cmp = 0;
        for (const char *p = nm + 12; *p;) {
          if (!strncmp(p, "_lz", 3) || !strncmp(p, "_cl", 3)) p += 3;
          else if (!strncmp(p, "_c", 2)) { is_cmp = 1; p += 2; }
          else if (*p == '_' && p[1]) p += 2;
          else break;
        }
      }
      uint32_t sid = b2Emit(b, blk, oi, V2_OP_RESOLVE_SAMP, V2_T_SAMPLER, V2_F_UNIFORM_OP, (uint16_t)ss, sargs, 4u);
      samp_v = (sid != UINT32_MAX) ? b->fn->insts[sid].dst : V2_VAL_NONE;
      if (sid != UINT32_MAX) b->fn->insts[sid].aux0 = (uint32_t)is_cmp;
    }

    // Exact address dword count matching image.c (including a16 packing!)
    unsigned ncoord = (dim == 0u) ? 1u : (dim == 1u || dim == 4u) ? 2u : 3u;
    unsigned naddr = 0u;
    if (is_resinfo) {
      naddr = 1u;
    } else if (is_lod) {
      naddr = a16 ? 1u : 2u;
    } else if (is_load || is_store || is_atom) {
      unsigned nt = ncoord + (!strcmp(nm, "image_load_mip") ? 1u : 0u);
      naddr = a16 ? ((nt + 1u) / 2u) : nt;
    } else {
      int mo = 0, mb = 0, mc = 0, md = 0, ml = 0, mlz = 0, mcl = 0;
      for (const char *p = nm + (is_gather ? 13 : 12); *p;) {
        if (!strncmp(p, "_lz", 3)) { mlz = 1; p += 3; }
        else if (!strncmp(p, "_cl", 3)) { mcl = 1; p += 3; }
        else if (!strncmp(p, "_c", 2)) { mc = 1; p += 2; }
        else if (!strncmp(p, "_b", 2)) { mb = 1; p += 2; }
        else if (!strncmp(p, "_d", 2)) { md = 1; p += 2; }
        else if (!strncmp(p, "_l", 2)) { ml = 1; p += 2; }
        else if (!strncmp(p, "_o", 2)) { mo = 1; p += 2; }
        else { b2Fail(b, "MIMG mod %s", nm); return; }
      }
      if (md && a16) { b2Fail(b, "MIMG a16 grad %s", nm); return; }
      if (is_gather && mc) { b2Fail(b, "gather_c %s", nm); return; }
      if (is_sample && !ml && !mlz && !md && b->c->p->stage == GPU_COMPUTE) b->fn->uses_quads = 1;
      unsigned at = 0u;
      if (mo) at++;
      if (mb) at++;
      if (mc) at++;
      if (md) at += (dim == 0u || dim == 4u) ? 2u : (dim == 2u) ? 6u : 4u;
      unsigned nt = ncoord + ((ml || mcl) ? 1u : 0u);
      naddr = at + (a16 ? ((nt + 1u) / 2u) : nt);
    }
    if (naddr > 14u) { b2Fail(b, "MIMG naddr=%u %s", naddr, nm); return; }

    V2Val iargs[22];
    uint8_t nia = 0;
    iargs[nia++] = view_v;
    if (has_samp) iargs[nia++] = samp_v;
    for (unsigned k = 0; k < naddr; k++) {
      unsigned vr = (!nsa || k == 0u) ? (vaddr + k) : ((inst->word[2 + (k - 1u) / 4u] >> (8u * ((k - 1u) % 4u))) & 255u);
      iargs[nia++] = b2ReadV(b, blk, vr);
    }
    unsigned nch = 0;
    for (unsigned k = 0; k < 4u; k++) if ((dmask >> k) & 1u) nch++;
    if (is_gather) nch = 4u;
    if (is_atom) {
      unsigned glc = instField(inst, 13, 1);
      int is_cas = !strcmp(nm, "image_atomic_cmpswap");
      // R86-20b-1: DMASK 0x3 on a non-CAS atomic is a 64-bit atomic on {vdata (lo), vdata+1 (hi)}.
      // Lift both dwords (V2_IMG_ATOM64) and refuse widths nothing can express (incl. 64-bit CAS, DMASK 0xF).
      int atom64 = !is_cas && dmask == 0x3u;
      if (!is_cas && dmask != 0x1u && !atom64) { b2Fail(b, "MIMG atomic dmask %x %s", dmask, nm); return; }
      if (is_cas && dmask != 0x3u) { b2Fail(b, "MIMG cmpswap dmask %x", dmask); return; }
      iargs[nia++] = b2ReadV(b, blk, vdata);
      if (is_cas || atom64) iargs[nia++] = b2ReadV(b, blk, vdata + 1u);
      iargs[nia++] = b2ReadMask(b, blk, R_EXEC);
      b->fence_pending |= (uint8_t)(4 | atomicPends(b->c, inst));
      uint32_t iid = b2Emit(b, blk, oi, V2_OP_IMG_OP, glc ? V2_T_U32 : V2_T_VOID, V2_F_SIDE_FX | V2_F_HAS_EXEC | V2_F_COHERENT,
                            (uint16_t)(256u + vdata), iargs, nia);
      if (iid != UINT32_MAX) {
        b->fn->insts[iid].aux0 = oi;
        b->fn->insts[iid].aux1 = naddr | (glc ? 0x1000u : 0u) | (atom64 ? V2_IMG_ATOM64 : 0u);
        if (glc) {
          V2Val r0 = b->fn->insts[iid].dst;
          b2WriteV(b, blk, oi, vdata, r0);
          if (atom64) {
            uint32_t pid = b2Emit(b, blk, oi, V2_OP_RESULT_PART, V2_T_U32, 0u, (uint16_t)(256u + vdata + 1u), &r0, 1u);
            if (pid != UINT32_MAX) {
              b->fn->insts[pid].aux0 = 1u;
              b2WriteV(b, blk, oi, vdata + 1u, b->fn->insts[pid].dst);
            }
          }
        }
      }
    } else if (is_store) {
      for (unsigned k = 0; k < nch && nia < 21u; k++) iargs[nia++] = b2ReadV(b, blk, vdata + k);
      iargs[nia++] = b2ReadMask(b, blk, R_EXEC);
      b->fence_pending |= 4u | (b->c->shared ? 1u : 0u);
      if (instField(inst, 13, 1) || instField(inst, 7, 1)) b->fence_pending |= 1u;
      uint32_t iid = b2Emit(b, blk, oi, V2_OP_IMG_OP, V2_T_VOID, V2_F_SIDE_FX | V2_F_HAS_EXEC, 0u, iargs, nia);
      if (iid != UINT32_MAX) { b->fn->insts[iid].aux0 = oi; b->fn->insts[iid].aux1 = naddr; }
    } else {
      unsigned nregs = d16 ? ((nch + 1u) / 2u) : nch;
      int has_old_d16 = d16 && ((nch & 1u) != 0u);
      if (has_old_d16) iargs[nia++] = b2ReadV(b, blk, vdata + nregs - 1u);
      if (is_load && (instField(inst, 13, 1) || instField(inst, 7, 1))) b->fence_pending |= 2u;
      iargs[nia++] = b2ReadMask(b, blk, R_EXEC);
      uint32_t iid = b2Emit(b, blk, oi, V2_OP_IMG_OP, nregs > 0u ? V2_T_U32 : V2_T_VOID, V2_F_HAS_EXEC, (uint16_t)(256u + vdata), iargs, nia);
      if (iid != UINT32_MAX) {
        b->fn->insts[iid].aux0 = oi;
        b->fn->insts[iid].aux1 = naddr | (has_samp ? 0x100u : 0u) | (has_old_d16 ? 0x200u : 0u) | (nregs << 12);
        if (nregs > 0u) {
          V2Val r0 = b->fn->insts[iid].dst;
          b2WriteV(b, blk, oi, vdata, r0);
          for (unsigned k = 1u; k < nregs; k++) {
            uint32_t pid = b2Emit(b, blk, oi, V2_OP_RESULT_PART, V2_T_U32, 0u, (uint16_t)(256u + vdata + k), &r0, 1u);
            if (pid != UINT32_MAX) {
              b->fn->insts[pid].aux0 = k;
              b2WriteV(b, blk, oi, vdata + k, b->fn->insts[pid].dst);
            }
          }
        }
      }
    }
    return;
  }

  b2Fail(b, "op not yet in gpuc2: %s", nm);
}

int gpuc2Build(const C *c, V2Func *fn) {
  v2FuncInit(fn, c);
  if (fn->oom) return GPU2_FALLBACK;
  // Pixel + Vertex + Compute (W32 / W64 single / W64 tg64) + Mesh (W32 / W64 single); dual falls back cleanly!
  if (c->p->stage != GPU_PIXEL && c->p->stage != GPU_VERTEX &&
      !((c->p->stage == GPU_COMPUTE || c->p->stage == GPU_MESH) && !c->dual)) {
    snprintf(fn->fallback_why, sizeof fn->fallback_why, "stage/wave not yet in gpuc2");
    return GPU2_FALLBACK;
  }
  if (c->p->stage == GPU_MESH) {
    const gpuProgram *p = c->p;
    unsigned lanes = p->group[0] * p->group[1] * p->group[2];
    if (!lanes || lanes > 1024u || !p->mesh_vertices || !p->mesh_primitives ||
        p->mesh_vertices > 256u || p->mesh_primitives > 256u || p->mesh_topology > 2u ||
        (p->clip_control & 0x3fff00u) || p->payload_bytes || (p->flags & GPU_F_UNLINKED)) {
      snprintf(fn->fallback_why, sizeof fn->fallback_why, "mesh contract limit");
      return GPU2_FALLBACK;
    }
    for (unsigned k = 0; k < 8u; k++)
      if (((p->clip_control >> k) & 1u) && !(p->clip_control & (k < 4u ? (1u << 22) : (1u << 23)))) {
        snprintf(fn->fallback_why, sizeof fn->fallback_why, "mesh clip missing");
        return GPU2_FALLBACK;
      }
    // Match mesh.c startRegisters check on s0..s7
    const Block *b0 = &c->block[0];
    for (unsigned r = 0; r < 8u; r++) if (r != 3u && regHas(&b0->in, r)) {
      snprintf(fn->fallback_why, sizeof fn->fallback_why, "mesh hw start reg s%u", r);
      return GPU2_FALLBACK;
    }
    if (regHas(&b0->in, 3u)) {
      int ok3 = 0;
      for (uint32_t k = 0; k < b0->count; k++) {
        const Op *o = &c->op[b0->first + k];
        if (regHas(&o->use, 3u)) {
          if (strcmp(o->i.row->name, "s_bfe_u32") || instField(&o->i, 0, 8) != 3u ||
              instField(&o->i, 8, 8) != 255u || o->i.literal != 0x40018u) { ok3 = 0; break; }
        }
        if (regHas(&o->def, 3u) || !regHas(&o->after, 3u)) { ok3 = 1; break; }
      }
      if (!ok3) {
        snprintf(fn->fallback_why, sizeof fn->fallback_why, "mesh start s3");
        return GPU2_FALLBACK;
      }
    }
  }
  if (c->nblock <= 0 || c->norder <= 0) {
    snprintf(fn->fallback_why, sizeof fn->fallback_why, "empty CFG");
    return GPU2_FALLBACK;
  }

  fn->nblock = (uint32_t)c->nblock;
  fn->blocks = (V2Block *)calloc(fn->nblock, sizeof *fn->blocks);
  fn->rpo = (uint32_t *)malloc((size_t)c->norder * sizeof *fn->rpo);
  if (!fn->blocks || !fn->rpo) { fn->oom = 1; return GPU2_FALLBACK; }
  fn->nrpo = (uint32_t)c->norder;
  fn->reducible = c->reducible;
  for (int i = 0; i < c->norder; i++) fn->rpo[i] = (uint32_t)c->order[i];

  // Populate CFG structure (reachable blocks only in predecessor lists)
  for (uint32_t b = 0; b < fn->nblock; b++) {
    const Block *cb = &c->block[b];
    V2Block *vb = &fn->blocks[b];
    vb->id = b;
    vb->idom = cb->idom;
    vb->ipdom = -1;
    vb->rpo = cb->rpo;
    vb->reachable = (cb->rpo >= 0) ? 1u : 0u;
    vb->header = (uint8_t)cb->header;
    vb->nsucc = (uint8_t)cb->nnext;
    vb->succ[0] = cb->next[0];
    vb->succ[1] = cb->next[1];
    vb->path_bdd = BDD_TRUE;
    vb->entry_exec = BDD_NONE;
    if (vb->reachable && cb->nprev > 0) {
      vb->preds = (uint32_t *)malloc((size_t)cb->nprev * sizeof *vb->preds);
      if (!vb->preds) { fn->oom = 1; return GPU2_FALLBACK; }
      vb->cap_pred = (uint32_t)cb->nprev;
      for (int k = 0; k < cb->nprev; k++) {
        int pb = cb->prev[k];
        if (pb >= 0 && pb < c->nblock && c->block[pb].rpo >= 0)
          vb->preds[vb->npred++] = (uint32_t)pb;
      }
    }
  }

  Bld2 b = {0};
  b.fn = fn;
  b.c = c;
  b.nblk = fn->nblock;
  b.mode = (int)(c->p->float_mode & 0xffu);
  // Pre-collect constant-lane SGPR-to-VGPR spill slots (c->laneOnly[v] && !c->usesV[v]) as direct SSA scalar slots!
  for (uint32_t k = 0; k < c->nop && !fn->oom; k++) {
    const Inst *inst = &c->op[k].i;
    const char *onm = inst->row->name;
    if (!strcmp(onm, "v_readlane_b32")) {
      unsigned s0 = instField(inst, 32, 9), s1 = instField(inst, 41, 9);
      uint32_t cl = 0u;
      if (s0 >= 256u && c->laneOnly[s0 - 256u] && !c->usesV[s0 - 256u] && b2ConstLane(inst, s1, &cl))
        b2AddSpillKey(&b, s0 - 256u, cl & (c->wave64 ? 63u : 31u));
    } else if (!strcmp(onm, "v_writelane_b32")) {
      unsigned vd = instField(inst, 0, 8), s1 = instField(inst, 41, 9);
      uint32_t cl = 0u;
      if (c->laneOnly[vd] && !c->usesV[vd] && b2ConstLane(inst, s1, &cl))
        b2AddSpillKey(&b, vd, cl & (c->wave64 ? 63u : 31u));
    }
  }
  b.n_slots = B2_SLOTS_BASE + b.n_spills;
  b.cur = (V2Val *)malloc((size_t)b.nblk * b.n_slots * sizeof *b.cur);
  b.sealed = (uint8_t *)calloc(b.nblk, 1u);
  b.filled = (uint8_t *)calloc(b.nblk, 1u);
  b.blk_fence_out = (uint8_t *)calloc(b.nblk, 1u);
  b.blk_lds_out = (uint8_t *)calloc(b.nblk, 1u);
  b.red_val = V2_VAL_NONE;
  if (!b.cur || !b.sealed || !b.filled || !b.blk_fence_out || !b.blk_lds_out || fn->oom) {
    free(b.cur); free(b.sealed); free(b.filled); free(b.blk_fence_out); free(b.blk_lds_out); free(b.spill_keys);
    fn->oom = 1;
    return GPU2_FALLBACK;
  }
  {
    int lds_seen = 0;
    for (uint32_t k = 0; k < c->nop; k++) {
      const char *onm = c->op[k].i.row->name;
      if (!strcmp(onm, "image_store") || !strncmp(onm, "image_atomic", 12)) b.has_img_store = 1u;
      if (c->op[k].i.row->enc == E_DS && strcmp(onm, "ds_swizzle_b32") && strcmp(onm, "ds_bpermute_b32") && strchr(onm, '_'))
        lds_seen |= b2LdsClass(strchr(onm, '_') + 1);
    }
    b.lds_both = (lds_seen && lds_seen != 1 && lds_seen != 2 && lds_seen != 4) ? 1u : 0u;
  }
  memset(b.cur, 0xff, (size_t)b.nblk * b.n_slots * sizeof *b.cur);

  // Entry block 0: initialize entry EXEC (vertex=true; full-wave mesh=true; pixel=!simd_is_helper_thread(); compute/partial-mesh=bounds)
  b.sealed[0] = 1u;
  unsigned mesh_prod = (c->p->stage == GPU_MESH) ? (c->p->group[0] * c->p->group[1] * c->p->group[2]) : 0u;
  unsigned wave_w = c->wave64 ? 64u : 32u;
  if (c->p->stage == GPU_VERTEX || (c->p->stage == GPU_MESH && mesh_prod > 0u && (mesh_prod % wave_w) == 0u)) {
    b2SetSlot(&b, 0u, slotM(R_EXEC), v2ConstBool(fn, 0u, true));
  } else {
    uint32_t id = b2Emit(&b, 0u, UINT32_MAX, V2_OP_NONHELPER, V2_T_BOOL, 0u, R_EXEC, NULL, 0u);
    if (id != UINT32_MAX) b2SetSlot(&b, 0u, slotM(R_EXEC), fn->insts[id].dst);
  }
  b2SetSlot(&b, 0u, slotS(R_SCC), v2ConstBool(fn, 0u, false));

  // Tag GPU_IN_USER entry SGPRs with V2_PROV_USER_PTR so provenance tracks descriptor tables from op 0!
  for (uint32_t k = 0; k < c->p->ninit; k++) {
    const gpuInit *in = &c->p->init[k];
    if (!in->vgpr && in->kind == GPU_IN_USER) {
      for (unsigned j = 0; j < in->count && in->reg + j < R_SCC; j++) {
        uint32_t id = b2Emit(&b, 0u, UINT32_MAX, V2_OP_PARAM, V2_T_U32, V2_F_UNIFORM_OP, (uint16_t)(in->reg + j), NULL, 0u);
        if (id != UINT32_MAX) {
          V2Val pv = fn->insts[id].dst;
          b2SetSlot(&b, 0u, slotS(in->reg + j), pv);
          uint32_t pid = v2AddProv(fn, (V2Prov){
            .kind = V2_PROV_USER_PTR, .slot = (uint8_t)(in->index + j), .is_const = 1u, .dyn_val = V2_VAL_NONE
          });
          fn->val_prov[pv] = pid;
        }
      }
    }
  }

  // Fill blocks in RPO order
  for (uint32_t ri = 0; ri < fn->nrpo && !b.fallback && !fn->oom; ri++) {
    uint32_t blk = fn->rpo[ri];
    V2Block *vb = &fn->blocks[blk];
    const Block *cb = &c->block[blk];
    b.fence_pending = (blk > 0u) ? cb->inFence : 0u;
    b.lds_pending = (blk > 0u) ? cb->inLds : 0u;
    b.red_val = V2_VAL_NONE;
    if (blk > 0u) {
      int all_preds = 1;
      for (uint32_t k = 0; k < vb->npred; k++) {
        if (!b.filled[vb->preds[k]]) { all_preds = 0; break; }
      }
      if (all_preds) b.sealed[blk] = 1u;
    }
    memcpy(b.v_written, cb->written, sizeof b.v_written);
    b.mode = cb->mode;
    for (uint32_t oi = cb->first; oi < cb->first + cb->count && !b.fallback && !fn->oom; oi++) {
      if (b2TryPixelReduce(&b, blk, cb, oi)) { oi += 5u; continue; }
      b2LowerOp(&b, blk, oi);
    }
    b.blk_fence_out[blk] = b.fence_pending;
    b.blk_lds_out[blk] = b.lds_pending;
    // Ensure block has an explicit terminator (fallthrough blocks get V2_OP_JUMP)
    if (!b.fallback && !fn->oom) {
      int has_term = 0;
      if (vb->ninst > 0u) {
        uint8_t lk = fn->insts[vb->insts[vb->ninst - 1u]].kind;
        if (lk == V2_OP_JUMP || lk == V2_OP_BRANCH || lk == V2_OP_END) has_term = 1;
      }
      if (!has_term) {
        if (vb->nsucc == 1u) b2Emit(&b, blk, UINT32_MAX, V2_OP_JUMP, V2_T_VOID, 0u, 0u, NULL, 0u);
        else if (vb->nsucc == 0u) b2Emit(&b, blk, UINT32_MAX, V2_OP_END, V2_T_VOID, V2_F_SIDE_FX, 0u, NULL, 0u);
        else b2Fail(&b, "block %u missing branch terminator", blk);
      }
    }
    b.filled[blk] = 1u;
  }

  // Seal all loop headers / remaining unsealed blocks & resolve incomplete Phis
  if (!b.fallback && !fn->oom) {
    for (uint32_t i = 0; i < b.n_inc; i++) {
      b2AddPhiOperands(&b, b.inc[i].blk, b.inc[i].slot, b.inc[i].inst);
    }
    // Rewrite every instruction operand through union-find forwarding table
    for (uint32_t i = 0; i < fn->ninst; i++) {
      V2Inst *in = &fn->insts[i];
      if (in->flags & V2_F_DEAD) continue;
      for (uint32_t a = 0; a < in->nargs; a++) {
        fn->args[in->arg_off + a] = b2Resolve(&b, fn->args[in->arg_off + a]);
      }
    }
    b2ResolveInterpF16(&b);
    b2ResolveInterpF32(&b);
  }

  free(b.cur);
  free(b.spill_keys);
  free(b.sealed);
  free(b.filled);
  free(b.blk_fence_out);
  free(b.blk_lds_out);
  free(b.inc);
  free(b.fwd);
  free(b.p1s);
  free(b.f32s);
  free(b.p2s);

  if (b.fallback || fn->oom) return GPU2_FALLBACK;
  return GPU2_OK;
}
