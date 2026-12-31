// test_halves.c: a 64-lane compute program for which halves2.c says "each half may ask only its own 32 lanes" really does the same. Every program is run by lane_sim.h with made-up inputs, once all 64
// lanes together and once the first 32 alone; a program with the proof may never differ. The second half needs no run of its own: the inputs are drawn for every lane alike. CPU only.
//   test_halves [--blobs FILE]    small programs, each with the answer the proof must give; with a file of paths (one <hash>.c.bin a line) those programs of the game too
//   test_halves --neg             for a build against a halves2.c with a planted fault (plant_halves.sh): must find something wrong (exit 0 when it does)
#define v2HalvesApart halvesUnderTest
#include "halves2.c"
#undef v2HalvesApart
#include "compile/gpuc.h"
#include "lane_sim.h"
#include "backend/dxil_emit.h"
#include "backend/msc_host.h"
#include "shader.h"

static struct { int seen, proven, folded; const char *why; unsigned runs, same, differ, over, odd, writes; int lane; } g;
static unsigned g_runs = 64;
static void onProgram(const V2Func *cfn) {
  V2Func *fn = (V2Func *)(uintptr_t)cfn;
  const gpuProgram *p = fn->c->p;
  if (g.seen || !fn->wave64 || fn->c->tg64 || fn->c->dual || p->group[0] * p->group[1] * p->group[2] != 64u) return;
  g.seen = 1; g.folded = fn->halves; g.proven = halvesUnderTest(fn, &g.why); g.lane = -1;
  static const uint32_t few[] = {2u, 3u, 2u, 5u, 1u, 0u, 9u, 70u};
  static const uint32_t alike[] = {32u, 16u, 0u, 8u};
  Sim s = {0}; simTake(&s, fn);
  for (unsigned r = 0; r < g_runs; r++) {
    static SimOut a, b;
    memset(&a, 0, sizeof a); memset(&b, 0, sizeof b);
    s.few = few[r % 8u]; s.alike = alike[r / 8u % 4u]; s.seed = simMix(20261229u, r + 1u); g.runs++;
    memset(s.was, 0, fn->ninst + 1u); s.lanes = 64u; s.turn++; simRun(&s, -1, &a);
    if (a.over || a.odd) { g.over += a.over != 0; g.odd += a.odd != 0; continue; }
    memset(s.was, 0, fn->ninst + 1u); s.lanes = 32u; s.turn++; simRun(&s, -1, &b);
    int bad = b.over || b.odd ? 0 : -1;
    for (int l = 0; bad < 0 && l < 32; l++) { if (a.log[l] != b.log[l] || a.n[l] != b.n[l]) bad = l; g.writes += a.n[l]; }
    if (bad < 0) g.same++; else g.differ++, g.lane = bad;
  }
  simDrop(&s);
}
static int noConverter(const uint8_t *d, size_t n) { (void)d; (void)n; return 1; }
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}

enum { VCC = 106, EXEC = 126, V = 256 };
static uint32_t c[256], n;
static void w(uint32_t x) { c[n++] = x; }
static void vop1(unsigned op, unsigned vd, unsigned s) { w(0x7e000000u | vd << 17 | op << 9 | s); }
static void vop2(unsigned op, unsigned vd, unsigned s, unsigned v) { w(op << 25 | vd << 17 | v << 9 | s); }
static void vopc(unsigned op, unsigned s, unsigned v) { w(0x7c000000u | op << 17 | v << 9 | s); }
static void sop1(unsigned op, unsigned sd, unsigned s) { w(0xbe800000u | sd << 16 | op << 8 | s); }
static void sop2(unsigned op, unsigned sd, unsigned a, unsigned b) { w(0x80000000u | op << 23 | sd << 16 | b << 8 | a); }
static void sopp(unsigned op, unsigned imm) { w(0xbf800000u | op << 16 | (imm & 0xffffu)); }
static void buf(int store, unsigned data) { w(0xe0000000u | (store ? 28u : 12u) << 18 | 1u << 13); w(0u | data << 8 | 5u << 16 | 128u << 24); }   // the buffer s[20:23], element v0
enum { SAVE = 0x24, MOV64 = 0x04, MOV32 = 0x03, EXECZ = 8, EXECNZ = 9, VCCZ = 6, ADD = 0x25, AND = 0x1b, LT = 0xc1, GT = 0xc4, ANDN264 = 0x15, AND64 = 0x0f };
static void ends(uint32_t at) { c[at] |= (n - at - 1u) & 0xffffu; }

static void body(int k) {
  n = 0;
  w(0xf4000000u | 2u << 18 | 20u << 6 | 4u); w(0x7du << 25); sopp(12, 0xc07f);   // s[20:23] from s[8:9]
  buf(0, 8); sopp(12, 0); vop2(AND, 8, 128 + 7, 8); vop2(ADD, 9, V + 8, 0);     // v8 = element & 7, v9 = v8 + lane
  if (k <= 3) {                    // if (v8 > 3) { v9 += 5 }   1: a write for everybody inside; 2: a value for everybody inside; 3: a number for the whole wave inside
    sop1(MOV32, 4, 128); vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); const uint32_t at = n; sopp(EXECZ, 0);
    if (k == 2) sop1(MOV64, EXEC, 0);
    if (k == 1) { sop1(MOV64, 2, EXEC); sop1(MOV64, EXEC, 0); buf(1, 8); sop1(MOV64, EXEC, 2); }
    if (k == 3) sop1(MOV32, 4, 129);
    vop2(ADD, 9, 128 + 5, 9); ends(at); sop1(MOV64, EXEC, 0); if (k == 3) vop2(ADD, 9, 4, 9); buf(1, 9);
  } else if (k <= 7) {             // while (v8--) v9 += v8   5: a count of the turns, read by nobody; 6: added at the end; 7: every turn writes for everybody
    sop1(MOV64, 0, EXEC); sop1(MOV32, 4, 128); const uint32_t top = n;
    vopc(LT, 128, 8); sop1(SAVE, 2, VCC); const uint32_t at = n; sopp(EXECZ, 0);
    if (k == 7) { sop1(MOV64, 6, EXEC); sop1(MOV64, EXEC, 0); buf(1, 9); sop1(MOV64, EXEC, 6); }
    vop2(ADD, 9, V + 8, 9); vop2(ADD, 8, 193, 8); if (k >= 5) sop2(0, 4, 4, 129); sopp(2, top - n - 1u);
    ends(at); sop1(MOV64, EXEC, 0); if (k == 6) vop2(ADD, 9, 4, 9); buf(1, 9);
  } else if (k <= 9) {             // a loop in a loop, left lane by lane   9: the inner one's last value is used by lanes that were not in it
    sop1(MOV64, 0, EXEC); const uint32_t top = n;
    vopc(LT, 128, 8); sop1(SAVE, 2, VCC); const uint32_t out = n; sopp(EXECZ, 0);
    vop1(1, 10, V + 8); sop1(MOV64, 6, EXEC); const uint32_t top2 = n;
    vopc(LT, 128 + 1, 10); sop1(SAVE, 10, VCC); const uint32_t at = n; sopp(EXECZ, 0);
    if (k == 9) sop1(MOV64, EXEC, 0);
    vop2(ADD, 9, V + 10, 9); if (k == 9) sop2(AND64, EXEC, VCC, 6); vop2(ADD, 10, 193, 10); sopp(2, top2 - n - 1u); ends(at);
    sop1(MOV64, EXEC, 6); vop2(ADD, 8, 193, 8); sopp(2, top - n - 1u); ends(out); sop1(MOV64, EXEC, 0); buf(1, 9);
  } else if (k == 10) {            // is any lane above 3? as a number
    vopc(LT, 128 + 3, 8); sop2(AND64, 2, VCC, EXEC); sop2(0x0a, 4, 129, 128); vop2(ADD, 9, 4, 9); buf(1, 9);
  } else if (k == 11) {            // two sides, any lane decides
    vopc(LT, 128 + 3, 8); sop1(SAVE, 0, VCC); sop1(MOV64, EXEC, 0); sop2(AND64, 2, VCC, 0); const uint32_t at = n; sopp(4, 0);
    vop2(ADD, 9, 128 + 5, 9); const uint32_t j = n; sopp(2, 0); ends(at); vop2(ADD, 9, 128 + 7, 9); ends(j); buf(1, 9);
  } else if (k == 14) {            // a loop a lane can leave and come back into: every turn asks another bit of v8 * 37, and the next turn works for the lanes that had it
    vop2(0x0b, 11, 128 + 37, 8); sop1(MOV64, 0, EXEC); sop1(MOV64, 6, EXEC); sop1(MOV32, 4, 128); const uint32_t top = n;
    sop1(MOV64, EXEC, 6); vop2(ADD, 9, V + 8, 9); sop1(MOV64, EXEC, 0);
    vop2(0x16, 10, 4, 11); vop2(AND, 10, 129, 10); vopc(LT, 128, 10); sop1(MOV64, 6, VCC); sop2(0, 4, 4, 129); sopp(7, top - n - 1u); buf(1, 9);
  } else if (k == 15) {            // like 1, but the mask goes through two numbers: the translator takes it for itself, and must notice by its own proof that it may not
    vopc(LT, 128 + 3, 8); sop1(MOV32, 2, VCC); sop1(MOV32, 3, VCC + 1); sop1(SAVE, 0, 2); const uint32_t at = n; sopp(EXECZ, 0);
    sop1(MOV64, 2, EXEC); sop1(MOV64, EXEC, 0); buf(1, 8); sop1(MOV64, EXEC, 2); vop2(ADD, 9, 128 + 5, 9); ends(at); sop1(MOV64, EXEC, 0); buf(1, 9);
  } else {                         // a number the same for all lanes picks the way, asked with the lanes' mask in it, work only if none   13: with a lane's own number in it
    vopc(LT, 128 + 5, 8); sop1(SAVE, 0, VCC); sop1(MOV64, 2, EXEC);
    if (k == 12) vop1(1, 11, 11), vopc(LT, 10, 11); else vopc(LT, 128 + 6, 8);
    sop1(MOV64, 6, VCC);
    sop2(ANDN264, VCC, EXEC, 6); const uint32_t at = n; sopp(7, 0); vop2(ADD, 9, 128 + 5, 9); ends(at); buf(1, 9); sop1(MOV64, EXEC, 0);
  }
  sopp(1, 0);
}
static const struct { const char *what; int proven; } kSmall[] = {
  {"if with a value of its own lanes", 1}, {"if with a write for everybody", 0}, {"if with a value for everybody", 0}, {"if with a number for the wave", 0},
  {"loop while any lane wants to", 1}, {"loop with a count nobody reads", 1}, {"loop with a count for everybody", 0}, {"loop that writes for everybody", 0},
  {"loop in a loop", 1}, {"loop in a loop, a value for the others", 0}, {"any lane, as a number", 0}, {"two sides, any lane decides", 0},
  {"work only if none, the same for all lanes", 1}, {"work only if none, a lane's own", 0}, {"loop a lane comes back into", 0}, {"a mask through two numbers, a write for everybody", -1}};   // -1: must never be written in this form
static int small(int neg) {
  int wrong = 0;
  for (unsigned k = 0; k < sizeof kSmall / sizeof kSmall[0]; k++) {
    body((int)k);
    gpuInit init[] = {{GPU_IN_USER, 0, 8, 16, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
    p.stage = GPU_COMPUTE; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16; p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2;
    gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1}; gpuResult r = {0};
    memset(&g, 0, sizeof g); (void)gpuCompile(&p, &o, &r);
    // Without a proof the halves must really come out different: otherwise the program says nothing about the proof.
    if (kSmall[k].proven < 0) { if (g.seen || !neg) printf("  %-46s %s\n", kSmall[k].what, g.seen ? "written without a proof  WRONG" : "not written in this form"); wrong += g.seen; gpuFree(&r); continue; }
    const int miss = !g.seen || g.odd || !g.writes || (g.proven && g.differ) || g.proven != kSmall[k].proven || (!g.proven && !g.differ);
    if (miss || !neg) printf("  %-46s %s%s%s, the half different in %u of %u runs%s\n", kSmall[k].what, g.proven ? "proven" : "refused", g.proven ? "" : ": ", g.proven || !g.why ? "" : g.why, g.differ, g.runs, miss ? "  WRONG" : "");
    if (!g.seen) printf("    %s\n", r.why);
    gpuFree(&r); wrong += miss;
  }
  return wrong;
}
static int blobs(const char *list) {
  FILE *l = fopen(list, "r"); if (!l) { printf("cannot read %s\n", list); return 1; }
  char p[1200]; unsigned files = 0, proven = 0, folded = 0, differ = 0, wrong = 0;
  while (fgets(p, sizeof p, l)) {
    p[strcspn(p, "\n")] = 0; FILE *h = fopen(p, "rb"); if (!h) continue;
    fseek(h, 0, SEEK_END); const size_t size = (size_t)ftell(h); rewind(h); uint8_t *b = malloc(size); const size_t got = fread(b, 1, size, h); fclose(h);
    ShaderCompileOpts o = {.flags = SHADER_OPT_ENGINE_ABI | shaderEnvFlags() | SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PROVEN}; ShaderOutput q; memset(&q, 0, sizeof q); memset(&g, 0, sizeof g);
    if (got == size) (void)shaderCompile(b, size, &o, &q);
    free(b); if (!g.seen) continue;
    const int bad = (g.proven && g.differ) || (g.folded && !g.proven); const char *f = strrchr(p, '/');
    files++; proven += g.proven != 0; folded += g.folded != 0; differ += !g.proven && g.differ; wrong += bad;
    if (bad || g.folded || g.differ || getenv("HALVES_TELL")) printf("  %.16s: %s%s%s, %u of %u runs differ (%u too long)%s\n", f ? f + 1 : p, g.folded ? "FOLDED " : "", g.proven ? "proven" : "refused: ", g.proven ? "" : g.why, g.differ, g.runs, g.over, bad ? "  WRONG" : "");
  }
  fclose(l); printf("test_halves: %u programs of 64 lanes, %u proven, %u with masks taken for themselves, %u without a proof really differ, %u WRONG\n", files, proven, folded, differ, wrong); return (int)wrong + !files;
}
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1); setenv("XNATIVE_LEAN", "67108864", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); gpuc2DxilFuncTap = onProgram; gpuc2DxilBlobTap = noConverter;
  if (!mscAvailable()) { printf("test_halves: the converter library was not found, so no program reaches the test: nothing is checked\n"); return 1; }
  int wrong = small(neg);
  if (argc > 2 && !strcmp(argv[1], "--blobs")) { g_runs = 24; wrong += blobs(argv[2]); }
  if (neg) printf(wrong ? "the planted fault was noticed (%d)\n" : "the planted fault was NOT noticed (%d)\n", wrong); else printf("test_halves: %d wrong\n", wrong);
  return neg ? !wrong : wrong != 0;
}
