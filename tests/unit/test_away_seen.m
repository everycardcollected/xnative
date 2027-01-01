// What the GPU sees behind every list of page edits must be what mem.m's books say, also when a queue fails and its lost edits run again on a new one (memGpuReplayUnlanded).
// CPU only: the queue is a model of the one thing that matters here (M5 Pro, macOS 27.2: runs/hw/edits3.m, tests/unit/test_away_gpu.m). A piece that is mapped shows at once, and with it
// everything that was taken away before; a piece that is only taken away goes on showing its old page until something is mapped. So a list that takes pages away is safe only if something is
// mapped behind the last of them, before the event that says the edits are over. Random lists of maps, remaps, runs taken away and edits that change nothing, on both sides of a border
// between two GPU windows. A failed queue drops everything; now and then one fails and a new one takes over.
// The real driver loses changes when many calls follow each other and the queue never waits for itself between them (test_away_gpu.m, runs/research/last-2ms/pages/burst.m). So this also counts
// addresses that are changed twice before the event behind a list, and calls that come behind IN_A_ROW others without such a wait.
//
// usage: test_away_seen [--neg]. --neg: built with a planted fault in mem.m (away_mutant.py 1 to 7); passes if the fault shows.
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "../src/exec/exec_exit_drain.h"   // MemExitGate
#if __has_feature(objc_arc)
#error "test_away_seen.m is built without ARC, as mem.m is"
#endif

enum { ADDRS = 1600, PAGES = 700, TICKETS = 6000, NOTHING = 0, IN_A_ROW = 8 };
typedef struct { const void *buffer; uint64_t first; uint32_t n; uint32_t at; } Part;   // addresses at.. at + n lie in this window from tile `first` on
static Part part[2];
static uint64_t table[2][ADDRS], seen[2][ADDRS], id_of[PAGES];   // 0: nothing, else heap and offset in one number
static id<MTLSharedEvent> landed_event;
static uint32_t changed_in[2][ADDRS], list_now = 1;   // the last list that changed this address
static long stale_signals, maps, pieces, calls, twice, long_rows, loose, own_waits;

static uint64_t name(const void *heap, uint64_t offset) { return ((uint64_t)(uintptr_t)heap << 16 ^ offset) | 1ull << 63; }

@interface ModelQueue : NSObject { @public BOOL failed, split; long given, over; struct { id<MTLEvent> event; uint64_t value; long given; } said[4]; }   // calls: all so far, and how many it has waited for
@end
@implementation ModelQueue
- (void)updateBufferMappings:(id<MTLBuffer>)buffer heap:(id<MTLHeap>)heap operations:(const MTL4UpdateSparseBufferMappingOperation *)op count:(NSUInteger)count {
  if (failed) return;
  const BOOL away = op[0].mode == MTLSparseTextureMappingModeUnmap;
  if (away) { calls++; pieces += (long)count; }
  long_rows += given - over >= IN_A_ROW;
  loose += split && given > over;   // the next batch behind a signal or a wait, and the last one may still be open
  split = NO;
  given++;
  for (NSUInteger i = 0; i < count; i++) {
    for (int w = 0; w < 2; w++) {
      if ((const void *)buffer != part[w].buffer) continue;
      for (uint64_t t = op[i].bufferRange.location, k = 0; k < op[i].bufferRange.length; k++, t++)
        if (t >= part[w].first && t < part[w].first + part[w].n) {
          const uint64_t a = part[w].at + (t - part[w].first);
          table[w][a] = op[i].mode == MTLSparseTextureMappingModeUnmap ? NOTHING : name(heap, op[i].heapOffset + k);
          if (changed_in[w][a] == list_now) twice++;
          changed_in[w][a] = list_now;
        }
    }
  }
  if (!away) { maps++; memcpy(seen, table, sizeof seen); }
}
- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value {
  if (failed) return;
  split = YES;
  if (event == (id<MTLEvent>)landed_event) { list_now++; stale_signals += memcmp(seen, table, sizeof seen) != 0; }
  id<MTLSharedEvent> e = (id<MTLSharedEvent>)event;
  if (e.signaledValue < value) e.signaledValue = value;
  for (int k = 0; k < 4; k++) if (!said[k].event || said[k].event == event) { said[k].event = event; said[k].value = value; said[k].given = given; break; }
}
- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
  if (failed) return;
  split = YES;
  for (int k = 0; k < 4; k++) if (said[k].event == event && said[k].value == value && said[k].given > over) { over = said[k].given; own_waits++; }
}
@end

static uint32_t seed = 12345;
static uint32_t rnd(uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; }
#define DIE(...) do { fprintf(stderr, "setup: " __VA_ARGS__); fputc('\n', stderr); return 128; } while (0)

int main(int argc, char **argv) { @autoreleasepool {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  g_xn_page_row = IN_A_ROW;   // shorter rows than in play, so that these lists reach the end of one
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
  if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4] || !dev.supportsPlacementSparse) { fprintf(stderr, "SKIP: Metal 4 placement sparse unavailable on this host\n"); return 0; }
  MemErr me = MEM_OK;
  Mem *m = memCreate((void *)dev, &me);
  if (!m) DIE("memCreate: %s", memText(me));
  uint64_t range = 0, border = 0;
  const uint64_t bytes = 96ull << 30, two = 2ull << 30;
  if (memReserve(m, 0, bytes, two, MEM_LO, MEM_HI, &range) != MEM_OK) DIE("no range");
  for (uint64_t at = range + two; at < range + bytes - two && !border; at += two) {
    uint64_t o1 = 0, o2 = 0;
    if (memGpuBuffer(m, at, MEM_PAGE, &o1) != memGpuBuffer(m, at - two, MEM_PAGE, &o2)) border = at;
  }
  if (!border) DIE("no border between two windows in 96 GiB");
  const uint64_t base = border - (ADDRS / 2) * (uint64_t)MEM_PAGE;
  uint64_t off = 0;
  part[0].buffer = memGpuBuffer(m, base, ADDRS * (uint64_t)MEM_PAGE, &off);   // a range across the border lies in the window before it, which goes on behind it
  part[0].first = off / MEM_PAGE; part[0].n = ADDRS; part[0].at = 0;
  part[1].buffer = memGpuBuffer(m, border, MEM_PAGE, &off);
  part[1].first = off / MEM_PAGE; part[1].n = ADDRS / 2; part[1].at = ADDRS / 2;
  if (!part[0].buffer || !part[1].buffer || part[0].buffer == part[1].buffer) DIE("windows");
  uint32_t p0 = 0, list[PAGES];
  if (memPages(m, PAGES, 1, &p0) != MEM_OK) DIE("memPages");
  MemExitGate pk = {0};
  memGpuProgressPeek(m, &pk);
  landed_event = (id<MTLSharedEvent>)pk.event;

  ModelQueue *q = [[ModelQueue alloc] init];
  uint64_t ticket = 0;
  int barrier = 0;
  for (uint32_t i = 0; i < PAGES; i++) list[i] = p0 + i;
  if (memGpuMap(m, base, list, PAGES, 1) != MEM_OK || memGpuSubmit(m, (void *)q, ++ticket, &barrier) != MEM_OK) DIE("first list");
  memGpuEnded(m, ticket, 0);
  for (uint32_t i = 0; i < PAGES; i++) if (!(id_of[i] = table[0][i])) DIE("page %u did not arrive", i);

  long wrong = 0, lost_lists = 0, replays = 0, alone = 0;
  uint32_t fails_for = 0;
  for (uint32_t t = 0; t < TICKETS; t++) {
    if (!q->failed && !rnd(40)) { q->failed = YES; fails_for = 1 + rnd(6); }
    const uint32_t edits = rnd(8) ? rnd(14) : 1;   // an empty list and a single edit are cases of their own
    alone += edits == 1;
    for (uint32_t k = 0; k < edits; k++) {
      const uint32_t n = rnd(5) ? 1 + rnd(6) : 1 + rnd(PAGES - 1), at = rnd(ADDRS - n + 1), from = rnd(PAGES - n + 1);
      const int map = !rnd(3);
      for (uint32_t i = 0; i < n; i++) list[i] = map ? p0 + (rnd(4) ? from + i : rnd(PAGES)) : MEM_NONE;
      if (memGpuMap(m, base + (uint64_t)at * MEM_PAGE, map || rnd(2) ? list : NULL, n, ticket + 1) != MEM_OK) DIE("memGpuMap");
    }
    if (memGpuSubmit(m, (void *)q, ++ticket, &barrier) != MEM_OK) DIE("memGpuSubmit");
    if (barrier && rnd(2)) memGpuWaitEdits(m, (void *)q, ticket);   // as in front of a job
    memGpuEnded(m, ticket, 0);
    if (q->failed) {
      lost_lists++;
      if (--fails_for) continue;
      [q release];
      q = [[ModelQueue alloc] init];
      if (memGpuReplayUnlanded(m, (void *)q) < 0) DIE("replay");
      replays++;
    }
    for (uint32_t i = 0; i < ADDRS; i++) {
      const uint32_t p = memGpuPageAt(m, base + (uint64_t)i * MEM_PAGE);
      const uint64_t want = p == MEM_NONE ? NOTHING : id_of[p - p0];
      if (seen[0][i] != want || (i >= ADDRS / 2 && seen[1][i] != want)) { wrong++; break; }
    }
    if ((wrong || stale_signals || twice || long_rows || loose) && !neg) { fprintf(stderr, "list %u: the GPU does not see what the books say, an address was changed twice, or too many calls came in a row\n", t); break; }
  }
  // An orderly end.
  if (memGpuMap(m, base, NULL, ADDRS, ticket + 1) != MEM_OK || memGpuSubmit(m, (void *)q, ++ticket, &barrier) != MEM_OK) DIE("last list");
  memGpuEnded(m, ticket, 0);
  printf("away_seen: %d lists, %ld of one edit, %ld lost on failed queues, %ld replays; %ld pieces taken away in %ld calls, %ld calls that map. Lists behind which the GPU saw something else than the books: %ld, events signalled before: %ld, addresses changed twice in a list: %ld (%llu lists named one twice), calls behind %d or more others without a wait: %ld (%ld waits), batches behind an open one: %ld\n",
         TICKETS, alone, lost_lists, replays, pieces, calls, maps, wrong, stale_signals, twice, (unsigned long long)memCount(m).page_lists_twice, IN_A_ROW, long_rows, own_waits, loose);
  const int shows = wrong || stale_signals || twice || long_rows || loose;
  if (neg) { puts(shows ? "caught" : "NOT caught"); return !shows; }
  if (!replays || !lost_lists || !pieces || !memCount(m).page_lists_twice) { puts("the cases did not come up"); return 1; }
  if (memFree(m, p0, PAGES) != MEM_OK || memRelease(m, range, bytes) != MEM_OK) DIE("end");
  [q release];
  memDestroy(m);
  return shows;
} }
