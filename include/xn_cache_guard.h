// Keeps offline shader tools off the production cache tree (<repo>/caches/xnative). gpuc's metallib disk cache (src/gpuc/compile/metal.c) uses
// <repo>/caches/xnative/metallib when XNATIVE_CACHE_DIR is unset, so a test or tool that compiles shaders would write there (and break
// test_shader_determinism's "cache tree not modified" check). Call xnCacheGuard() first thing in main(), before any shader compile.
// XNATIVE_CACHE_DIR set: refused (returns nonzero) when it names the production tree, else used as is. Unset: a fresh mkdtemp directory under
// $TMPDIR, exported as XNATIVE_CACHE_DIR and removed at exit.
#ifndef XN_CACHE_GUARD_H
#define XN_CACHE_GUARD_H
#include "xn_repo_paths.h"
#include <ftw.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

// Nonzero when `dir` is the production cache tree (<repo>/caches/xnative) or inside it (case-insensitive: APFS).
static inline int xnCacheIsProd(const char *dir) {
  char prod[PATH_MAX], real[PATH_MAX], rprod[PATH_MAX];
  if (!dir || !*dir) return 0;
  if (strcasestr(dir, "/caches/xnative")) return 1;
  if (!xnRepoPath(prod, sizeof prod, "caches/xnative")) return 0;
  if (!realpath(dir, real)) snprintf(real, sizeof real, "%s", dir);
  if (!realpath(prod, rprod)) snprintf(rprod, sizeof rprod, "%s", prod);
  size_t n = strlen(rprod);
  return !strncasecmp(real, rprod, n) && (real[n] == 0 || real[n] == '/');
}
static char g_xn_cache_tmp[PATH_MAX];
static inline int xnCacheRm(const char *p, const struct stat *s, int t, struct FTW *f) { (void)s, (void)t, (void)f; return remove(p); }
static inline void xnCacheCleanup(void) {
  if (g_xn_cache_tmp[0]) nftw(g_xn_cache_tmp, xnCacheRm, 16, FTW_DEPTH | FTW_PHYS);
}
static inline int xnCacheGuard(const char *tool) {
  const char *c = getenv("XNATIVE_CACHE_DIR");
  if (c && *c) {
    if (xnCacheIsProd(c)) {
      fprintf(stderr, "%s: refusing XNATIVE_CACHE_DIR='%s' (the production cache tree; use a lane or temp dir)\n", tool, c);
      return 1;
    }
    return 0;
  }
  const char *t = getenv("TMPDIR");
  snprintf(g_xn_cache_tmp, sizeof g_xn_cache_tmp, "%s/xn-cache-%s.XXXXXX", t && *t ? t : "/tmp", tool);
  for (char *s = strrchr(g_xn_cache_tmp, '/') + 1; *s; s++) if (*s == '/') *s = '_';
  if (!mkdtemp(g_xn_cache_tmp)) { fprintf(stderr, "%s: mkdtemp %s failed\n", tool, g_xn_cache_tmp); g_xn_cache_tmp[0] = 0; return 1; }
  if (xnCacheIsProd(g_xn_cache_tmp) || setenv("XNATIVE_CACHE_DIR", g_xn_cache_tmp, 1) != 0) {
    fprintf(stderr, "%s: cannot isolate the shader cache (%s)\n", tool, g_xn_cache_tmp);
    return 1;
  }
  atexit(xnCacheCleanup);
  return 0;
}
#endif
