// test_dxil_table.c: a stretch that only sorts a small number, read from a table instead (dxil_table.h), writes the same. Each program is run lane by lane by lane_sim.h, which knows nothing of the rule, as it was
// and as it is with tables, with the same made-up inputs. CPU only; Apple's converter is not called.
//   test_dxil_table [--blobs FILE]   random chains of tests, among them many the rule must leave alone; with a file of paths (one <hash>.c.bin a line) those programs of the game too
//   test_dxil_table --neg            for a build against a header with a planted fault (Makefile): must find something wrong (exit 0 when it does)
#include "compile/gpuc.h"
#include "lane_sim.h"
#include "backend/dxil_emit.h"
#include "backend/dxil_alone.h"
#include "backend/dxil_table.h"
#include "shader.h"

static struct { unsigned seen, alone, taken, blocks, past, lanes, writes, differ, odd; } g;
static unsigned g_runs = 24;
static void onProgram(const V2Func *fn) {
  if (g.seen++) return;
  const gpuProgram *p = fn->c->p;
  const uint32_t threads = p->group[0] * p->group[1] * p->group[2];
  uint8_t *keep = p->stage == GPU_COMPUTE ? dxProvenLane(fn, threads) : NULL;
  if (!keep) return;
  g.alone = 1;
  __attribute__((cleanup(dxTablesFree))) DxTables *t = dxTables(fn, keep);
  if (t) {
    g.taken = t->taken; g.blocks = t->blocks; g.past = t->past;
    for (uint32_t r = 0; r < t->nval; r++) {   // the bits the writer puts together
      DxTablePart part[32]; uint32_t always = 0; const unsigned n = dxTableParts(t->val[r], part, &always);
      for (uint32_t x = 0; x < 32u; x++) { uint32_t v = always; for (unsigned k = 0; k < n; k++) if (part[k].word >> x & 1u) v |= part[k].mask; g.differ += v != t->val[r][x]; }
    }
    static const uint32_t few[] = {0u, 70u, 0u, 9u, 0u, 3u, 0u, 33u};
    Sim s = {.keep = keep}; simTake(&s, &t->fn);   // the copy has all the program has, and more
    const size_t ni = (size_t)t->fn.ninst + 1u;
    const uint32_t wave = fn->wave64 ? 64u : 32u;
    for (unsigned r = 0; r < g_runs; r++) {
      SimOut whole = {.over = 0}, a = {.over = 0}, b = {.over = 0};
      s.few = few[r % 8u]; s.seed = simMix(77u, r + 1u); s.lanes = threads < wave ? threads : wave; s.group = fn->wave64 && threads > 64u ? r % (threads / 64u) : 0u; s.nans = 0; memset(s.was, 0, ni); memset(s.came, 0, ni * 8u);
      s.turn++; s.fn = fn; s.keep = keep; s.table = NULL; simRun(&s, -1, &whole);   // what the lanes tell each other
      if (whole.over || whole.odd) { g.odd++; continue; }
      for (unsigned l = 0; l < s.lanes; l++) {
        s.fn = fn; s.keep = keep; s.table = NULL; memset(s.came, 0, ni * 8u); simRun(&s, (int)l, &a);
        s.fn = &t->fn; s.keep = t->keep; s.table = (const uint32_t (*)[32])t->val; memset(s.came, 0, ni * 8u); simRun(&s, (int)l, &b);
        g.lanes++; g.writes += a.n[l];
        if (!a.over && (b.over || a.log[l] != b.log[l] || a.n[l] != b.n[l])) g.differ++;
      }
    }
    simDrop(&s);
  }
  free(keep);
}
static int noConverter(const uint8_t *d, size_t n) { (void)d; (void)n; return 1; }
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]);
int lanePairsNoText(const char *t, size_t n, const XnShaderFingerprint *fp, int inv, uint8_t **lib, size_t *bytes, char why[160]) {
  (void)t; (void)n; (void)fp; (void)inv; *lib = NULL; *bytes = 0; snprintf(why, 160, "not compiled in this test"); return 0;
}

enum { VCC = 106, EXEC = 126, V = 256, EXECZ = 8, MOV64 = 4, SAVE = 0x24 };
static uint32_t c[1024], n, rs = 0x2545u;
static uint32_t rnd(uint32_t k) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs % k; }
static void w(uint32_t x) { c[n++] = x; }
static void vop1(unsigned op, unsigned vd, unsigned s) { w(0x7e000000u | vd << 17 | op << 9 | s); }
static void vop2(unsigned op, unsigned vd, unsigned s, unsigned v1) { w(op << 25 | vd << 17 | v1 << 9 | s); }
static void vopc(unsigned op, unsigned s, unsigned v1) { w(0x3eu << 25 | op << 17 | v1 << 9 | s); }
static void sop1(unsigned op, unsigned sd, unsigned s) { w(0xbe800000u | sd << 16 | op << 8 | s); }
static void sopp(unsigned op, unsigned imm) { w(0xbf800000u | op << 16 | (imm & 0xffffu)); }
static void buf(int store, unsigned data) { w(0xe0000000u | (store ? 28u : 12u) << 18 | 1u << 13); w(0u | data << 8 | 5u << 16 | 128u << 24); }   // the buffer s[20:23], element v0
static unsigned lit(void) { return rnd(8) ? 128u + rnd(33) : 193u + rnd(4); }   // 0..32, now and then -1..-4

// if (v8 is not a) { v10 = b; if (v8 is not c) { v10 = d; ... } }: the lanes that are through wait at the end. odd: what makes it a program the rule must see through or leave alone.
static void sop2(unsigned op, unsigned sd, unsigned a, unsigned b) { w(0x80000000u | op << 23 | sd << 16 | b << 8 | a); }
static void work(void) {   // something the lanes of one rung do: v10, v11, v13 and v14 are read at the very end
  for (unsigned k = 1u + rnd(3); k--;) { static const uint8_t reg[] = {10, 11, 13, 14}; const unsigned d = reg[rnd(4)]; if (rnd(3)) vop2(0x25, d, V + reg[rnd(4)], 12); else vop1(1, d, lit()); }
}
// Is it this number? then this work. Else: is it that one? then that work... The way the game's compiler writes it: whoever is through waits, exec = those before without those who did the work.
static void ladder(unsigned rungs) {
  uint32_t end[12]; unsigned k;
  for (k = 0; k < rungs; k++) {
    static const uint8_t op[] = {0xc2, 0xc2, 0xc2, 0xc5, 0xc1, 0xc4}; const unsigned keep = 24u + 2u * k;
    vopc(op[rnd(sizeof op)], 128u + rnd(32), rnd(12) ? 8u : 12u);   // now and then not the number: that rung must stay
    sop1(SAVE, keep, VCC); const uint32_t at = n; sopp(EXECZ, 0);
    work();
    if (!rnd(3)) { vopc(0xc1, 128u + rnd(32), 12); sop1(SAVE, 2, VCC); const uint32_t in = n; sopp(EXECZ, 0); work(); c[in] |= n - in - 1u; sop1(MOV64, EXEC, 2); }
    c[at] |= n - at - 1u;
    if (!rnd(3)) { sop1(MOV64, EXEC, keep); end[k] = UINT32_MAX; continue; }   // no ladder here: everybody goes on to the next question, and whoever comes past this one may have either answer to it
    if (!rnd(6)) work();        // the join does something of its own
    if (!rnd(9)) buf(1, 10);
    sop2(0x15, EXEC, keep, EXEC); end[k] = n; sopp(EXECZ, 0);
  }
  work();
  while (k--) { if (end[k] == UINT32_MAX) continue; c[end[k]] |= n - end[k] - 1u; if (!rnd(4)) work(); sop2(0x11, EXEC, EXEC, 24u + 2u * k); }
}
static void chain(unsigned tests, unsigned odd, unsigned rungs) {
  uint32_t at[64], to_mid = 0, to_end = 0; unsigned k, m = 0, strange = tests / 2u;
  n = 0; w(0xf4000000u | 2u << 18 | 20u << 6 | 4u); w(0x7du << 25); sopp(12, 0xc07f);
  buf(0, 8); sopp(12, 0); vop1(1, 12, V + 8);
  vop2(0x1b, 8, odd == 1u ? 191u : 159u, 8);   // the number: & 31, or & 63
  if (odd == 2u) vop2(0x25, 8, 129u, 8);       // up to 32
  if (!rnd(3)) sop1(0x0a, EXEC, EXEC);         // whole groups of four, as many of the game's programs begin
  sop1(MOV64, 0, EXEC); vop1(1, 10, lit()); vop1(1, 11, 128u); vop1(1, 13, lit()); vop1(1, 14, lit());
  if (odd == 3u || odd == 4u) { w(0x80000000u | 0x0eu << 23 | 4u << 16 | 129u << 8 | 10u); w(0xbf000000u | 6u << 16 | 128u << 8 | 4u); if (odd == 3u) to_mid = n; else to_end = n; sopp(4, 0); }   // by a number that is the same for all lanes: into the middle, or to the end
  for (k = 0; k < tests; k++) {
    if (odd == 3u && k == strange) c[to_mid] |= n - to_mid - 1u;
    static const uint8_t op[] = {0xc5, 0xc5, 0xc5, 0xc5, 0xc2, 0xc1, 0xc3, 0xc4, 0xc6, 0x81, 0x83, 0x84, 0x86};   // v_cmp_ne_u32 mostly, the other compares, signed ones
    const unsigned o = op[rnd(sizeof op)], v = o >= 0xc0 && rnd(3) ? 128u + (o == 0xc5 ? k % 32u : rnd(33)) : lit();
    vopc(o, v, odd == 5u && k == strange ? 12u : 8u);
    if (rnd(4)) { sop1(SAVE, 2, VCC); } else { w(0x87800000u | 2u << 16 | VCC << 8 | EXEC); sop1(MOV64, EXEC, 2); }
    at[m++] = n; sopp(EXECZ, 0);
    if (odd == 6u && k == strange) buf(1, 10);
    if (odd == 7u && k == strange) { buf(0, 10); sopp(12, 0); }
    vop1(1, rnd(6) ? 10 : 11, lit());
    if (!rnd(9)) { w(0xd5010000u | 11u); w(lit() | lit() << 9 | 0u << 18); }   // by the mask from the beginning
    if (!rnd(5)) { vopc(0xc2, 128u + rnd(32), 8); w(0xd5010000u | 11u); w(lit() | lit() << 9 | (uint32_t)VCC << 18); }   // v11 = v8 == number ? one : other
  }
  for (k = 0; k < m; k++) c[at[k]] |= n - at[k] - 1u;
  if (odd == 4u) c[to_end] |= n - to_end - 1u;
  sop1(MOV64, EXEC, 0); if (rungs) ladder(rungs);
  sop1(MOV64, EXEC, 0); for (k = 10; k < 15; k++) if (k != 12) { vop2(0x25, k, V + 12, k); buf(1, k); } sopp(1, 0);
}
static int small(int neg) {
  unsigned wrong = 0, taken[9] = {0}, made[9] = {0}, lanes = 0, writes = 0, blocks = 0, past = 0, with = 0;
  for (unsigned i = 0; i < 1800u; i++) {
    const unsigned odd = i % 3u ? 0u : 1u + rnd(7);
    chain(2u + rnd(30), odd, i & 1u ? 1u + rnd(10) : 0u);
    gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
    p.stage = GPU_COMPUTE; p.code = c; p.words = n; p.flags = GPU_F_DX10_CLAMP | GPU_F_PROVEN; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16; p.group[0] = 64; p.group[1] = p.group[2] = 1; p.init = init; p.ninit = 2; p.user_words = 8;
    gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2}; gpuResult r = {0};
    memset(&g, 0, sizeof g); (void)gpuCompile(&p, &o, &r); gpuFree(&r);
    made[odd] += g.alone; taken[odd] += g.taken != 0; lanes += g.lanes; writes += g.writes; blocks += g.blocks; past += g.past; with += g.past != 0;
    if (g.differ || (g.taken && !g.lanes)) { if (!wrong++ && !neg) printf("  chain %u, odd %u: %u lanes of %u differ   WRONG\n", i, odd, g.differ, g.lanes); }
  }
  if (!neg) {
    printf("  chains read from a table: %u of %u plain ones, %u blocks in all, %u lanes run twice, %u writes, %u programs wrong; ways led past %u joins in %u programs\n", taken[0], made[0], blocks, lanes, writes, wrong, past, with);
    printf("  odd ones: up to 63 %u of %u, up to 32 %u of %u, a way into the middle %u of %u, another way to the end %u of %u, a second number %u of %u, a write %u of %u, a read %u of %u\n", taken[1], made[1], taken[2], made[2], taken[3], made[3], taken[4], made[4], taken[5], made[5], taken[6], made[6], taken[7], made[7]);
    if (taken[0] * 3u < made[0] * 2u || made[0] < 900u || past < 2000u) { printf("  too few plain chains or joins were taken   WRONG\n"); wrong++; }
  }
  return wrong != 0;
}
static int blobs(const char *list) {
  FILE *l = fopen(list, "r"); if (!l) { printf("cannot read %s\n", list); return 1; }
  char p[1200]; unsigned files = 0, alone = 0, with = 0, stretches = 0, wrong = 0, notrun = 0;
  while (fgets(p, sizeof p, l)) {
    p[strcspn(p, "\n")] = 0; FILE *h = fopen(p, "rb"); if (!h) { printf("  cannot read %s\n", p); wrong++; continue; }
    fseek(h, 0, SEEK_END); const size_t size = (size_t)ftell(h); rewind(h); uint8_t *b = malloc(size); const size_t got = fread(b, 1, size, h); fclose(h);
    if (got == size) {
      ShaderCompileOpts o = {.flags = SHADER_OPT_ENGINE_ABI | shaderEnvFlags() | SHADER_OPT_NATIVE_BIND | SHADER_OPT_FAST_MATH | SHADER_OPT_COMPACT_ATTRS | SHADER_OPT_PROVEN}; ShaderOutput q; memset(&q, 0, sizeof q); memset(&g, 0, sizeof g);
      (void)shaderCompile(b, size, &o, &q); files++; alone += g.alone; with += g.taken != 0; stretches += g.taken;
      if (g.taken) printf("  %s: %u stretches, %u blocks gone, %u joins passed, %u lanes run twice, %u writes, %u differ%s\n", p, g.taken, g.blocks, g.past, g.lanes, g.writes, g.differ, g.differ ? "   WRONG" : !g.lanes ? "   not run" : "");
      wrong += g.differ != 0; notrun += g.taken && !g.lanes;
    }
    free(b);
  }
  fclose(l); printf("programs: %u, %u with a lane that may run alone, %u with a table (%u stretches), %u of them could not be run, %u wrong\n", files, alone, with, stretches, notrun, wrong);
  return wrong != 0;
}
int main(int argc, char **argv) {
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1);
  const int neg = argc > 1 && !strcmp(argv[1], "--neg"); gpuc2DxilFuncTap = onProgram; gpuc2DxilBlobTap = noConverter;
  int wrong = small(neg);
  if (argc > 2 && !strcmp(argv[1], "--blobs")) { g_runs = 8; wrong += blobs(argv[2]); }
  if (neg) printf(wrong ? "the planted fault was noticed\n" : "the planted fault was NOT noticed\n"); else printf("test_dxil_table: %s\n", wrong ? "WRONG" : "PASS");
  return neg ? !wrong : wrong != 0;
}
