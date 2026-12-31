// test_load_waits.c: which plain waits (s_waitcnt) become a fence with proven forms on (waitsForLoadsOnly, src/gpuc/compile/compile.c). Small programs of the console with known answers;
// each is a loop of three turns around one or two memory instructions and a wait. CPU only; Apple's converter is not called.
//   test_load_waits         the number of fences in today's form and with GPU_F_PROVEN is the one written beside each program
//   test_load_waits --neg   one check is left out at a time (loadWaitsPlant): the answers must then be wrong (exit 0 when each is noticed)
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
static int g_seen; static unsigned g_fences;
static void look(const V2Func *fn) {
  g_seen++; g_fences = 0;
  for (uint32_t i = 0; i < fn->ninst; i++) g_fences += fn->insts[i].kind == V2_OP_FENCE && !(fn->insts[i].flags & V2_F_DEAD);
}

enum { ONE = 129, V = 256, GLC = 1u << 14, LOAD = 12, STORE = 28, ADD = 50 };
enum { WAIT = 0xbf8c0000u, WAIT_STORES = 0xbbfd0000u };
static uint32_t c[96], n;
static uint32_t vop1(unsigned op, unsigned vd, unsigned s) { return 0x7e000000u | vd << 17 | op << 9 | s; }
static uint32_t sop1(unsigned op, unsigned d, unsigned s) { return 0xbe800000u | d << 16 | op << 8 | s; }
static void buf(unsigned op, unsigned v, uint32_t more) { c[n++] = 0xe0000000u | op << 18 | 1u << 13 | more; c[n++] = 5u | v << 8 | 5u << 16 | 128u << 24; }   // buffer[lane]
static void img(unsigned op, unsigned v, uint32_t more) { c[n++] = 0xf0000000u | op << 18 | 1u << 12 | 1u << 8 | 1u << 3 | more; c[n++] = 6u | v << 8 | 6u << 16; }         // a 2D picture at (v6, v7), one channel
enum { ATOMIC, ATOMIC_RETURNS, ATOMIC_STORE_WAIT, ATOMIC_LOAD, ATOMIC_STORE_LOAD, COHERENT_LOAD, STORE_IMG, STORE_LOAD_IMG, ATOMIC_IMG, ATOMIC_IMG_RETURNS, LOAD_FIRST };
static void make(int what) {
  n = 0;
  c[n++] = 0xf4000000u | 2u << 18 | 20u << 6 | 4u; c[n++] = 0x7du << 25;                          // s[20:23] = the buffer
  c[n++] = 0xf4000000u | 3u << 18 | 24u << 6 | 5u; c[n++] = 0x7du << 25; c[n++] = 0xbf8cc07fu;    // s[24:31] = the picture
  c[n++] = vop1(1, 5, V + 0); c[n++] = vop1(1, 6, V + 0); c[n++] = vop1(1, 7, 128); c[n++] = vop1(1, 1, ONE); c[n++] = vop1(1, 2, ONE); c[n++] = sop1(3, 34, 128 + 3);
  if (what == LOAD_FIRST) { img(0, 2, 0); buf(LOAD, 3, 0); }
  const uint32_t top = n;
  switch (what) {
    case ATOMIC: buf(ADD, 1, 0); break;
    case ATOMIC_RETURNS: buf(ADD, 1, GLC); break;
    case ATOMIC_STORE_WAIT: buf(ADD, 1, 0); c[n++] = WAIT_STORES; break;
    case ATOMIC_LOAD: buf(ADD, 1, 0); buf(LOAD, 2, 0); break;
    case ATOMIC_STORE_LOAD: buf(ADD, 1, 0); buf(STORE, 1, 0); buf(LOAD, 2, 0); break;
    case COHERENT_LOAD: buf(ADD, 1, 0); buf(LOAD, 2, GLC); break;
    case STORE_IMG: img(8, 1, 0); buf(LOAD, 2, 0); break;
    case STORE_LOAD_IMG: img(8, 1, 0); img(0, 2, 0); break;
    case ATOMIC_IMG: img(17, 1, 0); break;
    case ATOMIC_IMG_RETURNS: img(17, 1, 1u << 13); break;
    case LOAD_FIRST: buf(ADD, 1, 0); buf(STORE, 1, 0); img(8, 1, 0); break;
    default: abort();
  }
  c[n++] = WAIT;
  c[n++] = 0x80000000u | 1u << 23 | 34u << 16 | ONE << 8 | 34u; c[n++] = 0xbf000000u | 7u << 16 | 128u << 8 | 34u;   // s34 -= 1; again while it is not 0
  c[n] = 0xbf800000u | 5u << 16 | ((top - n - 1u) & 0xffffu); n++;
  buf(ADD, 2, 0); c[n++] = 0xbf810000u;
}
static int run(int what, uint32_t flags) {   // the fences, or -1: it did not come to the emitter
  make(what);
  gpuInit init[] = {{GPU_IN_USER, 0, 8, 12, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
  p.stage = GPU_COMPUTE; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP | flags; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16;
  p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2; p.user_words = 12;
  gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
  g_seen = 0; const gpuErr e = gpuCompile(&p, &o, &r); if (!g_seen) printf("   not emitted: answer %d, %s\n", (int)e, r.why); gpuFree(&r);
  return g_seen ? (int)g_fences : -1;
}
static const struct { const char *name; int what, today, proven, plant; } T[] = {
  {"atomics without an answer", ATOMIC, 1, 0, 0},
  {"atomics with an answer: it is waited for", ATOMIC_RETURNS, 1, 1, 3},
  {"a wait for stores stays", ATOMIC_STORE_WAIT, 2, 1, 4},
  {"atomics beside loads", ATOMIC_LOAD, 1, 0, 0},
  {"stores beside loads: a lane could read its neighbour's", ATOMIC_STORE_LOAD, 1, 1, 1},
  {"a coherent load is waited for", COHERENT_LOAD, 1, 1, 0},
  {"a picture is only written", STORE_IMG, 1, 0, 0},
  {"a picture is written and read", STORE_LOAD_IMG, 1, 1, 2},
  {"picture atomics without an answer", ATOMIC_IMG, 1, 0, 0},
  {"everything is read before the first write", LOAD_FIRST, 1, 0, 0},
  {"picture atomics with an answer", ATOMIC_IMG_RETURNS, 1, 1, 0},
};
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); int bad = 0;
  gpuc2DxilFuncTap = look; gpuc2DxilBlobTap = noConverter;
  for (size_t i = 0; i < sizeof T / sizeof *T; i++) {
    if (neg && !T[i].plant) continue;
    loadWaitsPlant = neg ? T[i].plant : 0;
    const int a = run(T[i].what, 0), b = run(T[i].what, GPU_F_PROVEN), right = a == T[i].today && b == T[i].proven, fine = a >= 0 && b >= 0 && (neg ? !right : right);
    bad += !fine;
    printf("test_load_waits%s: %s: %d fences, proven %d%s\n", neg ? " --neg" : "", T[i].name, a, b, fine ? neg ? " (the planted fault was noticed)" : "" : "   WRONG");
  }
  return bad != 0;
}
