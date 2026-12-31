// The unfused chain is fg_guard -> 'guarded' (scene format) -> barrier -> comp2d(guarded, t1) -> idst. Fusing is exact only where
// comp2d's read of 'guarded' is the plain same-size per-texel read:
// - no title isolation (fg_title reads 'guarded' and writes 'restored'), no spatial MetalFX upscale of the scene and no post upscale
//   (both consume a materialized intermediate);
// - sharpen != 1 (comp2d's sharpen 1 RCAS reads guarded's 4-neighbours; sharpen 2 / 3 only act when sizes differ);
// - scene size == composite size == idst size (otherwise comp2d samples 'guarded' bilinearly);
// - 'guarded' is BGRA8Unorm / RGBA8Unorm or RGBA16Float: the store + load p2_store_load reproduces.
#ifndef XNATIVE_EXEC_P2_FUSE_H
#define XNATIVE_EXEC_P2_FUSE_H
#include <stdint.h>

enum { XN_P2_SCENE_OTHER = 0, XN_P2_SCENE_UNORM8 = 1, XN_P2_SCENE_HALF = 2 };
// == exec_p2_fuse_core.h p2_store_load quant
enum { XN_P2_QUANT_UNORM8 = 0u, XN_P2_QUANT_HALF = 1u, XN_P2_QUANT_UNORM8_EXACT = 2u };

typedef struct {
  int enabled;        // The fused kernel requires SDR.
  int have_pipe;      // fg_guard_comp compiled
  int have_idst;      // the interpolated-frame output exists
  int title, spatial, mfx_post;
  uint32_t sharpen;
  uint32_t scene_w, scene_h;   // sw_fg x sh_fg ('guarded', FrameInterpolator output)
  uint32_t comp_w, comp_h;     // cw x ch (comp2d's dispatch / dst size)
  uint32_t idst_w, idst_h;
  int scene_kind;              // XN_P2_SCENE_*
} XnP2FuseIn;

static inline int xn_p2_fuse_ok(const XnP2FuseIn *in) {
  return in->enabled && in->have_pipe && in->have_idst && !in->title && !in->spatial && !in->mfx_post &&
         in->sharpen != 1u && in->scene_w == in->comp_w && in->scene_h == in->comp_h &&
         in->idst_w == in->comp_w && in->idst_h == in->comp_h && in->scene_w > 0u && in->scene_h > 0u &&
         (in->scene_kind == XN_P2_SCENE_UNORM8 || in->scene_kind == XN_P2_SCENE_HALF);
}
// [P2_FUSE_IN]: the first gate term that refuses fusing ("ok" when xn_p2_fuse_ok). Same order as above.
static inline const char *xn_p2_fuse_why(const XnP2FuseIn *in) {
  if (!in->enabled) return "disabled";
  if (!in->have_pipe) return "no_pipe";
  if (!in->have_idst) return "no_idst";
  if (in->title) return "title";
  if (in->spatial) return "spatial";
  if (in->mfx_post) return "mfx_post";
  if (in->sharpen == 1u) return "sharpen1";
  if (in->scene_w != in->comp_w || in->scene_h != in->comp_h) return "scene_ne_comp";
  if (in->idst_w != in->comp_w || in->idst_h != in->comp_h) return "idst_ne_comp";
  if (in->scene_w == 0u || in->scene_h == 0u) return "empty";
  if (in->scene_kind != XN_P2_SCENE_UNORM8 && in->scene_kind != XN_P2_SCENE_HALF) return "scene_fmt";
  return "ok";
}
static inline uint32_t xn_p2_fuse_quant(int scene_kind) {
  return scene_kind == XN_P2_SCENE_HALF ? XN_P2_QUANT_HALF : XN_P2_QUANT_UNORM8;
}
#endif
