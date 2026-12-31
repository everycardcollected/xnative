// test_alone.c: one console lane a thread (SHADER_OPT_ALONE, src/gpuc/v2/alone2.c). Small programs of the console, each with a known answer: which questions to the wave a lane may answer for
// itself, which must stay, and when the whole program must keep its usual form. CPU only; Apple's converter is not called.
//   test_alone         every program gets the answer written beside it
//   test_alone --neg   one check of the proof is left out at a time (v2AlonePlant): the answers must then be wrong (exit 0 when each is noticed)
#include "compile/gpuc.h"
#include "v2/v2.h"
#include "backend/dxil_emit.h"
#include "shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef ALONE_TEXT
#define ALONE_TEXT(t, n) (void)0   // test_form_versions.c listens here
#endif
int alonePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int alonePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; ALONE_TEXT(t, n); *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}
static int noConverter(const uint8_t *d, size_t n) { (void)d; (void)n; return 1; }
static V2Alone g_told; static int g_ok, g_seen;
static void look(const V2Func *cfn) {
  V2Func *fn = (V2Func *)cfn;
  uint8_t *ask = calloc(fn->ninst + 1u, 1u); if (!ask) abort();
  g_ok = v2Alone(fn, ask, &g_told); g_seen++; free(ask);
}

enum { VCC = 106, EXEC = 126, ONE = 129, V = 256, LANES = 5 };   // ONE: the constant 1; LANES: the register with the lane's number
static uint32_t c[1024], n; static int g_pixel;
static uint32_t vop1(unsigned op, unsigned vd, unsigned s) { return 0x7e000000u | vd << 17 | op << 9 | s; }
static uint32_t vop2(unsigned op, unsigned vd, unsigned s, unsigned v1) { return op << 25 | vd << 17 | v1 << 9 | s; }
static uint32_t vopc(unsigned op, unsigned s, unsigned v1) { return 0x3eu << 25 | op << 17 | v1 << 9 | s; }
static uint32_t sop1(unsigned op, unsigned d, unsigned s) { return 0xbe800000u | d << 16 | op << 8 | s; }
static uint32_t sop2(unsigned op, unsigned d, unsigned a, unsigned b) { return 0x80000000u | op << 23 | d << 16 | b << 8 | a; }
static void jump(unsigned op, uint32_t at, uint32_t to) { c[at] = 0xbf800000u | op << 16 | ((to - at - 1u) & 0xffffu); }
static void load(unsigned v, unsigned index) { c[n++] = 0xe0000000u | 12u << 18 | 1u << 13; c[n++] = index | v << 8 | 5u << 16 | 128u << 24; }    // v = buffer[index], one word
static void store(unsigned v) { c[n++] = 0xe0000000u | 28u << 18 | 1u << 13; c[n++] = 5u | v << 8 | 5u << 16 | 128u << 24; }                       // buffer[lane] = v
static void start(void) {
  n = 0;
  if (g_pixel) { c[n++] = 0xf4000000u | 3u << 18 | 40u << 6 | 5u; c[n++] = 0x7du << 25; c[n++] = 0xf4000000u | 2u << 18 | 48u << 6 | 6u; c[n++] = 0x7du << 25; }   // s[40:47] = a picture, s[48:51] = a sampler
  c[n++] = 0xf4000000u | 2u << 18 | 20u << 6 | 4u; c[n++] = 0x7du << 25; c[n++] = 0xbf8cc07fu;   // s[20:23] = the buffer
  c[n++] = vop1(1, 5, V + 0);                                                                     // v5 = the lane's number
  c[n++] = vop1(1, 1, 128); c[n++] = sop1(3, 30, ONE);                                            // v1 = 0, s30 = 1
}
// if (lane < 5) v1 = buffer[lane]; the wave asks before it goes round the read. what: 1 also s30 = 7 in there, which every lane reads later; 2 also a store by all lanes in there
static void skip(int what) {
  start(); c[n++] = vopc(0xc4, 128 + 5, 5); c[n++] = sop1(0x24, 2, VCC); const uint32_t at = n++;   // vcc = 5 > v5; s[2:3] = exec, exec &= vcc; none left: go round
  load(1, 5); c[n++] = 0xbf8c0000u; c[n++] = vop2(0x25, 1, V + 5, 1);
  if (what == 1) c[n++] = sop1(3, 30, 128 + 7);
  if (what == 2) { c[n++] = sop1(4, EXEC, 2); store(5); }
  jump(8, at, n); c[n++] = sop1(4, EXEC, 2);
  if (what == 1) c[n++] = vop2(0x25, 1, 30, 1);
  store(1);
}
// v2 = lane & 3; do { v1 += buffer[v2]; } while (v2-- > 0), each lane its own number of turns. what: 1 the wave counts its turns in s30 and all lanes add them up afterwards
static void loop(int what) {
  start(); c[n++] = vop2(0x1b, 2, 128 + 3, 5); c[n++] = sop1(4, 2, EXEC);
  const uint32_t top = n;
  load(3, 2); c[n++] = 0xbf8c0000u; c[n++] = vop2(0x25, 1, V + 3, 1);
  if (what == 1) c[n++] = sop2(0, 30, 30, ONE);
  c[n++] = vopc(0xc5, 128, 2); c[n++] = vop2(0x25, 2, 193, 2);                                     // vcc = 0 != v2; v2 -= 1
  c[n++] = sop2(15, EXEC, EXEC, VCC); jump(9, n, top); n++;                                        // exec &= vcc; again while a lane is left
  c[n++] = sop1(4, EXEC, 2);
  if (what == 1) c[n++] = vop2(0x25, 1, 30, 1);
  store(1);
}
// "how many" exits in a row to one place: exec &= k < lane; none left: out; v1 = k. A long row keeps its questions (alRows, alone2.c): answered by the lane it costs Apple's compiler minutes.
static void row(int many) {
  uint32_t at[16];
  start(); c[n++] = sop1(4, 2, EXEC);
  for (int k = 0; k < many; k++) { c[n++] = vopc(0xc1, 128 + (uint32_t)k, 5); c[n++] = sop2(15, EXEC, EXEC, VCC); at[k] = n++; c[n++] = vop1(1, 1, 128 + (uint32_t)k); }
  for (int k = 0; k < many; k++) jump(8, at[k], n);
  c[n++] = sop1(4, EXEC, 2); store(1);
}
// v1 += the first lane's v2. what: 0 v2 = buffer[lane], 1 v2 = one of the wave's registers times 2, alike for all
static void first(int what) {
  start();
  if (what) { c[n++] = vop1(1, 2, 8); c[n++] = vop2(0x25, 2, 8, 2); } else { load(2, 5); c[n++] = 0xbf8c0000u; }
  c[n++] = vop1(2, 31, V + 2); c[n++] = vop2(0x25, 1, 31, 1); store(1);
}
// A mesh program (it writes no memory): the loop above with a constant read in it, whose last value every lane takes along. what: 0 always from the same address, 1 from one that moves with the turns
static void steady(int what) {
  start(); c[n++] = 0xd7650005u; c[n++] = 193u | 128u << 9; c[n++] = 0xd7660005u; c[n++] = 193u | (V + 5u) << 9;   // v5 = the lane's number
  c[n++] = sop1(3, 30, 128); c[n++] = vop2(0x1b, 2, 128 + 3, 5); c[n++] = sop1(4, 2, EXEC);
  const uint32_t top = n;
  c[n++] = 0xf4000000u | 31u << 6 | 4u; c[n++] = (what ? 30u : 125u) << 25; c[n++] = 0xbf8cc07fu; c[n++] = sop2(0, 30, 30, 128 + 4);   // s31 = memory[s30]; s30 += 4
  load(3, 2); c[n++] = 0xbf8c0000u; c[n++] = vop2(0x25, 1, V + 3, 1);
  c[n++] = vopc(0xc5, 128, 2); c[n++] = vop2(0x25, 2, 193, 2);
  c[n++] = sop2(15, EXEC, EXEC, VCC); jump(9, n, top); n++;
  c[n++] = sop1(4, EXEC, 2); c[n++] = vop2(0x25, 1, 31, 1);
  c[n++] = 0xf80008cfu; c[n++] = 0x01010101u;                                                       // pos0 = v1
}
// A mesh program that reads the corner beside it (ds_swizzle, lane ^ 1). what: 0 all lanes come to the read, 1 it stands in a part that a wave without lanes < 5 goes round, 2 it leaves the group of four (lane ^ 4)
static void corner(int what) {
  start(); c[n++] = 0xd7650005u; c[n++] = 193u | 128u << 9; c[n++] = 0xd7660005u; c[n++] = 193u | (V + 5u) << 9;   // v5 = the lane's number
  uint32_t at = 0;
  c[n++] = vopc(0xc4, 128 + 5, 5); c[n++] = sop1(0x24, 2, VCC); at = n++;
  if (what != 1) { load(1, 5); c[n++] = 0xbf8c0000u; jump(8, at, n); c[n++] = sop1(4, EXEC, 2); }
  c[n++] = 0xd8000000u | 53u << 18 | (what == 2 ? 4u : 1u) << 10 | 31u; c[n++] = 5u | 2u << 24;      // v2 = the neighbour's v5
  c[n++] = vop2(0x25, 1, V + 2, 1);
  if (what == 1) { jump(8, at, n); c[n++] = sop1(4, EXEC, 2); }
  c[n++] = 0xf80008cfu; c[n++] = 0x01010101u;                                                       // pos0 = v1
}
// pixel programs. if (lane < 5) { do { v1 += buffer[v2]; } while (v2-- > 0); a store }: a loop inside the part that is gone round. what: 1 each turn ends with all lanes on, so later turns store for everybody
static void inner(int what) {
  start(); c[n++] = vop2(0x1b, 2, 128 + 3, 5); c[n++] = vopc(0xc4, 128 + 5, 5); c[n++] = sop1(0x24, 2, VCC); const uint32_t at = n++;
  c[n++] = sop1(3, 34, 128 + 3);                                                                   // s34 = 3, the turns with what = 1
  const uint32_t top = n;
  load(3, 2); c[n++] = 0xbf8c0000u; c[n++] = vop2(0x25, 1, V + 3, 1); store(1);
  c[n++] = vopc(0xc5, 128, 2); c[n++] = vop2(0x25, 2, 193, 2);
  if (what == 1) { c[n++] = sop1(4, EXEC, 2); c[n++] = sop2(1, 34, 34, ONE); c[n++] = 0xbf000000u | 7u << 16 | 128u << 8 | 34u; }   // s34 -= 1; scc = s34 != 0
  else c[n++] = sop2(15, EXEC, EXEC, VCC);
  jump(what == 1 ? 5 : 9, n, top); n++;                                                            // scc1, execnz
  jump(8, at, n); c[n++] = sop1(4, EXEC, 2); store(1);
}
// if (lane < 5) v1 = a picture read that finds its own sharpness from the four pixels of the quad; what: 1 at sharpness 0 (sample_lz)
static void slope(int what) {
  start(); c[n++] = vop1(1, 6, V + 5); c[n++] = vop1(1, 7, 128); c[n++] = vopc(0xc4, 128 + 5, 5); c[n++] = sop1(0x24, 2, VCC); const uint32_t at = n++;
  c[n++] = 0xf0000000u | (what ? 0x27u : 0x20u) << 18 | 1u << 8 | 1u << 3; c[n++] = 6u | 1u << 8 | 10u << 16 | 12u << 21; c[n++] = 0xbf8c0000u;
  jump(8, at, n); c[n++] = sop1(4, EXEC, 2); store(1);
}
// v2 = the smallest v2 of the wave, as the console's compiler writes it: four steps to neighbours, one to the other row, one more
static void smallest(void) {
  for (unsigned k = 0; k < 4u; k++) { c[n++] = vop2(0x13, 2, 250, 2); c[n++] = 0xff000000u | (0x120u + (1u << k)) << 8 | 2u; }
  c[n++] = 0xd4000000u | 0x378u << 16 | 3u; c[n++] = (V + 2) | 193u << 9 | 193u << 18;
  c[n++] = vop2(0x13, 2, V + 3, 2);
}
// what: 0 a branch of the wave on the smallest value; 1 the smallest value of the lanes in a part that is gone round
static void reduce(int what) {
  start(); load(2, 5); c[n++] = 0xbf8c0000u;
  if (!what) {
    smallest(); c[n++] = 0xd4000000u | 0x360u << 16 | 31u; c[n++] = (V + 2) | 128u << 9; c[n++] = 0xbf000000u | 10u << 16 | (128u + 5) << 8 | 31u; const uint32_t at = n++;   // s31 = lane 0's; scc = s31 < 5
    store(5); jump(4, at, n); c[n++] = vop1(1, 1, 31); store(1); return;                                                           // scc0
  }
  c[n++] = vopc(0xc4, 128 + 5, 5); c[n++] = sop1(0x24, 2, VCC); const uint32_t at = n++;
  smallest(); store(2); jump(8, at, n); c[n++] = sop1(4, EXEC, 2); store(1);
}
static int run(void (*make)(int), int what) {   // -1: it did not come to the emitter
  make(what); c[n++] = 0xbf810000u;
  gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {g_pixel ? GPU_IN_POS : GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
  p.stage = g_pixel ? GPU_PIXEL : GPU_COMPUTE; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16;
  p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2; p.user_words = 8;
  if (make == steady || make == corner) { p.stage = GPU_MESH; p.flags |= GPU_F_ALONE; p.group[0] = 128; init[0] = (gpuInit){GPU_IN_USER, 0, 8, 8, 0}; p.ninit = 1; p.mesh_vertices = p.mesh_primitives = 64; }
  gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2, .compact_attrs = make == steady || make == corner}; gpuResult r = {0};
  g_seen = 0; const gpuErr e = gpuCompile(&p, &o, &r); if (!g_seen) printf("   not emitted: answer %d, %s\n", (int)e, r.why); gpuFree(&r);
  return g_seen ? g_ok : -1;
}
static const struct { const char *name; void (*make)(int); int what, ok; unsigned any, any_ask, first_ask; int plant, pixel; } T[] = {   // any: at least so many questions must be there, or the program tests nothing
  {"a skipped read", skip, 0, 1, 1, 0, 0, 0, 0},
  {"a wave register set in the skipped part", skip, 1, 1, 1, 1, 0, 2, 0},
  {"a store by all lanes in the skipped part", skip, 2, 1, 1, 1, 0, 1, 0},
  {"a loop, each lane its own turns", loop, 0, 1, 1, 0, 0, 0, 0},
  {"a loop whose turns the wave counts", loop, 1, 0, 1, 1, 0, 3, 0},
  {"a constant read in a loop, from one address", steady, 0, 1, 1, 0, 0, 0, 0},
  {"a constant read in a loop, from a moving address", steady, 1, 0, 1, 1, 0, 7, 0},
  {"a neighbour's corner, beside a skipped read", corner, 0, 1, 1, 0, 0, 0, 0},
  {"a neighbour's corner in the skipped part", corner, 1, 1, 1, 1, 0, 5, 0},
  {"a neighbour outside the group of four", corner, 2, 0, 0, 0, 0, 0, 0},
  {"the first lane's own value", first, 0, 1, 0, 0, 1, 4, 0},
  {"the first lane's value, alike in all", first, 1, 1, 0, 0, 0, 0, 0},
  {"pixel: eight exits in a row to one place", row, 8, 1, 8, 0, 0, 0, 1},
  {"pixel: ten: a long row is asked for real", row, 10, 1, 10, 10, 0, 8, 1},
  {"pixel: a skipped read", skip, 0, 1, 1, 0, 0, 0, 1},
  {"pixel: a wave register set in the skipped part", skip, 1, 1, 1, 1, 0, 2, 1},
  {"pixel: a store by all lanes in the skipped part", skip, 2, 1, 1, 1, 0, 1, 1},
  {"pixel: a loop, each lane its own turns", loop, 0, 1, 1, 0, 0, 0, 1},
  {"pixel: a loop whose turns the wave counts: asked in the loop", loop, 1, 1, 1, 1, 0, 3, 1},
  {"pixel: a loop in the skipped part", inner, 0, 1, 2, 0, 0, 0, 1},
  {"pixel: the same, but every turn switches all lanes on", inner, 1, 1, 1, 1, 0, 6, 1},
  {"pixel: a read that needs its neighbours in the skipped part", slope, 0, 1, 1, 1, 0, 5, 1},
  {"pixel: one that does not", slope, 1, 1, 1, 0, 0, 0, 1},
  {"pixel: a branch on the smallest value of the wave", reduce, 0, 1, 0, 0, 0, 0, 1},
  {"pixel: the smallest value among the lanes of a skipped part", reduce, 1, 1, 1, 1, 0, 5, 1},
};
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1); setenv("XNATIVE_MSC_MESH", "1", 1); setenv("XNATIVE_MSC_PS", "1", 1); setenv("XNATIVE_CORNERS", "1", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); int bad = 0;
  gpuc2DxilFuncTap = look; gpuc2DxilBlobTap = noConverter;
  for (size_t i = 0; i < sizeof T / sizeof *T; i++) {
    if (neg && !T[i].plant) continue;
    v2AlonePlant = neg ? T[i].plant : 0; g_pixel = T[i].pixel;
    const int ok = run(T[i].make, T[i].what), right = ok == T[i].ok && g_told.any >= T[i].any && (!ok || (g_told.any_ask == T[i].any_ask && g_told.first_ask == T[i].first_ask));
    const int fine = ok >= 0 && (neg ? !right : right); bad += !fine;
    printf("test_alone%s: %s: %s, any %u ask %u, first %u ask %u, %s%s\n", neg ? " --neg" : "", T[i].name, ok > 0 ? "one lane" : "usual form", g_told.any, g_told.any_ask, g_told.first, g_told.first_ask, g_told.no ? g_told.no : "-",
           fine ? neg ? " (the planted fault was noticed)" : "" : "   WRONG");
  }
  return bad != 0;
}
