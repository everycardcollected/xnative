// The recorder behind xn_waketrace.h: one ring per thread, written by that thread only.
#include "xn_waketrace.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

_Static_assert(sizeof(XnWtEvent) == 64, "the file format");

typedef struct {
  uint32_t num;                     // 1 + its index
  uint32_t epoch;                   // the recording its contents belong to
  _Atomic uint64_t head;            // events ever written in this recording
  _Atomic uint32_t open_kind;       // a wait that has not ended yet
  uint32_t open_cpu;
  uint64_t open_t0, open_obj;
  uint32_t site[XN_WT_SITES];       // of the wait that is open
  uint64_t brief, brief_ns;         // waits too short to keep
  uint32_t port;                    // pthread_mach_thread_np: how a page fault names the thread
  bool described;
  const void *watch;                // the last cell GetCpuAddressX gave this thread
  _Atomic bool poll_open;           // the title watches a fence. The fields below are written before it is set
  uint32_t poll_at, poll_n, poll_cpu0, poll_cpu;
  uint64_t poll_cell, poll_want, poll_t0, poll_t1;
  XnWtThreadInfo info;
  XnWtEvent *ev;
} Ring;

static Ring *_Atomic g_ring[XN_WT_THREADS];
static _Atomic uint32_t g_nring, g_epoch, g_no_ring;
static _Atomic uint64_t g_dropped;
static _Atomic int g_state;         // 0 idle, 1 recording, 2 stopped and not written yet
static uint64_t g_t0, g_t1;
static XnWtHost g_host;
static _Thread_local Ring *t_ring;
static _Thread_local uint32_t t_no_ring;   // the recording in which this thread was counted as one without a ring

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static uint32_t cpu(void) { return (uint32_t)(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) >> XN_WT_CPU_SHIFT); }

static inline void put(Ring *r, const XnWtEvent *e) {
  const uint64_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
  r->ev[h & (XN_WT_EVENTS - 1)] = *e;
  atomic_store_explicit(&r->head, h + 1, memory_order_release);
}
static XnWtEvent poll_event(const Ring *r, uint32_t flags) {
  return (XnWtEvent){.t0 = r->poll_t0, .t1 = r->poll_t1, .obj = r->poll_cell, .type = XN_WT_WAIT, .kind = XN_WT_FENCE_POLL, .flags = (uint16_t)flags,
                     .aux = r->poll_cpu - r->poll_cpu0, .cpu = r->poll_cpu,
                     .site = {r->poll_at, r->poll_n, (uint32_t)r->poll_want, (uint32_t)(r->poll_want >> 32)}};
}
static void __attribute__((noinline)) poll_end(Ring *r) {
  const XnWtEvent e = poll_event(r, 0);
  put(r, &e);
  atomic_store_explicit(&r->poll_open, false, memory_order_relaxed);
}

// title: the caller is title code, and title memory may be read. Without that this takes no lock that memory code holds.
static Ring *ring_of(bool title) {
  Ring *r = t_ring;
  const uint32_t ep = atomic_load_explicit(&g_epoch, memory_order_relaxed);
  if (__builtin_expect(!r, 0)) {
    void *mem = MAP_FAILED;
    uint32_t i = atomic_load(&g_nring);
    while (i < XN_WT_THREADS && !atomic_compare_exchange_weak(&g_nring, &i, i + 1)) {}
    if (i < XN_WT_THREADS) mem = mmap(NULL, sizeof(XnWtEvent) * XN_WT_EVENTS, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    r = mem != MAP_FAILED ? calloc(1, sizeof *r) : NULL;
    if (!r) {
      atomic_fetch_add(&g_dropped, 1);
      if (t_no_ring != ep) { t_no_ring = ep; atomic_fetch_add(&g_no_ring, 1); }
      return NULL;
    }
    r->num = i + 1;
    r->port = pthread_mach_thread_np(pthread_self());
    r->ev = mem;                    // touched page by page, so a quiet thread costs little
    t_ring = r;
    atomic_store_explicit(&g_ring[i], r, memory_order_release);
  }
  if (__builtin_expect(r->epoch != ep, 0)) {
    atomic_store_explicit(&r->open_kind, 0, memory_order_relaxed);
    atomic_store_explicit(&r->head, 0, memory_order_relaxed);
    r->brief = r->brief_ns = 0;
    r->described = false;
    r->watch = NULL;
    atomic_store_explicit(&r->poll_open, false, memory_order_relaxed);
    memset(&r->info, 0, sizeof r->info);
    pthread_getname_np(pthread_self(), r->info.name, sizeof r->info.name);
    __atomic_store_n(&r->epoch, ep, __ATOMIC_RELEASE);
  }
  if (__builtin_expect(title && !r->described, 0)) {
    r->described = true;            // first: reading title memory may wait on the memory lock and come back here
    if (g_host.describe) g_host.describe(&r->info);
  }
  return r;
}

// For everything that records: a fence watch is over.
static Ring *ring(bool title) {
  Ring *r = ring_of(title);
  if (r && __builtin_expect(atomic_load_explicit(&r->poll_open, memory_order_relaxed), 0)) poll_end(r);
  return r;
}
static inline bool brief(Ring *r, uint64_t ns) {
  if (ns >= XN_WT_BRIEF_NS) return false;
  r->brief++;
  r->brief_ns += ns;
  return true;
}

static uint64_t op_begin(uint32_t kind, uint64_t obj) {
  const bool title = XN_WT_TITLE_KIND(kind);
  uint32_t site[XN_WT_SITES] = {0};
  Ring *r = ring(title);
  if (!r) return 1;
  // Before the ring is marked: reading title memory may itself wait for the memory lock and record that.
  if (title && g_host.sites) g_host.sites(site, XN_WT_SITES);
  memcpy(r->site, site, sizeof site);
  r->open_obj = obj;
  r->open_cpu = cpu();
  r->open_t0 = now();
  atomic_store_explicit(&r->open_kind, kind, memory_order_release);
  return r->open_t0;
}
static void op_end(uint64_t t0, uint32_t kind, uint64_t obj, const XnWtWaker *w, uint32_t flags) {
  const uint64_t t1 = now();
  const bool title = XN_WT_TITLE_KIND(kind);
  Ring *r = ring(title);
  if (!r) return;
  const uint32_t c = cpu();
  XnWtEvent e = {.t0 = t0, .t1 = t1, .obj = obj, .type = XN_WT_WAIT, .kind = (uint8_t)kind, .cpu = c};
  if (t0 < g_t0) {                  // blocked since before the recording
    e.t0 = g_t0;
    flags |= XN_WT_F_EARLY;
    if (title && g_host.sites) g_host.sites(e.site, XN_WT_SITES);
  } else {
    e.aux = c - r->open_cpu;
    memcpy(e.site, r->site, sizeof e.site);
  }
  e.flags = (uint16_t)flags;
  if (w && w->who && w->ns >= e.t0 && !(flags & XN_WT_F_TIMEOUT)) { e.wake_ns = w->ns; e.who = w->who; }
  if (kind < XN_WT_MEM_GATE || !brief(r, e.t1 - e.t0)) put(r, &e);
  atomic_store_explicit(&r->open_kind, 0, memory_order_relaxed);
}
static void op_signal(uint32_t kind, uint64_t obj, XnWtWaker *w) {
  const bool title = XN_WT_TITLE_KIND(kind);
  Ring *r = ring(title);
  const uint64_t t = now();
  *w = (XnWtWaker){t, r ? r->num : 0};
  if (!r || kind >= XN_WT_MEM_GATE) return;   // ours: the lock is held, so the stamp is all it costs
  XnWtEvent e = {.t0 = t, .t1 = t, .obj = obj, .type = XN_WT_SIGNAL, .kind = (uint8_t)kind, .cpu = cpu()};
  if (title && g_host.sites) g_host.sites(e.site, 1);   // which title code ended the wait
  put(r, &e);
}
static void op_mark(uint32_t type, uint64_t obj, uint32_t aux, uint64_t t0, uint64_t t1) {
  Ring *r = ring(type == XN_WT_PRESENT);
  const uint64_t t = now();
  if (!r) return;
  if (type == XN_WT_FAULT && t0 < g_t0) t0 = g_t0;
  put(r, &(XnWtEvent){.t0 = t0 ? t0 : t, .t1 = t0 ? t1 : t, .obj = obj, .wake_ns = t, .type = (uint8_t)type, .aux = aux, .cpu = cpu()});
}
static void op_release(uint64_t ticket, const void *cell, uint64_t value) {
  Ring *r = ring(false);
  if (!r) return;
  const uint64_t t = now(), c = (uint64_t)(uintptr_t)cell;
  put(r, &(XnWtEvent){.t0 = t, .t1 = t, .obj = ticket, .wake_ns = t, .type = XN_WT_DUE, .cpu = cpu(),
                      .site = {(uint32_t)c, (uint32_t)(c >> 32), (uint32_t)value, (uint32_t)(value >> 32)}});
}
static void op_watch(const void *cell) {
  Ring *r = ring_of(false);
  if (r) r->watch = cell;
}
enum { RBX = 3, RSP, RBP, RSI, RDI, R12 = 12, R13, R14, R15, POLL_REACHED = 0x10a330, POLL_SPIN = 0x4fb0c27, POLL_SLEEP = 0x4fb0d93 };
static bool op_poll(const uint64_t g[16], uint32_t ms) {
  const uint64_t reached = g_host.title + POLL_REACHED;
  const uint32_t at = !g_host.title || g[R12] != reached || g[R14] ? 0
                      : ms == 0 && g[RBP] == reached && g[R13] == 1ull << 55 && g[R15] == g[RSP] + 0x28 ? POLL_SPIN
                      : ms == 1 && g[RBX] == g[RSP] + 0x28 ? POLL_SLEEP : 0;
  Ring *r = ring_of(false);
  if (!r) return false;
  const bool open = atomic_load_explicit(&r->poll_open, memory_order_relaxed);
  if (open && r->poll_at == at && r->poll_want == g[RSI] && r->poll_cell == ((uint64_t)(uintptr_t)r->watch == g[RDI] ? g[RDI] : 0)) {
    r->poll_n++;
    return true;
  }
  if (open) poll_end(r);
  if (!at) return false;
  r->poll_at = at;
  r->poll_n = 1;
  r->poll_want = g[RSI];
  r->poll_cell = (uint64_t)(uintptr_t)r->watch == g[RDI] ? g[RDI] : 0;
  r->poll_cpu0 = r->poll_cpu = cpu();
  r->poll_t0 = r->poll_t1 = now();
  atomic_store_explicit(&r->poll_open, true, memory_order_release);
  return true;
}
static void op_polled(void) {
  Ring *r = t_ring;
  if (!r || !atomic_load_explicit(&r->poll_open, memory_order_relaxed) || r->epoch != atomic_load_explicit(&g_epoch, memory_order_relaxed)) return;
  r->poll_t1 = now();
  r->poll_cpu = cpu();
}
static const XnWtOps k_ops = {op_begin, op_end, op_signal, op_mark, op_release, op_watch, op_poll, op_polled};

bool xnWtStart(const XnWtHost *h) {
  int idle = 0;
  if (!atomic_compare_exchange_strong(&g_state, &idle, 1)) return false;
  g_host = h ? *h : (XnWtHost){0};
  atomic_store(&g_dropped, 0);
  atomic_store(&g_no_ring, 0);
  g_t0 = now();
  g_t1 = 0;
  atomic_fetch_add(&g_epoch, 1);
  atomic_store_explicit(&g_xn_wt, &k_ops, memory_order_release);
  return true;
}
void xnWtStop(void) {
  int on = 1;
  atomic_store_explicit(&g_xn_wt, NULL, memory_order_release);
  g_t1 = now();
  atomic_compare_exchange_strong(&g_state, &on, 2);
}

// File: Head, then per thread a Part and its events, oldest first. Little endian, no padding surprises: all fields fixed.
typedef struct { char magic[8]; uint32_t version, event_size, threads, no_ring; uint64_t t0, t1, dropped; } Head;
typedef struct {
  uint32_t num, tid, entry, open_kind;
  uint64_t written, kept, open_t0, open_obj;
  uint32_t open_site[XN_WT_SITES];
  char name[32];
  uint32_t port, open_cpu;
  uint64_t brief, brief_ns;
} Part;
_Static_assert(sizeof(Head) == 48 && sizeof(Part) == 120, "the file format");

bool xnWtWrite(const char *path, XnWtTotals *out) {
  if (atomic_load(&g_state) != 2) return false;
  usleep(50000);                    // events that were being written when it stopped
  FILE *fp = fopen(path, "wb");
  uint32_t nr = atomic_load(&g_nring);
  const uint32_t ep = atomic_load(&g_epoch);
  XnWtTotals n = {.dropped = atomic_load(&g_dropped), .no_ring = atomic_load(&g_no_ring)};
  bool ok = fp != NULL;
  Head hd = {{'X', 'N', 'W', 'A', 'K', 'E', '1', 0}, 2, sizeof(XnWtEvent), 0, n.no_ring, g_t0, g_t1, n.dropped};
  if (ok) ok = fwrite(&hd, sizeof hd, 1, fp) == 1;
  XnWtEvent *buf = ok ? malloc(sizeof(XnWtEvent) * XN_WT_EVENTS) : NULL;
  ok = ok && buf;
  for (uint32_t i = 0; ok && i < nr; i++) {
    Ring *r = atomic_load_explicit(&g_ring[i], memory_order_acquire);
    if (!r || __atomic_load_n(&r->epoch, __ATOMIC_ACQUIRE) != ep) continue;
    const uint64_t h = atomic_load_explicit(&r->head, memory_order_acquire);
    uint64_t from = h > XN_WT_EVENTS ? h - XN_WT_EVENTS : 0;
    for (uint64_t k = from; k < h; k++) buf[k - from] = r->ev[k & (XN_WT_EVENTS - 1)];
    // A straggler may have written over the oldest while they were copied: those are lost, not wrong.
    const uint64_t h2 = atomic_load_explicit(&r->head, memory_order_acquire);
    const uint64_t safe = h2 != h && h2 + 1 > XN_WT_EVENTS ? h2 + 1 - XN_WT_EVENTS : 0, first = safe > from ? (safe < h ? safe : h) : from;
    Part p = {.num = r->num, .tid = r->info.tid, .entry = r->info.entry, .written = h, .kept = h - first,
              .open_kind = atomic_load_explicit(&r->open_kind, memory_order_acquire), .port = r->port, .brief = r->brief, .brief_ns = r->brief_ns};
    if (p.open_kind) { p.open_t0 = r->open_t0; p.open_obj = r->open_obj; p.open_cpu = r->open_cpu; memcpy(p.open_site, r->site, sizeof p.open_site); }
    memcpy(p.name, r->info.name, sizeof p.name);
    const bool cut = atomic_load_explicit(&r->poll_open, memory_order_acquire);
    const XnWtEvent open = poll_event(r, XN_WT_F_CUT);
    p.kept += cut;
    p.written += cut;
    ok = fwrite(&p, sizeof p, 1, fp) == 1 && fwrite(buf + (first - from), sizeof *buf, (size_t)(p.kept - cut), fp) == p.kept - cut &&
         (!cut || fwrite(&open, sizeof open, 1, fp) == 1);
    n.events += p.kept;
    n.lost += p.written - p.kept;
    n.brief += p.brief;
    n.threads++;
  }
  hd.threads = n.threads;
  if (ok) ok = !fseek(fp, 0, SEEK_SET) && fwrite(&hd, sizeof hd, 1, fp) == 1;
  if (fp && fclose(fp)) ok = false;
  free(buf);
  if (out) *out = n;
  atomic_store(&g_state, 0);
  return ok;
}
