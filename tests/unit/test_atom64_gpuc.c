// 64-bit (RG32) image atomics through the shader translator, CPU only. test_atom64_gpuc --corpus WORKLIST [--neg] [--dump DIR] [--hashes]; WORKLIST
// is an XNW1 list of the game's shaders, which are named by their index in it, translated as shader_gate.c does. Checks: every umax with two data
// dwords becomes one `t.atomic_max(c, ulong4((ulong(hi) << 32) | ulong(lo)))` on `texture2d<ulong, access::read_write>` with different values for hi
// and lo, and reflect.atomic64 = 1; 32-bit atomics of the same shader stay `texture2d<uint, ...>`. Item 2875 (glc=1, returns the old texel) is
// refused unless XNATIVE_ATOM64_GLC_APPROX=1, which reads and then does atomic_max. Shaders without 64-bit atomics keep their text, apart from the
// slot marks (l5_strip). With Apple's converter: 64-bit views are DX_BIND_UAV entries with atomic_u32 = 2 (DX_ATOM_U64), and the library calls
// air.atomic_max_explicit_texture_2d.u.v4i64 once per site (counted with air-objdump, or metal-objdump with --objdump PATH), none as a 32-bit op.
// --neg: wrong expectations must each fail; exits 1. --msc-corpus [--objdump PATH]: every pixel and compute shader with 64-bit sites through the
// converter, one line each (see run_msc_corpus). --hashes: status and MSL sha256 of each item. --item IDX[:cs] [--dump DIR]: one shader. --census:
// every shader's status, sites, reflect.atomic64 and MSL sha256; two censuses compared give the shaders whose text changed. Exit: 0 pass, 1 fail
// (--neg: every plant caught), 2 usage or I/O.
#include "gpu.h"
#include "shader.h"
#ifndef T1_HEAD_BASELINE
#include "backend/dxil_abi.h"
#endif
#ifdef MSL_BASELINE   // for a library without 64-bit atomics in the converter, as a baseline for --msc-corpus
#define DX_ATOM_U64 DX_ATOM_U64_LEGACY
#endif
#include <CommonCrypto/CommonDigest.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt);

// worklist (layout of XnWorkItemHdr, as tests/shaders/shader_gate.c)
typedef struct {
  const void *geometry_lib, *pixel_lib, *compute_lib;
  size_t geometry_bytes, pixel_bytes, compute_bytes;
  uint8_t key[32];
  uint32_t simd, group[3], mesh;
  uint32_t targets;
  uint32_t format[8], depth_format, samples;
  uint8_t blend[8][8], depth[8], stencil_front[4], stencil_back[4];
  uint32_t write_mask[8];
  uint32_t strip_cut;
} PipeDesc;
typedef struct {
  uint32_t magic, kind, um, sm, want_rect, has_vfetch_map;
  uint8_t vfetch_slot[32], vfetch_instanced[32];
  uint32_t vfetch_step[32];
  PipeDesc desc;
  uint32_t blob_len[3];
} ItemHdr;
_Static_assert(sizeof(ItemHdr) == 496, "XnWorkItemHdr size");
_Static_assert(__builtin_offsetof(ItemHdr, blob_len) == 480, "XnWorkItemHdr blob_len");

static uint8_t *g_corpus;
static size_t g_corpus_n;
static int g_fail, g_checks;

static void check(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int ok, const char *fmt, ...) {
  g_checks++;
  if (ok) return;
  g_fail++;
  va_list a;
  va_start(a, fmt);
  fprintf(stderr, "FAIL ");
  vfprintf(stderr, fmt, a);
  fprintf(stderr, "\n");
  va_end(a);
}

static uint8_t *slurp(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *b = sz > 0 ? malloc((size_t)sz) : NULL;
  if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
  fclose(f);
  *n = (size_t)sz;
  return b;
}

// Item idx of the worklist: its header and blob b (0 geometry, 1 pixel, 2 compute).
static int item(uint32_t idx, const ItemHdr **h, uint32_t b, const uint8_t **blob, size_t *len) {
  size_t off = 0;
  for (uint32_t i = 0;; i++) {
    if (off + sizeof(ItemHdr) > g_corpus_n) return 0;
    const ItemHdr *x = (const ItemHdr *)(g_corpus + off);
    if (x->magic != 0x31574E58u) return 0;
    size_t o = off + sizeof(ItemHdr), bo[3];
    for (int k = 0; k < 3; k++) { bo[k] = o; o += x->blob_len[k]; }
    if (o > g_corpus_n) return 0;
    if (i == idx) {
      *h = x;
      *blob = g_corpus + bo[b];
      *len = x->blob_len[b];
      return *len != 0;
    }
    off = o;
  }
}

static int dual_source_blend(const PipeDesc *e) {
  if (!e->targets || !e->blend[0][0]) return 0;
  static const uint32_t slots[4] = {1, 2, 4, 5};
  for (int k = 0; k < 4; k++) if (e->blend[0][slots[k]] >= 15 && e->blend[0][slots[k]] <= 18) return 1;
  return 0;
}
// The gate's pass-1 options of item h's PS (is_cs = 0) or CS.
static ShaderCompileOpts gate_opts(const ItemHdr *h, int is_cs) {
  ShaderCompileOpts o;
  memset(&o, 0, sizeof o);
  o.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_ENV_RESOLVED;
  if (!is_cs) {
    o.flags |= SHADER_OPT_COMPACT_ATTRS | (dual_source_blend(&h->desc) ? SHADER_OPT_DUAL_SOURCE_BLEND : 0u);
    o.target_uint_mask = h->um;
    o.target_sint_mask = h->sm;
  }
  return o;
}

typedef struct {
  int ok;              // translated
  char why[160];       // refusal
  char *msl;           // with the gate's defines prefix
  size_t n;
  char sha[65];
  gpuReflect r;
} Tr;

static void sha_hex(const void *p, size_t n, char out[65]) {
  uint8_t d[32];
  CC_SHA256(p, (CC_LONG)n, d);
  for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

// shader_gate.c translate_one_stage (attempt 0; PS / CS never carry RECT).
static Tr translate(uint32_t idx, int is_cs) {
  Tr t;
  memset(&t, 0, sizeof t);
  const ItemHdr *h;
  const uint8_t *b;
  size_t len;
  if (!item(idx, &h, is_cs ? 2u : 1u, &b, &len)) { snprintf(t.why, sizeof t.why, "no item %u blob", idx); return t; }
  gpuProgram p;
  memset(&p, 0, sizeof p);
  if (gpuOpen(b, len, &p, t.why) != GPU_OK) return t;
  if (p.stage != (is_cs ? GPU_COMPUTE : GPU_PIXEL)) { gpuClose(&p); snprintf(t.why, sizeof t.why, "stage %d", (int)p.stage); return t; }
  ShaderCompileOpts so = gate_opts(h, is_cs);
  gpuOptions go;
  shaderBuildGpuOptions(&so, &go);
  char *text = NULL;
  size_t n = 0;
  gpuErr e = gpuTranslateOpts(&p, &go, &text, &n, &t.r, t.why);
  gpuClose(&p);
  if (e != GPU_OK) { free(text); return t; }
  char def[128] = {0};
  if (go.fault_trap) strcat(def, "#define XN_FAULT_TRAP 1\n");
  if (go.fast_math) strcat(def, "#define XN_FAST_MATH 1\n");
  if (go.gpu_tripwires) strcat(def, "#define XN_GPU_TRIPWIRES 1\n");
  size_t dn = strlen(def);
  t.msl = malloc(dn + n + 1);
  if (!t.msl) { free(text); snprintf(t.why, sizeof t.why, "oom"); return t; }
  memcpy(t.msl, def, dn);
  memcpy(t.msl + dn, text, n + 1);
  free(text);
  t.n = dn + n;
  t.ok = 1;
  sha_hex(t.msl, t.n, t.sha);
  return t;
}

// The text without the slot marks of older shaders (images.metal g_mark_slot, with its comment, and its calls in g_mark_uav and g_mark_uav_u; the
// env.tag block of v2_mark_uav in emit2). *nparts: how many of the pieces were found (definition 1, calls 2, block 0 or 1). Returns a malloc'd
// string.
static char *l5_strip(const char *t, unsigned *nparts) {
  size_t n = strlen(t);
  char *o = malloc(n + 1);
  if (!o) return NULL;
  memcpy(o, t, n + 1);
  *nparts = 0;
  char *a = strstr(o, "// R86-24b (L5): the ticket's RB-1b slot row");
  char *b = a ? strstr(a, "inline void g_mark_uav(uint row") : NULL;
  if (a && b) { memmove(a, b, strlen(b) + 1); (*nparts)++; }
  static const char call[] = "    g_mark_slot(row, env);\n";
  for (char *q; (q = strstr(o, call));) { memmove(q, q + strlen(call), strlen(q + strlen(call)) + 1); (*nparts)++; }
  a = strstr(o, "    uint s1 = env.tag >> 25u;\n");
  b = a ? strstr(a, "\n  }\n}\n") : NULL;
  if (a && b) { memmove(a, b + 1, strlen(b + 1) + 1); (*nparts)++; }
  return o;
}

static unsigned count(const char *t, const char *s) {
  unsigned n = 0;
  if (!t) return 0;
  for (const char *q = t; (q = strstr(q, s)); q += strlen(s)) n++;
  return n;
}

// Every `.atomic_max(` / `.atomic_min(` call on a ulong texture: "t.atomic_max(C, ulong4((ulong(HI) << 32) | ulong(LO)));"
// Returns the number of well-formed sites; *bad counts malformed ones and same-value hi/lo pairs.
typedef struct { char hi[64], lo[64]; } Site;
static unsigned atom64_sites(const char *t, const char *op, Site *out, unsigned max, unsigned *bad) {
  unsigned n = 0;
  *bad = 0;
  char pat[32];
  snprintf(pat, sizeof pat, ".%s(", op);
  for (const char *q = t; q && (q = strstr(q, pat)); q += strlen(pat)) {
    const char *u = strstr(q, ", ulong4((ulong(");
    const char *eol = strchr(q, '\n');
    if (!u || (eol && u > eol)) continue;   // not a ulong site (a 32-bit `atomic_fetch_*` has no ".atomic_max(")
    u += strlen(", ulong4((ulong(");
    const char *he = strstr(u, ") << 32) | ulong(");
    if (!he || (eol && he > eol)) { (*bad)++; continue; }
    const char *l = he + strlen(") << 32) | ulong(");
    const char *le = strstr(l, ")));");
    if (!le || (eol && le > eol) || (size_t)(he - u) >= 64 || (size_t)(le - l) >= 64) { (*bad)++; continue; }
    Site s;
    memset(&s, 0, sizeof s);
    memcpy(s.hi, u, (size_t)(he - u));
    memcpy(s.lo, l, (size_t)(le - l));
    if (!strcmp(s.hi, s.lo)) { (*bad)++; continue; }
    if (out && n < max) out[n] = s;
    n++;
  }
  return n;
}

// The last `\n<var> = ...;` assignment before `at`, or NULL.
static const char *last_assign(const char *t, const char *at, const char *var, char *out, size_t cap) {
  char pat[80];
  snprintf(pat, sizeof pat, "\n%s = ", var);
  const char *best = NULL;
  for (const char *q = t; (q = strstr(q, pat)) && q < at; q++) best = q;
  if (!best) return NULL;
  best += 1;
  const char *e = strchr(best, '\n');
  size_t n = e ? (size_t)(e - best) : strlen(best);
  if (n >= cap) n = cap - 1;
  memcpy(out, best, n);
  out[n] = 0;
  return out;
}

// expectations
typedef struct {
  uint32_t idx;
  int is_cs;
  unsigned n64;          // dmask-3 umax sites (= ulong atomic_max calls)
  unsigned n_ulong_tex;  // `texture2d<ulong, access::read_write>` occurrences (gpuc2: 2 per site, the local and its
                         // cast; v1: 1, its cast spells COMMA)
  unsigned n_u32_tex;    // `texture2d<uint, access::read_write>` occurrences (the program's 32-bit atomics)
  int n_msc_u32;         // DX_ATOM_U32 UAV entries of the MSC ABI (-1: MSC refuses the stage for a reason unrelated
                         // to atom64: 3724 / 2265 numeric interpolation, 1061 cmpswap)
  const char *head_sha;  // controls: the expected sha256 of the text; else NULL
  const char *name;
} Want;

// From `test_atom64_gpuc --hashes`.
#define SHA_1622 "112641b4b88bbb1d729ec26a25700971d970b7a056111cd6bd2d27743225e850"
#define SHA_1061 "531d150fe5e1961099b0784dcaa4582b8dead422721dc97f8147711bb1d2f14c"
#define SHA_1341 "d2be339fea334d9ecc4ffe2bc5aec642d1b0af7c95050fc729830582f1904ee9"

static const Want kWant[] = {
  {2241, 0, 2, 4, 4, 2, NULL, "2241 PS 87-family (umin/1 umax/3 umax/3 or/1)"},
  {2581, 0, 1, 2, 4, 2, NULL, "2581 PS 18-family (umin/1 umax/3 or/1)"},
  {3724, 0, 2, 4, 4, -1, NULL, "3724 PS 87-family (missed by the design's RDNA scan; MSC: numeric interpolation)"},
  {2265, 0, 2, 4, 4, -1, NULL, "2265 PS 87-family (gpuc2, interp_f16; MSC: numeric interpolation)"},
  {707, 1, 1, 2, 0, 0, NULL, "707 CS (umax/3)"},
  {5318, 1, 1, 2, 0, 0, NULL, "5318 CS (umax/3)"},
  {1622, 0, 0, 0, 2, 2, SHA_1622, "1622 PS 233095ab-family control (umin/1 or/1)"},
  {1061, 1, 0, 0, 0, -1, SHA_1061, "1061 CS control (32-bit cmpswap/3 glc)"},
  {1341, 0, 0, 0, 10, 1, SHA_1341, "1341 PS control (10x umax/1)"},
};
enum { NW = sizeof kWant / sizeof kWant[0] };

// Plants (--neg): each makes one expectation wrong; the run must then fail.
enum { P_NONE = 0, P_SWAP_HILO, P_NO_FLAG, P_EXPECT_U32, P_CONTROL_SHA, P_2875_OK, P_LEGACY_ONLY, P_RG_PARITY,
       P_EXTRA_SITE, P_NO_V4I64, P_AIR_V4I32, P_N };
static int g_plant;

static void check_item(const Want *w, Tr *t) {
  check(t->ok, "%s: translated (%s)", w->name, t->why);
  if (!t->ok) return;
  Site s[8];
  unsigned bad = 0, nmax = atom64_sites(t->msl, "atomic_max", s, 8, &bad), bad2 = 0;
  unsigned nmin = atom64_sites(t->msl, "atomic_min", s + (nmax < 8 ? nmax : 8), 0, &bad2);
  unsigned want_n = w->n64 + (g_plant == P_EXTRA_SITE && w->n64 ? 1u : 0u);
  check(nmax == want_n && !bad && !nmin && !bad2, "%s: %u ulong atomic_max sites (want %u), %u malformed, %u atomic_min",
        w->name, nmax, want_n, bad + bad2, nmin);
  check(count(t->msl, "texture2d<ulong, access::read_write>") == w->n_ulong_tex, "%s: %u ulong RW textures (want %u)",
        w->name, count(t->msl, "texture2d<ulong, access::read_write>"), w->n_ulong_tex);
#ifndef T1_HEAD_BASELINE
  const unsigned want_flag = (w->n64 > 0) != (g_plant == P_NO_FLAG);
  check(t->r.atomic64 == want_flag, "%s: reflect.atomic64 %u (want %u)", w->name, t->r.atomic64, want_flag);
#endif
  if (w->n64) {
    // 32-bit atomics of the same program stay 32-bit (uint texture fetch ops), and no 64-bit op is 32-bit.
    const unsigned u32 = count(t->msl, "texture2d<uint, access::read_write>");
    const unsigned want_u32 = g_plant == P_EXPECT_U32 ? 0u : w->n_u32_tex;
    check(u32 == want_u32, "%s: %u 32-bit uint RW atomic textures (want %u)", w->name, u32, want_u32);
    check(!strstr(t->msl, "atomic_fetch_max("), "%s: no 32-bit fetch_max (a 64-bit site truncated)", w->name);
    // hi/lo provenance (2241): the planted swap looks for the depth in the low dword.
    if (w->idx == 2241u && nmax == 2u) {
      const char *at0 = strstr(t->msl, ".atomic_max("), *at1 = at0 ? strstr(at0 + 1, ".atomic_max(") : NULL;
      const char *hi0 = g_plant == P_SWAP_HILO ? s[0].lo : s[0].hi, *hi1 = g_plant == P_SWAP_HILO ? s[1].lo : s[1].hi;
      char a0[256], a1[256], want1[96];
      const int ok0 = at0 && last_assign(t->msl, at0, hi0, a0, sizeof a0) && strstr(a0, "as_type<uint>(pos_.z)");
      snprintf(want1, sizeof want1, "(_gF(%s))))", hi0);
      const int ok1 = at1 && last_assign(t->msl, at1, hi1, a1, sizeof a1) && strstr(a1, "g_mulleg(") && strstr(a1, want1);
      check(ok0, "%s: site 0 hi (%s) is SV_Position.z", w->name, hi0);
      check(ok1, "%s: site 1 hi (%s) is v_mul_legacy(v17, POS_Z)", w->name, hi1);
    }
  } else {
    const int want_same = g_plant != P_CONTROL_SHA;
    unsigned parts = 0;
    char *st = l5_strip(t->msl, &parts), ssha[65] = "";
    if (st) sha_hex(st, strlen(st), ssha);
    check(want_same == !strcmp(ssha, w->head_sha), "%s: MSL sha (L5 text stripped) %s, HEAD %s", w->name, ssha, w->head_sha);
    const unsigned want_parts = 3u + (strstr(t->msl, "v2_mark_uav(uint row") ? 1u : 0u);
    check(parts == want_parts, "%s: L5 slot-mark text pieces %u (want %u)", w->name, parts, want_parts);
    free(st);
  }
}

// 2875 (glc=1): refused by default; with the owner flag (child process) read-then-atomic_max.
static void check_2875(const char *self, const char *corpus) {
  Tr t = translate(2875u, 0);
  const int refused = !t.ok && strstr(t.why, "img atomic64 return");
  check(g_plant == P_2875_OK ? !refused : refused, "2875: refused by default (ok=%d why=%s)", t.ok, t.why);
  free(t.msl);
  pid_t pid = fork();
  if (pid == 0) {
    setenv("XNATIVE_ATOM64_GLC_APPROX", "1", 1);
    execl(self, self, "--corpus", corpus, "--glc-child", (char *)NULL);
    _exit(127);
  }
  int st = 0;
  while (pid > 0 && waitpid(pid, &st, 0) < 0) {}
  check(pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0, "2875: XNATIVE_ATOM64_GLC_APPROX=1 child (status %d)",
        WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}
static int glc_child(void) {
  Tr t = translate(2875u, 0);
  int ok = t.ok;
  if (!ok) fprintf(stderr, "FAIL 2875 approx: refused: %s\n", t.why);
  Site s[2];
  unsigned bad = 0;
  if (ok && (atom64_sites(t.msl, "atomic_max", s, 2, &bad) != 1u || bad)) { fprintf(stderr, "FAIL 2875 approx: site\n"); ok = 0; }
  if (ok && (!strstr(t.msl, ".read(") || !strstr(t.msl, " >> 32)") || !strstr(t.msl, "_iah"))) {
    fprintf(stderr, "FAIL 2875 approx: read-then-atomic_max with both old dwords\n");
    ok = 0;
  }
#ifndef T1_HEAD_BASELINE
  if (ok && t.r.atomic64 != 1u) { fprintf(stderr, "FAIL 2875 approx: reflect.atomic64\n"); ok = 0; }
#endif
  free(t.msl);
  return ok ? 0 : 1;
}

#ifndef T1_HEAD_BASELINE
// AIR of an MSC metallib
static const char *g_objdump;   // air-objdump / metal-objdump (CPU only); NULL: symbol presence only
static int has_bytes(const uint8_t *b, size_t n, const char *s) {
  const size_t k = strlen(s);
  for (size_t i = 0; b && i + k <= n; i++) if (!memcmp(b + i, s, k)) return 1;
  return 0;
}
typedef struct {
  int counted;                        // call sites from the disassembly (else -1 / presence only)
  unsigned max64, min64;              // call @air.atomic_{max,min}_explicit_texture_2d.u.v4i64
  unsigned f32[4];                    // call @air.atomic_fetch_{max,min,or,add}_explicit_texture_2d.u.v4i32
  int sym64;                          // the v4i64 max / min symbol is in the library at all
} Air;
static const char *const kF32[4] = {"max", "min", "or", "add"};
static Air air_of(const uint8_t *lib, size_t n) {
  Air a;
  memset(&a, 0, sizeof a);
  a.sym64 = has_bytes(lib, n, "atomic_max_explicit_texture_2d.u.v4i64") || has_bytes(lib, n, "atomic_min_explicit_texture_2d.u.v4i64");
  if (!g_objdump || !lib || !n) return a;
  char tmpl[] = "/tmp/xn_atom64_air_XXXXXX";
  const int fd = mkstemp(tmpl);
  if (fd < 0) return a;
  const int wrote = write(fd, lib, n) == (ssize_t)n;
  close(fd);
  char cmd[1400];
  snprintf(cmd, sizeof cmd, "'%s' -d '%s' 2>/dev/null", g_objdump, tmpl);
  FILE *f = wrote ? popen(cmd, "r") : NULL;
  if (f) {
    char line[4096];
    unsigned nl = 0;
    while (fgets(line, sizeof line, f)) {
      nl++;
      if (!strstr(line, "call ")) continue;
      if (strstr(line, "@air.atomic_max_explicit_texture_2d.u.v4i64(")) a.max64++;
      if (strstr(line, "@air.atomic_min_explicit_texture_2d.u.v4i64(")) a.min64++;
      for (int k = 0; k < 4; k++) {
        char pat[96];
        snprintf(pat, sizeof pat, "@air.atomic_fetch_%s_explicit_texture_2d.u.v4i32(", kF32[k]);
        if (strstr(line, pat)) a.f32[k]++;
      }
    }
    a.counted = pclose(f) == 0 && nl > 0;
  }
  unlink(tmpl);
  return a;
}
// The legacy MSL's 32-bit texture fetch ops (`.atomic_fetch_max(` ...): what MSC must reproduce as v4i32.
static unsigned msl_fetch32(const char *t, int k) {
  char pat[48];
  snprintf(pat, sizeof pat, ".atomic_fetch_%s(", kF32[k]);
  return count(t, pat);
}

// MSC ABI through gpuCompile (native bind; MSC 4.0.4 dylib; `metal` is a fake script, the cache a temp dir).
static void check_msc(const Want *w, const Tr *t) {
  const ItemHdr *h;
  const uint8_t *b;
  size_t len;
  if (!item(w->idx, &h, w->is_cs ? 2u : 1u, &b, &len)) { check(0, "%s: MSC item", w->name); return; }
  gpuProgram p;
  memset(&p, 0, sizeof p);
  char why[160];
  if (gpuOpen(b, len, &p, why) != GPU_OK) { check(0, "%s: MSC open %s", w->name, why); return; }
  ShaderCompileOpts so = gate_opts(h, w->is_cs);
  so.flags |= SHADER_OPT_NATIVE_BIND;
  gpuOptions go;
  shaderBuildGpuOptions(&so, &go);
  gpuResult r;
  memset(&r, 0, sizeof r);
  gpuErr e = gpuCompile(&p, &go, &r);
  gpuClose(&p);
  const DxilAbi *a = r.msc_abi;
  if (e != GPU_OK || !a || r.msc_abi_bytes != sizeof *a) {
    // An MSC refusal for some other reason (unsupported op elsewhere) leaves nothing to check; report it.
    printf("  [msc] %s: no MSC result (rc=%d): %s\n", w->name, (int)e, r.why);
    check(w->n_msc_u32 < 0, "%s: MSC result expected (LEGACY_ONLY path)", w->name);
    gpuFree(&r);
    return;
  }
  unsigned n2 = 0, n1 = 0;
  for (uint32_t i = 0; i < a->n_res_heap; i++) {
    if (a->res_heap[i].kind != DX_BIND_UAV) continue;
    if (a->res_heap[i].atomic_u32 == DX_ATOM_U64) n2++;
    else if (a->res_heap[i].atomic_u32 == DX_ATOM_U32) n1++;
  }
  const int legacy = (a->flags & DXIL_ABI_F_LEGACY_ONLY) != 0;
  // No stage is legacy-only: the 64-bit atomics are native DX_ATOM_U64 UAVs.
  const int want_legacy = g_plant == P_LEGACY_ONLY && w->n64 > 0;
  const Air air = air_of(r.lib, r.bytes);
  printf("  [msc] %s: res=%u u64=%u u32=%u flags=0x%x legacy_only=%d air%s: v4i64 max=%u min=%u sym=%d v4i32 max=%u min=%u or=%u add=%u\n",
         w->name, a->n_res_heap, n2, n1, a->flags, legacy, air.counted ? "" : "(presence only)", air.max64, air.min64,
         air.sym64, air.f32[0], air.f32[1], air.f32[2], air.f32[3]);
  check(legacy == want_legacy, "%s: DXIL_ABI_F_LEGACY_ONLY %d (want %d)", w->name, legacy, want_legacy);
  // One DX_ATOM_U64 entry per atom64 view (one view per site in these programs). The RG32 parity plant
  // (XN_ATOM_PAR_RG) expects those views as bindable 32-bit atomics instead.
  const unsigned want2 = g_plant == P_RG_PARITY ? 0u : w->n64;
  const unsigned want1 = (unsigned)w->n_msc_u32 + (g_plant == P_RG_PARITY ? w->n64 : 0u);
  check(n2 == want2, "%s: %u DX_ATOM_U64 UAV entries (want %u)", w->name, n2, want2);
  check(n1 == want1, "%s: %u DX_ATOM_U32 UAV entries (want %u)", w->name, n1, want1);
  // AIR: the 64-bit sites are v4i64 texture atomics (one call per ulong MSL site), never 32-bit fetch ops.
  const int want_sym = (w->n64 > 0) != (g_plant == P_NO_V4I64);
  check(air.sym64 == want_sym, "%s: v4i64 texture atomic symbol %d (want %d)", w->name, air.sym64, want_sym);
  if (air.counted && t && t->ok) {
    check(air.max64 == (g_plant == P_NO_V4I64 ? 0u : w->n64) && air.min64 == 0u,
          "%s: %u v4i64 atomic_max calls, %u atomic_min (want %u, 0)", w->name, air.max64, air.min64, w->n64);
    for (int k = 0; k < 4; k++) {
      const unsigned want32 = msl_fetch32(t->msl, k) + (g_plant == P_AIR_V4I32 && k == 0 ? w->n64 : 0u);
      check(air.f32[k] == want32, "%s: %u v4i32 atomic_fetch_%s calls (want %u = the MSL's 32-bit sites)", w->name,
            air.f32[k], kF32[k], want32);
    }
  } else if (g_plant == P_AIR_V4I32 && w->n64) {
    check(0, "%s: AIR not counted (planted v4i32 expectation)", w->name);
  }
  gpuFree(&r);
}
#endif

static int run(const char *self, const char *corpus, const char *dump, int hashes) {
  for (unsigned i = 0; i < NW; i++) {
    const Want *w = &kWant[i];
    Tr t = translate(w->idx, w->is_cs);
    if (hashes) printf("%u %s %s %s\n", w->idx, w->is_cs ? "CS" : "PS", t.ok ? t.sha : "REFUSED", t.ok ? "" : t.why);
    if (dump && t.ok) {
      char path[1024];
      snprintf(path, sizeof path, "%s/item%u_%s.metal", dump, w->idx, w->is_cs ? "cs" : "ps");
      FILE *f = fopen(path, "wb");
      if (f) { fwrite(t.msl, 1, t.n, f); fclose(f); }
    }
    if (!hashes) check_item(w, &t);
#ifndef T1_HEAD_BASELINE
    if (!hashes) check_msc(w, &t);
#endif
    free(t.msl);
  }
  if (hashes) {
    Tr t = translate(2875u, 0);
    printf("2875 PS %s %s\n", t.ok ? t.sha : "REFUSED", t.ok ? "" : t.why);
    free(t.msl);
    return 0;
  }
  check_2875(self, corpus);
  return g_fail ? 1 : 0;
}

// --census: every item's PS (kind 0/1) or CS (kind 2), deduplicated on (blob, gate options) like shader_gate pass 1.
// One line per unique stage: "<first item> <PS|CS> <blob sha256> <OK|REFUSED> <ulong sites> <reflect.atomic64>
// <msl sha256|why>", then a summary line. The ground truth for "which programs carry 64-bit image atomics".
static int run_census(void) {
  typedef struct { char key[96]; } K;
  K *seen = calloc(65536, sizeof *seen);
  if (!seen) return 2;
  unsigned nseen = 0, n_a64 = 0, sites = 0, n_ref = 0, items_a64 = 0;
  // Item headers in order (an item may have empty blobs).
  const ItemHdr **hs = calloc(16384, sizeof *hs);
  uint32_t nitems = 0;
  for (size_t off = 0; off + sizeof(ItemHdr) <= g_corpus_n && nitems < 16384;) {
    const ItemHdr *x = (const ItemHdr *)(g_corpus + off);
    if (x->magic != 0x31574E58u) break;
    hs[nitems++] = x;
    off += sizeof(ItemHdr) + (size_t)x->blob_len[0] + x->blob_len[1] + x->blob_len[2];
  }
  for (uint32_t idx = 0; idx < nitems; idx++) {
    const ItemHdr *h = hs[idx];
    const uint8_t *b;
    size_t len;
    const int is_cs = h->kind == 2u;
    if (!item(idx, &h, is_cs ? 2u : 1u, &b, &len)) continue;
    char bsha[65], key[96];
    sha_hex(b, len, bsha);
    ShaderCompileOpts so = gate_opts(h, is_cs);
    snprintf(key, sizeof key, "%.64s:%08x:%08x:%08x", bsha, so.flags, so.target_uint_mask, so.target_sint_mask);
    unsigned dup = 0;
    for (unsigned i = 0; i < nseen && !dup; i++) dup = !strcmp(seen[i].key, key);
    Tr t = translate(idx, is_cs);
    unsigned bad = 0, n = t.ok ? atom64_sites(t.msl, "atomic_max", NULL, 0, &bad) + atom64_sites(t.msl, "atomic_min", NULL, 0, &bad) : 0u;
    if (n || (!t.ok && strstr(t.why, "atomic64"))) items_a64++;
    if (!dup) {
      if (nseen < 65536) snprintf(seen[nseen++].key, sizeof seen[0].key, "%s", key);
      printf("%u %s %s %s %u %u %s\n", idx, is_cs ? "CS" : "PS", bsha, t.ok ? "OK" : "REFUSED", n,
#ifndef T1_HEAD_BASELINE
             t.r.atomic64,
#else
             0u,
#endif
             t.ok ? t.sha : t.why);
      if (n || (!t.ok && strstr(t.why, "atomic64"))) n_a64++;
      sites += n;
      if (!t.ok) n_ref++;
    }
    free(t.msl);
  }
  printf("# census: unique PS/CS stages %u, with 64-bit image atomics %u (items %u), ulong sites %u, refused %u\n",
         nseen, n_a64, items_a64, sites, n_ref);
  free(seen);
  free(hs);
  return 0;
}

#ifndef T1_HEAD_BASELINE
extern gpuErr gpuCompileMscOnly(const gpuProgram *p, const gpuOptions *o, gpuResult *r);
// --msc-corpus: every unique PS / CS stage whose MSL carries 64-bit image atomics (ulong sites, or an atomic64
// refusal) through gpuCompileMscOnly (gate pass-1 options + native bind; real MSC 4.0.4, validate on). One line per
// such stage:
//   <item> <PS|CS> <blob sha256> sites=<n> MSC u64=<n> u32=<n> legacy_only=<0|1> v4i64=<max>/<min> v4i32=<max>/<min>/<or>/<add> msl32=<...>
//   <item> <PS|CS> <blob sha256> sites=<n> REF <why>
// Checks : an MSC stage has sites U64 UAV entries at most (one per view), at least one, no LEGACY_ONLY,
// the v4i64 symbol, and with --objdump exactly `sites` v4i64 calls and the MSL's 32-bit fetch ops as v4i32 (no 64-bit
// site lowered to 32 bits). A refusal must not be atom64-shaped except the returning form ("img atomic64... ret=1").
//
// --metal: also compile each atom64 stage's legacy MSL (the gate's non-bound text: what the reason-12 fallback runs) with
// the real offline compiler (`xcrun metal`, CPU only; test_rb_ls_gpuc real_compile's options): every one must compile.
static int g_metal;
static int legacy_metal(const char *msl, size_t n, const char *dir, uint32_t idx, int is_cs) {
  char src[512], out[512], log[512], cmd[2048];
  snprintf(src, sizeof src, "%s/%u_%s.metal", dir, idx, is_cs ? "cs" : "ps");
  snprintf(out, sizeof out, "%s/%u_%s.air", dir, idx, is_cs ? "cs" : "ps");
  snprintf(log, sizeof log, "%s/%u_%s.log", dir, idx, is_cs ? "cs" : "ps");
  FILE *f = fopen(src, "wb");
  if (!f) return 0;
  fwrite(msl, 1, n, f);
  fclose(f);
  const char *opt = n >= 8u * 1024u * 1024u ? "-Oz" : n >= 1024u * 1024u ? "-Os" : "-O2";
  snprintf(cmd, sizeof cmd, "xcrun metal -x metal -std=metal4.0 -fbracket-depth=4096 %s -w -fmetal-math-mode=relaxed "
           "-c '%s' -o '%s' > '%s' 2>&1", opt, src, out, log);
  const int rc = system(cmd);
  if (rc != 0) fprintf(stderr, "  [metal] %u %s: rc=%d (log %s)\n", idx, is_cs ? "CS" : "PS", rc, log);
  else { unlink(src); unlink(out); unlink(log); }
  return rc == 0;
}
static int run_msc_corpus(void) {
  char mdir[] = "/tmp/xn_atom64_metal_XXXXXX";
  if (g_metal && !mkdtemp(mdir)) return 2;
  unsigned n_metal = 0, n_metal_ok = 0;
  typedef struct { char key[96]; } K;
  K *seen = calloc(65536, sizeof *seen);
  const ItemHdr **hs = calloc(16384, sizeof *hs);
  if (!seen || !hs) return 2;
  uint32_t nitems = 0;
  for (size_t off = 0; off + sizeof(ItemHdr) <= g_corpus_n && nitems < 16384;) {
    const ItemHdr *x = (const ItemHdr *)(g_corpus + off);
    if (x->magic != 0x31574E58u) break;
    hs[nitems++] = x;
    off += sizeof(ItemHdr) + (size_t)x->blob_len[0] + x->blob_len[1] + x->blob_len[2];
  }
  unsigned nseen = 0, n_a64 = 0, n_msc = 0, n_ref = 0, n_ref_ret = 0, n_ref_a64 = 0, n_bad = 0, sites_all = 0, sites_msc = 0;
  unsigned calls64 = 0, n_ps = 0, n_cs = 0, n_dyn = 0;
  for (uint32_t idx = 0; idx < nitems; idx++) {
    const ItemHdr *h = hs[idx];
    const uint8_t *b;
    size_t len;
    const int is_cs = h->kind == 2u;
    if (!item(idx, &h, is_cs ? 2u : 1u, &b, &len)) continue;
    char bsha[65], key[96];
    sha_hex(b, len, bsha);
    ShaderCompileOpts so = gate_opts(h, is_cs);
    snprintf(key, sizeof key, "%.64s:%08x:%08x:%08x", bsha, so.flags, so.target_uint_mask, so.target_sint_mask);
    unsigned dup = 0;
    for (unsigned i = 0; i < nseen && !dup; i++) dup = !strcmp(seen[i].key, key);
    if (dup) continue;
    if (nseen < 65536) snprintf(seen[nseen++].key, sizeof seen[0].key, "%s", key);
    Tr t = translate(idx, is_cs);
    unsigned bad = 0, bad2 = 0;
    const unsigned n = t.ok ? atom64_sites(t.msl, "atomic_max", NULL, 0, &bad) + atom64_sites(t.msl, "atomic_min", NULL, 0, &bad2) : 0u;
    if (!n && (t.ok || !strstr(t.why, "atomic64"))) { free(t.msl); continue; }
    n_a64++;
    if (g_metal && t.ok) {
      n_metal++;
      const int mok = legacy_metal(t.msl, t.n, mdir, idx, is_cs);
      n_metal_ok += mok;
      check(mok, "msc-corpus item %u %s: legacy atom64 MSL does not compile", idx, is_cs ? "CS" : "PS");
    }
    sites_all += n;
    if (is_cs) n_cs++; else n_ps++;
    gpuProgram p;
    memset(&p, 0, sizeof p);
    char why[160] = "";
    gpuResult r;
    memset(&r, 0, sizeof r);
    gpuErr e = GPU_REFUSED;
    if (gpuOpen(b, len, &p, why) == GPU_OK) {
      so.flags |= SHADER_OPT_NATIVE_BIND;
      gpuOptions go;
      shaderBuildGpuOptions(&so, &go);
      e = gpuCompileMscOnly(&p, &go, &r);
      gpuClose(&p);
    }
    const DxilAbi *a = r.msc_abi;
    if (e != GPU_OK || !a || r.msc_abi_bytes != sizeof *a) {
      const char *w = r.why[0] ? r.why : why[0] ? why : "msc refused";
      printf("%u %s %s sites=%u REF %s\n", idx, is_cs ? "CS" : "PS", bsha, n, w);
      n_ref++;
      if (strstr(w, "atomic64") || strstr(w, "atomicBinOp") || strstr(w, "i64")) {
        n_ref_a64++;
        if (strstr(w, "dynamic view")) n_dyn++;
        if (strstr(w, "ret=1")) n_ref_ret++;
#ifndef MSL_BASELINE
        else { n_bad++; check(0, "msc-corpus item %u %s: atom64-shaped MSC refusal: %s", idx, is_cs ? "CS" : "PS", w); }
#endif
      }
      gpuFree(&r);
      free(t.msl);
      continue;
    }
    n_msc++;
    sites_msc += n;
    unsigned u64 = 0, u32 = 0;
    for (uint32_t i = 0; i < a->n_res_heap; i++) {
      if (a->res_heap[i].kind != DX_BIND_UAV) continue;
      if (a->res_heap[i].atomic_u32 == DX_ATOM_U64) u64++;
      else if (a->res_heap[i].atomic_u32 == DX_ATOM_U32) u32++;
    }
    const int legacy = (a->flags & DXIL_ABI_F_LEGACY_ONLY) != 0;
    const Air air = air_of(r.lib, r.bytes);
    unsigned m32[4];
    for (int k = 0; k < 4; k++) m32[k] = t.ok ? msl_fetch32(t.msl, k) : 0u;
    printf("%u %s %s sites=%u MSC u64=%u u32=%u legacy_only=%d v4i64=%u/%u%s sym=%d v4i32=%u/%u/%u/%u msl32=%u/%u/%u/%u\n", idx,
           is_cs ? "CS" : "PS", bsha, n, u64, u32, legacy, air.max64, air.min64, air.counted ? "" : "(?)", air.sym64,
           air.f32[0], air.f32[1], air.f32[2], air.f32[3], m32[0], m32[1], m32[2], m32[3]);
    calls64 += air.max64 + air.min64;
#ifndef MSL_BASELINE
    int ok = t.ok && u64 >= 1u && u64 <= n && !legacy && air.sym64;
    if (air.counted) {
      ok = ok && air.max64 + air.min64 == n;
      for (int k = 0; k < 4; k++) ok = ok && air.f32[k] == m32[k];
    } else if (g_objdump) {
      ok = 0;
    }
    if (!ok) n_bad++;
    check(ok, "msc-corpus item %u %s: atom64 stage on MSC (sites %u u64 %u legacy %d v4i64 %u/%u counted %d)", idx,
          is_cs ? "CS" : "PS", n, u64, legacy, air.max64, air.min64, air.counted);
#endif
    gpuFree(&r);
    free(t.msl);
  }
  printf("# msc-corpus: unique PS/CS stages %u, atom64 stages %u (PS %u, CS %u; ulong sites %u); MSC %u (sites %u, v4i64 "
         "calls %u%s); refused %u (atom64-shaped %u: returning %u, dynamic view %u); bad %u\n",
         nseen, n_a64, n_ps, n_cs, sites_all, n_msc, sites_msc, calls64, g_objdump ? "" : " not counted", n_ref, n_ref_a64,
         n_ref_ret, n_dyn, n_bad);
  if (g_metal) printf("# msc-corpus: legacy atom64 MSL through xcrun metal: %u / %u compiled\n", n_metal_ok, n_metal);
  free(seen);
  free(hs);
  return g_fail ? 1 : 0;
}
#endif

int main(int argc, char **argv) {
  const char *corpus = NULL, *dump = NULL, *one = NULL;
  int neg = 0, hashes = 0, child = 0, census = 0, msc_corpus = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--corpus") && i + 1 < argc) corpus = argv[++i];
    else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
    else if (!strcmp(argv[i], "--neg")) neg = 1;
    else if (!strcmp(argv[i], "--hashes")) hashes = 1;
    else if (!strcmp(argv[i], "--glc-child")) child = 1;
    else if (!strcmp(argv[i], "--item") && i + 1 < argc) one = argv[++i];
    else if (!strcmp(argv[i], "--census")) census = 1;
    else if (!strcmp(argv[i], "--msc-corpus")) msc_corpus = 1;
#ifndef T1_HEAD_BASELINE
    else if (!strcmp(argv[i], "--metal")) g_metal = 1;
    else if (!strcmp(argv[i], "--objdump") && i + 1 < argc) g_objdump = argv[++i];
#endif
    else { fprintf(stderr, "usage: %s --corpus WORKLIST [--neg] [--dump DIR] [--hashes]\n", argv[0]); return 2; }
  }
  if (!corpus) { fprintf(stderr, "usage: %s --corpus WORKLIST [--neg] [--dump DIR] [--hashes]\n", argv[0]); return 2; }
  g_corpus = slurp(corpus, &g_corpus_n);
  if (!g_corpus) { fprintf(stderr, "test_atom64_gpuc: cannot read %s\n", corpus); return 2; }
  // The game runs gpuc2; otherwise the gate's options come from the environment.
  setenv("XNATIVE_GPUC2", "1", 1);
  if (child) return glc_child();
  if (census) return run_census();
  if (one) {   // --item IDX[:cs] [--dump DIR]
    const uint32_t idx = (uint32_t)strtoul(one, NULL, 10);
    const int is_cs = strstr(one, ":cs") != NULL;
    Tr t = translate(idx, is_cs);
    printf("%u %s %s %s\n", idx, is_cs ? "CS" : "PS", t.ok ? t.sha : "REFUSED", t.ok ? "" : t.why);
    if (dump && t.ok) {
      char path[1024];
      snprintf(path, sizeof path, "%s/item%u_%s.metal", dump, idx, is_cs ? "cs" : "ps");
      FILE *f = fopen(path, "wb");
      if (f) { fwrite(t.msl, 1, t.n, f); fclose(f); }
    }
    free(t.msl);
    return t.ok ? 0 : 1;
  }
  unsetenv("XNATIVE_ATOM64_GLC_APPROX");
  // gpuCompile: MSC on for PS / CS, a fake `metal`, and a private cache so nothing lands in caches/xnative.
  char cdir[] = "/tmp/xn_atom64_gpuc_XXXXXX";
  if (!mkdtemp(cdir)) { fprintf(stderr, "test_atom64_gpuc: mkdtemp\n"); return 2; }
  char script[256];
  snprintf(script, sizeof script, "%s/fake_metal.sh", cdir);
  FILE *sf = fopen(script, "wb");
  if (!sf) return 2;
  fprintf(sf, "#!/bin/sh\nif [ \"$1\" = \"--version\" ]; then echo 'Apple metal version 0 (fake)'; exit 0; fi\n"
              "out=''\nwhile [ $# -gt 0 ]; do if [ \"$1\" = \"-o\" ]; then out=\"$2\"; shift 2; else shift; fi; done\n"
              "printf 'MTLBFAKE' > \"$out\"\nexit 0\n");
  fclose(sf);
  chmod(script, 0755);
  setenv("XNATIVE_CACHE_DIR", cdir, 1);
  setenv("GPU_METAL", script, 1);
  setenv("XNATIVE_MSC_PS", "1", 1);
  setenv("XNATIVE_MSC_CS", "1", 1);
#ifndef T1_HEAD_BASELINE
  if (msc_corpus) {
    const int rc = run_msc_corpus();
    printf("test_atom64_gpuc --msc-corpus: %s (%d checks, %d failed)\n", rc ? "FAIL" : "ok", g_checks, g_fail);
    return rc;
  }
#else
  (void)msc_corpus;
#endif
  if (hashes || !neg) {
    int rc = run(argv[0], corpus, dump, hashes);
    if (!hashes) printf("test_atom64_gpuc: %s (%d checks, %d failed)\n", rc ? "FAIL" : "ok", g_checks, g_fail);
    return rc;
  }
  unsigned caught = 0;
  for (g_plant = 1; g_plant < P_N; g_plant++) {
    g_fail = 0;
    g_checks = 0;
    freopen("/dev/null", "w", stderr);
    (void)run(argv[0], corpus, NULL, 0);
    if (g_fail) caught++;
    else printf("  plant %d NOT caught\n", g_plant);
  }
  printf("atom64_gpuc --neg: %s %u/%u wrong expectations failed\n", caught == P_N - 1u ? "ALL" : "ONLY", caught,
         (unsigned)(P_N - 1));
  return caught == P_N - 1u ? 1 : 0;
}
