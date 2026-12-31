// SHADER_OPT_TEX_FENCE puts a fence in front of an image read that a write to the same view can reach, and nowhere else (dxTexFences, dxil_emit.c).
// Without one the GPU gives such a read what stood there before the shader began (lamp light in fog, water, burning cars).
// CPU only; Apple's converter is not called: the program handed to it is compared with and without the option.
#include "compile/gpuc.h"
#include "v2/v2.h"
#include "backend/dxil_emit.h"
#include "shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// compile.c is built for this test with shaderCompileMetalWithFingerprint renamed to this: our own Metal text is not handed to Apple's compiler either.
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}

static uint8_t *g_got; static size_t g_len;
static int keep(const uint8_t *d, size_t n) { free(g_got); g_got = malloc(n); if (!g_got) abort(); memcpy(g_got, d, n); g_len = n; return 1; }

enum { A = 24, B = 32, LOAD = 0, STORE = 8 };
static uint32_t c[96], n;
static void smem(unsigned op, unsigned sd, unsigned at) { c[n++] = 0xf4000000u | op << 18 | sd << 6 | 8u; c[n++] = 0x7du << 25 | at; }   // from the table in s[16:17]
static void image(unsigned op, unsigned v, unsigned t) { c[n++] = 0xf0001108u | op << 18; c[n++] = v << 8 | t / 4u << 16; }              // one channel at v[0:1]
static void begin(void) {
  n = 0; c[n++] = 0xbe800300u | 16u << 16 | 8u; c[n++] = 0xbe800300u | 17u << 16 | 128u;   // s[16:17] = the 32 bit pointer in s8, as the game's own tables: the translator knows the views
  smem(2, 20, 0); smem(3, A, 64); smem(3, B, 128); c[n++] = 0xbf8cc07fu;   // s[20:23] a buffer, two pictures, s_waitcnt
  c[n++] = 0x7e000200u | 1u << 17 | 128u; c[n++] = 0x7e000200u | 4u << 17 | 256u; c[n++] = 0x7e000200u | 5u << 17 | 128u;   // v1 = 0, v4 = lane, v5 = 0
}
static void end(void) { c[n++] = 0xe0000000u | 28u << 18 | 1u << 13; c[n++] = 5u << 8 | 5u << 16 | 128u << 24; c[n++] = 0xbf810000u; }   // buffer[lane] = v5
static int differs(const char *name, int want) {
  uint8_t *first = NULL; size_t len = 0;
  for (int k = 0; k < 2; k++) {
    gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
    p.stage = GPU_COMPUTE; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP | (k ? GPU_F_TEX_FENCE : 0u); p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16;
    p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2; p.user_words = 8;
    gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
    free(g_got); g_got = NULL; g_len = 0; (void)gpuCompile(&p, &o, &r);
    if (!g_got) { printf("%s: did not take the converter route: %s\n", name, r.why); gpuFree(&r); free(first); return 1; }
    gpuFree(&r);
    if (!k) { first = g_got; len = g_len; g_got = NULL; }
  }
  const int diff = len != g_len || memcmp(first, g_got, len); free(first);
  printf("%-44s %s%s\n", name, diff ? "gets a fence" : "stays as it is", diff == want ? "" : "   WRONG"); return diff != want;
}
int main(void) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1); gpuc2DxilBlobTap = keep; int bad = 0;
  begin(); image(STORE, 4, A); image(LOAD, 5, A); end(); bad += differs("write a picture, read it back", 1);
  begin(); image(LOAD, 5, A); image(STORE, 4, A); end(); bad += differs("read a picture, then write it", 0);
  begin(); image(STORE, 4, A); image(LOAD, 5, B); end(); bad += differs("write one picture, read another", 0);
  begin(); c[n++] = 0xbea80300u | 132u;                                             // s40 = 4
  const uint32_t top = n; image(LOAD, 5, A); image(STORE, 5, A);
  c[n++] = 0x80800000u | 40u << 16 | 129u << 8 | 40u; c[n++] = 0xbf070000u | 128u << 8 | 40u; c[n] = 0xbf850000u | ((top - n - 1u) & 0xffffu); n++;   // again while --s40
  end(); bad += differs("a loop: read, write, round again", 1);
  printf("test_tex_fence: %d wrong\n", bad); free(g_got); return bad != 0;
}
