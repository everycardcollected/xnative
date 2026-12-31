// The marks for written pages that the shader translator puts into its text, CPU only. --check LIST: lines "<container> <sha256 of the MSL without
// marks> <kinds>": without the flag the text has that hash (translated twice); with it the text differs, has the helpers, and marks every listed kind
// (smem sbuf mubuf fmtw atomic global vfetch bvh), the same each time. --neg with --check: every wrong expectation (hash, kind, helpers absent, write
// sites, the other stage's vote of helper threads) must fail; prints "rawpages_gpuc --neg: all n/n wrong expectations failed". --corpus GOLDEN: lines
// "<name> <sha256|REFUSED|NOOPEN> [bytes]" for files in DIR (--dir DIR): equal hashes without the flag; prints counts of marks and refusals with it.
// Exit: 0 pass, 1 fail, 2 usage or I/O.
#include "gpu.h"
#include "xn_rawpages.h"
#include <CommonCrypto/CommonDigest.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

// Translate with the variant on or off. Returns the MSL (caller frees) or NULL (refused/no open: *st set).
static char *msl(const uint8_t *b, size_t bytes, int rawpages, size_t *n, const char **st) {
  gpuProgram p;
  char why[160];
  if (gpuOpen(b, bytes, &p, why) != GPU_OK) { *st = "NOOPEN"; return NULL; }
  gpuOptions o;
  memset(&o, 0, sizeof o);
  o.env_resolved = 1;
  o.rawpages = (uint32_t)rawpages;  // 0 off, 1 R+W, 2 W only
  char *t = NULL;
  gpuReflect r;
  if (gpuTranslateOpts(&p, &o, &t, n, &r, why) != GPU_OK) { *st = "REFUSED"; return NULL; }
  *st = "OK";
  return t;
}
// Call sites of a mark helper in MSL (definitions excluded).
static unsigned sites(const char *t, const char *fn) {
  unsigned n = 0;
  for (const char *s = t; (s = strstr(s, fn)); s++) {
    const char *ls = s;
    while (ls > t && ls[-1] != '\n') ls--;
    if (strncmp(ls, "__attribute__", 13)) n++;
  }
  return n;
}
// Calls of an MSL helper (lines that define one, "inline ..." or "__attribute__ ...", excluded).
static unsigned calls(const char *t, const char *fn) {
  unsigned n = 0;
  for (const char *s = t; (s = strstr(s, fn)); s++) {
    const char *ls = s;
    while (ls > t && ls[-1] != '\n') ls--;
    while (*ls == ' ') ls++;
    if (strncmp(ls, "__attribute__", 13) && strncmp(ls, "inline ", 7)) n++;
  }
  return n;
}
// The UAV marks of a store (image.c): global g_mark_uav[_u] calls, and the variant's slot row calls (g_rp_row[_u]).
static unsigned uav_marks(const char *t) { return calls(t, "g_mark_uav(") + calls(t, "g_mark_uav_u("); }
static unsigned row_marks(const char *t) { return calls(t, "g_rp_row(") + calls(t, "g_rp_row_u("); }
static const char ROW_AT[] = "  if ((atomic_load_explicit(&sm[g >> 5], memory_order_relaxed) & gb) == 0u) atomic_fetch_or_explicit(&sm[g >> 5], gb, memory_order_relaxed);\n";
// The op mark of a slot row (after the row's summary bit).
static const char OPT_AT[] = "  device atomic_uint *t = sm + 8u;\n";
extern const char gpucRawpages[];
// The MSL helpers' slot geometry is the C header's (xn_rawpages.h): the row bitmap, its 8-word summary, then the op table.
static int layout_ok(void) {
  const char *a = strstr(gpucRawpages, "#define RP_ROW_AT "), *b = strstr(gpucRawpages, "#define RP_OPT "), *c = strstr(gpucRawpages, "#define RP_ROW_WORDS ");
  if (!a || !b || !c) return 0;
  return strtoul(a + 18, NULL, 10) == XN_RP_ROW_AT && strtoul(b + 15, NULL, 10) == XN_RP_OPT && strtoul(c + 21, NULL, 10) == XN_RP_ROW_WORDS &&
         XN_RP_ROW_SUM == 8u && XN_RP_OPT_AT == XN_RP_ROW_AT + XN_RP_ROW_WORDS + 8u && strstr(gpucRawpages, OPT_AT) != NULL;
}
static unsigned g_uav_fixtures;  // fixtures with UAV stores (one at least must be in the list)
static const char *g_dump;       // --dump DIR: write each UAV fixture's W-only MSL there (offline `metal -c`, CPU)
static void hexsha(const char *t, size_t n, char out[65]) {
  unsigned char h[32];
  CC_SHA256(t, (CC_LONG)n, h);
  for (int k = 0; k < 32; k++) snprintf(out + 2 * k, 3, "%02x", h[k]);
}

enum { K_SMEM, K_SBUF, K_MUBUF, K_FMTW, K_ATOMIC, K_GLOBAL, K_VFETCH, K_BVH, K_N };
static const char *const KN[K_N] = {"smem", "sbuf", "mubuf", "fmtw", "atomic", "global", "vfetch", "bvh"};
// Per-kind counts of marks in flag-on MSL, by the lines the translator emits (rawpages.c rpMark).
static void kinds(const char *t, unsigned out[K_N]) {
  memset(out, 0, K_N * sizeof *out);
  for (const char *s = t; s && *s;) {
    const char *e = strchr(s, '\n');
    size_t len = e ? (size_t)(e - s) : strlen(s);
    char line[2048];
    size_t m = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, s, m);
    line[m] = 0;
    if (strstr(line, "<< 3)), 128u") || strstr(line, "g_rp_r(addr, 16u, rp_env_)")) { out[K_BVH]++; s = e ? e + 1 : NULL; continue; }
    const char *r = strstr(line, "g_rp_r("), *w = strstr(line, "g_rp_w("), *a = strstr(line, "g_rp_a(");
    if ((r || w || a) && !strstr(line, "noinline")) {
      if (a) out[K_ATOMIC]++;
      else if (strstr(line, "g_dot(")) out[K_SBUF]++;
      else if (strstr(line, "(b_.at") || strstr(line, "((vbt")) out[K_VFETCH]++;
      else if (strstr(line, "g_rp_w(b.at, 16u")) out[K_FMTW]++;
      else if (strstr(line, "(b.at")) out[K_MUBUF]++;
      else if (strstr(line, "(t,") || strstr(line, ".base + o_)")) out[K_GLOBAL]++;
      else out[K_SMEM]++;
    }
    s = e ? e + 1 : NULL;
  }
}

// The per-SIMD-group vote (rawpages.c g_rp_vote) as test_rawpages_stress emulates it (with
// the 256 B block masks), and RP_HP by stage.
static const char *const VOTE[] = {
  "  if (g_rp_slot(w) == 0ul) return;\n",
  ("  if (!RP_HP) {\n    uint l0 = simd_broadcast_first(pg);\n"
   "    if (pg == l0) { uint m = simd_or(bits); if (simd_is_first()) g_rp_set(l0, m, set, w); return; }\n"
   "    uint l1 = simd_broadcast_first(pg);\n"
   "    if (pg == l1) { uint m = simd_or(bits); if (simd_is_first()) g_rp_set(l1, m, set, w); return; }\n  }\n  g_rp_set(pg, bits, set, w);\n"),
  // 256 B block bits per page, and the mask update at the key's index
  "  g_rp_vote(p0, g_rp_bits(a, p1 != p0 ? 4095u : z), set, w);\n", "  if (p1 != p0) g_rp_vote(p1, g_rp_bits(0u, z), set, w);\n",
  "inline uint g_rp_bits(uint a, uint z) { return (0xffffu >> (15u - (z >> 8))) & (0xffffu << (a >> 8)) & 0xffffu; }\n",
  "    if ((atomic_load_explicit(mk, memory_order_relaxed) & mb) != mb) atomic_fetch_or_explicit(mk, mb, memory_order_relaxed);\n"};
static int vote_ok(const char *t, int pixel) {
  for (size_t k = 0; k < sizeof VOTE / sizeof *VOTE; k++) if (!strstr(t, VOTE[k])) return 0;
  return strstr(t, pixel ? "#define RP_HP simd_is_helper_thread()\n" : "#define RP_HP false\n") != NULL;
}

// One --check line. neg_mode: 0 as written; 1 hash flipped; 2 an absent kind required; 3 helpers required absent;
// 4 the W-only variant must have one more W site than it has; 5 the other stage's RP_HP (helper vote) required;
// 6 one more slot row mark than UAV marks required.
static int check_one(const char *dir, const char *name, const char *want_sha, const char *want_kinds, int neg_mode, char *why, size_t cap) {
  char path[1024];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  size_t bytes = 0;
  uint8_t *b = slurp(path, &bytes);
  if (!b) { snprintf(why, cap, "%s: cannot read (tests/fixtures/game_shaders.py puts the game's shaders in place)", name); return 0; }
  size_t n0 = 0, n0b = 0, n1 = 0, n1b = 0;
  const char *st = "";
  char *off = msl(b, bytes, 0, &n0, &st), *off2 = msl(b, bytes, 0, &n0b, &st);
  char *on = msl(b, bytes, 1, &n1, &st), *on2 = msl(b, bytes, 1, &n1b, &st);
  int ok = 0;
  char sha[65], sha_on[65];
  char want[65];
  snprintf(want, sizeof want, "%s", want_sha);
  if (neg_mode == 1) want[0] = want[0] == '0' ? '1' : '0';
  if (!off || !on || !off2 || !on2) { snprintf(why, cap, "%s: translation failed (%s)", name, st); goto done; }
  hexsha(off, n0, sha);
  if (strcmp(sha, want)) { snprintf(why, cap, "%s: flag-off MSL %s != golden %s", name, sha, want); goto done; }
  if (n0 != n0b || memcmp(off, off2, n0)) { snprintf(why, cap, "%s: flag-off MSL not deterministic", name); goto done; }
  if (n1 != n1b || memcmp(on, on2, n1)) { snprintf(why, cap, "%s: flag-on MSL not deterministic", name); goto done; }
  hexsha(on, n1, sha_on);
  if (!strcmp(sha_on, sha)) { snprintf(why, cap, "%s: flag-on MSL equals flag-off", name); goto done; }
  int helpers = strstr(on, "static void g_rp_mark_at(") != NULL && strstr(on, "static void g_rp_r(") != NULL;
  if (neg_mode == 3 ? helpers : !helpers) { snprintf(why, cap, "%s: helpers %s", name, helpers ? "present" : "absent"); goto done; }
  if (strstr(off, "g_rp_") || strstr(off, "RP_HP")) { snprintf(why, cap, "%s: flag-off MSL has rawpages text", name); goto done; }
  const int pixel = strstr(name, ".pixel.") != NULL;
  if (!vote_ok(on, neg_mode == 5 ? !pixel : pixel)) { snprintf(why, cap, "%s: flag-on MSL lacks the SIMD vote or the %s RP_HP", name, pixel ? "pixel" : "non-pixel"); goto done; }
  // Every UAV mark also marks the ticket's slot row (both variants); the global mark stays.
  {
    const unsigned u0 = uav_marks(off), u1 = uav_marks(on), r1 = row_marks(on);
    size_t nw = 0;
    char *wo = msl(b, bytes, 2, &nw, &st);
    const unsigned u2 = wo ? uav_marks(wo) : 0, r2 = wo ? row_marks(wo) : 0;
    const unsigned want = u0 + (neg_mode == 6);
    int bad = !wo || u1 != u0 || u2 != u0 || r1 != want || r2 != want || (u0 && (!strstr(on, ROW_AT) || !strstr(wo, ROW_AT) || !strstr(on, OPT_AT) || !strstr(wo, OPT_AT))) || calls(off, "g_rp_row");
    if (bad) { snprintf(why, cap, "%s: UAV marks off %u on %u W-only %u, slot row marks on %u W-only %u (want %u)", name, u0, u1, u2, r1, r2, want); free(wo); goto done; }
    if (!neg_mode && u0) { g_uav_fixtures++; printf("  %s: %u UAV marks, each with its slot row mark\n", name, u0); }
    if (!neg_mode && u0 && g_dump) {
      const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
      char out[1400];
      snprintf(out, sizeof out, "%s/%s.w.metal", g_dump, base);
      FILE *df = fopen(out, "wb");
      if (df) { fwrite(wo, 1, nw, df); fclose(df); }
    }
    free(wo);
  }
  unsigned k[K_N];
  kinds(on, k);
  char wk[256];
  snprintf(wk, sizeof wk, "%s", want_kinds);
  if (neg_mode == 2) {  // require the first kind this shader does not have
    for (int q = 0; q < K_N; q++) if (!k[q]) { snprintf(wk, sizeof wk, "%s", KN[q]); break; }
  }
  for (char *tok = strtok(wk, ","); tok; tok = strtok(NULL, ",")) {
    int q = 0;
    while (q < K_N && strcmp(KN[q], tok)) q++;
    if (q == K_N) { snprintf(why, cap, "%s: unknown kind %s", name, tok); goto done; }
    if (!k[q]) { snprintf(why, cap, "%s: no %s mark in flag-on MSL", name, tok); goto done; }
  }
  // XNATIVE_RAWPAGES=w (writes only): no read marks; one W mark per W or atomic site of the full variant.
  {
    size_t nw = 0;
    char *wo = msl(b, bytes, 2, &nw, &st);
    unsigned w1 = sites(on, "g_rp_w(") + sites(on, "g_rp_a("), w2 = wo ? sites(wo, "g_rp_w(") : 0;
    int bad = !wo || sites(wo, "g_rp_r(") || sites(wo, "g_rp_a(") || strstr(wo, "rp_env_") || w2 != w1 + (neg_mode == 4) || (w2 && !vote_ok(wo, pixel));
    if (bad) { snprintf(why, cap, "%s: W-only variant: %u W sites, want %u; R/atomic sites %u/%u", name, w2, w1, wo ? sites(wo, "g_rp_r(") : 0, wo ? sites(wo, "g_rp_a(") : 0); free(wo); goto done; }
    printf("  %s: W-only +%zu B, %u W sites\n", name, nw - n0, w2);
    free(wo);
  }
  printf("  %s: off %s (%zu B) on +%zu B; marks", name, sha, n0, n1 - n0);
  for (int q = 0; q < K_N; q++) if (k[q]) printf(" %s=%u", KN[q], k[q]);
  printf("\n");
  ok = 1;
done:
  free(off); free(off2); free(on); free(on2); free(b);
  return ok;
}

static int run_check(const char *list, int neg) {
  if (!layout_ok()) { fprintf(stderr, "test_rawpages_gpuc: the MSL slot layout (RP_ROW_AT, RP_ROW_WORDS, RP_OPT, the op table) is not xn_rawpages.h's\n"); return 1; }
  FILE *f = fopen(list, "r");
  if (!f) { fprintf(stderr, "cannot open %s\n", list); return 2; }
  char dir[1024];
  snprintf(dir, sizeof dir, "%s", list);
  char *sl = strrchr(dir, '/');
  if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
  char line[1024];
  unsigned n = 0, bad = 0, negs = 0, caught = 0;
  char kinds_seen[K_N] = {0};
  while (fgets(line, sizeof line, f)) {
    char name[256], sha[80], ks[256];
    if (line[0] == '#' || sscanf(line, "%255s %79s %255s", name, sha, ks) != 3) continue;
    char why[512];
    n++;
    if (!neg) {
      if (!check_one(dir, name, sha, ks, 0, why, sizeof why)) { printf("FAIL %s\n", why); bad++; }
      char tmpk[256]; snprintf(tmpk, sizeof tmpk, "%s", ks);
      for (char *t = strtok(tmpk, ","); t; t = strtok(NULL, ",")) for (int q = 0; q < K_N; q++) if (!strcmp(KN[q], t)) kinds_seen[q] = 1;
    } else {
      for (int m = 1; m <= 6; m++) {
        negs++;
        if (!check_one(dir, name, sha, ks, m, why, sizeof why)) { caught++; printf("  caught (%d): %s\n", m, why); }
        else printf("  MISSED neg %d on %s\n", m, name);
      }
    }
  }
  fclose(f);
  if (neg) {
    if (negs && caught == negs) { printf("rawpages_gpuc --neg: ALL %u/%u wrong expectations failed\n", caught, negs); return 1; }
    printf("rawpages_gpuc --neg: only %u/%u caught\n", caught, negs);
    return 0;
  }
  for (int q = 0; q < K_N; q++) if (!kinds_seen[q]) { printf("FAIL: no fixture covers kind %s\n", KN[q]); bad++; }
  if (!g_uav_fixtures) { printf("FAIL: no fixture has a UAV store (slot rows)\n"); bad++; }
  if (!n) { printf("FAIL: empty list\n"); return 1; }
  printf("rawpages_gpuc: %s %u/%u fixtures\n", bad ? "FAIL" : "PASS", n - (bad > n ? n : bad), n);
  return bad ? 1 : 0;
}

static int g_list;  // --list: per-shader kinds of the variant
static int run_corpus(const char *dir, const char *golden) {
  FILE *f = fopen(golden, "r");
  if (!f) { fprintf(stderr, "cannot open %s\n", golden); return 2; }
  char line[1024];
  unsigned n = 0, same = 0, diff = 0, var_refused = 0, any_mark = 0, w_shaders = 0, w_novote = 0;
  unsigned long long w_sites = 0, w_bytes = 0, w_stage[8] = {0};
  unsigned long long tot[K_N] = {0}, shaders[K_N] = {0};
  unsigned long long off_bytes = 0, on_bytes = 0;
  while (fgets(line, sizeof line, f)) {
    char name[256], sha[80];
    if (sscanf(line, "%255s %79s", name, sha) != 2) continue;
    char path[1400];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    size_t bytes = 0;
    uint8_t *b = slurp(path, &bytes);
    n++;
    if (!b) { printf("MISSING %s\n", name); diff++; continue; }
    size_t n0 = 0, n1 = 0;
    const char *st = "";
    char *off = msl(b, bytes, 0, &n0, &st);
    char got[65];
    if (off) hexsha(off, n0, got); else snprintf(got, sizeof got, "%s", st);
    if (!strcmp(got, sha)) same++; else { diff++; printf("DIFF %s golden %s now %s\n", name, sha, got); }
    if (off) {
      char *on = msl(b, bytes, 1, &n1, &st);
      if (!on) { var_refused++; printf("VARIANT %s %s\n", name, st); }
      else {
        unsigned k[K_N];
        kinds(on, k);
        int anyk = 0;
        for (int q = 0; q < K_N; q++) { tot[q] += k[q]; if (k[q]) { shaders[q]++; anyk = 1; } }
        any_mark += (unsigned)anyk;
        if (g_list) { printf("KINDS %s %zu", name, n1); for (int q = 0; q < K_N; q++) if (k[q]) printf(" %s=%u", KN[q], k[q]); printf("\n"); }
        off_bytes += n0; on_bytes += n1;
        free(on);
      }
      size_t nw = 0;  // The W-only (production) variant
      char *wo = msl(b, bytes, 2, &nw, &st);
      if (!wo) { var_refused++; printf("VARIANT-W %s %s\n", name, st); }
      else {
        unsigned ws = sites(wo, "g_rp_w(");
        const int pixel = strstr(name, ".pixel.") != NULL;
        if (ws) {
          w_shaders++, w_sites += ws;
          int stg = strstr(name, ".compute.") ? 0 : strstr(name, ".pixel.") ? 1 : strstr(name, ".vertex.") ? 2 : strstr(name, ".mesh.") ? 3 : 4;
          w_stage[stg] += ws;
          if (!vote_ok(wo, pixel)) { w_novote++; printf("NOVOTE %s\n", name); }
          if (g_list) printf("WSITES %s %u %zu\n", name, ws, nw);
        } else if (strstr(wo, "g_rp_") && !row_marks(wo)) { w_novote++; printf("WTEXT %s (helpers without W sites or UAV rows)\n", name); }
        w_bytes += nw;
        free(wo);
      }
    }
    free(off);
    free(b);
  }
  fclose(f);
  printf("corpus: %u shaders, flag-off MSL identical %u, different %u; variant refused %u; shaders with marks %u\n", n, same, diff, var_refused, any_mark);
  for (int q = 0; q < K_N; q++) printf("  %-7s marks %llu in %llu shaders\n", KN[q], tot[q], shaders[q]);
  printf("  MSL bytes off %llu, on %llu (+%.1f%%)\n", off_bytes, on_bytes, off_bytes ? 100.0 * (double)(on_bytes - off_bytes) / (double)off_bytes : 0.0);
  printf("  W-only: %u shaders with W sites, %llu sites (compute %llu pixel %llu vertex %llu mesh %llu other %llu); MSL bytes %llu (+%.2f%% vs off); vote missing %u\n",
         w_shaders, w_sites, w_stage[0], w_stage[1], w_stage[2], w_stage[3], w_stage[4], w_bytes,
         off_bytes ? 100.0 * ((double)w_bytes - (double)off_bytes) / (double)off_bytes : 0.0, w_novote);
  printf("rawpages_gpuc --corpus: %s\n", diff || var_refused || w_novote ? "FAIL" : "PASS");
  return diff || var_refused || w_novote ? 1 : 0;
}

int main(int argc, char **argv) {
  const char *list = NULL, *golden = NULL, *dir = NULL;
  int neg = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--check") && i + 1 < argc) list = argv[++i];
    else if (!strcmp(argv[i], "--corpus") && i + 1 < argc) golden = argv[++i];
    else if (!strcmp(argv[i], "--dir") && i + 1 < argc) dir = argv[++i];
    else if (!strcmp(argv[i], "--neg")) neg = 1;
    else if (!strcmp(argv[i], "--list")) g_list = 1;
    else if (!strcmp(argv[i], "--dump") && i + 1 < argc) g_dump = argv[++i];
    else { fprintf(stderr, "usage: %s --check LIST [--neg] | --corpus GOLDEN --dir DIR\n", argv[0]); return 2; }
  }
  if (list) return run_check(list, neg);
  if (golden && dir) return run_corpus(dir, golden);
  fprintf(stderr, "usage: %s --check LIST [--neg] | --corpus GOLDEN --dir DIR\n", argv[0]);
  return 2;
}
