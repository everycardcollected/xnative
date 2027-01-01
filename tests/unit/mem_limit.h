// Ends a GPU test that uses more memory than it ever should, before the machine runs short. macOS ignores ulimit for memory.
// Counted: the larger of the process's footprint and what Metal has allocated for it. A thread looks every 10 ms.
//
// The process never ends here while GPU work it committed is not confirmed done. No time limit replaces the confirmation.
//
// What confirms it: from memLimitStart on, every Metal 4 queue of the process gets a shared event of its own. After each commit the queue
// is told to signal the next number, which it does when everything before that is done, mapping edits included (exec's exit drain and
// mem's edits rely on the same). An edit of tile or buffer mappings only notes that the queue owes a signal: its next commit pays it, or
// the end. Done = every event has reached the last number handed to its queue, no queue owes a signal, and no thread is between a commit
// and its signal. Command buffers of the older kind (FSR 4 makes some) are counted by their completion handlers. A second thread reads
// the events. The last look is taken with a gate shut that every commit and edit has to pass, so nothing can follow it. Only the watching
// thread shuts the gate and ends the process.
//
// Never a signal right behind an edit: with single signals between mapping edits, which nobody waits for, the next job now and then still
// reads an address as it was before (M5 Pro, macOS 27.2). Until December 2026 one stood behind each edit here, and GPU tests failed for it.
//
// 1. Over the limit, or asked to end (SIGTERM, SIGINT), the test ends itself at its next memLimitCheck. These stand where a case begins
//    and where work is handed to the GPU, on a thread that holds no lock there. It starts nothing new and waits until the work is
//    confirmed done, however long that takes: exit 98.
// 2. If it comes to no check within 20 s, grows to 1 GiB above its limit, or aborts while over it, work the test holds back on
//    the GPU is let go (mem_limit_release), and the watching thread suspends all other threads but the reader, so the test can allocate
// and commit nothing more. Confirmed done: exit 98. Otherwise the process stays as it is and says so once a minute.
//    After the suspending the watching thread uses system calls and atomics only: a suspended thread may hold any lock. Reading an event
//    is Metal's code, so only the reader does it, and lets go: if it ever blocked, nothing would be confirmed.
// The exit is _exit: exit would run handlers and destructors beside threads that are still alive.
//
// Not covered: the tests' other exits, which can still end with GPU work open: alarm(60) and test_coh_litmus's on_alarm, _Exit(2) when a
// frame of a GPU test times out, _exit(128) when a setup fails, and an abort within the limit.
//
// Exit code 98 means this and nothing else; no caller may expect it. Every return from main must go through memLimitRc, so that such a
// run is never a pass and never an expected failure (--neg, planted faults, an expected abort).
//
// To see it work without filling the machine (they only make the limit lower, or the end later):
//   XN_TEST_MEM_LIMIT_MB=1       this limit instead of the test's own
//   XN_TEST_MEM_LIMIT_AFTER=n    it counts only once n checks are passed: work may be under way then
//   XN_TEST_MEM_LIMIT_STUCK=1    the checks do nothing: shows way 2, after half a second instead of 20 s
//   XN_TEST_MEM_LIMIT_HOLD=s     nothing counts as confirmed in the first s seconds of the waiting: shows the line of every minute
// If a lowered limit was never reached, the test ends with 128.
#ifndef MEM_LIMIT_H
#define MEM_LIMIT_H
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
enum { MEM_LIMIT_RC = 98, MEM_LIMIT_BROKEN = 128, MEM_LIMIT_QUEUES = 1024, MEM_LIMIT_METHODS = 32, MEM_LIMIT_THREADS = 1024 };

// Lets go of whatever the test holds back, then waits at most `ns` until the test's engine will hand nothing more to the GPU; 1 = so it
// is. It is asked again until then. NULL: at every check the test hands over nothing by itself.
static int (*mem_limit_idle)(uint64_t ns);
// Lets go of committed work that waits on the GPU for a thread of the test. On the reader's thread, more than once. NULL: there is none.
static void (*mem_limit_release)(void);

static id<MTLDevice> mem_limit_dev;
static uint64_t mem_limit_bytes, mem_limit_hard, mem_limit_after, mem_limit_hold;
static int mem_limit_lowered, mem_limit_stuck;
static const char *mem_limit_name;
static _Atomic uint64_t mem_limit_foot, mem_limit_metal, mem_limit_peak;   // the last two numbers, and the most seen of either
static _Atomic uint64_t mem_limit_checks, mem_limit_over_at, mem_limit_waiting_at;   // times in ns, 0 = not
static _Atomic int mem_limit_ending, mem_limit_ready, mem_limit_asked, mem_limit_aborted;   // ready: way 1 has nothing more to hand over
static atomic_flag mem_limit_end_taken = ATOMIC_FLAG_INIT;

static inline uint64_t mem_limit_clock(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// lines, without stdio
typedef struct { size_t n; char s[700]; } MemLimitLine;
static inline void mem_limit_put(MemLimitLine *l, const char *s) { while (*s && l->n < sizeof l->s - 1) l->s[l->n++] = *s++; }
static inline void mem_limit_num(MemLimitLine *l, uint64_t v) {
  char b[21];
  int i = 20;
  b[20] = 0;
  do b[--i] = (char)('0' + v % 10); while (v /= 10);
  mem_limit_put(l, b + i);
}
static inline void mem_limit_send(MemLimitLine *l) {   // one place is always left for the end of the line
  l->s[l->n++] = '\n';
  (void)!write(STDERR_FILENO, l->s, l->n);
}
static inline void mem_limit_say(const char *what) {   // the numbers, and what happens now
  MemLimitLine l;
  l.n = 0;
  mem_limit_put(&l, atomic_load(&mem_limit_asked) ? "MEMORY LIMIT: asked to end by a signal; footprint " : "MEMORY LIMIT: footprint ");
  mem_limit_num(&l, atomic_load(&mem_limit_foot) >> 20);
  mem_limit_put(&l, " MiB, Metal ");
  mem_limit_num(&l, atomic_load(&mem_limit_metal) >> 20);
  mem_limit_put(&l, " MiB, allowed ");
  mem_limit_num(&l, mem_limit_bytes >> 20);
  mem_limit_put(&l, " MiB: ");
  mem_limit_put(&l, what);
  mem_limit_send(&l);
}

// what was handed to the GPU
static pthread_mutex_t mem_limit_mu = PTHREAD_MUTEX_INITIALIZER;   // the arrays below; a number and its signal go out together
static void *mem_limit_queue[MEM_LIMIT_QUEUES], *mem_limit_event[MEM_LIMIT_QUEUES];   // the event is retained for good
static _Atomic uint64_t mem_limit_handed[MEM_LIMIT_QUEUES], mem_limit_landed[MEM_LIMIT_QUEUES];
static _Atomic int mem_limit_owed[MEM_LIMIT_QUEUES];   // mappings were edited since the queue's last signal
static _Atomic int mem_limit_queues;
static _Atomic int mem_limit_handing;   // threads between a commit or edit and its signal
static _Atomic int mem_limit_older;     // command buffers of the older kind that have not ended
static _Atomic int mem_limit_unknown;   // something went out that nothing here follows: it can never be confirmed
static Method mem_limit_methods[MEM_LIMIT_METHODS];
static int mem_limit_nmethods;
static _Atomic int mem_limit_shut;      // the gate
static _Thread_local int mem_limit_in_signal;

static inline void mem_limit_enter(void) {   // counted first, then the gate: the watching thread shuts first and counts then
  for (;; usleep(1000)) {
    atomic_fetch_add(&mem_limit_handing, 1);
    if (!atomic_load(&mem_limit_shut)) return;
    atomic_fetch_sub(&mem_limit_handing, 1);
  }
}

static inline void mem_limit_signal(int i) {   // with the lock. What is owed is cleared first: an edit that comes in between owes again
  atomic_store(&mem_limit_owed[i], 0);
  const uint64_t v = atomic_load(&mem_limit_handed[i]) + 1;
  atomic_store(&mem_limit_handed[i], v);
  mem_limit_in_signal = 1;
  [(__bridge id<MTL4CommandQueue>)mem_limit_queue[i] signalEvent:(__bridge id<MTLEvent>)mem_limit_event[i] value:v];
  mem_limit_in_signal = 0;
}
static inline void mem_limit_pay(void) {   // for the end: calls Metal
  pthread_mutex_lock(&mem_limit_mu);
  const int n = atomic_load(&mem_limit_queues);
  for (int i = 0; i < n; i++) if (atomic_load(&mem_limit_owed[i])) mem_limit_signal(i);
  pthread_mutex_unlock(&mem_limit_mu);
}
static inline void mem_limit_mark(void *queue, int edit) {   // behind a commit or an edit
  if (mem_limit_in_signal) return;
  pthread_mutex_lock(&mem_limit_mu);
  int i = atomic_load(&mem_limit_queues) - 1;   // from the end: an address can belong to a second queue once the first is gone
  while (i >= 0 && mem_limit_queue[i] != queue) i--;
  if (i < 0) atomic_store(&mem_limit_unknown, 1);
  else if (edit) atomic_store(&mem_limit_owed[i], 1);
  else mem_limit_signal(i);
  pthread_mutex_unlock(&mem_limit_mu);
}
static inline Method mem_limit_new_method(Class c, SEL sel, int *known) {   // NULL: not there, or (*known) already followed
  Method m = class_getInstanceMethod(c, sel);
  *known = 0;
  if (!m) return NULL;
  for (int i = 0; i < mem_limit_nmethods; i++) if (mem_limit_methods[i] == m) { *known = 1; return NULL; }
  if (mem_limit_nmethods == MEM_LIMIT_METHODS) return NULL;
  mem_limit_methods[mem_limit_nmethods++] = m;
  return m;
}
// Arguments as plain pointers: ARC must not touch what only passes through. 1: this method of the class is followed.
static inline int mem_limit_follow(Class c, SEL sel, int shape) {
  int known;
  Method m = mem_limit_new_method(c, sel, &known);
  if (!m) return known;
  const IMP was = method_getImplementation(m);
  id with = nil;
  if (shape == 2) with = ^(void *q, const void *a, unsigned long n) {
    mem_limit_enter();
    ((void (*)(void *, SEL, const void *, unsigned long))was)(q, sel, a, n);
    mem_limit_mark(q, 0);
    atomic_fetch_sub(&mem_limit_handing, 1);
  };
  if (shape == 3) with = ^(void *q, const void *a, unsigned long n, void *o) {
    mem_limit_enter();
    ((void (*)(void *, SEL, const void *, unsigned long, void *))was)(q, sel, a, n, o);
    mem_limit_mark(q, 0);
    atomic_fetch_sub(&mem_limit_handing, 1);
  };
  if (shape == 4) with = ^(void *q, void *a, void *b, const void *ops, unsigned long n) {
    mem_limit_enter();
    ((void (*)(void *, SEL, void *, void *, const void *, unsigned long))was)(q, sel, a, b, ops, n);
    mem_limit_mark(q, 1);
    atomic_fetch_sub(&mem_limit_handing, 1);
  };
  method_setImplementation(m, imp_implementationWithBlock(with));
  return 1;
}
static inline int mem_limit_follow_queue_class(Class c) {
  // The two copies of mappings are used nowhere here; they are followed where the class has them.
  (void)mem_limit_follow(c, NSSelectorFromString(@"copyTextureMappingsFromTexture:toTexture:operations:count:"), 4);
  (void)mem_limit_follow(c, NSSelectorFromString(@"copyBufferMappingsFromBuffer:toBuffer:operations:count:"), 4);
  return mem_limit_follow(c, @selector(commit:count:), 2) & mem_limit_follow(c, @selector(commit:count:options:), 3) &
         mem_limit_follow(c, @selector(updateTextureMappings:heap:operations:count:), 4) &
         mem_limit_follow(c, @selector(updateBufferMappings:heap:operations:count:), 4);
}
static inline void mem_limit_new_queue(void *queue) {
  if (!queue) return;
  pthread_mutex_lock(&mem_limit_mu);
  int i = atomic_load(&mem_limit_queues) - 1;
  while (i >= 0 && mem_limit_queue[i] != queue) i--;
  // One way to make a queue may go through the other, and an address can come again. With nothing open there the entry is used on.
  if (i >= 0 && !atomic_load(&mem_limit_owed[i]) && atomic_load(&mem_limit_landed[i]) >= atomic_load(&mem_limit_handed[i])) { pthread_mutex_unlock(&mem_limit_mu); return; }
  i = atomic_load(&mem_limit_queues);
  void *ev = i < MEM_LIMIT_QUEUES ? (void *)CFBridgingRetain([mem_limit_dev newSharedEvent]) : NULL;
  if (!mem_limit_follow_queue_class(object_getClass((__bridge id)queue)) || !ev) atomic_store(&mem_limit_unknown, 1);
  if (ev) {
    mem_limit_queue[i] = queue;
    mem_limit_event[i] = ev;
    atomic_store(&mem_limit_queues, i + 1);
  }
  pthread_mutex_unlock(&mem_limit_mu);
}
// 0: this device or system is not as expected, so nothing could be confirmed.
static inline int mem_limit_follow_all(id<MTLDevice> dev) { @autoreleasepool {
  id<MTL4CommandQueue> q = [dev newMTL4CommandQueue];
  id<MTLCommandQueue> older = [dev newCommandQueue];
  id<MTLCommandBuffer> cb = [older commandBuffer];   // never committed
  if (!q || !cb || !mem_limit_follow_queue_class(object_getClass(q))) return 0;
  int known;
  Method m = mem_limit_new_method(object_getClass(cb), @selector(commit), &known);
  if (!m) return 0;
  const IMP commit = method_getImplementation(m);
  method_setImplementation(m, imp_implementationWithBlock(^(void *b) {
    mem_limit_enter();
    atomic_fetch_add(&mem_limit_older, 1);
    [(__bridge id<MTLCommandBuffer>)b addCompletedHandler:^(id<MTLCommandBuffer> done) { (void)done; atomic_fetch_sub(&mem_limit_older, 1); }];
    ((void (*)(void *, SEL))commit)(b, @selector(commit));
    atomic_fetch_sub(&mem_limit_handing, 1);
  }));
  // Both ways to make a queue. Plain pointers again: the one reference the caller gets passes through as it is.
  m = mem_limit_new_method(object_getClass(dev), @selector(newMTL4CommandQueue), &known);
  if (!m) return 0;
  const IMP make = method_getImplementation(m);
  method_setImplementation(m, imp_implementationWithBlock(^void *(void *d) {
    void *made = ((void *(*)(void *, SEL))make)(d, @selector(newMTL4CommandQueue));
    mem_limit_new_queue(made);
    return made;
  }));
  m = mem_limit_new_method(object_getClass(dev), @selector(newMTL4CommandQueueWithDescriptor:error:), &known);
  if (!m) return 0;
  const IMP make_with = method_getImplementation(m);
  method_setImplementation(m, imp_implementationWithBlock(^void *(void *d, void *desc, void *err) {
    void *made = ((void *(*)(void *, SEL, void *, void *))make_with)(d, @selector(newMTL4CommandQueueWithDescriptor:error:), desc, err);
    mem_limit_new_queue(made);
    return made;
  }));
  return 1;
} }
// Never suspended. It reads all the time, so the call is well worn long before it matters. An event only ever goes up.
static uint64_t (*mem_limit_value)(void *, SEL);
static _Atomic int mem_limit_let_go;   // 1: asked for
static inline void *mem_limit_read(void *ctx) {
  for (;; usleep(10000)) {
    if (atomic_load(&mem_limit_let_go)) @autoreleasepool { if (mem_limit_release) mem_limit_release(); mem_limit_pay(); atomic_store(&mem_limit_let_go, 0); }
    const int n = atomic_load(&mem_limit_queues);
    for (int i = 0; i < n; i++) atomic_store(&mem_limit_landed[i], mem_limit_value(mem_limit_event[i], @selector(signaledValue)));
  }
  return ctx;
}
static inline int mem_limit_confirmed(void) {   // atomics only
  const uint64_t since = atomic_load(&mem_limit_waiting_at);
  if (mem_limit_hold && since && mem_limit_clock() - since < mem_limit_hold) return 0;
  if (atomic_load(&mem_limit_unknown) || atomic_load(&mem_limit_handing) || atomic_load(&mem_limit_older)) return 0;
  const int n = atomic_load(&mem_limit_queues);
  for (int i = 0; i < n; i++) if (atomic_load(&mem_limit_owed[i]) || atomic_load(&mem_limit_landed[i]) < atomic_load(&mem_limit_handed[i])) return 0;
  return 1;
}
static inline int mem_limit_shut_if_done(void) {   // the watching thread only. 1: all done, and the gate stays shut
  if (!mem_limit_confirmed()) return 0;
  atomic_store(&mem_limit_shut, 1);
  if (mem_limit_confirmed()) return 1;
  atomic_store(&mem_limit_shut, 0);
  return 0;
}
static inline void mem_limit_begin_waiting(void) { uint64_t none = 0; atomic_compare_exchange_strong(&mem_limit_waiting_at, &none, mem_limit_clock()); }
static inline void mem_limit_still_open(int stopped) {   // the watching thread: after 10 s, then once a minute
  static uint64_t next;
  const uint64_t since = atomic_load(&mem_limit_waiting_at), now = mem_limit_clock();
  if (!since) return;
  if (!next) next = since + 10000000000ull;
  if (now < next) return;
  next = now + 60000000000ull;
  MemLimitLine l;
  l.n = 0;
  mem_limit_put(&l, "MEMORY LIMIT: pid ");
  mem_limit_num(&l, (uint64_t)getpid());
  mem_limit_put(&l, ", ");
  mem_limit_put(&l, mem_limit_name);
  mem_limit_put(&l, stopped ? ", all threads suspended: GPU work not confirmed done, not ending by itself. Open:" : ": waiting for its GPU work, not ending before that is confirmed done. Open:");
  const int n = atomic_load(&mem_limit_queues);
  int any = 0;
  for (int i = 0; i < n; i++) {
    const uint64_t landed = atomic_load(&mem_limit_landed[i]), handed = atomic_load(&mem_limit_handed[i]);
    if (landed >= handed && !atomic_load(&mem_limit_owed[i])) continue;
    any = 1;
    mem_limit_put(&l, " queue ");
    mem_limit_num(&l, (uint64_t)i);
    mem_limit_put(&l, " at ");
    mem_limit_num(&l, landed);
    mem_limit_put(&l, " of ");
    mem_limit_num(&l, handed);
    mem_limit_put(&l, atomic_load(&mem_limit_owed[i]) ? " and edits without a signal;" : ";");
  }
  if (atomic_load(&mem_limit_older)) any = 1, mem_limit_put(&l, " older command buffers;");
  if (atomic_load(&mem_limit_handing)) any = 1, mem_limit_put(&l, " a thread between a commit and its signal;");
  if (atomic_load(&mem_limit_unknown)) any = 1, mem_limit_put(&l, " work that is not followed;");
  if (!any) mem_limit_put(&l, mem_limit_hold ? " nothing (XN_TEST_MEM_LIMIT_HOLD)" : " nothing on the GPU, the test itself is not idle");
  mem_limit_send(&l);
}

// memory
static inline uint64_t mem_limit_footprint(void) {   // a system call only: also for the signal handler
  task_vm_info_data_t v;
  mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
  return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &n) == KERN_SUCCESS ? v.phys_footprint : 0;
}
static inline int mem_limit_armed(void) { return atomic_load(&mem_limit_checks) >= mem_limit_after; }
static inline void mem_limit_set_over(void) { uint64_t none = 0; atomic_compare_exchange_strong(&mem_limit_over_at, &none, mem_limit_clock()); }
static inline uint64_t mem_limit_look(void) {   // calls Metal: never after the threads are suspended
  uint64_t metal;
  @autoreleasepool { metal = [mem_limit_dev currentAllocatedSize]; }
  const uint64_t foot = mem_limit_footprint(), now = foot > metal ? foot : metal;
  atomic_store(&mem_limit_foot, foot);
  atomic_store(&mem_limit_metal, metal);
  uint64_t most = atomic_load(&mem_limit_peak);
  while (now > most && !atomic_compare_exchange_weak(&mem_limit_peak, &most, now)) {}
  if ((now > mem_limit_bytes && mem_limit_armed()) || atomic_load(&mem_limit_asked)) mem_limit_set_over();
  return now;
}

// way 1, on a thread of the test that holds no lock
static inline void __attribute__((noreturn)) mem_limit_end(void) {
  if (atomic_flag_test_and_set(&mem_limit_end_taken)) for (;;) pause();   // another thread is at it
  alarm(0);   // the test's own time limit would end the process at once
  fflush(stdout);
  mem_limit_say("nothing new is started, waiting for the GPU");
  mem_limit_begin_waiting();
  atomic_store(&mem_limit_ending, 1);
  while (mem_limit_idle && !mem_limit_idle(1000000000ull)) usleep(20000);
  @autoreleasepool { mem_limit_pay(); }
  fflush(stdout);
  atomic_store(&mem_limit_ready, 1);
  for (;;) pause();   // the watching thread ends the process
}

// way 2, on the watching thread
static thread_act_t mem_limit_reader, mem_limit_held[MEM_LIMIT_THREADS];
static int mem_limit_nheld, mem_limit_for_good;
static inline void mem_limit_suspend(void) {
  const thread_act_t me = pthread_mach_thread_np(pthread_self());
  for (int pass = 0; pass < 3; pass++) {   // again for threads that were just being made
    thread_act_array_t all;
    mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &all, &n) != KERN_SUCCESS) continue;
    for (mach_msg_type_number_t i = 0; i < n; i++) {
      int skip = all[i] == me || all[i] == mem_limit_reader;
      for (int k = 0; k < mem_limit_nheld && !skip; k++) skip = mem_limit_held[k] == all[i];
      if (skip || thread_suspend(all[i]) != KERN_SUCCESS) continue;
      if (mem_limit_nheld < MEM_LIMIT_THREADS) mem_limit_held[mem_limit_nheld++] = all[i];
      else mem_limit_for_good = 1;   // it could not be let go again
    }
  }
}
static inline void mem_limit_resume(void) { while (mem_limit_nheld > 0) (void)thread_resume(mem_limit_held[--mem_limit_nheld]); }
static inline void __attribute__((noreturn)) mem_limit_stop_all(void) {
  alarm(0);
  mem_limit_say("the test did not end itself, its threads are being suspended");
  mem_limit_begin_waiting();
  // A thread can be caught between a commit and its signal, or ahead of something the GPU waits for. Then all run on for a
  // millisecond: at most 500 times and 10 times. After that they stay suspended.
  for (int slow = 0, quick = 0;; usleep(1000)) {
    atomic_store(&mem_limit_let_go, 1);   // the reader: what the test holds back, and the signals that are owed
    for (int i = 0; i < 200 && atomic_load(&mem_limit_let_go); i++) usleep(1000);
    mem_limit_suspend();
    const uint64_t t0 = mem_limit_clock();
    for (;; usleep(10000)) {   // from here to mem_limit_resume(): system calls and atomics only
      if (mem_limit_shut_if_done()) {
        mem_limit_say("ended from outside the test, all GPU work is confirmed done. Neither a pass nor an expected failure: exit 98");
        _exit(MEM_LIMIT_RC);
      }
      mem_limit_still_open(1);
      if (mem_limit_for_good) continue;
      if (atomic_load(&mem_limit_handing) && quick < 500) { quick++; break; }
      if (slow < 10 && mem_limit_clock() - t0 > 5000000000ull) { slow++; break; }
    }
    mem_limit_resume();
  }
}
static inline void *mem_limit_watch(void *ctx) {
  for (int quiet = 0;; usleep(10000)) {
    const uint64_t now = mem_limit_look(), over = atomic_load(&mem_limit_over_at), t = mem_limit_clock();
    const int ending = atomic_load(&mem_limit_ending);
    if (over && !quiet) quiet = 1, alarm(0);
    if (atomic_load(&mem_limit_ready) && mem_limit_shut_if_done()) {
      mem_limit_say("ended by the test itself, all GPU work is confirmed done. Neither a pass nor an expected failure: exit 98");
      _exit(MEM_LIMIT_RC);
    }
    if (ending) mem_limit_still_open(0);
    // A test that is ending may take as long as it needs; only growth, or an abort, stops it from outside.
    if (now > mem_limit_hard || atomic_load(&mem_limit_aborted) ||
        (over && !ending && t > over && t - over > (mem_limit_stuck ? 500000000ull : 20000000000ull))) mem_limit_stop_all();
  }
  return ctx;
}

// signals
static inline void mem_limit_ask(int sig) { (void)sig; atomic_store(&mem_limit_asked, 1); }
// An abort that a test expects must not hide the limit. Within the limit, returning lets abort() go on as usual. Over it, the thread stays
// here and the watching thread does the rest as in way 2: nothing could be confirmed from a signal handler.
static inline void mem_limit_abort(int sig) {
  if (!atomic_load(&mem_limit_over_at) && !atomic_load(&mem_limit_asked) && !(mem_limit_armed() && mem_limit_footprint() > mem_limit_bytes)) {
    signal(sig, SIG_DFL);
    return;
  }
  atomic_store(&mem_limit_aborted, 1);
  for (;;) pause();
}

// for the tests
static inline uint64_t mem_limit_env(const char *name, uint64_t most) {   // 0: not set
  const char *v = getenv(name);
  if (!v) return 0;
  char *end = NULL;
  const uint64_t n = strtoull(v, &end, 10);
  if (v[0] < '0' || v[0] > '9' || *end || !n || n > most) { fprintf(stderr, "%s=%s: must be 1 to %llu\n", name, v, (unsigned long long)most); _exit(MEM_LIMIT_BROKEN); }
  return n;
}
// Before the test makes its first queue. Whatever fails here, there is no GPU work yet, and there is no test.
static inline void memLimitStart(id<MTLDevice> dev, uint64_t mib) {
  const uint64_t less = mem_limit_env("XN_TEST_MEM_LIMIT_MB", mib);
  mem_limit_after = mem_limit_env("XN_TEST_MEM_LIMIT_AFTER", 1000000);
  mem_limit_stuck = mem_limit_env("XN_TEST_MEM_LIMIT_STUCK", 1) != 0;
  mem_limit_hold = mem_limit_env("XN_TEST_MEM_LIMIT_HOLD", 600) * 1000000000ull;
  if ((mem_limit_after || mem_limit_stuck || mem_limit_hold) && !less) { fprintf(stderr, "XN_TEST_MEM_LIMIT_AFTER, _STUCK and _HOLD need XN_TEST_MEM_LIMIT_MB\n"); _exit(MEM_LIMIT_BROKEN); }
  mem_limit_dev = dev;
  mem_limit_name = getprogname();
  mem_limit_lowered = less != 0;
  mem_limit_bytes = (less ? less : mib) << 20;
  mem_limit_hard = (mib + 1024) << 20;   // from the test's own limit, so that a lowered one leaves way 1 its time
  id<MTLSharedEvent> e = [dev newSharedEvent];
  Method value = e ? class_getInstanceMethod(object_getClass(e), @selector(signaledValue)) : NULL;
  if (value) mem_limit_value = (uint64_t (*)(void *, SEL))method_getImplementation(value);
  if (!value || !mem_limit_follow_all(dev)) { fprintf(stderr, "GPU work could not be confirmed done here, so no test\n"); _exit(MEM_LIMIT_BROKEN); }
  signal(SIGABRT, mem_limit_abort);
  signal(SIGTERM, mem_limit_ask);
  signal(SIGINT, mem_limit_ask);
  pthread_t reader, watch;
  if (pthread_create(&reader, NULL, mem_limit_read, NULL)) { fprintf(stderr, "no memory limit, so no test\n"); _exit(MEM_LIMIT_BROKEN); }
  mem_limit_reader = pthread_mach_thread_np(reader);
  if (pthread_create(&watch, NULL, mem_limit_watch, NULL)) { fprintf(stderr, "no memory limit, so no test\n"); _exit(MEM_LIMIT_BROKEN); }
}
// Only where the calling thread holds no lock and no host access to guest memory.
static inline void memLimitCheck(void) {
  if (!mem_limit_dev) return;
  if (mem_limit_armed() || atomic_load(&mem_limit_asked)) (void)mem_limit_look();
  atomic_fetch_add(&mem_limit_checks, 1);
  if (atomic_load(&mem_limit_over_at) && !mem_limit_stuck) mem_limit_end();
}
static inline void memLimitReport(void) {
  if (mem_limit_dev) printf("memory: at most %llu MiB of %llu MiB allowed\n", (unsigned long long)(atomic_load(&mem_limit_peak) >> 20), (unsigned long long)(mem_limit_bytes >> 20));
}
// The exit code of the test, `rc` if it stayed within the limit.
static inline int memLimitRc(int rc) {
  if (!mem_limit_dev) return rc;   // it ended before there was a device
  (void)mem_limit_look();
  if (atomic_load(&mem_limit_over_at)) mem_limit_end();
  if (!mem_limit_lowered) return rc;
  fprintf(stderr, "the lowered memory limit was never reached: %llu checks\n", (unsigned long long)atomic_load(&mem_limit_checks));
  return MEM_LIMIT_BROKEN;
}
#endif
