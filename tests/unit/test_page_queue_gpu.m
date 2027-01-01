// Pages that come to empty addresses over a queue of their own (memGpuPageQueue), on the GPU, with a backlog as in play: does every job see what the books said when it was queued, and how long
// does the drawing queue stand still at a list? The rules are checked without a GPU by test_page_queue.m; this asks whether the GPU keeps them (runs/hw/edits10.m: pages put over MAPPED ones from
// a second queue are sometimes not seen).
// Random lists through memGpuMap and memGpuSubmit at 512 addresses around a border between two GPU windows, where a page lies in both: mostly runs of pages for empty addresses, every 200th list
// takes many away, a few do everything. Behind each list stands a job that reads every address at its start and at its end. Up to 64 jobs are queued. Every 2,000 tickets something changes: how
// long a job is, how many are queued, and whether the page queue is used (every other time).
// A mapped address must show its page. One that is empty in the books may also show its last page or its next one; both are counted.
// Jobs also write: at their end they leave their ticket in the sixth word of some pages, through the addresses. Every later job must read it there, and at the end the processor must. Every few tickets
// some pages get a second address, are taken away from the first, written through the second and put back at the first, a ticket for each: what was written in between must show there.
// Every 16th ticket's job runs on a third queue. As in exec it waits for an event of the drawing queue that only the GPU knows, and the drawing queue has waited for its page changes before that. (It must
// not wait for mem.m's own event, which the processor can read as well: then one of the two queues soon hangs for good. SHARED=1 shows it.) Every 12th ticket has no job, and the wait for its list is
// left to the next one, as in exec.
// Long rows of calls: ROWS=n makes about every n-th list one that changes single pages at every second address of a stretch of 60 to 512: taken away, others put over them, or new ones for the places the last
// such list emptied. With CALL=1 each of them is a call of its own, and ROW says after how many calls the queue waits for itself. LONE, bits: what else may stand around a list, as exec sends it in play:
// 1 a signal right in front of it that nobody waits for, 2 another one right behind it, 4 a wait for a value that is long there, behind it and in front of the wait for the list. The report names the longest list.
// BACK=n: every n-th ticket takes all pages of a stretch away and has no job, and the very next one brings others there. Nobody waits between the two lists then, as exec does it: the way of versions up to 81
// lost whole lists there, for hundreds of jobs.
//
// usage: test_page_queue_gpu [--neg] [SECONDS]. --neg: linked with a mem.m with a planted fault (page_queue_mutant.py 1 or 4); passes if the fault shows.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "mem.h"
#include "mem_limit.h"
#include "xn_ledger.h"   // memGpuResidencyDynamic
#if __has_feature(objc_arc)
#error "test_page_queue_gpu.m is built without ARC, as mem.m is"
#endif

enum { ADDRS = 512, VIEWS = ADDRS + ADDRS / 2, EACH = 2, WORDS = VIEWS * EACH, PAGES = 1500, FLY = 64, MOST_TICKETS = 2000000, PHASE = 2000, KINDS = 4, MODES = 4, PAST = 40 };
enum { NO_LIST, BESIDE, FRESH, LIVE };
static const char *const KIND[KINDS] = {"no page list", "over the page queue", "new pages, drawing queue", "pages taken or replaced"};
static const struct { double ms; uint32_t most; } MODE[MODES] = {{0.25, FLY}, {0.25, 24}, {0.01, 12}, {0.5, FLY}};
#define DIE(...) do { fprintf(stderr, "setup: " __VA_ARGS__); fputc('\n', stderr); _exit(128); } while (0)
typedef struct { uint64_t ticket; uint32_t want[ADDRS], mark[ADDRS]; } Shot;   // the books behind a list: page of ours, or PAGES: nothing; and what its sixth word holds when the job begins
typedef struct { uint64_t from; uint32_t page; } Was;
static Mem *M;
static id<MTLDevice> D;
static id<MTL4CommandQueue> Q, P, R;   // drawing queue, page queue, a third one
static id<MTLSharedEvent> done;
static id<MTLEvent> q_at, r_at;   // how far Q (two values a ticket: before and behind its job) and R (one) are, for the other one
static int lone;   // LONE, bits: 1 the signal in front of a list, 2 the signal behind it, 4 the wait behind it
static id<MTLSharedEvent> alone;   // LONE=1: nobody waits for its signals
static uint64_t alone_n;
static uint32_t rows;   // ROWS=n
static uint32_t pair_every;   // BACK=n
static struct { uint32_t at, n; } pair;   // the stretch that the ticket before has emptied
static long pairs;
static long long_rows;
static int shared;   // SHARED=1: the third queue waits for mem.m's event itself
// For looking closer: THIRD=0 no jobs on the third queue, EMPTY=0 every ticket has a job, HOLES=0 no job reads an address that is empty in the books, BESIDE=0 or 1 the page queue never or always on, MODE=0 to 3 only these jobs
static int third_on = 1, empty_on = 1, holes_on = 1, beside_only = -1, mode_only = -1;
// What went wrong, by the list that brought the page (or took it away): the jobs that saw it, and how.
typedef struct { uint64_t list, first, last; uint32_t jobs, addresses, zero, old, other, start, end, one_window, was_empty; } Event;
static Event event_[4096];
static uint32_t events;
static id<MTLComputePipelineState> LOOK, BUSY, FILL;
static id<MTLBuffer> OUT, AT, ARG, WRITE;   // WRITE: by job, 1 for each address it writes through
static id<MTL4CommandAllocator> al[FLY];
static id<MTL4CommandBuffer> cb[FLY];
static id<MTL4ArgumentTable> tab[FLY];
static Shot shot[FLY];
static Was was[ADDRS][PAST];   // what came to an address, newest first. Deep enough for all lists that are queued: a job may see a page of any later one at an address that is empty for it
static double *began, *ended;
static uint8_t *kind, *mode, *where, *idle;   // idle: the GPU had ended everything when this ticket's list came
enum { ON_Q, ON_R, NO_JOB };
static _Atomic int gpu_errors;
static uint64_t cpu, base, ticket, checked;
static uint32_t phys, seed = 20261231, mark[PAGES];
static long wrong[2], last_seen, next_seen, words_read, written, put_back;

static double now(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
static uint32_t rnd(uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; }
static uint32_t content(uint32_t p) { return 0x10000u + p; }   // every word of page p of ours
static uint32_t in_books(uint32_t i) { const uint32_t p = memGpuPageAt(M, base + (uint64_t)i * MEM_PAGE); return p == MEM_NONE ? PAGES : p - phys; }

static void no_job(void) { where[ticket] = NO_JOB; [Q signalEvent:q_at value:2 * ticket + 1]; [Q signalEvent:done value:ticket]; }
static void job(uint32_t turns, int on) {
  const uint32_t s = ticket % FLY;
  where[ticket] = (uint8_t)on;
  uint32_t *g = (uint32_t *)((char *)ARG.contents + s * 256);
  g[0] = turns;
  g[1] = 0x80000000u | (uint32_t)ticket;
  [al[s] reset];
  [cb[s] beginCommandBufferWithAllocator:al[s]];
  id<MTL4ComputeCommandEncoder> e = [cb[s] computeCommandEncoder];
  [e barrierAfterQueueStages:MTLStageAll | MTLStageResourceState beforeStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
  [tab[s] setAddress:AT.gpuAddress atIndex:0];
  [tab[s] setAddress:OUT.gpuAddress + (uint64_t)s * 2 * WORDS * 4 atIndex:1];
  [tab[s] setAddress:ARG.gpuAddress + (uint64_t)s * 256 atIndex:2];
  [tab[s] setAddress:WRITE.gpuAddress + (uint64_t)s * ADDRS * 4 atIndex:3];
  [e setArgumentTable:tab[s]];
  for (int k = 0; k < 2; k++) {
    if (k) {
      [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
      [e setComputePipelineState:BUSY];
      [e dispatchThreadgroups:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
      [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
      [tab[s] setAddress:OUT.gpuAddress + (uint64_t)(s * 2 + 1) * WORDS * 4 atIndex:1];
      [e setArgumentTable:tab[s]];
    }
    [e setComputePipelineState:LOOK];
    [e dispatchThreadgroups:MTLSizeMake((WORDS + 63) / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  }
  [e barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
  [e setComputePipelineState:FILL];
  [e dispatchThreadgroups:MTLSizeMake(ADDRS / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  [e endEncoding];
  [cb[s] endCommandBuffer];
  MTL4CommitOptions *o = [[MTL4CommitOptions new] autorelease];
  const uint64_t t = ticket;
  [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
    began[t] = f.GPUStartTime;
    ended[t] = f.GPUEndTime;
    if (f.error) { atomic_fetch_add(&gpu_errors, 1); NSLog(@"job %llu: %@", t, f.error); }
  }];
  const id<MTL4CommandBuffer> c[1] = {cb[s]};
  if (on == ON_R) {
    if (shared) [R waitForEvent:q_at value:2 * ticket - 1];
    else {
      [Q signalEvent:q_at value:2 * ticket];
      [R waitForEvent:q_at value:2 * ticket];
    }
    [R commit:c count:1 options:o];
    [R signalEvent:r_at value:ticket];
    [Q waitForEvent:r_at value:ticket];   // the next list may take away what this job reads
  } else [Q commit:c count:1 options:o];
  [Q signalEvent:q_at value:2 * ticket + 1];
  [Q signalEvent:done value:ticket];
}
static void note(uint64_t t, uint32_t i, uint32_t w, uint32_t v) {
  int k = 0;
  while (k < PAST - 1 && was[i][k].from > t) k++;   // the last list up to this job that brought a page here
  const uint64_t list = was[i][k].from;
  Event *e = NULL;
  for (uint32_t j = events; j > 0 && j + 64 > events; j--) if (event_[j - 1].list == list) { e = &event_[j - 1]; break; }
  if (!e) {
    if (events == sizeof event_ / sizeof *event_) return;
    e = &event_[events++];
    *e = (Event){.list = list, .first = t};
  }
  if (e->last != t) { e->jobs++; e->last = t; }
  if (!(w & 1)) {
    e->addresses += t == e->first && w < WORDS;
    if (!v) e->zero++; else if (k < PAST - 1 && was[i][k + 1].from && v == content(was[i][k + 1].page)) e->old++; else e->other++;
  }
  if (w < WORDS) e->start++; else e->end++;
}
static void tell_events(void) {
  long late[3] = {0}, lasts[5] = {0}, by_kind[KINDS] = {0}, by_mode[MODES] = {0}, zero = 0, old = 0, other = 0, both = 0, start = 0, end = 0, behind_none = 0, behind_third = 0, behind_list = 0, on_idle = 0, by_list = 0, by_none = 0, pages_lost = 0;
  for (uint32_t j = 0; j < events; j++) {
    const Event *e = &event_[j];
    const uint64_t d = e->first - e->list;
    late[d < 2 ? d : 2]++;
    lasts[e->jobs < 2 ? 0 : e->jobs < 3 ? 1 : e->jobs < 5 ? 2 : e->jobs < 20 ? 3 : 4]++;
    by_kind[kind[e->list]]++; by_mode[mode[e->list]]++;
    zero += e->zero > 0; old += e->old > 0; other += e->other > 0;
    both += e->start && e->end; start += e->start && !e->end; end += !e->start && e->end;
    on_idle += idle[e->list];
    pages_lost += e->addresses > 0;   // else only what was written through such an address is missing in the page
    int with = 0;   // right again: with a further list, or by itself?
    uint64_t r = e->last;
    do with |= ++r <= ticket && kind[r] != NO_LIST; while (r < ticket && where[r] == NO_JOB);
    if (with) by_list++; else by_none++;
    behind_none += where[e->list - 1] == NO_JOB; behind_third += where[e->list - 1] == ON_R; behind_list += kind[e->list - 1] != NO_LIST;
    if (j < 12) printf("  list %llu (%s, mode %u; the ticket before: %s, %s): wrong from job %+lld on in %u jobs, %u addresses; words zero %u, last page %u, other %u; at the start %u, at the end %u\n", (unsigned long long)e->list, KIND[kind[e->list]], mode[e->list],
                       KIND[kind[e->list - 1]], where[e->list - 1] == NO_JOB ? "no job" : where[e->list - 1] == ON_R ? "third queue" : "drawing queue", (long long)(e->first - e->list), e->jobs, e->addresses, e->zero, e->old, e->other, e->start, e->end);
  }
  long lists[KINDS] = {0}, lists_by_mode[MODES] = {0}, lists_idle = 0;
  for (uint64_t t = 1; t <= ticket; t++) { lists[kind[t]]++; if (kind[t] != NO_LIST) { lists_by_mode[mode[t]]++; lists_idle += idle[t]; } }
  printf("page_queue_gpu: %u lists whose change was not seen: first by their own job %ld, the next one %ld, later %ld; for 1 job %ld, 2: %ld, 3 to 4: %ld, 5 to 19: %ld, more: %ld; words zero in %ld, the last page in %ld, something else in %ld;"
         " at the start and the end of a job %ld, only at the start %ld, only at the end %ld; behind a ticket without a job %ld, behind one on the third queue %ld, behind a list in the ticket before %ld\n",
         events, late[0], late[1], late[2], lasts[0], lasts[1], lasts[2], lasts[3], lasts[4], zero, old, other, both, start, end, behind_none, behind_third, behind_list);
  printf("  %ld of them with pages that did not show; right again with the next list %ld, without one %ld; the GPU had nothing to do when the list came: %ld of %ld lists, else %ld of %ld\n", pages_lost, by_list, by_none, on_idle, lists_idle, (long)events - on_idle, lists[1] + lists[2] + lists[3] - lists_idle);
  for (int k = 1; k < KINDS; k++) printf("  %s: %ld of %ld lists\n", KIND[k], by_kind[k], lists[k]);
  for (int k = 0; k < MODES; k++) printf("  mode %d (jobs of %.2f ms, up to %u queued): %ld of %ld lists\n", k, MODE[k].ms, MODE[k].most, by_mode[k], lists_by_mode[k]);
}
static void check(uint64_t t) {
  if (where[t] == NO_JOB) return;
  const Shot *s = &shot[t % FLY];
  const uint32_t *o = (const uint32_t *)OUT.contents + (uint64_t)(t % FLY) * 2 * WORDS;
  uint32_t bad = 0, first = 0;
  words_read += 2 * WORDS;
  for (uint32_t w = 0; w < 2 * WORDS; w++) {
    const uint32_t v = o[w], view = w % WORDS / EACH, i = view < ADDRS ? view : view - ADDRS / 2, p = s->want[i];
    if (!holes_on && p == PAGES) continue;
    if (v == (p == PAGES ? 0 : w & 1 ? s->mark[i] : content(p)) || (p == PAGES && w & 1)) continue;
    if (p == PAGES) {
      int old = 0, next = 0;
      for (int k = 0; k < PAST && was[i][k].from; k++) if (content(was[i][k].page) == v) { if (was[i][k].from > t) next = 1; else old = 1; }
      if (next) { next_seen++; continue; }
      if (old) { last_seen++; continue; }
    }
    if (!bad++) first = w;
    note(t, i, w, v);
  }
  if (!bad) return;
  const int on = beside_only < 0 ? (t / PHASE) & 1 : beside_only;
  if (wrong[on]++ < 4) {
    const uint32_t view = first % WORDS / EACH, i = view < ADDRS ? view : view - ADDRS / 2;
    fprintf(stderr, "ticket %llu (%s%s), page queue %s: %u of %u words wrong; first: address %u, %s window, at the %s of the job, %#x instead of %#x; came there last: list %llu (%s)\n", (unsigned long long)t, KIND[kind[t]], where[t] == ON_R ? ", third queue" : "", on ? "on" : "off", bad,
            2 * WORDS, i, view < ADDRS ? "first" : "other", first < WORDS ? "start" : "end", o[first], s->want[i] == PAGES ? 0 : first & 1 ? s->mark[i] : content(s->want[i]), (unsigned long long)was[i][0].from, KIND[kind[was[i][0].from]]);
  }
}
static void catch_up(uint64_t to) {
  if (![done waitUntilSignaledValue:to timeoutMS:20000]) DIE("the GPU did not end: job %llu of %llu", (unsigned long long)done.signaledValue, (unsigned long long)ticket);
  while (checked < done.signaledValue) { check(++checked); memGpuEnded(M, checked, 0); }
}
static int by_size(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static int test_main(int argc, char **argv) {
  const int neg = argc > 1 && !strcmp(argv[1], "--neg");
  const double seconds = argc > 1 + neg ? atof(argv[1 + neg]) : 15;
  shared = getenv("SHARED") != NULL;
  const char *v;
  if ((v = getenv("ROWS"))) rows = (uint32_t)atoi(v);
  if ((v = getenv("BACK"))) pair_every = (uint32_t)atoi(v);
  if ((v = getenv("ROW"))) g_xn_page_row = (uint32_t)atoi(v);
  if ((v = getenv("CALL"))) g_xn_page_call = (uint32_t)atoi(v);
  if ((v = getenv("THIRD"))) third_on = atoi(v);
  if ((v = getenv("EMPTY"))) empty_on = atoi(v);
  if ((v = getenv("HOLES"))) holes_on = atoi(v);
  if ((v = getenv("BESIDE"))) beside_only = atoi(v);
  if ((v = getenv("MODE"))) mode_only = atoi(v) & 3;
  @autoreleasepool {
    D = MTLCreateSystemDefaultDevice();
    if (!D || ![D supportsFamily:MTLGPUFamilyMetal4] || !D.supportsPlacementSparse) DIE("Metal 4 is needed");
    memLimitStart(D, 3072);
    MemErr me;
    NSError *er = nil;
    if (!(M = memCreate((void *)D, &me))) DIE("memCreate: %s", memText(me));
    Q = [D newMTL4CommandQueue];
    P = [D newMTL4CommandQueue];
    R = [D newMTL4CommandQueue];
    done = [D newSharedEvent];
    lone = getenv("LONE") ? atoi(getenv("LONE")) : 0;
    alone = [D newSharedEvent];
    alone.signaledValue = alone_n = 1;
    q_at = [D newEvent];
    r_at = [D newEvent];
    OUT = [D newBufferWithLength:(NSUInteger)FLY * 2 * WORDS * 4 options:MTLResourceStorageModeShared];
    AT = [D newBufferWithLength:VIEWS * 8 options:MTLResourceStorageModeShared];
    ARG = [D newBufferWithLength:FLY * 256 options:MTLResourceStorageModeShared];
    WRITE = [D newBufferWithLength:FLY * ADDRS * 4 options:MTLResourceStorageModeShared];   // 1: the job writes there; 2: it reads there
    began = calloc(MOST_TICKETS, sizeof *began);
    ended = calloc(MOST_TICKETS, sizeof *ended);
    kind = calloc(MOST_TICKETS, 1);
    mode = calloc(MOST_TICKETS, 1);
    where = calloc(MOST_TICKETS, 1);
    idle = calloc(MOST_TICKETS, 1);
    if (!OUT || !AT || !ARG || !WRITE || !began || !ended || !kind || !mode || !where || !idle) DIE("memory");
    id<MTLResidencySet> own = [D newResidencySetWithDescriptor:[[MTLResidencySetDescriptor new] autorelease] error:&er];
    for (id<MTLAllocation> x in @[OUT, AT, ARG, WRITE]) [own addAllocation:x];
    [own commit];
    [own requestResidency];
    [Q addResidencySet:own];
    [R addResidencySet:own];
    for (id<MTL4CommandQueue> x in @[Q, P, R]) {
      [x addResidencySet:(id<MTLResidencySet>)memGpuResidency(M)];
      [x addResidencySet:(id<MTLResidencySet>)memGpuResidencyDynamic(M)];
    }
    memGpuPageQueue(M, (void *)P);
    id<MTLLibrary> lib = [D newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; struct Page { device uint *p; };\n"
      "kernel void look(constant Page *a [[buffer(0)]], device uint *o [[buffer(1)]], constant uint *on [[buffer(3)]], uint i [[thread_position_in_grid]]) {\n"
      "  const uint view = i / 2u, at = view < 512u ? view : view - 256u; if (i < 1536u) o[i] = on[at] & 2u ? a[view].p[i & 1u ? 5u : (i * 97u) & 16383u] : 0u; }\n"
      "kernel void fill(constant Page *a [[buffer(0)]], constant uint2 &n [[buffer(2)]], constant uint *on [[buffer(3)]], uint i [[thread_position_in_grid]]) { if (on[i] & 1u) a[i].p[5] = n.y; }\n"
      "kernel void busy(device uint *o [[buffer(1)]], constant uint2 &m [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
      "  const uint n = m.x; float x = float(i) * 1e-6f; for (uint j = 0; j < n; j++) x = fma(x, 0.9999f, 0.5f); if (x < -1e9f) o[0] = 1; }" options:nil error:&er];
    if (!lib) DIE("%s", er.localizedDescription.UTF8String);
    _Static_assert(WORDS == 1536, "the kernel has the number of words in it");
    LOOK = [D newComputePipelineStateWithFunction:[[lib newFunctionWithName:@"look"] autorelease] error:&er];
    BUSY = [D newComputePipelineStateWithFunction:[[lib newFunctionWithName:@"busy"] autorelease] error:&er];
    FILL = [D newComputePipelineStateWithFunction:[[lib newFunctionWithName:@"fill"] autorelease] error:&er];
    MTL4ArgumentTableDescriptor *td = [[MTL4ArgumentTableDescriptor new] autorelease];
    td.maxBufferBindCount = 4;
    for (int k = 0; k < FLY; k++) {
      al[k] = [D newCommandAllocator];
      cb[k] = [D newCommandBuffer];
      tab[k] = [D newArgumentTableWithDescriptor:td error:&er];
    }
    if (!LOOK || !BUSY || !FILL || !tab[FLY - 1]) DIE("no pipeline");

    if (memReserve(M, 0, (uint64_t)PAGES * MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &cpu) != MEM_OK || memPages(M, PAGES, 1, &phys) != MEM_OK) DIE("memory");
    static uint32_t list[PAGES];
    for (uint32_t i = 0; i < PAGES; i++) list[i] = phys + i;
    if (memMap(M, cpu, list, PAGES, MEM_R | MEM_W) != MEM_OK) DIE("memMap");
    for (uint32_t p = 0; p < PAGES; p++) {
      uint32_t *w = memHostBegin(M, cpu + (uint64_t)p * MEM_PAGE, MEM_PAGE, MEM_W, NULL);
      if (!w) DIE("no host write");
      for (uint32_t i = 0; i < MEM_PAGE / 4; i++) w[i] = content(p);
      mark[p] = content(p);
      memHostEnd(M, cpu + (uint64_t)p * MEM_PAGE, MEM_PAGE);
    }
    uint64_t range = 0, border = 0;
    const uint64_t bytes = 96ull << 30, two = 2ull << 30;
    if (memReserve(M, 0, bytes, two, MEM_LO, MEM_HI, &range) != MEM_OK) DIE("no range");
    for (uint64_t at = range + two; at < range + bytes - two && !border; at += two) {
      uint64_t o1 = 0, o2 = 0;
      if (memGpuBuffer(M, at, MEM_PAGE, &o1) != memGpuBuffer(M, at - two, MEM_PAGE, &o2)) border = at;
    }
    if (!border) DIE("no border between two windows in 96 GiB");
    base = border - (ADDRS / 2) * (uint64_t)MEM_PAGE;
    uint64_t *a = AT.contents;
    for (uint32_t i = 0; i < ADDRS / 2; i++) a[i] = memGpuAddr(M, base + (uint64_t)i * MEM_PAGE, MEM_PAGE);
    for (uint32_t i = ADDRS / 2; i < ADDRS; i++) {   // behind the border: through its own window, and through the one before it, as an access goes that begins in front of the border
      a[i] = memGpuAddr(M, base + (uint64_t)i * MEM_PAGE, MEM_PAGE);
      const uint64_t from = border - MEM_PAGE, back = base + (uint64_t)i * MEM_PAGE - from, to = memGpuAddr(M, from, back + MEM_PAGE);
      if (!to) DIE("no address across the border");
      a[i + ADDRS / 2] = to + back;
    }

    int barrier = 0;
    uint32_t turns[MODES];
    __atomic_store_n(&g_xn_page_queue, 0, __ATOMIC_RELAXED);
    for (int k = 0; k < 8; k++) {   // how long is a turn of the busy loop?
      if (memGpuSubmit(M, (void *)Q, ++ticket, &barrier) != MEM_OK) DIE("memGpuSubmit");
      if (barrier) memGpuWaitEdits(M, (void *)Q, ticket);
      shot[ticket % FLY].ticket = ticket;
      for (uint32_t i = 0; i < ADDRS; i++) shot[ticket % FLY].want[i] = PAGES;
      for (uint32_t i = 0; i < ADDRS; i++) ((uint32_t *)WRITE.contents)[(uint64_t)(ticket % FLY) * ADDRS + i] = holes_on ? 2 : 0;
      job(4000, ON_Q);
      catch_up(ticket);
      for (int spin = 0; spin < 5000 && !(ended[ticket] > 0); spin++) usleep(100);
    }
    const double per = (ended[ticket] - began[ticket]) * 1e3 / 4000;
    for (int k = 0; k < MODES; k++) turns[k] = (uint32_t)(MODE[k].ms / per) + 1;
    const uint64_t warm = ticket;
    uint64_t pending = 0;

    const double t0 = now();
    while (now() - t0 < seconds && ticket + 1 < MOST_TICKETS && !(neg && wrong[1])) @autoreleasepool {
      memLimitCheck();
      for (int burst = 0; burst < 200 && ticket + 1 < MOST_TICKETS; burst++) {
        const uint64_t t = ticket + 1;
        const uint32_t md = mode_only < 0 ? t / PHASE / 2 % MODES : (uint32_t)mode_only, on = beside_only < 0 ? t / PHASE & 1 : (uint32_t)beside_only;
        __atomic_store_n(&g_xn_page_queue, on, __ATOMIC_RELAXED);
        const uint32_t edits = rnd(3) ? 1 + rnd(3) : 0, lot = !rnd(200), only_new = !lot && rnd(150) != 0;
        int replaces = 0, has = 0;
        static struct { uint32_t at, by, n, step, page[6]; } back;   // step 1: a second address for the pages at `at`; 2: away from there; 3: written through the second; 4: put back
        const uint32_t step = back.step;
        if (step && step != 3) {
          const uint32_t to = step == 1 ? back.by : back.at;
          for (uint32_t i = 0; i < back.n; i++) { list[i] = step == 2 ? MEM_NONE : phys + back.page[i]; replaces |= in_books(to + i) != PAGES; }
          if (memGpuMap(M, base + (uint64_t)to * MEM_PAGE, list, back.n, t) != MEM_OK) DIE("memGpuMap");
          has = 1;
          put_back += step == 4;
          for (uint32_t i = 0; step != 2 && i < back.n; i++) { memmove(&was[to + i][1], &was[to + i][0], (PAST - 1) * sizeof(Was)); was[to + i][0] = (Was){t, back.page[i]}; }
        }
        if (step) back.step = (step + 1) % 5;
        const int second = pair.n != 0, first = pair_every && !second && !step && !rnd(pair_every);
        if (first || second) {
          if (first) { pair.n = 1 + rnd(300); pair.at = rnd(ADDRS - pair.n + 1); }
          for (uint32_t i = 0; i < pair.n; i++) list[i] = first ? MEM_NONE : phys + rnd(PAGES);
          if (memGpuMap(M, base + (uint64_t)pair.at * MEM_PAGE, list, pair.n, t) != MEM_OK) DIE("memGpuMap");
          has = 1;
          replaces |= first;
          for (uint32_t i = 0; second && i < pair.n; i++) { memmove(&was[pair.at + i][1], &was[pair.at + i][0], (PAST - 1) * sizeof(Was)); was[pair.at + i][0] = (Was){t, list[i] - phys}; }
          if (second) { pair.n = 0; pairs++; }
        }
        static struct { uint32_t at, n; } hole;   // the stretch that the last long row emptied
        const int row = rows && !step && !first && !second && !rnd(rows);
        if (row) {
          const int fill = hole.n != 0, come = fill || !rnd(3);
          const uint32_t n = fill ? hole.n : 60 + rnd(ADDRS - 60), at = fill ? hole.at : rnd(ADDRS - n + 1);
          for (uint32_t i = at; i < at + n; i += 2) {
            const int taken = in_books(i) != PAGES;
            if (fill && taken) continue;
            list[0] = come ? phys + rnd(PAGES) : MEM_NONE;
            if (memGpuMap(M, base + (uint64_t)i * MEM_PAGE, list, 1, t) != MEM_OK) DIE("memGpuMap");
            has = 1;
            replaces |= taken || !come;
            if (!come) continue;
            memmove(&was[i][1], &was[i][0], (PAST - 1) * sizeof(Was));
            was[i][0] = (Was){t, list[0] - phys};
          }
          hole.at = at;
          hole.n = come ? 0 : n;
          long_rows++;
        }
        for (uint32_t k = 0; k < edits && !step && !row && !first && !second; k++) {
          const uint32_t n = lot ? 60 + rnd(200) : 1 + rnd(only_new ? 6 : 12), at = rnd(ADDRS - n + 1);
          const int come = only_new || (!lot && !rnd(3));
          const uint32_t from = rnd(PAGES - n);
          int taken = 0;
          for (uint32_t i = 0; i < n; i++) {
            list[i] = !come ? MEM_NONE : phys + (rnd(2) ? from + i : rnd(PAGES));
            taken |= in_books(at + i) != PAGES;
          }
          if (only_new && taken) continue;
          if (memGpuMap(M, base + (uint64_t)at * MEM_PAGE, list, n, t) != MEM_OK) DIE("memGpuMap");
          has = 1;
          replaces |= taken || !come;
          for (uint32_t i = 0; come && i < n; i++) {
            memmove(&was[at + i][1], &was[at + i][0], (PAST - 1) * sizeof(Was));
            was[at + i][0] = (Was){t, list[i] - phys};
          }
        }
        const uint64_t before = memCount(M).page_lists_beside;
        idle[t] = done.signaledValue >= ticket;
        if (lone & 1) [Q signalEvent:alone value:++alone_n];
        if (memGpuSubmit(M, (void *)Q, ++ticket, &barrier) != MEM_OK) DIE("memGpuSubmit");
        if (lone & 2) [Q signalEvent:alone value:++alone_n];
        if (lone & 4) [Q waitForEvent:alone value:1];
        if (barrier) pending = ticket;
        const int on_which = first ? NO_JOB : second ? ON_Q : step || back.step || rnd(12) || !empty_on ? (rnd(16) || !third_on ? ON_Q : ON_R) : NO_JOB;
        if (on_which != NO_JOB && pending) {
          const int r = shared && on_which == ON_R;
          memGpuWaitEdits(M, (void *)(r ? R : Q), pending);
          if (!r) pending = 0;
        }
        Shot *s = &shot[ticket % FLY];
        s->ticket = ticket;
        for (uint32_t i = 0; i < ADDRS; i++) { s->want[i] = in_books(i); s->mark[i] = s->want[i] == PAGES ? 0 : mark[s->want[i]]; }
        uint32_t *w = (uint32_t *)WRITE.contents + (uint64_t)(ticket % FLY) * ADDRS;
        for (uint32_t i = 0; i < ADDRS; i++) { w[i] = on_which != NO_JOB && s->want[i] != PAGES && ((step == 3 && i >= back.by && i < back.by + back.n) || (i + ticket) % 64 == 0); written += w[i]; }
        for (uint32_t i = 0; i < ADDRS; i++) { if (w[i]) mark[s->want[i]] = 0x80000000u | (uint32_t)ticket; if (holes_on || s->want[i] != PAGES) w[i] |= 2; }
        if (!back.step && !pair.n && !rnd(8)) {   // a run with pages and one without: they begin with the next ticket
          const uint32_t n = 1 + rnd(6), x = rnd(ADDRS - 6), y = rnd(ADDRS - 6);
          uint32_t i = 0;
          if (x + n <= y || y + n <= x) for (; i < n && s->want[x + i] != PAGES && s->want[y + i] == PAGES; i++) back.page[i] = s->want[x + i];
          if (i == n) { back.at = x; back.by = y; back.n = n; back.step = 1; }
        }
        mode[ticket] = (uint8_t)md;
        kind[ticket] = !has || !barrier ? NO_LIST : memCount(M).page_lists_beside != before ? BESIDE : replaces ? LIVE : FRESH;
        if (on_which == NO_JOB) no_job(); else job(turns[md], on_which);
        if (ticket - checked >= MODE[md].most) catch_up(ticket + 1 - MODE[md].most);
      }
    }
    catch_up(ticket);
    for (int spin = 0; spin < 5000 && where[ticket] != NO_JOB && !(ended[ticket] > 0); spin++) usleep(100);
    const int g = atomic_load(&gpu_errors);
    long astray = 0;
    for (uint32_t p = 0; p < PAGES; p++) {
      const uint32_t *w = memHostBegin(M, cpu + (uint64_t)p * MEM_PAGE, MEM_PAGE, MEM_R, NULL);
      if (!w) DIE("no host read");
      if (w[5] != mark[p] && astray++ < 4) fprintf(stderr, "page %u: the processor reads %#x in its sixth word, job %u wrote it last\n", p, w[5], mark[p] & 0x7fffffffu);
      memHostEnd(M, cpu + (uint64_t)p * MEM_PAGE, MEM_PAGE);
    }
    memLimitReport();
    tell_events();
    const MemCounts c = memCount(M);
    printf("page_queue_gpu: %llu tickets in %.0f s, %llu page lists, %llu of them over the page queue, %llu could not as pages were still to be taken away\n", (unsigned long long)ticket, now() - t0, (unsigned long long)c.page_lists,
           (unsigned long long)c.page_lists_beside, (unsigned long long)c.page_lists_held);
    printf("page_queue_gpu: %ld words read; jobs that saw a wrong page: %ld with the page queue off, %ld on; empty places that showed their last page: %ld, their next one: %ld. %d GPU errors\n", words_read, wrong[0], wrong[1], last_seen, next_seen, g);
    printf("page_queue_gpu: %ld writes through addresses, %ld pieces taken away, written elsewhere and put back in three tickets; pages that don't hold the last write at the end: %ld\n", written, put_back, astray);
    printf("page_queue_gpu: %llu calls, the most in one list %llu; a queue waits for itself after %u; %ld lists were long rows, %ld pairs without a wait between them%s\n", (unsigned long long)c.page_calls, (unsigned long long)c.page_calls_most, g_xn_page_row,
           long_rows, pairs, lone ? "; lone signals around every list" : "");
    // How long the drawing queue stands between two jobs, by what lies between them.
    double *gap = malloc((ticket + 1) * sizeof *gap), longest = 0;
    uint64_t at_longest = 0, third = 0, none = 0;
    for (uint64_t t = warm + 2; t <= ticket; t++) {
      third += where[t] == ON_R;
      none += where[t] == NO_JOB;
      if (where[t] || where[t - 1]) continue;   // only from one job of the drawing queue to its next
      const double x = (began[t] - ended[t - 1]) * 1e6;
      if (x > longest) { longest = x; at_longest = t; }
    }
    printf("page_queue_gpu: %llu jobs on a third queue, %llu tickets without a job\n", (unsigned long long)third, (unsigned long long)none);
    for (int md = 0; md < MODES; md++) {
      printf("  jobs of %.2f ms, up to %u queued:\n", MODE[md].ms, MODE[md].most);
      for (int k = 0; k < KINDS; k++) {
        uint64_t n = 0;
        double sum = 0;
        for (uint64_t t = warm + 2; t <= ticket; t++) if (mode[t] == md && kind[t] == k && !where[t] && !where[t - 1]) { gap[n] = (began[t] - ended[t - 1]) * 1e6; sum += gap[n++]; }
        if (!n) continue;
        qsort(gap, n, sizeof *gap, by_size);
        printf("    %-26s %7llu times, the queue stands %7.1f us in the middle, upper quarter %7.1f, upper hundredth %8.1f, mean %7.1f\n", KIND[k], (unsigned long long)n, gap[n / 2], gap[n * 3 / 4], gap[n * 99 / 100], sum / (double)n);
      }
    }
    printf("  the longest stop of all: %.1f ms, in front of job %llu (%s)\n", longest / 1e3, (unsigned long long)at_longest, KIND[kind[at_longest]]);
    for (uint32_t i = 0; i < ADDRS; i++) list[i] = MEM_NONE;
    if (memGpuMap(M, base, list, ADDRS, ticket + 1) != MEM_OK || memGpuSubmit(M, (void *)Q, ++ticket, &barrier) != MEM_OK) DIE("the last list");
    memGpuWaitEdits(M, (void *)Q, ticket);
    [Q signalEvent:done value:ticket];
    if (![done waitUntilSignaledValue:ticket timeoutMS:20000]) DIE("the GPU did not end");
    memGpuEnded(M, ticket, 0);
    memDestroy(M);
    const int shows = wrong[0] || wrong[1] || astray, stall = longest > 100e3;
    if (neg) { puts(shows && !g ? "caught" : "NOT caught"); return !shows || g; }
    if (!c.page_lists_beside && beside_only) { puts("nothing went over the page queue"); return 1; }
    puts(shows || g || stall ? "FAIL" : "PASS");
    return shows || g || stall;
  }
}
// Every end of the test passes here: over the memory limit its own result does not count.
int main(int argc, char **argv) { return memLimitRc(test_main(argc, argv)); }
