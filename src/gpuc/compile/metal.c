// Metal text to a library with Apple's compiler, offline: one process, text in by a pipe, library out by a file. No device.
#include "gpuc.h"
#include "shader.h"
#include "gpuc_build_id.h"
#include "xn_repo_paths.h"
#include <CommonCrypto/CommonDigest.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
static char tool[1024];
static char tool_ver[256];
static int tool_ver_ok = 0;
static int no_tools;   // XNATIVE_METAL_TOOLS=0: as on a Mac without Xcode. Apple's Metal tools are not looked for and never called; airmesh.h and the system's compiler (shaderSystemCompiler) stand in
static char cache_dir[768];
static _Atomic uint64_t tmp_seq = 0;
static _Atomic uint64_t g_metallib_mem_hits = 0;
static _Atomic uint64_t g_metallib_disk_hits = 0;
static _Atomic uint64_t g_metallib_compiles = 0;
static _Atomic uint64_t g_metallib_failed = 0;
static pthread_once_t g_metal_once = PTHREAD_ONCE_INIT;
enum { OWN_AIR_VER = 1 };   // airlib.h, airmesh.h and src/exec/xn_runtime_metal.m: higher whenever they give other bytes
ShaderSystemCompiler shaderSystemCompiler;   // gpuc.h
static pthread_once_t g_env_once = PTHREAD_ONCE_INIT;
static uint32_t g_env_flags = 0;

uint32_t shaderParseEnvFlags(const char *tg64_env, const char *force_dual_env,
                             const char *tripwires_env, const char *hw_rt_env) {
  uint32_t f = SHADER_OPT_ENV_RESOLVED;
  if (tg64_env) {
    int v = atoi(tg64_env);
    if (v > 0) f |= SHADER_OPT_TG64_ON;
    else if (v == 0) f |= SHADER_OPT_TG64_OFF;
  }
  if (force_dual_env && *force_dual_env && !(force_dual_env[0] == '0' && force_dual_env[1] == '\0'))
    f |= SHADER_OPT_FORCE_DUAL;
  if (tripwires_env && atoi(tripwires_env) > 0)
    f |= SHADER_OPT_GPU_TRIPWIRES;
  if (!(hw_rt_env && *hw_rt_env && atoi(hw_rt_env) > 0))
    f |= SHADER_OPT_NO_HW_RT;
  return f;
}

// Weak fallback for link topologies (e.g. test_pso_gate) that compile metal.c without compile.c.
// Strong definition in src/gpuc/compile/compile.c reuses its existing getenv("GPUC_LOOK") (zero new getenv in src/).
__attribute__((weak)) const char *shaderGpucLookDir(void) {
  return NULL;
}

__attribute__((weak)) int xnRawpagesFlag(void) {
  return 0;
}

__attribute__((weak)) int xnReadthroughFlag(void) {
  return 0;
}

__attribute__((weak)) const char *xnHwRtEnv(void) {
  return NULL;
}

static void init_env_flags(void) {
  const char *hwrt = getenv("XNATIVE_HW_RT_COMPILE");
  if (!hwrt || !*hwrt) hwrt = xnHwRtEnv();
  g_env_flags = shaderParseEnvFlags(getenv("XNATIVE_TG64"),
                                    getenv("XNATIVE_FORCE_DUAL"),
                                    getenv("XNATIVE_GPU_TRIPWIRES"),
                                    hwrt);
  if (shaderGpucLookDir()) g_env_flags |= SHADER_OPT_GPUC_LOOK;
  if (xnRawpagesFlag()) g_env_flags |= SHADER_OPT_RAWPAGES | (xnRawpagesFlag() == 2 ? SHADER_OPT_RAWPAGES_W : 0u);
  if (xnReadthroughFlag()) g_env_flags |= SHADER_OPT_READTHROUGH | (xnReadthroughFlag() == 2 ? SHADER_OPT_READTHROUGH_COUNT : 0u) |
                                          (xnReadthroughFlag() == 3 ? SHADER_OPT_READTHROUGH_DESC : 0u) |
                                          (xnReadthroughFlag() == 4 ? SHADER_OPT_READTHROUGH_POISON : 0u);
}

// R86-61 toggles (see shader.h). Read on every call (cheap): code generation and the stage key see the same values.
// "0" = off, "1" = on, anything else = the production default (SHADER_GPUC_R61_DEFAULT_OFF).
static int r61Off(const char *name, uint32_t bit) {
  const char *e = getenv(name);
  if (e && e[0] == '0' && e[1] == 0) return 1;
  if (e && e[0] == '1' && e[1] == 0) return 0;
  return (SHADER_GPUC_R61_DEFAULT_OFF & bit) != 0u;
}
uint32_t shaderGpucR61OffMask(void) {
  return (r61Off("XNATIVE_GPUC_EXEC_DEMAND", SHADER_GPUC_R61_EXEC_DEMAND) ? SHADER_GPUC_R61_EXEC_DEMAND : 0u) |
         (r61Off("XNATIVE_GPUC_CB_RAW_REUSE", SHADER_GPUC_R61_CB_RAW_REUSE) ? SHADER_GPUC_R61_CB_RAW_REUSE : 0u) |
         (r61Off("XNATIVE_GPUC_LATE_IP", SHADER_GPUC_R61_LATE_IP) ? SHADER_GPUC_R61_LATE_IP : 0u);
}
uint32_t shaderGpucR61KeyMask(void) { return shaderGpucR61OffMask() ^ SHADER_GPUC_R61_DEFAULT_OFF; }

static int r69Off(const char *name) {
  const char *e = getenv(name);
  return (e && e[0] == '0' && e[1] == 0) ? 1 : 0;
}
uint32_t shaderGpucR69OffMask(void) {
  return (r69Off("XNATIVE_GPUC_MIN_BUF_SIZE") ? SHADER_GPUC_R69_MIN_BUF_SIZE : 0u) |
         (r69Off("XNATIVE_GPUC_MUL_LEGACY_EXT") ? SHADER_GPUC_R69_MUL_LEGACY_EXT : 0u) |
         (r69Off("XNATIVE_GPUC_ATOM_U32_ONLY") ? SHADER_GPUC_R69_ATOM_U32_ONLY : 0u) |
         (r69Off("XNATIVE_GPUC_NATIVE_F16") ? SHADER_GPUC_R69_NATIVE_F16 : 0u) |
         (r69Off("XNATIVE_GPUC_DXIL_FMF") ? SHADER_GPUC_R69_DXIL_FMF : 0u);
}

uint32_t shaderEnvFlags(void) {
  pthread_once(&g_env_once, init_env_flags);
  return g_env_flags;
}

uint32_t shaderResolveFlags(uint32_t flags) {
  if (flags & SHADER_OPT_ENV_RESOLVED) return flags;
  return (flags & ~SHADER_OPT_ENV_MASK) | shaderEnvFlags();
}

typedef struct MemLibEntry {
  uint8_t key[32];
  uint8_t *lib;
  size_t bytes;
  struct MemLibEntry *next;
} MemLibEntry;
enum { MEM_LIB_BUCKETS = 4096 };
static pthread_mutex_t mem_lib_mu = PTHREAD_MUTEX_INITIALIZER;
static MemLibEntry *mem_lib_tab[MEM_LIB_BUCKETS];

static int mem_lib_get(const uint8_t key[32], uint8_t **lib, size_t *bytes) {
  uint32_t h; memcpy(&h, key, 4);
  pthread_mutex_lock(&mem_lib_mu);
  for (MemLibEntry *e = mem_lib_tab[h & (MEM_LIB_BUCKETS - 1)]; e; e = e->next) {
    if (memcmp(e->key, key, 32) == 0) {
      uint8_t *cp = malloc(e->bytes);
      if (cp) { memcpy(cp, e->lib, e->bytes); *lib = cp; *bytes = e->bytes; }
      pthread_mutex_unlock(&mem_lib_mu);
      return cp != NULL;
    }
  }
  pthread_mutex_unlock(&mem_lib_mu);
  return 0;
}
static void mem_lib_put(const uint8_t key[32], const uint8_t *lib, size_t bytes) {
  uint32_t h; memcpy(&h, key, 4);
  uint32_t b = h & (MEM_LIB_BUCKETS - 1);
  pthread_mutex_lock(&mem_lib_mu);
  for (MemLibEntry *e = mem_lib_tab[b]; e; e = e->next) {
    if (memcmp(e->key, key, 32) == 0) { pthread_mutex_unlock(&mem_lib_mu); return; }
  }
  MemLibEntry *ne = malloc(sizeof *ne);
  uint8_t *cp = malloc(bytes);
  if (ne && cp) {
    memcpy(ne->key, key, 32);
    memcpy(cp, lib, bytes);
    ne->lib = cp; ne->bytes = bytes;
    ne->next = mem_lib_tab[b];
    mem_lib_tab[b] = ne;
  } else { free(ne); free(cp); }
  pthread_mutex_unlock(&mem_lib_mu);
}
static const char *metal_tmp_dir(void) {
  const char *d = getenv("TMPDIR");
  return (d && *d) ? d : "/tmp";
}
static int valid_metal_banner(const char *s) {
  if (!s || !*s) return 0;
  // Require a word boundary before a direct Metal compiler version token
  // ("metal version <digit>" or "metalfe-<digit>", case-insensitive) so
  // unrelated text like "nonmetal version 27" or "Metal compiler unavailable for Xcode version 27" is rejected.
  for (const char *p = s; *p; p++) {
    if (p > s && (isalnum((unsigned char)p[-1]) || p[-1] == '_')) continue;
    if (strncasecmp(p, "metal version ", 14) == 0 && isdigit((unsigned char)p[14])) return 1;
    if (strncasecmp(p, "metalfe-", 8) == 0 && isdigit((unsigned char)p[8])) return 1;
  }
  return 0;
}
static void probe_tool_version(void) {
  tool_ver[0] = 0;
  tool_ver_ok = 0;
  if (!*tool) goto fail;
  const char *tdir = metal_tmp_dir();
  char tpath[512];
  int tn = snprintf(tpath, sizeof tpath, "%s/gpuc_ver_XXXXXX", tdir);
  if (tn < 0 || (size_t)tn >= sizeof tpath) goto fail;
  int fd = mkostemp(tpath, O_CLOEXEC);
  if (fd < 0) goto fail;
  if (unlink(tpath) != 0) { close(fd); goto fail; }
  char *const argv[] = {tool, "--version", NULL};
  posix_spawn_file_actions_t a;
  posix_spawnattr_t attr;
  int a_ok = (posix_spawn_file_actions_init(&a) == 0);
  int attr_ok = (posix_spawnattr_init(&attr) == 0);
  int setup_ok = a_ok && attr_ok &&
                 posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) == 0 &&
                 posix_spawn_file_actions_adddup2(&a, fd, 1) == 0 &&
                 posix_spawn_file_actions_adddup2(&a, fd, 2) == 0;
  pid_t pid = 0;
  int sp = setup_ok ? posix_spawn(&pid, tool, &a, &attr, argv, environ) : -1;
  if (a_ok) posix_spawn_file_actions_destroy(&a);
  if (attr_ok) posix_spawnattr_destroy(&attr);
  int st = -1;
  int waited = 0;
  if (sp == 0) {
    while (waitpid(pid, &st, 0) < 0) {
      if (errno != EINTR) break;
    }
    waited = (WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }
  char buf[2048];
  size_t got = 0;
  int read_ok = 0;
  if (waited && lseek(fd, 0, SEEK_SET) == 0) {
    for (;;) {
      if (got + 1 >= sizeof buf) {
        // Output exceeded buffer capacity (truncated banner): reject.
        read_ok = 0;
        break;
      }
      ssize_t r = read(fd, buf + got, sizeof buf - 1 - got);
      if (r > 0) {
        got += (size_t)r;
      } else if (r == 0) {
        read_ok = 1;
        break;
      } else if (errno == EINTR) {
        continue;
      } else {
        read_ok = 0;
        break;
      }
    }
  }
  close(fd);
  if (!read_ok || got == 0 || memchr(buf, 0, got) != NULL) goto fail;
  buf[got] = 0;
  // Strip `InstalledDir:` (contains a random cryptex mount suffix that changes across reboots)
  // while keeping the compiler version and target triple lines.
  char *inst = strstr(buf, "InstalledDir:");
  if (inst) *inst = 0;
  size_t use_len = strlen(buf);
  // Normalize whitespace/newlines into a single compact version string; reject truncation.
  size_t o = 0;
  int prev_sp = 1;
  for (size_t i = 0; i < use_len; i++) {
    unsigned char ch = (unsigned char)buf[i];
    if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
      if (!prev_sp) {
        if (o + 1 >= sizeof tool_ver) goto fail;
        tool_ver[o++] = ' ';
        prev_sp = 1;
      }
    } else if (ch >= 0x20 && ch < 0x7f) {
      if (o + 1 >= sizeof tool_ver) goto fail;
      tool_ver[o++] = (char)ch;
      prev_sp = 0;
    }
  }
  while (o > 0 && tool_ver[o - 1] == ' ') o--;
  tool_ver[o] = 0;
  if (valid_metal_banner(tool_ver)) {
    tool_ver_ok = 1;
    return;
  }
fail:
  tool_ver[0] = 0;
  tool_ver_ok = 0;
  fprintf(stderr, "[SHADER_CACHE] WARN: Metal toolchain version probe failed (tool=%s); bypassing persistent shader disk caches for this process\n",
          *tool ? tool : "(none)");
}
#define MOUNTED_METAL "/var/run/com.apple.security.cryptexd/mnt/com.apple.MobileAsset.MetalToolchain*/Metal.xctoolchain/usr/bin/metal"
static void find(void) {
  const char *cbase = getenv("XNATIVE_CACHE_DIR");
  if (cbase && *cbase) snprintf(cache_dir, sizeof cache_dir, "%s/metallib", cbase);
  else if (!xnRepoPath(cache_dir, sizeof cache_dir, "caches/xnative/metallib"))
    snprintf(cache_dir, sizeof cache_dir, "caches/xnative/metallib");
  const char *way = getenv("XNATIVE_METAL_TOOLS");
  if (way && !strcmp(way, "0")) {   // the name takes the toolchain's place in every key: other compilers, other files
    char build[64] = ""; size_t bn = sizeof build; if (sysctlbyname("kern.osversion", build, &bn, NULL, 0) || !*build) return;
    snprintf(tool_ver, sizeof tool_ver, "no Metal tools: own library writer %d, compiler of macOS %.40s", OWN_AIR_VER, build);
    no_tools = tool_ver_ok = 1; return;
  }
  const char *set = getenv("GPU_METAL");
  if (set && access(set, X_OK) == 0) snprintf(tool, sizeof tool, "%s", set);
  // The Metal toolchain is a downloadable component that the system mounts on demand, and a reboot unmounts it. Until something
  // mounts it again, Xcode's `metal` only says the toolchain is missing, and every shader not yet in the cache fails (2026-12-03:
  // a run after a reboot stalled at the first such shader). `xcrun metal` against an installed Xcode mounts it, so try that once.
  if (!*tool) {
    static const char *const xcodes[] = {"/Applications/Xcode-27.1.0.app/Contents/Developer", "/Applications/Xcode.app/Contents/Developer"};
    for (int pass = 0; pass < 2 && !*tool; pass++) {
      glob_t g;
      if (!glob(MOUNTED_METAL, 0, 0, &g) && g.gl_pathc) snprintf(tool, sizeof tool, "%s", g.gl_pathv[g.gl_pathc - 1]);
      globfree(&g);
      if (*tool || pass) break;
      for (size_t i = 0; i < sizeof xcodes / sizeof *xcodes; i++) {
        if (access(xcodes[i], X_OK) != 0) continue;
        char dev[256];
        snprintf(dev, sizeof dev, "DEVELOPER_DIR=%s", xcodes[i]);
        char *const argv[] = {"/usr/bin/xcrun", "metal", "--version", NULL};
        char *const env[] = {dev, "PATH=/usr/bin:/bin", NULL};
        posix_spawn_file_actions_t a;
        posix_spawnattr_t attr;
        int a_ok = (posix_spawn_file_actions_init(&a) == 0);
        int attr_ok = (posix_spawnattr_init(&attr) == 0);
        int ok_setup = a_ok && attr_ok &&
                       posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) == 0 &&
                       posix_spawn_file_actions_addopen(&a, 1, "/dev/null", O_WRONLY, 0) == 0 &&
                       posix_spawn_file_actions_addopen(&a, 2, "/dev/null", O_WRONLY, 0) == 0;
        pid_t pid = 0;
        int st = 0;
        if (ok_setup && posix_spawn(&pid, argv[0], &a, &attr, argv, env) == 0)
          while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        if (a_ok) posix_spawn_file_actions_destroy(&a);
        if (attr_ok) posix_spawnattr_destroy(&attr);
        break;
      }
    }
  }
  if (!*tool) {
    static const char *const cands[] = {
      "/Applications/Xcode-27.1.0.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/metal",
      "/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/metal",
    };
    for (size_t i = 0; i < sizeof cands / sizeof *cands; i++) {
      if (access(cands[i], X_OK) == 0) { snprintf(tool, sizeof tool, "%s", cands[i]); break; }
    }
  }
  probe_tool_version();
}
int shaderNoMetalTools(void) { pthread_once(&g_metal_once, find); return no_tools; }
const char *shaderToolchainVersion(void) {
  pthread_once(&g_metal_once, find);
  return tool_ver_ok ? tool_ver : "";
}
const char *shaderGpucBuildId(void) {
  return XN_GPUC_BUILD_ID;
}

static void cc_sha256_update_cb(void *ctx, const void *buf, size_t len) {
  CC_SHA256_CTX *sha = (CC_SHA256_CTX *)ctx;
  const uint8_t *p = (const uint8_t *)buf;
  while (len > 0) {
    CC_LONG chunk = (len > (size_t)0x40000000u) ? (CC_LONG)0x40000000u : (CC_LONG)len;
    CC_SHA256_Update(sha, p, chunk);
    p += chunk;
    len -= (size_t)chunk;
  }
}

void shaderFingerprintFromFlags(uint32_t shader_opt_flags,
                                const char *gpuc_build_id,
                                const char *toolchain_ver,
                                XnShaderFingerprint *out) {
  if (!out) return;
  uint32_t resolved = shaderResolveFlags(shader_opt_flags);
  const char *gid = gpuc_build_id ? gpuc_build_id : shaderGpucBuildId();
  const char *tc = toolchain_ver ? toolchain_ver : shaderToolchainVersion();
  xnShaderFingerprintFill(out, gid, tc, resolved);
}

void shaderFingerprintDigest(const XnShaderFingerprint *fp, uint8_t out_sha256[32]) {
  if (!out_sha256) return;
  XnShaderFingerprint empty;
  if (!fp) {
    memset(&empty, 0, sizeof empty);
    fp = &empty;
  }
  CC_SHA256_CTX sha;
  CC_SHA256_Init(&sha);
  xnShaderFingerprintFeed(fp, cc_sha256_update_cb, &sha);
  CC_SHA256_Final(out_sha256, &sha);
}

void shaderFingerprintHex(const XnShaderFingerprint *fp, char out_hex[65]) {
  if (!out_hex) return;
  uint8_t dig[32];
  shaderFingerprintDigest(fp, dig);
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    out_hex[2 * i] = H[dig[i] >> 4];
    out_hex[2 * i + 1] = H[dig[i] & 15];
  }
  out_hex[64] = '\0';
}

// Everything `metal` is told besides the text: its options in argv order, then the output file's name. The compile and the key
// both take them from here, so no option can reach the compiler without reaching the key (PSO-CACHE-MSL-KEY).
enum { METAL_OPTS_MAX = 12 };
static const char metal_out_name[] = "lib.metallib";
static int metal_options(size_t msl_len, int fast_math, int preserve_inv, const char *opt[METAL_OPTS_MAX]) {
  // -Os for large shaders (>= 1 MiB MSL) so metal cleans up allocas & stamps optsize for AGXMetalG17X without quadratic -O2
  // unrolling. Under fast_math, -fmetal-math-mode=relaxed (preserves NaNs & Infs).
  int giant = (msl_len >= 8u * 1024u * 1024u);
  int big = (msl_len >= 1024u * 1024u);
  int n = 0;
  opt[n++] = "-x"; opt[n++] = "metal";
  opt[n++] = "-std=metal4.0";
  opt[n++] = "-fbracket-depth=4096";
  opt[n++] = giant ? "-Oz" : big ? "-Os" : (fast_math ? "-O2" : "-O1");
  opt[n++] = "-w";
  if (fast_math) {
    opt[n++] = "-fmetal-math-mode=relaxed";
  } else {
    opt[n++] = "-fno-fast-math";
    opt[n++] = "-ffp-contract=off";
  }
  if (preserve_inv) opt[n++] = "-fpreserve-invariance";
  opt[n++] = "-";  // the text comes by standard input, so no path of ours is in the library
  return n;
}
// Variables of the environment `metal` inherits (posix_spawn with environ) that can choose its SDK, toolchain or deployment
// target, add options (clang's driver reads CCC_OVERRIDE_OPTIONS) or add headers to the search path. Read from environ itself,
// the very array the compile passes on; nothing here configures xnative.
static const char *const metal_env_keys[] = {"SDKROOT", "MACOSX_DEPLOYMENT_TARGET", "DEVELOPER_DIR", "TOOLCHAINS",
                                             "CCC_OVERRIDE_OPTIONS", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH"};

static void sha_lp(CC_SHA256_CTX *sha, const void *p, size_t n) {
  uint8_t len_le[8];
  for (int i = 0; i < 8; i++) len_le[i] = (uint8_t)(((uint64_t)n >> (i * 8)) & 0xffu);
  CC_SHA256_Update(sha, len_le, sizeof len_le);
  if (p && n) cc_sha256_update_cb(sha, p, n);
}

// Key of the library `metal` makes: exactly what the compiler receives (PSO-CACHE-MSL-KEY).
//   - the MSL bytes (every #define is in them: the text comes by stdin, there are no -D options, no function constants);
//   - the options and output name (metal_options), and the environment that can steer the compiler (metal_env_keys);
//   - the toolchain: the normalized `metal --version` banner (compiler version, build, target triple) in the fingerprint;
//   - the fingerprint's mode bytes, and any field added to it later (xnShaderFingerprintFeed): redundant with the text and
//     options, kept so that the key fails closed.
// XN_GPUC_BUILD_ID is blanked: it names the translator, and the translator's output is the MSL hashed here, so a gpuc commit that
// leaves the MSL alone keeps the library, and with it the pipeline archive key (a hash of the library bytes, cache.m keyOf).
// The level-1 stage cache (guest blob -> library, gfx_pso.c) keeps the build id; a miss there only re-translates.
// The GPU the pipeline is compiled for is not here: `metal` makes AIR for any GPU; the archive identity carries device and OS.
void shaderMetallibKey(const XnShaderFingerprint *fp,
                       const char *msl_text, size_t msl_len,
                       int preserve_inv,
                       uint8_t out_sha256[32]) {
  if (!out_sha256) return;
  XnShaderFingerprint k;
  if (fp) k = *fp;
  else memset(&k, 0, sizeof k);
  xnShaderZeroBytes(k.gpuc_build_id, sizeof k.gpuc_build_id);
  size_t eff_len = msl_text ? msl_len : 0u;
  uint8_t fp_dig[32];
  shaderFingerprintDigest(&k, fp_dig);
  const char *opt[METAL_OPTS_MAX];
  int nopt = metal_options(eff_len, k.fast_math ? 1 : 0, preserve_inv ? 1 : 0, opt);
  CC_SHA256_CTX sha;
  CC_SHA256_Init(&sha);
  static const char tag[19] = "XN_METALLIB_KEY_V3";
  CC_SHA256_Update(&sha, tag, sizeof tag);
  CC_SHA256_Update(&sha, fp_dig, sizeof fp_dig);
  sha_lp(&sha, NULL, (size_t)nopt);
  for (int i = 0; i < nopt; i++) sha_lp(&sha, opt[i], strlen(opt[i]));
  sha_lp(&sha, metal_out_name, sizeof metal_out_name - 1);
  for (size_t i = 0; i < sizeof metal_env_keys / sizeof *metal_env_keys; i++) {
    const char *v = NULL;
    size_t kl = strlen(metal_env_keys[i]);
    for (char **e = environ; e && *e && !v; e++)
      if (strncmp(*e, metal_env_keys[i], kl) == 0 && (*e)[kl] == '=') v = *e + kl + 1;
    uint8_t set = v ? 1u : 0u;
    sha_lp(&sha, metal_env_keys[i], strlen(metal_env_keys[i]));
    CC_SHA256_Update(&sha, &set, 1);
    if (v) sha_lp(&sha, v, strlen(v));
  }
  sha_lp(&sha, msl_text, eff_len);
  CC_SHA256_Final(out_sha256, &sha);
}

static int read_exact_fd(int fd, uint8_t *buf, size_t n) {
  size_t off = 0;
  while (off < n) {
    size_t chunk = n - off;
    if (chunk > (1u << 20)) chunk = (1u << 20);
    ssize_t r = read(fd, buf + off, chunk);
    if (r > 0) {
      off += (size_t)r;
    } else if (r < 0 && errno == EINTR) {
      continue;
    } else {
      return 0;
    }
  }
  return 1;
}

static int write_exact_fd(int fd, const uint8_t *buf, size_t n) {
  size_t off = 0;
  while (off < n) {
    size_t chunk = n - off;
    if (chunk > (1u << 20)) chunk = (1u << 20);
    ssize_t w = write(fd, buf + off, chunk);
    if (w > 0) {
      off += (size_t)w;
    } else if (w < 0 && errno == EINTR) {
      continue;
    } else {
      return 0;
    }
  }
  return 1;
}

// Validate full Apple MetalLib v1/v2/v4 88-byte binary header against exact buffer length `sz`:
// magic "MTLB", embedded file_size (offset 16, u64 LE) == sz, and all 4 section (off, len) pairs
// at offsets 24..87 within [0, sz] with function list starting at >= 88.
static int valid_metallib_blob(const uint8_t *buf, size_t sz) {
  if (!buf || sz < 88u || memcmp(buf, "MTLB", 4) != 0) return 0;
  uint64_t hdr_size = 0;
  memcpy(&hdr_size, buf + 16, sizeof hdr_size);
  if (hdr_size != (uint64_t)sz) return 0;
  uint64_t fn_off = 0;
  memcpy(&fn_off, buf + 24, sizeof fn_off);
  if (fn_off < 88u || fn_off > hdr_size) return 0;
  for (size_t i = 0; i < 4; i++) {
    uint64_t sec_off = 0, sec_sz = 0;
    memcpy(&sec_off, buf + 24 + i * 16, sizeof sec_off);
    memcpy(&sec_sz, buf + 32 + i * 16, sizeof sec_sz);
    if (sec_off > hdr_size || sec_sz > hdr_size - sec_off) return 0;
  }
  return 1;
}

// MSC 4.0.4 honors PositionInvariance on VS but can omit air.invariant
// from a mesh vertex. Round-trip through the installed Metal tools and
// require the same position metadata as [[position, invariant]] in MSL.
// Reject unknown layouts, missing tools or assembly errors back to MSL.
static int meshTool(const char *name, char *arg, char *input, char *output, int dump) {
  const char *slash = strrchr(tool, '/');
  char path[1100];
  if (!slash) return 0;
  snprintf(path, sizeof path, "%.*s/%s", (int)(slash - tool), tool, name);
  char *argv[] = {path, arg, input, output, NULL};
  if (dump) argv[3] = NULL;
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attr;
  if (posix_spawn_file_actions_init(&actions)) return 0;
  int ok = !posix_spawnattr_init(&attr);
  if (ok) {
    pid_t pid;
    ok = !posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) &&
         !posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0) &&
         !posix_spawn_file_actions_addopen(&actions, 1, dump ? output : "/dev/null",
                                           dump ? O_WRONLY | O_CREAT | O_EXCL : O_WRONLY, 0600) &&
         !posix_spawn_file_actions_adddup2(&actions, 2, 2) &&
         !posix_spawn(&pid, path, &actions, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    if (ok) {
      int status;
      pid_t rc;
      do { rc = waitpid(pid, &status, 0); } while (rc < 0 && errno == EINTR);
      ok = rc == pid && WIFEXITED(status) && !WEXITSTATUS(status);
    }
  }
  posix_spawn_file_actions_destroy(&actions);
  return ok;
}

static uint8_t *meshReadFile(const char *path, size_t *n) {
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return NULL;
  struct stat st;
  uint8_t *buf = NULL;
  if (!fstat(fd, &st) && st.st_size > 0 && st.st_size <= (128 << 20)) {
    *n = (size_t)st.st_size;
    buf = malloc(*n + 1);
    if (buf && !read_exact_fd(fd, buf, *n)) { free(buf); buf = NULL; }
    if (buf) buf[*n] = 0;
  }
  close(fd);
  return buf;
}

// MSC 4.0.4 emits the real clip array and, for the same signature, a
// redundant user varying that has no store. Metal charges for both. Only
// compact the known single-array layout after confirming every clip plane
// has a dedicated write and the duplicate is never written.
static int meshCompactClip(char *air) {
  const char user[] = "!\"user(sv_clipdistance0)\"";
  char *dup = strstr(air, user);
  if (!dup) return 1;
  char *type = strstr(air, "!\"air.mesh_type_info\", !");
  char *length = strstr(air, "!\"air.clip_distance_array_size\", i32 ");
  unsigned list, id, slot, count;
  if (!type || !length || strstr(dup+1, "!\"user(sv_clipdistance") ||
      sscanf(type, "!\"air.mesh_type_info\", !%u,", &list) != 1 ||
      sscanf(length, "!\"air.clip_distance_array_size\", i32 %u,", &count) != 1 ||
      !count || count > 4) return 0;
  char *line = dup;
  while (line > air && line[-1] != '\n') --line;
  if (sscanf(line, "!%u = !{!\"air.mesh_vertex_data\", i32 %u,", &id, &slot) != 2 || slot >= 32) return 0;
  char key[64];
  snprintf(key, sizeof key, "\n!%u = !{", list);
  char *members = strstr(air, key);
  if (!members) return 0;
  snprintf(key, sizeof key, ", !%u", id);
  char *ref = strstr(members, key), *end = strchr(members, '}');
  if (!ref || !end || ref >= end || (ref[strlen(key)] != ',' && ref[strlen(key)] != '}')) return 0;
  memmove(ref, ref + strlen(key), strlen(ref + strlen(key)) + 1);
  unsigned written = 0;
  for (char *s = air; (s = strstr(s, "call void @air.set_clip_distance_mesh(")); ++s) {
    char *arg = strchr(s, ',');
    unsigned plane;
    if (!arg || sscanf(arg, ", i32 %u,", &plane) != 1 || plane >= count) return 0;
    written |= 1u << plane;
  }
  if (written != (1u << count) - 1) return 0;
  // Renumber both stores and metadata in lockstep. Keep the text size
  // constant so a decimal width change cannot shift later fields.
  const char *markers[] = {"call void @air.set_vertex_data_mesh.", "!\"air.mesh_vertex_data\""};
  for (unsigned pass = 0; pass < 2; ++pass) {
    for (char *s = air; (s = strstr(s, markers[pass])); ++s) {
      char *arg = strchr(s, ',');
      if (!arg || strncmp(arg, ", i32 ", 6)) return 0;
      char *after;
      unsigned long index = strtoul(arg+6, &after, 10);
      if (*after != ',' || index >= 32 || (!pass && index == slot)) return 0;
      if (index <= slot) continue;
      char buf[16];
      int n = snprintf(buf, sizeof buf, "%lu", index-1);
      if (n <= 0 || n > after-(arg+6)) return 0;
      memset(arg+6, ' ', after-(arg+6));
      memcpy(after-n, buf, n);
    }
  }
  return 1;
}

// MSC 4.0.4 places 4-byte-aligned air.clip_distance before 16-byte-aligned
// air.position / float4 vertex outputs in air.mesh_type_info's vertex field list.
// Metal lays out mesh vertex outputs in metadata order with natural alignment, so
// a non-multiple-of-4 clip array introduces up to 12B/vertex of alignment hole
// (+1536B for 128 vertices, pushing 31744B meshes to 33280B > 32768B). Moving the
// clip_distance metadata ref to the end of the vertex list eliminates the hole
// without altering any slot index or store intrinsic.
static int meshPackClipLast(char *air) {
  char *clip = strstr(air, "!{!\"air.clip_distance\", ");
  if (!clip) return 1;
  char *line = clip;
  while (line > air && line[-1] != '\n') --line;
  unsigned clip_id = 0, list = 0;
  if (sscanf(line, "!%u = !{!\"air.clip_distance\", ", &clip_id) != 1) return 1;
  char *type = strstr(air, "!\"air.mesh_type_info\", !");
  if (!type || sscanf(type, "!\"air.mesh_type_info\", !%u,", &list) != 1) return 1;
  char key[32], tok[32];
  snprintf(key, sizeof key, "\n!%u = !{", list);
  char *members = strstr(air, key);
  if (!members) return 1;
  char *lbrace = strchr(members, '{'), *rbrace = lbrace ? strchr(lbrace, '}') : NULL;
  if (!lbrace || !rbrace) return 1;
  int tlen = snprintf(tok, sizeof tok, "!%u", clip_id);
  if (tlen <= 0) return 1;
  char *pos = lbrace + 1;
  while (pos < rbrace) {
    char *hit = strstr(pos, tok);
    if (!hit || hit >= rbrace) return 1;
    int left_ok = (hit == lbrace + 1) || (hit[-1] == ' ' && hit[-2] == ',');
    if (left_ok) {
      if (hit + tlen == rbrace) return 1; // already last
      if (hit + tlen + 2 <= rbrace && hit[tlen] == ',' && hit[tlen + 1] == ' ') {
        size_t rest = (size_t)(rbrace - (hit + tlen + 2));
        memmove(hit, hit + tlen + 2, rest);
        memcpy(hit + rest, ", ", 2);
        memcpy(hit + rest + 2, tok, (size_t)tlen);
        return 1;
      }
    }
    pos = hit + 1;
  }
  return 1;
}

#include "airmesh.h"
int gpuFinalizeMeshLibrary(uint8_t **lib, size_t *size) {
  pthread_once(&g_metal_once, find);
  if (no_tools) {
    const char *why = "";
    const int done = airMeshFinish(lib, size, &why);
    if (!done) fprintf(stderr, "[NO_TOOLS] mesh library not understood (%s): the shader goes another way\n", why);
    return done;
  }
  char dir[512], input[544], text[544], assembly[544], air[544], out[544];
  int len = snprintf(dir, sizeof dir, "%s/gpucXXXXXX", metal_tmp_dir());
  if (!tool_ver_ok || len < 0 || (size_t)len >= sizeof dir || !mkdtemp(dir)) return 0;
  snprintf(input, sizeof input, "%s/in.metallib", dir);
  snprintf(text, sizeof text, "%s/dump.txt", dir);
  snprintf(assembly, sizeof assembly, "%s/mesh.ll", dir);
  snprintf(air, sizeof air, "%s/mesh.air", dir);
  snprintf(out, sizeof out, "%s/out.metallib", dir);
  size_t n;
  char *dump = NULL;
  int fd = open(input, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  int ok = fd >= 0 && write_exact_fd(fd, *lib, *size);
  if (fd >= 0 && close(fd)) ok = 0;
  if (ok && meshTool("metal-objdump", "-d", input, text, 1))
    dump = (char *)meshReadFile(text, &n);
  ok = 0;
  char *start = dump ? strstr(dump, "source_filename = ") : NULL;
  if (start && (!meshCompactClip(start) || !meshPackClipLast(start))) goto done;
  const char key[] = "!{!\"air.position\", ";
  char *pos = start ? strstr(start, key) : NULL;
  if (!pos || strstr(pos + 1, key) || !strstr(start, "!air.mesh = ")) goto done;
  pos += strlen(key);
  int invariant = !strncmp(pos, "!\"air.invariant\"", 16);
  if (!invariant && strncmp(pos, "!\"air.arg_type_name\"", 20)) goto done;
  fd = open(assembly, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) goto done;
  const char *inv = invariant ? "" : "!\"air.invariant\", ";
  int wrote = write_exact_fd(fd, (uint8_t *)start, pos - start) &&
              write_exact_fd(fd, (const uint8_t *)inv, strlen(inv)) &&
              write_exact_fd(fd, (uint8_t *)pos, strlen(pos));
  if (close(fd) || !wrote || !meshTool("metal-as", assembly, "-o", air, 0) ||
      !meshTool("metallib", air, "-o", out, 0)) goto done;
  uint8_t *buf = meshReadFile(out, &n);
  if (buf && valid_metallib_blob(buf, n)) {
    free(*lib);
    *lib = buf;
    *size = n;
    ok = 1;
  } else free(buf);
done:
  free(dump);
  unlink(input); unlink(text); unlink(assembly); unlink(air); unlink(out);
  rmdir(dir);
  return ok;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"   // airlib.h and airmesh.h hold more than is needed here
#include "airfence.h"
#pragma clang diagnostic pop
// A compute program that doesn't talk to other groups: its group barriers without the fence for the whole device (airfence.h). How many; 0: *lib is as it was.
int gpuNearBarrier(uint8_t **lib, size_t *size) {
  const char *why = ""; const int n = airFenceNear(lib, size, &why);
  if (!n && why[0]) fprintf(stderr, "[BARRIER] a barrier keeps its fence for the whole device: %s\n", why);
  return n;
}

#include "airreads.h"
void gpuConstReads(uint8_t **lib, size_t *size, int text) {
  const char *why;
  if (!airReads(lib, size, text, &why)) fprintf(stderr, "[CONST_READS] pixel library left alone: %s\n", why);
}

// SHADER_FORM_CUT: the library of a compute program with its large plain parts as functions of their own (cut.h), by Apple's own tools as above. Whatever goes wrong, *lib stays as it was and 0 comes back.
// kinds: heap entry i may be constant memory (SHADER_FORM_CONST, constmem.h), done before the cut; nkinds 0: nothing of that.
#include "cut.h"
#include "aircut.h"
#include "airconst.h"
#include "constmem.h"
int gpuReworkLibrary(uint8_t **lib, size_t *size, int want_cut, const uint8_t *kinds, uint32_t nkinds) {
  want_cut = want_cut && *size >= CUT_SMALL;   // else no need to print it
  if (!want_cut && !nkinds) return 0;
  pthread_once(&g_metal_once, find);
  char dir[512], input[544], text[544], assembly[544], air[544], out[544];
  static atomic_flag told = ATOMIC_FLAG_INIT;
  if (no_tools) {   // the same on the bitcode itself
    uint32_t parts = 0, instructions = 0, pointers = 0, reads = 0; const char *why = "", *cwhy = "";
    const int moved = nkinds && airConst(lib, size, kinds, nkinds, &pointers, &reads, &cwhy), ok = want_cut && airCut(lib, size, CUT_WORTH, &parts, &instructions, &why);
    if (ok || moved) fprintf(stderr, "[CUT] %u instructions, %u parts, %u pointers to constant memory with %u reads, without Apple's tools\n", instructions, parts, pointers, reads);
    return ok || moved;
  }
  if (!tool_ver_ok) {   // a Mac without Apple's Metal tools: same picture, today's speed
    if (!atomic_flag_test_and_set(&told)) fprintf(stderr, "[CUT] Apple's Metal tools are not on this Mac: large compute shaders stay in one piece (said once)\n");
    return 0;
  }
  const int len = snprintf(dir, sizeof dir, "%s/gpucXXXXXX", metal_tmp_dir());
  if (len < 0 || (size_t)len >= sizeof dir || !mkdtemp(dir)) return 0;
  snprintf(input, sizeof input, "%s/in.metallib", dir);
  snprintf(text, sizeof text, "%s/dump.txt", dir);
  snprintf(assembly, sizeof assembly, "%s/cut.ll", dir);
  snprintf(air, sizeof air, "%s/cut.air", dir);
  snprintf(out, sizeof out, "%s/out.metallib", dir);
  size_t n = 0; uint32_t parts = 0, instructions = 0;
  char *dump = NULL, *cut = NULL;
  int fd = open(input, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600), ok = fd >= 0 && write_exact_fd(fd, *lib, *size);
  if (fd >= 0 && close(fd)) ok = 0;
  if (ok && meshTool("metal-objdump", "-d", input, text, 1)) dump = (char *)meshReadFile(text, &n);
  const char *start = dump ? strstr(dump, "source_filename = ") : NULL;
  uint32_t pointers = 0, reads = 0;
  if (start && nkinds) cut = constText(start, kinds, nkinds, &n, &pointers, &reads);
  if (start && want_cut) { char *t = cutText(cut ? cut : start, CUT_WORTH, &n, &parts, &instructions); if (t) { free(cut); cut = t; } else if (cut) n = strlen(cut); }
  ok = 0;
  if (cut && (fd = open(assembly, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)) >= 0) {
    ok = write_exact_fd(fd, (const uint8_t *)cut, n);
    if (close(fd)) ok = 0;
    ok = ok && meshTool("metal-as", assembly, "-o", air, 0) && meshTool("metallib", air, "-o", out, 0);
    uint8_t *buf = ok ? meshReadFile(out, &n) : NULL;
    ok = buf && valid_metallib_blob(buf, n);
    if (ok) { free(*lib); *lib = buf; *size = n; } else free(buf);
    fprintf(stderr, "[CUT] %u instructions, %u parts, %u pointers to constant memory with %u reads%s\n", instructions, parts, pointers, reads, ok ? "" : ": Apple's tools refused the text, the library stays as it was");
  }
  free(dump); free(cut);
  unlink(input); unlink(text); unlink(assembly); unlink(air); unlink(out);
  rmdir(dir);
  return ok;
}

// Open (and optionally create) cache_dir component-by-component using O_DIRECTORY|O_NOFOLLOW
// so no intermediate or leaf symlink can be followed. Maps only macOS OS root symlinks (/tmp, /var),
// and supports relative paths starting from ".".
static int open_cache_dirfd(const char *path, int create_if_missing) {
  if (!path || !*path) {
    errno = EINVAL;
    return -1;
  }
  char norm[1024];
  const char *p = path;
  int cur = -1;
  if (path[0] == '/') {
    if (strncmp(path, "/tmp/", 5) == 0 || strcmp(path, "/tmp") == 0) {
      int n = snprintf(norm, sizeof norm, "/private%s", path);
      if (n <= 0 || (size_t)n >= sizeof norm) return -1;
      p = norm;
    } else if (strncmp(path, "/var/", 5) == 0 || strcmp(path, "/var") == 0) {
      int n = snprintf(norm, sizeof norm, "/private%s", path);
      if (n <= 0 || (size_t)n >= sizeof norm) return -1;
      p = norm;
    }
    cur = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  } else {
    cur = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  }
  if (cur < 0) return -1;
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *s = p;
    while (*p && *p != '/') p++;
    size_t clen = (size_t)(p - s);
    if (clen == 1 && s[0] == '.') continue;
    if (clen == 0 || clen >= 256 || (clen == 2 && s[0] == '.' && s[1] == '.')) {
      close(cur);
      errno = EINVAL;
      return -1;
    }
    char comp[256];
    memcpy(comp, s, clen);
    comp[clen] = '\0';
    int next = openat(cur, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (next < 0 && errno == ENOENT && create_if_missing) {
      if (mkdirat(cur, comp, 0755) == 0 || errno == EEXIST) {
        next = openat(cur, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      }
    }
    close(cur);
    if (next < 0) return -1;
    cur = next;
  }
  return cur;
}

static void lib_to_disk(const char *fname, const uint8_t *lib, size_t bytes) {
  if (*fname && valid_metallib_blob(lib, bytes)) {
    int cdir_fd = open_cache_dirfd(cache_dir, 1);
    if (cdir_fd < 0) {
      fprintf(stderr, "[SHADER_CACHE] WARN: metallib cache dir open failed (%s: %s)\n",
              cache_dir, strerror(errno));
    } else {
      char ftmp[160];
      uint64_t seq = atomic_fetch_add_explicit(&tmp_seq, 1, memory_order_relaxed);
      int ftn = snprintf(ftmp, sizeof ftmp, "%s.%d.%llu.tmp", fname, (int)getpid(), (unsigned long long)seq);
      if (ftn <= 0 || (size_t)ftn >= sizeof ftmp) {
        fprintf(stderr, "[SHADER_CACHE] WARN: metallib temp filename truncated for %s\n", fname);
      } else {
        int cw = openat(cdir_fd, ftmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (cw < 0) {
          fprintf(stderr, "[SHADER_CACHE] WARN: metallib cache temp openat(%s/%s) failed: %s\n",
                  cache_dir, ftmp, strerror(errno));
        } else {
          int w_ok = write_exact_fd(cw, lib, bytes);
          if (w_ok && fsync(cw) != 0) w_ok = 0;
          if (close(cw) != 0) w_ok = 0;
          if (!w_ok) {
            int saved_e = errno;
            if (unlinkat(cdir_fd, ftmp, 0) != 0 && errno != ENOENT) {
              fprintf(stderr, "[SHADER_CACHE] WARN: metallib cache unlinkat(%s/%s) failed: %s\n",
                      cache_dir, ftmp, strerror(errno));
            }
            fprintf(stderr, "[SHADER_CACHE] WARN: metallib cache write/fsync failed (%s/%s: %s)\n",
                    cache_dir, ftmp, strerror(saved_e));
          } else if (renameat(cdir_fd, ftmp, cdir_fd, fname) != 0) {
            int saved_e = errno;
            if (unlinkat(cdir_fd, ftmp, 0) != 0 && errno != ENOENT) {
              fprintf(stderr, "[SHADER_CACHE] WARN: metallib cache unlinkat(%s/%s) failed: %s\n",
                      cache_dir, ftmp, strerror(errno));
            }
            fprintf(stderr, "[SHADER_CACHE] WARN: metallib cache renameat(%s -> %s) failed: %s\n",
                    ftmp, fname, strerror(saved_e));
          } else if (fsync(cdir_fd) != 0) {
            fprintf(stderr, "[SHADER_CACHE] WARN: metallib cache dir fsync(%s) failed: %s\n",
                    cache_dir, strerror(errno));
          }
        }
      }
      close(cdir_fd);
    }
  }
}

int shaderCompileMetalWithFingerprint(const char *msl_text, size_t msl_len,
                                      const XnShaderFingerprint *fp, int preserve_inv,
                                      uint8_t **out_lib, size_t *out_bytes, char why[160]) {
  if (!out_lib || !out_bytes) return 0;
  *out_lib = NULL;
  *out_bytes = 0;
  if (why) why[0] = '\0';
  pthread_once(&g_metal_once, find);
  if (!*tool && !(no_tools && shaderSystemCompiler)) {
    atomic_fetch_add_explicit(&g_metallib_failed, 1, memory_order_relaxed);
    if (why) snprintf(why, 160, "host-limit: no Metal compiler");
    return 0;
  }
  if (!msl_text && msl_len > 0) {
    atomic_fetch_add_explicit(&g_metallib_failed, 1, memory_order_relaxed);
    if (why) snprintf(why, 160, "host-limit: null Metal source");
    return 0;
  }

  XnShaderFingerprint eff_fp;
  if (fp) eff_fp = *fp;
  else shaderFingerprintFromFlags(0u, NULL, NULL, &eff_fp);

  uint8_t dig[CC_SHA256_DIGEST_LENGTH];
  shaderMetallibKey(&eff_fp, msl_text, msl_len, preserve_inv, dig);
  if (mem_lib_get(dig, out_lib, out_bytes)) {
    atomic_fetch_add_explicit(&g_metallib_mem_hits, 1, memory_order_relaxed);
    return 1;
  }

  // The key carries the toolchain the fingerprint names; only when that is the compiler this process runs may the library go to
  // disk. The build id is not checked: the key does not hold it (shaderMetallibKey).
  size_t tv_len = tool_ver_ok ? strlen(tool_ver) : 0u;
  int disk_cache_ok = tool_ver_ok && *cache_dir &&
                      tv_len > 0u &&
                      xnShaderBoundedLen(eff_fp.toolchain_version, sizeof eff_fp.toolchain_version) == tv_len &&
                      memcmp(eff_fp.toolchain_version, tool_ver, tv_len) == 0;
  char fname[96] = "";
  if (disk_cache_ok) {
    char hex[65];
    static const char H[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { hex[2 * i] = H[dig[i] >> 4]; hex[2 * i + 1] = H[dig[i] & 15]; }
    hex[64] = '\0';
    int fn = snprintf(fname, sizeof fname, "%s.metallib", hex);
    if (fn < 0 || (size_t)fn >= sizeof fname) fname[0] = '\0';
  }
  if (*fname) {
    int cdir_fd = open_cache_dirfd(cache_dir, 0);
    if (cdir_fd >= 0) {
      int cf = openat(cdir_fd, fname, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
      if (cf >= 0) {
        struct stat cs;
        if (fstat(cf, &cs) == 0 && S_ISREG(cs.st_mode) && cs.st_size >= 88 && cs.st_size <= (off_t)(128ll << 20)) {
          size_t sz = (size_t)cs.st_size;
          uint8_t *buf = malloc(sz);
          if (buf && read_exact_fd(cf, buf, sz) && valid_metallib_blob(buf, sz)) {
            close(cf);
            close(cdir_fd);
            *out_lib = buf;
            *out_bytes = sz;
            mem_lib_put(dig, *out_lib, *out_bytes);
            atomic_fetch_add_explicit(&g_metallib_disk_hits, 1, memory_order_relaxed);
            return 1;
          }
          free(buf);
        }
        close(cf);
      }
      close(cdir_fd);
    }
  }

  if (no_tools) {
    uint8_t *raw = NULL; size_t n = 0;
    int ok = shaderSystemCompiler(msl_text, msl_len, eff_fp.fast_math ? 1 : 0, preserve_inv ? 1 : 0, &raw, &n, why);
    if (ok) *out_lib = airOnly(raw, n, "main0", out_bytes);
    free(raw);
    if (ok && !*out_lib && why) snprintf(why, 160, "host-limit: the system compiler's library is not understood");
    ok = *out_lib && valid_metallib_blob(*out_lib, *out_bytes);
    if (ok) { mem_lib_put(dig, *out_lib, *out_bytes); lib_to_disk(fname, *out_lib, *out_bytes); }
    else { free(*out_lib); *out_lib = NULL; *out_bytes = 0; }
    atomic_fetch_add_explicit(ok ? &g_metallib_compiles : &g_metallib_failed, 1, memory_order_relaxed);
    return ok;
  }

  const char *dir = metal_tmp_dir();
  // Each compile gets its own directory and fixed file names. `metal` writes the output file's name into the library and
  // derives the library's UUID from it, so a random output name made every compile of the same text a different library:
  // a different pipeline-cache key, and a cold pipeline compile wherever the precompiler and the game had each translated
  // the shader themselves (2026-12-03: 102 of 2656 pipelines).
  char tdir[512], in[600], out[600], err[600];
  int tn = snprintf(tdir, sizeof tdir, "%s/gpucXXXXXX", dir);
  if (tn < 0 || (size_t)tn >= sizeof tdir || !mkdtemp(tdir)) {
    atomic_fetch_add_explicit(&g_metallib_failed, 1, memory_order_relaxed);
    if (why) snprintf(why, 160, "host-limit: no temporary directory for Metal");
    return 0;
  }
  int in_n = snprintf(in, sizeof in, "%s/in.metal", tdir);
  int out_n = snprintf(out, sizeof out, "%s/%s", tdir, metal_out_name);
  int err_n = snprintf(err, sizeof err, "%s/err.txt", tdir);
  if (in_n < 0 || (size_t)in_n >= sizeof in ||
      out_n < 0 || (size_t)out_n >= sizeof out ||
      err_n < 0 || (size_t)err_n >= sizeof err) {
    rmdir(tdir);
    atomic_fetch_add_explicit(&g_metallib_failed, 1, memory_order_relaxed);
    if (why) snprintf(why, 160, "host-limit: Metal temporary path too long");
    return 0;
  }
  int f = open(in, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  if (f < 0) {
    rmdir(tdir);
    atomic_fetch_add_explicit(&g_metallib_failed, 1, memory_order_relaxed);
    if (why) snprintf(why, 160, "host-limit: cannot write Metal source");
    return 0;
  }
  int wrote_in = (!msl_len || write_exact_fd(f, (const uint8_t *)msl_text, msl_len));
  if (close(f) != 0) wrote_in = 0;
  if (!wrote_in) {
    unlink(in);
    rmdir(tdir);
    atomic_fetch_add_explicit(&g_metallib_failed, 1, memory_order_relaxed);
    if (why) snprintf(why, 160, "host-limit: failed writing Metal source");
    return 0;
  }
  // The options are the key's (metal_options), so they cannot drift apart.
  const char *opt[METAL_OPTS_MAX];
  int nopt = metal_options(msl_len, eff_fp.fast_math ? 1 : 0, preserve_inv ? 1 : 0, opt);
  char *argv[METAL_OPTS_MAX + 4];
  int ac = 0;
  argv[ac++] = tool;
  for (int i = 0; i < nopt; i++) argv[ac++] = (char *)opt[i];
  argv[ac++] = "-o";
  argv[ac++] = out;
  argv[ac] = 0;

  posix_spawn_file_actions_t a;
  posix_spawnattr_t attr;
  int a_ok = (posix_spawn_file_actions_init(&a) == 0);
  int attr_ok = (posix_spawnattr_init(&attr) == 0);
  int setup_ok = a_ok && attr_ok &&
                 posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) == 0 &&
                 posix_spawn_file_actions_addopen(&a, 0, in, O_RDONLY, 0) == 0 &&
                 posix_spawn_file_actions_addopen(&a, 1, "/dev/null", O_WRONLY, 0) == 0 &&
                 posix_spawn_file_actions_addopen(&a, 2, err, O_WRONLY | O_CREAT | O_TRUNC, 0600) == 0;
  pid_t pid = 0;
  int st = -1, ok = 0;
  int sp = setup_ok ? posix_spawn(&pid, tool, &a, &attr, argv, environ) : -1;
  if (a_ok) posix_spawn_file_actions_destroy(&a);
  if (attr_ok) posix_spawnattr_destroy(&attr);
  int waited = 0;
  if (sp == 0) {
    while (waitpid(pid, &st, 0) < 0) {
      if (errno != EINTR) break;
    }
    waited = (WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }
  if (waited) {
    int o = open(out, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (o >= 0) {
      struct stat s;
      // Require full Apple MetalLib header validation whenever the real Metal toolchain probe succeeded;
      // when tool_ver_ok == 0 (unverified/mock compiler probe, persistent disk cache bypassed), accept
      // any non-empty MTLB-prefixed output (keeps test_abi.c --f4-metallib-probe compatible).
      off_t min_sz = tool_ver_ok ? 88 : 4;
      if (fstat(o, &s) == 0 && S_ISREG(s.st_mode) && s.st_size >= min_sz && s.st_size <= (off_t)(128ll << 20)) {
        size_t sz = (size_t)s.st_size;
        uint8_t *buf = malloc(sz);
        if (buf && read_exact_fd(o, buf, sz)) {
          int blob_ok = tool_ver_ok ? valid_metallib_blob(buf, sz)
                                    : (sz >= 4u && memcmp(buf, "MTLB", 4) == 0);
          if (blob_ok) {
            *out_lib = buf;
            *out_bytes = sz;
            ok = 1;
          } else {
            free(buf);
          }
        } else {
          free(buf);
        }
      }
      close(o);
    }
    if (ok) {
      mem_lib_put(dig, *out_lib, *out_bytes);
      lib_to_disk(fname, *out_lib, *out_bytes);
    } else if (why) {
      snprintf(why, 160, "host-limit: cannot read valid Metal output library");
    }
  } else if (why) {
    char b[2048] = "";
    int o = open(err, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (o >= 0) {
      ssize_t k = read(o, b, sizeof b - 1);
      b[k > 0 ? k : 0] = 0;
      close(o);
    }
    char *e = strstr(b, "error:");
    snprintf(why, 160, "host-limit: Metal: %.130s", e ? e : b);
    for (char *q = why; *q; q++) if (*q == '\n') *q = ' ';
  }
  unlink(in), unlink(out), unlink(err), rmdir(tdir);
  if (ok) {
    atomic_fetch_add_explicit(&g_metallib_compiles, 1, memory_order_relaxed);
  } else {
    atomic_fetch_add_explicit(&g_metallib_failed, 1, memory_order_relaxed);
  }
  return ok;
}

void shaderMetallibCounters(uint64_t out[4]) {
  if (!out) return;
  out[0] = atomic_load_explicit(&g_metallib_mem_hits, memory_order_relaxed);
  out[1] = atomic_load_explicit(&g_metallib_disk_hits, memory_order_relaxed);
  out[2] = atomic_load_explicit(&g_metallib_compiles, memory_order_relaxed);
  out[3] = atomic_load_explicit(&g_metallib_failed, memory_order_relaxed);
}

int metalCompile(const char *text, size_t n, int fast_math, int preserve_inv, uint8_t **lib, size_t *bytes, char why[160]) {
  uint32_t flags = shaderEnvFlags();
  if (fast_math) flags |= SHADER_OPT_FAST_MATH;
  XnShaderFingerprint fp;
  shaderFingerprintFromFlags(flags, NULL, NULL, &fp);
  return shaderCompileMetalWithFingerprint(text, n, &fp, preserve_inv, lib, bytes, why);
}
