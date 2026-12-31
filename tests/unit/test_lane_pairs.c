// One Metal thread may own the guest lanes n and n+32 (dxil_emit.c, "paired"). A step they share must not depend on a lane's own value, or lane n+32
// takes lane n's (far trees turned about another tree's axis). CPU only; Apple's converter is not called. test_lane_pairs [--blobs FOLDER]   a small
// program with a scalar step on a lane's own index in a loop; with a folder, the game's <hash>.g.bin and <hash>.c.bin too test_lane_pairs --neg
// every scalar step shared, planted: the test must notice it (exit 0 when it does) The judge does not trust the compiler's own "uniform" marks: it
// walks the operands back until a lane's own input is met or a wave-wide step ends the way.
#include "compile/gpuc.h"
#include "v2/v2.h"
#include "backend/dxil_emit.h"
#include "shader.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_shared, g_bad, g_salu; static char g_first[128];
static int ownValue(const V2Func *fn, V2Val v, uint8_t *seen) {   // does v depend on a lane's own input?
  if (v >= fn->nval || fn->def_inst[v] >= fn->ninst || seen[v]) return 0;
  seen[v] = 1;
  const V2Inst *in = &fn->insts[fn->def_inst[v]];
  if (in->kind == V2_OP_PARAM) return in->reg >= 256u && in->reg < 0x400u;
  if (in->kind == V2_OP_CONST || in->kind == V2_OP_ANY || in->kind == V2_OP_BALLOT || in->kind == V2_OP_READFIRSTLANE || in->kind == V2_OP_READLANE ||
      (in->kind == V2_OP_PIXEL_REDUCE && (in->aux0 & 0x100u))) return 0;   // the last: a sum, minimum or maximum over the whole wave
  // the lane's number and what is taken from its neighbours; a returning atomic gives every lane another answer
  if (in->kind == V2_OP_MBCNT || in->kind == V2_OP_MASK_BIT || in->kind == V2_OP_WRITELANE || in->kind == V2_OP_PERMLANE || in->kind == V2_OP_DPP || in->kind == V2_OP_DPP_VALID ||
      in->kind == V2_OP_BUF_ATOMIC || in->kind == V2_OP_GLOBAL_ATOMIC || in->kind == V2_OP_LDS_OP) return 1;
  // An image read that has no side effect is done whether the lane is on or not (its last operand is the lane mask): equal places give equal answers.
  const uint32_t n = in->nargs - (in->kind == V2_OP_IMG_OP && in->nargs && !(in->flags & V2_F_SIDE_FX));
  for (uint32_t a = 0; a < n; a++) if (ownValue(fn, fn->args[in->arg_off + a], seen)) return 1;
  return 0;
}
static void onShared(const V2Func *fn, const V2Inst *in) {
  g_shared++; if (in->kind == V2_OP_SALU) g_salu++;
  uint8_t *seen = calloc(fn->nval + 1u, 1u); if (!seen) abort();
  for (uint32_t a = 0; a < in->nargs; a++) if (ownValue(fn, fn->args[in->arg_off + a], seen)) {
    if (!g_bad++) snprintf(g_first, sizeof g_first, "step kind %u operation %u", (unsigned)in->kind, (unsigned)in->aux0);
    break;
  }
  free(seen);
}
static int noConverter(const uint8_t *d, size_t n) { (void)d; (void)n; return 1; }

// compile.c is built for this test with shaderCompileMetalWithFingerprint renamed to this: our own Metal text is not handed to Apple's compiler either (a child process for each program).
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}

static uint32_t vop1(unsigned op, unsigned vd, unsigned s) { return 0x7e000000u | vd << 17 | op << 9 | s; }
static uint32_t vop2(unsigned op, unsigned vd, unsigned s, unsigned v1) { return op << 25 | vd << 17 | v1 << 9 | s; }
static void small(void) {   // v12 = v[9 + v8], v8 = the lane's own index, read by a first-lane loop; then stored
  uint32_t c[64], n = 0; enum { VCC = 106, M0 = 124, EXEC = 126, V = 256 };
  c[n++] = 0xf4000000u | 2u << 18 | 20u << 6 | 4u; c[n++] = 0x7du << 25;       // s[20:23] = the buffer, from s[8:9]
  c[n++] = 0xbf8cc07fu;                                                        // s_waitcnt
  c[n++] = vop2(0x16, 8, 128 + 5, 0);                                          // v8 = lane >> 5: differs between n and n + 32
  c[n++] = vop2(0x25, 9, V + 0, 0); c[n++] = vop2(0x25, 10, V + 9, 0);         // v9 = 2 * lane, v10 = 3 * lane
  c[n++] = 0xbe800400u | EXEC;                                                 // s[0:1] = exec
  const uint32_t top = n;
  c[n++] = vop1(2, 2, V + 8); c[n++] = 0x3eu << 25 | 0xc2u << 17 | 8u << 9 | 2u;   // s2 = first lane's v8; vcc = s2 == v8
  c[n++] = 0xbe800000u | VCC << 16 | 0x24u << 8 | VCC;                         // vcc = exec, exec &= vcc
  c[n++] = 0xbe800300u | M0 << 16 | 2u; c[n++] = vop1(0x43, 12, V + 9);        // m0 = s2, v12 = v[9 + m0]
  c[n++] = 0x80000000u | 0x13u << 23 | EXEC << 16 | VCC << 8 | EXEC;           // exec ^= vcc
  c[n] = 0xbf890000u | ((top - n - 1u) & 0xffffu); n++;                        // again while a lane is left
  c[n++] = 0xbe800400u | EXEC << 16 | 0u;                                      // exec = s[0:1]
  c[n++] = vop1(2, 3, V + 10); c[n++] = vop2(0x25, 12, 3, 12);                 // v12 += the first lane's v10: a step over the whole wave, so the lanes go in pairs
  c[n++] = 0xe0000000u | 28u << 18 | 1u << 13; c[n++] = 0u | 12u << 8 | 5u << 16 | 128u << 24;   // buffer[lane] = v12
  c[n++] = 0xbf810000u;
  gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
  p.stage = GPU_COMPUTE; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16;
  p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2; p.user_words = 8;
  gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
  gpuErr e = gpuCompile(&p, &o, &r); if (!g_shared) printf("small program: nothing shared, answer %d, route %s, %s\n", (int)e, r.msc_abi ? "converter" : "text", r.why); gpuFree(&r);
}
static int blobs(const char *dir) {
  DIR *d = opendir(dir); if (!d) { printf("cannot read %s\n", dir); return 1; }
  unsigned files = 0, paired = 0, faulty = 0; struct dirent *f;
  while ((f = readdir(d))) {
    const size_t l = strlen(f->d_name); char p[1200];
    if (l < 7 || (strcmp(f->d_name + l - 6, ".g.bin") && strcmp(f->d_name + l - 6, ".c.bin"))) continue;
    snprintf(p, sizeof p, "%s/%s", dir, f->d_name); FILE *h = fopen(p, "rb"); if (!h) continue;
    fseek(h, 0, SEEK_END); const size_t n = (size_t)ftell(h); rewind(h); uint8_t *b = malloc(n); const size_t got = fread(b, 1, n, h); fclose(h);
    g_shared = g_bad = 0; files++;
    ShaderCompileOpts o = {.flags = SHADER_OPT_ENGINE_ABI | shaderEnvFlags() | SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS}; ShaderOutput q; memset(&q, 0, sizeof q);
    if (got == n) (void)shaderCompile(b, n, &o, &q);
    free(b); paired += g_shared != 0; if (g_bad) { faulty++; printf("%s: %u shared steps depend on a lane, first: %s\n", f->d_name, g_bad, g_first); }
  }
  closedir(d); printf("test_lane_pairs: %u programs, %u with two lanes a thread, %u at fault\n", files, paired, faulty); return faulty || !paired;
}
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1); setenv("XNATIVE_MSC_MESH", "1", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  gpuc2DxilSharedTap = onShared; gpuc2DxilBlobTap = noConverter; gpuc2DxilShareAll = neg;
  small(); printf("test_lane_pairs%s: small program, %u steps shared (%u scalar), %u depend on a lane %s\n", neg ? " --neg" : "", g_shared, g_salu, g_bad, g_bad ? g_first : "");
  if (neg) { printf(g_bad ? "the planted fault was noticed\n" : "the planted fault was NOT noticed\n"); return !g_bad; }
  if (!g_shared || g_bad) return 1;
  return argc > 2 && !strcmp(argv[1], "--blobs") ? blobs(argv[2]) : 0;
}
