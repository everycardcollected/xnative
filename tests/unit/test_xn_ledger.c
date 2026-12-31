// The ledger of residency (src/mem/xn_ledger.c): its accounting, its rules for commits, many threads, and that nothing else touches the residency
// sets. CPU only; built with ASan/UBSan and with TSan. --neg plants faults.
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "xn_ledger.h"
#include "xn_stream_pace.h"

typedef struct {
  _Atomic uint64_t adds;
  _Atomic uint64_t removes;
  _Atomic uint64_t commits;
  _Atomic uint64_t bucket_adds[XN_LEDGER_BUCKET_COUNT];
  _Atomic uint64_t bucket_removes[XN_LEDGER_BUCKET_COUNT];
  _Atomic uint64_t bucket_commits[XN_LEDGER_BUCKET_COUNT];
  _Atomic uint64_t reqs;
  _Atomic uint64_t destroys;
} MockRes;

static void m_add(void *ctx, uint32_t bk, const void *a) {
  (void)a;
  MockRes *m = (MockRes *)ctx;
  atomic_fetch_add(&m->adds, 1);
  if (bk < XN_LEDGER_BUCKET_COUNT) atomic_fetch_add(&m->bucket_adds[bk], 1);
}
static void m_rem(void *ctx, uint32_t bk, const void *a) {
  (void)a;
  MockRes *m = (MockRes *)ctx;
  atomic_fetch_add(&m->removes, 1);
  if (bk < XN_LEDGER_BUCKET_COUNT) atomic_fetch_add(&m->bucket_removes[bk], 1);
}
static void m_com(void *ctx, uint32_t bk) {
  MockRes *m = (MockRes *)ctx;
  atomic_fetch_add(&m->commits, 1);
  if (bk < XN_LEDGER_BUCKET_COUNT) atomic_fetch_add(&m->bucket_commits[bk], 1);
}
static void m_req(void *ctx) { atomic_fetch_add(&((MockRes *)ctx)->reqs, 1); }
static void m_des(void *ctx) { atomic_fetch_add(&((MockRes *)ctx)->destroys, 1); }

static char *read_text_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long sz = ftell(f);
  if (sz < 0) { fclose(f); return NULL; }
  rewind(f);
  char *buf = malloc((size_t)sz + 1u);
  if (!buf) { fclose(f); return NULL; }
  size_t got = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  buf[got] = '\0';
  return buf;
}

static uint32_t count_substr(const char *hay, const char *needle) {
  if (!hay || !needle || !*needle) return 0;
  uint32_t n = 0;
  size_t len = strlen(needle);
  for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += len) n++;
  return n;
}

// One owner of the residency sets, checked in the source: exactly ONE `newResidencySetWithDescriptor:` in src/mem/mem.m, src/exec/exec_metal.m and
// src/exec/exec_rt.m (it makes the 2 buckets inside MemResCtx in src/mem/mem.m), and no `addAllocation:`, `removeAllocation:`, commit of a set or
// `requestResidency` in src/exec/exec_metal.m or src/exec/exec_rt.m. The ledger alone decides what is on a queue's lists, what counts and when it
// leaves them.
static int check_d6_single_owner_static(char err[256]) {
  const char *paths[5] = {
    "src/mem/mem.m",
    "src/exec/exec_metal.m",
    "src/exec/exec_rt.m",
    "src/app/xnative_run.m",
    "src/app/xnative_d3d12_bridge.inc",
  };
  char *txt[5] = {0};
  for (int i = 0; i < 5; i++) {
    txt[i] = read_text_file(paths[i]);
    if (!txt[i]) {
      for (int j = 0; j < i; j++) free(txt[j]);
      snprintf(err, 256, "cannot open %s (run from repo root)", paths[i]);
      return 0;
    }
  }
  uint32_t new_sets_mem  = count_substr(txt[0], "newResidencySetWithDescriptor:");
  uint32_t new_sets_exec = count_substr(txt[1], "newResidencySetWithDescriptor:");
  uint32_t new_sets_rt   = count_substr(txt[2], "newResidencySetWithDescriptor:");
  uint32_t exec_add      = count_substr(txt[1], "addAllocation:");
  uint32_t exec_rem      = count_substr(txt[1], "removeAllocation:");
  // `[kcb commit]` is not counted: it commits a command buffer, not a residency set.
  uint32_t exec_com_raw  = count_substr(txt[1], " commit]");
  uint32_t exec_kcb_com  = count_substr(txt[1], "[kcb commit]");
  uint32_t exec_com      = (exec_com_raw >= exec_kcb_com) ? (exec_com_raw - exec_kcb_com) : exec_com_raw;
  uint32_t exec_req      = count_substr(txt[1], "requestResidency]");
  uint32_t rt_add        = count_substr(txt[2], "addAllocation:");
  uint32_t rt_rem        = count_substr(txt[2], "removeAllocation:");
  uint32_t rt_com        = count_substr(txt[2], " commit]");
  uint32_t mem_add       = count_substr(txt[0], "addAllocation:");
  uint32_t mem_rem       = count_substr(txt[0], "removeAllocation:");
  uint32_t mem_com       = count_substr(txt[0], " commit]");
  uint32_t mem_req       = count_substr(txt[0], "requestResidency]");
  uint32_t hidden_12g    = count_substr(txt[3], ">= (12ull << 30)") +
                           count_substr(txt[4], ">= (12ull << 30)");
  uint32_t global_fx     = count_substr(txt[1], "g_scalers") +
                           count_substr(txt[1], "g_spatial_scalers") +
                           count_substr(txt[1], "g_fx_compiler") +
                           count_substr(txt[1], "g_fx_fence");
  uint32_t before_pub    = count_substr(txt[1], "XN_LEDGER_COMMIT_BEFORE_PUBLISH");
  uint32_t ensure_pub    = count_substr(txt[1], "xnLedgerEnsureCommittedMtl");
  uint32_t flush_rem     = count_substr(txt[1], "xnLedgerFlushRemovalsIfNeeded(");
  uint32_t try_flush_rem = count_substr(txt[1], "xnLedgerTryFlushRemovals(");
  uint32_t retire_copy   = count_substr(txt[1], "[retireRes copy]");
  uint32_t mem_track     = count_substr(txt[0], "xnLedgerTrackMtl");
  uint32_t mem_promote   = count_substr(txt[0], "xnLedgerSetResidentMtl");
  uint32_t mem_retire_hk = count_substr(txt[0], "res_detach_retired");
  uint32_t mem_buckets   = count_substr(txt[0], "XN_LEDGER_BUCKET_COUNT");
  for (int i = 0; i < 5; i++) free(txt[i]);

  if (new_sets_mem != 1 || new_sets_exec != 0 || new_sets_rt != 0) {
    snprintf(err, 256, "expected exactly 1 MTLResidencySet factory in mem.m (mem=1 exec=0 rt=0), got mem=%u exec=%u rt=%u",
             new_sets_mem, new_sets_exec, new_sets_rt);
    return 0;
  }
  if (exec_add || exec_rem || exec_com || exec_req || rt_add || rt_rem || rt_com) {
    snprintf(err, 256, "scattered residency calls remain outside ledger: exec(add=%u rem=%u com=%u req=%u) rt(add=%u rem=%u com=%u)",
             exec_add, exec_rem, exec_com, exec_req, rt_add, rt_rem, rt_com);
    return 0;
  }
  if (mem_add != 1 || mem_rem != 1 || mem_com != 1 || mem_req != 1) {
    snprintf(err, 256, "mem.m must route all mutations strictly through the 1-line XnLedgerBackend callbacks (add=%u rem=%u com=%u req=%u)",
             mem_add, mem_rem, mem_com, mem_req);
    return 0;
  }
  if (hidden_12g != 0) {
    snprintf(err, 256, "hidden >= (12ull << 30) budget threshold remains in app (%u occurrence(s))", hidden_12g);
    return 0;
  }
  if (global_fx != 0) {
    snprintf(err, 256, "process-global MetalFX scaler state remains in exec_metal.m (%u occurrence(s))", global_fx);
    return 0;
  }
  if (before_pub < 5 || ensure_pub < 2 || flush_rem != 1 || try_flush_rem != 1 || retire_copy < 2 || mem_track < 1 || mem_promote < 1 || mem_retire_hk < 1 || mem_buckets < 2) {
    snprintf(err, 256, "R7 ledger invariants missing: before_pub=%u ensure_pub=%u flush_rem=%u try_flush_rem=%u retire_copy=%u mem_track=%u mem_promote=%u mem_retire_hk=%u mem_buckets=%u",
             before_pub, ensure_pub, flush_rem, try_flush_rem, retire_copy, mem_track, mem_promote, mem_retire_hk, mem_buckets);
    return 0;
  }
  return 1;
}

static void test_classes_and_commit_rules(void) {
  MockRes mr = {0};
  XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
  XnLedger *l = xnLedgerCreate(&be, 1024ull * 1024ull /* 1 MiB budget */);
  assert(l != NULL);
  assert(xnLedgerVerify(l) == 1);

  // One allocation in every class: nothing is committed until a rule asks for it.
  uintptr_t ptrs[XN_LEDGER_CLASS_COUNT];
  for (uint32_t c = 0; c < XN_LEDGER_CLASS_COUNT; c++) {
    ptrs[c] = (uintptr_t)(0x10000u + c * 0x100u);
    assert(xnLedgerAdd(l, (const void *)ptrs[c], (XnLedgerClass)c, (uint64_t)(c + 1u) * 4096ull, 1u) == 1);
    assert(xnLedgerIsCommitted(l, (const void *)ptrs[c]) == 0);
  }
  // Rule 2 (BEFORE_MAP) commits only STATIC (guest extents, sparse BC heaps); DYNAMIC classes stay uncommitted.
  assert(xnLedgerClassBucket(XN_LEDGER_GUEST_EXTENT) == XN_LEDGER_BUCKET_STATIC);
  assert(xnLedgerClassBucket(XN_LEDGER_TEX_SPARSE_HEAP) == XN_LEDGER_BUCKET_STATIC);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 1);
  for (uint32_t c = 0; c < XN_LEDGER_CLASS_COUNT; c++) {
    int want = (xnLedgerClassBucket((XnLedgerClass)c) == XN_LEDGER_BUCKET_STATIC) ? 1 : 0;
    assert(xnLedgerIsCommitted(l, (const void *)ptrs[c]) == want);
  }
  // TICKET commits only DYNAMIC (STATIC stays at 1 commit).
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0);
  for (uint32_t c = 0; c < XN_LEDGER_CLASS_COUNT; c++) {
    assert(xnLedgerIsCommitted(l, (const void *)ptrs[c]) == 1);
  }
  assert(atomic_load(&mr.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1);
  assert(atomic_load(&mr.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == 1);

  // Rule 1 (BEFORE_PUBLISH): a new texture must be committed before it appears in VIEWS[].
  const void *tex_pub = (const void *)0x20000u;
  assert(xnLedgerAdd(l, tex_pub, XN_LEDGER_TEX_STORAGE, 512ull * 1024ull, 2u) == 1);
  assert(xnLedgerIsCommitted(l, tex_pub) == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 1);
  assert(xnLedgerIsCommitted(l, tex_pub) == 1);

  const void *big_ext = (const void *)0x20100u;
  assert(xnLedgerAdd(l, big_ext, XN_LEDGER_GUEST_EXTENT, 600ull * 1024ull, 1u) == 1);

  // Idempotent ensure (process-cached MetalFX scalers across exec instances): 0 double_adds.
  assert(xnLedgerContains(l, tex_pub) == 1);
  assert(xnLedgerContains(l, (const void *)0x999900u) == 0);
  assert(xnLedgerEnsure(l, tex_pub, XN_LEDGER_TEX_STORAGE, 512ull * 1024ull, 2u) == 0);
  // Explicit 0-byte virtual sparse window (e.g. 28 GiB placement-sparse VA window) tracks residency without inflating physical bytes.
  const void *sparse_win = (const void *)0x20200u;
  uint64_t live_before_win = 0;
  { XnLedgerStats s0; xnLedgerSnapshot(l, &s0); live_before_win = s0.live_bytes; }
  assert(xnLedgerAdd(l, sparse_win, XN_LEDGER_GUEST_EXTENT, 0, 1u) == 1);
  assert(xnLedgerContains(l, sparse_win) == 1);
  { XnLedgerStats s1; xnLedgerSnapshot(l, &s1); assert(s1.live_bytes == live_before_win); }
  assert(xnLedgerRemove(l, sparse_win) == 1);
  assert(xnLedgerVerify(l) == 1);

  // Keep-resident 1 Hz heartbeat.
  assert(xnLedgerTryRequestResidency(l) == 1);

  // Owner teardown removes only owner 2 allocations without touching owner 1.
  assert(xnLedgerRemoveOwner(l, 2u) == 1u);
  assert(xnLedgerIsCommitted(l, tex_pub) == 0);
  assert(xnLedgerIsCommitted(l, (const void *)ptrs[0]) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(xnLedgerVerify(l) == 1);

  // Remove remaining owner 1 allocations -> exact 0 live count & 0 live bytes, peak preserved.
  assert(xnLedgerRemove(l, big_ext) == 1);
  for (uint32_t c = 0; c < XN_LEDGER_CLASS_COUNT; c++) {
    assert(xnLedgerRemove(l, (const void *)ptrs[c]) == 1);
  }
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);

  XnLedgerStats st;
  xnLedgerSnapshot(l, &st);
  assert(st.live_count == 0 && st.live_bytes == 0 && st.dirty == 0);
  assert(st.peak_bytes >= 1024ull * 1024ull);
  assert(st.commits_by_reason[XN_LEDGER_COMMIT_BEFORE_MAP] == 1);
  assert(st.commits_by_reason[XN_LEDGER_COMMIT_TICKET] == 1);
  assert(st.commits_by_reason[XN_LEDGER_COMMIT_BEFORE_PUBLISH] == 1);
  assert(st.commits_by_reason[XN_LEDGER_COMMIT_SHUTDOWN] == 4); // owner-2 (static+dynamic) + final (static+dynamic)
  assert(st.commits_by_bucket[XN_LEDGER_BUCKET_STATIC] == atomic_load(&mr.bucket_commits[XN_LEDGER_BUCKET_STATIC]));
  assert(st.commits_by_bucket[XN_LEDGER_BUCKET_DYNAMIC] == atomic_load(&mr.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]));
  assert(st.residency_requests == 1);
  assert(st.double_adds == 0 && st.unknown_removes == 0);
  assert(atomic_load(&mr.adds) == st.total_adds);
  assert(atomic_load(&mr.removes) == st.total_removes);
  assert(atomic_load(&mr.commits) == st.total_commits);
  assert(atomic_load(&mr.reqs) == 1);
  xnLedgerRequestResidency(l);
  assert(atomic_load(&mr.reqs) == 2);
  assert(xnLedgerVerify(l) == 1);

  xnLedgerDestroy(l);
  assert(atomic_load(&mr.destroys) == 1);
  printf("PASS test_classes_and_commit_rules\n");
}

typedef struct {
  XnLedger *l;
  uint32_t tid;
  _Atomic int stop;
} StressArg;

static void *stress_worker_fn(void *raw) {
  StressArg *a = (StressArg *)raw;
  uintptr_t base = (uintptr_t)(0x1000000u + a->tid * 0x10000u);
  for (uint32_t iter = 0; iter < 400; iter++) {
    const void *p = (const void *)(base + (iter & 63u) * 16u);
    XnLedgerClass cls = (XnLedgerClass)((iter + a->tid) % XN_LEDGER_CLASS_COUNT);
    (void)xnLedgerAdd(a->l, p, cls, 4096u * ((iter & 7u) + 1u), (uintptr_t)(a->tid + 1u));
    if ((iter & 7u) == 0) (void)xnLedgerCommit(a->l, XN_LEDGER_COMMIT_TICKET);
    if ((iter & 15u) == 0) (void)xnLedgerTryRequestResidency(a->l);
    if (iter >= 32u) {
      const void *old = (const void *)(base + ((iter - 32u) & 63u) * 16u);
      (void)xnLedgerRemove(a->l, old);
    }
  }
  (void)xnLedgerRemoveOwner(a->l, (uintptr_t)(a->tid + 1u));
  (void)xnLedgerCommit(a->l, XN_LEDGER_COMMIT_SHUTDOWN);
  return NULL;
}

static void test_tsan_concurrent_stress_and_rehash(void) {
  MockRes mr = {0};
  XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
  XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  assert(l != NULL);

  // Force multiple table growth rehashes (> 256 -> 512 -> 1024 -> 2048).
  for (uint32_t i = 1; i <= 1200; i++) {
    assert(xnLedgerAdd(l, (const void *)(uintptr_t)(0x800000u + i * 8u), XN_LEDGER_TEX_STORAGE, 16384u, 99u) == 1);
  }
  assert(xnLedgerVerify(l) == 1);
  assert(xnLedgerRemoveOwner(l, 99u) == 1200u);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(xnLedgerVerify(l) == 1);

  pthread_t th[4];
  StressArg args[4];
  for (uint32_t t = 0; t < 4; t++) {
    args[t] = (StressArg){ l, t, 0 };
    assert(pthread_create(&th[t], NULL, stress_worker_fn, &args[t]) == 0);
  }
  for (uint32_t t = 0; t < 4; t++) pthread_join(th[t], NULL);

  XnLedgerStats st;
  xnLedgerSnapshot(l, &st);
  assert(st.live_count == 0 && st.live_bytes == 0);
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);
  printf("PASS test_tsan_concurrent_stress_and_rehash (adds=%llu commits=%llu reqs=%llu)\n",
         (unsigned long long)st.total_adds, (unsigned long long)st.total_commits,
         (unsigned long long)st.residency_requests);
}

static int run_neg_controls(void) {
  int caught = 0;
  const int total = 6;

  // Fault 1: an uncommitted allocation published to VIEWS[] is caught by xnLedgerIsCommitted == 0.
  {
    MockRes mr = {0};
    XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
    XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
    const void *tex = (const void *)0x40000u;
    xnLedgerAdd(l, tex, XN_LEDGER_TEX_STORAGE, 65536u, 1u);
    if (!xnLedgerIsCommitted(l, tex)) {
      printf("LEDGER_NEG_CAUGHT[1/%d]: uncommitted_publish_detected\n", total);
      caught++;
    }
    xnLedgerDestroy(l);
  }

  // Fault 2: the same allocation added twice breaks xnLedgerVerify().
  {
    MockRes mr = {0};
    XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
    XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
    const void *p = (const void *)0x40100u;
    xnLedgerAdd(l, p, XN_LEDGER_UPLOAD_RING, 4096u, 1u);
    int dup = xnLedgerAdd(l, p, XN_LEDGER_UPLOAD_RING, 4096u, 1u);
    XnLedgerStats st;
    xnLedgerSnapshot(l, &st);
    if (dup == 0 && st.double_adds == 1 && xnLedgerVerify(l) == 0) {
      printf("LEDGER_NEG_CAUGHT[2/%d]: double_add_rejected_and_counted\n", total);
      caught++;
    }
    xnLedgerDestroy(l);
  }

  // Fault 3: removing an unknown one breaks xnLedgerVerify().
  {
    MockRes mr = {0};
    XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
    XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
    int rm = xnLedgerRemove(l, (const void *)0xDEAD00u);
    XnLedgerStats st;
    xnLedgerSnapshot(l, &st);
    if (rm == 0 && st.unknown_removes == 1 && xnLedgerVerify(l) == 0) {
      printf("LEDGER_NEG_CAUGHT[3/%d]: unknown_remove_rejected_and_counted\n", total);
      caught++;
    }
    xnLedgerDestroy(l);
  }

  // Fault 4: a leak before destroy shows in a nonzero live_count / live_bytes.
  {
    MockRes mr = {0};
    XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
    XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
    xnLedgerAdd(l, (const void *)0x40200u, XN_LEDGER_DRAWABLE, 1024u * 1024u, 1u);
    XnLedgerStats st;
    xnLedgerSnapshot(l, &st);
    if (st.live_count == 1 && st.live_bytes == 1024u * 1024u) {
      printf("LEDGER_NEG_CAUGHT[4/%d]: teardown_leak_detected (live=%llu bytes=%llu)\n",
             total, (unsigned long long)st.live_count, (unsigned long long)st.live_bytes);
      caught++;
    }
    xnLedgerDestroy(l);
  }

  // Fault 5: BEFORE_MAP commits only STATIC; a new DYNAMIC texture stays uncommitted until BEFORE_PUBLISH / xnLedgerEnsureCommitted / TICKET.
  {
    MockRes mr = {0};
    XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
    XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
    const void *ext = (const void *)0x40300u;
    const void *tex = (const void *)0x40400u;
    xnLedgerAdd(l, ext, XN_LEDGER_GUEST_EXTENT, 16ull << 20, 1u);
    xnLedgerAdd(l, tex, XN_LEDGER_TEX_STORAGE, 65536u, 2u);
    xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP);
    if (xnLedgerIsCommitted(l, ext) == 1 && xnLedgerIsCommitted(l, tex) == 0 &&
        atomic_load(&mr.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1 &&
        atomic_load(&mr.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == 0) {
      printf("LEDGER_NEG_CAUGHT[5/%d]: dynamic_tex_still_uncommitted_after_static_map_commit\n", total);
      caught++;
    }
    xnLedgerDestroy(l);
  }

  // Fault 6: a paced flush below its threshold must not commit or release retired allocations (a release before the set's commit shows, because the
  // DYNAMIC commits did not advance).
  {
    MockRes mr = {0};
    XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
    XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
    const void *tex = (const void *)0x40500u;
    xnLedgerAdd(l, tex, XN_LEDGER_TEX_STORAGE, 65536u, 2u);
    xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET);
    uint64_t commits_before = atomic_load(&mr.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);
    xnLedgerRemove(l, tex);
    int flushed = xnLedgerTryFlushRemovalsBatch(l, 128u, 64ull << 20);
    uint64_t commits_after = atomic_load(&mr.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);
    if (flushed == 0 && commits_after == commits_before) {
      printf("LEDGER_NEG_CAUGHT[6/%d]: premature_release_without_commit_detected\n", total);
      caught++;
    }
    xnLedgerDestroy(l);
  }

  if (caught == total) {
    printf("test_xn_ledger --neg: ALL %d/%d negative controls caught\n", caught, total);
    return 1;
  }
  fprintf(stderr, "test_xn_ledger --neg: ERROR only %d/%d caught\n", caught, total);
  return 2;
}

typedef struct {
  MockRes base;
  XnLedger *ledger;
  uint32_t pending_count[XN_LEDGER_BUCKET_COUNT];
  uint64_t commits_at_detach;
  uint64_t dyn_commits_at_request;
  uint32_t pending_at_request[XN_LEDGER_BUCKET_COUNT];
  uint64_t releases_ran;
  uint64_t released_items;
  int snapshot_ok_in_release;
} RetireMock;

typedef struct {
  RetireMock *rm;
  uint32_t count;
} RetireBatch;

static void rm_add(void *ctx, uint32_t bk, const void *a) { m_add(&((RetireMock *)ctx)->base, bk, a); }
static void rm_rem(void *ctx, uint32_t bk, const void *a) {
  RetireMock *rm = (RetireMock *)ctx;
  m_rem(&rm->base, bk, a);
  if (bk < XN_LEDGER_BUCKET_COUNT) rm->pending_count[bk]++;
}
static void rm_com(void *ctx, uint32_t bk) { m_com(&((RetireMock *)ctx)->base, bk); }
static void rm_req(void *ctx) {
  RetireMock *rm = (RetireMock *)ctx;
  rm->dyn_commits_at_request = atomic_load(&rm->base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);
  for (uint32_t i = 0; i < XN_LEDGER_BUCKET_COUNT; i++) rm->pending_at_request[i] = rm->pending_count[i];
  m_req(&rm->base);
}
static void rm_des(void *ctx) { m_des(&((RetireMock *)ctx)->base); }
static void *rm_detach(void *ctx, uint32_t bk) {
  RetireMock *rm = (RetireMock *)ctx;
  if (bk >= XN_LEDGER_BUCKET_COUNT || !rm->pending_count[bk]) return NULL;
  rm->commits_at_detach = atomic_load(&rm->base.commits);
  RetireBatch *b = malloc(sizeof *b);
  assert(b != NULL);
  b->rm = rm;
  b->count = rm->pending_count[bk];
  rm->pending_count[bk] = 0;
  return b;
}
static void rm_release(void *raw) {
  RetireBatch *b = (RetireBatch *)raw;
  RetireMock *rm = b->rm;
  // xnLedgerSnapshot inside release_retired shows that l->mu is free (else deadlock) and that commit() has completed (total_commits >=
  // commits_at_detach).
  XnLedgerStats st;
  xnLedgerSnapshot(rm->ledger, &st);
  assert(st.total_commits >= rm->commits_at_detach);
  rm->snapshot_ok_in_release = 1;
  rm->releases_ran++;
  rm->released_items += b->count;
  free(b);
}

static void test_tracked_non_resident_and_promotion(void) {
  MockRes mr = {0};
  XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
  XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  assert(l != NULL);

  const void *h1 = (const void *)0x50000u;
  const void *h2 = (const void *)0x50100u;
  assert(xnLedgerTrack(l, h1, XN_LEDGER_GUEST_EXTENT, 64ull << 20, 1u) == 1);
  assert(xnLedgerContains(l, h1) == 1);
  assert(xnLedgerIsCommitted(l, h1) == 0);
  assert(atomic_load(&mr.adds) == 0);

  XnLedgerStats st;
  xnLedgerSnapshot(l, &st);
  assert(st.live_count == 1 && st.live_bytes == (64ull << 20) && st.dirty == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 0); // non-resident track does not dirty residency set

  // Promote resident=0 -> 1 via xnLedgerSetResident.
  assert(xnLedgerSetResident(l, h1, 1) == 1);
  assert(xnLedgerSetResident(l, h1, 1) == 0); // idempotent no-op
  assert(atomic_load(&mr.adds) == 1);
  assert(xnLedgerIsCommitted(l, h1) == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 1);
  assert(xnLedgerIsCommitted(l, h1) == 1);

  // Demote resident=1 -> 0 while keeping allocation tracked; subsequent remove does not call backend->remove twice.
  assert(xnLedgerSetResident(l, h1, 0) == 1);
  assert(atomic_load(&mr.removes) == 1);
  assert(xnLedgerContains(l, h1) == 1);
  assert(xnLedgerIsCommitted(l, h1) == 0);
  assert(xnLedgerRemove(l, h1) == 1);
  assert(atomic_load(&mr.removes) == 1); // non-resident remove did not double-remove from Metal residency set.

  // xnLedgerEnsure promotes a tracked non-resident entry to resident=1 with 0 double_adds.
  assert(xnLedgerTrack(l, h2, XN_LEDGER_PIPELINE, 4096u, 2u) == 1);
  assert(xnLedgerEnsure(l, h2, XN_LEDGER_PIPELINE, 4096u, 2u) == 0);
  assert(atomic_load(&mr.adds) == 2);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  assert(xnLedgerIsCommitted(l, h2) == 1);
  assert(xnLedgerRemoveOwner(l, 2u) == 1u);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);
  printf("PASS test_tracked_non_resident_and_promotion\n");
}

static void test_post_commit_post_unlock_retirement(void) {
  RetireMock rm = {0};
  XnLedgerBackend be = { &rm, rm_add, rm_rem, rm_com, rm_req, rm_des, rm_detach, rm_release };
  XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  assert(l != NULL);
  rm.ledger = l;

  const void *a = (const void *)0x60000u;
  const void *b = (const void *)0x60100u;
  assert(xnLedgerAdd(l, a, XN_LEDGER_TEX_STORAGE, 4096u, 1u) == 1);
  assert(xnLedgerAdd(l, b, XN_LEDGER_TEX_STORAGE, 8192u, 1u) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 1);
  assert(rm.releases_ran == 0);

  assert(xnLedgerRemove(l, a) == 1);
  assert(xnLedgerRemove(l, b) == 1);
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 2 && rm.releases_ran == 0); // still retained until commit.
  // Small pure removals (<128 count and <64 MiB) are batched on TICKET, then flushed cleanly on SHUTDOWN.
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0);
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 2 && rm.releases_ran == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(rm.snapshot_ok_in_release == 1 && rm.releases_ran == 1 && rm.released_items == 2 &&
         rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 0);
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);
  printf("PASS test_post_commit_post_unlock_retirement\n");
}

static void test_bucket_isolation_and_removal_batching(void) {
  RetireMock rm = {0};
  XnLedgerBackend be = { &rm, rm_add, rm_rem, rm_com, rm_req, rm_des, rm_detach, rm_release };
  XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  assert(l != NULL);
  rm.ledger = l;

  // 1. Fill the STATIC bucket (guest extents and sparse windows) and commit once through BEFORE_MAP.
  const void *ext0 = (const void *)0x900000u;
  const void *win0 = (const void *)0x900100u;
  assert(xnLedgerAdd(l, ext0, XN_LEDGER_GUEST_EXTENT, 16ull << 20, 1u) == 1);
  assert(xnLedgerAdd(l, win0, XN_LEDGER_GUEST_EXTENT, 0, 1u) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == 0);

  // 2. Add and commit a steady texture, then 64 that come and go: xnLedgerEnsureCommitted on the committed one must do no commit on EITHER bucket.
  const void *steady_tex = (const void *)0x910000u;
  assert(xnLedgerAdd(l, steady_tex, XN_LEDGER_TEX_STORAGE, 4096u, 2u) == 1);
  const void *pub_steady[1] = { steady_tex };
  assert(xnLedgerEnsureCommitted(l, pub_steady, 1u, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 1);
  assert(xnLedgerIsCommitted(l, steady_tex) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == 1);

  for (uint32_t i = 0; i < 64u; i++) {
    assert(xnLedgerAdd(l, (const void *)(uintptr_t)(0x920000u + i * 16u), XN_LEDGER_TEX_STORAGE, 4096u, 2u) == 1);
  }
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  uint64_t dyn_before_rem = atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);
  for (uint32_t i = 0; i < 64u; i++) {
    assert(xnLedgerRemove(l, (const void *)(uintptr_t)(0x920000u + i * 16u)) == 1);
    // Repeated execViewRow publishing steady_tex during PLACED_SWEEP triggers zero commits.
    assert(xnLedgerEnsureCommitted(l, pub_steady, 1u, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 0);
    // BEFORE_PUBLISH with nothing pending commits nothing.
    assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 0);
    // Pure TICKET below batch threshold (64 < 128, 256 KiB < 64 MiB) triggers zero commits.
    assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0);
  }
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == dyn_before_rem);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1);

  // 3. At 128 pending removals DYNAMIC drains by itself inside xnLedgerRemove(), without a later ticket (STATIC untouched, the release still after
  // the unlock).
  for (uint32_t i = 0; i < 64u; i++) {
    assert(xnLedgerAdd(l, (const void *)(uintptr_t)(0x930000u + i * 16u), XN_LEDGER_TEX_STORAGE, 4096u, 2u) == 1);
  }
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1); // flushes prior 64 removals + new 64 adds together
  assert(rm.released_items == 64u);
  for (uint32_t i = 0; i < XN_LEDGER_REMOVE_BATCH_COUNT; i++) {
    assert(xnLedgerAdd(l, (const void *)(uintptr_t)(0x940000u + i * 16u), XN_LEDGER_TEX_STORAGE, 4096u, 2u) == 1);
  }
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  for (uint32_t i = 0; i < XN_LEDGER_REMOVE_BATCH_COUNT; i++) {
    assert(xnLedgerRemove(l, (const void *)(uintptr_t)(0x940000u + i * 16u)) == 1);
  }
  // Drained at the 128th removal without a TICKET commit.
  assert(rm.released_items == 64u + XN_LEDGER_REMOVE_BATCH_COUNT);
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1); // Still 1.

  // 4. Crossing bytes batch threshold (>= 64 MiB retired) auto-drains DYNAMIC inside xnLedgerRemove() even with 1 removal.
  const void *big_tex = (const void *)0x950000u;
  assert(xnLedgerAdd(l, big_tex, XN_LEDGER_TEX_STORAGE, XN_LEDGER_REMOVE_BATCH_BYTES, 2u) == 1);
  assert(xnLedgerEnsureCommitted(l, &big_tex, 1u, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 1);
  assert(xnLedgerRemove(l, big_tex) == 1);
  assert(rm.released_items == 64u + XN_LEDGER_REMOVE_BATCH_COUNT + 1u);
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1); // Still 1 across all dynamic churn.

  // 5. Cleanup via owner teardown + SHUTDOWN flushes everything cleanly.
  assert(xnLedgerRemoveOwner(l, 2u) == 65u); // steady_tex + 64 from 0x930000
  assert(xnLedgerRemoveOwner(l, 1u) == 2u);  // ext0 + win0
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 2); // 1 BEFORE_MAP + 1 SHUTDOWN.
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);
  printf("PASS test_bucket_isolation_and_removal_batching\n");
}

static void test_post_last_ticket_idle_and_pressure_drain(void) {
  RetireMock rm = {0};
  XnLedgerBackend be = { &rm, rm_add, rm_rem, rm_com, rm_req, rm_des, rm_detach, rm_release };
  XnLedger *l = xnLedgerCreate(&be, 1024ull * 1024ull /* 1 MiB budget */);
  assert(l != NULL);
  rm.ledger = l;

  // A STATIC extent and DYNAMIC textures, both committed.
  const void *ext = (const void *)0xA00000u;
  assert(xnLedgerAdd(l, ext, XN_LEDGER_GUEST_EXTENT, 512ull * 1024ull, 1u) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1);

  // Case 0 (released before the first ticket): committed through execViewRow (EnsureCommitted), never in a ticket, then released ->
  // xnLedgerTryFlushRemovals drains DYNAMIC after the unlock with 0 request_residency and 0 STATIC commits.
  const void *pre_tex = (const void *)0xA05000u;
  assert(xnLedgerAdd(l, pre_tex, XN_LEDGER_TEX_STORAGE, 65536u, 2u) == 1);
  assert(xnLedgerEnsureCommitted(l, &pre_tex, 1u, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 1);
  assert(xnLedgerRemove(l, pre_tex) == 1);
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 1 && rm.releases_ran == 0);
  assert(xnLedgerTryFlushRemovals(l) == 1);
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 0 && rm.releases_ran == 1 && rm.released_items == 1);
  assert(atomic_load(&rm.base.reqs) == 0);
  assert(xnLedgerTryFlushRemovals(l) == 0); // idempotent when clean
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1);

  const void *t[25];
  for (int i = 0; i < 25; i++) {
    t[i] = (const void *)(uintptr_t)(0xA10000u + (uintptr_t)i * 64u);
    assert(xnLedgerAdd(l, t[i], XN_LEDGER_TEX_STORAGE, 32ull * 1024ull, 2u) == 1);
  }
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  uint64_t dyn_c0 = atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);

  // Case A (Idle 1 Hz heartbeat after final ticket): remove 5 small textures (<128, <64 MiB), submit no more tickets.
  for (int i = 0; i < 5; i++) assert(xnLedgerRemove(l, t[i]) == 1);
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 5 && rm.releases_ran == 1);
  // 1 Hz heartbeat drains pending DYNAMIC removals strictly before calling request_residency, and releases post-unlock.
  assert(xnLedgerTryRequestResidency(l) == 1);
  assert(rm.pending_at_request[XN_LEDGER_BUCKET_DYNAMIC] == 0);
  assert(rm.dyn_commits_at_request == dyn_c0 + 1u);
  assert(rm.snapshot_ok_in_release == 1 && rm.releases_ran == 2 && rm.released_items == 6);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1);

  // Remove twenty textures in one batch. Metal still counts their memory until the commit.
  uint64_t dyn_before_batch = atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);
  for (int i = 5; i < 25; i++) assert(xnLedgerRemove(l, t[i]) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == dyn_before_batch); // Zero per-item commits.
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 20 && rm.releases_ran == 2);
  xnLedgerSetPressureBudget(l, 1024ull * 1024ull);
  assert(xnLedgerFlushRemovalsIfNeeded(l, 1280ull * 1024ull) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == dyn_before_batch + 1u); // Exactly 1 batch commit.
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 0 && rm.releases_ran == 3 && rm.released_items == 26);
  assert(xnLedgerFlushRemovalsIfNeeded(l, 1280ull * 1024ull) == 0);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == 1);

  assert(xnLedgerRemoveOwner(l, 1u) == 1u);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);
  printf("PASS test_post_last_ticket_idle_and_pressure_drain\n");
}

static void test_u64_saturation(void) {
  _Static_assert(XN_LEDGER_DEFAULT_BUDGET_BYTES == (12ull << 30), "default budget must be 64-bit 12 GiB");
  MockRes mr = {0};
  XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
  XnLedger *l = xnLedgerCreate(&be, 0);
  assert(l != NULL);
  // Additions stop at UINT64_MAX instead of wrapping, and a removal brings the exact value back.
  const void *p1 = (const void *)0x70000u;
  const void *p2 = (const void *)0x70100u;
  assert(xnLedgerAdd(l, p1, XN_LEDGER_GUEST_EXTENT, UINT64_MAX - 1024ull, 1u) == 1);
  assert(xnLedgerAdd(l, p2, XN_LEDGER_GUEST_EXTENT, 4096ull, 1u) == 1);
  XnLedgerStats st;
  xnLedgerSnapshot(l, &st);
  assert(st.live_bytes == UINT64_MAX);
  assert(st.cls_bytes[XN_LEDGER_GUEST_EXTENT] == UINT64_MAX);
  assert(xnLedgerVerify(l) == 1);

  assert(xnLedgerRemove(l, p1) == 1);
  xnLedgerSnapshot(l, &st);
  assert(st.live_bytes == 4096ull && st.cls_bytes[XN_LEDGER_GUEST_EXTENT] == 4096ull);
  assert(xnLedgerVerify(l) == 1);
  assert(xnLedgerRemove(l, p2) == 1);
  xnLedgerSnapshot(l, &st);
  assert(st.live_count == 0 && st.live_bytes == 0);
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);
  printf("PASS test_u64_saturation\n");
}

static void test_pin_for_shutdown_preserves_backend(void) {
  MockRes mr = {0};
  XnLedgerBackend be = { &mr, m_add, m_rem, m_com, m_req, m_des, NULL, NULL };
  XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  assert(l != NULL);
  assert(xnLedgerIsPinned(l) == 0);
  const void *p = (const void *)0x90000u;
  assert(xnLedgerAdd(l, p, XN_LEDGER_TEX_SPARSE_HEAP, 32ull << 20, 7u) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 1);
  xnLedgerPinForShutdown(l);
  assert(xnLedgerIsPinned(l) == 1);
  // Pinned destroy must not invoke backend.destroy or drop residency sets.
  xnLedgerDestroy(l);
  assert(atomic_load(&mr.destroys) == 0);
  assert(xnLedgerVerify(l) == 1);
  // Intentional one-time pin allocation check (not freed, matching shutdown pin semantics).
  printf("PASS test_pin_for_shutdown_preserves_backend\n");
}

typedef struct {
  XnLedger *ledger;
  int busy_ret;
} BusyTryCtx;
static void *busy_try_thread(void *arg) {
  BusyTryCtx *bc = (BusyTryCtx *)arg;
  bc->busy_ret = xnLedgerTryFlushRemovalsBatch(bc->ledger, 1u, 1ull);
  return NULL;
}
typedef struct {
  RetireMock rm;
  int probe_busy;
  int busy_ret;
} PacedMock;
static void pm_com(void *ctx, uint32_t bk) {
  PacedMock *pm = (PacedMock *)ctx;
  rm_com(&pm->rm, bk);
  if (pm->probe_busy && bk == XN_LEDGER_BUCKET_DYNAMIC) {
    pm->probe_busy = 0;
    // commit_bucket_locked holds l->mu; TryFlushRemovalsBatch from another thread must return 0 at once (trylock) and count paced_busy.
    BusyTryCtx bc = { pm->rm.ledger, -1 };
    pthread_t th;
    assert(pthread_create(&th, NULL, busy_try_thread, &bc) == 0);
    pthread_join(th, NULL);
    pm->busy_ret = bc.busy_ret;
  }
}
static void test_paced_removal_batch(void) {
  PacedMock pm;
  memset(&pm, 0, sizeof pm);
  XnLedgerBackend be = { &pm, rm_add, rm_rem, pm_com, rm_req, rm_des, rm_detach, rm_release };
  XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  assert(l != NULL);
  pm.rm.ledger = l;
  // Thresholds (64, 32 MiB) below xnLedgerRemove's own cap of 128 / 64 MiB, so that the branches of xnLedgerTryFlushRemovalsBatch (count, bytes, busy
  // lock, not due) are met for certain.
  xnLedgerSetRemovePacing(l, 64u, 32ull << 20);

  // 64 small DYNAMIC textures (32 KiB each) and 4 large ones (16 MiB each), committed.
  const void *small_t[64], *big_t[4];
  for (int i = 0; i < 64; i++) {
    small_t[i] = (const void *)(uintptr_t)(0xB00000u + (uintptr_t)i * 64u);
    assert(xnLedgerAdd(l, small_t[i], XN_LEDGER_TEX_STORAGE, 32ull << 10, 1u) == 1);
  }
  for (int i = 0; i < 4; i++) {
    big_t[i] = (const void *)(uintptr_t)(0xC00000u + (uintptr_t)i * 64u);
    assert(xnLedgerAdd(l, big_t[i], XN_LEDGER_TEX_STORAGE, 16ull << 20, 1u) == 1);
  }
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  uint64_t dyn0 = atomic_load(&pm.rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);

  // 1. Below both thresholds (32 removals, 1 MiB): paced xnLedgerFlushRemovals returns 0, 0 commits, paced_not_due++.
  for (int i = 0; i < 32; i++) assert(xnLedgerRemove(l, small_t[i]) == 1);
  assert(xnLedgerFlushRemovals(l) == 0);
  assert(atomic_load(&pm.rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == dyn0);
  assert(pm.rm.releases_ran == 0);
  XnLedgerStats st;
  xnLedgerSnapshot(l, &st);
  assert(st.paced_not_due == 1 && st.paced_flushes == 0 && st.paced_busy == 0);

  // 2. The count is reached (64): one commit; a trylock from another thread meanwhile returns 0 and paced_busy == 1; the release comes after the
  // commit and the unlock (snapshot_ok_in_release).
  for (int i = 32; i < 64; i++) assert(xnLedgerRemove(l, small_t[i]) == 1);
  pm.probe_busy = 1;
  pm.busy_ret = -1;
  assert(xnLedgerFlushRemovals(l) == 1);
  assert(pm.busy_ret == 0);
  assert(atomic_load(&pm.rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == dyn0 + 1u);
  assert(pm.rm.snapshot_ok_in_release == 1 && pm.rm.releases_ran == 1 && pm.rm.released_items == 64);
  xnLedgerSnapshot(l, &st);
  assert(st.paced_flushes == 1 && st.paced_busy == 1 && st.paced_not_due == 1);

  // 3. Bytes threshold (>= 32 MiB with only 2 removals): commits once.
  assert(xnLedgerRemove(l, big_t[0]) == 1);                           // 16 MiB < 32 MiB
  assert(xnLedgerTryFlushRemovalsBatch(l, 64u, 32ull << 20) == 0);
  assert(xnLedgerRemove(l, big_t[1]) == 1);                           // 32 MiB == 32 MiB
  assert(xnLedgerTryFlushRemovalsBatch(l, 64u, 32ull << 20) == 1);
  assert(atomic_load(&pm.rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == dyn0 + 2u);
  assert(pm.rm.releases_ran == 2 && pm.rm.released_items == 66);
  assert(xnLedgerRemove(l, big_t[2]) == 1);
  assert(xnLedgerRemove(l, big_t[3]) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);

  // 4. Clean small-only shutdown drain test (< 128, < 64 MiB -> SHUTDOWN drains 100% with 0 leaks).
  memset(&pm, 0, sizeof pm);
  l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  pm.rm.ledger = l;
  xnLedgerSetRemovePacing(l, 128u, 64ull << 20);
  for (int i = 0; i < 10; i++) assert(xnLedgerAdd(l, small_t[i], XN_LEDGER_TEX_STORAGE, 32ull << 10, 1u) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  for (int i = 0; i < 10; i++) assert(xnLedgerRemove(l, small_t[i]) == 1);
  assert(xnLedgerFlushRemovals(l) == 0);
  assert(pm.rm.releases_ran == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(pm.rm.releases_ran == 1 && pm.rm.released_items == 10);
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);
  printf("PASS test_paced_removal_batch\n");
}

// Pure removals during bursts of uploads: batches of 512 / 256 MiB, a higher pace is respected, and a texture added and removed before its commit
// never causes one at BEFORE_PUBLISH / TICKET.
static void test_upload_burst_dethrottle_and_phantom_add_cancel(void) {
  _Static_assert(XN_LEDGER_REMOVE_BATCH_COUNT == 512u, "removal count batch must be 512");
  _Static_assert(XN_LEDGER_REMOVE_BATCH_BYTES == (256ull << 20), "removal bytes batch must be 256 MiB");
  RetireMock rm = {0};
  XnLedgerBackend be = { &rm, rm_add, rm_rem, rm_com, rm_req, rm_des, rm_detach, rm_release };
  XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  assert(l != NULL);
  rm.ledger = l;

  // 1. 256 textures of 128 MiB together, committed: above 128 / 64 MiB, below 512 / 256 MiB.
  for (uint32_t i = 0; i < 256u; i++) {
    assert(xnLedgerAdd(l, (const void *)(uintptr_t)(0xD00000u + i * 32u), XN_LEDGER_TEX_STORAGE, 512ull << 10, 1u) == 1);
  }
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  uint64_t d0 = atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);

  // Remove all 256 (128 MiB): zero commits during xnLedgerRemove AND zero commits on subsequent pure-upload TICKETs.
  for (uint32_t i = 0; i < 256u; i++) {
    assert(xnLedgerRemove(l, (const void *)(uintptr_t)(0xD00000u + i * 32u)) == 1);
  }
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == d0);
  for (int tk = 0; tk < 16; tk++) {
    assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0);
  }
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == d0);
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 256u && rm.releases_ran == 0);

  // Adding 1 new texture commits immediately on TICKET (100% residency soundness!) and piggybacks all 256 removals for free.
  const void *fresh = (const void *)0xD90000u;
  assert(xnLedgerAdd(l, fresh, XN_LEDGER_TEX_STORAGE, 65536u, 1u) == 1);
  assert(xnLedgerIsCommitted(l, fresh) == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  assert(xnLedgerIsCommitted(l, fresh) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == d0 + 1u);
  assert(rm.releases_ran == 1 && rm.released_items == 256u);

  // 2. Added and removed before a commit -> no commit at BEFORE_PUBLISH / TICKET, while SHUTDOWN still commits and releases the removed one.
  const void *transient = (const void *)0xD91000u;
  assert(xnLedgerAdd(l, transient, XN_LEDGER_TEX_STORAGE, 65536u, 1u) == 1);
  assert(xnLedgerRemove(l, transient) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == d0 + 1u);

  // 3. Higher configured pace_count (e.g. 600) is honored by xnLedgerRemove & TICKET (doesn't undercut at 512).
  xnLedgerSetRemovePacing(l, 600u, 300ull << 20);
  for (uint32_t i = 0; i < 550u; i++) {
    assert(xnLedgerAdd(l, (const void *)(uintptr_t)(0xE00000u + i * 32u), XN_LEDGER_TEX_STORAGE, 4096u, 2u) == 1);
  }
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  uint64_t d1 = atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);
  for (uint32_t i = 0; i < 550u; i++) {
    assert(xnLedgerRemove(l, (const void *)(uintptr_t)(0xE00000u + i * 32u)) == 1);
  }
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == d1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0);

  // Cleanup: SHUTDOWN flushes all pending removals cleanly.
  assert(xnLedgerRemove(l, fresh) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(rm.pending_count[XN_LEDGER_BUCKET_DYNAMIC] == 0);
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);
  printf("PASS test_upload_burst_dethrottle_and_phantom_add_cancel\n");
}

static void test_pressure_vs_housekeeping_separation(void) {
  _Static_assert(XN_LEDGER_DEFAULT_PRESSURE_48G_BYTES == (26ull << 30), "48 GB pressure budget must be 26 GiB");
  RetireMock rm = {0};
  XnLedgerBackend be = { &rm, rm_add, rm_rem, rm_com, rm_req, rm_des, rm_detach, rm_release };
  XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  assert(l != NULL);
  rm.ledger = l;

  assert(xnLedgerDefaultPressureBudget(0) == (26ull << 30));
  assert(xnLedgerDefaultPressureBudget((3744ull << 30) / 100ull) == (26ull << 30));
  // Smaller Mac scaling (18 GiB rec_ws -> 70% = 12.6 GiB).
  uint64_t sm_18g = xnLedgerDefaultPressureBudget(18ull << 30);
  assert(sm_18g > (12ull << 30) && sm_18g < (13ull << 30));

  const void *ext = (const void *)0xF00000u;
  assert(xnLedgerAdd(l, ext, XN_LEDGER_GUEST_EXTENT, (117ull << 30) / 10ull, 1u) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 1);
  const uint64_t gameplay_mtl = (197ull << 30) / 10ull; // 19.7 GiB
  // 100 small textures (64 KiB each), committed; pace 64 / 32 MiB.
  xnLedgerSetRemovePacing(l, 64u, 32ull << 20);
  for (uint32_t i = 0; i < 100u; i++) {
    assert(xnLedgerAdd(l, (const void *)(uintptr_t)(0xF10000u + i * 32u), XN_LEDGER_TEX_STORAGE, 65536ull, 2u) == 1);
  }
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);

  // Below the batch limit, only memory pressure forces a commit.
  for (uint32_t i = 0; i < 10u; i++) {
    assert(xnLedgerRemove(l, (const void *)(uintptr_t)(0xF10000u + i * 32u)) == 1);
  }
  uint64_t dyn_before_if_needed = atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]);
  uint64_t stat_before_if_needed = atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]);
  assert(xnLedgerFlushRemovalsIfNeeded(l, gameplay_mtl) == 0);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == dyn_before_if_needed);
  assert(rm.releases_ran == 0);
  assert(xnLedgerFlushRemovalsIfNeeded(l, 26ull << 30) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == dyn_before_if_needed + 1u);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_STATIC]) == stat_before_if_needed);
  assert(rm.snapshot_ok_in_release == 1 && rm.releases_ran == 1 && rm.released_items == 10u);
  assert(xnLedgerFlushRemovalsIfNeeded(l, 30ull << 30) == 0); // 0 pending removals -> no-op even under pressure.

  // Remove 64 more (64 total == pace_count): FlushRemovalsIfNeeded flushes even at low 10 GiB (housekeeping!).
  for (uint32_t i = 10u; i < 74u; i++) {
    assert(xnLedgerRemove(l, (const void *)(uintptr_t)(0xF10000u + i * 32u)) == 1);
  }
  assert(xnLedgerFlushRemovalsIfNeeded(l, 10ull << 30) == 1);
  assert(atomic_load(&rm.base.bucket_commits[XN_LEDGER_BUCKET_DYNAMIC]) == dyn_before_if_needed + 2u);
  assert(rm.releases_ran == 2 && rm.released_items == 74u);
  // Cleanup.
  assert(xnLedgerRemoveOwner(l, 2u) == 26u);
  assert(xnLedgerRemove(l, ext) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  assert(xnLedgerVerify(l) == 1);
  xnLedgerDestroy(l);
  printf("PASS test_pressure_vs_housekeeping_separation\n");
}

// Residency requests outside the ledger lock
typedef struct {
  MockRes base;
  XnLedger *ledger;
  _Atomic uint64_t retains[XN_LEDGER_BUCKET_COUNT], reqs[XN_LEDGER_BUCKET_COUNT];
  _Atomic uint32_t order;                 // buckets in request order, 4 bits each (1 + bucket)
  _Atomic int hold[XN_LEDGER_BUCKET_COUNT]; // a request of this bucket blocks while set
  _Atomic int entered[XN_LEDGER_BUCKET_COUNT];
  _Atomic int live_requests, destroyed_during_request;
} ReqMock;
typedef struct { ReqMock *m; uint32_t bk; } ReqHandle;

static void rq_nap(void) { struct timespec ts = {0, 200000}; nanosleep(&ts, NULL); }
static void *rq_retain(void *ctx, uint32_t bk) {
  ReqMock *m = (ReqMock *)ctx;
  atomic_fetch_add(&m->retains[bk], 1);
  ReqHandle *h = malloc(sizeof *h);
  assert(h != NULL);
  h->m = m; h->bk = bk;
  return h;
}
static void rq_request_release(void *raw) {
  ReqHandle *h = (ReqHandle *)raw;
  ReqMock *m = h->m;
  atomic_fetch_add(&m->live_requests, 1);
  // Taking l->mu here proves the request runs unlocked (it would deadlock otherwise).
  XnLedgerStats st;
  xnLedgerSnapshot(m->ledger, &st);
  atomic_store(&m->entered[h->bk], 1);
  while (atomic_load(&m->hold[h->bk]) > 0) rq_nap();
  uint32_t o = atomic_load(&m->order);
  while (!atomic_compare_exchange_weak(&m->order, &o, (o << 4) | (1u + h->bk))) {}
  atomic_fetch_add(&m->reqs[h->bk], 1);
  atomic_fetch_sub(&m->live_requests, 1);
  free(h);
}
static void rq_destroy(void *ctx) {
  ReqMock *m = (ReqMock *)ctx;
  if (atomic_load(&m->live_requests)) atomic_store(&m->destroyed_during_request, 1);
  m_des(&m->base);
}
static XnLedger *rq_ledger(ReqMock *m, int on_commit) {
  XnLedgerBackend be = { m, m_add, m_rem, m_com, NULL, rq_destroy, NULL, NULL };
  XnLedger *l = xnLedgerCreate(&be, XN_LEDGER_DEFAULT_BUDGET_BYTES);
  assert(l != NULL);
  const XnLedgerResidencyOps ops = { rq_retain, rq_request_release, on_commit };
  m->ledger = l;
  xnLedgerSetResidencyOps(l, &ops);
  return l;
}
static uint64_t rq_n(ReqMock *m, uint32_t bk) { return atomic_load(&m->reqs[bk]); }
#define RQ_S XN_LEDGER_BUCKET_STATIC
#define RQ_D XN_LEDGER_BUCKET_DYNAMIC

// Which commits request, and how often: adds only, one request per set per call, none for removal-only commits.
static void test_request_policy(void) {
  ReqMock m = {0};
  XnLedger *l = rq_ledger(&m, 1);
  XnLedgerStats st;
  const void *ext = (const void *)0xC00000u, *t[4];
  for (int i = 0; i < 4; i++) t[i] = (const void *)(uintptr_t)(0xC10000u + (uintptr_t)i * 64u);
  assert(xnLedgerAdd(l, ext, XN_LEDGER_GUEST_EXTENT, 65536u, 1u) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 1);
  assert(rq_n(&m, RQ_S) == 1 && rq_n(&m, RQ_D) == 0);
  for (int i = 0; i < 4; i++) assert(xnLedgerAdd(l, t[i], XN_LEDGER_TEX_STORAGE, 65536u, 1u) == 1);
  assert(xnLedgerEnsureCommitted(l, t, 4u, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 1);
  assert(rq_n(&m, RQ_S) == 1 && rq_n(&m, RQ_D) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0 && rq_n(&m, RQ_D) == 1);   // clean: nothing

  // Removal-only commits (flush, SHUTDOWN) and an add that was removed before its commit: no request.
  assert(xnLedgerRemove(l, t[0]) == 1 && xnLedgerTryFlushRemovals(l) == 1);
  assert(xnLedgerAdd(l, t[0], XN_LEDGER_TEX_STORAGE, 65536u, 1u) == 1 && xnLedgerRemove(l, t[0]) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_SHUTDOWN) == 1);
  xnLedgerSnapshot(l, &st);
  assert(st.resid_rm_only_commits == 2 && st.resid_req_cnt == 2 && rq_n(&m, RQ_D) == 1);

  // A timer tick with pending DYNAMIC adds: one commit, then each set requested exactly once, DYNAMIC first.
  assert(xnLedgerAdd(l, t[0], XN_LEDGER_TEX_STORAGE, 65536u, 1u) == 1);
  atomic_store(&m.order, 0);
  assert(xnLedgerTryRequestResidency(l) == 1);
  assert(rq_n(&m, RQ_S) == 2 && rq_n(&m, RQ_D) == 2 && atomic_load(&m.order) == (((1u + RQ_D) << 4) | (1u + RQ_S)));
  xnLedgerRequestResidency(l);
  xnLedgerSnapshot(l, &st);
  assert(st.residency_requests == 2);
  assert(st.resid_path_cnt[XN_LEDGER_REQ_COMMIT] == 2 && st.resid_path_cnt[XN_LEDGER_REQ_TIMER] == 2 &&
         st.resid_path_cnt[XN_LEDGER_REQ_STARTUP] == 2 && st.resid_req_cnt == 6);
  assert(st.resid_req_ms_max <= st.resid_req_ms_total && st.resid_wait_cnt == 0);
  assert(atomic_load(&m.retains[RQ_S]) == rq_n(&m, RQ_S) && atomic_load(&m.retains[RQ_D]) == rq_n(&m, RQ_D));
  xnLedgerDestroy(l);

  // on_commit 0 (not detached): commits never request or wait; the timer still does.
  ReqMock z = {0};
  l = rq_ledger(&z, 0);
  assert(xnLedgerTryRequestResidency(l) == 1);
  assert(xnLedgerAdd(l, t[1], XN_LEDGER_TEX_STORAGE, 65536u, 1u) == 1 && xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  assert(rq_n(&z, RQ_D) == 1);
  assert(xnLedgerTryRequestResidency(l) == 1 && rq_n(&z, RQ_D) == 2);
  xnLedgerDestroy(l);
  printf("PASS test_request_policy\n");
}

typedef struct { XnLedger *l; const void *alloc; int op; _Atomic int done; } RqArg;
static void *rq_thread(void *raw) {
  RqArg *a = (RqArg *)raw;
  if (a->op == 0) (void)xnLedgerCommit(a->l, XN_LEDGER_COMMIT_TICKET);
  else if (a->op == 1) (void)xnLedgerEnsureCommitted(a->l, &a->alloc, 1u, XN_LEDGER_COMMIT_BEFORE_PUBLISH);
  else if (a->op == 2) (void)xnLedgerTryRequestResidency(a->l);
  else if (a->op == 3) xnLedgerDestroy(a->l);
  else (void)xnLedgerCommit(a->l, XN_LEDGER_COMMIT_BEFORE_MAP);
  atomic_store(&a->done, 1);
  return NULL;
}
static void rq_wait(_Atomic int *flag) { while (!atomic_load(flag)) rq_nap(); }
static void rq_settle(void) { struct timespec ts = {0, 20000000}; nanosleep(&ts, NULL); }

// While one thread's DYNAMIC request is stuck in the driver: every accounting call and every commit it does not concern
// goes through; a committer whose adds that request must cover returns only after it.
static void test_unlocked_request_and_coverage(void) {
  ReqMock m = {0};
  XnLedger *l = rq_ledger(&m, 1);
  const void *a = (const void *)0xD00000u, *old = (const void *)0xD00100u, *ext = (const void *)0xD00200u;
  assert(xnLedgerAdd(l, old, XN_LEDGER_TEX_STORAGE, 4096u, 1u) == 1 && xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  assert(xnLedgerAdd(l, a, XN_LEDGER_TEX_STORAGE, 4096u, 1u) == 1);
  atomic_store(&m.entered[RQ_D], 0);
  atomic_store(&m.hold[RQ_D], 1);
  pthread_t ta, tb, tc;
  RqArg A = { l, a, 1, 0 }, B = { l, NULL, 0, 0 }, C = { l, a, 1, 0 };
  assert(pthread_create(&ta, NULL, rq_thread, &A) == 0);
  rq_wait(&m.entered[RQ_D]);

  // Unlocked: none of these may block (the test hangs if they do).
  assert(xnLedgerIsCommitted(l, a) == 1);
  assert(xnLedgerEnsureCommitted(l, &old, 1u, XN_LEDGER_COMMIT_BEFORE_PUBLISH) == 0);   // covered long ago: no wait
  assert(xnLedgerAdd(l, ext, XN_LEDGER_GUEST_EXTENT, 65536u, 1u) == 1);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 1 && rq_n(&m, RQ_S) == 1);   // STATIC only: no wait
  assert(xnLedgerRemove(l, old) == 1 && xnLedgerTryFlushRemovals(l) == 1);              // removal flush: no wait
  // B submits (TICKET) and C publishes the same allocation: nothing is pending, but `a` is not wired yet.
  assert(pthread_create(&tb, NULL, rq_thread, &B) == 0);
  assert(pthread_create(&tc, NULL, rq_thread, &C) == 0);
  rq_settle();
  assert(!atomic_load(&A.done) && !atomic_load(&B.done) && !atomic_load(&C.done));
  atomic_store(&m.hold[RQ_D], 0);
  pthread_join(ta, NULL); pthread_join(tb, NULL); pthread_join(tc, NULL);
  XnLedgerStats st;
  xnLedgerSnapshot(l, &st);
  assert(st.resid_wait_cnt == 2 && rq_n(&m, RQ_D) == 2 && st.resid_req_ms_max >= 15.0);

  // A stuck timer refresh that covers no new add holds up nobody: clean commits, publishes and even new adds.
  atomic_store(&m.entered[RQ_S], 0);
  atomic_store(&m.hold[RQ_S], 1);
  RqArg T = { l, NULL, 2, 0 };
  assert(pthread_create(&ta, NULL, rq_thread, &T) == 0);
  rq_wait(&m.entered[RQ_S]);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 0);
  assert(xnLedgerCommit(l, XN_LEDGER_COMMIT_BEFORE_MAP) == 0);
  assert(xnLedgerAdd(l, old, XN_LEDGER_TEX_STORAGE, 4096u, 1u) == 1 && xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET) == 1);
  assert(!atomic_load(&T.done));

  // Destroy waits for the request in flight, then runs the backend's destroy.
  RqArg X = { l, NULL, 3, 0 };
  assert(pthread_create(&tb, NULL, rq_thread, &X) == 0);
  rq_settle();
  assert(!atomic_load(&X.done) && atomic_load(&m.base.destroys) == 0);
  atomic_store(&m.hold[RQ_S], 0);
  pthread_join(ta, NULL); pthread_join(tb, NULL);
  assert(atomic_load(&m.base.destroys) == 1 && !atomic_load(&m.destroyed_during_request));
  printf("PASS test_unlocked_request_and_coverage\n");
}

// Four threads add / commit / publish / tick / remove: when a committing call returns, its own allocation is covered by a
// request that started after the commit that carried it.
typedef struct { ReqMock *m; uint32_t tid; } CoverArg;
static void *rq_cover_worker(void *raw) {
  CoverArg *a = (CoverArg *)raw;
  XnLedger *l = a->m->ledger;
  for (uint32_t i = 0; i < 600u; i++) {
    const void *p = (const void *)(uintptr_t)(0x2000000u + a->tid * 0x100000u + (i & 31u) * 16u);
    (void)xnLedgerAdd(l, p, (i & 3u) ? XN_LEDGER_TEX_STORAGE : XN_LEDGER_GUEST_EXTENT, 4096u, a->tid + 1u);
    if (i & 1u) (void)xnLedgerCommit(l, XN_LEDGER_COMMIT_TICKET);
    else (void)xnLedgerEnsureCommitted(l, &p, 1u, XN_LEDGER_COMMIT_BEFORE_PUBLISH);
    assert(xnLedgerIsCommitted(l, p) == 1);
    if ((i & 15u) == 0u) (void)xnLedgerTryRequestResidency(l);
    (void)xnLedgerRemove(l, p);
  }
  return NULL;
}
static void test_concurrent_coverage(void) {
  ReqMock m = {0};
  XnLedger *l = rq_ledger(&m, 1);
  pthread_t th[4];
  CoverArg a[4];
  for (uint32_t i = 0; i < 4u; i++) { a[i] = (CoverArg){ &m, i }; assert(pthread_create(&th[i], NULL, rq_cover_worker, &a[i]) == 0); }
  for (uint32_t i = 0; i < 4u; i++) pthread_join(th[i], NULL);
  assert(xnLedgerVerify(l) == 1);
  XnLedgerStats st;
  xnLedgerSnapshot(l, &st);
  assert(st.resid_req_cnt == rq_n(&m, RQ_S) + rq_n(&m, RQ_D));
  xnLedgerDestroy(l);
  assert(atomic_load(&m.base.destroys) == 1 && !atomic_load(&m.destroyed_during_request));
  printf("PASS test_concurrent_coverage (requests=%llu waits=%llu rm_only=%llu)\n", (unsigned long long)st.resid_req_cnt,
         (unsigned long long)st.resid_wait_cnt, (unsigned long long)st.resid_rm_only_commits);
}

int main(int argc, char **argv) {
  assert(xnLedgerReclaimThreshold(0) == (16ull << 30));
  assert(xnLedgerReclaimThreshold(16ull << 30) == (15ull << 30));
  assert(xnLedgerReclaimThreshold(40ull << 30) == (16ull << 30));
  assert(xnLedgerReclaimThreshold(UINT64_MAX) == (16ull << 30));
  if (argc > 1 && strcmp(argv[1], "--neg") == 0) return run_neg_controls();
  test_classes_and_commit_rules();
  test_tracked_non_resident_and_promotion();
  test_post_commit_post_unlock_retirement();
  test_bucket_isolation_and_removal_batching();
  test_post_last_ticket_idle_and_pressure_drain();
  test_u64_saturation();
  test_pin_for_shutdown_preserves_backend();
  test_paced_removal_batch();
  test_upload_burst_dethrottle_and_phantom_add_cancel();
  test_pressure_vs_housekeeping_separation();
  test_request_policy();
  test_unlocked_request_and_coverage();
  test_concurrent_coverage();
  test_tsan_concurrent_stress_and_rehash();
  char err[256] = "";
  if (!check_d6_single_owner_static(err)) {
    fprintf(stderr, "FAIL test_d6_single_owner_static: %s\n", err);
    return 1;
  }
  printf("PASS test_d6_single_owner_static (1 XnLedger owner / 2 opaque buckets, 0 scattered exec/rt residency calls, 0 global scalers)\n");
  printf("ALL test_xn_ledger checks PASSED!\n");
  return 0;
}
