// test_rows.c: a row of a texture table is read once (v2RowsOnce, src/gpuc/v2/opt2.c). Small pixel programs of the console that read a texture for each pixel from a table, twice, each with a known answer.
// CPU only; Apple's converter is not called.
//   test_rows         every program gets the answer written beside it, and the program left over is a sound one
// Also: a sampler written into the program, with which a missing picture reads as zeros, needs no test of the result (dxStandInZero, dxil_emit.c).
//   test_rows --neg   one condition of the proof is left out at a time (v2RowsPlant): the answers must then be wrong (exit 0 when each is noticed)
#include "compile/gpuc.h"
#include "v2/v2.h"
#include "backend/dxil_emit.h"
#include "shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int rowsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int rowsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}
static uint8_t g_text[1u << 20]; static size_t g_len;
static int noConverter(const uint8_t *d, size_t n) { if (g_len + n <= sizeof g_text) memcpy(g_text + g_len, d, n); g_len += n; return 1; }
static V2RowsTold g_told; static int g_seen, g_loops, g_open, g_plant; static char g_err[160];
static void look(const V2Func *cf) {
  V2Func *fn = (V2Func *)cf; g_seen++; g_loops = (int)fn->stat_wf_elim;
  if (g_open) {   // as if somebody looked at the later picture in every pixel: only a later pass could make such a program, so the test does
    for (uint32_t i = 0; i < fn->ninst; i++) if (!(fn->insts[i].flags & V2_F_DEAD) && fn->insts[i].kind == V2_OP_IMG_OP && fn->insts[i].dst < fn->nval_demand) fn->val_demand[fn->insts[i].dst] = BDD_TRUE;
    v2RowsPlant = g_plant; (void)v2RowsOnce(fn); v2RowsPlant = 9;
  }
  g_told = v2RowsTold; g_err[0] = 0; if (gpuc2Verify(fn, g_err, sizeof g_err) == 0) g_err[0] = 0;
}

enum { VCC = 106, EXEC = 126, V = 256, ALL = 38 };
static uint32_t c[256], n;
static uint32_t vop1(unsigned op, unsigned vd, unsigned s) { return 0x7e000000u | vd << 17 | op << 9 | s; }
static uint32_t vop2(unsigned op, unsigned vd, unsigned s, unsigned v1) { return op << 25 | vd << 17 | v1 << 9 | s; }
static uint32_t vopc(unsigned op, unsigned s, unsigned v1) { return 0x3eu << 25 | op << 17 | v1 << 9 | s; }
static uint32_t sop1(unsigned op, unsigned d, unsigned s) { return 0xbe800000u | d << 16 | op << 8 | s; }
static uint32_t sop2(unsigned op, unsigned d, unsigned a, unsigned b) { return 0x80000000u | op << 23 | d << 16 | b << 8 | a; }
static void jump(unsigned op, uint32_t at, uint32_t to) { c[at] = 0xbf800000u | op << 16 | ((to - at - 1u) & 0xffffu); }
static void start(void) {   // every pixel of the quad takes part; v2, v3 = two numbers; s[2:3] = the table; the sum in v10..v13
  n = 0; c[n++] = sop1(10, EXEC, EXEC); c[n++] = sop1(4, ALL, EXEC);
  c[n++] = 2u << 18 | 0x3du << 26 | 32u << 6; c[n++] = 125u << 25;   // s[32:35] = the sampler
  c[n++] = sop1(3, 3, 128); c[n++] = vop1(7, 2, V + 0); c[n++] = vop1(7, 3, V + 1);
  for (unsigned i = 0; i < 4; i++) c[n++] = vop1(1, 10 + i, 128);
}
static void row(unsigned num) {   // sum += the texture with the number in v[num], for the pixels switched on
  c[n++] = sop1(4, 36, EXEC); const uint32_t top = n;
  c[n++] = vop1(2, 20, V + num); c[n++] = vopc(0xc2, 20, num); c[n++] = sop1(36, 22, VCC);                 // the first pixel's number; who has it too
  c[n++] = sop2(30, 21, 20, 128 + 5); c[n++] = 3u << 18 | 0x3du << 26 | 24u << 6 | 1u; c[n++] = 21u << 25;   // s[24:31] = its row
  c[n++] = 0xf0800f08u; c[n++] = 4u << 8 | 24u / 4u << 16 | 32u / 4u << 21;
  c[n++] = sop2(21, EXEC, 22, EXEC); const uint32_t at = n++; jump(9, at, top); c[n++] = sop1(4, EXEC, 36);
  for (unsigned i = 0; i < 4; i++) c[n++] = vop2(3, 10 + i, V + 4 + i, 10 + i);
}
static void only(unsigned s) { c[n++] = vopc(0xc4, s, 0); c[n++] = sop2(15, EXEC, ALL, VCC); }   // the pixels with v0 below s[s]
static void all(void) { c[n++] = sop1(4, EXEC, ALL); }
static void out(void) { all(); c[n++] = 0xf800180fu; c[n++] = 10u | 11u << 8 | 12u << 16 | 13u << 24; c[n++] = 0xbf810000u; }
static void again(void) { start(); row(2); only(0); row(2); out(); }
static void thrice(void) { start(); row(2); only(0); row(2); only(1); row(2); out(); }
static void twice(void) { start(); only(0); row(2); row(2); out(); }
static void others(void) { start(); only(0); row(2); only(1); row(2); out(); }
static void number(void) { start(); row(2); only(0); row(3); out(); }
static void branch(void) { start(); c[n++] = 0xbf000000u | 7u << 16 | 128u << 8; const uint32_t at = n++; row(2); jump(4, at, n); row(2); out(); }   // if (s0 != 0) the first one
static void written(void) {
  start(); row(2); c[n++] = 2u << 18 | 0x3du << 26 | 16u << 6; c[n++] = 125u << 25 | 64u; c[n++] = 0xe0000000u | 28u << 18; c[n++] = 10u << 8 | 4u << 16 | 128u << 24; only(0); row(2); out();   // buffer s[16:19] = v10
}
static uint32_t g_smp[4];
static void made(void) { start(); for (unsigned i = 0; i < 4; i++) { c[n++] = sop1(3, 32 + i, 255); c[n++] = g_smp[i]; } row(2); out(); }
static int run(void (*make)(void), uint32_t flags) {
  make(); gpuInit init[] = {{GPU_IN_USER, 0, 0, 4, 0}, {GPU_IN_POS, 1, 0, 1, 0}, {GPU_IN_POS, 1, 1, 1, 1}}; gpuProgram p; memset(&p, 0, sizeof p);
  p.stage = GPU_PIXEL; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP | flags; p.float_mode = 0xc0; p.sgprs = 48; p.vgprs = 16; p.init = init; p.ninit = 3; p.user_words = 4; p.export_format[0] = 9;
  gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1}; gpuResult r = {0};
  g_len = 0; g_seen = 0; memset(&v2RowsTold, 0, sizeof v2RowsTold); memset(&g_told, 0, sizeof g_told); const gpuErr e = gpuCompile(&p, &o, &r); if (!g_seen) printf("   not emitted: answer %d, %s\n", (int)e, r.why); gpuFree(&r);
  return g_seen;
}
static const struct { const char *name; void (*make)(void); unsigned gone, checks; int plant, open; } T[] = {
  {"all pixels, then some", again, 1, 1, 0, 0},
  {"all pixels, then some, then others", thrice, 2, 2, 0, 0},
  {"the same pixels twice (an older step has taken the second)", twice, 0, 0, 0, 0},
  {"some pixels, then others", others, 0, 0, 1, 0},
  {"the later picture is looked at everywhere", again, 0, 0, 2, 1},
  {"a program that writes memory", written, 0, 0, 3, 0},
  {"the first read only on one way", branch, 0, 0, 4, 0},
  {"another number", number, 0, 0, 5, 0},
};
extern int dxStandInZeroPlant;
static const struct { const char *name; uint32_t w[4], flags; int free, plant; } Z[] = {   // plant: the condition this row stands for
  {"repeats", {0u, 0xc00000u, 0x18500000u, 0u}, GPU_F_PROVEN | GPU_F_SHORT_PIXEL, 1, 0},
  {"transparent outside", {0x1b6u, 0xc00000u, 0x14500000u, 0u}, GPU_F_PROVEN | GPU_F_SHORT_PIXEL, 1, 0},
  {"opaque black outside", {0x1b6u, 0xc00000u, 0x14500000u, 1u << 30}, GPU_F_PROVEN | GPU_F_SHORT_PIXEL, 0, 1},
  {"opaque white outside", {0x1b6u, 0xc00000u, 0x14500000u, 2u << 30}, GPU_F_PROVEN | GPU_F_SHORT_PIXEL, 0, 1},
  {"a way of repeating the layer can't make", {4u, 0xc00000u, 0x18500000u, 0u}, GPU_F_PROVEN | GPU_F_SHORT_PIXEL, 0, 2},
  {"the smallest of the neighbours", {1u << 29, 0xc00000u, 0x18500000u, 0u}, GPU_F_PROVEN | GPU_F_SHORT_PIXEL, 0, 2},
  {"the usual form", {0u, 0xc00000u, 0x18500000u, 0u}, GPU_F_SHORT_PIXEL, 0, 0},
};
static int zeros(int neg) {   // the rule is on when leaving out its conditions changes nothing in what is written, and another text than without it
  static uint8_t was[sizeof g_text]; int bad = 0;
  for (size_t i = 0; i < sizeof Z / sizeof *Z; i++) {
    if (neg && !Z[i].plant) continue;
    memcpy(g_smp, Z[i].w, sizeof g_smp); dxStandInZeroPlant = 3; int seen = run(made, Z[i].flags); const size_t l = g_len; memcpy(was, g_text, l < sizeof was ? l : 0);   // 3: never
    dxStandInZeroPlant = neg ? Z[i].plant : 0; seen &= run(made, Z[i].flags); dxStandInZeroPlant = 0;
    const int free = l != g_len || memcmp(was, g_text, l), fine = seen && l && l < sizeof was && (g_loops || !(Z[i].flags & GPU_F_PROVEN)) && (neg ? free != Z[i].free : free == Z[i].free); bad += !fine;
    printf("test_rows%s: a missing picture, the sampler: %s: %s%s\n", neg ? " --neg" : "", Z[i].name, free ? "no test of the result" : "the result is tested", fine ? neg ? " (the planted fault was noticed)" : "" : "   WRONG");
  }
  return bad;
}
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_PS", "1", 1); setenv("XNATIVE_DEAD_QUADS", "0", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); int bad = 0;
  gpuc2DxilFuncTap = look; gpuc2DxilBlobTap = noConverter;
  for (size_t i = 0; i < sizeof T / sizeof *T; i++) {
    if (neg && !T[i].plant) continue;
    g_open = T[i].open; g_plant = neg ? T[i].plant : 0; v2RowsPlant = g_open ? 9 : g_plant;
    const int seen = run(T[i].make, GPU_F_PROVEN), right = g_told.gone == T[i].gone && g_told.checks == T[i].checks, fine = seen && g_loops >= 2 && (neg ? !right : right && !g_err[0]); bad += !fine;
    printf("test_rows%s: %s: %d loops gone, %u reads, %u gone, %u checks gone%s%s%s\n", neg ? " --neg" : "", T[i].name, g_loops, g_told.reads, g_told.gone, g_told.checks, g_err[0] ? ", " : "", g_err, fine ? neg ? " (the planted fault was noticed)" : "" : "   WRONG");
  }
  g_open = 0; v2RowsPlant = 0; const int seen = run(again, 0u); bad += !seen || g_told.gone; printf("test_rows: without the option %u gone%s\n", g_told.gone, seen && !g_told.gone ? "" : "   WRONG");
  bad += zeros(neg);
  return bad != 0;
}
