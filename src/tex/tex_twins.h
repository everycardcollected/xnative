// Read-only enumerator of the live twin registry (capture twin placement record).
// Header-only types plus the functions; nothing here changes coherence state.
#ifndef XNATIVE_TEX_TWINS_H
#define XNATIVE_TEX_TWINS_H
#include <stdint.h>

// Mirrors `CohTwinInfo` in src/core_rs/coherence.rs (#[repr(C)]).
typedef struct {
  uint64_t va, bytes;                       // guest placement: [va, va + bytes)
  uint64_t plane_at[2], plane_bytes[2];     // offsets from va, per plane (plane 1: stencil)
  uint64_t meta_at[2], meta_bytes[2];       // compression metadata (HTILE / DCC / CMASK / FMASK)
  uint32_t handle, stencil;                 // exec texture handles (capture handles); stencil 0 = none
  uint32_t mode, dim, width, height, depth, levels, slices, format; // tile mode, D3D12 dimension, title DXGI format
  uint32_t planes, nmeta, family, plane0_e, plane0_block;
  uint32_t writable, gpu_lost, sparse_first_tail, ntex, nslots;
  uint32_t n_cpu, n_gpu, n_both, n_stale, n_meta; // 16 KiB part states at the snapshot
  uint32_t _pad;
} XnCohTwinInfo;
_Static_assert(sizeof(XnCohTwinInfo) == 80 + 26 * 4, "XnCohTwinInfo must match CohTwinInfo");

struct XnRa;
uint32_t xn_coh_twin_infos(const struct XnRa *ra, XnCohTwinInfo *out, uint32_t cap);

// Snapshot of every live twin of `tex` (a Tex *). Returns the count and a malloc'd array in *out
// (caller frees with free()); returns 0 with *out = NULL when there are none or on allocation failure.
uint32_t texCaptureTwins(void *tex, XnCohTwinInfo **out);
// The snapshot of TexId `tid`'s live twin (the read-through port's XnRtTwinSrc). 1, or 0 (none).
int xn_coh_twin_info(const struct XnRa *ra, uint32_t tid, XnCohTwinInfo *out);
// The snapshot of the twin whose exec handle is `handle` (TexId `tid` is only the fast
// path; a removed storage not yet told gone too), *flags (may be NULL): TEX_HS_* (tex.h). 1, or 0 (TEX_HS_GONE).
int xn_coh_twin_info_h(const struct XnRa *ra, uint32_t tid, uint32_t handle, XnCohTwinInfo *out, uint32_t *flags);
int texTwinInfoH(void *tex, uint32_t tid, uint32_t handle, XnCohTwinInfo *out, uint32_t *flags);

#endif
