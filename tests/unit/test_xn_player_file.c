// The player's choices in one text file with two writers (include/xn_player_file.h). --neg: wrong claims, all must fail.
// The flush before the rename: counted, and refused when asked.
static int g_flushes, g_no_flush;
static int flushed(int fd) { (void)fd; g_flushes++; return g_no_flush; }
#define XN_PF_FLUSH(fd) flushed(fd)
#include "xn_player_file.h"
#include <signal.h>
#include <sys/wait.h>
static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; fprintf(stderr, "[FAIL] line %d: %s\n", __LINE__, #c); } } while (0)
static bool merged(const char *old, const XnPfSet *s, int n, const char *want) {
  char *t = xnPfMerge(old, s, n);
  const bool ok = t && want ? !strcmp(t, want) : t == NULL && want == NULL;
  if (!ok) fprintf(stderr, "got: %s\n", t ? t : "(null)");
  free(t);
  return ok;
}
#define M(old, want, ...) merged(old, (const XnPfSet[]){__VA_ARGS__}, (int)(sizeof((const XnPfSet[]){__VA_ARGS__}) / sizeof(XnPfSet)), want)
static char g_dir[PATH_MAX], g_file[PATH_MAX + 32];
static void put(const char *path, const char *t) { FILE *f = fopen(path, "w"); fputs(t, f); fclose(f); }
static bool is(const char *path, const char *want) { int e; char *t = xnPfRead(path, &e); const bool ok = t && !strcmp(t, want); if (!ok) fprintf(stderr, "file: %s\n", t ? t : strerror(e)); free(t); return ok; }

static void text(void) {
  char v[16];
  CHECK(xnPfGet("a = 1\n  a\t=  On, small  \r\nb=2", "a", v, sizeof v) && !strcmp(v, "On, small"));
  CHECK(xnPfGet("a = 1\nb=2", "b", v, sizeof v) && !strcmp(v, "2"));
  CHECK(!xnPfGet("# a = 1\nab = 1\nnonsense\n= 3\n", "a", v, sizeof v));
  CHECK(!xnPfGet("a = 0123456789abcdef", "a", v, sizeof v) && xnPfGet("a = 0123456789abcde", "a", v, sizeof v));
  CHECK(xnPfGet("a =\n", "a", v, sizeof v) && !*v);
  // One key changes, everything else stays as it is, letter for letter.
  CHECK(M("# mine\n\n  x=1 \r\nfuture key = 7\nnonsense\nhdr = Off\nlast = 2", "# mine\n\n  x=1 \r\nfuture key = 7\nnonsense\nhdr = On\nlast = 2\n", {"hdr", "On"}));
  CHECK(M("", "hdr = On\nconsole = Series S\n", {"hdr", "On"}, {"console", "Series S"}));
  CHECK(M("hdr = Off\nx = 1\nhdr = On\n", "x = 1\nhdr = Off\n", {"hdr", "Off"}));
  CHECK(M("hdr = On\n", "hdr = On\n", {"hdr", "On"}));
  // A profile line takes all rows, so a changed row has to come behind it.
  CHECK(M("trees = Low\nprofile = Automatic\n", "profile = Automatic\ntrees = Medium\n", {"trees", "Medium"}));
  CHECK(M("profile = Automatic\ntrees = Low\nx = 1\n", "profile = Automatic\ntrees = Medium\nx = 1\n", {"trees", "Medium"}));
  CHECK(M("a = 1\n", NULL, {"a", "two\nlines"}) && M("a = 1\n", NULL, {"a", ""}) && M("a = 1\n", NULL, {"a", " x"}) && M("a = 1\n", NULL, {"#a", "x"}) && M("a = 1\n", NULL, {"a=b", "x"}));
}
static void onOff(void) {
  #define K(t) xnPfOnOff(t, "kid_mode")
  CHECK(K("kid_mode = On\n") == XN_PF_ON && K("a = 1\n  kid_mode=Off \r\nb = 2\n") == XN_PF_OFF && K("kid_mode = On\nkid_mode = Off\n") == XN_PF_OFF);
  CHECK(K("a = 1\n") == XN_PF_NONE && K("# only a comment\n") == XN_PF_NONE && K("# kid_mode = On\n") == XN_PF_NONE && K("kid_sound = Mute\n") == XN_PF_NONE);
  CHECK(K("") == XN_PF_DAMAGED && K(" \n\n") == XN_PF_DAMAGED);                                   // empty
  CHECK(K("a = 1\ntrees = Lo") == XN_PF_DAMAGED && K("a = 1\nkid_m") == XN_PF_DAMAGED);          // cut off before the row was reached, or in it
  CHECK(K("a = 1\nkid_mode") == XN_PF_DAMAGED && K("kid_mode = O") == XN_PF_DAMAGED && K("kid_mode = Of") == XN_PF_DAMAGED);
  CHECK(K("kid_mode = On\ntrees = Lo") == XN_PF_ON && K("kid_mode = Off\ntrees = Lo") == XN_PF_OFF && K("kid_mode = Off") == XN_PF_OFF);   // the row is whole
  CHECK(K("kid_mode =\n") == XN_PF_DAMAGED && K("kid_mode = Oxf\n") == XN_PF_DAMAGED && K("kid_mode Off\n") == XN_PF_DAMAGED && K("kid_mode = Off\nkid_mode = ?\n") == XN_PF_DAMAGED);
}
static void replaced(void) {   // a file that cannot be read keeps its content under another name
  char kept[PATH_MAX + 64], second[PATH_MAX + 64];
  int e;
  const XnPfSet s[] = {{"kid_mode", "Off"}};
  put(g_file, "secret = 1\n");
  chmod(g_file, 0);
  CHECK(!xnPfRead(g_file, &e) && e == EACCES && xnPfWrite(g_file, s, 1) == EACCES);
  CHECK(!xnPfReplace(g_file, s, 1, kept, sizeof kept) && strstr(kept, "graphics.txt.unreadable"));
  char *t = xnPfRead(g_file, &e);
  CHECK(t && xnPfOnOff(t, "kid_mode") == XN_PF_OFF);
  free(t);
  chmod(kept, 0600);
  CHECK(is(kept, "secret = 1\n"));
  put(g_file, "again");   // the name is taken: the next one
  CHECK(!xnPfReplace(g_file, s, 1, second, sizeof second) && strcmp(kept, second) && is(second, "again") && is(kept, "secret = 1\n"));
  put(g_file, "third");   // a folder that cannot be written: as it was
  chmod(g_dir, 0500);
  CHECK(xnPfReplace(g_file, s, 1, (char[PATH_MAX + 64]){0}, PATH_MAX + 64) == EACCES && is(g_file, "third"));
  chmod(g_dir, 0700);
  unlink(kept); unlink(second); unlink(g_file);
  // a damaged line beside a good one: after a change in the menu the choice counts, the damaged line is gone, a longer key stays
  static const char *const kBad[] = {"kid_mode = On\nkid_mode On\n", "kid_mode On\nkid_mode = On\n", "kid_mode#= On\n", "kid_mode = On\nkid_mode_x = 1\n"};
  for (int i = 0; i < 4; i++) {
    char *o = xnPfMerge(kBad[i], (XnPfSet[]){{"kid_mode", "Off"}}, 1);
    CHECK(o && xnPfOnOff(o, "kid_mode") == XN_PF_OFF && !strstr(o, "On") && (i < 3 || strstr(o, "kid_mode_x = 1\n")));
    free(o);
  }
}
static void on_disk_first(void) {
  int e;
  put(g_file, "a = 1\n");
  g_flushes = 0; g_no_flush = 1;
  CHECK(xnPfWrite(g_file, (XnPfSet[]){{"a", "2"}}, 1) && g_flushes == 1);
  char *t = xnPfRead(g_file, &e), tmp[PATH_MAX + 64];
  snprintf(tmp, sizeof tmp, "%s.new.%d", g_file, (int)getpid());
  CHECK(t && !strcmp(t, "a = 1\n") && access(tmp, F_OK));
  free(t);
  g_no_flush = 0;
  CHECK(!xnPfWrite(g_file, (XnPfSet[]){{"a", "2"}}, 1) && g_flushes == 2);
}
static void killed(void) {   // a writer that dies at any moment leaves the old file or the new one, never a part
  static char big[40000];
  for (int i = 0; i < 1000; i++) snprintf(big + strlen(big), sizeof big - strlen(big), "key_%d = some value\n", i);
  put(g_file, big);
  int torn = 0;
  for (int i = 0; i < 60; i++) {
    const pid_t p = fork();
    if (!p) for (int k = 0;; k++) (void)xnPfWrite(g_file, (XnPfSet[]){{"kid_mode", k & 1 ? "On" : "Off"}}, 1);
    usleep(500 + 137 * (useconds_t)i);
    kill(p, SIGKILL);   // the test's own child
    waitpid(p, NULL, 0);
    int e;
    char *t = xnPfRead(g_file, &e), tmp[PATH_MAX + 64];
    torn += !t || strncmp(t, big, strlen(big)) || t[strlen(t) - 1] != '\n';
    free(t);
    snprintf(tmp, sizeof tmp, "%s.new.%d", g_file, (int)p);
    unlink(tmp);
  }
  CHECK(!torn);
}
static void files(void) {
  int e;
  char link[PATH_MAX + 32];
  CHECK(!xnPfRead(g_file, &e) && e == ENOENT);
  CHECK(!xnPfWrite(g_file, (XnPfSet[]){{"hdr", "On"}}, 1));
  char *t = xnPfRead(g_file, &e);
  CHECK(t && *t == '#' && strstr(t, "\nhdr = On\n"));
  free(t);
  put(g_file, "# mine\nx = 1\n");
  struct stat a, b;
  stat(g_file, &a);
  put(g_file, "# mine\nx = 1\nhdr = On\n");
  stat(g_file, &a);
  CHECK(!xnPfWrite(g_file, (XnPfSet[]){{"hdr", "On"}}, 1) && !stat(g_file, &b) && a.st_ino == b.st_ino);   // nothing new: not written
  CHECK(!xnPfWrite(g_file, (XnPfSet[]){{"hdr", "Off"}}, 1) && is(g_file, "# mine\nx = 1\nhdr = Off\n"));
  snprintf(link, sizeof link, "%s/link", g_dir);
  symlink("graphics.txt", link);
  CHECK(!xnPfWrite(link, (XnPfSet[]){{"x", "2"}}, 1) && !lstat(link, &a) && S_ISLNK(a.st_mode) && is(g_file, "# mine\nx = 2\nhdr = Off\n"));
  unlink(link);
  CHECK(xnPfWrite(g_file, (XnPfSet[]){{"x", "a\nb"}}, 1) == EINVAL && is(g_file, "# mine\nx = 2\nhdr = Off\n"));
  // A folder that cannot be written: told, and the old file is whole.
  chmod(g_dir, 0500);
  CHECK(xnPfWrite(g_file, (XnPfSet[]){{"x", "3"}}, 1) == EACCES);
  chmod(g_dir, 0700);
  CHECK(is(g_file, "# mine\nx = 2\nhdr = Off\n"));
  char *big = malloc(XN_PF_MAX + 2);
  memset(big, '#', XN_PF_MAX + 1);
  big[XN_PF_MAX + 1] = 0;
  put(g_file, big);
  CHECK(!xnPfRead(g_file, &e) && e == EFBIG && xnPfWrite(g_file, (XnPfSet[]){{"x", "3"}}, 1) == EFBIG && !stat(g_file, &a) && a.st_size == XN_PF_MAX + 1);
  free(big);
  // Somebody else holds the lock: given up after a moment, nothing lost.
  put(g_file, "x = 1\n");
  const int lock = open(g_dir, O_RDONLY);
  flock(lock, LOCK_EX);
  CHECK(xnPfWrite(g_file, (XnPfSet[]){{"x", "3"}}, 1) == EBUSY && is(g_file, "x = 1\n"));
  close(lock);
}
static void both(void) {   // the launcher and the game write at the same time: no change is lost, and a reader never sees half a file
  put(g_file, "# mine\n");
  enum { ROUNDS = 200 };
  for (int who = 0; who < 2; who++)
    if (!fork()) {
      int bad = 0;
      for (int i = 0; i < ROUNDS; i++) {
        char key[32];
        snprintf(key, sizeof key, "key_%d_%d", who, i);
        int e, tries = 0;
        while ((e = xnPfWrite(g_file, (XnPfSet[]){{key, "On"}}, 1)) == EBUSY && ++tries < 100) {}
        bad += e != 0;
      }
      _exit(bad != 0);
    }
  int left = 2, st, half = 0;
  while (left) {
    int e;
    char *t = xnPfRead(g_file, &e);
    half += !t || strncmp(t, "# mine\n", 7) || t[strlen(t) - 1] != '\n';
    free(t);
    const pid_t p = waitpid(-1, &st, WNOHANG);
    if (p > 0) { left--; CHECK(WIFEXITED(st) && !WEXITSTATUS(st)); }
  }
  int e, found = 0;
  char *t = xnPfRead(g_file, &e), v[8], key[32];
  for (int who = 0; who < 2; who++) for (int i = 0; i < ROUNDS; i++) { snprintf(key, sizeof key, "key_%d_%d", who, i); found += xnPfGet(t, key, v, sizeof v); }
  free(t);
  CHECK(!half);
  CHECK(found == 2 * ROUNDS);
}
int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "--neg")) {
    CHECK(M("# mine\nhdr = Off\n", "hdr = On\n", {"hdr", "On"}));                                          // comments are lost
    CHECK(M("trees = Low\nprofile = Automatic\n", "trees = Medium\nprofile = Automatic\n", {"trees", "Medium"}));   // a row stands before the profile that takes it back
    const bool all = g_fail == 2 && !g_pass;
    fprintf(stderr, "test_xn_player_file --neg: %s\n", all ? "ALL 2/2 caught" : "NOT ALL CAUGHT");
    return all ? 1 : 0;
  }
  snprintf(g_dir, sizeof g_dir, "build/test_player_file.%d", (int)getpid());
  if (mkdir(g_dir, 0700)) { perror(g_dir); return 2; }
  snprintf(g_file, sizeof g_file, "%s/graphics.txt", g_dir);
  text(); onOff(); files(); replaced(); on_disk_first();
  killed(); both();
  unlink(g_file);
  CHECK(!rmdir(g_dir));   // no temporary file is left
  fprintf(stderr, "test_xn_player_file: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
