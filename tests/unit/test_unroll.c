// test_unroll.c: loops written out (programUnroll, src/gpuc/compile/unroll.c). Small programs of the console with known numbers of turns, each with one atomic a turn: that many must stand in the result.
// CPU only; Apple's converter is not called.
//   test_unroll         the number of atomics in today's form and with GPU_F_PROVEN is the one written beside each program
//   test_unroll --neg   a fault is planted in the count of turns (unrollPlant): the answers must then be wrong (exit 0 when each is noticed)
#include "compile/gpuc.h"
#include "v2/v2.h"
#include "backend/dxil_emit.h"
#include "shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int alonePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int alonePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}
static int noConverter(const uint8_t *d, size_t n) { (void)d; (void)n; return 1; }
static int g_seen; static unsigned g_adds, g_ways;
extern int unrollPlant;
static void look(const V2Func *fn) {   // distinct atomics, and whether a way back is left
  g_seen++; g_adds = g_ways = 0;
  for (uint32_t k = 0; k < fn->c->nop; k++) for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i];
    if (in->src_op != k || (in->flags & V2_F_DEAD) || !(in->flags & V2_F_SIDE_FX) || !fn->blocks[in->block].reachable || strcmp(fn->c->op[k].i.row->name, "buffer_atomic_add")) continue;
    g_adds++; break;
  }
  for (uint32_t b = 0; b < fn->nblock; b++) for (int j = 0; j < fn->blocks[b].nsucc; j++) g_ways += fn->blocks[b].reachable && fn->blocks[fn->blocks[b].succ[j]].rpo <= fn->blocks[b].rpo;
}

enum { ONE = 129, V = 256, LOAD = 12, ADD = 50, VCC = 106, M0 = 124, S = 34 };   // S: s34 counts
static uint32_t c[128], n;
static uint32_t vop1(unsigned op, unsigned vd, unsigned s) { return 0x7e000000u | vd << 17 | op << 9 | s; }
static uint32_t sop1(unsigned op, unsigned d, unsigned s) { return 0xbe800000u | d << 16 | op << 8 | s; }
static uint32_t sop2(unsigned op, unsigned d, unsigned a, unsigned b) { return 0x80000000u | op << 23 | d << 16 | b << 8 | a; }
static uint32_t sopc(unsigned op, unsigned a, unsigned b) { return 0xbf000000u | op << 16 | b << 8 | a; }
static void sopk(unsigned op, unsigned d, int imm) { c[n++] = 0xb0000000u | op << 23 | d << 16 | ((uint32_t)imm & 0xffffu); }
static void jump(unsigned op, uint32_t at, uint32_t to) { c[at] = 0xbf800000u | op << 16 | ((to - at - 1u) & 0xffffu); }   // 4 scc0, 5 scc1, 6 vccz
static void buf(unsigned op, unsigned v) { c[n++] = 0xe0000000u | op << 18 | 1u << 13; c[n++] = 5u | v << 8 | 5u << 16 | 128u << 24; }   // buffer[lane]
enum { UP, DOWN, SIGNED, UNSIGNED, LOADED, CLOBBERED, LONG, LEAVES, TWO_ENDS, PLAIN, INNER };
static void make(int what) {
  n = 0;
  c[n++] = 0xf4000000u | 2u << 18 | 20u << 6 | 4u; c[n++] = 0x7du << 25;                          // s[20:23] = the buffer
  c[n++] = 0xf4000000u | 1u << 18 | 24u << 6 | 5u; c[n++] = 0x7du << 25; c[n++] = 0xbf8cc07fu;    // s[24:25] = two words nobody knows
  c[n++] = vop1(1, 5, V + 0); for (unsigned v = 1; v < 5; v++) c[n++] = vop1(1, v, ONE);
  sopk(0, S, what == DOWN ? 13 : what == SIGNED || what == UNSIGNED ? -3 : 0); c[n++] = sop1(3, 35, 128 + 2);
  if (what == LOADED) c[n++] = sop1(3, S, 24);
  const uint32_t top = n; uint32_t out = 0;
  if (what != PLAIN) { c[n++] = sop2(14, M0, S, 128 + 3); c[n++] = vop1(66, 1, V + 5); }           // m0 = s34 & 3; v[1 + m0] = v5
  buf(ADD, 1);
  if (what == LEAVES) { c[n++] = 0x7c000000u | 0xc4u << 17 | 1u << 9 | (V + 5); out = n++; }       // vcc = v5 > v1; out when no lane has it
  if (what == TWO_ENDS) { c[n++] = sopc(0, S, 128 + 5); out = n++; }                               // out in the sixth turn, before the count is through
  if (what == INNER) { c[n++] = sopc(6, S, 128 + 4); const uint32_t at = n++; buf(ADD, 2); jump(4, at, n); }   // a second atomic in turn 4 only
  if (what == CLOBBERED) c[n++] = sop2(0, S, S, 24);
  if (what == DOWN) { c[n++] = sop2(1, S, S, ONE); c[n++] = sopc(7, S, 128); }                     // s34 -= 1; again while it is not 0
  else { sopk(15, S, 1); c[n++] = sopc(what == SIGNED ? 2 : what == UNSIGNED ? 8 : 6, S, what == LONG ? 255 : what == SIGNED ? 128 + 2 : 128 + 13); if (what == LONG) c[n++] = 100; }
  const uint32_t at = n++; jump(what == DOWN || what == UNSIGNED ? 5 : 4, at, top);
  if (out) jump(what == LEAVES ? 6 : 5, out, n);
  buf(ADD, 2); buf(ADD, 3); buf(ADD, 4); buf(ADD, 1); c[n++] = 0xbf810000u;
}
static int run(int what, uint32_t flags) {   // the atomics in the loop, or -1: it did not come to the emitter
  make(what);
  gpuInit init[] = {{GPU_IN_USER, 0, 8, 12, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
  p.stage = GPU_COMPUTE; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP | flags; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16;
  p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2; p.user_words = 12;
  gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
  g_seen = 0; const gpuErr e = gpuCompile(&p, &o, &r); if (!g_seen) printf("   not emitted: answer %d, %s\n", (int)e, r.why); gpuFree(&r);
  return g_seen ? (int)g_adds - 4 : -1;
}
static const struct { const char *name; int what, today, proven, ways, plant; } T[] = {
  {"0 to 13", UP, 1, 13, 0, 1},
  {"13 down to 0", DOWN, 1, 13, 0, 1},
  {"-3 up to above 2, with a sign", SIGNED, 1, 6, 0, 1},
  {"-3 while above 13, without one: until it is 0", UNSIGNED, 1, 3, 0, 0},
  {"from a word nobody knows", LOADED, 1, 1, 1, 0},
  {"a word nobody knows is added on the way", CLOBBERED, 1, 1, 1, 2},
  {"100 turns", LONG, 1, 1, 1, 0},
  {"lanes may leave earlier", LEAVES, 1, 13, 0, 1},
  {"out in the sixth turn", TWO_ENDS, 1, 6, 0, 1},
  {"no register by the turn", PLAIN, 1, 1, 1, 0},
  {"something done in one turn only", INNER, 2, 14, 0, 1},
};
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); int bad = 0;
  gpuc2DxilFuncTap = look; gpuc2DxilBlobTap = noConverter;
  for (size_t i = 0; i < sizeof T / sizeof *T; i++) {
    if (neg && !T[i].plant) continue;
    unrollPlant = neg ? T[i].plant : 0;
    const int a = run(T[i].what, 0), b = run(T[i].what, GPU_F_PROVEN), right = a == T[i].today && b == T[i].proven && (int)g_ways == T[i].ways, fine = a >= 0 && b >= 0 && (neg ? !right : right);
    bad += !fine;
    printf("test_unroll%s: %s: %d atomics, proven %d, %u ways back%s\n", neg ? " --neg" : "", T[i].name, a, b, g_ways, fine ? neg ? " (the planted fault was noticed)" : "" : "   WRONG");
  }
  return bad != 0;
}
