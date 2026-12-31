// The one file with the player's choices, shared by the launcher and the menu in the game. Pure C, no window, no game.
// Text, one "key = choice" a line, "#" at the start of a line is a comment, the last line of a key counts. The choice is the text the menu or the
// launcher shows: older versions read the same words, so a word that is in use never changes. Each side changes only the keys it owns and only those
// that were changed. Everything else, unknown keys and comments included, stays as it is.
// Writing: read again, change, write a new file beside it, rename. The folder is locked meanwhile, so that two writers cannot lose each other's
// change. Benchmarks never read this file: only a start for playing names it (XNATIVE_GFX_FILE).
#ifndef XN_PLAYER_FILE_H
#define XN_PLAYER_FILE_H
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef XN_PF_FLUSH   // the text is on the disk before the name is: else a power cut leaves an empty file
#define XN_PF_FLUSH(fd) (fcntl(fd, F_BARRIERFSYNC) && fsync(fd))
#endif
enum { XN_PF_MAX = 65536 };   // bytes; a larger file is not ours
typedef struct { const char *key, *value; } XnPfSet;
// The keys the launcher owns. The menu's keys are the rows of kXnGm (xn_gfx_menu.h).
static const char *const kXnPfLauncher[] = {"console", "output_resolution", "quality_preset", "hdr"};
typedef struct { const char *key, *value; size_t key_n, value_n; } XnPfLine;
static inline bool xnPfBlank(char c) { return c == ' ' || c == '\t' || c == '\r'; }
static inline XnPfLine xnPfLine(const char *s, size_t n) {   // key NULL: a comment, an empty line or no "="
  XnPfLine l = {0};
  const char *e = s + n;
  while (s < e && xnPfBlank(*s)) s++;
  while (e > s && xnPfBlank(e[-1])) e--;
  const char *eq = s < e && *s != '#' ? memchr(s, '=', (size_t)(e - s)) : NULL;
  if (!eq) return l;
  const char *k = eq, *v = eq + 1;
  while (k > s && xnPfBlank(k[-1])) k--;
  while (v < e && xnPfBlank(*v)) v++;
  if (k == s) return l;
  return (XnPfLine){s, v, (size_t)(k - s), (size_t)(e - v)};
}
static inline bool xnPfIs(const XnPfLine *l, const char *key) { return l->key && l->key_n == strlen(key) && !memcmp(l->key, key, l->key_n); }
// A line that begins with `key`, damaged or not: also "kid_mode On" and "kid_mode#= On", but not another key such as "kid_mode_x = On".
static inline bool xnPfBegins(const char *s, size_t n, const char *key) {
  const size_t k = strlen(key);
  while (n && xnPfBlank(*s)) s++, n--;
  if (n < k || memcmp(s, key, k)) return false;
  const char c = n > k ? s[k] : 0;
  return !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_');
}
// The last line of `key`. False: none, or the value does not fit.
static inline bool xnPfGet(const char *text, const char *key, char *out, size_t cap) {
  bool have = false;
  while (*text) {
    const size_t n = strcspn(text, "\n");
    const XnPfLine l = xnPfLine(text, n);
    if (xnPfIs(&l, key)) {
      have = l.value_n < cap;
      if (have) { memcpy(out, l.value, l.value_n); out[l.value_n] = 0; }
    }
    text += n + (text[n] == '\n');
  }
  return have;
}
// A row that is "On" or "Off", for one that must not be lost in silence. XN_PF_NONE: a whole file that says nothing about it. XN_PF_DAMAGED: its last line says
// neither, or it has no line and the file is empty or stops in the middle of a line (xnPfWrite never leaves such a file).
typedef enum { XN_PF_OFF, XN_PF_ON, XN_PF_NONE, XN_PF_DAMAGED } XnPfOnOff;
static inline XnPfOnOff xnPfOnOff(const char *text, const char *key) {
  const char *s = text, *last = NULL;
  size_t last_n = 0;
  while (*s) {
    const size_t n = strcspn(s, "\n");
    if (xnPfBegins(s, n, key)) { last = s; last_n = n; }
    s += n + (s[n] == '\n');
  }
  if (last) {
    const XnPfLine l = xnPfLine(last, last_n);
    if (xnPfIs(&l, key) && l.value_n == 2 && !memcmp(l.value, "On", 2)) return XN_PF_ON;
    return xnPfIs(&l, key) && l.value_n == 3 && !memcmp(l.value, "Off", 3) ? XN_PF_OFF : XN_PF_DAMAGED;
  }
  return !text[strspn(text, " \t\r\n")] || s[-1] != '\n' ? XN_PF_DAMAGED : XN_PF_NONE;
}
static inline bool xnPfFits(const char *s, bool key) {   // what can be read back as it was
  const size_t n = strlen(s);
  if (!n || n > 120 || xnPfBlank(s[0]) || xnPfBlank(s[n - 1]) || strpbrk(s, "\n")) return false;
  return !key || (s[0] != '#' && !strchr(s, '='));
}
// `old` with the keys of `set` changed, for free(). Damaged lines of these keys go. A key stays on its line; a new one goes to the end, and so does one with a "profile" line behind it, which
// would win over it. NULL: out of memory, or a key or value that cannot be written.
static inline char *xnPfMerge(const char *old, const XnPfSet *set, int n) {
  size_t cap = strlen(old) + 2;
  for (int i = 0; i < n; i++) {
    if (!xnPfFits(set[i].key, true) || !xnPfFits(set[i].value, false)) return NULL;
    cap += strlen(set[i].key) + strlen(set[i].value) + 5;
  }
  char *out = malloc(cap);
  if (!out) return NULL;
  size_t at = 0;
  const char *profile = NULL;
  for (const char *p = old; *p;) {
    const size_t len = strcspn(p, "\n");
    const XnPfLine l = xnPfLine(p, len);
    if (xnPfIs(&l, "profile")) profile = p;
    p += len + (p[len] == '\n');
  }
  for (const char *p = old; *p;) {
    const size_t len = strcspn(p, "\n");
    const XnPfLine l = xnPfLine(p, len);
    int i = 0, bad = 0;
    while (i < n && !xnPfIs(&l, set[i].key)) i++;
    while (bad < n && !xnPfBegins(p, len, set[bad].key)) bad++;
    if (i < n) {   // the last of its lines takes the new value, earlier ones go
      const char *rest = p + len;
      bool later = false;
      for (const char *q = rest + (*rest == '\n'); *q && !later;) {
        const size_t m = strcspn(q, "\n");
        const XnPfLine k = xnPfLine(q, m);
        later = xnPfIs(&k, set[i].key);
        q += m + (q[m] == '\n');
      }
      if (!later && !(profile && profile > p)) at += (size_t)sprintf(out + at, "%s = %s\n", set[i].key, set[i].value);
    } else if (bad == n) {
      memcpy(out + at, p, len);
      at += len;
      out[at++] = '\n';
    }
    p += len + (p[len] == '\n');
  }
  out[at] = 0;
  for (int i = 0; i < n; i++) {
    char was[128];
    if (xnPfGet(out, set[i].key, was, sizeof was) && !strcmp(was, set[i].value)) continue;
    at += (size_t)sprintf(out + at, "%s = %s\n", set[i].key, set[i].value);
  }
  return out;
}
// The whole file, for free(). NULL: *err says why; ENOENT is a file that is not there yet.
static inline char *xnPfRead(const char *path, int *err) {
  *err = 0;
  FILE *fp = fopen(path, "r");
  if (!fp) { *err = errno; return NULL; }
  char *text = malloc(XN_PF_MAX + 1);
  const size_t n = text ? fread(text, 1, XN_PF_MAX + 1, fp) : 0;
  if (!text) *err = ENOMEM;
  else if (ferror(fp)) *err = EIO;
  else if (n > XN_PF_MAX) *err = EFBIG;
  else if (memchr(text, 0, n)) *err = EILSEQ;   // no text file
  fclose(fp);
  if (*err) { free(text); return NULL; }
  text[n] = 0;
  return text;
}
// 0, or an errno; then the file is as it was.
static inline int xnPfWrite(const char *path, const XnPfSet *set, int n) {
  char real[PATH_MAX], dir[PATH_MAX], tmp[PATH_MAX + 32];
  if (!realpath(path, real)) {   // a link keeps being a link; a new file is made where the path says
    if (errno != ENOENT) return errno;
    if (snprintf(real, sizeof real, "%s", path) >= (int)sizeof real) return ENAMETOOLONG;
  }
  snprintf(dir, sizeof dir, "%s", real);
  char *cut = strrchr(dir, '/');
  if (cut) cut[cut == dir] = 0; else snprintf(dir, sizeof dir, ".");
  const int lock = open(dir, O_RDONLY | O_CLOEXEC);
  if (lock < 0) return errno;
  int bad = EBUSY;
  for (int i = 0; i < 25 && bad; i++) {   // 50 ms at most: this may be the thread that shows the pictures
    if (!flock(lock, LOCK_EX | LOCK_NB)) bad = 0;
    else usleep(2000);
  }
  if (!bad) {
    char *old = xnPfRead(real, &bad), *text = NULL;
    if (old || bad == ENOENT) {
      text = xnPfMerge(old ? old : "# The choices of the player: the menu in the game (View + Menu on the pad, G on the keyboard) and the launcher.\n", set, n);
      bad = text ? 0 : EINVAL;
      if (text && strlen(text) > XN_PF_MAX) bad = EFBIG;
    }
    if (!bad && !(old && !strcmp(old, text))) {
      snprintf(tmp, sizeof tmp, "%s.new.%d", real, (int)getpid());
      FILE *fp = fopen(tmp, "w");
      if (!fp) bad = errno;
      else {
        if (fputs(text, fp) == EOF || fflush(fp) || XN_PF_FLUSH(fileno(fp))) bad = errno ? errno : EIO;
        if (fclose(fp) && !bad) bad = errno;
        if (!bad && rename(tmp, real)) bad = errno;
        if (bad) unlink(tmp);
      }
    }
    free(old);
    free(text);
  }
  close(lock);
  return bad;
}
// For a file that is there and could not be read: a new one with `set` takes its place, and the old one is kept as "<path>.unreadable" (then .unreadable-2 and
// so on; none is written over). The two change places in one step, so there is a file at `path` at every moment. 0, or an errno; then the file is as it was.
static inline int xnPfReplace(const char *path, const XnPfSet *set, int n, char *kept, size_t cap) {
  struct stat st;
  for (int i = 1; i < 100; i++) {
    const int len = i == 1 ? snprintf(kept, cap, "%s.unreadable", path) : snprintf(kept, cap, "%s.unreadable-%d", path, i);
    if (len < 0 || (size_t)len >= cap) return ENAMETOOLONG;
    if (!lstat(kept, &st)) continue;
    if (errno != ENOENT) return errno;
    int bad = xnPfWrite(kept, set, n);
    if (!bad && renamex_np(kept, path, RENAME_SWAP)) { bad = errno; unlink(kept); }
    return bad;
  }
  return EEXIST;
}
#endif
