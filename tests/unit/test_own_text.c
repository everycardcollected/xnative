// SHADER_FORM_OWN on our own Metal text (e2PlanOwn, emit2.c): which questions are the lane's own is the converter's proof (dxOwnAsks; make dxil_alone, with planted faults). Here: the text does with them what the proof
// allows. Each small console program is written without and with the form; the questions that are left are counted, and a question that has to stay must stay. No text may read a question that is not written: the
// writer refuses such a text itself, for every program, and the older writer takes over. Makefile own_text plants three faults: the branch reads the question again, the question is left out but no branch is handed over, every question counts as proven.
#include "shader.h"
#include "../../src/gpuc/gpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern gpuErr gpuMetalKey(const gpuProgram *, const gpuOptions *, gpuResult *, uint8_t key[32], char fp[65], char **text, size_t *n);
extern void shaderBuildGpuOptions(const ShaderCompileOpts *, gpuOptions *);
#define SOP1(op, d, s) ((0x17du << 23) | ((uint32_t)(d) << 16) | ((uint32_t)(op) << 8) | (uint32_t)(s))
#define SOPC(op, a, b) ((0x17eu << 23) | ((uint32_t)(op) << 16) | ((uint32_t)(b) << 8) | (uint32_t)(a))
#define SOPP(op, i) ((0x17fu << 23) | ((uint32_t)(op) << 16) | ((uint32_t)(i) & 0xffffu))
#define VOP1(op, d, s) ((0x3fu << 25) | ((uint32_t)(d) << 17) | ((uint32_t)(op) << 9) | (uint32_t)(s))
#define VOP2(op, d, s, v) (((uint32_t)(op) << 25) | ((uint32_t)(d) << 17) | ((uint32_t)(v) << 9) | (uint32_t)(s))
#define VOPC(op, s, v) ((0x3eu << 25) | ((uint32_t)(op) << 17) | ((uint32_t)(v) << 9) | (uint32_t)(s))
#define STORE(at, v) 0xdc708000u + (at), 0x00020000u | (uint32_t)(v) << 8   // global_store_dword v at s[2:3] + v0 + at

static int bad;
static int asks(const char *name, const uint32_t *code, uint32_t words, uint32_t forms) {   // questions to the wave in the main function, -1: no text, -2: refused here, so the older writer made it
  gpuInit init = {GPU_IN_USER, 0, 0, 4, 0};
  gpuProgram p = {.stage = GPU_COMPUTE, .code = code, .words = words, .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0, .sgprs = 16, .vgprs = 8, .group = {32, 1, 1}, .init = &init, .ninit = 1, .user_words = 4, .forms = forms};
  ShaderCompileOpts o = {0}; o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS;
  gpuOptions g; shaderBuildGpuOptions(&o, &g); gpuResult r; uint8_t key[32]; char hex[65]; char *t = NULL; size_t n = 0;
  if (gpuMetalKey(&p, &g, &r, key, hex, &t, &n) != GPU_OK) { printf("%s: %s\n", name, r.why); return -1; }
  const char *k = strstr(t, "[[kernel"); int c = 0; if (!k) k = t;
  if (getenv("SHOW")) printf("== %s %s\n%s\n", name, forms ? "own" : "plain", k);
  if (strstr(k, "m126 = ")) { free(t); return -2; }
  for (const char *q = k; (q = strstr(q, " = ANY(")); q++) c++;
  free(t); return c;
}
static void look(const char *name, const uint32_t *code, uint32_t words, int before, int after) {
  const int a = asks(name, code, words, 0), b = asks(name, code, words, SHADER_FORM_OWN);
  const int ok = a == before && b == after; bad += !ok;
  printf("%-46s %d questions, with the form %d%s\n", name, a, b, ok ? "" : "   WRONG");
}
#define LOOK(name, code, before, after) look(name, code, sizeof code / 4u, before, after)

int main(void) {
  const uint32_t part[] = {VOPC(196, 128 + 5, 0), SOP1(60, 4, 106), SOPP(8, 3), VOP1(1, 2, 128 + 7), STORE(0, 2), SOP1(3, 126, 4), STORE(4, 0), SOPP(1, 0)};
  LOOK("a part some lanes skip", part, 0, 0);
  // s4 = exec; L: v1 = v1 + 1; exec &= v1 < v0; back to L while a lane is on; exec = s4; store v1
  const uint32_t loop[] = {VOP1(1, 1, 128), SOP1(3, 4, 126), VOP2(37, 1, 128 + 1, 1), VOPC(193, 256 + 1, 0), SOP1(60, 5, 106), SOPP(9, 0xfffc), SOP1(3, 126, 4), STORE(0, 1), SOPP(1, 0)};
  LOOK("a loop each lane leaves by itself", loop, 1, 0);
  // the same, but each turn asks the first lane that is on for its v1
  const uint32_t first[] = {VOP1(1, 1, 128), SOP1(3, 4, 126), VOP2(37, 1, 128 + 1, 1), VOP1(2, 6, 256 + 1), VOPC(193, 256 + 1, 0), SOP1(60, 5, 106), SOPP(9, 0xfffb), SOP1(3, 126, 4), VOP1(1, 2, 6), STORE(0, 2), SOPP(1, 0)};
  LOOK("a loop that asks the first lane in each turn", first, 1, 1);
  // both, one after the other: only the first loop's question may go
  const uint32_t two[] = {VOP1(1, 1, 128), SOP1(3, 4, 126), VOP2(37, 1, 128 + 1, 1), VOPC(193, 256 + 1, 0), SOP1(60, 5, 106), SOPP(9, 0xfffc), SOP1(3, 126, 4), STORE(0, 1),
    VOP1(1, 1, 128), SOP1(3, 4, 126), VOP2(37, 1, 128 + 1, 1), VOP1(2, 6, 256 + 1), VOPC(193, 256 + 1, 0), SOP1(60, 5, 106), SOPP(9, 0xfffb), SOP1(3, 126, 4), VOP1(1, 2, 6), STORE(4, 2), SOPP(1, 0)};
  LOOK("one loop of each kind", two, 2, 1);
  // the scalar count of the turns is read behind the loop: it belongs to the wave
  const uint32_t turns[] = {VOP1(1, 1, 128), SOP1(3, 6, 128), SOP1(3, 4, 126), VOP2(37, 1, 128 + 1, 1), 0x80068106u, VOPC(193, 256 + 1, 0), SOP1(60, 5, 106), SOPP(9, 0xfffb), SOP1(3, 126, 4), VOP1(1, 2, 6), STORE(0, 2), SOPP(1, 0)};
  LOOK("a loop whose turns the wave counts", turns, 1, 1);
  // b2 (lanes below 5 write 7) has two ways in, so the three parts become a jump table
  const uint32_t table[] = {SOPC(6, 0, 128), SOPP(5, 2), SOPC(6, 1, 128), SOPP(5, 8), VOPC(196, 128 + 5, 0), SOP1(60, 4, 106), SOPP(8, 3), VOP1(1, 2, 128 + 7), STORE(0, 2), SOP1(3, 126, 4), SOPP(2, 1), VOP1(1, 2, 128 + 2), STORE(4, 2), SOPP(1, 0)};
  LOOK("a part some lanes skip, in a jump table", table, 0, 0);
  puts(bad ? "test_own_text: WRONG" : "PASS own_text");
  return bad != 0;
}
