// Three passes of the shader translator that lower the number of live values, CPU only. 1. dxilLocalCse: equal pure instructions in one block become
// one (operands of commutative integer ops in either order), none across blocks, no memory reads (LDS), a PHI operand is redirected, a second run
// changes nothing, and the module still serializes. 2. gpuc2Optimize: a PHI arm that arrives on the skip edge of `if (any(m))` is seen only by lanes
// with !m; when the PHI is needed only under m, the arm is dead and the PHI goes. With a branch on a uniform condition the arm stays. 3.
// gpuc2Optimize, v_mul_legacy: a product whose sign of zero only reaches a float == 0 through a PHI loses its guard (mode 1); one that is stored
// keeps it.
#include "compile/gpuc.h"
#include "v2/v2.h"
#include "v2/tables2.h"
#include "backend/dxil_bc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// 1. DXIL value numbering
static DxVal tid(DxilMod *m) {
  DxVal a[2] = { dxilConstI32(m, 93u), dxilConstI32(m, 0u) };   // dx.op.threadId(93, 0)
  return dxilCall(m, DX_FN_THREAD_ID, a, 2u);
}
static DxVal gid(DxilMod *m) {
  DxVal a[2] = { dxilConstI32(m, 94u), dxilConstI32(m, 0u) };   // dx.op.groupId(94, 0)
  return dxilCall(m, DX_FN_GROUP_ID, a, 2u);
}

static void testDxilLvn(void) {
  DxilMod *m = dxilModCreate(32u, 1u, 1u, 32u);
  CHECK(m != NULL, "dxilModCreate");
  if (!m) return;
  CHECK(dxilSetLdsWords(m, 64u) == 0, "lds");
  uint32_t b0 = dxilAddBlock(m), b1 = dxilAddBlock(m), b2 = dxilAddBlock(m);
  dxilSetBlock(m, b0);
  DxVal five = dxilConstI32(m, 5u), seven = dxilConstI32(m, 7u), zero = dxilConstI32(m, 0u);
  // b0: t = tid; a = t + 5; b = 5 + t (same value, commuted); c = t + 7 (different); two equal compares;
  //     two LDS loads of the same word with a store between them (memory: never merged); g = gid * 5 (uniform).
  DxVal t = tid(m);
  DxVal t2 = tid(m);                                           // duplicate dx.op.threadId -> merged
  DxVal a = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, t, five, 0u);
  DxVal b = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, five, t2, 0u); // == a after t2 -> t and commutation
  DxVal c = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, t, seven, 0u);
  DxVal k0 = dxilCmp(m, DX_ICMP_EQ, a, zero);
  DxVal k1 = dxilCmp(m, DX_ICMP_EQ, b, zero);                  // == k0
  DxVal l0 = dxilLdsLoad(m, t);
  dxilLdsStore(m, t, c);
  DxVal l1 = dxilLdsLoad(m, t);                                // memory read after a store: kept
  DxVal g = dxilBinop(m, DX_TY_I32, DX_BIN_MUL, gid(m), five, 0u);
  DxVal s0 = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, l0, l1, 0u);
  DxVal ks = dxilSelect(m, DX_TY_I32, k1, s0, g);
  dxilLdsStore(m, zero, ks);
  dxilCondBr(m, k0, b1, b2);
  // b1: t + 5 again (lane-varying, other block: kept); gid * 5 again (uniform, but another block: kept).
  dxilSetBlock(m, b1);
  DxVal a1 = dxilBinop(m, DX_TY_I32, DX_BIN_ADD, t, five, 0u);
  DxVal g1 = dxilBinop(m, DX_TY_I32, DX_BIN_MUL, gid(m), five, 0u);
  dxilLdsStore(m, a1, g1);
  dxilBr(m, b2);
  dxilSetBlock(m, b2);
  DxVal p = dxilPhi(m, DX_TY_I32);
  dxilPhiAdd(m, p, a1, b1);
  dxilPhiAdd(m, p, b, b0);                                     // PHI operand rewritten to a
  dxilLdsStore(m, seven, p);
  dxilRetVoid(m);
  uint32_t removed = 0u;
  CHECK(dxilLocalCse(m, &removed) == 0, "dxilLocalCse rc");
  // merged: t2 (threadId), b (commuted add), k1 (compare), the 2nd and 3rd LDS address of word t (the address is
  // pure, the loads behind it are not)
  CHECK(removed == 5u, "dxilLocalCse removed %u, expected 5", removed);
  uint32_t again = 99u;
  CHECK(dxilLocalCse(m, &again) == 0 && again == 0u, "second dxilLocalCse removed %u, expected 0 (idempotent)", again);
  uint8_t *blob = NULL; size_t len = 0u;
  CHECK(dxilSerialize(m, &blob, &len) == 0 && blob && len > 0u, "dxilSerialize after LVN");
  free(blob);
  dxilModFree(m);
}

// 2/3. V2 IR fixtures
// Diamond-less "if": b0 -> {b1, b2}, b1 -> b2. b0 ends in BRANCH(cond) with succ[0] = b1 (taken), succ[1] = b2 (skip).
typedef struct { V2Func fn; C *c; gpuProgram *p; } Fix;

static int fixInit(Fix *f) {
  memset(f, 0, sizeof *f);
  f->c = calloc(1u, sizeof *f->c);
  f->p = calloc(1u, sizeof *f->p);
  if (!f->c || !f->p) return 0;
  f->p->stage = GPU_COMPUTE;
  f->p->group[0] = 32u; f->p->group[1] = 1u; f->p->group[2] = 1u;
  f->p->flags = GPU_F_WAVE32;
  f->c->p = f->p;
  f->c->fastMath = 1;
  v2FuncInit(&f->fn, f->c);
  V2Func *fn = &f->fn;
  fn->nblock = 3u;
  fn->blocks = calloc(3u, sizeof *fn->blocks);
  fn->rpo = malloc(3u * sizeof *fn->rpo);
  if (!fn->blocks || !fn->rpo) return 0;
  fn->nrpo = 3u; fn->reducible = 1;
  static const int32_t idom[3] = { -1, 0, 0 };
  for (uint32_t b = 0; b < 3u; b++) {
    V2Block *vb = &fn->blocks[b];
    vb->id = b; vb->idom = idom[b]; vb->ipdom = -1; vb->rpo = (int32_t)b; vb->reachable = 1u;
    vb->path_bdd = BDD_TRUE; vb->entry_exec = BDD_NONE;
    vb->succ[0] = vb->succ[1] = -1;
    fn->rpo[b] = b;
  }
  fn->blocks[0].nsucc = 2u; fn->blocks[0].succ[0] = 1; fn->blocks[0].succ[1] = 2;
  fn->blocks[1].nsucc = 1u; fn->blocks[1].succ[0] = 2;
  fn->blocks[1].preds = malloc(sizeof(uint32_t)); fn->blocks[1].preds[0] = 0u; fn->blocks[1].npred = fn->blocks[1].cap_pred = 1u;
  fn->blocks[2].preds = malloc(2u * sizeof(uint32_t)); fn->blocks[2].preds[0] = 1u; fn->blocks[2].preds[1] = 0u;
  fn->blocks[2].npred = fn->blocks[2].cap_pred = 2u;
  return !fn->oom;
}
static void fixFree(Fix *f) { v2FuncFree(&f->fn); free(f->c); free(f->p); }

static V2Val vparam(V2Func *fn, uint16_t vreg) {
  uint32_t id = v2EmitInst(fn, 0u, UINT32_MAX, V2_OP_PARAM, V2_T_U32, 0u, vreg, NULL, 0u);
  fn->insts[id].aux0 = vreg;
  fn->insts[id].uni = V2_UNI_DIV;
  fn->uses_v[vreg - 256u] = 1u;
  return fn->insts[id].dst;
}
static V2Val v2e(V2Func *fn, uint32_t blk, V2Kind k, V2Type ty, uint16_t fl, const V2Val *a, uint8_t n, uint8_t uni) {
  uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, k, ty, fl, 0u, a, n);
  if (id == UINT32_MAX) return V2_VAL_NONE;
  fn->insts[id].uni = uni;
  return fn->insts[id].dst;
}
#define SEL6(k) (6u << ((k) * 6u + 3u))   // operand k: full 32-bit source (v2ModSel == 6), no neg/abs
static V2Val fcmpEqZero(V2Func *fn, uint32_t blk, V2Val x) {
  V2Val a[2] = { x, v2ConstU32(fn, 0u, 0u) };
  V2Val v = v2e(fn, blk, V2_OP_CMP, V2_T_BOOL, 0u, a, 2u, V2_UNI_DIV);
  V2Inst *in = &fn->insts[fn->def_inst[v]];
  in->aux0 = V2_CMP_EQ;
  in->aux1 = (uint32_t)'f' | ((SEL6(0) | SEL6(1)) << 8);
  return v;
}
static V2Val ucmpLt(V2Func *fn, uint32_t blk, V2Val x, V2Val y) {
  V2Val a[2] = { x, y };
  V2Val v = v2e(fn, blk, V2_OP_CMP, V2_T_BOOL, 0u, a, 2u, V2_UNI_DIV);
  V2Inst *in = &fn->insts[fn->def_inst[v]];
  in->aux0 = V2_CMP_LT;
  in->aux1 = (uint32_t)'u' | ((SEL6(0) | SEL6(1)) << 8);
  return v;
}
static V2Val mulLeg(V2Func *fn, uint32_t blk, V2Val x, V2Val y) {
  V2Val a[2] = { x, y };
  V2Val v = v2e(fn, blk, V2_OP_MUL_LEGACY, V2_T_U32, V2_F_PURE_ALU, a, 2u, V2_UNI_DIV);
  fn->insts[fn->def_inst[v]].aux1 = SEL6(0) | SEL6(1);
  fn->stat_mulleg_in++;
  return v;
}
static uint32_t store(V2Func *fn, uint32_t blk, V2Val lo, V2Val hi, V2Val val, V2Val exec) {
  V2Val a[4] = { lo, hi, val, exec };
  uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, V2_OP_GLOBAL_STORE, V2_T_VOID, V2_F_SIDE_FX | V2_F_HAS_EXEC, 0u, a, 4u);
  fn->insts[id].aux1 = 1u;   // one dword
  return id;
}
static void term(V2Func *fn, uint32_t blk, V2Kind k, V2Val cond, uint32_t invert) {
  uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, k, V2_T_VOID, 0u, 0u, &cond, cond == V2_VAL_NONE ? 0u : 1u);
  fn->insts[id].aux0 = invert;
}
static const V2Inst *live(const V2Func *fn, uint32_t id) {
  return (fn->insts[id].flags & V2_F_DEAD) ? NULL : &fn->insts[id];
}
static V2Val storeVal(const V2Func *fn, uint32_t store_id) { return fn->args[fn->insts[store_id].arg_off + 2u]; }

// 2. b0: x, y, m = x < y; BRANCH(any(m)) -> b1 / skip b2.  b1: v = PSEL(m, y, x).  b2: p = PHI(v@b1, x@b0);
//    store p under exec m.  The skip arm x is only observed on !m lanes, none of which are demanded.
static void testPhiEdge(int any_branch) {
  Fix f;
  if (!fixInit(&f)) { CHECK(0, "fixture oom"); fixFree(&f); return; }
  V2Func *fn = &f.fn;
  V2Val x = vparam(fn, 256u), y = vparam(fn, 257u), lo = vparam(fn, 258u), hi = vparam(fn, 259u);
  V2Val m = ucmpLt(fn, 0u, x, y);
  V2Val cond;
  if (any_branch) {
    cond = v2e(fn, 0u, V2_OP_ANY, V2_T_BOOL, V2_F_UNIFORM_OP, &m, 1u, V2_UNI_WAVE);
  } else {
    uint32_t id = v2EmitInst(fn, 0u, UINT32_MAX, V2_OP_PARAM, V2_T_BOOL, V2_F_UNIFORM_OP, 1u, NULL, 0u);
    fn->insts[id].aux0 = 1u; fn->insts[id].uni = V2_UNI_WAVE;   // uniform SGPR condition, unrelated to m
    cond = fn->insts[id].dst;
  }
  term(fn, 0u, V2_OP_BRANCH, cond, 0u);
  V2Val ps[3] = { m, y, x };
  V2Val v = v2e(fn, 1u, V2_OP_PSEL, V2_T_U32, 0u, ps, 3u, V2_UNI_DIV);
  term(fn, 1u, V2_OP_JUMP, V2_VAL_NONE, 0u);
  V2Val pa[2] = { v, x };
  uint32_t pb[2] = { 1u, 0u };
  uint32_t phi = v2EmitPhi(fn, 2u, V2_T_U32, 256u, pa, pb, 2u);
  uint32_t st = store(fn, 2u, lo, hi, fn->insts[phi].dst, m);
  term(fn, 2u, V2_OP_END, V2_VAL_NONE, 0u);
  char err[256] = "";
  CHECK(gpuc2Verify(fn, err, sizeof err) == 0, "fixture verify: %s", err);
  gpuc2Optimize(fn);
  err[0] = 0;
  CHECK(!fn->oom && gpuc2Verify(fn, err, sizeof err) == 0, "post-opt verify: %s", err);
  if (any_branch) {
    CHECK(fn->stat_phi_arm_elim >= 1u, "any-branch: phi_arm_elim=%u, expected >= 1", fn->stat_phi_arm_elim);
    CHECK(live(fn, phi) == NULL, "any-branch: PHI still live");
    CHECK(storeVal(fn, st) == y, "any-branch: store value v%u, expected y=v%u", storeVal(fn, st), y);
  } else {
    CHECK(fn->stat_phi_arm_elim == 0u, "uniform-branch: phi_arm_elim=%u, expected 0", fn->stat_phi_arm_elim);
    CHECK(live(fn, phi) != NULL, "uniform-branch: PHI removed");
  }
  fixFree(&f);
}

// 3. b0: x, y; q0 = mul_legacy(x, 2.0); r = mul_legacy(y, 2.0) stored as is; BRANCH(any(x<y)).
//    b1: q1 = mul_legacy(y, 2.0). b2: q = PHI(q1, q0); z = (q == 0.0); store y under exec z; store r.
//    q0 / q1: zero sign reaches only `== 0.0` through the PHI -> plain multiply (mode 1).  r: stored -> guarded.
static uint32_t mlMode(const V2Func *fn, V2Val v) { return (uint32_t)((fn->insts[fn->def_inst[v]].imm64 >> 16) & 3u); }
static void testZeroSign(void) {
  Fix f;
  if (!fixInit(&f)) { CHECK(0, "fixture oom"); fixFree(&f); return; }
  V2Func *fn = &f.fn;
  V2Val x = vparam(fn, 256u), y = vparam(fn, 257u), lo = vparam(fn, 258u), hi = vparam(fn, 259u);
  V2Val two = v2ConstU32(fn, 0u, 0x40000000u);
  V2Val q0 = mulLeg(fn, 0u, x, two);
  V2Val r = mulLeg(fn, 0u, y, two);
  V2Val m = ucmpLt(fn, 0u, x, y);
  V2Val any = v2e(fn, 0u, V2_OP_ANY, V2_T_BOOL, V2_F_UNIFORM_OP, &m, 1u, V2_UNI_WAVE);
  term(fn, 0u, V2_OP_BRANCH, any, 0u);
  V2Val q1 = mulLeg(fn, 1u, y, two);
  term(fn, 1u, V2_OP_JUMP, V2_VAL_NONE, 0u);
  V2Val pa[2] = { q1, q0 };
  uint32_t pb[2] = { 1u, 0u };
  uint32_t phi = v2EmitPhi(fn, 2u, V2_T_U32, 260u, pa, pb, 2u);
  V2Val z = fcmpEqZero(fn, 2u, fn->insts[phi].dst);
  V2Val tru = v2ConstBool(fn, 0u, true);
  store(fn, 2u, lo, hi, y, z);
  store(fn, 2u, lo, hi, r, tru);
  term(fn, 2u, V2_OP_END, V2_VAL_NONE, 0u);
  char err[256] = "";
  CHECK(gpuc2Verify(fn, err, sizeof err) == 0, "fixture verify: %s", err);
  gpuc2Optimize(fn);
  err[0] = 0;
  CHECK(!fn->oom && gpuc2Verify(fn, err, sizeof err) == 0, "post-opt verify: %s", err);
  CHECK(mlMode(fn, q0) == 1u, "q0 (zero sign only compared through PHI): mode %u, expected 1", mlMode(fn, q0));
  CHECK(mlMode(fn, q1) == 1u, "q1 (zero sign only compared through PHI): mode %u, expected 1", mlMode(fn, q1));
  CHECK(mlMode(fn, r) != 1u, "r (zero sign stored): mode %u, expected a guard (2/3)", mlMode(fn, r));
  fixFree(&f);
}

int main(void) {
  testDxilLvn();
  testPhiEdge(1);
  testPhiEdge(0);
  testZeroSign();
  printf("test_gpuc_despill: %d/%d checks passed\n", g_checks - g_fail, g_checks);
  return g_fail ? 1 : 0;
}
