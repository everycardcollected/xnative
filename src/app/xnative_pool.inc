// On Series X only (never tried on Series S): the unused part of the game's streaming pool stays off the residency list, so it takes no memory.
// Included once by xnative_run.m. The queue logic is xn_pool.h, the listing mem_list.h.
// The game maps its whole pool at one address range at start (the "pool view", +0x71bfaa8) and hands pages out of a queue. A GPU mapping lists the
// page's whole 64 MiB extent, so that one mapping would make all of it resident. Here
// - the view keeps its CPU mapping (the game's mapping requests look pages up there) but gets its GPU mapping block by block, when a block joins the
// queue;
// - the queue starts empty; a batch that needs more pages than it holds first gets blocks added;
// - a worker lists the next blocks early. A block it did not reach in time is listed by the next submit before that takes the memory lock, so no game
// thread waits for a listing.
// Pool size and "bytes reserved", from which the game chooses detail, are not touched.
#include "xn_pool.h"
#include "xn_pool_view.h"
#include <sys/mman.h>

enum { POOL_LOCK = 0x71bfad8, POOL_LINKS = 0x71bfcd0, POOL_QUEUE = 0x71bfcd8, POOL_VIEW = 0x71bfaa8, POOL_BYTES = 0x71bfac8,
       POOL_FN = 0xf2c460, POOL_FN_BODY = 0xf2c470, POOL_FN_LOCK = 0x4b40, POOL_FN_UNLOCK = 0x4d9dab0 };
static struct {
  int armed;                 // hooked; before the game starts
  _Atomic int live;          // the view was mapped and p is filled in
  _Atomic int broken;        // the queue was not as expected: everything as without the switch
  _Atomic int started;       // the queue was emptied; written under the game's pool lock
  XnPool p;
  uint32_t *pages;           // our page behind each queue entry
  uint64_t view;
  pthread_t worker;
  int have_worker, stop;     // stop: under mu
  pthread_mutex_t mu;
  pthread_cond_t cv;
  _Atomic uint64_t batches, io_errors, view_maps;   // view_maps: address checks our own mappings of the view cause, one per GiB
  uint32_t noted;            // the worker's: uses of the view already logged
} g_pool = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static int rt_gpu_map_range_async(XnRuntime *rt, uint64_t va, const uint32_t *pages, uint32_t n);

// The first uses of the view, soon after each. "never added" is the one that would read zeros: every other page has its
// GPU mapping, queued before the page could be handed out. Whether the page was with the game is read from the game's queue
// when the line is written, up to 0.1 s after the use, without the game's lock; "?" when the queue moved meanwhile.
static int pool_in_queue(XnRuntime *rt, uint32_t page) {   // 1, 0, or -1 for not known
  HostRt *h = m30GlueHostRt(rt->glue);
  const uint32_t words = g_pool.p.pages / 3 + 1;
  uint64_t links = 0, *w = malloc(8ull * words);
  int in = -1;
  for (int t = 0; w && t < 8 && in < 0; t++) {
    XnPoolQ a = {0}, b = {0};
    if (hostRead(h, rt->title_base + POOL_QUEUE, &a, sizeof a) || hostRead(h, rt->title_base + POOL_LINKS, &links, 8) || !links ||
        hostRead(h, links, w, 8ull * words) || hostRead(h, rt->title_base + POOL_QUEUE, &b, sizeof b)) break;
    if (!memcmp(&a, &b, sizeof a)) in = xnPoolQueued(&a, w, g_pool.p.pages, page);
  }
  free(w);
  return in;
}
static void rt_pool_uses(XnRuntime *rt) {
  static const char *const kind[XN_PV_KINDS] = {"command", "placed resource", "buffer descriptor", "root address"};
  for (; g_pool.noted < XN_PV_NOTES; g_pool.noted++) {
    XnPoolViewNote *u = &g_xn_pool_view_note[g_pool.noted];
    if (!atomic_load_explicit(&u->ready, memory_order_acquire)) return;
    const uint32_t first = (uint32_t)((u->va - g_pool.view) / MEM_PAGE);
    const uint64_t last = (u->va + (u->bytes ? u->bytes : 1) - 1 - g_pool.view) / MEM_PAGE;
    const int in = pool_in_queue(rt, first);
    Dl_info at = {0};
    const int named = dladdr(u->caller, &at) && at.dli_sname;
    rt_log("[POOL USE] #%u %s 0x%llx+0x%llx pages %u..%llu, %u added then: %s; first page %s; from %s+0x%llx", g_pool.noted, kind[u->kind],
           (unsigned long long)u->va, (unsigned long long)u->bytes, first, (unsigned long long)last, u->added,
           last < u->added ? "all mapped" : first < u->added ? "ITS END WAS NEVER ADDED (zeros)" : "NEVER ADDED (zeros)",
           in < 0 ? "?" : first >= u->added ? "never handed out" : in ? "in the free queue" : "handed out", named ? at.dli_sname : "",
           (unsigned long long)((uintptr_t)u->caller - (named ? (uintptr_t)at.dli_saddr : 0)));
  }
}
// How much memory stands behind the pool pages [from, to): their heaps exist, but a heap that nobody touched or listed should have
// none. The pages in use are the control: they must show theirs.
static uint32_t pool_present_mib(XnRuntime *rt, uint32_t from, uint32_t to) {
  uint64_t n = 0;
  for (uint32_t i = from, k; i < to; i = k) {
    char v[256 * (MEM_PAGE / 16384)];
    const char *at = memPageBytes(rt->mem, g_pool.pages[i]);
    for (k = i + 1; k < to && k - i < 256 && at && memPageBytes(rt->mem, g_pool.pages[k]) == at + (uint64_t)(k - i) * MEM_PAGE; k++) {}
    const uint32_t parts = (k - i) * (MEM_PAGE / 16384);
    if (at && !mincore((void *)(uintptr_t)at, (size_t)(k - i) * MEM_PAGE, v)) for (uint32_t j = 0; j < parts; j++) n += (v[j] & (MINCORE_INCORE | MINCORE_PAGED_OUT)) != 0;
  }
  return (uint32_t)(n / 64);
}

// Once a second. used: pages the game has out of its queue now; peak: the most, a running batch counted whole.
static void rt_pool_line(XnRuntime *rt) {
  const XnPool *p = &g_pool.p;
  XnPoolQ q = {0};
  uint64_t locked = 0, ns = 0;
  if (!g_pool.started || atomic_load(&g_pool.broken)) return;
  if (hostRead(m30GlueHostRt(rt->glue), rt->title_base + POOL_QUEUE, &q, sizeof q)) return;
  memGpuListStats(rt->mem, &locked, &ns);
  const uint32_t added = atomic_load(&p->added_pages);
  rt_log("[POOL 1S] MiB: listed=%u used=%u peak=%u of %u; late=%u listed_under_lock=%llu view_uses=%llu view_maps=%llu", xnPoolListedPages(p) / 16,
         (added >= q.free ? added - q.free : 0) / 16, atomic_load(&p->peak) / 16, p->pages / 16, atomic_load(&p->late),
         (unsigned long long)locked, (unsigned long long)atomic_load(&g_xn_pool_view_uses), (unsigned long long)atomic_load(&g_xn_pool_view_maps));
}

static void rt_stay_line(void);
static void rt_edit_wait_line(XnRuntime *rt);   // xnative_run.m
static void *rt_pool_worker(void *arg) {
  XnRuntime *rt = arg;
  pthread_setname_np("xn.pool");
  uint64_t line = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  pthread_mutex_lock(&g_pool.mu);
  while (!g_pool.stop) {
    if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - line >= 1000000000ull) {
      line = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
      pthread_mutex_unlock(&g_pool.mu);
      rt_pool_line(rt);
      rt_stay_line();
      rt_edit_wait_line(rt);
      pthread_mutex_lock(&g_pool.mu);
      continue;   // stop may have come meanwhile
    }
    if (g_pool.noted < XN_PV_NOTES && atomic_load_explicit(&g_xn_pool_view_note[g_pool.noted].ready, memory_order_acquire)) {
      pthread_mutex_unlock(&g_pool.mu);
      rt_pool_uses(rt);
      pthread_mutex_lock(&g_pool.mu);
      continue;
    }
    const uint32_t i = xnPoolToPrepare(&g_pool.p);
    if (i == XN_POOL_NONE) { pthread_cond_timedwait_relative_np(&g_pool.cv, &g_pool.mu, &(struct timespec){.tv_nsec = 100000000}); continue; }
    pthread_mutex_unlock(&g_pool.mu);
    (void)memGpuListExtent(rt->mem, g_pool.p.block[i].ext);
    atomic_store_explicit(&g_pool.p.block[i].listed, 1, memory_order_release);
    pthread_mutex_lock(&g_pool.mu);
  }
  pthread_mutex_unlock(&g_pool.mu);
  return NULL;
}
static void rt_pool_wake(void) {
  pthread_mutex_lock(&g_pool.mu);
  pthread_cond_signal(&g_pool.cv);
  pthread_mutex_unlock(&g_pool.mu);
}
static void rt_pool_stop(void) {   // before the Mem goes
  if (!g_pool.have_worker) return;
  pthread_mutex_lock(&g_pool.mu);
  g_pool.stop = 1;
  pthread_cond_signal(&g_pool.cv);
  pthread_mutex_unlock(&g_pool.mu);
  pthread_join(g_pool.worker, NULL);
  g_pool.have_worker = 0;
}

// rt_phys_map, after the CPU mapping. 1: this is the pool view; its GPU mapping comes later, block by block.
static int rt_pool_view_mapped(XnRuntime *rt, uint64_t va, const uint32_t *pages, uint32_t n) {
  if (__builtin_expect(!g_pool.armed, 1) || !pages || atomic_load(&g_pool.live) || atomic_load(&g_pool.broken)) return 0;
  uint64_t view = 0, bytes = 0;
  HostRt *h = m30GlueHostRt(rt->glue);
  if (hostRead(h, rt->title_base + POOL_VIEW, &view, 8) || hostRead(h, rt->title_base + POOL_BYTES, &bytes, 8) || view != va || !n || bytes >> 16 != n) return 0;
  const uint32_t ep = memGpuExtentPages(rt->mem);
  for (uint32_t i = 0; i < n; i++) if (pages[i] == MEM_NONE) return 0;
  uint32_t *copy = malloc(n * sizeof *copy);
  if (!copy || !xnPoolInit(&g_pool.p, pages, n, ep)) { free(copy); rt_log("[POOL] not used: %u pages could not be laid out", n); return 0; }
  memcpy(copy, pages, n * sizeof *copy);
  g_pool.pages = copy;
  g_pool.view = va;
  uint32_t whole = 0;
  for (uint32_t i = 0; i < g_pool.p.blocks; i++)   // an extent shared with other memory may be listed for that instead
    if (g_pool.p.block[i].n == ep) { memGpuWatchExtent(rt->mem, g_pool.p.block[i].ext); whole++; }
  if (pthread_create(&g_pool.worker, NULL, rt_pool_worker, rt)) {
    rt_log("[POOL] no worker thread: every block will be late");
  } else g_pool.have_worker = 1;
  atomic_store(&g_xn_pool_view_lo, va);
  atomic_store(&g_xn_pool_view_hi, va + (uint64_t)n * MEM_PAGE);
  atomic_store(&g_pool.live, 1);
  rt_log("[POOL] on demand: view 0x%llx, %u pages (%u MiB) in %u blocks, %u of them whole extents of %u pages", (unsigned long long)va, n,
         n / 16, g_pool.p.blocks, whole, ep);
  return 1;
}

static void rt_pool_view_gpu(XnRuntime *rt, uint32_t first, uint32_t n) {
  if (!n) return;
  atomic_fetch_add(&g_pool.view_maps, (n + 16383ull) / 16384);
  int cap_h = rt_cap_v2_submit_enter(rt);
  if (rt_gpu_map_range_async(rt, g_pool.view + (uint64_t)first * MEM_PAGE, g_pool.pages + first, n)) atomic_fetch_add(&g_pool.io_errors, 1);
  uint32_t was = atomic_load(&g_xn_pool_view_added);
  while (was < first + n && !atomic_compare_exchange_weak(&g_xn_pool_view_added, &was, first + n)) {}
  rt_cap_v2_submit_leave(rt, cap_h);
}

// The links: 21 bits per page, three to a word.
typedef struct { HostRt *h; uint64_t links; } PoolLinks;
static void pool_set_next(void *ctx, uint32_t page, uint32_t next) {
  const PoolLinks *l = ctx;
  const uint64_t at = l->links + 8ull * (page / 3);
  const uint32_t sh = page % 3 * 21;
  uint64_t w = 0;
  if (hostRead(l->h, at, &w, 8)) { atomic_fetch_add(&g_pool.io_errors, 1); return; }
  w = (w & ~((uint64_t)XN_POOL_END << sh)) | (uint64_t)next << sh;
  if (hostWrite(l->h, at, &w, 8)) atomic_fetch_add(&g_pool.io_errors, 1);
}
static void pool_late(void *ctx, uint32_t ext) { memGpuListLate(((XnRuntime *)ctx)->mem, ext); }

#include "xnative_stay.inc"

// +0xf2c460(batch): takes and returns pool pages for one batch, then maps them. Its own body is run unchanged. The pool
// lock is held only around our part: the body maps pages after its own unlock, and must not do that under the lock.
#include "xnative_freed.inc"
static void dyn_pool_batch(cpu_ctx *ctx, void *user) {
  XnRuntime *rt = user;
  HostRt *h = m30GlueHostRt(rt->glue);
  const uint64_t batch = cpu_ctx_gpr(ctx)[CPU_RCX], body = rt->title_base + POOL_FN_BODY, lock = rt->title_base + POOL_LOCK;
  uint64_t range[2] = {0};
  if (!hostRead(h, batch, range, sizeof range) && range[0] == range[1]) return;   // the short check it begins with
  rt_freed_batch(rt, h, range[0], range[1]);
  if (g_stay.on && rt_stay_batch(rt, batch, range[0], range[1])) return;
  uint32_t need = 0, first = 0, more = 0;
  if (atomic_load(&g_pool.live) && !atomic_load(&g_pool.broken)) {
    const uint64_t bytes = range[1] - range[0];
    uint32_t stack[256], *cmd = bytes <= sizeof stack ? stack : malloc(bytes);
    if (!cmd || hostRead(h, range[0], cmd, bytes)) atomic_fetch_add(&g_pool.io_errors, 1);
    else need = (uint32_t)xnPoolTakes(cmd, bytes / 4);
    if (cmd != stack) free(cmd);
    if (need && !rt_cpu_call(rt, h, rt->title_base + POOL_FN_LOCK, &lock, 1, NULL)) {
      XnPoolQ q;
      PoolLinks l = {h, 0};
      int bad = hostRead(h, rt->title_base + POOL_QUEUE, &q, sizeof q) || hostRead(h, rt->title_base + POOL_LINKS, &l.links, 8) || !l.links;
      if (!bad && !g_pool.started) bad = !(g_pool.started = xnPoolStart(&g_pool.p, &q));
      if (!bad) {
        more = xnPoolReserveView(&g_pool.p, &q, &(XnPoolLinks){&l, pool_set_next}, need, pool_late, rt, &first);
        if (hostWrite(h, rt->title_base + POOL_QUEUE, &q, sizeof q)) atomic_fetch_add(&g_pool.io_errors, 1);
      } else if (!g_pool.started && !atomic_exchange(&g_pool.broken, 1)) {   // nothing was changed yet: the game's full queue stands
        need = 0;
        first = 0, more = g_pool.p.pages;
        rt_log("[POOL] not used: the queue is not as the game's start leaves it (front %u, back %u, free %u)", q.front, q.back, q.free);
      } else {
        need = 0;
        atomic_fetch_add(&g_pool.io_errors, 1);
      }
      (void)rt_cpu_call(rt, h, rt->title_base + POOL_FN_UNLOCK, &lock, 1, NULL);
    } else need = 0;
  }
  // Queued before the body maps any page of these blocks, so a page in use has its two GPU addresses, as always.
  rt_pool_view_gpu(rt, first, more);
  if (need) rt_pool_wake();
  (void)rt_cpu_call(rt, h, body, &batch, 1, NULL);
  if (need) xnPoolTaken(&g_pool.p, need);
  atomic_fetch_add_explicit(&g_pool.batches, 1, memory_order_relaxed);
}

static void rt_pool_report(XnRuntime *rt, const char *why) {
  const int look = strcmp(why, "hb") != 0;            // the look at the memory takes 0.1 s: not in the report every few seconds
  char behind[96] = "not looked at";
  if (!atomic_load(&g_pool.live)) return;
  const XnPool *p = &g_pool.p;
  XnPoolQ q = {0};
  uint64_t locked = 0, ns = 0;
  (void)hostRead(m30GlueHostRt(rt->glue), rt->title_base + POOL_QUEUE, &q, sizeof q);
  memGpuListStats(rt->mem, &locked, &ns);
  const uint32_t pages = atomic_load(&p->added_pages);
  if (look) snprintf(behind, sizeof behind, "added=%u of %u, not_added=%u of %u", pool_present_mib(rt, 0, pages), pages / 16, pool_present_mib(rt, pages, p->pages), (p->pages - pages) / 16);
  rt_log("[POOL %s] added=%u/%u blocks (%u of %u pages) prepared=%u late=%u listed_under_lock=%llu taken=%u peak=%u largest_batch=%u "
         "view_uses=%llu (command %llu, placed %llu, descriptor %llu, root %llu) view_maps=%llu (ours %llu) "
         "memory_behind_MiB: %s longest_listing_ms=%.1f batches=%llu errors=%llu%s", why, atomic_load(&p->added), p->blocks, pages,
         p->pages, xnPoolPrepared(p), atomic_load(&p->late), (unsigned long long)locked, pages >= q.free ? pages - q.free : 0,
         atomic_load(&p->peak), atomic_load(&p->largest), (unsigned long long)atomic_load(&g_xn_pool_view_uses),
         (unsigned long long)atomic_load(&g_xn_pool_view_kind[XN_PV_COMMAND]), (unsigned long long)atomic_load(&g_xn_pool_view_kind[XN_PV_PLACED]),
         (unsigned long long)atomic_load(&g_xn_pool_view_kind[XN_PV_DESC]), (unsigned long long)atomic_load(&g_xn_pool_view_kind[XN_PV_ROOT]),
         (unsigned long long)atomic_load(&g_xn_pool_view_maps), (unsigned long long)atomic_load(&g_pool.view_maps),
         behind, (double)ns / 1e6, (unsigned long long)atomic_load(&g_pool.batches),
         (unsigned long long)atomic_load(&g_pool.io_errors), atomic_load(&g_pool.broken) ? " NOT USED" : "");
}

static void rt_pool_install(XnRuntime *rt) {
  if (!g_xn_config.pool_on_demand) return;
  static const struct { uint32_t rva; const char *b; uint32_t n; } sig[] = {
    {0xf2c460, "\x48\x8b\x41\x08\x48\x3b\x01\x0f\x85\x03\x00\x00\x00\xc3", 14},                                    // the short check
    {0xf2c470, "\x55\x41\x57\x41\x56\x41\x55\x41\x54\x56\x57\x53\x48\x83\xec\x68\x48\x8d\x6c\x24\x60\x8b\x79\x18", 24},
    {0xf2c5c2, "\x48\x83\xec\x20\x48\x8d\x0d\x0b\x35\x29\x06\xe8\x6e\x85\x0d\xff\x48\x83\xc4\x20\x49\x8b\x55\x00", 24},  // its lock
    {0xf2c610, "\x8b\x0a\x89\xc8\xc1\xe8\x1d\x83\xf8\x05\x0f\x87\x30\x04\x00\x00\x41\xb8\x08\x15\x00\x00\x0f\xb6\xd9", 25},  // a command
    {0xf2cb7c, "\x48\x83\xec\x20\x48\x8d\x0d\x51\x2f\x29\x06\xe8\x24\x0f\xe7\x03", 16},                              // its unlock
    {0xe88f0, "\x41\x56\x56\x57\x53\x48\x83\xec\x28\x48\x8d\x4a\x38\x48\x89\xd6\xe8\x5b\x3b\xe4\x00", 21},          // its caller
    {0x4b40, "\x41\x57\x41\x56\x56\x57\x55\x53\x48\x83\xec\x28\x8b\x69\x1c\x48\x8b\x19", 18},                        // lock
    {0x4d9dab0, "\x48\x8b\x01\xff\x49\x10\x75\x2a\x49\xb8\x00\x00\x00\x00\xff\xff\xff\xff", 18},                      // unlock
    {0x1e6c472, "\x31\xc9\x89\xca\x41\xb8\xab\xaa\xaa\xaa\x89\x35\x5e\x38\x35\x05", 16},                              // the end of the pool's start
  };
  for (size_t i = 0; i < sizeof sig / sizeof *sig; i++)
    if (!scale_signature(rt, sig[i].rva, sig[i].b, sig[i].n)) { rt_log("[POOL] signature mismatch at +0x%x, not installed", sig[i].rva); return; }
  if (!memGpuExtentPages(rt->mem)) { rt_log("[POOL] GPU memory is not held in extents (XNATIVE_MEM_DECOUPLE), not installed"); return; }
  if (cpu_aot_add_thunk2(rt->aot, rt->title_base + POOL_FN, dyn_pool_batch, rt) != CPU_OK) { rt_log("[POOL] the hook was refused, not installed"); return; }
  g_pool.armed = 1;
  rt_log("[POOL] armed: the pool's memory is listed as the game uses it");
  rt_stay_install(rt);
}
