// Compare the hash of each translated shader form with its cache version so changed output cannot reuse a stale cache entry.
//   test_form_versions           a changed hash with the old number fails
//   test_form_versions --write   notes the hashes after a number was raised; refuses where one is still to be raised
//   test_form_versions --neg     faults planted in the proof (v2AlonePlant), or a rule switched off (v2RowsPlant), must change the hash
// Not covered: GROUP_LIST_VER (none of these programs takes a list), FENCE_VER (none reads back an image it has written), BRANCH_TEXT_VER (Metal text), FORMS_VER (forms by a row of xn_heavy.h) and BEAMS_VER (one shader of the game). It sees only what these programs contain. A new kind of code the translator learns to shorten belongs in piece() below. CPU only.
#include <stddef.h>
static void addText(const char *t, size_t len);
#define ALONE_TEXT(t, n) addText(t, n)
#define main test_alone_main
#include "test_alone.c"
#undef main
static uint64_t g_h; static unsigned g_wrote;
static void add(const void *d, size_t len) { const uint8_t *b = d; for (size_t i = 0; i < len; i++) g_h = (g_h ^ b[i]) * 0x100000001b3ull; g_wrote++; }
static int blob(const uint8_t *d, size_t len) { add(d, len); return 1; }
static uint32_t g_x;
static uint32_t rnd(uint32_t k) { g_x ^= g_x << 13; g_x ^= g_x >> 17; g_x ^= g_x << 5; return g_x % k; }
static gpuStage g_stage;
static unsigned some(void) { return 6u + rnd(3); }   // v6..v8
static void pieces(int deep, int many);
static void piece(int deep) {
  const unsigned a = some(), b = some(), s = 32u + 2u * (unsigned)deep;   // s: where this level keeps the lanes that are on
  switch (rnd(15)) {
  case 0: load(a, b); c[n++] = 0xbf8c0000u; c[n++] = vop2(0x25, 1, V + a, 1); break;
  case 1: c[n++] = vop2(rnd(2) ? 0x25 : 0x1b, a, rnd(2) ? 128u + rnd(9) : V + b, 1); break;
  case 2: case 3: if (deep < 3) {                                                                   // an if the lanes decide, gone round when none is left
    c[n++] = vopc(0xc0u + 1u + rnd(5), 128u + rnd(9), rnd(2) ? 5u : a); c[n++] = sop1(0x24, s, VCC); const uint32_t at = n++;
    pieces(deep + 1, 1 + (int)rnd(3)); jump(8, at, n); c[n++] = sop1(4, EXEC, s); } break;
  case 4: case 5: if (deep < 2) {                                                                   // a loop, each lane its own turns
    const unsigned k = 9u + (unsigned)deep; c[n++] = vop2(0x1b, k, 128 + 3, 5); c[n++] = sop1(4, s, EXEC); const uint32_t top = n;
    pieces(deep + 1, 1 + (int)rnd(3)); c[n++] = vopc(0xc5, 128, k); c[n++] = vop2(0x25, k, 193, k); c[n++] = sop2(15, EXEC, EXEC, VCC); jump(9, n, top); n++; c[n++] = sop1(4, EXEC, s); } break;
  case 6: c[n++] = vop1(2, 31, V + a); c[n++] = vop2(0x25, 1, 31, 1); break;                        // the first lane's value
  case 7: c[n++] = 0xf4000000u | 31u << 6 | 4u; c[n++] = (rnd(4) ? 125u : 30u) << 25; c[n++] = 0xbf8cc07fu; if (rnd(2)) c[n++] = vop2(0x25, 1, 31, 1); break;   // a constant read, mostly from one address
  case 8: switch (rnd(4)) {                                                                         // registers of the wave: set, moved on, read; s31 is also what case 7 read
    case 0: c[n++] = sop1(3, 30, 128 + 4); break; case 1: c[n++] = sop2(0, 30, 30, 128 + 4); break; default: c[n++] = vop2(0x25, 1, 30u + rnd(2), 1); } break;
  case 9: if (g_stage == GPU_COMPUTE || g_stage == GPU_PIXEL) store(rnd(2) ? 1 : a); break;
  case 10: c[n++] = vop1(1, a, 250); c[n++] = 1u | 0xb1u << 8 | 0xffu << 24; break;       // the lane beside it
  case 11: c[n++] = 0xe0000000u | rnd(4) << 18 | 1u << 13; c[n++] = 5u | 12u << 8 | 5u << 16 | 128u << 24; c[n++] = 0xbf8c0000u; c[n++] = vop2(3, 1, V + 12, 1); break;   // a read by the buffer's format
  case 12: if (g_stage == GPU_PIXEL) {                                                              // a picture, with or without a sharpness of its own
    c[n++] = 0xf0000000u | (rnd(2) ? 0x27u : 0x20u) << 18 | 1u << 8 | 1u << 3; c[n++] = 6u | 12u << 8 | 10u << 16 | 12u << 21; c[n++] = 0xbf8c0000u; c[n++] = vop2(3, 1, V + 12, 1);
  } else if (g_stage == GPU_COMPUTE) { c[n++] = 0xd5640000u | 14u; c[n++] = (V + 6u) | (V + 8u) << 9; c[n++] = vop2(0x25, 1, V + 14, 1); } break;                          // 64-bit addition
  case 13: c[n++] = vop2(0x2f, 14, V + 1, a); c[n++] = vop2(0x2f, 15, V + b, 1); c[n++] = vopc(0xc1, 128 + 2, 5); c[n++] = vop2(1, 14, V + 14, 15); c[n++] = vop1(0x0b, a, V + 14);   // two halves in one number, chosen, taken apart
    c[n++] = vop2(0x16, 14, 128 + 16, 14); c[n++] = vop1(0x0b, b, V + 14); break;
  default: if (g_stage == GPU_COMPUTE) {                                                            // group memory and a barrier
    c[n++] = vop2(0x1a, 13, 128 + 2, 5); c[n++] = 0xd8000000u | 13u << 18; c[n++] = 13u | 1u << 8; if (rnd(3)) c[n++] = 0xbf8a0000u; c[n++] = 0xd8000000u | 54u << 18; c[n++] = 13u | (uint32_t)a << 24; c[n++] = 0xbf8c0000u; } break;
  }
}
static void pieces(int deep, int many) { while (many-- && n < 440u) piece(deep); }
// A small number sorted by a chain of tests, then a short ladder by the same number (dxil_table.h). Only for the proven compute form, so that the other forms keep their programs.
static void sorted(void) {
  uint32_t at[9], end[3]; c[n++] = sop1(4, 40, EXEC); c[n++] = vop2(0x1b, 8, 128 + 31, 5); c[n++] = vop1(1, 9, 128);
  for (unsigned k = 0; k < 9u; k++) { c[n++] = vopc(0xc5, 128u + rnd(32), 8); c[n++] = sop1(0x24, 42, VCC); at[k] = n++; c[n++] = vop1(1, 9, 128u + rnd(32)); }
  for (unsigned k = 0; k < 9u; k++) jump(8, at[k], n);
  c[n++] = sop1(4, EXEC, 40); c[n++] = vop2(0x25, 1, V + 9, 1);
  for (unsigned k = 0; k < 3u; k++) {
    c[n++] = vopc(0xc2, 128u + rnd(32), 8); c[n++] = sop1(0x24, 44u + 2u * k, VCC); const uint32_t skip = n++; c[n++] = vop2(0x25, 1, V + 7, 1); jump(8, skip, n);
    c[n++] = sop2(21, EXEC, 44u + 2u * k, EXEC); end[k] = n++;
  }
  c[n++] = vop2(0x25, 1, V + 6, 1);
  for (unsigned k = 3; k--;) { jump(8, end[k], n); c[n++] = sop2(17, EXEC, EXEC, 44u + 2u * k); }
}
// The same row of a texture table read twice, each time in a loop over the numbers the pixels ask for: first for all pixels, then for some (v2RowsOnce, opt2.c). Only for the proven pixel form.
static void rowTwice(void) {
  c[n++] = sop1(3, 15, 128); c[n++] = sop1(10, EXEC, EXEC); c[n++] = sop1(4, 62, EXEC);              // s[14:15] = the table
  for (unsigned k = 0; k < 2u; k++) {
    if (k) { c[n++] = vopc(0xc1, 128u + 1u + rnd(9), 5); c[n++] = sop2(15, EXEC, EXEC, VCC); }
    c[n++] = sop1(4, 60, EXEC); const uint32_t top = n;
    c[n++] = vop1(2, 31, V + 5); c[n++] = vopc(0xc2, 31, 5); c[n++] = sop1(36, 58, VCC); c[n++] = sop2(30, 56, 31, 128 + 5);
    c[n++] = 0xf4000000u | 3u << 18 | 32u << 6 | 7u; c[n++] = 56u << 25;                                // s[32:39] = the row
    c[n++] = 0xf0000000u | 0x20u << 18 | 1u << 8 | 1u << 3; c[n++] = 6u | 12u << 8 | 8u << 16 | 12u << 21;
    c[n++] = sop2(21, EXEC, 58, EXEC); jump(9, n, top); n++; c[n++] = sop1(4, EXEC, 60); c[n++] = vop2(3, 1, V + 12, 1);
  }
  c[n++] = sop1(4, EXEC, 62);
}
static uint32_t g_big[640];
static uint64_t form(gpuStage stage, uint32_t flags, unsigned programs, unsigned *wrote) {
  g_h = 0xcbf29ce484222325ull; g_wrote = 0; g_stage = stage; g_pixel = stage == GPU_PIXEL;
  for (unsigned k = 0; k < programs; k++) {
    g_x = 0x9e3779b9u * (k + 1u); start();
    if (stage != GPU_COMPUTE) { c[n++] = 0xd7650005u; c[n++] = 193u | 128u << 9; c[n++] = 0xd7660005u; c[n++] = 193u | (V + 5u) << 9; }   // v5 = the lane's number
    if (stage == GPU_MESH) { c[n++] = sop1(3, 124, 255); c[n++] = 128u << 12 | 128u; c[n++] = 0xbf900009u; }   // room for 128 corners and 128 triangles
    for (unsigned r = 6; r < 16u; r++) c[n++] = vop1(1, r, r < 9u ? V + 5u : 128u + r);
    pieces(0, 3 + (int)rnd(5));
    if (stage == GPU_MESH) { c[n++] = 0xf8000941u; c[n++] = 6u; }
    if (stage == GPU_COMPUTE && (flags & GPU_F_PROVEN) && k % 8u == 0u && n < 400u) sorted();
    if (stage == GPU_PIXEL && (flags & ~GPU_F_CLASS_BITS) == GPU_F_PROVEN && k % 4u == 0u && n < 400u) rowTwice();
    if (stage == GPU_PIXEL && (flags & GPU_F_CLASS_BITS) && k % 4u == 1u) {
      c[n++] = 0xd4880000u | VCC; c[n++] = V | 255u << 9; c[n++] = 0x1f8u;   // Test the class of the pixel position against a fixed mask.
      c[n++] = vop2(1, 1, 128, 1);
    }
    if (stage == GPU_COMPUTE) store(1); else { c[n++] = stage == GPU_PIXEL ? 0xf800180fu : 0xf80008cfu; c[n++] = 0x01010101u; }
    c[n++] = 0xbf810000u; if (n > 512u) abort();
    memcpy(g_big, c, n * 4u);
    gpuInit init[] = {{GPU_IN_USER, 0, 8, 8, 0}, {stage == GPU_PIXEL ? GPU_IN_POS : GPU_IN_LOCAL_ID, 1, 0, 1, 0}}; gpuProgram p; memset(&p, 0, sizeof p);
    p.stage = stage; p.code = g_big; p.words = n; p.flags = GPU_F_DX10_CLAMP | flags; p.float_mode = 0xc0; p.sgprs = 64; p.vgprs = 16; p.init = init; p.ninit = stage == GPU_MESH || stage == GPU_VERTEX ? 1u : 2u; p.user_words = 8;
    p.group[0] = stage == GPU_MESH ? 128 : 64; p.group[1] = p.group[2] = 1; if (stage == GPU_COMPUTE) p.lds_bytes = 512; if (stage == GPU_MESH) { p.mesh_vertices = p.mesh_primitives = 128; p.mesh_topology = 2; }
    if (stage == GPU_PIXEL) p.export_format[0] = 9;
    gpuOptions o = {.fast_math = 1, .native_bind = 1, .disable_hw_rt = 1, .tg64_mode = 2, .compact_attrs = stage != GPU_COMPUTE}; gpuResult r = {0};
    const gpuErr e = gpuCompile(&p, &o, &r); if (getenv("FORM_SAY")) printf("  %u: %d %s\n", k, (int)e, r.why);
    gpuFree(&r);
  }
  *wrote = g_wrote; return g_h;
}

static void addText(const char *t, size_t len) { add(t, len); }
static const struct { const char *name; gpuStage stage; uint32_t flags; } F[] = {   // name: the number in gfx_pso.c. The first row of a stage without a number is the usual form
  {"usual compute", GPU_COMPUTE, 0}, {"usual pixel", GPU_PIXEL, 0}, {"usual mesh", GPU_MESH, 0}, {"usual vertex", GPU_VERTEX, 0},
  {"PROVEN_VER", GPU_COMPUTE, GPU_F_PROVEN}, {"ROUNDS_VER", GPU_COMPUTE, GPU_F_ROUNDS}, {"F64_VER", GPU_COMPUTE, GPU_F_SOFT_F64}, {"FORMAT_TABLE_VER", GPU_COMPUTE, GPU_F_FORMAT_TABLE}, {"GROUP_LIST_VER", GPU_COMPUTE, GPU_F_GROUP_LIST},
  {"PROVEN_PIXEL_VER", GPU_PIXEL, GPU_F_PROVEN}, {"HALF_PAIRS_VER", GPU_PIXEL, GPU_F_PROVEN | GPU_F_HALF_PAIRS}, {"SHORT_VER", GPU_PIXEL, GPU_F_SHORT_PIXEL}, {"HELPERS_VER", GPU_PIXEL, GPU_F_HELPERS},
  {"CLASS_BITS_VER", GPU_PIXEL, GPU_F_PROVEN | GPU_F_CLASS_BITS},
  {"ALONE_VER", GPU_MESH, GPU_F_ALONE}, {"QUAD_VER", GPU_MESH, GPU_F_QUAD_MESH}, {"LEAN_VER", GPU_MESH, GPU_F_MESH_FORMAT}, {"WIDE_VER", GPU_VERTEX, GPU_F_CONSERVATIVE}, {"GRID_LAYERS_VER", GPU_VERTEX, GPU_F_CONSERVATIVE | GPU_F_GRID_LAYERS},
};
enum { NF = sizeof F / sizeof *F, PROGRAMS = 300 };
static long number(const char *src, const char *name) {   // "enum { ... NAME = 12u"
  char pat[64]; const int l = snprintf(pat, sizeof pat, " %s = ", name); const char *p = strstr(src, pat); return p ? strtol(p + l, NULL, 10) : -1;
}
static int scanClass(void) {
  static const struct { const char *name; GpuClassTests want; uint32_t code[6]; } cases[] = {
    {"VOP3 literal", {1, 1, 1}, {0xd488006au, V | 255u << 9, 0x1f8u, 0xbf810000u}},
    {"VOP3 cmpx inline", {1, 1, 1}, {0xd498007eu, V | 130u << 9, 0xbf810000u}},
    {"VOP3 register", {1, 0, 0}, {0xd488006au, V | (V + 1u) << 9, 0xbf810000u}},
    {"VOP3 modified mask", {1, 1, 0}, {0xd488026au, V | 130u << 9, 0xbf810000u}},
    {"SDWA cmpx inline", {1, 1, 1}, {0x7d3000f9u | 130u << 9, 0x86060000u, 0xbf810000u}},
    {"SDWA mask slice", {1, 1, 0}, {0x7d1000f9u | 130u << 9, 0x85060000u, 0xbf810000u}},
    {"VOPC moved literal", {1, 1, 1}, {0x7e0402ffu, 0x1f8u, 0x7d100500u, 0xbf810000u}},
    {"opcode in a literal", {0, 0, 0}, {0xbe8003ffu, 0xd488006au, 0xbf810000u}},
    {"after the end", {0, 0, 0}, {0xbf810000u, 0xd488006au, V | 130u << 9, 0xbf810000u}},
    {"branch to class test", {1, 1, 1}, {0xbf820001u, 0xbf810000u, 0xd488006au, V | 130u << 9, 0xbf810000u}},
    {"branch past the move", {1, 0, 0}, {0xbf820002u, 0x7e0402ffu, 0x1f8u, 0x7d100500u, 0xbf810000u}},
  };
  int bad = 0;
  for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
    const gpuProgram p = {.stage = GPU_PIXEL, .code = cases[i].code, .words = sizeof cases[i].code / sizeof *cases[i].code};
    GpuClassTests got;
    char why[160];
    if (gpuClassTests(&p, &got, why) == GPU_OK && got.tests == cases[i].want.tests &&
        got.constant == cases[i].want.constant && got.eligible == cases[i].want.eligible) continue;
    printf("class scan %s: %u tests, %u constant, %u eligible   WRONG %s\n", cases[i].name, got.tests, got.constant, got.eligible, why);
    bad++;
  }
  printf("class scan: %zu shaders, %d wrong\n", sizeof cases / sizeof *cases, bad);
  return bad != 0;
}
int main(int argc, char **argv) {
  if (argc == 2 && !strcmp(argv[1], "--class-scan")) return scanClass();
  setenv("XNATIVE_GPUC2", "1", 1); setenv("XNATIVE_MSC_CS", "1", 1); setenv("XNATIVE_MSC_MESH", "1", 1); setenv("XNATIVE_MSC_PS", "1", 1); setenv("XNATIVE_MSC_VS", "1", 1);
  const char *mode = argc > 3 ? argv[3] : ""; if (argc < 3) { printf("test_form_versions gfx_pso.c form_versions.txt [--write|--neg], or test_form_versions --class-scan\n"); return 2; }
  if (scanClass()) return 1;
  gpuc2DxilBlobTap = blob; unsigned wrote[NF]; uint64_t h[NF];
  if (!strcmp(mode, "--neg")) {
    unsigned w, seen = 0; const uint64_t was = form(GPU_MESH, GPU_F_ALONE, PROGRAMS, &w), again = form(GPU_MESH, GPU_F_ALONE, PROGRAMS, &w);
    for (int k = 1; k <= 8; k++) { v2AlonePlant = k; const int other = form(GPU_MESH, GPU_F_ALONE, PROGRAMS, &w) != was; seen += other; printf("test_form_versions --neg: ALONE_VER, fault %d in the proof: %s\n", k, other ? "the hash changed" : "NOT seen"); }
    v2AlonePlant = 0; if (was != again) printf("the same twice gave two hashes   WRONG\n");
    const uint64_t rows = form(GPU_PIXEL, GPU_F_PROVEN, PROGRAMS, &w); v2RowsPlant = 9; const int gone = form(GPU_PIXEL, GPU_F_PROVEN, PROGRAMS, &w) != rows; v2RowsPlant = 0;
    printf("test_form_versions --neg: PROVEN_PIXEL_VER, without the rule for rows read twice: %s\n", gone ? "the hash changed" : "NOT seen   WRONG");
    return !(was == again && seen >= 3 && gone);
  }
  FILE *f = fopen(argv[1], "r"); static char src[1u << 21]; if (!f) { printf("cannot read %s\n", argv[1]); return 2; }
  src[fread(src, 1, sizeof src - 1u, f)] = 0; fclose(f);
  struct { char name[32]; long ver; unsigned long long h; } old[64]; int nold = 0; char line[256];
  if ((f = fopen(argv[2], "r"))) { while (nold < 64 && fgets(line, sizeof line, f)) if (*line != '#' && sscanf(line, "%31[^\t]\t%ld\t%llx", old[nold].name, &old[nold].ver, &old[nold].h) == 3) nold++; fclose(f); }
  int bad = 0, usual = 0; long ver[NF];
  for (int i = 0; i < NF; i++) {
    h[i] = form(F[i].stage, F[i].flags, PROGRAMS, &wrote[i]); ver[i] = i < 4 ? 0 : number(src, F[i].name);
    int k = 0; while (k < nold && strcmp(old[k].name, F[i].name)) k++;
    int base = 0; for (int j = 0; j < 4; j++) if (F[j].stage == F[i].stage) base = j;
    const char *say = "as noted"; int wrong = 0;
    if (ver[i] < 0) { say = "no such number in gfx_pso.c"; wrong = 1; }
    else if (!wrote[i] || (i >= 4 && h[i] == h[base] && strcmp(F[i].name, "GROUP_LIST_VER"))) { say = "these programs do not touch the form: the test says nothing"; wrong = 1; }
    else if (!strcmp(F[i].name, "GROUP_LIST_VER") && h[i] == h[base]) say = "NOT COVERED: these programs take no list";
    else if (k == nold) say = "new";
    else if (i < 4) { if (old[k].h != h[i]) { usual |= 1 << base; say = "changed: the build id must change with it (same_output.txt)"; } }
    else if (old[k].h != h[i] && old[k].ver == ver[i] && !(usual >> base & 1)) { say = "OTHER OUTPUT, SAME NUMBER: raise it, or caches keep the old form"; wrong = 1; }
    else if (old[k].h != h[i] || old[k].ver != ver[i]) { say = "changed with its number: note it with --write"; wrong = strcmp(mode, "--write") != 0; }
    bad += wrong; printf("test_form_versions: %-17s %ld  %016llx  %u written  %s\n", F[i].name, ver[i], (unsigned long long)h[i], wrote[i], say);
  }
  if (!strcmp(mode, "--write") && !bad) {
    if (!(f = fopen(argv[2], "w"))) return 2;
    fprintf(f, "# test_form_versions: the number of a form in the cache key (src/gfx/gfx_pso.c), and a hash over what the translator writes for %u small programs. Written by make form_versions\n", (unsigned)PROGRAMS);
    for (int i = 0; i < NF; i++) fprintf(f, "%s\t%ld\t%016llx\n", F[i].name, ver[i], (unsigned long long)h[i]);
    fclose(f);
  }
  return bad != 0;
}
