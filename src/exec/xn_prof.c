// xn_prof.c: lock-free per-frame stall profiler and the Mach phys_footprint query.
#include "xn_prof.h"
#include "xn_tm_cost.h"
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { RB_SLOTS = 8 };

typedef struct {
  uint64_t va;
  uint64_t ns;
  uint64_t cnt;
  uint32_t access;
} RbSlot;

static _Atomic uint64_t g_last_present_ns = 0;
static _Atomic uint64_t g_gpu_wait_ns = 0, g_gpu_wait_cnt = 0;
static _Atomic uint64_t g_readback_ns = 0, g_readback_cnt = 0;
static _Atomic uint64_t g_mapsync_ns = 0, g_mapsync_cnt = 0;
static _Atomic uint64_t g_pso_ns = 0, g_pso_cnt = 0;
static _Atomic uint64_t g_tex_conv_ns = 0, g_tex_conv_cnt = 0;
static _Atomic uint64_t g_conv_src_n[XN_CONV_N], g_conv_src_b[XN_CONV_N];
static _Atomic uint64_t g_conv_up_b = 0, g_conv_back_b = 0, g_conv_up_n = 0, g_conv_back_n = 0;
static _Atomic uint64_t g_present_ns = 0;
static _Atomic uint64_t g_gpu_exec_ns = 0, g_gpu_exec_cnt = 0;
static _Atomic uint64_t g_mem_settle_ns = 0, g_mem_settle_cnt = 0;
static _Atomic uint64_t g_mem_settle_tag_ns[8];
static _Atomic uint64_t g_mem_settle_tag_cnt[8];
static _Atomic uint64_t g_mem_blocked_ns = 0, g_mem_blocked_cnt = 0;
static _Atomic uint64_t g_mem_edit_cnt = 0, g_mem_drain_cnt = 0;
static _Atomic uint64_t g_mem_precise_hw0_skip = 0, g_mem_precise_hw0_wait = 0;
static _Atomic uint64_t g_frame_no = 0, g_3d_frame = 0;

enum { GPU_SPAN_MAX = 512 };
typedef struct { double s, e; } GpuSpan;
static pthread_mutex_t g_span_lock = PTHREAD_MUTEX_INITIALIZER;
static GpuSpan g_spans[GPU_SPAN_MAX];
static uint32_t g_nspans = 0;

static pthread_mutex_t g_rb_lock = PTHREAD_MUTEX_INITIALIZER;
static RbSlot g_rb_slots[RB_SLOTS];

// XNATIVE_STALL_XRAY (xn_prof.h XnStallKind). Read once at load.
bool g_xn_stall_on;
void (*g_xn_span)(const char *what, uint32_t arg, uint64_t t0, uint64_t t1);
bool g_xn_ex_on;
static bool g_ex_frames;
static _Atomic uint32_t g_ex_f[XN_EX_FRAMES][XN_EX_ALL];   // ns; only the exec thread writes
bool g_xn_tm_again;
void (*g_exec_store_note)(const uint64_t (*phys)[2], uint32_t n, uint32_t flags, uint32_t shader);
void (*g_exec_convert_note)(const void *jobs, uint32_t n);
void (*g_exec_row_note)(uint32_t row, uint32_t gen, uint32_t levels, uint32_t shader, uint32_t stage, uint64_t work);
const XnTmCost *_Atomic g_xn_tm_cost;
enum { ST_EXCPU = XN_ST_N + XN_EX_N, ST_ALL };   // ST_EXCPU: the exec thread's own CPU time
static _Atomic uint64_t g_st_ns[ST_ALL], g_st_n[ST_ALL], g_st_max[ST_ALL];
static __thread int t_ex_phase = -1;
static __thread uint64_t t_ex_t0, t_ex_cpu0;
__attribute__((constructor)) static void xn_stall_init(void) {
  const char *s = getenv("XNATIVE_STALL_XRAY");
  g_xn_stall_on = s && *s && atoi(s) != 0;
  if (g_xn_stall_on) g_xn_ex_on = true;
}
static void stall_add(unsigned k, uint64_t ns) {
  atomic_fetch_add_explicit(&g_st_ns[k], ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_st_n[k], 1, memory_order_relaxed);
  uint64_t m = atomic_load_explicit(&g_st_max[k], memory_order_relaxed);
  while (ns > m && !atomic_compare_exchange_weak_explicit(&g_st_max[k], &m, ns, memory_order_relaxed, memory_order_relaxed)) {}
}
static const char *const g_st_name[ST_ALL] = {"big_wait", "hold_sync", "hold_revive", "hold_other", "marks",
                                            "pubwait", "upwalk", "cpm", "jobs_enc", "jobs_scan", "slab", "tkwait", "mgate", "mhold", "en_draw", "en_works", "en_disp", "en_rt", "en_q0", "en_q1", "en_q2", "ex_pick", "ex_idle", "ex_run", "ex_ops", "ex_maps",
                                            "ex_jobs", "ex_begin", "ex_commit", "ex_group", "ex_cpu"};
void xnStallAdd(XnStallKind k, uint64_t ns) {
  if ((unsigned)k >= XN_ST_N) return;
  stall_add((unsigned)k, ns);
  if (g_xn_span) { const uint64_t t = xnProfNowNs(); g_xn_span(g_st_name[k], 0, t - ns, t); }
}
void xnExFrames(bool on) { g_ex_frames = on; g_xn_ex_on = on || g_xn_stall_on; }
int xnExFrame(uint32_t f3d, uint64_t ns[XN_EX_N]) {
  uint64_t any = 0;
  for (uint32_t p = 0; p < XN_EX_N; p++) ns[p] = 0;
  for (uint32_t p = 0; p < XN_EX_ALL && f3d < XN_EX_FRAMES; p++) {
    const uint64_t v = atomic_load_explicit(&g_ex_f[f3d][p], memory_order_relaxed);
    ns[p < XN_EX_N ? p : XN_EX_GROUP] += v; any |= v;
  }
  return any != 0;
}
int xnExFrameGroup(uint32_t f3d, uint64_t ns[XN_EX_PARTS]) {
  uint64_t any = 0;
  for (uint32_t p = 0; p < XN_EX_PARTS; p++) any |= ns[p] = f3d < XN_EX_FRAMES ? atomic_load_explicit(&g_ex_f[f3d][XN_EX_GROUP + p], memory_order_relaxed) : 0;
  return any != 0;
}
int xnExPart(int part) { return g_ex_frames && t_ex_phase >= XN_EX_GROUP ? xnExSwitch(part) : -1; }
void xnExThread(void) {
  if (!g_xn_ex_on) return;
  t_ex_phase = XN_EX_PICK;
  t_ex_t0 = xnProfNowNs();
  if (g_xn_stall_on) t_ex_cpu0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}
int xnExSwitch(int phase) {
  const int was = t_ex_phase;
  if (was < 0) return -1;
  const uint64_t now = xnProfNowNs();
  if (g_ex_frames) {   // a phase over the end of a frame belongs to the later one
    const uint64_t f = xnProf3dFrame();
    if (f < XN_EX_FRAMES) atomic_fetch_add_explicit(&g_ex_f[f][was], (uint32_t)(now - t_ex_t0), memory_order_relaxed);
  }
  if (g_xn_stall_on) {
    const unsigned kind = (unsigned)(XN_ST_N + (was < XN_EX_N ? was : XN_EX_GROUP));
    stall_add(kind, now - t_ex_t0);
    if (g_xn_span) g_xn_span(g_st_name[kind], 0, t_ex_t0, now);
    const uint64_t cpu = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    stall_add(ST_EXCPU, cpu - t_ex_cpu0);
    t_ex_cpu0 = cpu;
  }
  t_ex_phase = phase;
  t_ex_t0 = now;
  return was;
}
// Streaming census (xn_prof.h). Page ids are mem's physical page indexes (< 1 << 22).
enum { FILL_PAGES = 1 << 22, FILL_PART = 16384, DSK_SLOTS = 1 << 18, DSK_PROBE = 16, RE_N = 6 };
static _Atomic uint8_t g_fill[(size_t)FILL_PAGES * 4u];
static _Atomic uint64_t g_cv_b[XN_CV_N], g_cv_pend[XN_CV_N], g_ds_b[2], g_ds_reqs, g_re_b[RE_N];
static struct { uint64_t key, at; } g_dsk[DSK_SLOTS];
static uint64_t g_dsk_streamed;
static pthread_mutex_t g_dsk_mu = PTHREAD_MUTEX_INITIALIZER;
void xnFillPend(uint32_t page, uint32_t off, uint32_t len, int delta) {
  if (page >= FILL_PAGES) return;
  const uint64_t end = (uint64_t)off + len;
  for (uint32_t p = 0; p < 4; p++) {
    if (off > p * FILL_PART || end < (uint64_t)(p + 1u) * FILL_PART) continue;   // only a part that is wholly overwritten
    atomic_fetch_add_explicit(&g_fill[(size_t)page * 4u + p], (uint8_t)delta, memory_order_relaxed);
  }
}
void xnConvPart(int cause, uint32_t page, uint32_t part) {
  if ((unsigned)cause >= XN_CV_N || page >= FILL_PAGES || part >= 4) return;
  atomic_fetch_add_explicit(&g_cv_b[cause], FILL_PART, memory_order_relaxed);
  if (atomic_load_explicit(&g_fill[(size_t)page * 4u + part], memory_order_relaxed))
    atomic_fetch_add_explicit(&g_cv_pend[cause], FILL_PART, memory_order_relaxed);
}
void xnDsNote(int phys, uint64_t key, uint64_t bytes) {
  atomic_fetch_add_explicit(&g_ds_b[phys ? 0 : 1], bytes, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_ds_reqs, 1, memory_order_relaxed);
  if (!phys) return;
  if (!key) key = 1;
  pthread_mutex_lock(&g_dsk_mu);
  uint32_t oldest = 0;
  int hit = -1;
  for (uint32_t i = 0, at = (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 40) & (DSK_SLOTS - 1u); i < DSK_PROBE; i++) {
    const uint32_t s = (at + i) & (DSK_SLOTS - 1u);
    if (!i) oldest = s;
    if (g_dsk[s].key == key) { hit = (int)s; break; }
    if (!g_dsk[s].key) { oldest = s; break; }
    if (g_dsk[s].at < g_dsk[oldest].at) oldest = s;
  }
  int bucket = RE_N - 1;   // never seen
  if (hit >= 0) {
    const uint64_t gap = (g_dsk_streamed - g_dsk[hit].at) >> 20;
    bucket = gap < 256 ? 0 : gap < 512 ? 1 : gap < 1024 ? 2 : gap < 2048 ? 3 : 4;
  }
  const uint32_t s = hit >= 0 ? (uint32_t)hit : oldest;
  g_dsk_streamed += bytes;
  g_dsk[s].key = key;
  g_dsk[s].at = g_dsk_streamed;
  pthread_mutex_unlock(&g_dsk_mu);
  atomic_fetch_add_explicit(&g_re_b[bucket], bytes, memory_order_relaxed);
}
static double take_mib(_Atomic uint64_t *v) { return (double)atomic_exchange_explicit(v, 0, memory_order_relaxed) / 1048576.0; }
static size_t census_line(char *out, size_t max) {
  double ds[2], cv[XN_CV_N], pd[XN_CV_N], re[RE_N];
  for (int i = 0; i < 2; i++) ds[i] = take_mib(&g_ds_b[i]);
  for (int i = 0; i < XN_CV_N; i++) { cv[i] = take_mib(&g_cv_b[i]); pd[i] = take_mib(&g_cv_pend[i]); }
  for (int i = 0; i < RE_N; i++) re[i] = take_mib(&g_re_b[i]);
  const unsigned long long rq = atomic_exchange_explicit(&g_ds_reqs, 0, memory_order_relaxed);
  if (!max) return 0;
  const int w = snprintf(out, max, " ds=%.2f/%.2f/%llu conv=%.2f/%.2f/%.2f pend=%.2f/%.2f/%.2f re=%.2f/%.2f/%.2f/%.2f/%.2f/%.2f",
                         ds[0], ds[1], rq, cv[0], cv[1], cv[2], pd[0], pd[1], pd[2],
                         re[0], re[1], re[2], re[3], re[4], re[5]);
  if (w < 0 || (size_t)w >= max) { out[0] = 0; return 0; }
  return (size_t)w;
}
size_t xnStallFrameLine(char *out, size_t max) {
  const char *const *name = g_st_name;
  if (!out || !max) return 0;
  out[0] = 0;
  if (!g_xn_stall_on) return 0;
  size_t at = 0;
  for (int k = 0; k < ST_ALL; k++) {
    const uint64_t n = atomic_exchange_explicit(&g_st_n[k], 0, memory_order_relaxed);
    const uint64_t ns = atomic_exchange_explicit(&g_st_ns[k], 0, memory_order_relaxed);
    const uint64_t mx = atomic_exchange_explicit(&g_st_max[k], 0, memory_order_relaxed);
    if (!n) continue;
    int w = snprintf(out + at, max - at, "%s%s=%.2f/%llu/%.2f", at ? " " : "", name[k], (double)ns / 1e6,
                     (unsigned long long)n, (double)mx / 1e6);
    if (w < 0 || (size_t)w >= max - at) { out[at] = 0; break; }
    at += (size_t)w;
  }
  return at + census_line(out + at, max - at);
}

uint64_t xnProfNowNs(void) {
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

void xnProfAddGpuWait(uint64_t ns) {
  atomic_fetch_add_explicit(&g_gpu_wait_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_gpu_wait_cnt, 1, memory_order_relaxed);
}
void xnProfAddGpuExec(uint64_t ns) {
  atomic_fetch_add_explicit(&g_gpu_exec_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_gpu_exec_cnt, 1, memory_order_relaxed);
}
void xnProfAddGpuSpan(double start_s, double end_s) {
  if (!(start_s > 0.0 && end_s > start_s)) return;
  pthread_mutex_lock(&g_span_lock);
  if (g_nspans < GPU_SPAN_MAX) g_spans[g_nspans++] = (GpuSpan){start_s, end_s};
  pthread_mutex_unlock(&g_span_lock);
}
void xnProfAddMemSettle(uint64_t ns) {
  atomic_fetch_add_explicit(&g_mem_settle_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_mem_settle_cnt, 1, memory_order_relaxed);
}
void xnProfAddMemSettleTag(uint64_t ns, uint32_t tag) {
  xnProfAddMemSettle(ns);
  if (tag < 8) {
    atomic_fetch_add_explicit(&g_mem_settle_tag_ns[tag], ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_mem_settle_tag_cnt[tag], 1, memory_order_relaxed);
  }
}
void xnProfAddMemBlocked(uint64_t ns) {
  atomic_fetch_add_explicit(&g_mem_blocked_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_mem_blocked_cnt, 1, memory_order_relaxed);
}
void xnProfAddMemDrain(int drained) {
  atomic_fetch_add_explicit(&g_mem_edit_cnt, 1, memory_order_relaxed);
  if (drained) atomic_fetch_add_explicit(&g_mem_drain_cnt, 1, memory_order_relaxed);
}
void xnProfAddMemPreciseHw0(int waited) {
  atomic_fetch_add_explicit(waited ? &g_mem_precise_hw0_wait : &g_mem_precise_hw0_skip, 1, memory_order_relaxed);
}

_Thread_local XnHomeWait g_xn_home_wait;

void xnProfAddReadback(uint64_t ns, uint64_t va, uint32_t access) {
  atomic_fetch_add_explicit(&g_readback_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_readback_cnt, 1, memory_order_relaxed);
  if (pthread_mutex_trylock(&g_rb_lock) == 0) {
    uint64_t page_va = va & ~0x3fffull; // group by 16 KiB part
    int idx = -1, empty = -1, min_i = 0;
    for (int i = 0; i < RB_SLOTS; i++) {
      if (g_rb_slots[i].cnt && g_rb_slots[i].va == page_va) { idx = i; break; }
      if (!g_rb_slots[i].cnt && empty < 0) empty = i;
      if (g_rb_slots[i].ns < g_rb_slots[min_i].ns) min_i = i;
    }
    if (idx < 0) idx = (empty >= 0) ? empty : min_i;
    if (g_rb_slots[idx].va != page_va) {
      g_rb_slots[idx] = (RbSlot){.va = page_va, .ns = ns, .cnt = 1, .access = access};
    } else {
      g_rb_slots[idx].ns += ns;
      g_rb_slots[idx].cnt++;
      g_rb_slots[idx].access |= access;
    }
    pthread_mutex_unlock(&g_rb_lock);
  }
}

// Run totals split by how the CPU fault got its bytes (never reset by xnProfSnapshotFrame).
static _Atomic uint64_t g_rb_eager_ns = 0, g_rb_eager_cnt = 0, g_rb_sync_ns = 0, g_rb_sync_cnt = 0;
static _Atomic int g_rb_split_reported = 0;
// Per-frame (reset by xnProfSnapshotFrame) readback split.
static _Atomic uint64_t g_f_rb_eager_ns = 0, g_f_rb_eager_cnt = 0, g_f_rb_sync_ns = 0, g_f_rb_sync_cnt = 0;
void xnProfAddReadbackKind(uint64_t ns, uint64_t va, uint32_t access, int kind) {
  xnProfAddReadback(ns, va, access);
  atomic_fetch_add_explicit(kind ? &g_rb_eager_ns : &g_rb_sync_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(kind ? &g_rb_eager_cnt : &g_rb_sync_cnt, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(kind ? &g_f_rb_eager_ns : &g_f_rb_sync_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(kind ? &g_f_rb_eager_cnt : &g_f_rb_sync_cnt, 1, memory_order_relaxed);
}
size_t xnProfReadbackSplitLine(char *out, size_t max) {
  if (!out || !max) return 0;
  const uint64_t f = atomic_load_explicit(&g_frame_no, memory_order_relaxed);
  const double per = f ? 1.0 / (double)f : 1.0;
  // Kind 1 ("eager") never happens: always 0. The field stays for the scripts that parse this line. SharedLinear waits are [SHARED_LIN]
  // read_wait_ms / write_wait_ms.
  const int k = snprintf(out, max, "frames=%llu readback_eager_ms=%.3f/f (n=%llu) readback_sync_ms=%.3f/f (n=%llu)",
                         (unsigned long long)f,
                         (double)atomic_load_explicit(&g_rb_eager_ns, memory_order_relaxed) / 1e6 * per,
                         (unsigned long long)atomic_load_explicit(&g_rb_eager_cnt, memory_order_relaxed),
                         (double)atomic_load_explicit(&g_rb_sync_ns, memory_order_relaxed) / 1e6 * per,
                         (unsigned long long)atomic_load_explicit(&g_rb_sync_cnt, memory_order_relaxed));
  return k > 0 ? ((size_t)k < max ? (size_t)k : max - 1) : 0;
}
void xnProfReadbackSplitReport(const char *why) {
  if (atomic_exchange_explicit(&g_rb_split_reported, 1, memory_order_acq_rel)) return;
  char line[256];
  (void)xnProfReadbackSplitLine(line, sizeof line);
  fprintf(stderr, "[READBACK_SPLIT] %s: %s\n", why ? why : "exit", line);
}

void xnProfAddMapSync(uint64_t ns) {
  atomic_fetch_add_explicit(&g_mapsync_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_mapsync_cnt, 1, memory_order_relaxed);
}

static _Thread_local int tl_spec_compile;
static _Atomic uint64_t g_pso_spec_ns = 0, g_pso_spec_cnt = 0;
// Per frame (reset by xnProfSnapshotFrame): exec-thread compiles (subset of g_pso_*) and gate waits.
static _Thread_local int tl_exec_thr;
static _Atomic uint64_t g_pso_exec_ns = 0, g_pso_exec_cnt = 0, g_pso_gate_ns = 0, g_pso_gate_cnt = 0;
void xnProfSetSpecCompile(int on) { tl_spec_compile = on ? 1 : 0; }
int xnProfSpecCompile(void) { return tl_spec_compile; }
static _Thread_local int (*tl_promoted)(const void *);
static _Thread_local const void *tl_promoted_ctx;
void xnProfSetCompilePromoted(int (*ask)(const void *), const void *ctx) { tl_promoted = ask; tl_promoted_ctx = ctx; }
int xnProfCompilePromoted(void) { return tl_promoted && tl_promoted(tl_promoted_ctx); }
void xnProfSpecPsoTotals(uint64_t *ns, uint64_t *cnt) {
  if (ns) *ns = atomic_load_explicit(&g_pso_spec_ns, memory_order_relaxed);
  if (cnt) *cnt = atomic_load_explicit(&g_pso_spec_cnt, memory_order_relaxed);
}
void xnProfSetExecThread(int on) { tl_exec_thr = on ? 1 : 0; }
void xnProfAddPsoCompile(uint64_t ns) {
  if (tl_spec_compile) {   // a background speculative compile stalls no frame: not in pso_ms
    atomic_fetch_add_explicit(&g_pso_spec_ns, ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_pso_spec_cnt, 1, memory_order_relaxed);
    return;
  }
  atomic_fetch_add_explicit(&g_pso_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_pso_cnt, 1, memory_order_relaxed);
  if (tl_exec_thr) {
    atomic_fetch_add_explicit(&g_pso_exec_ns, ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_pso_exec_cnt, 1, memory_order_relaxed);
  }
}
void xnProfAddPsoGate(uint64_t ns) {
  atomic_fetch_add_explicit(&g_pso_gate_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_pso_gate_cnt, 1, memory_order_relaxed);
}

void xnProfAddTexConv(uint64_t ns) {
  atomic_fetch_add_explicit(&g_tex_conv_ns, ns, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_tex_conv_cnt, 1, memory_order_relaxed);
}
void xnProfAddConvSrc(XnConvSrc src, uint64_t bytes, uint32_t jobs) {
  if ((unsigned)src >= XN_CONV_N || !jobs) return;
  atomic_fetch_add_explicit(&g_conv_src_n[src], jobs, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_conv_src_b[src], bytes, memory_order_relaxed);
}

void xnProfAddConvBytes(uint64_t up_bytes, uint64_t up_jobs, uint64_t back_bytes, uint64_t back_jobs) {
  if (up_jobs) {
    atomic_fetch_add_explicit(&g_conv_up_b, up_bytes, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_conv_up_n, up_jobs, memory_order_relaxed);
  }
  if (back_jobs) {
    atomic_fetch_add_explicit(&g_conv_back_b, back_bytes, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_conv_back_n, back_jobs, memory_order_relaxed);
  }
}

void xnProfAddPresent(uint64_t ns) {
  atomic_fetch_add_explicit(&g_present_ns, ns, memory_order_relaxed);
}

void xnProfNoteFrame(uint64_t fno, uint64_t draws) {
  atomic_store_explicit(&g_frame_no, fno, memory_order_relaxed);
  if (draws >= 50) atomic_fetch_add_explicit(&g_3d_frame, 1, memory_order_relaxed);
}

uint64_t xnProf3dFrame(void) {
  return atomic_load_explicit(&g_3d_frame, memory_order_relaxed);
}

void xnProfSnapshotFrame(XnFrameProf *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  uint64_t now = xnProfNowNs();
  uint64_t prev = atomic_exchange_explicit(&g_last_present_ns, now, memory_order_relaxed);
  out->total_ns = prev ? (now - prev) : 0;
  out->gpu_wait_ns  = atomic_exchange_explicit(&g_gpu_wait_ns, 0, memory_order_relaxed);
  out->gpu_wait_cnt = atomic_exchange_explicit(&g_gpu_wait_cnt, 0, memory_order_relaxed);
  out->readback_ns  = atomic_exchange_explicit(&g_readback_ns, 0, memory_order_relaxed);
  out->readback_cnt = atomic_exchange_explicit(&g_readback_cnt, 0, memory_order_relaxed);
  out->mapsync_ns   = atomic_exchange_explicit(&g_mapsync_ns, 0, memory_order_relaxed);
  out->mapsync_cnt  = atomic_exchange_explicit(&g_mapsync_cnt, 0, memory_order_relaxed);
  out->pso_ns       = atomic_exchange_explicit(&g_pso_ns, 0, memory_order_relaxed);
  out->pso_cnt      = atomic_exchange_explicit(&g_pso_cnt, 0, memory_order_relaxed);
  out->tex_conv_ns  = atomic_exchange_explicit(&g_tex_conv_ns, 0, memory_order_relaxed);
  out->tex_conv_cnt = atomic_exchange_explicit(&g_tex_conv_cnt, 0, memory_order_relaxed);
  for (int i = 0; i < XN_CONV_N; i++) {
    out->conv_src_jobs[i] = atomic_exchange_explicit(&g_conv_src_n[i], 0, memory_order_relaxed);
    out->conv_src_bytes[i] = atomic_exchange_explicit(&g_conv_src_b[i], 0, memory_order_relaxed);
    out->tex_conv_jobs += out->conv_src_jobs[i];
  }
  out->present_ns   = atomic_exchange_explicit(&g_present_ns, 0, memory_order_relaxed);
  out->gpu_exec_ns  = atomic_exchange_explicit(&g_gpu_exec_ns, 0, memory_order_relaxed);
  out->gpu_exec_cnt = atomic_exchange_explicit(&g_gpu_exec_cnt, 0, memory_order_relaxed);
  out->mem_settle_ns  = atomic_exchange_explicit(&g_mem_settle_ns, 0, memory_order_relaxed);
  out->mem_settle_cnt = atomic_exchange_explicit(&g_mem_settle_cnt, 0, memory_order_relaxed);
  for (int i = 0; i < 8; i++) {
    out->mem_settle_by_tag_ns[i] = atomic_exchange_explicit(&g_mem_settle_tag_ns[i], 0, memory_order_relaxed);
    out->mem_settle_by_tag_cnt[i] = atomic_exchange_explicit(&g_mem_settle_tag_cnt[i], 0, memory_order_relaxed);
  }
  out->mem_blocked_ns  = atomic_exchange_explicit(&g_mem_blocked_ns, 0, memory_order_relaxed);
  out->mem_blocked_cnt = atomic_exchange_explicit(&g_mem_blocked_cnt, 0, memory_order_relaxed);
  out->mem_edit_cnt  = atomic_exchange_explicit(&g_mem_edit_cnt, 0, memory_order_relaxed);
  out->mem_drain_cnt = atomic_exchange_explicit(&g_mem_drain_cnt, 0, memory_order_relaxed);
  out->mem_precise_hw0_skip = atomic_exchange_explicit(&g_mem_precise_hw0_skip, 0, memory_order_relaxed);
  out->mem_precise_hw0_wait = atomic_exchange_explicit(&g_mem_precise_hw0_wait, 0, memory_order_relaxed);
  out->conv_up_bytes = atomic_exchange_explicit(&g_conv_up_b, 0, memory_order_relaxed);
  out->conv_back_bytes = atomic_exchange_explicit(&g_conv_back_b, 0, memory_order_relaxed);
  out->conv_up_jobs = atomic_exchange_explicit(&g_conv_up_n, 0, memory_order_relaxed);
  out->conv_back_jobs = atomic_exchange_explicit(&g_conv_back_n, 0, memory_order_relaxed);
  out->rb_sync_ns = atomic_exchange_explicit(&g_f_rb_sync_ns, 0, memory_order_relaxed);
  out->rb_sync_cnt = atomic_exchange_explicit(&g_f_rb_sync_cnt, 0, memory_order_relaxed);
  out->rb_eager_ns = atomic_exchange_explicit(&g_f_rb_eager_ns, 0, memory_order_relaxed);
  out->rb_eager_cnt = atomic_exchange_explicit(&g_f_rb_eager_cnt, 0, memory_order_relaxed);
  out->pso_exec_ns = atomic_exchange_explicit(&g_pso_exec_ns, 0, memory_order_relaxed);
  out->pso_exec_cnt = atomic_exchange_explicit(&g_pso_exec_cnt, 0, memory_order_relaxed);
  out->pso_gate_ns = atomic_exchange_explicit(&g_pso_gate_ns, 0, memory_order_relaxed);
  out->pso_gate_cnt = atomic_exchange_explicit(&g_pso_gate_cnt, 0, memory_order_relaxed);

  GpuSpan sp[GPU_SPAN_MAX];
  uint32_t ns = 0;
  pthread_mutex_lock(&g_span_lock);
  ns = g_nspans;
  if (ns) memcpy(sp, g_spans, ns * sizeof sp[0]);
  g_nspans = 0;
  pthread_mutex_unlock(&g_span_lock);
  if (ns) {
    for (uint32_t i = 1; i < ns; i++) {
      GpuSpan cur = sp[i];
      uint32_t j = i;
      while (j > 0 && sp[j - 1].s > cur.s) { sp[j] = sp[j - 1]; j--; }
      sp[j] = cur;
    }
    double min_s = sp[0].s, max_e = sp[0].e;
    double cs = sp[0].s, ce = sp[0].e, u = 0.0;
    for (uint32_t i = 1; i < ns; i++) {
      if (sp[i].e > max_e) max_e = sp[i].e;
      if (sp[i].s <= ce) {
        if (sp[i].e > ce) ce = sp[i].e;
      } else {
        u += (ce - cs);
        cs = sp[i].s;
        ce = sp[i].e;
      }
    }
    u += (ce - cs);
    out->gpu_union_ns = (uint64_t)(u * 1e9);
    out->gpu_span_ns = (uint64_t)((max_e - min_s) * 1e9);
  }

  pthread_mutex_lock(&g_rb_lock);
  for (int i = 0; i < RB_SLOTS; i++) {
    if (g_rb_slots[i].cnt && g_rb_slots[i].ns > out->readback_top_ns) {
      out->readback_top_va = g_rb_slots[i].va;
      out->readback_top_ns = g_rb_slots[i].ns;
      out->readback_top_cnt = g_rb_slots[i].cnt;
      out->readback_top_access = g_rb_slots[i].access;
    }
    g_rb_slots[i] = (RbSlot){0};
  }
  pthread_mutex_unlock(&g_rb_lock);
}

uint64_t xnProfProcessFootprintBytes(void) {
  task_vm_info_data_t info;
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
    return (uint64_t)info.phys_footprint;
  }
  return 0;
}

void xnProfFootprintSplit(XnFootprintSplit *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  task_vm_info_data_t info;
  memset(&info, 0, sizeof info);
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
    out->ok = 1;
    out->phys_footprint = (uint64_t)info.phys_footprint;
    out->internal = (uint64_t)info.internal;
    out->compressed = (uint64_t)info.compressed;
    if (count >= TASK_VM_INFO_REV3_COUNT) {
      out->has_gfx = 1;
      out->gfx = info.ledger_tag_graphics_footprint > 0 ? (uint64_t)info.ledger_tag_graphics_footprint : 0;
      out->gfx_compressed = info.ledger_tag_graphics_footprint_compressed > 0
                                ? (uint64_t)info.ledger_tag_graphics_footprint_compressed
                                : 0;
    }
  }
  malloc_statistics_t st;
  memset(&st, 0, sizeof st);
  malloc_zone_statistics(NULL, &st);
  out->malloc_in_use = (uint64_t)st.size_in_use;
  out->malloc_alloc = (uint64_t)st.size_allocated;
}

// XNATIVE_FLT_HIST / XNATIVE_RB_DIAG (xn_prof.h).
bool g_xn_flt_hist_on = false;
bool g_xn_rb_diag_on = false;
__thread uint32_t g_xn_flt_tls = 0;
__thread uint64_t g_xn_flt_touch_ns = 0;
static int diag_env_on(const char *name) {
  const char *s = getenv(name);
  return s && *s && atoi(s) != 0;
}
__attribute__((constructor)) static void xn_diag_env_init(void) {
  // XNATIVE_AUDIT=1 (xn_audit.h) turns both on too (read here: constructor order across files is unspecified).
  const int audit = diag_env_on("XNATIVE_AUDIT");
  g_xn_flt_hist_on = audit || diag_env_on("XNATIVE_FLT_HIST");
  g_xn_rb_diag_on = audit || diag_env_on("XNATIVE_RB_DIAG");
}
void xnDiagTestSetOn(int flt_hist, int rb_diag) {
  g_xn_flt_hist_on = flt_hist != 0;
  g_xn_rb_diag_on = rb_diag != 0;
}

uint32_t xnFltClassify(uint32_t flags, int verdict) {
  if (flags & XN_FLT_F_RB_SYNC) return XN_FLT_O_RB_SYNC;
  if (flags & XN_FLT_F_RB_EAGER) return XN_FLT_O_RB_EAGER;
  if (flags & XN_FLT_F_DISARM) return XN_FLT_O_DISARM;
  if (flags & XN_FLT_F_DEFER) return XN_FLT_O_DEFER;
  if (verdict == XN_FLT_V_BY_HAND) return XN_FLT_O_BY_HAND;
  if (verdict == XN_FLT_V_RETRY) return (flags & XN_FLT_F_GRANT) ? XN_FLT_O_GRANT : XN_FLT_O_RETRY;
  return XN_FLT_O_OTHER;
}
const char *xnFltOutcomeName(uint32_t o) {
  static const char *const n[XN_FLT_O_N] = {"by_hand", "grant", "defer", "rb_sync", "rb_eager", "disarm", "retry", "other"};
  return o < XN_FLT_O_N ? n[o] : "?";
}

void xnFltHistInit(XnFltHist *h, uint64_t min_frame) {
  memset(h, 0, sizeof *h);
  h->min_frame = min_frame;
  h->ep = 1;   // slot epoch 0 = never used
}
static uint32_t flt_slot(uint64_t k) {
  k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33;
  return (uint32_t)k & (XN_FLT_PAGE_SLOTS - 1);
}
// 1: key is new this frame (inserted, or counted unique without inserting once the table is at its cap).
static int flt_set_add(XnFltHist *h, uint32_t *ep, uint64_t *key, uint32_t *n, uint64_t k, uint64_t *sat) {
  for (uint32_t s = flt_slot(k);; s = (s + 1) & (XN_FLT_PAGE_SLOTS - 1)) {
    if (ep[s] != h->ep) {
      if (*n >= XN_FLT_PAGE_CAP) { (*sat)++; return 1; }
      ep[s] = h->ep; key[s] = k; (*n)++;
      return 1;
    }
    if (key[s] == k) return 0;
  }
}
void xnFltHistAddEx(XnFltHist *h, uint64_t f3d, uint64_t rip, uint64_t va, uint32_t width, uint32_t acc, int no_hand,
                    int by_hand, uint32_t outcome, uint64_t ns, uint64_t touch_ns) {
  if (f3d < h->min_frame) { h->skipped++; return; }
  if (acc > XN_FLT_ACC_UNK) acc = XN_FLT_ACC_UNK;
  if (outcome >= XN_FLT_O_N) outcome = XN_FLT_O_OTHER;
  if (!h->have_frame) { h->have_frame = 1; h->f_first = h->f_last = h->f_cur = f3d; }
  if (f3d > h->f_cur) {   // a new frame: forget the page sets (epoch bump; a late fault of an older frame joins this one)
    h->f_cur = f3d;
    h->n64 = h->n16 = 0;
    if (++h->ep == 0) {
      memset(h->ep64, 0, sizeof h->ep64); memset(h->ep16, 0, sizeof h->ep16);
      h->ep = 1;
    }
  }
  if (f3d > h->f_last) h->f_last = f3d;
  if (f3d < h->f_first) h->f_first = f3d;
  const unsigned p = (unsigned)(f3d % 3);
  XnFltPhase *ph = &h->ph[p];
  ph->faults++; ph->ns += ns; if (ns > ph->max_ns) ph->max_ns = ns;
  ph->acc[acc]++; ph->no_hand += no_hand != 0; ph->by_hand += by_hand != 0; ph->out[outcome]++;
  ph->u64k += (uint64_t)flt_set_add(h, h->ep64, h->key64, &h->n64, va >> 16, &ph->sat);
  ph->u16k += (uint64_t)flt_set_add(h, h->ep16, h->key16, &h->n16, va >> 14, &ph->sat);
  // Top buckets: exact while <= XN_FLT_BUCKETS distinct keys, then Space-Saving (the least bucket is replaced; its
  // count carries over as err, so count - err is a lower bound).
  const uint32_t va_hi = (uint32_t)(va >> 26);
  XnFltBucket *b = NULL;
  for (uint32_t i = 0; i < h->nb; i++) {
    XnFltBucket *x = &h->b[i];
    if (x->rip == rip && x->acc == acc && x->va_hi == va_hi && x->outcome == outcome) { b = x; break; }
  }
  if (!b) {
    if (h->nb < XN_FLT_BUCKETS) {
      b = &h->b[h->nb++];
      memset(b, 0, sizeof *b);
    } else {
      b = &h->b[0];
      for (uint32_t i = 1; i < XN_FLT_BUCKETS; i++) if (h->b[i].count < b->count) b = &h->b[i];
      const uint64_t c = b->count;
      memset(b, 0, sizeof *b);
      b->count = b->err = c;
      h->evictions++;
    }
    b->used = 1; b->rip = rip; b->acc = (uint8_t)acc; b->va_hi = va_hi; b->outcome = (uint8_t)outcome;
    b->sample_va = va; b->width = width;
  }
  b->count++; b->ns += ns; b->ph[p]++; b->touch_ns += touch_ns;
}
uint64_t xnFltHistFrames(const XnFltHist *h, uint64_t f_end, unsigned p) {
  if (!h->have_frame || p > 2) return 0;
  const uint64_t lo = h->f_first, hi = f_end > h->f_last ? f_end : h->f_last;
  // count of f in [lo, hi] with f % 3 == p
  const uint64_t first = lo + (uint64_t)((p + 3u - (unsigned)(lo % 3)) % 3u);
  return first > hi ? 0 : (hi - first) / 3 + 1;
}
uint32_t xnFltHistTop(const XnFltHist *h, uint32_t *idx, uint32_t n) {
  uint32_t k = 0;
  if (!n) return 0;
  for (uint32_t i = 0; i < h->nb; i++) {
    uint32_t j = k < n ? k++ : n;   // insertion into the sorted prefix
    if (j == n) { if (h->b[i].count <= h->b[idx[n - 1]].count) continue; j = n - 1; }
    while (j > 0 && h->b[idx[j - 1]].count < h->b[i].count) { idx[j] = idx[j - 1]; j--; }
    idx[j] = i;
  }
  return k;
}
#define FLT_APPEND(...) do { if (len < max) { int r_ = snprintf(out + len, max - len, __VA_ARGS__); if (r_ > 0) len += (size_t)r_; } } while (0)
size_t xnFltHistFormat(const XnFltHist *h, uint64_t f_end, const char *why, char *out, size_t max) {
  if (!out || !max) return 0;
  size_t len = 0;
  out[0] = 0;
  uint64_t tot = 0;
  for (unsigned p = 0; p < 3; p++) tot += h->ph[p].faults;
  FLT_APPEND("[FLT_HIST] %s: 3d frames %llu..%llu (from %llu) faults=%llu boot_skipped=%llu buckets=%u evicted=%llu\n",
             why ? why : "exit", (unsigned long long)h->f_first,
             (unsigned long long)(f_end > h->f_last ? f_end : h->f_last), (unsigned long long)h->min_frame,
             (unsigned long long)tot, (unsigned long long)h->skipped, h->nb, (unsigned long long)h->evictions);
  for (unsigned p = 0; p < 3; p++) {
    const XnFltPhase *ph = &h->ph[p];
    const uint64_t fr = xnFltHistFrames(h, f_end, p);
    const double per = fr ? 1.0 / (double)fr : 0.0;
    FLT_APPEND("[FLT_HIST] phase=%u frames=%llu flt/f=%.1f u64k/f=%.1f u16k/f=%.1f handler_ms/f=%.3f max_us=%.1f "
               "wr/rd/unk=%llu/%llu/%llu no_hand=%llu by_hand_v=%llu sat=%llu out(by_hand/grant/defer/rb_sync/rb_eager/"
               "disarm/retry/other)=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu\n",
               p, (unsigned long long)fr, (double)ph->faults * per, (double)ph->u64k * per, (double)ph->u16k * per,
               (double)ph->ns / 1e6 * per, (double)ph->max_ns / 1e3, (unsigned long long)ph->acc[XN_FLT_ACC_WR],
               (unsigned long long)ph->acc[XN_FLT_ACC_RD], (unsigned long long)ph->acc[XN_FLT_ACC_UNK],
               (unsigned long long)ph->no_hand, (unsigned long long)ph->by_hand, (unsigned long long)ph->sat,
               (unsigned long long)ph->out[0], (unsigned long long)ph->out[1], (unsigned long long)ph->out[2],
               (unsigned long long)ph->out[3], (unsigned long long)ph->out[4], (unsigned long long)ph->out[5],
               (unsigned long long)ph->out[6], (unsigned long long)ph->out[7]);
  }
  uint32_t idx[XN_FLT_TOP];
  const uint32_t n = xnFltHistTop(h, idx, XN_FLT_TOP);
  static const char *const accn[3] = {"rd", "wr", "unk"};
  for (uint32_t k = 0; k < n; k++) {
    const XnFltBucket *b = &h->b[idx[k]];
    FLT_APPEND("[FLT_HIST] top%02u rip=0x%llx %s w=%u va=0x%llx (64M#0x%x) n=%llu%s [p0/p1/p2=%llu/%llu/%llu] "
               "ms=%.3f avg_us=%.1f touch_us=%.1f out=%s\n",
               k, (unsigned long long)b->rip, accn[b->acc], b->width, (unsigned long long)b->sample_va, b->va_hi,
               (unsigned long long)b->count, b->err ? "~" : "", (unsigned long long)b->ph[0],
               (unsigned long long)b->ph[1], (unsigned long long)b->ph[2], (double)b->ns / 1e6,
               b->count > b->err ? (double)b->ns / 1e3 / (double)(b->count - b->err) : 0.0,
               b->count > b->err ? (double)b->touch_ns / 1e3 / (double)(b->count - b->err) : 0.0,
               xnFltOutcomeName(b->outcome));
  }
  return len < max ? len : max - 1;
}

static pthread_mutex_t g_flt_mu = PTHREAD_MUTEX_INITIALIZER;
static XnFltHist g_flt;
static int g_flt_init;
void xnFltHistRecord(uint64_t f3d, uint64_t rip, uint64_t va, uint32_t width, uint32_t acc, int no_hand, int by_hand,
                     uint32_t outcome, uint64_t ns, uint64_t touch_ns) {
  if (!g_xn_flt_hist_on) return;
  pthread_mutex_lock(&g_flt_mu);
  if (!g_flt_init) { xnFltHistInit(&g_flt, 100); g_flt_init = 1; }
  xnFltHistAddEx(&g_flt, f3d, rip, va, width, acc, no_hand, by_hand, outcome, ns, touch_ns);
  pthread_mutex_unlock(&g_flt_mu);
}
void xnFltHistReport(const char *why) {
  static _Atomic int done;
  if (!g_xn_flt_hist_on || atomic_exchange(&done, 1)) return;
  static char buf[8192];
  // trylock: a crash report must not wait on a fault server that died holding the lock (counts may then be torn).
  const int locked = pthread_mutex_trylock(&g_flt_mu) == 0;
  if (!g_flt_init) {
    fprintf(stderr, "[FLT_HIST] %s: no fault at 3d frame >= 100 (3d frames %llu)\n", why ? why : "exit",
            (unsigned long long)xnProf3dFrame());
  } else {
    (void)xnFltHistFormat(&g_flt, xnProf3dFrame(), why, buf, sizeof buf);
    fputs(buf, stderr);
  }
  if (locked) pthread_mutex_unlock(&g_flt_mu);
}

// For [AUDIT] flt_top: the top n buckets, one "rip=.. n=.. avg_us=.. touch_us=.. out=.." item each, "; "-joined.
size_t xnFltHistTopBrief(uint32_t n, char *out, size_t max) {
  if (!out || !max) return 0;
  out[0] = 0;
  if (!g_xn_flt_hist_on) return 0;
  if (n > XN_FLT_TOP) n = XN_FLT_TOP;
  size_t len = 0;
  const int locked = pthread_mutex_trylock(&g_flt_mu) == 0;   // as xnFltHistReport: never wait on a dead fault server
  if (g_flt_init) {
    uint32_t idx[XN_FLT_TOP];
    const uint32_t k = xnFltHistTop(&g_flt, idx, n);
    for (uint32_t i = 0; i < k; i++) {
      const XnFltBucket *b = &g_flt.b[idx[i]];
      const uint64_t ok = b->count > b->err ? b->count - b->err : 0;
      FLT_APPEND("%srip=0x%llx n=%llu avg_us=%.1f touch_us=%.1f out=%s", i ? "; " : "", (unsigned long long)b->rip,
                 (unsigned long long)b->count, ok ? (double)b->ns / 1e3 / (double)ok : 0.0,
                 ok ? (double)b->touch_ns / 1e3 / (double)ok : 0.0, xnFltOutcomeName(b->outcome));
    }
  }
  if (locked) pthread_mutex_unlock(&g_flt_mu);
  return len < max ? len : max - 1;
}

// XNATIVE_RB_DIAG.
static _Atomic uint64_t g_rb_slow_n, g_rb_slow_ns, g_rb_slow_max_ns;
size_t xnRbSlowFormat(const XnRbSlowInfo *s, char *out, size_t max) {
  if (!out || !max) return 0;
  const int k = snprintf(out, max,
      "[RB_SLOW f=%llu ms=%.2f kind=%s va=0x%llx size=%llu fmt=%u dim=%ux%u mips=%u slices=%u access=%u rep=%s "
      "wr_gen=%llu waited_tk=%llu items=%u jobs=%u rb_bytes=%llu scope=0x%x parts(cpu/stale/gpu/both)=%u/%u/%u/%u "
      "rb_epoch=%llu]",
      (unsigned long long)s->frame, (double)s->ns / 1e6, s->kind ? "shared" : "sync", (unsigned long long)s->va,
      (unsigned long long)s->bytes, s->fmt, s->w, s->h, s->mips, s->slices, s->access,
      !s->stor_ok ? "nostor" : s->rep ? "sl" : "pt", (unsigned long long)s->write_gen,
      (unsigned long long)s->waited_tk, s->nitems, s->njobs, (unsigned long long)s->rb_bytes, s->scope_flags, s->n_cpu,
      s->n_stale, s->n_gpu, s->n_both, (unsigned long long)s->rb_epoch);
  return k > 0 ? ((size_t)k < max ? (size_t)k : max - 1) : 0;
}
void xnRbSlowEmit(const XnRbSlowInfo *s) {
  const uint64_t n = atomic_fetch_add_explicit(&g_rb_slow_n, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&g_rb_slow_ns, s->ns, memory_order_relaxed);
  uint64_t m = atomic_load_explicit(&g_rb_slow_max_ns, memory_order_relaxed);
  while (s->ns > m && !atomic_compare_exchange_weak_explicit(&g_rb_slow_max_ns, &m, s->ns, memory_order_relaxed,
                                                            memory_order_relaxed)) {}
  if (n >= XN_RB_SLOW_LINES) return;
  char line[512];
  (void)xnRbSlowFormat(s, line, sizeof line);
  fprintf(stderr, "%s\n", line);
}
size_t xnRbDiagFormat(const char *why, char *out, size_t max) {
  if (!out || !max) return 0;
  const uint64_t n = atomic_load_explicit(&g_rb_slow_n, memory_order_relaxed);
  const int k = snprintf(out, max, "[RB_DIAG] %s: rb_slow(>=%.0fms) n=%llu logged=%llu sum_ms=%.1f max_ms=%.2f",
      why ? why : "exit", (double)XN_RB_SLOW_NS / 1e6, (unsigned long long)n,
      (unsigned long long)(n < XN_RB_SLOW_LINES ? n : (uint64_t)XN_RB_SLOW_LINES),
      (double)atomic_load_explicit(&g_rb_slow_ns, memory_order_relaxed) / 1e6,
      (double)atomic_load_explicit(&g_rb_slow_max_ns, memory_order_relaxed) / 1e6);
  return k > 0 ? ((size_t)k < max ? (size_t)k : max - 1) : 0;
}
void xnRbDiagReport(const char *why) {
  static _Atomic int done;
  if (!g_xn_rb_diag_on || atomic_exchange(&done, 1)) return;
  char line[512];
  (void)xnRbDiagFormat(why, line, sizeof line);
  fprintf(stderr, "%s\n", line);
}
