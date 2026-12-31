// The keys of the caches, CPU only: a metallib's (shaderMetallibKey, gpuc/compile/metal.c) is a hash of what `metal` gets, without XN_GPUC_BUILD_ID;
// the pipeline archive's (cacheKeyOf, exec/cache.m) one of the library's bytes and the pipeline state. (no args): through
// shaderCompileMetalWithFingerprint and its cache on disk, with this binary standing in for `metal` (GPU_METAL; its library's bytes hash the banner,
// the options and the text), each step a process of its own: (a) same MSL, other XN_GPUC_BUILD_ID: hit, same archive key; (b) one byte of MSL, (c) an
// option (preserve_inv, fast_math, SDKROOT), (d) another `metal --version`: miss; (e) another pipeline state: other archive key; (f) equal keys from
// separate processes; (g) a library under a key with the build id is ignored and left as it was, and earlier entries are still served. --neg: every
// expectation inverted; prints "ALL n/n wrong expectations failed" and exits 1. --corpus DIR OUT: every *.bin in DIR translated with the
// precompiler's options, "name status key msl_sha256 fingerprint". --corpus-compare A B: two such files from builds with different build ids: keys
// and MSL equal, fingerprints different on every shader. --metal-det DIR N OUT: the first N shaders of DIR (MSL < 256 KiB) with the real `metal`,
// "name lib_sha256" (run twice with another XNATIVE_CACHE_DIR/TMPDIR: the bytes must be the same).
#include "cache.h"
#include "gpu.h"
#include "shader.h"
#include "gpuc_build_id.h"
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
void shaderBuildGpuOptions(const ShaderCompileOpts *opts, gpuOptions *gopt);

static const char *const BANNER1 = "Apple metal version 99001.1 (metalfe-99001.1.1) Target: air64-apple-darwin27.0.0 Thread model: posix";
static const char *const BANNER2 = "Apple metal version 99002.7 (metalfe-99002.7.3) Target: air64-apple-darwin27.0.0 Thread model: posix";
static const char *const BID_A = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
static const char *const BID_B = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
static const char MSL_BASE[] =
  "#include <metal_stdlib>\nusing namespace metal;\n"
  "kernel void main0(device uint *o [[buffer(0)]], uint id [[thread_position_in_grid]]) { o[id] = id + 1u; }\n";

static void hex32(const uint8_t d[32], char out[65]) {
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) out[2 * i] = H[d[i] >> 4], out[2 * i + 1] = H[d[i] & 15];
  out[64] = 0;
}
static void sha_hex(const void *p, size_t n, char out[65]) {
  uint8_t d[32];
  CC_SHA256(p, (CC_LONG)n, d);
  hex32(d, out);
}

// stand-in `metal`
static int write_all(int fd, const void *p, size_t n) {
  const uint8_t *b = p;
  while (n) {
    ssize_t w = write(fd, b, n);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return 0;
    b += w, n -= (size_t)w;
  }
  return 1;
}
static int stub_metal(int argc, char **argv) {
  const char *banner = getenv("XN_STUB_METAL_BANNER");
  if (!banner) banner = BANNER1;
  if (argc >= 2 && !strcmp(argv[1], "--version")) {
    printf("%s\nInstalledDir: /stub/%d\n", banner, (int)getpid());  // InstalledDir varies; the probe strips it
    return 0;
  }
  const char *out = NULL;
  CC_SHA256_CTX h;
  CC_SHA256_Init(&h);
  CC_SHA256_Update(&h, banner, (CC_LONG)strlen(banner) + 1);
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-o") && i + 1 < argc) {
      out = argv[++i];
      const char *base = strrchr(out, '/');
      base = base ? base + 1 : out;
      CC_SHA256_Update(&h, base, (CC_LONG)strlen(base) + 1);  // `metal` records the output's name, not its directory
    } else {
      CC_SHA256_Update(&h, argv[i], (CC_LONG)strlen(argv[i]) + 1);
    }
  }
  if (!out) return 3;
  uint8_t buf[65536];
  for (;;) {
    ssize_t r = read(0, buf, sizeof buf);
    if (r < 0 && errno == EINTR) continue;
    if (r < 0) return 4;
    if (r == 0) break;
    CC_SHA256_Update(&h, buf, (CC_LONG)r);
  }
  uint8_t lib[88 + 32];
  memset(lib, 0, sizeof lib);
  memcpy(lib, "MTLB", 4);
  uint64_t size = sizeof lib, off = 88, len = 32;
  memcpy(lib + 16, &size, 8);
  for (int s = 0; s < 4; s++) memcpy(lib + 24 + 16 * s, &off, 8);
  memcpy(lib + 32, &len, 8);
  CC_SHA256_Final(lib + 88, &h);
  int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0 || !write_all(fd, lib, sizeof lib) || close(fd) != 0) return 5;
  const char *log = getenv("XN_STUB_METAL_LOG");
  if (log) {
    int lf = open(log, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (lf >= 0) { write_all(lf, "compile\n", 8); close(lf); }
  }
  return 0;
}

// one step, in its own process
// argv: --child <msl: base|flip> <build id> <fast_math> <preserve_inv>
static void put_arch(const char *name, const CacheDesc *d) {
  CacheKey k;
  char hx[65] = "-";
  if (cacheKeyOf(0u, d, &k)) hex32(k.b, hx);
  printf(" %s=%s", name, hx);
}
static int child(int argc, char **argv) {
  if (argc < 7) return 2;
  char msl[sizeof MSL_BASE];
  memcpy(msl, MSL_BASE, sizeof msl);
  if (!strcmp(argv[2], "flip")) msl[sizeof msl - 6] ^= 1;  // one byte of the text
  uint32_t flags = SHADER_OPT_ENV_RESOLVED | (atoi(argv[4]) ? SHADER_OPT_FAST_MATH : 0u);
  XnShaderFingerprint fp;
  shaderFingerprintFromFlags(flags, argv[3], NULL, &fp);  // toolchain: what this process's `metal --version` says
  int inv = atoi(argv[5]);
  uint8_t key[32];
  shaderMetallibKey(&fp, msl, sizeof msl - 1, inv, key);
  uint8_t *lib = NULL;
  size_t bytes = 0;
  char why[160] = "";
  int ok = shaderCompileMetalWithFingerprint(msl, sizeof msl - 1, &fp, inv, &lib, &bytes, why);
  uint64_t c[4];
  shaderMetallibCounters(c);
  char kx[65], lx[65] = "-";
  hex32(key, kx);
  if (ok) sha_hex(lib, bytes, lx);
  printf("CHILD ok=%d key=%s lib=%s disk_hits=%llu compiles=%llu metal_errors=%llu tc_ok=%d", ok, kx, lx, (unsigned long long)c[1],
         (unsigned long long)c[2], (unsigned long long)c[3], shaderToolchainVersion()[0] != 0);
  CacheDesc d = {.kind = CACHE_COMPUTE, .compute = {lib, bytes, NULL}, .group = {32, 1, 1}};
  put_arch("arch", &d);
  d.group[0] = 64;  // (e) the pipeline state: required threads per threadgroup
  put_arch("arch_g64", &d);
  CacheDesc r = {.kind = CACHE_RENDER, .vertex = {lib, bytes, NULL}, .fragment = {lib, bytes, NULL}, .targets = 1,
                 .format = {80}, .blend = {{1, 4, 5, 0, 1, 0, 0, 15}}, .samples = 1};
  put_arch("arch_r", &r);
  r.blend[0].dst_rgb = 1;  // (e) the pipeline state: blend factor
  put_arch("arch_r_blend", &r);
  r.blend[0].dst_rgb = 5, r.format[0] = 70;  // (e) the pipeline state: target format
  put_arch("arch_r_fmt", &r);
  printf(" why=%s\n", why[0] ? why : "-");
  free(lib);
  return ok ? 0 : 1;
}

typedef struct {
  int ok, tc_ok;
  unsigned long long disk_hits, compiles, failed;
  char key[65], lib[65], arch[65], arch_g64[65], arch_r[65], arch_r_blend[65], arch_r_fmt[65];
} Step;
static int field(const char *line, const char *name, char out[65]) {
  char pat[32];
  snprintf(pat, sizeof pat, " %s=", name);
  const char *p = strstr(line, pat);
  if (!p) return 0;
  p += strlen(pat);
  size_t n = strcspn(p, " \n");
  if (n > 64) n = 64;
  memcpy(out, p, n);
  out[n] = 0;
  return 1;
}

static char g_self[PATH_MAX], g_root[PATH_MAX];
static int run_step(const char *banner, const char *msl, const char *bid, int fm, int inv, const char *extra_env, Step *st) {
  memset(st, 0, sizeof *st);
  char e_metal[PATH_MAX + 16], e_banner[512], e_log[PATH_MAX + 32], e_cache[PATH_MAX + 32], e_tmp[PATH_MAX + 16];
  snprintf(e_metal, sizeof e_metal, "GPU_METAL=%s", g_self);
  snprintf(e_banner, sizeof e_banner, "XN_STUB_METAL_BANNER=%s", banner);
  snprintf(e_log, sizeof e_log, "XN_STUB_METAL_LOG=%s/stub.log", g_root);
  snprintf(e_cache, sizeof e_cache, "XNATIVE_CACHE_DIR=%s/cache", g_root);
  snprintf(e_tmp, sizeof e_tmp, "TMPDIR=%s/tmp", g_root);
  const char *home = getenv("HOME");
  char e_home[PATH_MAX + 8];
  snprintf(e_home, sizeof e_home, "HOME=%s", home ? home : "/tmp");
  char *envp[] = {e_metal, e_banner, e_log, e_cache, e_tmp, e_home, "PATH=/usr/bin:/bin", (char *)extra_env, NULL};
  char fm_s[4], inv_s[4];
  snprintf(fm_s, sizeof fm_s, "%d", fm);
  snprintf(inv_s, sizeof inv_s, "%d", inv);
  char *argv[] = {g_self, "--child", (char *)msl, (char *)bid, fm_s, inv_s, "x", NULL};
  int pfd[2];
  if (pipe(pfd)) return 0;
  posix_spawn_file_actions_t a;
  posix_spawn_file_actions_init(&a);
  posix_spawn_file_actions_adddup2(&a, pfd[1], 1);
  posix_spawn_file_actions_addclose(&a, pfd[0]);
  pid_t pid;
  int sp = posix_spawn(&pid, g_self, &a, NULL, argv, envp);
  posix_spawn_file_actions_destroy(&a);
  close(pfd[1]);
  char line[2048] = "";
  size_t got = 0;
  for (;;) {
    ssize_t r = read(pfd[0], line + got, sizeof line - 1 - got);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    got += (size_t)r;
    if (got >= sizeof line - 1) break;
  }
  line[got] = 0;
  close(pfd[0]);
  if (sp != 0) return 0;
  int ws = 0;
  while (waitpid(pid, &ws, 0) < 0 && errno == EINTR) {}
  char v[65];
  if (!strstr(line, "CHILD ")) { fprintf(stderr, "child output: %s\n", line); return 0; }
  st->ok = field(line, "ok", v) && atoi(v) == 1;
  st->tc_ok = field(line, "tc_ok", v) && atoi(v) == 1;
  if (field(line, "disk_hits", v)) st->disk_hits = strtoull(v, NULL, 10);
  if (field(line, "compiles", v)) st->compiles = strtoull(v, NULL, 10);
  if (field(line, "metal_errors", v)) st->failed = strtoull(v, NULL, 10);
  field(line, "key", st->key);
  field(line, "lib", st->lib);
  field(line, "arch", st->arch);
  field(line, "arch_g64", st->arch_g64);
  field(line, "arch_r", st->arch_r);
  field(line, "arch_r_blend", st->arch_r_blend);
  field(line, "arch_r_fmt", st->arch_r_fmt);
  printf("  step banner=%s msl=%s bid=%.8s fm=%d inv=%d env=%s -> %s", banner == BANNER1 ? "1" : "2", msl, bid, fm, inv,
         extra_env ? extra_env : "-", strstr(line, "CHILD "));
  return 1;
}

static int count_lines(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  int n = 0, ch;
  while ((ch = fgetc(f)) != EOF) n += ch == '\n';
  fclose(f);
  return n;
}

// A key with the build id (XN_METALLIB_KEY_V2): the fingerprint's digest, a flag byte, the text.
static void legacy_v2_key(const XnShaderFingerprint *fp, const char *msl, size_t n, int inv, uint8_t out[32]) {
  uint8_t fd[32];
  shaderFingerprintDigest(fp, fd);
  uint8_t fm = (uint8_t)(0x80u | (fp->fast_math ? 1u : 0u) | (n >= 1024u * 1024u ? 2u : 0u) | (n >= 8u * 1024u * 1024u ? 8u : 0u) |
                         (inv ? 16u : 0u));
  CC_SHA256_CTX h;
  CC_SHA256_Init(&h);
  static const char tag[19] = "XN_METALLIB_KEY_V2";
  CC_SHA256_Update(&h, tag, sizeof tag);
  CC_SHA256_Update(&h, fd, 32);
  CC_SHA256_Update(&h, &fm, 1);
  uint64_t l = n;
  CC_SHA256_Update(&h, &l, 8);
  CC_SHA256_Update(&h, msl, (CC_LONG)n);
  CC_SHA256_Final(out, &h);
}

static int g_neg = 0, g_checks = 0, g_fails = 0;
// In --neg every expectation is inverted: a check "fails" when its inverted form holds, and all of them must.
static void expect(int cond, const char *what) {
  g_checks++;
  int pass = g_neg ? !cond : cond;
  if (!pass) g_fails++;
  if (g_neg) printf("%s inverted: %s\n", pass ? "NEG-UNCAUGHT" : "neg-caught", what);
  else printf("%s %s\n", pass ? "PASS" : "FAIL", what);
}
static int eq(const char *a, const char *b) { return a[0] && b[0] && strcmp(a, b) == 0; }

// The suite's own directory: stub.log, tmp/ (empty after each compile), cache/metallib/*.metallib.
static void remove_tree(void) {
  char p[PATH_MAX + 64];
  snprintf(p, sizeof p, "%s/cache/metallib", g_root);
  DIR *d = opendir(p);
  struct dirent *e;
  while (d && (e = readdir(d))) {
    if (e->d_name[0] == '.') continue;
    char f[PATH_MAX + 384];
    snprintf(f, sizeof f, "%s/%s", p, e->d_name);
    unlink(f);
  }
  if (d) closedir(d);
  rmdir(p);
  snprintf(p, sizeof p, "%s/cache", g_root); rmdir(p);
  snprintf(p, sizeof p, "%s/tmp", g_root); rmdir(p);
  snprintf(p, sizeof p, "%s/stub.log", g_root); unlink(p);
  rmdir(g_root);
}
static int run_suite(void) {
  char tmpl[PATH_MAX];
  const char *td = getenv("TMPDIR");
  snprintf(tmpl, sizeof tmpl, "%s/pso_msl_key.XXXXXX", td && *td ? td : "/tmp");
  if (!mkdtemp(tmpl)) { perror("mkdtemp"); return 2; }
  snprintf(g_root, sizeof g_root, "%s", tmpl);
  char p[PATH_MAX + 32];
  snprintf(p, sizeof p, "%s/tmp", g_root); mkdir(p, 0700);
  snprintf(p, sizeof p, "%s/cache", g_root); mkdir(p, 0700);
  snprintf(p, sizeof p, "%s/cache/metallib", g_root); mkdir(p, 0700);

  // (g) a library under that key for step 1's inputs: must neither be served nor changed.
  XnShaderFingerprint lfp;
  shaderFingerprintFromFlags(SHADER_OPT_ENV_RESOLVED | SHADER_OPT_FAST_MATH, BID_A, BANNER1, &lfp);
  uint8_t lk[32];
  char lkx[65], legacy_path[PATH_MAX + 128];
  legacy_v2_key(&lfp, MSL_BASE, sizeof MSL_BASE - 1, 0, lk);
  hex32(lk, lkx);
  snprintf(legacy_path, sizeof legacy_path, "%s/cache/metallib/%s.metallib", g_root, lkx);
  uint8_t legacy[88 + 32];
  memset(legacy, 0, sizeof legacy);
  memcpy(legacy, "MTLB", 4);
  uint64_t sz = sizeof legacy, off = 88, len = 32;
  memcpy(legacy + 16, &sz, 8);
  for (int s = 0; s < 4; s++) memcpy(legacy + 24 + 16 * s, &off, 8);
  memcpy(legacy + 32, &len, 8);
  memset(legacy + 88, 0x5a, 32);
  char legacy_sha[65];
  sha_hex(legacy, sizeof legacy, legacy_sha);
  FILE *lf = fopen(legacy_path, "wb");
  if (!lf || fwrite(legacy, 1, sizeof legacy, lf) != sizeof legacy || fclose(lf) != 0) { perror(legacy_path); return 2; }

  // That key changes with the build id, so every change to the translator would empty the cache; ours does not.
  XnShaderFingerprint lfp_b = lfp;
  xnShaderCopyBounded(lfp_b.gpuc_build_id, sizeof lfp_b.gpuc_build_id, BID_B);
  uint8_t lk_b[32], nk_a[32], nk_b[32];
  legacy_v2_key(&lfp_b, MSL_BASE, sizeof MSL_BASE - 1, 0, lk_b);
  shaderMetallibKey(&lfp, MSL_BASE, sizeof MSL_BASE - 1, 0, nk_a);
  shaderMetallibKey(&lfp_b, MSL_BASE, sizeof MSL_BASE - 1, 0, nk_b);
  expect(memcmp(lk, lk_b, 32) != 0, "control: the old V2 key differs between build ids A and B");
  expect(memcmp(nk_a, nk_b, 32) == 0, "the new key is equal for build ids A and B (same MSL, options, toolchain)");
  expect(memcmp(nk_a, lk, 32) != 0, "the new key is not the old key (new cache-format version: V3 tag)");

  Step s1, s2, s3, s4, s4b, s4c, s5, s6;
  int ran = 1;  // in this order: each step sees the disk cache the earlier ones left
  ran &= run_step(BANNER1, "base", BID_A, 1, 0, NULL, &s1);
  ran &= run_step(BANNER1, "base", BID_B, 1, 0, NULL, &s2);
  ran &= run_step(BANNER1, "flip", BID_A, 1, 0, NULL, &s3);
  ran &= run_step(BANNER1, "base", BID_A, 1, 1, NULL, &s4);
  ran &= run_step(BANNER1, "base", BID_A, 0, 0, NULL, &s4b);
  ran &= run_step(BANNER1, "base", BID_A, 1, 0, "SDKROOT=/pso-msl-key/other.sdk", &s4c);
  ran &= run_step(BANNER2, "base", BID_A, 1, 0, NULL, &s5);
  ran &= run_step(BANNER1, "base", BID_B, 1, 0, NULL, &s6);
  if (!ran || !s1.tc_ok) {
    printf("FAIL harness: a step did not run or the stand-in `metal` was not accepted (tc_ok=%d)\n", s1.tc_ok);
    return 2;
  }
  expect(s1.ok && s1.compiles == 1 && s1.disk_hits == 0 && !eq(s1.lib, legacy_sha),
         "(g) step 1 compiles: the library planted under the old V2 key is ignored");
  expect(s2.ok && s2.compiles == 0 && s2.disk_hits == 1, "(a) same MSL, other build id, new process: disk hit, no compile");
  expect(eq(s2.key, s1.key) && eq(s2.lib, s1.lib), "(a)(f) same metallib key and same library bytes across processes");
  expect(eq(s2.arch, s1.arch) && eq(s2.arch_r, s1.arch_r), "(a)(f) same pipeline archive key across processes and build ids");
  expect(s3.ok && s3.compiles == 1 && !eq(s3.key, s1.key) && !eq(s3.arch, s1.arch), "(b) 1-byte MSL change: miss");
  expect(s4.ok && s4.compiles == 1 && !eq(s4.key, s1.key) && !eq(s4.arch, s1.arch), "(c) preserve_inv on: miss");
  expect(s4b.ok && s4b.compiles == 1 && !eq(s4b.key, s1.key) && !eq(s4b.arch, s1.arch), "(c) fast_math off: miss");
  expect(s4c.ok && s4c.compiles == 1 && !eq(s4c.key, s1.key), "(c) environment metal inherits (SDKROOT) changed: miss");
  expect(s5.ok && s5.compiles == 1 && !eq(s5.key, s1.key) && !eq(s5.lib, s1.lib) && !eq(s5.arch, s1.arch),
         "(d) toolchain version change: miss");
  expect(!eq(s1.arch_g64, s1.arch) && !eq(s1.arch_r_blend, s1.arch_r) && !eq(s1.arch_r_fmt, s1.arch_r) && s1.arch[0] != '-',
         "(e) pipeline state change (threadgroup size, blend factor, target format): other archive key");
  expect(s6.ok && s6.compiles == 0 && s6.disk_hits == 1 && eq(s6.key, s1.key) && eq(s6.lib, s1.lib),
         "(g) after later writes, step 1's entry is still served (no corruption)");
  char lp[PATH_MAX + 32];
  snprintf(lp, sizeof lp, "%s/stub.log", g_root);
  expect(count_lines(lp) == 6, "the stand-in `metal` ran exactly 6 times (steps 1, 3, 4, 4b, 4c, 5)");
  uint8_t back[sizeof legacy + 1];
  FILE *rf = fopen(legacy_path, "rb");
  size_t rn = rf ? fread(back, 1, sizeof back, rf) : 0;
  if (rf) fclose(rf);
  expect(rn == sizeof legacy && memcmp(back, legacy, sizeof legacy) == 0, "(g) the old V2 entry is untouched on disk");
  CacheDesc none = {.kind = CACHE_COMPUTE};
  CacheKey ck;
  expect(cacheKeyOf(0u, &none, &ck) == 0, "an archive key needs a library (no key for an empty stage)");

  remove_tree();
  if (g_neg) {
    if (g_fails == g_checks) {
      printf("pso_msl_key --neg: ALL %d/%d wrong expectations failed\n", g_fails, g_checks);
      return 1;
    }
    printf("pso_msl_key --neg: only %d/%d wrong expectations failed\n", g_fails, g_checks);
    return 0;
  }
  printf("pso_msl_key: %s (%d checks, %d failed)\n", g_fails ? "FAIL" : "PASS", g_checks, g_fails);
  return g_fails ? 1 : 0;
}

// corpus
static int name_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static char **list_bins(const char *dir, size_t *count) {
  DIR *d = opendir(dir);
  if (!d) return NULL;
  size_t n = 0, cap = 4096;
  char **v = malloc(cap * sizeof *v);
  struct dirent *e;
  while (v && (e = readdir(d))) {
    size_t l = strlen(e->d_name);
    if (l < 5 || strcmp(e->d_name + l - 4, ".bin")) continue;
    if (n == cap) { cap *= 2; char **nv = realloc(v, cap * sizeof *v); if (!nv) break; v = nv; }
    v[n++] = strdup(e->d_name);
  }
  closedir(d);
  qsort(v, n, sizeof *v, name_cmp);
  *count = n;
  return v;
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
// The precompiler's options (gfx_pso.c gfxWorklistPrecompile/wlWorker): ENGINE_ABI | env | FAST_MATH, COMPACT_ATTRS for graphics.
static int open_with_opts(const char *path, gpuProgram *p, gpuOptions *go) {
  size_t n = 0;
  uint8_t *b = slurp(path, &n);
  char why[160];
  if (!b || gpuOpen(b, n, p, why) != GPU_OK) { free(b); return 0; }
  free(b);
  ShaderCompileOpts o;
  memset(&o, 0, sizeof o);
  o.flags = shaderResolveFlags(SHADER_OPT_ENGINE_ABI | shaderEnvFlags() | SHADER_OPT_FAST_MATH) |
            (p->stage == GPU_COMPUTE ? 0u : SHADER_OPT_COMPACT_ATTRS);
  shaderBuildGpuOptions(&o, go);
  return 1;
}
static int run_corpus(const char *dir, const char *out_path) {
  size_t n = 0;
  char **names = list_bins(dir, &n);
  if (!names || !n) { fprintf(stderr, "no *.bin in %s\n", dir); return 2; }
  FILE *out = fopen(out_path, "w");
  if (!out) { perror(out_path); return 2; }
  fprintf(out, "# build_id=%s toolchain=%s\n", XN_GPUC_BUILD_ID, shaderToolchainVersion());
  unsigned ok = 0, refused = 0;
  for (size_t i = 0; i < n; i++) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", dir, names[i]);
    gpuProgram p;
    gpuOptions go;
    if (!open_with_opts(path, &p, &go)) { fprintf(out, "%s NOOPEN - - -\n", names[i]); refused++; continue; }
    gpuResult r;
    uint8_t key[32];
    char fp_hex[65], kx[65], mx[65];
    char *text = NULL;
    size_t tn = 0;
    if (gpuMetalKey(&p, &go, &r, key, fp_hex, &text, &tn) != GPU_OK) {
      fprintf(out, "%s REFUSED - - -\n", names[i]);
      refused++;
    } else {
      hex32(key, kx);
      sha_hex(text, tn, mx);
      fprintf(out, "%s OK %s %s %s\n", names[i], kx, mx, fp_hex);
      ok++;
    }
    free(text);
    gpuClose(&p);
    free(names[i]);
  }
  free(names);
  fclose(out);
  printf("corpus keys: %zu shaders, %u keyed, %u refused/not opened; build_id=%s -> %s\n", n, ok, refused, XN_GPUC_BUILD_ID, out_path);
  return 0;
}
static int run_corpus_compare(const char *a_path, const char *b_path) {
  FILE *a = fopen(a_path, "r"), *b = fopen(b_path, "r");
  if (!a || !b) { fprintf(stderr, "cannot open inputs\n"); return 2; }
  char la[1024], lb[1024], ha[256] = "", hb[256] = "";
  unsigned n = 0, key_eq = 0, msl_eq = 0, fp_diff = 0, status_eq = 0, both_ok = 0;
  while (fgets(la, sizeof la, a) && fgets(lb, sizeof lb, b)) {
    if (la[0] == '#' || lb[0] == '#') { snprintf(ha, sizeof ha, "%s", la); snprintf(hb, sizeof hb, "%s", lb); continue; }
    char na[128], sa[16], ka[80], ma[80], fa[80], nb[128], sb[16], kb[80], mb[80], fb[80];
    if (sscanf(la, "%127s %15s %79s %79s %79s", na, sa, ka, ma, fa) != 5 || sscanf(lb, "%127s %15s %79s %79s %79s", nb, sb, kb, mb, fb) != 5 ||
        strcmp(na, nb)) { fprintf(stderr, "mismatched lines:\n%s%s", la, lb); return 2; }
    n++;
    status_eq += !strcmp(sa, sb);
    if (strcmp(sa, "OK") || strcmp(sb, "OK")) continue;
    both_ok++;
    key_eq += !strcmp(ka, kb);
    msl_eq += !strcmp(ma, mb);
    fp_diff += strcmp(fa, fb) != 0;
  }
  fclose(a), fclose(b);
  printf("A %sB %s", ha, hb);
  printf("corpus compare: %u shaders, status equal %u, keyed in both %u: metallib key equal %u, MSL equal %u, "
         "fingerprint (with build id) different %u\n", n, status_eq, both_ok, key_eq, msl_eq, fp_diff);
  int pass = n > 0 && status_eq == n && key_eq == both_ok && msl_eq == both_ok && fp_diff == both_ok;
  printf("pso_msl_key --corpus-compare: %s\n", pass ? "PASS" : "FAIL");
  return pass ? 0 : 1;
}
static int run_metal_det(const char *dir, unsigned want, const char *out_path) {
  size_t n = 0;
  char **names = list_bins(dir, &n);
  if (!names) return 2;
  FILE *out = fopen(out_path, "w");
  if (!out) return 2;
  unsigned done = 0, failed = 0;
  for (size_t i = 0; i < n && done < want; i++) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", dir, names[i]);
    gpuProgram p;
    gpuOptions go;
    if (!open_with_opts(path, &p, &go)) continue;
    gpuResult r;
    uint8_t key[32];
    char *text = NULL;
    size_t tn = 0;
    int small = gpuMetalKey(&p, &go, &r, key, NULL, &text, &tn) == GPU_OK && tn < 256u * 1024u;
    free(text);
    if (small) {
      gpuResult cr;
      char lx[65] = "-", kx[65];
      if (gpuCompile(&p, &go, &cr) == GPU_OK) sha_hex(cr.lib, cr.bytes, lx);
      else failed++;
      hex32(key, kx);
      fprintf(out, "%s %s %s\n", names[i], kx, lx);
      gpuFree(&cr);
      done++;
    }
    gpuClose(&p);
  }
  for (size_t i = 0; i < n; i++) free(names[i]);
  free(names);
  fclose(out);
  uint64_t c[4];
  shaderMetallibCounters(c);
  printf("metal-det: %u shaders compiled with the real metal (%u failed); metallib counters mem=%llu disk=%llu compiled=%llu "
         "failed=%llu -> %s\n", done, failed, (unsigned long long)c[0], (unsigned long long)c[1], (unsigned long long)c[2],
         (unsigned long long)c[3], out_path);
  return failed ? 1 : 0;
}

int main(int argc, char **argv) {
  if (argc >= 2 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-x")) && getenv("XN_STUB_METAL_LOG"))
    return stub_metal(argc, argv);
  if (argc >= 2 && !strcmp(argv[1], "--child")) return child(argc, argv);
  if (argc >= 4 && !strcmp(argv[1], "--corpus")) return run_corpus(argv[2], argv[3]);
  if (argc >= 4 && !strcmp(argv[1], "--corpus-compare")) return run_corpus_compare(argv[2], argv[3]);
  if (argc >= 5 && !strcmp(argv[1], "--metal-det")) return run_metal_det(argv[2], (unsigned)atoi(argv[3]), argv[4]);
  if (argc >= 2 && strcmp(argv[1], "--neg")) {
    fprintf(stderr, "usage: %s [--neg] | --corpus DIR OUT | --corpus-compare A B | --metal-det DIR N OUT\n", argv[0]);
    return 2;
  }
  g_neg = argc >= 2;
  if (!realpath(argv[0], g_self)) { perror("realpath"); return 2; }
  return run_suite();
}
