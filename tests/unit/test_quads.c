// test_quads.c: "is my quad alive" in pixel programs (src/gpuc/v2/quads2.c). Small programs of the console, each with a known answer: where the question may go, which other questions then have to keep it, and
// where it must stay. CPU only; Apple's converter is not called.
//   test_quads         every program gets the answer written beside it
//   test_quads --neg   one check of the proof is left out at a time (v2QuadsPlant): the answers must then be wrong (exit 0 when each is noticed)
#include "compile/gpuc.h"
#include "v2/v2.h"
#include "backend/dxil_emit.h"
#include "shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int quadsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int quadsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}
static int noConverter(const uint8_t *d, size_t n) { (void)d; (void)n; return 1; }
static V2Quads g_told; static int g_seen, g_none, g_loops; static uint32_t g_flags;   // g_none: ends that throw every pixel away without a question
static void look(const V2Func *fn) {
  g_seen++; g_none = 0; g_loops = (int)fn->stat_wf_elim;
  if (!g_flags) { v2QuadsDead((V2Func *)fn, 0, &g_told); return; }
  for (uint32_t i = 0; i < fn->ninst; i++) {
    const V2Inst *in = &fn->insts[i]; if ((in->flags & V2_F_DEAD) || in->kind != V2_OP_KILL) continue;
    const V2Inst *m = &fn->insts[fn->def_inst[fn->args[in->arg_off]]]; g_none += m->kind == V2_OP_CONST && !m->imm64;
  }
}

enum { VCC = 106, EXEC = 126, V = 256, LIVE = 8, DPP = 250 };   // LIVE: the registers with the lanes still wanted
static uint32_t c[96], n;
static uint32_t vop1(unsigned op, unsigned vd, unsigned s) { return 0x7e000000u | vd << 17 | op << 9 | s; }
static uint32_t vop2(unsigned op, unsigned vd, unsigned s, unsigned v1) { return op << 25 | vd << 17 | v1 << 9 | s; }
static uint32_t vopc(unsigned op, unsigned s, unsigned v1) { return 0x3eu << 25 | op << 17 | v1 << 9 | s; }
static uint32_t sop1(unsigned op, unsigned d, unsigned s) { return 0xbe800000u | d << 16 | op << 8 | s; }
static uint32_t sop2(unsigned op, unsigned d, unsigned a, unsigned b) { return 0x80000000u | op << 23 | d << 16 | b << 8 | a; }
static void jump(unsigned op, uint32_t at, uint32_t to) { c[at] = 0xbf800000u | op << 16 | ((to - at - 1u) & 0xffffu); }
// the hole test: wanted = s0 > v0; exec = the quads with a wanted lane; v2 = v0 + v1
static uint32_t hole(int leave) {
  n = 0; c[n++] = vopc(0xc4, 0, 0); c[n++] = sop2(15, LIVE, EXEC, VCC); const uint32_t at = n;
  if (leave) n++;                                                                 // nobody wanted: to the end
  c[n++] = sop1(10, EXEC, LIVE); c[n++] = vop2(0x25, 2, V + 0, 1); return at;
}
static void out(void) { c[n++] = 0xf800180fu; c[n++] = 0x02020202u; }             // mrt0 = v2
static void done(void) { c[n++] = sop1(4, EXEC, LIVE); out(); }
static void plain(int what) { (void)what; hole(0); done(); }
static void effect(int what) { (void)what; hole(0); out(); }                      // the whole quad writes
static void question(int what) {   // if (any(s1 > v2)) v2 += v1
  hole(0); c[n++] = vopc(0xc4, 1, 2); if (what) c[n++] = sop2(15, VCC, VCC, LIVE); const uint32_t at = n++;
  c[n++] = vop2(0x25, 2, V + 2, 1); jump(6, at, n); done();
}
static void first(int what) {   // v2 += the first lane's v2; what: 1 only if somebody is there
  const uint32_t at = hole(what); c[n++] = vop1(2, 7, V + 2); c[n++] = vop2(0x25, 2, 7, 2); done();
  if (what) jump(4, at, n);
}
static void neighbour(int what) {   // v3 = another lane's v2: what 0 in the quad, 1 the one before in the row
  hole(0); c[n++] = vop1(1, 3, DPP); c[n++] = 2u | (what ? 0x111u : 0x55u) << 8 | 0xffu << 24; c[n++] = vop2(0x25, 2, V + 3, 2); done();
}
// two ends: the picture, and nothing for the pixels nobody wants. what: 0 the way there says that nobody of them is left, 1 the same after a second hole, 2 it says something about other pixels
static void ends(int what) {
  uint32_t at = hole(1), at2 = 0, at3 = 0;
  if (what == 1) { c[n++] = vopc(0xc4, 1, 1); c[n++] = sop2(15, LIVE, LIVE, VCC); at2 = n++; }        // wanted = wanted and s1 > v1
  if (what == 2) { c[n++] = vopc(0xc4, 1, 1); at3 = n++; }                                            // nobody with s1 > v1: also to the end
  done(); c[n++] = 0xbf810000u;
  jump(4, at, n); if (at2) jump(4, at2, n); if (at3) jump(6, at3, n);
  c[n++] = sop1(4, EXEC, LIVE); c[n++] = 0xf8001890u; c[n++] = 0u;                                      // exp null done vm
}
// a texture for each pixel: a loop over the numbers the pixels ask for (v2), a sample with the hardware's own slopes in it. what: 0 at v0, v1; 1 at a place that hangs on the number of the turn
static void table(int what) {
  n = 0; c[n++] = 2u << 18 | 0x3du << 26 | 32u << 6; c[n++] = 125u << 25;                                // s[32:35] = the sampler
  c[n++] = vop1(7, 2, V + 0); c[n++] = sop1(4, 36, EXEC); const uint32_t top = n;                       // v2 = the number
  c[n++] = vop1(2, 20, V + 2); c[n++] = vopc(0xc2, 20, 2); c[n++] = sop1(36, 22, VCC);                  // the first pixel's number; who has it too
  c[n++] = sop2(30, 21, 20, 128 + 5); c[n++] = 3u << 18 | 0x3du << 26 | 24u << 6; c[n++] = 21u << 25;   // s[24:31] = its texture
  if (what) { c[n++] = vop2(3, 8, 20, 0); c[n++] = vop1(1, 9, V + 1); }
  c[n++] = 0xf0800f08u; c[n++] = (what ? 8u : 0u) | 4u << 8 | 24u / 4u << 16 | 32u / 4u << 21;
  c[n++] = sop2(21, EXEC, 22, EXEC); const uint32_t at = n++; jump(9, at, top);
  c[n++] = sop1(4, EXEC, 36); c[n++] = 0xf800180fu; c[n++] = 0x07060504u;
}
static int run(void (*make)(int), int what) {
  make(what); c[n++] = 0xbf810000u;
  gpuInit init[] = {{GPU_IN_USER, 0, 0, 4, 0}, {GPU_IN_POS, 1, 0, 1, 0}, {GPU_IN_POS, 1, 1, 1, 1}}; gpuProgram p; memset(&p, 0, sizeof p);
  p.stage = GPU_PIXEL; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP | g_flags; p.float_mode = 0xc0; p.sgprs = 32; p.vgprs = 8; p.init = init; p.ninit = 3; p.user_words = 4; p.export_format[0] = 9;
  gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1}; gpuResult r = {0};
  g_seen = 0; memset(&g_told, 0, sizeof g_told); const gpuErr e = gpuCompile(&p, &o, &r); if (!g_seen) printf("   not emitted: answer %d, %s\n", (int)e, r.why); gpuFree(&r);
  return g_seen;
}
static const struct { const char *name; void (*make)(int); int what; unsigned gone, kept; int plant; } T[] = {
  {"nothing but the picture", plain, 0, 1, 0, 0},
  {"the whole quad writes", effect, 0, 0, 0, 1},
  {"a question to the wave", question, 0, 1, 1, 2},
  {"a question to the wanted lanes", question, 1, 1, 0, 0},
  {"the first lane, perhaps nobody there", first, 0, 0, 0, 3},
  {"the first lane, somebody there", first, 1, 1, 1, 2},
  {"a read in the quad", neighbour, 0, 1, 0, 0},
  {"a read outside the quad", neighbour, 1, 0, 0, 4},
};
static const struct { const char *name; int what, none, plant; } E[] = {
  {"an end after one hole", 0, 1, 0},
  {"an end after two holes", 1, 1, 0},
  {"an end some pixels reach alive", 2, 0, 5},
};
static const struct { const char *name; int what, gone, plant; } L[] = {
  {"a texture for each pixel, at its own place", 0, 1, 0},
  {"a texture for each pixel, at a place of the turn", 1, 0, 6},
};
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_PS", "1", 1); setenv("XNATIVE_DEAD_QUADS", "0", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); int bad = 0;
  gpuc2DxilFuncTap = look; gpuc2DxilBlobTap = noConverter;
  for (size_t i = 0; i < sizeof T / sizeof *T; i++) {
    if (neg && !T[i].plant) continue;
    v2QuadsPlant = neg ? T[i].plant : 0;
    const int seen = run(T[i].make, T[i].what), right = g_told.all == 1u && g_told.gone == T[i].gone && g_told.kept == T[i].kept, fine = seen && (neg ? !right : right); bad += !fine;
    printf("test_quads%s: %s: %u asked, %u gone, %u kept, %s%s\n", neg ? " --neg" : "", T[i].name, g_told.all, g_told.gone, g_told.kept, g_told.why ? g_told.why : "-", fine ? neg ? " (the planted fault was noticed)" : "" : "   WRONG");
  }
  g_flags = GPU_F_PROVEN;
  for (size_t i = 0; i < sizeof E / sizeof *E; i++) {
    if (neg && !E[i].plant) continue;
    v2QuadsPlant = neg ? E[i].plant : 0;
    const int seen = run(ends, E[i].what), right = g_none == E[i].none, fine = seen && (neg ? !right : right); bad += !fine;
    printf("test_quads%s: %s: %d without a question%s\n", neg ? " --neg" : "", E[i].name, g_none, fine ? neg ? " (the planted fault was noticed)" : "" : "   WRONG");
  }
  for (size_t i = 0; i < sizeof L / sizeof *L; i++) {
    if (neg && !L[i].plant) continue;
    v2QuadsPlant = neg ? L[i].plant : 0;
    const int seen = run(table, L[i].what), right = g_loops == L[i].gone, fine = seen && (neg ? !right : right); bad += !fine;
    printf("test_quads%s: %s: %d loops gone%s\n", neg ? " --neg" : "", L[i].name, g_loops, fine ? neg ? " (the planted fault was noticed)" : "" : "   WRONG");
  }
  g_flags = 0; v2QuadsPlant = 0; const int seen = run(table, 0); bad += !seen || g_loops; printf("test_quads: without the option %d loops gone%s\n", g_loops, seen && !g_loops ? "" : "   WRONG");
  return bad != 0;
}
