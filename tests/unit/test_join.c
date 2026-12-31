// test_join.c: a stretch of code that stands twice, for two sets of lanes, run once for both (compile/join.h), against the program as it was: lane_sim.h runs both with the same made-up inputs, 64 lanes together,
// and every lane must write the same. Small programs first: those with the shape must be joined, those with something wrong about it must stay as they are, and one whose copies are NOT the same is joined on purpose
// and must come out different: that both copies do the same is a proof the rule leaves to the program's row in xn_heavy.h, and this is where it is checked. CPU only.
//   test_join [--row FILE] [--look LIST]   FILE: a program of the game (<hash>.c.bin) whose row asks for the form; LIST: paths of programs, only which of them have the shape
//   test_join --neg [...]                  for a build with a planted fault (plant_join.sh): exit 0 when something is wrong
#include "compile/gpuc.h"
#include "lane_sim.h"
#include "backend/dxil_emit.h"
#include "compile/join.h"
#include "shader.h"

enum { RUNS = 512 };
static SimOut g_out[2][RUNS]; static int g_to, g_seen; static unsigned g_asks[2];
static void onProgram(const V2Func *fn) {
  if (g_seen++) return;
  simWave(fn, RUNS, 20261230u, g_out[g_to]); g_asks[g_to] = 0;
  for (uint32_t i = 0; i < fn->ninst; i++) g_asks[g_to] += !(fn->insts[i].flags & V2_F_DEAD) && fn->insts[i].kind == V2_OP_ANY;
}
static int noConverter(const uint8_t *d, size_t n) { (void)d; (void)n; return 1; }
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}
typedef struct { unsigned same, differ, unlike, writes; } Held;   // unlike: a run that came to no end, or lanes apart at a branch
static Held hold(void) {
  Held h = {0};
  for (unsigned r = 0; r < RUNS; r++) {
    const SimOut *a = &g_out[0][r], *b = &g_out[1][r];
    if (a->over || b->over || a->odd || b->odd) { h.unlike++; continue; }
    const int same = !memcmp(a->log, b->log, sizeof a->log) && !memcmp(a->n, b->n, sizeof a->n);
    h.same += same; h.differ += !same; for (unsigned l = 0; l < SIM_LANES; l++) h.writes += a->n[l];
  }
  return h;
}

enum { VCC = 106, EXEC = 126, V = 256, ROOM = 2048 };
static uint32_t c[ROOM], n;
static void w(uint32_t x) { c[n++] = x; }
static void vop2(unsigned op, unsigned vd, unsigned s, unsigned v1) { w(op << 25 | vd << 17 | v1 << 9 | s); }
static void vopc(unsigned op, unsigned s, unsigned v1) { w(0x3eu << 25 | op << 17 | v1 << 9 | s); }   // -> vcc
static void sop1(unsigned op, unsigned sd, unsigned s) { w(0xbe800000u | sd << 16 | op << 8 | s); }
static void sop2(unsigned op, unsigned sd, unsigned a, unsigned b) { w(0x80000000u | op << 23 | sd << 16 | b << 8 | a); }
static void sopp(unsigned op, unsigned imm) { w(0xbf800000u | op << 16 | (imm & 0xffffu)); }
static void land(uint32_t at) { c[at] = (c[at] & 0xffff0000u) | ((n - at - 1u) & 0xffffu); }
static void buf(int store, unsigned data) { w(0xe0000000u | (store ? 28u : 12u) << 18 | 1u << 13); w(0u | data << 8 | 5u << 16 | 128u << 24); }
enum { SAVE = 0x24, MOV64 = 4, BCNT = 16, SAND = 15, SANDN2 = 21, SCC0 = 4, EXECZ = 8, ADD = 0x25, AND = 0x1b, SHR = 0x16, EQ = 0xc2, LT = 0xc1, GT = 0xc4 };

static const struct { const char *name; int joined, same; unsigned asks; } kSmall[] = {
  {"two copies without a question", 1, 1, 0}, {"one question", 1, 1, 1}, {"two questions, one after the other", 1, 1, 2}, {"a question about a lane's own number", 1, 1, 1},
  {"the first set's mask is overwritten", 0, 1, 0}, {"the outer mask is overwritten by a load", 0, 1, 0}, {"a way into the first copy from outside", 0, 1, 0}, {"copies of different length", 0, 1, 0},
  {"a question whose body does not switch lanes on again", 0, 1, 0}, {"no room behind the end", 0, 1, 0}, {"no scalar registers left", 0, 1, 0}, {"no gate, two sets one after the other", 0, 1, 0},
  {"copies that do not do the same", 1, 0, 0}, {"copies whose questions are not the same", 1, 0, 1}};
static void copy(int k, int second) {   // v9 and v10 come in, v9 goes out; v12, v13 and s[16:19] are the copy's own
  const unsigned r = second ? 13u : 12u;
  vop2(ADD, r, V + 9, 10);
  vopc(LT, 128 + 2, 10); sop1(SAVE, 16, VCC); const uint32_t at = n; sopp(EXECZ, 0); vop2(ADD, r, 128 + (k == 12 && second ? 4 : 5), r); buf(1, r); land(at); sop1(MOV64, EXEC, 16);   // an if
  for (int q = 0; q < (k == 1 || k == 8 || k == 13 ? 1 : k == 2 ? 2 : k == 3 ? 1 : 0); q++) {
    if (k == 3) vopc(EQ, 128 + 3, 0); else vopc(EQ, 128 + (q ? 1 : 0), k == 13 && second ? 10 : q ? 10 : 11);
    sop1(MOV64, 18, EXEC);
    sop1(BCNT, 24, VCC); const uint32_t a = n; sopp(SCC0, 0);
    vop2(ADD, r, 128 + 7 + (unsigned)q, r); vop2(ADD, 11, 128 + 1, 11); buf(1, r);   // for everybody who is on, as soon as one lane says yes
    land(a); if (k == 8) sop1(MOV64, 26, 18); sop1(MOV64, EXEC, 18);
  }
  const int turns = k == 7 && second ? 1100 : 540;
  for (int i = 0; i < turns; i++) vop2(ADD, r, 128 + (unsigned)(i % 9), r);
  vop2(ADD, 9, V + r, 9);
}
static uint32_t body(int k) {   // gives the words with the padding
  n = 0;
  w(0xf4000000u | 2u << 18 | 20u << 6 | 4u); w(0x7du << 25); sopp(12, 0xc07f);   // s[20:23] from s[8:9]
  buf(0, 8); sopp(12, 0); vop2(AND, 10, 128 + 7, 8); vop2(SHR, 11, 128 + 3, 8); vop2(AND, 11, 128 + 3, 11); vop2(ADD, 9, V + 8, 0); vop2(SHR, 14, 128 + 5, 8);
  vopc(LT, 128 + 1, 10); sop1(SAVE, 30, VCC); const uint32_t out = n; sopp(EXECZ, 0);
  sop1(MOV64, 40, EXEC);                                             // the outer set
  uint32_t in = 0; if (k == 6) { vopc(EQ, 128 + 2, 10); in = n; sopp(6, 0); }   // s_cbranch_vccz
  vop2(AND, 15, 128 + 1, 14); vopc(EQ, 128, 15); sop2(SAND, EXEC, EXEC, VCC);   // the first set
  sop1(MOV64, 42, EXEC);
  vopc(LT, 128 + 3, 10); sop2(SAND, EXEC, EXEC, VCC);                // only some of it go through the copy
  if (k == 4) sop1(MOV64, 42, 40);
  if (k == 5) { w(0xf4000000u | 2u << 18 | 40u << 6 | 4u); w(0x7du << 25); sopp(12, 0xc07f); }
  uint32_t gate = n; if (k != 11) sopp(EXECZ, 0);
  if (in) land(in);
  copy(k, 0);
  if (k != 11) land(gate);
  sop1(MOV64, EXEC, 42); sop2(SANDN2, EXEC, 40, EXEC); const uint32_t end = n; sopp(EXECZ, 0);
  copy(k, 1);
  land(end); land(out); sop1(MOV64, EXEC, 30); buf(1, 9); sopp(1, 0);
  const uint32_t words = n + (k == 9 ? 3u : 40u); for (uint32_t i = n; i < words; i++) c[i] = 0xbf9f0000u;
  return words;
}
static int small(void) {
  int wrong = 0;
  for (unsigned k = 0; k < sizeof kSmall / sizeof kSmall[0]; k++) {
    const uint32_t words = body((int)k); if (words > ROOM) abort();
    gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
    p.stage = GPU_COMPUTE; p.code = c; p.words = words; p.flags = GPU_F_DX10_CLAMP; p.float_mode = 0xc0; p.sgprs = k == 10u ? 100 : 48; p.vgprs = 16; p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2; p.user_words = 8;
    gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
    uint32_t before[ROOM]; memcpy(before, c, sizeof before);
    g_seen = g_to = 0; (void)gpuCompile(&p, &o, &r); gpuFree(&r); const int seen = g_seen;
    JoinPlan plan; char why[160]; const int joined = joinCopies(c, words, p.sgprs, &plan, why), left = !memcmp(before, c, sizeof before);
    if (joined) { p.sgprs = plan.regs + 6u; memset(&r, 0, sizeof r); g_seen = 0; g_to = 1; (void)gpuCompile(&p, &o, &r); gpuFree(&r); }
    const Held h = hold();
    const int bad = !seen || joined != kSmall[k].joined || left == joined || (joined && (!g_seen || plan.asks != kSmall[k].asks || h.unlike || h.same + h.differ != RUNS || !h.writes || (kSmall[k].same ? h.differ != 0u : h.differ < 8u)));
    if (joined) printf("  %-52s joined, %u questions, %u runs the same, %u differ%s\n", kSmall[k].name, plan.asks, h.same, h.differ, bad ? "   WRONG" : "");
    else printf("  %-52s stays: %s%s\n", kSmall[k].name, why, bad ? "   WRONG" : "");
    wrong += bad;
  }
  return wrong;
}
static uint8_t *file(const char *p, size_t *size) {
  FILE *h = fopen(p, "rb"); if (!h) return NULL;
  fseek(h, 0, SEEK_END); *size = (size_t)ftell(h); rewind(h); uint8_t *b = malloc(*size); if (b && fread(b, 1, *size, h) != *size) { free(b); b = NULL; } fclose(h); return b;
}
static int row(const char *path) {
  size_t size; uint8_t *b = file(path, &size); if (!b) { printf("cannot read %s\n", path); return 1; }
  int wrong = 0;
  for (int text = 0; text < 2; text++) {   // the converter's route, then the Metal text with bound slots: whichever plays
  setenv("XNATIVE_MSC_CS", text ? "0" : "1", 1); gpuc2DxilFuncTap = text ? NULL : onProgram; gpuc2TextFuncTap = text ? onProgram : NULL;
  for (g_to = 0; g_to < 2; g_to++) {
    gpuProgram p; char why[160]; if (gpuOpen(b, size, &p, why) != GPU_OK) { printf("%s: %s\n", path, why); free(b); return 1; }
    if (g_to) { JoinPlan plan; if (!joinCopies((uint32_t *)(uintptr_t)p.code, p.words, p.sgprs, &plan, why)) { printf("  %s: not joined: %s   WRONG\n", path, why); gpuClose(&p); free(b); return 1; } p.sgprs = plan.regs + 6u; printf("  copies at 0x%x and 0x%x, %u and %u words, %u questions\n", plan.first * 4u, plan.second * 4u, plan.els - plan.first, plan.end - plan.second, plan.asks); }
    gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
    g_seen = 0; (void)gpuCompile(&p, &o, &r); gpuFree(&r); gpuClose(&p);
    if (!g_seen) { printf("  %s: never came to the simulator   WRONG\n", path); free(b); return 1; }
  }
  const Held h = hold(); const int bad = h.differ || h.same < RUNS / 2u; wrong += bad;
  printf("  %s: %s: %u runs the same, %u differ, %u without an answer; %u writes; questions %u before, %u now%s\n", path, text ? "Metal text" : "converter", h.same, h.differ, h.unlike, h.writes, g_asks[0], g_asks[1], bad ? "   WRONG" : "");
  }
  free(b); setenv("XNATIVE_MSC_CS", "1", 1); gpuc2DxilFuncTap = onProgram; gpuc2TextFuncTap = NULL;
  return wrong;
}
static int look(const char *list) {
  FILE *l = fopen(list, "r"); if (!l) { printf("cannot read %s\n", list); return 1; }
  char p[1200]; unsigned files = 0, shape = 0;
  while (fgets(p, sizeof p, l)) {
    p[strcspn(p, "\n")] = 0; size_t size; uint8_t *b = file(p, &size); gpuProgram q; char why[160]; if (!b) continue;
    if (gpuOpen(b, size, &q, why) == GPU_OK) {
      files++; JoinPlan plan; uint32_t *before = malloc((size_t)q.words * 4u); memcpy(before, q.code, (size_t)q.words * 4u);
      if (joinCopies((uint32_t *)(uintptr_t)q.code, q.words, q.sgprs, &plan, why)) { shape++; printf("  %s: copies at 0x%x and 0x%x, %u and %u words, %u questions\n", p, plan.first * 4u, plan.second * 4u, plan.els - plan.first, plan.end - plan.second, plan.asks); }
      else { if (memcmp(before, q.code, (size_t)q.words * 4u)) { printf("  %s: refused, but changed   WRONG\n", p); fclose(l); return 1; } if (plan.gate) printf("  %s: has two copies, but %s\n", p, why); }
      free(before); gpuClose(&q);
    }
    free(b);
  }
  fclose(l); printf("test_join: %u of %u programs have the shape\n", shape, files); return 0;
}
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); gpuc2DxilFuncTap = onProgram; gpuc2DxilBlobTap = noConverter;
  int wrong = small();
  for (int i = 1 + neg; i + 1 < argc; i += 2) wrong += !strcmp(argv[i], "--row") ? row(argv[i + 1]) : look(argv[i + 1]);
  if (neg) printf(wrong ? "the planted fault was noticed (%d)\n" : "the planted fault was NOT noticed (%d)\n", wrong); else printf("test_join: %d wrong\n", wrong);
  return neg ? !wrong : wrong != 0;
}
