// CPU only. Compare the physical packs of lanes with an independent walk
// over console groups. Each pack is described by its first and last member
// and all 32 positions in between, including their lane numbers.
#include "../../src/exec/exec_wide_groups.h"
#include "xn_group_list.h"
#include "compile/wide.h"
#include <assert.h>
#include <stdio.h>

enum Fault { NONE, WRONG_G, SWAP_XY, BAD_WIDTH, GROUP_COUNT };
static uint32_t seed = 0x8719bcda;
static uint32_t random32(void) {
  seed ^= seed << 13;
  seed ^= seed >> 17;
  seed ^= seed << 5;
  return seed;
}

static int same(uint32_t nx, uint32_t ny, uint32_t nz, uint32_t g, uint32_t w, enum Fault fault) {
  uint32_t threads = 0;
  const XnWideDispatch how = xnWideDispatch(0, nx, g, 1, &threads);
  if (how == XN_WIDE_SMALL) threads = nx * g;   // also test the arithmetic below the engine cutoff
  else if (how != XN_WIDE_RUN) return 0;
  if (fault == GROUP_COUNT) threads = nx;
  if (fault == BAD_WIDTH) w--;
  const unsigned divisor = fault == WRONG_G ? g + 32 : g;
  if ((uint64_t)nx * g != threads) return 0;
  // Every console tuple must occur exactly once. Index by group and place
  // so a duplicate cannot hide a missing tuple with the same checksum.
  const size_t size = (size_t)threads * ny * nz;
  uint8_t *seen = calloc(size ? size : 1, 1);
  assert(seen);
  size_t count = 0;
  int ok = 1;
  for (uint32_t z = 0; ok && z < nz; z++)
    for (uint32_t y = 0; ok && y < ny; y++)
      for (uint32_t start = 0; ok && start < threads; start += w) {
        const unsigned live = threads - start < w ? threads - start : w;
        for (unsigned i = 0; i < live; i++) {
          const unsigned tx = fault == SWAP_XY ? y : start + i;
          const unsigned gy = fault == SWAP_XY ? start + i : y;
          const unsigned gx = tx / divisor, place = tx % divisor;
          const unsigned lane = i % 32, first = start + i - lane;
          if (gx >= nx || gy >= ny || place >= g || lane != place % 32 ||
              first != gx * g + place - place % 32 || first + 32 > start + live) { ok = 0; break; }
          const size_t key = (((size_t)z * ny + gy) * nx + gx) * g + place;
          if (seen[key]++) { ok = 0; break; }
          count++;
        }
      }
  free(seen);
  return ok && count == size;
}

// Large grids can have more than 2^64 threads. For each row, shifting x
// by lcm(g,w) repeats every place and lane and advances the group by a
// fixed integer. Check one full period and the last partial period, with
// the actual high coordinates. Every y,z is copied independently.
static void huge(uint32_t nx, uint32_t ny, uint32_t nz, uint32_t g, uint32_t w) {
  uint32_t threads = 0;
  assert(xnWideDispatch(0, nx, g, 1, &threads) == XN_WIDE_RUN);
  assert(threads == (uint64_t)nx * g);
  // Including the last row, each complete row has exactly nx*g places.
  // The wide and console descriptions must have the same ordinal even
  // when the number of places in the whole grid needs more than 64 bits.
  const __uint128_t row = (__uint128_t)(nz - 1) * ny + ny - 1;
  assert((row * nx + (nx - 1)) * g + (g - 1) == (row + 1) * threads - 1);
  uint32_t period = w;
  while (period % g) period += w;
  for (int tail = 0; tail < 2; tail++) {
    const uint64_t first = tail ? threads - threads % period : 0;
    const uint64_t end = tail ? threads : period < threads ? period : threads;
    for (uint64_t t = first; t < end; t++) {
      const uint64_t place = t % g, group = t / g, lane = (t % w) % 32;
      assert(group < nx && group * g + place == t && lane == place % 32);
      assert(t - lane == group * g + place / 32 * 32 && t - lane + 32 <= threads);
    }
  }
  assert(ny && nz);
}

static void reasons(void) {
  gpuProgram p = {.stage = GPU_COMPUTE};
  C *c = calloc(1, sizeof *c);
  assert(c);
  c->p = &p;
  assert(gpuWideReason(c, 32, 0, 0, 0, 0) == XN_WIDE_OK);
  assert(gpuWideReason(c, 32, 1, 0, 0, 0) == XN_WIDE_PAIRED);
  assert(gpuWideReason(c, 32, 0, 1, 0, 0) == XN_WIDE_EXCHANGE);
  assert(gpuWideReason(c, 32, 0, 0, 1, 0) == XN_WIDE_QUAD);
  assert(gpuWideReason(c, 32, 0, 0, 0, 1) == XN_WIDE_UNKNOWN);
  assert(gpuWideReason(c, 31, 0, 0, 0, 0) == XN_WIDE_SHAPE);
  assert(gpuWideReason(c, XN_WIDE_THREADS, 0, 0, 0, 0) == XN_WIDE_LARGE);
  c->waveSplit = 2;
  assert(gpuWideReason(c, 32, 0, 0, 0, 0) == XN_WIDE_SPLIT);
  c->waveSplit = 1;
  c->barriers = 1;
  assert(gpuWideReason(c, 32, 0, 0, 0, 0) == XN_WIDE_BARRIER);
  c->barriers = 0;
  p.lds_bytes = 4;
  assert(gpuWideReason(c, 32, 0, 0, 0, 0) == XN_WIDE_LDS);
  p.lds_bytes = 0;
  p.flags = GPU_F_ORDERED;
  assert(gpuWideReason(c, 32, 0, 0, 0, 0) == XN_WIDE_GDS);
  p.stage = GPU_MESH;
  assert(gpuWideReason(c, 32, 0, 0, 0, 0) == XN_WIDE_STAGE);
  free(c);
}

static void gains(void) {
  assert(xnWideGains(0x0a7f019b4a473adfull) && xnWideGains(0x1c860759cd539930ull) && xnWideGains(0xe1d81158cc4b1b7aull));
  assert(!xnWideGains(0x8ae60179037f0ae6ull) && !xnWideGains(0x759b67cd2f24b335ull) && !xnWideGains(0x08b5053687339577ull));   // not compared yet
  assert(!xnWideGains(0x70086fa8b27fca41ull) && !xnWideGains(0x8ae60179ull) && !xnWideGains(0));
}

static void dispatches(void) {
  gains();
  const uint32_t metal[3] = {64, 1, 1}, guest[3] = {8, 4, 2};
  uint32_t count[3] = {24, 16, 2};
  const uint32_t empty[3] = {0, 0, 0};
  assert(xnWideWhole(metal, empty, metal));
  assert(xnWideJob(0, 0, 0, 1, count, guest, metal, 0, 0, 1) == XN_WIDE_RUN);
  for (int i = 0; i < 3; i++) {
    count[i]--;
    assert(xnWideJob(0, 0, 0, 1, count, guest, metal, 0, 0, 1) == XN_WIDE_PARTIAL);
    assert(xnWideJob(0, 0, 0, 0, count, guest, metal, 0, 0, 1) == XN_WIDE_RUN);
    count[i]++;
  }
  assert(xnWideJob(1, 0, 1, 0, count, guest, metal, 0, 0, 1) == XN_WIDE_INDIRECT);
  assert(xnWideJob(0, 1, 1, 0, count, guest, metal, 0, 0, 1) == XN_WIDE_LIST);
  assert(xnWideJob(0, 0, 1, 0, count, guest, metal, 0, 0, 1) == xnWideRefused(XN_WIDE_PARTICLE));
  assert(xnWideJob(0, 0, 0, 0, count, guest, metal, 1, 0, 1) == xnWideRefused(XN_WIDE_SPLIT));
  assert(xnWideJob(0, 0, 0, 0, count, guest, metal, 0, 1, 1) == XN_WIDE_ALTERNATE);
  assert(xnWideJob(0, 0, 0, 0, count, guest, metal, 0, 0, 0) == xnWideRefused(XN_WIDE_SHAPE));
  assert(xnBoomKind(0xf378d3d021393c9full) == 1 && !xnBoomKind(0x8ae60179037f0ae6ull));
  assert(xnBoomKind(0x103c8dd0af78072bull) == 2 && xnBoomKind(0x95fb86e53cadc380ull) == 2);
  assert(xnBoomKind(0xd7244eb2de73773dull) == 2 && xnBoomKind(0xafb969c4dffaf868ull) == 2);

  WideSlot slot = {.pipe = &count, .picture = 71};
  void *choice = NULL;
  uint32_t x = 0;
  // A worker has filled both fields but has yet to publish the result.
  assert(xnWideTry(&slot, 72, 1, 3, 64, &x, &choice) == XN_WIDE_LATE && !choice);
  atomic_store_explicit(&slot.result, 1, memory_order_release);
  assert(xnWideTry(&slot, 71, 1, 3, 64, &x, &choice) == XN_WIDE_LATE && !choice);
  assert(xnWideTry(&slot, 72, 1, 3, 64, &x, &choice) == XN_WIDE_RUN && choice == &count && x == 192);
  atomic_store(&slot.result, 1 + XN_WIDE_LDS);
  assert(xnWideTry(&slot, 72, 1, 3, 64, &x, &choice) == xnWideRefused(XN_WIDE_LDS) && !choice);
}

static void report(void) {
  XnWideStats s = {0};
  XnWideRow *base = NULL, *fixed = NULL;
  xnWidePresent(&s, 0);
  assert(xnWidePictures(&s) == 0);
  xnWideCount(&s, &base, 7, XN_WIDE_LATE, 2, 3, 4, 10);
  xnWideCount(&s, &base, 7, XN_WIDE_INDIRECT, UINT32_MAX, UINT32_MAX, UINT32_MAX, 20);
  xnWideCount(&s, &fixed, 7, XN_WIDE_RUN, 5, 6, 7, 30);
  xnWideCount(&s, &fixed, 7, xnWideRefused(XN_WIDE_LDS), 1, 3, 1, 40);
  assert(xnWidePictures(&s) == 1 && s.ns == 100 && !s.missed);
  assert(base == fixed && fixed->groups == 237);
  assert(base->by[XN_WIDE_RUN].groups == 210 && base->by[XN_WIDE_RUN].jobs == 1);
  assert(base->by[XN_WIDE_INDIRECT].jobs == 1 && !base->by[XN_WIDE_INDIRECT].groups);
  assert(xnWideNormal(base).jobs == 2 && xnWideNormal(base).groups == 27);
  xnWidePresent(&s, 0);
  xnWidePresent(&s, 0);
  xnWidePresent(&s, 1);
  assert(xnWidePictures(&s) == 2);
  // Include two shaders sharing one hash bucket, plus a tie at the top.
  for (unsigned i = 1; i <= 60; i++) xnWideCount(&s, NULL, i + 100, XN_WIDE_RUN, i, 1, 1, 1);
  xnWideCount(&s, NULL, 7 + XN_WIDE_BUCKETS, XN_WIDE_PARTIAL, 237, 1, 1, 1);
  const XnWideRow *top[XN_WIDE_TOP];
  assert(xnWideTop(&s, top) == 40 && top[0] == base && top[1]->shader == 7 + XN_WIDE_BUCKETS);
  assert(top[2]->shader == 160 && top[39]->groups == 23 && xnWidePictures(&s) == 3);
  assert(s.jobs[XN_WIDE_RUN] == 61 && s.jobs[XN_WIDE_PARTIAL] == 1);
  for (int i = 0; i < XN_WIDE_BUCKETS; i++) while (s.bucket[i]) {
    XnWideRow *p = s.bucket[i];
    s.bucket[i] = p->next;
    free(p);
  }
}

int main(void) {
  reasons();
  dispatches();
  report();
  uint32_t x = 0;
  char base = 0, second = 1, fixed = 2, fixed_second = 3, replacement = 4;
  assert(xnWideSlot(&base, &base, &second) == 0 && xnWideSlot(&second, &base, &second) == 1);
  assert(xnWideSlot(&fixed, &fixed, &fixed_second) == 0 && xnWideSlot(&fixed_second, &fixed, &fixed_second) == 1);
  assert(xnWideSlot(&base, &fixed, &fixed_second) < 0 && xnWideSlot(&replacement, &base, NULL) < 0);
  assert(!xnWideReady(4, 4, 1) && !xnWideReady(0, 0, 1) && xnWideReady(0, 1, 1));
  assert(xnWideReady(4, 4, 0) && xnWideReady(4, 5, 1));
  for (uint32_t g = 1; g <= 1024; g++) {
    for (uint32_t n = 0; n < 1025; n++)
      assert(xnGroupsForThreads(n, g) == n / g + !!(n % g));
    assert(xnGroupsForThreads(UINT32_MAX, g) == UINT32_MAX / g + !!(UINT32_MAX % g));
  }
  assert(xnWideDispatch(0, xnGroupsForThreads(16, 8), 32, 1, &x) == XN_WIDE_RUN && x == 64);
  assert(xnWideDispatch(1, 2, 32, 1, &x) == XN_WIDE_INDIRECT);
  assert(xnWideDispatch(0, 1, 32, 1, &x) == XN_WIDE_SMALL);
  assert(xnWideDispatch(0, 2, 32, 0, &x) == XN_WIDE_LATE);
  assert(xnWideDispatch(0, UINT32_MAX / 96 + 1, 96, 1, &x) == XN_WIDE_OVERFLOW);
  assert(xnWideDispatch(0, 2, 32, 1, &x) == XN_WIDE_RUN && x == 64);
  unsigned small = 0;
  for (unsigned w = 128; w <= 512; w *= 2)
    for (unsigned g = 32; g < w; g += 32)
      for (unsigned nx = 0; nx <= 10; nx++)
        for (unsigned ny = 0; ny <= 4; ny++)
          for (unsigned nz = 0; nz <= 3; nz++, small++) assert(same(nx, ny, nz, g, w, NONE));
  for (int k = 0; k < 64; k++) {
    const unsigned g = 32 * (1 + random32() % (XN_WIDE_THREADS / 32 - 1));
    assert(same(513 + random32() % 2000, 1 + random32() % 3, 1 + random32() % 3, g, XN_WIDE_THREADS, NONE));
  }
  for (int k = 0; k < 4096; k++) {
    const unsigned w = 128u << (random32() % 3), g = 32 * (1 + random32() % (w / 32 - 1));
    const unsigned nx = UINT32_MAX / g - random32() % 1000000;
    const unsigned ny = random32() | 1u, nz = random32() | 1u;
    huge(nx, ny, nz, g, w);
  }
  for (int f = WRONG_G; f <= GROUP_COUNT; f++) assert(!same(17, 3, 2, 96, XN_WIDE_THREADS, f));
  printf("PASS %u small grids, 64 large grids, 4096 near the limit, 4 planted faults, dispatch, refusal and top 40 checks\n", small);
}
