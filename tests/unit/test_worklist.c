// A pipeline list whose last write was cut short, at every byte (src/gfx/xn_worklist.h). CPU only, one
// temporary file. oldWalk goes by each entry's own length alone: it must lose entries here.
#include "xn_worklist.h"

#include <stdio.h>
#include <stdlib.h>

static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { if (g_bad++ < 20) { fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } } while (0)

static uint8_t g_file[1 << 20];
static uint64_t g_n;
static int g_fd;

static void put(const void *p, uint64_t n) { if (g_n + n > sizeof g_file) { fprintf(stderr, "the test's file is too small\n"); exit(2); } memcpy(g_file + g_n, p, n); g_n += n; }
// Entry `id` (kept in the word after kind), its first `cut` bytes; 0: all of it. Returns its whole length.
static uint64_t entry(uint32_t id, uint32_t kind, uint32_t a, uint32_t b, uint64_t cut) {
  static uint8_t e[1 << 17];
  const uint32_t mesh = kind == 1, len[3] = {kind == 2 ? 0 : a, kind == 2 ? 0 : b, kind == 2 ? a : 0};
  const uint64_t n = (uint64_t)XN_WL_HDR + len[0] + len[1] + len[2];
  if (n > sizeof e) exit(2);
  memset(e, 0, XN_WL_HDR);
  memcpy(e, "XNW1", 4); memcpy(e + XN_WL_KIND, &kind, 4); memcpy(e + 8, &id, 4); memcpy(e + XN_WL_MESH, &mesh, 4); memcpy(e + XN_WL_LEN, len, 12);
  for (uint64_t i = XN_WL_HDR; i < n; i++) e[i] = (uint8_t)(i * 7 + id);
  put(e, cut ? cut : n);
  return n;
}
static void store(void) {
  if (ftruncate(g_fd, 0) || pwrite(g_fd, g_file, g_n, 0) != (ssize_t)g_n) { perror("test file"); exit(2); }
}
static uint32_t idAt(uint64_t at) { uint32_t id; memcpy(&id, g_file + at + 8, 4); return id; }
// Bits of the ids found, and where the walk ended.
static uint32_t walk(uint64_t *end) {
  uint32_t ids = 0;
  uint64_t at = 0;
  for (;;) {
    at = xnWlNext(g_fd, g_n, at);
    const uint64_t size = xnWlSize(g_fd, g_n, at);
    if (!size || size > g_n - at) break;
    ids |= 1u << (idAt(at) & 31);
    at += size;
  }
  *end = at;
  return ids;
}
static uint32_t oldWalk(void) {
  uint32_t ids = 0, len[3];
  for (uint64_t at = 0; at < g_n && g_n - at >= XN_WL_HDR && !memcmp(g_file + at, "XNW1", 4);) {
    memcpy(len, g_file + at + XN_WL_LEN, 12);
    if (len[0] > XN_WL_MAX_BLOB || len[1] > XN_WL_MAX_BLOB || len[2] > XN_WL_MAX_BLOB) break;
    const uint64_t size = (uint64_t)XN_WL_HDR + len[0] + len[1] + len[2];
    if (size > g_n - at) break;
    ids |= 1u << (idAt(at) & 31);
    at += size;
  }
  return ids;
}
static void three(void) { g_n = 0; entry(1, 0, 700, 300, 0); entry(2, 1, 900, 0, 0); entry(3, 2, 1234, 0, 0); }

int main(void) {
  FILE *f = tmpfile();
  if (!f) { perror("tmpfile"); return 2; }
  g_fd = fileno(f);
  uint64_t end = 0;

  three(); store();
  CHECK(walk(&end) == 0xe && end == g_n, "a whole list");
  g_n = 0; store();
  CHECK(walk(&end) == 0 && end == 0, "an empty list");

  // Entry 4 is cut after every possible byte. Alone at the end, the walk stops at its beginning. With later entries behind it
  // all of those are found; oldWalk loses some of them. The big one: a cut across the borders of the search.
  static const struct { uint32_t kind, a, b; } cut4[] = {{0, 800, 200}, {1, 640, 77}, {2, 1500, 0}, {0, 40000, 9000}};
  uint32_t cuts = 0, old_lost = 0;
  for (size_t c = 0; c < sizeof cut4 / sizeof cut4[0]; c++) {
    const uint64_t whole = (uint64_t)XN_WL_HDR + cut4[c].a + cut4[c].b;
    for (uint64_t cut = 1; cut < whole; cut += cut4[c].a > 20000 && cut > 600 ? 61 : 1) {
      three();
      const uint64_t tear = g_n;
      entry(4, cut4[c].kind, cut4[c].a, cut4[c].b, cut); store();
      CHECK(walk(&end) == 0xe && end == tear, "cut at %llu: the entries before it", (unsigned long long)cut);
      entry(5, 0, 3000, 100, 0); entry(6, 2, 2222, 0, 0); entry(7, 0, 60000, 5, 0); store();
      const uint32_t got = walk(&end);
      CHECK(got == 0xee && end == g_n, "cut at %llu, three behind it: found %x", (unsigned long long)cut, got);
      cuts++;
      old_lost += (oldWalk() & 0xe0) != 0xe0;
    }
  }
  CHECK(cuts > 4000 && old_lost == cuts, "the old reader was expected to lose entries: %u of %u", old_lost, cuts);

  // Two torn ones, one after the other, and one more at the end.
  three(); entry(4, 0, 800, 200, 900); entry(5, 2, 700, 0, 100); entry(6, 0, 50, 60, 0);
  const uint64_t last = g_n;
  entry(7, 2, 900, 0, 1000); store();
  CHECK(walk(&end) == 0x4e && end == last, "torn, torn, whole, torn");

  // A tail that is not the beginning of an entry ends the walk, whatever it is; what comes behind it is found.
  static const uint8_t zeros[2000];
  three();
  uint64_t tail = g_n;
  put(zeros, sizeof zeros); store();
  CHECK(walk(&end) == 0xe && end == tail, "zeros at the end");
  entry(5, 0, 10, 10, 0); store();
  CHECK(walk(&end) == 0x2e && end == g_n, "an entry behind zeros");
  three(); tail = g_n;
  entry(4, 0, 800, 200, 0);
  g_file[tail + XN_WL_KIND] = 9; store();
  CHECK(walk(&end) == 0xe && end == tail, "a kind we don't know");

  CHECK(xnWlNext(-1, 1000, 0) == 0, "an unreadable file");

  fclose(f);
  if (g_bad) { fprintf(stderr, "%d failed\n", g_bad); return 1; }
  printf("PASS test_worklist: %u cuts, the old reader lost entries in %u\n", cuts, old_lost);
  return 0;
}
