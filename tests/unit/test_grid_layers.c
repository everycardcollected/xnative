// The text that spreads a widened vertex program's triangles over the layers of its pass (vertex.c gridLayersMember / gridLayersText, GPU_F_GRID_LAYERS;
// src/exec/xn_grid_layers.inc). CPU only: no Metal device; `xcrun metal` is the offline compiler.
// test_grid_layers [--blobs DIR] [--no-metal] [--fault N] [--keep DIR] (--keep: where the texts handed to Metal's compiler stay; else a new folder in /tmp)
// 1. Gate: without the flag a program's text has no layer; with it exactly two lines more (a member of Out, one statement), and without those the text is byte for byte the other
// one. A mesh program, a program that is not widened and one that names a layer itself get nothing.
// 2. Meaning: the statement is read from the text and worked out here for 13 triangles a volume (39 vertex numbers), 40 instances and 0, 2, 3, 8 and 16 layers, with the other bits
// of group_base[0] set: the three corners of a triangle get one layer; it is (triangle + instance) modulo the layers, so below them; 0 layers give layer 0; with 8 layers every
// instance uses all of them, and 8 instances in a row use each 13 times.
// 3. Both texts compile (xcrun metal with the options of compile/metal.c).
// 4. --blobs DIR: the gate and the compiler again for the game's own vertex programs of the light and fog volumes (<hash>.g.bin, the game's, not in the repository), through
// gpuMetalKey as the game translates them: with and without the slot table, with both generators (XNATIVE_GPUC2 0 and 1). Their statement must be the one worked out in 2.
// --fault N: a planted fault in the text before the checks; the test must then fail (exit 1): 1 the vertex's number instead of the triangle's, 2 no modulo, 3 the layer also
// without the flag, 4 the layers read from the wrong bits.
// Exit: 0 pass, 1 fail, 2 usage.
#include "gpuc.h"
#include "shader.h"
#include <ctype.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

extern void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt);

static int g_fail, g_checks, g_fault, g_metal = 1;
static char g_tmp[512];
static void check(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int ok, const char *fmt, ...) {
  g_checks++;
  if (ok) return;
  if (++g_fail > 12) return;
  va_list a;
  va_start(a, fmt);
  fprintf(stderr, "FAIL ");
  vfprintf(stderr, fmt, a);
  fprintf(stderr, "\n");
  va_end(a);
}
static unsigned count(const char *t, const char *s) {
  unsigned n = 0;
  for (const char *p = t; (p = strstr(p, s)); p += strlen(s)) n++;
  return n;
}
static char *replaced(const char *t, const char *from, const char *to) {   // the first place only; NULL: not there
  const char *at = strstr(t, from);
  if (!at) return NULL;
  char *o = malloc(strlen(t) + strlen(to) + 1);
  memcpy(o, t, (size_t)(at - t));
  strcpy(o + (at - t), to);
  strcat(o, at + strlen(from));
  return o;
}
static const char kMember[] = "uint grid_layer [[render_target_array_index]];\n", kStart[] = "{ const uint layers_ = ", kSet[] = "o.grid_layer = ";
// The text without the two lines of the layers; NULL: they are not there once each.
static char *without_layers(const char *t) {
  if (count(t, kMember) != 1 || count(t, kStart) != 1 || count(t, kSet) != 1 || count(t, "render_target_array_index") != 1 || count(t, "grid_layer") != 2) return NULL;
  char *a = replaced(t, kMember, "");
  const char *s = strstr(a, kStart), *e = s ? strchr(s, '\n') : NULL;
  if (!e || !strstr(s, kSet) || strstr(s, kSet) > e) { free(a); return NULL; }
  memmove((char *)s, e + 1, strlen(e + 1) + 1);
  return a;
}

// the statement, worked out: C's own order of ? :, &, !=, >>, +, / and % over 32-bit whole numbers
typedef struct { const char *p; uint32_t v, i, gb0, layers; int have_layers, skip, bad; } Ev;
static uint32_t ev_cond(Ev *e);
static void ev_ws(Ev *e) { while (*e->p == ' ') e->p++; }
static uint32_t ev_prim(Ev *e) {
  ev_ws(e);
  if (*e->p == '(') { e->p++; const uint32_t x = ev_cond(e); ev_ws(e); if (*e->p == ')') e->p++; else e->bad = 1; return x; }
  if (isdigit((unsigned char)*e->p)) { char *end; const unsigned long x = strtoul(e->p, &end, 0); e->p = end; if (*e->p == 'u') e->p++; return (uint32_t)x; }
  static const char *const name[] = {"env.group_base[0]", "layers_", "v", "i"};
  for (int k = 0; k < 4; k++) {
    const size_t n = strlen(name[k]);
    if (strncmp(e->p, name[k], n) || isalnum((unsigned char)e->p[n]) || e->p[n] == '_' || e->p[n] == '.' || e->p[n] == '[') continue;
    e->p += n;
    if (k == 1 && !e->have_layers) e->bad = 1;
    return k == 0 ? e->gb0 : k == 1 ? e->layers : k == 2 ? e->v : e->i;
  }
  e->bad = 1;
  return 0;
}
static uint32_t ev_mul(Ev *e) {
  uint32_t x = ev_prim(e);
  for (;;) {
    ev_ws(e);
    const char op = *e->p;
    if (op != '/' && op != '%') return x;
    e->p++;
    const uint32_t y = ev_prim(e);
    if (!y) { if (!e->skip) e->bad = 1; x = 0; } else x = op == '/' ? x / y : x % y;
  }
}
static uint32_t ev_add(Ev *e) { uint32_t x = ev_mul(e); for (;;) { ev_ws(e); if (*e->p != '+') return x; e->p++; x += ev_mul(e); } }
static uint32_t ev_shift(Ev *e) { uint32_t x = ev_add(e); for (;;) { ev_ws(e); if (e->p[0] != '>' || e->p[1] != '>') return x; e->p += 2; const uint32_t y = ev_add(e); x = y < 32u ? x >> y : 0u; } }
static uint32_t ev_ne(Ev *e) { uint32_t x = ev_shift(e); for (;;) { ev_ws(e); if (e->p[0] != '!' || e->p[1] != '=') return x; e->p += 2; x = x != ev_shift(e); } }
static uint32_t ev_and(Ev *e) { uint32_t x = ev_ne(e); for (;;) { ev_ws(e); if (e->p[0] != '&' || e->p[1] == '&') return x; e->p++; x &= ev_ne(e); } }
static uint32_t ev_cond(Ev *e) {
  const uint32_t c = ev_and(e);
  ev_ws(e);
  if (*e->p != '?') return c;
  e->p++;
  const int was = e->skip;
  e->skip = was || !c; const uint32_t a = ev_cond(e);
  ev_ws(e); if (*e->p == ':') e->p++; else e->bad = 1;
  e->skip = was || c; const uint32_t b = ev_cond(e);
  e->skip = was;
  return c ? a : b;
}
// The layer the text gives vertex v of instance i when group_base[0] is gb0. 0xffffffff: the statement could not be read.
static uint32_t layer_of(const char *text, uint32_t v, uint32_t i, uint32_t gb0) {
  const char *s = strstr(text, kStart), *t = s ? strstr(s, kSet) : NULL;
  if (!t) return UINT32_MAX;
  Ev e = {.p = s + sizeof kStart - 1, .v = v, .i = i, .gb0 = gb0};
  e.layers = ev_cond(&e); e.have_layers = 1;
  ev_ws(&e); if (*e.p != ';' || e.bad) return UINT32_MAX;
  e.p = t + sizeof kSet - 1;
  const uint32_t x = ev_cond(&e);
  ev_ws(&e);
  return *e.p != ';' || e.bad ? UINT32_MAX : x;
}
static void meaning(const char *text, const char *what) {
  static const uint32_t L[] = {0, 2, 3, 8, 16};
  unsigned wrong = 0, apart = 0, beyond = 0, unread = 0;
  for (unsigned l = 0; l < 5; l++) {
    const uint32_t gb0 = L[l] << 8 | 0x5a0000u | 16u | 8u | 4u | 1u;   // the other bits the draws set, and some nobody sets
    uint32_t used[16] = {0};
    for (uint32_t i = 0; i < 40; i++) {
      uint32_t own[16] = {0};
      for (uint32_t t = 0; t < 13; t++) {
        const uint32_t a = layer_of(text, 3 * t, i, gb0), b = layer_of(text, 3 * t + 1, i, gb0), c = layer_of(text, 3 * t + 2, i, gb0);
        if (a == UINT32_MAX || b == UINT32_MAX || c == UINT32_MAX) { unread++; continue; }
        apart += a != b || b != c;
        beyond += a >= (L[l] ? L[l] : 1u);
        wrong += a != (L[l] ? (t + i) % L[l] : 0u);
        if (a < 16) { own[a]++; if (i < 8) used[a]++; }
      }
      if (L[l] == 8) for (int k = 0; k < 8; k++) check(own[k] == 1 || own[k] == 2, "%s: 8 layers, instance %u: layer %d has %u of its 13 triangles", what, i, k, own[k]);
    }
    if (L[l] == 8) for (int k = 0; k < 8; k++) check(used[k] == 13, "%s: 8 layers, 8 instances: layer %d has %u triangles, not 13", what, k, used[k]);
  }
  check(!unread, "%s: the statement of the layers could not be read %u times", what, unread);
  check(!apart, "%s: %u triangles have corners in different layers", what, apart);
  check(!beyond, "%s: %u triangles name a layer the pass does not have", what, beyond);
  check(!wrong, "%s: %u triangles are not in layer (triangle + instance) modulo layers", what, wrong);
}

// metal
static int compiles(const char *msl, const char *tag) {
  if (!g_metal) return 1;
  char src[640], out[640], log[640], cmd[2400];
  snprintf(src, sizeof src, "%s/%s.metal", g_tmp, tag);
  snprintf(out, sizeof out, "%s/%s.air", g_tmp, tag);
  snprintf(log, sizeof log, "%s/%s.log", g_tmp, tag);
  FILE *f = fopen(src, "wb");
  if (!f) return 0;
  fwrite(msl, 1, strlen(msl), f);
  fclose(f);
  snprintf(cmd, sizeof cmd, "xcrun metal -x metal -std=metal4.0 -fbracket-depth=4096 -O2 -w -fmetal-math-mode=relaxed -c '%s' -o '%s' > '%s' 2>&1", src, out, log);
  const int rc = system(cmd);
  if (rc) fprintf(stderr, "  [metal] %s: rc=%d, log %s\n", tag, rc, log);
  return rc == 0;
}
static char *planted(char *with) {   // --fault 1, 2, 4: the same text with one thing wrong in the statement of the layers
  static const char *const from[] = {"", "(v / 3u + i)", " % layers_", "", "(env.group_base[0] >> 8u)"}, *const to[] = {"", "(v + i)", "", "", "(env.group_base[0] >> 4u)"};
  if (g_fault != 1 && g_fault != 2 && g_fault != 4) return with;
  char *o = replaced(with, from[g_fault], to[g_fault]);
  if (!o) { fprintf(stderr, "the planted fault %d finds nothing to change\n", g_fault); exit(2); }
  free(with);
  return o;
}

// 1 to 3: a small widened program, made with the generator's own functions as vertex.c and emit2.c call them
static char *small(uint32_t flags) {
  gpuProgram prog = {.stage = GPU_VERTEX, .flags = flags}; C c; memset(&c, 0, sizeof c); c.p = &prog; c.params = 1;
  Text t = {0};
  textAdd(&t, "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct gpuEnv { ulong user, window, views, samplers; uint nviews, nsamplers; ulong fault; uint addr_hi[2]; ulong scratch; uint dispatch[3], tag; uint group_base[3], pad1; };\n"
    "struct Vtx { float4 pos, val; };\nstruct Raw { float4 pos; uint4 p0; };\nstruct Out {\nfloat4 pos [[position, invariant]];\nfloat clip [[clip_distance]] [6];\n");
  gridLayersMember(&prog, &t);
  textAdd(&t, "float4 a0 [[user(a0)]];\n};\n"
    "static Raw g_run(constant gpuEnv &env, uint vertex_, uint instance_, uint fv_, uint fi_) { device const Vtx *u = (device const Vtx *)env.user; Raw r; r.pos = u[fv_].pos; r.p0 = as_type<uint4>(u[fv_].val); return r; }\n"
    "vertex Out vs(constant gpuEnv &env [[buffer(0)]], uint v_ [[vertex_id]], uint bv_ [[base_vertex]], uint i_ [[instance_id]], uint bi_ [[base_instance]]) {\nuint v = v_ - bv_, i = i_ - bi_;\nRaw r;\n");
  conservativeVertex(&c, &t, "", 0);
  textAdd(&t, "Out o;\no.pos = r.pos;\n"); conservativeOnceText(&prog, &t); gridLayersText(&prog, &t); conservativeClipText(&t, 0);
  textAdd(&t, "o.a0 = as_type<float4>(r.p0); return o; }\n"
    "struct In { float4 pos [[position]]; float4 a0 [[user(a0)]]; };\nfragment float4 fs(In i [[stage_in]]) { return float4(i.a0.x, i.pos.z, i.a0.z, 1.0f); }\n");
  return t.p;
}
static void small_program(void) {
  gpuProgram none = {.stage = GPU_VERTEX, .flags = GPU_F_CONSERVATIVE}, with = {.stage = GPU_VERTEX, .flags = GPU_F_CONSERVATIVE | GPU_F_GRID_LAYERS};
  gpuProgram mesh = {.stage = GPU_MESH, .flags = GPU_F_CONSERVATIVE | GPU_F_GRID_LAYERS}, plain = {.stage = GPU_VERTEX, .flags = GPU_F_GRID_LAYERS};
  gpuProgram own = {.stage = GPU_VERTEX, .flags = GPU_F_CONSERVATIVE | GPU_F_GRID_LAYERS, .clip_control = 1u << 18};
  check(!gridLayers(&none) && gridLayers(&with), "gridLayers: %d without the flag, %d with it", gridLayers(&none), gridLayers(&with));
  check(!gridLayers(&mesh) && !gridLayers(&plain) && !gridLayers(&own), "gridLayers: a mesh program %d, one that is not widened %d, one with a layer of its own %d", gridLayers(&mesh), gridLayers(&plain), gridLayers(&own));
  char *a = small(GPU_F_CONSERVATIVE), *b = planted(small(GPU_F_CONSERVATIVE | GPU_F_GRID_LAYERS));
  if (g_fault == 3) { free(a); a = strdup(b); }
  check(!strstr(a, "grid_layer") && !strstr(a, "render_target_array_index") && !strstr(a, "layers_"), "small program: the text without the flag names a layer");
  char *c = without_layers(b);
  check(c != NULL, "small program: the text with the flag has not exactly the two lines of the layers");
  check(c && !strcmp(a, c), "small program: the text with the flag differs from the other one by more than its two lines");
  meaning(b, "small program");
  check(compiles(a, "small_usual"), "small program: the text without the flag does not compile");
  check(compiles(b, "small_layers"), "small program: the text with the flag does not compile");
  free(a); free(b); free(c);
}

// 4: the game's programs
static uint8_t *slurp(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  const long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *b = sz > 0 ? malloc((size_t)sz) : NULL;
  if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
  fclose(f);
  *n = sz > 0 ? (size_t)sz : 0;
  return b;
}
static char *game_text(const gpuProgram *open, uint32_t flags, int bound, uint8_t key[32], char why[160]) {
  gpuProgram p = *open; p.flags |= flags;
  ShaderCompileOpts so; memset(&so, 0, sizeof so);
  so.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_ENV_RESOLVED | SHADER_OPT_COMPACT_ATTRS | (bound ? SHADER_OPT_NATIVE_BIND : 0u);
  gpuOptions go; shaderBuildGpuOptions(&so, &go);
  gpuResult r; char *text = NULL; size_t n = 0;
  const gpuErr e = gpuMetalKey(&p, &go, &r, key, NULL, &text, &n);
  snprintf(why, 160, "%s", e ? r.why : "");
  gpuFree(&r);
  return e ? NULL : text;
}
static unsigned game_programs(const char *dir) {
  static const char *const names[] = {"22ad00fbec72610f", "0e727ddfdbcfc164", "9314802c78764135", "6a04618bb8ec05d8", "ec10d7150c000b3b"};   // point, capsule, quad, spot lights; fog volumes
  unsigned found = 0;
  for (unsigned k = 0; k < 5; k++) {
    char path[1024]; size_t len = 0;
    snprintf(path, sizeof path, "%s/%s.g.bin", dir, names[k]);
    uint8_t *blob = slurp(path, &len);
    if (!blob) { fprintf(stderr, "  %s: not there\n", path); continue; }
    gpuProgram p; char why[160] = "";
    memset(&p, 0, sizeof p);
    if (gpuOpen(blob, len, &p, why) != GPU_OK) { check(0, "%s: %s", names[k], why); free(blob); continue; }
    check(p.stage == GPU_VERTEX, "%s is not a vertex program (stage %d)", names[k], (int)p.stage);
    found++;
    for (int way = 0; way < 4; way++) {
      const int bound = way & 1, v2 = way >> 1;
      setenv("XNATIVE_GPUC2", v2 ? "1" : "0", 1);
      char what[96]; snprintf(what, sizeof what, "%s%s%s", names[k], bound ? " with the slot table" : "", v2 ? ", generator 2" : ", generator 1");
      uint8_t ka[32], kb[32];
      char *a = game_text(&p, GPU_F_CONSERVATIVE, bound, ka, why);
      if (!a) { check(0, "%s: no text without the flag: %s", what, why); continue; }
      char *b = game_text(&p, GPU_F_CONSERVATIVE | GPU_F_GRID_LAYERS, bound, kb, why);
      if (!b) { check(0, "%s: no text with the flag: %s", what, why); free(a); continue; }
      b = planted(b);
      if (g_fault == 3) { free(a); a = strdup(b); }
      check(!strstr(a, "grid_layer") && !strstr(a, "layers_"), "%s: the text without the flag names a layer", what);
      check(memcmp(ka, kb, 32) != 0, "%s: both texts have the same key in the cache of compiled programs", what);
      char *c = without_layers(b);
      check(c != NULL, "%s: the text with the flag has not exactly the two lines of the layers", what);
      check(c && !strcmp(a, c), "%s: the text with the flag differs from the other one by more than its two lines", what);
      meaning(b, what);
      char tag[64]; snprintf(tag, sizeof tag, "%s_%d", names[k], way);
      check(compiles(b, tag), "%s: the text with the flag does not compile", what);
      free(a); free(b); free(c);
    }
    gpuClose(&p); free(blob);
  }
  return found;
}

int main(int argc, char **argv) {
  const char *blobs = NULL, *keep = NULL;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--blobs") && i + 1 < argc) blobs = argv[++i];
    else if (!strcmp(argv[i], "--keep") && i + 1 < argc) keep = argv[++i];
    else if (!strcmp(argv[i], "--no-metal")) g_metal = 0;
    else if (!strcmp(argv[i], "--fault") && i + 1 < argc) g_fault = atoi(argv[++i]);
    else { fprintf(stderr, "test_grid_layers [--blobs DIR] [--no-metal] [--fault 1..4] [--keep DIR]\n"); return 2; }
  }
  if (g_fault < 0 || g_fault > 4) { fprintf(stderr, "--fault 1..4\n"); return 2; }
  if (g_fault) g_metal = 0;   // a planted fault is found in the text itself
  if (keep) { snprintf(g_tmp, sizeof g_tmp, "%s", keep); mkdir(g_tmp, 0755); }   // the texts and the compiler's answers stay there
  else if (g_metal) { snprintf(g_tmp, sizeof g_tmp, "/tmp/test_grid_layers.XXXXXX"); if (!mkdtemp(g_tmp)) { perror("mkdtemp"); return 2; } }
  small_program();
  const unsigned found = blobs ? game_programs(blobs) : 0;
  printf("test_grid_layers: %d of %d checks failed%s; the game's programs: %u of 5%s; compiled by Metal: %s\n", g_fail, g_checks, g_fault ? " (planted fault: it must fail)" : "", found,
         blobs ? "" : " (no --blobs)", g_metal ? "yes" : "no");
  return g_fail != 0;
}
