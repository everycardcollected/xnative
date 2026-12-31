// The marks for written pages and the static table of written views, over a worklist of the game's shaders. CPU only: `xcrun metal` is the offline
// compiler. test_rb_ls_gpuc --corpus WORKLIST [--neg] [--real N] [--limit N] [--dump DIR] Every unique PS / CS stage of the XNW1 worklist (by blob
// and options, as shader_gate's pass 1), with XNATIVE_GPUC2=1 as in play, is translated three ways: (A) not bound (gpuMetalKey): reflect.rb_slot_mark
// = 1 and img_wr_static = 0, as such a stage never has a slot table; every image write or atomic in the program's body (v1 g_store* / inline
// read_write atomics; v2 v2_st* / .write( / t.atomic_*) has a mark call (g_mark_uav* / v2_mark_uav) on its line or in the 12 lines before it; and the
// mark helpers contain the write of the slot (images.metal g_mark_slot and its 2 calls; emit2 v2_mark_uav's `env.tag >> 25u` block). (B) bound
// (gpuMetalKey + SHADER_OPT_NATIVE_BIND, MSC off): rb_slot_mark = 1; the same check of the writes; and img_wr_static = 1 only when (i) the slot table
// was attached whole, (ii) every mark call's row is a static slot (ns_[N].generation, or a _vrN defined from it: dynamic views index VIEWS[]), and
// (iii) each such N is a VIEW slot with BIND_F_WRITE. v1 output (no v2_mark_uav helper) must have img_wr_static = 0. (C) MSC (gpuCompile, native
// bind, XNATIVE_MSC_PS/CS=1, fake `metal`): with an ABI, rb_slot_mark = 0, and img_wr_static = 1 only when every VIEW|WRITE slot of the table has a
// DX_BIND_UAV entry with that bp_slot. --real N: the first N stages with image writes of each kind (v1, v2 not bound, v2 bound, 64-bit atomic) must
// compile cleanly with `xcrun metal` and the options of compile/metal.c. --neg: planted wrong expectations must each fail; prints "rb_ls_gpuc --neg:
// all n/n wrong expectations failed" and exits 1. Exit: 0 pass, 1 fail (--neg: 1 when every plant was caught), 2 usage / IO.
#include "gpu.h"
#include "shader.h"
#include "backend/dxil_abi.h"
#include "v2/access2.h"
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

static uint8_t *g_corpus;
static size_t g_corpus_n;
static int g_fail, g_checks, g_quiet;

enum { P_NONE, P_IMG_ON_DYNAMIC, P_DROP_UAV, P_STRIP_SLOT, P_DROP_MARK, P_SLOT_ON_MSC, P_N };
static int g_plant;

static void check(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int ok, const char *fmt, ...) {
  g_checks++;
  if (ok) return;
  g_fail++;
  if (g_quiet && g_fail > 8) return;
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

static int dual_source_blend(const PipeDesc *e) {
  if (!e->targets || !e->blend[0][0]) return 0;
  static const uint32_t slots[4] = {1, 2, 4, 5};
  for (int k = 0; k < 4; k++) if (e->blend[0][slots[k]] >= 15 && e->blend[0][slots[k]] <= 18) return 1;
  return 0;
}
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
static void sha_hex(const void *p, size_t n, char out[65]) {
  uint8_t d[32];
  CC_SHA256(p, (CC_LONG)n, d);
  for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

// MSL text scans
static unsigned count(const char *t, const char *s) {
  unsigned n = 0;
  for (const char *p = t; (p = strstr(p, s)); p += strlen(s)) n++;
  return n;
}
static const char *body_of(const char *t) {   // the entry point and everything after it
  const char *b = strstr(t, "[[kernel");
  const char *f = strstr(t, "[[fragment");
  if (!b || (f && f < b)) b = f;
  return b;
}
static int is_write_line(const char *l, size_t n) {
  static const char *const pat[] = {"g_store1", "g_store2", "g_store3", "g_storec", "v2_st1", "v2_st2", "v2_st3",
                                    ".write(", "t.atomic_", "atomic_compare_exchange_weak(uint", "atomic_fetch_"};
  char buf[4096];
  size_t m = n < sizeof buf - 1 ? n : sizeof buf - 1;
  memcpy(buf, l, m);
  buf[m] = 0;
  for (size_t i = 0; i < sizeof pat / sizeof *pat; i++) {
    const char *p = strstr(buf, pat[i]);
    if (!p) continue;
    if (!strcmp(pat[i], "atomic_fetch_") && !strstr(buf, "t.atomic_fetch_")) continue;  // device-buffer atomics
    if (!strcmp(pat[i], "atomic_compare_exchange_weak(uint") && !strstr(buf, "t.atomic_")) continue;
    return 1;
  }
  return 0;
}
static int has_mark(const char *l, size_t n) {
  for (const char *p = l; p + 10 <= l + n; p++)
    if (!strncmp(p, "g_mark_uav", 10) || (p + 11 <= l + n && !strncmp(p, "v2_mark_uav", 11))) return 1;
  return 0;
}
// Body write sites without a mark on the line or in the 12 lines before it. *sites: write sites seen.
static unsigned unmarked_sites(const char *t, unsigned *sites, char *first, size_t cap) {
  const char *b = body_of(t);
  *sites = 0;
  if (!b) return 0;
  enum { W = 13 };
  const char *ls[W];
  size_t ln[W];
  unsigned nl = 0, bad = 0;
  for (const char *p = b; *p;) {
    const char *e = strchr(p, '\n');
    size_t n = e ? (size_t)(e - p) : strlen(p);
    ls[nl % W] = p;
    ln[nl % W] = n;
    nl++;
    if (is_write_line(p, n)) {
      (*sites)++;
      int ok = 0;
      for (unsigned k = 0; k < W && k < nl && !ok; k++) ok = has_mark(ls[(nl - 1 - k) % W], ln[(nl - 1 - k) % W]);
      if (!ok) {
        if (!bad && first) snprintf(first, cap, "%.*s", (int)(n < 160 ? n : 160), p);
        bad++;
      }
    }
    if (!e) break;
    p = e + 1;
  }
  return bad;
}
// The slot write carried by the mark helpers this text defines (0 if a helper misses it).
static int helpers_mark_slot(const char *t, int *v1, int *v2) {
  *v1 = strstr(t, "inline void g_mark_uav(uint row") != NULL;
  *v2 = strstr(t, "v2_mark_uav(uint row") != NULL;
  if (*v1) {
    const char *d = strstr(t, "inline void g_mark_slot(uint row, constant gpuEnv &env)");
    if (!d || !strstr(d, "env.tag >> 25u") || !strstr(d, "* 32768ul") || count(t, "    g_mark_slot(row, env);\n") != 2u)
      return 0;
  }
  if (*v2) {
    const char *d = strstr(t, "v2_mark_uav(uint row");
    const char *e = d ? strstr(d, "#define") : NULL;
    const char *s = d ? strstr(d, "    uint s1 = env.tag >> 25u;\n") : NULL;
    if (!s || (e && s > e) || !strstr(s, "* 32768ul")) return 0;
  }
  return 1;
}
// Plants that edit the text.
static void plant_text(char *t) {
  if (g_plant == P_STRIP_SLOT) {
    char *s = strstr(t, "env.tag >> 25u");
    if (s) memcpy(s, "env.tag >> 26u", 14);
  } else if (g_plant == P_DROP_MARK) {
    char *b = (char *)body_of(t);
    char *m = b ? strstr(b, "_mark_uav") : NULL;
    if (m) memcpy(m, "_mork_uav", 9);
  }
}

// (B) static mark rows: every mark call in the bound body names ns_[N] (directly or through a _vrN = ns_[N]...).
// Fills slots[] (up to max) with the N's; returns 0 if some mark row is not a static slot.
static int bound_marks_static(const char *t, uint32_t *slots, unsigned max, unsigned *nslots) {
  const char *b = body_of(t);
  *nslots = 0;
  if (!b) return 1;
  for (const char *p = b; (p = strstr(p, "v2_mark_uav(")); p += 12) {
    const char *a = p + 12;
    unsigned n;
    if (sscanf(a, "ns_[%u]", &n) == 1) {
      if (*nslots < max) slots[(*nslots)++] = n;
      continue;
    }
    unsigned vr;
    if (sscanf(a, "_vr%u", &vr) != 1) return 0;
    char def[48];
    snprintf(def, sizeof def, "const uint _vr%u = ", vr);
    const char *d = NULL;   // the last definition before the call
    for (const char *q = b; (q = strstr(q, def)) && q < p; q += strlen(def)) d = q;
    if (!d || sscanf(d + strlen(def), "ns_[%u].generation", &n) != 1) return 0;
    if (*nslots < max) slots[(*nslots)++] = n;
  }
  return 1;
}

// metal
static char g_tmp[64];
static int real_compile(const char *msl, size_t n, const char *tag) {
  char src[160], out[160], log[160], cmd[1024];
  snprintf(src, sizeof src, "%s/%s.metal", g_tmp, tag);
  snprintf(out, sizeof out, "%s/%s.air", g_tmp, tag);
  snprintf(log, sizeof log, "%s/%s.log", g_tmp, tag);
  FILE *f = fopen(src, "wb");
  if (!f) return 0;
  fwrite(msl, 1, n, f);
  fclose(f);
  // compile/metal.c metal_options (fast_math: the gate's options); -c: AIR is enough to prove the MSL compiles.
  const char *opt = n >= 8u * 1024u * 1024u ? "-Oz" : n >= 1024u * 1024u ? "-Os" : "-O2";
  snprintf(cmd, sizeof cmd, "xcrun metal -x metal -std=metal4.0 -fbracket-depth=4096 %s -w -fmetal-math-mode=relaxed "
           "-c %s -o %s > %s 2>&1", opt, src, out, log);
  int rc = system(cmd);
  if (rc != 0) {
    fprintf(stderr, "  [metal] %s: rc=%d (log %s)\n", tag, rc, log);
    return 0;
  }
  return 1;
}

// per-stage
typedef struct {
  unsigned bound_w, bound_w_img, stages, refused, writers, v1_writers, v2_writers, bound, bound_img, bound_v1, msc, msc_img, msc_writes,
      msc_img_writes, msc_global, msc_global_img, sites, real_ok, real_n;
} Stats;
static Stats S;
static int g_real_left[4];

static gpuErr legacy(const gpuProgram *p, const ItemHdr *h, int is_cs, int bound, gpuResult *r, char **text, size_t *n) {
  ShaderCompileOpts so = gate_opts(h, is_cs);
  if (bound) so.flags |= SHADER_OPT_NATIVE_BIND;
  gpuOptions go;
  shaderBuildGpuOptions(&so, &go);
  uint8_t key[32];
  return gpuMetalKey(p, &go, r, key, NULL, text, n);
}

static void check_text(const char *name, const char *form, char *t, unsigned *sites_out) {
  plant_text(t);
  int v1, v2;
  check(helpers_mark_slot(t, &v1, &v2), "%s %s: mark helper without the RB-1b slot write", name, form);
  unsigned sites;
  char first[200] = {0};
  unsigned bad = unmarked_sites(t, &sites, first, sizeof first);
  check(bad == 0, "%s %s: %u of %u image write sites without a mark: %s", name, form, bad, sites, first);
  *sites_out = sites;
}

static void one_stage(uint32_t idx, const ItemHdr *h, const uint8_t *b, size_t len, int is_cs, const char *dump) {
  char name[48];
  snprintf(name, sizeof name, "%u:%s", idx, is_cs ? "cs" : "ps");
  gpuProgram p;
  memset(&p, 0, sizeof p);
  char why[160];
  if (gpuOpen(b, len, &p, why) != GPU_OK) { S.refused++; return; }
  S.stages++;
  // (A) not bound.
  gpuResult r;
  char *t = NULL;
  size_t n = 0;
  if (legacy(&p, h, is_cs, 0, &r, &t, &n) != GPU_OK) {
    S.refused++;
    gpuFree(&r);
    gpuClose(&p);
    return;
  }
  check(r.reflect.rb_slot_mark == 1u, "%s legacy: rb_slot_mark %u", name, r.reflect.rb_slot_mark);
  check(r.reflect.img_wr_static == 0u && r.nbind_slots == 0u, "%s legacy: img_wr_static %u without a slot table",
        name, r.reflect.img_wr_static);
  unsigned sites = 0;
  check_text(name, "legacy", t, &sites);
  int v1 = strstr(t, "inline void g_mark_uav(uint row") != NULL && !strstr(t, "v2_mark_uav(uint row");
  if (sites) {
    S.writers++;
    S.sites += sites;
    if (v1) S.v1_writers++;
    else S.v2_writers++;
    const int kind = strstr(t, "texture2d<ulong") ? 3 : v1 ? 0 : 1;
    if (g_real_left[kind] > 0 && !g_plant) {
      g_real_left[kind]--;
      char tag[64];
      snprintf(tag, sizeof tag, "%s_%s", name, kind == 3 ? "a64" : v1 ? "v1" : "v2");
      for (char *c = tag; *c; c++) if (*c == ':') *c = '_';
      S.real_n++;
      int ok = real_compile(t, n, tag);
      S.real_ok += ok;
      check(ok, "%s legacy: xcrun metal failed", name);
    }
    if (dump) {
      char path[1024];
      snprintf(path, sizeof path, "%s/%u_%s.metal", dump, idx, is_cs ? "cs" : "ps");
      FILE *f = fopen(path, "wb");
      if (f) { fwrite(t, 1, n, f); fclose(f); }
    }
  }
  free(t);
  gpuFree(&r);
  // (B) bound (MSC off).
  unsetenv("XNATIVE_MSC_PS");
  unsetenv("XNATIVE_MSC_CS");
  t = NULL;
  if (legacy(&p, h, is_cs, 1, &r, &t, &n) == GPU_OK) {
    S.bound++;
    check(r.reflect.rb_slot_mark == 1u, "%s bound: rb_slot_mark %u", name, r.reflect.rb_slot_mark);
    unsigned bsites = 0;
    check_text(name, "bound", t, &bsites);
    // gpuc1 output (v2 refused: metalSource retranslates non-bound, no slot table) has no v2_mark_uav helper; a v2
    // program without image writes has none either, and its img_wr_static = 1 is the vacuous proof.
    const int is_v1 = bsites && !strstr(t, "v2_mark_uav(uint row");
    if (is_v1) S.bound_v1++;
    if (bsites && !is_v1 && g_real_left[2] > 0 && !g_plant) {
      g_real_left[2]--;
      char tag[64];
      snprintf(tag, sizeof tag, "%u_%s_v2bound", idx, is_cs ? "cs" : "ps");
      S.real_n++;
      int ok = real_compile(t, n, tag);
      S.real_ok += ok;
      check(ok, "%s bound: xcrun metal failed", name);
    }
    uint32_t ms[512];
    unsigned nms = 0;
    const int marks_static = !is_v1 && bound_marks_static(t, ms, 512, &nms) && nms <= 512u;
    int slots_write = 1;
    const BindSlotDesc *sl = (const BindSlotDesc *)r.bind_slots;
    for (unsigned i = 0; i < nms && slots_write; i++)
      slots_write = sl && ms[i] < r.nbind_slots && sl[ms[i]].opcode_class == BIND_OP_VIEW && (sl[ms[i]].flags & BIND_F_WRITE);
    int img = (int)r.reflect.img_wr_static;
    if (g_plant == P_IMG_ON_DYNAMIC && !marks_static && bsites) img = 1;
    if (bsites) S.bound_w++, S.bound_w_img += img ? 1u : 0u;
    if (img) {
      S.bound_img++;
      check(!is_v1, "%s bound: img_wr_static on gpuc v1 output", name);
      check(marks_static, "%s bound: img_wr_static with a dynamic (VIEWS[]) mark row", name);
      check(slots_write, "%s bound: img_wr_static with a mark row that is not a VIEW|WRITE slot", name);
      check(r.nbind_slots == 0u || r.bind_slots, "%s bound: img_wr_static without the slot table", name);
    }
    if (!bsites) check(!img || r.nbind_slots == 0u || r.bind_slots, "%s bound: img_wr_static, table missing", name);
  }
  free(t);
  gpuFree(&r);
  // (C) MSC.
  setenv("XNATIVE_MSC_PS", "1", 1);
  setenv("XNATIVE_MSC_CS", "1", 1);
  {
    ShaderCompileOpts so = gate_opts(h, is_cs);
    so.flags |= SHADER_OPT_NATIVE_BIND;
    gpuOptions go;
    shaderBuildGpuOptions(&so, &go);
    gpuErr e = gpuCompile(&p, &go, &r);
    const DxilAbi *a = r.msc_abi;
    if (e == GPU_OK && a && r.msc_abi_bytes == sizeof *a) {
      S.msc++;
      uint32_t slot_mark = r.reflect.rb_slot_mark;
      if (g_plant == P_SLOT_ON_MSC) slot_mark = 1u;
      check(slot_mark == 0u, "%s msc: rb_slot_mark %u on an MSC stage", name, slot_mark);
      const BindSlotDesc *sl = (const BindSlotDesc *)r.bind_slots;
      unsigned nw = 0;
      int all = 1;
      for (uint32_t k = 0; k < r.nbind_slots && sl; k++) {
        if (sl[k].opcode_class != BIND_OP_VIEW || !(sl[k].flags & BIND_F_WRITE)) continue;
        nw++;
        int found = 0;
        for (uint32_t j = 0; j < a->n_res_heap && j < DXIL_MAX_RES_HEAP && !found; j++)
          found = a->res_heap[j].kind == DX_BIND_UAV && a->res_heap[j].bp_slot == k;
        if (g_plant == P_DROP_UAV && nw == 1u) found = 0;   // the first write slot's UAV entry dropped
        if (!found) all = 0;
      }
      const int gh = (a->flags & DXIL_ABI_F_GLOBAL_HEAP) != 0;
      if (nw) S.msc_writes++;
      if (gh) S.msc_global++;
      if (r.reflect.img_wr_static) {
        S.msc_img++;
        if (nw) S.msc_img_writes++;
        if (gh) S.msc_global_img++;
        check(all, "%s msc: img_wr_static with a VIEW|WRITE slot that has no DX_BIND_UAV", name);
        check(r.nbind_slots == 0u || sl, "%s msc: img_wr_static without the slot table", name);
      }
    }
    gpuFree(&r);
  }
  gpuClose(&p);
}

static int run(int limit, const char *dump) {
  memset(&S, 0, sizeof S);
  typedef struct { char key[96]; } K;
  enum { MAXK = 65536 };
  K *seen = calloc(MAXK, sizeof *seen);
  if (!seen) return 2;
  unsigned nseen = 0;
  size_t off = 0;
  for (uint32_t idx = 0; off + sizeof(ItemHdr) <= g_corpus_n; idx++) {
    const ItemHdr *h = (const ItemHdr *)(g_corpus + off);
    if (h->magic != 0x31574E58u) break;
    size_t o = off + sizeof(ItemHdr), bo[3];
    for (int k = 0; k < 3; k++) { bo[k] = o; o += h->blob_len[k]; }
    if (o > g_corpus_n) break;
    off = o;
    const int is_cs = h->kind == 2u;
    const uint32_t bi = is_cs ? 2u : 1u;
    if (!h->blob_len[bi]) continue;
    const uint8_t *b = g_corpus + bo[bi];
    char bsha[65], key[96];
    sha_hex(b, h->blob_len[bi], bsha);
    ShaderCompileOpts so = gate_opts(h, is_cs);
    snprintf(key, sizeof key, "%.64s:%08x:%08x:%08x", bsha, so.flags, so.target_uint_mask, so.target_sint_mask);
    unsigned dup = 0;
    for (unsigned i = 0; i < nseen && !dup; i++) dup = !strcmp(seen[i].key, key);
    if (dup) continue;
    if (nseen < MAXK) snprintf(seen[nseen++].key, sizeof seen[0].key, "%s", key);
    one_stage(idx, h, b, h->blob_len[bi], is_cs, dump);
    if (limit && S.stages >= (unsigned)limit) break;
  }
  free(seen);
  if (!g_plant) {
    printf("  stages %u (refused %u); with image writes %u (gpuc1 %u, gpuc2 %u; %u sites, all marked)\n", S.stages,
           S.refused, S.writers, S.v1_writers, S.v2_writers, S.sites);
    printf("  bound %u: img_wr_static %u; with image writes %u (img_wr_static %u, gpuc1 %u)\n", S.bound, S.bound_img,
           S.bound_w, S.bound_w_img, S.bound_v1);
    printf("  msc %u: img_wr_static %u (with image writes %u of %u), GLOBAL_HEAP %u (img_wr_static %u)\n", S.msc,
           S.msc_img, S.msc_img_writes, S.msc_writes, S.msc_global, S.msc_global_img);
    printf("  xcrun metal: %u/%u compiled\n", S.real_ok, S.real_n);
  }
  return g_fail ? 1 : 0;
}

int main(int argc, char **argv) {
  const char *corpus = NULL, *dump = NULL;
  int neg = 0, limit = 0, real = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--corpus") && i + 1 < argc) corpus = argv[++i];
    else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
    else if (!strcmp(argv[i], "--limit") && i + 1 < argc) limit = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--real") && i + 1 < argc) real = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--neg")) neg = 1;
    else { fprintf(stderr, "usage: %s --corpus WORKLIST [--neg] [--real N] [--limit N] [--dump DIR]\n", argv[0]); return 2; }
  }
  if (!corpus) { fprintf(stderr, "usage: %s --corpus WORKLIST [--neg] [--real N] [--limit N] [--dump DIR]\n", argv[0]); return 2; }
  g_corpus = slurp(corpus, &g_corpus_n);
  if (!g_corpus) { fprintf(stderr, "test_rb_ls_gpuc: cannot read %s\n", corpus); return 2; }
  setenv("XNATIVE_GPUC2", "1", 1);
  // gpuCompile for MSC: a fake `metal` (an MSC refusal falls back to the legacy compile) and a private cache.
  snprintf(g_tmp, sizeof g_tmp, "/tmp/xn_rb_ls_gpuc_XXXXXX");
  if (!mkdtemp(g_tmp)) { fprintf(stderr, "test_rb_ls_gpuc: mkdtemp\n"); return 2; }
  char script[256];
  snprintf(script, sizeof script, "%s/fake_metal.sh", g_tmp);
  FILE *sf = fopen(script, "wb");
  if (!sf) return 2;
  fprintf(sf, "#!/bin/sh\nif [ \"$1\" = \"--version\" ]; then echo 'Apple metal version 0 (fake)'; exit 0; fi\n"
              "out=''\nwhile [ $# -gt 0 ]; do if [ \"$1\" = \"-o\" ]; then out=\"$2\"; shift 2; else shift; fi; done\n"
              "cat > /dev/null; printf 'MTLBFAKE' > \"$out\"\nexit 0\n");
  fclose(sf);
  chmod(script, 0755);
  setenv("XNATIVE_CACHE_DIR", g_tmp, 1);
  setenv("GPU_METAL", script, 1);
  if (!neg) {
    for (int k = 0; k < 4; k++) g_real_left[k] = real;
    int rc = run(limit, dump);
    printf("test_rb_ls_gpuc: %s (%d checks, %d failed)\n", rc ? "FAIL" : "ok", g_checks, g_fail);
    return rc;
  }
  unsigned caught = 0;
  g_quiet = 1;
  for (g_plant = 1; g_plant < P_N; g_plant++) {
    g_fail = 0;
    g_checks = 0;
    (void)run(limit, NULL);
    if (g_fail) caught++;
    else printf("  plant %d NOT caught\n", g_plant);
  }
  printf("rb_ls_gpuc --neg: %s %u/%u wrong expectations failed\n", caught == P_N - 1u ? "ALL" : "ONLY", caught,
         (unsigned)(P_N - 1));
  return caught == P_N - 1u ? 1 : 0;
}
