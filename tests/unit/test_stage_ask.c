// test_stage_ask.c: the game, the precompile and the precompile's version with fixed formats must look for a stage's file under the same options (gfx_pso.c stageAsk).
// The switches are on that give made-up code options of its own: one lane a thread (mesh), proven forms and the cut (compute), the old way for meshes with five packed attribute pairs.
#include "shader.h"
#include "../../src/gpuc/isa/table.h"
#include <zlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int gfxStageAskForTest(int place, ShaderStage want, const void *code, size_t len, const ShaderCompileOpts *with, ShaderCompileOpts *asked);
void gfxStageCacheKeyFromFp(char out[65], ShaderStage, const ShaderCompileOpts *, const XnShaderFingerprint *, const void *, size_t);
void gfxCurrentAutoPrecompileFp(char out[65]);
static int bad, n;
static void is(int ok, const char *what, const char *stage) { n++; if (!ok) { bad++; printf("FAIL %s: %s\n", stage, what); } }
// The word after the first end may be code, or just padding outside the program.
static void pixel(ShaderStage stage, unsigned op, unsigned words, int expect, int place) {
  uint32_t raw[256] = {0}, b[512] = {0}, *h = raw + 0xb0 / 4;
  memcpy(raw, "FSSM", 4); raw[6] = 0xb0; h[4] = 0x300 - 16; h[6] = words * 4; h[0x50 / 4] = 0x20105;
  raw[192] = 0xbf810000u; raw[193] = 0xf0001108u | (op & 127u) << 18 | op >> 7;
  memcpy(b, "DXBC", 4); b[7] = 1; b[8] = 36; memcpy(b + 11, "XBCH", 4); b[12] = 3; b[15] = sizeof raw;
  uLongf z = sizeof b - 68;
  if (compress((Bytef *)(b + 17), &z, (const Bytef *)raw, sizeof raw) != Z_OK) exit(2);
  b[13] = (uint32_t)z; b[10] = b[13] + 24;
  ShaderCompileOpts with = {.target_uint_mask = stage == SHADER_STAGE_PIXEL ? 5u : 0u}, a[2];
  char key[2][65];
  for (int i = 0; i < 2; i++) {
    setenv("XNATIVE_CONST_READS", i ? "1" : "0", 1);
    is(gfxStageAskForTest(place, stage, b, z + 68, &with, a + i), "asked", "const reads");
    gfxStageCacheKeyFromFp(key[i], stage, a + i, NULL, b, z + 68);
  }
  int ok = stage != SHADER_STAGE_PIXEL || (!(a[0].flags & SHADER_OPT_CONST_READS) && a[0].target_uint_mask == 5);
  if (expect) a[0].flags |= SHADER_OPT_CONST_READS;
  ok &= !memcmp(a, a + 1, sizeof *a) && !!strcmp(key[0], key[1]) == expect;
  if (!ok) printf("stage %d op %u words %u place %d\n", stage, op, words, place);
  is(ok, "only picture writes get a new key", "const reads");
}
int main(int c, char **v) {
  setenv("XNATIVE_ONE_LANE", "2", 1); setenv("XNATIVE_PROVEN", "3", 1); setenv("XNATIVE_CUT", "1", 1); setenv("XNATIVE_R65_MESH_FALLBACK", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1);
  const int neg = c > 1 && !strcmp(v[1], "--neg"); static const uint32_t code[64] = {0xbf810000u, 1, 2, 3};
  setenv("XNATIVE_MSC_PS", "0", 1); setenv("XNATIVE_GPUC2", "1", 1); unsetenv("XNATIVE_CONST_READS");
  char key[65]; ShaderCompileOpts o = {.flags = SHADER_OPT_COMPACT_ATTRS, .target_uint_mask = 5};
  gfxStageCacheKeyFromFp(key, SHADER_STAGE_PIXEL, &o, NULL, code, sizeof code);
  is(!strcmp(key, "13716a0ab60086ca7bf14b7dd4779a5c2e4d129a3c2eda3ae353cdde221a1952"), "v76 key", "pixel");
  setenv("XNATIVE_MSC_PS", "1", 1);
  char fp[3][65]; gfxCurrentAutoPrecompileFp(fp[0]);
  setenv("XNATIVE_CONST_READS", "0", 1); gfxCurrentAutoPrecompileFp(fp[1]);
  setenv("XNATIVE_CONST_READS", "1", 1); gfxCurrentAutoPrecompileFp(fp[2]);
  is(!strcmp(fp[0], fp[1]) && strcmp(fp[1], fp[2]), "precompile checks for new files only when enabled", "pixel");
  for (unsigned op = 0; op < 256; op++) {
    int writes = 0;
    for (size_t j = 0; j < sizeof isaRows / sizeof *isaRows; j++) {
      const IsaRow *r = isaRows + j;
      if (r->enc == E_MIMG && r->op == op) writes = !strncmp(r->name, "image_store", 11) || !strncmp(r->name, "image_atomic_", 13);
    }
    pixel(SHADER_STAGE_PIXEL, op, 3, writes, 1);
  }
  pixel(SHADER_STAGE_PIXEL, 8, 1, 0, 1);
  pixel(SHADER_STAGE_PIXEL, 8, 3, 1, 0);
  pixel(SHADER_STAGE_PIXEL, 25, 3, 1, 2);
  pixel(SHADER_STAGE_VERTEX, 8, 3, 0, 1);
  pixel(SHADER_STAGE_MESH, 8, 3, 0, 1);
  pixel(SHADER_STAGE_COMPUTE, 8, 3, 0, 1);
  unsetenv("XNATIVE_CONST_READS");
  static const struct { ShaderStage s; const char *name; uint32_t own; } k[] = {{SHADER_STAGE_PIXEL, "pixel", 0}, {SHADER_STAGE_MESH, "mesh", SHADER_OPT_NO_MSC | SHADER_OPT_ALONE}, {SHADER_STAGE_COMPUTE, "compute", SHADER_OPT_PROVEN}};
  for (unsigned i = 0; i < 3; i++) {
    ShaderCompileOpts with, a[3]; memset(&with, 0, sizeof with); with.flags = k[i].s == SHADER_STAGE_COMPUTE ? 0u : (uint32_t)SHADER_OPT_COMPACT_ATTRS;
    if (k[i].s == SHADER_STAGE_MESH) with.extra_attr_l_mask = with.extra_attr_h_mask = 31;
    for (int p = 0; p < 3; p++) is(gfxStageAskForTest(p, k[i].s, code, sizeof code, &with, &a[p]), "looks for a file", k[i].name);
    if (neg && k[i].s == SHADER_STAGE_MESH) a[2].flags &= ~(uint32_t)SHADER_OPT_NO_MSC;   // what the third left out
    is((a[0].flags & k[i].own) == k[i].own, "the options of its own are there", k[i].name);
    if (k[i].s == SHADER_STAGE_COMPUTE) is(a[0].target_uint_mask != 0u, "the cut is asked for", k[i].name);
    for (int p = 1; p < 3; p++) {
      if (memcmp(&a[0], &a[p], sizeof a[0])) printf("%s, place %d: flags %08x against %08x, mask %x against %x\n", k[i].name, p, a[p].flags, a[0].flags, a[p].target_uint_mask, a[0].target_uint_mask);
      is(!memcmp(&a[0], &a[p], sizeof a[0]), p == 1 ? "the precompile asks as the game does" : "the fixed formats are asked for as the game does", k[i].name);
    }
  }
  if (neg) { printf(bad == 1 ? "NEG CONTROL DETECTED\n" : "NEG CONTROL MISSED (%d)\n", bad); return bad == 1 ? 1 : 2; }
  printf("test_stage_ask: %d checks, %d wrong: %s\n", n, bad, bad ? "FAIL" : "PASS");
  return bad != 0;
}
