// Check shader cache freshness, worklist priority and the keys shared by the runtime and precompiler without a device.
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE

#include "gfx.h"         // gfxWorklistPrecompile
#include "gfx_front.h"
#include "shader.h"

// gfx_pso.c (declared in gfx_internal.h): the disk stage-cache key scKeyPath names files by.
void gfxStageCacheKeyHex(char out_hex[65], ShaderStage want, const ShaderCompileOpts *opt,
                         const char *toolchain_ver, const void *code, size_t len);

void gfxPsoSetGuestHashes(ExecPipelineDesc *e, const void *const blob[3], const size_t len[3]);
void gfxPsoSetMscAbis(ExecPipelineDesc *e, int is_compute, const void *const abi[3], const uint32_t abi_bytes[3]);
uint64_t gfxHash(const void *, size_t);

#include <dirent.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...) do { \
  if (cond) { g_pass++; } else { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } \
} while (0)

static char g_root[256];

static void rmTree(const char *path) {
  DIR *d = opendir(path);
  if (!d) { unlink(path); return; }
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    char sub[1024];
    snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
    struct stat st;
    if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode)) rmTree(sub);
    else unlink(sub);
  }
  closedir(d);
  rmdir(path);
}
static void cleanup(void) { if (g_root[0]) rmTree(g_root); }

static void newDir(char *out, size_t cap, const char *name) {
  snprintf(out, cap, "%s/%s", g_root, name);
  mkdir(out, 0755);
}
static void writeFile(const char *path, const char *data, size_t n, const char *mode) {
  FILE *f = fopen(path, mode);
  if (!f) { fprintf(stderr, "cannot write %s\n", path); exit(2); }
  if (n) fwrite(data, 1, n, f);
  fclose(f);
}
static void writeIn(const char *dir, const char *name, const char *data, size_t n) {
  char p[1024]; snprintf(p, sizeof p, "%s/%s", dir, name);
  writeFile(p, data, n, "wb");
}
static char *readAll(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  char *b = malloc((size_t)n + 1);
  size_t got = fread(b, 1, (size_t)n, f);
  b[got] = '\0';
  fclose(f);
  return b;
}
static int fileExists(const char *path) { struct stat st; return stat(path, &st) == 0; }
static const char *base(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }

// Rewrites the stamp, replacing the value of `key` (a string or number token) with `val` (raw JSON text).
static void mutateStamp(const char *dir, const char *key, const char *val) {
  char p[1024]; snprintf(p, sizeof p, "%s/precompile_stamp.json", dir);
  char *s = readAll(p);
  char needle[96]; snprintf(needle, sizeof needle, "\"%s\": ", key);
  char *k = s ? strstr(s, needle) : NULL;
  if (!k) { fprintf(stderr, "stamp key %s missing\n", key); exit(2); }
  char *v = k + strlen(needle);
  char *e = v;
  if (*e == '"') { e++; while (*e && *e != '"') e++; e++; }
  else while (*e && *e != ',' && *e != '\n' && *e != '}') e++;
  size_t out_n = (size_t)(v - s) + strlen(val) + strlen(e) + 1;
  char *o = malloc(out_n);
  snprintf(o, out_n, "%.*s%s%s", (int)(v - s), s, val, e);
  writeFile(p, o, strlen(o), "wb");
  free(o);
  free(s);
}

static const char WL[] = "XNW1-not-parsed-by-the-check";

typedef struct { int n; XnPrecompilePhase ph[64]; uint32_t last_done; int monotonic; } Rec;
static void recCb(const XnPrecompileProgress *p, void *ud) {
  Rec *r = ud;
  if (r->n < 64) r->ph[r->n] = p->phase;
  if (p->done < r->last_done) r->monotonic = 0;
  r->last_done = p->done;
  r->n++;
}

typedef void (*SetHashFn)(ExecPipelineDesc *, const void *const[3], const size_t[3]);
typedef void (*SetAbiFn)(ExecPipelineDesc *, int, const void *const[3], const uint32_t[3]);
static void oracleHashes(ExecPipelineDesc *e, const void *const b[3], const size_t n[3]) {
  for (int i = 0; i < 3; i++) if (b[i] && n[i]) e->guest_hash[i] = gfxHash(b[i], n[i]);
}
static void oracleAbis(ExecPipelineDesc *e, int cs, const void *const a[3], const uint32_t ab[3]) {
  e->geom_msc_abi = cs ? NULL : a[0];
  e->geom_msc_abi_bytes = cs ? 0 : ab[0];
  e->msc_abi = NULL; e->msc_abi_bytes = 0u;
  if (cs) { if (a[2] && ab[2] > 0u) { e->msc_abi = a[2]; e->msc_abi_bytes = ab[2]; } }
  else if (a[1] && ab[1] > 0u) { e->msc_abi = a[1]; e->msc_abi_bytes = ab[1]; }
}
// Mutants.
static void mHashNone(ExecPipelineDesc *e, const void *const b[3], const size_t n[3]) { (void)e; (void)b; (void)n; }
static void mHashSwapGP(ExecPipelineDesc *e, const void *const b[3], const size_t n[3]) {
  oracleHashes(e, b, n); uint64_t t = e->guest_hash[0]; e->guest_hash[0] = e->guest_hash[1]; e->guest_hash[1] = t;
}
static void mHashCsInSlot0(ExecPipelineDesc *e, const void *const b[3], const size_t n[3]) {
  oracleHashes(e, b, n); if (b[2] && n[2]) { e->guest_hash[0] = e->guest_hash[2]; e->guest_hash[2] = 0; }
}
static void mHashNoLenGuard(ExecPipelineDesc *e, const void *const b[3], const size_t n[3]) {
  for (int i = 0; i < 3; i++) if (b[i]) e->guest_hash[i] = gfxHash(b[i], n[i]);
}
static void mHashTruncLen(ExecPipelineDesc *e, const void *const b[3], const size_t n[3]) {
  for (int i = 0; i < 3; i++) if (b[i] && n[i]) e->guest_hash[i] = gfxHash(b[i], n[i] - 1);
}
static void mAbiNone(ExecPipelineDesc *e, int cs, const void *const a[3], const uint32_t ab[3]) {
  (void)e; (void)cs; (void)a; (void)ab;
}
static void mAbiNoBytesGuard(ExecPipelineDesc *e, int cs, const void *const a[3], const uint32_t ab[3]) {
  oracleAbis(e, cs, a, ab);
  const int k = cs ? 2 : 1;
  if (a[k]) { e->msc_abi = a[k]; e->msc_abi_bytes = ab[k]; }
}
static void mAbiGeomOnCompute(ExecPipelineDesc *e, int cs, const void *const a[3], const uint32_t ab[3]) {
  oracleAbis(e, cs, a, ab); if (cs) { e->geom_msc_abi = a[0]; e->geom_msc_abi_bytes = ab[0]; }
}
static void mAbiPixelFromGeom(ExecPipelineDesc *e, int cs, const void *const a[3], const uint32_t ab[3]) {
  oracleAbis(e, cs, a, ab); if (!cs && a[0]) { e->msc_abi = a[0]; e->msc_abi_bytes = ab[0]; }
}
static void mAbiComputeFromPixel(ExecPipelineDesc *e, int cs, const void *const a[3], const uint32_t ab[3]) {
  oracleAbis(e, cs, a, ab); if (cs) { e->msc_abi = a[1]; e->msc_abi_bytes = ab[1]; }
}

// Every combination of present / empty / absent stage blobs and ABIs, compute and graphics, starting from a desc
// pre-filled with junk (the helpers must only write what the oracle writes). Returns the mismatch count.
static int keyChecks(SetHashFn fh, SetAbiFn fa, int verbose) {
  static const uint8_t b0[] = "DXBC-vertex-or-mesh-container-0123456789", b1[] = "DXBC-pixel-container-abcdefgh";
  static const uint8_t b2[] = "DXBC-compute-container-zyxwvut-98765";
  static const uint8_t a0[64] = {1}, a1[64] = {2}, a2[64] = {3};
  const void *const B[3] = {b0, b1, b2};
  const size_t N[3] = {sizeof b0, sizeof b1, sizeof b2};
  const void *const A[3] = {a0, a1, a2};
  const uint32_t AB[3] = {sizeof a0, sizeof a1, sizeof a2};
  int bad = 0;
  for (unsigned m = 0; m < 27u; m++) {   // per stage: 0 absent, 1 present, 2 non-NULL but empty
    const void *bl[3]; size_t ln[3]; const void *ab[3]; uint32_t abb[3];
    unsigned mm = m;
    for (int i = 0; i < 3; i++, mm /= 3u) {
      const unsigned k = mm % 3u;
      bl[i] = k ? B[i] : NULL; ln[i] = k == 1u ? N[i] : 0u;
      ab[i] = k ? A[i] : NULL; abb[i] = k == 1u ? AB[i] : 0u;
    }
    for (int cs = 0; cs < 2; cs++) {
      ExecPipelineDesc want, got;
      memset(&want, 0x5a, sizeof want); memset(&got, 0x5a, sizeof got);
      oracleHashes(&want, bl, ln); fh(&got, bl, ln);
      oracleAbis(&want, cs, ab, abb); fa(&got, cs, ab, abb);
      int ok = !memcmp(want.guest_hash, got.guest_hash, sizeof want.guest_hash) &&
               want.geom_msc_abi == got.geom_msc_abi && want.geom_msc_abi_bytes == got.geom_msc_abi_bytes &&
               want.msc_abi == got.msc_abi && want.msc_abi_bytes == got.msc_abi_bytes;
      if (!ok) { bad++; if (verbose) fprintf(stderr, "FAIL 18 key helper combo m=%u cs=%d\n", m, cs); }
    }
  }
  // Absolute anchor (independent of the oracle sharing gfxHash): a present stage's hash is non-zero and differs per
  // container, an absent one stays as it was.
  { ExecPipelineDesc e; memset(&e, 0, sizeof e);
    const void *bl[3] = {b0, b1, NULL}; const size_t ln[3] = {sizeof b0, sizeof b1, 0};
    fh(&e, bl, ln);
    if (!e.guest_hash[0] || !e.guest_hash[1] || e.guest_hash[0] == e.guest_hash[1] || e.guest_hash[2]) {
      bad++; if (verbose) fprintf(stderr, "FAIL 18 key helper anchor\n");
    } }
  return bad;
}

static int negControl(void) {
  struct { const char *name; SetHashFn h; SetAbiFn a; } mut[] = {
    {"no guest hashes (pre-R86-36 wlWorker)", mHashNone, gfxPsoSetMscAbis},
    {"geometry/pixel hashes swapped", mHashSwapGP, gfxPsoSetMscAbis},
    {"compute hash in slot 0", mHashCsInSlot0, gfxPsoSetMscAbis},
    {"hash empty blobs", mHashNoLenGuard, gfxPsoSetMscAbis},
    {"hash a truncated blob", mHashTruncLen, gfxPsoSetMscAbis},
    {"no MSC ABIs (pre-R86-36 wlWorker)", gfxPsoSetGuestHashes, mAbiNone},
    {"ABI without bytes guard", gfxPsoSetGuestHashes, mAbiNoBytesGuard},
    {"geom ABI on compute", gfxPsoSetGuestHashes, mAbiGeomOnCompute},
    {"pixel ABI from geometry", gfxPsoSetGuestHashes, mAbiPixelFromGeom},
    {"compute ABI from pixel", gfxPsoSetGuestHashes, mAbiComputeFromPixel},
  };
  unsigned n = sizeof mut / sizeof mut[0], caught = 0;
  for (unsigned i = 0; i < n; i++) {
    int bad = keyChecks(mut[i].h, mut[i].a, 0);
    printf("  mutant %-42s %s (%d mismatches)\n", mut[i].name, bad ? "caught" : "MISSED", bad);
    caught += bad ? 1u : 0u;
  }
  if (caught == n) { printf("NEG CONTROL DETECTED ALL %u/%u\n", caught, n); return 1; }
  printf("NEG CONTROL MISSED %u/%u\n", n - caught, n);
  return 0;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) return negControl();
  snprintf(g_root, sizeof g_root, "/tmp/xn_test_auto_pc.XXXXXX");
  if (!mkdtemp(g_root)) { perror("mkdtemp"); return 2; }
  atexit(cleanup);
  // The fingerprint covers these: keep the run hermetic.
  unsetenv("XNATIVE_GPUC2"); unsetenv("XNATIVE_MSC_CS"); unsetenv("XNATIVE_MSC_PS");
  unsetenv("XNATIVE_MSC_VS"); unsetenv("XNATIVE_MSC_MESH");

  XnPrecompileCheck c;
  char d[512];

  // 0. args
  CHECK(gfxPrecompileCheck(NULL, NULL, &c) == -1, "NULL cache_dir must fail");
  CHECK(gfxPrecompileCheck("", NULL, &c) == -1, "empty cache_dir must fail");
  CHECK(gfxPrecompileCheck("/tmp", NULL, NULL) == -1, "NULL out must fail");

  // 1. empty cache dir
  newDir(d, sizeof d, "empty");
  CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_NO_WORKLIST, "1 empty dir -> NO_WORKLIST (got %d)", c.need);
  CHECK(c.worklist_path[0] == '\0' && c.worklist_bytes == 0, "1 no worklist path");
  CHECK(strlen(c.cur_gpuc_id) == 64 && strlen(c.cur_fp) == 64 && c.cur_msc_id[0], "1 current identity filled");
  CHECK(c.cur_stage_ver == gfxStageCacheVersion() && c.cur_stage_ver != 0, "1 cur_stage_ver");

  // 2. 0-byte worklist.xnw (and a directory masquerading as worklist_prewarm.xnw)
  newDir(d, sizeof d, "zero");
  writeIn(d, "worklist.xnw", "", 0);
  { char p[1024]; snprintf(p, sizeof p, "%s/worklist_prewarm.xnw", d); mkdir(p, 0755); }
  CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_NO_WORKLIST, "2 zero-byte -> NO_WORKLIST (got %d)", c.need);

  // 3. non-empty worklist.xnw, no stamp
  newDir(d, sizeof d, "nostamp");
  writeIn(d, "worklist.xnw", WL, sizeof WL);
  CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_NO_STAMP, "3 -> NO_STAMP (got %d)", c.need);
  CHECK(!strcmp(base(c.worklist_path), "worklist.xnw"), "3 selects worklist.xnw (got %s)", c.worklist_path);
  CHECK(c.worklist_bytes == sizeof WL, "3 worklist_bytes");
  CHECK(!strcmp(base(c.stamp_path), "precompile_stamp.json"), "3 stamp_path");

  // The full session worklist takes priority over both alternatives.
  writeIn(d, "worklist_prewarm.xnw", WL, 7);
  writeIn(d, "worklist_combined.xnw", WL, 9);
  CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && !strcmp(base(c.worklist_path), "worklist.xnw"),
        "4 selects worklist.xnw over worklist_prewarm.xnw (got %s)", c.worklist_path);
  CHECK(c.worklist_bytes == sizeof WL, "4 worklist.xnw bytes");
  // 4b. fallbacks: prewarm, then combined (a 0-byte worklist.xnw is not a candidate)
  { char d4[512]; newDir(d4, sizeof d4, "fallback");
    writeIn(d4, "worklist.xnw", "", 0);
    writeIn(d4, "worklist_combined.xnw", WL, 9);
    CHECK(gfxPrecompileCheck(d4, NULL, &c) == 0 && !strcmp(base(c.worklist_path), "worklist_combined.xnw") &&
          c.worklist_bytes == 9, "4b only combined -> combined (got %s)", c.worklist_path);
    writeIn(d4, "worklist_prewarm.xnw", WL, 7);
    CHECK(gfxPrecompileCheck(d4, NULL, &c) == 0 && !strcmp(base(c.worklist_path), "worklist_prewarm.xnw") &&
          c.worklist_bytes == 7, "4b prewarm over combined, empty worklist.xnw skipped (got %s)", c.worklist_path);
    writeIn(d4, "worklist.xnw", WL, 3);
    CHECK(gfxPrecompileCheck(d4, NULL, &c) == 0 && !strcmp(base(c.worklist_path), "worklist.xnw") && c.worklist_bytes == 3,
          "4b worklist.xnw wins even when smaller (got %s)", c.worklist_path); }

  // 5. override wins; a missing/empty override falls back
  char ov[1024]; snprintf(ov, sizeof ov, "%s/custom.xnw", g_root);
  writeFile(ov, WL, 5, "wb");
  CHECK(gfxPrecompileCheck(d, ov, &c) == 0 && !strcmp(c.worklist_path, ov), "5 override selected (got %s)", c.worklist_path);
  CHECK(gfxPrecompileCheck(d, "", &c) == 0 && !strcmp(base(c.worklist_path), "worklist.xnw"), "5 empty override ignored");
  { char miss[1024]; snprintf(miss, sizeof miss, "%s/missing.xnw", g_root);
    CHECK(gfxPrecompileCheck(d, miss, &c) == 0 && !strcmp(base(c.worklist_path), "worklist.xnw"), "5 missing override falls back"); }

  // 6. valid stamp for the current build -> FRESH
  newDir(d, sizeof d, "fresh");
  writeIn(d, "worklist.xnw", WL, sizeof WL);
  CHECK(gfxPrecompileWriteStamp(d, "x/worklist.xnw", sizeof WL, 3, 2, 1, 0) == 1, "6 write stamp");
  CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_FRESH, "6 -> FRESH (got %d)", c.need);
  CHECK(!strcmp(c.prev_gpuc_id, c.cur_gpuc_id) && !strcmp(c.prev_msc_id, c.cur_msc_id) &&
        !strcmp(c.prev_fp, c.cur_fp) && c.prev_stage_ver == c.cur_stage_ver, "6 prev_* == cur_*");
  { char tmpl[1024]; snprintf(tmpl, sizeof tmpl, "%s/precompile_stamp.json", d);
    char *s = readAll(tmpl);
    CHECK(s && strstr(s, "\"expected_count\": 3") && strstr(s, "\"compiled_count\": 2") && strstr(s, "\"refused_count\": 1") &&
          strstr(s, "\"failed_count\": 0") && strstr(s, "\"worklist_bytes\"") && strstr(s, "\"worklist_path\": \"x/worklist.xnw\""),
          "6 stamp carries counts + worklist fields");
    free(s);
    DIR *dd = opendir(d); struct dirent *e; int tmps = 0;
    while ((e = readdir(dd)) != NULL) if (strstr(e->d_name, ".tmp.")) tmps++;
    closedir(dd);
    CHECK(tmps == 0, "6 no temp file left behind"); }
  { char g[65], m[65], f[65]; uint32_t v = 0; char sp[1024];
    snprintf(sp, sizeof sp, "%s/precompile_stamp.json", d);
    CHECK(gfxPrecompileReadStamp(sp, g, m, f, &v) == 1 && v == c.cur_stage_ver && !strcmp(f, c.cur_fp), "6 read roundtrip"); }

  // 7. worklist growth alone never invalidates
  { char p[1024]; snprintf(p, sizeof p, "%s/worklist.xnw", d); writeFile(p, WL, sizeof WL, "ab"); }
  CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_FRESH && c.worklist_bytes == 2 * sizeof WL,
        "7 appended worklist still FRESH (got %d)", c.need);
  writeIn(d, "worklist_prewarm.xnw", WL, 3);
  CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_FRESH, "7 new prewarm worklist still FRESH");

  // A stamp for a lower priority worklist does not cover worklist.xnw.
  { char d7[512]; newDir(d7, sizeof d7, "wl_cover");
    char pw[1024]; snprintf(pw, sizeof pw, "%s/worklist_prewarm.xnw", d7);
    writeIn(d7, "worklist_prewarm.xnw", WL, 7);
    CHECK(gfxPrecompileWriteStamp(d7, pw, 7, 2821, 2820, 1, 0) == 1, "7b write prewarm stamp");
    CHECK(gfxPrecompileCheck(d7, NULL, &c) == 0 && c.need == XN_PC_FRESH, "7b prewarm stamp, only prewarm -> FRESH (got %d)", c.need);
    writeIn(d7, "worklist.xnw", WL, sizeof WL);
    CHECK(gfxPrecompileCheck(d7, NULL, &c) == 0 && c.need == XN_PC_STALE_WORKLIST && !strcmp(base(c.worklist_path), "worklist.xnw"),
          "7b prewarm stamp + worklist.xnw -> STALE_WORKLIST on worklist.xnw (got %d %s)", c.need, c.worklist_path);
    CHECK(strstr(c.reason, "worklist_prewarm.xnw") && strstr(c.reason, "worklist.xnw is preferred"), "7b reason (%s)", c.reason);
    CHECK(!strcmp(c.prev_gpuc_id, c.cur_gpuc_id), "7b identity still parsed");
    // an explicit override is the caller's choice: no coverage rule
    { char ov7[1024]; snprintf(ov7, sizeof ov7, "%s/custom7.xnw", g_root); writeFile(ov7, WL, 5, "wb");
      CHECK(gfxPrecompileCheck(d7, ov7, &c) == 0 && c.need == XN_PC_FRESH, "7b override -> FRESH (got %d)", c.need); }
    // compiler staleness is reported first (it precompiles the picked worklist anyway)
    mutateStamp(d7, "gpuc_build_id", "\"1111111111111111111111111111111111111111111111111111111111111111\"");
    CHECK(gfxPrecompileCheck(d7, NULL, &c) == 0 && c.need == XN_PC_STALE_COMPILER, "7b stale compiler wins (got %d)", c.need);
    // combined stamp: also stale; a worklist.xnw stamp: FRESH, also after growth
    char cb[1024]; snprintf(cb, sizeof cb, "%s/worklist_combined.xnw", d7);
    CHECK(gfxPrecompileWriteStamp(d7, cb, 9, 1, 1, 0, 0) == 1, "7b write combined stamp");
    CHECK(gfxPrecompileCheck(d7, NULL, &c) == 0 && c.need == XN_PC_STALE_WORKLIST, "7b combined stamp -> STALE_WORKLIST (got %d)", c.need);
    char wl7[1024]; snprintf(wl7, sizeof wl7, "%s/worklist.xnw", d7);
    CHECK(gfxPrecompileWriteStamp(d7, wl7, sizeof WL, 1, 1, 0, 0) == 1, "7b write worklist.xnw stamp");
    CHECK(gfxPrecompileCheck(d7, NULL, &c) == 0 && c.need == XN_PC_FRESH, "7b worklist.xnw stamp -> FRESH (got %d)", c.need);
    writeFile(wl7, WL, sizeof WL, "ab"); writeFile(wl7, WL, sizeof WL, "ab");
    CHECK(gfxPrecompileCheck(d7, NULL, &c) == 0 && c.need == XN_PC_FRESH && c.worklist_bytes == 3 * sizeof WL,
          "7b tripled worklist.xnw still FRESH (got %d)", c.need);
    // a stamp naming an unknown / foreign path (moved cache, override) is not second-guessed
    CHECK(gfxPrecompileWriteStamp(d7, "/elsewhere/custom.xnw", 5, 1, 1, 0, 0) == 1, "7b write foreign stamp");
    CHECK(gfxPrecompileCheck(d7, NULL, &c) == 0 && c.need == XN_PC_FRESH, "7b foreign path -> FRESH (got %d)", c.need);
    // a stamp written from another cache dir but naming worklist_prewarm.xnw: basename decides
    CHECK(gfxPrecompileWriteStamp(d7, "/old/cache/worklist_prewarm.xnw", 7, 1, 1, 0, 0) == 1, "7b write moved stamp");
    CHECK(gfxPrecompileCheck(d7, NULL, &c) == 0 && c.need == XN_PC_STALE_WORKLIST, "7b moved prewarm stamp -> STALE_WORKLIST (got %d)", c.need);
    // an over-long worklist_path is treated as absent (FRESH), never as a parse failure
    { char longp[1400]; memset(longp, 'a', sizeof longp - 1); longp[sizeof longp - 1] = '\0';
      memcpy(longp + sizeof longp - 1 - strlen("/worklist_prewarm.xnw"), "/worklist_prewarm.xnw", strlen("/worklist_prewarm.xnw"));
      CHECK(gfxPrecompileWriteStamp(d7, longp, 7, 1, 1, 0, 0) == 1, "7b write long-path stamp");
      CHECK(gfxPrecompileCheck(d7, NULL, &c) == 0 && c.need == XN_PC_FRESH, "7b over-long path -> FRESH (got %d)", c.need); } }

  // 8-11. each identity field invalidates on its own
  static const struct { const char *key, *val; } muts[] = {
    {"gpuc_build_id", "\"1111111111111111111111111111111111111111111111111111111111111111\""},
    {"msc_build_id", "\"2222222222222222222222222222222222222222222222222222222222222222\""},
    {"stage_cache_ver", "99999"},
    {"auto_fingerprint", "\"3333333333333333333333333333333333333333333333333333333333333333\""},
  };
  for (int i = 0; i < 4; i++) {
    char name[32]; snprintf(name, sizeof name, "mut%d", i);
    newDir(d, sizeof d, name);
    writeIn(d, "worklist.xnw", WL, sizeof WL);
    gfxPrecompileWriteStamp(d, "worklist.xnw", sizeof WL, 1, 1, 0, 0);
    mutateStamp(d, muts[i].key, muts[i].val);
    CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_STALE_COMPILER, "%d %s -> STALE (got %d)", 8 + i, muts[i].key, c.need);
    if (i == 0) CHECK(!strncmp(c.prev_gpuc_id, "11111111", 8) && !strcmp(c.prev_msc_id, c.cur_msc_id), "8 prev_gpuc_id populated");
    if (i == 1) CHECK(!strncmp(c.prev_msc_id, "22222222", 8) && !strcmp(c.prev_gpuc_id, c.cur_gpuc_id), "9 prev_msc_id populated");
    if (i == 2) CHECK(c.prev_stage_ver == 99999u, "10 prev_stage_ver populated (got %u)", c.prev_stage_ver);
    if (i == 3) CHECK(!strncmp(c.prev_fp, "33333333", 8), "11 prev_fp populated");
  }

  // Only disabling the pixel shader converter should change the fingerprint.
  { char fp0[65], fp1[65], fp2[65], fp3[65];
    gfxCurrentAutoPrecompileFp(fp0);
    setenv("XNATIVE_MSC_PS", "1", 1);
    gfxCurrentAutoPrecompileFp(fp1);
    setenv("XNATIVE_MSC_PS", "0", 1);
    gfxCurrentAutoPrecompileFp(fp3);
    unsetenv("XNATIVE_MSC_PS");
    gfxCurrentAutoPrecompileFp(fp2);
    CHECK(strcmp(fp0, fp1) == 0, "11b unset XNATIVE_MSC_PS == explicit 1");
    CHECK(strcmp(fp0, fp3) != 0, "11b XNATIVE_MSC_PS=0 changes fp");
    CHECK(strcmp(fp0, fp2) == 0, "11b fp deterministic after unset"); }

  // Explicit defaults must give the same fingerprint as an empty environment.
  { static const char *const prof[][2] = {
      {"XNATIVE_GPUC2", "1"}, {"XNATIVE_NATIVE_BIND", "1"},
      {"XNATIVE_MSC_CS", "1"}, {"XNATIVE_MSC_PS", "1"}, {"XNATIVE_MSC_MESH", "1"}, {"XNATIVE_MSC_VS", "1"},
      {"XNATIVE_MSC_SLOT_CLASSES", "cached"}, {"XNATIVE_ASYNC_COMPUTE", "1"}, {"XNATIVE_HW_RT", "only"},
      {"XNATIVE_HW_RT_COMPILE", "0"}, {"XNATIVE_LIVE_PSO_BUDGET", "1"}, {"XNATIVE_CONSOLE_MODE", "anaconda"},
    };
    const size_t np = sizeof prof / sizeof prof[0];
    for (size_t i = 0; i < np; i++) unsetenv(prof[i][0]);
    newDir(d, sizeof d, "r86_31");
    writeIn(d, "worklist.xnw", WL, sizeof WL);
    char fp_unset[65], fp_prof[65], fp_api[65];
    CHECK(gfxPrecompileCheck(d, NULL, &c) == 0, "11c check (unset)");
    snprintf(fp_unset, sizeof fp_unset, "%s", c.cur_fp);
    gfxCurrentAutoPrecompileFp(fp_api);
    CHECK(!strcmp(fp_unset, fp_api), "11c cur_fp == gfxCurrentAutoPrecompileFp");
    for (size_t i = 0; i < np; i++) setenv(prof[i][0], prof[i][1], 1);
    CHECK(gfxPrecompileCheck(d, NULL, &c) == 0, "11c check (astra63 env)");
    snprintf(fp_prof, sizeof fp_prof, "%s", c.cur_fp);
    CHECK(strlen(fp_unset) == 64 && !strcmp(fp_unset, fp_prof), "11c unset env cur_fp %s != astra63 env cur_fp %s", fp_unset, fp_prof);
    static const char *const off[] = {"XNATIVE_GPUC2", "XNATIVE_MSC_CS", "XNATIVE_MSC_PS", "XNATIVE_MSC_VS", "XNATIVE_MSC_MESH"};
    for (size_t i = 0; i < sizeof off / sizeof off[0]; i++) {
      setenv(off[i], "0", 1);
      CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && strcmp(c.cur_fp, fp_unset) != 0, "11c %s=0 must change cur_fp", off[i]);
      setenv(off[i], "1", 1);
    }
    setenv("XNATIVE_MSC_PS", "", 1);   // empty == unset (both halves of xn_prod_defaults.h)
    CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && !strcmp(c.cur_fp, fp_unset), "11c empty XNATIVE_MSC_PS == default");
    for (size_t i = 0; i < np; i++) unsetenv(prof[i][0]);
    CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && !strcmp(c.cur_fp, fp_unset), "11c unset again == first unset");
    // Optional stamp compare when XN_TEST_R78_STAMP is explicitly provided.
    const char *ev = getenv("XN_TEST_R78_STAMP");
    char g[65], m[65], f[65]; uint32_t v = 0;
    if (!ev || !*ev || access(ev, R_OK) != 0) {
      printf("11c SKIP optional stamp compare (XN_TEST_R78_STAMP not set or unreadable)\n");
    } else if (gfxPrecompileReadStamp(ev, g, m, f, &v) != 1) {
      CHECK(0, "11c r78 stamp unreadable: %s", ev);
    } else if (strcmp(g, c.cur_gpuc_id) || strcmp(m, c.cur_msc_id) || v != c.cur_stage_ver) {
      printf("11c SKIP r78 stamp compare: compiler identity differs (stamp gpuc=%.8s msc=%.8s ver=%u, cur gpuc=%.8s msc=%.8s ver=%u)\n",
             g, m, v, c.cur_gpuc_id, c.cur_msc_id, c.cur_stage_ver);
    } else {
      CHECK(!strcmp(f, fp_unset), "11c zero-env cur_fp %s != r78 stamp auto_fingerprint %s", fp_unset, f);
      printf("11c r78 stamp auto_fingerprint %.16s... == zero-env cur_fp\n", f);
    }
  }

  // Each stage key depends on both the compiler and the converter for that stage.
  { static const uint8_t code[] = {0x44, 0x58, 0x42, 0x43, 1, 2, 3, 4, 5, 6, 7, 8};
    static const struct { ShaderStage st; const char *env; } stg[] = {
      {SHADER_STAGE_COMPUTE, "XNATIVE_MSC_CS"}, {SHADER_STAGE_PIXEL, "XNATIVE_MSC_PS"},
      {SHADER_STAGE_VERTEX, "XNATIVE_MSC_VS"}, {SHADER_STAGE_MESH, "XNATIVE_MSC_MESH"},
    };
    static const char *const names[] = {"XNATIVE_GPUC2", "XNATIVE_MSC_CS", "XNATIVE_MSC_PS", "XNATIVE_MSC_VS", "XNATIVE_MSC_MESH"};
    ShaderCompileOpts opt; memset(&opt, 0, sizeof opt);
    for (size_t i = 0; i < 4; i++) {
      char k_unset[65], k_prof[65], k_off[65], k_g2off[65];
      for (size_t n = 0; n < 5; n++) unsetenv(names[n]);
      gfxStageCacheKeyHex(k_unset, stg[i].st, &opt, "tc-test", code, sizeof code);
      for (size_t n = 0; n < 5; n++) setenv(names[n], "1", 1);
      gfxStageCacheKeyHex(k_prof, stg[i].st, &opt, "tc-test", code, sizeof code);
      setenv(stg[i].env, "0", 1);
      gfxStageCacheKeyHex(k_off, stg[i].st, &opt, "tc-test", code, sizeof code);
      setenv(stg[i].env, "1", 1);
      setenv("XNATIVE_GPUC2", "0", 1);
      gfxStageCacheKeyHex(k_g2off, stg[i].st, &opt, "tc-test", code, sizeof code);
      CHECK(!strcmp(k_unset, k_prof), "11d %s stage key: unset %s != explicit %s", stg[i].env, k_unset, k_prof);
      CHECK(strcmp(k_unset, k_off) != 0, "11d %s=0 must change the stage key", stg[i].env);
      CHECK(strcmp(k_unset, k_g2off) != 0, "11d XNATIVE_GPUC2=0 must change the %s stage key", stg[i].env);
    }
    for (size_t n = 0; n < 5; n++) unsetenv(names[n]);
  }

  // 12. corrupt / truncated / wrong-shape stamps fail closed to NO_STAMP
  newDir(d, sizeof d, "corrupt");
  writeIn(d, "worklist.xnw", WL, sizeof WL);
  gfxPrecompileWriteStamp(d, "worklist.xnw", sizeof WL, 1, 1, 0, 0);
  char sp[1024]; snprintf(sp, sizeof sp, "%s/precompile_stamp.json", d);
  char *good = readAll(sp);
  size_t gl = strlen(good);
  for (size_t cut = 1; cut < gl - 1; cut += 7) {   // every truncation (bar trailing whitespace) is rejected
    writeFile(sp, good, cut, "wb");
    CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_NO_STAMP, "12 truncated at %zu -> NO_STAMP (got %d)", cut, c.need);
  }
  const char *bad[] = {
    "", "garbage", "[]", "{}", "{\"version\": 1}",
    "{\"version\": 2, \"gpuc_build_id\": \"a\", \"msc_build_id\": \"b\", \"stage_cache_ver\": 6, \"auto_fingerprint\": \"c\"}",
    "{\"version\": 1, \"gpuc_build_id\": 5, \"msc_build_id\": \"b\", \"stage_cache_ver\": 6, \"auto_fingerprint\": \"c\"}",
    "{\"version\": 1, \"gpuc_build_id\": \"a\", \"msc_build_id\": \"b\", \"stage_cache_ver\": \"6\", \"auto_fingerprint\": \"c\"}",
    "{\"version\": 1, \"gpuc_build_id\": \"a\", \"msc_build_id\": \"b\", \"stage_cache_ver\": 6}",
    "{\"version\": 1, \"gpuc_build_id\": \"a\", \"msc_build_id\": \"b\", \"stage_cache_ver\": 6, \"auto_fingerprint\": \"c\"} trailing",
    "{\"version\": 1, \"gpuc_build_id\": \"a\" \"msc_build_id\": \"b\", \"stage_cache_ver\": 6, \"auto_fingerprint\": \"c\"}",
  };
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    writeFile(sp, bad[i], strlen(bad[i]), "wb");
    CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_NO_STAMP, "12 bad[%zu] -> NO_STAMP (got %d)", i, c.need);
    CHECK(c.prev_gpuc_id[0] == '\0' && c.prev_stage_ver == 0, "12 bad[%zu] leaves prev_* empty", i);
  }
  // A well-formed but foreign stamp with extra fields / nesting parses and is STALE, not NO_STAMP.
  { const char *ok = "{\"version\": 1, \"extra\": {\"a\": [1, 2.5e3, true, null, \"x\\\"y\"]}, \"gpuc_build_id\": \"a\", "
                     "\"msc_build_id\": \"b\", \"stage_cache_ver\": 6, \"auto_fingerprint\": \"c\"}\n";
    writeFile(sp, ok, strlen(ok), "wb");
    CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_STALE_COMPILER && !strcmp(c.prev_gpuc_id, "a"),
          "12 extra-field stamp parses -> STALE (got %d)", c.need); }
  writeFile(sp, good, gl, "wb");
  CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_FRESH, "12 restored stamp -> FRESH");
  free(good);

  // 13. Ex: bad args, pre-set cancel (returns before any device use), empty worklist
  { _Atomic int cancel = 1;
    Rec r = {.monotonic = 1};
    CHECK(gfxWorklistPrecompileEx(NULL, "x.xnw", d, 1, recCb, &r, &cancel, NULL) == 2 && r.n == 0, "13 NULL device -> 2, no callbacks");
    newDir(d, sizeof d, "cancel");
    writeIn(d, "worklist.xnw", WL, sizeof WL);
    char wl[1024]; snprintf(wl, sizeof wl, "%s/worklist.xnw", d);
    int rc = gfxWorklistPrecompileEx((void *)1, wl, d, 1, recCb, &r, &cancel, NULL);
    CHECK(rc == 130, "13 pre-set cancel -> 130 (got %d)", rc);
    CHECK(r.n == 2 && r.ph[0] == XN_PC_PHASE_READING && r.ph[1] == XN_PC_PHASE_CANCELLED, "13 READING then CANCELLED (n=%d)", r.n);
    char p[1024];
    snprintf(p, sizeof p, "%s/precompile_stamp.json", d);
    CHECK(!fileExists(p), "13 cancel writes no stamp");
    snprintf(p, sizeof p, "%s/precompile.worklist.xnw.manifest.json", d);
    CHECK(!fileExists(p), "13 cancel leaves no manifest");

    Rec r2 = {.monotonic = 1};
    atomic_store(&cancel, 0);
    writeIn(d, "empty.xnw", "", 0);
    snprintf(wl, sizeof wl, "%s/empty.xnw", d);
    rc = gfxWorklistPrecompileEx((void *)1, wl, d, 1, recCb, &r2, &cancel, NULL);
    CHECK(rc == 1 && r2.n == 2 && r2.ph[0] == XN_PC_PHASE_READING && r2.ph[1] == XN_PC_PHASE_FAILED,
          "13 empty worklist -> 1 READING/FAILED (rc=%d n=%d)", rc, r2.n);
    snprintf(p, sizeof p, "%s/precompile_stamp.json", d);
    CHECK(!fileExists(p), "13 failure writes no stamp");
    CHECK(gfxWorklistPrecompile(NULL, wl, d, 1) == 2, "13 legacy wrapper bad args -> 2"); }

  // 14. stamp fields; zero-env pack-less parity: auto_fingerprint is independent of the pack.
  { char pk[512], pk2[512], fpn[65], fp_ck[65];
    newDir(pk, sizeof pk, "pack_a");
    static const char PJ[] = "{\"version\": 1, \"shaders\": [{\"guest_hash\": \"0123\", \"sha256\": \"aa\"}]}\n";
    writeIn(pk, "pack.json", PJ, sizeof PJ - 1);
    newDir(pk2, sizeof pk2, "pack_nojson");
    char ps[65], ps_none[65];
    CHECK(gfxShaderPackFingerprint(NULL, ps_none) == 1 && !strcmp(ps_none, "none"), "14 NULL pack -> none");
    CHECK(gfxShaderPackFingerprint("", ps_none) == 1 && !strcmp(ps_none, "none"), "14 empty pack -> none");
    CHECK(gfxShaderPackFingerprint(pk, ps) == 1 && strlen(ps) == 64 && strspn(ps, "0123456789abcdef") == 64, "14 pack sha hex");
    { char again[65]; gfxShaderPackFingerprint(pk, again); CHECK(!strcmp(ps, again), "14 pack sha deterministic"); }
    CHECK(gfxShaderPackFingerprint(pk2, ps_none) == 0 && ps_none[0] == '\0', "14 missing pack.json -> 0, empty");

    newDir(d, sizeof d, "pack_stamp");
    writeIn(d, "worklist.xnw", WL, sizeof WL);
    // A stamp without pack fields describes a run without a pack.
    gfxCurrentAutoPrecompileFp(fpn);
    CHECK(gfxPrecompileWriteStamp(d, "worklist.xnw", sizeof WL, 1, 1, 0, 0) == 1, "14a write pack-less stamp");
    char sp14[1024]; snprintf(sp14, sizeof sp14, "%s/precompile_stamp.json", d);
    { char *t = readAll(sp14);
      CHECK(t && strstr(t, "\"pack_sha256\": \"none\"") && strstr(t, "\"stock_covered\": true") && strstr(t, "\"pack_dir\": \"\""),
            "14a pack-less stamp fields");
      free(t); }
    { static const char OLD[] = "{\"version\": 1, \"gpuc_build_id\": \"%s\", \"msc_build_id\": \"%s\", \"stage_cache_ver\": %u, "
                                "\"auto_fingerprint\": \"%s\", \"worklist_path\": \"w\"}\n";
      char buf[1024];
      CHECK(gfxPrecompileCheck(d, NULL, &c) == 0, "14a check");
      snprintf(buf, sizeof buf, OLD, c.cur_gpuc_id, c.cur_msc_id, c.cur_stage_ver, c.cur_fp);
      writeFile(sp14, buf, strlen(buf), "wb"); }
    CHECK(gfxPrecompileCheckEx(d, NULL, NULL, &c) == 0 && c.need == XN_PC_STALE_PACK && strstr(c.reason, "faster shader"), "14a old stamp, no pack -> the faster versions are missing (got %d)", c.need);
    CHECK(!strcmp(c.prev_pack_sha, "none") && c.prev_stock_covered == 1 && !strcmp(c.cur_pack_sha, "none"), "14a old stamp = none");
    CHECK(!strcmp(c.cur_fp, fpn), "14a pack-less cur_fp unchanged");
    // 15. none -> pack: STALE_PACK naming the pack; the pack never enters the fingerprint.
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_STALE_PACK, "15 none -> pack: STALE_PACK (got %d)", c.need);
    CHECK(strstr(c.reason, "shader pack") != NULL, "15 reason mentions shader pack (%s)", c.reason);
    CHECK(!strcmp(c.cur_pack_sha, ps) && !strcmp(c.shader_pack_dir, pk), "15 cur_pack_sha / dir");
    gfxCurrentAutoPrecompileFp(fp_ck);
    CHECK(!strcmp(c.cur_fp, fpn) && !strcmp(fp_ck, fpn), "15 auto_fingerprint independent of the pack");
    // A pack precompile layered on that stamp: FRESH with the pack, still FRESH without (stock covered).
    CHECK(gfxPrecompileWriteStampEx(d, "worklist.xnw", sizeof WL, 1, 1, 0, 0, pk) == 1, "15 write pack stamp");
    { char *t = readAll(sp14);
      char want[128]; snprintf(want, sizeof want, "\"pack_sha256\": \"%s\"", ps);
      CHECK(t && strstr(t, want) && strstr(t, "\"stock_covered\": true") && strstr(t, "\"pack_dir\": \"/"), "15 pack stamp fields");
      free(t); }
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_FRESH, "15 pack stamp + pack -> FRESH (got %d)", c.need);
    // 15b. the slot facts are stamped, with a pack or without: a stamp of an older program (none) or of other facts is stale, once.
    { char *t = readAll(sp14); CHECK(t && strstr(t, "\"facts_sha256\": \"") && !strstr(t, "\"facts_sha256\": \"none\""), "15b facts stamped"); free(t); }
    mutateStamp(d, "facts_sha256", "\"none\"");
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_STALE_PACK && strstr(c.reason, "faster shader"), "15b no facts -> STALE_PACK (got %d, %s)", c.need, c.reason);
    CHECK(gfxPrecompileCheckEx(d, NULL, NULL, &c) == 0 && c.need == XN_PC_STALE_PACK, "15b no pack, no facts -> STALE_PACK (got %d)", c.need);
    CHECK(gfxPrecompileWriteStampEx(d, "worklist.xnw", sizeof WL, 1, 1, 0, 0, pk) == 1, "15b restamp");
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_FRESH, "15b restamped -> FRESH (got %d)", c.need);
    setenv("XNATIVE_MSC_SLOT_FACTS", "0", 1);
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_STALE_PACK, "15b facts off -> STALE_PACK (got %d)", c.need);
    unsetenv("XNATIVE_MSC_SLOT_FACTS");
    // 16. pack-less run on a stock+pack cache -> FRESH.
    CHECK(gfxPrecompileCheckEx(d, NULL, NULL, &c) == 0 && c.need == XN_PC_FRESH, "16 stock+pack stamp, no pack -> FRESH (got %d)", c.need);
    CHECK(gfxPrecompileCheck(d, NULL, &c) == 0 && c.need == XN_PC_FRESH, "16 legacy API == no pack");
    // 17. pack.json byte change -> STALE_PACK; restamp -> FRESH.
    { char pj[1024]; snprintf(pj, sizeof pj, "%s/pack.json", pk); writeFile(pj, " ", 1, "ab"); }
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_STALE_PACK && strstr(c.reason, "changed"),
          "17 pack.json edit -> STALE_PACK (got %d, %s)", c.need, c.reason);
    CHECK(strcmp(c.cur_pack_sha, c.prev_pack_sha) != 0 && !strcmp(c.prev_pack_sha, ps), "17 prev/cur pack sha");
    CHECK(gfxPrecompileWriteStampEx(d, "worklist.xnw", sizeof WL, 1, 1, 0, 0, pk) == 1, "17 restamp");
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_FRESH, "17 restamped -> FRESH (got %d)", c.need);
    CHECK(gfxPrecompileCheckEx(d, NULL, NULL, &c) == 0 && c.need == XN_PC_FRESH, "17 pack->pack keeps stock_covered");
    // Stock coverage carries over only for the same built-in worklist.
    { char d17[512]; newDir(d17, sizeof d17, "pack_wl");
      writeIn(d17, "worklist_prewarm.xnw", WL, 7);
      char pwp[1024]; snprintf(pwp, sizeof pwp, "%s/worklist_prewarm.xnw", d17);
      char wlp[1024]; snprintf(wlp, sizeof wlp, "%s/worklist.xnw", d17);
      char sp17[1024]; snprintf(sp17, sizeof sp17, "%s/precompile_stamp.json", d17);
      CHECK(gfxPrecompileWriteStamp(d17, pwp, 7, 1, 1, 0, 0) == 1, "17c pack-less prewarm stamp");
      CHECK(gfxPrecompileWriteStampEx(d17, pwp, 7, 1, 1, 0, 0, pk) == 1, "17c pack prewarm stamp");
      { char *t = readAll(sp17); CHECK(t && strstr(t, "\"stock_covered\": true"), "17c same worklist inherits stock"); free(t); }
      writeIn(d17, "worklist.xnw", WL, sizeof WL);
      CHECK(gfxPrecompileCheckEx(d17, NULL, pk, &c) == 0 && c.need == XN_PC_STALE_WORKLIST, "17c -> STALE_WORKLIST (got %d)", c.need);
      CHECK(gfxPrecompileWriteStampEx(d17, wlp, sizeof WL, 1, 1, 0, 0, pk) == 1, "17c pack worklist.xnw stamp");
      { char *t = readAll(sp17); CHECK(t && strstr(t, "\"stock_covered\": false"), "17c other worklist does not inherit stock"); free(t); }
      CHECK(gfxPrecompileCheckEx(d17, NULL, pk, &c) == 0 && c.need == XN_PC_FRESH, "17c pack run FRESH (got %d)", c.need);
      CHECK(gfxPrecompileCheckEx(d17, NULL, NULL, &c) == 0 && c.need == XN_PC_STALE_PACK, "17c pack removed -> STALE_PACK (got %d)", c.need);
      CHECK(gfxPrecompileWriteStampEx(d17, wlp, sizeof WL, 1, 1, 0, 0, pk) == 1, "17c restamp same list");
      { char *t = readAll(sp17); CHECK(t && strstr(t, "\"stock_covered\": false"), "17c false stays false"); free(t); } }
    // 17b. unreadable pack.json: STALE_PACK (never silently FRESH), write refuses, Ex refuses before any device use.
    CHECK(gfxPrecompileCheckEx(d, NULL, pk2, &c) == 0 && c.need == XN_PC_STALE_PACK && c.cur_pack_sha[0] == '\0' &&
          strstr(c.reason, "unreadable"), "17b missing pack.json -> STALE_PACK unreadable (got %d)", c.need);
    CHECK(gfxPrecompileWriteStampEx(d, "worklist.xnw", sizeof WL, 1, 1, 0, 0, pk2) == 0, "17b write refuses unreadable pack");
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_FRESH, "17b stamp untouched by refused write");
    { char wl[1024]; snprintf(wl, sizeof wl, "%s/worklist.xnw", d);
      CHECK(gfxWorklistPrecompileEx((void *)1, wl, d, 1, NULL, NULL, NULL, pk2) == 2, "17b Ex unreadable pack -> 2"); }
    // 17c. a cache only ever precompiled WITH a pack does not cover stock: STALE_PACK for a pack-less run.
    newDir(d, sizeof d, "pack_only");
    writeIn(d, "worklist.xnw", WL, sizeof WL);
    CHECK(gfxPrecompileWriteStampEx(d, "worklist.xnw", sizeof WL, 1, 1, 0, 0, pk) == 1, "17c write pack-only stamp");
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_FRESH, "17c pack-only + pack -> FRESH");
    CHECK(gfxPrecompileCheckEx(d, NULL, NULL, &c) == 0 && c.need == XN_PC_STALE_PACK && !c.prev_stock_covered &&
          strstr(c.reason, "shader pack"), "17c pack-only, no pack -> STALE_PACK (got %d)", c.need);
    // A different compiler identity under the stamp: pack-precompile does not inherit stock coverage.
    mutateStamp(d, "stock_covered", "true");
    mutateStamp(d, "auto_fingerprint", "\"4444444444444444444444444444444444444444444444444444444444444444\"");
    CHECK(gfxPrecompileCheckEx(d, NULL, pk, &c) == 0 && c.need == XN_PC_STALE_COMPILER, "17c compiler change wins");
    CHECK(gfxPrecompileWriteStampEx(d, "worklist.xnw", sizeof WL, 1, 1, 0, 0, pk) == 1, "17c restamp");
    CHECK(gfxPrecompileCheckEx(d, NULL, NULL, &c) == 0 && c.need == XN_PC_STALE_PACK, "17c no inherited stock coverage");
    // 17d. malformed optional fields fail closed.
    { static const char BADP[] = "{\"version\": 1, \"gpuc_build_id\": \"a\", \"msc_build_id\": \"b\", \"stage_cache_ver\": 6, "
                                 "\"auto_fingerprint\": \"c\", \"pack_sha256\": 5}";
      static const char BADS[] = "{\"version\": 1, \"gpuc_build_id\": \"a\", \"msc_build_id\": \"b\", \"stage_cache_ver\": 6, "
                                 "\"auto_fingerprint\": \"c\", \"stock_covered\": 1}";
      writeFile(sp14, BADP, sizeof BADP - 1, "wb");
      snprintf(sp14, sizeof sp14, "%s/precompile_stamp.json", d);
      writeFile(sp14, BADP, sizeof BADP - 1, "wb");
      CHECK(gfxPrecompileCheckEx(d, NULL, NULL, &c) == 0 && c.need == XN_PC_NO_STAMP, "17d numeric pack_sha256 -> NO_STAMP");
      writeFile(sp14, BADS, sizeof BADS - 1, "wb");
      CHECK(gfxPrecompileCheckEx(d, NULL, NULL, &c) == 0 && c.need == XN_PC_NO_STAMP, "17d numeric stock_covered -> NO_STAMP"); }
  }

  // 18. the shared shader-pack key helpers (runtime lazy PSO creation + wlWorker) match the oracle on every combination.
  { int bad = keyChecks(gfxPsoSetGuestHashes, gfxPsoSetMscAbis, 1);
    CHECK(bad == 0, "18 key helpers: %d mismatches", bad); }

  printf("test_auto_precompile: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
