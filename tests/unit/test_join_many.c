// test_join_many.c: a stretch the program holds many times over, run once at its end (compile/join_many.h), against the program as it was: lane_sim.h runs both with the same made-up inputs, 64 lanes together, and every lane must
// write the same. A small program with ten copies that differ in everything a row can say; the same with rows that say something wrong, which must be refused or come out different; and programs that are not the row's.
//   test_join_many [--row FILE [--patch LIST]]   FILE: a program of the game (<hash>.p.bin) with a row in kJoinMany; LIST: lines "word value", put into the program before both runs, so that more made-up lanes come into the copies
//   test_join_many --neg [...]                   for a build with a planted fault (plant_join_many.sh): exit 0 when something is wrong
#include "compile/gpuc.h"
#include "lane_sim.h"
#include "backend/dxil_emit.h"
#include "compile/join_many.h"
#include "shader.h"

enum { RUNS = 1536, MANY = 6 };
static SimOut g_out[2][RUNS]; static int g_to, g_seen; static unsigned g_runs = 128;   // for the small programs; the real one gets them all
static void onProgram(const V2Func *fn) { if (g_seen++) return; simWave(fn, g_runs, 20261230u, g_out[g_to]); }
static int noConverter(const uint8_t *d, size_t n) { (void)d; (void)n; return 1; }
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}
typedef struct { unsigned same, differ, unlike, writes, many; } Held;   // many: lanes with MANY writes or more, in runs that count
static Held hold(void) {
  Held h = {0};
  for (unsigned r = 0; r < g_runs; r++) {
    const SimOut *a = &g_out[0][r], *b = &g_out[1][r];
    if (a->over || b->over || a->odd || b->odd) { h.unlike++; continue; }
    const int same = !memcmp(a->log, b->log, sizeof a->log) && !memcmp(a->n, b->n, sizeof a->n);
    h.same += same; h.differ += !same; for (unsigned l = 0; l < SIM_LANES; l++) { h.writes += a->n[l]; h.many += a->n[l] >= MANY; }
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
static void load4(unsigned d, unsigned off) { w(0xf4000000u | 2u << 18 | d << 6 | 4u); w(0x7du << 25 | off); sopp(12, 0xc07f); }   // from s[8:9]
enum { SAVE = 0x24, MOV64 = 4, SAND = 15, SANDN2 = 21, EXECZ = 8, ADD = 0x25, AND = 0x1b, SHR = 0x16, XOR = 0x1d, EQ = 0xc2, LT = 0xc1, NE = 0xc5 };
enum { LIST = 20, OWN = 21, NA = 22, NB = 23, SPARE = 24, KEEP = 2 };

static void copy(unsigned k, unsigned how) {   // two numbers, a second list, a kind; writes six times or more
  const unsigned a = how & JM_SWAP ? NB : NA, b = how & JM_SWAP ? NA : NB, kind = how & JM_SWAP ? 0 : 2, list = how & JM_OWN ? OWN : LIST, t = k == KEEP ? 36 : 28;
  if (k == 0 || k == 5) sop1(MOV64, 10, EXEC);
  if (k != KEEP) load4(28, 0x20);
  vop2(ADD, 30, V + a, a); vop2(XOR, 30, V + b, 30); vop2(ADD, 30, t + 1u, 30); buf(1, 30);
  if (!(how & JM_OFF)) { vopc(NE, 128, list); sop1(SAVE, 16, VCC); const uint32_t at = n; sopp(EXECZ, 0); vop2(ADD, 30, 128 + 7, 30); buf(1, 30); land(at); sop1(MOV64, EXEC, 16); }
  sop1(SAVE, 18, kind); vop2(ADD, 30, 128 + 9, 30); buf(1, 30); sop1(MOV64, EXEC, 18);
  for (unsigned i = 0; i < 5; i++) { vop2(ADD, 30, 128 + i, 30); buf(1, 30); }
  if (k > KEEP) load4(36, 0x40);   // the kept copy's table is gone behind this one
}
static uint32_t body(JmRow *r) {   // ten copies in five pairs: the lanes of the second one of a pair are those that did not come to the first
  static const uint8_t how[JM_COPIES] = {JM_OFF, JM_OFF, 0, 0, JM_OFF, JM_SWAP | JM_OFF, JM_SWAP | JM_OFF, JM_SWAP | JM_OWN, JM_SWAP, JM_SWAP | JM_OFF};
  *r = (JmRow){.keep = KEEP, .list = LIST, .own = OWN, .a = NA, .b = NB, .spare = SPARE, .first = 2, .second = 0, .table = 36, .base = 8, .offset = 0x20, .masks = 60};
  n = 0; load4(20, 0); load4(36, 0x20);
  buf(0, 8); sopp(12, 0);
  vop2(AND, 14, 128 + 15, 8); vop2(SHR, 15, 128 + 1, 14);                                        // which copy, which pair
  vop2(SHR, NA, 128 + 2, 8); vop2(SHR, NB, 128 + 5, 8); vop2(SHR, LIST, 128 + 3, 8); vop2(AND, LIST, 128 + 1, LIST); vop2(XOR, OWN, 128 + 1, LIST); vop2(AND, 16, 128 + 3, 0); vop2(AND, 17, 128 + 1, 0);
  vopc(LT, 128, 16); sop1(MOV64, 2, VCC); vopc(EQ, 128, 17); sop1(MOV64, 0, VCC);                 // the two kinds
  for (unsigned k = 0; k < JM_COPIES; k++) {
    if (!(k & 1u)) { vopc(EQ, 128 + k / 2u, 15); sop1(SAVE, 40, VCC); sop1(MOV64, 42, EXEC); vop2(AND, 18, 128 + 1, 14); vopc(EQ, 128, 18); sop2(SAND, EXEC, EXEC, VCC); if (k != 0 && k != 5) sop1(MOV64, 44, EXEC); }
    else { sop1(MOV64, EXEC, k == 1 ? 10 : 44); sop2(SANDN2, EXEC, 42, EXEC); }
    const uint32_t at = n; sopp(EXECZ, 0);
    r->copy[k].from = n; r->copy[k].how = how[k]; r->copy[k].back = k == 0 || k == 5 ? 11u : 0u;
    copy(k, how[k]); r->copy[k].to = n; land(at);
    if (k & 1u) { if (k == 5) sop1(MOV64, EXEC, 10); sop1(MOV64, EXEC, 40); }
    sopp(0, 0);   // s_nop: something stands behind every copy
  }
  r->end = n; sop1(MOV64, EXEC, 193); buf(1, 14); sopp(1, 0);
  while (n < ROOM) w(JM_PAD);
  r->words = n; return n;
}
static int translate(uint32_t words) {   // the registers of the masks hold something at the start
  gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}, {GPU_IN_USER, 0, 60, 4, 8}}; gpuProgram p; memset(&p, 0, sizeof p);
  p.stage = GPU_COMPUTE; p.code = c; p.words = words; p.flags = GPU_F_DX10_CLAMP; p.float_mode = 0xc0; p.sgprs = 66; p.vgprs = 32; p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 3; p.user_words = 12;
  gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
  g_seen = 0; (void)gpuCompile(&p, &o, &r); if (!g_seen) printf("  not translated: %s\n", r.why); gpuFree(&r); return g_seen;
}
static const struct { const char *name; int joined, same; } kSmall[] = {
  {"ten copies, as the row says", 1, 1}, {"a copy begins a word later", 0, 1}, {"a copy ends inside an instruction", 0, 1}, {"two copies in the wrong order", 0, 1}, {"the end lies behind the program", 0, 1},
  {"a program of another length", 0, 1}, {"a way into the middle of a copy", 0, 1}, {"the numbers of a copy not exchanged", 1, 0}, {"a second list for a copy without one", 1, 0}, {"no second list for a copy with one", 1, 0},
  {"the register of the second list is another", 1, 0}, {"the lanes that came to a copy not kept", 1, 0}, {"the kinds the wrong way round", 1, 0}, {"the table from another place", 1, 0}, {"masks in registers the program uses", 1, 0}};
static int small(void) {
  int wrong = 0;
  for (unsigned k = 0; k < sizeof kSmall / sizeof *kSmall; k++) {
    JmRow r; uint32_t words = body(&r);
    switch (k) {
      case 1: r.copy[4].from++; break;   // the second word of a load
      case 2: r.copy[0].to--; break; case 3: { const JmCopy t = r.copy[6]; r.copy[6] = r.copy[7]; r.copy[7] = t; break; }
      case 4: r.end = ROOM - 8u; break; case 5: words -= 64u; break;
      case 6: c[r.copy[3].from - 1u] = (c[r.copy[3].from - 1u] & 0xffff0000u) | 2u; break;   // the way round the copy leads behind its first load
      case 7: r.copy[8].how &= ~(uint32_t)JM_SWAP; break; case 8: r.copy[9].how &= ~(uint32_t)JM_OFF; break; case 9: r.copy[8].how |= JM_OFF; break; case 10: r.copy[7].how &= ~(uint32_t)JM_OWN; break;
      case 11: r.copy[0].back = 0; break; case 12: r.first = 0; r.second = 2; break; case 13: r.offset = 0x40; break; case 14: r.masks = 40; break; default: break;
    }
    uint32_t before[ROOM]; memcpy(before, c, sizeof before);
    g_to = 0; const int seen = translate(words); char why[160];
    const int joined = joinMany(c, &words, &r, why), left = !memcmp(before, c, sizeof before);
    if (joined) { g_to = 1; g_seen = translate(words); }
    const Held h = joined ? hold() : (Held){0};
    const int bad = !seen || joined != kSmall[k].joined || left == joined || (joined && (!g_seen || h.unlike || !h.many || (kSmall[k].same ? h.differ != 0u : !h.differ)));
    if (joined) printf("  %-46s joined: %u runs the same, %u differ, %u lanes with %d writes or more%s\n", kSmall[k].name, h.same, h.differ, h.many, MANY, bad ? "   WRONG" : "");
    else printf("  %-46s stays: %s%s\n", kSmall[k].name, why, bad ? "   WRONG" : "");
    wrong += bad;
  }
  return wrong;
}
static uint8_t *file(const char *p, size_t *size) {
  FILE *h = fopen(p, "rb"); if (!h) return NULL;
  fseek(h, 0, SEEK_END); *size = (size_t)ftell(h); rewind(h); uint8_t *b = malloc(*size); if (b && fread(b, 1, *size, h) != *size) { free(b); b = NULL; } fclose(h); return b;
}
static int row(const char *path, const char *patch) {
  size_t size; uint8_t *b = file(path, &size); if (!b) { printf("cannot read %s\n", path); return 1; }
  const JmRow *r = joinManyRow(b, size); int wrong = !r;
  b[size / 2u] ^= 1u; wrong += joinManyRow(b, size) != NULL; b[size / 2u] ^= 1u; wrong += joinManyRow(b, size - 1u) != NULL;   // planted: a bit changed, a byte less
  if (wrong) { printf("  %s: the row does not count for exactly this program   WRONG\n", path); free(b); return wrong; }
  setenv("XNATIVE_MSC_PS", "1", 1); g_runs = RUNS;
  for (g_to = 0; g_to < 2; g_to++) {
    gpuProgram p; char why[160]; if (gpuOpen(b, size, &p, why) != GPU_OK) { printf("%s: %s\n", path, why); free(b); return 1; }
    uint32_t *code = (uint32_t *)(uintptr_t)p.code; unsigned at, value, put = 0;
    FILE *l = patch ? fopen(patch, "r") : NULL; if (patch && !l) { printf("cannot read %s\n", patch); return 1; }
    while (l && fscanf(l, "%u %x", &at, &value) == 2) if (at < p.words) { code[at] = value; put++; }
    if (l) fclose(l);
    if (g_to && !joinMany(code, &p.words, r, why)) { printf("  %s: not joined: %s   WRONG\n", path, why); gpuClose(&p); free(b); return 1; }
    if (g_to) printf("  %u words before, %u now, %u patched\n", r->words, p.words, put);
    p.sgprs = 104; p.group[0] = 64; p.group[1] = p.group[2] = 1;   // the simulator's 64 lanes
    gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1}; gpuResult q = {0};
    g_seen = 0; (void)gpuCompile(&p, &o, &q); if (!g_seen) printf("  %s: never came to the simulator: %s   WRONG\n", path, q.why); gpuFree(&q); gpuClose(&p);
    if (!g_seen) { free(b); return 1; }
  }
  const Held h = hold(); wrong = h.differ || h.same < RUNS / 2u || (patch && h.many < 2000u);
  printf("  %s%s: %u runs the same, %u differ, %u without an answer; %u writes, %u lanes with %d or more%s\n", path, patch ? ", patched" : "", h.same, h.differ, h.unlike, h.writes, h.many, MANY, wrong ? "   WRONG" : "");
  free(b); return wrong;
}
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); gpuc2DxilFuncTap = gpuc2TextFuncTap = onProgram; gpuc2DxilBlobTap = noConverter;
  int wrong = small();
  const char *path = NULL, *patch = NULL;
  for (int i = 1 + neg; i + 1 < argc; i += 2) if (!strcmp(argv[i], "--row")) path = argv[i + 1]; else if (!strcmp(argv[i], "--patch")) patch = argv[i + 1];
  if (path) wrong += row(path, patch);
  if (neg) printf(wrong ? "the planted fault was noticed (%d)\n" : "the planted fault was NOT noticed (%d)\n", wrong); else printf("test_join_many: %d wrong\n", wrong);
  return neg ? !wrong : wrong != 0;
}
