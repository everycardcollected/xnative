// Observational slice of a verified wave32 V2 traversal. Identifies sampling
// points, never authorizes substitution. In particular an updated upper bound
// is not necessarily a committed hit. LDS, votes and all live-outs stay live.
#ifndef XNATIVE_V2_RAY_REGION_H
#define XNATIVE_V2_RAY_REGION_H
#include "v2.h"
#include "tables2.h"
#include <stdlib.h>

typedef struct {
  uint32_t header, entry_pred, exit_from, exit_to;
  V2Val base_pair, intersection, limit, feedback;
  uint32_t mask, blocks, votes, lds, barriers;
} V2RayRegion;

static inline const V2Inst *v2RayDef(const V2Func *f, V2Val v) {
  if (v >= f->nval || f->def_inst[v] >= f->ninst) return NULL;
  const V2Inst *d = &f->insts[f->def_inst[v]];
  return d->dst == v && !(d->flags & V2_F_DEAD) ? d : NULL;
}

static inline const V2Inst *v2RayArg(const V2Func *f, const V2Inst *d, unsigned i) {
  return d && i < d->nargs ? v2RayDef(f, f->args[d->arg_off + i]) : NULL;
}

static inline int v2RayConst(const V2Inst *d, uint32_t x) {
  return d && d->kind == V2_OP_CONST && d->type == V2_T_U32 && d->imm64 == x;
}
static inline int v2RayPlain(uint32_t mods, unsigned count) {
  for (unsigned k = 0; k < count; ++k)
    if (v2ModNeg(mods, k) || v2ModAbs(mods, k) || v2ModSext(mods, k) || v2ModSel(mods, k) != 6) return 0;
  return 1;
}

static inline int v2RayOp(const V2Inst *d, const char *name) {
  return d && d->kind == V2_OP_VALU && d->aux0 < V2_NVECTOR_ROWS &&
         !(d->flags & (V2_F_CLAMP | V2_F_OMOD_MASK)) && d->nargs <= 2 &&
         v2RayPlain(d->aux1, d->nargs) && !strcmp(v2VectorRows[d->aux0].name, name);
}

// Look for the instance id/mask word at offset 48 of a 64-byte-aligned
// node. The loaded word flows through a predicated write into a join.
// Only static high-byte tests are recognized. This is an observation hint,
// not a proof that no other instance predicates exist.
static inline unsigned v2RayMask(const V2Func *f, const V2Inst *d) {
  const V2Inst *c = v2RayArg(f, d, 0);
  if (!c || c->kind != V2_OP_CONST || c->type != V2_T_U32) return 0;
  unsigned mask = 0;
  if (v2RayOp(d, "v_and_b32") && !(c->imm64 & 0xffffffu)) mask = (uint32_t)c->imm64 >> 24;
  if (d->kind == V2_OP_CMP && d->aux0 == V2_CMP_LT && c->imm64 == 0xffffffu &&
      (d->aux1 & 255) == 'u' && v2RayPlain(d->aux1 >> 8, 2)) mask = 255;
  if (!mask) return 0;
  const V2Inst *join = v2RayArg(f, d, 1);
  if (!join || join->kind != V2_OP_PHI) return 0;
  for (unsigned i = 0; i < join->nargs; ++i) {
    const V2Inst *write = v2RayArg(f, join, i);
    if (!write || write->kind != V2_OP_PSEL) continue;
    const V2Inst *load = v2RayArg(f, write, 1);
    if (!load || load->kind != V2_OP_GLOBAL_LOAD || load->aux1 != 4 ||
        !v2RayConst(v2RayArg(f, load, 1), 0)) continue;
    const V2Inst *pair = v2RayArg(f, load, 0);
    if (!pair || pair->kind != V2_OP_PACK2) continue;
    const V2Inst *lo = v2RayArg(f, pair, 0);
    if (v2RayOp(lo, "v_or_b32") && v2RayConst(v2RayArg(f, lo, 0), 48)) return mask;
  }
  return 0;
}

// The low/high node pointer must be the same 64-bit addition of a shifted
// base pair and a node offset, including carry under the site's own EXEC.
static inline const V2Inst *v2RayBase(const V2Func *f, const V2Inst *site) {
  const V2Inst *lo = v2RayArg(f, site, 2), *hi = v2RayArg(f, site, 3);
  if (!lo || lo->kind != V2_OP_CARRY_ADD || lo->nargs != 2 || lo->aux0 != 0 ||
      !hi || hi->kind != V2_OP_CARRY_ADD || hi->nargs != 3 || hi->aux0 != 1 || !v2RayConst(v2RayArg(f, hi, 0), 0)) return NULL;
  const V2Inst *l = v2RayArg(f, lo, 0), *h = v2RayArg(f, hi, 1);
  if (!l || l->kind != V2_OP_EXTRACT_LO || !h || h->kind != V2_OP_EXTRACT_HI) return NULL;
  const V2Inst *shift = v2RayArg(f, l, 0);
  if (!v2RayOp(shift, "v_lshlrev_b64") || v2RayArg(f, h, 0) != shift ||
      !v2RayConst(v2RayArg(f, shift, 0), 5)) return NULL;
  const V2Inst *carry = v2RayArg(f, hi, 2);
  if (!carry || carry->kind != V2_OP_BOOL_AND || v2RayArg(f, carry, 0) != v2RayArg(f, site, 14)) return NULL;
  const V2Inst *out = v2RayArg(f, carry, 1);
  if (!out || out->kind != V2_OP_CARRY_OUT || out->aux0 != 0 || v2RayArg(f, out, 0) != l ||
      v2RayArg(f, out, 1) != v2RayArg(f, lo, 1) || v2RayArg(f, out, 2) != lo) return NULL;
  const V2Inst *pair = v2RayArg(f, shift, 1);
  if (!pair || pair->kind != V2_OP_PACK2 || pair->block != site->block) return NULL;
  const V2Inst *upper = v2RayArg(f, pair, 1);
  if (v2RayOp(upper, "v_mov_b32")) upper = v2RayArg(f, upper, 0);
  return v2RayConst(upper, 0) ? pair : NULL;
}

static inline int v2RayDominates(const V2Func *f, uint32_t h, uint32_t b) {
  for (uint32_t i = 0; i < f->nblock && b < f->nblock; ++i) {
    if (b == h) return 1;
    if ((uint32_t)f->blocks[b].idom == b) break;
    b = (uint32_t)f->blocks[b].idom;
  }
  return 0;
}

static inline int v2RayRegion(const V2Func *f, const V2Inst *site, V2RayRegion *result) {
  if (!f || !site || !result || f->wave64 || !f->reducible ||
      site->kind != V2_OP_BVH_INTERSECT || site->flags & V2_F_DEAD ||
      !(site->flags & V2_F_HAS_EXEC) || site->aux0 != 0xf01 || site->aux1 != 4 || site->nargs != 15 ||
      !v2RayConst(v2RayArg(f, site, 0), 0) || !v2RayConst(v2RayArg(f, site, 1), 0x80000000u)) return 0;
  const V2Inst *pair = v2RayBase(f, site), *limit = v2RayArg(f, site, 4);
  if (!pair || !limit || limit->kind != V2_OP_PHI || limit->nargs != 2) return 0;
  uint32_t h = limit->block;
  if (h >= f->nblock || !f->blocks[h].header || f->blocks[h].npred != 2) return 0;
  const uint32_t *pred = f->phi_blks + limit->arg_off;
  unsigned back = v2RayDominates(f, h, pred[0]) ? 0 : 1;
  if (pred[!back] >= f->nblock || pred[back] == h || !v2RayDominates(f, h, pred[back]) || v2RayDominates(f, h, pred[!back])) return 0;
  const V2Inst *feedback = v2RayArg(f, limit, back);
  if (!feedback || feedback->kind != V2_OP_PHI) return 0;
  int preserved = 0;
  for (unsigned i = 0; i < feedback->nargs; ++i)
    if (v2RayArg(f, feedback, i) == limit) preserved = 1;
  if (!preserved) return 0;
  V2RayRegion r = {.header = h, .entry_pred = pred[!back], .exit_from = feedback->block,
                   .exit_to = UINT32_MAX, .base_pair = pair->dst, .intersection = site->dst,
                   .limit = limit->dst, .feedback = feedback->dst};
  unsigned sites = 0;
  uint8_t *body = calloc(f->nblock, 1);
  uint32_t *work = calloc(f->nblock, sizeof(*work));
  int ok = 0;
  if (!body || !work) goto done;
  // Reverse closure of the unique back edge, stopping at the header.
  body[h] = body[pred[back]] = 1;
  work[0] = pred[back];
  for (uint32_t n = 1; n;) {
    const V2Block *b = &f->blocks[work[--n]];
    for (uint32_t i = 0; i < b->npred; ++i) {
      uint32_t p = b->preds[i];
      if (p >= f->nblock) goto done;
      if (!body[p]) { body[p] = 1; work[n++] = p; }
    }
  }
  if (site->block >= f->nblock || !body[site->block] || body[r.entry_pred]) goto done;
  for (uint32_t k = 0; k < f->nblock; ++k) if (body[k]) {
    const V2Block *b = &f->blocks[k];
    if (!b->reachable || b->is_waterfall || (k != h && b->header)) goto done;
    ++r.blocks;
    if (b->nsucc > 2) goto done;
    for (unsigned i = 0; i < b->nsucc; ++i) {
      uint32_t next = (uint32_t)b->succ[i];
      if (next >= f->nblock) goto done;
      if (body[next]) continue;
      if (r.exit_to != UINT32_MAX || k != r.exit_from) goto done;
      r.exit_to = next;
    }
    for (uint32_t i = 0; i < b->ninst; ++i) {
      const V2Inst *d = &f->insts[b->insts[i]];
      if (d->flags & V2_F_DEAD) continue;
      switch (d->kind) {
        case V2_OP_BVH_INTERSECT: if (d != site) goto done; ++sites; break;
        case V2_OP_LDS_OP: ++r.lds; break;
        case V2_OP_BARRIER: ++r.barriers; break;
        case V2_OP_ANY: ++r.votes; break;
        case V2_OP_BALLOT: case V2_OP_READFIRSTLANE: case V2_OP_READLANE:
        case V2_OP_WRITELANE: case V2_OP_MBCNT: case V2_OP_PERMLANE:
        case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_PIXEL_REDUCE: goto done;
        case V2_OP_BRANCH: case V2_OP_JUMP: break;
        default:
          if (d->flags & V2_F_SIDE_FX) goto done;
          if (d->kind == V2_OP_VALU || d->kind == V2_OP_CMP) {
            unsigned mask = v2RayMask(f, d);
            if (mask && r.mask) goto done;
            if (mask) r.mask = mask;
          }
      }
    }
  }
  if (sites != 1 || r.exit_to == UINT32_MAX || !r.mask) goto done;
  *result = r;
  ok = 1;
done:
  free(body);
  free(work);
  return ok;
}
#endif
