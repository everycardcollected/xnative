// Metal allocation ledger and owner of the residency sets.
// Pure C11, zero Metal dependency, strict leaf mutex (`l->mu`).
#include "xn_ledger.h"
#include "xn_stream_pace.h"   // xnPaceLedgerFlushDue
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
  SLOT_EMPTY     = 0,
  SLOT_LIVE      = 1,
  SLOT_TOMBSTONE = 2,
};

typedef struct {
  const void *alloc;
  uint64_t bytes;
  uintptr_t owner;
  uint64_t add_gen; // commit_gen + 1 when added/made resident; committed iff resident && add_gen <= l->commit_gen
  uint8_t state;
  uint8_t cls;
  uint8_t resident; // 1 = member of Metal residency set; 0 = tracked physical allocation not yet wired
} Entry;

typedef struct { uint64_t cnt, ns, ns_max, slow; } CallStat;

struct XnLedger {
  pthread_mutex_t mu;
  // Residency requests run WITHOUT mu. `cv` (with mu) reports each one's end.
  pthread_cond_t cv;
  XnLedgerResidencyOps rops;
  uint32_t req_inflight;                          // requests handed out under mu and not finished; Destroy waits for 0
  uint64_t wait_gen[XN_LEDGER_BUCKET_COUNT];       // newest add commit whose own request a committer must wait for
  uint64_t resid_gen[XN_LEDGER_BUCKET_COUNT];      // newest commit_gen a completed request covers (it started after it)
  CallStat req[XN_LEDGER_REQ_PATH_COUNT];
  CallStat commit_call, req_wait;
  uint64_t resid_rm_only;                          // commits that carried no add, so issued no request
  int reported;
  XnLedgerBackend backend;
  Entry *tab;
  uint32_t cap;   // power of 2
  uint32_t used;  // live + tombstones
  uint32_t live;
  uint64_t commit_gen[XN_LEDGER_BUCKET_COUNT];
  uint32_t pending_adds[XN_LEDGER_BUCKET_COUNT];
  uint32_t pending_removes[XN_LEDGER_BUCKET_COUNT];
  uint64_t pending_remove_bytes[XN_LEDGER_BUCKET_COUNT];
  uint64_t pending_add_bytes[XN_LEDGER_BUCKET_COUNT];
  XnLedgerResidRec since[XN_LEDGER_BUCKET_COUNT];      // the sums since the set's last request was handed out
  XnLedgerResidRec quiet[XN_LEDGER_BUCKET_COUNT];
  XnLedgerResidWatch watch;                            // all but the *_since
  // What xnLedgerResidWatch reads without mu: a copy of `watch`, written with mu held; the count is odd while it is written.
  _Atomic uint64_t watch_seq, watch_pub[sizeof(XnLedgerResidWatch) / 8];
  _Atomic uint64_t running_since[XN_LEDGER_BUCKET_COUNT], set_commit_since;
  uint64_t cls_count[XN_LEDGER_CLASS_COUNT];
  uint64_t cls_bytes[XN_LEDGER_CLASS_COUNT];
  uint64_t cls_peak_bytes[XN_LEDGER_CLASS_COUNT];
  uint64_t live_bytes;
  uint64_t peak_bytes;
  uint64_t budget_bytes;
  uint64_t pressure_budget_bytes;
  uint64_t total_adds;
  uint64_t total_removes;
  uint64_t total_commits;
  uint64_t commits_by_reason[XN_LEDGER_COMMIT_REASON_COUNT];
  uint64_t commits_by_bucket[XN_LEDGER_BUCKET_COUNT];
  uint64_t residency_requests;
  uint64_t double_adds;
  uint64_t unknown_removes;
  int pinned;
  // xnLedgerSetRemovePacing (0 / 0 = off) and the paced flush counters (paced_busy: relaxed atomic, it is
  // counted without the lock).
  uint32_t pace_count;
  uint64_t pace_bytes;
  uint64_t paced_flushes, paced_busy, paced_not_due;
};

static inline uint32_t hash_ptr(const void *p) {
  uint64_t x = (uint64_t)(uintptr_t)p;
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdull;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ull;
  x ^= x >> 33;
  return (uint32_t)x;
}

static int rehash_locked(XnLedger *l, uint32_t new_cap) {
  Entry *nt = calloc(new_cap, sizeof *nt);
  if (!nt) return 0;
  uint32_t mask = new_cap - 1u;
  uint32_t nlive = 0;
  for (uint32_t i = 0; i < l->cap; i++) {
    if (l->tab[i].state != SLOT_LIVE) continue;
    uint32_t idx = hash_ptr(l->tab[i].alloc) & mask;
    while (nt[idx].state == SLOT_LIVE) idx = (idx + 1u) & mask;
    nt[idx] = l->tab[i];
    nlive++;
  }
  free(l->tab);
  l->tab = nt;
  l->cap = new_cap;
  l->used = nlive;
  l->live = nlive;
  return 1;
}

static int ensure_room_locked(XnLedger *l) {
  if (!l->cap) return rehash_locked(l, 256u);
  // Rehash when occupied slots (live + tombstones) exceed 60% of table capacity.
  if ((uint64_t)(l->used + 1u) * 5u > (uint64_t)l->cap * 3u) {
    uint32_t want = l->cap;
    if ((uint64_t)(l->live + 1u) * 5u > (uint64_t)l->cap * 2u) {
      if (want > (1u << 28)) return 0;
      want *= 2u;
    }
    return rehash_locked(l, want);
  }
  return 1;
}

static Entry *find_locked(XnLedger *l, const void *alloc, uint32_t *out_insert_idx) {
  if (!l->cap || !alloc) return NULL;
  uint32_t mask = l->cap - 1u;
  uint32_t idx = hash_ptr(alloc) & mask;
  uint32_t first_tomb = UINT32_MAX;
  for (uint32_t probe = 0; probe < l->cap; probe++) {
    Entry *e = &l->tab[idx];
    if (e->state == SLOT_EMPTY) {
      if (out_insert_idx) *out_insert_idx = (first_tomb != UINT32_MAX) ? first_tomb : idx;
      return NULL;
    }
    if (e->state == SLOT_TOMBSTONE) {
      if (first_tomb == UINT32_MAX) first_tomb = idx;
    } else if (e->alloc == alloc) {
      return e;
    }
    idx = (idx + 1u) & mask;
  }
  if (out_insert_idx) *out_insert_idx = first_tomb;
  return NULL;
}

XnLedger *xnLedgerCreate(const XnLedgerBackend *backend, uint64_t budget_bytes) {
  XnLedger *l = calloc(1, sizeof *l);
  if (!l) return NULL;
  if (pthread_mutex_init(&l->mu, NULL) != 0) {
    free(l);
    return NULL;
  }
  if (pthread_cond_init(&l->cv, NULL) != 0) {
    pthread_mutex_destroy(&l->mu);
    free(l);
    return NULL;
  }
  if (backend) l->backend = *backend;
  l->budget_bytes = budget_bytes ? budget_bytes : XN_LEDGER_DEFAULT_BUDGET_BYTES;
  l->pressure_budget_bytes = (budget_bytes > XN_LEDGER_DEFAULT_PRESSURE_48G_BYTES)
                                 ? budget_bytes
                                 : XN_LEDGER_DEFAULT_PRESSURE_48G_BYTES;
  if (!rehash_locked(l, 256u)) {
    pthread_cond_destroy(&l->cv);
    pthread_mutex_destroy(&l->mu);
    free(l);
    return NULL;
  }
  return l;
}

void xnLedgerPinForShutdown(XnLedger *l) {
  if (!l) return;
  pthread_mutex_lock(&l->mu);
  l->pinned = 1;
  pthread_mutex_unlock(&l->mu);
}

int xnLedgerIsPinned(const XnLedger *l) {
  if (!l) return 0;
  XnLedger *ml = (XnLedger *)l;
  pthread_mutex_lock(&ml->mu);
  int p = ml->pinned;
  pthread_mutex_unlock(&ml->mu);
  return p;
}

void xnLedgerDestroy(XnLedger *l) {
  if (!l) return;
  void (*destroy_fn)(void *) = NULL;
  void *ctx = NULL;
  pthread_mutex_lock(&l->mu);
  if (l->pinned) {
    pthread_mutex_unlock(&l->mu);
    return;
  }
  // A request in flight still uses the backend and this ledger.
  while (l->req_inflight) pthread_cond_wait(&l->cv, &l->mu);
  destroy_fn = l->backend.destroy;
  ctx = l->backend.ctx;
  free(l->tab);
  l->tab = NULL;
  l->cap = l->used = l->live = 0;
  pthread_mutex_unlock(&l->mu);
  if (destroy_fn) destroy_fn(ctx);
  pthread_cond_destroy(&l->cv);
  pthread_mutex_destroy(&l->mu);
  free(l);
}

static inline uint64_t sat_add_u64(uint64_t a, uint64_t b) {
  return (UINT64_MAX - a < b) ? UINT64_MAX : (a + b);
}

static int add_impl(XnLedger *l, const void *alloc, XnLedgerClass cls, uint64_t bytes, uintptr_t owner, int want_resident, int count_dup) {
  if (!l || !alloc) return 0;
  if ((uint32_t)cls >= XN_LEDGER_CLASS_COUNT) cls = XN_LEDGER_EXEC_MISC;
  pthread_mutex_lock(&l->mu);
  // Check existing entry BEFORE growing so duplicate/ensure lookups never trigger unnecessary rehash or fail on cap.
  uint32_t ins = UINT32_MAX;
  Entry *existing = find_locked(l, alloc, &ins);
  if (existing) {
    if (count_dup) l->double_adds++;
    if (want_resident && !existing->resident) {
      uint32_t bk = (uint32_t)xnLedgerClassBucket((XnLedgerClass)existing->cls);
      existing->resident = 1u;
      existing->add_gen = l->commit_gen[bk] + 1ull;
      if (l->backend.add) l->backend.add(l->backend.ctx, bk, alloc);
      l->pending_adds[bk]++;
      l->pending_add_bytes[bk] = sat_add_u64(l->pending_add_bytes[bk], existing->bytes);
    }
    pthread_mutex_unlock(&l->mu);
    return 0;
  }
  if (!ensure_room_locked(l)) {
    uint32_t live = l->live, cap = l->cap;
    pthread_mutex_unlock(&l->mu);
    fprintf(stderr, "[RED] xn_ledger: OOM/capacity overflow growing ledger table (live=%u cap=%u)\n", live, cap);
    abort();
  }
  ins = UINT32_MAX;
  (void)find_locked(l, alloc, &ins);
  if (ins == UINT32_MAX) {
    uint32_t live = l->live, cap = l->cap;
    pthread_mutex_unlock(&l->mu);
    fprintf(stderr, "[RED] xn_ledger: no insert slot after rehash (live=%u cap=%u)\n", live, cap);
    abort();
  }
  uint32_t bk = (uint32_t)xnLedgerClassBucket(cls);
  Entry *slot = &l->tab[ins];
  if (slot->state == SLOT_EMPTY) l->used++;
  slot->alloc = alloc;
  slot->bytes = bytes;
  slot->owner = owner;
  slot->add_gen = want_resident ? (l->commit_gen[bk] + 1ull) : 0ull;
  slot->state = SLOT_LIVE;
  slot->cls = (uint8_t)cls;
  slot->resident = want_resident ? 1u : 0u;
  l->live++;
  l->total_adds++;
  l->cls_count[cls]++;
  l->cls_bytes[cls] = sat_add_u64(l->cls_bytes[cls], bytes);
  if (l->cls_bytes[cls] > l->cls_peak_bytes[cls]) l->cls_peak_bytes[cls] = l->cls_bytes[cls];
  l->live_bytes = sat_add_u64(l->live_bytes, bytes);
  if (l->live_bytes > l->peak_bytes) l->peak_bytes = l->live_bytes;
  if (want_resident) {
    if (l->backend.add) l->backend.add(l->backend.ctx, bk, alloc);
    l->pending_adds[bk]++;
    l->pending_add_bytes[bk] = sat_add_u64(l->pending_add_bytes[bk], bytes);
  }
  pthread_mutex_unlock(&l->mu);
  return 1;
}

int xnLedgerAdd(XnLedger *l, const void *alloc, XnLedgerClass cls, uint64_t bytes, uintptr_t owner) {
  return add_impl(l, alloc, cls, bytes, owner, 1, 1);
}

int xnLedgerTrack(XnLedger *l, const void *alloc, XnLedgerClass cls, uint64_t bytes, uintptr_t owner) {
  return add_impl(l, alloc, cls, bytes, owner, 0, 1);
}

// What a commit leaves to do after l->mu is released.
// requestResidency is a kernel call (tens to hundreds of ms when the driver re-wires), so it never runs under mu: the
// set is retained under mu (Post.set), requested and released after the unlock. In detached mode that request is what
// wires the committed adds, and a committer that finds nothing pending (another thread committed its allocation) could
// submit GPU work before the other thread's request is done. So a committer first waits
// for the requests that cover adds in its scope (wait_gen / resid_gen). Adds, removes, removal flushes, snapshots and
// commits whose adds are already covered never wait, and nobody waits for a refresh that covers no new add.
#define RESID_SLOW_NS 20000000ull
typedef struct {
  void *retired;       // released strictly after the commit and the unlock
  void *set;           // retained residency set to request (rops.retain); released by rops.request_release
  int legacy;          // request through backend.request_residency (no rops): both sets at once
  uint64_t gen;        // commit_gen when the request was handed out: it covers every add committed so far
  uint32_t bk, path, n_added;
  uint64_t n_live;
  uint64_t commit_ns;  // backend.commit's own time, under mu
  XnLedgerResidRec rec;
} Post;

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void call_stat(CallStat *c, uint64_t ns) {
  c->cnt++;
  c->ns += ns;
  c->slow += ns >= RESID_SLOW_NS;
  if (ns > c->ns_max) c->ns_max = ns;
}
static uint64_t bucket_live_locked(const XnLedger *l, uint32_t bk) {
  uint64_t n = 0;
  for (uint32_t c = 0; c < XN_LEDGER_CLASS_COUNT; c++)
    if ((uint32_t)xnLedgerClassBucket((XnLedgerClass)c) == bk) n += l->cls_count[c];
  return n;
}
// Hand out a request of `bk`'s set. Returns 0 when there is no set to request.
static int post_request_locked(XnLedger *l, uint32_t bk, XnLedgerReqPath path, uint32_t n_added, Post *po) {
  if (!l->rops.retain || !l->rops.request_release) return 0;
  po->set = l->rops.retain(l->backend.ctx, bk);
  if (!po->set) return 0;
  po->bk = bk;
  po->path = (uint32_t)path;
  po->gen = l->commit_gen[bk];
  po->n_added = n_added;
  po->n_live = bucket_live_locked(l, bk);
  po->rec = l->since[bk];
  po->rec.bucket = bk;
  po->rec.path = (uint32_t)path;
  po->rec.n_live = po->n_live;
#if GPUSTALL_PLANT != 2   // tests/unit/test_gpustall.c
  l->since[bk] = (XnLedgerResidRec){0};
#endif
  l->req_inflight++;
  return 1;
}

static int commit_bucket_locked(XnLedger *l, uint32_t bk, XnLedgerCommitReason reason, Post *po) {
  if (bk >= XN_LEDGER_BUCKET_COUNT) return 0;
  const uint32_t n_added = l->pending_adds[bk];
  if (n_added == 0u && l->pending_removes[bk] == 0u) return 0;
  if (l->backend.commit) {
    const uint64_t t0 = now_ns();
    atomic_store_explicit(&l->set_commit_since, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), memory_order_relaxed);
    l->backend.commit(l->backend.ctx, bk);
    atomic_store_explicit(&l->set_commit_since, 0ull, memory_order_relaxed);
    po->commit_ns = now_ns() - t0;
    call_stat(&l->commit_call, po->commit_ns);
  }
  po->bk = bk;
  po->n_added = n_added;
  if (l->backend.detach_retired) po->retired = l->backend.detach_retired(l->backend.ctx, bk);
  l->since[bk].commits++;
  l->since[bk].rm_only_commits += n_added == 0u;
  l->since[bk].added_n += n_added;
  l->since[bk].added_bytes = sat_add_u64(l->since[bk].added_bytes, l->pending_add_bytes[bk]);
  l->since[bk].removed_n += l->pending_removes[bk];
  l->since[bk].removed_bytes = sat_add_u64(l->since[bk].removed_bytes, l->pending_remove_bytes[bk]);
  l->pending_add_bytes[bk] = 0ull;
  l->pending_adds[bk] = 0u;
  l->pending_removes[bk] = 0u;
  l->pending_remove_bytes[bk] = 0ull;
  l->commit_gen[bk]++;
  l->total_commits++;
  l->commits_by_reason[reason]++;
  l->commits_by_bucket[bk]++;
  if (n_added == 0u) {
    l->resid_rm_only++;   // nothing new to wire: no request
  } else {
    if (l->rops.on_commit && post_request_locked(l, bk, XN_LEDGER_REQ_COMMIT, n_added, po)) l->wait_gen[bk] = l->commit_gen[bk];
  }
  return 1;
}

_Static_assert(sizeof(XnLedgerResidWatch) % 8 == 0, "copied in words");
static void watch_publish_locked(XnLedger *l) {
  const uint64_t s = atomic_load_explicit(&l->watch_seq, memory_order_relaxed);
  atomic_store_explicit(&l->watch_seq, s + 1, memory_order_relaxed);
  for (size_t i = 0; i < sizeof l->watch / 8; i++) {
    uint64_t v;
    memcpy(&v, (const char *)&l->watch + i * 8, 8);
    atomic_store_explicit(&l->watch_pub[i], v, memory_order_release);   // after the odd count
  }
  atomic_store_explicit(&l->watch_seq, s + 2, memory_order_release);
}
// l->mu NOT held.
static void post_run_request(XnLedger *l, Post *po) {
  static const char *const path_name[XN_LEDGER_REQ_PATH_COUNT] = { "commit", "timer", "startup" };
  if (po->commit_ns >= RESID_SLOW_NS)
    fprintf(stderr, "[RESID] set commit took %.1f ms set=%s n_added=%u (ledger lock held)\n", (double)po->commit_ns / 1e6,
            po->bk == XN_LEDGER_BUCKET_STATIC ? "static" : "dynamic", po->n_added);
  if (!po->set && !po->legacy) return;
  const uint64_t up0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);   // the clock the watcher and the memory guard use
  if (!po->legacy) atomic_store_explicit(&l->running_since[po->bk], up0, memory_order_relaxed);
  const uint64_t t0 = now_ns();
  if (po->legacy) l->backend.request_residency(l->backend.ctx);
  else l->rops.request_release(po->set);
  po->set = NULL;
  const uint64_t t1 = now_ns(), ns = t1 - t0;
  if (ns >= RESID_SLOW_NS)
    fprintf(stderr, "[RESID] requestResidency took %.1f ms path=%s set=%s n_added=%u n_live=%llu up_ms=%.1f\n", (double)ns / 1e6,
            path_name[po->path], po->legacy ? "all" : po->bk == XN_LEDGER_BUCKET_STATIC ? "static" : "dynamic", po->n_added,
            (unsigned long long)po->n_live, (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - ns) / 1e6);   // when it began; [HOST_MEM_GUARD stall vm] has the same clock
  pthread_mutex_lock(&l->mu);
  call_stat(&l->req[po->path], ns);
  if (!po->legacy) {
    // Two requests of one set can overlap (a commit's and the timer's): only the newer one clears the mark.
    uint64_t mine = up0;
    atomic_compare_exchange_strong_explicit(&l->running_since[po->bk], &mine, 0ull, memory_order_relaxed, memory_order_relaxed);
    po->rec.start_ns = up0;
    po->rec.end_ns = up0 + ns;
    po->rec.prev_end_ns = l->watch.last[po->bk].end_ns;
    l->watch.last[po->bk] = po->rec;
    if (ns >= RESID_SLOW_NS) {
      const uint64_t k = l->watch.slow_total++ % XN_LEDGER_SLOW_RING;
      l->watch.slow[k] = po->rec;
      l->watch.quiet[k] = l->quiet[po->bk];
    } else {
      l->quiet[po->bk] = po->rec;
    }
    watch_publish_locked(l);
    if (po->gen > l->resid_gen[po->bk]) l->resid_gen[po->bk] = po->gen;
  }
  l->req_inflight--;
  pthread_cond_broadcast(&l->cv);
  pthread_mutex_unlock(&l->mu);
}
// The end of every committing call, l->mu NOT held: request, wait until need[] (NULL: nothing) is covered, release.
static void post_finish(XnLedger *l, Post *po, uint32_t n, const uint64_t need[XN_LEDGER_BUCKET_COUNT]) {
  void (*const release_fn)(void *) = l->backend.release_retired;   // l may go once the last request is reported
  for (uint32_t i = 0; i < n; i++) post_run_request(l, &po[i]);
  if (need && (need[0] || need[1])) {
    pthread_mutex_lock(&l->mu);
    if (l->resid_gen[0] < need[0] || l->resid_gen[1] < need[1]) {
      const uint64_t t0 = now_ns();
      while (l->resid_gen[0] < need[0] || l->resid_gen[1] < need[1]) pthread_cond_wait(&l->cv, &l->mu);
      call_stat(&l->req_wait, now_ns() - t0);
    }
    pthread_mutex_unlock(&l->mu);
  }
  // Retained retired allocations go strictly AFTER commit() AND strictly AFTER unlocking l->mu.
  if (release_fn)
    for (uint32_t i = 0; i < n; i++)
      if (po[i].retired) release_fn(po[i].retired);
}
_Static_assert(XN_LEDGER_BUCKET_COUNT == 2, "post_finish checks both buckets by hand");

static inline int dynamic_remove_threshold_hit_locked(const XnLedger *l) {
  const uint32_t pc = __atomic_load_n(&l->pace_count, __ATOMIC_RELAXED);
  const uint64_t pb = __atomic_load_n(&l->pace_bytes, __ATOMIC_RELAXED);
  const uint32_t cnt = (pc > XN_LEDGER_REMOVE_BATCH_COUNT) ? pc : XN_LEDGER_REMOVE_BATCH_COUNT;
  const uint64_t byt = (pb > XN_LEDGER_REMOVE_BATCH_BYTES) ? pb : XN_LEDGER_REMOVE_BATCH_BYTES;
  return l->pending_removes[XN_LEDGER_BUCKET_DYNAMIC] >= cnt ||
         l->pending_remove_bytes[XN_LEDGER_BUCKET_DYNAMIC] >= byt;
}

int xnLedgerSetResident(XnLedger *l, const void *alloc, int resident) {
  if (!l || !alloc) return 0;
  uint8_t want = resident ? 1u : 0u;
  Post post = {0};
  pthread_mutex_lock(&l->mu);
  Entry *e = find_locked(l, alloc, NULL);
  if (!e || e->resident == want) {
    pthread_mutex_unlock(&l->mu);
    return 0;
  }
  uint32_t bk = (uint32_t)xnLedgerClassBucket((XnLedgerClass)e->cls);
  e->resident = want;
  if (want) {
    e->add_gen = l->commit_gen[bk] + 1ull;
    if (l->backend.add) l->backend.add(l->backend.ctx, bk, alloc);
    l->pending_adds[bk]++;
    l->pending_add_bytes[bk] = sat_add_u64(l->pending_add_bytes[bk], e->bytes);
  } else {
    if (e->add_gen > l->commit_gen[bk] && l->pending_adds[bk] > 0u) {
      l->pending_adds[bk]--;
      l->pending_add_bytes[bk] -= e->bytes < l->pending_add_bytes[bk] ? e->bytes : l->pending_add_bytes[bk];
    }
    e->add_gen = 0ull;
    if (l->backend.remove) l->backend.remove(l->backend.ctx, bk, alloc);
    l->pending_removes[bk]++;
    l->pending_remove_bytes[bk] = sat_add_u64(l->pending_remove_bytes[bk], e->bytes);
    if (bk == XN_LEDGER_BUCKET_DYNAMIC && dynamic_remove_threshold_hit_locked(l)) {
      (void)commit_bucket_locked(l, XN_LEDGER_BUCKET_DYNAMIC, XN_LEDGER_COMMIT_TICKET, &post);
    }
  }
  pthread_mutex_unlock(&l->mu);
  post_finish(l, &post, 1u, NULL);
  return 1;
}

int xnLedgerEnsure(XnLedger *l, const void *alloc, XnLedgerClass cls, uint64_t bytes, uintptr_t owner) {
  return add_impl(l, alloc, cls, bytes, owner, 1, 0);
}

static void erase_entry_locked(XnLedger *l, Entry *e) {
  const void *alloc = e->alloc;
  uint64_t bytes = e->bytes;
  uint64_t add_gen = e->add_gen;
  uint8_t cls = e->cls;
  uint8_t was_resident = e->resident;
  e->state = SLOT_TOMBSTONE;
  e->alloc = NULL;
  e->bytes = 0;
  e->owner = 0;
  e->add_gen = 0;
  e->resident = 0;
  if (l->live) l->live--;
  l->total_removes++;
  if (cls < XN_LEDGER_CLASS_COUNT) {
    if (l->cls_count[cls]) l->cls_count[cls]--;
    if (__builtin_expect(l->cls_bytes[cls] == UINT64_MAX, 0)) {
      uint64_t s = 0;
      for (uint32_t i = 0; i < l->cap; i++) {
        if (l->tab[i].state == SLOT_LIVE && l->tab[i].cls == cls) s = sat_add_u64(s, l->tab[i].bytes);
      }
      l->cls_bytes[cls] = s;
    } else {
      l->cls_bytes[cls] = (l->cls_bytes[cls] >= bytes) ? (l->cls_bytes[cls] - bytes) : 0;
    }
  }
  if (__builtin_expect(l->live_bytes == UINT64_MAX, 0)) {
    uint64_t s = 0;
    for (uint32_t i = 0; i < l->cap; i++) {
      if (l->tab[i].state == SLOT_LIVE) s = sat_add_u64(s, l->tab[i].bytes);
    }
    l->live_bytes = s;
  } else {
    l->live_bytes = (l->live_bytes >= bytes) ? (l->live_bytes - bytes) : 0;
  }
  if (was_resident) {
    uint32_t bk = (uint32_t)xnLedgerClassBucket((XnLedgerClass)cls);
    // If removed before ever committed, cancel its pending_adds slot so BEFORE_PUBLISH / TICKET
    // never pay a phantom [rset commit] for an already-deleted allocation (pending_removes still tracks its release).
    if (add_gen > l->commit_gen[bk] && l->pending_adds[bk] > 0u) {
      l->pending_adds[bk]--;
      l->pending_add_bytes[bk] -= bytes < l->pending_add_bytes[bk] ? bytes : l->pending_add_bytes[bk];
    }
    if (l->backend.remove) l->backend.remove(l->backend.ctx, bk, alloc);
    l->pending_removes[bk]++;
    l->pending_remove_bytes[bk] = sat_add_u64(l->pending_remove_bytes[bk], bytes);
  }
}

int xnLedgerRemove(XnLedger *l, const void *alloc) {
  if (!l || !alloc) return 0;
  Post post = {0};
  pthread_mutex_lock(&l->mu);
  Entry *e = find_locked(l, alloc, NULL);
  if (!e) {
    l->unknown_removes++;
    pthread_mutex_unlock(&l->mu);
    return 0;
  }
  uint32_t bk = (uint32_t)xnLedgerClassBucket((XnLedgerClass)e->cls);
  erase_entry_locked(l, e);
  // Enforce bounded DYNAMIC retirement retention even after the last GPU ticket (released post-commit, post-unlock).
  // STATIC removals stay batched for mem.m's explicit BEFORE_MAP / SHUTDOWN commit.
  if (bk == XN_LEDGER_BUCKET_DYNAMIC && dynamic_remove_threshold_hit_locked(l)) {
    (void)commit_bucket_locked(l, XN_LEDGER_BUCKET_DYNAMIC, XN_LEDGER_COMMIT_TICKET, &post);
  }
  pthread_mutex_unlock(&l->mu);
  post_finish(l, &post, 1u, NULL);
  return 1;
}

uint32_t xnLedgerRemoveOwner(XnLedger *l, uintptr_t owner) {
  if (!l || !owner) return 0;
  uint32_t removed = 0;
  pthread_mutex_lock(&l->mu);
  for (uint32_t i = 0; i < l->cap; i++) {
    if (l->tab[i].state == SLOT_LIVE && l->tab[i].owner == owner) {
      erase_entry_locked(l, &l->tab[i]);
      removed++;
    }
  }
  pthread_mutex_unlock(&l->mu);
  return removed;
}

int xnLedgerCommit(XnLedger *l, XnLedgerCommitReason reason) {
  if (!l) return 0;
  if ((uint32_t)reason >= XN_LEDGER_COMMIT_REASON_COUNT) reason = XN_LEDGER_COMMIT_TICKET;
  Post post[XN_LEDGER_BUCKET_COUNT] = {0};
  uint64_t need[XN_LEDGER_BUCKET_COUNT] = {0};
  int did = 0;
  pthread_mutex_lock(&l->mu);
  for (uint32_t bk = 0; bk < XN_LEDGER_BUCKET_COUNT; bk++) {
    int want = 0;
    if (reason == XN_LEDGER_COMMIT_BEFORE_MAP) {
      want = (bk == XN_LEDGER_BUCKET_STATIC) &&
             (l->pending_adds[bk] > 0u || l->pending_removes[bk] > 0u);
    } else if (reason == XN_LEDGER_COMMIT_BEFORE_PUBLISH) {
      want = (l->pending_adds[bk] > 0u);
    } else if (reason == XN_LEDGER_COMMIT_TICKET) {
      if (l->pending_adds[bk] > 0u) {
        want = 1;
      } else if (bk == XN_LEDGER_BUCKET_DYNAMIC) {
        want = dynamic_remove_threshold_hit_locked(l);
      } else {
        want = (l->pending_removes[bk] >= XN_LEDGER_REMOVE_BATCH_COUNT) ||
               (l->pending_remove_bytes[bk] >= XN_LEDGER_REMOVE_BATCH_BYTES);
      }
    } else { // XN_LEDGER_COMMIT_SHUTDOWN
      want = (l->pending_adds[bk] > 0u || l->pending_removes[bk] > 0u);
    }
    if (want && commit_bucket_locked(l, bk, reason, &post[bk])) did = 1;
    if ((reason != XN_LEDGER_COMMIT_BEFORE_MAP || bk == XN_LEDGER_BUCKET_STATIC) && l->wait_gen[bk] > l->resid_gen[bk])
      need[bk] = l->wait_gen[bk];
  }
  pthread_mutex_unlock(&l->mu);
  post_finish(l, post, XN_LEDGER_BUCKET_COUNT, need);
  return did;
}

int xnLedgerEnsureCommitted(XnLedger *l, const void *const *allocs, uint32_t count, XnLedgerCommitReason reason) {
  if (!l || !allocs || !count) return 0;
  if ((uint32_t)reason >= XN_LEDGER_COMMIT_REASON_COUNT) reason = XN_LEDGER_COMMIT_BEFORE_PUBLISH;
  Post post[XN_LEDGER_BUCKET_COUNT] = {0};
  uint64_t cover[XN_LEDGER_BUCKET_COUNT] = {0};   // the newest supplied add a request of another thread still has to cover
  int need[XN_LEDGER_BUCKET_COUNT] = {0};
  int did = 0;
  pthread_mutex_lock(&l->mu);
  for (uint32_t i = 0; i < count; i++) {
    if (!allocs[i]) continue;
    Entry *e = find_locked(l, allocs[i], NULL);
    if (e && e->resident) {
      uint32_t bk = (uint32_t)xnLedgerClassBucket((XnLedgerClass)e->cls);
      if (e->add_gen > l->commit_gen[bk]) need[bk] = 1;
      else if (e->add_gen > l->resid_gen[bk] && e->add_gen <= l->wait_gen[bk] && e->add_gen > cover[bk]) cover[bk] = e->add_gen;
    }
  }
  for (uint32_t bk = 0; bk < XN_LEDGER_BUCKET_COUNT; bk++) {
    if (need[bk] && commit_bucket_locked(l, bk, reason, &post[bk])) did = 1;
  }
  pthread_mutex_unlock(&l->mu);
  post_finish(l, post, XN_LEDGER_BUCKET_COUNT, cover);
  return did;
}

int xnLedgerTryFlushRemovalsBatch(XnLedger *l, uint32_t count, uint64_t bytes) {
  if (!l) return 0;
  if (pthread_mutex_trylock(&l->mu) != 0) {
    __atomic_fetch_add(&l->paced_busy, 1ull, __ATOMIC_RELAXED);
    return 0;
  }
  Post post = {0};
  int did = 0;
  const uint32_t n = l->pending_removes[XN_LEDGER_BUCKET_DYNAMIC];
  const uint64_t b = l->pending_remove_bytes[XN_LEDGER_BUCKET_DYNAMIC];
  if (n == 0u) {
    // nothing pending
  } else if (xnPaceLedgerFlushDue(n, b, count, bytes)) {
    did = commit_bucket_locked(l, XN_LEDGER_BUCKET_DYNAMIC, XN_LEDGER_COMMIT_TICKET, &post);
    if (did) l->paced_flushes++;
  } else {
    l->paced_not_due++;
  }
  pthread_mutex_unlock(&l->mu);
  post_finish(l, &post, 1u, NULL);
  return did;
}

void xnLedgerSetRemovePacing(XnLedger *l, uint32_t count, uint64_t bytes) {
  if (!l) return;
  pthread_mutex_lock(&l->mu);
  __atomic_store_n(&l->pace_count, count, __ATOMIC_RELAXED);
  __atomic_store_n(&l->pace_bytes, bytes, __ATOMIC_RELAXED);
  pthread_mutex_unlock(&l->mu);
}

int xnLedgerFlushRemovals(XnLedger *l) {
  if (!l) return 0;
  // Paced: no blocking lock, no commit below the batch thresholds.
  const uint32_t pc = __atomic_load_n(&l->pace_count, __ATOMIC_RELAXED);
  const uint64_t pb = __atomic_load_n(&l->pace_bytes, __ATOMIC_RELAXED);
  if (pc || pb) return xnLedgerTryFlushRemovalsBatch(l, pc, pb);
  Post post = {0};
  int did = 0;
  pthread_mutex_lock(&l->mu);
  if (l->pending_removes[XN_LEDGER_BUCKET_DYNAMIC] > 0u) {
    did = commit_bucket_locked(l, XN_LEDGER_BUCKET_DYNAMIC, XN_LEDGER_COMMIT_TICKET, &post);
  }
  pthread_mutex_unlock(&l->mu);
  post_finish(l, &post, 1u, NULL);
  return did;
}

int xnLedgerTryFlushRemovals(XnLedger *l) {
  if (!l) return 0;
  if (pthread_mutex_trylock(&l->mu) != 0) return 0;
  Post post = {0};
  int did = 0;
  if (l->pending_removes[XN_LEDGER_BUCKET_DYNAMIC] > 0u) {
    did = commit_bucket_locked(l, XN_LEDGER_BUCKET_DYNAMIC, XN_LEDGER_COMMIT_TICKET, &post);
  }
  pthread_mutex_unlock(&l->mu);
  post_finish(l, &post, 1u, NULL);
  return did;
}

// One request per set and call. Pending DYNAMIC mutations are committed first, and the DYNAMIC request handed out
// here covers them, so that commit issues none of its own. DYNAMIC goes first:
// a committer may be waiting for adds this call committed.
static int request_residency(XnLedger *l, int wait, XnLedgerReqPath path) {
  if (!l) return 0;
  if (wait) pthread_mutex_lock(&l->mu);
  else if (pthread_mutex_trylock(&l->mu) != 0) return 0;
  Post post[XN_LEDGER_BUCKET_COUNT] = {0};
  // Drain any pending DYNAMIC mutations BEFORE requesting residency so idle/post-last-ticket removals never
  // remain retained or GPU-wired indefinitely (STATIC remains untouched).
  if (l->pending_adds[XN_LEDGER_BUCKET_DYNAMIC] > 0u || l->pending_removes[XN_LEDGER_BUCKET_DYNAMIC] > 0u) {
    (void)commit_bucket_locked(l, XN_LEDGER_BUCKET_DYNAMIC, XN_LEDGER_COMMIT_TICKET, &post[0]);
  }
  if (post[0].set) post[0].path = (uint32_t)path;   // the commit's request is this call's
  else (void)post_request_locked(l, XN_LEDGER_BUCKET_DYNAMIC, path, post[0].n_added, &post[0]);
  if (!l->rops.retain && l->backend.request_residency) {
    post[1].legacy = 1;
    post[1].path = (uint32_t)path;
    post[1].n_live = l->live;
    l->req_inflight++;
  } else {
    (void)post_request_locked(l, XN_LEDGER_BUCKET_STATIC, path, 0u, &post[1]);
  }
  l->residency_requests++;
  pthread_mutex_unlock(&l->mu);
  post_finish(l, post, XN_LEDGER_BUCKET_COUNT, NULL);
  return 1;
}

void xnLedgerRequestResidency(XnLedger *l) {
  (void)request_residency(l, 1, XN_LEDGER_REQ_STARTUP);
}

int xnLedgerTryRequestResidency(XnLedger *l) {
  return request_residency(l, 0, XN_LEDGER_REQ_TIMER);
}

void xnLedgerSetResidencyOps(XnLedger *l, const XnLedgerResidencyOps *ops) {
  if (!l || !ops) return;
  pthread_mutex_lock(&l->mu);
  l->rops = *ops;
  pthread_mutex_unlock(&l->mu);
}

int xnLedgerResidWatch(XnLedger *l, XnLedgerResidWatch *out) {
  if (!l || !out) return 0;
  int got = 0;
  for (int tries = 0; tries < 8 && !got; tries++) {
    const uint64_t s = atomic_load_explicit(&l->watch_seq, memory_order_acquire);
    if (s & 1) continue;
    XnLedgerResidWatch w;
    for (size_t i = 0; i < sizeof w / 8; i++) {
      const uint64_t v = atomic_load_explicit(&l->watch_pub[i], memory_order_acquire);   // a new word brings the odd count along
      memcpy((char *)&w + i * 8, &v, 8);
    }
    got = atomic_load_explicit(&l->watch_seq, memory_order_relaxed) == s;
    if (got) *out = w;
  }
  for (uint32_t bk = 0; bk < XN_LEDGER_BUCKET_COUNT; bk++)
    out->running_since[bk] = atomic_load_explicit(&l->running_since[bk], memory_order_relaxed);
  out->set_commit_since = atomic_load_explicit(&l->set_commit_since, memory_order_relaxed);
  return got;
}


void xnLedgerResidencyReport(XnLedger *l, const char *why) {
  if (!l) return;
  XnLedgerStats s;
  xnLedgerSnapshot(l, &s);
  pthread_mutex_lock(&l->mu);
  const int said = l->reported, on_commit = l->rops.on_commit;
  l->reported = 1;
  pthread_mutex_unlock(&l->mu);
  if (said) return;
  fprintf(stderr,
          "[RESID] %s: on_commit=%d resid_req_cnt=%llu resid_req_ms_total=%.1f resid_req_ms_max=%.1f | commit=%llu/%.1f/%.1f "
          "timer=%llu/%.1f/%.1f startup=%llu/%.1f/%.1f (cnt/ms/max) | rm_only_commits=%llu waits=%llu/%.1f/%.1f "
          "set_commit=%llu/%.1f/%.1f\n",
          why ? why : "exit", on_commit, (unsigned long long)s.resid_req_cnt, s.resid_req_ms_total, s.resid_req_ms_max,
          (unsigned long long)s.resid_path_cnt[XN_LEDGER_REQ_COMMIT], s.resid_path_ms[XN_LEDGER_REQ_COMMIT], s.resid_path_ms_max[XN_LEDGER_REQ_COMMIT],
          (unsigned long long)s.resid_path_cnt[XN_LEDGER_REQ_TIMER], s.resid_path_ms[XN_LEDGER_REQ_TIMER], s.resid_path_ms_max[XN_LEDGER_REQ_TIMER],
          (unsigned long long)s.resid_path_cnt[XN_LEDGER_REQ_STARTUP], s.resid_path_ms[XN_LEDGER_REQ_STARTUP], s.resid_path_ms_max[XN_LEDGER_REQ_STARTUP],
          (unsigned long long)s.resid_rm_only_commits, (unsigned long long)s.resid_wait_cnt, s.resid_wait_ms_total, s.resid_wait_ms_max,
          (unsigned long long)s.total_commits, s.commit_ms_total, s.commit_ms_max);
}

uint64_t xnLedgerReclaimThreshold(uint64_t recommended_bytes) {
  const uint64_t cap = 16ull << 30;
  uint64_t safe = recommended_bytes - recommended_bytes / 16;
  return safe && safe < cap ? safe : cap;
}

uint64_t xnLedgerDefaultPressureBudget(uint64_t recommended_bytes) {
  if (recommended_bytes == 0ull || recommended_bytes >= XN_LEDGER_PRESSURE_REC_48G_MIN) {
    return XN_LEDGER_DEFAULT_PRESSURE_48G_BYTES;
  }
  // Smaller Macs (0 < rec_ws < 32 GiB): 70% of recommended working set, capped at 24 GiB.
  uint64_t scaled = (recommended_bytes / 100ull) * 70ull + ((recommended_bytes % 100ull) * 70ull) / 100ull;
  const uint64_t sm_cap = 24ull << 30;
  if (scaled > sm_cap) scaled = sm_cap;
  return scaled ? scaled : recommended_bytes;
}

void xnLedgerSetPressureBudget(XnLedger *l, uint64_t pressure_bytes) {
  if (!l) return;
  uint64_t eff = pressure_bytes ? pressure_bytes : XN_LEDGER_DEFAULT_PRESSURE_48G_BYTES;
  pthread_mutex_lock(&l->mu);
  l->pressure_budget_bytes = eff;
  pthread_mutex_unlock(&l->mu);
}

void xnLedgerConfigurePressureBudget(XnLedger *l, uint64_t recommended_bytes) {
  xnLedgerSetPressureBudget(l, xnLedgerDefaultPressureBudget(recommended_bytes));
}

static inline int xnLedgerOverPressureLocked(const XnLedger *l, uint64_t current_metal_bytes) {
  const uint64_t peak_cur = l->live_bytes > current_metal_bytes ? l->live_bytes : current_metal_bytes;
  return peak_cur >= l->pressure_budget_bytes;
}

int xnLedgerFlushRemovalsIfNeeded(XnLedger *l, uint64_t mtl_alloc) {
  if (!l) return 0;
  Post post = {0};
  int did = 0;
  pthread_mutex_lock(&l->mu);
  const uint32_t n = l->pending_removes[XN_LEDGER_BUCKET_DYNAMIC];
  const uint64_t b = l->pending_remove_bytes[XN_LEDGER_BUCKET_DYNAMIC];
  if (n > 0u) {
    const uint32_t pc = __atomic_load_n(&l->pace_count, __ATOMIC_RELAXED);
    const uint64_t pb = __atomic_load_n(&l->pace_bytes, __ATOMIC_RELAXED);
    const int over_pressure = xnLedgerOverPressureLocked(l, mtl_alloc);
    const int batch_due = dynamic_remove_threshold_hit_locked(l) ||
                          ((pc || pb) && xnPaceLedgerFlushDue(n, b, pc, pb));
    if (over_pressure || batch_due) {
      did = commit_bucket_locked(l, XN_LEDGER_BUCKET_DYNAMIC, XN_LEDGER_COMMIT_TICKET, &post);
      if (did && (pc || pb) && !over_pressure) l->paced_flushes++;
    } else if (pc || pb) {
      l->paced_not_due++;
    }
  }
  pthread_mutex_unlock(&l->mu);
  post_finish(l, &post, 1u, NULL);
  return did;
}

int xnLedgerContains(const XnLedger *l, const void *alloc) {
  if (!l || !alloc) return 0;
  XnLedger *ml = (XnLedger *)l;
  pthread_mutex_lock(&ml->mu);
  int ok = (find_locked(ml, alloc, NULL) != NULL);
  pthread_mutex_unlock(&ml->mu);
  return ok;
}

int xnLedgerIsCommitted(const XnLedger *l, const void *alloc) {
  if (!l || !alloc) return 0;
  XnLedger *ml = (XnLedger *)l;
  pthread_mutex_lock(&ml->mu);
  Entry *e = find_locked(ml, alloc, NULL);
  int ok = 0;
  if (e && e->resident != 0u) {
    uint32_t bk = (uint32_t)xnLedgerClassBucket((XnLedgerClass)e->cls);
    ok = (e->add_gen <= ml->commit_gen[bk]);
  }
  pthread_mutex_unlock(&ml->mu);
  return ok;
}

void xnLedgerSnapshot(const XnLedger *l, XnLedgerStats *out) {
  if (!out) return;
  memset(out, 0, sizeof *out);
  if (!l) return;
  XnLedger *ml = (XnLedger *)l;
  pthread_mutex_lock(&ml->mu);
  memcpy(out->cls_count, ml->cls_count, sizeof out->cls_count);
  memcpy(out->cls_bytes, ml->cls_bytes, sizeof out->cls_bytes);
  memcpy(out->cls_peak_bytes, ml->cls_peak_bytes, sizeof out->cls_peak_bytes);
  out->live_count = ml->live;
  out->live_bytes = ml->live_bytes;
  out->peak_bytes = ml->peak_bytes;
  out->budget_bytes = ml->budget_bytes;
  out->total_adds = ml->total_adds;
  out->total_removes = ml->total_removes;
  out->total_commits = ml->total_commits;
  memcpy(out->commits_by_reason, ml->commits_by_reason, sizeof out->commits_by_reason);
  memcpy(out->commits_by_bucket, ml->commits_by_bucket, sizeof out->commits_by_bucket);
  out->residency_requests = ml->residency_requests;
  out->double_adds = ml->double_adds;
  out->unknown_removes = ml->unknown_removes;
  for (uint32_t bk = 0; bk < XN_LEDGER_BUCKET_COUNT; bk++) { out->waiting_n += ml->pending_removes[bk]; out->waiting_bytes = sat_add_u64(out->waiting_bytes, ml->pending_remove_bytes[bk]); }
  out->paced_flushes = ml->paced_flushes;
  out->paced_busy = __atomic_load_n(&ml->paced_busy, __ATOMIC_RELAXED);
  out->paced_not_due = ml->paced_not_due;
  for (uint32_t p = 0; p < XN_LEDGER_REQ_PATH_COUNT; p++) {
    const double ms = (double)ml->req[p].ns / 1e6, mx = (double)ml->req[p].ns_max / 1e6;
    out->resid_path_cnt[p] = ml->req[p].cnt;
    out->resid_path_ms[p] = ms;
    out->resid_path_ms_max[p] = mx;
    out->resid_req_cnt += ml->req[p].cnt;
    out->resid_slow_cnt += ml->req[p].slow;
    out->resid_req_ms_total += ms;
    if (mx > out->resid_req_ms_max) out->resid_req_ms_max = mx;
  }
  out->resid_rm_only_commits = ml->resid_rm_only;
  out->resid_wait_cnt = ml->req_wait.cnt;
  out->resid_wait_ms_total = (double)ml->req_wait.ns / 1e6;
  out->resid_wait_ms_max = (double)ml->req_wait.ns_max / 1e6;
  out->commit_ms_total = (double)ml->commit_call.ns / 1e6;
  out->commit_ms_max = (double)ml->commit_call.ns_max / 1e6;
  out->dirty = 0;
  for (uint32_t bk = 0; bk < XN_LEDGER_BUCKET_COUNT; bk++) {
    if (ml->pending_adds[bk] > 0u || ml->pending_removes[bk] > 0u) out->dirty = 1;
  }
  pthread_mutex_unlock(&ml->mu);
}

int xnLedgerVerify(const XnLedger *l) {
  if (!l) return 0;
  XnLedger *ml = (XnLedger *)l;
  pthread_mutex_lock(&ml->mu);
  uint64_t sum_cnt[XN_LEDGER_CLASS_COUNT] = {0};
  uint64_t sum_bytes[XN_LEDGER_CLASS_COUNT] = {0};
  uint64_t tot_cnt = 0, tot_bytes = 0;
  int ok = (ml->double_adds == 0 && ml->unknown_removes == 0);
  for (uint32_t i = 0; i < ml->cap; i++) {
    if (ml->tab[i].state != SLOT_LIVE) continue;
    if (!ml->tab[i].alloc || ml->tab[i].cls >= XN_LEDGER_CLASS_COUNT) { ok = 0; break; }
    sum_cnt[ml->tab[i].cls]++;
    sum_bytes[ml->tab[i].cls] = sat_add_u64(sum_bytes[ml->tab[i].cls], ml->tab[i].bytes);
    tot_cnt++;
    tot_bytes = sat_add_u64(tot_bytes, ml->tab[i].bytes);
  }
  if (tot_cnt != ml->live || tot_bytes != ml->live_bytes) ok = 0;
  for (uint32_t c = 0; c < XN_LEDGER_CLASS_COUNT; c++) {
    if (sum_cnt[c] != ml->cls_count[c] || sum_bytes[c] != ml->cls_bytes[c]) ok = 0;
    if (ml->cls_bytes[c] > ml->cls_peak_bytes[c]) ok = 0;
  }
  if (ml->live_bytes > ml->peak_bytes) ok = 0;
  pthread_mutex_unlock(&ml->mu);
  return ok;
}
