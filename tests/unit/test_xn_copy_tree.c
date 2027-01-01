// test_xn_copy_tree.c: the start save is copied whole, or the copy says so and no manifest vouches for it.
#include "xn_copy_tree.h"
#include <signal.h>
#include <stdlib.h>
#include <sys/resource.h>
static int g_fail;
#define CHECK(c) do { if (!(c)) { g_fail++; fprintf(stderr, "[FAIL] line %d: %s\n", __LINE__, #c); } } while (0)
static char g_dir[] = XN_TEST_TMP "/xn_copy_tree.XXXXXX";
static const char *in(const char *name) { static char b[4][PATH_MAX]; static int k; k = (k + 1) & 3; snprintf(b[k], sizeof b[k], "%s/%s", g_dir, name); return b[k]; }
static void put(const char *name, size_t n) { FILE *f = fopen(in(name), "wb"); if (!f) abort(); for (size_t i = 0; i < n; i++) fputc((int)(i * 7 & 255), f); fclose(f); }
static long size(const char *name) { struct stat st; return stat(in(name), &st) ? -1 : (long)st.st_size; }
int main(void) {
  if (!mkdtemp(g_dir)) return 9;
  mkdir(in("a"), 0755); mkdir(in("a/v1"), 0755);
  put("a/v1/manifest", 40); put("a/v1/0", 300000); put("a/v1/1", 10); put("a/.hidden", 5);
  CHECK(!xnCopyTree(in("a"), in("b")) && size("b/v1/0") == 300000 && size("b/v1/1") == 10 && size("b/v1/manifest") == 40 && size("b/.hidden") < 0 && size("b/v1/0.new") < 0);
  CHECK(!xnCopyTree(in("a"), in("b")));   // over an older copy
  CHECK(xnCopyTree(in("none"), in("c")) == ENOENT);
  // The disk takes no more in the middle of a file.
  signal(SIGXFSZ, SIG_IGN);
  struct rlimit was, small;
  getrlimit(RLIMIT_FSIZE, &was);
  small = was; small.rlim_cur = 200000;
  setrlimit(RLIMIT_FSIZE, &small);
  const int e = xnCopyTree(in("a"), in("d"));
  setrlimit(RLIMIT_FSIZE, &was);
  CHECK(e == EFBIG && size("d/v1/manifest") < 0 && size("d/v1/0") < 0 && size("d/v1/0.new") < 0);
  char rm[PATH_MAX];
  snprintf(rm, sizeof rm, "/bin/rm -rf '%s'", g_dir);
  (void)system(rm);
  printf("test_xn_copy_tree: %s\n", g_fail ? "FAILED" : "all good");
  return g_fail != 0;
}
