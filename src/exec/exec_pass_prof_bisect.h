// Format the counters logged every 300 frames.
#ifndef XNATIVE_EXEC_PASS_PROF_BISECT_H
#define XNATIVE_EXEC_PASS_PROF_BISECT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  XN_HB_EVERY = 300u,
};

// Cumulative value and delta, as key=value.

static inline uint64_t xn_hb_sub_sat(uint64_t cur, uint64_t prev) {
  return (cur >= prev) ? (cur - prev) : 0ull;
}

static inline double xn_hb_pct(uint64_t num, uint64_t den) {
  return (den > 0ull) ? (100.0 * (double)num / (double)den) : 0.0;
}

typedef struct {
  uint64_t total;
  uint64_t downgraded;
  uint64_t kept_explicit;
  uint64_t xa;
  uint64_t rs;
  uint64_t as;
  uint64_t ad;
  uint64_t sl;
} XnHbBarVis;

typedef struct {
  uint64_t opps;
  uint64_t deferred;
  uint64_t saved;
  uint64_t raw;
  uint64_t cull;
  uint64_t inex_glob;
  uint64_t stage;
} XnHbBarDefer;

typedef struct {
  uint64_t shown;
  uint64_t suppressed;
  uint64_t skip_enc;
  uint64_t events;
} XnHbFgGate;

typedef struct {
  XnHbBarVis bar_vis;
  XnHbBarDefer bar_defer;
  XnHbFgGate fg_gate;
} XnHbPrev;

static inline int xn_hb_bar_vis_step_fmt(const XnHbBarVis *cur, XnHbBarVis *prev,
                                         uint64_t frame, uint32_t mode, char *buf, size_t max) {
  if (!cur || !prev || !buf || !max) return 0;
  const uint64_t d_tot = xn_hb_sub_sat(cur->total, prev->total);
  const uint64_t d_dg  = xn_hb_sub_sat(cur->downgraded, prev->downgraded);
  const uint64_t d_ke  = xn_hb_sub_sat(cur->kept_explicit, prev->kept_explicit);
  const uint64_t d_xa  = xn_hb_sub_sat(cur->xa, prev->xa);
  const uint64_t d_rs  = xn_hb_sub_sat(cur->rs, prev->rs);
  const uint64_t d_as  = xn_hb_sub_sat(cur->as, prev->as);
  const uint64_t d_ad  = xn_hb_sub_sat(cur->ad, prev->ad);
  const uint64_t d_sl  = xn_hb_sub_sat(cur->sl, prev->sl);
  *prev = *cur;
  return snprintf(buf, max,
                  "[BAR_VIS hb] f=%llu mode=%u total=%llu downgraded=%llu pct=%.1f%% kept_explicit=%llu "
                  "xa=%llu rs=%llu as=%llu ad=%llu sl=%llu "
                  "d_total=%llu d_downgraded=%llu d_pct=%.1f%% d_kept_explicit=%llu "
                  "d_xa=%llu d_rs=%llu d_as=%llu d_ad=%llu d_sl=%llu",
                  (unsigned long long)frame, mode,
                  (unsigned long long)cur->total, (unsigned long long)cur->downgraded,
                  xn_hb_pct(cur->downgraded, cur->total), (unsigned long long)cur->kept_explicit,
                  (unsigned long long)cur->xa, (unsigned long long)cur->rs,
                  (unsigned long long)cur->as, (unsigned long long)cur->ad, (unsigned long long)cur->sl,
                  (unsigned long long)d_tot, (unsigned long long)d_dg,
                  xn_hb_pct(d_dg, d_tot), (unsigned long long)d_ke,
                  (unsigned long long)d_xa, (unsigned long long)d_rs,
                  (unsigned long long)d_as, (unsigned long long)d_ad, (unsigned long long)d_sl);
}

static inline int xn_hb_bar_defer_step_fmt(const XnHbBarDefer *cur, XnHbBarDefer *prev,
                                           uint64_t frame, int mode, char *buf, size_t max) {
  if (!cur || !prev || !buf || !max) return 0;
  const uint64_t d_opps  = xn_hb_sub_sat(cur->opps, prev->opps);
  const uint64_t d_def   = xn_hb_sub_sat(cur->deferred, prev->deferred);
  const uint64_t d_saved = xn_hb_sub_sat(cur->saved, prev->saved);
  const uint64_t d_raw   = xn_hb_sub_sat(cur->raw, prev->raw);
  const uint64_t d_cull  = xn_hb_sub_sat(cur->cull, prev->cull);
  const uint64_t d_inex  = xn_hb_sub_sat(cur->inex_glob, prev->inex_glob);
  const uint64_t d_stage = xn_hb_sub_sat(cur->stage, prev->stage);
  *prev = *cur;
  return snprintf(buf, max,
                  "[BAR_DEFER hb] f=%llu mode=%d opps=%llu deferred=%llu saved=%llu pct=%.1f%% "
                  "raw=%llu cull=%llu inex_glob=%llu stage=%llu "
                  "d_opps=%llu d_deferred=%llu d_saved=%llu d_pct=%.1f%% "
                  "d_raw=%llu d_cull=%llu d_inex_glob=%llu d_stage=%llu",
                  (unsigned long long)frame, mode,
                  (unsigned long long)cur->opps, (unsigned long long)cur->deferred,
                  (unsigned long long)cur->saved, xn_hb_pct(cur->saved, cur->opps),
                  (unsigned long long)cur->raw, (unsigned long long)cur->cull,
                  (unsigned long long)cur->inex_glob, (unsigned long long)cur->stage,
                  (unsigned long long)d_opps, (unsigned long long)d_def,
                  (unsigned long long)d_saved, xn_hb_pct(d_saved, d_opps),
                  (unsigned long long)d_raw, (unsigned long long)d_cull,
                  (unsigned long long)d_inex, (unsigned long long)d_stage);
}

static inline int xn_hb_fg_gate_step_fmt(const XnHbFgGate *cur, XnHbFgGate *prev,
                                         uint64_t frame, char *buf, size_t max) {
  if (!cur || !prev || !buf || !max) return 0;
  const uint64_t d_shown = xn_hb_sub_sat(cur->shown, prev->shown);
  const uint64_t d_supp  = xn_hb_sub_sat(cur->suppressed, prev->suppressed);
  const uint64_t d_skip  = xn_hb_sub_sat(cur->skip_enc, prev->skip_enc);
  const uint64_t d_ev    = xn_hb_sub_sat(cur->events, prev->events);
  *prev = *cur;
  return snprintf(buf, max,
                  "[FG_MOTION_GATE hb] f=%llu shown=%llu suppressed=%llu skip_enc=%llu events=%llu "
                  "d_shown=%llu d_suppressed=%llu d_skip_enc=%llu d_events=%llu",
                  (unsigned long long)frame,
                  (unsigned long long)cur->shown, (unsigned long long)cur->suppressed,
                  (unsigned long long)cur->skip_enc, (unsigned long long)cur->events,
                  (unsigned long long)d_shown, (unsigned long long)d_supp,
                  (unsigned long long)d_skip, (unsigned long long)d_ev);
}

#ifdef __cplusplus
}
#endif

#endif // XNATIVE_EXEC_PASS_PROF_BISECT_H
