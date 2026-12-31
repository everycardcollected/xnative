// xn_plan_digest.h: 64-bit digest of the encoded plan. Pure C11, no allocation, no locks. Hashes the pass boundaries, barriers
// (scope/stages/visibility), attachment load/store actions, clear values, pipeline keys and op shapes. Timestamps, observer capability
// flags and host addresses are left out, so the digest is the same with and without observers, while any change to pass splits, barriers,
// visibility options or load/store actions shows.
#ifndef XNATIVE_XN_PLAN_DIGEST_H
#define XNATIVE_XN_PLAN_DIGEST_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  XN_PLAN_DIGEST_VERSION = 1u,
};

enum {
  XN_PD_BARRIER_QUEUE       = 1u, // barrierAfterQueueStages:beforeStages:visibilityOptions:
  XN_PD_BARRIER_ENCODER     = 2u, // barrierAfterEncoderStages:beforeEncoderStages:visibilityOptions:
  XN_PD_BARRIER_PROD_QUEUE  = 3u, // barrierAfterStages:beforeQueueStages:visibilityOptions:
};

enum {
  XN_PD_TAG_TICKET_BEGIN  = 0x584E504400010001ull,
  XN_PD_TAG_BARRIER       = 0x584E504400020002ull,
  XN_PD_TAG_WORK_OPEN     = 0x584E504400030003ull,
  XN_PD_TAG_WORK_CLOSE    = 0x584E504400040004ull,
  XN_PD_TAG_RENDER_BEGIN  = 0x584E504400050005ull,
  XN_PD_TAG_RENDER_ATTACH = 0x584E504400060006ull,
  XN_PD_TAG_RENDER_END    = 0x584E504400070007ull,
  XN_PD_TAG_CLEAR_PASS    = 0x584E504400080008ull,
  XN_PD_TAG_CLEAR_ATTACH  = 0x584E504400090009ull,
  XN_PD_TAG_BLIT_RENDER   = 0x584E5044000A000Aull,
  XN_PD_TAG_MFX           = 0x584E5044000B000Bull,
  XN_PD_TAG_DRAW          = 0x584E5044000C000Cull,
  XN_PD_TAG_DISPATCH      = 0x584E5044000D000Dull,
  XN_PD_TAG_COPY          = 0x584E5044000E000Eull,
  XN_PD_TAG_JOBS          = 0x584E5044000F000Full,
  XN_PD_TAG_RT            = 0x584E504400100010ull,
  XN_PD_TAG_LABEL         = 0x584E504400110011ull,
  XN_PD_TAG_PRESENT       = 0x584E504400120012ull,
  XN_PD_TAG_TICKET_END    = 0x584E504400130013ull,
  XN_PD_TAG_COMBINE       = 0x584E504400140014ull,
  XN_PD_TAG_KERNEL        = 0x584E504400150015ull,
  XN_PD_TAG_FENCE         = 0x584E504400160016ull,
};

typedef struct {
  uint64_t h;
  uint64_t events;
} XnPlanDigest;

static inline uint64_t xn_pd_mix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

static inline void xn_pd_feed64(XnPlanDigest *d, uint64_t v) {
  d->h = xn_pd_mix64(d->h ^ xn_pd_mix64(v));
}

static inline void xn_pd_feed2x32(XnPlanDigest *d, uint32_t a, uint32_t b) {
  xn_pd_feed64(d, ((uint64_t)a << 32) | (uint64_t)b);
}

// Initialize the digest for a ticket. `plan_flags` must contain only flags that affect the plan (e.g., max_barriers, serial_only), never
// observer/timestamp/timing-mode flags.
static inline void xnPlanDigestInit(XnPlanDigest *d, uint32_t hw_queue, uint32_t plan_flags) {
  d->h = 0xD10B7E459C3A2107ull ^ ((uint64_t)XN_PLAN_DIGEST_VERSION << 32);
  d->events = 0ull;
  xn_pd_feed64(d, XN_PD_TAG_TICKET_BEGIN);
  xn_pd_feed2x32(d, hw_queue, plan_flags);
}

static inline void xnPlanDigestBarrier(XnPlanDigest *d, uint32_t scope,
                                       uint64_t after_stages, uint64_t before_stages,
                                       uint64_t visibility) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_BARRIER ^ (uint64_t)scope);
  xn_pd_feed64(d, after_stages);
  xn_pd_feed64(d, before_stages);
  xn_pd_feed64(d, visibility);
}

static inline void xnPlanDigestWorkOpen(XnPlanDigest *d) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_WORK_OPEN);
}

static inline void xnPlanDigestWorkClose(XnPlanDigest *d) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_WORK_CLOSE);
}

static inline void xnPlanDigestRenderBegin(XnPlanDigest *d, uint32_t w, uint32_t h,
                                           uint32_t layers, uint32_t default_samples,
                                           uint32_t queried) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_RENDER_BEGIN);
  xn_pd_feed2x32(d, w, h);
  xn_pd_feed2x32(d, layers, (default_samples << 1) | (queried ? 1u : 0u));
}

static inline void xnPlanDigestRenderAttach(XnPlanDigest *d, uint32_t slot, uint32_t fmt,
                                            uint32_t level, uint32_t slice,
                                            uint32_t load_action, uint32_t store_action,
                                            uint64_t c0, uint64_t c1, uint64_t c2, uint64_t c3) {
  xn_pd_feed64(d, XN_PD_TAG_RENDER_ATTACH);
  xn_pd_feed2x32(d, slot, fmt);
  xn_pd_feed2x32(d, level, slice);
  xn_pd_feed2x32(d, load_action, store_action);
  xn_pd_feed64(d, c0);
  xn_pd_feed64(d, c1);
  xn_pd_feed64(d, c2);
  xn_pd_feed64(d, c3);
}

static inline void xnPlanDigestRenderEnd(XnPlanDigest *d) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_RENDER_END);
}

static inline void xnPlanDigestClearPass(XnPlanDigest *d, uint32_t w, uint32_t h,
                                         uint32_t n_color, uint32_t ds_fmt) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_CLEAR_PASS);
  xn_pd_feed2x32(d, w, h);
  xn_pd_feed2x32(d, n_color, ds_fmt);
}

static inline void xnPlanDigestClearAttach(XnPlanDigest *d, uint32_t slot, uint32_t fmt,
                                           uint32_t level, uint32_t slice,
                                           uint32_t load_action, uint32_t store_action,
                                           uint64_t c0, uint64_t c1, uint64_t c2, uint64_t c3) {
  xn_pd_feed64(d, XN_PD_TAG_CLEAR_ATTACH);
  xn_pd_feed2x32(d, slot, fmt);
  xn_pd_feed2x32(d, level, slice);
  xn_pd_feed2x32(d, load_action, store_action);
  xn_pd_feed64(d, c0);
  xn_pd_feed64(d, c1);
  xn_pd_feed64(d, c2);
  xn_pd_feed64(d, c3);
}

static inline void xnPlanDigestBlitRender(XnPlanDigest *d, uint32_t sw, uint32_t sh,
                                          uint32_t dw, uint32_t dh, uint32_t fmt,
                                          uint32_t load_action, uint32_t store_action) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_BLIT_RENDER);
  xn_pd_feed2x32(d, sw, sh);
  xn_pd_feed2x32(d, dw, dh);
  xn_pd_feed2x32(d, fmt, (load_action << 16) | (store_action & 0xFFFFu));
}

static inline void xnPlanDigestMfx(XnPlanDigest *d, uint32_t kind, uint32_t sw, uint32_t sh,
                                   uint32_t dw, uint32_t dh, uint32_t flags) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_MFX ^ (uint64_t)kind);
  xn_pd_feed2x32(d, sw, sh);
  xn_pd_feed2x32(d, dw, dh);
  xn_pd_feed2x32(d, flags, 0u);
}

static inline void xnPlanDigestDraw(XnPlanDigest *d, uint32_t flags, uint32_t topo,
                                    uint32_t pipe_key32, uint32_t c0, uint32_t c1, uint32_t c2,
                                    uint32_t instances, uint32_t base_vertex, uint32_t base_instance,
                                    uint32_t first) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_DRAW);
  xn_pd_feed2x32(d, flags, topo);
  xn_pd_feed2x32(d, pipe_key32, c0);
  xn_pd_feed2x32(d, c1, c2);
  xn_pd_feed2x32(d, instances, base_vertex);
  xn_pd_feed2x32(d, base_instance, first);
}

static inline void xnPlanDigestKernel(XnPlanDigest *d, uint32_t kid,
                                      uint32_t gx, uint32_t gy, uint32_t gz) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_KERNEL ^ (uint64_t)kid);
  xn_pd_feed2x32(d, gx, gy);
  xn_pd_feed2x32(d, gz, 0u);
}

static inline void xnPlanDigestFence(XnPlanDigest *d, uint32_t op_kind, uint64_t stages) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_FENCE ^ (uint64_t)op_kind);
  xn_pd_feed64(d, stages);
}

static inline void xnPlanDigestDispatch(XnPlanDigest *d, uint32_t indirect, uint32_t pipe_key32,
                                        uint32_t gx, uint32_t gy, uint32_t gz) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_DISPATCH);
  xn_pd_feed2x32(d, indirect, pipe_key32);
  xn_pd_feed2x32(d, gx, gy);
  xn_pd_feed2x32(d, gz, 0u);
}

static inline void xnPlanDigestCopy(XnPlanDigest *d, uint32_t kind,
                                    uint32_t sx, uint32_t sy, uint32_t sz, uint64_t bytes) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_COPY ^ (uint64_t)kind);
  xn_pd_feed2x32(d, sx, sy);
  xn_pd_feed2x32(d, sz, 0u);
  xn_pd_feed64(d, bytes);
}

static inline void xnPlanDigestJobs(XnPlanDigest *d, uint32_t njobs, uint32_t kinds_mix) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_JOBS);
  xn_pd_feed2x32(d, njobs, kinds_mix);
}

static inline void xnPlanDigestRt(XnPlanDigest *d, uint32_t kind, uint32_t count) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_RT);
  xn_pd_feed2x32(d, kind, count);
}

static inline void xnPlanDigestLabel(XnPlanDigest *d, uint32_t clock, uint32_t bytes, uint64_t value) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_LABEL);
  xn_pd_feed2x32(d, clock, bytes);
  xn_pd_feed64(d, value);
}

static inline void xnPlanDigestPresent(XnPlanDigest *d, uint32_t kind, uint32_t w, uint32_t h) {
  d->events++;
  xn_pd_feed64(d, XN_PD_TAG_PRESENT ^ (uint64_t)kind);
  xn_pd_feed2x32(d, w, h);
}

static inline uint64_t xnPlanDigestFinish(XnPlanDigest *d, uint32_t nops, uint32_t npasses) {
  xn_pd_feed64(d, XN_PD_TAG_TICKET_END);
  xn_pd_feed2x32(d, nops, npasses);
  xn_pd_feed64(d, d->events);
  return d->h;
}

static inline uint64_t xnPlanDigestCombine(uint64_t running, uint64_t ticket_hash) {
  return xn_pd_mix64(running ^ xn_pd_mix64(ticket_hash ^ XN_PD_TAG_COMBINE));
}

#ifdef __cplusplus
}
#endif

#endif // XNATIVE_XN_PLAN_DIGEST_H
