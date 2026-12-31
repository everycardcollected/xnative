// test_format_table.c [--neg]: a buffer format known only at run time, looked up in a constant table (LEAN_TABLE), against the code that works out all formats and chooses: the same bits for every format,
// selector, component count, address and data. Reads (dxEmitDynFormatLoad) and whole stores (dxEmitDynFormatStore, with the memory they leave). CPU only: both forms are written with the real emitter and run by
// a small interpreter of the module's instructions, which also counts how many a lane runs. --neg plants one fault after the other in the table form, and in the table; each must be noticed (exit 1 when all were).
#include "../../src/gpuc/backend/dxil_bc.c"
#include "../../src/gpuc/backend/dxil_emit.c"
#include <math.h>
#include <stdio.h>

enum { IN_W3 = 0x7a510003, IN_AT = 0x7a510004, IN_ROOM = 0x7a510005, IN_FIRST = 0x7a510006, IN_W = 0x7a510010 };
static uint32_t g_w3, g_at, g_room, g_first, g_w[4], g_mem[6];   // g_mem: the element's words with one more on either side, for stores
static int g_poison;
static uint64_t g_ran;       // instructions one lane ran
static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 11); }
static float asF(uint64_t v) { uint32_t u = (uint32_t)v; float f; memcpy(&f, &u, 4); return f; }
static uint32_t asU(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void die(const char *what, unsigned a) { fprintf(stderr, "format_table: the interpreter does not know %s %u\n", what, a); exit(2); }

static uint64_t constOf(const DxilMod *m, DxVal v) {
  const DxConst *c = &m->consts[v & ~DX_VAL_CONST];
  if (c->ty == DX_TY_I32) switch (c->v0) {
    case IN_W3: return g_w3; case IN_AT: return g_at; case IN_ROOM: return g_room; case IN_FIRST: return g_first;
    case IN_W: case IN_W + 1: case IN_W + 2: case IN_W + 3: return g_w[c->v0 - IN_W];
    default: break;
  }
  return c->v0;
}
static unsigned bitsOf(DxType t) { return t == DX_TY_I1 ? 1u : t == DX_TY_I8 ? 8u : t == DX_TY_I16 || t == DX_TY_HALF ? 16u : t == DX_TY_I64 ? 64u : 32u; }
static uint64_t cut(uint64_t v, DxType t) { unsigned b = bitsOf(t); return b == 64u ? v : v & ((1ull << b) - 1u); }
static int64_t sgn(uint64_t v, DxType t) { unsigned b = bitsOf(t); return b == 64u ? (int64_t)v : (int64_t)(v << (64u - b)) >> (64u - b); }

static uint64_t binop(const DxInst *in, uint64_t a, uint64_t b) {
  if (in->ty == DX_TY_FLOAT) {
    float x = asF(a), y = asF(b);
    switch (in->op) { case DX_BIN_ADD: return asU(x + y); case DX_BIN_SUB: return asU(x - y); case DX_BIN_MUL: return asU(x * y); default: die("float step", in->op); }
  }
  const uint64_t s = b & (bitsOf(in->ty) - 1u);
  switch (in->op) {
    case DX_BIN_ADD: return cut(a + b, in->ty); case DX_BIN_SUB: return cut(a - b, in->ty); case DX_BIN_MUL: return cut(a * b, in->ty);
    case DX_BIN_SHL: return cut(a << s, in->ty); case DX_BIN_LSHR: return a >> s; case DX_BIN_ASHR: return cut((uint64_t)(sgn(a, in->ty) >> s), in->ty);
    case DX_BIN_AND: return a & b; case DX_BIN_OR: return a | b; case DX_BIN_XOR: return a ^ b;
    default: die("step", in->op);
  }
  return 0;
}
static uint64_t cast(const DxInst *in, uint64_t a, DxType from) {
  switch (in->op) {
    case DX_CAST_TRUNC: return cut(a, in->ty); case DX_CAST_ZEXT: case DX_CAST_BITCAST: return a; case DX_CAST_SEXT: return cut((uint64_t)sgn(a, from), in->ty);
    case DX_CAST_UITOFP: return asU((float)a); case DX_CAST_SITOFP: return asU((float)sgn(a, from));
    // the emitter only uses these two results where they are defined; elsewhere they are thrown away by a choice
    case DX_CAST_FPTOUI: { float f = asF(a); return f > -1.0f && f < 4294967296.0f ? (uint32_t)f : 0u; }
    case DX_CAST_FPTOSI: { float f = asF(a); return f >= -2147483648.0f && f < 2147483648.0f ? (uint32_t)(int32_t)f : 0u; }
    case DX_CAST_FPEXT: { _Float16 h; uint16_t u = (uint16_t)a; memcpy(&h, &u, 2); return asU((float)h); }
    case DX_CAST_FPTRUNC: { _Float16 h = (_Float16)asF(a); uint16_t u; memcpy(&u, &h, 2); return u; }
    default: die("cast", in->op);
  }
  return 0;
}
static uint64_t cmp(const DxInst *in, uint64_t a, uint64_t b, DxType t) {
  if (t == DX_TY_FLOAT) {
    float x = asF(a), y = asF(b);
    switch (in->op) { case DX_FCMP_OGE: return x >= y; case DX_FCMP_OGT: return x > y; case DX_FCMP_OLT: return x < y; case DX_FCMP_ORD: return x == x && y == y; case DX_FCMP_UNO: return x != x || y != y; default: die("float compare", in->op); }
  }
  switch (in->op) {
    case DX_ICMP_EQ: return a == b; case DX_ICMP_NE: return a != b; case DX_ICMP_UGT: return a > b; case DX_ICMP_UGE: return a >= b; case DX_ICMP_ULT: return a < b; case DX_ICMP_ULE: return a <= b;
    case DX_ICMP_SGT: return sgn(a, t) > sgn(b, t); case DX_ICMP_SGE: return sgn(a, t) >= sgn(b, t); case DX_ICMP_SLT: return sgn(a, t) < sgn(b, t); case DX_ICMP_SLE: return sgn(a, t) <= sgn(b, t);
    default: die("compare", in->op);
  }
  return 0;
}
typedef struct { DxilMod *m; DxVal out[8]; unsigned n; uint64_t *val; uint64_t (*agg)[4]; } Prog;
static uint64_t valOf(const Prog *p, DxVal v) { return v & DX_VAL_CONST ? constOf(p->m, v) : p->val[v]; }
static void run(Prog *p, uint32_t out[8]) {
  DxilMod *m = p->m;
  uint32_t at = 0, from = 0;
  if (g_poison) memset(p->val, 0x5a, m->ninst * sizeof *p->val);   // a value that was never worked out must not look like one of the run before
  for (;;) {
    const DxBlock *b = &m->blks[at];
    uint64_t t[64];
    if (b->nphi > 64u) die("so many joins", b->nphi);
    for (uint32_t i = 0; i < b->nphi; i++) {
      const DxInst *in = &m->insts[b->phis[i]];
      int hit = 0;
      for (uint32_t k = 0; k < in->nargs && !hit; k += 2u) if (m->args[in->arg_off + k + 1u] == from) { t[i] = valOf(p, m->args[in->arg_off + k]); hit = 1; }
      if (!hit) die("the way into block", at);
    }
    for (uint32_t i = 0; i < b->nphi; i++) p->val[b->phis[i]] = t[i];
    uint32_t next = UINT32_MAX;
    for (uint32_t i = 0; i < b->ninst; i++) {
      const uint32_t id = b->insts[i];
      const DxInst *in = &m->insts[id];
      const uint32_t *a = m->args + in->arg_off;
      g_ran++;
      switch (in->kind) {
        case IK_BINOP: p->val[id] = binop(in, valOf(p, a[0]), valOf(p, a[1])); break;
        case IK_CAST: p->val[id] = cast(in, valOf(p, a[0]), dxValTypeOf(m, a[0])); break;
        case IK_CMP: p->val[id] = cmp(in, valOf(p, a[0]), valOf(p, a[1]), dxValTypeOf(m, a[0])); break;
        case IK_SELECT: p->val[id] = valOf(p, a[2]) ? valOf(p, a[0]) : valOf(p, a[1]); break;
        case IK_EXTRACT: p->val[id] = p->agg[a[0]][in->op]; break;
        case IK_CALL: {
          const uint32_t op = in->nargs ? (uint32_t)constOf(m, a[0]) : 0u;
          if (in->op == DX_FN_CREATE_HANDLE_HEAP || in->op == DX_FN_ANNOTATE_HANDLE) break;
          if (in->op == DX_FN_RAW_BUF_LOAD_I32) {   // the element's words from its aligned address on; others would be a wrong address
            const uint32_t w = ((uint32_t)valOf(p, a[2]) - (g_at & 0x3ffffffcu)) / 4u, mask = (uint32_t)constOf(m, a[4]);
            for (unsigned k = 0; k < 4u; k++) p->agg[id][k] = mask >> k & 1u ? (w + k < 4u ? g_w[w + k] : 0xbad00000u + k) : 0u;
          } else if (in->op == DX_FN_RAW_BUF_STORE_I32 || in->op == DX_FN_RAW_BUF_STORE_I16 || in->op == DX_FN_RAW_BUF_STORE_I8) {
            const uint32_t each = in->op == DX_FN_RAW_BUF_STORE_I32 ? 4u : in->op == DX_FN_RAW_BUF_STORE_I16 ? 2u : 1u, mask = (uint32_t)constOf(m, a[8]);
            const uint32_t b = (uint32_t)valOf(p, a[2]) - (g_at & 0x3ffffffcu) + 4u;
            if (b % each) die("store address", b);
            for (unsigned k = 0; k < 4u; k++) if (mask >> k & 1u) {
              if (b + each * (k + 1u) > sizeof g_mem) die("store outside", b);
              const uint32_t v = (uint32_t)valOf(p, a[4u + k]);
              memcpy((uint8_t *)g_mem + b + each * k, &v, each);
            }
          } else if (in->op == DX_FN_TERTIARY_F32 && op == DXOP_FMA) p->val[id] = asU(fmaf(asF(valOf(p, a[1])), asF(valOf(p, a[2])), asF(valOf(p, a[3]))));
          else if (in->op == DX_FN_BINARY_F32 && op == DXOP_FMAX) p->val[id] = asU(fmaxf(asF(valOf(p, a[1])), asF(valOf(p, a[2]))));
          else if (in->op == DX_FN_BINARY_F32 && op == DXOP_FMIN) p->val[id] = asU(fminf(asF(valOf(p, a[1])), asF(valOf(p, a[2]))));
          else if (in->op == DX_FN_UNARY_F32 && op == DXOP_ROUND_NE) p->val[id] = asU(rintf(asF(valOf(p, a[1]))));
          else if (in->op == DX_FN_UNARY_F32 && op == DXOP_SATURATE) p->val[id] = asU(fminf(fmaxf(asF(valOf(p, a[1])), 0.0f), 1.0f));
          else if (in->op == DX_FN_BINARY_I32) {
            const uint32_t x = (uint32_t)valOf(p, a[1]), y = (uint32_t)valOf(p, a[2]);
            const int xs = (int32_t)x < (int32_t)y;
            p->val[id] = op == DXOP_UMIN ? (x < y ? x : y) : op == DXOP_IMIN ? (xs ? x : y) : op == DXOP_IMAX ? (xs ? y : x) : (die("whole-number call", op), 0u);
          } else if (in->op == DX_FN_F16_TO_F32) { _Float16 h; uint16_t u = (uint16_t)valOf(p, a[1]); memcpy(&h, &u, 2); p->val[id] = asU((float)h); }
          else if (in->op == DX_FN_F32_TO_F16) { _Float16 h = (_Float16)asF(valOf(p, a[1])); uint16_t u; memcpy(&u, &h, 2); p->val[id] = u; }
          else die("call", in->op * 1000u + op);
          break; }
        case IK_GEP_RO: p->val[id] = valOf(p, a[1]); break;
        case IK_LOAD_I32: if (m->insts[a[0]].kind != IK_GEP_RO || p->val[a[0]] >= m->ro_nwords) die("table word", (unsigned)p->val[a[0]]); p->val[id] = m->ro_words[p->val[a[0]]]; break;
        case IK_BR: next = in->op; break;
        case IK_CONDBR: next = valOf(p, a[0]) ? in->op : in->flags; break;
        case IK_RET: for (unsigned k = 0; k < p->n; k++) out[k] = (uint32_t)valOf(p, p->out[k]); return;
        default: die("instruction", in->kind);
      }
      if (next != UINT32_MAX) break;
    }
    if (next == UINT32_MAX) die("the end of block", at);
    from = at; at = next;
  }
}
enum { READ = 1, WRITE };
// READ: a read through a buffer's descriptor; WRITE: a store through one, whose result is the memory.
static Prog make(unsigned lean, unsigned cnt, int whole, int f16) {
  Prog p = {0};
  static V2Func fn;
  static uint32_t exits[4];
  DxEmit *e = calloc(1, sizeof *e);
  DxilMod *m = p.m = dxilModCreate(32, 1, 1, 32);
  if (!e || !m) exit(2);
  t_dx_lean = lean;
  static BddId always = BDD_TRUE;
  static V2Block blocks[4];
  for (unsigned k = 0; k < 4u; k++) blocks[k].path_bdd = BDD_NONE;
  fn.nval = 1u; fn.val_bdd = &always; fn.blocks = blocks;   // the store always runs
  e->m = m; e->fn = &fn; e->blk_exit = exits; e->native_f16 = f16; e->band_cache_bb = UINT32_MAX;
  while (m->nblk < 1u) (void)dxilAddBlock(m);
  dxilSetBlock(m, 0u);
  e->band_base_v = dxilConstI32(m, 0u); e->samp_lo_v = dxilConstI32(m, 0u); e->has_samp_v = dxilConstI1(m, false);
  e->hi0_sh_v = e->hi1_sh_v = dxilConstI64(m, 0u);
  if (whole == WRITE) {
    DxVal c0 = dxilConstI32(m, 0u), w[4] = { c0, c0, c0, dxilConstI32(m, IN_W3) }, x[4];
    DxBufInfo bi = { .at64 = dxilBinop(m, DX_TY_I64, DX_BIN_OR, dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, dxilConstI32(m, IN_AT)), dxilConstI64(m, 600ull << 30), 0u),   // inside the game's memory, else nothing is written
                     .room = dxilConstI32(m, IN_ROOM), .first = dxilCmp(m, DX_ICMP_NE, dxilConstI32(m, IN_FIRST), c0) };
    for (unsigned k = 0; k < cnt; k++) x[k] = dxilConstI32(m, IN_W + k);
    dxEmitDynFormatStore(e, w, bi, c0, x, cnt, 0u, 1u);
  } else {
    DxVal c0 = dxilConstI32(m, 0u), w[4] = { c0, c0, c0, dxilConstI32(m, IN_W3) }, parts[4], oob[4];
    DxBufInfo bi = { .at64 = dxilCast(m, DX_TY_I64, DX_CAST_ZEXT, dxilConstI32(m, IN_AT)) };
    dxEmitDynFormatLoad(e, w, &bi, cnt, 1u, parts, oob);
    for (unsigned k = 0; k < cnt; k++) { p.out[p.n++] = parts[k]; p.out[p.n++] = oob[k]; }
  }
  dxilRetVoid(m);
  if (m->oom || e->failed) { fprintf(stderr, "format_table: no module\n"); exit(2); }
  free(e);
  p.val = calloc(m->ninst, sizeof *p.val); p.agg = calloc(m->ninst, sizeof *p.agg);
  return p;
}
static void drop(Prog *p) { free(p->val); free(p->agg); dxilModFree(p->m); }

static void words(void) {
  static const uint32_t kEdge[] = { 0u, ~0u, 0x80000000u, 0x7fffffffu, 0x80808080u, 0x7f7f7f7fu, 0x81818181u, 0x80008000u, 0x7fff7fffu, 0x80018001u, 0x7c007c00u, 0xfc00fc00u, 0x7e007e00u, 0x7c017c01u,
                                    0x00010001u, 0x03ff03ffu, 0x04000400u, 0x3c00bc00u, 0x00000001u, 0x007fffffu, 0x7f800000u, 0x7fc00000u, 0x7f800001u, 0x40100400u, 0x80200802u, 0x200802ffu };
  for (unsigned k = 0; k < 4u; k++) g_w[k] = rnd() % 3u ? rnd() ^ rnd() << 16 : kEdge[rnd() % (sizeof kEdge / sizeof *kEdge)];
}
// How often the two forms give other bits, over all formats (or modes) and `rounds` draws of the rest each.
static uint64_t compare(Prog *a, Prog *b, int whole, unsigned rounds, uint64_t *cases, uint64_t ran[2]) {
  uint64_t bad = 0;
  for (unsigned f = 0; f < 128u; f++) for (unsigned r = 0; r < rounds; r++) {
    uint32_t x[8] = {0}, y[8] = {0};
    words();
    const uint32_t sel = r % 4u ? 0xfacu : rnd() & 0xfffu;   // X, Y, Z, W; or any
    g_w3 = (rnd() & 0xfff80000u) | f << 12 | sel;
    g_at = 0x10000000u + (rnd() & 0xffffffu);
    g_room = rnd() % 8u ? rnd() | 1u : 0u; g_first = rnd() % 8u == 0u;
    uint32_t mem[6], got[6];
    for (unsigned k = 0; k < 6u; k++) g_mem[k] = mem[k] = rnd() ^ rnd() << 16;
    g_ran = 0; run(a, x); ran[0] += g_ran;
    memcpy(got, g_mem, sizeof got); memcpy(g_mem, mem, sizeof mem);
    g_ran = 0; run(b, y); ran[1] += g_ran;
    ++*cases;
    if (whole == WRITE) { memcpy(x, got, sizeof got); memcpy(y, g_mem, sizeof g_mem); }
    if (memcmp(x, y, sizeof x) && ++bad <= 3u && !getenv("QUIET"))
      fprintf(stderr, "format_table: %s %u, descriptor %08x, words %08x %08x %08x %08x: %08x %08x %08x %08x against %08x %08x %08x %08x\n", whole == WRITE ? "write" : "read", f, g_w3, g_w[0], g_w[1], g_w[2], g_w[3],
              x[0], x[1], x[2], x[3], y[0], y[1], y[2], y[3]);
  }
  return bad;
}
int main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  if (!neg) {
    uint64_t bad = 0, cases = 0;
    for (int whole = READ; whole <= WRITE; whole++) for (unsigned cnt = 1u; cnt <= 4u; cnt++) for (int f16 = 0; f16 < 2; f16++) {
      Prog a = make(0u, cnt, whole, f16), b = make(LEAN_TABLE, cnt, whole, f16);
      uint64_t ran[2] = {0};
      bad += compare(&a, &b, whole, 4000u, &cases, ran);
      drop(&a); drop(&b);
    }
    // What one lane runs, by format, for a read of three components with the plain selector.
    static const struct { uint8_t f; const char *n; } kShow[] = { {74, "RGB32 float"}, {77, "RGBA32 float"}, {71, "RGBA16 float"}, {66, "RGBA16 snorm"}, {29, "RG16 float"}, {57, "RGBA8 snorm"}, {50, "2_10_10_10 unorm"}, {51, "2_10_10_10 snorm"}, {13, "R16 float"} };
    Prog a = make(0u, 3u, 1, 1), b = make(LEAN_TABLE, 3u, 1, 1);
    for (unsigned i = 0; i < sizeof kShow / sizeof *kShow; i++) {
      uint32_t o[8]; uint64_t n[2];
      words(); g_at = 0x10000000u; g_room = 1u; g_w3 = (uint32_t)kShow[i].f << 12 | 0xfacu;
      g_ran = 0; run(&a, o); n[0] = g_ran; g_ran = 0; run(&b, o); n[1] = g_ran;
      printf("format_table: %-17s %4llu instructions a lane without, %4llu with the branch\n", kShow[i].n, (unsigned long long)n[0], (unsigned long long)n[1]);
    }
    drop(&a); drop(&b);
    a = make(0u, 4u, WRITE, 1); b = make(LEAN_TABLE, 4u, WRITE, 1);
    static const struct { uint8_t f; const char *n; } kPut[] = { {71, "RGBA16 float"}, {36, "10_11_11 float"} };
    for (unsigned i = 0; i < 2u; i++) {
      uint32_t o[8]; uint64_t n[2];
      words(); g_at = 0x10000000u; g_room = 1u; g_w3 = (uint32_t)kPut[i].f << 12 | 0xfacu;
      g_ran = 0; run(&a, o); n[0] = g_ran; g_ran = 0; run(&b, o); n[1] = g_ran;
      printf("format_table: write %-11s %4llu instructions a lane without, %4llu with the branch\n", kPut[i].n, (unsigned long long)n[0], (unsigned long long)n[1]);
    }
    drop(&a); drop(&b);
    printf("format_table: %llu cases, %llu different\n", (unsigned long long)cases, (unsigned long long)bad);
    return bad != 0;
  }
  // One fault at a time in the branching form: a float or whole-number step, a compare, a choice or a join that is wrong. Dead or unreachable ones cannot be noticed: only faults in instructions that a case ran count.
  g_poison = 1;
  (void)setenv("QUIET", "1", 1);
  unsigned planted = 0, noticed = 0;
  for (int whole = READ; whole <= WRITE; whole++) {
  Prog a = make(0u, 4u, whole, 1), b = make(LEAN_TABLE, 4u, whole, 1);
  for (uint32_t i = 0; i < b.m->ninst; i++) {
    DxInst *in = &b.m->insts[i], old = *in;
    uint32_t *g = b.m->args + in->arg_off, was[3] = {0};
    if (in->nargs) memcpy(was, g, (in->nargs < 3u ? in->nargs : 3u) * sizeof *g);
    if (in->kind == IK_CONDBR) { in->op = old.flags; in->flags = old.op; }           // the wrong arm
    else if (in->kind == IK_PHI && in->nargs >= 4u && g[0] != g[2]) {                 // another arm's value
      g[0] = was[2];
    }
    else continue;
    uint64_t cases = 0, ran[2] = {0};
    planted++;
    if (compare(&a, &b, whole, 60u, &cases, ran)) noticed++;
    else printf("format_table --neg: not noticed: %s %u in block %u\n", old.kind == IK_PHI ? "join" : "branch", i, old.bb);
    *in = old;
    if (in->nargs) memcpy(g, was, (in->kind == IK_PHI ? 2u : in->nargs < 3u ? in->nargs : 3u) * sizeof *g);
  }
  // One bit at a time wrong in the table: a place, a width, the kind, the size or the one of a format.
  for (unsigned f = 0; f < 128u; f++) for (unsigned k = 0; k < 4u; k++) {
    DxFmtDesc d;
    if (!dxFmtDescribe(f, &d) || d.layout == DXF_L_NONE) continue;
    const uint32_t *row = b.m->ro_words + 4u * f;
    if (whole == WRITE && (k == 3u || (k == 0u && (d.nch == 1u || (row[1] & 0xffu) == 32u)))) continue;   // a store has no one, and does not ask for the place of a first component or of whole words
    if (whole == WRITE && k == 1u && d.nch == 1u && ((row[1] & 0xffu) == 32u || (row[2] & 0xffu) == DXK_HALF)) continue;   // the width of a lone half or whole word changes nothing
    const unsigned c = d.nch > 1u ? 8u : 0u;   // the second component where there is one
    const uint32_t bit = k == 0u ? 1u << c : k == 1u ? row[1] & 0xffu << c : k == 3u ? 2u : whole == WRITE ? 1u << 24 : 1u;
    b.m->ro_words[4u * f + k] ^= bit;
    uint64_t cases = 0, ran[2] = {0};
    planted++;
    if (compare(&a, &b, whole, 60u, &cases, ran)) noticed++; else printf("format_table --neg: not noticed: %s format %u word %u\n", whole == WRITE ? "write" : "read", f, k);
    b.m->ro_words[4u * f + k] ^= bit;
  }
  drop(&a); drop(&b);
  }
  printf("format_table --neg: %s%u/%u planted faults noticed\n", noticed == planted ? "ALL " : "", noticed, planted);
  return noticed == planted ? 1 : 0;
}
