// lane_sim.h: runs a finished compute program (V2Func) with made-up inputs, once as the console does (all lanes of a wave together) and once lane by lane, each alone, and compares what every lane
// writes. It shares nothing with the proof it checks (dxil_alone.h). Whole-number steps, compares, masks, joins and branches are calculated; every other step is a fixed scramble of its operands,
// often cut to a few values so that lanes agree now and then. So a program whose lanes write the same alone does so because of its shape, not because of what a step means.
#pragma once
#include "v2/v2.h"
#include "v2/tables2.h"
#include "backend/dxil_range.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SIM_LANES = 64, SIM_STEPS = 6000, SIM_ASKS = 40000, SIM_TOLD = 20000 };
typedef struct { uint64_t log[SIM_LANES]; uint32_t n[SIM_LANES]; int over; unsigned odd; } SimOut;
typedef struct {
  const V2Func *fn; const uint8_t *keep; uint32_t few, lanes, group, alike; uint64_t seed; int across;   // alike: so many lanes side by side get the same numbers to begin with (0 = none); across: the log is held against another program's (simWave), so it may not name instructions
 
  uint64_t *v, *next;                    // [value * SIM_LANES + lane]
  uint8_t *ans; uint64_t *own; uint32_t nans;   // answers of the questions that still go to the group, in order, and who was in the mask
  uint64_t *near, *came;                 // [instruction * SIM_LANES + lane] what a lane had when its four read each other or were asked together in the whole wave (bit 32: on); [instruction] which lanes came there alone
  uint8_t *was;                          // [instruction] the whole wave was there
  const char **name;
  unsigned out_of_range; uint32_t range_at; uint8_t *ranged; DxRange *range;
  uint32_t fmac, fma;                    // across: v_fmac_f32 is v_fma_f32 with its target as the third number, so both count as the same step
  const uint8_t *self;                   // not 0: the lanes stay together (dxOwnAsks). self[instruction]: a question each lane answers for itself. To all else that looks at other lanes, waits for them or uses group
                                         // memory every lane must come in the same order as in the whole wave, bringing the same, and gets what it got there
  struct { uint32_t turn, row; uint64_t rd, wr, at; } *place; uint32_t turn, met;   // group memory: who was at a word since the last barrier; how often a lane came to a word another lane had used, one of them writing
  const uint32_t (*table)[32];          // what V2_OP_TABLE reads (dxil_table.h)
  uint32_t *tid; uint64_t *tin, *tout; uint32_t ntold; uint64_t parted, *wave;   // which instruction, what each lane brought and got; how often a lane's own answer was not the group's
} Sim;

static uint64_t simMix(uint64_t h, uint64_t x) { h ^= x + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); h *= 0xff51afd7ed558ccdull; return h ^ (h >> 32); }
static uint64_t simCut(const Sim *s, uint64_t h, uint8_t type) {
  if (type == V2_T_BOOL) return (h >> 7) & 1u;
  if (type == V2_T_U64) return h;
  return (uint32_t)(s->few ? (h >> 9) % s->few : h >> 9);
}
static int simWhole(const Sim *s, const V2Inst *in, const uint64_t *a, uint32_t *r) {   // the whole-number steps, as the console's manual says
  const uint32_t x = (uint32_t)a[0], y = (uint32_t)a[1], z = (uint32_t)a[2];
  const int salu = in->kind == V2_OP_SALU;
  if (salu) {
    switch (in->aux0) {
      case V2_SSUB_AND32: *r = x & y; return 1; case V2_SSUB_OR32: *r = x | y; return 1; case V2_SSUB_XOR32: *r = x ^ y; return 1;
      case V2_SSUB_ANDN232: *r = x & ~y; return 1; case V2_SSUB_ORN232: *r = x | ~y; return 1; case V2_SSUB_NOT32: *r = ~x; return 1; default: break;
    }
    if (in->aux0 >= (uint32_t)V2_NSCALAR_ROWS) return 0;
  } else {
    if (in->aux0 >= (uint32_t)V2_NVECTOR_ROWS || (in->flags & (V2_F_CLAMP | V2_F_OMOD_MASK))) return 0;
    for (unsigned k = 0; k < 3u && k < in->nargs; k++) if (((in->aux1 >> (6u * k)) & 63u) != 0x30u) return 0;
  }
  if (!salu && !strcmp(s->name[in->id], "v_cndmask_b32") && in->nargs >= 3u) { *r = (z & 1u) ? y : x; return 1; }   // chooses by the lane's own bit
  const char *n = s->name[in->id];
#define W(t) !strcmp(n, t)
  if (W("v_mov_b32") || W("s_mov_b32")) *r = x;
  else if (W("v_lshlrev_b32")) *r = y << (x & 31u); else if (W("s_lshl_b32")) *r = x << (y & 31u);
  else if (W("v_lshrrev_b32")) *r = y >> (x & 31u); else if (W("s_lshr_b32")) *r = x >> (y & 31u);
  else if (W("v_and_b32")) *r = x & y; else if (W("v_or_b32")) *r = x | y; else if (W("v_xor_b32")) *r = x ^ y;
  else if (W("v_add_nc_u32") || W("s_add_u32") || W("s_add_i32")) *r = x + y;
  else if (W("v_sub_nc_u32") || W("s_sub_u32") || W("s_sub_i32")) *r = x - y;
  else if (W("v_min_u32") || W("s_min_u32")) *r = x < y ? x : y; else if (W("v_max_u32") || W("s_max_u32")) *r = x > y ? x : y;
  else if (W("v_mul_lo_u32") || W("s_mul_i32")) *r = x * y; else if (W("v_mul_u32_u24")) *r = (x & 0xffffffu) * (y & 0xffffffu);
  else if (W("v_mad_u32_u24")) *r = (x & 0xffffffu) * (y & 0xffffffu) + z;
  else if (W("v_lshl_add_u32")) *r = (x << (y & 31u)) + z; else if (W("v_add_lshl_u32")) *r = (x + y) << (z & 31u); else if (W("v_add3_u32")) *r = x + y + z;
  else if (W("v_lshl_or_b32")) *r = (x << (y & 31u)) | z; else if (W("v_or3_b32")) *r = x | y | z; else if (W("v_and_or_b32")) *r = (x & y) | z;
  else if (W("v_bfe_u32")) { const uint32_t w = z & 31u; *r = (x >> (y & 31u)) & ((1u << w) - 1u); }
  else if (W("s_bfe_u32")) { const uint32_t w = (y >> 16) & 127u; *r = !w ? 0u : (x >> (y & 31u)) & (w >= 32u ? UINT32_MAX : (1u << w) - 1u); }
  else if (W("s_bcnt1_i32_b64")) *r = (uint32_t)__builtin_popcountll(a[0]); else if (W("s_bcnt1_i32_b32")) *r = (uint32_t)__builtin_popcount(x);
  else if (W("s_cmp_eq_u32") || W("s_cmp_eq_i32") || W("s_cmpk_eq_u32") || W("s_cmpk_eq_i32")) *r = x == y; else if (W("s_cmp_lg_u32") || W("s_cmp_lg_i32") || W("s_cmpk_lg_u32") || W("s_cmpk_lg_i32")) *r = x != y;
  else if (W("s_cmp_lt_u32") || W("s_cmpk_lt_u32")) *r = x < y; else if (W("s_cmp_le_u32") || W("s_cmpk_le_u32")) *r = x <= y; else if (W("s_cmp_gt_u32") || W("s_cmpk_gt_u32")) *r = x > y; else if (W("s_cmp_ge_u32") || W("s_cmpk_ge_u32")) *r = x >= y;
  else if (W("s_cmp_lt_i32") || W("s_cmpk_lt_i32")) *r = (int32_t)x < (int32_t)y; else if (W("s_cmp_le_i32") || W("s_cmpk_le_i32")) *r = (int32_t)x <= (int32_t)y;
  else if (W("s_cmp_gt_i32") || W("s_cmpk_gt_i32")) *r = (int32_t)x > (int32_t)y; else if (W("s_cmp_ge_i32") || W("s_cmpk_ge_i32")) *r = (int32_t)x >= (int32_t)y;
  else return 0;
#undef W
  return 1;
}
static uint64_t simCompare(const Sim *s, const V2Inst *in, const uint64_t *a) {
  const char tc = (char)(in->aux1 & 0xffu); const uint32_t mods = (in->aux1 >> 8) & 0xfffu;
  if (in->aux0 == V2_CMP_F) return 0; if (in->aux0 == V2_CMP_TRU) return 1;
  int rel;   // 0 less, 1 equal, 2 greater, 3 neither (not a number)
  if (in->aux0 == V2_CMP_CLASS) return (simMix(simMix(simMix(s->seed, 77u + mods), a[0]), a[1]) >> 5) & 1u;
  if ((!mods || mods == 0xc30u) && (tc == 'u' || tc == 'U')) { const uint64_t x = tc == 'u' ? (uint32_t)a[0] : a[0], y = tc == 'u' ? (uint32_t)a[1] : a[1]; rel = x < y ? 0 : x == y ? 1 : 2; }
  else if ((!mods || mods == 0xc30u) && tc == 'i') rel = (int32_t)a[0] < (int32_t)a[1] ? 0 : (uint32_t)a[0] == (uint32_t)a[1] ? 1 : 2;
  else if ((!mods || mods == 0xc30u) && tc == 'f') { float x, y; const uint32_t p = (uint32_t)a[0], q = (uint32_t)a[1]; memcpy(&x, &p, 4); memcpy(&y, &q, 4); rel = x < y ? 0 : x == y ? 1 : x > y ? 2 : 3; }
  else { const uint64_t h = simMix(simMix(simMix(s->seed, mods * 256u + (uint8_t)tc), a[0]), a[1]); rel = (int)((h >> 5) % (tc == 'f' || tc == 'h' || tc == 'd' ? 4u : 3u)); }
  switch (in->aux0) {
    case V2_CMP_LT: return rel == 0; case V2_CMP_EQ: return rel == 1; case V2_CMP_LE: return rel <= 1; case V2_CMP_GT: return rel == 2; case V2_CMP_LG: return rel == 0 || rel == 2; case V2_CMP_GE: return rel == 1 || rel == 2;
    case V2_CMP_O: return rel != 3; case V2_CMP_U: return rel == 3; case V2_CMP_NGE: return rel == 0 || rel == 3; case V2_CMP_NLG: return rel == 1 || rel == 3; case V2_CMP_NGT: return rel != 2; case V2_CMP_NLE: return rel >= 2;
    case V2_CMP_NEQ: case V2_CMP_NE: return rel != 1; case V2_CMP_NLT: return rel != 0; default: return (simMix(simMix(s->seed, in->aux0), a[0] ^ a[1] * 3u) >> 5) & 1u;
  }
}

// The whole wave at a group memory access: the lanes' places, each against what other lanes did there in earlier steps since the last barrier. In lanes that run alone those steps have no order.
static void simPlaces(Sim *s, const V2Inst *in, unsigned lanes) {
  const V2Func *fn = s->fn;
  const V2Val *av = fn->args + in->arg_off;
  const Inst *op = &fn->c->op[in->aux0].i;
  const char *n = op->row->name;
  if (in->aux1 == 1u || in->aux1 == 2u) return;
  const int two = strstr(n, "read2") || strstr(n, "write2"), wide = !strcmp(n + strlen(n) - 2u, "64"), reads = !strncmp(n, "ds_read", 7), writes = !strncmp(n, "ds_write", 8);
  const uint32_t unit = (wide ? 8u : 4u) * (strstr(n, "st64") ? 64u : 1u);
  for (unsigned add = 0; add < 2u; add++) for (unsigned l = 0; l < lanes; l++) {
    if ((in->flags & V2_F_HAS_EXEC) && !(s->v[(size_t)av[in->nargs - 1u] * SIM_LANES + l] & 1u)) continue;
    for (unsigned k = 0; k < (two ? 2u : 1u) * (wide ? 2u : 1u); k++) {
      const uint32_t part = wide ? k >> 1 : k, at = (uint32_t)s->v[(size_t)av[0] * SIM_LANES + l] + (two ? instField(op, part * 8u, 8) * unit : instField(op, 0, 16)) + (wide ? (k & 1u) * 4u : 0u), w = at >> 2;
      if (w >= 16384u) continue;
      if (s->place[w].turn != s->turn) { memset(&s->place[w], 0, sizeof *s->place); s->place[w].turn = s->turn; }
      const uint64_t me = 1ull << l, rd = s->place[w].rd & ~me, wr = s->place[w].wr & ~me, atom = s->place[w].at & ~me;
      if (!add) { s->met += reads ? (wr | atom) != 0 : writes ? (rd | wr | atom) != 0 : (rd | wr) != 0 || (atom && s->place[w].row != in->aux0 && strcmp(n, fn->c->op[s->place[w].row].i.row->name)); continue; }
      if (reads) s->place[w].rd |= me; else if (writes) s->place[w].wr |= me; else { s->place[w].at |= me; s->place[w].row = in->aux0; }
    }
  }
}

static int simCrosses(const V2Inst *in) {
  switch (in->kind) {
    case V2_OP_ANY: case V2_OP_BALLOT: case V2_OP_READFIRSTLANE: case V2_OP_READLANE: case V2_OP_WRITELANE: case V2_OP_PERMLANE: case V2_OP_DPP: case V2_OP_DPP_VALID: case V2_OP_PIXEL_REDUCE:
    case V2_OP_WQM: case V2_OP_MBCNT: case V2_OP_BARRIER: case V2_OP_LDS_OP: case V2_OP_KILL: case V2_OP_SENDMSG: return 1;
    default: return 0;
  }
}
// lane < 0: the whole wave. Otherwise that lane alone; the questions of keep[] get the group's answers from s->ans.
static void simRun(Sim *s, int lane, SimOut *o) {
  const V2Func *fn = s->fn;
  const unsigned l0 = lane < 0 ? 0u : (unsigned)lane, l1 = lane < 0 ? s->lanes : l0 + 1u;
  uint32_t asks = 0, told = 0, b = fn->nrpo ? fn->rpo[0] : 0u, from = UINT32_MAX;
#define V(x, l) s->v[(size_t)(x) * SIM_LANES + (l)]
  for (unsigned l = l0; l < l1; l++) { o->log[l] = 1u; o->n[l] = 0u; }
  for (uint32_t i = 0; i < fn->nval; i++) for (unsigned l = l0; l < l1; l++) V(i, l) = 0;
  for (int step = 0;; step++) {
    if (step >= SIM_STEPS) { o->over = 1; return; }
    const V2Block *bk = &fn->blocks[b];
    for (uint32_t k = 0; k < bk->nphi; k++) {
      const V2Inst *p = &fn->insts[bk->phis[k]];
      if (p->flags & V2_F_DEAD) continue;
      for (uint32_t j = 0; j < p->nargs; j++) if (fn->phi_blks[p->arg_off + j] == from) { for (unsigned l = l0; l < l1; l++) s->next[(size_t)k * SIM_LANES + l] = V(fn->args[p->arg_off + j], l); break; }
    }
    for (uint32_t k = 0; k < bk->nphi; k++) { const V2Inst *p = &fn->insts[bk->phis[k]]; if (!(p->flags & V2_F_DEAD)) for (unsigned l = l0; l < l1; l++) V(p->dst, l) = s->next[(size_t)k * SIM_LANES + l]; }
    int32_t to = bk->nsucc ? bk->succ[0] : -1;
    for (uint32_t k = 0; k < bk->ninst; k++) {
      const V2Inst *in = &fn->insts[bk->insts[k]];
      const V2Val *av = fn->args + in->arg_off;
      if ((in->flags & V2_F_DEAD) || in->kind == V2_OP_NOP || in->kind == V2_OP_PHI) continue;
      uint64_t mask = 0, first = 0;
      const int kept = s->keep && s->keep[in->id] == 1u, four = s->keep && s->keep[in->id] == 2u;
      if (in->kind == V2_OP_ANY || in->kind == V2_OP_BALLOT) for (unsigned l = l0; l < l1; l++) mask |= (V(av[0], l) & 1u) << l;
      if (kept) {
        if (asks >= SIM_ASKS) { o->over = 1; return; }
        if (lane < 0) { s->ans[asks] = mask != 0; s->own[asks] = mask; s->nans = asks + 1u; }
        else { if (asks >= s->nans || ((s->own[asks] >> lane) & 1u) != (mask != 0)) { o->log[lane] = 0u; o->odd++; return; } mask = s->ans[asks]; }   // asked another question than its neighbours
        asks++;
      }
      if (in->kind == V2_OP_READFIRSTLANE) {
        unsigned f = l0;
        for (unsigned l = l0; l < l1; l++) if (in->nargs < 2u || (V(av[1], l) & 1u)) { f = l; break; }
        first = V(av[0], f);
      }
      if (lane < 0 && in->kind == V2_OP_BARRIER) s->turn++;
      if (lane < 0 && in->kind == V2_OP_LDS_OP) simPlaces(s, in, s->lanes);
      const int near = four || in->kind == V2_OP_WQM || (in->kind == V2_OP_DPP && !(in->aux1 & 1u) && ((in->aux0 >> 8) & 511u) < 0x100u);
      const int whole = s->self && simCrosses(in) && !s->self[in->id];
      if (whole && told >= SIM_TOLD) { o->over = 1; return; }
      if (whole && lane >= 0 && (told >= s->ntold || s->tid[told] != in->id)) { o->log[lane] = 0u; return; }   // it comes to something else than the others wait at
      if (near && s->self) {   // the values of the four; a lane alone gets its answer below
        if (lane < 0) for (unsigned l = l0; l < l1; l++) s->near[(size_t)in->id * SIM_LANES + l] = (uint32_t)V(av[0], l) | (uint64_t)(in->nargs < 2u || (V(av[1], l) & 1u)) << 32;
      } else if (near) {   // the lane reads what its neighbours had in the whole wave; alone it must have had the same for them
        if (lane < 0 ? s->was[in->id]++ != 0u : (s->came[in->id] >> lane & 1u) != 0u) { o->over = 1; return; }   // in a loop: not looked at
        for (unsigned l = l0; l < l1; l++) {
          const uint64_t have = (uint32_t)V(av[0], l) | (uint64_t)(in->nargs < 2u || (V(av[1], l) & 1u)) << 32;
          if (lane < 0) s->near[(size_t)in->id * SIM_LANES + l] = have;
          else { s->came[in->id] |= 1ull << l; if (!s->was[in->id] || s->near[(size_t)in->id * SIM_LANES + l] != have) { o->log[l] = 0u; return; } }
        }
        if (four && lane >= 0) { mask = 0; for (unsigned j = 0; j < 4u; j++) mask |= s->near[(size_t)in->id * SIM_LANES + (l0 & ~3u) + j] & 1u; }
      }
      for (unsigned l = l0; l < l1; l++) {
        uint64_t a[24], r = 0; uint32_t w;
        const uint32_t n = in->nargs < 24u ? in->nargs : 24u;
        for (uint32_t j = 0; j < 3u; j++) a[j] = 0;
        for (uint32_t j = 0; j < n; j++) a[j] = V(av[j], l);
        switch (in->kind) {
          case V2_OP_PARAM: {
            uint32_t axis = 3u, pack = 0;
            for (uint32_t q = 0; in->reg >= 256u && q < fn->c->p->ninit; q++) {
              const gpuInit *g = &fn->c->p->init[q];
              if (g->vgpr && in->reg - 256u >= g->reg && in->reg - 256u < (uint32_t)g->reg + g->count) { if (g->kind == GPU_IN_LOCAL_ID) axis = g->index + in->reg - 256u - g->reg; pack = g->kind == GPU_IN_LOCAL_ID_PACKED; break; }
            }
            const uint32_t gx = fn->c->p->group[0] ? fn->c->p->group[0] : 1u, gy = fn->c->p->group[1] ? fn->c->p->group[1] : 1u, le = s->alike ? l - l % s->alike : l, t = s->group * SIM_LANES + le;
            const uint32_t id[3] = {t % gx, t / gx % gy, t / gx / gy};
            r = pack ? id[0] | id[1] << 10 | id[2] << 20 : axis < 3u ? id[axis] : simCut(s, simMix(simMix(s->seed, 1000u + in->reg), in->reg < 256u ? 0u : le + 1u), in->type);
            break;
          }
          case V2_OP_CONST: r = in->type == V2_T_BOOL ? in->imm64 != 0 : in->type == V2_T_U64 ? in->imm64 : (uint32_t)in->imm64; break;
          case V2_OP_NONHELPER: r = 1; break;
          case V2_OP_TABLE: if (!s->table || a[0] > 31u) { o->log[l] = 0u; return; } r = s->table[in->aux0][a[0]]; break;
          case V2_OP_WQM: case V2_OP_DPP: if (near) {
            const uint64_t *q = s->near + (size_t)in->id * SIM_LANES + (l & ~3u);
            if (in->kind == V2_OP_WQM) { for (unsigned j = 0; j < 4u; j++) r |= q[j] & 1u; break; }
            const uint64_t x = q[(in->aux0 >> (8u + 2u * (l & 3u))) & 3u];
            r = (x >> 32) || (in->aux1 & 2u) ? (uint32_t)x : 0u; break;
          }
            r = simCut(s, simMix(simMix(s->seed, in->id), l + 1u), in->type); break;
          case V2_OP_PSEL: case V2_OP_SELECT: r = (a[0] & 1u) ? a[1] : a[2]; break;
          case V2_OP_COPY: case V2_OP_BITCAST: r = a[0]; break;
          case V2_OP_PACK2: r = (uint32_t)a[0] | a[1] << 32; break; case V2_OP_EXTRACT_LO: r = (uint32_t)a[0]; break; case V2_OP_EXTRACT_HI: r = a[0] >> 32; break;
          case V2_OP_BOOL_NOT: r = !a[0]; break; case V2_OP_BOOL_AND: r = a[0] & a[1]; break; case V2_OP_BOOL_OR: r = a[0] | a[1]; break; case V2_OP_BOOL_XOR: r = a[0] ^ a[1]; break;
          case V2_OP_BOOL_ANDN2: r = a[0] & !a[1]; break; case V2_OP_BOOL_ORN2: r = a[0] | !a[1]; break; case V2_OP_BOOL_NAND: r = !(a[0] & a[1]); break; case V2_OP_BOOL_NOR: r = !(a[0] | a[1]); break;
          case V2_OP_BOOL_XNOR: r = a[0] == a[1]; break;
          case V2_OP_ANY: r = mask != 0; break;
          case V2_OP_BALLOT: r = in->type == V2_T_U64 ? mask : (uint32_t)mask; break;
          case V2_OP_READFIRSTLANE: r = first; break;
          case V2_OP_CMP: r = simCompare(s, in, a); break;
          case V2_OP_MBCNT: r = (in->aux0 & 2u) ? ((in->aux0 & 1u) ? (l > 32u ? l - 32u : 0u) : (l < 32u ? l : 32u)) + (uint32_t)a[1] : simCut(s, simMix(simMix(s->seed, l), a[0]), in->type); r = (uint32_t)r; break;
          case V2_OP_MASK_BIT: r = in->nargs > 1u ? (a[l >> 5] >> (l & 31u)) & 1u : (a[0] >> l) & 1u; break;
          case V2_OP_SALU: case V2_OP_VALU:
            if (simWhole(s, in, a, &w)) { r = in->kind == V2_OP_SALU && in->aux1 ? w != 0u : w; if (in->kind == V2_OP_SALU && in->aux1 && strncmp(s->name[in->id], "s_bcnt", 6) && in->aux0 < 0x1000u) r = (simMix(simMix(s->seed, in->aux0), a[0] * 5u + a[1]) >> 5) & 1u; break; }
            // fall through
          default: {
            const int number = in->kind == V2_OP_RESULT_PART || in->kind == V2_OP_VALU || in->kind == V2_OP_SALU;   // there aux0 is which part or which operation, and may equal the place by chance
            const uint32_t place = s->across && !number && ((in->src_op != UINT32_MAX && in->aux0 == in->src_op) || in->kind == V2_OP_SMEM_LOAD || in->kind == V2_OP_CB_LOAD || in->kind == V2_OP_WB_LOAD) ? 1u : 0u;   // aux0 is where the instruction stands: another program has it elsewhere, so its name counts instead. For a scalar load it is how many words come, and the first is the same however many follow
            // A load through four numbers is the load through the descriptor made of them ahead of time (LOAD_BD): which of the two it is hangs on the code around it.
            const uint32_t whole4 = s->across && in->kind == V2_OP_BUF_LOAD && n > 4u ? 3u : 0u, kind = whole4 ? (uint32_t)V2_OP_BD_LOAD : in->kind;
            if (whole4) { uint64_t bd = simMix(simMix(s->seed, V2_OP_LOAD_BD * 65536u), 0u); for (uint32_t j = 0; j < 4u; j++) bd = simMix(bd, a[j]); a[3] = simCut(s, bd, V2_T_RAWBUF); }
            if (s->across && in->kind == V2_OP_VALU && (in->aux0 == s->fmac || in->aux0 == s->fma) && in->aux1 == 0x30c30u && a[1] < a[0]) { const uint64_t t = a[0]; a[0] = a[1]; a[1] = t; }   // two factors without a sign or an absolute value of their own: a * b is b * a
            uint64_t h = simMix(simMix(s->seed, kind * 65536u + (in->kind == V2_OP_RESULT_PART ? in->aux0 : in->kind == V2_OP_IMG_OP || in->kind == V2_OP_LDS_OP || place ? 0u : s->across && in->kind == V2_OP_VALU && in->aux0 == s->fmac ? s->fma : in->aux0)), in->aux1 ^ (!s->across ? in->imm64 : in->kind == V2_OP_MUL_LEGACY ? in->imm64 & ~(3ull << 16) : in->kind == V2_OP_VALU && in->aux0 == s->fmac ? in->imm64 & ~(1ull << 13) : in->imm64));   // those two bits: which zero guards the code around it makes needless
            if (s->across && in->src_op < fn->c->nop && ((place && in->aux0 == in->src_op) || in->kind == V2_OP_IMG_OP || in->kind == V2_OP_LDS_OP)) for (const char *q = fn->c->op[in->src_op].i.row->name; *q; q++) h = simMix(h, (uint8_t)*q);
            const int fx = (in->flags & V2_F_SIDE_FX) != 0, on = !(in->flags & V2_F_HAS_EXEC) || (n && (a[n - 1u] & 1u));
            for (uint32_t j = whole4; j < n - ((in->flags & V2_F_HAS_EXEC) != 0); j++) h = simMix(h, a[j]);
            if (in->kind == V2_OP_BRANCH || in->kind == V2_OP_JUMP || in->kind == V2_OP_FENCE || in->kind == V2_OP_END) break;
            if (fx && on) { o->log[l] = simMix(simMix(o->log[l], s->across ? in->kind : in->id), h); o->n[l]++; h = simMix(h, l + 1u); }   // what an atomic gives back is a lane's own
            r = on ? simCut(s, h, in->type) : 0u;
          }
        }
        if (s->self && s->self[in->id] && lane >= 0 && r != s->wave[in->id]) s->parted++;
        if (whole) {
          const int masked = (in->flags & V2_F_HAS_EXEC) || ((in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_DPP) && n > 1u);   // a lane that is off brings nothing but that
          const uint32_t m = (in->flags & V2_F_HAS_EXEC) ? n - 1u : 1u;
          const size_t at = (size_t)told * SIM_LANES + l;
          uint64_t h = 1u;
          if (!masked || (a[m] & 1u)) for (uint32_t j = 0; j < n; j++) h = simMix(h, a[j]);
          if (lane < 0) { s->tin[at] = h; s->tout[at] = r; s->tid[told] = in->id; }
          else { if (s->tin[at] != h) { o->log[l] = 0u; return; } r = s->tout[at]; }
        }
        if (in->dst < fn->nval) {
          V(in->dst, l) = r;
          if (s->ranged && (in->type == V2_T_U32 || in->type == V2_T_I32)) {
            if (!s->ranged[in->dst]) { s->ranged[in->dst] = 1u; s->range[in->dst] = dxRange(fn, in->dst); }
            const DxRange g = s->range[in->dst];
            if (((uint32_t)r < g.lo || (uint32_t)r > g.hi || ((uint32_t)r & ~g.bits)) && !s->out_of_range++) s->range_at = in->dst;
          }
        }
      }
      if (whole) { told++; if (lane < 0) s->ntold = told; }
      if (lane < 0 && in->kind == V2_OP_ANY) s->wave[in->id] = mask != 0;
      if (in->kind == V2_OP_BRANCH) {
        const unsigned c = (unsigned)(V(av[0], l0) & 1u);
        for (unsigned l = l0; l < l1; l++) if ((V(av[0], l) & 1u) != c) o->odd++;   // a branch the lanes do not take together: not a program of ours
        to = bk->succ[(c != 0u) ^ (in->aux0 != 0u) ? 0 : 1];
      }
      if (in->kind == V2_OP_END) to = -1;
    }
    if (to < 0) { if (s->self && lane >= 0 && told != s->ntold) o->log[lane] = 0u; return; }   // it does not come to all the others wait at
    from = b; b = (uint32_t)to;
  }
#undef V
}

typedef struct { unsigned runs, same, differ, over, odd, writes, range, met; int lane; uint32_t range_at; uint64_t parted; } SimTally;
static SimTally simCheckBoth(const V2Func *fn, const uint8_t *keep, const uint8_t *self, unsigned runs, uint64_t seed) {
  static const uint32_t few[] = {2u, 3u, 2u, 5u, 1u, 0u, 9u, 70u};
  SimTally t = {.lane = -1};
  Sim s = {.fn = fn, .keep = keep, .self = self};
  if (self) { s.tid = calloc(SIM_TOLD, 4u); s.tin = calloc((size_t)SIM_TOLD * SIM_LANES, 8u); s.tout = calloc((size_t)SIM_TOLD * SIM_LANES, 8u); if (!s.tid || !s.tin || !s.tout) abort(); }
  s.place = calloc(16384u, sizeof *s.place); if (!s.place) abort();
  s.wave = calloc(fn->ninst + 1u, 8u); if (!s.wave) abort();
  const size_t nv = ((size_t)fn->nval + 1u) * SIM_LANES;
  s.v = calloc(nv, 8u); s.next = calloc(((size_t)fn->nval + 1u) * SIM_LANES, 8u); s.ans = calloc(SIM_ASKS, 1u); s.own = calloc(SIM_ASKS, 8u); s.name = calloc(fn->ninst + 1u, sizeof *s.name);
  s.ranged = calloc(fn->nval + 1u, 1u); s.range = calloc(fn->nval + 1u, sizeof *s.range);
  s.near = calloc(((size_t)fn->ninst + 1u) * SIM_LANES, 8u); s.came = calloc(fn->ninst + 1u, 8u); s.was = calloc(fn->ninst + 1u, 1u); if (!s.near || !s.came || !s.was) abort();
  if (!s.v || !s.next || !s.ans || !s.own || !s.name || !s.ranged || !s.range) abort();
  for (uint32_t i = 0; i < fn->ninst; i++) { const V2Inst *in = &fn->insts[i]; s.name[i] = in->kind == V2_OP_SALU && in->aux0 < (uint32_t)V2_NSCALAR_ROWS ? v2ScalarRows[in->aux0].name : in->kind == V2_OP_VALU && in->aux0 < (uint32_t)V2_NVECTOR_ROWS ? v2VectorRows[in->aux0].name : ""; }
  const gpuProgram *p = fn->c->p; const uint32_t threads = (p->group[0] ? p->group[0] : 1u) * (p->group[1] ? p->group[1] : 1u) * (p->group[2] ? p->group[2] : 1u);
  const uint32_t wave = fn->wave64 ? 64u : 32u;
  for (unsigned r = 0; r < runs; r++) {
    SimOut a = {.over = 0}, b = {.over = 0};
    s.few = few[r % 8u]; s.seed = simMix(seed, r + 1u); s.lanes = threads < wave ? threads : wave; s.group = fn->wave64 && threads > 64u ? r % (threads / 64u) : 0u; s.nans = 0; s.ntold = 0; memset(s.came, 0, ((size_t)fn->ninst + 1u) * 8u); memset(s.was, 0, fn->ninst + 1u);
    s.turn++; simRun(&s, -1, &a); t.runs++;
    if (a.over || a.odd) { t.over += a.over != 0; t.odd += a.odd != 0; continue; }
    int bad = -1;
    for (unsigned l = 0; bad < 0 && l < s.lanes; l++) { simRun(&s, (int)l, &b); if (b.over || a.log[l] != b.log[l] || a.n[l] != b.n[l]) bad = (int)l; t.writes += a.n[l]; }
    int alone = 0;   // a lane that came to a neighbour read or a question of the four without the other three
    for (uint32_t i = 0; bad < 0 && i < fn->ninst; i++) for (unsigned l = 0; l < s.lanes; l += 4u) { const unsigned who = (unsigned)(s.came[i] >> l) & 15u; if (who && who != 15u) { alone = 1; bad = (int)l; } }
    if (alone) { t.differ++; t.lane = bad; continue; }
    if (bad < 0) t.same++; else {
      if (!t.differ++ && getenv("LANE_SIM_SHOW")) {   // the values that come out different for that lane though nothing they are made of did (programs without loops)
        uint64_t *w = calloc(fn->nval + 1u, 8u); uint8_t *sw = calloc(fn->nval + 1u, 1u); if (!w || !sw) abort();
        simRun(&s, -1, &a); for (uint32_t i = 0; i < fn->nval; i++) w[i] = s.v[(size_t)i * SIM_LANES + (unsigned)bad];
        simRun(&s, bad, &b);
        for (uint32_t i = 0; i < fn->nval; i++) sw[i] = w[i] != s.v[(size_t)i * SIM_LANES + (unsigned)bad];
        for (uint32_t i = 0; i < fn->nval; i++) if (sw[i]) { const V2Inst *in = &fn->insts[fn->def_inst[i]]; int made = 0; for (uint32_t j = 0; j < in->nargs; j++) made |= sw[fn->args[in->arg_off + j]]; if (!made) printf("  value %u kind %u block %u: %llx in the wave, %llx alone\n", i, in->kind, in->block, (unsigned long long)w[i], (unsigned long long)s.v[(size_t)i * SIM_LANES + (unsigned)bad]); }
        free(w); free(sw);
      }
      t.lane = bad;
    }
  }
  t.range = s.out_of_range; t.range_at = s.range_at; t.parted = s.parted; t.met = s.met;
  free(s.place);
  free(s.tid); free(s.tin); free(s.tout); free(s.wave);
  free(s.near); free(s.came); free(s.was); free(s.v); free(s.next); free(s.ans); free(s.own); free(s.name); free(s.ranged); free(s.range);
  return t;
}
__attribute__((unused)) static SimTally simCheck(const V2Func *fn, const uint8_t *keep, unsigned runs, uint64_t seed) { return simCheckBoth(fn, keep, NULL, runs, seed); }

// The memory simRun needs for a program, all of it: a test that fills a Sim itself takes it here, so that a new array can't be missing in one of them.
__attribute__((unused)) static void simTake(Sim *s, const V2Func *fn) {
  const size_t nv = ((size_t)fn->nval + 1u) * SIM_LANES, ni = (size_t)fn->ninst + 1u;
  s->fn = fn;
  s->v = calloc(nv, 8u); s->next = calloc(nv, 8u); s->name = calloc(ni, sizeof *s->name); s->wave = calloc(ni, 8u); s->near = calloc(ni * SIM_LANES, 8u); s->came = calloc(ni, 8u); s->was = calloc(ni, 1u);
  s->place = calloc(16384u, sizeof *s->place); s->ans = calloc(SIM_ASKS, 1u); s->own = calloc(SIM_ASKS, 8u);
  if (!s->v || !s->next || !s->name || !s->wave || !s->near || !s->came || !s->was || !s->place || !s->ans || !s->own) abort();
  for (uint32_t i = 0; i < fn->ninst; i++) { const V2Inst *in = &fn->insts[i]; s->name[i] = in->kind == V2_OP_SALU && in->aux0 < (uint32_t)V2_NSCALAR_ROWS ? v2ScalarRows[in->aux0].name : in->kind == V2_OP_VALU && in->aux0 < (uint32_t)V2_NVECTOR_ROWS ? v2VectorRows[in->aux0].name : ""; }
}
__attribute__((unused)) static void simDrop(Sim *s) { free(s->v); free(s->next); free(s->name); free(s->wave); free(s->near); free(s->came); free(s->was); free(s->place); free(s->ans); free(s->own); }

// What every lane writes with all lanes together, for `runs` made-up inputs: for holding two programs against each other. The same seed gives both the same inputs, as those hang on the registers alone.
__attribute__((unused)) static void simWave(const V2Func *fn, unsigned runs, uint64_t seed, SimOut *out) {
  static const uint32_t few[] = {2u, 3u, 2u, 5u, 1u, 0u, 9u, 70u};
  Sim s = {.fn = fn, .across = 1};
  for (uint32_t k = 0; k < (uint32_t)V2_NVECTOR_ROWS; k++) { if (!strcmp(v2VectorRows[k].name, "v_fmac_f32")) s.fmac = k; if (!strcmp(v2VectorRows[k].name, "v_fma_f32")) s.fma = k; }
  simTake(&s, fn); const size_t ni = (size_t)fn->ninst + 1u;
  const gpuProgram *p = fn->c->p; const uint32_t threads = (p->group[0] ? p->group[0] : 1u) * (p->group[1] ? p->group[1] : 1u) * (p->group[2] ? p->group[2] : 1u), wave = fn->wave64 ? 64u : 32u;
  for (unsigned r = 0; r < runs; r++) {
    memset(&out[r], 0, sizeof out[r]); memset(s.came, 0, ni * 8u); memset(s.was, 0, ni);
    s.few = few[r % 8u]; s.seed = simMix(seed, r + 1u); s.lanes = threads < wave ? threads : wave; s.group = fn->wave64 && threads > 64u ? r % (threads / 64u) : 0u; s.turn++;
    simRun(&s, -1, &out[r]);
  }
  simDrop(&s);
}
