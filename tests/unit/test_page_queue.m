// Pages that come to empty addresses go over a queue of their own, beside the drawing (memGpuPageQueue, g_xn_page_queue). CPU only, with a model of both queues: each works through what it was
// given in its order, and only chance says which of the two goes on next. So the drawing queue can be dozens of lists behind, and the page queue before or behind it.
// The model of a change (M5 Pro, macOS 27.2: tests/unit/test_away_gpu.m, runs/hw/edits10.m, runs/research/last-2ms/pages/fresh2.m): a piece that is mapped shows at once; one that is only taken
// away goes on showing its old page until the drawing queue maps something; and what a queue has changed is there for its own next job only behind a signal and a wait.
// Random lists of maps, remaps and runs taken away on both sides of a border between two GPU windows; few addresses, so that a place is often given back and mapped again within a few lists.
// Behind most lists stands a job of the drawing queue, and the wait for the lists is only given when there is one, as exec does it. It must see what the books said when it was queued; only a
// place that was empty then may show a page that came over the page queue since. The same must hold when mem.m's event says that a list is over: other queues go by that. Now and then the
// drawing queue fails: what it had left is lost, and a new one takes over (memGpuReplayUnlanded) while the page queue is still at work; at times the next lists come before it is through.
// The page queue must find every place empty (pages put over others from a second queue get lost at times), and no queue may get more than IN_A_ROW calls without waiting for itself.
//
// usage: test_page_queue [--neg]. --neg: built with a planted fault in mem.m (page_queue_mutant.py 1 to 9); passes if the fault shows.
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "../src/exec/exec_exit_drain.h"   // MemExitGate
#if __has_feature(objc_arc)
#error "test_page_queue.m is built without ARC, as mem.m is"
#endif

enum { ADDRS = 128, PAGES = 300, TICKETS = 60000, NOTHING = 0, FLY = 64, IN_A_ROW = 8, EVENTS = 8 };
enum { UPDATE, SIGNAL, WAIT, LOOK };
enum { NO_JOB, JOB, ONLY_WAIT };   // what stands behind a list; ONLY_WAIT: a job in front of the first books
typedef struct { int kind; const void *buffer, *heap; MTL4UpdateSparseBufferMappingOperation *op; uint32_t n; id<MTLEvent> event; uint64_t value, ticket; } Item;
typedef struct { uint64_t ticket, want[ADDRS]; } Shot;   // the books behind a list
typedef struct { const void *buffer; uint64_t first; uint32_t n, at; } Part;   // addresses at.. at + n lie in this window from tile `first` on
static Part part[2];
static uint64_t table[2][ADDRS], seen[2][ADDRS], id_of[PAGES], beside[2][ADDRS];   // table: 0 nothing, else heap and offset in one number. beside: the last list of the page queue that came here
static Shot shot[FLY];
static uint64_t ticket, lost_to, changed, waited;   // lost_to: while the lost lists run again, the last of them. drawing queue: its last list that changed something, up to which list it waited for its own changes
static id<MTLSharedEvent> landed_event;
static struct { id<MTLEvent> event; uint64_t value; } now_at[EVENTS];   // an event of the GPU alone does not tell the processor its value
static long wrong_look, wrong_event, no_wait, over_page, long_rows, loose, early, looks;

static uint64_t name(const void *heap, uint64_t offset) { return ((uint64_t)(uintptr_t)heap << 16 ^ offset) | 1ull << 63; }
// What a job queued behind list t sees against what the books said then.
static int differs(uint64_t t) {
  const Shot *s = &shot[t % FLY];
  if (s->ticket != t) { fprintf(stderr, "setup: no books of list %llu\n", (unsigned long long)t); exit(128); }
  for (uint32_t i = 0; i < ADDRS; i++)
    for (int w = 0; w < 1 + (i >= ADDRS / 2); w++) {
      if (seen[w][i] == s->want[i]) continue;
      if (s->want[i] == NOTHING && beside[w][i] > t) { early++; continue; }
      return 1;
    }
  return 0;
}

static uint64_t *value_of(id<MTLEvent> e) {
  for (int k = 0; k < EVENTS; k++) { if (!now_at[k].event) now_at[k].event = e; if (now_at[k].event == e) return &now_at[k].value; }
  fprintf(stderr, "setup: more events than expected\n"); exit(128);
}
static BOOL failing(void) { return wrong_look || wrong_event || no_wait || over_page || long_rows || loose; }

// given, waited_for: its calls so far, and how many of them it has waited for; split: a signal or a wait came since the last one; said: its last signal of each event, and the calls in front of it.
@interface ModelQueue : NSObject { @public Item *it; uint32_t n, at, room; BOOL pages, failed, split; long given, waited_for; struct { id<MTLEvent> event; uint64_t value; long given; } said[EVENTS]; }
@end
@implementation ModelQueue
- (void)dealloc { for (uint32_t i = at; i < n; i++) free(it[i].op); free(it); [super dealloc]; }
- (void)add:(Item)x {
  if (failed) { free(x.op); return; }
  if (at == n) at = n = 0;
  if (n == room) { room = room ? room * 2 : 256; it = realloc(it, room * sizeof *it); if (!it) abort(); }
  it[n++] = x;
}
- (void)updateBufferMappings:(id<MTLBuffer>)buffer heap:(id<MTLHeap>)heap operations:(const MTL4UpdateSparseBufferMappingOperation *)op count:(NSUInteger)count {
  MTL4UpdateSparseBufferMappingOperation *o = malloc(count * sizeof *o);
  if (!o) abort();
  memcpy(o, op, count * sizeof *o);
  [self add:(Item){.kind = UPDATE, .buffer = buffer, .heap = heap, .op = o, .n = (uint32_t)count, .ticket = lost_to ? lost_to : ticket + 1}];   // called inside memGpuSubmit of the next ticket, or inside a replay
}
- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value { [self add:(Item){.kind = SIGNAL, .event = event, .value = value}]; }
- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value { [self add:(Item){.kind = WAIT, .event = event, .value = value}]; }
- (void)end:(uint64_t)t job:(int)job { [self add:(Item){.kind = LOOK, .value = t, .n = (uint32_t)job}]; }
- (BOOL)step {   // one more item; NO: nothing left, or it waits
  if (at == n) return NO;
  Item x = it[at];
  switch (x.kind) {
    case UPDATE: {
      const BOOL away = x.op[0].mode == MTLSparseTextureMappingModeUnmap;
      long_rows += given - waited_for >= IN_A_ROW;
      loose += split && given > waited_for;   // the next batch, and the last one may still be open
      split = NO;
      given++;
      for (uint32_t i = 0; i < x.n; i++) for (int w = 0; w < 2; w++) {
        if (x.buffer != part[w].buffer) continue;
        for (uint64_t t = x.op[i].bufferRange.location, k = 0; k < x.op[i].bufferRange.length; k++, t++)
          if (t >= part[w].first && t < part[w].first + part[w].n) {
            const uint64_t a = part[w].at + (t - part[w].first);
            if (pages) over_page += table[w][a] != NOTHING || seen[w][a] != NOTHING;
            table[w][a] = away ? NOTHING : name(x.heap, x.op[i].heapOffset + k);
            if (!away) seen[w][a] = table[w][a];
            if (pages) beside[w][a] = x.ticket;
          }
      }
      if (!away && !pages) memcpy(seen, table, sizeof seen);   // the drawing queue's own change also ends what was taken away before
      if (!pages) changed = x.ticket;
      free(x.op);
      break;
    }
    case SIGNAL: {
      split = YES;
      if (x.event == (id<MTLEvent>)landed_event && x.value && x.value <= ticket && shot[x.value % FLY].ticket == x.value) wrong_event += differs(x.value);
      uint64_t *v = value_of(x.event);
      if (*v < x.value) *v = x.value;
      if ([x.event conformsToProtocol:@protocol(MTLSharedEvent)] && ((id<MTLSharedEvent>)x.event).signaledValue < x.value) ((id<MTLSharedEvent>)x.event).signaledValue = x.value;
      for (int k = 0; k < EVENTS; k++) if (!said[k].event || said[k].event == x.event) { said[k].event = x.event; said[k].value = x.value; said[k].given = given; break; }
      break;
    }
    case WAIT:
      if (*value_of(x.event) < x.value) return NO;
      split = YES;
      if (x.event == (id<MTLEvent>)landed_event && !pages && x.value > waited) waited = x.value;
      for (int k = 0; k < EVENTS; k++) if (said[k].event == x.event && said[k].value >= x.value && said[k].given > waited_for) waited_for = said[k].given;
      break;
    case LOOK:
      if (x.n == NO_JOB) break;
      looks++;
      if (x.n == JOB) wrong_look += differs(x.value);
      no_wait += changed > waited;   // its own changes are only there behind a signal and a wait
      break;
  }
  at++;
  return YES;
}
@end

static void run_out(ModelQueue *q) { BOOL more = YES; while (more) more = [q step]; }
static uint32_t seed = 4711;
static uint32_t rnd(uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; }
#define DIE(...) do { fprintf(stderr, "setup: " __VA_ARGS__); fputc('\n', stderr); return 128; } while (0)
static void books(Mem *m, uint64_t base, uint32_t p0) {
  Shot *s = &shot[ticket % FLY];
  s->ticket = ticket;
  for (uint32_t i = 0; i < ADDRS; i++) { const uint32_t p = memGpuPageAt(m, base + (uint64_t)i * MEM_PAGE); s->want[i] = p == MEM_NONE ? NOTHING : id_of[p - p0]; }
}

static int slow_now(uint32_t t) { return t / 130 % 3 == 0; }

int main(int argc, char **argv) { @autoreleasepool {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  g_xn_page_row = IN_A_ROW;   // shorter rows than in play, so that lists of few pages reach the end of one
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

  ModelQueue *q = [[ModelQueue alloc] init], *pq = [[ModelQueue alloc] init];
  pq->pages = YES;
  memGpuPageQueue(m, (void *)pq);
  int barrier = 0;
  // mem.m's own pages for the addresses without any come with the first ticket. Nine without a job, then a page for an empty address: that one goes over the page queue, and the first job must
  // wait for the own ones all the same.
  __atomic_store_n(&g_xn_page_queue, 1, __ATOMIC_RELAXED);
  uint64_t pending = 0;
  for (int k = 0; k < 10; k++) {
    if (k == 9 && memGpuMap(m, base, &p0, 1, ticket + 1) != MEM_OK) DIE("memGpuMap");
    if (memGpuSubmit(m, (void *)q, ticket + 1, &barrier) != MEM_OK) DIE("the very first lists");
    ticket++;
    if (barrier) pending = ticket;
  }
  if (memCount(m).page_lists_beside != 1) DIE("the first page did not go over the page queue");
  memGpuWaitEdits(m, (void *)q, pending);
  pending = 0;
  [q end:ticket job:ONLY_WAIT];
  run_out(pq);
  run_out(q);
  for (uint64_t t = 1; t <= ticket; t++) memGpuEnded(m, t, 0);
  __atomic_store_n(&g_xn_page_queue, 0, __ATOMIC_RELAXED);
  // Every page once, to learn its name; then all empty. Both lists are over before the rest begins.
  for (uint32_t k = 0; k < PAGES; k += ADDRS) {
    const uint32_t n = PAGES - k < ADDRS ? PAGES - k : ADDRS;
    for (uint32_t i = 0; i < n; i++) list[i] = p0 + k + i;
    for (int way = 0; way < 2; way++) {
      if (memGpuMap(m, base, way ? NULL : list, n, ticket + 1) != MEM_OK || memGpuSubmit(m, (void *)q, ticket + 1, &barrier) != MEM_OK) DIE("first lists");
      ticket++;
      if (barrier) memGpuWaitEdits(m, (void *)q, ticket);
      run_out(q);
      memGpuEnded(m, ticket, 0);
      for (uint32_t i = 0; !way && i < n; i++) if (!(id_of[k + i] = table[0][i])) DIE("page %u did not arrive", k + i);
    }
  }
  uint64_t ended = ticket;
  __atomic_store_n(&g_xn_page_queue, 1, __ATOMIC_RELAXED);

  long lost_looks = 0, replays = 0, wrong_replay = 0, deep = 0, busy_replays = 0, at_once = 0;
  uint32_t fails_for = 0, hold = 0;   // hold: for so many tickets a new drawing queue does not go on
  dispatch_queue_t late = dispatch_queue_create("page queue", NULL);
  for (uint32_t t = 0; t < TICKETS; t++) {
    if (!q->failed && !rnd(400)) { q->failed = YES; fails_for = 1 + rnd(20); }
    // As in play: most lists only bring pages to empty addresses, every 50th or so takes many away at once. A few do everything. Every fifth ticket has no list at all.
    const uint32_t edits = rnd(5) ? 1 + rnd(3) : 0, lot = !rnd(50), only_new = !lot && rnd(40) != 0;
    for (uint32_t k = 0; k < edits; k++) {
      const uint32_t n = lot ? 20 + rnd(60) : 1 + rnd(only_new ? 3 : 8), at = rnd(ADDRS - n + 1);
      const int map = only_new || (!lot && !rnd(3));
      int skip = 0;
      for (uint32_t i = 0; i < n; i++) {
        list[i] = map ? p0 + rnd(PAGES) : MEM_NONE;
        skip |= only_new && memGpuPageAt(m, base + (uint64_t)(at + i) * MEM_PAGE) != MEM_NONE;
      }
      if (!skip && memGpuMap(m, base + (uint64_t)at * MEM_PAGE, list, n, ticket + 1) != MEM_OK) DIE("memGpuMap");
    }
    if (q->failed && !rnd(3)) {   // pages come to empty addresses and go again in one list: lost, it runs again and takes away what the books call empty all the while
      const uint32_t n = 1 + rnd(12), at = rnd(ADDRS - n + 1);
      int skip = 0;
      for (uint32_t i = 0; i < n; i++) { list[i] = p0 + rnd(PAGES); skip |= memGpuPageAt(m, base + (uint64_t)(at + i) * MEM_PAGE) != MEM_NONE; }
      if (!skip && (memGpuMap(m, base + (uint64_t)at * MEM_PAGE, list, n, ticket + 1) != MEM_OK || memGpuMap(m, base + (uint64_t)at * MEM_PAGE, NULL, n, ticket + 1) != MEM_OK)) DIE("memGpuMap");
    }
    if (memGpuSubmit(m, (void *)q, ticket + 1, &barrier) != MEM_OK) DIE("memGpuSubmit");
    ticket++;
    books(m, base, p0);
    if (barrier) pending = ticket;
    const int job = rnd(5) ? JOB : NO_JOB;
    if (job == JOB && pending) { memGpuWaitEdits(m, (void *)q, pending); pending = 0; }
    [q end:ticket job:job];
    if (q->failed) {
      if (--fails_for) { if (!slow_now(t) && !rnd(3)) [pq step]; continue; }
      // The new queue. What the page queue has left comes a little later, from another thread: if mem.m does not wait for it, the new queue is there first.
      const BOOL left = pq->at < pq->n;
      dispatch_semaphore_t over = dispatch_semaphore_create(0);
      busy_replays += left;
      if (left) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300000), late, ^{ run_out(pq); dispatch_semaphore_signal(over); });
      ModelQueue *nq = [[ModelQueue alloc] init];
      memGpuProgressPeek(m, &pk);
      lost_to = pk.last_event_ticket;
      if (memGpuReplayUnlanded(m, (void *)nq) < 0) DIE("replay");
      lost_to = 0;
      const BOOL first = left && dispatch_semaphore_wait(over, dispatch_time(DISPATCH_TIME_NOW, 50000)) != 0, on = !left && rnd(3);   // on: the next lists come before the new queue is through
      if (!on) run_out(nq);
      if (first) dispatch_semaphore_wait(over, DISPATCH_TIME_FOREVER);
      dispatch_release(over);
      if (!on) wrong_replay += differs(ticket);
      at_once += on;
      hold = on ? 10 + rnd(20) : 0;
      replays++;
      lost_looks += (long)(ticket - ended);
      while (ended < ticket) memGpuEnded(m, ++ended, 0);
      [q release];
      q = nq;
      if (!on) { changed = waited = ticket; pending = 0; } else pending = ticket;   // as exec does: the processor has waited for it. Else the next job must
      continue;
    }
    // Both go on for a while. The drawing queue is kept between 0 and some 40 lists behind; at times the page queue only goes on when the other one waits for it.
    const uint32_t lag = t / 200 % 5 * 10, slow = slow_now(t);
    for (uint32_t k = rnd(24); k; k--) {
      if (!slow && !rnd(3)) { [pq step]; continue; }
      if (ticket - ended < lag || hold) continue;
      const BOOL look = q->at < q->n && q->it[q->at].kind == LOOK;
      const uint64_t which = look ? q->it[q->at].value : 0;
      if ([q step] && look) { ended = which; memGpuEnded(m, ended, 0); }
    }
    hold -= hold > 0;
    while (ticket - ended > 48) {   // the books are kept for 64
      const BOOL look = q->at < q->n && q->it[q->at].kind == LOOK;
      const uint64_t which = look ? q->it[q->at].value : 0;
      if (![q step]) { if (![pq step]) DIE("both queues wait"); continue; }
      if (look) { ended = which; memGpuEnded(m, ended, 0); }
    }
    deep += ticket - ended >= 20;
    if (failing() || wrong_replay) { if (!neg) fprintf(stderr, "ticket %llu: the GPU does not see what the books said, or a rule is broken\n", (unsigned long long)ticket); break; }
  }
  // One case chance does not find: the only lost list brings a page to an empty address and takes it away again. Its replay takes away what the books call empty all the while, so the next page
  // for that address must not overtake it on the page queue.
  if (!failing() && !wrong_replay) {
    while ([q step] || [pq step]) { }
    while (ended < ticket) memGpuEnded(m, ++ended, 0);
    uint32_t g = 0;
    while (g < ADDRS && memGpuPageAt(m, base + (uint64_t)g * MEM_PAGE) != MEM_NONE) g++;
    if (g == ADDRS) DIE("no empty address left");
    const uint64_t at = base + (uint64_t)g * MEM_PAGE;
    q->failed = YES;
    if (memGpuMap(m, at, &p0, 1, ticket + 1) != MEM_OK || memGpuMap(m, at, NULL, 1, ticket + 1) != MEM_OK || memGpuSubmit(m, (void *)q, ticket + 1, &barrier) != MEM_OK) DIE("the last failure");
    lost_to = ++ticket;
    books(m, base, p0);
    [q release];
    q = [[ModelQueue alloc] init];
    if (memGpuReplayUnlanded(m, (void *)q) < 0) DIE("replay");
    lost_to = 0;
    memGpuEnded(m, ++ended, 0);
    for (int k = 0; k < 9; k++) {
      if (k == 8 && memGpuMap(m, at, &p0, 1, ticket + 1) != MEM_OK) DIE("memGpuMap");
      if (memGpuSubmit(m, (void *)q, ticket + 1, &barrier) != MEM_OK) DIE("memGpuSubmit");
      ticket++;
      books(m, base, p0);
    }
    memGpuWaitEdits(m, (void *)q, ticket);
    [q end:ticket job:JOB];
    run_out(pq);
    while ([q step] || [pq step]) { }
  }
  const MemCounts c = memCount(m);
  printf("page_queue: %llu tickets, %ld jobs, %ld behind 20 or more others; %llu lists over the page queue, %llu of %llu others could not as a page was still to be taken away; %ld times a page was there early. "
         "%ld new queues, %ld with the page queue at work, %ld not through when the next lists came, %ld jobs lost. Jobs that saw something else than the books: %ld, events too early: %ld, jobs in front of their own changes: %ld, "
         "wrong behind a new queue: %ld, pages put over others by the page queue: %ld, calls behind %d or more others without a wait: %ld, batches behind an open one: %ld\n",
         (unsigned long long)ticket, looks, deep, (unsigned long long)c.page_lists_beside, (unsigned long long)c.page_lists_held, (unsigned long long)(c.page_lists - c.page_lists_beside), early, replays, busy_replays, at_once, lost_looks, wrong_look,
         wrong_event, no_wait, wrong_replay, over_page, IN_A_ROW, long_rows, loose);
  const int shows = failing() || wrong_replay;
  if (neg) { puts(shows ? "caught" : "NOT caught"); return !shows; }
  if (!replays || !busy_replays || !at_once || !deep || !early || !c.page_lists_beside || !c.page_lists_held) { puts("the cases did not come up"); return 1; }
  puts(shows ? "FAIL" : "PASS");
  return shows;
} }
