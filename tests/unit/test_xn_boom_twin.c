// Count and emission of a particle job leave out the same thread groups (src/exec/xn_boom_twin.h), whatever happens between the two.
#include <stdio.h>
#include <stdlib.h>
#include "../../src/exec/xn_boom_twin.h"
static int bad;
#define CHECK(x) do { if (!(x)) { printf("  WRONG line %d: %s\n", __LINE__, #x); bad++; } } while (0)
static BtTwin *t;
enum { WHOLE = -1 };
// What a job leaves out, as exec_boom_skip.inc uses the table. boxes: how many groups the boxes give at this moment, WHOLE: no boxes (given back, too young, changed), 0: nothing in reach.
static uint32_t shapes = 3u, second = 2u; static int known = 1;   // the emitter's two counts, and whether they can be read
static uint32_t upload;   // what stands in the emitting job's own copy of the record: 0 the same as at the count
static int count(uint64_t ticket, BtKey k, int boxes, uint64_t spent, uint64_t limit) {
  const int first = btFirst(btLate(1, spent, limit), known, shapes, second);
  BtTwin *w = btCount(t, ticket, &k);
  if (first == BT_OUT) { w->wild = w->empty = 1; return 0; }
  if (first == BT_WHOLE || !known || boxes == WHOLE) return WHOLE;
  for (int i = 0; i < 41; i++) w->r[i] = k.rec + (uint32_t)i;
  w->empty = !boxes; w->near = boxes; w->at = 7u;
  return boxes;
}
static int emit(uint64_t ticket, BtKey k, uint64_t spent, uint64_t limit) {
  if (btFirst(btLate(0, spent, limit), known, shapes, second) == BT_OUT) return 0;
  const BtTwin *a = btFind(t, ticket, &k);
  if (a && a->wild) return 0;
  if (!a || btWhole(a)) return WHOLE;
  uint32_t r[41]; for (int i = 0; i < 41; i++) r[i] = k.rec + (uint32_t)i + (i == 40 ? upload : 0u);
  return !btSameRecord(a, r) ? WHOLE : a->empty ? 0 : a->near;
}
// A rule that looks at the counts behind the time limit and the mesh record, and only for a counting job: it must be found wrong.
static int old_count(BtKey k, int record, uint64_t spent, uint64_t limit) { (void)k; return btLate(1, spent, limit) || !record || !known ? WHOLE : btWild(shapes, second) ? 0 : WHOLE; }
static int old_emit(uint64_t ticket, BtKey k) { const BtTwin *a = btFind(t, ticket, &k); return !a || btWhole(a) ? WHOLE : a->empty ? 0 : a->near; }
static BtKey key(uint32_t em, uint32_t rec) { return (BtKey){.ev = 0x8eb0000000ull + em * 0x58cull, .sv = 0x8ec0000000ull + em * 640ull, .rec = rec, .n = 24u, .j4 = 3u, .j8 = 5u}; }
int main(void) {
  t = calloc(BT_TWINS, sizeof *t);
  // 1. Nothing in between.
  CHECK(count(10, key(1, 1), 5, 0, 100) == 5 && emit(10, key(1, 1), 0, 100) == 5);
  CHECK(count(10, key(1, 2), 0, 0, 100) == 0 && emit(10, key(1, 2), 0, 100) == 0);
  // 2. The boxes would say something else by now (a GPU write, the piece given back or made anew): the emission doesn't ask them, it has no way to.
  CHECK(count(10, key(1, 3), WHOLE, 0, 100) == WHOLE && emit(10, key(1, 3), 0, 100) == WHOLE);
  // 3. The time limit falls in between: the emission still takes the list. The limit had fallen before the count: both whole.
  CHECK(count(10, key(1, 4), 5, 99, 100) == 5 && emit(10, key(1, 4), 101, 100) == 5);
  CHECK(count(10, key(1, 5), 5, 101, 100) == WHOLE && emit(10, key(1, 5), 0, 100) == WHOLE);
  // 4. Counted twice: the last count holds, also when it ran whole.
  CHECK(count(10, key(1, 6), 5, 0, 100) == 5 && count(10, key(1, 6), WHOLE, 0, 100) == WHOLE && emit(10, key(1, 6), 0, 100) == WHOLE);
  // 5. Another ticket, another number of groups, another table: not its count, so whole.
  CHECK(count(10, key(2, 1), 5, 0, 100) == 5 && emit(11, key(2, 1), 0, 100) == WHOLE);
  BtKey k = key(2, 1); k.n = 25u; CHECK(emit(10, k, 0, 100) == WHOLE);
  k = key(2, 1); k.j8 = 6u; CHECK(emit(10, k, 0, 100) == WHOLE);
  // 6. The same number, but another record stands there by now: whole.
  upload = 1u; CHECK(emit(10, key(1, 1), 0, 100) == WHOLE); upload = 0u; CHECK(emit(10, key(1, 1), 0, 100) == 5);
  // 7. More jobs than a frame has, all counted, then all emitted: the same answer or whole, never another job's. 2,500 are the most counting jobs seen in a frame of explosions.
  for (int jobs = 2500; jobs <= 20000; jobs *= 2) {
    uint32_t whole = 0, other = 0; const uint64_t ticket = 100u + (uint64_t)jobs;
    for (int i = 0; i < jobs; i++) count(ticket, key((uint32_t)i % 127u, (uint32_t)i), i % 24, 0, 100);
    for (int i = 0; i < jobs; i++) { const int e = emit(ticket, key((uint32_t)i % 127u, (uint32_t)i), 0, 100); whole += e == WHOLE; other += e != WHOLE && e != i % 24; }
    printf("  %d jobs: %u emissions without their count's answer, %u with another job's\n", jobs, whole, other);
    CHECK(!other); if (jobs == 2500) CHECK(whole < 125u);
  }
  // 8. An emitter with a wild count: neither job runs, past the time limit, without a twin, with another record, or once the emitter can't be read any more.
  CHECK(!btWild(16u, 256u) && btWild(17u, 0u) && btWild(0u, 257u) && btWild(UINT32_MAX, 0u));
  for (int i = 0; i < 2; i++) {
    shapes = i ? 3u : 0x3f800000u; second = i ? 257u : 2u;
    const uint64_t ticket = 50u + (uint64_t)i;
    CHECK(old_count(key(3, 1), 1, 101, 100) == WHOLE && old_count(key(3, 1), 0, 0, 100) == WHOLE && old_emit(ticket, key(3, 1)) == WHOLE);   // the fault
    CHECK(emit(ticket, key(3, 1), 0, 100) == 0);
    CHECK(count(ticket, key(3, 2), 5, 101, 100) == 0 && emit(ticket, key(3, 2), 101, 100) == 0);
    CHECK(count(ticket, key(3, 3), WHOLE, 0, 100) == 0);
    known = 0; upload = 1u; CHECK(emit(ticket, key(3, 3), 0, 100) == 0); upload = 0u;
    CHECK(count(ticket, key(3, 4), 5, 0, 100) == WHOLE && emit(ticket, key(3, 4), 0, 100) == WHOLE);   // never known: as before
    known = 1;
  }
  shapes = 16u; second = 256u; CHECK(count(60, key(3, 1), 5, 0, 100) == 5 && emit(60, key(3, 1), 0, 100) == 5);   // the largest that are not
  shapes = 3u; second = 2u;
  // 9. Counted short, then once more past the time limit: whole, and so is its emission.
  CHECK(count(61, key(3, 1), 5, 0, 100) == 5 && count(61, key(3, 1), 5, 101, 100) == WHOLE && emit(61, key(3, 1), 0, 100) == WHOLE);
  puts(bad ? "FAILED" : "PASS xn_boom_twin");
  return bad != 0;
}
