// Three optimizations of the shader translator, each with cases where it must act and where it must not; CPU only, no converter. 1
// XNATIVE_GPUC_EXEC_DEMAND (off by default; run off and on): which lanes need a value, backwards through PSEL. Acts: PSEL(m, y, x) stored only under
// exec m becomes y. Not: the PSEL goes into an op across lanes or a quad (READLANE, BALLOT, DPP with exec = all, PIXEL_REDUCE), a store in all lanes,
// a loop's PHI read under the next round's mask, or the data of an atomic that returns, even if nothing reads that. 2 XNATIVE_GPUC_CB_RAW_REUSE
// (converter only): a 1-dword load at +4 B of an earlier 4-dword load of the same constant buffer takes its dword 1. Not: a store or barrier on one
// path between them, other dynamic offsets, a small shader (< 16K words), a pixel shader, the Metal text route, the switch off. 3
// XNATIVE_GPUC_LATE_IP (gpuc2LateIpSplice on fragment text): a plane first used inside a top-level `if` moves to just before it; a store before that
// caps the move; `else` is never a place for it. Not: a helper lane's early exit (`if (!b0_) { END }`) before the use, END inside a top-level loop, a
// body inside `do { } while (0)`, an unused plane, refused text: the text stays as pixelBaryPlanes made it.
#include "compile/gpuc.h"
#include "v2/v2.h"
#include "v2/tables2.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// Programs for the optimizer IF:   b0 -> {b1 (taken), b2 (skip)}, b1 -> b2. LOOP: b0 -> b1, b1 -> {b1 (back), b2 (exit)}.
typedef struct { V2Func fn; C *c; gpuProgram *p; } Fix;
enum { CFG_IF, CFG_LOOP };

static int fixInit(Fix *f, int cfg, gpuStage stage, uint32_t words, int msc_route) {
  memset(f, 0, sizeof *f);
  f->c = calloc(1u, sizeof *f->c);
  f->p = calloc(1u, sizeof *f->p);
  if (!f->c || !f->p) return 0;
  f->p->stage = stage;
  f->p->group[0] = 32u; f->p->group[1] = 1u; f->p->group[2] = 1u;
  f->p->flags = GPU_F_WAVE32;
  f->p->words = words;
  f->c->p = f->p;
  f->c->fastMath = 1;
  v2FuncInit(&f->fn, f->c);
  V2Func *fn = &f->fn;
  fn->msc_route = msc_route;
  fn->nblock = 3u;
  fn->blocks = calloc(3u, sizeof *fn->blocks);
  fn->rpo = malloc(3u * sizeof *fn->rpo);
  if (!fn->blocks || !fn->rpo) return 0;
  fn->nrpo = 3u; fn->reducible = 1;
  static const int32_t idom_if[3] = { -1, 0, 0 }, idom_loop[3] = { -1, 0, 1 };
  for (uint32_t b = 0; b < 3u; b++) {
    V2Block *vb = &fn->blocks[b];
    vb->id = b; vb->idom = (cfg == CFG_IF ? idom_if : idom_loop)[b]; vb->ipdom = -1; vb->rpo = (int32_t)b; vb->reachable = 1u;
    vb->path_bdd = BDD_TRUE; vb->entry_exec = BDD_NONE;
    vb->succ[0] = vb->succ[1] = -1;
    fn->rpo[b] = b;
  }
  if (cfg == CFG_IF) {
    fn->blocks[0].nsucc = 2u; fn->blocks[0].succ[0] = 1; fn->blocks[0].succ[1] = 2;
    fn->blocks[1].nsucc = 1u; fn->blocks[1].succ[0] = 2;
    fn->blocks[1].preds = malloc(sizeof(uint32_t)); fn->blocks[1].preds[0] = 0u; fn->blocks[1].npred = fn->blocks[1].cap_pred = 1u;
    fn->blocks[2].preds = malloc(2u * sizeof(uint32_t)); fn->blocks[2].preds[0] = 1u; fn->blocks[2].preds[1] = 0u;
    fn->blocks[2].npred = fn->blocks[2].cap_pred = 2u;
  } else {
    fn->blocks[0].nsucc = 1u; fn->blocks[0].succ[0] = 1;
    fn->blocks[1].nsucc = 2u; fn->blocks[1].succ[0] = 1; fn->blocks[1].succ[1] = 2;
    fn->blocks[1].header = 1u;
    fn->blocks[1].preds = malloc(2u * sizeof(uint32_t)); fn->blocks[1].preds[0] = 0u; fn->blocks[1].preds[1] = 1u;
    fn->blocks[1].npred = fn->blocks[1].cap_pred = 2u;
    fn->blocks[2].preds = malloc(sizeof(uint32_t)); fn->blocks[2].preds[0] = 1u; fn->blocks[2].npred = fn->blocks[2].cap_pred = 1u;
  }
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
static V2Val sparam(V2Func *fn, uint16_t sreg) {
  uint32_t id = v2EmitInst(fn, 0u, UINT32_MAX, V2_OP_PARAM, V2_T_U32, V2_F_UNIFORM_OP, sreg, NULL, 0u);
  fn->insts[id].aux0 = sreg;
  fn->insts[id].uni = V2_UNI_WAVE;
  return fn->insts[id].dst;
}
static V2Val v2e(V2Func *fn, uint32_t blk, V2Kind k, V2Type ty, uint16_t fl, const V2Val *a, uint8_t n, uint8_t uni) {
  uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, k, ty, fl, 0u, a, n);
  if (id == UINT32_MAX) return V2_VAL_NONE;
  fn->insts[id].uni = uni;
  return fn->insts[id].dst;
}
#define SEL6(k) (6u << ((k) * 6u + 3u))
static V2Val ucmpLt(V2Func *fn, uint32_t blk, V2Val x, V2Val y) {
  V2Val a[2] = { x, y };
  V2Val v = v2e(fn, blk, V2_OP_CMP, V2_T_BOOL, 0u, a, 2u, V2_UNI_DIV);
  V2Inst *in = &fn->insts[fn->def_inst[v]];
  in->aux0 = V2_CMP_LT;
  in->aux1 = (uint32_t)'u' | ((SEL6(0) | SEL6(1)) << 8);
  return v;
}
static V2Val psel(V2Func *fn, uint32_t blk, V2Val m, V2Val nv, V2Val ov) {
  V2Val a[3] = { m, nv, ov };
  return v2e(fn, blk, V2_OP_PSEL, V2_T_U32, 0u, a, 3u, V2_UNI_DIV);
}
static uint32_t store(V2Func *fn, uint32_t blk, V2Val lo, V2Val hi, V2Val val, V2Val exec) {
  V2Val a[4] = { lo, hi, val, exec };
  uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, V2_OP_GLOBAL_STORE, V2_T_VOID, V2_F_SIDE_FX | V2_F_HAS_EXEC, 0u, a, 4u);
  fn->insts[id].aux1 = 1u;
  return id;
}
static void term(V2Func *fn, uint32_t blk, V2Kind k, V2Val cond, uint32_t invert) {
  uint32_t id = v2EmitInst(fn, blk, UINT32_MAX, k, V2_T_VOID, 0u, 0u, &cond, cond == V2_VAL_NONE ? 0u : 1u);
  fn->insts[id].aux0 = invert;
}
static int liveVal(const V2Func *fn, V2Val v) { return v < fn->nval && !(fn->insts[fn->def_inst[v]].flags & V2_F_DEAD); }
static V2Val arg(const V2Func *fn, uint32_t id, unsigned k) { return fn->args[fn->insts[id].arg_off + k]; }
static int optimizeVerify(V2Func *fn, const char *cs) {
  char err[256] = "";
  int ok = gpuc2Verify(fn, err, sizeof err) == 0;
  CHECK(ok, "%s: fixture verify: %s", cs, err);
  gpuc2Optimize(fn);
  err[0] = 0;
  int ok2 = !fn->oom && gpuc2Verify(fn, err, sizeof err) == 0;
  CHECK(ok2, "%s: post-opt verify: %s", cs, err);
  return ok && ok2;
}
static uint32_t lastInst(const V2Func *fn, V2Kind k) {
  for (uint32_t i = fn->ninst; i-- > 0;) if (fn->insts[i].kind == k && !(fn->insts[i].flags & V2_F_DEAD)) return i;
  return UINT32_MAX;
}

// Opt1
// b0: x, y, m = x < y; v = PSEL(m, y, x); <consumer of v>; BRANCH(uniform) ; b1: JUMP ; b2: END.
enum { C_STORE_M, C_STORE_ALL, C_READLANE, C_BALLOT, C_DPP_ALL, C_PIXEL_REDUCE, C_ATOMIC_UNUSED };
static const char *const kConsumer[] = { "store@m", "store@all", "readlane", "ballot(cmp)", "dpp(exec=all)", "pixel_reduce",
                                         "atomic(rtn unused)" };
static void testOpt1(int consumer) {
  Fix f;
  if (!fixInit(&f, CFG_IF, consumer == C_PIXEL_REDUCE ? GPU_PIXEL : GPU_COMPUTE, 64u, 1)) { CHECK(0, "oom"); fixFree(&f); return; }
  V2Func *fn = &f.fn;
  V2Val x = vparam(fn, 256u), y = vparam(fn, 257u), lo = vparam(fn, 258u), hi = vparam(fn, 259u);
  V2Val m = ucmpLt(fn, 0u, x, y);
  V2Val tru = v2ConstBool(fn, 0u, true);
  V2Val v = psel(fn, 0u, m, y, x);
  uint32_t sink = UINT32_MAX;   // instruction whose operand k_sink must still read the PSEL
  unsigned k_sink = 0;
  switch (consumer) {
    case C_STORE_M: sink = store(fn, 0u, lo, hi, v, m); k_sink = 2; break;
    case C_STORE_ALL: sink = store(fn, 0u, lo, hi, v, tru); k_sink = 2; break;
    case C_READLANE: {
      V2Val a[2] = { v, v2ConstU32(fn, 0u, 3u) };
      V2Val r = v2e(fn, 0u, V2_OP_READLANE, V2_T_U32, V2_F_UNIFORM_OP, a, 2u, V2_UNI_WAVE);
      sink = fn->def_inst[r];
      store(fn, 0u, lo, hi, r, m);
      break;
    }
    case C_BALLOT: {
      V2Val c = ucmpLt(fn, 0u, v, lo);
      V2Val bl = v2e(fn, 0u, V2_OP_BALLOT, V2_T_U32, V2_F_UNIFORM_OP, &c, 1u, V2_UNI_WAVE);
      store(fn, 0u, lo, hi, bl, m);
      sink = fn->def_inst[c];
      break;
    }
    case C_DPP_ALL: {
      V2Val a[2] = { v, tru };
      V2Val d = v2e(fn, 0u, V2_OP_DPP, V2_T_U32, 0u, a, 2u, V2_UNI_DIV);
      sink = fn->def_inst[d];
      store(fn, 0u, lo, hi, d, m);
      break;
    }
    case C_PIXEL_REDUCE: {
      V2Val r = v2e(fn, 0u, V2_OP_PIXEL_REDUCE, V2_T_U32, 0u, &v, 1u, V2_UNI_SIMD32);
      sink = fn->def_inst[r];
      store(fn, 0u, lo, hi, r, m);
      break;
    }
    case C_ATOMIC_UNUSED: {
      V2Val pa[2] = { lo, hi };
      V2Val addr = v2e(fn, 0u, V2_OP_PACK2, V2_T_U64, 0u, pa, 2u, V2_UNI_DIV);
      V2Val m2 = ucmpLt(fn, 0u, x, lo);   // the atomic's exec: unrelated to m, so it executes on lanes with !m
      V2Val a[4] = { addr, v2ConstU32(fn, 0u, 0u), v, m2 };
      sink = v2EmitInst(fn, 0u, UINT32_MAX, V2_OP_GLOBAL_ATOMIC, V2_T_U32, V2_F_SIDE_FX | V2_F_HAS_EXEC | V2_F_COHERENT, 260u, a, 4u);
      fn->insts[sink].aux1 = 1u;   // glc: returns the old value, which nothing reads
      k_sink = 2;
      store(fn, 0u, lo, hi, y, m);
      break;
    }
  }
  V2Val ucond = sparam(fn, 1u);
  fn->insts[fn->def_inst[ucond]].type = V2_T_BOOL;
  term(fn, 0u, V2_OP_BRANCH, ucond, 0u);
  term(fn, 1u, V2_OP_JUMP, V2_VAL_NONE, 0u);
  term(fn, 2u, V2_OP_END, V2_VAL_NONE, 0u);
  if (!optimizeVerify(fn, kConsumer[consumer])) { fixFree(&f); return; }
  V2Val got = arg(fn, sink, k_sink);
  if (consumer == C_STORE_M) {
    CHECK(got == y, "%s: store value v%u, expected the PSEL's new arm y=v%u", kConsumer[consumer], got, y);
  } else {
    CHECK(liveVal(fn, v) && got == v, "%s: operand is v%u (PSEL v%u live=%d); a lane outside m is observed, PSEL must stay",
          kConsumer[consumer], got, v, liveVal(fn, v));
  }
  fixFree(&f);
}

// Loop-carried: b1: acc = PHI(x@b0, v@b1); i = PHI(0@b0, i1@b1); m = i < y; store acc under m; v = PSEL(m, i, acc);
// i1 = i + 1; BRANCH(any(i1 < hi)) back. On iteration n, lanes with m_n read acc = v_{n-1}, which is the else arm on
// lanes where m_{n-1} was false: the PSEL must stay even though acc is only demanded under (this iteration's) m.
static void testOpt1Loop(void) {
  Fix f;
  if (!fixInit(&f, CFG_LOOP, GPU_COMPUTE, 64u, 1)) { CHECK(0, "oom"); fixFree(&f); return; }
  V2Func *fn = &f.fn;
  V2Val x = vparam(fn, 256u), y = vparam(fn, 257u), lo = vparam(fn, 258u), hi = vparam(fn, 259u);
  V2Val zero = v2ConstU32(fn, 0u, 0u), one = v2ConstU32(fn, 0u, 1u);
  term(fn, 0u, V2_OP_JUMP, V2_VAL_NONE, 0u);
  // PHIs first (their back-edge operands are patched once v / i1 exist).
  V2Val pa0[2] = { x, x }, pi0[2] = { zero, zero };
  uint32_t pb[2] = { 0u, 1u };
  uint32_t acc_phi = v2EmitPhi(fn, 1u, V2_T_U32, 300u, pa0, pb, 2u);
  uint32_t i_phi = v2EmitPhi(fn, 1u, V2_T_U32, 301u, pi0, pb, 2u);
  V2Val acc = fn->insts[acc_phi].dst, i = fn->insts[i_phi].dst;
  V2Val m = ucmpLt(fn, 1u, i, y);
  uint32_t st = store(fn, 1u, lo, hi, acc, m);
  V2Val v = psel(fn, 1u, m, i, acc);
  V2Val aa[2] = { i, one };
  V2Val i1 = v2e(fn, 1u, V2_OP_VALU, V2_T_U32, V2_F_PURE_ALU, aa, 2u, V2_UNI_DIV);
  for (uint32_t r = 0; r < (uint32_t)V2_NVECTOR_ROWS; r++)
    if (!strcmp(v2VectorRows[r].name, "v_add_nc_u32")) { fn->insts[fn->def_inst[i1]].aux0 = r; break; }
  fn->args[fn->insts[acc_phi].arg_off + 1u] = v;
  fn->args[fn->insts[i_phi].arg_off + 1u] = i1;
  V2Val c = ucmpLt(fn, 1u, i1, hi);
  V2Val any = v2e(fn, 1u, V2_OP_ANY, V2_T_BOOL, V2_F_UNIFORM_OP, &c, 1u, V2_UNI_WAVE);
  term(fn, 1u, V2_OP_BRANCH, any, 0u);
  term(fn, 2u, V2_OP_END, V2_VAL_NONE, 0u);
  if (!optimizeVerify(fn, "loop-carried")) { fixFree(&f); return; }
  uint32_t live_phi = lastInst(fn, V2_OP_PHI);
  CHECK(liveVal(fn, v), "loop-carried: PSEL v%u removed (lanes with !m_{n-1} && m_n read the old arm)", v);
  CHECK(live_phi != UINT32_MAX, "loop-carried: no PHI left");
  CHECK(arg(fn, st, 2) == acc || !liveVal(fn, acc) /* renamed */, "loop-carried: store reads v%u", arg(fn, st, 2));
  fixFree(&f);
}

// Opt2
// b0: cb = LOAD_CB(s0..s3); L1 = CB_LOAD(cb, so1) 4 dwords @16 (+ parts 1..3) stored; BRANCH(uniform).
// b1: [clobber]; JUMP.  b2: L2 = CB_LOAD(cb, so2) 1 dword @20; store L2.
enum { O2_REUSE, O2_STORE_PATH, O2_BARRIER_PATH, O2_DYN_DIFF, O2_SMALL, O2_PIXEL, O2_MSL_ROUTE, O2_TOGGLE_OFF, O2_DYN_SAME };
static const char *const kO2[] = { "reuse", "store-on-path", "barrier-on-path", "dynamic-different-offset", "small-shader",
                                   "pixel-stage", "msl-route", "toggle-off", "dynamic-same-offset" };
static void testOpt2(int cs) {
  Fix f;
  gpuStage stage = cs == O2_PIXEL ? GPU_PIXEL : GPU_COMPUTE;
  if (!fixInit(&f, CFG_IF, stage, cs == O2_SMALL ? 8192u : 20000u, cs != O2_MSL_ROUTE)) { CHECK(0, "oom"); fixFree(&f); return; }
  if (cs == O2_TOGGLE_OFF) setenv("XNATIVE_GPUC_CB_RAW_REUSE", "0", 1);
  V2Func *fn = &f.fn;
  V2Val lo = vparam(fn, 258u), hi = vparam(fn, 259u);
  V2Val tru = v2ConstBool(fn, 0u, true);
  V2Val d[4] = { sparam(fn, 4u), sparam(fn, 5u), sparam(fn, 6u), sparam(fn, 7u) };
  V2Val cb = v2e(fn, 0u, V2_OP_LOAD_CB, V2_T_CB, V2_F_UNIFORM_OP, d, 4u, V2_UNI_WAVE);
  int dyn = (cs == O2_DYN_DIFF || cs == O2_DYN_SAME);
  V2Val so1 = dyn ? sparam(fn, 8u) : v2ConstU32(fn, 0u, 0u);
  V2Val so2 = cs == O2_DYN_DIFF ? sparam(fn, 9u) : so1;
  V2Val a1[2] = { cb, so1 };
  V2Val l1 = v2e(fn, 0u, V2_OP_CB_LOAD, V2_T_U32, V2_F_UNIFORM_OP | V2_F_CONST_SPACE, a1, 2u, V2_UNI_WAVE);
  V2Inst *i1 = &fn->insts[fn->def_inst[l1]];
  i1->aux0 = dyn ? 1u : 4u; i1->aux1 = dyn ? 0u : 1u; i1->imm64 = 16u;
  V2Val keep[3] = { l1, V2_VAL_NONE, V2_VAL_NONE };   // stored in b2 after L2 (a store between L1 and L2 is a clobber)
  for (uint32_t k = 1; !dyn && k < 4u; k++) {
    V2Val p = v2e(fn, 0u, V2_OP_RESULT_PART, V2_T_U32, V2_F_UNIFORM_OP, &l1, 1u, V2_UNI_WAVE);
    fn->insts[fn->def_inst[p]].aux0 = k;
    if (k != 1u) keep[k - 1u] = p;   // dword 1 has no part: the reuse must materialize it
  }
  V2Val ucond = sparam(fn, 1u);
  fn->insts[fn->def_inst[ucond]].type = V2_T_BOOL;
  term(fn, 0u, V2_OP_BRANCH, ucond, 0u);
  if (cs == O2_STORE_PATH) store(fn, 1u, lo, hi, lo, tru);
  if (cs == O2_BARRIER_PATH) { uint32_t b = v2EmitInst(fn, 1u, UINT32_MAX, V2_OP_BARRIER, V2_T_VOID, V2_F_SIDE_FX, 0u, NULL, 0u); fn->insts[b].aux0 = 3u; }
  term(fn, 1u, V2_OP_JUMP, V2_VAL_NONE, 0u);
  V2Val a2[2] = { cb, so2 };
  V2Val l2 = v2e(fn, 2u, V2_OP_CB_LOAD, V2_T_U32, V2_F_UNIFORM_OP | V2_F_CONST_SPACE, a2, 2u, V2_UNI_WAVE);
  V2Inst *i2 = &fn->insts[fn->def_inst[l2]];
  i2->aux0 = 1u; i2->aux1 = dyn ? 0u : 1u; i2->imm64 = dyn ? 16u : 20u;
  uint32_t st = store(fn, 2u, lo, hi, l2, tru);
  for (unsigned k = 0; k < 3u; k++) if (keep[k] != V2_VAL_NONE) store(fn, 2u, lo, hi, keep[k], tru);
  term(fn, 2u, V2_OP_END, V2_VAL_NONE, 0u);
  int ok = optimizeVerify(fn, kO2[cs]);
  if (cs == O2_TOGGLE_OFF) unsetenv("XNATIVE_GPUC_CB_RAW_REUSE");
  if (!ok) { fixFree(&f); return; }
  V2Val got = arg(fn, st, 2);
  if (cs == O2_REUSE) {
    const V2Inst *def = &fn->insts[fn->def_inst[got]];
    CHECK(!liveVal(fn, l2), "reuse: second CB_LOAD still live");
    CHECK(def->kind == V2_OP_RESULT_PART && def->aux0 == 1u && arg(fn, fn->def_inst[got], 0) == l1,
          "reuse: store reads v%u (kind %d aux0 %u), expected RESULT_PART 1 of L1 v%u", got, (int)def->kind, def->aux0, l1);
  } else if (cs == O2_DYN_SAME) {
    CHECK(got == l1, "dynamic-same-offset: store reads v%u, expected L1 v%u", got, l1);
  } else {
    CHECK(liveVal(fn, l2) && got == l2, "%s: store reads v%u, expected the second CB_LOAD v%u (live=%d)", kO2[cs], got, l2,
          liveVal(fn, l2));
  }
  fixFree(&f);
}

// Opt3
static const char kPre[] = "PROLOGUE;\n";
static void planes1(uint8_t planes[32], uint32_t modes[32]) {
  memset(planes, 0, 32); memset(modes, 0, 32 * sizeof modes[0]);
  planes[3] = 2u;   // ip3_1
  modes[3] = 1u;    // perspective center -> mode class 0
}
// Reference: everything at entry.
static char *atEntry(const char *body, const uint8_t planes[32], const uint32_t modes[32]) {
  Text t = {0};
  textAdd(&t, "%s", kPre);
  pixelBaryPlanes(&t, planes, modes);
  textAdd(&t, "%s", body);
  return t.p;
}
static char *splice(const char *body, const uint8_t planes[32], const uint32_t modes[32], int *moved) {
  Text t = {0};
  textAdd(&t, "%s%s", kPre, body);
  *moved = gpuc2LateIpSplice(&t, strlen(kPre), planes, modes, NULL);
  return t.p;
}
static char *planeText(unsigned a, unsigned k, unsigned l, int base) {
  Text t = {0};
  if (base) pixelBaryBase(&t, l);
  pixelBaryPlane(&t, a, k, l);
  return t.p;
}
// expect_before: the plane block must start exactly at this body substring (NULL: byte-identical to entry placement).
static void testOpt3(const char *cs, const char *body, const char *expect_before, int expect_moved) {
  uint8_t planes[32]; uint32_t modes[32];
  planes1(planes, modes);
  int moved = -2;
  char *got = splice(body, planes, modes, &moved);
  CHECK(moved == expect_moved, "%s: moved %d, expected %d", cs, moved, expect_moved);
  CHECK(got && !strstr(got, "/*R61HZ*/"), "%s: hazard marker left in the text", cs);
  if (!expect_before) {
    char *ref = atEntry(body, planes, modes);
    char *ref_nomark = ref;
    // the reference keeps markers; strip them for the comparison
    Text r = {0};
    for (const char *q = ref; *q;) {
      const char *mk = strstr(q, "/*R61HZ*/");
      size_t n = mk ? (size_t)(mk - q) : strlen(q);
      if (n) textAdd(&r, "%.*s", (int)n, q);
      q = mk ? mk + 9 : q + n;
    }
    CHECK(got && r.p && !strcmp(got, r.p), "%s: text differs from entry placement:\n%s\n--- want ---\n%s", cs, got ? got : "(null)", r.p ? r.p : "");
    free(r.p); free(ref_nomark);
  } else {
    char *pt = planeText(3u, 1u, 0u, 1);
    const char *anchor = got ? strstr(got, expect_before) : NULL;
    size_t pl = strlen(pt);
    CHECK(anchor && (size_t)(anchor - got) >= pl && !strncmp(anchor - pl, pt, pl),
          "%s: plane block not immediately before '%s':\n%s", cs, expect_before, got ? got : "(null)");
    CHECK(got && !strncmp(got, kPre, strlen(kPre)) && strncmp(got + strlen(kPre), "float2 b0", 9),
          "%s: plane block still at entry", cs);
    free(pt);
  }
  free(got);
}
static void testOpt3All(void) {
  // A prefix common to all lanes, first use inside a top-level if -> before the if.
  testOpt3("converged", "bool valid_ = true;\nuint a_ = 1u;\nif (c_) {\nx_ = ip3_1.y;\n}\n", "if (c_) {", 1);
  // A store (hazard marker) before the use: stays at entry.
  testOpt3("store-hazard", "uint a_ = 1u;\n/*R61HZ*/VIEWS_U[0].p[0] = 1u;\nx_ = ip3_1.y;\n", NULL, 0);
  // ... but a hazard after the first use does not matter.
  testOpt3("hazard-after-use", "uint a_ = 1u;\nx_ = ip3_1.y;\n/*R61HZ*/VIEWS_U[0].p[0] = 1u;\n", "x_ = ip3_1.y", 1);
  // `else` continues a statement: never an anchor.
  testOpt3("else", "uint a_ = 1u;\nif (a_) {\ny_ = 1u;\n}\nelse {\nx_ = ip3_1.y;\n}\n", "if (a_) {", 1);
  // Early exit of helper lanes before the use (a !simd_is_helper_thread() guard): stays at entry.
  testOpt3("helper-exit", "bool b0_ = !simd_is_helper_thread();\nif (!b0_) {\nEND\n}\nx_ = ip3_1.y;\n", NULL, 0);
  // END inside a top-level loop before the use: stays at entry.
  testOpt3("loop-end", "for (;;) {\nif (q_) END\nbreak;\n}\nx_ = ip3_1.y;\n", NULL, 0);
  // The whole body inside do { } while (0): entry is the only place.
  testOpt3("do-while0", "int _rgo=0; do {\nif (h_) { END }\nx_ = ip3_1.y;\n} while (0);\n", NULL, 0);
  // discard_fragment() before the use.
  testOpt3("discard", "if (k_) discard_fragment();\nx_ = ip3_1.y;\n", NULL, 0);
  // No use at all: stays at entry.
  testOpt3("unused", "uint a_ = 1u;\nx_ = 2u;\n", NULL, 0);
  // A use only as part of a longer identifier is not a use.
  testOpt3("ident", "uint a_ = 1u;\nx_ = zip3_1 + ip3_11;\n", NULL, 0);
  // Refused text (string literal): -1, text untouched.
  {
    uint8_t planes[32]; uint32_t modes[32];
    planes1(planes, modes);
    Text t = {0};
    textAdd(&t, "%s%s", kPre, "uint a_ = 1u;\nconst char *s_ = \"x\";\nx_ = ip3_1.y;\n");
    size_t n0 = t.n;
    char *copy = strdup(t.p);
    int mv = gpuc2LateIpSplice(&t, strlen(kPre), planes, modes, NULL);
    CHECK(mv < 0 && t.n == n0 && copy && !strcmp(copy, t.p), "refused: rc %d, text changed=%d", mv, copy ? strcmp(copy, t.p) != 0 : -1);
    free(copy); free(t.p);
  }
  // Two mode classes: the base for each class precedes its first placed plane; entry order is otherwise kept.
  {
    uint8_t planes[32] = {0}; uint32_t modes[32] = {0};
    planes[2] = 1u; modes[2] = 1u;     // ip2_0, class 0, used late
    planes[5] = 4u; modes[5] = 16u;    // ip5_2, class 1, unused -> entry
    int mv = -2;
    char *got = splice("uint a_ = 1u;\nuint b_ = 2u;\nx_ = ip2_0.y;\n", planes, modes, &mv);
    CHECK(mv == 1, "two-class: moved %d, expected 1", mv);
    const char *b1 = got ? strstr(got, "float2 b1") : NULL, *ip5 = got ? strstr(got, "float3 ip5_2") : NULL;
    const char *b0 = got ? strstr(got, "float2 b0") : NULL, *ip2 = got ? strstr(got, "float3 ip2_0") : NULL;
    const char *ub = got ? strstr(got, "uint b_") : NULL;
    CHECK(b1 && ip5 && b1 < ip5 && b0 && ip2 && b0 < ip2 && ub && ub < b0 && ip5 < strstr(got, "uint a_"),
          "two-class: wrong order:\n%s", got ? got : "(null)");
    free(got);
  }
}

static void testToggles(void) {
  unsetenv("XNATIVE_GPUC_EXEC_DEMAND"); unsetenv("XNATIVE_GPUC_CB_RAW_REUSE"); unsetenv("XNATIVE_GPUC_LATE_IP");
  CHECK(shaderGpucR61OffMask() == V2_R61_EXEC_DEMAND && shaderGpucR61KeyMask() == 0u,
        "default off mask %u key mask %u, expected 1 (EXEC_DEMAND off) / 0", shaderGpucR61OffMask(), shaderGpucR61KeyMask());
  setenv("XNATIVE_GPUC_EXEC_DEMAND", "0", 1); setenv("XNATIVE_GPUC_CB_RAW_REUSE", "1", 1); setenv("XNATIVE_GPUC_LATE_IP", "0", 1);
  CHECK(shaderGpucR61OffMask() == (V2_R61_EXEC_DEMAND | V2_R61_LATE_IP) && shaderGpucR61KeyMask() == V2_R61_LATE_IP,
        "off mask %u key mask %u, expected 5 / 4", shaderGpucR61OffMask(), shaderGpucR61KeyMask());
  setenv("XNATIVE_GPUC_EXEC_DEMAND", "1", 1); setenv("XNATIVE_GPUC_LATE_IP", "1", 1);
  CHECK(shaderGpucR61OffMask() == 0u && shaderGpucR61KeyMask() == V2_R61_EXEC_DEMAND,
        "all-on: off mask %u key mask %u, expected 0 / 1", shaderGpucR61OffMask(), shaderGpucR61KeyMask());
  unsetenv("XNATIVE_GPUC_EXEC_DEMAND"); unsetenv("XNATIVE_GPUC_CB_RAW_REUSE"); unsetenv("XNATIVE_GPUC_LATE_IP");
}

int main(void) {
  testToggles();
  for (int on = 0; on < 2; on++) {   // EXEC_DEMAND default (off) and on: the negatives must hold either way
    if (on) setenv("XNATIVE_GPUC_EXEC_DEMAND", "1", 1);
    for (int k = C_STORE_M; k <= C_ATOMIC_UNUSED; k++) testOpt1(k);
    testOpt1Loop();
    unsetenv("XNATIVE_GPUC_EXEC_DEMAND");
  }
  for (int k = O2_REUSE; k <= O2_DYN_SAME; k++) testOpt2(k);
  testOpt3All();
  printf("test_gpuc_r86_61: %d/%d checks passed\n", g_checks - g_fail, g_checks);
  return g_fail ? 1 : 0;
}
