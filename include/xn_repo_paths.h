// xn_repo_paths.h: resolve repo-local directories relative to the executable (zero external/home paths).
#ifndef XN_REPO_PATHS_H
#define XN_REPO_PATHS_H

#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static inline int xnRepoIsDir(const char *p) {
  struct stat st;
  return p && *p && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static inline int xnRepoIsFile(const char *p) {
  struct stat st;
  return p && *p && stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

// Writes the absolute repository root directory into `out` (returns 1 on success, 0 on failure).
// Search order:
//   1. XNATIVE_ROOT environment variable (if set and a directory).
//   2. Walk up from the executable's resolved path looking for a directory containing both `Makefile` and `src/`.
//   3. Walk up from the current working directory looking for `Makefile` and `src/`.
//   4. Current working directory as last resort.
static inline int xnRepoRoot(char *out, size_t cap) {
  if (!out || cap < 2) return 0;
  out[0] = '\0';
  const char *env_root = getenv("XNATIVE_ROOT");
  if (env_root && *env_root) {
    char resolved[PATH_MAX];
    if (realpath(env_root, resolved) && xnRepoIsDir(resolved)) {
      int n = snprintf(out, cap, "%s", resolved);
      if (n > 0 && (size_t)n < cap) return 1;
    }
  }

  char starts[2][PATH_MAX];
  int nstarts = 0;

  char exe_raw[PATH_MAX];
  uint32_t exe_sz = (uint32_t)sizeof exe_raw;
  if (_NSGetExecutablePath(exe_raw, &exe_sz) == 0) {
    char exe_real[PATH_MAX];
    if (realpath(exe_raw, exe_real)) {
      char *slash = strrchr(exe_real, '/');
      if (slash && slash != exe_real) *slash = '\0';
      snprintf(starts[nstarts++], sizeof starts[0], "%s", exe_real);
    }
  }
  char cwd[PATH_MAX];
  if (getcwd(cwd, sizeof cwd)) {
    snprintf(starts[nstarts++], sizeof starts[0], "%s", cwd);
  }

  for (int i = 0; i < nstarts; i++) {
    char cur[PATH_MAX];
    snprintf(cur, sizeof cur, "%s", starts[i]);
    for (int depth = 0; depth < 8; depth++) {
      char mk[PATH_MAX], sd[PATH_MAX];
      int n1 = snprintf(mk, sizeof mk, "%s/Makefile", cur);
      int n2 = snprintf(sd, sizeof sd, "%s/src", cur);
      if (n1 > 0 && (size_t)n1 < sizeof mk && n2 > 0 && (size_t)n2 < sizeof sd &&
          xnRepoIsFile(mk) && xnRepoIsDir(sd)) {
        int n = snprintf(out, cap, "%s", cur);
        return (n > 0 && (size_t)n < cap) ? 1 : 0;
      }
      char *slash = strrchr(cur, '/');
      if (!slash || slash == cur) break;
      *slash = '\0';
    }
  }

  if (nstarts > 0) {
    int n = snprintf(out, cap, "%s", starts[nstarts - 1]);
    return (n > 0 && (size_t)n < cap) ? 1 : 0;
  }
  return 0;
}

// Joins `<repo_root>/<rel>` into `out` (returns 1 on success, 0 on failure/truncation).
static inline int xnRepoPath(char *out, size_t cap, const char *rel) {
  char root[PATH_MAX];
  if (!out || cap < 2 || !rel) return 0;
  if (!xnRepoRoot(root, sizeof root)) return 0;
  while (*rel == '/') rel++;
  int n = *rel ? snprintf(out, cap, "%s/%s", root, rel) : snprintf(out, cap, "%s", root);
  return (n > 0 && (size_t)n < cap) ? 1 : 0;
}

#endif // XN_REPO_PATHS_H
