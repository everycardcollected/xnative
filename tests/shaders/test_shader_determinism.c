// The shader translator gives the same text and the same library every time. CPU only, in fresh temporary cache directories; the repository's own
// cache is never touched. Checks: every field of XnShaderFingerprint changes the stage-cache key and the library key it belongs to; two processes
// write the same MSL for 16 fixed shaders; two cache directories get byte-identical .metallib files (Apple's `metal` puts an id made from the output
// file name into the library, so that name must not vary); the emitted text for many small shaders; and, with --neg, that planted faults are found.
// Exit codes: 0 all passed; 1 a check failed, or with --neg all faults were caught; 2 usage, I/O, memory or internal error.

#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xn_repo_paths.h"
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>

#include "gpu.h"
#include "compile/ir.h"
#include "gpuc_build_id.h"
#include "shader.h"

extern char **environ;

// Real stage-cache key & fingerprint parity functions in src/gfx/gfx_pso.c.
extern void gfxStageCacheKeyFromFp(char out_hex[65], ShaderStage want, const ShaderCompileOpts *opt,
                                   const XnShaderFingerprint *fp, const void *code, size_t len);
extern void gfxStageCacheKeyHex(char out_hex[65], ShaderStage want, const ShaderCompileOpts *opt,
                                const char *toolchain_ver, const void *code, size_t len);
extern void gfxFingerprintHex(const XnShaderFingerprint *fp, char out_hex[65]);
extern int gfxStageCacheIsEnabled(void);
extern void gfxStageCacheCounters(uint64_t out[2]);

// Link-time dead stubs for src/gfx/gfx_pso.c non-key entrypoints (never called; abort if reached)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#define DEAD_STUB(ret, name, params) \
  ret name params { fprintf(stderr, "FATAL: unexpected stub call: %s\n", #name); abort(); }

DEAD_STUB(int, execCacheCounters, (void *e, uint64_t out[7]))
DEAD_STUB(void, execCacheFlush, (void *e))
DEAD_STUB(void *, execCreate, (void *dev, void *mem, const void *cfg, int *err))
DEAD_STUB(void, execDestroy, (void *e))
DEAD_STUB(uint32_t, execNbLearnInto, (const char *path))
DEAD_STUB(int, execPipelineSecondForm, (void *e, uint32_t h, uint64_t guest, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]))
DEAD_STUB(int, execHasPackedShader, (void *e, uint64_t guest_hash))
DEAD_STUB(void, execWireShader, (void *e, const void *lib, size_t bytes, uint64_t plan))
DEAD_STUB(int, execRoadLater, (uint32_t h, void (*run)(void *), void *arg))
DEAD_STUB(int, execRoadForm, (void *e, uint32_t h, const void *lib, size_t bytes, const uint32_t group[3], uint32_t simd, char why[160]))
DEAD_STUB(uint32_t, execPipeline, (void *e, const void *desc, char why[96]))
DEAD_STUB(int, execPackHasMasked, (void *e, uint64_t guest_hash))
DEAD_STUB(uint32_t, execPipelineEx, (void *e, const void *desc, int *out_outcome, char why[160]))
DEAD_STUB(void, execReleaseAfterQueued, (void *e, uint32_t h))
DEAD_STUB(void, execSetNativeBindHooks, (void *e, void *fb, void *sp, void *ud))
DEAD_STUB(void, execInstallSpecializedPipe, (void *e, uint32_t base_pipe, uint32_t spec_pipe, const void *proof))
DEAD_STUB(void, execInstallFallbackPipe, (void *e, uint32_t base_pipe, uint32_t fallback_pipe))
DEAD_STUB(unsigned, execPackClassSpecKeepMask, (void *e, uint32_t base, int is_compute))
DEAD_STUB(int, fssm_build_bind_map, (const void *r, uint32_t f, void *m))
DEAD_STUB(int, fssm_reflect_parse, (const void *b, size_t n, void *r, char why[160]))
DEAD_STUB(uint32_t, gfxAddRef, (void *o))
DEAD_STUB(void *, gfxAs, (void *o, int kind))
DEAD_STUB(void, gfxBgPsoPrewarm, (void *d, void *p))
DEAD_STUB(void, gfxBgPsoClassWake, (void *d))   // gfx_cmdlist.c
DEAD_STUB(int, gfxBgPsoSiblingPrewarm, (void *d, void *p))
DEAD_STUB(int, gfxBgPsoRectAlso, (void *d, void *p))   // gfx_pso.c "Rectangle forms made ahead": the idle-queue hand-over (gfx_cmdlist.c)
DEAD_STUB(int, gfxBgPsoAhead, (void *d, void *p))   // gfx_pso.c, pipelines of the first moment (XNATIVE_FIRST_PLAY)
DEAD_STUB(void, gfxBgPsoDeferComputePrewarm, (void *d, void *p))
DEAD_STUB(int, gfxBgPsoGfxPrewarmWanted, (int boot))
DEAD_STUB(void, gfxBgPsoDeferGfxPrewarm, (void *d, void *p, int boot, int strict))
DEAD_STUB(void, gfxBgPsoNormalCapStats, (void *out))
DEAD_STUB(int, gfxPsoStrictReason, (const void *d, const void *p))
DEAD_STUB(const char *, gfxPsoStrictReasonName, (int r))
DEAD_STUB(void *, execObject, (void *e, uint32_t h))
int g_xn_audit_on = 0;
DEAD_STUB(int, gfxQueueLiveVariant, (void *d, void *p, unsigned variant))
DEAD_STUB(uint32_t, gfxBufferWords, (void *b))
DEAD_STUB(int32_t, gfxGetDevice, (void *o, const void *iid, void **out))
DEAD_STUB(int32_t, gfxGetPriv, (void *o, const void *g, uint32_t *sz, void *p))
uint64_t gfxHash(const void *p, size_t n) {   // the real one (gfx_device.c, which this test doesn't link): the stage key asks for the shader's number
  const uint8_t *b = p; uint64_t h = 0xcbf29ce484222325ull, w;
  for (; n >= 8; b += 8, n -= 8) { memcpy(&w, b, 8); h = (h ^ w) * 0x100000001b3ull; h ^= h >> 29; }
  for (; n; b++, n--) h = (h ^ *b) * 0x100000001b3ull;
  return h;
}
DEAD_STUB(const char *, gfxLastRefusal, (void *d))
DEAD_STUB(void, gfxLifeAdd, (void *d, void *o))
DEAD_STUB(void, gfxLifeDrop, (void *d, void *o))
DEAD_STUB(void, gfxLock, (void *d))
DEAD_STUB(void, gfxObjInit, (void *o, void *d, int k, const void *vt, void (*dtor)(void *)))
DEAD_STUB(int32_t, gfxObjOut, (void *o, const void *iid, void **out))
DEAD_STUB(int32_t, gfxQI, (void *o, const void *iid, void **out))
DEAD_STUB(int32_t, gfxRefuse, (void *d, int32_t hr, const char *w, const char *fmt, ...))
DEAD_STUB(uint32_t, gfxRelease, (void *o))
DEAD_STUB(int32_t, gfxSampInternRun, (void *d, const uint32_t (*w)[4], uint32_t n, uint32_t *first, const char *where))
DEAD_STUB(int32_t, gfxSetName, (void *o, const uint16_t *n))
DEAD_STUB(int32_t, gfxSetPriv, (void *o, const void *g, uint32_t sz, void *p))
DEAD_STUB(int32_t, gfxSetPrivIface, (void *o, const void *g, const void *p))
DEAD_STUB(void, gfxUnlock, (void *d))
DEAD_STUB(void *, memCreate, (void *dev, int *err))
DEAD_STUB(void, memDestroy, (void *m))
DEAD_STUB(const void *, texFormat, (uint32_t fmt))
DEAD_STUB(uint64_t, xnProf3dFrame, (void))
DEAD_STUB(void, xnProfAddPsoCompile, (uint64_t ns, int hit))
DEAD_STUB(void, xnProfAddPsoGate, (uint64_t ns, int kind))
DEAD_STUB(void, xnProfSetSpecCompile, (int on))
DEAD_STUB(int, xnProfSpecCompile, (void))
DEAD_STUB(void, xnProfSetCompilePromoted, (int (*ask)(const void *), const void *ctx))
DEAD_STUB(void, xnAuditPsoFailedSlow, (uint64_t hash, uint64_t ns, const char *why))
#pragma clang diagnostic pop

// Test assertion harness
static int g_checks = 0;
static int g_fails = 0;
static int g_internal_err = 0;

#define CHECK(cond, fmt, ...) do { \
  g_checks++; \
  if (!(cond)) { \
    g_fails++; \
    fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
  } \
} while (0)

#define INTERNAL_ERR(fmt, ...) do { \
  g_internal_err = 1; \
  fprintf(stderr, "INTERNAL_ERROR [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
} while (0)

static void hex_encode32(char out[65], const uint8_t dig[32]) {
  static const char H[] = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    out[2 * i] = H[dig[i] >> 4];
    out[2 * i + 1] = H[dig[i] & 15];
  }
  out[64] = '\0';
}

static void sha256_bytes(const void *buf, size_t len, uint8_t out[32]) {
  CC_SHA256_CTX ctx;
  CC_SHA256_Init(&ctx);
  const uint8_t *p = (const uint8_t *)buf;
  while (len > 0) {
    CC_LONG chunk = (len > (size_t)0x40000000u) ? (CC_LONG)0x40000000u : (CC_LONG)len;
    CC_SHA256_Update(&ctx, p, chunk);
    p += chunk;
    len -= (size_t)chunk;
  }
  CC_SHA256_Final(out, &ctx);
}

static int is_lower_hex64(const char *s) {
  if (!s || strlen(s) != 64) return 0;
  for (int i = 0; i < 64; i++) {
    char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
  }
  return 1;
}

static int write_exact_fd(int fd, const void *buf, size_t n) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < n) {
    size_t chunk = n - off;
    if (chunk > (1u << 20)) chunk = (1u << 20);
    ssize_t w = write(fd, p + off, chunk);
    if (w > 0) off += (size_t)w;
    else if (w < 0 && errno == EINTR) continue;
    else return 0;
  }
  return 1;
}

static int read_exact_fd(int fd, void *buf, size_t n) {
  uint8_t *p = (uint8_t *)buf;
  size_t off = 0;
  while (off < n) {
    size_t chunk = n - off;
    if (chunk > (1u << 20)) chunk = (1u << 20);
    ssize_t r = read(fd, p + off, chunk);
    if (r > 0) off += (size_t)r;
    else if (r < 0 && errno == EINTR) continue;
    else return 0;
  }
  return 1;
}

static int rm_rf_temp(const char *path) {
  if (!path || !*path) return 0;
  struct stat st;
  if (lstat(path, &st) != 0) return errno == ENOENT ? 1 : 0;
  if (!S_ISDIR(st.st_mode)) return unlink(path) == 0;
  DIR *d = opendir(path);
  if (!d) return 0;
  int ok = 1;
  for (;;) {
    errno = 0;
    struct dirent *e = readdir(d);
    if (!e) {
      if (errno != 0) ok = 0;
      break;
    }
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    char child[1024];
    int n = snprintf(child, sizeof child, "%s/%s", path, e->d_name);
    if (n < 0 || (size_t)n >= sizeof child) { ok = 0; continue; }
    if (!rm_rf_temp(child)) ok = 0;
  }
  closedir(d);
  if (rmdir(path) != 0) ok = 0;
  return ok;
}

static int count_regular_files(const char *dir_path, int *out_count) {
  *out_count = 0;
  DIR *d = opendir(dir_path);
  if (!d) return errno == ENOENT ? 1 : 0;
  int n = 0;
  int ok = 1;
  for (;;) {
    errno = 0;
    struct dirent *e = readdir(d);
    if (!e) {
      if (errno != 0) ok = 0;
      break;
    }
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    char p[1024];
    int pn = snprintf(p, sizeof p, "%s/%s", dir_path, e->d_name);
    if (pn < 0 || (size_t)pn >= sizeof p) { ok = 0; continue; }
    struct stat st;
    if (lstat(p, &st) == 0 && S_ISREG(st.st_mode)) n++;
  }
  closedir(d);
  *out_count = n;
  return ok;
}

typedef struct {
  char *relpath;
  uint32_t mode_type;
  off_t size;
  time_t mtime_sec;
  long mtime_nsec;
} TreeEntry;

typedef struct {
  int exists;
  TreeEntry *entries;
  size_t count;
  size_t cap;
} DirTreeSnap;

static void free_tree_snap(DirTreeSnap *s) {
  if (!s) return;
  for (size_t i = 0; i < s->count; i++) free(s->entries[i].relpath);
  free(s->entries);
  memset(s, 0, sizeof *s);
}

static int cmp_tree_entry(const void *a, const void *b) {
  const TreeEntry *ea = (const TreeEntry *)a;
  const TreeEntry *eb = (const TreeEntry *)b;
  return strcmp(ea->relpath, eb->relpath);
}

static int tree_snap_push(DirTreeSnap *s, const char *rel, const struct stat *st) {
  if (s->count == s->cap) {
    size_t nc = s->cap ? s->cap * 2u : 64u;
    TreeEntry *ne = realloc(s->entries, nc * sizeof *ne);
    if (!ne) return 0;
    s->entries = ne;
    s->cap = nc;
  }
  char *dup = strdup(rel);
  if (!dup) return 0;
  s->entries[s->count++] = (TreeEntry){
    .relpath = dup,
    .mode_type = (uint32_t)(st->st_mode & S_IFMT),
    .size = st->st_size,
    .mtime_sec = st->st_mtimespec.tv_sec,
    .mtime_nsec = st->st_mtimespec.tv_nsec,
  };
  return 1;
}

static int snapshot_tree_walk(const char *abs_path, const char *rel_prefix, DirTreeSnap *out) {
  struct stat st;
  if (lstat(abs_path, &st) != 0) return 0;
  if (!tree_snap_push(out, rel_prefix, &st)) return 0;
  if (!S_ISDIR(st.st_mode)) return 1;
  DIR *d = opendir(abs_path);
  if (!d) return 0;
  for (;;) {
    errno = 0;
    struct dirent *e = readdir(d);
    if (!e) {
      if (errno != 0) { closedir(d); return 0; }
      break;
    }
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    char child_abs[2048], child_rel[2048];
    int an = snprintf(child_abs, sizeof child_abs, "%s/%s", abs_path, e->d_name);
    int rn = rel_prefix[0]
      ? snprintf(child_rel, sizeof child_rel, "%s/%s", rel_prefix, e->d_name)
      : snprintf(child_rel, sizeof child_rel, "%s", e->d_name);
    if (an < 0 || (size_t)an >= sizeof child_abs || rn < 0 || (size_t)rn >= sizeof child_rel) {
      closedir(d);
      return 0;
    }
    if (!snapshot_tree_walk(child_abs, child_rel, out)) {
      closedir(d);
      return 0;
    }
  }
  closedir(d);
  return 1;
}

static int snapshot_tree(const char *path, DirTreeSnap *out) {
  memset(out, 0, sizeof *out);
  struct stat st;
  if (lstat(path, &st) != 0) {
    if (errno == ENOENT) { out->exists = 0; return 1; }
    return 0;
  }
  out->exists = 1;
  char resolved[PATH_MAX];
  const char *walk_root = path;
  if (S_ISLNK(st.st_mode)) {
    if (realpath(path, resolved)) {
      walk_root = resolved;
    } else if (errno != ENOENT) {
      return 0;
    }
  }
  if (!snapshot_tree_walk(walk_root, "", out)) {
    free_tree_snap(out);
    return 0;
  }
  if (out->count > 1) qsort(out->entries, out->count, sizeof *out->entries, cmp_tree_entry);
  return 1;
}

static int tree_snap_equal(const DirTreeSnap *a, const DirTreeSnap *b, char diff_why[256]) {
  if (diff_why) diff_why[0] = '\0';
  if (a->exists != b->exists) {
    if (diff_why) snprintf(diff_why, 256, "existence changed (%d -> %d)", a->exists, b->exists);
    return 0;
  }
  if (!a->exists) return 1;
  size_t i = 0, j = 0;
  while (i < a->count && j < b->count) {
    int c = strcmp(a->entries[i].relpath, b->entries[j].relpath);
    if (c < 0) {
      if (diff_why) snprintf(diff_why, 256, "removed '%s'", a->entries[i].relpath);
      return 0;
    }
    if (c > 0) {
      if (diff_why) snprintf(diff_why, 256, "added '%s'", b->entries[j].relpath);
      return 0;
    }
    const TreeEntry *ea = &a->entries[i], *eb = &b->entries[j];
    if (ea->mode_type != eb->mode_type || ea->size != eb->size ||
        ea->mtime_sec != eb->mtime_sec || ea->mtime_nsec != eb->mtime_nsec) {
      if (diff_why) {
        snprintf(diff_why, 256, "modified '%s' (size %lld->%lld mtime %ld.%09ld->%ld.%09ld)",
                 ea->relpath[0] ? ea->relpath : ".",
                 (long long)ea->size, (long long)eb->size,
                 (long)ea->mtime_sec, ea->mtime_nsec,
                 (long)eb->mtime_sec, eb->mtime_nsec);
      }
      return 0;
    }
    i++;
    j++;
  }
  if (i < a->count) {
    if (diff_why) snprintf(diff_why, 256, "removed '%s'", a->entries[i].relpath);
    return 0;
  }
  if (j < b->count) {
    if (diff_why) snprintf(diff_why, 256, "added '%s'", b->entries[j].relpath);
    return 0;
  }
  return 1;
}

static int path_is_same_or_under(const char *cand, const char *base) {
  if (!cand || !*cand || !base || !*base) return 0;
  size_t bl = strlen(base);
  while (bl > 1 && base[bl - 1] == '/') bl--;
  if (strncmp(cand, base, bl) != 0) return 0;
  return cand[bl] == '\0' || cand[bl] == '/';
}

// Resolve an absolute path by collapsing duplicate slashes, finding its deepest existing ancestor,
// calling realpath() on it, and appending the normalized non-existent suffix cleanly.
static int resolve_deepest_ancestor(const char *path, char out[PATH_MAX]) {
  if (!path || path[0] != '/') return 0;
  char norm[PATH_MAX];
  size_t nl = 0;
  for (const char *p = path; *p; p++) {
    if (*p == '/' && nl > 0 && norm[nl - 1] == '/') continue;
    if (nl + 1 >= sizeof norm) return 0;
    norm[nl++] = *p;
  }
  while (nl > 1 && norm[nl - 1] == '/') nl--;
  norm[nl] = '\0';

  char anc[PATH_MAX];
  memcpy(anc, norm, nl + 1);
  size_t split = nl;
  for (;;) {
    struct stat st;
    if (lstat(anc, &st) == 0) {
      char real_anc[PATH_MAX];
      if (!realpath(anc, real_anc)) return 0;
      const char *suffix = norm + split;
      while (*suffix == '/') suffix++;
      if (!*suffix) {
        int rn = snprintf(out, PATH_MAX, "%s", real_anc);
        return rn > 0 && (size_t)rn < PATH_MAX;
      }
      int rn = (strcmp(real_anc, "/") == 0)
        ? snprintf(out, PATH_MAX, "/%s", suffix)
        : snprintf(out, PATH_MAX, "%s/%s", real_anc, suffix);
      return rn > 0 && (size_t)rn < PATH_MAX;
    }
    if (errno != ENOENT && errno != ENOTDIR) return 0;
    if (split <= 1) return 0;
    while (split > 1 && anc[split - 1] != '/') split--;
    if (split > 1) split--; // drop '/'
    anc[split] = '\0';
  }
}

// Verify cache_dir is explicitly set and not equal to or inside <repo>/caches/xnative.
// Fails closed if XNATIVE_ROOT is invalid, if cdir contains '.'/'..' traversal, or if deepest-ancestor resolution fails.
static int validate_isolated_cache_dir(const char *cdir) {
  if (!cdir || cdir[0] != '/') return 0;
  for (const char *p = cdir; *p; ) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *s = p;
    while (*p && *p != '/') p++;
    size_t clen = (size_t)(p - s);
    if ((clen == 1 && s[0] == '.') || (clen == 2 && s[0] == '.' && s[1] == '.')) return 0;
  }
  const char *xroot = getenv("XNATIVE_ROOT");
  char prod[PATH_MAX];
  if (xroot) {
    if (xroot[0] != '/') return 0;
    int pn = snprintf(prod, sizeof prod, "%s/caches/xnative", xroot);
    if (pn <= 0 || (size_t)pn >= sizeof prod) return 0;
  } else {
    if (!xnRepoPath(prod, sizeof prod, "caches/xnative")) return 0;
  }
  if (path_is_same_or_under(cdir, prod)) return 0;
  char real_prod[PATH_MAX], real_cand[PATH_MAX];
  if (!resolve_deepest_ancestor(prod, real_prod)) return 0;
  if (!resolve_deepest_ancestor(cdir, real_cand)) return 0;
  if (path_is_same_or_under(real_cand, real_prod)) return 0;
  return 1;
}

// Builds a small valid shader container (DXBC + XBCH + zlib(FSSM)) in the form that compile/open.c and compile/inputs.c read.
static void wr_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static inline uint32_t rdna_sop1(uint32_t op, uint32_t sdst, uint32_t ssrc0) {
  return (0x17du << 23) | ((sdst & 0x7fu) << 16) | ((op & 0xffu) << 8) | (ssrc0 & 0xffu);
}
static inline uint32_t rdna_sop2(uint32_t op, uint32_t sdst, uint32_t ssrc1, uint32_t ssrc0) {
  return (0x2u << 30) | ((op & 0x7fu) << 23) | ((sdst & 0x7fu) << 16) | ((ssrc1 & 0xffu) << 8) | (ssrc0 & 0xffu);
}
static inline void rdna_smem(uint32_t *dst, uint32_t *len, uint32_t op, uint32_t sdst,
                             uint32_t sbase, uint32_t soff, int32_t imm, uint32_t glc, uint32_t dlc) {
  dst[(*len)++] = (0x3du << 26) | ((op & 0xffu) << 18) | ((glc & 1u) << 16) | ((dlc & 1u) << 14) |
                  ((sdst & 0x7fu) << 6) | ((sbase >> 1) & 0x3fu);
  dst[(*len)++] = ((soff & 0x7fu) << 25) | ((uint32_t)imm & 0x1fffffu);
}
static inline uint32_t rdna_sopc(uint32_t op, uint32_t ssrc1, uint32_t ssrc0) {
  return (0x17eu << 23) | ((op & 0x7fu) << 16) | ((ssrc1 & 0xffu) << 8) | (ssrc0 & 0xffu);
}
static inline uint32_t rdna_sopp(uint32_t op, int16_t simm16) {
  return (0x17fu << 23) | ((op & 0x7fu) << 16) | (uint32_t)(uint16_t)simm16;
}
static inline uint32_t rdna_vop1(uint32_t op, uint32_t vdst, uint32_t src0) {
  return (0x3fu << 25) | ((vdst & 0xffu) << 17) | ((op & 0xffu) << 9) | (src0 & 0x1ffu);
}
static inline uint32_t rdna_vop2(uint32_t op, uint32_t vdst, uint32_t vsrc1, uint32_t src0) {
  return ((op & 0x3fu) << 25) | ((vdst & 0xffu) << 17) | ((vsrc1 & 0xffu) << 9) | (src0 & 0x1ffu);
}
static inline void rdna_global_store_dword(uint32_t *dst, uint32_t *len, uint32_t vaddr, uint32_t vdata, uint32_t saddr) {
  dst[(*len)++] = (0x37u << 26) | (28u << 18) | (2u << 14);
  dst[(*len)++] = (vaddr & 0xffu) | ((vdata & 0xffu) << 8) | ((saddr & 0x7fu) << 16);
}
static inline void rdna_ds_write_b32(uint32_t *dst, uint32_t *len, uint32_t vaddr, uint32_t vdata) {
  dst[(*len)++] = (0x36u << 26) | (13u << 18);
  dst[(*len)++] = (vaddr & 0xffu) | ((vdata & 0xffu) << 8);
}
static inline void rdna_ds_read_b32(uint32_t *dst, uint32_t *len, uint32_t vdst, uint32_t vaddr) {
  dst[(*len)++] = (0x36u << 26) | (54u << 18);
  dst[(*len)++] = (vaddr & 0xffu) | ((vdst & 0xffu) << 24);
}
static inline void rdna_exp(uint32_t *dst, uint32_t *len, uint32_t en, uint32_t target,
                            uint32_t done, uint32_t compr, uint32_t vm,
                            uint32_t v0, uint32_t v1, uint32_t v2, uint32_t v3) {
  dst[(*len)++] = (0x3eu << 26) | ((vm & 1u) << 12) | ((done & 1u) << 11) |
                  ((compr & 1u) << 10) | ((target & 0x3fu) << 4) | (en & 0xfu);
  dst[(*len)++] = (v0 & 0xffu) | ((v1 & 0xffu) << 8) | ((v2 & 0xffu) << 16) | ((v3 & 0xffu) << 24);
}

typedef struct {
  uint8_t *bytes;
  size_t len;
  char name[64];
} ShaderBlob;

static int build_rdna_dxbc(uint32_t stage_id, int wave32, uint32_t user_words, uint32_t lds_bytes,
                           uint32_t gx, uint32_t gy, uint32_t gz,
                           const uint32_t *code, uint32_t nwords,
                           const char *name, ShaderBlob *out) {
  memset(out, 0, sizeof *out);
  snprintf(out->name, sizeof out->name, "%s", name);
  // FSSM header at 0xb0; pixel/vertex headers reach up to ~0x220, so place code at 0x400.
  const uint32_t H = 0xb0u;
  const uint32_t code_off = 0x400u;
  size_t code_bytes = (size_t)nwords * 4u;
  size_t fssm_len = code_off + code_bytes;
  uint8_t *fssm = calloc(1, fssm_len);
  if (!fssm) return 0;

  memcpy(fssm, "FSSM", 4);
  wr_u64(fssm + 0x18, H);
  uint8_t *h = fssm + H;
  // gpuOpen computes code = u64(h + 0x10) + 0x10
  wr_u64(h + 0x10, (uint64_t)(code_off - 0x10u));
  wr_u64(h + 0x18, (uint64_t)code_bytes);
  uint32_t w24 = (wave32 ? 0x20u : 0u) | ((user_words & 0xffu) << 16);
  wr_u32(h + 0x24, w24);
  wr_u32(h + 0x50, stage_id);
  wr_u32(h + 0x54, 0xc0u);       // float_mode: f16/f64 denorms kept, f32 FTZ, RNE
  wr_u32(h + 0x5c, lds_bytes);   // group memory bytes
  wr_u32(h + 0x60, 16u | (16u << 20)); // vgprs=16, sgprs=16

  if (stage_id == 0x20306u) {
    // Compute: COMPUTE_PGM_RSRC2: user_sgprs at [5:1], tgid_x/y/z at [9:7], tidig_comp_cnt=0 at [12:11]
    uint32_t rsrc2 = ((user_words & 31u) << 1) | (1u << 7);
    wr_u32(h + 0x88, rsrc2);
    wr_u32(h + 0x8c, gx);
    wr_u32(h + 0x90, gy);
    wr_u32(h + 0x94, gz);
  } else if (stage_id == 0x20105u) {
    // Pixel: no attributes, no barycentrics required; mark target patch offsets as ~0u (format 4).
    wr_u32(h + 0x188, 0u);
    wr_u32(h + 0x190, 0u);
    wr_u32(h + 0x198, 0u);
    wr_u32(h + 0x19c, 0u);
  } else if (stage_id == 0x20004u) {
    // Vertex: 0 extra params, vertex_id in v0 (start VGPRs = 0).
    wr_u32(h + 0x1ec, 0u);
    wr_u32(h + 0x204, 0u);
    wr_u32(h + 0x20c, 0u);
  }
  memcpy(fssm + code_off, code, code_bytes);

  uLongf zcap = compressBound((uLong)fssm_len);
  uint8_t *zbuf = malloc((size_t)zcap);
  if (!zbuf) { free(fssm); return 0; }
  uLongf zlen = zcap;
  int zr = compress2(zbuf, &zlen, fssm, (uLong)fssm_len, Z_DEFAULT_COMPRESSION);
  free(fssm);
  if (zr != Z_OK) { free(zbuf); return 0; }

  // DXBC container: 32-byte header + 4-byte part offset table + 1 part ("SHDR" + size + XBCH(24 + zlen))
  uint32_t xbch_len = 24u + (uint32_t)zlen;
  uint32_t part_off = 36u;
  size_t total = (size_t)part_off + 8u + (size_t)xbch_len;
  uint8_t *dxbc = calloc(1, total);
  if (!dxbc) { free(zbuf); return 0; }
  memcpy(dxbc, "DXBC", 4);
  wr_u32(dxbc + 20, 1u);
  wr_u32(dxbc + 24, (uint32_t)total);
  wr_u32(dxbc + 28, 1u); // parts = 1
  wr_u32(dxbc + 32, part_off);
  memcpy(dxbc + part_off, "SHDR", 4);
  wr_u32(dxbc + part_off + 4, xbch_len);
  uint8_t *xb = dxbc + part_off + 8;
  memcpy(xb, "XBCH", 4);
  wr_u32(xb + 4, 3u); // kind 3
  wr_u32(xb + 8, (uint32_t)zlen);
  wr_u32(xb + 16, (uint32_t)fssm_len);
  memcpy(xb + 24, zbuf, (size_t)zlen);
  free(zbuf);

  out->bytes = dxbc;
  out->len = total;
  return 1;
}

enum { DET_SHADER_COUNT = 16 };

// Build 16 fixed, distinct, valid native RDNA2 guest shaders covering:
//   - 8 Compute Wave32 kernels (ALU, FP32, trig, branches, LDS+barrier, bitwise, shifts, SALU)
//   - 4 Compute Wave64 kernels (group 64 & 128, LDS+barrier, FP32, integer ALU)
//   - 2 Vertex shaders (pos0 export -> exercises preserve_inv=1)
//   - 2 Pixel shaders (mrt0 export -> exercises pixel stage & FP32/trig)
static int build_builtin_16_shaders(ShaderBlob out[DET_SHADER_COUNT]) {
  memset(out, 0, sizeof(ShaderBlob) * DET_SHADER_COUNT);
  for (int i = 0; i < DET_SHADER_COUNT; i++) {
    uint32_t c[64];
    uint32_t n = 0;
    char nm[64];
    int ok = 0;

    if (i < 12) {
      // Compute shaders (0..7: Wave32, 8..11: Wave64)
      int wave32 = (i < 8) ? 1 : 0;
      uint32_t gx = (i < 8) ? 32u : (i < 10 ? 64u : 128u);
      uint32_t lds = (i == 4 || i == 9 || i == 11) ? 512u : 0u;
      // v1 = v0 << 2 (byte offset per lane)
      c[n++] = rdna_vop2(26, 1, 0, 128 + 2); // v_lshlrev_b32 v1, 2, v0
      // s2 = s2 + (i + 1)
      c[n++] = rdna_sop2(0, 2, 128 + (uint32_t)(i + 1), 2); // s_add_u32 s2, s2, imm
      // v2 = v0 + s2
      c[n++] = rdna_vop2(37, 2, 0, 2); // v_add_nc_u32 v2, s2, v0
      switch (i % 6) {
      case 0:
        // Integer mix: xor + add
        c[n++] = rdna_vop2(29, 3, 2, 128 + 17); // v_xor_b32 v3, 17, v2
        c[n++] = rdna_vop2(37, 2, 3, 128 + (uint32_t)(i + 3)); // v_add_nc_u32
        break;
      case 1:
        // FP32 add + mul + sqrt
        c[n++] = rdna_vop1(6, 3, 256 + 2);  // v_cvt_f32_u32 v3, v2
        c[n++] = rdna_vop2(3, 3, 3, 242);   // v_add_f32 v3, 1.0, v3
        c[n++] = rdna_vop2(8, 3, 3, 242);   // v_mul_f32 v3, 1.0, v3
        c[n++] = rdna_vop1(51, 2, 256 + 3); // v_sqrt_f32 v2, v3
        break;
      case 2:
        // Transcendentals: sin + cos + rcp
        c[n++] = rdna_vop1(6, 3, 256 + 2);  // v_cvt_f32_u32 v3, v2
        c[n++] = rdna_vop1(53, 4, 256 + 3); // v_sin_f32 v4, v3
        c[n++] = rdna_vop1(54, 5, 256 + 3); // v_cos_f32 v5, v3
        c[n++] = rdna_vop2(3, 3, 4, 256 + 5); // v_add_f32 v3, v5, v4
        c[n++] = rdna_vop1(42, 2, 256 + 3); // v_rcp_f32 v2, v3
        break;
      case 3:
        // Scalar branch (if s2 == 0 skip one op)
        c[n++] = rdna_sopc(6, 128, 2);      // s_cmp_eq_u32 s2, 0
        c[n++] = rdna_sopp(5, 1);           // s_cbranch_scc1 +1
        c[n++] = rdna_vop2(37, 2, 2, 128 + 31); // v_add_nc_u32 v2, 31, v2
        c[n++] = rdna_vop2(29, 2, 2, 128 + (uint32_t)(i + 5));
        break;
      case 4:
        // LDS write + barrier + LDS read (when lds > 0) or double ALU chain
        if (lds > 0) {
          rdna_ds_write_b32(c, &n, 1, 2);
          c[n++] = rdna_sopp(10, 0);        // s_barrier
          rdna_ds_read_b32(c, &n, 3, 1);
          c[n++] = rdna_vop2(37, 2, 3, 128 + (uint32_t)(i + 7));
        } else {
          c[n++] = rdna_sop2(38, 3, 128 + 5, 2); // s_mul_i32 s3, s2, 5
          c[n++] = rdna_vop2(37, 2, 2, 3);
        }
        break;
      default:
        // Mixed SALU multiply + FP32 chain
        c[n++] = rdna_sop2(38, 3, 128 + (uint32_t)(i + 2), 2); // s_mul_i32
        c[n++] = rdna_vop1(6, 4, 3);        // v_cvt_f32_u32 v4, s3
        c[n++] = rdna_vop1(6, 5, 256 + 2);  // v_cvt_f32_u32 v5, v2
        c[n++] = rdna_vop2(8, 2, 4, 256 + 5); // v_mul_f32 v2, v5, v4
        break;
      }
      // Store result via s[0:1] + v1 so Metal cannot dead-code-eliminate the kernel.
      rdna_global_store_dword(c, &n, 1, 2, 0);
      c[n++] = rdna_sopp(1, 0); // s_endpgm
      snprintf(nm, sizeof nm, "builtin_%02d_cs_%s", i, wave32 ? "w32" : "w64");
      ok = build_rdna_dxbc(0x20306u, wave32, 4u, lds, gx, 1u, 1u, c, n, nm, &out[i]);
    } else if (i < 14) {
      // Vertex shaders (12..13): compute position from v0 (vertex_id) + s0, export pos0 (target=12)
      c[n++] = rdna_vop1(6, 1, 256 + 0); // v_cvt_f32_u32 v1, v0
      c[n++] = rdna_vop1(6, 2, 0);       // v_cvt_f32_u32 v2, s0
      if (i == 12) {
        c[n++] = rdna_vop2(3, 1, 1, 256 + 2); // v_add_f32
        c[n++] = rdna_vop1(53, 2, 256 + 1);   // v_sin_f32
      } else {
        c[n++] = rdna_vop2(8, 1, 1, 256 + 2); // v_mul_f32
        c[n++] = rdna_vop1(54, 2, 256 + 1);   // v_cos_f32
      }
      c[n++] = rdna_vop1(1, 3, 242); // v_mov_b32 v3, 1.0f
      c[n++] = rdna_vop1(1, 4, 242); // v_mov_b32 v4, 1.0f
      rdna_exp(c, &n, 0xfu, 12u, 1u, 0u, 0u, 1u, 2u, 3u, 4u);
      c[n++] = rdna_sopp(1, 0); // s_endpgm
      snprintf(nm, sizeof nm, "builtin_%02d_vs", i);
      ok = build_rdna_dxbc(0x20004u, 1, 2u, 0u, 1u, 1u, 1u, c, n, nm, &out[i]);
    } else {
      // Pixel shaders (14..15): compute color from user sgprs s0/s1, export mrt0 (target=0, format 4 compr+vm)
      c[n++] = rdna_vop1(6, 0, 0); // v_cvt_f32_u32 v0, s0
      c[n++] = rdna_vop1(6, 1, 1); // v_cvt_f32_u32 v1, s1
      if (i == 14) {
        c[n++] = rdna_vop2(3, 2, 0, 256 + 1); // v_add_f32
        c[n++] = rdna_vop1(51, 3, 256 + 2);   // v_sqrt_f32
      } else {
        c[n++] = rdna_vop2(8, 2, 0, 256 + 1); // v_mul_f32
        c[n++] = rdna_vop1(42, 3, 256 + 2);   // v_rcp_f32
      }
      rdna_exp(c, &n, 0xfu, 0u, 1u, 1u, 1u, 2u, 3u, 0u, 0u);
      c[n++] = rdna_sopp(1, 0); // s_endpgm
      snprintf(nm, sizeof nm, "builtin_%02d_ps", i);
      ok = build_rdna_dxbc(0x20105u, 1, 2u, 0u, 1u, 1u, 1u, c, n, nm, &out[i]);
    }
    if (!ok) {
      for (int j = 0; j < i; j++) free(out[j].bytes);
      return 0;
    }
  }
  return 1;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
  const char *const *sa = (const char *const *)a;
  const char *const *sb = (const char *const *)b;
  return strcmp(*sa, *sb);
}

static int load_regular_file(const char *path, uint8_t **out_buf, size_t *out_len) {
  *out_buf = NULL;
  *out_len = 0;
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return 0;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (off_t)(16ll << 20)) {
    close(fd);
    return 0;
  }
  size_t sz = (size_t)st.st_size;
  uint8_t *buf = malloc(sz);
  if (!buf) { close(fd); return 0; }
  int ok = read_exact_fd(fd, buf, sz);
  close(fd);
  if (!ok) { free(buf); return 0; }
  *out_buf = buf;
  *out_len = sz;
  return 1;
}

// Deterministically select 16 real shaders from a read-only corpus directory, 4 of each stage if there are as many, in name order, without those that
// gpuOpen or gpuTranslateOpts refuses.
static int load_corpus_16_shaders(const char *dir_path, ShaderBlob out[DET_SHADER_COUNT]) {
  memset(out, 0, sizeof(ShaderBlob) * DET_SHADER_COUNT);
  DIR *d = opendir(dir_path);
  if (!d) return 0;
  char **names = NULL;
  size_t nnames = 0, cap = 0;
  for (;;) {
    errno = 0;
    struct dirent *e = readdir(d);
    if (!e) {
      if (errno != 0) {
        closedir(d);
        for (size_t i = 0; i < nnames; i++) free(names[i]);
        free(names);
        return 0;
      }
      break;
    }
    if (e->d_name[0] == '.') continue;
    size_t l = strlen(e->d_name);
    if (l < 5 || strcmp(e->d_name + l - 4, ".bin") != 0) continue;
    if (nnames == cap) {
      size_t nc = cap ? cap * 2u : 256u;
      char **nn = realloc(names, nc * sizeof *nn);
      if (!nn) {
        closedir(d);
        for (size_t i = 0; i < nnames; i++) free(names[i]);
        free(names);
        return 0;
      }
      names = nn;
      cap = nc;
    }
    names[nnames] = strdup(e->d_name);
    if (!names[nnames]) {
      closedir(d);
      for (size_t i = 0; i < nnames; i++) free(names[i]);
      free(names);
      return 0;
    }
    nnames++;
  }
  closedir(d);
  if (nnames == 0) { free(names); return 0; }
  qsort(names, nnames, sizeof *names, cmp_cstr_ptr);

  static const char *const suffixes[4] = {".compute.bin", ".vertex.bin", ".pixel.bin", ".mesh.bin"};
  int picked = 0;
  uint8_t *used = calloc(nnames, 1);
  if (!used) {
    for (size_t i = 0; i < nnames; i++) free(names[i]);
    free(names);
    return 0;
  }
  for (int pass = 0; pass < 2 && picked < DET_SHADER_COUNT; pass++) {
    int stage_limit = (pass == 0) ? 4 : DET_SHADER_COUNT;
    for (int stg = 0; stg < (pass == 0 ? 4 : 1) && picked < DET_SHADER_COUNT; stg++) {
      int got_stage = 0;
      for (size_t i = 0; i < nnames && got_stage < stage_limit && picked < DET_SHADER_COUNT; i++) {
        if (used[i]) continue;
        if (pass == 0) {
          size_t nl = strlen(names[i]);
          size_t sl = strlen(suffixes[stg]);
          if (nl < sl || strcmp(names[i] + nl - sl, suffixes[stg]) != 0) continue;
        }
        char full[1024];
        int fn = snprintf(full, sizeof full, "%s/%s", dir_path, names[i]);
        if (fn < 0 || (size_t)fn >= sizeof full) continue;
        uint8_t *buf = NULL;
        size_t blen = 0;
        if (!load_regular_file(full, &buf, &blen)) continue;
        // Quick size cap (< 24 KiB container) keeps 16-shader cold metallib compile snappy while exercising real shaders.
        if (pass == 0 && blen > 24576u) { free(buf); continue; }
        gpuProgram prog;
        char why[160] = "";
        if (gpuOpen(buf, blen, &prog, why) != GPU_OK) { free(buf); continue; }
        char *msl = NULL;
        size_t msl_len = 0;
        gpuReflect ref;
        gpuOptions opt = {.fast_math = 1u, .env_resolved = 1u};
        gpuErr te = gpuTranslateOpts(&prog, &opt, &msl, &msl_len, &ref, why);
        gpuClose(&prog);
        free(msl);
        if (te != GPU_OK || msl_len == 0) { free(buf); continue; }
        out[picked].bytes = buf;
        out[picked].len = blen;
        snprintf(out[picked].name, sizeof out[picked].name, "%s", names[i]);
        used[i] = 1;
        picked++;
        got_stage++;
      }
    }
  }
  free(used);
  for (size_t i = 0; i < nnames; i++) free(names[i]);
  free(names);
  if (picked != DET_SHADER_COUNT) {
    for (int i = 0; i < picked; i++) free(out[i].bytes);
    return 0;
  }
  return 1;
}

static void free_16_shaders(ShaderBlob shaders[DET_SHADER_COUNT]) {
  for (int i = 0; i < DET_SHADER_COUNT; i++) {
    free(shaders[i].bytes);
    shaders[i].bytes = NULL;
    shaders[i].len = 0;
  }
}

// Worker output format (binary: count u32, then per shader: len u32, sha256[32], raw payload[len])
typedef struct {
  uint8_t sha[32];
  uint8_t *data;
  size_t len;
} ArtifactOut;

static void free_artifacts(ArtifactOut a[DET_SHADER_COUNT]) {
  for (int i = 0; i < DET_SHADER_COUNT; i++) {
    free(a[i].data);
    a[i].data = NULL;
    a[i].len = 0;
  }
}

static int write_artifacts(const char *path, const ArtifactOut a[DET_SHADER_COUNT]) {
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  if (fd < 0) return 0;
  uint32_t cnt = DET_SHADER_COUNT;
  int ok = write_exact_fd(fd, &cnt, sizeof cnt);
  for (int i = 0; ok && i < DET_SHADER_COUNT; i++) {
    uint32_t len32 = (uint32_t)a[i].len;
    ok = write_exact_fd(fd, &len32, sizeof len32) &&
         write_exact_fd(fd, a[i].sha, 32) &&
         (a[i].len == 0 || write_exact_fd(fd, a[i].data, a[i].len));
  }
  if (close(fd) != 0) ok = 0;
  return ok;
}

static int read_artifacts(const char *path, ArtifactOut a[DET_SHADER_COUNT]) {
  memset(a, 0, sizeof(ArtifactOut) * DET_SHADER_COUNT);
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return 0;
  uint32_t cnt = 0;
  int ok = read_exact_fd(fd, &cnt, sizeof cnt) && cnt == DET_SHADER_COUNT;
  for (int i = 0; ok && i < DET_SHADER_COUNT; i++) {
    uint32_t len32 = 0;
    if (!read_exact_fd(fd, &len32, sizeof len32) || len32 == 0 || len32 > (64u << 20)) { ok = 0; break; }
    if (!read_exact_fd(fd, a[i].sha, 32)) { ok = 0; break; }
    a[i].data = malloc(len32);
    if (!a[i].data || !read_exact_fd(fd, a[i].data, len32)) { ok = 0; break; }
    a[i].len = len32;
  }
  close(fd);
  if (!ok) free_artifacts(a);
  return ok;
}

// Worker mode (runs in fresh child process with isolated TMPDIR & XNATIVE_CACHE_DIR)
static int run_worker(int is_metallib, const char *out_path, const char *corpus_dir, const char *cache_dir_arg) {
  const char *cdir = (cache_dir_arg && cache_dir_arg[0]) ? cache_dir_arg : getenv("XNATIVE_CACHE_DIR");
  if (!validate_isolated_cache_dir(cdir)) {
    fprintf(stderr, "worker: refusing unisolated or production XNATIVE_CACHE_DIR='%s'\n", cdir ? cdir : "(unset)");
    return 2;
  }
  if (cache_dir_arg && cache_dir_arg[0] && setenv("XNATIVE_CACHE_DIR", cache_dir_arg, 1) != 0) {
    fprintf(stderr, "worker: failed setting XNATIVE_CACHE_DIR\n");
    return 2;
  }
  if (setenv("XNATIVE_NO_STAGE_CACHE", "1", 1) != 0) {
    fprintf(stderr, "worker: failed setting XNATIVE_NO_STAGE_CACHE\n");
    return 2;
  }
  ShaderBlob shaders[DET_SHADER_COUNT];
  int loaded = corpus_dir ? load_corpus_16_shaders(corpus_dir, shaders)
                          : build_builtin_16_shaders(shaders);
  if (!loaded) {
    fprintf(stderr, "worker: failed to load 16 shaders (corpus_dir=%s)\n", corpus_dir ? corpus_dir : "(builtin)");
    return 2;
  }
  ArtifactOut arts[DET_SHADER_COUNT];
  memset(arts, 0, sizeof arts);

  int ok = 1;
  for (int i = 0; i < DET_SHADER_COUNT; i++) {
    gpuProgram prog;
    char why[160] = "";
    if (gpuOpen(shaders[i].bytes, shaders[i].len, &prog, why) != GPU_OK) {
      fprintf(stderr, "worker: gpuOpen failed for shader %d (%s): %s\n", i, shaders[i].name, why);
      ok = 0;
      break;
    }
    gpuOptions opt = {.fast_math = 1u, .env_resolved = 1u};
    if (!is_metallib) {
      char *msl = NULL;
      size_t msl_len = 0;
      gpuReflect ref;
      if (gpuTranslateOpts(&prog, &opt, &msl, &msl_len, &ref, why) != GPU_OK || !msl || msl_len == 0) {
        fprintf(stderr, "worker: gpuTranslateOpts failed for shader %d (%s): %s\n", i, shaders[i].name, why);
        free(msl);
        gpuClose(&prog);
        ok = 0;
        break;
      }
      arts[i].data = (uint8_t *)msl;
      arts[i].len = msl_len;
      sha256_bytes(msl, msl_len, arts[i].sha);
    } else {
      gpuResult res;
      if (gpuCompile(&prog, &opt, &res) != GPU_OK || !res.lib || res.bytes == 0) {
        fprintf(stderr, "worker: gpuCompile failed for shader %d (%s): %s\n", i, shaders[i].name, res.why);
        gpuFree(&res);
        gpuClose(&prog);
        ok = 0;
        break;
      }
      arts[i].data = res.lib;
      arts[i].len = res.bytes;
      sha256_bytes(res.lib, res.bytes, arts[i].sha);
    }
    gpuClose(&prog);
  }
  if (ok && !write_artifacts(out_path, arts)) {
    fprintf(stderr, "worker: failed writing artifact file %s\n", out_path);
    ok = 0;
  }
  free_artifacts(arts);
  free_16_shaders(shaders);
  return ok ? 0 : 2;
}

static int run_probe_gpuc_look(int expect_look) {
  const char *cdir = getenv("XNATIVE_CACHE_DIR");
  if (!validate_isolated_cache_dir(cdir)) {
    fprintf(stderr, "probe-gpuc-look: refusing unisolated XNATIVE_CACHE_DIR\n");
    return 2;
  }
  const char *ldir = shaderGpucLookDir();
  uint32_t ef = shaderEnvFlags();
  int sc_on = gfxStageCacheIsEnabled();
  if (expect_look) {
    if (!ldir || !(ef & SHADER_OPT_GPUC_LOOK) || sc_on != 0) {
      fprintf(stderr, "probe-gpuc-look(expect=1) FAILED: look='%s' ef=0x%x sc_on=%d\n",
              ldir ? ldir : "(null)", ef, sc_on);
      return 1;
    }
  } else {
    if (ldir != NULL || (ef & SHADER_OPT_GPUC_LOOK) != 0 || sc_on != 1) {
      fprintf(stderr, "probe-gpuc-look(expect=0) FAILED: look='%s' ef=0x%x sc_on=%d\n",
              ldir ? ldir : "(null)", ef, sc_on);
      return 1;
    }
  }
  return 0;
}

static int run_probe_corrupt_cache(void) {
  const char *cdir = getenv("XNATIVE_CACHE_DIR");
  if (!validate_isolated_cache_dir(cdir)) {
    fprintf(stderr, "probe-corrupt-cache: refusing unisolated XNATIVE_CACHE_DIR\n");
    return 2;
  }
  static const char msl[] =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void main0(device uint *o [[buffer(0)]], uint id [[thread_position_in_grid]]) { o[id] = id + 42u; }\n";
  XnShaderFingerprint fp;
  shaderFingerprintFromFlags(SHADER_OPT_FAST_MATH | SHADER_OPT_ENV_RESOLVED, NULL, NULL, &fp);
  uint8_t *lib = NULL;
  size_t lib_bytes = 0;
  char why[160] = "";
  if (!shaderCompileMetalWithFingerprint(msl, sizeof msl - 1, &fp, 0, &lib, &lib_bytes, why)) {
    fprintf(stderr, "probe-corrupt-cache: compile failed: %s\n", why);
    return 1;
  }
  int ok = (lib != NULL && lib_bytes >= 88u && memcmp(lib, "MTLB", 4) == 0);
  if (ok) {
    uint64_t hdr_sz = 0;
    memcpy(&hdr_sz, lib + 16, sizeof hdr_sz);
    if (hdr_sz != (uint64_t)lib_bytes) ok = 0;
  }
  free(lib);
  return ok ? 0 : 1;
}

// Prints shaderMetallibCounters (cold compile, memory hit, disk hit, failed) and gfxStageCacheCounters. XNATIVE_CACHE_DIR and TMPDIR must both lie
// inside a XN_TEST_TMP/xn_shader_det_* directory of the test, never in the real cache.
static int validate_probe_temp_dir(const char *path) {
  if (!validate_isolated_cache_dir(path)) return 0;
  if (strstr(path, "caches/xnative") != NULL) return 0;
  char resolved[PATH_MAX];
  if (!resolve_deepest_ancestor(path, resolved)) return 0;
  if (strstr(resolved, "caches/xnative") != NULL) return 0;
  static const char kPrefix[] = XN_TEST_TMP "/xn_shader_det_";
  return strncmp(resolved, kPrefix, sizeof kPrefix - 1u) == 0;
}

static int run_probe_metallib_counters(int expect_disk_hit) {
  const char *cdir = getenv("XNATIVE_CACHE_DIR");
  const char *tdir = getenv("TMPDIR");
  if (!validate_probe_temp_dir(cdir) || !validate_probe_temp_dir(tdir)) {
    fprintf(stderr, "probe-metallib-counters: refusing non-temp XNATIVE_CACHE_DIR/TMPDIR (Rev 5.1 §1.2)\n");
    return 2;
  }
  shaderMetallibCounters(NULL);
  gfxStageCacheCounters(NULL);
  uint64_t mc[4] = {99, 99, 99, 99};
  uint64_t sc[2] = {99, 99};
  shaderMetallibCounters(mc);
  gfxStageCacheCounters(sc);
  if (mc[0] != 0 || mc[1] != 0 || mc[2] != 0 || mc[3] != 0 || sc[0] != 0 || sc[1] != 0) {
    fprintf(stderr, "probe-metallib-counters: non-zero initial counters\n");
    return 1;
  }
  static const char valid_msl[] =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void main0(device uint *o [[buffer(0)]], uint id [[thread_position_in_grid]]) { o[id] = id + 77u; }\n";
  static const char bad_msl[] =
    "#include <metal_stdlib>\nkernel void broken( { }\n";
  XnShaderFingerprint fp;
  shaderFingerprintFromFlags(SHADER_OPT_FAST_MATH | SHADER_OPT_ENV_RESOLVED, NULL, NULL, &fp);
  uint8_t *lib = NULL;
  size_t lib_bytes = 0;
  char why[160] = "";
  if (!shaderCompileMetalWithFingerprint(valid_msl, sizeof valid_msl - 1, &fp, 0, &lib, &lib_bytes, why)) {
    fprintf(stderr, "probe-metallib-counters: first compile failed: %s\n", why);
    return 1;
  }
  free(lib);
  lib = NULL;
  shaderMetallibCounters(mc);
  if (expect_disk_hit) {
    if (mc[0] != 0 || mc[1] != 1 || mc[2] != 0 || mc[3] != 0) {
      fprintf(stderr, "probe-metallib-counters: expected disk hit (0,1,0,0), got (%llu,%llu,%llu,%llu)\n",
              (unsigned long long)mc[0], (unsigned long long)mc[1],
              (unsigned long long)mc[2], (unsigned long long)mc[3]);
      return 1;
    }
  } else {
    if (mc[0] != 0 || mc[1] != 0 || mc[2] != 1 || mc[3] != 0) {
      fprintf(stderr, "probe-metallib-counters: expected cold compile (0,0,1,0), got (%llu,%llu,%llu,%llu)\n",
              (unsigned long long)mc[0], (unsigned long long)mc[1],
              (unsigned long long)mc[2], (unsigned long long)mc[3]);
      return 1;
    }
  }
  // Repeat compile in same process -> must hit in-memory cache.
  if (!shaderCompileMetalWithFingerprint(valid_msl, sizeof valid_msl - 1, &fp, 0, &lib, &lib_bytes, why)) {
    fprintf(stderr, "probe-metallib-counters: repeat compile failed: %s\n", why);
    return 1;
  }
  free(lib);
  lib = NULL;
  shaderMetallibCounters(mc);
  uint64_t exp_disk = expect_disk_hit ? 1ull : 0ull;
  uint64_t exp_comp = expect_disk_hit ? 0ull : 1ull;
  if (mc[0] != 1 || mc[1] != exp_disk || mc[2] != exp_comp || mc[3] != 0) {
    fprintf(stderr, "probe-metallib-counters: expected mem hit (1,%llu,%llu,0), got (%llu,%llu,%llu,%llu)\n",
            (unsigned long long)exp_disk, (unsigned long long)exp_comp,
            (unsigned long long)mc[0], (unsigned long long)mc[1],
            (unsigned long long)mc[2], (unsigned long long)mc[3]);
    return 1;
  }
  if (!expect_disk_hit) {
    // Invalid MSL -> must fail and increment failed counter.
    if (shaderCompileMetalWithFingerprint(bad_msl, sizeof bad_msl - 1, &fp, 0, &lib, &lib_bytes, why)) {
      free(lib);
      fprintf(stderr, "probe-metallib-counters: bad MSL unexpectedly compiled\n");
      return 1;
    }
    shaderMetallibCounters(mc);
    if (mc[0] != 1 || mc[1] != 0 || mc[2] != 1 || mc[3] != 1) {
      fprintf(stderr, "probe-metallib-counters: expected failed=1 (1,0,1,1), got (%llu,%llu,%llu,%llu)\n",
              (unsigned long long)mc[0], (unsigned long long)mc[1],
              (unsigned long long)mc[2], (unsigned long long)mc[3]);
      return 1;
    }
  }
  return 0;
}

// Spawn child with controlled environment.
// home_mode: 0 = inherit HOME, 1 = override HOME with home_val, -1 = unset HOME.
static int spawn_child_env_ex(const char *self_exe, char *const argv[],
                              const char *tmpdir, const char *cachedir,
                              int set_no_stage_cache, const char *gpuc_look,
                              int home_mode, const char *home_val,
                              const char *stderr_path) {
  char **envp = NULL;
  size_t nenv = 0;
  while (environ[nenv]) nenv++;
  envp = calloc(nenv + 12, sizeof *envp);
  if (!envp) return -1;
  size_t out_n = 0;
  for (size_t i = 0; i < nenv; i++) {
    if (strncmp(environ[i], "TMPDIR=", 7) == 0 ||
        strncmp(environ[i], "XNATIVE_CACHE_DIR=", 18) == 0 ||
        strncmp(environ[i], "XNATIVE_NO_STAGE_CACHE=", 23) == 0 ||
        strncmp(environ[i], "XNATIVE_DUMP_MSL=", 17) == 0 ||
        strncmp(environ[i], "GPUC_LOOK=", 10) == 0 ||
        (home_mode != 0 && strncmp(environ[i], "XNATIVE_ROOT=", 13) == 0)) {
      continue;
    }
    envp[out_n++] = environ[i];
  }
  char e_tmp[1024], e_cache[1024], e_look[1024], e_home[1024];
  if (tmpdir) {
    int tn = snprintf(e_tmp, sizeof e_tmp, "TMPDIR=%s", tmpdir);
    if (tn < 0 || (size_t)tn >= sizeof e_tmp) { free(envp); return -1; }
    envp[out_n++] = e_tmp;
  }
  if (cachedir) {
    int cn = snprintf(e_cache, sizeof e_cache, "XNATIVE_CACHE_DIR=%s", cachedir);
    if (cn < 0 || (size_t)cn >= sizeof e_cache) { free(envp); return -1; }
    envp[out_n++] = e_cache;
  }
  if (set_no_stage_cache) envp[out_n++] = "XNATIVE_NO_STAGE_CACHE=1";
  if (gpuc_look) {
    int ln = snprintf(e_look, sizeof e_look, "GPUC_LOOK=%s", gpuc_look);
    if (ln < 0 || (size_t)ln >= sizeof e_look) { free(envp); return -1; }
    envp[out_n++] = e_look;
  }
  if (home_mode == 1 && home_val) {
    int hn = snprintf(e_home, sizeof e_home, "XNATIVE_ROOT=%s", home_val);
    if (hn < 0 || (size_t)hn >= sizeof e_home) { free(envp); return -1; }
    envp[out_n++] = e_home;
  } else if (home_mode == -1) {
    envp[out_n++] = "XNATIVE_ROOT=";
  }
  envp[out_n] = NULL;

  posix_spawn_file_actions_t fa;
  int fa_init = 0;
  if (stderr_path) {
    if (posix_spawn_file_actions_init(&fa) != 0) {
      free(envp);
      return -1;
    }
    fa_init = 1;
    if (posix_spawn_file_actions_addopen(&fa, 2, stderr_path, O_WRONLY | O_CREAT | O_TRUNC, 0600) != 0) {
      posix_spawn_file_actions_destroy(&fa);
      free(envp);
      return -1;
    }
  }

  posix_spawnattr_t attr;
  int attr_ok = (posix_spawnattr_init(&attr) == 0);
  int set_ok = attr_ok && (posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) == 0);
  pid_t pid = 0;
  int sp = set_ok ? posix_spawn(&pid, self_exe, fa_init ? &fa : NULL, &attr, argv, envp) : -1;
  if (fa_init) posix_spawn_file_actions_destroy(&fa);
  if (attr_ok) posix_spawnattr_destroy(&attr);
  free(envp);
  if (sp != 0) return -1;
  int st = -1;
  while (waitpid(pid, &st, 0) < 0) {
    if (errno != EINTR) return -1;
  }
  return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int spawn_child_env(const char *self_exe, char *const argv[],
                           const char *tmpdir, const char *cachedir,
                           int set_no_stage_cache, const char *gpuc_look) {
  return spawn_child_env_ex(self_exe, argv, tmpdir, cachedir, set_no_stage_cache, gpuc_look, 0, NULL, NULL);
}

static int spawn_worker_child(const char *self_exe, const char *mode_flag,
                              const char *out_path, const char *corpus_dir,
                              const char *tmpdir, const char *cachedir) {
  char *argv[10];
  int ac = 0;
  argv[ac++] = (char *)self_exe;
  argv[ac++] = (char *)mode_flag;
  argv[ac++] = (char *)out_path;
  if (cachedir) {
    argv[ac++] = "--cache-dir";
    argv[ac++] = (char *)cachedir;
  }
  if (corpus_dir) {
    argv[ac++] = "--corpus-dir";
    argv[ac++] = (char *)corpus_dir;
  }
  argv[ac] = NULL;
  return spawn_child_env(self_exe, argv, tmpdir, cachedir, 1, NULL);
}

// Suite 1: Unified XnShaderFingerprint contract & per-field flip matrix
static void test_fingerprint_and_keys(const char *self_exe, const char *work_dir) {
  int fails_start = g_fails;
  CHECK(sizeof(XnShaderFingerprint) == 360, "XnShaderFingerprint size must be 360, got %zu", sizeof(XnShaderFingerprint));

  const char *gid = shaderGpucBuildId();
  CHECK(is_lower_hex64(gid), "shaderGpucBuildId() must be 64 lowercase hex (got '%s')", gid ? gid : "(null)");
  CHECK(strcmp(gid, XN_GPUC_BUILD_ID) == 0, "shaderGpucBuildId() must match XN_GPUC_BUILD_ID");

  const char *real_tc = shaderToolchainVersion();
  CHECK(real_tc && real_tc[0] != '\0', "shaderToolchainVersion() must be non-empty");
  CHECK(strstr(real_tc, "InstalledDir:") == NULL, "shaderToolchainVersion() must strip InstalledDir:");

  static const uint8_t guest_blob[] = "T4_2_FINGERPRINT_TEST_GUEST_BYTECODE_PAYLOAD_V1";
  static const char msl_sample[] =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void main0(device uint *o [[buffer(0)]], uint id [[thread_position_in_grid]]) { o[id] = id + 1u; }\n";
  const char *tc1 = "Apple metal version 32023.921 (metalfe-32023.921.6)";
  const char *tc2 = "Apple metal version 32024.100 (metalfe-32024.100.1)";

  // 1a. Verify gfxStageCacheKeyHex == gfxStageCacheKeyFromFp when given the matching fingerprint.
  ShaderCompileOpts opt;
  memset(&opt, 0, sizeof opt);
  opt.flags = SHADER_OPT_ENGINE_ABI | SHADER_OPT_FAST_MATH | shaderParseEnvFlags(NULL, NULL, NULL, NULL);
  XnShaderFingerprint fp_base;
  shaderFingerprintFromFlags(opt.flags, XN_GPUC_BUILD_ID, tc1, &fp_base);
  CHECK(strcmp(fp_base.gpuc_build_id, XN_GPUC_BUILD_ID) == 0, "fp_base.gpuc_build_id mismatch");
  CHECK(strcmp(fp_base.toolchain_version, tc1) == 0, "fp_base.toolchain_version mismatch");
  CHECK(fp_base.tripwire_mode == 0 && fp_base.tg64_mode == 0 && fp_base.force_dual == 0 &&
        fp_base.fast_math == 1 && fp_base.fault_trap == 0 && fp_base.rt_compile == 0,
        "fp_base canonical flags mismatch");

  char sc_via_hex[65], sc_via_fp[65];
  gfxStageCacheKeyHex(sc_via_hex, SHADER_STAGE_COMPUTE, &opt, tc1, guest_blob, sizeof guest_blob);
  gfxStageCacheKeyFromFp(sc_via_fp, SHADER_STAGE_COMPUTE, &opt, &fp_base, guest_blob, sizeof guest_blob);
  CHECK(is_lower_hex64(sc_via_hex) && strcmp(sc_via_hex, sc_via_fp) == 0,
        "gfxStageCacheKeyHex must match gfxStageCacheKeyFromFp (%s vs %s)", sc_via_hex, sc_via_fp);

  uint8_t fp_dig_base[32];
  char fp_hex_base[65], fp_hex_re[65];
  shaderFingerprintDigest(&fp_base, fp_dig_base);
  shaderFingerprintHex(&fp_base, fp_hex_base);
  hex_encode32(fp_hex_re, fp_dig_base);
  CHECK(is_lower_hex64(fp_hex_base) && strcmp(fp_hex_base, fp_hex_re) == 0,
        "shaderFingerprintHex must match hex(shaderFingerprintDigest)");

  // 1b. Each of the 8 fields (tg64_mode with 0, 1 and 2) must change the stage-cache key and the fingerprint digest, and all but the build id also
  // the library key.
  enum { N_VARIANTS = 11 };
  XnShaderFingerprint variants[N_VARIANTS];
  const char *vnames[N_VARIANTS] = {
    "base",
    "flip_gpuc_build_id",
    "flip_toolchain_version",
    "flip_tripwire_mode",
    "flip_tg64_off(1)",
    "flip_tg64_on(2)",
    "flip_force_dual",
    "flip_fast_math",
    "flip_fault_trap",
    "flip_rt_compile",
    "flip_rawpages",  // Hashed only when 1 (the base has 0, so every flag-off key is unchanged)
  };
  for (int i = 0; i < N_VARIANTS; i++) variants[i] = fp_base;
  snprintf(variants[1].gpuc_build_id, sizeof variants[1].gpuc_build_id,
           "0000000000000000000000000000000000000000000000000000000000000001");
  snprintf(variants[2].toolchain_version, sizeof variants[2].toolchain_version, "%s", tc2);
  variants[3].tripwire_mode = 1u;
  variants[4].tg64_mode = 1u;
  variants[5].tg64_mode = 2u;
  variants[6].force_dual = 1u;
  variants[7].fast_math = 0u;
  variants[8].fault_trap = 1u;
  variants[9].rt_compile = 1u;
  variants[10].rawpages = 1u;

  uint8_t fp_digs[N_VARIANTS][32];
  char sc_keys[N_VARIANTS][65];
  uint8_t ml_keys[N_VARIANTS][32];
  for (int i = 0; i < N_VARIANTS; i++) {
    char metal_fp_hex[65], gfx_fp_hex[65];
    shaderFingerprintDigest(&variants[i], fp_digs[i]);
    shaderFingerprintHex(&variants[i], metal_fp_hex);
    gfxFingerprintHex(&variants[i], gfx_fp_hex);
    CHECK(strcmp(metal_fp_hex, gfx_fp_hex) == 0,
          "gfxFingerprintHex != shaderFingerprintHex on variant %s (%s vs %s)",
          vnames[i], gfx_fp_hex, metal_fp_hex);
    gfxStageCacheKeyFromFp(sc_keys[i], SHADER_STAGE_COMPUTE, &opt, &variants[i], guest_blob, sizeof guest_blob);
    shaderMetallibKey(&variants[i], msl_sample, sizeof msl_sample - 1, 0, ml_keys[i]);
  }
  for (int i = 0; i < N_VARIANTS; i++) {
    for (int j = i + 1; j < N_VARIANTS; j++) {
      CHECK(memcmp(fp_digs[i], fp_digs[j], 32) != 0,
            "fingerprint digest collision between %s and %s", vnames[i], vnames[j]);
      CHECK(strcmp(sc_keys[i], sc_keys[j]) != 0,
            "stage-cache key collision between %s and %s", vnames[i], vnames[j]);
      // PSO-CACHE-MSL-KEY: the metallib key is what `metal` receives; the build id names the translator, whose output is the text.
      if (i == 0 && j == 1)
        CHECK(memcmp(ml_keys[i], ml_keys[j], 32) == 0, "metallib key must not depend on gpuc_build_id (%s vs %s)", vnames[i], vnames[j]);
      else
        CHECK(memcmp(ml_keys[i], ml_keys[j], 32) != 0,
              "metallib key collision between %s and %s", vnames[i], vnames[j]);
    }
  }

  // 1c. Reserved padding & post-NUL tail bytes must not affect any digest or key.
  XnShaderFingerprint fp_pad = fp_base;
  fp_pad.reserved[0] = 0xAAu;  // a reserved byte that holds the rawpages mode; one is left
  size_t id_len = strlen(fp_pad.gpuc_build_id);
  if (id_len + 2 < sizeof fp_pad.gpuc_build_id) fp_pad.gpuc_build_id[id_len + 1] = 'Z';
  size_t tc_len = strlen(fp_pad.toolchain_version);
  if (tc_len + 2 < sizeof fp_pad.toolchain_version) fp_pad.toolchain_version[tc_len + 1] = 'Q';
  uint8_t fp_dig_pad[32], ml_pad[32];
  char sc_pad[65];
  shaderFingerprintDigest(&fp_pad, fp_dig_pad);
  gfxStageCacheKeyFromFp(sc_pad, SHADER_STAGE_COMPUTE, &opt, &fp_pad, guest_blob, sizeof guest_blob);
  shaderMetallibKey(&fp_pad, msl_sample, sizeof msl_sample - 1, 0, ml_pad);
  CHECK(memcmp(fp_dig_pad, fp_digs[0], 32) == 0, "reserved/tail padding perturbed fingerprint digest");
  CHECK(strcmp(sc_pad, sc_keys[0]) == 0, "reserved/tail padding perturbed stage-cache key");
  CHECK(memcmp(ml_pad, ml_keys[0], 32) == 0, "reserved/tail padding perturbed metallib key");

  // 1d. String boundary collision resistance: ("ab","c") vs ("a","bc").
  XnShaderFingerprint fp_ab = fp_base, fp_a = fp_base;
  xnShaderCopyBounded(fp_ab.gpuc_build_id, sizeof fp_ab.gpuc_build_id, "ab");
  xnShaderCopyBounded(fp_ab.toolchain_version, sizeof fp_ab.toolchain_version, "c");
  xnShaderCopyBounded(fp_a.gpuc_build_id, sizeof fp_a.gpuc_build_id, "a");
  xnShaderCopyBounded(fp_a.toolchain_version, sizeof fp_a.toolchain_version, "bc");
  uint8_t dig_ab[32], dig_a[32], ml_ab[32], ml_a[32];
  char sc_ab[65], sc_a[65];
  shaderFingerprintDigest(&fp_ab, dig_ab);
  shaderFingerprintDigest(&fp_a, dig_a);
  gfxStageCacheKeyFromFp(sc_ab, SHADER_STAGE_COMPUTE, &opt, &fp_ab, guest_blob, sizeof guest_blob);
  gfxStageCacheKeyFromFp(sc_a, SHADER_STAGE_COMPUTE, &opt, &fp_a, guest_blob, sizeof guest_blob);
  shaderMetallibKey(&fp_ab, msl_sample, sizeof msl_sample - 1, 0, ml_ab);
  shaderMetallibKey(&fp_a, msl_sample, sizeof msl_sample - 1, 0, ml_a);
  CHECK(memcmp(dig_ab, dig_a, 32) != 0, "length-prefix collision in fingerprint digest");
  CHECK(strcmp(sc_ab, sc_a) != 0, "length-prefix collision in stage-cache key");
  CHECK(memcmp(ml_ab, ml_a, 32) != 0, "length-prefix collision in metallib key");

  // 1e. Non-NUL-terminated full-capacity buffers must not overread (verified under ASan).
  XnShaderFingerprint fp_nonul;
  memset(&fp_nonul, 0, sizeof fp_nonul);
  memset(fp_nonul.gpuc_build_id, 'A', sizeof fp_nonul.gpuc_build_id);
  memset(fp_nonul.toolchain_version, 'B', sizeof fp_nonul.toolchain_version);
  uint8_t dig_nonul[32], ml_nonul[32];
  char sc_nonul[65];
  shaderFingerprintDigest(&fp_nonul, dig_nonul);
  gfxStageCacheKeyFromFp(sc_nonul, SHADER_STAGE_COMPUTE, &opt, &fp_nonul, guest_blob, sizeof guest_blob);
  shaderMetallibKey(&fp_nonul, msl_sample, sizeof msl_sample - 1, 0, ml_nonul);
  CHECK(memcmp(dig_nonul, fp_digs[0], 32) != 0, "non-NUL full buffer digest unexpectedly matched base");
  CHECK(is_lower_hex64(sc_nonul), "non-NUL full buffer stage key invalid");
  CHECK(memcmp(ml_nonul, ml_keys[0], 32) != 0, "non-NUL full buffer metallib key unexpectedly matched base");

  // 1f. preserve_inv flip, 1-byte MSL flip, NULL fp & empty toolchain_ver edge-case parity.
  uint8_t ml_inv[32], ml_msl2[32];
  shaderMetallibKey(&fp_base, msl_sample, sizeof msl_sample - 1, 1, ml_inv);
  CHECK(memcmp(ml_inv, ml_keys[0], 32) != 0, "preserve_inv flip did not change metallib key");
  char msl_mod[sizeof msl_sample];
  memcpy(msl_mod, msl_sample, sizeof msl_sample);
  msl_mod[sizeof msl_sample - 5] = '2';
  shaderMetallibKey(&fp_base, msl_mod, sizeof msl_mod - 1, 0, ml_msl2);
  CHECK(memcmp(ml_msl2, ml_keys[0], 32) != 0, "1-byte MSL flip did not change metallib key");

  XnShaderFingerprint fp_zero;
  memset(&fp_zero, 0, sizeof fp_zero);
  uint8_t ml_null[32], ml_zero[32];
  shaderMetallibKey(NULL, msl_sample, sizeof msl_sample - 1, 0, ml_null);
  shaderMetallibKey(&fp_zero, msl_sample, sizeof msl_sample - 1, 0, ml_zero);
  CHECK(memcmp(ml_null, ml_zero, 32) == 0, "shaderMetallibKey(NULL) must match zeroed fingerprint");

  XnShaderFingerprint fp_empty_tc;
  shaderFingerprintFromFlags(opt.flags, XN_GPUC_BUILD_ID, "", &fp_empty_tc);
  char sc_empty_hex[65], sc_empty_fp[65];
  gfxStageCacheKeyHex(sc_empty_hex, SHADER_STAGE_COMPUTE, &opt, "", guest_blob, sizeof guest_blob);
  gfxStageCacheKeyFromFp(sc_empty_fp, SHADER_STAGE_COMPUTE, &opt, &fp_empty_tc, guest_blob, sizeof guest_blob);
  CHECK(strcmp(sc_empty_hex, sc_empty_fp) == 0 && strcmp(sc_empty_hex, sc_via_hex) != 0,
        "empty toolchain_ver=\"\" must match across gfxStageCacheKeyHex and shaderFingerprintFromFlags");

  // 1g. A library of another toolchain_version must not go into the disk cache; one of another gpuc_build_id must: the key does not hold it, so the
  // library is good for every build that writes this text. XNATIVE_CACHE_DIR of the parent process is work_dir/parent_cache, set in main before the
  // first call.
  char pcache_ml[1024];
  snprintf(pcache_ml, sizeof pcache_ml, "%s/parent_cache/metallib", work_dir);
  int before_cnt = -1, after_cnt = -1;
  CHECK(count_regular_files(pcache_ml, &before_cnt), "count_regular_files before synthetic compile failed");
  XnShaderFingerprint fp_synth = fp_base;
  xnShaderCopyBounded(fp_synth.toolchain_version, sizeof fp_synth.toolchain_version, "Synthetic metal version 99999.0");
  uint8_t *lib = NULL;
  size_t lib_bytes = 0;
  char why[160] = "";
  int cok = shaderCompileMetalWithFingerprint(msl_sample, sizeof msl_sample - 1, &fp_synth, 0, &lib, &lib_bytes, why);
  CHECK(cok == 1 && lib != NULL && lib_bytes >= 88 && memcmp(lib, "MTLB", 4) == 0,
        "synthetic tc compile failed (cok=%d bytes=%zu why='%s')", cok, lib_bytes, why);
  free(lib);
  lib = NULL;
  lib_bytes = 0;
  CHECK(count_regular_files(pcache_ml, &after_cnt), "count_regular_files after synthetic tc compile failed");
  CHECK(before_cnt == after_cnt,
        "mismatched toolchain_version must bypass disk metallib cache (before=%d after=%d)", before_cnt, after_cnt);

  XnShaderFingerprint fp_synth_gid = fp_base;
  xnShaderCopyBounded(fp_synth_gid.toolchain_version, sizeof fp_synth_gid.toolchain_version, real_tc);
  xnShaderCopyBounded(fp_synth_gid.gpuc_build_id, sizeof fp_synth_gid.gpuc_build_id,
                      "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
  cok = shaderCompileMetalWithFingerprint(msl_sample, sizeof msl_sample - 1, &fp_synth_gid, 0, &lib, &lib_bytes, why);
  CHECK(cok == 1 && lib != NULL && lib_bytes >= 88 && memcmp(lib, "MTLB", 4) == 0,
        "synthetic gid compile failed (cok=%d bytes=%zu why='%s')", cok, lib_bytes, why);
  free(lib);
  CHECK(count_regular_files(pcache_ml, &after_cnt), "count_regular_files after synthetic gid compile failed");
  CHECK(after_cnt == before_cnt + 1,
        "another gpuc_build_id must reach the disk metallib cache (before=%d after=%d)", before_cnt, after_cnt);

  // 1h. Corrupt/truncated cached .metallib rejection (4-byte "MTLB" and 88-byte bad file_size header).
  static const char msl_corrupt_test[] =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void main0(device uint *o [[buffer(0)]], uint id [[thread_position_in_grid]]) { o[id] = id + 42u; }\n";
  XnShaderFingerprint fp_corrupt;
  shaderFingerprintFromFlags(SHADER_OPT_FAST_MATH | SHADER_OPT_ENV_RESOLVED, NULL, NULL, &fp_corrupt);
  uint8_t ckey[32];
  char chex[65];
  shaderMetallibKey(&fp_corrupt, msl_corrupt_test, sizeof msl_corrupt_test - 1, 0, ckey);
  hex_encode32(chex, ckey);
  for (int ccase = 0; ccase < 2; ccase++) {
    char croot[1024], cml[1024], cfile[1024], ctmp[1024];
    snprintf(croot, sizeof croot, "%s/corrupt_case_%d", work_dir, ccase);
    snprintf(cml, sizeof cml, "%s/metallib", croot);
    snprintf(cfile, sizeof cfile, "%s/%s.metallib", cml, chex);
    snprintf(ctmp, sizeof ctmp, "%s/corrupt_tmp_%d", work_dir, ccase);
    if (mkdir(croot, 0700) == 0 && mkdir(cml, 0700) == 0 && mkdir(ctmp, 0700) == 0) {
      int cfd = open(cfile, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
      CHECK(cfd >= 0, "failed planting corrupt metallib case %d", ccase);
      if (cfd >= 0) {
        if (ccase == 0) {
          // 4-byte crash-truncated "MTLB"
          CHECK(write_exact_fd(cfd, "MTLB", 4), "write 4-byte MTLB failed");
        } else {
          // 88-byte header claiming file_size = 999999
          uint8_t bad_hdr[88] = {0};
          memcpy(bad_hdr, "MTLB", 4);
          uint64_t bogus_sz = 999999ull;
          memcpy(bad_hdr + 16, &bogus_sz, sizeof bogus_sz);
          CHECK(write_exact_fd(cfd, bad_hdr, sizeof bad_hdr), "write bad-size MTLB hdr failed");
        }
        close(cfd);
      }
      char *pargv[] = {(char *)self_exe, "--probe-corrupt-cache", NULL};
      int prc = spawn_child_env(self_exe, pargv, ctmp, croot, 1, NULL);
      CHECK(prc == 0, "corrupt metallib case %d was not rejected/recompiled cleanly (rc=%d)", ccase, prc);
      uint8_t *healed = NULL;
      size_t hlen = 0;
      CHECK(load_regular_file(cfile, &healed, &hlen) && hlen >= 88 && memcmp(healed, "MTLB", 4) == 0,
            "corrupt metallib case %d was not replaced with valid cached library (len=%zu)", ccase, hlen);
      if (healed && hlen >= 88) {
        uint64_t fsz = 0;
        memcpy(&fsz, healed + 16, sizeof fsz);
        CHECK(fsz == (uint64_t)hlen, "healed metallib header file_size mismatch (%llu vs %zu)",
              (unsigned long long)fsz, hlen);
      }
      free(healed);
    } else {
      INTERNAL_ERR("failed creating corrupt_case_%d dirs", ccase);
    }
  }

  // 1i. GPUC_LOOK stage-cache bypass: unset enables stage cache, non-empty GPUC_LOOK disables it and creates no stages/.
  char lk_dir[1024], lk_c0[1024], lk_c1[1024], lk_tmp[1024], lk_st1[1024];
  snprintf(lk_dir, sizeof lk_dir, "%s/gpuc_look_dir", work_dir);
  snprintf(lk_c0, sizeof lk_c0, "%s/look_cache_off", work_dir);
  snprintf(lk_c1, sizeof lk_c1, "%s/look_cache_on", work_dir);
  snprintf(lk_tmp, sizeof lk_tmp, "%s/look_tmp", work_dir);
  snprintf(lk_st1, sizeof lk_st1, "%s/stages", lk_c1);
  if (mkdir(lk_dir, 0700) == 0 && mkdir(lk_c0, 0700) == 0 &&
      mkdir(lk_c1, 0700) == 0 && mkdir(lk_tmp, 0700) == 0) {
    char *a0[] = {(char *)self_exe, "--probe-gpuc-look", "0", NULL};
    char *a1[] = {(char *)self_exe, "--probe-gpuc-look", "1", NULL};
    int r0 = spawn_child_env(self_exe, a0, lk_tmp, lk_c0, 0, NULL);
    int r1 = spawn_child_env(self_exe, a1, lk_tmp, lk_c1, 0, lk_dir);
    CHECK(r0 == 0, "GPUC_LOOK unset probe failed (rc=%d)", r0);
    CHECK(r1 == 0, "GPUC_LOOK set stage-cache bypass probe failed (rc=%d)", r1);
    struct stat st_stages;
    CHECK(lstat(lk_st1, &st_stages) != 0 && errno == ENOENT,
          "GPUC_LOOK active must not create %s", lk_st1);
  } else {
    INTERNAL_ERR("failed creating GPUC_LOOK probe dirs");
  }

  // 1j. Counters of the library and stage caches (cold compile, memory hit, disk hit, failed), and the refusal of a cache outside the test.
  char mc_cache[1024], mc_tmp[1024];
  snprintf(mc_cache, sizeof mc_cache, "%s/xn_metallib_ctr_cache", work_dir);
  snprintf(mc_tmp, sizeof mc_tmp, "%s/xn_metallib_ctr_tmp", work_dir);
  if (mkdir(mc_cache, 0700) == 0 && mkdir(mc_tmp, 0700) == 0) {
    char *m0[] = {(char *)self_exe, "--probe-metallib-counters", "0", NULL};
    char *m1[] = {(char *)self_exe, "--probe-metallib-counters", "1", NULL};
    int mr0 = spawn_child_env(self_exe, m0, mc_tmp, mc_cache, 1, NULL);
    int mr1 = spawn_child_env(self_exe, m1, mc_tmp, mc_cache, 1, NULL);
    CHECK(mr0 == 0, "metallib counters cold/mem/fail probe failed (rc=%d)", mr0);
    CHECK(mr1 == 0, "metallib counters disk-hit/mem-hit probe failed (rc=%d)", mr1);
    // A direct call with a path outside the test's temporary directory, or at the real cache, must be refused (rc=2).
    int mr_refuse1 = spawn_child_env(self_exe, m0, mc_tmp, XN_TEST_TMP "/caches/xnative", 1, NULL);
    int mr_refuse2 = spawn_child_env(self_exe, m0, XN_TEST_TMP, mc_cache, 1, NULL);
    CHECK(mr_refuse1 == 2 && mr_refuse2 == 2,
          "metallib counters probe failed to refuse non-isolated cache/tmp (rc=%d,%d)", mr_refuse1, mr_refuse2);
  } else {
    INTERNAL_ERR("failed creating metallib counter probe dirs");
  }

  printf("%s test_fingerprint_and_keys (8 fields + 3 tg64 states + gfx/metal parity + corrupt-cache + GPUC_LOOK bypass + counters)\n",
         g_fails == fails_start ? "PASS" : "FAIL");
}

// Suite 2 & 3: Two-process MSL determinism + Two-tempdir cold .metallib determinism (16 shaders)
static void test_two_process_determinism(const char *self_exe, const char *work_dir, const char *corpus_dir) {
  int msl_fails_start = g_fails;
  char tmp_a[1024], tmp_b[1024], cache_a[1024], cache_b[1024];
  char msl_a[1024], msl_b[1024], lib_a[1024], lib_b[1024];
  // Deliberately give tmp_a and tmp_b distinct names AND distinct path lengths.
  snprintf(tmp_a, sizeof tmp_a, "%s/tmp_a", work_dir);
  snprintf(tmp_b, sizeof tmp_b, "%s/tmp_beta_distinct_longer_dir", work_dir);
  snprintf(cache_a, sizeof cache_a, "%s/cache_a", work_dir);
  snprintf(cache_b, sizeof cache_b, "%s/cache_b", work_dir);
  snprintf(msl_a, sizeof msl_a, "%s/msl_a.bin", work_dir);
  snprintf(msl_b, sizeof msl_b, "%s/msl_b.bin", work_dir);
  snprintf(lib_a, sizeof lib_a, "%s/lib_a.bin", work_dir);
  snprintf(lib_b, sizeof lib_b, "%s/lib_b.bin", work_dir);

  if (mkdir(tmp_a, 0700) != 0 || mkdir(tmp_b, 0700) != 0 ||
      mkdir(cache_a, 0700) != 0 || mkdir(cache_b, 0700) != 0) {
    INTERNAL_ERR("failed to create isolated worker temp/cache dirs in %s", work_dir);
    return;
  }

  // Suite 2: Two-process MSL determinism across 16 fixed shaders.
  int rc_ma = spawn_worker_child(self_exe, "--worker-msl", msl_a, corpus_dir, tmp_a, cache_a);
  int rc_mb = spawn_worker_child(self_exe, "--worker-msl", msl_b, corpus_dir, tmp_b, cache_b);
  if (rc_ma != 0 || rc_mb != 0) {
    INTERNAL_ERR("MSL worker child failed (rc_a=%d rc_b=%d)", rc_ma, rc_mb);
    return;
  }
  ArtifactOut ma[DET_SHADER_COUNT] = {0}, mb[DET_SHADER_COUNT] = {0};
  if (!read_artifacts(msl_a, ma) || !read_artifacts(msl_b, mb)) {
    INTERNAL_ERR("failed reading MSL worker outputs");
    free_artifacts(ma);
    free_artifacts(mb);
    return;
  }
  size_t total_msl_bytes = 0;
  for (int i = 0; i < DET_SHADER_COUNT; i++) {
    CHECK(ma[i].len > 0 && ma[i].len == mb[i].len,
          "MSL length mismatch on shader %d (%zu vs %zu)", i, ma[i].len, mb[i].len);
    CHECK(memcmp(ma[i].sha, mb[i].sha, 32) == 0,
          "MSL SHA-256 mismatch on shader %d", i);
    if (ma[i].len == mb[i].len) {
      CHECK(memcmp(ma[i].data, mb[i].data, ma[i].len) == 0,
            "MSL byte mismatch on shader %d", i);
    }
    total_msl_bytes += ma[i].len;
  }
  printf("%s test_two_process_msl_determinism (16/16 shaders byte-identical, total_msl=%zu bytes, source=%s)\n",
         g_fails == msl_fails_start ? "PASS" : "FAIL",
         total_msl_bytes, corpus_dir ? corpus_dir : "builtin-rdna2");

  // Suite 3: Two-tempdir cold.metallib byte-for-byte determinism across 16 fixed shaders.
  int lib_fails_start = g_fails;
  int rc_la = spawn_worker_child(self_exe, "--worker-metallib", lib_a, corpus_dir, tmp_a, cache_a);
  int rc_lb = spawn_worker_child(self_exe, "--worker-metallib", lib_b, corpus_dir, tmp_b, cache_b);
  if (rc_la != 0 || rc_lb != 0) {
    free_artifacts(ma);
    free_artifacts(mb);
    INTERNAL_ERR("metallib worker child failed (rc_a=%d rc_b=%d)", rc_la, rc_lb);
    return;
  }
  ArtifactOut la[DET_SHADER_COUNT] = {0}, lb[DET_SHADER_COUNT] = {0};
  if (!read_artifacts(lib_a, la) || !read_artifacts(lib_b, lb)) {
    INTERNAL_ERR("failed reading metallib worker outputs");
    free_artifacts(ma);
    free_artifacts(mb);
    free_artifacts(la);
    free_artifacts(lb);
    return;
  }
  // Load shader headers once so we know each shader's preserve_inv flag to verify exact on-disk metallib key filenames
  // and print the exact 16 selected shaders and stage breakdown.
  ShaderBlob shaders[DET_SHADER_COUNT] = {0};
  int loaded_s = corpus_dir ? load_corpus_16_shaders(corpus_dir, shaders)
                            : build_builtin_16_shaders(shaders);
  CHECK(loaded_s == 1, "parent failed to reload 16 shaders for exact cache-key check");
  if (loaded_s) {
    int n_cs = 0, n_vs = 0, n_ps = 0, n_ms = 0;
    printf("SELECTED_16_SHADERS source=%s:", corpus_dir ? corpus_dir : "builtin-rdna2");
    for (int i = 0; i < DET_SHADER_COUNT; i++) {
      gpuProgram sp;
      char swhy[160] = "";
      if (gpuOpen(shaders[i].bytes, shaders[i].len, &sp, swhy) == GPU_OK) {
        if (sp.stage == GPU_COMPUTE) n_cs++;
        else if (sp.stage == GPU_VERTEX) n_vs++;
        else if (sp.stage == GPU_PIXEL) n_ps++;
        else if (sp.stage == GPU_MESH) n_ms++;
        gpuClose(&sp);
      }
      printf(" %s", shaders[i].name);
    }
    printf(" (stages: %d CS / %d VS / %d PS / %d MS)\n", n_cs, n_vs, n_ps, n_ms);
    if (corpus_dir) {
      CHECK(n_cs == 4 && n_vs == 4 && n_ps == 4 && n_ms == 4,
            "corpus_dir expected 4 CS / 4 VS / 4 PS / 4 MS, got %d/%d/%d/%d", n_cs, n_vs, n_ps, n_ms);
    }
  }

  XnShaderFingerprint worker_fp;
  shaderFingerprintFromFlags(SHADER_OPT_FAST_MATH | SHADER_OPT_ENV_RESOLVED, NULL, NULL, &worker_fp);
  static const char fm_prefix[] = "#define XN_FAST_MATH 1\n";
  const size_t fm_prefix_len = sizeof fm_prefix - 1;

  size_t total_lib_bytes = 0;
  for (int i = 0; i < DET_SHADER_COUNT; i++) {
    CHECK(la[i].len >= 4 && memcmp(la[i].data, "MTLB", 4) == 0,
          "shader %d worker A did not produce valid MTLB header (len=%zu)", i, la[i].len);
    CHECK(lb[i].len >= 4 && memcmp(lb[i].data, "MTLB", 4) == 0,
          "shader %d worker B did not produce valid MTLB header (len=%zu)", i, lb[i].len);
    CHECK(la[i].len == lb[i].len,
          "metallib length mismatch on shader %d across distinct TMPDIRs (%zu vs %zu)", i, la[i].len, lb[i].len);
    CHECK(memcmp(la[i].sha, lb[i].sha, 32) == 0,
          "metallib SHA-256 mismatch on shader %d across distinct TMPDIRs", i);
    if (la[i].len == lb[i].len) {
      CHECK(memcmp(la[i].data, lb[i].data, la[i].len) == 0,
            "metallib byte mismatch on shader %d across distinct TMPDIRs", i);
    }
    // The file name in the disk cache is shaderMetallibKey(&worker_fp, effective_msl, preserve_inv), and the bytes in cache_a and cache_b are the
    // compiled library.
    if (loaded_s) {
      gpuProgram prog;
      char why[160] = "";
      if (gpuOpen(shaders[i].bytes, shaders[i].len, &prog, why) == GPU_OK) {
        int preserve_inv = (prog.stage == GPU_VERTEX || prog.stage == GPU_MESH);
        gpuClose(&prog);
        size_t eff_len = fm_prefix_len + ma[i].len;
        char *eff_msl = malloc(eff_len + 1);
        CHECK(eff_msl != NULL, "OOM building effective MSL for cache-key check %d", i);
        if (eff_msl) {
          memcpy(eff_msl, fm_prefix, fm_prefix_len);
          memcpy(eff_msl + fm_prefix_len, ma[i].data, ma[i].len);
          eff_msl[eff_len] = '\0';
          uint8_t exp_key[32];
          char exp_hex[65];
          shaderMetallibKey(&worker_fp, eff_msl, eff_len, preserve_inv, exp_key);
          hex_encode32(exp_hex, exp_key);
          free(eff_msl);
          char cfa[1024], cfb[1024];
          snprintf(cfa, sizeof cfa, "%s/metallib/%s.metallib", cache_a, exp_hex);
          snprintf(cfb, sizeof cfb, "%s/metallib/%s.metallib", cache_b, exp_hex);
          uint8_t *da = NULL, *db = NULL;
          size_t dla = 0, dlb = 0;
          CHECK(load_regular_file(cfa, &da, &dla) && dla == la[i].len && memcmp(da, la[i].data, dla) == 0,
                "cache_a exact shaderMetallibKey file mismatch for shader %d (%s)", i, exp_hex);
          CHECK(load_regular_file(cfb, &db, &dlb) && dlb == lb[i].len && memcmp(db, lb[i].data, dlb) == 0,
                "cache_b exact shaderMetallibKey file mismatch for shader %d (%s)", i, exp_hex);
          free(da);
          free(db);
        }
      } else {
        CHECK(0, "parent gpuOpen failed for shader %d: %s", i, why);
      }
    }
    total_lib_bytes += la[i].len;
  }
  if (loaded_s) free_16_shaders(shaders);
  free_artifacts(ma);
  free_artifacts(mb);
  // Confirm both isolated worker caches populated exact 16 cold .metallib entries.
  char cml_a[1024], cml_b[1024];
  snprintf(cml_a, sizeof cml_a, "%s/metallib", cache_a);
  snprintf(cml_b, sizeof cml_b, "%s/metallib", cache_b);
  int cnt_a = 0, cnt_b = 0;
  CHECK(count_regular_files(cml_a, &cnt_a) && cnt_a == DET_SHADER_COUNT,
        "worker A isolated metallib cache expected %d entries, got %d", DET_SHADER_COUNT, cnt_a);
  CHECK(count_regular_files(cml_b, &cnt_b) && cnt_b == DET_SHADER_COUNT,
        "worker B isolated metallib cache expected %d entries, got %d", DET_SHADER_COUNT, cnt_b);

  free_artifacts(la);
  free_artifacts(lb);
  printf("%s test_two_tempdir_metallib_determinism (16/16 shaders byte-identical + exact shaderMetallibKey disk cache parity, total_metallib=%zu bytes, source=%s)\n",
         g_fails == lib_fails_start ? "PASS" : "FAIL",
         total_lib_bytes, corpus_dir ? corpus_dir : "builtin-rdna2");
}

// Suite 4: Behavioral --neg controls
static int find_real_metal_cli(char out[1024]) {
  out[0] = '\0';
  const char *env = getenv("GPU_METAL");
  if (env && access(env, X_OK) == 0) {
    snprintf(out, 1024, "%s", env);
    return 1;
  }
  glob_t g = {0};
  if (glob("/var/run/com.apple.security.cryptexd/mnt/com.apple.MobileAsset.MetalToolchain*/Metal.xctoolchain/usr/bin/metal",
           0, NULL, &g) == 0) {
    if (g.gl_pathc > 0) {
      snprintf(out, 1024, "%s", g.gl_pathv[g.gl_pathc - 1]);
      globfree(&g);
      return 1;
    }
    globfree(&g);
  }
  static const char *const cands[] = {
    "/Applications/Xcode-27.1.0.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/metal",
    "/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/metal",
  };
  for (size_t i = 0; i < sizeof cands / sizeof *cands; i++) {
    if (access(cands[i], X_OK) == 0) {
      snprintf(out, 1024, "%s", cands[i]);
      return 1;
    }
  }
  return 0;
}

static int compile_direct_metal_out(const char *metal_cli, const char *in_path, const char *out_path, const char *err_path) {
  char *argv[] = {
    (char *)metal_cli, "-x", "metal", "-std=metal4.0", "-O2", "-w",
    "-fmetal-math-mode=relaxed", "-", "-o", (char *)out_path, NULL
  };
  posix_spawn_file_actions_t fa;
  posix_spawnattr_t attr;
  int fa_ok = (posix_spawn_file_actions_init(&fa) == 0);
  int at_ok = (posix_spawnattr_init(&attr) == 0);
  int setup_ok = fa_ok && at_ok &&
                 posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) == 0 &&
                 posix_spawn_file_actions_addopen(&fa, 0, in_path, O_RDONLY, 0) == 0 &&
                 posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0) == 0 &&
                 posix_spawn_file_actions_addopen(&fa, 2, err_path, O_WRONLY | O_CREAT | O_TRUNC, 0600) == 0;
  pid_t pid = 0;
  int sp = setup_ok ? posix_spawn(&pid, metal_cli, &fa, &attr, argv, environ) : -1;
  if (fa_ok) posix_spawn_file_actions_destroy(&fa);
  if (at_ok) posix_spawnattr_destroy(&attr);
  if (sp != 0) return 0;
  int st = -1;
  while (waitpid(pid, &st, 0) < 0) {
    if (errno != EINTR) return 0;
  }
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// Exhaustive live-emitted MSL g_winbase() 32-bit VA translation & write-safety parity test
static int extract_msl_span(const char *msl, const char *start_tok, const char *end_tok,
                            const char **out_beg, size_t *out_len) {
  const char *p = strstr(msl, start_tok);
  if (!p) return 0;
  const char *q = strstr(p, end_tok);
  if (!q) return 0;
  *out_beg = p;
  *out_len = (size_t)(q - p);
  return 1;
}

static int run_l3a1_winbase_harness(const char *work_dir, const char *tag, const char *msl,
                                    int define_code, int mutate_wlimit_bug, char err_out[256]) {
  if (err_out) err_out[0] = '\0';
  const char *env_p = NULL, *host_p = NULL, *wb_p = NULL, *w_p = NULL;
  size_t env_n = 0, host_n = 0, wb_n = 0, w_n = 0;
  if (!extract_msl_span(msl, "struct gpuEnv {", "\n", &env_p, &env_n) ||
      !extract_msl_span(msl, "inline ulong g_host_hi(", "struct Buf {", &host_p, &host_n) ||
      !extract_msl_span(msl, "struct WinBase {", "inline uint g_word_coh_wb(", &wb_p, &wb_n) ||
      !extract_msl_span(msl, "inline ulong g_host_w(", "inline void g_storew(", &w_p, &w_n)) {
    if (err_out) snprintf(err_out, 256, "failed extracting live g_winbase/g_host/g_host_w slices from emitted MSL");
    return -1;
  }

  // Optionally inject a deliberate 32-bit write-redirect bug (for --neg non-circular verification).
  char *wb_mut = NULL;
  const char *wb_use = wb_p;
  size_t wb_use_n = wb_n;
  if (mutate_wlimit_bug) {
    const char *needle = "wb.limit = rem > 64ul ? uint(rem - 64ul) : 0u;";
    const char *hit = NULL;
    for (size_t i = 0; i + strlen(needle) <= wb_n; i++) {
      if (memcmp(wb_p + i, needle, strlen(needle)) == 0) { hit = wb_p + i; break; }
    }
    if (!hit) {
      if (err_out) snprintf(err_out, 256, "mutate_wlimit_bug: needle not found in live g_winbase");
      return -1;
    }
    const char *ins = " wb.wlimit = wb.limit;";
    size_t nl = strlen(needle), il = strlen(ins);
    wb_mut = malloc(wb_n + il + 1);
    if (!wb_mut) return -1;
    size_t pre = (size_t)(hit - wb_p) + nl;
    memcpy(wb_mut, wb_p, pre);
    memcpy(wb_mut + pre, ins, il);
    memcpy(wb_mut + pre + il, wb_p + pre, wb_n - pre);
    wb_use = wb_mut;
    wb_use_n = wb_n + il;
  }

  char cpp_path[1024], bin_path[1024], log_path[1024];
  snprintf(cpp_path, sizeof cpp_path, "%s/l3a1_%s.cpp", work_dir, tag);
  snprintf(bin_path, sizeof bin_path, "%s/l3a1_%s", work_dir, tag);
  snprintf(log_path, sizeof log_path, "%s/l3a1_%s.log", work_dir, tag);

  FILE *fp = fopen(cpp_path, "wb");
  if (!fp) { free(wb_mut); return -1; }
  fprintf(fp,
    "#include <cstdint>\n#include <cstdio>\n#include <cstdlib>\n"
    "using ulong = uint64_t;\nusing uint = uint32_t;\n"
    "#define constant const\n#define device\n#define thread\n#define coherent(x)\n"
    "#define G_UNIF64(x) (x)\n"
    "%s\n",
    define_code ? "#define CODE 4u\nstatic const uint code_[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};" : "");
  fwrite(env_p, 1, env_n, fp); fprintf(fp, "\n");
  fwrite(host_p, 1, host_n, fp); fprintf(fp, "\n");
  fwrite(wb_use, 1, wb_use_n, fp); fprintf(fp, "\n");
  fwrite(w_p, 1, w_n, fp); fprintf(fp, "\n");
  free(wb_mut);

  static const char driver[] =
    "int main() {\n"
    "  static ulong win_indep[1024], win_contig[1024];\n"
    "  for (ulong b = 0; b < 1024; b++) {\n"
    "    win_indep[b] = (0x100000000000ull + b * 0x100000000ull) - (b << 30);\n"
    "    if (b >= 512 && b < 1020) {\n"
    "      ulong slot = (b - 512) / 28;\n"
    "      ulong sbase = (512 + slot * 28) << 30;\n"
    "      win_contig[b] = (0x200000000000ull + slot * 0x1000000000ull) - sbase;\n"
    "    } else {\n"
    "      win_contig[b] = (0x300000000000ull + b * 0x100000000ull) - (b << 30);\n"
    "    }\n"
    "  }\n"
    "  struct EnvCfg { uint hi0, hi1, pad1; };\n"
    "  const EnvCfg cfgs[] = {\n"
    "    {0x82u, 0x84u, 0x00100000u}, // normal distinct view/sampler heaps\n"
    "    {0x82u, 0x82u, 0x00100000u}, // identical hi0 == hi1\n"
    "    {0x82u, 0x00u, 0x00100000u}, // hi1 == 0\n"
    "    {0x00u, 0x84u, 0x00100000u}, // hi0 == 0, hi1 != 0\n"
    "    {0x00u, 0x00u, 0x00100000u}, // both hi == 0\n"
    "    {0x82u, 0x84u, 0x00000000u}, // pad1 == 0 (no sampler window)\n"
    "    {0x82u, 0x84u, 0x00000100u}, // pad1 < 0x1000\n"
    "    {0x82u, 0x84u, 0x00100002u}, // unaligned pad1 (must disable fast path)\n"
    "    {0x82u, 0x84u, 0xffff8000u}, // sampler window clamped at 4 GiB wrap\n"
    "    {0x80u, 0xfeu, 0x3fff0000u}, // sampler window abutting 1 GiB band boundary\n"
    "    {0x7fu, 0x84u, 0x00100000u}, // hi0 below MEM_LO (out of aperture)\n"
    "    {0xffu, 0x84u, 0x00100000u}, // hi0 at MEM_HI (out of aperture)\n"
    "    {0x82u, 0x100u, 0x00100000u}, // hi1 >= 0x100 (invalid high bits)\n"
    "    {0x40000080u, 0x84u, 0x00100000u}, // hi0 high-bit shift wrap\n"
    "  };\n"
    "  const ulong offs[] = {\n"
    "    0ul, 1ul, 3ul, 4ul, 12ul, 16ul, 48ul, 60ul, 63ul, 64ul, 65ul, 128ul,\n"
    "    0x1000ul, 0xfff0ul, 0x10000ul, 0x3fffff00ul, 0x7fffff00ul,\n"
    "    (ulong)(int64_t)-4, (ulong)(int64_t)-16, (ulong)(int64_t)-64\n"
    "  };\n"
    "  const ulong amasks[] = {~0ul, ~1ul, ~3ul};\n"
    "  uint64_t checked = 0, fast32_view = 0, fast32_samp = 0, fast40 = 0, code_hits = 0;\n"
    "  for (int li = 0; li < 2; li++) {\n"
    "    const ulong *win = (li == 0) ? win_indep : win_contig;\n"
    "    for (const auto &cfg : cfgs) {\n"
    "      gpuEnv env = {};\n"
    "      env.window = (ulong)(uintptr_t)win;\n"
    "      env.addr_hi[0] = cfg.hi0; env.addr_hi[1] = cfg.hi1; env.pad1 = cfg.pad1;\n"
    "      ulong p = (ulong)cfg.pad1;\n"
    "      ulong bases[] = {\n"
    "        0ul, 0x100ul, 0xffcul, 0xffful, 0x1000ul, 0x1001ul, 0x1004ul, 0x2000ul,\n"
    "        (p >= 128ul ? p - 128ul : 0x1000ul), (p >= 65ul ? p - 65ul : 0x1000ul),\n"
    "        (p >= 64ul ? p - 64ul : 0x1000ul), (p >= 16ul ? p - 16ul : 0x1000ul),\n"
    "        (p >= 4ul ? p - 4ul : 0x1000ul), (p >= 1ul ? p - 1ul : 0x1000ul),\n"
    "        p, p + 1ul, p + 4ul, p + 0x1000ul, p + 0xffb0ul, p + 0xffc0ul,\n"
    "        p + 0xfff0ul, p + 0xfffcul, p + 0x10000ul, p + 0x10004ul,\n"
    "        0x3fffff00ul, 0x3fffffb0ul, 0x3fffffc0ul, 0x3ffffffcul, 0x40000000ul,\n"
    "        0xffffffb0ul, 0xffffffc0ul, 0xfffffff0ul, 0x100000000ul,\n"
    "        0x7fffffff00ul, 0x8000000000ul, 0x8200010000ul,\n"
    "        0xfeffffffb0ul, 0xfeffffffc0ul, 0xff00000000ul,\n"
    "        0xc50000000004ul, 0xc50000002000ul, 0xc58200010000ul, 0xc40000002000ul,\n"
    "        0x123400002000ul, 0x12348200010000ul\n"
    "      };\n"
    "      for (ulong base : bases) {\n"
    "        WinBase wb = g_winbase(base, env);\n"
    "        ulong m = base & 0xfffffffffful;\n"
    "#ifdef CODE\n"
    "        if ((base >> 40 & 0xfful) == 0xc5ul) {\n"
    "          if (wb.limit != 0u || wb.wlimit != 0u) {\n"
    "            fprintf(stderr, \"FAIL CODE tag 0xc5 allowed fast path base=0x%llx lim=%u wlim=%u\\n\", (unsigned long long)base, wb.limit, wb.wlimit);\n"
    "            return 1;\n"
    "          }\n"
    "          if (base == 0xc50000000004ul) {\n"
    "            uint cw = g_word_wb(wb, 0ul, env);\n"
    "            if (cw != 0x22222222u) {\n"
    "              fprintf(stderr, \"FAIL CODE tag 0xc5 g_word_wb fallback got=0x%x want=0x22222222\\n\", cw);\n"
    "              return 1;\n"
    "            }\n"
    "          }\n"
    "          code_hits++;\n"
    "          checked++;\n"
    "          continue;\n"
    "        }\n"
    "#endif\n"
    "        if (m < 0x100000000ul) {\n"
    "          if (wb.wlimit != 0u) {\n"
    "            fprintf(stderr, \"FAIL 32-bit write-redirect wlimit=%u for base=0x%llx hi=[0x%x,0x%x] pad1=0x%x\\n\",\n"
    "                    wb.wlimit, (unsigned long long)base, cfg.hi0, cfg.hi1, cfg.pad1);\n"
    "            return 1;\n"
    "          }\n"
    "        }\n"
    "        if (li == 0 && cfg.hi0 == 0x82u && cfg.hi1 == 0x84u && cfg.pad1 == 0x00100000u) {\n"
    "          if (base == 0x2000ul && wb.limit > 0u) fast32_view++;\n"
    "          if (base == 0x00100000ul && wb.limit > 0u) fast32_samp++;\n"
    "          if (base == 0x8200010000ul && wb.limit > 0u && wb.wlimit == wb.limit) fast40++;\n"
    "        }\n"
    "        // Skip Case A >1GiB offset check under indep layout (mem.m 2GiB overlap holds on contig layout).\n"
    "        bool is40 = ((uint(m >> 30) - 512u) < 508u);\n"
    "        for (ulong off : offs) {\n"
    "          // Skip out-of-range hi >= 0x100 in g_host_32bit slow reference (g_host_32bit assumes valid hi < 0x100).\n"
    "          ulong tgt40 = (base + off) & 0xfffffffffful;\n"
    "          if (tgt40 < 0x100000000ul && (cfg.hi0 >= 0x100u || cfg.hi1 >= 0x100u)) {\n"
    "            if (wb.limit != 0u && ((base & 0xfffffffffful) < 0x100000000ul)) {\n"
    "              // Ensure invalid hi never produces a fast path when selected.\n"
    "              ulong slo = (ulong)cfg.pad1, shi = slo + 0x10000ul;\n"
    "              bool in_s = (cfg.hi1 != 0u && cfg.pad1 != 0u && m >= slo && m < shi);\n"
    "              uint sel_hi = in_s ? cfg.hi1 : cfg.hi0;\n"
    "              if (sel_hi >= 0x100u) { fprintf(stderr, \"FAIL invalid hi=0x%x took fast path\\n\", sel_hi); return 1; }\n"
    "            }\n"
    "            continue;\n"
    "          }\n"
    "          if (li == 0 && is40 && off >= 0x10000000ul) continue;\n"
    "          for (ulong am : amasks) {\n"
    "            ulong got_r = g_host_wb(wb, off, am, env);\n"
    "            ulong ref_r = g_host((base + off) & am, env);\n"
    "            if (got_r != ref_r) {\n"
    "              fprintf(stderr, \"FAIL read parity li=%d hi=[0x%x,0x%x] pad1=0x%x base=0x%llx off=0x%llx am=0x%llx got=0x%llx ref=0x%llx lim=%u\\n\",\n"
    "                      li, cfg.hi0, cfg.hi1, cfg.pad1, (unsigned long long)base, (unsigned long long)off,\n"
    "                      (unsigned long long)am, (unsigned long long)got_r, (unsigned long long)ref_r, wb.limit);\n"
    "              return 1;\n"
    "            }\n"
    "            ulong got_w = g_host_w_wb(wb, off, am, env);\n"
    "            ulong ref_w = g_host_w((base + off) & am, env);\n"
    "            if (got_w != ref_w) {\n"
    "              fprintf(stderr, \"FAIL write parity li=%d hi=[0x%x,0x%x] pad1=0x%x base=0x%llx off=0x%llx got=0x%llx ref=0x%llx wlim=%u\\n\",\n"
    "                      li, cfg.hi0, cfg.hi1, cfg.pad1, (unsigned long long)base, (unsigned long long)off,\n"
    "                      (unsigned long long)got_w, (unsigned long long)ref_w, wb.wlimit);\n"
    "              return 1;\n"
    "            }\n"
    "            checked += 2;\n"
    "          }\n"
    "          // Multi-dword (64-byte) fast-path boundary safety check (covers sload4 / vload4 / sload16).\n"
    "          if (off < (ulong)wb.limit) {\n"
    "            ulong fast_a = (wb.host + off) & ~3ul;\n"
    "            ulong guest_a = (base + off) & ~3ul;\n"
    "            for (ulong k = 0; k < 16; k++) {\n"
    "              ulong got_k = fast_a + 4ul * k;\n"
    "              ulong ref_k = g_host(guest_a + 4ul * k, env);\n"
    "              if (got_k != ref_k) {\n"
    "                fprintf(stderr, \"FAIL multi-dword[%llu] parity li=%d hi=[0x%x,0x%x] pad1=0x%x base=0x%llx off=0x%llx got=0x%llx ref=0x%llx lim=%u\\n\",\n"
    "                        (unsigned long long)k, li, cfg.hi0, cfg.hi1, cfg.pad1, (unsigned long long)base, (unsigned long long)off,\n"
    "                        (unsigned long long)got_k, (unsigned long long)ref_k, wb.limit);\n"
    "                return 1;\n"
    "              }\n"
    "              checked++;\n"
    "            }\n"
    "          }\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if (!fast32_view || !fast32_samp || !fast40) {\n"
    "    fprintf(stderr, \"FAIL fast-path coverage missing view=%llu samp=%llu p40=%llu\\n\",\n"
    "            (unsigned long long)fast32_view, (unsigned long long)fast32_samp, (unsigned long long)fast40);\n"
    "    return 1;\n"
    "  }\n"
    "#ifdef CODE\n"
    "  if (code_hits < 3) {\n"
    "    fprintf(stderr, \"FAIL CODE tag 0xc5 coverage missing code_hits=%llu\\n\", (unsigned long long)code_hits);\n"
    "    return 1;\n"
    "  }\n"
    "#else\n"
    "  (void)code_hits;\n"
    "#endif\n"
    "  printf(\"L3a1_WINBASE_PARITY_OK checked=%llu fast32_view=%llu fast32_samp=%llu fast40=%llu\\n\",\n"
    "         (unsigned long long)checked, (unsigned long long)fast32_view, (unsigned long long)fast32_samp, (unsigned long long)fast40);\n"
    "  return 0;\n"
    "}\n";
  fwrite(driver, 1, sizeof driver - 1, fp);
  if (fclose(fp) != 0) return -1;

  char *cc_argv[] = {"/usr/bin/clang++", "-std=c++17", "-O2", "-Wall", "-Wextra", cpp_path, "-o", bin_path, NULL};
  int crc = spawn_child_env_ex("/usr/bin/clang++", cc_argv, work_dir, NULL, 1, NULL, 0, NULL, log_path);
  if (crc != 0) {
    if (err_out) snprintf(err_out, 256, "clang++ compile failed (rc=%d, log=%s)", crc, log_path);
    return -1;
  }
  char *run_argv[] = {bin_path, NULL};
  int rrc = spawn_child_env_ex(bin_path, run_argv, work_dir, NULL, 1, NULL, 0, NULL, log_path);
  if (rrc != 0 && err_out) {
    uint8_t *eb = NULL; size_t el = 0;
    if (load_regular_file(log_path, &eb, &el) && eb && el > 0) {
      size_t cp = el < 240 ? el : 240;
      memcpy(err_out, eb, cp);
      err_out[cp] = '\0';
      for (size_t i = 0; i < cp; i++) if (err_out[i] == '\n') err_out[i] = ' ';
    } else {
      snprintf(err_out, 256, "parity harness exited rc=%d", rrc);
    }
    free(eb);
  }
  return rrc;
}

static void test_l3a1_winbase(const char *work_dir) {
  // Build a synthetic RDNA2 compute shader with:
  //   - s_mov_b32 s1, 0 (32-bit descriptor-table base in s[0:1])
  //   - two s_load_dwordx4 from s[0:1] (forces hoisted g_winbase_u)
  //   - global_store_dword using s[0:1] (forces stores_memory=1 + g_host_w_wb)
  //   - s_getpc_b64 variant (exercises #ifdef CODE)
  for (int with_code = 0; with_code <= 1; with_code++) {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    if (with_code) c[n++] = rdna_sop1(31, 12, 0);  // s_getpc_b64 s[12:13]
    rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);       // s_load_dwordx4 s[4:7], s[0:1], 0x0
    rdna_smem(c, &n, 2, 8, 0, 125, 64, 0, 0);      // s_load_dwordx4 s[8:11], s[0:1], 0x40
    c[n++] = rdna_sop2(0, 4, 8, 4);                // s_add_u32 s4, s4, s8
    if (with_code) c[n++] = rdna_sop2(0, 4, 12, 4);
    c[n++] = rdna_vop2(37, 2, 0, 4);               // v_add_nc_u32 v2, s4, v0
    c[n++] = rdna_vop2(26, 1, 0, 128 + 2);         // v_lshlrev_b32 v1, 2, v0
    rdna_global_store_dword(c, &n, 1, 2, 0);       // global_store_dword v1, v2, s[0:1]
    c[n++] = rdna_sopp(1, 0);                      // s_endpgm

    ShaderBlob sb = {0};
    CHECK(build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n,
                          with_code ? "l3a1_winbase_code" : "l3a1_winbase_nocode", &sb),
          "build l3a1 synthetic shader (with_code=%d)", with_code);
    if (!sb.bytes) continue;

    gpuProgram gp = {0}; char why[160] = "";
    CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK,
          "gpuOpen l3a1 shader (with_code=%d): %s", with_code, why);
    gpuOptions gopt = {0};
    gopt.env_resolved = 1;
    gopt.fast_math = 1;
    char *msl = NULL; size_t msl_len = 0; gpuReflect ref = {0};
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &msl_len, &ref, why) == GPU_OK && msl != NULL,
          "gpuTranslateOpts l3a1 shader (with_code=%d): %s", with_code, why);
    if (msl) {
      CHECK(ref.stores_memory == 1u, "l3a1 shader sets stores_memory=1 (with_code=%d)", with_code);
      CHECK(strstr(msl, "struct WinBase { ulong base, host; uint limit, wlimit; };") != NULL,
            "l3a1 MSL declares WinBase with wlimit (with_code=%d)", with_code);
      CHECK(strstr(msl, "off < ulong(wb.wlimit)") != NULL,
            "l3a1 MSL guards write paths with wb.wlimit (with_code=%d)", with_code);
      CHECK(strstr(msl, "g_winbase_u(") != NULL || strstr(msl, "g_winbase(") != NULL,
            "l3a1 MSL hoists g_winbase for 32-bit descriptor loads (with_code=%d)", with_code);
      char err_msg[256] = "";
      int hrc = run_l3a1_winbase_harness(work_dir, with_code ? "code" : "nocode", msl, with_code, 0, err_msg);
      if (hrc < 0) INTERNAL_ERR("l3a1 parity harness setup failed (with_code=%d): %s", with_code, err_msg);
      else CHECK(hrc == 0, "l3a1 live MSL g_winbase parity failed (with_code=%d): %s", with_code, err_msg);
      free(msl);
    }
    // Verify Apple's real metal CLI compiles the emitted MSL cleanly into a valid .metallib.
    gpuResult res = {0};
    CHECK(gpuCompile(&gp, &gopt, &res) == GPU_OK && res.lib && res.bytes > 88,
          "gpuCompile l3a1 shader (with_code=%d): %s", with_code, res.why);
    gpuFree(&res);
    gpuClose(&gp);
    free(sb.bytes);
  }
}

static void test_l3a2_noinline_cliff(void) {
  // Two compute shaders on both sides of the 1 MiB and 2 MiB limits for the length of the text: at about 1.1 MiB SLOAD_ATTR, BUF_ATTR, FMT_ATTR and
  // VIEW_ATTR all stay inline; at about 2.1 MiB BUF_ATTR and FMT_ATTR become noinline. Also: the outlined uint and int image loads for mip levels
  // other than 0 (G_LD1/2/3 -> N##_i in images.metal) compile.
  const unsigned sizes[2] = { 80000u, 160000u };
  for (int si = 0; si < 2; si++) {
    uint32_t reps = sizes[si];
    uint32_t cap = reps + 32u;
    uint32_t *c = calloc(cap, sizeof(uint32_t));
    CHECK(c != NULL, "alloc l3a2 synthetic shader (si=%d)", si);
    if (!c) continue;
    uint32_t n = 0;
    // 1x buffer_load_format_x (usesMemory=1, usesFormats=1) + 1x image_load 2D unrm (usesViews=1)
    c[n++] = (0x38u << 26); // buffer_load_format_x
    c[n++] = (128u << 24) | (0u << 16) | (2u << 8) | 0u;
    c[n++] = (0x3cu << 26) | (1u << 12) | (0xfu << 8) | (1u << 3); // image_load 2D unrm dmask=0xf
    c[n++] = (2u << 16) | (4u << 8) | 0u;
    // Repeat v_add_nc_u32 v2, v2, v4 (~14 B/inst -> 80k ~ 1.2 MiB, 160k ~ 2.3 MiB)
    for (uint32_t k = 0; k < reps; k++)
      c[n++] = rdna_vop2(37, 2, 2, 256 + 4);
    rdna_global_store_dword(c, &n, 0, 2, 0);
    c[n++] = rdna_sopp(1, 0); // s_endpgm

    ShaderBlob sb = {0};
    CHECK(build_rdna_dxbc(0x20306u, 1, 16u, 0u, 32u, 1u, 1u, c, n,
                          si == 0 ? "l3a2_1mib" : "l3a2_2mib", &sb),
          "build l3a2 synthetic shader (si=%d)", si);
    free(c);
    if (!sb.bytes) continue;

    gpuProgram gp = {0}; char why[160] = "";
    CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK, "gpuOpen l3a2 (si=%d): %s", si, why);
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    char *msl = NULL; size_t msl_len = 0; gpuReflect ref = {0};
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &msl_len, &ref, why) == GPU_OK && msl != NULL,
          "gpuTranslateOpts l3a2 (si=%d): %s", si, why);
    if (msl) {
      if (si == 0) {
        CHECK(msl_len > 1024u * 1024u && msl_len < 2048u * 1024u,
              "l3a2 1MiB synthetic MSL expected in (1MiB, 2MiB), got %zu", msl_len);
        CHECK(strstr(msl, "#define SLOAD_ATTR inline\n") != NULL, "l3a2 1MiB: SLOAD_ATTR must be inline");
        CHECK(strstr(msl, "#define BUF_ATTR inline\n") != NULL, "l3a2 1MiB: BUF_ATTR must be inline");
        CHECK(strstr(msl, "#define FMT_ATTR inline\n") != NULL, "l3a2 1MiB: FMT_ATTR must be inline");
        CHECK(strstr(msl, "#define VIEW_ATTR inline\n") != NULL, "l3a2 1MiB: VIEW_ATTR must be inline");
      } else {
        CHECK(msl_len > 2048u * 1024u,
              "l3a2 2MiB synthetic MSL expected > 2MiB, got %zu", msl_len);
        CHECK(strstr(msl, "#define SLOAD_ATTR inline\n") != NULL, "l3a2 2MiB: SLOAD_ATTR must stay inline");
        CHECK(strstr(msl, "#define VIEW_ATTR inline\n") != NULL, "l3a2 2MiB: VIEW_ATTR must stay inline");
        CHECK(strstr(msl, "#define BUF_ATTR inline\n") == NULL &&
              strstr(msl, "#define BUF_ATTR __attribute__((noinline, pure)) static\n") != NULL,
              "l3a2 2MiB: BUF_ATTR must outline noinline >= 2MiB");
        CHECK(strstr(msl, "#define FMT_ATTR __attribute__((noinline") != NULL,
              "l3a2 2MiB: FMT_ATTR must outline noinline >= 2MiB");
        CHECK(strstr(msl, "#define FMT_WATTR __attribute__((noinline)) static\n") != NULL,
              "l3a2 2MiB: FMT_WATTR must outline noinline >= 2MiB");
      }
      CHECK(strstr(msl, "IMG_LD_ATTR uint4 N##_i(") != NULL &&
            strstr(msl, "#define IMG_LD_ATTR __attribute__((noinline") != NULL,
            "l3a2: images.metal must outline cold k!=0 uint/int read helper N##_i (si=%d)", si);
      free(msl);
    }
    gpuClose(&gp);
    free(sb.bytes);
  }
  // Verify compact image_load shader compiles cleanly with Apple's metal CLI after G_LD1/2/3 cold outlining.
  uint32_t c2[16]; uint32_t n2 = 0;
  c2[n2++] = (0x3cu << 26) | (1u << 12) | (0xfu << 8) | (1u << 3);
  c2[n2++] = (2u << 16) | (4u << 8) | 0u;
  rdna_global_store_dword(c2, &n2, 0, 4, 0);
  c2[n2++] = rdna_sopp(1, 0);
  ShaderBlob sb2 = {0};
  if (build_rdna_dxbc(0x20306u, 1, 16u, 0u, 32u, 1u, 1u, c2, n2, "l3a2_img_vcls", &sb2)) {
    gpuProgram gp = {0}; char why[160] = "";
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    gpuResult res = {0};
    CHECK(gpuOpen(sb2.bytes, sb2.len, &gp, why) == GPU_OK &&
          gpuCompile(&gp, &gopt, &res) == GPU_OK && res.lib && res.bytes > 88,
          "l3a2 image_load cold-outlined vcls shader compiles cleanly: %s", res.why);
    gpuFree(&res);
    gpuClose(&gp);
    free(sb2.bytes);
  }
}

static int run_l3a3_desc32_harness(const char *work_dir, const char *tag, const char *msl, int mutate_boundary_bug, char err_out[256]) {
  if (err_out) err_out[0] = '\0';
  const char *env_p = NULL, *host_p = NULL, *ws_p = NULL, *d32_p = NULL;
  size_t env_n = 0, host_n = 0, ws_n = 0, d32_n = 0;
  if (!extract_msl_span(msl, "struct gpuEnv {", "\n", &env_p, &env_n) ||
      !extract_msl_span(msl, "inline ulong g_host_hi(", "struct Buf {", &host_p, &host_n) ||
      !extract_msl_span(msl, "__attribute__((noinline, pure)) static uint g_word_slow(", "inline uint g_word_wb(", &ws_p, &ws_n) ||
      !extract_msl_span(msl, "inline ulong g_host_desc32(", "SLOAD_ATTR uint2 g_sload2_d32u(", &d32_p, &d32_n)) {
    if (err_out) snprintf(err_out, 256, "failed extracting live g_host_desc32/g_sload1_d32u slice from emitted MSL");
    return -1;
  }
  char *d32_mut = NULL;
  const char *d32_use = d32_p;
  size_t d32_use_n = d32_n;
  if (mutate_boundary_bug) {
    const char *needle = "ulong(bytes) > end32 - a || ";
    const char *hit = NULL;
    for (size_t i = 0; i + strlen(needle) <= d32_n; i++) {
      if (memcmp(d32_p + i, needle, strlen(needle)) == 0) { hit = d32_p + i; break; }
    }
    if (!hit) {
      if (err_out) snprintf(err_out, 256, "mutate_boundary_bug: needle not found in live g_host_desc32");
      return -1;
    }
    size_t pre = (size_t)(hit - d32_p), nl = strlen(needle);
    d32_mut = malloc(d32_n - nl + 1);
    if (!d32_mut) return -1;
    memcpy(d32_mut, d32_p, pre);
    memcpy(d32_mut + pre, d32_p + pre + nl, d32_n - pre - nl);
    d32_use = d32_mut;
    d32_use_n = d32_n - nl;
  }
  char cpp_path[1024], bin_path[1024], log_path[1024];
  snprintf(cpp_path, sizeof cpp_path, "%s/l3a3_%s.cpp", work_dir, tag);
  snprintf(bin_path, sizeof bin_path, "%s/l3a3_%s", work_dir, tag);
  snprintf(log_path, sizeof log_path, "%s/l3a3_%s.log", work_dir, tag);
  FILE *fp = fopen(cpp_path, "wb");
  if (!fp) { free(d32_mut); return -1; }
  fprintf(fp,
    "#include <cstdint>\n#include <cstdio>\n"
    "using ulong = uint64_t;\nusing uint = uint32_t;\n"
    "#define constant const\n#define device\n#define thread\n#define coherent(x)\n"
    "#define G_UNIF64(x) (x)\n"
    "#define SLOAD_ATTR inline\n#define SLOAD_UPTR const uint *\n"
    "#define CODE 4u\n"
    "static const uint code_[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};\n");
  fwrite(env_p, 1, env_n, fp); fprintf(fp, "\n");
  fwrite(host_p, 1, host_n, fp); fprintf(fp, "\n");
  fwrite(ws_p, 1, ws_n, fp); fprintf(fp, "\n");
  fwrite(d32_use, 1, d32_use_n, fp); fprintf(fp, "\n");
  free(d32_mut);
  static const char drv[] =
    "int main() {\n"
    "  static ulong win[1024];\n"
    "  for (ulong b = 0; b < 1024; b++) win[b] = (0x100000000000ull + b * 0x100000000ull) - (b << 30);\n"
    "  struct Cfg { uint hi0, hi1, pad1; };\n"
    "  const Cfg cfgs[] = {\n"
    "    {0x82u, 0x84u, 0x00100000u}, {0x82u, 0x82u, 0x00100000u}, {0x82u, 0x00u, 0x00100000u},\n"
    "    {0x00u, 0x84u, 0x00100000u}, {0x00u, 0x00u, 0x00100000u}, {0x82u, 0x84u, 0x00000000u},\n"
    "    {0x82u, 0x84u, 0x00000100u}, {0x82u, 0x84u, 0x00100002u}, {0x82u, 0x84u, 0xffff8000u},\n"
    "    {0x80u, 0xfeu, 0x3fff0000u}, {0x7fu, 0x84u, 0x00100000u}, {0xffu, 0x84u, 0x00100000u},\n"
    "    {0x82u, 0x100u, 0x00100000u}, {0x40000080u, 0x84u, 0x00100000u}\n"
    "  };\n"
    "  uint64_t hits_v = 0, hits_s = 0, code_hits = 0, checks = 0;\n"
    "  for (const auto &c : cfgs) {\n"
    "    gpuEnv env = {}; env.window = (ulong)(uintptr_t)win;\n"
    "    env.addr_hi[0] = c.hi0; env.addr_hi[1] = c.hi1; env.pad1 = c.pad1;\n"
    "    ulong p = (ulong)c.pad1;\n"
    "    ulong addrs[] = {\n"
    "      0ul, 0xffcul, 0x1000ul, 0x2000ul,\n"
    "      (p >= 16ul ? p - 16ul : 0x1000ul), (p >= 12ul ? p - 12ul : 0x1000ul), (p >= 4ul ? p - 4ul : 0x1000ul),\n"
    "      p, p + 4ul, p + 0xfff0ul, p + 0xfff4ul, p + 0xfffcul, p + 0x10000ul,\n"
    "      0x3ffffff0ul, 0x3ffffff4ul, 0x3ffffffcul, 0x40000000ul,\n"
    "      0xfffffff0ul, 0xfffffff4ul, 0xfffffffcul, 0x100000000ul,\n"
    "      0x8200010000ul, 0xc50000000004ul, 0xc50000002000ul, 0xc58200010000ul, 0x100000002000ul\n"
    "    };\n"
    "    const uint bs[] = {4u, 8u, 16u};\n"
    "    for (ulong a : addrs) {\n"
    "      for (uint bytes : bs) {\n"
    "        ulong h = g_host_desc32(a, bytes, env);\n"
    "        checks++;\n"
    "        if ((a >> 40 & 0xfful) == 0xc5ul) {\n"
    "          if (h != 0ul) { fprintf(stderr, \"FAIL desc32 accepted CODE 0xc5 a=0x%llx\\n\", (unsigned long long)a); return 1; }\n"
    "          if (a == 0xc50000000004ul && bytes == 4u) {\n"
    "            uint cw = g_sload1_d32u(a, env);\n"
    "            if (cw != 0x22222222u) { fprintf(stderr, \"FAIL desc32 CODE 0xc5 fallback got=0x%x want=0x22222222\\n\", cw); return 1; }\n"
    "          }\n"
    "          code_hits++;\n"
    "          continue;\n"
    "        }\n"
    "        if (h == 0ul) continue;\n"
    "        if ((a >> 32) != 0ul || a < 0x1000ul) { fprintf(stderr, \"FAIL desc32 accepted non-32/low a=0x%llx\\n\", (unsigned long long)a); return 1; }\n"
    "        for (uint k = 0; k < bytes / 4u; k++) {\n"
    "          ulong ref = g_host(a + 4ul * k, env);\n"
    "          if (h + 4ul * k != ref) {\n"
    "            fprintf(stderr, \"FAIL desc32[%u] a=0x%llx bytes=%u hi=[0x%x,0x%x] pad1=0x%x got=0x%llx ref=0x%llx\\n\",\n"
    "                    k, (unsigned long long)a, bytes, c.hi0, c.hi1, c.pad1, (unsigned long long)(h + 4ul * k), (unsigned long long)ref);\n"
    "            return 1;\n"
    "          }\n"
    "        }\n"
    "        if (c.hi0 == 0x82u && c.hi1 == 0x84u && c.pad1 == 0x00100000u && bytes == 16u) {\n"
    "          if (a == 0x2000ul) hits_v++;\n"
    "          if (a == 0x00100000ul) hits_s++;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  if (!hits_v || !hits_s || code_hits < 3 || checks < 500) { fprintf(stderr, \"FAIL desc32 coverage missing v=%llu s=%llu code=%llu n=%llu\\n\", (unsigned long long)hits_v, (unsigned long long)hits_s, (unsigned long long)code_hits, (unsigned long long)checks); return 1; }\n"
    "  return 0;\n"
    "}\n";
  fwrite(drv, 1, sizeof drv - 1, fp);
  if (fclose(fp) != 0) return -1;
  char *cc_argv[] = {"/usr/bin/clang++", "-std=c++17", "-O2", "-Wall", "-Wextra", cpp_path, "-o", bin_path, NULL};
  if (spawn_child_env_ex("/usr/bin/clang++", cc_argv, work_dir, NULL, 1, NULL, 0, NULL, log_path) != 0) {
    if (err_out) {
      uint8_t *eb = NULL; size_t el = 0;
      if (load_regular_file(log_path, &eb, &el) && eb && el > 0) {
        size_t cp = el < 240 ? el : 240; memcpy(err_out, eb, cp); err_out[cp] = '\0';
      } else snprintf(err_out, 256, "clang++ compile failed for l3a3_desc32");
      free(eb);
    }
    return -1;
  }
  char *run_argv[] = {bin_path, NULL};
  int rc = spawn_child_env_ex(bin_path, run_argv, work_dir, NULL, 1, NULL, 0, NULL, log_path);
  if (rc != 0 && err_out) {
    uint8_t *eb = NULL; size_t el = 0;
    if (load_regular_file(log_path, &eb, &el) && eb && el > 0) {
      size_t cp = el < 240 ? el : 240; memcpy(err_out, eb, cp); err_out[cp] = '\0';
    } else snprintf(err_out, 256, "l3a3_desc32 harness rc=%d", rc);
    free(eb);
  }
  return rc;
}

static void test_l3a3_const_smem(const char *work_dir) {
  // Case 1: a storing compute shader with hoisted and unhoisted 32-bit s_load_dwordx4 (s_hi == 0 on all paths), s_buffer_load_dwordx4,
  // buffer_store_dword and a full-width global_store_dword. SLOAD_UPTR must stay `const device uint *`, and no (const constant uint *) cast may
  // appear: the stores can alias what is loaded. The hoisted load uses g_sload4_hu, the unhoisted one g_sload4_d32u with g_host_desc32; both pass the
  // boundary checks and the CODE(0xc5) fallback, and the text compiles.
  {
    uint32_t c[40]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0 (hoisted base s[0:1])
    c[n++] = rdna_sop1(3, 3, 128);                 // s_mov_b32 s3, 0 (unhoisted base s[2:3])
    rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);       // s_load_dwordx4 s[4:7], s[0:1], 0x0 (hoisted)
    rdna_smem(c, &n, 2, 8, 0, 125, 16, 0, 0);      // s_load_dwordx4 s[8:11], s[0:1], 0x10 (hoisted)
    rdna_smem(c, &n, 2, 12, 2, 125, 0, 0, 0);      // s_load_dwordx4 s[12:15], s[2:3], 0x0 (unhoisted)
    rdna_smem(c, &n, 10, 16, 4, 125, 0, 0, 0);     // s_buffer_load_dwordx4 s[16:19], s[4:7], 0x0 (must stay device)
    c[n++] = rdna_sop2(0, 16, 12, 16);             // s_add_u32 s16, s16, s12
    c[n++] = rdna_vop2(37, 2, 0, 16);              // v_add_nc_u32 v2, s16, v0
    c[n++] = (0x38u << 26) | (28u << 18);          // buffer_store_dword v2, v0, s[8:11], 0
    c[n++] = (128u << 24) | (2u << 16) | (2u << 8) | 0u;
    rdna_global_store_dword(c, &n, 0, 2, 0);       // full-width 64-bit store that could alias env.addr_hi[0]|low32
    c[n++] = rdna_sopp(1, 0);

    ShaderBlob sb = {0};
    CHECK(build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3a3_pos", &sb), "build l3a3_pos");
    if (sb.bytes) {
      gpuProgram gp = {0}; char why[160] = "";
      gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
      char *msl = NULL; size_t msl_len = 0; gpuReflect ref = {0};
      CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK &&
            gpuTranslateOpts(&gp, &gopt, &msl, &msl_len, &ref, why) == GPU_OK && msl != NULL,
            "translate l3a3_pos: %s", why);
      if (msl) {
        CHECK(ref.stores_memory == 1u, "l3a3_pos stores_memory=1");
        CHECK(strstr(msl, "#define SLOAD_UPTR const device uint *\n") != NULL,
              "l3a3_pos: SLOAD_UPTR must remain const device uint * on storing CS");
        CHECK(strstr(msl, "(const constant uint *)") == NULL,
              "l3a3_pos: storing CS must NEVER cast SMEM loads to const constant uint * (K2 full-width alias safety)");
        CHECK(strstr(msl, "g_sload4_hu(") != NULL, "l3a3_pos: hoisted 32-bit desc load must emit g_sload4_hu");
        CHECK(strstr(msl, "g_sload4_d32u(") != NULL, "l3a3_pos: unhoisted 32-bit desc load must emit g_sload4_d32u");
        CHECK(strstr(msl, "g_sbuf4_u(") != NULL || strstr(msl, "g_sbuf4_hu(") != NULL,
              "l3a3_pos: s_buffer_load must stay on device-backed g_sbuf4_u/_hu");
        char herr[256] = "";
        int hrc = run_l3a3_desc32_harness(work_dir, "desc32", msl, 0, herr);
        if (hrc < 0) INTERNAL_ERR("l3a3_desc32 harness setup failed: %s", herr);
        else CHECK(hrc == 0, "l3a3_desc32 live MSL parity failed: %s", herr);
        free(msl);
      }
      gpuResult res = {0};
      CHECK(gpuCompile(&gp, &gopt, &res) == GPU_OK && res.lib && res.bytes > 88,
            "gpuCompile l3a3_pos: %s", res.why);
      gpuFree(&res);
      gpuClose(&gp);
      free(sb.bytes);
    }
  }

  // Case 1b: a shader that stores nothing gets g_host_desc32 (g_sload4_d32u) and SLOAD_UPTR in the constant address space.
  {
    uint32_t c[20]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 3, 128);                 // s_mov_b32 s3, 0 (unhoisted base s[2:3])
    rdna_smem(c, &n, 2, 4, 2, 125, 0, 0, 0);       // s_load_dwordx4 s[4:7], s[2:3], 0x0
    c[n++] = rdna_vop2(37, 2, 0, 4);
    c[n++] = rdna_sopp(1, 0);
    ShaderBlob sb = {0};
    if (build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3a3_ro_pos", &sb)) {
      gpuProgram gp = {0}; char why[160] = ""; gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
      char *msl = NULL; size_t ml = 0; gpuReflect ref = {0};
      CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK &&
            gpuTranslateOpts(&gp, &gopt, &msl, &ml, &ref, why) == GPU_OK && msl != NULL,
            "translate l3a3_ro_pos: %s", why);
      if (msl) {
        CHECK(ref.stores_memory == 0u, "l3a3_ro_pos stores_memory=0");
        CHECK(strstr(msl, "#define SLOAD_UPTR const constant uint *\n") != NULL,
              "l3a3_ro_pos: read-only CS keeps SLOAD_UPTR const constant uint *");
        CHECK(strstr(msl, "g_sload4_d32u(") != NULL, "l3a3_ro_pos: unhoisted 32-bit desc load emits g_sload4_d32u");
        free(msl);
      }
      gpuResult res = {0};
      CHECK(gpuCompile(&gp, &gopt, &res) == GPU_OK && res.lib && res.bytes > 88,
            "gpuCompile l3a3_ro_pos: %s", res.why);
      gpuFree(&res);
      gpuClose(&gp); free(sb.bytes);
    }
  }

  // Case 2: 64-bit s_load_dwordx4 (user SGPR hi + s_addc_u32 carry hi) must not emit _d32u.
  {
    uint32_t c[24]; uint32_t n = 0;
    c[n++] = rdna_sop2(4, 3, 128, 128);            // s_addc_u32 s3, 0, 0 (carry can make s3 == 1)
    rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);       // s_load_dwordx4 s[4:7], s[0:1], 0 (user hi)
    rdna_smem(c, &n, 2, 8, 2, 125, 0, 0, 0);       // s_load_dwordx4 s[8:11], s[2:3], 0 (addc hi)
    c[n++] = rdna_sop2(0, 4, 8, 4);
    c[n++] = rdna_vop2(37, 2, 0, 4);
    rdna_global_store_dword(c, &n, 0, 2, 0);
    c[n++] = rdna_sopp(1, 0);
    ShaderBlob sb = {0};
    if (build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3a3_neg_64bit", &sb)) {
      gpuProgram gp = {0}; char why[160] = ""; gpuOptions gopt = {0}; gopt.env_resolved = 1;
      char *msl = NULL; size_t ml = 0; gpuReflect ref = {0};
      CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK &&
            gpuTranslateOpts(&gp, &gopt, &msl, &ml, &ref, why) == GPU_OK && msl != NULL,
            "translate l3a3_neg_64bit: %s", why);
      if (msl) {
        CHECK(strstr(msl, "g_sload4_d32u(") == NULL,
              "l3a3_neg_64bit: 64-bit/addc s_load MUST NOT emit _d32u");
        free(msl);
      }
      gpuClose(&gp); free(sb.bytes);
    }
  }

  // Case 2b: s105 and the pair that straddles VCC. mode 0: s_mov_b32 s105, 0 alone, then s_load_dwordx4 s[4:7], s[104:105], 0 must emit
  // g_sload4_d32u. mode 1: an s_mov_b64 s[105:106], s[0:1] after it overwrites s105, so the load must not.
  for (int mode = 0; mode < 2; mode++) {
    uint32_t c[24]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 105, 128);               // s_mov_b32 s105, 0 (sets z[105] = 1)
    if (mode == 1) c[n++] = rdna_sop1(4, 105, 0);  // s_mov_b64 s[105:106], s[0:1] (straddles R_VCC=106)
    rdna_smem(c, &n, 2, 4, 104, 125, 0, 0, 0);     // s_load_dwordx4 s[4:7], s[104:105], 0
    c[n++] = rdna_vop2(37, 2, 0, 4);
    rdna_global_store_dword(c, &n, 0, 2, 0);
    c[n++] = rdna_sopp(1, 0);
    ShaderBlob sb = {0};
    if (build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n,
                        mode == 0 ? "l3a3_pos_s105_ctrl" : "l3a3_neg_s105_mov64", &sb)) {
      gpuProgram gp = {0}; char why[160] = ""; gpuOptions gopt = {0}; gopt.env_resolved = 1;
      char *msl = NULL; size_t ml = 0; gpuReflect ref = {0};
      CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK, "open l3a3_s105 (mode=%d): %s", mode, why);
      gp.sgprs = 106;
      CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &ml, &ref, why) == GPU_OK && msl != NULL,
            "translate l3a3_s105 (mode=%d): %s", mode, why);
      if (msl) {
        if (mode == 0) {
          CHECK(strstr(msl, "g_sload4_d32u(") != NULL,
                "l3a3_pos_s105_ctrl: unkilled s105==0 MUST emit g_sload4_d32u");
        } else {
          CHECK(strstr(msl, "g_sload4_d32u(") == NULL,
                "l3a3_neg_s105_mov64: 64-bit straddle write to s[105:106] MUST kill s105 (no _d32u)");
        }
        free(msl);
      }
      gpuClose(&gp); free(sb.bytes);
    }
  }

  // Case 3 (Negative): CFG diamond where only ONE branch sets s1 = 0 (other leaves user s1 unknown).
  {
    uint32_t c[24]; uint32_t n = 0;
    c[n++] = rdna_sopc(6, 128, 2);                 // s_cmp_eq_u32 s2, 0
    c[n++] = rdna_sopp(5, 1);                      // s_cbranch_scc1 +1 (skip s_mov_b32 s1, 0)
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0 (only on fallthrough)
    rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);       // the paths meet: s1 is unknown, so no _d32u
    c[n++] = rdna_vop2(37, 2, 0, 4);
    rdna_global_store_dword(c, &n, 0, 2, 0);
    c[n++] = rdna_sopp(1, 0);
    ShaderBlob sb = {0};
    if (build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3a3_neg_cfg", &sb)) {
      gpuProgram gp = {0}; char why[160] = ""; gpuOptions gopt = {0}; gopt.env_resolved = 1;
      char *msl = NULL; size_t ml = 0; gpuReflect ref = {0};
      CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK &&
            gpuTranslateOpts(&gp, &gopt, &msl, &ml, &ref, why) == GPU_OK && msl != NULL,
            "translate l3a3_neg_cfg: %s", why);
      if (msl) {
        CHECK(strstr(msl, "g_sload4_d32u(") == NULL,
              "l3a3_neg_cfg: partial-path s_hi==0 MUST join to UNKNOWN (no _d32u)");
        free(msl);
      }
      gpuClose(&gp); free(sb.bytes);
    }
  }

  // Case 4: a coherent (glc/dlc) s_load_dwordx4, and a shader with s_dcache_inv, must stay coherent device loads.
  for (int kind = 0; kind < 2; kind++) {
    uint32_t c[24]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    if (kind == 1) {
      c[n++] = (0x3du << 26) | (32u << 18);        // s_dcache_inv
      c[n++] = 0u;
    }
    rdna_smem(c, &n, 2, 4, 0, 125, 0, kind == 0 ? 1u : 0u, 0u); // glc=1 when kind==0
    c[n++] = rdna_vop2(37, 2, 0, 4);
    rdna_global_store_dword(c, &n, 0, 2, 0);
    c[n++] = rdna_sopp(1, 0);
    ShaderBlob sb = {0};
    if (build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n,
                        kind == 0 ? "l3a3_neg_glc" : "l3a3_neg_dcache_inv", &sb)) {
      gpuProgram gp = {0}; char why[160] = ""; gpuOptions gopt = {0}; gopt.env_resolved = 1;
      char *msl = NULL; size_t ml = 0; gpuReflect ref = {0};
      CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK &&
            gpuTranslateOpts(&gp, &gopt, &msl, &ml, &ref, why) == GPU_OK && msl != NULL,
            "translate l3a3_neg_coh (kind=%d): %s", kind, why);
      if (msl) {
        CHECK(strstr(msl, "g_sload4_d32u(") == NULL,
              "l3a3_neg_coh (kind=%d): coherent SMEM/dcache_inv MUST NOT emit _d32u", kind);
        if (kind == 0) CHECK(strstr(msl, "g_sload4_coh(") != NULL, "l3a3_neg_glc: must emit g_sload4_coh");
        else CHECK(strstr(msl, "coherent(device)") != NULL, "l3a3_neg_dcache_inv: must emit coherent(device)");
        free(msl);
      }
      gpuClose(&gp); free(sb.bytes);
    }
  }
}

// Minimal typed SSA IR shadow builder, verifier & deterministic digest tests (0 MSL diff).
static void test_l3b0_ssa_ir(void) {
  // Build a realistic multi-block compute shader with a CFG diamond + loop + 32-bit SMEM + legacy mul
  // to exercise IR_PARAM, IR_PHI (diamond + back-edge loop), IR_F_DESC32, IR_F_MULLEG, and gpucIrHash.
  uint32_t c[32]; uint32_t n = 0;
  c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0 (desc32 hi = 0)
  c[n++] = rdna_sop1(3, 4, 128);                 // s_mov_b32 s4, 0 (loop counter)
  c[n++] = rdna_sopc(6, 128, 2);                 // s_cmp_eq_u32 s2, 0
  c[n++] = rdna_sopp(5, 2);                      // s_cbranch_scc1 +2 (skip next 2 dwords -> merge)
  c[n++] = rdna_sop2(0, 4, 4, 129);              // s_add_u32 s4, s4, 1 (diamond branch arm)
  c[n++] = rdna_sop2(0, 0, 0, 144);              // s_add_u32 s0, s0, 16
  // Merge + loop header (PC = 6):
  rdna_smem(c, &n, 2, 8, 0, 125, 0, 0, 0);       // s_load_dwordx4 s[8:11], s[0:1], 0 (DESC32)
  c[n++] = rdna_vop2(7, 2, 0, 8);                // v_mul_legacy_f32 v2, v0, s8 (IR_F_MULLEG)
  c[n++] = rdna_sop2(0, 4, 4, 129);              // s_add_u32 s4, s4, 1
  c[n++] = rdna_sopc(4, 4, 132);                 // s_cmp_lt_u32 s4, 4
  c[n++] = rdna_sopp(5, -6);                     // s_cbranch_scc1 -6 (back to s_load_dwordx4 at PC=6)
  rdna_global_store_dword(c, &n, 0, 2, 0);
  c[n++] = rdna_sopp(1, 0);                      // s_endpgm

  ShaderBlob sb = {0};
  if (build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3b0_ssa_diamond_loop", &sb)) {
    gpuProgram gp = {0}; char why[160] = ""; gpuOptions gopt = {0}; gopt.env_resolved = 1;
    CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK, "l3b0 open: %s", why);
    GpucIr ir1 = {0}, ir2 = {0};
    CHECK(gpuBuildIr(&gp, &gopt, &ir1, why) == GPU_OK, "l3b0 gpuBuildIr #1: %s", why);
    CHECK(gpuBuildIr(&gp, &gopt, &ir2, why) == GPU_OK, "l3b0 gpuBuildIr #2: %s", why);
    char verr[160] = "";
    CHECK(gpucIrVerify(&ir1, verr, sizeof verr) == 0, "l3b0 verify #1: %s", verr);
    CHECK(ir1.nrpo >= 3u && ir1.n_phi >= 1u,
          "l3b0 expected >=3 blocks & >=1 Phi (got nrpo=%u n_phi=%u)", ir1.nrpo, ir1.n_phi);
    CHECK(ir1.n_desc32 >= 1u, "l3b0 expected IR_F_DESC32 >= 1 (got %u)", ir1.n_desc32);
    CHECK(ir1.n_mulleg >= 1u, "l3b0 expected IR_F_MULLEG >= 1 (got %u)", ir1.n_mulleg);
    uint64_t h1 = gpucIrHash(&ir1), h2 = gpucIrHash(&ir2);
    CHECK(h1 == h2 && h1 != 0ull, "l3b0 deterministic IR hash mismatch (0x%llx vs 0x%llx)",
          (unsigned long long)h1, (unsigned long long)h2);
    gpucIrFree(&ir1);
    gpucIrFree(&ir2);
    gpuClose(&gp);
    free(sb.bytes);
  }
}

// Relooper dead-go & do/while(0) collapse verification (both single-arm skip + multi-level escape).
static void test_l3b2a_relooper_collapse(void) {
  // Case 1: Diamond + simple loop with zero multi-level escapes -> 0 `do {`, 0 `go =`, no `int go = 0;`.
  {
    uint32_t c[20]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 4, 128);                 // s4 = 0
    c[n++] = rdna_sopc(6, 128, 2);                 // s_cmp_eq_u32 s2, 0
    c[n++] = rdna_sopp(5, 1);                      // s_cbranch_scc1 +1 (skip 1 dword -> merge)
    c[n++] = rdna_sop2(0, 4, 4, 129);              // s4 += 1
    // Merge + simple loop (PC = 4):
    c[n++] = rdna_sop2(0, 4, 4, 129);              // s4 += 1
    c[n++] = rdna_sopc(4, 4, 132);                 // s_cmp_lt_u32 s4, 4
    c[n++] = rdna_sopp(5, -3);                     // s_cbranch_scc1 -3 (back to PC=4)
    c[n++] = rdna_vop1(1, 2, 4);                   // v_mov_b32 v2, s4
    rdna_global_store_dword(c, &n, 0, 2, 0);
    c[n++] = rdna_sopp(1, 0);                      // s_endpgm
    ShaderBlob sb = {0};
    if (build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3b2a_simple_diamond", &sb)) {
      gpuProgram gp = {0}; char why[160] = ""; gpuOptions gopt = {0}; gopt.env_resolved = 1;
      char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0};
      CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK, "l3b2a-1 open: %s", why);
      CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2a-1 translate: %s", why);
      const char *m0 = msl ? strstr(msl, "main0(") : NULL;
      CHECK(m0 != NULL, "l3b2a-1 main0 missing");
      if (m0) {
        CHECK(strstr(m0, "do {") == NULL, "l3b2a-1 expected 0 do{ on simple diamond");
        CHECK(strstr(m0, "go =") == NULL, "l3b2a-1 expected 0 go= on simple diamond");
        CHECK(strstr(m0, "int go") == NULL, "l3b2a-1 expected unused int go omitted");
      }
      free(msl); gpuClose(&gp); free(sb.bytes);
    }
  }
  // Case 2: Multi-level loop exit into outer merge -> must retain `int go = 0;` + `go = <id>; break;`.
  {
    uint32_t c[24]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 4, 128);                 // 0: s4 = 0
    c[n++] = rdna_sopc(6, 128, 2);                 // 1: cmp s2 == 0
    c[n++] = rdna_sopp(5, 7);                      // 2: if s2==0 jump to merge (PC=10)
    // Inner loop (PC=3..9):
    c[n++] = rdna_sop2(0, 4, 4, 129);              // 3: s4 += 1
    c[n++] = rdna_sopc(6, 4, 3);                   // 4: cmp s4 == s3
    c[n++] = rdna_sopp(5, 4);                      // 5: multi-level exit to outer merge (PC=10).
    c[n++] = rdna_sopc(4, 4, 132);                 // 6: cmp s4 < 4
    c[n++] = rdna_sopp(5, -5);                     // 7: back to PC=3
    c[n++] = rdna_sop2(0, 4, 4, 130);              // 8: s4 += 2 (falls to PC=10)
    c[n++] = rdna_sopp(2, 0);                      // 9: s_branch +0 -> PC=10
    // Outer merge (PC=10):
    c[n++] = rdna_vop1(1, 2, 4);                   // 10: v2 = s4
    rdna_global_store_dword(c, &n, 0, 2, 0);
    c[n++] = rdna_sopp(1, 0);                      // s_endpgm
    ShaderBlob sb = {0};
    if (build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3b2a_multilevel_escape", &sb)) {
      gpuProgram gp = {0}; char why[160] = ""; gpuOptions gopt = {0}; gopt.env_resolved = 1;
      char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0};
      CHECK(gpuOpen(sb.bytes, sb.len, &gp, why) == GPU_OK, "l3b2a-2 open: %s", why);
      CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2a-2 translate: %s", why);
      const char *m0 = msl ? strstr(msl, "main0(") : NULL;
      CHECK(m0 != NULL, "l3b2a-2 main0 missing");
      if (m0) {
        CHECK(strstr(m0, "int go = 0;") != NULL, "l3b2a-2 expected int go = 0; for multi-level loop exit");
        CHECK(strstr(m0, "go = ") != NULL, "l3b2a-2 expected go = <id> for multi-level loop exit");
        CHECK(strstr(m0, "if (go)") != NULL, "l3b2a-2 expected after(s) if (go) check");
      }
      free(msl); gpuClose(&gp); free(sb.bytes);
    }
  }
}

// Zero-broadcast proven-uniform loads + branchless g_host (no g_host_32bit / no G_UNIF simd_broadcast_first).
static void test_l3b2b_zero_broadcast_uniform(void) {
  // A pixel shader that only reads, with a load whose address is the same for the whole draw: SLOAD_UPTR = const constant uint *, no
  // simd_broadcast_first, no g_host_32bit.
  uint32_t c[20]; uint32_t n = 0;
  c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
  rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);       // s_load_dwordx4 s[4:7], s[0:1], 0 (draw-uniform)
  rdna_smem(c, &n, 2, 8, 0, 125, 0, 0, 16);      // s_load_dwordx4 s[8:11], s[0:1], 16 (hoisted WinBase)
  c[n++] = rdna_vop1(1, 0, 4);                   // v0 = s4
  c[n++] = rdna_vop1(1, 1, 5);                   // v1 = s5
  c[n++] = rdna_vop1(1, 2, 8);                   // v2 = s8
  c[n++] = rdna_vop1(1, 3, 9);                   // v3 = s9
  c[n++] = 0xf800000fu; c[n++] = 0x03020100u;    // exp mrt0 v0, v1, v2, v3 (compr=0)
  c[n++] = rdna_sopp(1, 0);                      // s_endpgm
  gpuProgram gp = {0};
  gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
  gp.export_format[0] = 9; // 32_ABGR
  gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 4;
  gp.ninit = 1;
  gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 1};
  gp.init = &ini;
  gpuOptions gopt = {0}; gopt.env_resolved = 1;
  char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
  CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2b ps translate: %s", why);
  if (msl) {
    const char *m0 = strstr(msl, "main0(");
    CHECK(m0 != NULL, "l3b2b ps main0 missing");
    CHECK(strstr(msl, "#define SLOAD_UPTR const constant uint *") != NULL, "l3b2b expected PS SLOAD_UPTR const constant uint *");
    CHECK(strstr(msl, "simd_broadcast_first") == NULL, "l3b2b expected ZERO simd_broadcast_first in PS");
    CHECK(strstr(msl, "g_host_32bit") == NULL, "l3b2b expected branchless g_host (ZERO g_host_32bit)");
    CHECK(m0 && strstr(m0, "g_winbase_u") != NULL && strstr(m0, "g_sload4_hu") != NULL, "l3b2b expected draw-uniform g_winbase_u + g_sload4_hu in main0");
    free(msl);
  }
  // A v_readfirstlane_b32 into an address SGPR must not count as the same for the whole draw.
  {
    uint32_t c2[24]; uint32_t n2 = 0;
    c2[n2++] = rdna_vop1(2, 0, 256);               // v_readfirstlane_b32 s0, v0 (wave-varying in PS)
    c2[n2++] = rdna_sop1(3, 1, 128);               // s_mov_b32 s1, 0
    rdna_smem(c2, &n2, 2, 4, 0, 125, 0, 0, 0);     // s_load_dwordx4 s[4:7], s[0:1], 0 (not draw-uniform)
    rdna_smem(c2, &n2, 2, 8, 0, 125, 0, 0, 16);    // s_load_dwordx4 s[8:11], s[0:1], 16
    c2[n2++] = rdna_vop1(1, 0, 4);                 // v0 = s4
    c2[n2++] = rdna_vop1(1, 1, 5);                 // v1 = s5
    c2[n2++] = rdna_vop1(1, 2, 8);                 // v2 = s8
    c2[n2++] = rdna_vop1(1, 3, 9);                 // v3 = s9
    c2[n2++] = 0xf800000fu; c2[n2++] = 0x03020100u; // exp mrt0 v0..v3
    c2[n2++] = rdna_sopp(1, 0);                    // s_endpgm
    gpuProgram gp2 = {0};
    gp2.stage = GPU_PIXEL; gp2.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp2.float_mode = 0xc0u;
    gp2.export_format[0] = 9;
    gp2.code = c2; gp2.words = n2; gp2.sgprs = 16; gp2.vgprs = 4;
    gpuInit ini2 = {.kind = GPU_IN_POS, .vgpr = 1, .reg = 0, .index = 0, .count = 4};
    gp2.ninit = 1; gp2.init = &ini2;
    char *msl2 = NULL; size_t mlen2 = 0; gpuReflect ref2 = {0};
    CHECK(gpuTranslateOpts(&gp2, &gopt, &msl2, &mlen2, &ref2, why) == GPU_OK, "l3b2b ps non-unif translate: %s", why);
    if (msl2) {
      const char *m2 = strstr(msl2, "main0(");
      CHECK(m2 != NULL, "l3b2b ps non-unif main0 missing");
      CHECK(m2 && strstr(m2, "g_winbase_u") == NULL && strstr(m2, "g_sload4_hu") == NULL,
            "l3b2b PS v_readfirstlane-derived SMEM MUST NOT use draw-uniform g_winbase_u/g_sload4_hu");
      free(msl2);
    }
  }
}

// Dominator-tree WinBase/BufDesc inheritance across blocks + sound clobber invalidation.
static void test_l3b2c_domtree_mem_cse(void) {
  // Case 1: block 0 loads s[4:7] itself, so the descriptor is not hoisted at function entry, and uses it; both arms of a diamond and the block behind
  // them must use the same dbd0_, with no g_sbuf4_u.
  for (int clobber_arm = 0; clobber_arm <= 1; clobber_arm++) {
    uint32_t c[64]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);       // s_load_dwordx4 s[4:7], s[0:1], 0  (defines s4..s7.)
    rdna_smem(c, &n, 10, 8, 4, 125, 0, 0, 0);      // s_buffer_load_dwordx4 s[8:11], s[4:7], 0  (creates dbd0_)
    c[n++] = rdna_sopc(0, 2, 128);                 // s_cmp_eq_i32 s2, 0
    uint32_t br_false = n++;                        // s_cbranch_scc0 else_blk
    // Then arm: optionally clobber s4, then load from s[4:7]
    if (clobber_arm) c[n++] = rdna_sop2(0, 4, 4, 144); // s_add_u32 s4, s4, 16 (clobbers s4)
    rdna_smem(c, &n, 10, 12, 4, 125, 0, 0, 16);    // s_buffer_load_dwordx4 s[12:15], s[4:7], 16
    uint32_t br_merge = n++;                        // s_branch merge_blk
    // Else arm: load from s[4:7]
    uint32_t else_pc = n;
    rdna_smem(c, &n, 10, 12, 4, 125, 0, 0, 32);    // s_buffer_load_dwordx4 s[12:15], s[4:7], 32
    // Merge block: load from s[4:7]
    uint32_t merge_pc = n;
    rdna_smem(c, &n, 10, 16, 4, 125, 0, 0, 48);    // s_buffer_load_dwordx4 s[16:19], s[4:7], 48
    c[n++] = rdna_vop1(1, 0, 8);                   // v0 = s8
    c[n++] = rdna_vop1(1, 1, 12);                  // v1 = s12
    c[n++] = rdna_vop1(1, 2, 16);                  // v2 = s16
    c[n++] = rdna_vop1(1, 3, 17);                  // v3 = s17
    c[n++] = 0xf800000fu; c[n++] = 0x03020100u;    // exp mrt0 v0..v3
    c[n++] = rdna_sopp(1, 0);                      // s_endpgm
    c[br_false] = rdna_sopp(4, (int)(else_pc - br_false - 1));
    c[br_merge] = rdna_sopp(2, (int)(merge_pc - br_merge - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 24; gp.vgprs = 4;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 3};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2c(%d) translate: %s", clobber_arm, why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 != NULL, "l3b2c(%d) main0 missing", clobber_arm);
      if (m0) {
        CHECK(strstr(m0, "BufDesc dbd0_ = {}") != NULL, "l3b2c(%d) expected BufDesc dbd0_ declaration", clobber_arm);
        // Count g_sbuf4_hu(dbd0_ occurrences vs un-hoisted g_sbuf4_u occurrences in main0.
        int n_hu = 0, n_unhoisted = 0;
        for (const char *p = m0; (p = strstr(p, "g_sbuf4_hu(dbd0_,")) != NULL; p += 16) n_hu++;
        for (const char *p = m0; (p = strstr(p, "g_sbuf4_u(")) != NULL; p += 10) n_unhoisted++;
        if (!clobber_arm) {
          CHECK(n_hu == 4 && n_unhoisted == 0,
                "l3b2c(unclobbered) expected 4 inherited g_sbuf4_hu(dbd0_,...) and 0 unhoisted (got hu=%d unhoisted=%d)",
                n_hu, n_unhoisted);
        } else {
          // Then-arm clobbered s4 -> both then-arm AND post-merge must not reuse dbd0_. Only block 0 + else-arm reuse dbd0_.
          CHECK(n_hu == 2 && n_unhoisted == 2,
                "l3b2c(clobbered) expected 2 inherited g_sbuf4_hu(dbd0_,...) and 2 unhoisted after clobber (got hu=%d unhoisted=%d)",
                n_hu, n_unhoisted);
        }
      }
      free(msl);
    }
  }
  // Case 2: block 0 loads s[4:7] but does not use it; two sibling arms do. dbd0_ must be made once at the end of block 0, for both.
  {
    uint32_t c[64]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);       // s_load_dwordx4 s[4:7], s[0:1], 0 (no use in block 0)
    c[n++] = rdna_sopc(0, 2, 128);                 // s_cmp_eq_i32 s2, 0
    uint32_t br_false = n++;
    rdna_smem(c, &n, 10, 8, 4, 125, 0, 0, 16);     // then arm: s_buffer_load_dwordx4 s[8:11], s[4:7], 16
    uint32_t br_merge = n++;
    uint32_t else_pc = n;
    rdna_smem(c, &n, 10, 8, 4, 125, 0, 0, 32);     // else arm: s_buffer_load_dwordx4 s[8:11], s[4:7], 32
    uint32_t merge_pc = n;
    c[n++] = rdna_vop1(1, 0, 8); c[n++] = rdna_vop1(1, 1, 9);
    c[n++] = rdna_vop1(1, 2, 10); c[n++] = rdna_vop1(1, 3, 11);
    c[n++] = 0xf800000fu; c[n++] = 0x03020100u;    // exp mrt0 v0..v3
    c[n++] = rdna_sopp(1, 0);
    c[br_false] = rdna_sopp(4, (int)(else_pc - br_false - 1));
    c[br_merge] = rdna_sopp(2, (int)(merge_pc - br_merge - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 4;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 3};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2c(prehoist) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      int n_hu = 0, n_unhoisted = 0;
      if (m0) {
        for (const char *p = m0; (p = strstr(p, "g_sbuf4_hu(dbd0_,")) != NULL; p += 16) n_hu++;
        for (const char *p = m0; (p = strstr(p, "g_sbuf4_u(")) != NULL; p += 10) n_unhoisted++;
      }
      CHECK(m0 && strstr(m0, "BufDesc dbd0_ = {}") != NULL && n_hu == 2 && n_unhoisted == 0,
            "l3b2c(prehoist) expected block-exit prehoist dbd0_ reused in both sibling arms (hu=%d unhoisted=%d)",
            n_hu, n_unhoisted);
      free(msl);
    }
  }
}

// Whole-CFG whole-wave sound VGPR float-finiteness propagation over verified GpucIr.
static void test_l3b2d_whole_cfg_mulleg(void) {
  // Case 1: block 0 computes v1 = max(cvt_f32_u32(v0), 1.0f); block 1 takes v2 = rsq(v1), which is finite and not zero, so v_mul_legacy_f32(v2,
  // unknown) must become g_mul.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_vop1(6, 1, 256 + 0);             // v_cvt_f32_u32 v1, v0 (eb=32, VF_NN)
    c[n++] = rdna_vop2(16, 1, 1, 242);             // v_max_f32 v1, 1.0f, v1 (eb=32, VF_POSN|VF_NZ|VF_NN)
    c[n++] = rdna_sopc(0, 0, 128);                 // s_cmp_eq_i32 s0, 0
    uint32_t br_skip = n++;
    c[n++] = rdna_vop1(1, 3, 242);                 // then: v3 = 1.0f
    uint32_t br_end = n++;
    uint32_t else_pc = n;
    c[n++] = rdna_vop1(46, 2, 256 + 1);            // else (block 2!): v_rsq_f32 v2, v1 (eb=30, VF_POSN|VF_NZ|VF_NN)
    c[n++] = rdna_vop2(7, 3, 2, 256 + 2);          // v_mul_legacy_f32 v3, v2, v2? No: src0=v2 (258), vsrc1=v2 (wait: vsrc1=v3=unknown)
    // Fix operands: src0 = v2 (256+2), vsrc1 = v3 (unknown from GPU_IN_POS!), dst = v3
    c[n - 1] = rdna_vop2(7, 3, 3, 256 + 2);        // v_mul_legacy_f32 v3, v2, v3 (v2 is VF_NZ, v3 is unknown -> g_mul)
    uint32_t end_pc = n;
    c[n++] = 0xf800000fu; c[n++] = 0x03030303u;    // exp mrt0 v3, v3, v3, v3
    c[n++] = rdna_sopp(1, 0);
    c[br_skip] = rdna_sopp(4, (int)(else_pc - br_skip - 1));
    c[br_end] = rdna_sopp(2, (int)(end_pc - br_end - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 8; gp.vgprs = 4;
    gpuInit ini[2] = {
      {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 1},
      {.kind = GPU_IN_POS,  .vgpr = 1, .reg = 0, .index = 0, .count = 4},
    };
    gp.ninit = 2; gp.init = ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2d(pos) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "g_mulleg") == NULL && strstr(m0, "g_mul(") != NULL,
            "l3b2d(pos) expected cross-block max->rsq->mul_legacy to eliminate g_mulleg into g_mul");
      free(msl);
    }
  }
  // Case 2: v0 is unknown and gets 1.0f with a partial EXEC. With the full EXEC again, v_mul_legacy_f32(v0, unknown) must stay g_mulleg.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_sop1(60, 2, 0);                  // s_and_saveexec_b32 s2, s0 (shrinks EXEC)
    c[n++] = rdna_vop1(1, 0, 242);                 // v_mov_b32 v0, 1.0f (PARTIAL EXEC: inactive lanes keep unknown v0)
    c[n++] = rdna_sop2(16, 126, 126, 2);           // s_or_b32 exec_lo, exec_lo, s2 (restores inactive lanes)
    c[n++] = rdna_sopc(0, 1, 128);                 // s_cmp_eq_i32 s1, 0
    uint32_t br_skip = n++;
    c[n++] = rdna_vop1(1, 2, 242);                 // then: v2 = 1.0f
    uint32_t br_end = n++;
    uint32_t else_pc = n;
    c[n++] = rdna_vop2(7, 2, 1, 256 + 0);          // else: v_mul_legacy_f32 v2, v0, v1 (both unknown on restored lanes)
    uint32_t end_pc = n;
    c[n++] = 0xf800000fu; c[n++] = 0x02020202u;
    c[n++] = rdna_sopp(1, 0);
    c[br_skip] = rdna_sopp(4, (int)(else_pc - br_skip - 1));
    c[br_end] = rdna_sopp(2, (int)(end_pc - br_end - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 8; gp.vgprs = 4;
    gpuInit ini[2] = {
      {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2},
      {.kind = GPU_IN_POS,  .vgpr = 1, .reg = 0, .index = 0, .count = 4},
    };
    gp.ninit = 2; gp.init = ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2d(partial-exec) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "g_mulleg(") != NULL,
            "l3b2d(partial-exec) MUST KEEP g_mulleg when v0 was only written under partial EXEC");
      free(msl);
    }
  }
  // Case 3: v0 = 1.0f before a loop, but the loop body copies an unknown v2 into v0: g_mulleg must stay in the loop header.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_vop1(1, 0, 242);                 // block 0: v0 = 1.0f (finite & non-zero)
    uint32_t loop_pc = n;
    c[n++] = rdna_vop2(7, 3, 1, 256 + 0);          // loop header: v_mul_legacy_f32 v3, v0, v1
    c[n++] = rdna_vop1(1, 0, 256 + 2);             // v0 = v2 (unknown from GPU_IN_POS)
    c[n++] = rdna_sop2(1, 0, 0, 129);              // s_sub_u32 s0, s0, 1
    c[n++] = rdna_sopc(0, 0, 128);                 // s_cmp_eq_i32 s0, 0
    uint32_t br_back = n++;                        // s_cbranch_scc0 loop_pc
    c[n++] = 0xf800000fu; c[n++] = 0x03030303u;
    c[n++] = rdna_sopp(1, 0);
    c[br_back] = rdna_sopp(4, (int)(loop_pc - br_back - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 8; gp.vgprs = 4;
    gpuInit ini[2] = {
      {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 1},
      {.kind = GPU_IN_POS,  .vgpr = 1, .reg = 0, .index = 0, .count = 4},
    };
    gp.ninit = 2; gp.init = ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2d(loop-clobber) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "g_mulleg(") != NULL,
            "l3b2d(loop-clobber) MUST KEEP g_mulleg when loop back-edge clobbers v0 with unknown value");
      free(msl);
    }
  }
}

// Loads of several dwords in one (g_sload8, g_sbuf8, g_sbuf16), the zero page of read-only shaders, and the raw 32-bit path of g_fetchD_h; each text
// also compiles.
static void test_l3b2e1_coalesced_smem_and_fetchD_h(void) {
  // Case 1, a pixel shader that only reads: s_load_dwordx8 (g_sload8_hu), s_buffer_load_dwordx8 and x16 (g_sbuf8_hu, g_sbuf16_hu),
  // s_buffer_load_dword (kZeroU4_ through XN_CONST_SMEM), buffer_load_format_x (g_fetchD_h).
  {
    uint32_t c[64]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    rdna_smem(c, &n, 3, 4, 0, 125, 0, 0, 0);       // s_load_dwordx8 s[4:11], s[0:1], 0
    rdna_smem(c, &n, 3, 12, 0, 125, 0, 0, 32);     // s_load_dwordx8 s[12:19], s[0:1], 32 (triggers bwb -> g_sload8_hu)
    rdna_smem(c, &n, 11, 20, 4, 125, 0, 0, 0);     // s_buffer_load_dwordx8 s[20:27], s[4:7], 0
    rdna_smem(c, &n, 12, 28, 4, 125, 0, 0, 32);    // s_buffer_load_dwordx16 s[28:43], s[4:7], 32
    rdna_smem(c, &n, 8, 44, 4, 125, 0, 0, 96);     // s_buffer_load_dword s44, s[4:7], 96
    // MUBUF buffer_load_format_x v0, off, s[4:7], 0 (hoisted bbd -> g_fetchD1_bd)
    c[n++] = (0x38u << 26) | (0u << 18);           // buffer_load_format_x
    c[n++] = (128u << 24) | (1u << 16) | (0u << 8) | 0u;
    // MUBUF buffer_load_format_x v1, off, s[12:15], 0 (single-use -> g_fetchD1_u4)
    c[n++] = (0x38u << 26) | (0u << 18);
    c[n++] = (128u << 24) | (3u << 16) | (1u << 8) | 0u;
    c[n++] = rdna_vop2(37, 1, 1, 20);              // v_add_u32 v1, s20, v1
    c[n++] = rdna_vop1(1, 2, 28);
    c[n++] = rdna_vop1(1, 3, 44);
    c[n++] = 0xf800000fu; c[n++] = 0x03020100u;    // exp mrt0 v0..v3
    c[n++] = rdna_sopp(1, 0);
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 48; gp.vgprs = 4;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2e1(ro-ps) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(strstr(msl, "#define XN_CONST_SMEM 1\n") != NULL, "l3b2e1(ro-ps) expected XN_CONST_SMEM");
      CHECK(m0 && strstr(m0, "g_sload8_hu(") != NULL && strstr(m0, "g_sload4_hu(") == NULL,
            "l3b2e1(ro-ps) expected coalesced g_sload8_hu with zero g_sload4_hu");
      CHECK(m0 && strstr(m0, "g_sbuf8_hu(") != NULL && strstr(m0, "g_sbuf16_hu(") != NULL && strstr(m0, "g_sbuf4_hu(") == NULL,
            "l3b2e1(ro-ps) expected coalesced g_sbuf8_hu + g_sbuf16_hu with zero g_sbuf4_hu");
      CHECK(m0 && strstr(m0, "g_fetchD1_bd(") != NULL && strstr(m0, "g_fetchD1_u4(") != NULL,
            "l3b2e1(ro-ps) expected fused g_fetchD1_bd and g_fetchD1_u4 fast paths");
      char mcli[1024];
      if (find_real_metal_cli(mcli)) {
        char p_in[1024], p_out[1024], p_err[1024];
        snprintf(p_in, sizeof p_in, "%s/l3b2e1_ps.metal", getenv("TMPDIR"));
        snprintf(p_out, sizeof p_out, "%s/l3b2e1_ps.metallib", getenv("TMPDIR"));
        snprintf(p_err, sizeof p_err, "%s/l3b2e1_ps.err", getenv("TMPDIR"));
        FILE *f = fopen(p_in, "wb");
        if (f) { fwrite(msl, 1, mlen, f); fclose(f); }
        CHECK(compile_direct_metal_out(mcli, p_in, p_out, p_err), "l3b2e1(ro-ps) must compile cleanly with Metal 4.0");
      }
      free(msl);
    }
  }
  // Case 2, a storing compute shader: no XN_CONST_SMEM, because its stores can alias the loads, but still the joined g_sload8_hu.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    rdna_smem(c, &n, 3, 4, 0, 125, 0, 0, 0);       // s_load_dwordx8 s[4:11], s[0:1], 0
    rdna_smem(c, &n, 3, 12, 0, 125, 0, 0, 32);     // s_load_dwordx8 s[12:19], s[0:1], 32
    c[n++] = rdna_vop1(1, 0, 4);
    c[n++] = rdna_vop1(1, 1, 12);
    rdna_global_store_dword(c, &n, 0, 1, 0);       // global_store_dword -> stores_memory = 1.
    c[n++] = rdna_sopp(1, 0);
    gpuProgram gp = {0};
    gp.stage = GPU_COMPUTE; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.group[0] = 32; gp.group[1] = 1; gp.group[2] = 1;
    gp.code = c; gp.words = n; gp.sgprs = 24; gp.vgprs = 2;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2e1(store-cs) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(strstr(msl, "#define XN_CONST_SMEM 1") == NULL, "l3b2e1(store-cs) MUST NOT emit XN_CONST_SMEM (K2)");
      CHECK(m0 && strstr(m0, "g_sload8_hu(") != NULL, "l3b2e1(store-cs) expected coalesced g_sload8_hu");
      free(msl);
    }
  }
}

// Values that are the same in all lanes, across the whole CFG. In a pixel shader with s_wqm_b64 exec, exec a uniform v_readfirstlane_b32 needs no
// SHUFFLE or BALLOT, and a branch on a uniform mask no BALLOT64 or ANY, also after a merge restores EXEC. Values that differ, pixel shaders without
// s_wqm (helper lanes), partial compute workgroups and a narrowed EXEC must keep them.
static void test_l3b2e2_vgpr_and_mask_uniformity(void) {
  // Case 1: uniform v_readfirstlane_b32 -> s4 = v4 with no SHUFFLE or BALLOT; uniform s_cselect/s_andn2 -> s_cbranch_vccnz with no BALLOT64 or ANY;
  // compiles.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_sop1(10, 126, 126);              // s_wqm_b64 exec, exec -> allAct[R_EXEC]=1
    c[n++] = rdna_vop1(1, 4, 0);                   // v_mov_b32 v4, s0 (uniform)
    c[n++] = rdna_vop2(37, 4, 4, 1);               // v_add_nc_u32 v4, s1, v4 (still uniform)
    c[n++] = rdna_vop1(2, 4, 256 + 4);             // v_readfirstlane_b32 s4, v4 -> s4 = v4 (no SHUFFLE)
    c[n++] = rdna_sopc(1, 4, 128);                 // s_cmp_lg_i32 s4, 0 (scc uniform)
    c[n++] = rdna_sop2(11, 8, 126, 128);           // s_cselect_b64 s[8:9], exec, 0 (uniMask[8]=1)
    c[n++] = rdna_sop2(21, 106, 126, 8);           // s_andn2_b64 vcc, exec, s[8:9] (uniMask[R_VCC]=1)
    uint32_t br_skip = n++;                        // s_cbranch_vccnz skip -> if (m106) (no BALLOT64)
    c[n++] = rdna_vop1(1, 0, 4);                   // v0 = s4
    uint32_t skip_pc = n;
    c[n++] = 0xf800000fu; c[n++] = 0x00000000u;    // exp mrt0 v0..v0
    c[n++] = rdna_sopp(1, 0);
    c[br_skip] = rdna_sopp(7, (int)(skip_pc - br_skip - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u; // wave64 PS
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 8;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2e2(ps-wqm-pos) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "SHUFFLE(") == NULL, "l3b2e2(ps-wqm-pos) expected ZERO SHUFFLE on uniform v_readfirstlane");
      CHECK(m0 && strstr(m0, "BALLOT(") == NULL && strstr(m0, "BALLOT64(") == NULL,
            "l3b2e2(ps-wqm-pos) expected ZERO BALLOT/BALLOT64 on uniform v_readfirstlane & vcc branch");
      char mcli[1024];
      if (find_real_metal_cli(mcli)) {
        char p_in[1024], p_out[1024], p_err[1024];
        snprintf(p_in, sizeof p_in, "%s/l3b2e2_ps.metal", getenv("TMPDIR"));
        snprintf(p_out, sizeof p_out, "%s/l3b2e2_ps.metallib", getenv("TMPDIR"));
        snprintf(p_err, sizeof p_err, "%s/l3b2e2_ps.err", getenv("TMPDIR"));
        FILE *f = fopen(p_in, "wb");
        if (f) { fwrite(msl, 1, mlen, f); fclose(f); }
        CHECK(compile_direct_metal_out(mcli, p_in, p_out, p_err), "l3b2e2(ps-wqm-pos) must compile cleanly with Metal 4.0");
      }
      free(msl);
    }
  }
  // Case 2 (Negative — Pixel without s_wqm_b64): helper lanes have m126=false, so must KEEP SHUFFLE & BALLOT64.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_vop1(1, 4, 0);                   // v4 = s0
    c[n++] = rdna_vop1(2, 4, 256 + 4);             // v_readfirstlane_b32 s4, v4
    c[n++] = rdna_sopc(1, 0, 128);                 // s_cmp_lg_i32 s0, 0
    c[n++] = rdna_sop2(11, 8, 126, 128);           // s_cselect_b64 s[8:9], exec, 0
    c[n++] = rdna_sop2(21, 106, 126, 8);           // s_andn2_b64 vcc, exec, s[8:9]
    uint32_t br_skip = n++;                        // s_cbranch_vccnz skip
    c[n++] = rdna_vop1(1, 0, 4);
    uint32_t skip_pc = n;
    c[n++] = 0xf800000fu; c[n++] = 0x00000000u;
    c[n++] = rdna_sopp(1, 0);
    c[br_skip] = rdna_sopp(7, (int)(skip_pc - br_skip - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 8;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2e2(ps-nowqm-neg) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "SHUFFLE(") != NULL && strstr(m0, "BALLOT64(") != NULL,
            "l3b2e2(ps-nowqm-neg) MUST KEEP SHUFFLE and BALLOT64 when helper lanes are inactive");
      free(msl);
    }
  }
  // Case 3 (Negative — Pixel WITH s_wqm_b64 on divergent VGPR v2=pos.x): must KEEP SHUFFLE and BALLOT64.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_sop1(10, 126, 126);              // s_wqm_b64 exec, exec
    c[n++] = rdna_vop1(2, 4, 256 + 2);             // v_readfirstlane_b32 s4, v2 (v2 is pos.x -> DIV.)
    c[n++] = (0x3eu << 25) | (194u << 17) | (2u << 9) | 128u; // v_cmp_eq_u32 vcc, 0, v2 (DIV)
    uint32_t br_skip = n++;
    c[n++] = rdna_vop1(1, 0, 4);
    uint32_t skip_pc = n;
    c[n++] = 0xf800000fu; c[n++] = 0x00000000u;
    c[n++] = rdna_sopp(1, 0);
    c[br_skip] = rdna_sopp(7, (int)(skip_pc - br_skip - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 8;
    gpuInit ini[2] = {
      {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2},
      {.kind = GPU_IN_POS,  .vgpr = 1, .reg = 2, .index = 0, .count = 2},
    };
    gp.ninit = 2; gp.init = ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2e2(ps-div-neg) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "SHUFFLE(") != NULL && strstr(m0, "BALLOT64(") != NULL,
            "l3b2e2(ps-div-neg) MUST KEEP SHUFFLE and BALLOT64 for divergent pos.x VGPR");
      free(msl);
    }
  }
  // Case 4 (Negative — Compute shader with partial-workgroup tail lanes): must KEEP SHUFFLE and ANY.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_vop1(1, 4, 0);                   // v4 = s0
    c[n++] = rdna_vop1(2, 4, 256 + 4);             // v_readfirstlane_b32 s4, v4
    c[n++] = (0x3eu << 25) | (194u << 17) | (4u << 9) | 128u; // v_cmp_eq_u32 vcc, 0, v4
    uint32_t br_skip = n++;
    c[n++] = rdna_vop1(1, 1, 4);
    rdna_global_store_dword(c, &n, 0, 1, 0);
    uint32_t skip_pc = n;
    c[n++] = rdna_sopp(1, 0);
    c[br_skip] = rdna_sopp(7, (int)(skip_pc - br_skip - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_COMPUTE; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.group[0] = 32; gp.group[1] = 1; gp.group[2] = 1;
    gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 8;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2e2(cs-tail-neg) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "SHUFFLE(") != NULL && strstr(m0, "ANY(") != NULL,
            "l3b2e2(cs-tail-neg) MUST KEEP SHUFFLE and ANY when compute tail lanes may be inactive");
      free(msl);
    }
  }
  // Case 5 (Negative — Pixel WITH s_wqm then narrowed by divergent s_and_saveexec_b64): must KEEP SHUFFLE.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_sop1(10, 126, 126);              // s_wqm_b64 exec, exec
    c[n++] = (0x3eu << 25) | (194u << 17) | (2u << 9) | 128u; // v_cmp_eq_u32 vcc, 0, v2 (DIV)
    c[n++] = rdna_sop1(36, 8, 106);                // s_and_saveexec_b64 s[8:9], vcc -> allAct[R_EXEC]=0.
    c[n++] = rdna_vop1(1, 4, 0);                   // v4 = s0 (under partial EXEC)
    c[n++] = rdna_vop1(2, 4, 256 + 4);             // v_readfirstlane_b32 s4, v4 -> must KEEP SHUFFLE.
    c[n++] = rdna_vop1(1, 0, 4);
    c[n++] = 0xf800000fu; c[n++] = 0x00000000u;
    c[n++] = rdna_sopp(1, 0);
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 8;
    gpuInit ini[2] = {
      {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2},
      {.kind = GPU_IN_POS,  .vgpr = 1, .reg = 2, .index = 0, .count = 2},
    };
    gp.ninit = 2; gp.init = ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2e2(ps-narrow-neg) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "SHUFFLE(") != NULL,
            "l3b2e2(ps-narrow-neg) MUST KEEP SHUFFLE inside divergent s_and_saveexec_b64");
      free(msl);
    }
  }
}

// One call for buffer loads and stores of several dwords (g_bload*_bd/u4, g_bstore*_bd), with Buf, BufH and WinBase passed by value so that they need
// no stack.
static void test_l3b2e3_fused_bload_bstore(void) {
  // Case 1: a storing compute shader with hoisted buffer_load_dwordx4 and buffer_store_dwordx4 and a buffer_load_dword used once must emit
  // g_bload4_bd, g_bstore4_bd, g_bload1_u4 and compile.
  uint32_t c[32]; uint32_t n = 0;
  // MUBUF buffer_load_dwordx4 v[0:3], off, s[0:3], 0 (op=14, srsrc=0, vdata=0, soffset=128)
  c[n++] = (0x38u << 26) | (14u << 18);
  c[n++] = (128u << 24) | (0u << 16) | (0u << 8) | 0u;
  // MUBUF buffer_store_dwordx4 v[0:3], off, s[0:3], 0 (op=30, srsrc=0 -> triggers bbd hoisting of s[0:3])
  c[n++] = (0x38u << 26) | (30u << 18);
  c[n++] = (128u << 24) | (0u << 16) | (0u << 8) | 0u;
  // MUBUF buffer_load_dword v4, off, s[4:7], 0 (op=12, single-use srsrc=1 -> g_bload1_u4)
  c[n++] = (0x38u << 26) | (12u << 18);
  c[n++] = (128u << 24) | (1u << 16) | (4u << 8) | 0u;
  c[n++] = (0x38u << 26) | (28u << 18);          // buffer_store_dword v4, off, s[0:3], 0 -> g_bstore1_bd
  c[n++] = (128u << 24) | (0u << 16) | (4u << 8) | 0u;
  c[n++] = rdna_sopp(1, 0);
  gpuProgram gp = {0};
  gp.stage = GPU_COMPUTE; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
  gp.group[0] = 32; gp.group[1] = 1; gp.group[2] = 1;
  gp.code = c; gp.words = n; gp.sgprs = 12; gp.vgprs = 8;
  gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 8};
  gp.ninit = 1; gp.init = &ini;
  gpuOptions gopt = {0}; gopt.env_resolved = 1;
  char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
  CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "l3b2e3 translate: %s", why);
  if (msl) {
    const char *m0 = strstr(msl, "main0(");
    CHECK(m0 && strstr(m0, "g_bload4_bd(") != NULL && strstr(m0, "g_bstore4_bd(") != NULL &&
          strstr(m0, "g_bstore1_bd(") != NULL && strstr(m0, "g_bload1_u4(") != NULL,
          "l3b2e3 expected fused g_bload4_bd, g_bstore4_bd, g_bstore1_bd, g_bload1_u4");
    CHECK(m0 && strstr(m0, "BufH b = g_buf_h(") == NULL,
          "l3b2e3 expected zero unfused BufH b = g_buf_h() for dword buffer ops");
    CHECK(strstr(msl, "(thread const BufH &b") == NULL && strstr(msl, "(thread const Buf &b") == NULL,
          "l3b2e3 expected Buf/BufH passed by value (zero BufH stack allocas)");
    char mcli[1024];
    if (find_real_metal_cli(mcli)) {
      char p_in[1024], p_out[1024], p_err[1024];
      snprintf(p_in, sizeof p_in, "%s/l3b2e3_cs.metal", getenv("TMPDIR"));
      snprintf(p_out, sizeof p_out, "%s/l3b2e3_cs.metallib", getenv("TMPDIR"));
      snprintf(p_err, sizeof p_err, "%s/l3b2e3_cs.err", getenv("TMPDIR"));
      FILE *f = fopen(p_in, "wb");
      if (f) { fwrite(msl, 1, mlen, f); fclose(f); }
      CHECK(compile_direct_metal_out(mcli, p_in, p_out, p_err), "l3b2e3 must compile cleanly with Metal 4.0");
    }
    free(msl);
  }
}

// wave_split: a Wave64 compute shader of 128 or 256 threads with many VGPRs (>= 56), no LDS and no barrier is split into threadgroups of 64 (grid.z
// times more), which halves its registers and compile time. group_id.z, group_info and local_id must stay right. Not with s_barrier, LDS or
// tg64_mode=1.
static void test_wave_split_tg64(void) {
  uint32_t c[128]; uint32_t n = 0;
  // Touch 60 VGPRs (v0..v59) with v_mov_b32 so nvgpr >= 56
  for (uint32_t vk = 0; vk < 60; vk++) {
    c[n++] = (0x3fu << 25) | (vk << 17) | (1u << 9) | (256u + ((vk + 1u) & 3u)); // VOP1 v_mov_b32 v[vk], v[...]
  }
  // Read group_id.z (s2) and group_info (s3) so both inputs are live, then cross-lane v_readfirstlane_b32 s4, v0
  c[n++] = (2u << 30) | (0u << 23) | (5u << 16) | (3u << 8) | 2u; // SOP2 s_add_u32 s5, s2, s3
  c[n++] = (0x3fu << 25) | (4u << 17) | (2u << 9) | 256u;         // VOP1 v_readfirstlane_b32 s4, v0
  c[n++] = (2u << 30) | (0u << 23) | (6u << 16) | (5u << 8) | 4u; // SOP2 s_add_u32 s6, s4, s5
  uint32_t end_at = n;
  c[n++] = rdna_sopp(1, 0); // s_endpgm

  gpuInit inis[4] = {
    {.kind = GPU_IN_GROUP_ID,   .vgpr = 0, .reg = 0, .index = 0, .count = 3},
    {.kind = GPU_IN_GROUP_INFO, .vgpr = 0, .reg = 3, .index = 0, .count = 1},
    {.kind = GPU_IN_LOCAL_ID,   .vgpr = 1, .reg = 0, .index = 0, .count = 3},
    {.kind = GPU_IN_USER,       .vgpr = 0, .reg = 8, .index = 0, .count = 4},
  };
  gpuProgram gp = {0};
  gp.stage = GPU_COMPUTE; gp.flags = GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u; // Wave64 (no GPU_F_WAVE32)
  gp.group[0] = 8; gp.group[1] = 16; gp.group[2] = 1; // 128 threads -> split=2
  gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 64; gp.lds_bytes = 0;
  gp.ninit = 4; gp.init = inis;
  gpuOptions gopt = {0}; gopt.env_resolved = 1;

  // Case 1: 128-thread zero-LDS zero-barrier high-VGPR Wave64 -> wave_split=2 tg64.
  {
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "wave_split(pos) translate: %s", why);
    CHECK(ref.wave_split == 2u, "wave_split(pos) expected wave_split=2, got %u", ref.wave_split);
    CHECK(ref.group[0] == 64u && ref.group[1] == 1u && ref.group[2] == 1u,
          "wave_split(pos) expected group=(64,1,1), got (%u,%u,%u)", ref.group[0], ref.group[1], ref.group[2]);
    if (msl) {
      CHECK(strstr(msl, "/* XN_WAVE_SPLIT=2 */") != NULL, "wave_split(pos) missing XN_WAVE_SPLIT=2 marker");
      CHECK(strstr(msl, "sub_w_ = group_.z % 2u, gz_ = group_.z / 2u") != NULL, "wave_split(pos) missing sub_w_/gz_ decode");
      CHECK(strstr(msl, "gz_ + env.group_base[2]") != NULL, "wave_split(pos) missing gz_ group_id.z");
      CHECK(strstr(msl, "sub_w_ == 0u ? 0x80000000u : 0u") != NULL, "wave_split(pos) missing sub_w_ first-wave bit");
      CHECK(strstr(msl, "constexpr uint h_ = 1u;") == NULL, "wave_split(pos) must not fall back to DUAL");
      char mcli[1024];
      if (find_real_metal_cli(mcli)) {
        char p_in[1024], p_out[1024], p_err[1024];
        snprintf(p_in, sizeof p_in, "%s/ws_tg64_cs.metal", getenv("TMPDIR"));
        snprintf(p_out, sizeof p_out, "%s/ws_tg64_cs.metallib", getenv("TMPDIR"));
        snprintf(p_err, sizeof p_err, "%s/ws_tg64_cs.err", getenv("TMPDIR"));
        FILE *f = fopen(p_in, "wb");
        if (f) { fwrite(msl, 1, mlen, f); fclose(f); }
        CHECK(compile_direct_metal_out(mcli, p_in, p_out, p_err), "wave_split(pos) must compile cleanly with Metal 4.0");
      }
      free(msl);
    }
  }
  // Case 2: Non-zero LDS -> must reject wave_split and fall back to DUAL.
  {
    gpuProgram gp_lds = gp; gp_lds.lds_bytes = 256u;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp_lds, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "wave_split(lds-neg) translate: %s", why);
    CHECK(ref.wave_split <= 1u, "wave_split(lds-neg) must refuse split when lds_bytes>0 (got %u)", ref.wave_split);
    CHECK(msl && strstr(msl, "constexpr uint h_ = 1u;") != NULL, "wave_split(lds-neg) must fall back to DUAL");
    free(msl);
  }
  // Case 3: s_barrier present -> must reject wave_split (even with tg64_mode=2!) and fall back to DUAL.
  {
    uint32_t c_bar[128]; memcpy(c_bar, c, end_at * sizeof(uint32_t));
    c_bar[end_at] = rdna_sopp(10, 0); // s_barrier
    c_bar[end_at + 1] = rdna_sopp(1, 0); // s_endpgm
    gpuProgram gp_bar = gp; gp_bar.code = c_bar; gp_bar.words = end_at + 2;
    gpuOptions gopt_f = gopt; gopt_f.tg64_mode = 2u;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp_bar, &gopt_f, &msl, &mlen, &ref, why) == GPU_OK, "wave_split(bar-neg) translate: %s", why);
    CHECK(ref.wave_split <= 1u, "wave_split(bar-neg) must refuse split when s_barrier present (got %u)", ref.wave_split);
    CHECK(msl && strstr(msl, "constexpr uint h_ = 1u;") != NULL, "wave_split(bar-neg) must fall back to DUAL");
    free(msl);
  }
  // Case 4: tg64_mode=1 (XNATIVE_TG64=0) -> must disable wave_split and fall back to DUAL.
  {
    gpuOptions gopt_off = gopt; gopt_off.tg64_mode = 1u;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt_off, &msl, &mlen, &ref, why) == GPU_OK, "wave_split(off-neg) translate: %s", why);
    CHECK(ref.wave_split <= 1u, "wave_split(off-neg) must respect tg64_mode=1 (got %u)", ref.wave_split);
    CHECK(msl && strstr(msl, "constexpr uint h_ = 1u;") != NULL, "wave_split(off-neg) must fall back to DUAL");
    free(msl);
  }
}

// g_sbuf1..16_hu and g_sload1..8_hu of XN_NOSLOW_SMEM, taken from the emitted text and run on the CPU against every offset: a partial tail and a miss
// must read zeros.
static int run_win5_noslow_harness(const char *work_dir, const char *tag, const char *msl,
                                   int const_smem, int mutate_tail_bug, char err_out[256]) {
  if (err_out) err_out[0] = '\0';
  const char *env_p = NULL, *wb_p = NULL, *bd_p = NULL, *sbuf_p = NULL, *sload_p = NULL;
  size_t env_n = 0, wb_n = 0, bd_n = 0, sbuf_n = 0, sload_n = 0;
  if (!extract_msl_span(msl, "struct gpuEnv {", "\n", &env_p, &env_n) ||
      !extract_msl_span(msl, "struct WinBase {", "inline ulong g_host_wb(", &wb_p, &wb_n) ||
      !extract_msl_span(msl, "struct BufDesc {", "inline BufH g_buf_h(", &bd_p, &bd_n) ||
      !extract_msl_span(msl, "#ifdef XN_NOSLOW_SMEM\n// Compile-time constant-offset", "#else\nSLOAD_ATTR uint g_sbuf1_hu(", &sbuf_p, &sbuf_n) ||
      !extract_msl_span(msl, "#ifdef XN_NOSLOW_SMEM\n// Compile-time constant 4B-aligned", "#else\nSLOAD_ATTR uint g_sload1_hu(", &sload_p, &sload_n)) {
    if (err_out) snprintf(err_out, 256, "failed extracting live XN_NOSLOW_SMEM slices from emitted MSL");
    return -1;
  }
  char *sbuf_mut = NULL;
  const char *sbuf_use = sbuf_p;
  size_t sbuf_use_n = sbuf_n;
  if (mutate_tail_bug) {
    const char *needle = "ulong(uo) + 12ul <= ulong(lim) ? p[2] : 0u";
    const char *hit = NULL;
    for (size_t i = 0; i + strlen(needle) <= sbuf_n; i++) {
      if (memcmp(sbuf_p + i, needle, strlen(needle)) == 0) { hit = sbuf_p + i; break; }
    }
    if (!hit) {
      if (err_out) snprintf(err_out, 256, "mutate_tail_bug: needle not found in live g_sbuf4_hu");
      return -1;
    }
    const char *rep = "p[2]";
    size_t pre = (size_t)(hit - sbuf_p), nl = strlen(needle), rl = strlen(rep);
    sbuf_mut = malloc(sbuf_n - nl + rl + 1);
    if (!sbuf_mut) return -1;
    memcpy(sbuf_mut, sbuf_p, pre);
    memcpy(sbuf_mut + pre, rep, rl);
    memcpy(sbuf_mut + pre + rl, sbuf_p + pre + nl, sbuf_n - pre - nl);
    sbuf_use = sbuf_mut;
    sbuf_use_n = sbuf_n - nl + rl;
  }

  char cpp_path[1024], bin_path[1024], log_path[1024];
  snprintf(cpp_path, sizeof cpp_path, "%s/win5_%s.cpp", work_dir, tag);
  snprintf(bin_path, sizeof bin_path, "%s/win5_%s", work_dir, tag);
  snprintf(log_path, sizeof log_path, "%s/win5_%s.log", work_dir, tag);
  FILE *fp = fopen(cpp_path, "wb");
  if (!fp) { free(sbuf_mut); return -1; }
  fprintf(fp,
    "#include <cstdint>\n#include <cstdio>\n#include <cstring>\n"
    "using ulong = uint64_t;\nusing uint = uint32_t;\n"
    "struct uint2 { uint x, y; uint2(uint a=0,uint b=0):x(a),y(b){} };\n"
    "struct uint4 { uint x, y, z, w; uint4(uint a=0,uint b=0,uint c=0,uint d=0):x(a),y(b),z(c),w(d){} };\n"
    "static inline uint select(uint a, uint b, bool c) { return c ? b : a; }\n"
    "template <typename T, typename U> static inline T as_type(U u) { T t; memcpy(&t, &u, sizeof t); return t; }\n"
    "#define constant const\n#define device\n#define thread\n#define SLOAD_ATTR inline\n#define SLOAD_UPTR const uint *\n"
    "#define G_UNIF(x) (x)\n#define G_UNIF64(x) (x)\n#define XN_NOSLOW_SMEM 1\n%s\n",
    const_smem ? "#define XN_CONST_SMEM 1" : "");
  fwrite(env_p, 1, env_n, fp); fprintf(fp, "\n");
  fwrite(wb_p, 1, wb_n, fp); fprintf(fp, "\n");
  fprintf(fp, "struct Buf { ulong at; uint room, step; bool first; };\n");
  fwrite(bd_p, 1, bd_n, fp); fprintf(fp, "\n");
  fwrite(sbuf_use, 1, sbuf_use_n, fp); fprintf(fp, "\n#endif\n");
  fwrite(sload_p, 1, sload_n, fp); fprintf(fp, "\n#endif\n");
  free(sbuf_mut);

  static const char driver[] =
    "int main() {\n"
    "  alignas(64) static uint backing[256];\n"
    "  alignas(64) static uint nowhere_zero[64];\n"
    "  memset(nowhere_zero, 0, sizeof nowhere_zero);\n"
    "  for (uint i = 0; i < 256; i++) backing[i] = 0xA5000000u ^ (i * 0x01010101u + 0x13579bdfu);\n"
    "  static ulong win[1024];\n"
    "  const ulong gbase = 0x8200010000ull;\n"
    "  for (ulong b = 0; b < 1024; b++) win[b] = (ulong)(uintptr_t)nowhere_zero - (b << 30);\n"
    "  win[0] = (ulong)(uintptr_t)nowhere_zero;\n"
    "  win[520] = (ulong)(uintptr_t)backing - gbase;\n"
    "  win[521] = win[520];\n"
    "  gpuEnv env = {};\n"
    "  env.window = (ulong)(uintptr_t)win;\n"
    "  env.addr_hi[0] = 0x82u;\n"
    "  const uint sizes[] = {0u, 1u, 3u, 4u, 5u, 7u, 8u, 11u, 12u, 15u, 16u, 20u, 28u, 32u, 48u, 60u, 64u, 128u};\n"
    "  const uint offs[] = {0u, 4u, 8u, 12u, 16u, 32u, 64u};\n"
    "  uint checked = 0;\n"
    "  for (uint sz : sizes) {\n"
    "    uint4 d(uint(gbase), uint(gbase >> 32), sz, 0u);\n"
    "    BufDesc bd = g_bufdesc(d, env);\n"
    "    for (uint o : offs) {\n"
    "      auto want = [&](uint k) -> uint { return (ulong(o) + 4ul * k + 4ul <= ulong(sz)) ? backing[(o >> 2) + k] : 0u; };\n"
    "      uint r1 = g_sbuf1_hu(bd, o, env);\n"
    "      if (r1 != want(0)) { fprintf(stderr, \"FAIL sbuf1_hu sz=%u o=%u got=0x%x want=0x%x\\n\", sz, o, r1, want(0)); return 1; }\n"
    "      uint2 r2 = g_sbuf2_hu(bd, o, env);\n"
    "      if (r2.x != want(0) || r2.y != want(1)) { fprintf(stderr, \"FAIL sbuf2_hu sz=%u o=%u\\n\", sz, o); return 1; }\n"
    "      uint4 r4 = g_sbuf4_hu(bd, o, env);\n"
    "      if (r4.x != want(0) || r4.y != want(1) || r4.z != want(2) || r4.w != want(3)) {\n"
    "        fprintf(stderr, \"FAIL sbuf4_hu partial-tail sz=%u o=%u got=(%x,%x,%x,%x) want=(%x,%x,%x,%x)\\n\",\n"
    "                sz, o, r4.x, r4.y, r4.z, r4.w, want(0), want(1), want(2), want(3));\n"
    "        return 1;\n"
    "      }\n"
    "      U4x2 r8 = g_sbuf8_hu(bd, o, env);\n"
    "      uint a8[8] = {r8.a.x, r8.a.y, r8.a.z, r8.a.w, r8.b.x, r8.b.y, r8.b.z, r8.b.w};\n"
    "      for (uint k = 0; k < 8; k++) if (a8[k] != want(k)) { fprintf(stderr, \"FAIL sbuf8_hu sz=%u o=%u k=%u\\n\", sz, o, k); return 1; }\n"
    "      U4x4 r16 = g_sbuf16_hu(bd, o, env);\n"
    "      uint a16[16] = {r16.a.x,r16.a.y,r16.a.z,r16.a.w,r16.b.x,r16.b.y,r16.b.z,r16.b.w,r16.c.x,r16.c.y,r16.c.z,r16.c.w,r16.d.x,r16.d.y,r16.d.z,r16.d.w};\n"
    "      for (uint k = 0; k < 16; k++) if (a16[k] != want(k)) { fprintf(stderr, \"FAIL sbuf16_hu sz=%u o=%u k=%u\\n\", sz, o, k); return 1; }\n"
    "      checked += 5;\n"
    "    }\n"
    "  }\n"
    "  // Null descriptor must read all zeros without faulting.\n"
    "  BufDesc bd0 = g_bufdesc(uint4(0u, 0u, 256u, 0u), env);\n"
    "  U4x4 z16 = g_sbuf16_hu(bd0, 0u, env);\n"
    "  if (z16.a.x | z16.a.y | z16.b.w | z16.d.w) { fprintf(stderr, \"FAIL null sbuf16_hu non-zero\\n\"); return 1; }\n"
    "  // Hoisted g_sload1..8_hu on 40-bit VA, 32-bit descriptor VA, and null VA.\n"
    "  WinBase wb40 = g_winbase(gbase, env);\n"
    "  U4x2 l8 = g_sload8_hu(wb40, 16ul, env);\n"
    "  if (l8.a.x != backing[4] || l8.b.w != backing[11]) { fprintf(stderr, \"FAIL sload8_hu 40-bit\\n\"); return 1; }\n"
    "  WinBase wb32 = g_winbase(0x10000ul, env);\n"
    "  uint4 l4 = g_sload4_hu(wb32, 8ul, env);\n"
    "  if (l4.x != backing[2] || l4.w != backing[5]) { fprintf(stderr, \"FAIL sload4_hu 32-bit\\n\"); return 1; }\n"
    "  WinBase wb0 = g_winbase(0ul, env);\n"
    "  uint4 lz = g_sload4_hu(wb0, 0ul, env);\n"
    "  if (lz.x | lz.y | lz.z | lz.w) { fprintf(stderr, \"FAIL null sload4_hu non-zero\\n\"); return 1; }\n"
    "  // 1 GiB band continuity check in g_winbase Case B (same_next=true vs false).\n"
    "  WinBase wb_edge = g_winbase(0x3fffffc0ul, env);\n"
    "  if (wb_edge.limit < 0x10000u) { fprintf(stderr, \"FAIL winbase same_next edge limit=%u\\n\", wb_edge.limit); return 1; }\n"
    "  printf(\"WIN5_NOSLOW_PARITY_OK checked=%u\\n\", checked);\n"
    "  return 0;\n"
    "}\n";
  fwrite(driver, 1, sizeof driver - 1, fp);
  if (fclose(fp) != 0) return -1;

  char *cc_argv[] = {"/usr/bin/clang++", "-std=c++17", "-O2", "-Wall", "-Wextra", cpp_path, "-o", bin_path, NULL};
  int crc = spawn_child_env_ex("/usr/bin/clang++", cc_argv, work_dir, NULL, 1, NULL, 0, NULL, log_path);
  if (crc != 0) {
    if (err_out) snprintf(err_out, 256, "clang++ compile failed (rc=%d, log=%s)", crc, log_path);
    return -1;
  }
  char *run_argv[] = {bin_path, NULL};
  int rrc = spawn_child_env_ex(bin_path, run_argv, work_dir, NULL, 1, NULL, 0, NULL, log_path);
  if (rrc != 0 && err_out) {
    uint8_t *eb = NULL; size_t el = 0;
    if (load_regular_file(log_path, &eb, &el) && eb && el > 0) {
      size_t cp = el < 240 ? el : 240;
      memcpy(err_out, eb, cp);
      err_out[cp] = '\0';
      for (size_t i = 0; i < cp; i++) if (err_out[i] == '\n') err_out[i] = ' ';
    } else {
      snprintf(err_out, 256, "win5 parity harness exited rc=%d", rrc);
    }
    free(eb);
  }
  return rrc;
}

static void test_win5_noslow_smem_and_med3(const char *work_dir) {
  // Case 1 (Read-only PS, fast_math=1): XN_NOSLOW_SMEM + XN_CONST_SMEM + median3 + live parity harness + Metal 4.0 compile.
  {
    uint32_t c[64]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    rdna_smem(c, &n, 3, 4, 0, 125, 0, 0, 0);       // s_load_dwordx8 s[4:11], s[0:1], 0
    rdna_smem(c, &n, 2, 12, 0, 125, 32, 0, 0);     // s_load_dwordx4 s[12:15], s[0:1], 32
    rdna_smem(c, &n, 10, 16, 4, 125, 0, 0, 0);     // s_buffer_load_dwordx4 s[16:19], s[4:7], 0
    rdna_smem(c, &n, 12, 20, 4, 125, 16, 0, 0);    // s_buffer_load_dwordx16 s[20:35], s[4:7], 16
    c[n++] = rdna_vop1(1, 0, 16);
    c[n++] = rdna_vop1(1, 1, 20);
    c[n++] = rdna_vop1(1, 2, 12);
    c[n++] = rdna_vop1(1, 3, 21);
    c[n++] = 0xf800000fu; c[n++] = 0x03020100u;    // exp mrt0 v0..v3
    c[n++] = rdna_sopp(1, 0);
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 40; gp.vgprs = 4;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "win5(ro-ps) translate: %s", why);
    if (msl) {
      CHECK(strstr(msl, "#define XN_NOSLOW_SMEM 1\n") != NULL, "win5(ro-ps) must emit XN_NOSLOW_SMEM");
      CHECK(strstr(msl, "#define XN_CONST_SMEM 1\n") != NULL, "win5(ro-ps) must emit XN_CONST_SMEM");
      CHECK(strstr(msl, "return median3(a, b, c);") != NULL, "win5(ro-ps) fast_math g_med3 uses median3");
      char herr[256] = "";
      int hrc = run_win5_noslow_harness(work_dir, "ro_ps", msl, 1, 0, herr);
      if (hrc < 0) INTERNAL_ERR("win5(ro-ps) harness setup failed: %s", herr);
      else CHECK(hrc == 0, "win5(ro-ps) live MSL parity failed: %s", herr);
      free(msl);
    }
    // fast_math == 0 must not define XN_FAST_MATH (keeps IEEE NaN g_med3)
    gpuOptions gopt_ieee = gopt; gopt_ieee.fast_math = 0;
    msl = NULL;
    CHECK(gpuTranslateOpts(&gp, &gopt_ieee, &msl, &mlen, &ref, why) == GPU_OK, "win5(ieee) translate: %s", why);
    if (msl) {
      CHECK(strstr(msl, "#define XN_FAST_MATH 1") == NULL, "win5(ieee) must not define XN_FAST_MATH");
      free(msl);
    }
  }
  // Case 2: a storing compute shader uses window[0] as the zero page, without XN_CONST_SMEM; same comparison.
  {
    uint32_t c[40]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);       // s_load_dwordx4 s[4:7], s[0:1], 0
    rdna_smem(c, &n, 2, 8, 0, 125, 16, 0, 0);      // s_load_dwordx4 s[8:11], s[0:1], 16
    rdna_smem(c, &n, 10, 12, 4, 125, 0, 0, 0);     // s_buffer_load_dwordx4 s[12:15], s[4:7], 0
    rdna_smem(c, &n, 10, 16, 4, 125, 16, 0, 0);    // s_buffer_load_dwordx4 s[16:19], s[4:7], 16
    c[n++] = rdna_vop1(1, 0, 12);
    c[n++] = rdna_vop1(1, 1, 16);
    rdna_global_store_dword(c, &n, 0, 1, 0);
    c[n++] = rdna_sopp(1, 0);
    gpuProgram gp = {0};
    gp.stage = GPU_COMPUTE; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.group[0] = 32; gp.group[1] = 1; gp.group[2] = 1;
    gp.code = c; gp.words = n; gp.sgprs = 24; gp.vgprs = 2;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "win5(store-cs) translate: %s", why);
    if (msl) {
      CHECK(strstr(msl, "#define XN_NOSLOW_SMEM 1\n") != NULL, "win5(store-cs) must emit XN_NOSLOW_SMEM");
      CHECK(strstr(msl, "#define XN_CONST_SMEM 1") == NULL, "win5(store-cs) must NOT emit XN_CONST_SMEM");
      CHECK(strstr(msl, "(const constant uint *)") == NULL, "win5(store-cs) K2: zero constant casts");
      char herr[256] = "";
      int hrc = run_win5_noslow_harness(work_dir, "store_cs", msl, 0, 0, herr);
      if (hrc < 0) INTERNAL_ERR("win5(store-cs) harness setup failed: %s", herr);
      else CHECK(hrc == 0, "win5(store-cs) live MSL parity failed: %s", herr);
      free(msl);
    }
  }
  // Case 3 (Dynamic so != R_NULL, negative off < 0, unaligned off=6, large off=65536): must emit _hu_dyn.
  {
    uint32_t c[40]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    c[n++] = rdna_sop1(3, 2, 128 + 4);             // s_mov_b32 s2, 4 (dynamic offset reg)
    rdna_smem(c, &n, 2, 4, 0, 2, 0, 0, 0);         // s_load_dwordx4 with dynamic so=s2 -> _hu_dyn
    rdna_smem(c, &n, 2, 8, 0, 125, -16, 0, 0);     // s_load_dwordx4 with negative off=-16 -> _hu_dyn
    rdna_smem(c, &n, 2, 12, 0, 125, 6, 0, 0);      // s_load_dwordx4 with unaligned off=6 -> _hu_dyn
    rdna_smem(c, &n, 2, 16, 0, 125, 65536, 0, 0);  // s_load_dwordx4 with off=65536 -> _hu_dyn
    rdna_smem(c, &n, 10, 20, 4, 2, 0, 0, 0);       // s_buffer_load_dwordx4 with dynamic so=s2 -> _hu_dyn
    rdna_smem(c, &n, 10, 24, 4, 2, 16, 0, 0);      // s_buffer_load_dwordx4 with dynamic so=s2 -> _hu_dyn
    c[n++] = rdna_vop1(1, 0, 20);
    c[n++] = rdna_vop1(1, 1, 24);
    c[n++] = rdna_vop1(1, 2, 12);
    c[n++] = rdna_vop1(1, 3, 16);
    c[n++] = 0xf800000fu; c[n++] = 0x03020100u;
    c[n++] = rdna_sopp(1, 0);
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 32; gp.vgprs = 4;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "win5(dyn-fallback) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "g_sload4_hu_dyn(") != NULL && strstr(m0, "g_sload4_hu(") == NULL,
            "win5(dyn-fallback) dynamic/neg/unaligned/large s_load MUST emit g_sload4_hu_dyn");
      CHECK(m0 && strstr(m0, "g_sbuf4_hu_dyn(") != NULL && strstr(m0, "g_sbuf4_hu(") == NULL,
            "win5(dyn-fallback) dynamic s_buffer_load MUST emit g_sbuf4_hu_dyn");
      free(msl);
    }
  }
  // Case 4 (CODE / s_getpc_b64): must not emit XN_NOSLOW_SMEM.
  {
    uint32_t c[20]; uint32_t n = 0;
    c[n++] = rdna_sop1(31, 4, 0);                  // s_getpc_b64 s[4:5] -> usesCode=1
    rdna_smem(c, &n, 2, 8, 4, 125, 0, 0, 0);       // s_load_dwordx4 from code pointer
    rdna_smem(c, &n, 2, 12, 4, 125, 16, 0, 0);
    c[n++] = rdna_vop1(1, 0, 8);
    c[n++] = rdna_vop1(1, 1, 12);
    c[n++] = rdna_vop1(1, 2, 9);
    c[n++] = rdna_vop1(1, 3, 13);
    c[n++] = 0xf800000fu; c[n++] = 0x03020100u;
    c[n++] = rdna_sopp(1, 0);
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 20; gp.vgprs = 4;
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "win5(code-neg) translate: %s", why);
    if (msl) {
      CHECK(strstr(msl, "#define XN_NOSLOW_SMEM 1") == NULL, "win5(code-neg) CODE shader must NOT emit XN_NOSLOW_SMEM");
      free(msl);
    }
  }
}

// v_interp_p2_f16 must stay inside if(m126), as E_VINTRP does: a bare 16-bit stage_in value makes Apple's compiler for the M5 write a wrong spill.
static void test_vinterp_f16_stays_guarded(void) {
  uint32_t c[24]; uint32_t n = 0;
  // s_wqm_b32 exec_lo, exec_lo (SOP1 op 9, dst=126, src=126)
  c[n++] = rdna_sop1(9, 126, 126);
  // v_mov_b32 v3, 0 (pure op before interp so opPureUnguard is active)
  c[n++] = rdna_vop1(1, 3, 128);
  // v_interp_p1ll_f16 v4, attr0.x, v0 (E_VOP3 op 834, dst=4, s0=0 (a0.x low), s1=256+0 (bary i))
  c[n++] = (0x35u << 26) | (834u << 16) | 4u;
  c[n++] = 0u | (256u << 9);
  // v_interp_p2_f16 v4, attr0.x, v1, v4 (E_VOP3 op 858, dst=4, s0=0, s1=256+1 (bary j), s2=256+4)
  c[n++] = (0x35u << 26) | (858u << 16) | 4u;
  c[n++] = 0u | (257u << 9) | (260u << 18);
  // export mrt0 v4, v4, v4, v3 (en=0xf, target=0, done=1, compr=0, vm=0)
  rdna_exp(c, &n, 0xfu, 0u, 1u, 0u, 0u, 4u, 4u, 4u, 3u);
  c[n++] = rdna_sopp(1, 0);

  gpuProgram gp = {0};
  gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
  gp.export_format[0] = 9;
  gp.code = c; gp.words = n; gp.sgprs = 8; gp.vgprs = 8;
  gpuInit ini = {.kind = GPU_IN_BARY, .vgpr = 1, .reg = 0, .index = 1, .count = 2};
  gp.ninit = 1; gp.init = &ini;
  gp.nattr = 1; gp.attr[0].semantic = 0; gp.attr[0].flat = 0;
  gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 0;
  char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
  CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "vinterp_f16 translate: %s", why);
  if (msl) {
    const char *p = strstr(msl, "in_.a0l.x");
    CHECK(p != NULL, "vinterp_f16 must emit in_.a0l.x");
    if (p) {
      // Find the line immediately preceding the in_.a0l.x line: must be `if (m126) {`
      const char *bol = p;
      while (bol > msl && bol[-1] != '\n') bol--;
      const char *prev_end = (bol > msl) ? bol - 1 : msl;
      const char *prev_bol = prev_end;
      while (prev_bol > msl && prev_bol[-1] != '\n') prev_bol--;
      CHECK(strncmp(prev_bol, "if (m126) {", 11) == 0,
            "v_interp_p2_f16 must stay guarded by if (m126) { (prev line: %.40s)", prev_bol);
    }
    free(msl);
  }
}

// `if (m126)` in place of s_cbranch_execz/nz, and without the inner guards.
static void test_w2d1_lane_exec_branches(const char *work_dir) {
  (void)work_dir;
  char mcli[1024];
  int has_mcli = find_real_metal_cli(mcli);
  // Case 1 (Wave32 compute pure lane diamond): drops ANY(m126) AND inner if (m126), compiles with Metal 4.0.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = (0x3eu << 25) | (194u << 17) | (0u << 9) | 128u; // v_cmp_eq_u32 vcc, 0, v0
    c[n++] = rdna_sop1(60, 4, 106);                            // s_and_saveexec_b32 s4, vcc
    uint32_t br = n++;
    c[n++] = rdna_vop1(1, 2, 0);                               // v2 = s0
    rdna_global_store_dword(c, &n, 0, 2, 0);                   // global_store_dword (needs guard if execTrue==0)
    uint32_t skip = n;
    c[n++] = rdna_sop2(16, 126, 4, 126);                       // s_or_b32 exec_lo, exec_lo, s4
    c[n++] = rdna_sopp(1, 0);
    c[br] = rdna_sopp(8, (int16_t)(skip - br - 1));            // s_cbranch_execz skip
    gpuProgram gp = {0};
    gp.stage = GPU_COMPUTE; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.group[0] = 32; gp.group[1] = 1; gp.group[2] = 1;
    gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 8;
    gpuInit ini[2] = {
      {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2},
      {.kind = GPU_IN_LOCAL_ID, .vgpr = 1, .reg = 0, .index = 0, .count = 1},
    };
    gp.ninit = 2; gp.init = ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "w2d1(pos) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "ANY(") == NULL, "w2d1(pos) expected ZERO ANY() on pure lane exec diamond");
      const char *first_if = m0 ? strstr(m0, "if (m126) {") : NULL;
      CHECK(first_if != NULL && strstr(first_if + 11, "if (m126) {") == NULL,
            "w2d1(pos) expected single outer if (m126) { with inner guard elided");
      if (has_mcli) {
        char p_in[1024], p_out[1024], p_err[1024];
        snprintf(p_in, sizeof p_in, "%s/w2d1_pos.metal", getenv("TMPDIR"));
        snprintf(p_out, sizeof p_out, "%s/w2d1_pos.metallib", getenv("TMPDIR"));
        snprintf(p_err, sizeof p_err, "%s/w2d1_pos.err", getenv("TMPDIR"));
        FILE *f = fopen(p_in, "wb");
        if (f) { fwrite(msl, 1, mlen, f); fclose(f); }
        CHECK(compile_direct_metal_out(mcli, p_in, p_out, p_err), "w2d1(pos) must compile cleanly with Metal 4.0");
      }
      free(msl);
    }
  }
  // Case 2 (Negative — live-out SGPR written inside diamond): must KEEP ANY().
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 6, 128);                             // s_mov_b32 s6, 0
    c[n++] = (0x3eu << 25) | (194u << 17) | (0u << 9) | 128u;  // v_cmp_eq_u32 vcc, 0, v0
    c[n++] = rdna_sop1(60, 4, 106);                            // s_and_saveexec_b32 s4, vcc
    uint32_t br = n++;
    c[n++] = rdna_sop1(3, 6, 129);                             // s_mov_b32 s6, 1 (live out at skip)
    uint32_t skip = n;
    c[n++] = rdna_sop2(16, 126, 4, 126);                       // s_or_b32 exec_lo, exec_lo, s4
    c[n++] = rdna_vop1(1, 2, 6);                               // v2 = s6
    rdna_global_store_dword(c, &n, 0, 2, 0);
    c[n++] = rdna_sopp(1, 0);
    c[br] = rdna_sopp(8, (int16_t)(skip - br - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_COMPUTE; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.group[0] = 32; gp.group[1] = 1; gp.group[2] = 1;
    gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 8;
    gpuInit ini[2] = {
      {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2},
      {.kind = GPU_IN_LOCAL_ID, .vgpr = 1, .reg = 0, .index = 0, .count = 1},
    };
    gp.ninit = 2; gp.init = ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "w2d1(liveout-neg) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "ANY(") != NULL, "w2d1(liveout-neg) MUST KEEP ANY() when SGPR is live-out");
      free(msl);
    }
  }
  // Case 3 (Negative — non-zeroExecPreserving EXEC widen inside diamond): must KEEP ANY().
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = (0x3eu << 25) | (194u << 17) | (0u << 9) | 128u;  // v_cmp_eq_u32 vcc, 0, v0
    c[n++] = rdna_sop1(60, 4, 106);                            // s_and_saveexec_b32 s4, vcc
    uint32_t br = n++;
    c[n++] = rdna_sop2(16, 126, 4, 126);                       // s_or_b32 exec_lo, exec_lo, s4 (re-enables inactive lanes)
    rdna_global_store_dword(c, &n, 0, 0, 0);
    uint32_t skip = n;
    c[n++] = rdna_sop1(3, 126, 4);                             // s_mov_b32 exec_lo, s4 (R_EXEC dead at skip)
    c[n++] = rdna_sopp(1, 0);
    c[br] = rdna_sopp(8, (int16_t)(skip - br - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_COMPUTE; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.group[0] = 32; gp.group[1] = 1; gp.group[2] = 1;
    gp.code = c; gp.words = n; gp.sgprs = 16; gp.vgprs = 8;
    gpuInit ini[2] = {
      {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2},
      {.kind = GPU_IN_LOCAL_ID, .vgpr = 1, .reg = 0, .index = 0, .count = 1},
    };
    gp.ninit = 2; gp.init = ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "w2d1(execwiden-neg) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "ANY(") != NULL, "w2d1(execwiden-neg) MUST KEEP ANY() when R widens EXEC");
      free(msl);
    }
  }
  // Case 4 (Negative — pixel shader implicit-derivative image_sample inside diamond): must KEEP ANY().
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = (0x3eu << 25) | (194u << 17) | (0u << 9) | 128u;  // v_cmp_eq_u32 vcc, 0, v0
    c[n++] = rdna_sop1(60, 16, 106);                           // s_and_saveexec_b32 s16, vcc
    uint32_t br = n++;
    c[n++] = (0x3cu << 26) | (32u << 18) | (1u << 8) | (1u << 3); // image_sample 2D dmask=1 (implicit deriv)
    c[n++] = (2u << 21) | (0u << 16) | (4u << 8) | 0u;         // ss=8, rs=0, vdst=4, vaddr=0
    uint32_t skip = n;
    c[n++] = rdna_sop2(16, 126, 16, 126);                      // s_or_b32 exec_lo, exec_lo, s16
    rdna_exp(c, &n, 0xfu, 0u, 1u, 0u, 0u, 4u, 4u, 4u, 4u);
    c[n++] = rdna_sopp(1, 0);
    c[br] = rdna_sopp(8, (int16_t)(skip - br - 1));
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 24; gp.vgprs = 8;
    gpuInit ini[2] = {
      {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 12},
      {.kind = GPU_IN_POS,  .vgpr = 1, .reg = 0, .index = 0, .count = 2},
    };
    gp.ninit = 2; gp.init = ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "";
    CHECK(gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK, "w2d1(ps-deriv-neg) translate: %s", why);
    if (msl) {
      const char *m0 = strstr(msl, "main0(");
      CHECK(m0 && strstr(m0, "ANY(") != NULL, "w2d1(ps-deriv-neg) MUST KEEP ANY() around implicit-derivative image_sample");
      free(msl);
    }
  }
}

static int run_negative_controls(const char *self_exe, const char *work_dir) {
  int caught = 0;
  const int expected_controls = 10;

  // Fault 1: Apple's `metal` with two output names (alpha.metallib, beta.metallib) for the same text gives different bytes, and the comparison finds
  // it.
  char metal_cli[1024];
  if (!find_real_metal_cli(metal_cli)) {
    INTERNAL_ERR("neg control 1: cannot locate metal CLI");
    return 2;
  }
  static const char msl_neg[] =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void main0(device uint *o [[buffer(0)]], uint id [[thread_position_in_grid]]) { o[id] = id * 3u + 7u; }\n";
  char in_p[1024], out_a[1024], out_b[1024], err_p[1024];
  snprintf(in_p, sizeof in_p, "%s/neg_in.metal", work_dir);
  snprintf(out_a, sizeof out_a, "%s/alpha.metallib", work_dir);
  snprintf(out_b, sizeof out_b, "%s/beta.metallib", work_dir);
  snprintf(err_p, sizeof err_p, "%s/neg_err.txt", work_dir);
  int fd = open(in_p, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  if (fd < 0 || !write_exact_fd(fd, msl_neg, sizeof msl_neg - 1) || close(fd) != 0) {
    if (fd >= 0) close(fd);
    INTERNAL_ERR("neg control 1: failed writing %s", in_p);
    return 2;
  }
  if (!compile_direct_metal_out(metal_cli, in_p, out_a, err_p) ||
      !compile_direct_metal_out(metal_cli, in_p, out_b, err_p)) {
    INTERNAL_ERR("neg control 1: metal CLI compile failed");
    return 2;
  }
  uint8_t *ba = NULL, *bb = NULL;
  size_t la = 0, lb = 0;
  if (!load_regular_file(out_a, &ba, &la) || !load_regular_file(out_b, &bb, &lb)) {
    free(ba); free(bb);
    INTERNAL_ERR("neg control 1: failed reading alpha/beta metallibs");
    return 2;
  }
  int diverged = (la != lb) || (memcmp(ba, bb, la) != 0);
  free(ba); free(bb);
  if (diverged) {
    printf("NEG_CONTROL_CAUGHT neg_0ee46f7_output_basename_uuid (alpha.metallib len=%zu vs beta.metallib len=%zu diverged as expected)\n",
           la, lb);
    caught++;
  } else {
    fprintf(stderr, "NEG_CONTROL_MISSED neg_0ee46f7_output_basename_uuid (alpha.metallib == beta.metallib)\n");
  }

  // Fault 2: --worker-metallib under temporary fake repositories must refuse (rc=2, message on stderr, nothing changed) when XNATIVE_CACHE_DIR is
  // unset, is <root>/caches/xnative, its child metallib, a deep path below it that does not exist, a symlink to it, a path with double slashes under
  // an empty root, or when XNATIVE_ROOT is empty.
  char neg_wout[1024], neg_wtmp[1024], fake_home[1024], fake_home_empty[1024];
  char fake_caches[1024], fake_xn[1024], fake_child[1024], fake_deep[1024];
  char fake_link[1024], fake_dupslash[1024];
  snprintf(neg_wout, sizeof neg_wout, "%s/neg_worker_out.bin", work_dir);
  snprintf(neg_wtmp, sizeof neg_wtmp, "%s/neg_worker_tmp", work_dir);
  snprintf(fake_home, sizeof fake_home, "%s/fake_root", work_dir);
  snprintf(fake_home_empty, sizeof fake_home_empty, "%s/fake_root_empty", work_dir);
  snprintf(fake_caches, sizeof fake_caches, "%s/caches", fake_home);
  snprintf(fake_xn, sizeof fake_xn, "%s/xnative", fake_caches);
  snprintf(fake_child, sizeof fake_child, "%s/metallib", fake_xn);
  snprintf(fake_deep, sizeof fake_deep, "%s/deep/nonexistent/subdir", fake_xn);
  snprintf(fake_link, sizeof fake_link, "%s/symlink_to_prod", work_dir);
  snprintf(fake_dupslash, sizeof fake_dupslash, "%s/caches///xnative/a//b", fake_home_empty);
  if (mkdir(neg_wtmp, 0700) != 0 || mkdir(fake_home, 0700) != 0 || mkdir(fake_home_empty, 0700) != 0 ||
      mkdir(fake_caches, 0700) != 0 || mkdir(fake_xn, 0700) != 0 ||
      symlink(fake_xn, fake_link) != 0) {
    INTERNAL_ERR("neg control 2: mkdir/symlink fake_root hierarchy failed");
    return 2;
  }
  DirTreeSnap fake_xn_before = {0}, fake_xn_after = {0};
  DirTreeSnap fake_empty_before = {0}, fake_empty_after = {0};
  if (!snapshot_tree(fake_xn, &fake_xn_before) || !snapshot_tree(fake_home_empty, &fake_empty_before)) {
    free_tree_snap(&fake_xn_before);
    free_tree_snap(&fake_empty_before);
    INTERNAL_ERR("neg control 2: snapshot_tree before failed");
    return 2;
  }
  char *wargv[] = {(char *)self_exe, "--worker-metallib", neg_wout, NULL};
  struct {
    const char *label;
    const char *cdir;
    int home_mode;
    const char *home_val;
  } neg2_cases[7] = {
    {"unset_cache", NULL, 1, fake_home},
    {"fake_prod_root", fake_xn, 1, fake_home},
    {"fake_prod_direct_child", fake_child, 1, fake_home},
    {"fake_prod_deep_nonexistent", fake_deep, 1, fake_home},
    {"fake_prod_symlink", fake_link, 1, fake_home},
    {"fake_prod_dup_slash_nonexistent", fake_dupslash, 1, fake_home_empty},
    {"unset_home", neg_wtmp, -1, NULL},
  };
  int neg2_ok = 1;
  for (int ci = 0; ci < 7; ci++) {
    char err_f[1024];
    snprintf(err_f, sizeof err_f, "%s/neg2_%d.err", work_dir, ci);
    int wrc = spawn_child_env_ex(self_exe, wargv, neg_wtmp, neg2_cases[ci].cdir, 1, NULL,
                                 neg2_cases[ci].home_mode, neg2_cases[ci].home_val, err_f);
    uint8_t *ebuf = NULL;
    size_t elen = 0;
    int has_msg = 0;
    if (load_regular_file(err_f, &ebuf, &elen) && ebuf && elen > 0) {
      char *es = malloc(elen + 1);
      if (es) {
        memcpy(es, ebuf, elen);
        es[elen] = '\0';
        has_msg = (strstr(es, "refusing unisolated or production XNATIVE_CACHE_DIR") != NULL);
        free(es);
      }
    }
    free(ebuf);
    if (wrc != 2 || !has_msg) {
      fprintf(stderr, "NEG_CONTROL_MISSED neg_worker_refuses_prod_cache[%s] (rc=%d has_refusal_msg=%d)\n",
              neg2_cases[ci].label, wrc, has_msg);
      neg2_ok = 0;
    }
  }
  char neg2_diff[256] = "";
  int fake_xn_clean = snapshot_tree(fake_xn, &fake_xn_after) &&
                      tree_snap_equal(&fake_xn_before, &fake_xn_after, neg2_diff) &&
                      snapshot_tree(fake_home_empty, &fake_empty_after) &&
                      tree_snap_equal(&fake_empty_before, &fake_empty_after, neg2_diff);
  free_tree_snap(&fake_xn_before);
  free_tree_snap(&fake_xn_after);
  free_tree_snap(&fake_empty_before);
  free_tree_snap(&fake_empty_after);
  if (neg2_ok && fake_xn_clean) {
    printf("NEG_CONTROL_CAUGHT neg_worker_refuses_prod_cache (all 7/7 fake-HOME cases refused rc=2 with diagnostic; fake prod trees equal before/after)\n");
    caught++;
  } else if (neg2_ok) {
    fprintf(stderr, "NEG_CONTROL_MISSED neg_worker_refuses_prod_cache (fake prod tree modified: %s)\n", neg2_diff);
  }

  // Fault 3: DirTreeSnap must notice a file written in a nested directory although the number of entries and the time of the top directory are
  // unchanged.
  char fake_prod[1024], fake_ml[1024], fake_file[1024];
  snprintf(fake_prod, sizeof fake_prod, "%s/fake_prod", work_dir);
  snprintf(fake_ml, sizeof fake_ml, "%s/metallib", fake_prod);
  snprintf(fake_file, sizeof fake_file, "%s/nested.metallib", fake_ml);
  if (mkdir(fake_prod, 0700) != 0 || mkdir(fake_ml, 0700) != 0) {
    INTERNAL_ERR("neg control 3: mkdir fake_prod failed");
    return 2;
  }
  int ffd = open(fake_file, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  if (ffd < 0 || !write_exact_fd(ffd, "ABCD", 4) || close(ffd) != 0) {
    if (ffd >= 0) close(ffd);
    INTERNAL_ERR("neg control 3: seed nested file failed");
    return 2;
  }
  DirTreeSnap s1 = {0}, s2 = {0};
  if (!snapshot_tree(fake_prod, &s1)) {
    INTERNAL_ERR("neg control 3: snapshot_tree before failed");
    return 2;
  }
  // Mutate nested file size (top-level fake_prod mtime and entry count stay unchanged!).
  int ffd2 = open(fake_file, O_WRONLY | O_APPEND | O_NOFOLLOW);
  if (ffd2 < 0 || !write_exact_fd(ffd2, "EFGH", 4) || close(ffd2) != 0) {
    if (ffd2 >= 0) close(ffd2);
    free_tree_snap(&s1);
    INTERNAL_ERR("neg control 3: mutate nested file failed");
    return 2;
  }
  if (!snapshot_tree(fake_prod, &s2)) {
    free_tree_snap(&s1);
    INTERNAL_ERR("neg control 3: snapshot_tree after failed");
    return 2;
  }
  char diff_why[256] = "";
  int nested_caught = !tree_snap_equal(&s1, &s2, diff_why);
  free_tree_snap(&s1);
  free_tree_snap(&s2);
  if (nested_caught) {
    printf("NEG_CONTROL_CAUGHT neg_recursive_snapshot_detects_nested_write (%s)\n", diff_why);
    caught++;
  } else {
    fprintf(stderr, "NEG_CONTROL_MISSED neg_recursive_snapshot_detects_nested_write\n");
  }

  // Fault 4: `wb.wlimit = wb.limit;` put into case B of the emitted g_winbase(): the comparison must notice the redirected 32-bit store.
  {
    uint32_t c[24]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);
    rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);
    rdna_smem(c, &n, 2, 8, 0, 125, 64, 0, 0);
    c[n++] = rdna_sop2(0, 4, 8, 4);
    c[n++] = rdna_vop2(37, 2, 0, 4);
    c[n++] = rdna_vop2(26, 1, 0, 128 + 2);
    rdna_global_store_dword(c, &n, 1, 2, 0);
    c[n++] = rdna_sopp(1, 0);
    ShaderBlob sb = {0};
    gpuProgram gp = {0};
    char why[160] = "", *msl = NULL, herr[256] = "";
    size_t msl_len = 0; gpuReflect ref = {0};
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    if (!build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3a1_neg", &sb) ||
        gpuOpen(sb.bytes, sb.len, &gp, why) != GPU_OK ||
        gpuTranslateOpts(&gp, &gopt, &msl, &msl_len, &ref, why) != GPU_OK || !msl) {
      free(msl); gpuClose(&gp); free(sb.bytes);
      INTERNAL_ERR("neg control 4: failed building/translating l3a1 synthetic shader: %s", why);
      return 2;
    }
    int hrc = run_l3a1_winbase_harness(work_dir, "neg_wlimit", msl, 0, 1, herr);
    free(msl); gpuClose(&gp); free(sb.bytes);
    if (hrc < 0) {
      INTERNAL_ERR("neg control 4: parity harness setup failed: %s", herr);
      return 2;
    }
    if (hrc != 0 && strstr(herr, "32-bit write-redirect") != NULL) {
      printf("NEG_CONTROL_CAUGHT neg_l3a1_winbase_32bit_write_redirect (%s)\n", herr);
      caught++;
    } else {
      fprintf(stderr, "NEG_CONTROL_MISSED neg_l3a1_winbase_32bit_write_redirect (rc=%d err=%s)\n", hrc, herr);
    }
  }

  // Fault 5: `ulong(bytes) > end32 - a` taken out of the emitted g_host_desc32(): the comparison must notice it at the border.
  {
    uint32_t c[16]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 3, 128);                 // s_mov_b32 s3, 0 (single-use s[2:3] -> unhoisted _cu)
    rdna_smem(c, &n, 2, 4, 2, 125, 0, 0, 0);       // s_load_dwordx4 s[4:7], s[2:3], 0
    c[n++] = rdna_vop2(37, 2, 0, 4);
    rdna_global_store_dword(c, &n, 0, 2, 0);
    c[n++] = rdna_sopp(1, 0);
    ShaderBlob sb = {0}; gpuProgram gp = {0};
    char why[160] = "", *msl = NULL, herr[256] = "";
    size_t msl_len = 0; gpuReflect ref = {0};
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    if (!build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3a3_neg", &sb) ||
        gpuOpen(sb.bytes, sb.len, &gp, why) != GPU_OK ||
        gpuTranslateOpts(&gp, &gopt, &msl, &msl_len, &ref, why) != GPU_OK || !msl) {
      free(msl); gpuClose(&gp); free(sb.bytes);
      INTERNAL_ERR("neg control 5: failed building/translating l3a3 synthetic shader: %s", why);
      return 2;
    }
    int hrc = run_l3a3_desc32_harness(work_dir, "neg_bnd", msl, 1, herr);
    free(msl); gpuClose(&gp); free(sb.bytes);
    if (hrc < 0) {
      INTERNAL_ERR("neg control 5: desc32 harness setup failed: %s", herr);
      return 2;
    }
    if (hrc != 0 && strstr(herr, "FAIL desc32[") != NULL) {
      printf("NEG_CONTROL_CAUGHT neg_l3a3_desc32_cross_boundary (%s)\n", herr);
      caught++;
    } else {
      fprintf(stderr, "NEG_CONTROL_MISSED neg_l3a3_desc32_cross_boundary (rc=%d err=%s)\n", hrc, herr);
    }
  }

  // Faults 6 and 7: the SSA verifier must catch a use before its definition and an operand number out of range.
  {
    uint32_t c[20]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);                 // s_mov_b32 s1, 0
    c[n++] = rdna_sop2(0, 4, 0, 129);              // s_add_u32 s4, s0, 1
    c[n++] = rdna_sop2(0, 5, 4, 1);                // s_add_u32 s5, s4, s1
    c[n++] = rdna_sopp(1, 0);                      // s_endpgm
    ShaderBlob sb = {0};
    if (!build_rdna_dxbc(0x20306u, 1, 4u, 0u, 32u, 1u, 1u, c, n, "l3b0_neg_verify", &sb)) {
      INTERNAL_ERR("neg control 6/7: build_rdna_dxbc failed");
      return 2;
    }
    gpuProgram gp = {0}; char why[160] = ""; gpuOptions gopt = {0}; gopt.env_resolved = 1;
    GpucIr ir = {0};
    if (gpuOpen(sb.bytes, sb.len, &gp, why) != GPU_OK || gpuBuildIr(&gp, &gopt, &ir, why) != GPU_OK) {
      gpuClose(&gp); free(sb.bytes);
      INTERNAL_ERR("neg control 6/7: gpuBuildIr failed: %s", why);
      return 2;
    }
    // Control 6: find an instruction with nargs >= 1 and mutate arg[0] to its own dst
    uint32_t mut_idx = UINT32_MAX;
    IrVal saved_arg = IR_VAL_NONE;
    for (uint32_t i = 0; i < ir.ninst; i++) {
      if (ir.insts[i].kind == IR_SALU && ir.insts[i].nargs >= 1u && ir.insts[i].dst != IR_VAL_NONE) {
        mut_idx = i;
        saved_arg = ir.arg_pool[ir.insts[i].arg_off];
        break;
      }
    }
    if (mut_idx == UINT32_MAX) {
      gpucIrFree(&ir); gpuClose(&gp); free(sb.bytes);
      INTERNAL_ERR("neg control 6/7: no SALU with args found");
      return 2;
    }
    char verr[160] = "";
    ir.arg_pool[ir.insts[mut_idx].arg_off] = ir.insts[mut_idx].dst;
    if (gpucIrVerify(&ir, verr, sizeof verr) != 0 && strstr(verr, "same-block val") != NULL) {
      printf("NEG_CONTROL_CAUGHT neg_l3b0_ir_bad_dominance (%s)\n", verr);
      caught++;
    } else {
      fprintf(stderr, "NEG_CONTROL_MISSED neg_l3b0_ir_bad_dominance (verr=%s)\n", verr);
    }
    // Control 7: dangling out-of-range SSA value operand
    verr[0] = 0;
    ir.arg_pool[ir.insts[mut_idx].arg_off] = ir.nval + 99u;
    if (gpucIrVerify(&ir, verr, sizeof verr) != 0 && strstr(verr, "dangling val") != NULL) {
      printf("NEG_CONTROL_CAUGHT neg_l3b0_ir_dangling_val (%s)\n", verr);
      caught++;
    } else {
      fprintf(stderr, "NEG_CONTROL_MISSED neg_l3b0_ir_dangling_val (verr=%s)\n", verr);
    }
    ir.arg_pool[ir.insts[mut_idx].arg_off] = saved_arg;
    gpucIrFree(&ir); gpuClose(&gp); free(sb.bytes);
  }

  // Fault 8: block inst_off == nblk_insts must be refused without a read out of bounds.
  {
    uint32_t c[8]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 0, 128);
    c[n++] = rdna_sopp(1, 0);
    gpuProgram gp = {0};
    gp.stage = GPU_COMPUTE; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.code = c; gp.words = n; gp.sgprs = 8; gp.vgprs = 4;
    gp.group[0] = 32; gp.group[1] = 1; gp.group[2] = 1;
    gpuOptions gopt = {0}; gopt.env_resolved = 1;
    GpucIr ir = {0}; char why[160] = "", verr[160] = "";
    if (gpuBuildIr(&gp, &gopt, &ir, why) == GPU_OK) {
      uint32_t saved_off = ir.blocks[0].inst_off;
      ir.blocks[0].inst_off = ir.nblk_insts; // OOB slice.
      if (gpucIrVerify(&ir, verr, sizeof verr) != 0 && strstr(verr, "inst slice") != NULL) {
        printf("NEG_CONTROL_CAUGHT neg_l3b0_ir_oob_inst_slice (%s)\n", verr);
        caught++;
      } else {
        fprintf(stderr, "NEG_CONTROL_MISSED neg_l3b0_ir_oob_inst_slice (verr=%s)\n", verr);
      }
      ir.blocks[0].inst_off = saved_off;
      gpucIrFree(&ir);
    } else {
      fprintf(stderr, "NEG_CONTROL_MISSED neg_l3b0_ir_oob_inst_slice (build failed: %s)\n", why);
    }
  }

  // Fault 9: diamond 0->{1,2}->3 where block 3 does not list 2 as a predecessor although 2->3 is a successor edge
  {
    IrBlock blks[4] = {0};
    int32_t preds[3] = {0, 0, 1};
    uint32_t rpo[4] = {0, 1, 2, 3};
    blks[0] = (IrBlock){.id = 0, .reachable = 1, .rpo = 0, .idom = 0, .nsucc = 2, .succ = {1, 2}, .inst_off = 0, .ninst = 1};
    blks[1] = (IrBlock){.id = 1, .reachable = 1, .rpo = 1, .idom = 0, .npred = 1, .pred_off = 0, .nsucc = 1, .succ = {3}, .inst_off = 1, .ninst = 1};
    blks[2] = (IrBlock){.id = 2, .reachable = 1, .rpo = 2, .idom = 0, .npred = 1, .pred_off = 1, .nsucc = 1, .succ = {3}, .inst_off = 2, .ninst = 1};
    blks[3] = (IrBlock){.id = 3, .reachable = 1, .rpo = 3, .idom = 0, .npred = 1, .pred_off = 2, .nsucc = 0, .succ = {-1, -1}, .inst_off = 3, .ninst = 1};
    IrInst insts[4] = {
      {.id = 0, .block = 0, .pos = 0, .kind = IR_BRANCH, .type = IR_T_VOID, .dst = IR_VAL_NONE},
      {.id = 1, .block = 1, .pos = 0, .kind = IR_JUMP,   .type = IR_T_VOID, .dst = IR_VAL_NONE},
      {.id = 2, .block = 2, .pos = 0, .kind = IR_JUMP,   .type = IR_T_VOID, .dst = IR_VAL_NONE},
      {.id = 3, .block = 3, .pos = 0, .kind = IR_END,    .type = IR_T_VOID, .dst = IR_VAL_NONE},
    };
    uint32_t blk_insts[4] = {0, 1, 2, 3};
    GpucIr ir = {
      .blocks = blks, .nblock = 4, .rpo_order = rpo, .nrpo = 4, .reducible = 1,
      .insts = insts, .ninst = 4, .pred_pool = preds, .npred_pool = 3,
      .blk_insts = blk_insts, .nblk_insts = 4,
    };
    char verr[160] = "";
    if (gpucIrVerify(&ir, verr, sizeof verr) != 0 && strstr(verr, "pred/succ") != NULL) {
      printf("NEG_CONTROL_CAUGHT neg_l3b0_ir_pred_succ_mismatch (%s)\n", verr);
      caught++;
    } else {
      fprintf(stderr, "NEG_CONTROL_MISSED neg_l3b0_ir_pred_succ_mismatch (verr=%s)\n", verr);
    }
  }

  // Fault 10: the lane-3 mask taken out of the emitted g_sbuf4_hu: the comparison must notice the read past the end.
  {
    uint32_t c[32]; uint32_t n = 0;
    c[n++] = rdna_sop1(3, 1, 128);
    rdna_smem(c, &n, 2, 4, 0, 125, 0, 0, 0);
    rdna_smem(c, &n, 10, 8, 4, 125, 0, 0, 0);
    rdna_smem(c, &n, 10, 12, 4, 125, 16, 0, 0);
    c[n++] = rdna_vop1(1, 0, 8);
    c[n++] = rdna_vop1(1, 1, 12);
    c[n++] = rdna_vop1(1, 2, 9);
    c[n++] = rdna_vop1(1, 3, 13);
    c[n++] = 0xf800000fu; c[n++] = 0x03020100u;
    c[n++] = rdna_sopp(1, 0);
    gpuProgram gp = {0};
    gp.stage = GPU_PIXEL; gp.flags = GPU_F_WAVE32 | GPU_F_DX10_CLAMP; gp.float_mode = 0xc0u;
    gp.export_format[0] = 9;
    gp.code = c; gp.words = n; gp.sgprs = 20; gp.vgprs = 4;
    gpuInit ini = {.kind = GPU_IN_USER, .vgpr = 0, .reg = 0, .index = 0, .count = 2};
    gp.ninit = 1; gp.init = &ini;
    gpuOptions gopt = {0}; gopt.env_resolved = 1; gopt.fast_math = 1;
    char *msl = NULL; size_t mlen = 0; gpuReflect ref = {0}; char why[160] = "", herr[256] = "";
    if (gpuTranslateOpts(&gp, &gopt, &msl, &mlen, &ref, why) == GPU_OK && msl) {
      int hrc = run_win5_noslow_harness(work_dir, "neg_tail", msl, 1, 1, herr);
      free(msl);
      if (hrc < 0) {
        INTERNAL_ERR("neg control 10: win5 harness setup failed: %s", herr);
        return 2;
      }
      if (hrc != 0 && strstr(herr, "FAIL sbuf4_hu partial-tail") != NULL) {
        printf("NEG_CONTROL_CAUGHT neg_win5_partial_tail_mask (%s)\n", herr);
        caught++;
      } else {
        fprintf(stderr, "NEG_CONTROL_MISSED neg_win5_partial_tail_mask (rc=%d err=%s)\n", hrc, herr);
      }
    } else {
      free(msl);
      INTERNAL_ERR("neg control 10: translate failed: %s", why);
      return 2;
    }
  }

  if (caught == expected_controls) {
    printf("test_shader_determinism --neg: ALL %d/%d negative controls caught (exiting 1)\n", caught, expected_controls);
    return 1;
  }
  fprintf(stderr, "test_shader_determinism --neg: ONLY %d/%d negative controls caught (failing with 0)\n", caught, expected_controls);
  return 0;
}

int main(int argc, char **argv) {
  int neg_mode = 0;
  int worker_mode = 0; // 1 = msl, 2 = metallib
  int probe_look_mode = -1;
  int probe_corrupt_mode = 0;
  int probe_mc_mode = -1;
  const char *worker_out = NULL;
  const char *corpus_dir = NULL;
  const char *cache_dir_arg = NULL;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--neg") == 0) {
      neg_mode = 1;
    } else if (strcmp(argv[i], "--worker-msl") == 0 && i + 1 < argc) {
      worker_mode = 1;
      worker_out = argv[++i];
    } else if (strcmp(argv[i], "--worker-metallib") == 0 && i + 1 < argc) {
      worker_mode = 2;
      worker_out = argv[++i];
    } else if (strcmp(argv[i], "--corpus-dir") == 0 && i + 1 < argc) {
      corpus_dir = argv[++i];
    } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
      cache_dir_arg = argv[++i];
    } else if (strcmp(argv[i], "--probe-gpuc-look") == 0 && i + 1 < argc) {
      probe_look_mode = atoi(argv[++i]);
    } else if (strcmp(argv[i], "--probe-corrupt-cache") == 0) {
      probe_corrupt_mode = 1;
    } else if (strcmp(argv[i], "--probe-metallib-counters") == 0 && i + 1 < argc) {
      probe_mc_mode = atoi(argv[++i]);
    } else {
      fprintf(stderr, "usage: %s [--neg] [--corpus-dir <dir>]\n", argv[0]);
      return 2;
    }
  }

  if (worker_mode) {
    return run_worker(worker_mode == 2, worker_out, corpus_dir, cache_dir_arg);
  }
  if (probe_look_mode >= 0) {
    return run_probe_gpuc_look(probe_look_mode);
  }
  if (probe_corrupt_mode) {
    return run_probe_corrupt_cache();
  }
  if (probe_mc_mode >= 0) {
    return run_probe_metallib_counters(probe_mc_mode);
  }

  // Recursively snapshot <repo>/caches/xnative before setting isolated temp cache dir.
  char prod_cache[PATH_MAX] = "";
  DirTreeSnap snap_before = {0}, snap_after = {0};
  int check_prod = 0;
  if (xnRepoPath(prod_cache, sizeof prod_cache, "caches/xnative")) {
    if (!snapshot_tree(prod_cache, &snap_before)) {
      fprintf(stderr, "INTERNAL_ERROR: failed recursive snapshot of %s\n", prod_cache);
      return 2;
    }
    check_prod = 1;
  }

  // Isolate parent's own TMPDIR & XNATIVE_CACHE_DIR before any metal.c / gfx_pso.c call.
  char work_dir[] = XN_TEST_TMP "/xn_shader_det_XXXXXX";
  if (!mkdtemp(work_dir)) {
    free_tree_snap(&snap_before);
    fprintf(stderr, "INTERNAL_ERROR: mkdtemp failed: %s\n", strerror(errno));
    return 2;
  }
  char p_tmp[1024], p_cache[1024];
  snprintf(p_tmp, sizeof p_tmp, "%s/parent_tmp", work_dir);
  snprintf(p_cache, sizeof p_cache, "%s/parent_cache", work_dir);
  if (mkdir(p_tmp, 0700) != 0 || mkdir(p_cache, 0700) != 0 ||
      setenv("TMPDIR", p_tmp, 1) != 0 ||
      setenv("XNATIVE_CACHE_DIR", p_cache, 1) != 0 ||
      setenv("XNATIVE_NO_STAGE_CACHE", "1", 1) != 0) {
    rm_rf_temp(work_dir);
    free_tree_snap(&snap_before);
    fprintf(stderr, "INTERNAL_ERROR: failed isolating parent temp/cache env\n");
    return 2;
  }

  int rc = 0;
  if (neg_mode) {
    rc = run_negative_controls(argv[0], work_dir);
  } else {
    test_fingerprint_and_keys(argv[0], work_dir);
    test_two_process_determinism(argv[0], work_dir, corpus_dir);
    test_l3a1_winbase(work_dir);
    test_l3a2_noinline_cliff();
    test_l3a3_const_smem(work_dir);
    test_l3b0_ssa_ir();
    test_l3b2a_relooper_collapse();
    test_l3b2b_zero_broadcast_uniform();
    test_l3b2c_domtree_mem_cse();
    test_l3b2d_whole_cfg_mulleg();
    test_l3b2e1_coalesced_smem_and_fetchD_h();
    test_l3b2e2_vgpr_and_mask_uniformity();
    test_l3b2e3_fused_bload_bstore();
    test_wave_split_tg64();
    test_win5_noslow_smem_and_med3(work_dir);
    test_vinterp_f16_stays_guarded();
    test_w2d1_lane_exec_branches(work_dir);
    if (check_prod) {
      if (!snapshot_tree(prod_cache, &snap_after)) {
        INTERNAL_ERR("failed post-test recursive snapshot of %s", prod_cache);
      } else {
        char diff_why[256] = "";
        CHECK(tree_snap_equal(&snap_before, &snap_after, diff_why),
              "production cache tree %s was modified during test: %s", prod_cache, diff_why);
      }
    }
    if (g_internal_err) {
      rc = 2;
    } else if (g_fails > 0) {
      fprintf(stderr, "test_shader_determinism: FAILED (%d/%d checks failed)\n", g_fails, g_checks);
      rc = 1;
    } else {
      printf("test_shader_determinism: ALL %d checks PASSED (prod_cache_tree_untouched=%d entries=%zu)\n",
             g_checks, check_prod, snap_before.count);
      rc = 0;
    }
  }

  if (neg_mode && check_prod) {
    char diff_why[256] = "";
    if (!snapshot_tree(prod_cache, &snap_after) || !tree_snap_equal(&snap_before, &snap_after, diff_why)) {
      fprintf(stderr, "INTERNAL_ERROR: production cache tree %s modified during --neg (%s)!\n",
              prod_cache, diff_why);
      rc = 2;
    }
  }

  free_tree_snap(&snap_before);
  free_tree_snap(&snap_after);
  rm_rf_temp(work_dir);
  return rc;
}
