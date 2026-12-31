// Wake trace (xn_waketrace.h): when to record, and what only the runtime knows of a thread. Included once by
// xnative_run.m, before xnative_control.inc.
#include "xn_waketrace.h"
#include "xn_lockmeter.h"

static uint32_t g_wt_ask;                         // a script asks for this many presents; taken by the tick
static uint64_t g_wt_first, g_wt_frames;          // from XNATIVE_WAKE_TRACE; frames 0: nothing left to do
static char g_wt_path[1024];
static XnRuntime *g_wt_rt;

// Title memory for the recorder, without ever asking the texture store: a hostRead of a part whose newest bytes are a texture's metadata on the GPU
// aborts ("tex: abort metadata-read"). The bytes may be older than the GPU's. False: not mapped, or a page only the GPU's map names. memPagePin gives
// NULL, and holds nothing, for a page that is not taken; once it gives an address, the pin keeps the page until memPageUnpin right behind the copy,
// and there is no way out between the two. Its lock is free here: only waits of the title come this far (ring_of's title), and they hold none of our
// memory locks.
static bool rt_wt_peek(XnRuntime *rt, uint64_t va, void *to, uint64_t n) {
  for (uint64_t k; n; va += k, to = (char *)to + k, n -= k) {
    k = MEM_PAGE - va % MEM_PAGE;
    if (k > n) k = n;
    const uint32_t pg = memPageAt(rt->mem, va);
    const char *p = pg != MEM_NONE ? memPagePin(rt->mem, pg) : NULL;
    if (p) {
      memcpy(to, p + va % MEM_PAGE, k);
      memPageUnpin(rt->mem, pg);
    } else if (pg != MEM_NONE || !memCpuOnlyAt(rt->mem, va) || hostRead(m30GlueHostRt(rt->glue), va, to, k)) return false;   // CPU-only: no texture there
  }
  return true;
}
static void rt_wt_describe(XnWtThreadInfo *t) {
  if (tls_thr_slot < 0 || !tls_cpu_ctx) return;
  t->tid = osGetCurrentThreadId();
  // The title starts nearly all its threads at +0x2215ea0, which calls the real function from a record that lives as
  // long as the thread: "mov rcx, [rsi + 8]; call [rsi]". tools/trace/title_threads.py lists those functions.
  static const char wrap[] = "\x48\x8b\x4e\x08\xff\x16";
  char code[sizeof wrap - 1];
  const uint64_t base = g_wt_rt->title_base, va = g_wt_rt->live_thrs[tls_thr_slot].entry_va;
  uint64_t fn = 0;
  if (va == base + 0x2215ea0 && rt_wt_peek(g_wt_rt, base + 0x2215ec4, code, sizeof code) && !memcmp(code, wrap, sizeof code) &&
      rt_wt_peek(g_wt_rt, g_wt_rt->live_thrs[tls_thr_slot].start_arg, &fn, 8) && fn - base < 0x5f40980)
    t->entry = (uint32_t)(fn - base);
  else t->entry = (uint32_t)(va - base);
}
static void *rt_wt_write(void *arg) {
  (void)arg;
  XnWtTotals n = {0};
  pthread_setname_np("xn.waketrace");
  pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
  const bool ok = xnWtWrite(g_wt_path, &n);
  rt_log("[WAKE_TRACE] %s %s: %llu events of %u threads, %llu lost%s; %llu brief waits of ours only counted", ok ? "wrote" : "COULD NOT WRITE",
         g_wt_path, (unsigned long long)n.events, n.threads, (unsigned long long)n.lost, n.lost ? " (a ring was full: record fewer presents)" : "",
         (unsigned long long)n.brief);
  if (n.dropped) rt_log("[WAKE_TRACE] DROPPED %llu events of %u threads that got no ring", (unsigned long long)n.dropped, n.no_ring);
  return NULL;
}

static int rt_waketrace_install(void) {
  const char *s = getenv("XNATIVE_WAKE_TRACE");
  if (!s || !*s) return 1;
  char *end;
  g_wt_first = strtoull(s, &end, 10);
  if (end != s && *end == ':' && end[1] >= '1' && end[1] <= '9') g_wt_frames = strtoull(end + 1, &end, 10);
  if (!g_wt_frames || g_wt_frames > 100000 || (*end && (*end != ':' || !end[1]))) {
    rt_log("FATAL: XNATIVE_WAKE_TRACE=%s: not <first 3D frame>:<frames>[:<file>]", s);
    return 0;
  }
  if (*end) snprintf(g_wt_path, sizeof g_wt_path, "%s", end + 1);
  return 1;
}

// Every present, on the thread that presents.
static void rt_waketrace_tick(XnRuntime *rt, uint64_t fno, uint64_t f3d) {
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  static uint64_t left;
  static bool named;
  xnLockTick(f3d);
  if (__builtin_expect(!xnWtOn() && !g_wt_frames && !__atomic_load_n(&g_wt_ask, __ATOMIC_RELAXED), 1)) return;
  pthread_mutex_lock(&mu);
  if (xnWtOn()) {
    xnWtMark(XN_WT_PRESENT, fno, (uint32_t)f3d, 0, 0);
    if (!--left) {
      xnWtStop();
      pthread_t th;
      if (!pthread_create(&th, NULL, rt_wt_write, NULL)) pthread_detach(th);
    }
  } else {
    const uint32_t ask = __atomic_exchange_n(&g_wt_ask, 0, __ATOMIC_RELAXED);
    const uint64_t n = ask ? ask : g_wt_frames && f3d && f3d >= g_wt_first ? g_wt_frames : 0;
    if (n) {
      // No return addresses: each cost several reads of title memory per wait, all through the copy gate this trace measures.
      const XnWtHost host = {NULL, rt_wt_describe, rt->title_base};
      if (!ask) { named = g_wt_path[0]; g_wt_frames = 0; }
      else named = false;                         // a script's recordings each get a file of their own
      g_wt_rt = rt;
      if (xnWtStart(&host)) {
        if (!named) {
          char rel[96];
          snprintf(rel, sizeof rel, "runs/waketrace-%d-%llu.bin", (int)getpid(), (unsigned long long)f3d);
          if (!xnRepoPath(g_wt_path, sizeof g_wt_path, rel)) snprintf(g_wt_path, sizeof g_wt_path, "%s", rel);
        }
        left = n;
        xnWtMark(XN_WT_PRESENT, fno, (uint32_t)f3d, 0, 0);
        rt_log("[WAKE_TRACE] f=%llu f3d=%llu recording %llu presents", (unsigned long long)fno, (unsigned long long)f3d, (unsigned long long)n);
      } else rt_log("[WAKE_TRACE] refused: the last recording is still being written");
    }
  }
  pthread_mutex_unlock(&mu);
}
