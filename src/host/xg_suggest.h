// XGSuggestSwizzleMode, the swizzle mode xg_xs.dll gives a D3D12 texture desc with layout UNKNOWN. One definition for every caller that resolves
// layout 0. It agrees with every value that was recorded from the console's xg_xs.dll; the recordings are not in this repository.
#ifndef XNATIVE_XG_SUGGEST_H
#define XNATIVE_XG_SUGGEST_H
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "../tex/tex_internal.h"

enum { XG_RT = 1u, XG_DS = 2u, XG_UAV = 4u, XG_ALLOW_DCC = 0x400000u };
// A UAV-only 2D texture without ALLOW_DCC takes SW_64KB_R_X when its mip-0 slice (elements x element bytes) is larger than this, else SW_4KB_S_X. The
// recordings pin it only to 65,536..131,071: every slice of at most 65,536 B gave 4KB_S_X (largest: 256x256 R8 and BC3, e.g. C 2 3 256 256 6 0 61 ..
// 0x4 -> 0x115) and every slice of at least 131,072 B gave 64KB_R_X (smallest: 256x256 D16, e.g. C 2 3 256 256 6 0 55 .. 0x4 -> 0x11b); no slice in
// between was measured. 65,536 (one 64 KiB block) is the lowest value consistent with them; the exact cutoff is not known.
enum { XG_UAV_4KB_MAX_SLICE = 65536u };

// dimension: D3D12_RESOURCE_DIMENSION (2 1D, 3 2D, 4 3D); flags: D3D12_RESOURCE_FLAGS plus the console bits.
// Returns the swizzle mode (the layout is 0x100 | mode).
// xgSuggestModeSized: the same rule given the format's element bytes and block width (texBits(format), or the
// TexFormat of it: one table), for callers that link texFormat but not texBits (gfx: describe()).
static inline uint32_t xgSuggestModeSized(uint32_t dimension, uint64_t width, uint32_t height, uint32_t format, uint32_t flags,
                                          uint32_t bytes, uint32_t block);
static inline uint32_t xgSuggestMode(uint32_t dimension, uint64_t width, uint32_t height, uint32_t format, uint32_t flags) {
  const TexBits b = texBits(format);
  return xgSuggestModeSized(dimension, width, height, format, flags, b.bytes, b.block);
}
static inline uint32_t xgSuggestModeSized(uint32_t dimension, uint64_t width, uint32_t height, uint32_t format, uint32_t flags,
                                          uint32_t bytes, uint32_t block) {
  const uint32_t rt = flags & XG_RT, uav = flags & XG_UAV, dcc = (flags & XG_ALLOW_DCC) != 0;
  if (flags & XG_DS) return 24u;                     // SW_64KB_Z_X, also for 1D
  if (dimension == 2u)                               // 1D: SW_LINEAR, but SW_64KB_R_X for a DCC target
    return dcc && (rt || uav) ? 27u : 0u;
  if (rt || (uav && dcc)) return 27u;                // SW_64KB_R_X; DCC with UAV-only 2D and 3D
  if (uav && dimension == 3u) {                      // UAV-only 2D, arrays and cubes too
    if (!bytes) { // no element size known: SW_4KB_S, logged once per caller
      static _Atomic int logged;
      if (!atomic_exchange(&logged, 1))
        fprintf(stderr, "host_rt: XGSuggestSwizzleMode: format %u has no element size; UAV-only 2D falls back to SW_4KB_S\n", format);
      return 5u;
    }
    const uint64_t bw = block ? block : 1u, bh = bw;
    const uint64_t slice = ((width + bw - 1u) / bw) * ((height + bh - 1u) / bh) * bytes;
    return slice > XG_UAV_4KB_MAX_SLICE ? 27u : 21u; // SW_64KB_R_X or SW_4KB_S_X
  }
  return 5u;                                         // SW_4KB_S: sampled 2D/3D (ALLOW_DCC alone changes nothing), UAV-only 3D
}

enum { XG_DENY_SRV = 8u, XG_DENY_COLOR = 0x100000u };
// Which of RT/DS an SRV view of a desc with a console layout (0x100 | mode) keeps, because they shape the layout src/tex/tex_layout.c texAll() gives
// it (the writer's twin has them, and CohLayout::same needs equal bytes, nmeta, plane_at[0] and family to join). GetDesc() returns 0x100 | mode, so
// the title's GetDesc -> CreatePlaced*ShaderResourceView idiom arrives here with a layout and RT/DS still set.
// - DS: kept on SW_64KB_Z_X (24) when the format (after describe()'s R32/R16_TYPELESS -> D32/D16 promotion) has depth, 2D only: HTILE sits before the
// data (shifts plane_at[0]) and the promotion picks the depth family. Any other mode or format drops it (describe() refuses "depth flag on format",
// texAll "depth target in tile mode").
// - RT: kept on SW_64KB_R_X (27) when it adds a metadata plane: 1D/2D, one-element blocks, no stencil, and ALLOW_DCC (DCC) or not DENY_COLOR with
// elements of at most 8 B or MSAA (CMASK/FMASK). Anywhere else RT does not change the layout and is dropped, so the view's Metal usage and
// writability stay those of a plain SRV.
// Mirrors texAll().
static inline uint32_t xgViewKeepsTargetFlags(uint32_t dimension, uint32_t format, uint32_t samples, uint32_t layout,
                                              uint32_t flags) {
  if (layout < 0x100u || layout > 0x11Fu || dimension < 2u || dimension > 4u) return 0u;
  const uint32_t mode = layout & 0x1Fu;
  uint32_t keep = 0u;
  if ((flags & XG_DS) && mode == 24u && dimension == 3u) {
    const uint32_t tfmt = format == 39u ? 40u : format == 53u ? 55u : format;
    if (texBits(tfmt).depth) keep |= XG_DS;
  }
  if ((flags & XG_RT) && mode == 27u && dimension != 4u) {
    const TexBits b = texBits(format);
    if (b.bytes && b.block == 1u && !b.stencil &&
        ((flags & XG_ALLOW_DCC) || (!(flags & XG_DENY_COLOR) && (b.bytes <= 8u || samples > 1u))))
      keep |= XG_RT;
  }
  return keep;
}
// The desc a placed texture view creates its texture with (src/app/xnative_d3d12_bridge.inc slots 70 and 71, CreatePlacedShaderResourceView /
// CreatePlacedUnorderedAccessView). Layout 0 on a single-sample texture becomes 0x100 | XG's mode for the guest's own flags, resolved before the view
// edits them, so the SRV and UAV views of one texture get one layout. The flag edits are the bridge's, chosen by the guest's layout: a UAV view adds
// ALLOW_UNORDERED_ACCESS; an SRV view drops DENY_SHADER_RESOURCE and ALLOW_UNORDERED_ACCESS, and RT and DS too when the guest gave a layout, except
// where they shape it (xgViewKeepsTargetFlags). samples: the count after the bridge's 0 -> 1.
static inline void xgPlacedViewDesc(int is_uav, uint32_t dimension, uint64_t width, uint32_t height, uint32_t format,
                                    uint32_t samples, uint32_t *layout, uint32_t *flags) {
  const uint32_t guest_layout = *layout;
  if (guest_layout == 0u && samples == 1u && dimension >= 2u && dimension <= 4u)
    *layout = 0x100u | xgSuggestMode(dimension, width, height, format, *flags);
  if (is_uav) *flags |= XG_UAV;
  else if (guest_layout != 0u)
    *flags &= ~(XG_DENY_SRV | XG_UAV | ((XG_RT | XG_DS) & ~xgViewKeepsTargetFlags(dimension, format, samples, guest_layout, *flags)));
  else *flags &= ~(XG_DENY_SRV | XG_UAV);
}
#endif
