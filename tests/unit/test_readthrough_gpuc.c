// The reads through to surfaces that are not home yet, in the shader translator's text. CPU only. --check LIST: the list
// tests/fixtures/mc2/rawpages/expect.list. For each shader the MSL without the flag has the listed hash; with it the text differs, is the same each
// time, has the helpers and the SIMD vote, a call for every kind of read the shader has, and no call that is not one line after a raw read; with
// --metal it also compiles. The counting, descriptor and POISON-COMPARE forms have the same sites; poison: each site is a slot ORed into its
// cluster's hit and captured by one cold fixup, or its call is kept (behind the rule where that applies). --neg with --check: planted wrong
// expectations must fail; prints "readthrough_gpuc --neg: all n/n ...". --corpus GOLDEN --dir DIR: equal hashes without the flag; counts of calls by
// kind and growth of the text with it. --pipelines LIST: graphics pipelines (worklist header + geometry + pixel container) built as the precompile
// builds them (PS first, its attribute masks into the VS/MS options), without the flag, on, poison, and the inline retry of both (rtInlineRetry;
// there is no unchecked fallback): all compile, and every checked form differs from the plain one. --time LIST: seconds of gpuCompile without and
// with the flag for each container path in LIST (one per line); with OUTDIR set it writes OUTDIR/<name>.<0|1>.metallib. --forms 014 times other forms
// too (2 count, 3 desc, 4 poison; OUTDIR/<name>.<form>.metallib). --cache-guard FIXTURE: the game's own cache tree is never used
// (include/xn_cache_guard.h; every mode runs the guard).
#include "gpu.h"
#include "shader.h"
#include "xn_cache_guard.h"
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <CommonCrypto/CommonDigest.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
static char *msl(const uint8_t *b, size_t bytes, int rx, size_t *n, const char **st) {
  gpuProgram p;
  char why[160];
  if (gpuOpen(b, bytes, &p, why) != GPU_OK) { *st = "NOOPEN"; return NULL; }
  gpuOptions o;
  memset(&o, 0, sizeof o);
  o.env_resolved = 1;
  o.readthrough = rx >= 3 ? 1u : (uint32_t)rx;  // 3: the (v-c) descriptor-level form; 4: POISON-COMPARE
  if (rx == 3) o.rx_mode = RX_M_DESC;
  if (rx == 4) o.rx_mode = RX_M_POISON;
  char *t = NULL;
  gpuReflect r;
  if (gpuTranslateOpts(&p, &o, &t, n, &r, why) != GPU_OK) { *st = "REFUSED"; return NULL; }
  *st = "OK";
  return t;
}
static void hexsha(const char *t, size_t n, char out[65]) {
  unsigned char h[32];
  CC_SHA256(t, (CC_LONG)n, h);
  for (int k = 0; k < 32; k++) snprintf(out + 2 * k, 3, "%02x", h[k]);
}
// Calls (not definitions) of a helper.
static unsigned calls(const char *t, const char *fn) {
  unsigned n = 0;
  size_t l = strlen(fn);
  for (const char *s = t; (s = strstr(s, fn)); s += l) {
    const char *ls = s;
    while (ls > t && ls[-1] != '\n') ls--;
    if (strncmp(ls, "__attribute__", 13) && strncmp(ls, "inline", 6) && strncmp(ls, "SLOAD_ATTR", 10) && strncmp(ls, "static", 6)) n++;
  }
  return n;
}
// Read kinds, as rawpages expect.list names them, and the calls that serve them.
enum { K_SMEM, K_SBUF, K_MUBUF, K_FMTW, K_ATOMIC, K_GLOBAL, K_VFETCH, K_BVH, K_N };
static const char *const KN[K_N] = {"smem", "sbuf", "mubuf", "fmtw", "atomic", "global", "vfetch", "bvh"};
static unsigned kind_calls(const char *t, int k) {
  switch (k) {
  case K_SMEM: case K_GLOBAL: case K_MUBUF: return calls(t, "g_rx_v(") + calls(t, "g_rx_s(") + calls(t, "g_rx_f(");
  case K_SBUF: return calls(t, "g_rx_sb(");
  case K_VFETCH: return calls(t, "g_rx_f(") + calls(t, "g_rx_v(");
  case K_BVH: return calls(t, "g_rx_bvh(");
  default: return 1;  // fmtw (format stores) and atomics are writes: no read-through by design
  }
}
static const char *const VOTE[] = {
  "  uint l = simd_broadcast_first(wi);\n",
  "  if (simd_is_first() && l != ~0u) v = R[64u + l];\n",
  "  v = simd_broadcast_first(v);\n",
  "  uint sw = wi == l ? v : R[64u + wi];\n"};
static int g_metal;
static const char *g_stats;  // --stats GOLDEN (with --dir)
static const char *g_forms = "01";  // --time: the forms timed (0 off, 1 on, 2 count, 3 desc, 4 poison), --forms 014
static int compile_ok(const uint8_t *b, size_t bytes, int rx, char *why, size_t cap) {
  gpuProgram p;
  char w[160];
  if (gpuOpen(b, bytes, &p, w) != GPU_OK) { snprintf(why, cap, "open: %s", w); return 0; }
  gpuOptions o;
  memset(&o, 0, sizeof o);
  o.env_resolved = 1;
  o.readthrough = rx >= 3 ? 1u : (uint32_t)rx;
  if (rx == 3) o.rx_mode = RX_M_DESC;
  if (rx == 4) o.rx_mode = RX_M_POISON;
  gpuResult r;
  memset(&r, 0, sizeof r);
  gpuErr e = gpuCompile(&p, &o, &r);
  int ok = e == GPU_OK && r.bytes;
  if (!ok) snprintf(why, cap, "metal: %.400s", r.why);
  if (e == GPU_OK) gpuFree(&r);
  return ok;
}
// neg: 1 golden hash flipped; 2 a kind the shader lacks required; 3 helpers required absent; 4 the vote required in the
// flag-off text; 5 POISON-COMPARE: a slot required and no slot ORed into the cluster hit.
// The POISON-COMPARE form's text: slots (each ORs its rule into rxh_: xn_rt_pslot, or g_rx_fpoison for a formatted
// load; a vector or formatted slot also sets its lane bit in rxm_, a scalar slot does not; the middle groups of a wide
// scalar load compare nothing at the site: the load's first and last words decide, "/*rxspan*/"), cold blocks (one line each,
// "if (rxh_ != 0u) {": its calls are the slots' full checks, not sites), slots that do not OR (wrong), sites still
// checked at the site behind the rule, and calls kept at the site (outside the cold blocks).
typedef struct { unsigned slots, sslots, fix, bare, guarded, kept; } PCounts;
static PCounts pcounts(const char *q) {
  PCounts r;
  size_t n = strlen(q), o = 0;
  char *h = malloc(n + 1);  // the text without its cold blocks
  for (const char *l = q; *l;) {
    const char *e = strchr(l, '\n');
    size_t len = e ? (size_t)(e - l) + 1 : strlen(l);
    if (strncmp(l, "if (rxh_ != 0u) {", 17)) memcpy(h + o, l, len), o += len;
    l += len;
  }
  h[o] = 0;
  const int fmt = strstr(h, "inline uint g_rx_fpoison(") != NULL;
  (void)fmt;
  // Count fused formatted slots too.
  r.slots = calls(h, "rxh_ = rxh_ | xn_rt_pslot(") + calls(h, "rxh_ = rxh_ | g_rx_fpoison(") + calls(h, "rxh_ = rxh_ | fp_.p;") + calls(h, "/*rxspan*/");
  r.sslots = r.slots - calls(h, "rxm_ = rxm_ | ");
  r.fix = calls(q, "if (rxh_ != 0u) { rxh_ = 0u;");
  r.bare = calls(h, "rxh_ = xn_rt_pslot(") + calls(h, "rxh_ = g_rx_fpoison(");
  r.guarded = calls(h, "if (xn_rt_pslot(") + calls(h, "if (g_rx_fpoison(");
  r.kept = calls(h, "= g_rx_v(") + calls(h, "= g_rx_sb(") + calls(h, "= g_rx_s(") + calls(h, "= g_rx_f(") + calls(h, "= g_rx_f16_") + calls(h, ") g_rx_bvh(");
  free(h);
  return r;
}
static int check_one(const char *dir, const char *name, const char *want_sha, const char *want_kinds, int neg, char *why, size_t cap) {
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
  char sha[65], want[65];
  snprintf(want, sizeof want, "%s", want_sha);
  if (neg == 1) want[0] = want[0] == '0' ? '1' : '0';
  if (!off || !on || !off2 || !on2) { snprintf(why, cap, "%s: translation failed (%s)", name, st); goto done; }
  hexsha(off, n0, sha);
  if (strcmp(sha, want)) { snprintf(why, cap, "%s: flag-off MSL %s != golden %s", name, sha, want); goto done; }
  if (n0 != n0b || memcmp(off, off2, n0) || n1 != n1b || memcmp(on, on2, n1)) { snprintf(why, cap, "%s: not deterministic", name); goto done; }
  if (n1 == n0 && !memcmp(on, off, n0)) { snprintf(why, cap, "%s: flag-on MSL equals flag-off", name); goto done; }
  if (strstr(off, "g_rx_") || strstr(off, "XnRtTwin")) { snprintf(why, cap, "%s: flag-off MSL has read-through text", name); goto done; }
  int helpers = strstr(on, "static void g_rx_slow(") && strstr(on, "static inline uint xn_rt_decode(") && strstr(on, "static uint4 g_rx_v(");
  if (neg == 3 ? helpers : !helpers) { snprintf(why, cap, "%s: helpers %s", name, helpers ? "present" : "absent"); goto done; }
  for (size_t k = 0; k < sizeof VOTE / sizeof *VOTE; k++)
    if (!strstr(neg == 4 ? off : on, VOTE[k])) { snprintf(why, cap, "%s: no vote line %zu", name, k); goto done; }
  char wk[256];
  snprintf(wk, sizeof wk, "%s", want_kinds);
  if (neg == 2) {  // require the first read kind this shader has no call for
    for (int q = 0; q < K_N; q++) if (!kind_calls(on, q)) { snprintf(wk, sizeof wk, "%s", KN[q]); break; }
  }
  for (char *tok = strtok(wk, ","); tok; tok = strtok(NULL, ",")) {
    int q = 0;
    while (q < K_N && strcmp(KN[q], tok)) q++;
    if (q == K_N) { snprintf(why, cap, "%s: unknown kind %s", name, tok); goto done; }
    if (!kind_calls(on, q)) { snprintf(why, cap, "%s: no read-through call for %s", name, tok); goto done; }
  }
  if (g_metal && !neg) {
    char mw[512];
    if (!compile_ok(b, bytes, 1, mw, sizeof mw)) { snprintf(why, cap, "%s: flag-on %s", name, mw); goto done; }
  }
  {  // the counting form (readthrough 2): one g_rx_cnt per site of the check form, no check helpers; compiles
    size_t nc = 0;
    char *cnt = msl(b, bytes, 2, &nc, &st);
    unsigned sites_on = calls(on, "= g_rx_v(") + calls(on, "= g_rx_sb(") + calls(on, "= g_rx_s(") + calls(on, "= g_rx_f(") + calls(on, "= g_rx_f16_") + calls(on, ") g_rx_bvh(");
    unsigned sites_cnt = calls(cnt ? cnt : "", "g_rx_cnt(") - (cnt && strstr(cnt, "static void g_rx_cnt(") ? 0u : 0u);
    int bad = !cnt || strstr(cnt, "g_rx_slow") || sites_cnt != sites_on;
    if (!bad && g_metal && !neg) { char mw[512]; bad = !compile_ok(b, bytes, 2, mw, sizeof mw); }
    free(cnt);
    if (neg == 0 && bad) { snprintf(why, cap, "%s: counting form: %u count calls for %u sites", name, sites_cnt, sites_on); goto done; }
  }
  {  // (v-c): the same call sites; every hoisted descriptor has its clean range; compiles
    size_t nd = 0;
    char *dm = msl(b, bytes, 3, &nd, &st);
    unsigned hoists = calls(dm ? dm : "", "const BufDesc b"), cleans = calls(dm ? dm : "", "= g_rx_clean(");
    unsigned sites_on = calls(on, "= g_rx_v(") + calls(on, "= g_rx_sb(") + calls(on, "= g_rx_f("), sites_d = dm ? calls(dm, "= g_rx_v(") + calls(dm, "= g_rx_sb(") + calls(dm, "= g_rx_f(") : 0;
    int bad = !dm || cleans != hoists || sites_d != sites_on;
    if (!bad && g_metal && !neg) { char mw[512]; bad = !compile_ok(b, bytes, 3, mw, sizeof mw); }
    if (!neg) printf("  %s: desc form: %u hoisted descriptors, %u guarded calls\n", name, hoists, dm ? calls(dm, "> rxb") : 0);
    free(dm);
    if (neg == 0 && bad) { snprintf(why, cap, "%s: desc form: %u clean ranges for %u hoists, %u sites for %u", name, cleans, hoists, sites_d, sites_on); goto done; }
  }
  {  // POISON-COMPARE: every site of the check form is a deferred slot (ORed into rxh_, captured by exactly one cluster
     // fixup) or keeps its call (guarded by the rule where it applies); deterministic; compiles
    size_t np = 0, np2 = 0;
    char *pm = msl(b, bytes, 4, &np, &st), *pm2 = msl(b, bytes, 4, &np2, &st);
    const char *q = pm ? pm : "";
    PCounts pc = pcounts(q);
    unsigned slots = pc.slots, fix = pc.fix, bare = pc.bare, sslots = pc.sslots, guarded = pc.guarded, kept = pc.kept, caps = 0;
    caps = calls(q, "_v(rxa") + calls(q, "_s(rxa") + calls(q, "b_.at = rxa");  // each slot's VA in its cold block
    unsigned sites_on = calls(on, "= g_rx_v(") + calls(on, "= g_rx_sb(") + calls(on, "= g_rx_s(") + calls(on, "= g_rx_f(") + calls(on, "= g_rx_f16_") + calls(on, ") g_rx_bvh(");
    int bad = !pm || !pm2 || np != np2 || memcmp(pm, pm2, np) || bare || caps != slots || (slots && !fix) || fix > slots || slots + kept != sites_on;
    if (neg == 5) bad = !slots || slots == calls(q, "rxh_ = rxh_ |");  // wrong: a slot that does not OR into the cluster hit
    if (!bad && g_metal && !neg) { char mw[512]; bad = !compile_ok(b, bytes, 4, mw, sizeof mw); }
    if (!neg) printf("  %s: poison form: %u slots (%u scalar) in %u clusters, %u rule-guarded calls, %u calls kept of %u sites%s\n", name, slots, sslots, fix, guarded, kept, sites_on, g_metal ? ", metal OK" : "");
    free(pm), free(pm2);
    if ((neg == 0 || neg == 5) && bad) { snprintf(why, cap, "%s: poison form: %u slots (%u unORed, %u captured), %u clusters, %u kept + slots vs %u sites", name, slots, bare, caps, fix, kept, sites_on); goto done; }
  }
  printf("  %s: off %s on +%zu B; calls v=%u sb=%u s=%u f=%u f16=%u bvh=%u%s\n", name, sha, n1 - n0, calls(on, "g_rx_v("), calls(on, "g_rx_sb("),
         calls(on, "g_rx_s("), calls(on, "g_rx_f("), calls(on, "g_rx_f16_"), calls(on, "g_rx_bvh("), g_metal ? "; metal OK" : "");
  ok = 1;
done:
  free(off); free(off2); free(on); free(on2); free(b);
  return ok;
}
static int run_check(const char *list, int neg) {
  FILE *f = fopen(list, "r");
  if (!f) { fprintf(stderr, "cannot open %s\n", list); return 2; }
  char dir[1024];
  snprintf(dir, sizeof dir, "%s", list);
  char *sl = strrchr(dir, '/');
  if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
  char line[1024];
  unsigned n = 0, bad = 0, negs = 0, caught = 0;
  while (fgets(line, sizeof line, f)) {
    char name[256], sha[80], ks[256];
    if (line[0] == '#' || sscanf(line, "%255s %79s %255s", name, sha, ks) != 3) continue;
    char why[1024];
    n++;
    if (!neg) {
      if (!check_one(dir, name, sha, ks, 0, why, sizeof why)) { printf("FAIL %s\n", why); bad++; }
    } else
      for (int m = 1; m <= 5; m++) {
        negs++;
        if (!check_one(dir, name, sha, ks, m, why, sizeof why)) { caught++; printf("  caught (%d): %.200s\n", m, why); }
        else printf("  MISSED neg %d on %s\n", m, name);
      }
  }
  fclose(f);
  if (neg) {
    if (negs && caught == negs) { printf("readthrough_gpuc --neg: ALL %u/%u wrong expectations failed\n", caught, negs); return 1; }
    printf("readthrough_gpuc --neg: only %u/%u caught\n", caught, negs);
    return 0;
  }
  if (!n) { printf("FAIL: empty list\n"); return 1; }
  printf("readthrough_gpuc: %s %u/%u fixtures\n", bad ? "FAIL" : "PASS", n - bad, n);
  return bad ? 1 : 0;
}
static int run_corpus(const char *dir, const char *golden) {
  FILE *f = fopen(golden, "r");
  if (!f) { fprintf(stderr, "cannot open %s\n", golden); return 2; }
  char line[1024];
  unsigned n = 0, same = 0, diff = 0, refused = 0, with_calls = 0;
  unsigned long long tot[6] = {0}, off_b = 0, on_b = 0;
  static const char *const fn[6] = {"g_rx_v(", "g_rx_sb(", "g_rx_s(", "g_rx_f(", "g_rx_f16_", "g_rx_bvh("};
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
    char *off = msl(b, bytes, 0, &n0, &st), got[65];
    if (off) hexsha(off, n0, got); else snprintf(got, sizeof got, "%s", st);
    if (!strcmp(got, sha)) same++; else { diff++; printf("DIFF %s golden %s now %s\n", name, sha, got); }
    if (off) {
      char *on = msl(b, bytes, 1, &n1, &st);
      if (!on) { refused++; printf("VARIANT %s %s\n", name, st); }
      else {
        unsigned any = 0, c[6];
        for (int k = 0; k < 6; k++) c[k] = calls(on, fn[k]), tot[k] += c[k], any += c[k];
        with_calls += any != 0;
        off_b += n0, on_b += n1;
        printf("CALLS %s %u %u %u %u %u %u %zu %zu\n", name, c[0], c[1], c[2], c[3], c[4], c[5], n0, n1);
        free(on);
      }
    }
    free(off), free(b);
  }
  fclose(f);
  printf("readthrough corpus: %u shaders, flag-off MSL equal %u, differ %u; variant refused %u; shaders with calls %u; calls v=%llu sb=%llu s=%llu f=%llu f16=%llu bvh=%llu; MSL +%.2f%%\n",
         n, same, diff, refused, with_calls, tot[0], tot[1], tot[2], tot[3], tot[4], tot[5], off_b ? 100.0 * ((double)on_b - (double)off_b) / (double)off_b : 0.0);
  return diff || refused ? 1 : 0;
}
// --stats GOLDEN --dir DIR: static site shares over the corpus (sizes (v-c) and scalarisation). Flag-off MSL: SMEM loads
// on the uniform paths (_u/_hu/_d32u) vs not. Desc-form MSL: read-through calls guarded by a hoisted descriptor's clean
// range (reached through findOrCacheMem) vs unguarded (raw pointers, uncached descriptors), per helper.
static unsigned count_re(const char *t, const char *const *pats, size_t np) {
  unsigned n = 0;
  for (size_t k = 0; k < np; k++) n += calls(t, pats[k]);
  return n;
}
static int run_stats(const char *dir, const char *golden) {
  FILE *f = fopen(golden, "r");
  if (!f) { fprintf(stderr, "cannot open %s\n", golden); return 2; }
  static const char *const su[] = {"g_sload1_u(", "g_sload2_u(", "g_sload4_u(", "g_sload1_hu(", "g_sload2_hu(", "g_sload4_hu(", "g_sload1_d32u(", "g_sload2_d32u(", "g_sload4_d32u(",
                                   "g_sbuf1_u(", "g_sbuf2_u(", "g_sbuf4_u(", "g_sbuf1_hu(", "g_sbuf2_hu(", "g_sbuf4_hu("};
  static const char *const sa[] = {"g_sload1", "g_sload2", "g_sload4", "g_sbuf1", "g_sbuf2", "g_sbuf4"};
  char line[1024];
  unsigned long long uni = 0, all = 0, gv = 0, gsb = 0, gf = 0, tv = 0, tsb = 0, tf = 0;
  unsigned long long pslots = 0, pclus = 0, pguard = 0, pkept = 0, pbig = 0, pss = 0;  // POISON-COMPARE form
  unsigned n = 0;
  while (fgets(line, sizeof line, f)) {
    char name[256], sha[80];
    if (sscanf(line, "%255s %79s", name, sha) != 2) continue;
    char path[1400];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    size_t bytes = 0;
    uint8_t *b = slurp(path, &bytes);
    if (!b) continue;
    size_t n0 = 0, n3 = 0;
    const char *st = "";
    char *off = msl(b, bytes, 0, &n0, &st), *dm = off ? msl(b, bytes, 3, &n3, &st) : NULL;
    if (off && dm) {
      n++;
      uni += count_re(off, su, sizeof su / sizeof *su), all += count_re(off, sa, sizeof sa / sizeof *sa);
      for (const char *s = dm; s && *s;) {
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        char l[4096];
        size_t m = len < sizeof l - 1 ? len : sizeof l - 1;
        memcpy(l, s, m), l[m] = 0;
        int g = strstr(l, "> rxbd") || strstr(l, "> rxbbd");
        if (strncmp(l, "__attribute__", 13) && strncmp(l, "inline", 6)) {
          if (strstr(l, "= g_rx_v(")) tv++, gv += g;
          if (strstr(l, "= g_rx_sb(")) tsb++, gsb += g;
          if (strstr(l, "= g_rx_f(") || strstr(l, "= g_rx_f16_")) tf++, gf += g;
        }
        s = e ? e + 1 : NULL;
      }
    }
    size_t n4 = 0;
    char *pm = off ? msl(b, bytes, 4, &n4, &st) : NULL;
    if (pm) {
      PCounts pc = pcounts(pm);
      unsigned sl = pc.slots, cl = pc.fix;
      pss += pc.sslots;
      pslots += sl, pclus += cl, pguard += pc.guarded;
      pkept += pc.kept;
      for (const char *x = pm; (x = strstr(x, "if (rxh_ != 0u) {")); x++) {  // clusters of >= 4 slots: their cold block names rxa3_
        const char *e = strchr(x, '\n'), *h = strstr(x, "rxa3_");
        pbig += h && (!e || h < e);
      }
    }
    free(pm);
    free(off), free(dm), free(b);
  }
  fclose(f);
  printf("  poison form: %llu sites deferred (%llu scalar) into %llu clusters (%.2f slots per cold call; %llu clusters of >= 4), %llu calls kept at the site "
         "(%llu of them behind the rule: vertex-table, dual-lane), deferred share %.1f%%\n", pslots, pss, pclus, pclus ? (double)pslots / (double)pclus : 0.0,
         pbig, pkept, pguard, (pslots + pkept) ? 100.0 * (double)pslots / (double)(pslots + pkept) : 0.0);
  printf("readthrough stats: %u shaders\n  SMEM loads (flag-off MSL; a g_sload*/g_sbuf* line counts once per helper name): uniform paths %llu of %llu (%.1f%%)\n"
         "  read-through calls guarded by a hoisted descriptor (desc form): v %llu/%llu (%.1f%%), sb %llu/%llu (%.1f%%), formatted %llu/%llu (%.1f%%), all %llu/%llu (%.1f%%)\n",
         n, uni, all, all ? 100.0 * (double)uni / (double)all : 0.0, gv, tv, tv ? 100.0 * (double)gv / (double)tv : 0.0, gsb, tsb, tsb ? 100.0 * (double)gsb / (double)tsb : 0.0,
         gf, tf, tf ? 100.0 * (double)gf / (double)tf : 0.0, gv + gsb + gf, tv + tsb + tf, (tv + tsb + tf) ? 100.0 * (double)(gv + gsb + gf) / (double)(tv + tsb + tf) : 0.0);
  return 0;
}
static int run_time(const char *list) {
  FILE *f = fopen(list, "r");
  if (!f) { fprintf(stderr, "cannot open %s\n", list); return 2; }
  char line[1400];
  int bad = 0;
  while (fgets(line, sizeof line, f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (!line[0] || line[0] == '#') continue;
    size_t bytes = 0;
    uint8_t *b = slurp(line, &bytes);
    if (!b) { printf("MISSING %s\n", line); bad = 1; continue; }
    const char *base = strrchr(line, '/');
    base = base ? base + 1 : line;
    double s[5] = {0, 0, 0, 0, 0};
    for (int rx = 0; rx < 5; rx++) {
      if (!strchr(g_forms, '0' + rx)) continue;
      gpuProgram p;
      char w[160];
      if (gpuOpen(b, bytes, &p, w) != GPU_OK) break;
      gpuOptions o;
      memset(&o, 0, sizeof o);
      o.env_resolved = 1;
      o.readthrough = rx >= 3 ? 1u : (uint32_t)rx;
      o.rx_mode = rx == 3 ? RX_M_DESC : rx == 4 ? RX_M_POISON : 0u;
      gpuResult r;
      memset(&r, 0, sizeof r);
      struct timespec t0, t1;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      gpuErr e = gpuCompile(&p, &o, &r);
      clock_gettime(CLOCK_MONOTONIC, &t1);
      s[rx] = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
      if (e != GPU_OK || !r.bytes) { printf("FAIL %s rx=%d %.200s\n", base, rx, r.why); bad = 1; continue; }
      const char *od = getenv("OUTDIR");
      if (od) {
        char op[1600];
        snprintf(op, sizeof op, "%s/%s.%d.metallib", od, base, rx);
        FILE *of = fopen(op, "wb");
        if (of) { fwrite(r.lib, 1, r.bytes, of); fclose(of); }
      }
      gpuFree(&r);
    }
    printf("TIME %s front off %.3f s on %.3f s ratio %.3f", base, s[0], s[1], s[0] > 0 ? s[1] / s[0] : 0.0);
    if (strchr(g_forms, '4')) printf(" poison %.3f s ratio %.3f", s[4], s[0] > 0 ? s[4] / s[0] : 0.0);
    printf("\n");
    fflush(stdout);
    free(b);
  }
  fclose(f);
  return bad;
}
// One pipeline: PS then geometry (MS when hdr.kind == 1) with the precompile options; rx: 0 off, 1 on, 2 poison, 3 on + inline,
// 4 poison + inline (the forms gfx builds; rtInlineRetry adds SHADER_OPT_READTHROUGH_INLINE).
static int pipe_build(const uint8_t *h, const uint8_t *g, size_t ng, const uint8_t *ps, size_t nps, int rx, size_t ir[2], char *why, size_t cap) {
  uint32_t kind, um, smk;
  memcpy(&kind, h + 4, 4), memcpy(&um, h + 8, 4), memcpy(&smk, h + 12, 4);
  uint32_t base = shaderResolveFlags(SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | SHADER_OPT_ENV_RESOLVED | (rx ? SHADER_OPT_READTHROUGH : 0u));
  if (rx == 2 || rx == 4) base |= SHADER_OPT_READTHROUGH_POISON;
  if (rx >= 3) base |= SHADER_OPT_READTHROUGH_INLINE;  // the inline retry
  ShaderCompileOpts popt = {.flags = base | SHADER_OPT_COMPACT_ATTRS, .target_uint_mask = um, .target_sint_mask = smk};
  ShaderOutput so[2];
  memset(so, 0, sizeof so);
  if (shaderCompile(ps, nps, &popt, &so[1]) != SHADER_OK) { snprintf(why, cap, "PS rx=%d: %s", rx, so[1].why); return 0; }
  ShaderCompileOpts vopt = {.flags = base | SHADER_OPT_COMPACT_ATTRS, .extra_attr_mask = so[1].reflect.attr_read_a, .extra_attr_l_mask = so[1].reflect.attr_read_l,
                            .extra_attr_h_mask = so[1].reflect.attr_read_h, .attr_width_a = so[1].reflect.attr_width_a};
  ShaderErr e = shaderCompile(g, ng, &vopt, &so[0]);
  int ok = e == SHADER_OK && so[0].reflect.stage == (kind == 1u ? SHADER_STAGE_MESH : SHADER_STAGE_VERTEX);
  if (!ok) snprintf(why, cap, "%s rx=%d: %s", kind == 1u ? "MS" : "VS", rx, so[0].why);
  ir[0] = so[0].ir_len, ir[1] = so[1].ir_len;
  shaderFree(&so[0]), shaderFree(&so[1]);
  return ok;
}
static int run_pipelines(const char *list) {
  FILE *f = fopen(list, "r");
  if (!f) { fprintf(stderr, "cannot open %s\n", list); return 2; }
  char dir[1024], line[1024];
  snprintf(dir, sizeof dir, "%s", list);
  char *sl = strrchr(dir, '/');
  if (sl) *sl = 0;
  unsigned n = 0, bad = 0;
  while (fgets(line, sizeof line, f)) {
    char a[256], b[256], c[256], pa[1400], pb[1400], pc[1400];
    if (line[0] == '#' || sscanf(line, "%255s %255s %255s", a, b, c) != 3) continue;
    snprintf(pa, sizeof pa, "%s/%s", dir, a), snprintf(pb, sizeof pb, "%s/%s", dir, b), snprintf(pc, sizeof pc, "%s/%s", dir, c);
    size_t nh = 0, ng = 0, np = 0;
    uint8_t *h = slurp(pa, &nh), *g = slurp(pb, &ng), *ps = slurp(pc, &np);
    n++;
    size_t ir[5][2] = {{0}};
    char why[512] = "";
    int ok = h && g && ps && nh == 496;
    for (int rx = 0; ok && rx < 5; rx++) ok = pipe_build(h, g, ng, ps, np, rx, ir[rx], why, sizeof why);
    if (ok && ir[3][0] == ir[1][0]) { ok = 0; snprintf(why, sizeof why, "inline geometry stage equals the noinline one"); }
    if (ok && ir[2][0] == ir[1][0]) { ok = 0; snprintf(why, sizeof why, "poison geometry stage equals the bitmap one"); }
    for (int rx = 1; ok && rx < 5; rx++)
      if (ir[rx][0] == ir[0][0]) { ok = 0; snprintf(why, sizeof why, "checked form %d geometry stage equals flag-off", rx); }
    printf("  %s: %s geometry AIR off %zu on %zu poison %zu inline %zu poison+inline %zu; pixel off %zu on %zu poison %zu%s%s\n", a, ok ? "OK" : "FAIL", ir[0][0], ir[1][0],
           ir[2][0], ir[3][0], ir[4][0], ir[0][1], ir[1][1], ir[2][1], ok ? "" : ": ", ok ? "" : why);
    bad += !ok;
    free(h), free(g), free(ps);
  }
  fclose(f);
  printf("readthrough_gpuc pipelines: %s %u/%u\n", bad || !n ? "FAIL" : "PASS", n - bad, n);
  return bad || !n;
}
// --cache-guard FIXTURE: the tool never touches the game's own cache tree. The guard classifies paths; a child given an XNATIVE_CACHE_DIR inside that
// tree is refused (rc 2) before compiling; this run (XNATIVE_CACHE_DIR unset or a folder of its own) compiles FIXTURE into its own cache, and the
// mtime and number of entries of the game's metallib folder stay the same.
extern char **environ;
static unsigned dir_count(const char *d) {
  char cmd[1200];
  snprintf(cmd, sizeof cmd, "/bin/ls -1 '%s' 2>/dev/null | /usr/bin/wc -l", d);
  FILE *p = popen(cmd, "r");
  unsigned n = 0;
  if (p) { if (fscanf(p, "%u", &n) != 1) n = 0; pclose(p); }
  return n;
}
static int run_cache_guard(const char *self, const char *fixture) {
  const char *mine = getenv("XNATIVE_CACHE_DIR");
  char prod[PATH_MAX], pm[PATH_MAX + 32], low[PATH_MAX + 32], own[1100];
  int bad = 0;
  if (!xnRepoPath(prod, sizeof prod, "caches/xnative")) snprintf(prod, sizeof prod, "/tmp/caches/xnative");
  snprintf(pm, sizeof pm, "%s/metallib", prod);
  snprintf(low, sizeof low, "%s/x", prod);
  for (char *q = low; *q; q++) if (*q >= 'a' && *q <= 'z') *q = (char)(*q - 'a' + 'A');
  const struct { const char *p; int want; } cls[] = {{prod, 1}, {pm, 1}, {low, 1}, {"/tmp/xn-lane-cache", 0}, {mine ? mine : "", 0}};
  for (size_t k = 0; k < sizeof cls / sizeof *cls; k++)
    if (xnCacheIsProd(cls[k].p) != cls[k].want) { printf("  FAIL classify '%s': want %d\n", cls[k].p, cls[k].want); bad++; }
  if (!mine || !*mine || xnCacheIsProd(mine)) { printf("  FAIL this run's XNATIVE_CACHE_DIR '%s'\n", mine ? mine : "(unset)"); bad++; }
  // the child: XNATIVE_CACHE_DIR = the production tree -> refused before any compile
  char env0[1200];
  snprintf(env0, sizeof env0, "XNATIVE_CACHE_DIR=%s", prod);
  size_t ne = 0;
  while (environ[ne]) ne++;
  char **env = calloc(ne + 2, sizeof *env);
  size_t m = 0;
  for (size_t k = 0; k < ne; k++) if (strncmp(environ[k], "XNATIVE_CACHE_DIR=", 18)) env[m++] = environ[k];
  env[m++] = env0;
  char *const argv[] = {(char *)self, "--time", (char *)fixture, NULL};
  pid_t pid;
  int st = 0;
  struct stat s0, s1;
  int have0 = stat(pm, &s0) == 0;
  unsigned n0 = dir_count(pm);
  if (posix_spawn(&pid, self, NULL, NULL, argv, env) != 0 || waitpid(pid, &st, 0) != pid) { printf("  FAIL spawn\n"); bad++; }
  else if (!WIFEXITED(st) || WEXITSTATUS(st) != 2) { printf("  FAIL child with the production XNATIVE_CACHE_DIR: status %d (want exit 2)\n", st); bad++; }
  free(env);
  // this run compiles the fixture: into its own cache only
  size_t n = 0;
  FILE *f = fopen(fixture, "rb");
  uint8_t *code = NULL;
  if (f) { fseek(f, 0, SEEK_END); n = (size_t)ftell(f); fseek(f, 0, SEEK_SET); code = malloc(n); if (fread(code, 1, n, f) != n) n = 0; fclose(f); }
  ShaderCompileOpts o = {.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH};
  ShaderOutput so;
  memset(&so, 0, sizeof so);
  if (!n || shaderCompile(code, n, &o, &so) != SHADER_OK) { printf("  FAIL compile %s: %s\n", fixture, so.why); bad++; }
  shaderFree(&so), free(code);
  snprintf(own, sizeof own, "%s/metallib", mine ? mine : "");
  if (!dir_count(own)) { printf("  FAIL nothing cached in %s\n", own); bad++; }
  int have1 = stat(pm, &s1) == 0;
  if (have0 != have1 || (have0 && (s0.st_mtimespec.tv_sec != s1.st_mtimespec.tv_sec || s0.st_mtimespec.tv_nsec != s1.st_mtimespec.tv_nsec)) || dir_count(pm) != n0) {
    printf("  FAIL the production metallib dir changed\n"); bad++;
  }
  printf("readthrough_gpuc cache-guard: %s (own cache %s, %u entries)\n", bad ? "FAIL" : "PASS", own, dir_count(own));
  return bad ? 1 : 0;
}
int main(int argc, char **argv) {
  if (xnCacheGuard("test_readthrough_gpuc")) return 2;  // never the production cache tree (metal.c's default)
  if (argc == 3 && !strcmp(argv[1], "--cache-guard")) return run_cache_guard(argv[0], argv[2]);
  const char *list = NULL, *golden = NULL, *dir = NULL, *tl = NULL;
  int neg = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--check") && i + 1 < argc) list = argv[++i];
    else if (!strcmp(argv[i], "--corpus") && i + 1 < argc) golden = argv[++i];
    else if (!strcmp(argv[i], "--dir") && i + 1 < argc) dir = argv[++i];
    else if (!strcmp(argv[i], "--time") && i + 1 < argc) tl = argv[++i];
    else if (!strcmp(argv[i], "--pipelines") && i + 1 < argc) return run_pipelines(argv[++i]);
    else if (!strcmp(argv[i], "--stats") && i + 1 < argc) { g_stats = argv[++i]; }
    else if (!strcmp(argv[i], "--neg")) neg = 1;
    else if (!strcmp(argv[i], "--metal")) g_metal = 1;
    else if (!strcmp(argv[i], "--forms") && i + 1 < argc) g_forms = argv[++i];
    else { fprintf(stderr, "usage: %s --check LIST [--neg] [--metal] | --corpus GOLDEN --dir DIR | --time LIST\n", argv[0]); return 2; }
  }
  if (list) return run_check(list, neg);
  if (g_stats && dir) return run_stats(dir, g_stats);
  if (golden && dir) return run_corpus(dir, golden);
  if (tl) return run_time(tl);
  fprintf(stderr, "usage: %s --check LIST [--neg] [--metal] | --corpus GOLDEN --dir DIR | --time LIST\n", argv[0]);
  return 2;
}
