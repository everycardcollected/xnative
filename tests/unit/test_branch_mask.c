// A promoted branch must read the lane mask even in a jump table because the wave variable is unwritten.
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
#define VOPC(op, s, v) ((0x3eu << 25) | ((uint32_t)(op) << 17) | ((uint32_t)(v) << 9) | (uint32_t)(s))

static int bad;
// Every branch at the end of a block of the jump table that works out a mask has to read that mask, or the answer of a question that is written there.
static void look(const char *name, const uint32_t *code, uint32_t words, unsigned want) {
  gpuInit init = {GPU_IN_USER, 0, 0, 4, 0};
  gpuProgram p = {.stage = GPU_COMPUTE, .code = code, .words = words, .flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP, .float_mode = 0xc0, .sgprs = 16, .vgprs = 8, .group = {32, 1, 1}, .init = &init, .ninit = 1, .user_words = 4};
  ShaderCompileOpts o = {0}; o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS;
  gpuOptions g; shaderBuildGpuOptions(&o, &g); gpuResult r; uint8_t key[32]; char hex[65]; char *t = NULL; size_t n = 0;
  if (gpuMetalKey(&p, &g, &r, key, hex, &t, &n) != GPU_OK) { printf("FAIL %s: %s\n", name, r.why); bad++; return; }
  if (getenv("SHOW")) puts(strstr(t, "[[kernel") ? strstr(t, "[[kernel") : t);
  unsigned tables = 0, own = 0; char mask[24] = "", *save = NULL; int in = 0;
  for (char *l = strtok_r(t, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
    char v[24]; int used = 0;
    if (!strncmp(l, "if (_dg", 7)) { in = 1; tables++; mask[0] = 0; }
    else if (sscanf(l, "b%20[0-9]_ = (b%*[0-9]_ && %n", v, &used) == 1 && used) snprintf(mask, sizeof mask, "b%s_", v);
    else if (sscanf(l, "b%20[0-9]_ = ANY(%n", v, &used) == 1 && used) snprintf(mask, sizeof mask, "b%s_", v);   // a question that is written: its answer is what the branch reads
    else if (in && !strncmp(l, "if (", 4) && mask[0]) {
      const char *c = l + 4 + (l[4] == '!'); const size_t k = strlen(mask);
      if (!strncmp(c, mask, k) && c[k] == ')') own++;
      else { printf("FAIL %s: the lane's mask is %s, the branch reads: %s\n", name, mask, l); bad++; }
      mask[0] = 0; in = 0;
    }
  }
  if (!tables || own < want) { printf("FAIL %s: %u blocks in a jump table, %u branches on their mask, %u expected\n", name, tables, own, want); bad++; }
  free(t);
}

int main(void) {
  // b0: s0 == 0 -> b2. b1: s1 == 0 -> b3. b2: lanes below 5 write 7, through a question to the wave. b3: 2. Both ways into b2 make it a jump table.
  const uint32_t one[] = {
    SOPC(6, 0, 128), SOPP(5, 2),                        // s_cmp_eq_u32 s0, 0; s_cbranch_scc1 b2
    SOPC(6, 1, 128), SOPP(5, 8),                        // s_cmp_eq_u32 s1, 0; s_cbranch_scc1 b3
    VOPC(196, 128 + 5, 0), SOP1(60, 4, 106),            // b2: v_cmp_gt_u32 vcc, 5, v0; s_and_saveexec_b32 s4, vcc
    SOPP(8, 3),                                         // s_cbranch_execz
    VOP1(1, 2, 128 + 7), 0xdc708000u, 0x00020200u,      // v_mov_b32 v2, 7; global_store_dword v2 at s[2:3] + v0
    SOP1(3, 126, 4), SOPP(2, 1),                        // s_mov_b32 exec_lo, s4; s_branch end
    VOP1(1, 2, 128 + 2),                                // b3: v_mov_b32 v2, 2
    0xdc708004u, 0x00020200u, SOPP(1, 0),               // end: global_store_dword; s_endpgm
  };
  look("one", one, sizeof one / 4u, 1);
  // The same with a second question inside the first one's side, and the first asked the other way round (s_cbranch_execnz over a jump).
  const uint32_t two[] = {
    SOPC(6, 0, 128), SOPP(5, 2),
    SOPC(6, 1, 128), SOPP(5, 14),
    VOPC(196, 128 + 5, 0), SOP1(60, 4, 106),            // b2
    SOPP(9, 1), SOPP(2, 8),                             // s_cbranch_execnz +1; s_branch back
    VOPC(194, 128 + 3, 0), SOP1(60, 5, 106),            // v_cmp_eq_u32 vcc, 3, v0; s_and_saveexec_b32 s5, vcc
    SOPP(8, 3), VOP1(1, 2, 128 + 9), 0xdc708000u, 0x00020200u,
    SOP1(3, 126, 5), VOP1(1, 3, 128 + 1),               // s_mov_b32 exec_lo, s5; v_mov_b32 v3, 1
    SOP1(3, 126, 4), SOPP(2, 1),                        // back
    VOP1(1, 2, 128 + 2),                                // b3
    0xdc708004u, 0x00020200u, SOPP(1, 0),
  };
  look("two", two, sizeof two / 4u, 2);
  if (!bad) puts("PASS branches in a jump table test the lane's own mask");
  return bad != 0;
}
