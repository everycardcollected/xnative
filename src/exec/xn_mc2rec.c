// xn_mc2rec.c: event recorder (see include/xn_mc2rec.h).
// Ring: 1 << log2 slots of 64 bytes (an 8-byte sequence word + 56 payload bytes). A record takes ceil((16 + len) / 56) consecutive slots
// (at most 8). Producers claim slots with a CAS on `head`, Vyukov style: position p is free when seq[p] == p, published when seq[p] == p
// + 1, and released by the writer with seq[p] = p + cap. Slots are released in order, so position h + n - 1 free means h .. h + n - 1 are
// all free. A producer that finds the ring full drops its record and counts it; it never waits (with XNREC_START_LOSSLESS it waits for
// the drain thread instead).
#include "xn_mc2rec.h"
#include "exec.h"
#include "mem.h"

#include <errno.h>
#include <fcntl.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

_Atomic int g_xnrec_on = 0;
_Atomic int g_xnrec_observe = 0;
_Atomic int g_xnrec_pa = 0;
_Atomic int g_xnrec_game = 0;
_Thread_local uint8_t g_xnrec_reason = XNREC_R_OTHER;

enum { SLOT_DATA = XNREC_SLOT_DATA, MAX_SLOTS = 8, WBUF = 4u << 20 };
_Static_assert(16 + XNREC_MAX_PAYLOAD == SLOT_DATA * MAX_SLOTS, "max record fills max slots");

typedef struct {
  _Atomic uint64_t seq;
  uint8_t data[SLOT_DATA];
} Slot;
_Static_assert(sizeof(Slot) == 64, "Slot");

static struct {
  Slot *ring;
  uint64_t cap, mask;
  _Alignas(64) _Atomic uint64_t head;
  _Alignas(64) uint64_t tail;               // writer thread only
  _Atomic uint64_t produced, dropped, tok, emit_sampled, emit_ns, ops_calls, ops_ns, bytes, hwm;
  pthread_mutex_t mu;                       // start/stop only
  pthread_t writer;
  int fd, started, desc_manual;
  _Atomic int stop, paused;
  uint8_t *wbuf;
  size_t wlen;
  uint64_t t0, last_dropped_seen;
  int lossless;
  _Alignas(64) _Atomic uint32_t rel_epoch;  // bumped after each drain pass that released slots; lossless producers wait on it
  _Atomic uint32_t rel_waiters;
  _Atomic uint64_t lossless_timeouts, lossless_waits_bounded;
} R = {.mu = PTHREAD_MUTEX_INITIALIZER, .fd = -1};

uint64_t xnrecNowNs(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
uint64_t xnrecToken(void) { return atomic_fetch_add_explicit(&R.tok, 1, memory_order_relaxed) + 1; }

static uint32_t my_tid(void) { return (uint32_t)pthread_mach_thread_np(pthread_self()); }

static void count_drop(void) { atomic_fetch_add_explicit(&R.dropped, 1, memory_order_relaxed); }
// max_wait_ns (lossless only): how long a producer waits for ring space in all; past it the record is dropped and
// counted (a DROP record follows: the trace is INCOMPLETE) and lossless_timeouts counts it. UINT64_MAX: no bound.
static int emit_impl(uint16_t type, const void *payload, uint32_t len, uint64_t max_wait_ns) {
  if (!xnrecOn()) return 0;
  if (len > XNREC_MAX_PAYLOAD) { count_drop(); return 0; }
  const uint64_t t = xnrecNowNs();
  const uint32_t total = 16u + len, n = (total + SLOT_DATA - 1) / SLOT_DATA;
  uint64_t h = atomic_load_explicit(&R.head, memory_order_relaxed);
  for (;;) {
    const uint64_t last = h + n - 1;
    const uint64_t s = atomic_load_explicit(&R.ring[last & R.mask].seq, memory_order_acquire);
    const int64_t dif = (int64_t)(s - last);
    if (dif == 0) {
      if (atomic_compare_exchange_weak_explicit(&R.head, &h, h + n, memory_order_relaxed, memory_order_relaxed)) break;
    } else if (dif < 0) {
      // full: the writer has not released this lap's slot yet
      if (!R.lossless || !xnrecOn()) { count_drop(); return 0; }
      // A bounded producer (xnrecEmitWithin: mem's map records, emitted under mem's lock) gives up at its bound instead of waiting for
      // ever.
      if (max_wait_ns != UINT64_MAX && xnrecNowNs() - t >= max_wait_ns) {
        atomic_fetch_add_explicit(&R.lossless_timeouts, 1, memory_order_relaxed);
        count_drop();
        return 0;
      }
      // Lossless: wait for the drain thread's next pass. The drain's file wait is on write(2) only; but in DESCRANGE=hook its whole-heap
      // check reads guest memory through mem (copyTry takes mem's lock), so a producer holding mem's lock must use the bound.
      if (max_wait_ns != UINT64_MAX) atomic_fetch_add_explicit(&R.lossless_waits_bounded, 1, memory_order_relaxed);
      const uint32_t ep = atomic_load_explicit(&R.rel_epoch, memory_order_acquire);
      atomic_fetch_add_explicit(&R.rel_waiters, 1, memory_order_acq_rel);
      if (atomic_load_explicit(&R.ring[last & R.mask].seq, memory_order_acquire) == s)
        os_sync_wait_on_address_with_timeout((void *)&R.rel_epoch, ep, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, 2000000ull);
      atomic_fetch_sub_explicit(&R.rel_waiters, 1, memory_order_acq_rel);
      h = atomic_load_explicit(&R.head, memory_order_relaxed);
    } else {
      h = atomic_load_explicit(&R.head, memory_order_relaxed);
    }
  }
  uint8_t rec[SLOT_DATA * MAX_SLOTS];
  XnrecHdr hd = {type, (uint16_t)len, my_tid(), t};
  memcpy(rec, &hd, sizeof hd);
  if (len) memcpy(rec + 16, payload, len);
  for (uint32_t k = 0; k < n; k++) {
    Slot *sl = &R.ring[(h + k) & R.mask];
    const uint32_t off = k * SLOT_DATA, cnt = total - off < SLOT_DATA ? total - off : SLOT_DATA;
    memcpy(sl->data, rec + off, cnt);
    atomic_store_explicit(&sl->seq, h + k + 1, memory_order_release);
  }
  atomic_fetch_add_explicit(&R.produced, 1, memory_order_relaxed);
  if ((h & 63u) == 0) {
    atomic_fetch_add_explicit(&R.emit_sampled, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&R.emit_ns, xnrecNowNs() - t, memory_order_relaxed);
  }
  return 1;
}
int xnrecEmit(uint16_t type, const void *payload, uint32_t len) { return emit_impl(type, payload, len, UINT64_MAX); }
int xnrecEmitWithin(uint16_t type, const void *payload, uint32_t len, uint64_t max_wait_ns) { return emit_impl(type, payload, len, max_wait_ns); }

// The drain thread (xn.mc2rec) never writes the file. A full or due buffer is handed to the file thread (xn.mc2recf, the only writer) and
// drain goes on in a fresh one. Bounded: with FQ_MAX bytes queued the hand-off waits for the file thread.
typedef struct WNode { struct WNode *next; size_t len; uint8_t b[]; } WNode;
enum { FQ_MAX = 16u * WBUF };
static struct {
  pthread_mutex_t mu; pthread_cond_t cv;
  WNode *head, *tail, *free, *cur;   // cur: the drain thread's buffer (R.wbuf = cur->b)
  uint64_t queued; int stop, on;
  pthread_t th;
  _Atomic uint64_t handoffs;
} F = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
static WNode *wnode_new(void) {
  WNode *n = malloc(sizeof *n + WBUF);
  if (!n) abort();
  n->next = NULL; n->len = 0;
  return n;
}
static void wflush(void) {
  if (!R.wlen) return;
  WNode *c = F.cur;
  c->len = R.wlen;
  c->next = NULL;
  pthread_mutex_lock(&F.mu);
  while (F.queued >= FQ_MAX && F.on) pthread_cond_wait(&F.cv, &F.mu);
  if (F.tail) F.tail->next = c; else F.head = c;
  F.tail = c;
  F.queued += c->len;
  WNode *n = F.free;
  if (n) F.free = n->next;
  pthread_cond_broadcast(&F.cv);
  pthread_mutex_unlock(&F.mu);
  atomic_fetch_add_explicit(&F.handoffs, 1, memory_order_relaxed);
  if (!n) n = wnode_new();
  F.cur = n; R.wbuf = n->b; R.wlen = 0;
}
static void *file_main(void *arg) {
  (void)arg;
  pthread_setname_np("xn.mc2recf");
  pthread_mutex_lock(&F.mu);
  for (;;) {
    while (!F.head && !F.stop) pthread_cond_wait(&F.cv, &F.mu);
    WNode *c = F.head;
    if (!c) break;
    F.head = c->next;
    if (!F.head) F.tail = NULL;
    pthread_mutex_unlock(&F.mu);
    size_t off = 0;
    while (off < c->len) {
      ssize_t w = write(R.fd, c->b + off, c->len - off);
      if (w < 0) { if (errno == EINTR) continue; break; }
      off += (size_t)w;
    }
    pthread_mutex_lock(&F.mu);
    F.queued -= c->len;
    c->next = F.free; F.free = c;
    pthread_cond_broadcast(&F.cv);
  }
  pthread_mutex_unlock(&F.mu);
  return NULL;
}
static int file_start(void) {
  F.head = F.tail = NULL; F.queued = 0; F.stop = 0;
  F.cur = wnode_new(); R.wbuf = F.cur->b; R.wlen = 0;
  if (pthread_create(&F.th, NULL, file_main, NULL) != 0) { free(F.cur); F.cur = NULL; R.wbuf = NULL; return -1; }
  F.on = 1;
  return 0;
}
// Everything handed off is written when this returns; the buffers are freed.
static void file_stop(void) {
  if (!F.on) return;
  pthread_mutex_lock(&F.mu);
  F.stop = 1;
  pthread_cond_broadcast(&F.cv);
  pthread_mutex_unlock(&F.mu);
  pthread_join(F.th, NULL);
  F.on = 0;
  for (WNode *n = F.free, *x; n; n = x) { x = n->next; free(n); }
  F.free = NULL;
  free(F.cur); F.cur = NULL; R.wbuf = NULL; R.wlen = 0;
}
static void wput(const void *p, size_t n) {
  if (R.wlen + n > WBUF) wflush();
  memcpy(R.wbuf + R.wlen, p, n);
  R.wlen += n;
  atomic_fetch_add_explicit(&R.bytes, n, memory_order_relaxed);
}
static XnrecStatus status_now(void) {
  XnrecStatus s = {
      atomic_load(&R.produced), atomic_load(&R.dropped), atomic_load(&R.bytes), atomic_load(&R.emit_sampled),
      atomic_load(&R.emit_ns), atomic_load(&R.ops_calls), atomic_load(&R.ops_ns), atomic_load(&R.hwm)};
  return s;
}
static void winject(uint16_t type) {
  XnrecStatus s = status_now();
  XnrecHdr hd = {type, (uint16_t)sizeof s, 0, xnrecNowNs()};
  wput(&hd, sizeof hd);
  wput(&s, sizeof s);
}
static void check_drops(void) {
  uint64_t d = atomic_load_explicit(&R.dropped, memory_order_relaxed);
  if (d != R.last_dropped_seen) {
    R.last_dropped_seen = d;
    winject(XNREC_DROP);
  }
}
// Drain published records. Returns records drained; stops at the first record not fully published yet.
static uint64_t drain(void) {
  uint64_t got = 0;
  for (;;) {
    const uint64_t t = R.tail;
    const uint64_t used = atomic_load_explicit(&R.head, memory_order_relaxed) - t;
    if (used > atomic_load_explicit(&R.hwm, memory_order_relaxed)) atomic_store_explicit(&R.hwm, used, memory_order_relaxed);
    Slot *s0 = &R.ring[t & R.mask];
    if (atomic_load_explicit(&s0->seq, memory_order_acquire) != t + 1) break;
    XnrecHdr hd;
    memcpy(&hd, s0->data, sizeof hd);
    const uint32_t total = 16u + hd.len, n = (total + SLOT_DATA - 1) / SLOT_DATA;
    int ready = 1;
    for (uint32_t k = 1; k < n; k++)
      if (atomic_load_explicit(&R.ring[(t + k) & R.mask].seq, memory_order_acquire) != t + k + 1) { ready = 0; break; }
    if (!ready) break;
    for (uint32_t k = 0; k < n; k++) {
      Slot *sl = &R.ring[(t + k) & R.mask];
      const uint32_t off = k * SLOT_DATA, cnt = total - off < SLOT_DATA ? total - off : SLOT_DATA;
      wput(sl->data, cnt);
      atomic_store_explicit(&sl->seq, t + k + R.cap, memory_order_release);
    }
    R.tail = t + n;
    got++;
  }
  if (got) {
    atomic_fetch_add_explicit(&R.rel_epoch, 1, memory_order_release);
    if (atomic_load_explicit(&R.rel_waiters, memory_order_acquire)) os_sync_wake_by_address_all((void *)&R.rel_epoch, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
  }
  return got;
}
static int desc_hook_mode(void);
static void *writer_main(void *arg) {
  (void)arg;
  pthread_setname_np("xn.mc2rec");
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);   // producers wait for it (the release path)
  uint64_t last_status = xnrecNowNs(), last_flush = last_status;
  while (!atomic_load(&R.stop)) {
    if (atomic_load(&R.paused)) { usleep(1000); continue; }
    uint64_t got = drain();
    check_drops();
    uint64_t now = xnrecNowNs();
    if (now - last_status >= 100000000ull) {
      winject(XNREC_STATUS);
      last_status = now;
      // HOOK mode: the whole-heap check runs here, off every game and render thread; on the present path, under present_submit_mu, it can
      // deadlock. Its records go through the ring like any producer's.
      if (!R.desc_manual && desc_hook_mode()) xnrecDescCheck();
    }
    if (R.wlen >= (1u << 20) || (R.wlen && now - last_flush >= 100000000ull)) { wflush(); last_flush = now; }
    if (!got) usleep(500);
  }
  return NULL;
}

// SCAN: the generation each row had in the last scan (was) and in this one (now); 0: not named.
static struct { _Atomic int busy; uint32_t *was, *now, rows; uint64_t scan; } S;

static void scan_reset(void) {
  while (atomic_exchange_explicit(&S.busy, 1, memory_order_acquire)) sched_yield();
  free(S.was); free(S.now);
  S.was = S.now = NULL; S.rows = 0; S.scan = 0;
  atomic_store_explicit(&S.busy, 0, memory_order_release);
}

int xnrecScanBegin(uint32_t rows) {
  if (!xnrecGameOn() || !rows || atomic_exchange_explicit(&S.busy, 1, memory_order_acquire)) return 0;
  if (!S.was) {
    S.was = calloc(rows, 4); S.now = calloc(rows, 4); S.rows = rows;
    if (!S.was || !S.now) {
      free(S.was); free(S.now);
      S.was = S.now = NULL;
      atomic_store_explicit(&S.busy, 0, memory_order_release);
      return 0;
    }
  }
  return 1;
}

void xnrecScanRow(uint32_t row, uint32_t gen) { if (row < S.rows) S.now[row] = gen; }

void xnrecScanEnd(int exact) {
  struct { XnrecScanHdr h; XnrecScanEnt e[XNREC_SCAN_MAX]; } r;
  _Static_assert(sizeof r <= XNREC_MAX_PAYLOAD, "SCAN record");
  const uint32_t fl = exact ? XNREC_SCF_EXACT : 0u;
  uint32_t n = 0;
  r.h.scan = ++S.scan;
  for (uint32_t i = 0; i < S.rows; i++) {
    const uint32_t a = S.was[i], b = S.now[i];
    if (a != b) {
      if (n == XNREC_SCAN_MAX) {
        r.h.n = n; r.h.flags = fl;
        xnrecEmit(XNREC_SCAN, &r, sizeof r);
        n = 0;
      }
      r.e[n++] = (XnrecScanEnt){b ? i : i | XNREC_SCE_GONE, b ? b : a};   // a new generation replaces the old one
    }
    S.was[i] = b; S.now[i] = 0;
  }
  r.h.n = n; r.h.flags = fl | XNREC_SCF_LAST;
  xnrecEmit(XNREC_SCAN, &r, (uint32_t)(sizeof r.h + n * sizeof r.e[0]));
  atomic_store_explicit(&S.busy, 0, memory_order_release);
}

int xnrecStart(const char *path, uint32_t ring_log2, uint32_t flags) {
  if (!path || !*path) return -1;
  pthread_mutex_lock(&R.mu);
  if (R.started) { pthread_mutex_unlock(&R.mu); return 0; }
  if (!ring_log2) ring_log2 = 20;
  if (ring_log2 < 4 || ring_log2 > 26) { pthread_mutex_unlock(&R.mu); return -1; }
  R.cap = 1ull << ring_log2;
  R.mask = R.cap - 1;
  R.ring = NULL;
  if (posix_memalign((void **)&R.ring, 64, R.cap * sizeof(Slot)) != 0) { pthread_mutex_unlock(&R.mu); return -1; }
  for (uint64_t i = 0; i < R.cap; i++) atomic_init(&R.ring[i].seq, i);
  R.fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (R.fd < 0 || file_start() != 0) {
    if (R.fd >= 0) close(R.fd);
    R.fd = -1;
    free(R.ring);
    R.ring = NULL;
    pthread_mutex_unlock(&R.mu);
    return -1;
  }
  atomic_store(&R.head, 0);
  R.tail = 0; R.last_dropped_seen = 0;
  atomic_store(&R.produced, 0); atomic_store(&R.dropped, 0); atomic_store(&R.bytes, 0); atomic_store(&R.hwm, 0);
  atomic_store(&R.emit_sampled, 0); atomic_store(&R.emit_ns, 0); atomic_store(&R.ops_calls, 0); atomic_store(&R.ops_ns, 0);
  atomic_store(&R.stop, 0);
  atomic_store(&R.paused, (flags & XNREC_START_PAUSED) ? 1 : 0);
  R.desc_manual = (flags & XNREC_START_DESC_MANUAL) ? 1 : 0;
  R.lossless = (flags & XNREC_START_LOSSLESS) ? 1 : 0;
  atomic_store(&R.lossless_timeouts, 0);
  atomic_store(&R.lossless_waits_bounded, 0);
  R.t0 = xnrecNowNs();
  XnrecFileHeader fh = {.version = XNREC_VERSION, .header_bytes = sizeof fh, .t0_ns = R.t0, .ring_slots = R.cap,
                        .slot_bytes = sizeof(Slot), .pid = (uint32_t)getpid(),
                        .flags = XNREC_HF_WRITESET | XNREC_HF_TICKET_ITEMS | ((flags & XNREC_START_OBSERVE) ? XNREC_HF_OBSERVE : 0u) |
                                 ((flags & XNREC_START_MEMEV) ? XNREC_HF_MEMEV : 0u) |
                                 ((flags & XNREC_START_DESC) ? XNREC_HF_DESCRANGES : 0u) |
                                 ((flags & XNREC_START_DESC_SCAN) ? XNREC_HF_DESC_SCAN : 0u) |
                                 ((flags & XNREC_START_DESC_LOG) ? XNREC_HF_DESC_LOG : 0u) | XNREC_HF_MEP_LAST |
                                 XNREC_HF_PSO_WAIT | ((flags & XNREC_START_GAME) ? XNREC_HF_GAME : 0u)};
  memcpy(fh.magic, XNREC_MAGIC, sizeof XNREC_MAGIC);
  wput(&fh, sizeof fh);
  atomic_store(&R.bytes, 0);
  if (pthread_create(&R.writer, NULL, writer_main, NULL) != 0) {
    R.wlen = 0;
    file_stop();
    close(R.fd); R.fd = -1;
    free(R.ring);
    R.ring = NULL;
    pthread_mutex_unlock(&R.mu);
    return -1;
  }
  R.started = 1;
  static int registered = 0;
  if (!registered) { registered = 1; atexit(xnrecStop); }
  atomic_store_explicit(&g_xnrec_observe, (flags & XNREC_START_OBSERVE) ? 1 : 0, memory_order_relaxed);
  atomic_store_explicit(&g_xnrec_game, (flags & XNREC_START_GAME) ? 1 : 0, memory_order_relaxed);
  atomic_store_explicit(&g_xnrec_pa, (flags & XNREC_START_GAME) ? 1 : 0, memory_order_relaxed);
  scan_reset();
  atomic_store_explicit(&g_xnrec_desc, 0, memory_order_relaxed);   // off until xnrecDescEnable
  atomic_store_explicit(&g_xnrec_on, 1, memory_order_release);
  pthread_mutex_unlock(&R.mu);
  return 0;
}

void xnrecTestResume(void) { atomic_store(&R.paused, 0); }
uint64_t xnrecLosslessTimeouts(void) { return atomic_load_explicit(&R.lossless_timeouts, memory_order_relaxed); }
uint64_t xnrecLosslessWaitsBounded(void) { return atomic_load_explicit(&R.lossless_waits_bounded, memory_order_relaxed); }
XnrecCounts xnrecCounts(void) { return status_now(); }

void xnrecStop(void) {
  pthread_mutex_lock(&R.mu);
  if (!R.started) { pthread_mutex_unlock(&R.mu); return; }
  atomic_store_explicit(&g_xnrec_on, 0, memory_order_release);
  atomic_store(&R.stop, 1);
  atomic_store(&R.paused, 0);
  pthread_join(R.writer, NULL);
  // Producers that passed the on-check before it went off may still be publishing: give them a moment, then
  // drain what is published. A claimed slot never published is counted as dropped.
  for (int i = 0; i < 200; i++) {
    drain();
    if (R.tail == atomic_load(&R.head)) break;
    usleep(1000);
  }
  if (R.tail != atomic_load(&R.head)) count_drop();
  check_drops();
  winject(XNREC_FOOTER);
  wflush();
  file_stop();
  close(R.fd);
  R.fd = -1;
  // The ring is not freed: a producer preempted between its on-check and its CAS may still touch it.
  R.started = 0;
  pthread_mutex_unlock(&R.mu);
}

void xnrecU64x2(uint16_t type, uint64_t a, uint64_t b) {
  XnrecU64x2 v = {a, b};
  xnrecEmit(type, &v, sizeof v);
}
void xnrecTwin(const XnrecTwin *t) { xnrecEmit(XNREC_TWIN_CREATE, t, sizeof *t); }

void xnrecCopies(uint64_t tok, uint8_t reason, uint8_t scope, const void *gpu_convert_jobs, uint32_t n) {
  const GpuConvertJob *jobs = gpu_convert_jobs;
  struct { XnrecCopyHdr h; XnrecCopyJob j[XNREC_COPY_MAX]; } rec;
  for (uint32_t first = 0; first < n; first += XNREC_COPY_MAX) {
    const uint32_t k = n - first < XNREC_COPY_MAX ? n - first : XNREC_COPY_MAX;
    memset(&rec, 0, sizeof rec);
    rec.h = (XnrecCopyHdr){.tok = tok, .first = first, .n = k, .reason = reason, .scope = scope};
    for (uint32_t i = 0; i < k; i++) {
      const GpuConvertJob *g = &jobs[first + i];
      rec.j[i] = (XnrecCopyJob){.va = g->va, .bytes = g->bytes, .handle = g->texture, .to_title = (uint8_t)g->to_title,
                                .kernel = (uint8_t)g->kernel, .level = g->level, .slice = g->slice};
    }
    xnrecEmit(XNREC_COPY, &rec, (uint32_t)(sizeof rec.h + k * sizeof rec.j[0]));
  }
}

typedef struct {
  uint64_t tok;
  uint32_t n, first;
  struct { XnrecOpsHdr h; XnrecOperand o[XNREC_OPS_MAX]; } rec;
} OpsBuf;
static void ops_flush(OpsBuf *b) {
  if (!b->n) return;
  b->rec.h = (XnrecOpsHdr){b->tok, b->first, b->n};
  xnrecEmit(XNREC_SUBMIT_OPS, &b->rec, (uint32_t)(sizeof b->rec.h + b->n * sizeof b->rec.o[0]));
  b->first += b->n;
  b->n = 0;
}
static void ops_add(OpsBuf *b, uint32_t op, uint8_t cls, uint8_t flags, uint64_t a, uint64_t bb, uint16_t x, uint16_t y, uint16_t z) {
  b->rec.o[b->n++] = (XnrecOperand){.a = a, .b = bb, .op = op, .cls = cls, .flags = flags, .x = x, .y = y, .z = z};
  if (b->n == XNREC_OPS_MAX) ops_flush(b);
}
static void ops_target(OpsBuf *b, uint32_t op, const ExecTarget *t, uint16_t z) {
  if (!t->texture) return;
  uint8_t f = (uint8_t)((t->load == EXEC_LOAD ? XNREC_F_R : 0) | (t->read_only ? 0 : XNREC_F_W));
  if (t->read_only) f |= XNREC_F_R;
  ops_add(b, op, XNREC_O_TARGET, f, t->texture, 0, t->level, t->slice, z);
}

void xnrecStreamOps(uint64_t tok, const void *exec_stream) {
  const ExecStream *s = exec_stream;
  if (!s) return;
  const uint64_t t0 = xnrecNowNs();
  OpsBuf b;
  memset(&b, 0, sizeof b);
  b.tok = tok;
  for (uint32_t j = 0; j < s->nops && s->ops; j++) {
    const uint32_t at = s->ops[j].at;
    switch (s->ops[j].op) {
    case EXEC_OP_PASS: {
      if (!s->passes || at >= s->npasses) break;
      const ExecPass *p = &s->passes[at];
      for (uint16_t c = 0; c < 8; c++) ops_target(&b, j, &p->color[c], 0);
      ops_target(&b, j, &p->depth, 1);
      ops_target(&b, j, &p->stencil, 2);
      ops_add(&b, j, XNREC_O_PASS, XNREC_F_R | XNREC_F_W, p->first_draw, p->draws, 0, 0, 0);
      break;
    }
    case EXEC_OP_DISPATCH: {
      if (!s->dispatches || at >= s->ndispatches) break;
      const ExecDispatch *d = &s->dispatches[at];
      ops_add(&b, j, XNREC_O_DISPATCH, XNREC_F_R | XNREC_F_W, d->bind, d->args_va, 0, 0, 0);
      break;
    }
    case EXEC_OP_COPY: {
      if (!s->copies || at >= s->ncopies) break;
      const ExecCopy *c = &s->copies[at];
      const uint16_t k = (uint16_t)c->kind;
      if (c->from_texture) ops_add(&b, j, XNREC_O_COPY_TEX, XNREC_F_R, c->from_texture, 0, c->from_level, c->from_slice, k);
      else if (c->from_va && c->kind != EXEC_COPY_FILL) ops_add(&b, j, XNREC_O_COPY_RAW, XNREC_F_R, c->from_va, c->bytes, 0, 0, k);
      if (c->to_texture) ops_add(&b, j, XNREC_O_COPY_TEX, XNREC_F_W, c->to_texture, 0, c->to_level, c->to_slice, k);
      else if (c->to_va) ops_add(&b, j, XNREC_O_COPY_RAW, XNREC_F_W, c->to_va, c->bytes, 0, 0, k);
      break;
    }
    case EXEC_OP_CLEAR: {
      if (!s->clears || at >= s->nclears) break;
      const ExecClear *c = &s->clears[at];
      if (c->texture) ops_add(&b, j, XNREC_O_CLEAR_TEX, XNREC_F_W, c->texture, 0, c->level, c->slice, (uint16_t)c->plane);
      else ops_add(&b, j, XNREC_O_CLEAR_RAW, XNREC_F_W, c->to_va, c->bytes, 0, 0, 0);
      break;
    }
    case EXEC_OP_LABEL: {
      if (!s->labels || at >= s->nlabels) break;
      const ExecLabel *l = &s->labels[at];
      ops_add(&b, j, XNREC_O_LABEL, XNREC_F_W, l->va, l->value, (uint16_t)l->bytes, (uint16_t)l->clock, 0);
      break;
    }
    case EXEC_OP_RESOLVE: {
      if (!s->resolves || at >= s->nresolves) break;
      const ExecResolve *r = &s->resolves[at];
      ops_add(&b, j, XNREC_O_RESOLVE, XNREC_F_W, r->to_va, r->count, 0, 0, 0);
      break;
    }
    case EXEC_OP_MAP: {
      if (!s->maps || at >= s->nmaps) break;
      const ExecMap *m = &s->maps[at];
      uint32_t pg = (s->page_list && m->first_page < s->npage_list) ? s->page_list[m->first_page] : 0xffffffffu;
      ops_add(&b, j, XNREC_O_MAP, XNREC_F_W, m->va, m->pages, (uint16_t)(pg & 0xffffu), (uint16_t)(pg >> 16), 0);
      break;
    }
    case EXEC_OP_BUILD_AS: {
      if (!s->build_as || at >= s->nbuild_as) break;
      const ExecBuildAS *a = &s->build_as[at];
      ops_add(&b, j, XNREC_O_BUILD_AS, XNREC_F_W, a->dst_va, a->src_va, (uint16_t)a->type, 0, 0);
      break;
    }
    case EXEC_OP_COPY_AS: {
      if (!s->copy_as || at >= s->ncopy_as) break;
      const ExecCopyAS *a = &s->copy_as[at];
      ops_add(&b, j, XNREC_O_COPY_AS, XNREC_F_W, a->dst_va, a->src_va, (uint16_t)a->mode, 0, 0);
      break;
    }
    default:
      break;
    }
  }
  if (s->upload_bytes) ops_add(&b, 0xffffffffu, XNREC_O_UPLOAD, XNREC_F_R, s->upload_bytes, 0, 0, 0, 0);
  ops_flush(&b);
  atomic_fetch_add_explicit(&R.ops_calls, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&R.ops_ns, xnrecNowNs() - t0, memory_order_relaxed);
}

void xnrecWriteset(uint64_t ticket, uint32_t first, const uint32_t *rows, const uint32_t *tids, uint32_t n) {
  struct { XnrecWsHdr h; XnrecWsRow r[XNREC_WS_MAX]; } rec;
  uint32_t done = 0;
  do {
    const uint32_t k = n - done < XNREC_WS_MAX ? n - done : XNREC_WS_MAX;
    rec.h = (XnrecWsHdr){ticket, first + done, k};
    for (uint32_t i = 0; i < k; i++) rec.r[i] = (XnrecWsRow){rows[done + i], tids ? tids[done + i] : 0u};
    xnrecEmit(XNREC_WRITESET, &rec, (uint32_t)(sizeof rec.h + k * sizeof rec.r[0]));
    done += k;
  } while (done < n);
}

void xnrecWritesetTicket(uint64_t ticket, uint32_t flags, const uint32_t *rows, const uint32_t *tids, uint32_t n) {
  struct { XnrecWsHdr h; XnrecWsRow r[XNREC_WS_MAX]; } rec;
  flags = (flags & XNREC_WS_FLAGS & ~XNREC_WS_LAST) | XNREC_WS_TICKET;
  uint32_t done = 0;
  do {
    const uint32_t k = n - done < XNREC_WS_MAX ? n - done : XNREC_WS_MAX;
    rec.h = (XnrecWsHdr){ticket, done, k | flags | (done + k == n ? XNREC_WS_LAST : 0u)};
    for (uint32_t i = 0; i < k; i++) rec.r[i] = (XnrecWsRow){rows[done + i], tids ? tids[done + i] : 0u};
    xnrecEmit(XNREC_WRITESET, &rec, (uint32_t)(sizeof rec.h + k * sizeof rec.r[0]));
    done += k;
  } while (done < n);
}

void xnrecWsopTicket(uint64_t ticket, uint32_t flags, const uint32_t *rows, const uint32_t *tids, const uint32_t *masks,
                     const uint32_t *rflags, uint32_t n) {
  _Static_assert(16 + XNREC_WSOP_MAX * 16 <= XNREC_MAX_PAYLOAD, "WSOP payload");
  struct { XnrecWsHdr h; XnrecWsOpRow r[XNREC_WSOP_MAX]; } rec;
  flags = (flags & XNREC_WS_FLAGS & ~XNREC_WS_LAST) | XNREC_WS_TICKET;
  uint32_t done = 0;
  do {
    const uint32_t k = n - done < XNREC_WSOP_MAX ? n - done : XNREC_WSOP_MAX;
    rec.h = (XnrecWsHdr){ticket, done, k | flags | (done + k == n ? XNREC_WS_LAST : 0u)};
    for (uint32_t i = 0; i < k; i++)
      rec.r[i] = (XnrecWsOpRow){rows[done + i], tids ? tids[done + i] : 0u, masks ? masks[done + i] : 0xffffffffu, rflags ? rflags[done + i] : 0u};
    xnrecEmit(XNREC_WSOP, &rec, (uint32_t)(sizeof rec.h + k * sizeof rec.r[0]));
    done += k;
  } while (done < n);
}
void xnrecWsopMap(uint64_t ticket, uint32_t ord, uint32_t queue, uint64_t number) {
  XnrecWsOpMap m = {ticket, number, queue, ord};
  xnrecEmit(XNREC_WSOPMAP, &m, sizeof m);
}

// The committing thread's list of items run since its previous commit (the executor thread in practice).
enum { TI_CAP = 8192 };
static _Thread_local uint64_t *t_ti;
static _Thread_local uint32_t t_ti_n, t_ti_over;
void xnrecTicketNoteItem(uint64_t arrival) {
  if (!t_ti) { t_ti = malloc(TI_CAP * sizeof *t_ti); if (!t_ti) { t_ti_over = 1; return; } }
  if (t_ti_n < TI_CAP) t_ti[t_ti_n++] = arrival;
  else t_ti_over = 1;
}
void xnrecTicketItems(uint64_t ticket) {
  struct { XnrecTiHdr h; uint64_t a[XNREC_TI_MAX]; } rec;
  const uint32_t n = t_ti_n, over = t_ti_over ? XNREC_TI_FLAG_OVERFLOW : 0u;
  uint32_t done = 0;
  do {
    const uint32_t k = n - done < XNREC_TI_MAX ? n - done : XNREC_TI_MAX;
    rec.h = (XnrecTiHdr){ticket, done, k | over};
    if (k) memcpy(rec.a, t_ti + done, k * sizeof rec.a[0]);
    xnrecEmit(XNREC_TICKET_ITEMS, &rec, (uint32_t)(sizeof rec.h + k * sizeof rec.a[0]));
    done += k;
  } while (done < n);
  t_ti_n = 0;
  t_ti_over = 0;
}

void xnrecObserve(uint64_t va, uint32_t bytes, uint32_t parts, uint32_t access, uint32_t src) {
  XnrecObs r = {.va = va, .bytes = bytes, .parts = parts, .access = (uint8_t)access, .src = (uint8_t)src};
  xnrecEmit(XNREC_OBSERVE, &r, sizeof r);
}
void xnrecObserveGate(uint64_t va, uint32_t bytes, uint32_t parts, uint32_t access, uint32_t src) {
  XnrecObs r = {.va = va, .bytes = bytes, .parts = parts, .access = (uint8_t)access, .src = (uint8_t)src, .flags = XNREC_OBS_GATE};
  xnrecEmit(XNREC_OBSERVE, &r, sizeof r);
}
void xnrecObserveRescan(uint32_t src) {
  XnrecObs r = {.src = (uint8_t)src, .flags = XNREC_OBS_RESCAN};
  xnrecEmit(XNREC_OBSERVE, &r, sizeof r);
}
void xnrecMapEditPages(uint64_t va, uint64_t ticket, uint64_t number, uint32_t queue, const uint32_t *pages, uint32_t n) {
  for (uint32_t at = 0; at < n;) {
    const uint32_t k = n - at < XNREC_MEP_MAX ? n - at : XNREC_MEP_MAX;
    uint8_t b[XNREC_MAX_PAYLOAD];
    const XnrecMepHdr h = {va + (uint64_t)at * 65536u, ticket, number, queue, k | (at + k == n ? XNREC_MEP_LAST : 0u)};
    memcpy(b, &h, sizeof h);
    for (uint32_t i = 0; i < k; i++) {
      const uint32_t pg = pages ? pages[at + i] : 0xffffffffu;
      memcpy(b + sizeof h + i * 4u, &pg, 4);
    }
    xnrecEmit(XNREC_MAP_EDIT_PAGES, b, (uint32_t)(sizeof h + k * 4u));
    at += k;
  }
}
void xnrecWatch(uint64_t va, uint64_t bytes, uint32_t parts, uint32_t reason) {
  XnrecWatch r = {va, bytes, parts, reason};
  xnrecEmit(XNREC_WATCH, &r, sizeof r);
}

// Descriptor ranges. One mutex (DM) serialises heap state, chunk scans and their records: a submit's HEAPCHUNK records and its DESCRANGES
// are claimed in the ring with no other heap record between them, so a reader's heap state at a DESCRANGES record is exactly the one its
// combined hash names. A second mutex (LM) guards the list/stream notes. xnrecDescWrite takes no lock (it runs inside gfxGuestWrite,
// under any caller's locks): heap slots are published once (nh_pub, release) and never freed while recording (a heap whose size changes
// gets a new slot; the old one is retired), and dirty marks are atomic bytes. A scan clears a chunk's mark before it reads the chunk, and
// the tap marks after the write, so a write is either in the bytes read or marked for the next read.
_Atomic int g_xnrec_desc = 0;
enum { DSLOT = 32, DCHUNK_BYTES = XNREC_DESC_CHUNK * DSLOT, MAX_HEAPS = 16, NOTE_BUCKETS = 4096 };

typedef struct {
  uint64_t va;
  uint32_t nviews, nchunks;
  uint8_t *shadow;          // the bytes last scanned (nviews * 32)
  uint64_t *hash;           // per chunk (0: never read or unreadable)
  _Atomic uint8_t *dirty;   // per chunk: written since its last read (set by xnrecDescWrite without a lock)
  uint8_t *seen, *unreadable;
  int scan;                 // re-read every chunk at every submit (SCAN mode, or HOOK after XNREC_UNHOOKED_SCAN unhooked changes)
  uint32_t unhooked;        // chunk changes the frame check found with no write seen
  uint32_t *inflight;       // per chunk: reads taken and not applied yet (DM held to change)
  uint64_t *aseq, rseq;     // per chunk: the read sequence applied last; the heap's last read sequence handed out
  _Atomic int retired;      // its size changed: a new slot holds the heap now
  _Atomic uint8_t *api;     // per descriptor: written through the runtime's descriptor API (gfxGuestWrite) since
                            // the heap was registered (xnrecDescHeap). Only those slots are decoded: a heap's other
                            // bytes are whatever the memory held (an ext_va heap is title memory), not descriptors
                            // the title made. A heap first seen at a submit (never registered) decodes every slot.
} DHeap;

static struct {
  pthread_mutex_t mu;
  uint32_t mode;
  XnrecReadFn rd;
  void *ctx;
  DHeap h[MAX_HEAPS];
  uint32_t nh;
  _Atomic uint32_t nh_pub;  // slots fully set up (xnrecDescWrite reads only these)
  uint8_t chunk[DCHUNK_BYTES];
  XnrecRun runs[XNREC_DESC_CHUNK];
} DM = {.mu = PTHREAD_MUTEX_INITIALIZER};

static int desc_hook_mode(void) { return DM.mode == XNREC_DESC_HOOK; }

// LOG mode: registered heaps, published once (cnt, release), never removed while recording.
static struct { uint64_t va[MAX_HEAPS]; uint32_t n[MAX_HEAPS]; _Atomic uint32_t cnt; pthread_mutex_t mu; } LH = {.mu = PTHREAD_MUTEX_INITIALIZER};

static void dheap_free(DHeap *h) {
  free(h->shadow); free(h->hash); free((void *)h->dirty); free(h->seen); free(h->unreadable); free((void *)h->api);
  free(h->inflight); free(h->aseq);
  memset(h, 0, sizeof *h);
}

static void shaders_reset(void);
// Off -> on only (recording start): no xnrecDescWrite runs while the slots are freed.
void xnrecDescEnable(uint32_t mode, XnrecReadFn rd, void *ctx) {
  atomic_store_explicit(&g_xnrec_desc, 0, memory_order_release);
  pthread_mutex_lock(&DM.mu);
  atomic_store_explicit(&DM.nh_pub, 0, memory_order_release);
  for (uint32_t i = 0; i < DM.nh; i++) dheap_free(&DM.h[i]);
  DM.nh = 0;
  DM.mode = mode;
  DM.rd = rd;
  DM.ctx = ctx;
  atomic_store_explicit(&LH.cnt, 0, memory_order_release);
  pthread_mutex_unlock(&DM.mu);
  shaders_reset();
  atomic_store_explicit(&g_xnrec_desc, (mode && (rd || mode == XNREC_DESC_LOG)) ? 1 : 0, memory_order_release);
}

static int cmp_run(const void *a, const void *b) {   // read-only runs first, then UAV runs; by page within a class
  const XnrecRun *x = a, *y = b;
  const uint32_t wx = x->pages & XNREC_RUN_W, wy = y->pages & XNREC_RUN_W;
  if (wx != wy) return wx < wy ? -1 : 1;
  return x->page < y->page ? -1 : x->page > y->page ? 1 : 0;
}

// Decode one chunk's slots: buffer V#s (RDNA2 words 0..3, gpuc memory.metal g_buf/g_dot) to 4 KiB page runs.
static uint32_t decode_chunk(const DHeap *h, uint32_t first, const uint8_t *b, uint32_t nslots, XnrecHcHdr *hd, XnrecRun *runs) {
  uint32_t nr = 0;
  for (uint32_t s = 0; s < nslots; s++) {
    uint32_t w[8];
    memcpy(w, b + (size_t)s * DSLOT, sizeof w);
    if (!(w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7])) continue;
    if (!atomic_load_explicit(&h->api[first + s], memory_order_relaxed)) { if (hd->nraw < 0xffffu) hd->nraw++; continue; }
    if (w[0] == XN_DESC_IMAGE_W0 && (w[7] == XN_DESC_IMAGE_W7 || w[7] == XN_DESC_IMAGE_W7_FAILED)) { hd->nimg++; continue; }
    if (w[3] >> 30) { hd->nother++; continue; }                   // TYPE != buffer
    uint64_t base = (uint64_t)w[0] | (uint64_t)(w[1] & 0xffffu) << 32;
    const uint32_t stride = w[1] >> 16 & 0x3fffu, num = w[2], oob = w[3] >> 28 & 3u;
    if (!num) { if (!(w[0] | w[1] | w[3])) continue; hd->nother++; continue; }   // reaches nothing
    base &= 0xffffffffffull;                                       // g_host: title address masked to 40 bits
    if (base >> 32 == 0 && base >= 0x1000u) base |= h->va & ~0xffffffffull;     // g_host_32bit: addr_hi of the heap
    uint64_t bytes = stride ? (uint64_t)stride * num : num;
    if (w[1] >> 31 && stride) {                                    // swizzled: index_stride 8 << k elements a block
      const uint32_t k = 3u + (w[3] >> 21 & 3u);
      bytes = ((uint64_t)num + (1ull << k)) * stride + (4ull << k);
    }
    if (base < MEM_LO || base >= MEM_HI) { hd->nbad++; continue; }
    uint64_t end = base + bytes;
    if (end > MEM_HI || end < base) end = MEM_HI;
    const int uav = w[4] == XNREC_BUFUAV_W4;
    hd->nbuf++;
    hd->nuav += uav;
    if (oob == 1) hd->noob1++;
    else if (oob == 2) { hd->noob2++; hd->nuav_oob2 += uav; }
    runs[nr++] = (XnrecRun){(uint32_t)(base >> 12), (uint32_t)(((end - 1) >> 12) - (base >> 12) + 1) | (uav ? XNREC_RUN_W : 0u)};
  }
  if (nr > 1) qsort(runs, nr, sizeof *runs, cmp_run);
  uint32_t m = 0;
  for (uint32_t i = 0; i < nr; i++) {
    const uint32_t wi = runs[i].pages & XNREC_RUN_W, ki = runs[i].pages & ~XNREC_RUN_W;
    if (m && (runs[m - 1].pages & XNREC_RUN_W) == wi && (uint64_t)runs[m - 1].page + (runs[m - 1].pages & ~XNREC_RUN_W) >= runs[i].page) {
      const uint64_t e = (uint64_t)runs[i].page + ki, e0 = (uint64_t)runs[m - 1].page + (runs[m - 1].pages & ~XNREC_RUN_W);
      if (e > e0) runs[m - 1].pages = (uint32_t)(e - runs[m - 1].page) | wi;
    } else {
      runs[m++] = runs[i];
    }
  }
  return m;
}

static void emit_chunk(const XnrecHcHdr *hd0, const XnrecRun *runs, uint32_t n) {
  struct { XnrecHcHdr h; XnrecRun r[XNREC_HC_MAX]; } rec;
  uint32_t done = 0;
  do {
    const uint32_t k = n - done < XNREC_HC_MAX ? n - done : XNREC_HC_MAX;
    rec.h = *hd0;
    rec.h.first = done;
    rec.h.n = k;
    if (k) memcpy(rec.r, runs + done, k * sizeof *runs);
    xnrecEmit(XNREC_HEAPCHUNK, &rec, (uint32_t)(sizeof rec.h + k * sizeof rec.r[0]));
    done += k;
  } while (done < n);
}

// Apply bytes read for chunk c (DM held; `ok` 0: the read failed). Emits HEAPCHUNK when the bytes differ from the
// last applied read, or on the first. Returns 1 when it emitted.
static int apply_chunk(DHeap *h, uint32_t c, const uint8_t *buf, int ok, uint32_t flags) {
  const uint32_t first = c * XNREC_DESC_CHUNK, nslots = h->nviews - first < XNREC_DESC_CHUNK ? h->nviews - first : XNREC_DESC_CHUNK;
  const size_t bytes = (size_t)nslots * DSLOT;
  uint8_t *sh = h->shadow + (size_t)first * DSLOT;
  if (!ok) {
    if (h->seen[c] && h->unreadable[c]) return 0;
    h->seen[c] = 1;
    h->unreadable[c] = 1;
    h->hash[c] = 0;
    XnrecHcHdr hd = {.heap_va = h->va, .hash = 0, .chunk = c, .flags = (uint16_t)(flags | XNREC_HC_UNREADABLE)};
    emit_chunk(&hd, NULL, 0);
    return 1;
  }
  if (h->seen[c] && !h->unreadable[c] && memcmp(sh, buf, bytes) == 0) return 0;
  memcpy(sh, buf, bytes);
  uint64_t hv = XNREC_H0;
  for (size_t i = 0; i < bytes; i += 8) {
    uint64_t wv;
    memcpy(&wv, sh + i, 8);
    hv = xnrecHashStep(hv, wv);
  }
  h->hash[c] = hv;
  h->seen[c] = 1;
  h->unreadable[c] = 0;
  XnrecHcHdr hd = {.heap_va = h->va, .hash = hv, .chunk = c, .flags = (uint16_t)flags};
  const uint32_t n = decode_chunk(h, first, sh, nslots, &hd, DM.runs);
  emit_chunk(&hd, DM.runs, n);
  return 1;
}

// A chunk read in three steps, so that no lock is held while guest memory is read (holding DM there can hang the present path): take (DM
// held: clear the dirty mark, count the read in flight, hand out a sequence), read (no lock), apply (DM held: only a read newer than the
// last applied one counts). A chunk with a read in flight is read again by the next taker, so no taker names a state older than its own
// call.
typedef struct { DHeap *h; uint32_t c; uint64_t seq; int ok; uint32_t flags; } Take;
typedef struct { Take *t; uint32_t n, cap; uint8_t *buf; size_t bufcap; } Takes;
static int take_add(Takes *t, DHeap *h, uint32_t c, uint32_t flags) {
  if (t->n == t->cap) {
    const uint32_t cap = t->cap ? t->cap * 2 : 64;
    Take *v = realloc(t->t, cap * sizeof *v);
    if (!v) return 0;
    t->t = v; t->cap = cap;
  }
  atomic_store_explicit(&h->dirty[c], 0, memory_order_seq_cst);   // before the read: a later write marks again
  h->inflight[c]++;
  t->t[t->n++] = (Take){h, c, ++h->rseq, 0, flags};
  return 1;
}
static void takes_read(Takes *t) {                     // no lock held
  const size_t need = (size_t)t->n * DCHUNK_BYTES;
  if (need > t->bufcap) {
    uint8_t *b = realloc(t->buf, need);
    if (!b) { for (uint32_t i = 0; i < t->n; i++) t->t[i].ok = 0; return; }
    t->buf = b; t->bufcap = need;
  }
  for (uint32_t i = 0; i < t->n; i++) {
    const Take *k = &t->t[i];
    const uint32_t first = k->c * XNREC_DESC_CHUNK, nslots = k->h->nviews - first < XNREC_DESC_CHUNK ? k->h->nviews - first : XNREC_DESC_CHUNK;
    t->t[i].ok = DM.rd(DM.ctx, k->h->va + (uint64_t)first * DSLOT, t->buf + (size_t)i * DCHUNK_BYTES, (size_t)nslots * DSLOT);
  }
}
static uint32_t takes_apply(Takes *t, uint32_t *unhooked_found) {   // DM held
  uint32_t changed = 0;
  for (uint32_t i = 0; i < t->n; i++) {
    Take *k = &t->t[i];
    DHeap *h = k->h;
    h->inflight[k->c]--;
    if (k->seq < h->aseq[k->c]) continue;                         // a newer read of this chunk was applied already
    h->aseq[k->c] = k->seq;
    // An unhooked candidate whose chunk was marked since (a hooked write landed during the read) is a hooked change.
    uint32_t fl = k->flags;
    if (fl & XNREC_HC_UNHOOKED && atomic_load_explicit(&h->dirty[k->c], memory_order_seq_cst)) fl &= ~(uint32_t)XNREC_HC_UNHOOKED;
    if (apply_chunk(h, k->c, t->buf + (size_t)i * DCHUNK_BYTES, k->ok, fl)) {
      changed++;
      if (fl & XNREC_HC_UNHOOKED) {
        if (unhooked_found) (*unhooked_found)++;
        if (++h->unhooked >= XNREC_UNHOOKED_SCAN) h->scan = 1;
      }
    }
  }
  t->n = 0;
  return changed;
}
static void takes_free(Takes *t) { free(t->t); free(t->buf); memset(t, 0, sizeof *t); }

static uint64_t heap_combined(const DHeap *h) {
  uint64_t v = h->va ^ ((uint64_t)h->nviews * XNREC_HM);
  for (uint32_t c = 0; c < h->nchunks; c++) {
    if (h->unreadable[c]) return 0;
    v = xnrecHashStep(v, h->hash[c]);
  }
  return v ? v : 1;
}

// The heap slot for va with nviews descriptors (DM held), made when missing (`api_all`: every slot counts as written
// through the API, for a heap first seen at a submit). NULL: no room or no memory.
static DHeap *heap_slot(uint64_t va, uint32_t nviews, int api_all) {
  DHeap *h = NULL;
  for (uint32_t i = 0; i < DM.nh && !h; i++)
    if (DM.h[i].va == va && !atomic_load_explicit(&DM.h[i].retired, memory_order_relaxed)) h = &DM.h[i];
  if (h && h->nviews != nviews) {
    atomic_store_explicit(&h->retired, 1, memory_order_release);   // kept: xnrecDescWrite may still look at it
    h = NULL;
  }
  if (!h) {
    if (DM.nh == MAX_HEAPS) return NULL;
    const uint32_t nc = (nviews + XNREC_DESC_CHUNK - 1) / XNREC_DESC_CHUNK;
    DHeap n = {.va = va, .nviews = nviews, .nchunks = nc, .scan = DM.mode == XNREC_DESC_SCAN};
    n.shadow = malloc((size_t)nviews * DSLOT);
    n.hash = calloc(nc, sizeof *n.hash);
    n.dirty = malloc(nc);
    n.seen = calloc(nc, 1);
    n.unreadable = calloc(nc, 1);
    n.api = malloc(nviews ? nviews : 1);
    n.inflight = calloc(nc, sizeof *n.inflight);
    n.aseq = calloc(nc, sizeof *n.aseq);
    if (!n.shadow || !n.hash || !n.dirty || !n.seen || !n.unreadable || !n.api || !n.inflight || !n.aseq) { dheap_free(&n); return NULL; }
    for (uint32_t c = 0; c < nc; c++) atomic_init(&n.dirty[c], 1);
    for (uint32_t k = 0; k < nviews; k++) atomic_init(&n.api[k], api_all ? 1 : 0);
    h = &DM.h[DM.nh];
    *h = n;
    DM.nh++;
    atomic_store_explicit(&DM.nh_pub, DM.nh, memory_order_release);
  }
  return h;
}

void xnrecDescHeap(uint64_t va, uint32_t nviews) {
  if (!xnrecDescOn() || !va || !nviews) return;
  if (DM.mode == XNREC_DESC_LOG) {
    pthread_mutex_lock(&LH.mu);
    const uint32_t k = atomic_load_explicit(&LH.cnt, memory_order_relaxed);
    if (k < MAX_HEAPS) {
      LH.va[k] = va;
      LH.n[k] = nviews;
      xnrecU64x2(XNREC_DESCHEAP, va, nviews);
      atomic_store_explicit(&LH.cnt, k + 1, memory_order_release);
    }
    pthread_mutex_unlock(&LH.mu);
    return;
  }
  pthread_mutex_lock(&DM.mu);
  (void)heap_slot(va, nviews, 0);
  pthread_mutex_unlock(&DM.mu);
}

// Take the chunks of heap va that a submit must read (DM held): written since, never read, SCAN, or in flight.
static DHeap *heap_take(uint64_t va, uint32_t nviews, Takes *t) {
  DHeap *h = heap_slot(va, nviews, 1);
  if (!h) return NULL;
  for (uint32_t c = 0; c < h->nchunks; c++)
    if (h->scan || !h->seen[c] || h->inflight[c] || atomic_load_explicit(&h->dirty[c], memory_order_relaxed)) take_add(t, h, c, 0);
  return h;
}

// The whole-heap check for writes the hooks did not see (HOOK mode). It reads every quiet chunk with no lock held
// (the recorder's writer thread runs it about every 100 ms; tests call it directly), then applies them: a changed
// chunk nobody marked is UNHOOKED. Returns chunks found changed.
uint32_t xnrecDescCheck(void) {
  if (!xnrecDescOn()) return 0;
  Takes t = {0};
  pthread_mutex_lock(&DM.mu);
  for (uint32_t i = 0; DM.mode == XNREC_DESC_HOOK && i < DM.nh; i++) {
    DHeap *h = &DM.h[i];
    if (!h->shadow || h->scan || atomic_load_explicit(&h->retired, memory_order_relaxed)) continue;   // SCAN: read at every submit
    for (uint32_t c = 0; c < h->nchunks; c++) {
      const int hooked = atomic_load_explicit(&h->dirty[c], memory_order_seq_cst) || !h->seen[c] || h->inflight[c];
      take_add(&t, h, c, hooked ? 0u : XNREC_HC_UNHOOKED);
    }
  }
  pthread_mutex_unlock(&DM.mu);
  takes_read(&t);
  pthread_mutex_lock(&DM.mu);
  uint32_t found = 0;
  const uint32_t changed = takes_apply(&t, &found);
  pthread_mutex_unlock(&DM.mu);
  takes_free(&t);
  return changed;
}

void xnrecDescWriteBytes(uint64_t va, const void *src, uint64_t bytes) {
  if (!xnrecDescOn() || !bytes) return;
  if (DM.mode != XNREC_DESC_LOG) { xnrecDescWrite(va, bytes); return; }
  const uint32_t n = atomic_load_explicit(&LH.cnt, memory_order_acquire);
  for (uint32_t i = 0; i < n; i++) {
    const uint64_t hva = LH.va[i], hb = (uint64_t)LH.n[i] * DSLOT;
    if (va >= hva + hb || va + bytes <= hva) continue;
    const uint64_t lo = va > hva ? va : hva, hi = va + bytes < hva + hb ? va + bytes : hva + hb;
    struct { XnrecDwHdr h; uint8_t b[XNREC_DW_MAX]; } rec;
    for (uint64_t at = lo; at < hi;) {
      const uint32_t k = hi - at < XNREC_DW_MAX ? (uint32_t)(hi - at) : XNREC_DW_MAX;
      rec.h = (XnrecDwHdr){at, k, 0};
      memcpy(rec.b, (const uint8_t *)src + (at - va), k);
      xnrecEmit(XNREC_DESCWRITE, &rec, (uint32_t)(sizeof rec.h + k));
      at += k;
    }
  }
}

void xnrecDescWrite(uint64_t va, uint64_t bytes) {
  if (!xnrecDescOn() || !bytes) return;
  const uint32_t n = atomic_load_explicit(&DM.nh_pub, memory_order_acquire);
  for (uint32_t i = 0; i < n; i++) {
    DHeap *h = &DM.h[i];
    const uint64_t hb = (uint64_t)h->nviews * DSLOT;
    if (va >= h->va + hb || va + bytes <= h->va) continue;
    const uint64_t lo = va > h->va ? va - h->va : 0, hi = (va + bytes < h->va + hb ? va + bytes : h->va + hb) - h->va;
    for (uint64_t k = lo / DSLOT; k < (hi + DSLOT - 1) / DSLOT; k++) atomic_store_explicit(&h->api[k], 1, memory_order_relaxed);
    for (uint64_t c = lo / DCHUNK_BYTES; c <= (hi - 1) / DCHUNK_BYTES; c++) atomic_store_explicit(&h->dirty[c], 1, memory_order_seq_cst);
  }
}

// Notes per list and stream: root descriptors, vertex buffers, spill tables seen while a list records.
typedef struct Note {
  const void *key;
  XnrecDrEnt *v;
  uint32_t n, cap;
  struct Note *next;
} Note;
static struct {
  pthread_mutex_t mu;
  Note *list[NOTE_BUCKETS], *stream[NOTE_BUCKETS];
} LM = {.mu = PTHREAD_MUTEX_INITIALIZER};

static uint32_t nbucket(const void *p) { return (uint32_t)(((uintptr_t)p >> 4) * 0x9e3779b1u >> 20) & (NOTE_BUCKETS - 1); }
static Note **note_find(Note **tab, const void *key) {
  Note **pp = &tab[nbucket(key)];
  while (*pp && (*pp)->key != key) pp = &(*pp)->next;
  return pp;
}
static void note_drop(Note **tab, const void *key) {
  Note **pp = note_find(tab, key);
  Note *n = *pp;
  if (!n) return;
  *pp = n->next;
  free(n->v);
  free(n);
}
static int cmp_ent(const void *a, const void *b) { return memcmp(a, b, sizeof(XnrecDrEnt)); }
static void note_uniq(Note *n) {
  if (n->n < 2) return;
  qsort(n->v, n->n, sizeof *n->v, cmp_ent);
  uint32_t m = 1;
  for (uint32_t i = 1; i < n->n; i++) if (memcmp(&n->v[i], &n->v[m - 1], sizeof *n->v)) n->v[m++] = n->v[i];
  n->n = m;
}

void xnrecListNote(const void *list, uint32_t kind, uint32_t aux, uint64_t a, uint64_t b) {
  if (!xnrecDescOn() || !list) return;
  pthread_mutex_lock(&LM.mu);
  Note **pp = note_find(LM.list, list);
  if (!*pp) {
    *pp = calloc(1, sizeof **pp);
    if (*pp) (*pp)->key = list;
  }
  Note *n = *pp;
  if (n) {
    XnrecDrEnt e;
    memset(&e, 0, sizeof e);
    e.a = a; e.b = b; e.kind = kind; e.aux = aux;
    if (!n->n || memcmp(&n->v[n->n - 1], &e, sizeof e)) {
      if (n->n == n->cap) {
        if (n->cap >= 4096) note_uniq(n);
        if (n->n == n->cap) {
          uint32_t cap = n->cap ? n->cap * 2 : 16;
          XnrecDrEnt *v = realloc(n->v, cap * sizeof *v);
          if (v) { n->v = v; n->cap = cap; }
        }
      }
      if (n->n < n->cap) n->v[n->n++] = e;
    }
  }
  pthread_mutex_unlock(&LM.mu);
}
void xnrecListReset(const void *list) {
  if (!xnrecDescOn() || !list) return;
  pthread_mutex_lock(&LM.mu);
  note_drop(LM.list, list);
  pthread_mutex_unlock(&LM.mu);
}
// The key of a stream's notes: its binds array (the closed list's memory). A submit runs a copy of the list's ExecStream (gfx_queue.c
// `s->s = b->s`, with patched draws), so the struct's own address never reaches exec put; the binds pointer is shared by every copy and
// lives as long as the list's blob. A stream without binds has no draw or dispatch and never asks.
static const void *stream_key(const void *exec_stream) {
  const ExecStream *s = exec_stream;
  return s->binds ? (const void *)s->binds : exec_stream;
}
void xnrecListClose(const void *list, const void *exec_stream) {
  if (!xnrecDescOn() || !exec_stream) return;
  exec_stream = stream_key(exec_stream);
  pthread_mutex_lock(&LM.mu);
  note_drop(LM.stream, exec_stream);
  Note **pp = list ? note_find(LM.list, list) : NULL;
  Note *n = pp ? *pp : NULL;
  if (n) *pp = n->next;
  else n = calloc(1, sizeof *n);                                   // a list with no root arguments: known, empty
  if (n) {
    note_uniq(n);
    n->key = exec_stream;
    Note **sp = note_find(LM.stream, exec_stream);
    n->next = NULL;
    *sp = n;
  }
  pthread_mutex_unlock(&LM.mu);
}
void xnrecStreamGone(const void *exec_stream) {
  if (!xnrecOn() || !exec_stream) return;
  exec_stream = stream_key(exec_stream);
  pthread_mutex_lock(&LM.mu);
  note_drop(LM.stream, exec_stream);
  pthread_mutex_unlock(&LM.mu);
}

// Shaders (SHADERCODE, DE_SHADER).
typedef struct PsoNote { const void *pso; uint64_t dig[4]; struct PsoNote *next; } PsoNote;
static struct {
  PsoNote *pso[NOTE_BUCKETS];
  uint64_t *seen;            // open addressing, 0 = empty
  uint32_t cap, n;
} SM;

static void shaders_reset(void) {          // a new recording re-emits every shader
  pthread_mutex_lock(&LM.mu);
  free(SM.seen);
  SM.seen = NULL;
  SM.cap = SM.n = 0;
  pthread_mutex_unlock(&LM.mu);
}

uint64_t xnrecShaderDigest(const void *code, size_t bytes) {
  const uint8_t *b = code;
  uint64_t d = 0;
  if (b && bytes >= 20 && memcmp(b, "DXBC", 4) == 0) memcpy(&d, b + 4, 8);
  else if (b) {
    d = XNREC_H0;
    for (size_t i = 0; i < bytes; i++) d = xnrecHashStep(d, b[i]);
  }
  return d ? d : 1;
}
static int seen_add(uint64_t d) {          // LM held; 1 when new
  if (SM.n * 2 >= SM.cap) {
    const uint32_t cap = SM.cap ? SM.cap * 2 : 4096;
    uint64_t *t = calloc(cap, sizeof *t);
    if (!t) return 0;
    for (uint32_t i = 0; i < SM.cap; i++) {
      if (!SM.seen[i]) continue;
      uint32_t h = (uint32_t)(SM.seen[i] * XNREC_HM >> 40) & (cap - 1);
      while (t[h]) h = (h + 1) & (cap - 1);
      t[h] = SM.seen[i];
    }
    free(SM.seen);
    SM.seen = t;
    SM.cap = cap;
  }
  uint32_t h = (uint32_t)(d * XNREC_HM >> 40) & (SM.cap - 1);
  while (SM.seen[h]) {
    if (SM.seen[h] == d) return 0;
    h = (h + 1) & (SM.cap - 1);
  }
  SM.seen[h] = d;
  SM.n++;
  return 1;
}

void xnrecPsoShader(const void *pso, uint32_t slot, const void *code, size_t bytes) {
  if (!xnrecDescOn() || !pso || slot > 3) return;
  const uint64_t d = xnrecShaderDigest(code, bytes);
  pthread_mutex_lock(&LM.mu);
  PsoNote **pp = &SM.pso[nbucket(pso)];
  while (*pp && (*pp)->pso != pso) pp = &(*pp)->next;
  if (!*pp && (*pp = calloc(1, sizeof **pp))) (*pp)->pso = pso;
  if (*pp) (*pp)->dig[slot] = d;
  const int fresh = code && bytes && bytes <= 0xffffffffu && seen_add(d);
  if (fresh) {                                   // under LM: a digest's records are never interleaved with another copy
    struct { XnrecScHdr h; uint8_t b[XNREC_SC_MAX]; } rec;
    uint32_t done = 0;
    do {
      const uint32_t k = (uint32_t)bytes - done < XNREC_SC_MAX ? (uint32_t)bytes - done : XNREC_SC_MAX;
      rec.h = (XnrecScHdr){d, (uint32_t)bytes, done, k, slot};
      memcpy(rec.b, (const uint8_t *)code + done, k);
      xnrecEmit(XNREC_SHADERCODE, &rec, (uint32_t)(sizeof rec.h + k));
      done += k;
    } while (done < bytes);
  }
  pthread_mutex_unlock(&LM.mu);
}

void xnrecListPso(const void *list, const void *pso) {
  if (!xnrecDescOn() || !list || !pso) return;
  uint64_t dig[4] = {0};
  int known = 0;
  pthread_mutex_lock(&LM.mu);
  for (PsoNote *n = SM.pso[nbucket(pso)]; n; n = n->next)
    if (n->pso == pso) { memcpy(dig, n->dig, sizeof dig); known = 1; break; }
  pthread_mutex_unlock(&LM.mu);
  if (!known) { xnrecListNote(list, XNREC_DE_SHADER, 0xffu, 0, 0); return; }
  for (uint32_t k = 0; k < 4; k++) if (dig[k]) xnrecListNote(list, XNREC_DE_SHADER, k, dig[k], 0);
}

typedef struct { XnrecDrEnt *v; uint32_t n, cap; } EntVec;
static void ent_add(EntVec *e, uint32_t kind, uint32_t aux, uint64_t a, uint64_t b) {
  if (e->n == e->cap) {
    uint32_t cap = e->cap ? e->cap * 2 : 32;
    XnrecDrEnt *v = realloc(e->v, cap * sizeof *v);
    if (!v) return;
    e->v = v; e->cap = cap;
  }
  XnrecDrEnt x;
  memset(&x, 0, sizeof x);
  x.a = a; x.b = b; x.kind = kind; x.aux = aux;
  e->v[e->n++] = x;
}

static void emit_dr(uint64_t tok, uint32_t nops, uint32_t flags, const XnrecDrEnt *v, uint32_t n) {
  struct { XnrecDrHdr h; XnrecDrEnt e[XNREC_DR_MAX]; } rec;
  uint32_t done = 0;
  do {
    const uint32_t k = n - done < XNREC_DR_MAX ? n - done : XNREC_DR_MAX;
    rec.h = (XnrecDrHdr){tok, done, k, nops, flags};
    if (k) memcpy(rec.e, v + done, k * sizeof *v);
    xnrecEmit(XNREC_DESCRANGES, &rec, (uint32_t)(sizeof rec.h + k * sizeof rec.e[0]));
    done += k;
  } while (done < n);
}

void xnrecDescRanges(uint64_t tok, const void *exec_stream) {
  const ExecStream *s = exec_stream;
  if (!xnrecDescOn() || !s) return;
  const uint32_t nops = s->ndraws + s->ndispatches;
  if (!nops) return;
  EntVec e = {0};
  uint32_t flags = 0;
  // Heaps of every bind a draw or dispatch uses; their own pages are raw reads (descriptor loads).
  uint64_t hv[8]; uint32_t hn[8], nheaps = 0;
  for (uint32_t i = 0; i < nops; i++) {
    const uint32_t bi = i < s->ndraws ? s->draws[i].bind : s->dispatches[i - s->ndraws].bind;
    if (!s->binds || bi >= s->nbinds) continue;
    const ExecBind *b = &s->binds[bi];
    if (b->view_heap && b->nviews) {
      uint32_t k = 0;
      while (k < nheaps && !(hv[k] == b->view_heap && hn[k] == b->nviews)) k++;
      if (k == nheaps && nheaps < 8) { hv[nheaps] = b->view_heap; hn[nheaps] = b->nviews; nheaps++; }
    }
    if (b->sampler_heap && b->nsamplers) ent_add(&e, XNREC_DE_RANGE, XNREC_DR_SAMPLER_HEAP, b->sampler_heap, (uint64_t)b->nsamplers * 16u);
  }
  for (uint32_t i = 0; i < s->ndraws; i++) {
    const ExecDraw *d = &s->draws[i];
    if (d->flags & EXEC_DRAW_INDEXED && d->index_va) ent_add(&e, XNREC_DE_RANGE, XNREC_DR_IB, d->index_va, d->index_bytes);
    if (d->flags & EXEC_DRAW_INDIRECT && d->args_va) ent_add(&e, XNREC_DE_RANGE, XNREC_DR_ARGS, d->args_va, (uint64_t)d->args_stride * (d->args_max ? d->args_max : 1u) + 20u);
    if (d->count_va) ent_add(&e, XNREC_DE_RANGE, XNREC_DR_COUNT, d->count_va, 4);
  }
  for (uint32_t i = 0; i < s->ndispatches; i++) {
    const ExecDispatch *d = &s->dispatches[i];
    if (d->flags & EXEC_DRAW_INDIRECT && d->args_va) ent_add(&e, XNREC_DE_RANGE, XNREC_DR_ARGS, d->args_va, (uint64_t)d->args_stride * (d->args_max ? d->args_max : 1u) + 12u);
  }
  pthread_mutex_lock(&LM.mu);
  Note *n = *note_find(LM.stream, stream_key(s));
  if (n) for (uint32_t i = 0; i < n->n; i++) ent_add(&e, n->v[i].kind, n->v[i].aux, n->v[i].a, n->v[i].b);
  else flags |= XNREC_DR_NO_ROOTS;
  pthread_mutex_unlock(&LM.mu);
  if (DM.mode == XNREC_DESC_LOG) {                                // the reader rebuilds the heaps from DESCWRITE
    for (uint32_t k = 0; k < nheaps; k++) ent_add(&e, XNREC_DE_HEAP, hn[k], hv[k], 0);
    if (e.n > 1) {
      qsort(e.v, e.n, sizeof *e.v, cmp_ent);
      uint32_t m = 1;
      for (uint32_t i = 1; i < e.n; i++) if (memcmp(&e.v[i], &e.v[m - 1], sizeof *e.v)) e.v[m++] = e.v[i];
      e.n = m;
    }
    emit_dr(tok, nops, flags, e.v, e.n);
    free(e.v);
    return;
  }
  // Take the chunks to read (DM), read them with no lock held, then apply them and name each heap's state (DM).
  Takes t = {0};
  DHeap *hp[8] = {0};
  pthread_mutex_lock(&DM.mu);
  for (uint32_t k = 0; k < nheaps; k++) hp[k] = heap_take(hv[k], hn[k], &t);
  pthread_mutex_unlock(&DM.mu);
  takes_read(&t);
  pthread_mutex_lock(&DM.mu);
  takes_apply(&t, NULL);
  for (uint32_t k = 0; k < nheaps; k++) ent_add(&e, XNREC_DE_HEAP, hn[k], hv[k], hp[k] ? heap_combined(hp[k]) : 0);
  if (e.n > 1) {                                                   // distinct entries, in a fixed order
    qsort(e.v, e.n, sizeof *e.v, cmp_ent);
    uint32_t m = 1;
    for (uint32_t i = 1; i < e.n; i++) if (memcmp(&e.v[i], &e.v[m - 1], sizeof *e.v)) e.v[m++] = e.v[i];
    e.n = m;
  }
  emit_dr(tok, nops, flags, e.v, e.n);
  pthread_mutex_unlock(&DM.mu);
  takes_free(&t);
  free(e.v);
}

// One ticket's page runs, split over records of XNREC_RP_MAX runs; the last carries XNREC_RP_LAST.
void xnrecRawpages(uint64_t ticket, uint32_t flags, uint32_t npages_r, uint32_t npages_w, const XnrecRpRun *runs, uint32_t n) {
  struct { XnrecRpHdr h; XnrecRpRun r[XNREC_RP_MAX]; } rec;
  uint32_t done = 0;
  do {
    const uint32_t k = n - done < XNREC_RP_MAX ? n - done : XNREC_RP_MAX;
    const uint32_t last = done + k == n ? XNREC_RP_LAST : 0u;
    rec.h = (XnrecRpHdr){ticket, done, k, (flags & ~XNREC_RP_LAST) | last, npages_r, npages_w, 0u};
    if (k) memcpy(rec.r, runs + done, k * sizeof rec.r[0]);
    xnrecEmit(XNREC_RAWPAGES, &rec, (uint32_t)(sizeof rec.h + k * sizeof rec.r[0]));
    done += k;
  } while (done < n);
}
