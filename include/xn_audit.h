// A report of fallbacks and anomalies at the end of a run (--audit / XNATIVE_AUDIT=1).
// It also turns on XNATIVE_FLT_HIST and XNATIVE_RB_DIAG. The hooks below fill fixed open-addressed tables (never a malloc; a few relaxed atomics and
// at most XN_AUDIT_PROBE probes per event), and xnAuditReport prints one [AUDIT_SUMMARY] block with the top entries and a CLEAN / RED verdict once at
// exit. Off, every hook is one branch on g_xn_audit_on, read once at load or set by xnAuditEnable before any device exists.
#ifndef XNATIVE_XN_AUDIT_H
#define XNATIVE_XN_AUDIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gpu_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

extern bool g_xn_audit_on;
// --audit: audit + XNATIVE_FLT_HIST + XNATIVE_RB_DIAG on (and XNATIVE_AUDIT=1 exported for children). Call from main
// before devices exist.
void xnAuditEnable(void);

// Table capacities (powers of two) and how many entries are shown.
enum {
  XN_AUDIT_MSC_CAP = 512, XN_AUDIT_PACK_CAP = 256, XN_AUDIT_CONV_CAP = 1024, XN_AUDIT_RB_CAP = 256,
  XN_AUDIT_PSO_CAP = 32, XN_AUDIT_PROBE = 64, XN_AUDIT_TOP = 12, XN_AUDIT_ERR_LEN = 120,
};
// Stages (msc / pack / pso).
enum { XN_AUDIT_ST_CS = 0, XN_AUDIT_ST_VS, XN_AUDIT_ST_MS, XN_AUDIT_ST_PS, XN_AUDIT_ST_GFX, XN_AUDIT_ST_N };
const char *xnAuditStageName(uint32_t stage);
// Shader-pack fallback whys.
enum {
  XN_AUDIT_PACK_STAGE = 1,      // Why a shader-pack row was not used.
  XN_AUDIT_PACK_LAYOUT = 2,     // DxilAbi digest / resource count / global heap mismatch
  XN_AUDIT_PACK_STOCK = 3,      // stock translation digest changed (stale pack row)
  XN_AUDIT_PACK_GROUP = 4,      // threadgroup size mismatch
  XN_AUDIT_PACK_REJECTED = 5,   // row rejected at load (parse / duplicate)
  XN_AUDIT_PACK_PIPE_TG = 6,    // packed pipeline built but threadgroup / SIMD width mismatch
  XN_AUDIT_PACK_PIPE_FAIL = 7,  // packed pipeline failed to build
  XN_AUDIT_PACK_INVALID = 8,    // pack.json missing / invalid
  XN_AUDIT_PACK_N
};
const char *xnAuditPackWhyName(uint32_t why);

// Hooks. Callers gate them with the xnAudit*() inlines below or their own g_xn_audit_on branch.
void xnAuditMscFallbackSlow(uint32_t key32, uint32_t stage, uint32_t reason);
void xnAuditPackFallbackSlow(uint64_t guest_hash, uint32_t stage, uint32_t why);
// gh: VS/MS, PS, CS guest hashes (NULL: unknown). err: the refusal text (copied, truncated); hr: the HRESULT.
void xnAuditPsoFailedSlow(const uint64_t gh[3], uint32_t stage, uint32_t rect, uint32_t hr, const char *err);
void xnAuditPsoDropSlow(const uint64_t gh[3], uint32_t stage, uint32_t rect);
// src: TexConvSrc (0 sync, 1 ds_fence, 2 map, 3 revive). Consecutive jobs of one texture are folded.
void xnAuditConvJobsSlow(uint32_t src, const GpuConvertJob *jobs, uint32_t n);
void xnAuditRbSlowSlow(uint64_t va, uint64_t ns, uint32_t fmt, uint32_t w, uint32_t h, uint32_t kind);
void xnAuditStrictWaitSlow(uint64_t ns);
// Ring chunk pool totals so far + the current in-flight bytes (peak kept here).
void xnAuditRingSlow(uint64_t allocs, uint64_t reused, uint64_t evicted, uint64_t flight_bytes);

static inline void xnAuditMscFallback(uint32_t key32, uint32_t stage, uint32_t reason) {
  if (__builtin_expect(g_xn_audit_on, 0)) xnAuditMscFallbackSlow(key32, stage, reason);
}
static inline void xnAuditPackFallback(uint64_t guest_hash, uint32_t stage, uint32_t why) {
  if (__builtin_expect(g_xn_audit_on, 0)) xnAuditPackFallbackSlow(guest_hash, stage, why);
}
static inline void xnAuditPsoFailed(const uint64_t gh[3], uint32_t stage, uint32_t rect, uint32_t hr, const char *err) {
  if (__builtin_expect(g_xn_audit_on, 0)) xnAuditPsoFailedSlow(gh, stage, rect, hr, err);
}
static inline void xnAuditConvJobs(uint32_t src, const GpuConvertJob *jobs, uint32_t n) {
  if (__builtin_expect(g_xn_audit_on, 0)) xnAuditConvJobsSlow(src, jobs, n);
}
static inline void xnAuditRbSlow(uint64_t va, uint64_t ns, uint32_t fmt, uint32_t w, uint32_t h, uint32_t kind) {
  if (__builtin_expect(g_xn_audit_on, 0)) xnAuditRbSlowSlow(va, ns, fmt, w, h, kind);
}
static inline void xnAuditStrictWait(uint64_t ns) {
  if (__builtin_expect(g_xn_audit_on, 0)) xnAuditStrictWaitSlow(ns);
}
static inline void xnAuditRing(uint64_t allocs, uint64_t reused, uint64_t evicted, uint64_t flight_bytes) {
  if (__builtin_expect(g_xn_audit_on, 0)) xnAuditRingSlow(allocs, reused, evicted, flight_bytes);
}

// Installed by the backend; called once per new table key, never under the caller's hot path. key32 -> guest hashes {VS/MS, PS, CS}; returns 0 when
// unknown. Must not block on a lock the hook's caller holds.
typedef int (*XnAuditKeyFn)(uint32_t key32, uint64_t gh[3]);
void xnAuditSetKeyResolver(XnAuditKeyFn fn);
// texture handle -> format / size (returns 0 when unknown). Lock-free (execCaptureTex).
typedef int (*XnAuditTexFn)(uint32_t tex, uint32_t *fmt, uint32_t *w, uint32_t *h, uint32_t *levels,
                            uint32_t *slices);
void xnAuditSetTexResolver(XnAuditTexFn fn);

// Snapshot totals (tests and the verdict).
typedef struct XnAuditTotals {
  uint64_t msc_ps, msc_cs, msc_other, msc_keys, msc_overflow;
  uint64_t pack, pack_keys, pack_overflow;
  uint64_t pso_drops, pso_fails, pso_unique, pso_overflow;
  uint64_t conv_bytes[4], conv_jobs, conv_keys, conv_overflow;
  uint64_t rb_slow_n, rb_slow_ns, rb_slow_max_ns, rb_keys, rb_overflow;
  uint64_t strict_n, strict_ge25, strict_ge100, strict_max_ns;
  uint64_t ring_allocs, ring_reused, ring_evicted, ring_peak_flight;
} XnAuditTotals;
void xnAuditTotals(XnAuditTotals *out);
// Top-n rows (sorted, descending; ties: lower slot first) for tests: returns how many. key = hash / tex / va.
typedef struct XnAuditRow {
  uint64_t key, gh[3], count, v[4], lo, hi;
  uint32_t stage, reason, fmt, w, h, levels, slices, hr;
  char err[XN_AUDIT_ERR_LEN];
} XnAuditRow;
enum { XN_AUDIT_T_MSC = 0, XN_AUDIT_T_PACK, XN_AUDIT_T_PSO, XN_AUDIT_T_CONV, XN_AUDIT_T_RB };
uint32_t xnAuditTop(uint32_t table, XnAuditRow *out, uint32_t n);
// Verdict: 1 CLEAN (no pso drop, no slow readback, no strict wait >= 100 ms), else 0 and the red categories.
int xnAuditVerdict(const XnAuditTotals *t, char *out, size_t max);
// The whole [AUDIT_SUMMARY] block into out; returns its length.
size_t xnAuditFormat(const char *why, char *out, size_t max);
void xnAuditReport(const char *why);   // once, stderr; no-op when off
void xnAuditTestReset(int on);         // tests only: clear every table, set g_xn_audit_on

#ifdef __cplusplus
}
#endif
#endif
