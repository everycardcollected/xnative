// xn_copy_tree.h: copies a folder of saves so that a copy that breaks off is not taken for a whole one. Pure C.
// Every file is written under another name and renamed when it is complete. "manifest" comes last in its folder: a save version counts only with it.
#ifndef XN_COPY_TREE_H
#define XN_COPY_TREE_H
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static inline int xnCopyFile(const char *src, const char *dst) {
  char tmp[PATH_MAX];
  if (snprintf(tmp, sizeof tmp, "%s.new", dst) >= (int)sizeof tmp) return ENAMETOOLONG;
  FILE *in = fopen(src, "rb");
  if (!in) return errno;
  FILE *out = fopen(tmp, "wb");
  if (!out) { const int e = errno; fclose(in); return e; }
  uint8_t buf[65536];
  size_t n;
  int bad = 0;
  while (!bad && (n = fread(buf, 1, sizeof buf, in)) > 0) if (fwrite(buf, 1, n, out) != n) bad = errno ? errno : EIO;
  if (!bad && ferror(in)) bad = EIO;
  fclose(in);
  if (fclose(out) && !bad) bad = errno;
  if (!bad && chmod(tmp, 0644)) bad = errno;
  if (!bad && rename(tmp, dst)) bad = errno;
  if (bad) unlink(tmp);
  return bad;
}
// 0, or the errno of the first step that failed; names that begin with "." are left out.
static inline int xnCopyTree(const char *src, const char *dst) {
  struct stat st;
  if (stat(src, &st)) return errno;
  if (S_ISREG(st.st_mode)) return xnCopyFile(src, dst);
  if (!S_ISDIR(st.st_mode)) return 0;
  if (mkdir(dst, 0755) && errno != EEXIST) return errno;
  int bad = 0;
  for (int last = 0; last < 2 && !bad; last++) {
    DIR *d = opendir(src);
    if (!d) return errno;
    struct dirent *ent;
    while (!bad && (ent = readdir(d))) {
      char from[PATH_MAX], to[PATH_MAX];
      if (ent->d_name[0] == '.' || (strcmp(ent->d_name, "manifest") == 0) != last) continue;
      if (snprintf(from, sizeof from, "%s/%s", src, ent->d_name) >= (int)sizeof from || snprintf(to, sizeof to, "%s/%s", dst, ent->d_name) >= (int)sizeof to) bad = ENAMETOOLONG;
      else bad = xnCopyTree(from, to);
    }
    closedir(d);
  }
  return bad;
}
#endif
