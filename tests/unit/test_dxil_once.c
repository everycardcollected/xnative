// test_dxil_once.c: a read through a descriptor that was worked out once (dxil_once.h) brings the same as today's way, for made-up descriptors, offsets, indexes, lanes and sampler windows.
// Both are the translator's own lines: dxil_once.h as it is, today's way cut out of dxil_emit.c (plant_once.sh). They run on a stand-in for dxil_bc.c that calculates at once instead of writing a program.
// Up to four reads through up to two descriptors share a branch (dxOnceReads), and which reads of a block may do so is checked on made-up blocks (dxOnceBatch).
// A dword read is a number made from its 1 GB buffer and place, so a read elsewhere is noticed. Also: the block chosen for a group is the nearest one before all its reads.
//   test_dxil_once [--neg]     --neg: for a build with a planted fault, must find something wrong
#include "compile/gpuc.h"
#include "v2/v2.h"
#include "v2/access2.h"
#include "backend/dxil_emit.h"
#include "backend/dxil_bc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VALUES = 16384, BLOCKS = 192 };
struct DxilMod { uint64_t v[VALUES]; uint8_t set[VALUES], on[BLOCKS]; uint32_t n, nb, cur; int broken; };
static DxVal put(DxilMod *m, uint64_t x) { if (m->n >= VALUES) abort(); m->v[m->n] = x; m->set[m->n] = 1; return m->n++; }
static uint64_t get(DxilMod *m, DxVal a) { if (a >= m->n || !m->set[a]) { m->broken = 1; return 0; } return m->v[a]; }
static uint64_t cut(DxType t, uint64_t x) { return t == DX_TY_I1 ? x & 1u : t == DX_TY_I32 ? (uint32_t)x : x; }
void dxilAddSfi0(DxilMod *m, uint64_t f) { (void)m; (void)f; }
DxVal dxilConstI1(DxilMod *m, bool v) { return put(m, v); }
DxVal dxilConstI8(DxilMod *m, uint8_t v) { return put(m, v); }
DxVal dxilConstI32(DxilMod *m, uint32_t v) { return put(m, v); }
DxVal dxilConstI64(DxilMod *m, uint64_t v) { return put(m, v); }
DxVal dxilConstUndef(DxilMod *m, DxType t) { (void)t; return put(m, 0xdeadbeefu); }
DxVal dxilConstResProps(DxilMod *m, uint32_t a, uint32_t b) { return put(m, a ^ b); }
uint32_t dxilAddBlock(DxilMod *m) { if (m->nb >= BLOCKS) abort(); m->on[m->nb] = 0; return m->nb++; }
void dxilSetBlock(DxilMod *m, uint32_t b) { m->cur = b; }
uint32_t dxilCurBlock(const DxilMod *m) { return m->cur; }
void dxilBr(DxilMod *m, uint32_t b) { m->on[b] |= m->on[m->cur]; }
void dxilCondBr(DxilMod *m, DxVal c, uint32_t t, uint32_t f) { m->on[get(m, c) ? t : f] |= m->on[m->cur]; }
DxVal dxilPhi(DxilMod *m, DxType t) { (void)t; const DxVal v = put(m, 0); m->set[v] = 0; return v; }
void dxilPhiAdd(DxilMod *m, DxVal p, DxVal v, uint32_t from) {
  if (!m->on[from]) return;
  if (m->set[p] && m->on[m->cur]) m->broken = 1;
  m->v[p] = get(m, v); m->set[p] = 1;
}
DxVal dxilBinop(DxilMod *m, DxType t, uint32_t op, DxVal a, DxVal b, uint32_t fl) {
  const uint64_t x = get(m, a), y = get(m, b); uint64_t r = 0; const unsigned w = t == DX_TY_I64 ? 64u : t == DX_TY_I32 ? 32u : 1u; (void)fl;
  switch (op) {
    case DX_BIN_ADD: r = x + y; break; case DX_BIN_SUB: r = x - y; break; case DX_BIN_MUL: r = x * y; break;
    case DX_BIN_SHL: r = y < w ? x << y : 0; m->broken |= y >= w; break; case DX_BIN_LSHR: r = y < w ? x >> y : 0; m->broken |= y >= w; break;
    case DX_BIN_AND: r = x & y; break; case DX_BIN_OR: r = x | y; break; case DX_BIN_XOR: r = x ^ y; break; default: abort();
  }
  return put(m, cut(t, r));
}
DxVal dxilCast(DxilMod *m, DxType t, uint32_t op, DxVal a) { if (op != DX_CAST_TRUNC && op != DX_CAST_ZEXT) abort(); return put(m, cut(t, get(m, a))); }
DxVal dxilCmp(DxilMod *m, uint32_t p, DxVal a, DxVal b) {
  const uint64_t x = get(m, a), y = get(m, b);
  switch (p) {
    case DX_ICMP_EQ: return put(m, x == y); case DX_ICMP_NE: return put(m, x != y); case DX_ICMP_UGT: return put(m, x > y);
    case DX_ICMP_UGE: return put(m, x >= y); case DX_ICMP_ULT: return put(m, x < y); case DX_ICMP_ULE: return put(m, x <= y); default: abort();
  }
}
DxVal dxilSelect(DxilMod *m, DxType t, DxVal c, DxVal a, DxVal b) { (void)t; const uint64_t x = get(m, a), y = get(m, b); return put(m, get(m, c) ? x : y); }
DxVal dxilExtract(DxilMod *m, DxType t, DxVal a, uint32_t i) { (void)t; const uint64_t x = get(m, a) + 4u * i; return put(m, (uint32_t)((x * 0x9e3779b97f4a7c15ull) >> 29)); }

// What the cut-out lines need of the translator.
enum { DXOP_RAW_BUF_LOAD = 1, DXOP_CREATE_HANDLE_HEAP, DXOP_ANNOTATE_HANDLE, DXRK_RAWBUF = 1, DXRK_F_UAV = 2, LEAN_BAND = 0, DX_SLOT_DYN = 0xfffd };
typedef struct {
  DxilMod *m; const V2Func *fn; const BindPlan *bp; struct DxOnce_ *once; int is_pixel, has_dyn_buf_atomic;
  uint32_t blk_exit[BLOCKS], v_bp_slot[8], inst_bp_slot[8], band_cache_bb, band_cache_n;
  DxVal *vmap, user[8]; uint32_t lane; int failed;
} DxEmit;
typedef struct { DxVal at64, room, first, step, is_swiz; } DxBufInfo;
enum { HI0, HI1, SLO, BASE };
static uint32_t over;   // a plain read that leaves its 1 GB buffer
static uint32_t now;    // how often something wrote or ordered memory: a read brings another number after it
DxVal dxilCall(DxilMod *m, DxIntrinsic fn, const DxVal *a, uint32_t n) {
  (void)n;
  if (fn == DX_FN_CREATE_HANDLE_HEAP) return put(m, get(m, a[1]));
  if (fn == DX_FN_ANNOTATE_HANDLE) return put(m, get(m, a[1]));
  if (fn != DX_FN_RAW_BUF_LOAD_I32) abort();
  over += m->on[m->cur] && get(m, a[2]) >> 30 != 0;
  return put(m, (get(m, a[1]) << 32 | get(m, a[2])) + ((uint64_t)now << 58));
}
static DxVal dxGetVal(DxEmit *e, V2Val v) { return v < e->fn->nval && e->vmap[v] != DX_VAL_NONE ? e->vmap[v] : put(e->m, 0); }
static void dxFail(DxEmit *e, const char *why) { (void)why; e->failed = 1; }
static unsigned dxLean(void) { return 0; }
static DxVal dxLeanBand32(DxEmit *e, DxVal lo) { (void)e; return lo; }
static DxVal dxGetFlatTid(DxEmit *e) { return put(e->m, e->lane); }
static DxVal dxGetLaneIdx(DxEmit *e) { return put(e->m, e->fn->c->p->stage == GPU_VERTEX ? 0u : e->lane & 63u); }
static DxVal dxGetAddrHi0(DxEmit *e) { return e->user[HI0]; }
static DxVal dxGetSampLo(DxEmit *e) { return e->user[SLO]; }
static DxVal dxGetBandBase(DxEmit *e) { return e->user[BASE]; }
static DxVal dxGetHasSamp(DxEmit *e) { return put(e->m, get(e->m, e->user[HI1]) && get(e->m, e->user[SLO])); }
static DxVal dxGetAddrHi0Sh(DxEmit *e) { return put(e->m, (get(e->m, e->user[HI0]) & 0xffu) << 32); }
static DxVal dxGetAddrHi1Sh(DxEmit *e) { return put(e->m, (get(e->m, e->user[HI1]) & 0xffu) << 32); }
static int dxEnsureRodata(DxEmit *e) { (void)e; return 0; }
static DxVal dxLoadRodataWordDyn(DxEmit *e, DxVal w) { (void)e; return w; }
static void dxEmitDynBufDwordOld(DxEmit *e, const DxVal w[4], DxVal vidx, DxVal voff, DxVal soff, uint32_t imm_off, unsigned cnt, uint32_t v2_bb, DxVal parts[4], DxVal *room);
static void dxGuestRawLoadAt(DxEmit *e, DxVal h, DxVal boff, DxVal ea64_ro, unsigned cnt, DxVal *out_parts);
#include "dxil_once.h"   // both from plant_once.sh
#include "once_old.inc"

static uint64_t seed = 20261230u;
static uint32_t r32(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (uint32_t)(seed >> 16); }
static uint32_t below(uint32_t n) { return r32() % n; }

static unsigned odd_reads, plain_reads, counted, along;
// One block with up to four reads through up to two descriptors, and other instructions between them. Each read is compared with today's way at its own place.
static int once(int say, int vertex) {
  enum { READS = 4, INSTS = 16, VALS = 16 };
  static DxilMod m; static V2Func fn; static DxEmit e; static DxOnce o; static uint32_t of[INSTS]; static DxOnceAsk *got[INSTS];
  static gpuProgram prog; static typeof_unqual(*fn.c) cc; static typeof_unqual(*cc.op) ops[READS]; static V2Inst inst[INSTS]; static V2Block block; static uint32_t list[INSTS], def[VALS]; static V2Val args[READS * 8];
  static DxVal vmap[VALS];
  m.n = 0; m.nb = 0; m.broken = 0; m.on[dxilAddBlock(&m)] = 1; m.on[0] = 1; m.cur = 0; now = 0;
  cc.p = &prog; cc.op = ops; prog.stage = vertex ? GPU_VERTEX : GPU_COMPUTE; fn.c = &cc; fn.wave64 = below(2); fn.blocks = &block; fn.nblock = 1; fn.insts = inst; fn.args = args; fn.def_inst = def; fn.nval = VALS; block.insts = list; block.ninst = 0;
  e.m = &m; e.fn = &fn; e.failed = 0; e.lane = below(4096); e.band_cache_bb = 0; e.vmap = vmap; e.has_dyn_buf_atomic = below(4) == 0;
  const uint32_t slo = below(8) ? (below(4) ? r32() & ~0xffffu : r32()) : 0u;
  e.user[HI0] = put(&m, below(3) ? below(256) : r32()); e.user[HI1] = put(&m, below(4) ? 1u + below(255) : 0u); e.user[SLO] = put(&m, slo); e.user[BASE] = put(&m, below(100000));
  memset(&o, 0, sizeof o); memset(of, 0, sizeof of); memset(got, 0, sizeof got); memset(inst, 0, sizeof inst); o.of = of; o.got = got; o.n = 2; e.once = &o;
  for (int i = 0; i < VALS; i++) vmap[i] = DX_VAL_NONE, def[i] = UINT32_MAX;
  uint32_t word[2][6];   // values 0 to 5 and 6 to 11: the four words, the index, the scalar offset
  for (int d = 0; d < 2; d++) {
    const uint32_t stride = below(3) ? below(300) : below(2) ? 0u : below(16384);
    uint32_t lo;
    switch (below(6)) {
      case 0: lo = r32(); break; case 1: lo = slo + below(66200) - 600u; break; case 2: lo = below(8192); break;
      case 3: lo = (below(4) << 30) - 1u - below(3000); break; default: lo = r32() & ~3u; break;
    }
    const uint32_t hi = below(3) ? 0u : below(2) ? below(256) : below(65536);
    const uint32_t size = below(4) == 0 ? below(4) : below(3) == 0 ? r32() : below(2) ? below(400) : below(1u << 20);
    uint32_t w[6] = { lo, hi | stride << 16 | (below(4) == 0 ? 1u << 31 : 0u) | below(2) << 30, size, below(4) << 28 | (below(4) == 0 ? 1u << 23 : 0u) | below(4) << 21 | (r32() & 0x1fffffu),
                            below(2) ? 0u : below(3) ? below(300) : r32(), below(2) ? 0u : below(3) ? below(500) : r32() };
    if (vertex && below(2)) { w[1] = hi; w[3] = 0x31014facu; }
    memcpy(word[d], w, sizeof w);
    o.g[d].reads = 2;
    for (unsigned i = 0; i < 6u; i++) { o.g[d].key[i] = (V2Val)(6 * d) + i; vmap[6 * d + (int)i] = put(&m, w[i]); }
  }
  const uint32_t n = 1u + below(READS);
  uint32_t ni = 0, offs[READS], from[INSTS], at[READS];
  for (uint32_t k = 0; k < n; k++) {
    const uint32_t d = below(3) == 0, stride = word[d][1] >> 16 & 0x3fffu;
    switch (below(5)) { case 0: offs[k] = 0; break; case 1: offs[k] = below(400); break; case 2: offs[k] = word[d][2] - below(24); break; case 3: offs[k] = stride + 8u - below(16); break; default: offs[k] = below(4) ? below(1u << 20) : r32(); }
    if (below(3) == 0) {   // something in between: arithmetic, another read, or what no read may pass
      static const uint32_t kinds[] = { V2_OP_VALU, V2_OP_SMEM_LOAD, V2_OP_BUF_LOAD, V2_OP_BUF_STORE, V2_OP_BARRIER, V2_OP_GLOBAL_ATOMIC, V2_OP_LDS_OP, V2_OP_FENCE, V2_OP_GLOBAL_STORE, V2_OP_BD_STORE };
      inst[ni].kind = (typeof(inst[ni].kind))kinds[below(sizeof kinds / sizeof *kinds)]; from[ni] = 100; list[block.ninst++] = ni; ni++;
    }
    def[12 + k] = ni;
    if (below(3) == 0) { inst[ni].kind = V2_OP_VALU; from[ni] = 200 + k; list[block.ninst++] = ni; ni++; }   // its offset is worked out here only
    else if (below(4) == 0) { inst[ni].kind = V2_OP_CONST; inst[ni].type = V2_T_U32; inst[ni].imm64 = offs[k]; from[ni] = 200 + k; list[block.ninst++] = ni; ni++; }
    else { vmap[12 + k] = put(&m, offs[k]); def[12 + k] = UINT32_MAX; }
    inst[ni].kind = V2_OP_BUF_LOAD; inst[ni].aux0 = k; inst[ni].aux1 = e.has_dyn_buf_atomic ? 2u + below(3) : 1u + below(4); inst[ni].arg_off = 8u * k; inst[ni].nargs = 7;
    for (uint32_t i = 0; i < 5u; i++) args[8u * k + i] = 6u * d + i;
    args[8u * k + 5u] = 12u + k; args[8u * k + 6u] = 6u * d + 5u;
    if (vertex && k) {   // same descriptor, different index and scalar offset
      args[8u * k + 4u] = 6u * !d + 4u;
      args[8u * k + 6u] = 6u * !d + 5u;
    }
    ops[k].i.bits = below(2) ? 0u : below(4096);
    of[ni] = d + 1u; at[k] = ni; from[ni] = k; list[block.ninst++] = ni; ni++;
  }
  fn.ninst = ni;
  int bad = 0;
  for (uint32_t z = 0; z < ni; z++) {
    if (from[z] >= 200) { vmap[12 + from[z] - 200] = put(&m, offs[from[z] - 200]); continue; }
    if (from[z] == 100) {
      const uint32_t kd = inst[z].kind;
      now += kd != V2_OP_VALU && kd != V2_OP_SMEM_LOAD && (kd != V2_OP_BUF_LOAD || e.has_dyn_buf_atomic);   // with atomics such a read may be a coherent one
      continue;
    }
    const uint32_t k = from[z], cnt = inst[z].aux1, imm = (uint32_t)ops[k].i.bits;
    const V2Val *av = args + 8u * k;
    DxVal w[4], b[4], rb;
    for (int i = 0; i < 4; i++) w[i] = vmap[av[i]];
    const uint32_t before = over;
    along += got[z] != NULL;
    const DxOnceAsk *q = dxOnceBatch(&e, z, 0);
    const uint32_t mine = over - before;
    if (!q || e.failed) { bad = 1; break; }
    dxEmitDynBufDwordOld(&e, w, vmap[av[4]], vmap[av[5]], vmap[av[6]], imm, cnt, 0, b, &rb);
    over = before;
    const int odd = (int)get(&m, q->g->odd), any = (o.g[0].made && get(&m, o.g[0].odd)) || (o.g[1].made && get(&m, o.g[1].odd));
    *(odd ? &odd_reads : &plain_reads) += 1;
    int wrong = 0;
    if (vertex) {
      const uint32_t *desc = word[of[z] - 1u];
      wrong |= odd != (desc[1] >= 65536u || ((desc[3] >> 28) & 3u) != 3u);
      wrong |= get(&m, q->room) != get(&m, rb);
    }
    for (uint32_t c = 0; c < cnt; c++) {
      const int ca = 4u * (c + 1u) <= get(&m, q->room), cb = 4u * (c + 1u) <= get(&m, rb);
      counted += (unsigned)cb;
      wrong |= ca != cb || ((ca || vertex) && get(&m, q->parts[c]) != get(&m, b[c]));
    }
    wrong |= m.broken || (!any && mine);   // today's way can leave it too, with a swizzled buffer over the edge; there both do the same
    if (wrong && say) printf("  different: read %u of %u, words %08x %08x %08x %08x index %u scalar %u offset %u + %u, %u dwords, window %08x, odd %d, left %llu / %llu\n", k + 1u, n, word[of[z] - 1u][0], word[of[z] - 1u][1], word[of[z] - 1u][2],
                             word[of[z] - 1u][3], word[of[z] - 1u][4], word[of[z] - 1u][5], offs[k], imm, cnt, slo, odd, (unsigned long long)get(&m, q->room), (unsigned long long)get(&m, rb));
    bad |= wrong;
  }
  for (uint32_t z = 0; z < ni; z++) free(got[z]);
  (void)at;
  return bad;
}
// A dent vertex shader can share a triangle descriptor across reads with different indices and scalar offsets.
static int plan(void) {
  static gpuProgram prog;
  static V2Func fn;
  static typeof_unqual(*fn.c) cc;
  uint32_t defs[11] = {0}, list[] = {0, 1, 2}, rpo[] = {0};
  V2Val args[] = {0,1,2,3, 4,5,6,7, 4,8,9,10};
  V2Inst inst[] = {{.kind=V2_OP_LOAD_BD, .nargs=4, .dst=4},
                   {.kind=V2_OP_BD_LOAD, .nargs=4, .arg_off=4, .aux1=1},
                   {.kind=V2_OP_BD_LOAD, .nargs=4, .arg_off=8, .aux1=1}};
  V2Block block = {.insts=list, .ninst=3};
  cc.p = &prog;
  fn = (V2Func){.c=&cc, .nblock=1, .nrpo=1, .blocks=&block, .rpo=rpo, .nval=11, .def_inst=defs, .insts=inst, .args=args, .ninst=3};
  DxEmit e = {.fn=&fn};
  e.v_bp_slot[4] = DX_SLOT_DYN;
  uint8_t skip[3] = {0};
  prog.stage = GPU_COMPUTE;
  DxOnce *o = dxOncePlan(&e, skip);
  int bad = !o || o->n != 2;
  dxOnceFree(&o);
  prog.stage = GPU_VERTEX;
  o = dxOncePlan(&e, skip);
  bad |= !o || o->n != 1 || o->g[0].reads != 2;
  dxOnceFree(&o);
  e.has_dyn_buf_atomic = 1;
  o = dxOncePlan(&e, skip);
  bad |= !o || o->n != 0;
  dxOnceFree(&o);
  fn.has_getpc = 1;
  o = dxOncePlan(&e, skip);
  bad |= o != NULL;
  dxOnceFree(&o);
  return bad;
}
// Model two sources of a burnt mesh's buffer format. Both stay outside the dword descriptor pass.
static int meshFormats(void) {
  static const IsaRow format = {.name = "buffer_load_format_xyzw", .enc = E_MUBUF};
  static const IsaRow raw = {.name = "buffer_load_dwordx4", .enc = E_MUBUF};
  static gpuProgram prog = {.stage = GPU_MESH};
  static typeof_unqual(*((V2Func *)0)->c) cc;
  static typeof_unqual(*cc.op) ops[1];
  static BindPlan bp;
  V2Val args[] = {0, 1, 2, 3, 4, 5, 6};
  V2Inst inst = {.kind = V2_OP_BUF_LOAD, .aux1 = 4, .nargs = 7};
  cc.p = &prog;
  cc.op = ops;
  V2Func fn = {.c = &cc, .insts = &inst, .args = args};
  DxEmit e = {.fn = &fn, .bp = &bp};
  V2Val key[6];
  ops[0].i.row = &format;
  e.inst_bp_slot[0] = 0;   // the binder can supply a mode in a user word
  int bad = dxOnceIsRead(&e, 0, key);
  e.inst_bp_slot[0] = UINT32_MAX;   // the shader reads the format from the game's descriptor
  bad |= dxOnceIsRead(&e, 0, key);
  ops[0].i.row = &raw;
  bad |= !dxOnceIsRead(&e, 0, key);
  return bad;
}
static int meet(void) {   // random trees of blocks: the nearest one before both, found the long way
  V2Block b[24]; V2Func fn; memset(b, 0, sizeof b); memset(&fn, 0, sizeof fn); fn.blocks = b; fn.nblock = 24;
  uint32_t at[24]; for (uint32_t i = 0; i < 24u; i++) at[i] = i;
  for (uint32_t i = 23; i; i--) { const uint32_t j = below(i + 1u), t = at[i]; at[i] = at[j]; at[j] = t; }
  for (uint32_t i = 0; i < 24u; i++) { b[at[i]].rpo = (int32_t)i; b[at[i]].idom = i ? (int32_t)at[below(i)] : below(2) ? -1 : (int32_t)at[0]; }
  for (uint32_t x = 0; x < 24u; x++) for (uint32_t y = 0; y < 24u; y++) {
    uint32_t want = UINT32_MAX;
    for (uint32_t p = x;; p = (uint32_t)b[p].idom) {
      for (uint32_t q = y;; q = (uint32_t)b[q].idom) { if (p == q) { want = p; break; } if (!b[q].rpo) break; }
      if (want != UINT32_MAX || !b[p].rpo) break;
    }
    if (dxOnceMeet(&fn, x, y) != want) return 1;
  }
  return 0;
}
int main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  unsigned bad = plan() + meshFormats(), trees = 0;
  for (unsigned i = 0; i < 1000000u; i++) bad += (unsigned)once(!neg && bad < 5u, 0);
  for (unsigned i = 0; i < 2000u; i++) trees += (unsigned)meet();
  const unsigned plain = plain_reads, odd = odd_reads;
  for (unsigned i = 0; i < 100000u; i++) bad += (unsigned)once(!neg && bad < 5u, 1);
  printf("Vertex reads with plain descriptors %u, with other descriptors %u\n", plain_reads - plain, odd_reads - odd);
  if (plain_reads - plain < 50000u || odd_reads - odd < 50000u) bad++;
  printf("%u reads (%u plain, %u the old way, %u came along with an earlier one), %u dwords count: %u blocks different; block trees: %u of 2000 wrong\n", plain_reads + odd_reads, plain_reads, odd_reads, along, counted, bad, trees);
  if (neg) return !(bad || trees);
  return bad || trees || plain_reads < 100000u || odd_reads < 100000u || counted < 100000u || along < 100000u;
}
