// Does the engine give the memory of its tickets' commands back, and never while the GPU may still read it?
// Queue 0 is held by an event, so which tickets have ended does not depend on the GPU's speed. command_mutant.py plants the faults.
// large asks the same of tickets of several MiB, by the size of the process and by weak references: tickets that end with a copy, whose
// encoders are all opened with an autorelease pool around them, and tickets that end with a clear, which the engine encodes only when it closes
// the ticket. If only the second kind stays, the engine holds it; if both stay, Metal does.
// Opens the Metal device: only under xn_lock.py gpu. About 6 s, less than 300 MiB; with the word `large` only large, up to 45 s, 700 MiB;
// with `off` only whether the switch XN_TEXMEM_GIVE_BACK takes the limit away.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mem.h"
#include "exec.h"
#include "exec_dev.h"
#include "xn_texmem_parts.h"

static uint32_t parts = XN_TEXMEM_PARTS;
uint32_t xnTexmemParts(void) { return parts; }   // instead of the weak one in exec.c
enum { BURST = 24, TICKS = 40, SETUP = 9 };
static Exec *ex; static uint64_t va, sent[2]; static int fails;
static id engine; static id<MTL4CommandQueue> queue; static id<MTLSharedEvent> held;
#define CHECK(ok, ...) do { if (!(ok)) { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)
static _Noreturn void stop(const char *what) { printf("STOP: %s\n", what); if (held) held.signaledValue = UINT64_MAX; if (ex) execDrain(ex); _exit(fails ? 1 : SETUP); }
static void on_fault(void *c, const char *name, const char *detail) { (void)c; printf("engine fault: %s: %s\n", name ? name : "?", detail ? detail : ""); _exit(SETUP); }
// Says where a crash was, without a debugger.
static void on_crash(int sig, siginfo_t *s, void *c) {
  (void)c; char name[64] = "", line[200]; void *at[48];
  pthread_getname_np(pthread_self(), name, sizeof name);
  const int n = snprintf(line, sizeof line, "CRASH: signal %d, address %p, thread \"%s\"%s, %llu tickets sent\n", sig, s->si_addr, name, pthread_main_np() ? " (main)" : "", sent[0] + sent[1]);
  (void)!write(2, line, (size_t)n); backtrace_symbols_fd(at, backtrace(at, 48), 2); _exit(128 + sig);
}
static void *field(id o, const char *name) {
  Ivar i = class_getInstanceVariable(object_getClass(o), name);
  if (!i) stop(name);
  return (char *)(__bridge void *)o + ivar_getOffset(i);
}
static id object_in(id o, const char *name) { return object_getIvar(o, class_getInstanceVariable(object_getClass(o), name)); }
static ExecBreakdown now(void) { ExecBreakdown b = {0}; execMemStats(ex, &b); return b; }
// One ticket on this queue of the engine, given to Metal when this returns. Not ExecBreakdown.committed_ticket: that one counts when a ticket
// begins. The engine still looks at the stream behind the hand-over, so the stream lives until the engine says that it is done with it.
typedef struct { ExecStream s; ExecOp op; ExecLabel l; } One;
static void free_one(ExecStream *s, void *ctx) { (void)ctx; free(s); }
static void ticket_on(uint32_t q) {
  const uint64_t was = execCommitted(ex);
  One *o = calloc(1, sizeof *o);
  if (!o) stop("no memory");
  o->op = (ExecOp){EXEC_OP_LABEL, 0};
  o->l = (ExecLabel){.va = va + 64 * q, .value = ++sent[q], .bytes = 8, .clock = 0};
  o->s = (ExecStream){.version = EXEC_VERSION, .nops = 1, .ops = &o->op, .nlabels = 1, .labels = &o->l, .done = free_one};
  if (!execSubmit(ex, q, &o->s)) stop("no submit");
  for (int i = 0; execCommitted(ex) == was; i++) { if (i > 20000) stop("the ticket was not committed"); usleep(50); }
}
static void ticket(void) { ticket_on(0); }
// `stack`: a fault in the test, on purpose. The stream lies on the stack and is overwritten as soon as execCommitted has gone up,
// while the engine still has to read its `done`. Must end with a crash of the thread "exec" at the address WRITTEN_OVER.
static _Noreturn void stream_on_the_stack(void) {
  enum { WRITTEN_OVER = 0x5a5a5a58 };   // aligned like code, and below 4 GiB, where nothing is ever mapped
  for (int k = 0; k < 2000; k++) {
    const uint64_t was = execCommitted(ex);
    ExecOp op = {EXEC_OP_LABEL, 0}; ExecLabel l = {.va = va, .value = ++sent[0], .bytes = 8, .clock = 0};
    union { ExecStream s; uint64_t word[sizeof(ExecStream) / 8]; } u = {.s = {.version = EXEC_VERSION, .nops = 1, .ops = &op, .nlabels = 1, .labels = &l}};
    if (!execSubmit(ex, 0, &u.s)) stop("no submit");
    while (execCommitted(ex) == was) {}
    for (size_t i = 0; i < sizeof u.word / 8; i++) ((volatile uint64_t *)u.word)[i] = WRITTEN_OVER;
    execDrain(ex);
  }
  stop("2000 streams were overwritten and the engine read none of them afterwards");
}
static void hold(uint64_t n) { [queue waitForEvent:held value:n]; }
static void until_ended(uint64_t t) {
  for (int i = 0; now().ended_ticket < t; i++) {
    if (i > 40000) {
      id q0 = ((__unsafe_unretained id *)field(engine, "hw"))[0]; id<MTLSharedEvent> e = object_in(q0, "event");
      printf("waited for ticket %llu: ended %llu, committed %llu, queue 0 signalled %llu of %llu, our event is at %llu, in flight %llu\n", t, now().ended_ticket, execCommitted(ex), [(id)e respondsToSelector:@selector(signaledValue)] ? e.signaledValue : 0,
             *(uint64_t *)field(q0, "signaled_ev"), held.signaledValue, now().commands.flight);
      stop("a ticket did not end");
    }
    usleep(50);
  }
  usleep(2000);
}
static NSArray *idle(void) {
  NSArray *a = nil;
  pthread_mutex_t *m = field(engine, "pool_lock");
  pthread_mutex_lock(m); a = [object_in(engine, "idle") copy]; pthread_mutex_unlock(m);
  return a;
}

// large tickets
enum { PAIRS = 100, LARGE = 12, ROUNDS = 3, SIDE = 16 };
typedef struct { ExecStream s; ExecOp op[2 * PAIRS + 1]; ExecClear clear[PAIRS + 1]; ExecCopy copy[PAIRS]; } Large;
static ExecHandle tex;
// PAIRS clears, each a render pass because the copy behind it needs what it wrote; with `clear_last` one more that nothing in the ticket needs.
static void large_ticket(int clear_last) {
  const uint64_t was = execCommitted(ex);
  Large *o = calloc(1, sizeof *o);
  if (!o) stop("no memory");
  uint32_t n = 0;
  for (uint32_t i = 0; i < PAIRS; i++) {
    o->clear[i] = (ExecClear){.texture = tex, .words = {i + 1}};
    o->copy[i] = (ExecCopy){.kind = EXEC_COPY_TEXTURE, .from_texture = tex, .to_texture = tex, .to_slice = 1, .size = {SIDE, SIDE, 1}};
    o->op[n++] = (ExecOp){EXEC_OP_CLEAR, i};
    o->op[n++] = (ExecOp){EXEC_OP_COPY, i};
  }
  if (clear_last) { o->clear[PAIRS] = (ExecClear){.texture = tex, .words = {7}}; o->op[n++] = (ExecOp){EXEC_OP_CLEAR, PAIRS}; }
  o->s = (ExecStream){.version = EXEC_VERSION, .nops = n, .ops = o->op, .nclears = PAIRS + (clear_last != 0), .clears = o->clear, .ncopies = PAIRS, .copies = o->copy, .done = free_one};
  if (!execSubmit(ex, 0, &o->s)) stop("no submit");
  for (int i = 0; execCommitted(ex) == was; i++) { if (i > 20000) stop("the large ticket was not committed"); usleep(50); }
}
typedef struct { double foot, rss; } Process;
static Process size_now(void) {
  task_vm_info_data_t v; mach_msg_type_number_t c = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &c) != KERN_SUCCESS) stop("no size of the process");
  return (Process){(double)v.phys_footprint / 1048576, (double)v.resident_size / 1048576};
}
// Of the seen ones, those that live and that no frame has any more. All frames are idle.
static NSUInteger left_over(NSHashTable *seen, const char *what) {
  NSUInteger n = 0;
  @autoreleasepool {
    NSMutableSet *in_frames = [NSMutableSet new];
    for (id f in idle()) { id o = object_in(f, what); if (o) [in_frames addObject:[NSValue valueWithNonretainedObject:o]]; }
    for (id o in seen.allObjects) n += ![in_frames containsObject:[NSValue valueWithNonretainedObject:o]];
  }
  return n;
}
static void see(NSHashTable *seen, const char *what) { @autoreleasepool { for (id f in idle()) { id o = object_in(f, what); if (o) [seen addObject:o]; } } }
static void small_ones(int n) { for (int i = 0; i < n; i++) { usleep(26000); ticket_on(i & 1); until_ended(execCommitted(ex)); } }   // each can give one back; both queues
static void large(uint64_t *limit, uint64_t *step, int clear_last) {
  const char *name = clear_last ? "a clear last" : "a copy last";
  const uint64_t normal = *limit;
  NSHashTable *allocators = [NSHashTable weakObjectsHashTable], *buffers = [NSHashTable weakObjectsHashTable];
  ExecBreakdown b0 = {0}; Process s0 = {0};
  for (int r = 0; r <= ROUNDS; r++) {   // the first round only warms up: what it leaves is made once
    *limit = normal;
    hold(++*step); for (int i = 0; i < LARGE; i++) large_ticket(clear_last);
    held.signaledValue = *step; until_ended(execCommitted(ex));
    if (r) { see(allocators, "allocator"); see(buffers, "commands"); }
    *limit = 0;
    usleep(1100000);
    small_ones((int)now().frames + 4);
    if (!r) { usleep(5000000); b0 = now(); s0 = size_now(); }
  }
  // Metal may take some seconds to give pages back. Tickets go on meanwhile, as in a game.
  ExecBreakdown b; Process s; double given, foot, rss; NSUInteger la, lb;
  for (int i = 0;; i++) {
    b = now(); s = size_now(); la = left_over(allocators, "allocator"); lb = left_over(buffers, "commands");
    given = (double)(b.commands.given_back_bytes - b0.commands.given_back_bytes) / 1048576;
    const double held_more = ((double)b.frame_command_bytes - (double)b0.frame_command_bytes) / 1048576;
    foot = s.foot - s0.foot - held_more; rss = s.rss - s0.rss - held_more;
    if (i == 6 || (la <= 1 && lb <= 1 && foot < given / 4 && rss < given / 4)) break;
    small_ones(30);
  }
  *limit = normal;
  printf("large, %s: %llu given back, %.1f MiB; the process grew by %.1f MiB (rss %.1f); alive outside the frames: %lu allocators, %lu command buffers\n",
         name, b.commands.given_back - b0.commands.given_back, given, foot, rss, (unsigned long)la, (unsigned long)lb);
  CHECK(given > 100, "%s: only %.1f MiB given back: this shows nothing", name, given);
  CHECK(la <= 1 && lb <= 1, "%s: %lu allocators and %lu command buffers live on", name, (unsigned long)la, (unsigned long)lb);
  CHECK(foot < given / 4 && rss < given / 4, "%s: the process keeps %.1f MiB (rss %.1f) of %.1f given back", name, foot, rss, given);
}

int main(int argc, char **argv) { @autoreleasepool {
  alarm(58); setvbuf(stdout, NULL, _IOLBF, 0);
  static char stack[65536]; sigaltstack(&(stack_t){.ss_sp = stack, .ss_size = sizeof stack}, NULL);
  struct sigaction sa = {.sa_sigaction = on_crash, .sa_flags = SA_SIGINFO | SA_ONSTACK}; sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
  const int off = argc > 1 && !strcmp(argv[1], "off");
  if (off) parts &= ~(uint32_t)XN_TEXMEM_GIVE_BACK;
  id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); MemErr me = MEM_OK; ExecErr ee = EXEC_OK;
  Mem *mem = memCreate((__bridge void *)dev, &me);
  uint32_t page = 0;
  if (!mem || memReserve(mem, 0, MEM_PAGE, MEM_PAGE, MEM_LO, MEM_HI, &va) != MEM_OK || memPages(mem, 1, 1, &page) != MEM_OK || memMap(mem, va, &page, 1, MEM_R | MEM_W) != MEM_OK) stop("no memory");
  if (!(ex = execCreate((__bridge void *)dev, mem, &(ExecConfig){.queues = 8, .view_rows = 256, .sampler_rows = 256, .fault = on_fault}, &ee))) stop("no engine");
  if (!execMapSync(ex, &(ExecMap){.va = va, .pages = 1}, 1, &page, 1)) stop("no page");
  if (argc > 1 && !strcmp(argv[1], "stack")) stream_on_the_stack();
  execSetQueueType(ex, 1, EXEC_QUEUE_COMPUTE);
  engine = (__bridge id)execDevOf(ex); held = [dev newSharedEvent];
  id hw0 = ((__unsafe_unretained id *)field(engine, "hw"))[0], hw1 = ((__unsafe_unretained id *)field(engine, "hw"))[1];
  if (!hw0 || !hw1) stop("the engine has no second queue; is XNATIVE_ASYNC_COMPUTE=0?");
  queue = object_in(hw0, "queue");
  uint64_t *limit = field(engine, "commandLimit"), normal = *limit, step = 0;

  CHECK(normal == (off ? UINT64_MAX : 512ull << 20), "the limit is %llu", normal);
  if (off) {
    execDrain(ex); execDestroy(ex);
    printf("test_command_memory off: %d failed\n", fails);
    return fails ? 1 : 0;
  }
  if (argc > 1 && !strcmp(argv[1], "large")) {
    if (!(tex = execTexture(ex, &(ExecTextureDesc){.format = MTLPixelFormatRGBA8Unorm, .type = MTLTextureType2DArray, .usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, .width = SIDE, .height = SIDE, .depth = 1, .levels = 1, .slices = 2, .samples = 1}))) stop("no texture");
    large(limit, &step, 0);
    large(limit, &step, 1);
    execReleaseAfterQueued(ex, tex);
    execDrain(ex); execDestroy(ex);
    printf("test_command_memory large: %d failed\n", fails);
    return fails ? 1 : 0;
  }

  // BURST frames, all in flight at once.
  hold(++step); for (int i = 0; i < BURST; i++) ticket();
  ExecBreakdown b = now(); CHECK(b.commands.flight >= BURST, "only %llu tickets in flight", b.commands.flight);
  held.signaledValue = step; until_ended(execCommitted(ex));
  b = now(); printf("burst: %llu frames, %.1f MiB, limit %.0f MiB\n", b.frames, (double)b.frame_command_bytes / 1048576, (double)normal / 1048576);
  // Below the limit, or idle for less than a second: nothing goes.
  usleep(1100000); ticket(); until_ended(execCommitted(ex));
  CHECK(!now().commands.given_back, "given back below the limit");
  hold(++step); for (uint64_t i = 0; i < b.frames; i++) ticket();   // every frame there is
  CHECK(now().commands.flight == b.frames && now().frames == b.frames, "%llu of %llu frames in use", now().commands.flight, b.frames);
  held.signaledValue = step; until_ended(execCommitted(ex));
  *limit = 0;
  for (int i = 0; i < 10; i++) { usleep(30000); ticket(); until_ended(execCommitted(ex)); }
  CHECK(!now().commands.given_back, "%llu given back although all were in use less than a second ago", now().commands.given_back);
  *limit = normal;

  // Queue 0 stands with BEHIND tickets, and tickets on the compute queue end one after the other. Not all on queue 0: Metal does not
  // always report a ticket's end while the queue stands right behind it. We hold the frames' allocators here too, so that a fault
  // shows in the frame's field and no GPU reads freed memory.
  usleep(1100000);
  NSArray *all = idle(); NSMutableArray *kept = [NSMutableArray new];
  @autoreleasepool { for (id f in all) { [kept addObject:object_in(f, "allocator") ?: NSNull.null]; [kept addObject:object_in(f, "commands") ?: NSNull.null]; } }
  enum { FIRST = 6, BEHIND = 8 };
  const uint64_t before_them = execCommitted(ex);
  hold(++step); for (int i = 0; i < BEHIND; i++) ticket();
  const uint64_t last_behind = execCommitted(ex);
  *limit = 0;
  uint32_t in_flight = 0, robbed = 0;
  for (int k = 0; k < FIRST; k++) {
    ticket_on(1);
    if (*(uint64_t *)field(hw1, "signaled_ev") != execCommitted(ex)) { usleep(5000); if (*(uint64_t *)field(hw1, "signaled_ev") != execCommitted(ex)) stop("the ticket did not go to the compute queue"); }
    for (int i = 0; now().commands.flight > BEHIND; i++) { if (i > 40000) stop("a ticket on the compute queue did not end"); usleep(50); }
    usleep(30000);
    CHECK(now().ended_ticket == before_them && now().commands.flight == BEHIND, "queue 0 did not stand: ended %llu, in flight %llu", now().ended_ticket, now().commands.flight);
    for (NSUInteger i = 0; i < all.count; i++) @autoreleasepool {
      const uint64_t t = *(uint64_t *)field(all[i], "ticket");
      if (t <= before_them || t > last_behind) continue;
      in_flight++; robbed += object_in(all[i], "allocator") != kept[2 * i] || object_in(all[i], "commands") != kept[2 * i + 1];
    }
  }
  b = now(); printf("in flight: looked at %u times, %llu given back meanwhile\n", in_flight, b.commands.given_back);
  CHECK(in_flight == BEHIND * FIRST, "%u looks at frames in flight", in_flight);
  CHECK(b.commands.given_back >= FIRST - 1, "only %llu given back beside the ones in flight", b.commands.given_back);
  CHECK(!robbed, "%u looks found a frame in flight without its command memory", robbed);
  held.signaledValue = step; until_ended(execCommitted(ex));
  kept = nil;

  // Idle for a second: one goes with each ticket's end, and it is really gone.
  NSHashTable *seen = [NSHashTable weakObjectsHashTable];
  @autoreleasepool { for (id f in all) { id a = object_in(f, "allocator"); if (a) [seen addObject:a]; } }
  const uint64_t gave = now().commands.given_back; NSUInteger before = 0, after = 0;
  @autoreleasepool { before = seen.allObjects.count; }
  usleep(1100000);
  for (int i = 0; i < TICKS; i++) { usleep(26000); ticket(); until_ended(execCommitted(ex)); }
  usleep(100000);
  @autoreleasepool { after = seen.allObjects.count; }
  b = now(); printf("idle: %llu given back, %lu of %lu allocators still there, %.1f MiB left\n", b.commands.given_back - gave, (unsigned long)after, (unsigned long)before, (double)b.frame_command_bytes / 1048576);
  CHECK(b.commands.given_back - gave <= TICKS, "more than one a ticket");
  CHECK(before >= BURST / 2 && after <= 2, "%lu of %lu allocators are still there", (unsigned long)after, (unsigned long)before);

  // The frames work again.
  *limit = normal;
  hold(++step); for (int i = 0; i < BURST; i++) ticket();
  held.signaledValue = step; until_ended(execCommitted(ex));
  b = now(); CHECK(b.commands.made_again >= BURST / 2, "only %llu made again", b.commands.made_again);
  uint64_t label = 0; CHECK(memHostRead(mem, va, &label, 8, NULL) && label == sent[0], "the last ticket wrote %llu, not %llu", label, sent[0]);
  CHECK(b.commands.first == b.frames + b.commands.made_again, "%llu first tickets, %llu frames, %llu made again", b.commands.first, b.frames, b.commands.made_again);
  execDrain(ex); execDestroy(ex);
  printf("test_command_memory: %d failed\n", fails);
  return fails ? 1 : 0;
} }
