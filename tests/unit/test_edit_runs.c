// Who waits for a pending page edit of the game (src/app/xn_edit_runs.h): only who wants a page it edits, not who wants one in a gap
// between two of them. With exact 0, which waits for the gaps too, the same cases must show needless waits. CPU only.
#include "xn_edit_runs.h"
#include <stdio.h>
#include <string.h>

enum { PAGE = 0x10000, SPAN = 40 };
static int fails, checks;
#define CHECK(c, what) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, what); } } while (0)

// The note as rt_gpu_map_queue_scatter makes it.
typedef struct { uint64_t lowest, highest, lo[SPAN], hi[SPAN]; uint32_t n; } Note;
static Note note(const uint64_t *vas, uint32_t n) {
  Note e = {.lowest = UINT64_MAX};
  for (uint32_t i = 0; i < n; i++) {
    if (vas[i] < e.lowest) e.lowest = vas[i];
    if (vas[i] + PAGE > e.highest) e.highest = vas[i] + PAGE;
  }
  e.n = xnEditRuns(vas, n, PAGE, e.lo, e.hi);
  return e;
}
static int meets(const Note *e, uint64_t at, uint64_t end) { return xnEditMeets(e->lowest, e->highest, e->lo, e->hi, e->n, at, end); }
static uint64_t va(uint32_t page) { return 0x4000000000ull + (uint64_t)page * PAGE; }

static void test_gap(void) {
  // Two destinations in one call, the second one lower: pages 20, 21 and page 5.
  const uint64_t vas[] = {va(20), va(21), va(5)};
  const Note e = note(vas, 3);
  CHECK(e.n == 2 && e.lo[0] == va(20) && e.hi[0] == va(22) && e.lo[1] == va(5) && e.hi[1] == va(6), "the runs of the list");
  const int gap = meets(&e, va(10), va(12));
  CHECK(gap == XN_EDIT_GAP, "pages 10 and 11 lie in the gap");
  CHECK(!xnEditHolds(gap, 1), "a gap does not wait");
  CHECK(xnEditHolds(gap, 0), "the old rule waits for the gap: this is the fault");
  CHECK(meets(&e, va(6), va(20)) == XN_EDIT_GAP, "the whole gap, touching both runs");
  CHECK(meets(&e, va(5), va(6)) == XN_EDIT_MEETS && meets(&e, va(21), va(30)) == XN_EDIT_MEETS && meets(&e, va(0), va(40)) == XN_EDIT_MEETS, "edited pages");
  CHECK(meets(&e, va(6) - 1, va(7)) == XN_EDIT_MEETS && meets(&e, va(19), va(20) + 1) == XN_EDIT_MEETS, "one byte of an edited page is enough");
  CHECK(meets(&e, va(0), va(5)) == XN_EDIT_CLEAR && meets(&e, va(22), va(23)) == XN_EDIT_CLEAR, "beside the edit");
  // No memory for the runs: everything counts, under both rules.
  CHECK(xnEditMeets(e.lowest, e.highest, NULL, NULL, 0, va(10), va(12)) == XN_EDIT_MEETS, "runs not known");
  CHECK(xnEditHolds(XN_EDIT_MEETS, 1) && xnEditHolds(XN_EDIT_MEETS, 0) && !xnEditHolds(XN_EDIT_CLEAR, 1) && !xnEditHolds(XN_EDIT_CLEAR, 0), "the plain cases");
}

// Any list against a table of pages: nobody who wants an edited page may be let through.
static void test_any(void) {
  uint32_t x = 12345;
  int gaps = 0;
  for (int round = 0; round < 20000; round++) {
    uint8_t edited[SPAN] = {0};
    uint64_t vas[SPAN];
    uint32_t n = 0;
#define RND(k) ((x = x * 1664525u + 1013904223u) >> 16) % (k)
    const uint32_t pieces = 1 + RND(5);
    for (uint32_t p = 0; p < pieces; p++) {
      uint32_t at = RND(SPAN);
      const uint32_t len = 1 + RND(6);
      for (uint32_t k = 0; k < len && at < SPAN && !edited[at] && n < SPAN; k++, at++) { edited[at] = 1; vas[n++] = va(at); }
    }
    const Note e = note(vas, n);
    const uint32_t a = RND(SPAN), b = a + 1 + RND(SPAN - a);
#undef RND
    int hit = 0;
    for (uint32_t p = a; p < b; p++) hit |= edited[p];
    const int hull = va(a) < e.highest && e.lowest < va(b), m = meets(&e, va(a), va(b));
    CHECK(xnEditHolds(m, 1) == hit, "exact rule against the table");
    CHECK(xnEditHolds(m, 0) == hull, "old rule against lowest and highest");
    gaps += hull && !hit;
  }
  CHECK(gaps > 100, "the rounds had gaps");
}

static void test_counts(void) {
  XnEditWaits w;
  memset(&w, 0, sizeof w);
  xnEditDone(&w, XN_EDIT_CLEAR, 0, 0);
  CHECK(!w.waits && !w.gap_passed, "nothing in the way");
  xnEditDone(&w, XN_EDIT_GAP, 0, 0);
  CHECK(!w.waits && w.gap_passed == 1, "a gap passed");
  xnEditDone(&w, XN_EDIT_MEETS, 100, 150);
  CHECK(w.waits == 1 && w.ns == 50 && w.longest_ns == 50 && !w.gap_waits, "a wait with a reason");
  xnEditDone(&w, XN_EDIT_GAP, 200, 230);
  CHECK(w.waits == 2 && w.ns == 80 && w.longest_ns == 50 && w.gap_waits == 1 && w.gap_ns == 30, "a wait for a gap");
  xnEditDone(&w, XN_EDIT_MEETS, 0, 0);
  CHECK(w.waits == 2 && w.gap_passed == 1, "met, but gone before the wait began");
}

int main(void) {
  test_gap();
  test_any();
  test_counts();
  printf("test_edit_runs: %d checks, %d failed\n", checks, fails);
  return fails != 0;
}
