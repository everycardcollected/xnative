// xn_audit.c: counts fallbacks and anomalies (xn_audit.h). Static, bounded, lock-free tables.
#include "xn_audit.h"
#include "xn_prof.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool g_xn_audit_on = false;
static int audit_env_on(void) {
  const char *s = getenv("XNATIVE_AUDIT");
  return s && *s && atoi(s) != 0;
}
__attribute__((constructor)) static void xn_audit_env_init(void) { g_xn_audit_on = audit_env_on(); }
void xnAuditEnable(void) {
  setenv("XNATIVE_AUDIT", "1", 1);
  g_xn_audit_on = true;
  g_xn_flt_hist_on = true;   // XNATIVE_FLT_HIST=1
  g_xn_rb_diag_on = true;    // XNATIVE_RB_DIAG=1
}

const char *xnAuditStageName(uint32_t stage) {
  static const char *const n[XN_AUDIT_ST_N] = {"cs", "vs", "ms", "ps", "gfx"};
  return stage < XN_AUDIT_ST_N ? n[stage] : "?";
}
const char *xnAuditPackWhyName(uint32_t why) {
  static const char *const n[XN_AUDIT_PACK_N] = {"?", "stage", "layout", "stock_sha", "group", "rejected",
                                                 "pipe_tg_simd", "pipe_fail", "invalid_json"};
  return why < XN_AUDIT_PACK_N ? n[why] : "?";
}

// One bounded open-addressed table. A slot is claimed by CAS on fp (0 = empty); its key fields are then stored by the claimer (relaxed)
// and ready is released. Counts go to whichever slot holds fp, so concurrent first events of one key are never lost. A key that finds no
// slot within XN_AUDIT_PROBE probes is counted in overflow (totals stay exact, attribution is dropped).
typedef struct {
  _Atomic uint64_t fp, key, count, v[4], lo, hi, gh[3];
  _Atomic uint32_t stage, reason, fmt, w, h, levels, slices, ready;
} AudSlot;
typedef struct {
  _Atomic uint64_t keys, overflow;
} AudTab;

static AudSlot g_msc[XN_AUDIT_MSC_CAP], g_pack[XN_AUDIT_PACK_CAP], g_conv[XN_AUDIT_CONV_CAP], g_rb[XN_AUDIT_RB_CAP],
    g_pso[XN_AUDIT_PSO_CAP];
static AudTab t_msc, t_pack, t_conv, t_rb, t_pso;
static _Atomic uint64_t g_msc_by_stage[XN_AUDIT_ST_N + 1];
static _Atomic uint64_t g_pack_n, g_pso_drops, g_pso_fails, g_conv_bytes[4], g_conv_jobs;
static _Atomic uint64_t g_rb_n, g_rb_ns, g_rb_max;
static _Atomic uint64_t g_sw_n, g_sw_ge25, g_sw_ge100, g_sw_max;
static _Atomic uint64_t g_ring_alloc, g_ring_reuse, g_ring_evict, g_ring_peak;
static pthread_mutex_t g_pso_mu = PTHREAD_MUTEX_INITIALIZER;   // PSO error strings only (rare)
static char g_pso_err[XN_AUDIT_PSO_CAP][XN_AUDIT_ERR_LEN];
static _Atomic XnAuditKeyFn g_key_fn;
static _Atomic XnAuditTexFn g_tex_fn;

void xnAuditSetKeyResolver(XnAuditKeyFn fn) { atomic_store_explicit(&g_key_fn, fn, memory_order_release); }
void xnAuditSetTexResolver(XnAuditTexFn fn) { atomic_store_explicit(&g_tex_fn, fn, memory_order_release); }

static inline uint64_t mix64(uint64_t x) {
  x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27; x *= 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}
static inline uint64_t fp_of(uint64_t a, uint64_t b, uint64_t c) {
  const uint64_t f = mix64(a ^ mix64(b + 0x9e3779b97f4a7c15ull) ^ mix64(c + 0x632be59bd9b4e019ull));
  return f ? f : 1u;
}
#define RLX memory_order_relaxed
static inline void amax(_Atomic uint64_t *p, uint64_t v) {
  uint64_t m = atomic_load_explicit(p, RLX);
  while (v > m && !atomic_compare_exchange_weak_explicit(p, &m, v, RLX, RLX)) {}
}
static inline void amin_nz(_Atomic uint64_t *p, uint64_t v) {   // 0 = unset
  uint64_t m = atomic_load_explicit(p, RLX);
  while ((m == 0 || v < m) && !atomic_compare_exchange_weak_explicit(p, &m, v, RLX, RLX)) {}
}
// The slot of fp (*fresh = 1: this call claimed it), or NULL (table overflow, counted).
static AudSlot *aud_get(AudSlot *s, uint32_t cap, AudTab *t, uint64_t fp, int *fresh) {
  *fresh = 0;
  uint32_t i = (uint32_t)(fp ^ (fp >> 32)) & (cap - 1u);
  for (uint32_t k = 0; k < cap && k < XN_AUDIT_PROBE; k++, i = (i + 1u) & (cap - 1u)) {
    uint64_t cur = atomic_load_explicit(&s[i].fp, memory_order_acquire);
    if (cur == fp) return &s[i];
    if (cur == 0) {
      if (atomic_compare_exchange_strong_explicit(&s[i].fp, &cur, fp, memory_order_acq_rel, memory_order_acquire)) {
        atomic_fetch_add_explicit(&t->keys, 1, RLX);
        *fresh = 1;
        return &s[i];
      }
      if (cur == fp) return &s[i];
    }
  }
  atomic_fetch_add_explicit(&t->overflow, 1, RLX);
  return NULL;
}
static inline void slot_ready(AudSlot *e) { atomic_store_explicit(&e->ready, 1u, memory_order_release); }

void xnAuditMscFallbackSlow(uint32_t key32, uint32_t stage, uint32_t reason) {
  atomic_fetch_add_explicit(&g_msc_by_stage[stage < XN_AUDIT_ST_N ? stage : XN_AUDIT_ST_N], 1, RLX);
  int fresh;
  AudSlot *e = aud_get(g_msc, XN_AUDIT_MSC_CAP, &t_msc, fp_of(key32, stage, reason), &fresh);
  if (!e) return;
  if (fresh) {
    atomic_store_explicit(&e->key, key32, RLX);
    atomic_store_explicit(&e->stage, stage, RLX);
    atomic_store_explicit(&e->reason, reason, RLX);
    uint64_t gh[3] = {0, 0, 0};
    XnAuditKeyFn fn = atomic_load_explicit(&g_key_fn, memory_order_acquire);
    if (fn && key32 && fn(key32, gh))
      for (int k = 0; k < 3; k++) atomic_store_explicit(&e->gh[k], gh[k], RLX);
    slot_ready(e);
  }
  atomic_fetch_add_explicit(&e->count, 1, RLX);
}
void xnAuditPackFallbackSlow(uint64_t guest_hash, uint32_t stage, uint32_t why) {
  atomic_fetch_add_explicit(&g_pack_n, 1, RLX);
  int fresh;
  AudSlot *e = aud_get(g_pack, XN_AUDIT_PACK_CAP, &t_pack, fp_of(guest_hash, stage, why), &fresh);
  if (!e) return;
  if (fresh) {
    atomic_store_explicit(&e->key, guest_hash, RLX);
    atomic_store_explicit(&e->stage, stage, RLX);
    atomic_store_explicit(&e->reason, why, RLX);
    slot_ready(e);
  }
  atomic_fetch_add_explicit(&e->count, 1, RLX);
}
static AudSlot *pso_slot(const uint64_t gh[3], uint32_t stage, uint32_t rect) {
  const uint64_t z[3] = {0, 0, 0};
  if (!gh) gh = z;
  int fresh;
  AudSlot *e = aud_get(g_pso, XN_AUDIT_PSO_CAP, &t_pso, fp_of(gh[0] ^ mix64(gh[1]), gh[2], (uint64_t)stage << 1 | (rect & 1u)),
                       &fresh);
  if (e && fresh) {
    for (int k = 0; k < 3; k++) atomic_store_explicit(&e->gh[k], gh[k], RLX);
    atomic_store_explicit(&e->stage, stage, RLX);
    atomic_store_explicit(&e->reason, rect & 1u, RLX);
    slot_ready(e);
  }
  return e;
}
void xnAuditPsoFailedSlow(const uint64_t gh[3], uint32_t stage, uint32_t rect, uint32_t hr, const char *err) {
  atomic_fetch_add_explicit(&g_pso_fails, 1, RLX);
  AudSlot *e = pso_slot(gh, stage, rect);
  if (!e) return;
  atomic_fetch_add_explicit(&e->v[1], 1, RLX);
  atomic_fetch_add_explicit(&e->count, 1, RLX);
  atomic_store_explicit(&e->fmt, hr, RLX);   // hr of the latest failure
  pthread_mutex_lock(&g_pso_mu);
  char *dst = g_pso_err[e - g_pso];
  if (!dst[0] || (err && *err)) snprintf(dst, XN_AUDIT_ERR_LEN, "%s", err && *err ? err : "?");
  pthread_mutex_unlock(&g_pso_mu);
}
void xnAuditPsoDropSlow(const uint64_t gh[3], uint32_t stage, uint32_t rect) {
  atomic_fetch_add_explicit(&g_pso_drops, 1, RLX);
  AudSlot *e = pso_slot(gh, stage, rect);
  if (!e) return;
  atomic_fetch_add_explicit(&e->v[0], 1, RLX);
  atomic_fetch_add_explicit(&e->count, 1, RLX);
}
static void conv_add(uint32_t src, uint32_t tex, uint64_t lo, uint64_t hi, uint64_t bytes, uint64_t jobs) {
  int fresh;
  AudSlot *e = aud_get(g_conv, XN_AUDIT_CONV_CAP, &t_conv, fp_of(tex, 0x636f6e76u, 0), &fresh);
  if (!e) return;
  if (fresh) {
    atomic_store_explicit(&e->key, tex, RLX);
    uint32_t f = 0, w = 0, h = 0, l = 0, s = 0;
    XnAuditTexFn fn = atomic_load_explicit(&g_tex_fn, memory_order_acquire);
    if (fn && fn(tex, &f, &w, &h, &l, &s)) {
      atomic_store_explicit(&e->fmt, f, RLX); atomic_store_explicit(&e->w, w, RLX);
      atomic_store_explicit(&e->h, h, RLX); atomic_store_explicit(&e->levels, l, RLX);
      atomic_store_explicit(&e->slices, s, RLX);
    }
    slot_ready(e);
  }
  atomic_fetch_add_explicit(&e->v[src], bytes, RLX);
  atomic_fetch_add_explicit(&e->count, jobs, RLX);
  amin_nz(&e->lo, lo ? lo : 1u);
  amax(&e->hi, hi);
}
void xnAuditConvJobsSlow(uint32_t src, const GpuConvertJob *jobs, uint32_t n) {
  if (!jobs || !n || src > 3u) return;
  uint32_t i = 0;
  while (i < n) {   // fold each run of one texture's jobs into one table update
    const uint32_t tex = jobs[i].texture;
    uint64_t lo = jobs[i].va, hi = jobs[i].va + jobs[i].bytes, b = 0, c = 0;
    for (; i < n && jobs[i].texture == tex; i++, c++) {
      b += jobs[i].bytes;
      if (jobs[i].va < lo) lo = jobs[i].va;
      if (jobs[i].va + jobs[i].bytes > hi) hi = jobs[i].va + jobs[i].bytes;
    }
    atomic_fetch_add_explicit(&g_conv_bytes[src], b, RLX);
    atomic_fetch_add_explicit(&g_conv_jobs, c, RLX);
    conv_add(src, tex, lo, hi, b, c);
  }
}
void xnAuditRbSlowSlow(uint64_t va, uint64_t ns, uint32_t fmt, uint32_t w, uint32_t h, uint32_t kind) {
  atomic_fetch_add_explicit(&g_rb_n, 1, RLX);
  atomic_fetch_add_explicit(&g_rb_ns, ns, RLX);
  amax(&g_rb_max, ns);
  int fresh;
  AudSlot *e = aud_get(g_rb, XN_AUDIT_RB_CAP, &t_rb, fp_of(va, 0x72627677u, 0), &fresh);
  if (!e) return;
  if (fresh) {
    atomic_store_explicit(&e->key, va, RLX);
    atomic_store_explicit(&e->fmt, fmt, RLX); atomic_store_explicit(&e->w, w, RLX); atomic_store_explicit(&e->h, h, RLX);
    slot_ready(e);
  }
  atomic_fetch_add_explicit(&e->count, 1, RLX);
  atomic_fetch_add_explicit(&e->v[0], ns, RLX);
  amax(&e->v[1], ns);
  atomic_fetch_add_explicit(&e->v[2 + (kind ? 1 : 0)], 1, RLX);   // sync / shared (SharedLinear wait) counts
}
void xnAuditStrictWaitSlow(uint64_t ns) {
  atomic_fetch_add_explicit(&g_sw_n, 1, RLX);
  if (ns >= 25000000ull) atomic_fetch_add_explicit(&g_sw_ge25, 1, RLX);
  if (ns >= 100000000ull) atomic_fetch_add_explicit(&g_sw_ge100, 1, RLX);
  amax(&g_sw_max, ns);
}
void xnAuditRingSlow(uint64_t allocs, uint64_t reused, uint64_t evicted, uint64_t flight_bytes) {
  amax(&g_ring_alloc, allocs);
  amax(&g_ring_reuse, reused);
  amax(&g_ring_evict, evicted);
  amax(&g_ring_peak, flight_bytes);
}

void xnAuditTotals(XnAuditTotals *o) {
  if (!o) return;
  memset(o, 0, sizeof *o);
  o->msc_cs = atomic_load_explicit(&g_msc_by_stage[XN_AUDIT_ST_CS], RLX);
  o->msc_ps = atomic_load_explicit(&g_msc_by_stage[XN_AUDIT_ST_PS], RLX);
  for (uint32_t s = 0; s <= XN_AUDIT_ST_N; s++)
    if (s != XN_AUDIT_ST_CS && s != XN_AUDIT_ST_PS) o->msc_other += atomic_load_explicit(&g_msc_by_stage[s], RLX);
  o->msc_keys = atomic_load_explicit(&t_msc.keys, RLX);
  o->msc_overflow = atomic_load_explicit(&t_msc.overflow, RLX);
  o->pack = atomic_load_explicit(&g_pack_n, RLX);
  o->pack_keys = atomic_load_explicit(&t_pack.keys, RLX);
  o->pack_overflow = atomic_load_explicit(&t_pack.overflow, RLX);
  o->pso_drops = atomic_load_explicit(&g_pso_drops, RLX);
  o->pso_fails = atomic_load_explicit(&g_pso_fails, RLX);
  o->pso_unique = atomic_load_explicit(&t_pso.keys, RLX);
  o->pso_overflow = atomic_load_explicit(&t_pso.overflow, RLX);
  for (int k = 0; k < 4; k++) o->conv_bytes[k] = atomic_load_explicit(&g_conv_bytes[k], RLX);
  o->conv_jobs = atomic_load_explicit(&g_conv_jobs, RLX);
  o->conv_keys = atomic_load_explicit(&t_conv.keys, RLX);
  o->conv_overflow = atomic_load_explicit(&t_conv.overflow, RLX);
  o->rb_slow_n = atomic_load_explicit(&g_rb_n, RLX);
  o->rb_slow_ns = atomic_load_explicit(&g_rb_ns, RLX);
  o->rb_slow_max_ns = atomic_load_explicit(&g_rb_max, RLX);
  o->rb_keys = atomic_load_explicit(&t_rb.keys, RLX);
  o->rb_overflow = atomic_load_explicit(&t_rb.overflow, RLX);
  o->strict_n = atomic_load_explicit(&g_sw_n, RLX);
  o->strict_ge25 = atomic_load_explicit(&g_sw_ge25, RLX);
  o->strict_ge100 = atomic_load_explicit(&g_sw_ge100, RLX);
  o->strict_max_ns = atomic_load_explicit(&g_sw_max, RLX);
  o->ring_allocs = atomic_load_explicit(&g_ring_alloc, RLX);
  o->ring_reused = atomic_load_explicit(&g_ring_reuse, RLX);
  o->ring_evicted = atomic_load_explicit(&g_ring_evict, RLX);
  o->ring_peak_flight = atomic_load_explicit(&g_ring_peak, RLX);
}
static uint64_t slot_metric(uint32_t table, const AudSlot *e) {
  switch (table) {
    case XN_AUDIT_T_CONV: {
      uint64_t b = 0;
      for (int k = 0; k < 4; k++) b += atomic_load_explicit(&e->v[k], RLX);
      return b;
    }
    case XN_AUDIT_T_RB: return atomic_load_explicit(&e->v[0], RLX);   // total ns
    case XN_AUDIT_T_PSO: {   // drops first, then failures (capped so they never outrank one more drop)
      const uint64_t f = atomic_load_explicit(&e->v[1], RLX);
      return (atomic_load_explicit(&e->v[0], RLX) << 12) + (f < 4095u ? f : 4095u);
    }
    default: return atomic_load_explicit(&e->count, RLX);
  }
}
uint32_t xnAuditTop(uint32_t table, XnAuditRow *out, uint32_t n) {
  AudSlot *s;
  uint32_t cap;
  switch (table) {
    case XN_AUDIT_T_MSC: s = g_msc; cap = XN_AUDIT_MSC_CAP; break;
    case XN_AUDIT_T_PACK: s = g_pack; cap = XN_AUDIT_PACK_CAP; break;
    case XN_AUDIT_T_PSO: s = g_pso; cap = XN_AUDIT_PSO_CAP; break;
    case XN_AUDIT_T_CONV: s = g_conv; cap = XN_AUDIT_CONV_CAP; break;
    case XN_AUDIT_T_RB: s = g_rb; cap = XN_AUDIT_RB_CAP; break;
    default: return 0;
  }
  if (!out || !n) return 0;
  enum { MAXN = 64 };
  if (n > MAXN) n = MAXN;
  uint32_t idx[MAXN];
  uint64_t met[MAXN];
  uint32_t k = 0;
  for (uint32_t i = 0; i < cap; i++) {
    if (!atomic_load_explicit(&s[i].ready, memory_order_acquire)) continue;
    const uint64_t m = slot_metric(table, &s[i]);
    if (!m) continue;
    uint32_t j;
    if (k < n) j = k++;
    else if (m > met[n - 1]) j = n - 1;
    else continue;
    while (j > 0 && met[j - 1] < m) { idx[j] = idx[j - 1]; met[j] = met[j - 1]; j--; }
    idx[j] = i; met[j] = m;
  }
  // trylock: a crash report must not wait on a thread that died inside xnAuditPsoFailedSlow (err left "" then).
  const int locked = table == XN_AUDIT_T_PSO && pthread_mutex_trylock(&g_pso_mu) == 0;
  for (uint32_t r = 0; r < k; r++) {
    const AudSlot *e = &s[idx[r]];
    XnAuditRow *o = &out[r];
    memset(o, 0, sizeof *o);
    o->key = atomic_load_explicit(&e->key, RLX);
    o->count = atomic_load_explicit(&e->count, RLX);
    for (int q = 0; q < 3; q++) o->gh[q] = atomic_load_explicit(&e->gh[q], RLX);
    for (int q = 0; q < 4; q++) o->v[q] = atomic_load_explicit(&e->v[q], RLX);
    o->lo = atomic_load_explicit(&e->lo, RLX);
    o->hi = atomic_load_explicit(&e->hi, RLX);
    o->stage = atomic_load_explicit(&e->stage, RLX);
    o->reason = atomic_load_explicit(&e->reason, RLX);
    o->fmt = atomic_load_explicit(&e->fmt, RLX);
    o->w = atomic_load_explicit(&e->w, RLX);
    o->h = atomic_load_explicit(&e->h, RLX);
    o->levels = atomic_load_explicit(&e->levels, RLX);
    o->slices = atomic_load_explicit(&e->slices, RLX);
    if (table == XN_AUDIT_T_PSO) {
      o->hr = o->fmt; o->fmt = 0;
      if (locked) {
        memcpy(o->err, g_pso_err[idx[r]], sizeof o->err);
        o->err[sizeof o->err - 1] = 0;
      }
    }
  }
  if (locked) pthread_mutex_unlock(&g_pso_mu);
  return k;
}

#define AUD_APPEND(...) do { if (len < max) { int r_ = snprintf(out + len, max - len, __VA_ARGS__); if (r_ > 0) len += (size_t)r_; } } while (0)
int xnAuditVerdict(const XnAuditTotals *t, char *out, size_t max) {
  if (!out || !max) return 0;
  size_t len = 0;
  out[0] = 0;
  const int clean = !t->pso_drops && !t->rb_slow_n && !t->strict_ge100;
  if (clean) AUD_APPEND("CLEAN");
  else {
    AUD_APPEND("RED:");
    if (t->pso_drops) AUD_APPEND(" pso_drops=%llu", (unsigned long long)t->pso_drops);
    if (t->rb_slow_n) AUD_APPEND(" rb_slow=%llu", (unsigned long long)t->rb_slow_n);
    if (t->strict_ge100) AUD_APPEND(" pso_strict_ge100=%llu", (unsigned long long)t->strict_ge100);
  }
  // Non-gating flags that are still non-zero (what to look at next).
  char w[256];
  size_t wl = 0;
#define WARN(name, v) do { if ((v) && wl < sizeof w) { int r_ = snprintf(w + wl, sizeof w - wl, " %s=%llu", name, (unsigned long long)(v)); if (r_ > 0) wl += (size_t)r_; } } while (0)
  WARN("pso_failed", t->pso_fails);
  WARN("msc_ps_fallbacks", t->msc_ps);
  WARN("msc_cs_fallbacks", t->msc_cs);
  WARN("pack_fallbacks", t->pack);
  WARN("pso_strict_ge25", t->strict_ge25);
  WARN("ring_evictions", t->ring_evicted);
#undef WARN
  if (wl) AUD_APPEND(" | nonzero:%s", w);
  return clean;
}
static void fmt_dim(char *b, size_t m, uint32_t w, uint32_t h) {
  if (w || h) snprintf(b, m, "%ux%u", w, h);
  else snprintf(b, m, "?");
}
size_t xnAuditFormat(const char *why, char *out, size_t max) {
  if (!out || !max) return 0;
  size_t len = 0;
  out[0] = 0;
  why = why ? why : "exit";
  XnAuditTotals t;
  xnAuditTotals(&t);
  XnAuditRow rows[XN_AUDIT_TOP];
  const double MiB = 1048576.0;
  AUD_APPEND("[AUDIT_SUMMARY] %s: begin 3d_frame=%llu\n", why, (unsigned long long)xnProf3dFrame());

  uint32_t n = xnAuditTop(XN_AUDIT_T_PSO, rows, XN_AUDIT_TOP);
  AUD_APPEND("[AUDIT] pso_drops: total=%llu failed=%llu unique=%llu overflow=%llu\n", (unsigned long long)t.pso_drops,
             (unsigned long long)t.pso_fails, (unsigned long long)t.pso_unique, (unsigned long long)t.pso_overflow);
  for (uint32_t r = 0; r < n; r++)
    AUD_APPEND("[AUDIT]   pso#%02u stage=%s rect=%u drops=%llu fails=%llu vs_ms=%016llx ps=%016llx cs=%016llx hr=%08x "
               "err=\"%s\"\n",
               r, xnAuditStageName(rows[r].stage), rows[r].reason, (unsigned long long)rows[r].v[0],
               (unsigned long long)rows[r].v[1], (unsigned long long)rows[r].gh[0], (unsigned long long)rows[r].gh[1],
               (unsigned long long)rows[r].gh[2], rows[r].hr, rows[r].err[0] ? rows[r].err : "-");

  n = xnAuditTop(XN_AUDIT_T_MSC, rows, XN_AUDIT_TOP);
  AUD_APPEND("[AUDIT] msc_fallbacks: ps=%llu cs=%llu other=%llu unique=%llu overflow=%llu\n",
             (unsigned long long)t.msc_ps, (unsigned long long)t.msc_cs, (unsigned long long)t.msc_other,
             (unsigned long long)t.msc_keys, (unsigned long long)t.msc_overflow);
  for (uint32_t r = 0; r < n; r++) {
    const uint64_t g = rows[r].stage == XN_AUDIT_ST_CS ? rows[r].gh[2]
                     : rows[r].stage == XN_AUDIT_ST_PS ? rows[r].gh[1] : rows[r].gh[0];
    AUD_APPEND("[AUDIT]   msc#%02u stage=%s guest=%016llx key32=%08llx reason=%u n=%llu\n", r,
               xnAuditStageName(rows[r].stage), (unsigned long long)g, (unsigned long long)rows[r].key, rows[r].reason,
               (unsigned long long)rows[r].count);
  }

  n = xnAuditTop(XN_AUDIT_T_PACK, rows, XN_AUDIT_TOP);
  AUD_APPEND("[AUDIT] pack_fallbacks: total=%llu unique=%llu overflow=%llu\n", (unsigned long long)t.pack,
             (unsigned long long)t.pack_keys, (unsigned long long)t.pack_overflow);
  for (uint32_t r = 0; r < n; r++)
    AUD_APPEND("[AUDIT]   pack#%02u stage=%s guest=%016llx why=%s n=%llu\n", r, xnAuditStageName(rows[r].stage),
               (unsigned long long)rows[r].key, xnAuditPackWhyName(rows[r].reason), (unsigned long long)rows[r].count);

  n = xnAuditTop(XN_AUDIT_T_RB, rows, XN_AUDIT_TOP);
  AUD_APPEND("[AUDIT] rb_slow: n=%llu sum_ms=%.1f max_ms=%.2f vas=%llu overflow=%llu\n",
             (unsigned long long)t.rb_slow_n, (double)t.rb_slow_ns / 1e6, (double)t.rb_slow_max_ns / 1e6,
             (unsigned long long)t.rb_keys, (unsigned long long)t.rb_overflow);
  for (uint32_t r = 0; r < n; r++) {
    char dim[32];
    fmt_dim(dim, sizeof dim, rows[r].w, rows[r].h);
    AUD_APPEND("[AUDIT]   rb#%02u va=0x%llx n=%llu sync/shared=%llu/%llu sum_ms=%.1f max_ms=%.2f fmt=%u dim=%s\n", r,
               (unsigned long long)rows[r].key, (unsigned long long)rows[r].count, (unsigned long long)rows[r].v[2],
               (unsigned long long)rows[r].v[3], (double)rows[r].v[0] / 1e6, (double)rows[r].v[1] / 1e6, rows[r].fmt,
               dim);
  }

  n = xnAuditTop(XN_AUDIT_T_CONV, rows, XN_AUDIT_TOP);
  const uint64_t ctot = t.conv_bytes[0] + t.conv_bytes[1] + t.conv_bytes[2] + t.conv_bytes[3];
  AUD_APPEND("[AUDIT] conv_top: total_mib=%.1f sync=%.1f ds_fence=%.1f map=%.1f revive=%.1f jobs=%llu textures=%llu "
             "overflow=%llu\n",
             (double)ctot / MiB, (double)t.conv_bytes[0] / MiB, (double)t.conv_bytes[1] / MiB,
             (double)t.conv_bytes[2] / MiB, (double)t.conv_bytes[3] / MiB, (unsigned long long)t.conv_jobs,
             (unsigned long long)t.conv_keys, (unsigned long long)t.conv_overflow);
  for (uint32_t r = 0; r < n; r++) {
    const XnAuditRow *c = &rows[r];
    const uint64_t b = c->v[0] + c->v[1] + c->v[2] + c->v[3];
    char dim[32];
    fmt_dim(dim, sizeof dim, c->w, c->h);
    AUD_APPEND("[AUDIT]   conv#%02u tex=%llu va=0x%llx span=%llu fmt=%u dim=%s mips=%u slices=%u mib=%.1f (%.1f%%) "
               "sync_mib=%.1f ds_mib=%.1f map_mib=%.1f revive_mib=%.1f jobs=%llu\n",
               r, (unsigned long long)c->key, (unsigned long long)c->lo,
               (unsigned long long)(c->hi > c->lo ? c->hi - c->lo : 0), c->fmt, dim, c->levels, c->slices,
               (double)b / MiB, ctot ? 100.0 * (double)b / (double)ctot : 0.0, (double)c->v[0] / MiB,
               (double)c->v[1] / MiB, (double)c->v[2] / MiB, (double)c->v[3] / MiB, (unsigned long long)c->count);
  }

  AUD_APPEND("[AUDIT] pso_strict_waits: n=%llu ge25=%llu ge100=%llu max_ms=%.1f\n", (unsigned long long)t.strict_n,
             (unsigned long long)t.strict_ge25, (unsigned long long)t.strict_ge100, (double)t.strict_max_ns / 1e6);

  char flt[768];
  (void)xnFltHistTopBrief(5, flt, sizeof flt);
  AUD_APPEND("[AUDIT] flt_top: %s\n", flt[0] ? flt : "-");

  AUD_APPEND("[AUDIT] ring_churn: allocs=%llu reused=%llu evictions=%llu peak_inflight_mib=%.1f\n",
             (unsigned long long)t.ring_allocs, (unsigned long long)t.ring_reused,
             (unsigned long long)t.ring_evicted, (double)t.ring_peak_flight / MiB);

  char v[512];
  (void)xnAuditVerdict(&t, v, sizeof v);
  AUD_APPEND("[AUDIT] verdict: %s\n", v);
  AUD_APPEND("[AUDIT_SUMMARY] %s: end\n", why);
  return len < max ? len : max - 1;
}
void xnAuditReport(const char *why) {
  static _Atomic int done;
  if (!g_xn_audit_on || atomic_exchange(&done, 1)) return;
  static char buf[32768];
  (void)xnAuditFormat(why, buf, sizeof buf);
  fputs(buf, stderr);
  // Every shader and reason, not only the first few: a job that costs much can be a rare one.
  for (uint32_t i = 0; i < XN_AUDIT_MSC_CAP; i++) {
    const AudSlot *e = &g_msc[i];
    if (!atomic_load_explicit(&e->ready, memory_order_acquire)) continue;
    fprintf(stderr, "[AUDIT_MSC] stage=%s ms=%016llx ps=%016llx cs=%016llx key32=%08llx reason=%u n=%llu\n",
            xnAuditStageName(atomic_load_explicit(&e->stage, RLX)), (unsigned long long)atomic_load_explicit(&e->gh[0], RLX),
            (unsigned long long)atomic_load_explicit(&e->gh[1], RLX), (unsigned long long)atomic_load_explicit(&e->gh[2], RLX),
            (unsigned long long)atomic_load_explicit(&e->key, RLX), atomic_load_explicit(&e->reason, RLX),
            (unsigned long long)atomic_load_explicit(&e->count, RLX));
  }
}

void xnAuditTestReset(int on) {
  memset(g_msc, 0, sizeof g_msc); memset(g_pack, 0, sizeof g_pack); memset(g_conv, 0, sizeof g_conv);
  memset(g_rb, 0, sizeof g_rb); memset(g_pso, 0, sizeof g_pso); memset(g_pso_err, 0, sizeof g_pso_err);
  AudTab *tabs[5] = {&t_msc, &t_pack, &t_conv, &t_rb, &t_pso};
  for (int i = 0; i < 5; i++) { atomic_store(&tabs[i]->keys, 0); atomic_store(&tabs[i]->overflow, 0); }
  for (int i = 0; i <= XN_AUDIT_ST_N; i++) atomic_store(&g_msc_by_stage[i], 0);
  _Atomic uint64_t *sc[] = {&g_pack_n, &g_pso_drops, &g_pso_fails, &g_conv_jobs, &g_rb_n, &g_rb_ns, &g_rb_max, &g_sw_n,
                            &g_sw_ge25, &g_sw_ge100, &g_sw_max, &g_ring_alloc, &g_ring_reuse, &g_ring_evict,
                            &g_ring_peak, &g_conv_bytes[0], &g_conv_bytes[1], &g_conv_bytes[2], &g_conv_bytes[3]};
  for (size_t i = 0; i < sizeof sc / sizeof sc[0]; i++) atomic_store(sc[i], 0);
  g_xn_audit_on = on != 0;
}
