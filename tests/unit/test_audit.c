// The --audit / XNATIVE_AUDIT report (xn_audit.c): off, nothing is recorded or allocated; on, exact sums and ranking with bounded memory and
// concurrent updates, the [AUDIT_SUMMARY] line and its CLEAN / RED verdict. CPU only.
#include "xn_audit.h"
#include "xn_prof.h"
#include <pthread.h>
#include <sanitizer/allocator_interface.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static char g_buf[65536];

static int fake_key(uint32_t key32, uint64_t gh[3]) {
  if (key32 == 0xdeadu) return 0;   // unknown key: hashes stay 0
  gh[0] = (uint64_t)key32 * 3u; gh[1] = (uint64_t)key32 * 5u; gh[2] = (uint64_t)key32 * 7u;
  return 1;
}
static int fake_tex(uint32_t tex, uint32_t *fmt, uint32_t *w, uint32_t *h, uint32_t *levels, uint32_t *slices) {
  if (!tex) return 0;
  *fmt = 100u + tex; *w = 64u * tex; *h = 32u * tex; *levels = 1u + tex % 5u; *slices = 1u;
  return 1;
}
static GpuConvertJob job(uint32_t tex, uint64_t va, uint64_t bytes) {
  GpuConvertJob j;
  memset(&j, 0, sizeof j);
  j.texture = tex; j.va = va; j.bytes = bytes;
  return j;
}
static void fire_everything(void) {
  const uint64_t gh[3] = {1, 2, 3};
  xnAuditMscFallback(0x1234u, XN_AUDIT_ST_PS, 7);
  xnAuditPackFallback(0xabcdull, XN_AUDIT_ST_CS, XN_AUDIT_PACK_STOCK);
  xnAuditPsoFailed(gh, XN_AUDIT_ST_GFX, 0, 0x80004005u, "boom");
  if (g_xn_audit_on) xnAuditPsoDropSlow(gh, XN_AUDIT_ST_GFX, 0);
  GpuConvertJob j[2] = {job(5, 0x1000, 4096), job(5, 0x2000, 4096)};
  xnAuditConvJobs(0, j, 2);
  xnAuditRbSlow(0x5000, 9000000ull, 10, 256, 256, 0);
  xnAuditStrictWait(200000000ull);
  xnAuditRing(10, 5, 3, 1u << 20);
}
static int totals_zero(const XnAuditTotals *t) {
  static const XnAuditTotals z;
  return memcmp(t, &z, sizeof z) == 0;
}

static void test_off(void) {
  if (getenv("XNATIVE_AUDIT")) { printf("test_audit: XNATIVE_AUDIT set, default-off check skipped\n"); }
  else CHECK(!g_xn_audit_on);   // the constructor read nothing
  xnAuditTestReset(0);
  xnAuditSetKeyResolver(fake_key);
  xnAuditSetTexResolver(fake_tex);
  const size_t a0 = __sanitizer_get_current_allocated_bytes();
  for (int i = 0; i < 1000; i++) fire_everything();
  const size_t a1 = __sanitizer_get_current_allocated_bytes();
  CHECK(a1 == a0);   // off: no allocation at all
  XnAuditTotals t;
  xnAuditTotals(&t);
  CHECK(totals_zero(&t));   // off: nothing recorded
  XnAuditRow rows[4];
  for (uint32_t tb = XN_AUDIT_T_MSC; tb <= XN_AUDIT_T_RB; tb++) CHECK(xnAuditTop(tb, rows, 4) == 0);
  xnAuditReport("off");   // off: prints nothing, must not latch (checked by the on-mode report below)
}

static void test_on_no_alloc(void) {
  xnAuditTestReset(1);
  const size_t a0 = __sanitizer_get_current_allocated_bytes();
  for (int i = 0; i < 1000; i++) fire_everything();
  const size_t a1 = __sanitizer_get_current_allocated_bytes();
  CHECK(a1 == a0);   // on: fixed static tables, zero per-event malloc
  XnAuditTotals t;
  xnAuditTotals(&t);
  CHECK(t.msc_ps == 1000 && t.pack == 1000 && t.pso_drops == 1000 && t.pso_fails == 1000);
  CHECK(t.conv_bytes[0] == 1000ull * 8192u && t.conv_jobs == 2000);
  CHECK(t.rb_slow_n == 1000 && t.strict_n == 1000 && t.strict_ge100 == 1000 && t.strict_ge25 == 1000);
  CHECK(t.ring_allocs == 10 && t.ring_reused == 5 && t.ring_evicted == 3 && t.ring_peak_flight == (1u << 20));
}

static void test_msc_rank(void) {
  xnAuditTestReset(1);
  xnAuditSetKeyResolver(fake_key);
  // key k (1..20) gets k*10 PS fallbacks with reason k % 12 + 1; CS key 0x900 gets 5 with reason 3, 0xdead 1.
  for (uint32_t k = 1; k <= 20; k++)
    for (uint32_t n = 0; n < k * 10u; n++) xnAuditMscFallback(k, XN_AUDIT_ST_PS, k % 12u + 1u);
  for (int n = 0; n < 5; n++) xnAuditMscFallback(0x900u, XN_AUDIT_ST_CS, 3);
  xnAuditMscFallback(0xdeadu, XN_AUDIT_ST_CS, 9);
  // Same key, another reason = another row.
  for (int n = 0; n < 7; n++) xnAuditMscFallback(20u, XN_AUDIT_ST_PS, 11);
  XnAuditTotals t;
  xnAuditTotals(&t);
  CHECK(t.msc_ps == 2100u + 7u);   // sum k*10, k = 1..20 = 2100
  CHECK(t.msc_cs == 6);
  CHECK(t.msc_keys == 23 && t.msc_overflow == 0);
  XnAuditRow r[64];
  const uint32_t n = xnAuditTop(XN_AUDIT_T_MSC, r, XN_AUDIT_TOP);
  CHECK(n == XN_AUDIT_TOP);
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t k = 20u - i;
    CHECK(r[i].key == k && r[i].count == k * 10u && r[i].stage == XN_AUDIT_ST_PS && r[i].reason == k % 12u + 1u);
    CHECK(r[i].gh[1] == (uint64_t)k * 5u);   // resolver ran at claim
    if (i) CHECK(r[i - 1].count >= r[i].count);
  }
  const uint32_t m = xnAuditTop(XN_AUDIT_T_MSC, r, 64);   // all 23 rows; the unknown key keeps gh = 0
  CHECK(m == 23);
  int seen_dead = 0;
  for (uint32_t i = 0; i < m; i++)
    if (r[i].key == 0xdeadu) { seen_dead = 1; CHECK(r[i].gh[2] == 0 && r[i].stage == XN_AUDIT_ST_CS && r[i].count == 1); }
  CHECK(seen_dead);
}

static void test_capacity(void) {
  xnAuditTestReset(1);
  xnAuditSetKeyResolver(NULL);
  const uint32_t N = 3000;   // > XN_AUDIT_MSC_CAP distinct keys
  for (uint32_t k = 1; k <= N; k++) xnAuditMscFallback(k, XN_AUDIT_ST_CS, 1);
  XnAuditTotals t;
  xnAuditTotals(&t);
  CHECK(t.msc_cs == N);                              // totals stay exact
  CHECK(t.msc_keys <= XN_AUDIT_MSC_CAP);             // bounded
  CHECK(t.msc_keys + t.msc_overflow == N);           // every event either attributed or counted as overflow
  CHECK(t.msc_keys >= XN_AUDIT_MSC_CAP * 3u / 4u);   // linear probing fills most of the table
  // An already-present key still counts after the table is full.
  XnAuditRow r[64];
  uint32_t n = xnAuditTop(XN_AUDIT_T_MSC, r, 64);
  CHECK(n == 64);
  const uint64_t present = r[0].key;
  for (int i = 0; i < 50; i++) xnAuditMscFallback((uint32_t)present, XN_AUDIT_ST_CS, 1);
  n = xnAuditTop(XN_AUDIT_T_MSC, r, 1);
  CHECK(n == 1 && r[0].key == present && r[0].count == 51);

  // PSO list: at most XN_AUDIT_PSO_CAP unique entries.
  for (uint64_t k = 1; k <= 100; k++) {
    const uint64_t gh[3] = {k, k + 1, 0};
    xnAuditPsoDropSlow(gh, XN_AUDIT_ST_GFX, 0);
  }
  xnAuditTotals(&t);
  CHECK(t.pso_drops == 100 && t.pso_unique <= XN_AUDIT_PSO_CAP && t.pso_unique + t.pso_overflow == 100);
}

static void test_pso_pack(void) {
  xnAuditTestReset(1);
  const uint64_t a[3] = {0x1111, 0x2222, 0}, b[3] = {0, 0, 0x3333};
  char longerr[400];
  memset(longerr, 'x', sizeof longerr - 1);
  longerr[sizeof longerr - 1] = 0;
  xnAuditPsoFailed(a, XN_AUDIT_ST_GFX, 0, 0x80070057u, "MSL compile: use of undeclared identifier");
  for (int i = 0; i < 9; i++) xnAuditPsoDropSlow(a, XN_AUDIT_ST_GFX, 0);
  xnAuditPsoFailed(b, XN_AUDIT_ST_CS, 0, 0x80004005u, longerr);
  xnAuditPsoDropSlow(b, XN_AUDIT_ST_CS, 0);
  xnAuditPsoFailed(a, XN_AUDIT_ST_GFX, 1, 0x1u, NULL);   // RECT variant = its own entry
  xnAuditPsoDropSlow(NULL, XN_AUDIT_ST_MS, 0);              // unknown hashes
  XnAuditTotals t;
  xnAuditTotals(&t);
  CHECK(t.pso_drops == 11 && t.pso_fails == 3 && t.pso_unique == 4 && t.pso_overflow == 0);
  XnAuditRow r[8];
  const uint32_t n = xnAuditTop(XN_AUDIT_T_PSO, r, 8);
  CHECK(n == 4);
  CHECK(r[0].gh[0] == 0x1111 && r[0].gh[1] == 0x2222 && r[0].v[0] == 9 && r[0].v[1] == 1 && r[0].hr == 0x80070057u);
  CHECK(strcmp(r[0].err, "MSL compile: use of undeclared identifier") == 0);
  CHECK(r[1].gh[2] == 0x3333 && r[1].stage == XN_AUDIT_ST_CS && strlen(r[1].err) == XN_AUDIT_ERR_LEN - 1);
  int rect_seen = 0;
  for (uint32_t i = 0; i < n; i++)
    if (r[i].reason == 1) { rect_seen = 1; CHECK(r[i].v[0] == 0 && r[i].v[1] == 1 && strcmp(r[i].err, "?") == 0); }
  CHECK(rect_seen);

  for (int i = 0; i < 30; i++) xnAuditPackFallback(0x8ae60179ull, XN_AUDIT_ST_PS, XN_AUDIT_PACK_LAYOUT);
  for (int i = 0; i < 4; i++) xnAuditPackFallback(0x8ae60179ull, XN_AUDIT_ST_PS, XN_AUDIT_PACK_PIPE_TG);
  for (int i = 0; i < 12; i++) xnAuditPackFallback(0x42ull, XN_AUDIT_ST_CS, XN_AUDIT_PACK_STOCK);
  xnAuditPackFallback(0, XN_AUDIT_ST_N, XN_AUDIT_PACK_INVALID);
  xnAuditTotals(&t);
  CHECK(t.pack == 47 && t.pack_keys == 4);
  const uint32_t m = xnAuditTop(XN_AUDIT_T_PACK, r, 8);
  CHECK(m == 4);
  CHECK(r[0].key == 0x8ae60179ull && r[0].reason == XN_AUDIT_PACK_LAYOUT && r[0].count == 30);
  CHECK(r[1].key == 0x42ull && r[1].reason == XN_AUDIT_PACK_STOCK && r[1].count == 12);
  CHECK(r[2].reason == XN_AUDIT_PACK_PIPE_TG && r[2].count == 4);
  CHECK(strcmp(xnAuditPackWhyName(XN_AUDIT_PACK_STOCK), "stock_sha") == 0);
  CHECK(strcmp(xnAuditStageName(XN_AUDIT_ST_PS), "ps") == 0 && strcmp(xnAuditStageName(99), "?") == 0);
}

static void test_conv(void) {
  xnAuditTestReset(1);
  xnAuditSetTexResolver(fake_tex);
  // tex 7: 3 sync jobs (one batch, folded) + 1 map job; tex 3: 1 revive job (bigger); tex 9 interleaved.
  GpuConvertJob a[5] = {job(7, 0x10000, 1 << 20), job(7, 0x20000, 1 << 20), job(9, 0x900000, 4096),
                        job(7, 0x8000, 1 << 20), job(9, 0x901000, 4096)};
  xnAuditConvJobs(0, a, 5);
  GpuConvertJob b[1] = {job(7, 0x30000, 2 << 20)};
  xnAuditConvJobs(2, b, 1);
  GpuConvertJob c[1] = {job(3, 0x700000, 16 << 20)};
  xnAuditConvJobs(3, c, 1);
  GpuConvertJob d[1] = {job(4, 0x1, 1)};
  xnAuditConvJobs(1, d, 1);
  xnAuditConvJobs(4, d, 1);   // bad source: ignored
  XnAuditTotals t;
  xnAuditTotals(&t);
  CHECK(t.conv_bytes[0] == (3u << 20) + 8192u && t.conv_bytes[1] == 1 && t.conv_bytes[2] == (2u << 20) &&
        t.conv_bytes[3] == (16u << 20));
  CHECK(t.conv_jobs == 8 && t.conv_keys == 4);
  XnAuditRow r[8];
  const uint32_t n = xnAuditTop(XN_AUDIT_T_CONV, r, 8);
  CHECK(n == 4);
  CHECK(r[0].key == 3 && r[0].v[3] == (16u << 20) && r[0].count == 1 && r[0].fmt == 103 && r[0].w == 192);
  CHECK(r[1].key == 7 && r[1].v[0] == (3u << 20) && r[1].v[2] == (2u << 20) && r[1].count == 4);
  CHECK(r[1].lo == 0x8000 && r[1].hi == 0x30000 + (2u << 20));
  CHECK(r[2].key == 9 && r[2].v[0] == 8192 && r[2].count == 2 && r[2].lo == 0x900000 && r[2].hi == 0x902000);
  CHECK(r[3].key == 4 && r[3].v[1] == 1);
}

// multi-threaded exactness
enum { NTHREADS = 8, NITER = 20000, NKEYS = 40 };
static void *worker(void *arg) {
  const uint32_t id = (uint32_t)(uintptr_t)arg;
  for (uint32_t i = 0; i < NITER; i++) {
    const uint32_t k = (i * 7u + id) % NKEYS + 1u;   // every thread hits every key, racing on first claims
    xnAuditMscFallback(k, (k & 1u) ? XN_AUDIT_ST_PS : XN_AUDIT_ST_CS, 5);
    xnAuditPackFallback(k, XN_AUDIT_ST_CS, XN_AUDIT_PACK_GROUP);
    const uint64_t gh[3] = {k % 4u, 0, 0};
    xnAuditPsoDropSlow(gh, XN_AUDIT_ST_GFX, 0);
    GpuConvertJob j = job(k, 0x1000u * k, k);
    xnAuditConvJobs(i & 3u, &j, 1);
    if ((i & 1023u) == 0) xnAuditRbSlow(0x100000u * (id + 1u), 6000000ull + id, 1, 2, 3, i & 1u);
    xnAuditStrictWait((uint64_t)(i % 200u) * 1000000ull);
    xnAuditRing(i, i / 2u, i / 4u, (uint64_t)i * 4096u + id);
  }
  return NULL;
}
static void test_threads(void) {
  xnAuditTestReset(1);
  xnAuditSetKeyResolver(fake_key);
  xnAuditSetTexResolver(fake_tex);
  pthread_t th[NTHREADS];
  for (uintptr_t i = 0; i < NTHREADS; i++) CHECK(pthread_create(&th[i], NULL, worker, (void *)i) == 0);
  for (int i = 0; i < NTHREADS; i++) pthread_join(th[i], NULL);
  const uint64_t ev = (uint64_t)NTHREADS * NITER;
  XnAuditTotals t;
  xnAuditTotals(&t);
  CHECK(t.msc_ps + t.msc_cs == ev && t.msc_keys == NKEYS && t.msc_overflow == 0);
  CHECK(t.pack == ev && t.pack_keys == NKEYS);
  CHECK(t.pso_drops == ev && t.pso_unique == 4);
  CHECK(t.conv_jobs == ev && t.conv_keys == NKEYS);
  CHECK(t.rb_slow_n == (uint64_t)NTHREADS * ((NITER + 1023u) / 1024u) && t.rb_keys == NTHREADS);
  CHECK(t.rb_slow_max_ns == 6000000ull + NTHREADS - 1u);
  CHECK(t.strict_n == ev && t.strict_ge100 == (uint64_t)NTHREADS * (NITER / 200u) * 100u);
  CHECK(t.ring_allocs == NITER - 1u && t.ring_peak_flight == (uint64_t)(NITER - 1u) * 4096u + NTHREADS - 1u);
  // Per key: exact counts (each key k gets the same number of events from every thread).
  XnAuditRow r[64];
  uint64_t per_key[NKEYS + 1] = {0};
  for (uint32_t id = 0; id < NTHREADS; id++)
    for (uint32_t i = 0; i < NITER; i++) per_key[(i * 7u + id) % NKEYS + 1u]++;
  uint32_t n = xnAuditTop(XN_AUDIT_T_MSC, r, 64);
  CHECK(n == NKEYS);
  for (uint32_t i = 0; i < n; i++) {
    CHECK(r[i].key >= 1 && r[i].key <= NKEYS && r[i].count == per_key[r[i].key]);
    CHECK(r[i].gh[0] == r[i].key * 3u && r[i].reason == 5);
  }
  n = xnAuditTop(XN_AUDIT_T_PACK, r, 64);
  CHECK(n == NKEYS);
  for (uint32_t i = 0; i < n; i++) CHECK(r[i].count == per_key[r[i].key]);
  n = xnAuditTop(XN_AUDIT_T_CONV, r, 64);
  CHECK(n == NKEYS);
  for (uint32_t i = 0; i < n; i++) {
    const uint64_t k = r[i].key;
    CHECK(r[i].count == per_key[k] && r[i].v[0] + r[i].v[1] + r[i].v[2] + r[i].v[3] == per_key[k] * k);
    CHECK(r[i].lo == 0x1000u * k && r[i].hi == 0x1000u * k + k && r[i].fmt == 100u + k);
    if (i) CHECK(r[i - 1].v[0] + r[i - 1].v[1] + r[i - 1].v[2] + r[i - 1].v[3] >=
                 r[i].v[0] + r[i].v[1] + r[i].v[2] + r[i].v[3]);
  }
}

static void test_format_verdict(void) {
  // CLEAN: only non-gating flags (fallbacks, a 30 ms strict wait, conv traffic, ring churn).
  xnAuditTestReset(1);
  xnAuditSetKeyResolver(fake_key);
  xnAuditSetTexResolver(fake_tex);
  for (int i = 0; i < 3; i++) xnAuditMscFallback(0x77u, XN_AUDIT_ST_PS, 8);
  xnAuditMscFallback(0x99u, XN_AUDIT_ST_CS, 6);
  xnAuditPackFallback(0x8ae60179ull, XN_AUDIT_ST_PS, XN_AUDIT_PACK_LAYOUT);
  xnAuditStrictWait(30000000ull);
  GpuConvertJob j = job(12, 0xabc000, 3u << 20);
  xnAuditConvJobs(3, &j, 1);
  xnAuditRing(100, 900, 40, 300ull << 20);
  XnAuditTotals t;
  xnAuditTotals(&t);
  char v[512];
  CHECK(xnAuditVerdict(&t, v, sizeof v) == 1);
  CHECK(strncmp(v, "CLEAN", 5) == 0);
  CHECK(strstr(v, "msc_ps_fallbacks=3") && strstr(v, "msc_cs_fallbacks=1") && strstr(v, "pack_fallbacks=1") &&
        strstr(v, "pso_strict_ge25=1") && strstr(v, "ring_evictions=40"));
  size_t len = xnAuditFormat("window closed", g_buf, sizeof g_buf);
  CHECK(len == strlen(g_buf));
  static const char *const want[] = {
      "[AUDIT_SUMMARY] window closed: begin",
      "[AUDIT] pso_drops: total=0 failed=0 unique=0",
      "[AUDIT] msc_fallbacks: ps=3 cs=1 other=0 unique=2",
      "[AUDIT]   msc#00 stage=ps guest=0000000000000253 key32=00000077 reason=8 n=3",   // 0x77 * 5
      "[AUDIT]   msc#01 stage=cs guest=000000000000042f key32=00000099 reason=6 n=1",   // 0x99 * 7
      "[AUDIT] pack_fallbacks: total=1 unique=1",
      "[AUDIT]   pack#00 stage=ps guest=000000008ae60179 why=layout n=1",
      "[AUDIT] rb_slow: n=0 ",
      "[AUDIT] conv_top: total_mib=3.0 sync=0.0 ds_fence=0.0 map=0.0 revive=3.0 jobs=1 textures=1",
      "[AUDIT]   conv#00 tex=12 va=0xabc000 span=3145728 fmt=112 dim=768x384 mips=3 slices=1 mib=3.0 (100.0%)",
      "[AUDIT] pso_strict_waits: n=1 ge25=1 ge100=0 max_ms=30.0",
      "[AUDIT] flt_top: -",
      "[AUDIT] ring_churn: allocs=100 reused=900 evictions=40 peak_inflight_mib=300.0",
      "[AUDIT] verdict: CLEAN",
      "[AUDIT_SUMMARY] window closed: end",
  };
  for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
    if (!strstr(g_buf, want[i])) { fprintf(stderr, "missing: %s\n--- got ---\n%s", want[i], g_buf); g_fail++; }
  }
  // Every line is grep-able by its [AUDIT prefix.
  for (const char *p = g_buf; *p;) {
    CHECK(strncmp(p, "[AUDIT", 6) == 0);
    const char *nl = strchr(p, '\n');
    if (!nl) break;
    p = nl + 1;
  }

  // RED: one slow readback + one dropped PSO + one >= 100 ms strict wait, each named; truncated output stays NUL-ended.
  const uint64_t gh[3] = {0xa1, 0xb2, 0};
  xnAuditPsoFailed(gh, XN_AUDIT_ST_GFX, 0, 0x80004005u, "no fragment function");
  xnAuditPsoDropSlow(gh, XN_AUDIT_ST_GFX, 0);
  xnAuditRbSlow(0x7f0000, 12500000ull, 28, 1920, 1080, 1);
  xnAuditStrictWait(150000000ull);
  xnAuditTotals(&t);
  CHECK(xnAuditVerdict(&t, v, sizeof v) == 0);
  CHECK(strncmp(v, "RED: pso_drops=1 rb_slow=1 pso_strict_ge100=1", 45) == 0);
  CHECK(strstr(v, "pso_failed=1") != NULL);
  len = xnAuditFormat(NULL, g_buf, sizeof g_buf);
  static const char *const want2[] = {
      "[AUDIT_SUMMARY] exit: begin",
      "[AUDIT] pso_drops: total=1 failed=1 unique=1",
      ("[AUDIT]   pso#00 stage=gfx rect=0 drops=1 fails=1 vs_ms=00000000000000a1 ps=00000000000000b2 cs=0000000000000000 "
       "hr=80004005 err=\"no fragment function\""),
      "[AUDIT] rb_slow: n=1 sum_ms=12.5 max_ms=12.50 vas=1",
      "[AUDIT]   rb#00 va=0x7f0000 n=1 sync/shared=0/1 sum_ms=12.5 max_ms=12.50 fmt=28 dim=1920x1080",
      "[AUDIT] pso_strict_waits: n=2 ge25=2 ge100=1 max_ms=150.0",
      "[AUDIT] verdict: RED: pso_drops=1 rb_slow=1 pso_strict_ge100=1",
  };
  for (size_t i = 0; i < sizeof want2 / sizeof want2[0]; i++) {
    if (!strstr(g_buf, want2[i])) { fprintf(stderr, "missing: %s\n--- got ---\n%s", want2[i], g_buf); g_fail++; }
  }
  char small[100];
  len = xnAuditFormat("t", small, sizeof small);
  CHECK(len == sizeof small - 1 && small[sizeof small - 1] == 0);
  CHECK(xnAuditFormat("t", small, 0) == 0);

  // Each RED category alone flips the verdict.
  XnAuditTotals z;
  memset(&z, 0, sizeof z);
  CHECK(xnAuditVerdict(&z, v, sizeof v) == 1 && strcmp(v, "CLEAN") == 0);
  z.pso_drops = 2; CHECK(xnAuditVerdict(&z, v, sizeof v) == 0 && strcmp(v, "RED: pso_drops=2") == 0); z.pso_drops = 0;
  z.rb_slow_n = 3; CHECK(xnAuditVerdict(&z, v, sizeof v) == 0 && strcmp(v, "RED: rb_slow=3") == 0); z.rb_slow_n = 0;
  z.strict_ge100 = 4; z.strict_ge25 = 4;
  CHECK(xnAuditVerdict(&z, v, sizeof v) == 0 && strcmp(v, "RED: pso_strict_ge100=4 | nonzero: pso_strict_ge25=4") == 0);
  z.strict_ge100 = 0;
  CHECK(xnAuditVerdict(&z, v, sizeof v) == 1 && strcmp(v, "CLEAN | nonzero: pso_strict_ge25=4") == 0);
}

static void test_enable_and_report(void) {
  xnDiagTestSetOn(0, 0);
  xnAuditTestReset(0);
  xnAuditEnable();
  CHECK(g_xn_audit_on && g_xn_flt_hist_on && g_xn_rb_diag_on);
  const char *e = getenv("XNATIVE_AUDIT");
  CHECK(e && strcmp(e, "1") == 0);
  // With FLT_HIST on, flt_top names the top RIP buckets (recorded from 3d frame 100).
  xnFltHistRecord(200, 0x140001234ull, 0x8000000000ull, 4, XN_FLT_ACC_WR, 0, 0, XN_FLT_O_GRANT, 50000, 20000);
  xnFltHistRecord(201, 0x140001234ull, 0x8000010000ull, 4, XN_FLT_ACC_WR, 0, 0, XN_FLT_O_GRANT, 30000, 10000);
  xnFltHistRecord(202, 0x140005678ull, 0x8000020000ull, 8, XN_FLT_ACC_RD, 0, 0, XN_FLT_O_RB_SYNC, 90000, 80000);
  char flt[512];
  (void)xnFltHistTopBrief(5, flt, sizeof flt);
  CHECK(strstr(flt, "rip=0x140001234 n=2 avg_us=40.0 touch_us=15.0") != NULL);
  CHECK(strstr(flt, "; rip=0x140005678 n=1 avg_us=90.0 touch_us=80.0 out=rb_sync") != NULL);
  xnAuditMscFallback(1, XN_AUDIT_ST_PS, 2);
  (void)xnAuditFormat("t", g_buf, sizeof g_buf);
  CHECK(strstr(g_buf, "[AUDIT] flt_top: rip=0x140001234") != NULL);
  CHECK(strstr(g_buf, "refused=") == NULL);   // The inline refusal tally is gone
  // The report prints once (stderr; silenced by `make audit`'s caller as needed).
  FILE *saved = stderr;
  FILE *sink = fopen("/dev/null", "w");
  if (sink) stderr = sink;
  xnAuditReport("first");
  xnAuditReport("second");
  if (sink) { stderr = saved; fclose(sink); }
}

int main(void) {
  test_off();
  test_on_no_alloc();
  test_msc_rank();
  test_capacity();
  test_pso_pack();
  test_conv();
  test_threads();
  test_format_verdict();
  test_enable_and_report();
  if (g_fail) { fprintf(stderr, "test_audit: %d failure(s)\n", g_fail); return 1; }
  printf("test_audit: OK\n");
  return 0;
}
