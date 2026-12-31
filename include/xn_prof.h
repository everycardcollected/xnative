// Per-frame stall profiler with little overhead, and the process footprint.
#ifndef XNATIVE_XN_PROF_H
#define XNATIVE_XN_PROF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint64_t total_ns;
  uint64_t gpu_wait_ns, gpu_wait_cnt;
  uint64_t readback_ns, readback_cnt;
  uint64_t readback_top_va, readback_top_ns, readback_top_cnt;
  uint32_t readback_top_access;
  uint64_t mapsync_ns, mapsync_cnt;
  uint64_t pso_ns, pso_cnt;
  // tex_conv_ns: time in the submits' sync. tex_conv_jobs: the sum of conv_src_jobs.
  uint64_t tex_conv_ns, tex_conv_cnt, tex_conv_jobs;
  uint64_t conv_src_jobs[6], conv_src_bytes[6];        // guest -> texture conversions queued, by XnConvSrc
  uint64_t present_ns;
  uint64_t gpu_exec_ns, gpu_exec_cnt;
  uint64_t gpu_union_ns, gpu_span_ns;
  uint64_t mem_settle_ns, mem_settle_cnt;
  uint64_t mem_settle_by_tag_ns[8], mem_settle_by_tag_cnt[8];
  uint64_t mem_blocked_ns, mem_blocked_cnt;
  uint64_t mem_edit_cnt, mem_drain_cnt;
  // Precise hw0 waits/skips on narrowed live map edits, and drain/wait/skip counts of visible sparse textures.
  uint64_t mem_precise_hw0_skip, mem_precise_hw0_wait;
  // Conversion bytes encoded, guest->twin (upload) and twin->guest (write-back: flushes, touch readbacks, exports), and their job counts.
  uint64_t conv_up_bytes, conv_back_bytes, conv_up_jobs, conv_back_jobs;
  // The frame's readbacks split by kind (sync = XN_COH_TOUCH_READBACK full drain, eager = WAIT_EAGER wait).
  uint64_t rb_sync_ns, rb_sync_cnt, rb_eager_ns, rb_eager_cnt;
  // The part of pso_ns/pso_cnt compiled on the exec encode thread (xnProfSetExecThread), and the wall time guest threads blocked in the cold-PSO gate
  // (gfxPsoWaitAllDeferred) this frame.
  uint64_t pso_exec_ns, pso_exec_cnt;
  uint64_t pso_gate_ns, pso_gate_cnt;
} XnFrameProf;

uint64_t xnProfNowNs(void);
void xnProfAddGpuWait(uint64_t ns);
void xnProfAddGpuExec(uint64_t ns);
void xnProfAddGpuSpan(double start_s, double end_s);
void xnProfAddMemSettle(uint64_t ns);
void xnProfAddMemSettleTag(uint64_t ns, uint32_t tag);
void xnProfAddMemBlocked(uint64_t ns);
void xnProfAddMemDrain(int drained);
void xnProfAddMemPreciseHw0(int waited);
void xnProfAddReadback(uint64_t ns, uint64_t va, uint32_t access);
// xnProfAddReadback plus a run split by kind (0 = sync fault readback, 1 = WAIT_EAGER wait), printed once as [READBACK_SPLIT] (per frame:
// xnProfNoteFrame's last frame number) by xnProfReadbackSplitReport.
void xnProfAddReadbackKind(uint64_t ns, uint64_t va, uint32_t access, int kind);
void xnProfReadbackSplitReport(const char *why);
// The [READBACK_SPLIT] body (run totals so far) into out; returns its length (0: nothing).
size_t xnProfReadbackSplitLine(char *out, size_t max);
void xnProfAddMapSync(uint64_t ns);
void xnProfAddPsoCompile(uint64_t ns);
// The calling thread's speculative-compile scope. Set (1) around a compile nobody waits for (the idle compute shader prewarm at boot): its time goes
// to the speculative totals, not to the frame's pso_ms; the pipeline cache counts its cold compiles apart (execCacheSpecCompiled) and does not wait
// for it on a flush. Thread-local, nests by value.
void xnProfSetSpecCompile(int on);
int xnProfSpecCompile(void);
// Whether somebody waits by now for what the calling thread compiles: the owner of the job says how to ask (gfx_pso.c
// gfxPsoCompileScope; ask NULL: nobody). Thread-local. ask must be lock-free: the pipeline cache calls it under its lock.
void xnProfSetCompilePromoted(int (*ask)(const void *), const void *ctx);
int xnProfCompilePromoted(void);
void xnProfSpecPsoTotals(uint64_t *ns, uint64_t *cnt);
// Mark the calling thread as exec's encode thread (thread-local). Its non-speculative compiles are also counted in XnFrameProf.pso_exec_* (a subset
// of pso_*): the synchronous compiles that stall an open HW0 ticket.
void xnProfSetExecThread(int on);
// One cold-PSO gate wait of ns (gfxPsoWaitAllDeferred, a waiter that actually blocked). Per frame in XnFrameProf.pso_gate_* (frames.tsv pso_gate_ms);
// pso_ms is compile time, not wait time.
void xnProfAddPsoGate(uint64_t ns);
void xnProfAddTexConv(uint64_t ns);
// Conversions from guest memory into textures, by the way they reach the executor. Both texture memory systems pass there
// (exec.c note_kept_jobs), so the numbers compare. Counted when queued; conv_mib counts what is encoded, write-backs included.
typedef enum { XN_CONV_SUBMIT, XN_CONV_EARLY, XN_CONV_REVIVE, XN_CONV_MAP, XN_CONV_GPU, XN_CONV_OTHER, XN_CONV_N } XnConvSrc;
_Static_assert(XN_CONV_N == 6, "XnFrameProf.conv_src_*");
void xnProfAddConvSrc(XnConvSrc src, uint64_t bytes, uint32_t jobs);
// The jobs one texSync call handed out. texSync (deliver) returns the jobs it had queued before the chunk clamp (the caller loops while that is >
// max), so summing the return value would count every queued job once per chunk call.
static inline uint32_t xnProfTexConvDelivered(uint32_t queued, uint32_t max) { return queued < max ? queued : max; }
void xnProfAddConvBytes(uint64_t up_bytes, uint64_t up_jobs, uint64_t back_bytes, uint64_t back_jobs);
void xnProfAddPresent(uint64_t ns);
void xnProfNoteFrame(uint64_t fno, uint64_t draws);
uint64_t xnProf3dFrame(void);
// What this thread waited for while it had a surface's bytes brought home (xn_tm_game.c, home). Only kept while `on`.
typedef struct {
  int on;
  uint64_t take_ns, end_ns, turn_ns;      // until the executor took the conversion; from then until its ticket ended; for another user of the pages
  uint64_t ticket, ended;                 // the last such ticket, and the newest one that had ended when it was queued
  uint32_t format, width, height, jobs;   // the surface of the last one, and the conversions
  uint64_t va, bytes; int removed;        // that surface's place; removed: the title has given it up
  uint64_t gen, epoch; int poison;        // its write_gen, rb_epoch and rb_poison: a draw raises the epoch, an old copy made the newest one again sets poison
} XnHomeWait;
extern _Thread_local XnHomeWait g_xn_home_wait;
void xnProfSnapshotFrame(XnFrameProf *out);
uint64_t xnProfProcessFootprintBytes(void);
// Split of the process footprint into graphics (IOGPU/Metal ledger) vs host. Read-only task_vm_info + malloc_zone_statistics(NULL) query; `ok` is 0
// if task_info failed, `has_gfx` is 0 when the kernel did not return the graphics ledger fields (older TASK_VM_INFO revision).
typedef struct XnFootprintSplit {
  uint64_t phys_footprint;
  uint64_t gfx;            // ledger_tag_graphics_footprint
  uint64_t gfx_compressed; // ledger_tag_graphics_footprint_compressed
  uint64_t internal;
  uint64_t compressed;
  uint64_t malloc_in_use;  // malloc_zone_statistics(NULL).size_in_use (all zones)
  uint64_t malloc_alloc;   // malloc_zone_statistics(NULL).size_allocated
  int ok;
  int has_gfx;
} XnFootprintSplit;
void xnProfFootprintSplit(XnFootprintSplit *out);

// XNATIVE_FLT_HIST=1 (protection-fault histogram by 3D frame % 3) and XNATIVE_RB_DIAG=1 (which readbacks are slow, why in-stream write-backs were
// refused). Both are read once at load (constructor) into the plain bools below; with the variables unset every hook is one branch on a cached bool.
extern bool g_xn_flt_hist_on;
extern bool g_xn_rb_diag_on;
// Fault-path flags the fault callback collects on its own thread (reset per fault by the callback, set by mem.m /
// tex_store.c only while g_xn_flt_hist_on).
enum {
  XN_FLT_F_TOUCH = 1u,      // mem.m ask(): the coherence touch hook ran
  XN_FLT_F_GRANT = 2u,      // mem.m ask(): a part's rights were granted (grantMask)
  XN_FLT_F_DEFER = 4u,      // mem.m faultAt(): a deferred hide/show was materialized / flushed
  XN_FLT_F_RB_SYNC = 8u,    // tex_store.c touch: XN_COH_TOUCH_READBACK ran GPU convert jobs
  XN_FLT_F_RB_EAGER = 16u,  // tex_store.c touch: XN_COH_TOUCH_WAIT_EAGER waited an eager write-back ticket
  XN_FLT_F_DISARM = 32u,    // tex_store.c touch: XN_COH_TOUCH_INLINE_DISARM (drop + wait the in-stream entry)
};
extern __thread uint32_t g_xn_flt_tls;
// ns this thread's fault spent inside mem's touch hook (tex/coherence: cb_mu, coherence and land locks, readbacks); the rest of a fault's handler
// time is mem (its lock, busy / defer waits). Reset per fault like the flags.
extern __thread uint64_t g_xn_flt_touch_ns;
static inline void xnFltNote(uint32_t flag) {
  if (__builtin_expect(g_xn_flt_hist_on, 0)) g_xn_flt_tls |= flag;
}
// Exclusive outcome of one fault (priority: RB_SYNC > RB_EAGER > DISARM > DEFER > BY_HAND > GRANT > RETRY > OTHER).
enum {
  XN_FLT_O_BY_HAND = 0, XN_FLT_O_GRANT, XN_FLT_O_DEFER, XN_FLT_O_RB_SYNC, XN_FLT_O_RB_EAGER, XN_FLT_O_DISARM,
  XN_FLT_O_RETRY, XN_FLT_O_OTHER, XN_FLT_O_N
};
enum { XN_FLT_V_RETRY = 0, XN_FLT_V_BY_HAND = 1, XN_FLT_V_OTHER = 2 };   // what the callback answered
uint32_t xnFltClassify(uint32_t flags, int verdict);
const char *xnFltOutcomeName(uint32_t outcome);
enum { XN_FLT_ACC_RD = 0, XN_FLT_ACC_WR = 1, XN_FLT_ACC_UNK = 2 };

enum { XN_FLT_BUCKETS = 256, XN_FLT_TOP = 16, XN_FLT_PAGE_SLOTS = 2048, XN_FLT_PAGE_CAP = 1536 };
typedef struct XnFltBucket {
  uint64_t rip, sample_va, count, err, ns, ph[3], touch_ns;
  uint32_t va_hi, width;   // va_hi: va >> 26 (64 MiB bucket)
  uint8_t acc, outcome, used, _pad[5];
} XnFltBucket;
typedef struct XnFltPhase {
  uint64_t faults, ns, max_ns, acc[3], no_hand, by_hand, out[XN_FLT_O_N], u64k, u16k, sat;
} XnFltPhase;
// Fixed-size, no heap. Callers serialize (the global instance takes its own mutex).
typedef struct XnFltHist {
  uint64_t min_frame, f_first, f_last, f_cur, skipped, evictions;
  int have_frame;
  uint32_t ep, n64, n16, nb;
  XnFltPhase ph[3];
  uint32_t ep64[XN_FLT_PAGE_SLOTS], ep16[XN_FLT_PAGE_SLOTS];
  uint64_t key64[XN_FLT_PAGE_SLOTS], key16[XN_FLT_PAGE_SLOTS];
  XnFltBucket b[XN_FLT_BUCKETS];
} XnFltHist;
void xnFltHistInit(XnFltHist *h, uint64_t min_frame);
void xnFltHistAddEx(XnFltHist *h, uint64_t f3d, uint64_t rip, uint64_t va, uint32_t width, uint32_t acc, int no_hand,
                    int by_hand, uint32_t outcome, uint64_t ns, uint64_t touch_ns);   // touch_ns: in the touch hook
// Frames of phase p in [f_first, max(f_last, f_end)] (0 before the first recorded fault).
uint64_t xnFltHistFrames(const XnFltHist *h, uint64_t f_end, unsigned p);
// Sorted top-n bucket indices by count (ties: lower index first); returns how many.
uint32_t xnFltHistTop(const XnFltHist *h, uint32_t *idx, uint32_t n);
// The [FLT_HIST] report (multi-line) into out; returns its length.
size_t xnFltHistFormat(const XnFltHist *h, uint64_t f_end, const char *why, char *out, size_t max);
// The process instance: on only with XNATIVE_FLT_HIST=1, records from 3D frame 100 on.
void xnFltHistRecord(uint64_t f3d, uint64_t rip, uint64_t va, uint32_t width, uint32_t acc, int no_hand, int by_hand,
                     uint32_t outcome, uint64_t ns, uint64_t touch_ns);
void xnFltHistReport(const char *why);   // once; no-op when off
void xnDiagTestSetOn(int flt_hist, int rb_diag);   // tests only
// [AUDIT] flt_top: the process instance's top n buckets on one line (rip, n, avg_us, touch_us); "" when off.
size_t xnFltHistTopBrief(uint32_t n, char *out, size_t max);

// XNATIVE_RB_DIAG: one slow (>= XN_RB_SLOW_NS) fault readback. Storage fields from xn_coh_stor_diag (stor_ok 0: none).
enum { XN_RB_SLOW_LINES = 64 };
#define XN_RB_SLOW_NS 5000000ull
typedef struct XnRbSlowInfo {
  uint64_t frame, ns, va, bytes, write_gen, waited_tk, rb_bytes, rb_epoch;
  uint32_t kind;   // 0 sync (READBACK), 1 shared (a SharedLinear producer wait)
  uint32_t fmt, dim, w, h, mips, slices, access, nitems, njobs, scope_flags;
  uint32_t n_cpu, n_stale, n_gpu, n_both, rep /* 0 PrivateTwin, 1 SharedLinear */;
  int32_t stor_ok;
} XnRbSlowInfo;
size_t xnRbSlowFormat(const XnRbSlowInfo *s, char *out, size_t max);
void xnRbSlowEmit(const XnRbSlowInfo *s);   // stderr, at most XN_RB_SLOW_LINES lines; every call counted
// XNATIVE_STALL_XRAY=1: where CPU threads block or serialise, per present. Every hook is one branch on g_xn_stall_on when off. Times are summed over
// all threads (they can exceed the wall); max is the longest single one. xnStallFrameLine drains the counters into one line.
typedef enum {
  XN_ST_BIG_WAIT = 0,   // tex_store t->big: time to acquire
  XN_ST_HOLD_SYNC,      // t->big held, by who holds it: texSync, a revive (texSyncOneMips), anything else
  XN_ST_HOLD_REVIVE,
  XN_ST_HOLD_OTHER,
  XN_ST_MARKS,          // memMark under t->big (a subset of the holds)
  XN_ST_PUBWAIT,        // execWaitTexPublication / execWaitTexUpload blocked
  XN_ST_UPWALK,         // e->lock queue walks: execBoostMaintUploadForTex
  XN_ST_CPM,            // rt_cpm_wait_*: guest map calls waiting for pending page-mapping copies
  XN_ST_JOBS_ENC,       // exec: t_jobs_live (conversion encode; n = calls)
  XN_ST_JOBS_SCAN,      // exec: dedup and run scans inside it
  XN_ST_SLAB,           // exec: sparse slab heap creation
  XN_ST_FENCE,          // guest thread blocked in an execWaitTicket
  XN_ST_MGATE,          // mem.m copyEnter: a small copy that found the gate shut, from entry until it is in (or refused)
  XN_ST_MHOLD,          // mem.m lock(m)..unlock(m): time held (the copy gate is shut for all of it)
  // What the encoding thread does inside t_ops (ex_ops). DRAW, DISP and RT are parts of Q0 to Q2; DISP and RT are parts of WORKS too.
  XN_ST_EN_DRAW,        // render_draws: the draws of one encoder, binding included, opening the pass not
  XN_ST_EN_WORKS,       // works: everything between drawing passes
  XN_ST_EN_DISP,        // dispatch_now
  XN_ST_EN_RT,          // building and copying ray structures
  XN_ST_EN_Q0, XN_ST_EN_Q1, XN_ST_EN_Q2,   // t_ops by hardware queue
  XN_ST_N
} XnStallKind;
extern bool g_xn_stall_on;
// Counters for the texture memory owner (XNATIVE_STALL_XRAY=1).
// Set once, before the game's threads start.
extern bool g_xn_tm_again;
// NULL = off. The executor calls it for each dispatch, and each draw, that may store to memory, when it encodes it. phys: the physical
// bytes [lo, hi) it may write through buffers it has bound. shader: its key32. Set it before work is queued.
enum { XN_STORE_BLIND = 1 /* not all of its ranges are known */, XN_STORE_DRAW = 2 };
extern void (*g_exec_store_note)(const uint64_t (*phys)[2], uint32_t n, uint32_t flags, uint32_t shader);
// NULL = off. For each view row that a fixed slot of a draw or dispatch names, when it is encoded; may come more than once. gen: the row's;
// levels: a bit for each level of the texture that the view has; work: execDrawArrival. The executor's thread.
extern void (*g_exec_row_note)(uint32_t row, uint32_t gen, uint32_t levels, uint32_t shader, uint32_t stage, uint64_t work);
extern void (*g_exec_convert_note)(const void *jobs, uint32_t n);   // the same for each batch of conversions, GpuConvertJob
void xnStallAdd(XnStallKind k, uint64_t ns);
// Spans of time on one thread, for the rows C, X and M of the pass trace (xn_pass_trace.h). NULL = off; set once, before the game starts,
// with XNATIVE_STALL_XRAY=1 and XNATIVE_PASS_TRACE. t0 and t1: CLOCK_UPTIME_RAW ns.
extern void (*g_xn_span)(const char *what, uint32_t arg, uint64_t t0, uint64_t t1);
static inline uint64_t xnSpanT0(void) { return __builtin_expect(g_xn_span != 0, 0) ? xnProfNowNs() : 0ull; }
static inline void xnSpanEnd(const char *what, uint32_t arg, uint64_t t0) {
  if (__builtin_expect(g_xn_span != 0, 0) && t0) g_xn_span(what, arg, t0, xnProfNowNs());
}
static inline uint64_t xnStallT0(void) { return __builtin_expect(g_xn_stall_on, 0) ? xnProfNowNs() : 0ull; }
static inline void xnStallEnd(XnStallKind k, uint64_t t0) {
  if (__builtin_expect(t0 != 0ull, 0)) xnStallAdd(k, xnProfNowNs() - t0);
}
typedef struct { uint64_t t0; XnStallKind k; } XnStallSpan;
static inline void xnStallLeave(const XnStallSpan *s) { xnStallEnd(s->k, s->t0); }
#define XN_ST_SCOPE(kind) const XnStallSpan xn_st_scope_ __attribute__((cleanup(xnStallLeave), unused)) = {xnStallT0(), (XnStallKind)(kind)}
// The streaming counts on the same line (XNATIVE_STALL_XRAY=1). All amounts are this present's, MiB unless said. "ds=phys/addr/reqs": DirectStorage
// bytes written, by destination. "conv=map/sync/revive": source bytes the coherence core handed to conversion, by trigger. "pend=map/sync/revive":
// the part of those whose whole 16 KiB part a submitted, unfinished DirectStorage request is about to overwrite. "re=a/b/c/d/e/new": physical-page
// bytes by how much was streamed since the same (file, offset, size) was last read: < 256 MiB, < 512, < 1 GiB, < 2, more, never.
enum { XN_CV_MAP = 0, XN_CV_SYNC, XN_CV_REVIVE, XN_CV_N };
void xnFillPend(uint32_t page, uint32_t off, uint32_t len, int delta);   // +1 at submit, -1 once the request has ended
void xnConvPart(int cause, uint32_t page, uint32_t part);
void xnDsNote(int phys, uint64_t key, uint64_t bytes);
// The exec thread's time by exclusive phase ("ex_<name>=ms/entries/max"): XN_EX_SCOPE(phase) until the end of the block.
// Entering a phase pauses the enclosing one. No-op on every other thread and when off.
// With xnExFrames (XNATIVE_MEMGATE=3, [EX_F]) also per 3D frame, without the thread's CPU time, which costs a system call at each switch.
typedef enum { XN_EX_PICK = 0, XN_EX_IDLE, XN_EX_RUN, XN_EX_OPS, XN_EX_MAPS, XN_EX_JOBS, XN_EX_BEGIN, XN_EX_COMMIT, XN_EX_GROUP, XN_EX_N } XnExPhase;
// GROUP by its parts, [GROUP_F], with xnExFrames only: waiting for Exec.lock, choosing and taking the next upload, making textures, the question what
// it must wait for, joining it, the bookkeeping behind the call. XN_EX_GROUP itself keeps the rest.
enum { XN_EX_G_LOCK = XN_EX_N, XN_EX_G_PICK, XN_EX_G_MAKE, XN_EX_G_ASK, XN_EX_G_JOIN, XN_EX_G_AFTER, XN_EX_ALL, XN_EX_PARTS = XN_EX_ALL - XN_EX_N + 1 };
enum { XN_EX_FRAMES = 65536 };
extern bool g_xn_ex_on;         // one of the two is on
void xnExFrames(bool on);       // before the exec thread starts
int xnExFrame(uint32_t f3d, uint64_t ns[XN_EX_N]);   // 0: nothing counted in it
int xnExFrameGroup(uint32_t f3d, uint64_t ns[XN_EX_PARTS]);   // the rest first
int xnExPart(int part);         // inside GROUP: to this part of it; returns the one it replaces, for xnExLeave (-1: not inside, or off)
void xnExThread(void);          // this thread is the exec thread (phase PICK)
int xnExSwitch(int phase);      // returns the phase it replaces (-1: not the exec thread / off)
static inline int xnExEnter(XnExPhase p) { return __builtin_expect(g_xn_ex_on, 0) ? xnExSwitch((int)p) : -1; }
static inline void xnExLeave(const int *was) { if (__builtin_expect(*was >= 0, 0)) (void)xnExSwitch(*was); }
#define XN_EX_SCOPE(p) const int xn_ex_was_ __attribute__((cleanup(xnExLeave), unused)) = xnExEnter(p)
// "name=ms/count/max_ms ..." for every nonzero kind, and resets them. Returns the length (0: off or all zero).
size_t xnStallFrameLine(char *out, size_t max);
size_t xnRbDiagFormat(const char *why, char *out, size_t max);   // [RB_DIAG] slow totals, one line
void xnRbDiagReport(const char *why);   // once; no-op when off

#ifdef __cplusplus
}
#endif
#endif
