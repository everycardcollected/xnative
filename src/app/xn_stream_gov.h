// Lowers the texture detail the game streams while memory is short. Hooks `tex_stream_band_from_thresholds` (RVA 0x4F50520) and drops bands from far
// to near, by the Metal allocation, the system's compressor, free memory and the kernel's VM pressure: up at once, down only after 12 s of headroom.
// Pure C11.
#ifndef XN_STREAM_GOV_H
#define XN_STREAM_GOV_H

#include <stdint.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XN_STREAM_GOV_RVA            0x4F50520u
#define XN_STREAM_GOV_MAX_THRESHOLDS 16u
#define XN_STREAM_GOV_CALM_NS        (12ull * 1000000000ull)
#define XN_STREAM_GOV_VM_WARN        2
#define XN_STREAM_GOV_VM_CRITICAL    4

typedef struct {
  uint32_t level;         // Current pressure level in [0, 4]
  uint64_t calm_since_ns; // Uptime ns when dead-banded headroom for step-down began (0 if none)
} XnStreamGov;

// On unless XNATIVE_STREAM_GOVERNOR is "0".
static inline int xnStreamGovEnabled(const char *env) {
  if (!env || !env[0]) return 1;
  return atoi(env) != 0 ? 1 : 0;
}

// Compute base streaming band (0..3, 3 = finest) matching `tex_stream_band_from_thresholds`:
//   x = d2 * scale; find first i < min(n, 16) with thresholds[i] > x (else i = n);
//   base_band = (i >= 3) ? 0 : (3 - i).
static inline uint32_t xnStreamGovBaseBand(float d2, const float *thresholds, uint32_t n, float scale) {
  if (!thresholds) n = 0u;
  if (n > XN_STREAM_GOV_MAX_THRESHOLDS) n = XN_STREAM_GOV_MAX_THRESHOLDS;
  const float x = d2 * scale;
  uint32_t i = 0u;
  while (i < n && !(thresholds[i] > x)) i++;
  return (i >= 3u) ? 0u : (3u - i);
}

// Bands dropped from far to near, for (band <= 1, band == 2, band == 3). Band 3, close by, is kept at levels 1 to 3 so that cars, road and signs near
// the camera stay sharp:
// Level 0: drop (0, 0, 0) -> {0, 1, 2, 3}
// Level 1: drop (1, 0, 0) -> {0, 0, 2, 3}
// Level 2: drop (1, 1, 0) -> {0, 0, 1, 3}
// Level 3: drop (1, 2, 0) -> {0, 0, 0, 3}
// Level 4: drop (1, 2, 1) -> {0, 0, 0, 2}
static inline uint32_t xnStreamGovApplyDrop(uint32_t base_band, uint32_t pressure_level) {
  static const uint8_t kDrop[5][3] = {
    {0u, 0u, 0u},
    {1u, 0u, 0u},
    {1u, 1u, 0u},
    {1u, 2u, 0u},
    {1u, 2u, 1u},
  };
  if (base_band > 3u) base_band = 3u;
  if (pressure_level > 4u) pressure_level = 4u;
  const uint32_t bucket = (base_band <= 1u) ? 0u : (base_band == 2u ? 1u : 2u);
  const uint32_t drop = kDrop[pressure_level][bucket];
  return (base_band > drop) ? (base_band - drop) : 0u;
}

// Working-set base helper: min(rec_ws, phys * 3/4), clamped to phys if known.
#define XN_STREAM_GOV_HIGH_RAM_WS (32ull << 30)

static inline uint64_t xnStreamGovBaseWs(uint64_t rec_ws_bytes, uint64_t phys_bytes) {
  const uint64_t phys_ws = (phys_bytes * 3ull) / 4ull;
  uint64_t base = rec_ws_bytes;
  if (!base || (phys_ws && phys_ws < base)) base = phys_ws;
  if (phys_bytes && base > phys_bytes) base = phys_bytes;
  return base;
}

// Metal allocation thresholds [L1, L2, L3, L4] and the calm-down dead-band, scaled to min(rec_ws, phys * 3/4). Macs with >= 48 GiB (`base >= 32 GiB`,
// e.g. rec=36..37.44 GiB -> base=36 GiB) get {24.0, 26.0, 28.0, 30.0} GiB with 0.75 GiB dead-band, so that normal driving (19-23.5 GiB) keeps full
// texture quality. Smaller Macs (16/24/32 GiB) get {41, 44, 47, 51}/72 of base.
static inline void xnStreamGovThresholds(uint64_t rec_ws_bytes, uint64_t phys_bytes,
                                         uint64_t out_mtl_up[4], uint64_t *out_deadband) {
  const uint64_t base = xnStreamGovBaseWs(rec_ws_bytes, phys_bytes);
  if (base >= XN_STREAM_GOV_HIGH_RAM_WS) {
    out_mtl_up[0] = (base * 48ull) / 72ull; // 24.0 GiB @ base=36 GiB
    out_mtl_up[1] = (base * 52ull) / 72ull; // 26.0 GiB @ base=36 GiB
    out_mtl_up[2] = (base * 56ull) / 72ull; // 28.0 GiB @ base=36 GiB
    out_mtl_up[3] = (base * 60ull) / 72ull; // 30.0 GiB @ base=36 GiB
  } else {
    out_mtl_up[0] = (base * 41ull) / 72ull;
    out_mtl_up[1] = (base * 44ull) / 72ull;
    out_mtl_up[2] = (base * 47ull) / 72ull;
    out_mtl_up[3] = (base * 51ull) / 72ull;
  }
  if (out_deadband) *out_deadband = base / 48ull; // 0.75 GiB @ base=36 GiB
}

// System VM compressor thresholds [L1, L2, L3, L4]. On Macs with >= 48 GiB (`base >= 32 GiB`) macOS normally keeps 4-7 GiB of cold pages compressed
// at normal pressure, so {8.0, 11.0, 14.0, 17.0} GiB; smaller Macs {4.0, 6.0, 8.5, 11.0} GiB.
static inline void xnStreamGovCompThresholds(uint64_t rec_ws_bytes, uint64_t phys_bytes,
                                             uint64_t out_comp_up[4]) {
  const uint64_t base = xnStreamGovBaseWs(rec_ws_bytes, phys_bytes);
  if (base >= XN_STREAM_GOV_HIGH_RAM_WS) {
    out_comp_up[0] = 8ull << 30;
    out_comp_up[1] = 11ull << 30;
    out_comp_up[2] = 14ull << 30;
    out_comp_up[3] = 17ull << 30;
  } else {
    out_comp_up[0] = 4ull << 30;
    out_comp_up[1] = 6ull << 30;
    out_comp_up[2] = (17ull << 29);
    out_comp_up[3] = 11ull << 30;
  }
}

// Step the pressure level: up at once on any of the 5 signals (Metal allocation, system VM compressor, compressed graphics memory of this process,
// available host RAM, kernel VM pressure), down slowly (12 s inside the dead-band).
static inline uint32_t xnStreamGovStep(XnStreamGov *g, uint64_t now_ns,
                                       uint64_t mtl_alloc_bytes, uint64_t rec_ws_bytes,
                                       uint64_t phys_bytes, uint64_t host_avail_bytes,
                                       uint64_t comp_bytes, uint64_t gfx_comp_bytes,
                                       int vm_pressure) {
  if (!g) return 0u;
  if (g->level > 4u) g->level = 4u;

  uint64_t mtl_up[4] = {0};
  uint64_t deadband = 0ull;
  xnStreamGovThresholds(rec_ws_bytes, phys_bytes, mtl_up, &deadband);

  uint32_t mtl_lvl = 0u;
  if (mtl_alloc_bytes >= mtl_up[3]) mtl_lvl = 4u;
  else if (mtl_alloc_bytes >= mtl_up[2]) mtl_lvl = 3u;
  else if (mtl_alloc_bytes >= mtl_up[1]) mtl_lvl = 2u;
  else if (mtl_alloc_bytes >= mtl_up[0]) mtl_lvl = 1u;

  // Host reclaimable available RAM (free+spec+inact+purge): < 4.0 / 2.5 / 1.5 / 0.8 GiB (0 = unknown/ignored).
  const uint64_t kFreeUp[4] = {
    4ull << 30,                    // 4.0 GiB -> L1
    (25ull << 30) / 10ull,         // 2.5 GiB -> L2
    (15ull << 30) / 10ull,         // 1.5 GiB -> L3
    (8ull << 30) / 10ull,          // 0.8 GiB -> L4
  };
  const uint64_t kFreeDn[4] = {
    5ull << 30,                    // 5.0 GiB -> calm L1->L0
    (32ull << 30) / 10ull,         // 3.2 GiB -> calm L2->L1
    2ull << 30,                    // 2.0 GiB -> calm L3->L2
    (12ull << 30) / 10ull,         // 1.2 GiB -> calm L4->L3
  };
  uint32_t avail_lvl = 0u;
  if (host_avail_bytes > 0ull) {
    if (host_avail_bytes < kFreeUp[3]) avail_lvl = 4u;
    else if (host_avail_bytes < kFreeUp[2]) avail_lvl = 3u;
    else if (host_avail_bytes < kFreeUp[1]) avail_lvl = 2u;
    else if (host_avail_bytes < kFreeUp[0]) avail_lvl = 1u;
  }

  // System VM compressor bytes (`sg_vm.compressor_bytes`).
  uint64_t kCompUp[4] = {0};
  xnStreamGovCompThresholds(rec_ws_bytes, phys_bytes, kCompUp);
  uint32_t comp_lvl = 0u;
  if (comp_bytes >= kCompUp[3]) comp_lvl = 4u;
  else if (comp_bytes >= kCompUp[2]) comp_lvl = 3u;
  else if (comp_bytes >= kCompUp[1]) comp_lvl = 2u;
  else if (comp_bytes >= kCompUp[0]) comp_lvl = 1u;

  // Process graphics-ledger compressed bytes (`fs.gfx_compressed`): >= 0.25 / 0.75 / 1.50 / 2.25 GiB.
  const uint64_t kGfxCompUp[4] = {
    1ull << 28,                    // 0.25 GiB -> L1
    3ull << 28,                    // 0.75 GiB -> L2
    6ull << 28,                    // 1.50 GiB -> L3
    9ull << 28,                    // 2.25 GiB -> L4
  };
  const uint64_t kGfxCompDn[4] = {
    (1ull << 30) / 10ull,          // 0.10 GiB -> calm L1->L0
    (4ull << 30) / 10ull,          // 0.40 GiB -> calm L2->L1
    (9ull << 30) / 10ull,          // 0.90 GiB -> calm L3->L2
    (16ull << 30) / 10ull,         // 1.60 GiB -> calm L4->L3
  };
  uint32_t gcomp_lvl = 0u;
  if (gfx_comp_bytes >= kGfxCompUp[3]) gcomp_lvl = 4u;
  else if (gfx_comp_bytes >= kGfxCompUp[2]) gcomp_lvl = 3u;
  else if (gfx_comp_bytes >= kGfxCompUp[1]) gcomp_lvl = 2u;
  else if (gfx_comp_bytes >= kGfxCompUp[0]) gcomp_lvl = 1u;

  uint32_t vm_lvl = 0u;
  if (vm_pressure >= XN_STREAM_GOV_VM_CRITICAL) vm_lvl = 3u;
  else if (vm_pressure >= XN_STREAM_GOV_VM_WARN) vm_lvl = 1u;

  uint32_t raw = mtl_lvl;
  if (comp_lvl > raw) raw = comp_lvl;
  if (gcomp_lvl > raw) raw = gcomp_lvl;
  if (avail_lvl > raw) raw = avail_lvl;
  if (vm_lvl > raw) raw = vm_lvl;

  // Immediate step-up on pressure.
  if (raw > g->level) {
    g->level = raw;
    g->calm_since_ns = 0ull;
    return g->level;
  }

  // Slow step-down (1 level per XN_STREAM_GOV_CALM_NS of sustained dead-banded headroom).
  if (g->level > 0u && raw < g->level) {
    const uint32_t idx = g->level - 1u;
    const uint64_t mtl_dn = (mtl_up[idx] > deadband) ? (mtl_up[idx] - deadband) : 0ull;
    const int mtl_clear = (mtl_alloc_bytes < mtl_dn);
    const int avail_clear = (host_avail_bytes == 0ull || host_avail_bytes >= kFreeDn[idx]);
    // Step down once comp is below the current level's escalation threshold: cold guest pages that macOS compressed rarely shrink below 6.5 GiB, so a
    // lower mark would hold the level for good even when mtl falls.
    const int comp_clear = (comp_bytes < kCompUp[idx]);
    const int gcomp_clear = (gfx_comp_bytes < kGfxCompDn[idx]);
    const int vm_clear = (g->level == 1u)
                             ? (vm_pressure < XN_STREAM_GOV_VM_WARN)
                             : ((g->level <= 3u) ? (vm_pressure < XN_STREAM_GOV_VM_CRITICAL) : 1);
    if (mtl_clear && avail_clear && comp_clear && gcomp_clear && vm_clear) {
      if (g->calm_since_ns == 0ull) {
        g->calm_since_ns = now_ns;
      } else if (now_ns >= g->calm_since_ns && (now_ns - g->calm_since_ns) >= XN_STREAM_GOV_CALM_NS) {
        g->level--;
        g->calm_since_ns = (g->level > 0u) ? now_ns : 0ull;
      }
      return g->level;
    }
  }

  g->calm_since_ns = 0ull;
  return g->level;
}

#ifdef __cplusplus
}
#endif

#endif
