// Wake trace: for a few seconds, who waited, for how long, and which thread ended the wait. tools/trace/wake_report.py walks back from each present:
// what held the present thread, who woke it, what held that thread before, and so on through our exec thread and the GPU, until the frame's whole
// time is named.
// XNATIVE_WAKE_TRACE=<first 3D frame>:<frames>[:<file>]: record that many presents, then write the file
// control script "set WAKE_TRACE <frames>": the same, from now
// Each thread keeps its newest XN_WT_EVENTS records and reports how many it lost.
// Only waits that really blocked are recorded, each with its waker: the signaller stamps the object under the object's own lock, so the edge is
// known, not guessed from times. A release nobody waits for costs a branch and nothing more. Each thread writes only its own ring. This header needs
// no object file: off, g_xn_wt is null.
// Each event carries the CPU time its thread had used by then, so time a thread spent waiting in a way nobody marked, or ready but without a CPU, is
// told from work: the reader calls it "off".
// Our own locks and waits (from XN_WT_MEM_GATE on) are taken inside the memory system, some with its lock held. The recorder never touches title
// memory there: such an event has no title address. Under XN_WT_BRIEF_NS they are only counted.
// Seen only as "off", without a name: the exec thread's own mutex, copy stripes, waits inside Metal and in the kernel. Seen only as "run": spinning,
// in title code and before our locks block.
#ifndef XN_WAKETRACE_H
#define XN_WAKETRACE_H
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { XN_WT_EVENTS = 1 << 18, XN_WT_THREADS = 1024, XN_WT_SITES = 4 };

// What was waited for. tools/trace/wake_report.py has the same list.
typedef enum {
  XN_WT_EVENT = 1, XN_WT_SEM, XN_WT_MUTEX, XN_WT_THREAD, XN_WT_TIMER, XN_WT_FILE,   // obj: the kernel object
  XN_WT_SRW, XN_WT_CS, XN_WT_CV, XN_WT_MTX,                                         // obj: its guest address
  XN_WT_SLEEP,        // obj: milliseconds
  XN_WT_PACER,        // the title in WaitFrameEventX or PresentX, behind a frame in flight
  XN_WT_FENCE,        // the title blocked in SetEventOnCompletion(v, NULL). obj: v
  XN_WT_TICKET,       // a thread waits for a GPU ticket. obj: the ticket
  XN_WT_PSO,          // a thread waits for pipelines. obj: how many
  XN_WT_EXEC_IDLE,    // the exec thread has nothing to do
  XN_WT_EXEC_FULL,    // the exec thread waits for room. obj: the ticket that must end
  // Ours, below any title call: no title addresses, and the waker is stamped but writes no SIGNAL event of its own.
  XN_WT_MEM_GATE,     // a small copy behind a change of the memory tables (mem.m copyEnter, after its spin)
  XN_WT_MEM_LOCK,     // the memory lock itself, or its owner waiting for copies to leave
  XN_WT_MEM_CHANGE,   // a page is busy: behind a map, a move or the GPU (mem.m waitChange)
  XN_WT_TEX_STORE,    // the texture store's lock
  XN_WT_TEX_CHANGE,   // the texture store's window, a page another thread converts, or jobs being handed out
  XN_WT_TEX_PUB,      // a texture upload that is not finished. obj: its ticket, 0 when it had none yet
  XN_WT_PAGE_MAP,     // a pending page map (rt_cpm_wait_*)
  // The title watches a fence: it reads the value in a loop with Sleep(0) or Sleep(1) in between (title+0x4fb0ad0).
  XN_WT_FENCE_POLL,   // obj: the fence's value cell, 0: unknown. site: see WAIT below
  XN_WT_KINDS
} XnWtKind;
#define XN_WT_TITLE_KIND(k) ((k) <= XN_WT_FENCE)   // the caller is title code and holds none of our memory locks
enum { XN_WT_BRIEF_NS = 5000 };

typedef enum { XN_WT_WAIT = 1, XN_WT_SIGNAL, XN_WT_PRESENT, XN_WT_COMMIT, XN_WT_GPU, XN_WT_DUE, XN_WT_FAULT } XnWtType;
enum { XN_WT_F_TIMEOUT = 1, XN_WT_F_EARLY = 2, XN_WT_F_CUT = 4 };
// EARLY: it was already waiting when the recording began. CUT: a fence watch still open when it ended; t1 is the last look

typedef struct { uint64_t ns; uint32_t who; } XnWtWaker;   // who: a thread's number in the file, from 1; 0: none

// CPU time: the thread's own (CLOCK_THREAD_CPUTIME_ID) in units of 256 ns, modulo 2^32. It wraps every 1,099 s of CPU time.
// A thread uses at most 1 s of it per second, so the difference of two events is exact while they are less than 1,099 s
// apart. The reader gives no CPU time for a longer gap.
#define XN_WT_CPU_SHIFT 8

// 64 bytes, in the file as in memory.
// WAIT     t0..t1 blocked. wake_ns, who: the waker. aux: CPU time used between t0 and t1 (spinning), same unit
// FENCE_POLL  a WAIT with site[0] the sleep's return address, site[1] how many sleeps, site[2..3] the value waited for, low half first
// SIGNAL   t0 = t1. obj had waiters. site[0] is the title code that woke them
// PRESENT  t0 = t1. obj: present number, aux: 3D frame
// COMMIT   t0 = t1. obj: ticket, aux: queue
// GPU      t0..t1 on the GPU. obj: ticket, aux: queue, wake_ns: when our completion handler ran
// DUE      t0 = t1. This thread now signals a fence. obj: the ticket it stood behind, 0: a CPU signal. site[0..1] the fence's value cell, site[2..3]
// its new value, low halves first. No cell: nothing was released
// FAULT    t0..t1 served by this thread, for a title thread that was stopped. obj: address, aux: that thread's port
typedef struct {
  uint64_t t0, t1, obj, wake_ns;
  uint32_t who;
  uint8_t type, kind;
  uint16_t flags;
  uint32_t aux, site[XN_WT_SITES];   // title return addresses (offsets into the title), innermost first; 0: none
  uint32_t cpu;                      // CPU time used when the event was written: at t1, for GPU when the handler ran
} XnWtEvent;

typedef struct {
  uint64_t (*begin)(uint32_t kind, uint64_t obj);
  void (*end)(uint64_t t0, uint32_t kind, uint64_t obj, const XnWtWaker *w, uint32_t flags);
  void (*signal)(uint32_t kind, uint64_t obj, XnWtWaker *w);
  void (*mark)(uint32_t type, uint64_t obj, uint32_t aux, uint64_t t0, uint64_t t1);
  void (*release)(uint64_t ticket, const void *cell, uint64_t value);
  void (*watch)(const void *cell);
  bool (*poll)(const uint64_t gpr[16], uint32_t ms);
  void (*polled)(void);
} XnWtOps;

extern __attribute__((weak)) const XnWtOps *_Atomic g_xn_wt;
__attribute__((weak)) const XnWtOps *_Atomic g_xn_wt = NULL;

static inline const XnWtOps *xnWtOps(void) { return atomic_load_explicit(&g_xn_wt, memory_order_acquire); }
static inline bool xnWtOn(void) { return __builtin_expect(atomic_load_explicit(&g_xn_wt, memory_order_relaxed) != NULL, 0); }

// About to block. Never 0, so a caller can tell "blocked" (nonzero) from "did not" (its own 0).
static inline uint64_t xnWtBegin(uint32_t kind, uint64_t obj) {
  const XnWtOps *o = xnWtOps();
  return __builtin_expect(o != NULL, 0) ? o->begin(kind, obj) : 1;
}
// Runs again. t0 0: it never blocked, nothing to record. w may be NULL or stale: a stamp from before t0 is no waker.
static inline void xnWtEnd(uint64_t t0, uint32_t kind, uint64_t obj, const XnWtWaker *w, bool timeout) {
  if (__builtin_expect(t0 == 0, 1)) return;
  const XnWtOps *o = xnWtOps();
  if (__builtin_expect(o != NULL, 0)) o->end(t0, kind, obj, w, timeout ? XN_WT_F_TIMEOUT : 0);
}
// Under the object's lock, by the thread that makes it ready, and only when somebody waits.
static inline void xnWtSignal(uint32_t kind, uint64_t obj, XnWtWaker *w) {
  const XnWtOps *o = xnWtOps();
  if (__builtin_expect(o != NULL, 0)) o->signal(kind, obj, w);
}
static inline void xnWtMark(uint32_t type, uint64_t obj, uint32_t aux, uint64_t t0, uint64_t t1) {
  const XnWtOps *o = xnWtOps();
  if (__builtin_expect(o != NULL, 0)) o->mark(type, obj, aux, t0, t1);
}

// Just before a fence's value cell is set. ticket: the GPU work it stood behind, 0: none.
static inline void xnWtRelease(uint64_t ticket, const void *cell, uint64_t value) {
  const XnWtOps *o = xnWtOps();
  if (__builtin_expect(o != NULL, 0)) o->release(ticket, cell, value);
}
// The title asked for the address of a fence's value (GetCpuAddressX).
static inline void xnWtWatch(const void *cell) {
  const XnWtOps *o = xnWtOps();
  if (__builtin_expect(o != NULL, 0)) o->watch(cell);
}
// Around the title's Sleep(ms), with its registers. true: it is the fence loop, and xnWtPolled follows the sleep. A run of
// them is one FENCE_POLL. It ends with anything else this thread records, with another fence, value or loop, or with
// another Sleep. The loop is known by its registers, so no title memory is read:
//   title+0x4fb0c27 (Sleep 0)  r12 = rbp = title+0x10a330, r13 = 1 << 55, r15 = rsp + 0x28
//   title+0x4fb0d93 (Sleep 1)  r12 = title+0x10a330, rbx = rsp + 0x28; both: r14 = 0, rdi the cell it reads, rsi the value
// The cell counts only when it is the one GetCpuAddressX last gave this thread in this recording. Else it is unknown.
static inline bool xnWtPoll(const uint64_t gpr[16], uint32_t ms) {
  const XnWtOps *o = xnWtOps();
  return __builtin_expect(o != NULL, 0) && o->poll(gpr, ms);
}
static inline void xnWtPolled(void) {
  const XnWtOps *o = xnWtOps();
  if (__builtin_expect(o != NULL, 0)) o->polled();
}

// One blocking call, to the end of the block: XN_WT_SCOPE(kind, obj, waker).
typedef struct { uint64_t t0, obj; XnWtWaker *w; uint32_t kind; } XnWtScope;
static inline XnWtScope xnWtScopeBegin(uint32_t kind, uint64_t obj, XnWtWaker *w) {
  return (XnWtScope){xnWtBegin(kind, obj), obj, w, kind};
}
static inline void xnWtScopeEnd(XnWtScope *s) { xnWtEnd(s->t0, s->kind, s->obj, s->w, false); }
#define XN_WT_SCOPE(kind, obj, w) \
  __attribute__((cleanup(xnWtScopeEnd), unused)) XnWtScope xn_wt_scope_ = xnWtScopeBegin(kind, obj, w)

// The recorder (src/app/xn_waketrace.c)
typedef struct { char name[32]; uint32_t tid, entry; } XnWtThreadInfo;   // tid: the title's thread id; entry: its start
typedef struct {
  void (*sites)(uint32_t *out, uint32_t n);   // up to n of the calling thread's title return addresses, innermost first
  void (*describe)(XnWtThreadInfo *t);        // the calling thread. Both may read title memory
  uint64_t title;                             // where the title is loaded. 0: no fence loops
} XnWtHost;
bool xnWtStart(const XnWtHost *h);                         // false: a recording is running or being written
void xnWtStop(void);                                       // no new events after this; a late one may still land
typedef struct {
  uint64_t events, lost;                      // kept; overwritten because a ring was full
  uint64_t brief;                             // waits of ours under XN_WT_BRIEF_NS, only counted
  uint64_t dropped;                           // events of threads that got no ring
  uint32_t threads, no_ring;
} XnWtTotals;
bool xnWtWrite(const char *path, XnWtTotals *n);           // after xnWtStop. false: could not write
#ifdef __cplusplus
}
#endif
#endif
