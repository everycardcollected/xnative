// exec_msc_fmtview.h: pixel-format views for typed UAVs of MSC shaders (exec_metal.m msc_fmtview_id). Pure C, no Metal, no allocation;
// tested by tests/unit/test_msc_fmtview.c.
// An MSC shader declares each typed UAV's component class (float / uint / sint). RDNA image descriptors are typeless in the shader: a
// title may bind an R32G32_FLOAT UAV view to RWTexture2D<uint2>, and on the console 32-bit lanes move as raw bits. Here a same-storage
// Metal texture view of the row's write texture in the shader's class is bound instead, only where it is provably bit-exact on both
// sides:
// - formats whose every channel is 32 bits (R32 / RG32 / RGBA32 x Float / Uint / Sint). 8/16-bit integer classes are not equivalent
//   (zero- vs sign-extension, float16 conversion), and packed / normalized / depth / compressed formats convert, so they are refused;
// - an integer target class only: Metal defines integer texel access as the raw word. A float view of integer storage is refused (no
//   guarantee that NaN payloads and denormals survive a store);
// - the same channel count, so the same bits per pixel;
// - the bound texture already carries MTLTextureUsagePixelFormatView (Metal API Validation rejects a reinterpreting view without it, and
//   the bind path never swaps storage) and ShaderWrite, is single-sampled and not framebuffer-only, and is not 1D / 1DArray (those bind
//   the MSC 2D mirror) or a texture buffer.
// Anything else keeps fallback reason 8. Atomic UAVs never reach this path.
#ifndef XNATIVE_EXEC_MSC_FMTVIEW_H
#define XNATIVE_EXEC_MSC_FMTVIEW_H

#include <stdint.h>

// MTLPixelFormat raw values (exec_metal.m static-asserts them against the SDK).
enum {
  XN_FV_PF_R32UINT = 53u, XN_FV_PF_R32SINT = 54u, XN_FV_PF_R32FLOAT = 55u,
  XN_FV_PF_RG32UINT = 103u, XN_FV_PF_RG32SINT = 104u, XN_FV_PF_RG32FLOAT = 105u,
  XN_FV_PF_RGBA32UINT = 123u, XN_FV_PF_RGBA32SINT = 124u, XN_FV_PF_RGBA32FLOAT = 125u,
};
// MTLTextureUsage / MTLTextureType raw values (static-asserted in exec_metal.m).
enum { XN_FV_TU_SHADER_WRITE = 0x2u, XN_FV_TU_PFV = 0x10u };
enum { XN_FV_TT_1D = 0u, XN_FV_TT_1D_ARRAY = 1u, XN_FV_TT_2D_MS = 4u, XN_FV_TT_2D_MS_ARRAY = 8u, XN_FV_TT_BUFFER = 9u };
// Component classes, as NATIVE_SLOT_VCLS / DxilResEntry.comp_ty: 0 float, 1 uint, 2 sint.
enum { XN_FV_CLS_FLOAT = 0u, XN_FV_CLS_UINT = 1u, XN_FV_CLS_SINT = 2u };

// Why a plan was refused (0 = planned). Stable for logs and tests ([MSC_FMTVIEW] fail_why).
enum {
  XN_FV_OK = 0,
  XN_FV_SAME = 1,     // the bound format already has the wanted class: bind it as is
  XN_FV_PAIR = 2,     // source format not all-32-bit-channel color, or a float target class
  XN_FV_USAGE = 3,    // no PixelFormatView / ShaderWrite, framebuffer-only
  XN_FV_TYPE = 4,     // 1D / 1DArray (MSC 2D mirror), multisample, texture buffer, unknown type
  XN_FV_ROW = 5,      // (exec only) the row's write texture is not the bound one / not materialized / OOM / view failed
  XN_FV_WHY_N = 6
};

// The class and channel count of an all-32-bit-channel color format; 0 when the format is outside the table.
static inline int xnFvFormatInfo(uint32_t pf, uint32_t *cls, uint32_t *nch) {
  uint32_t c, n;
  switch (pf) {
    case XN_FV_PF_R32UINT: c = XN_FV_CLS_UINT; n = 1u; break;
    case XN_FV_PF_R32SINT: c = XN_FV_CLS_SINT; n = 1u; break;
    case XN_FV_PF_R32FLOAT: c = XN_FV_CLS_FLOAT; n = 1u; break;
    case XN_FV_PF_RG32UINT: c = XN_FV_CLS_UINT; n = 2u; break;
    case XN_FV_PF_RG32SINT: c = XN_FV_CLS_SINT; n = 2u; break;
    case XN_FV_PF_RG32FLOAT: c = XN_FV_CLS_FLOAT; n = 2u; break;
    case XN_FV_PF_RGBA32UINT: c = XN_FV_CLS_UINT; n = 4u; break;
    case XN_FV_PF_RGBA32SINT: c = XN_FV_CLS_SINT; n = 4u; break;
    case XN_FV_PF_RGBA32FLOAT: c = XN_FV_CLS_FLOAT; n = 4u; break;
    default: return 0;
  }
  if (cls) *cls = c;
  if (nch) *nch = n;
  return 1;
}

// The format with nch 32-bit channels of class cls (uint / sint only); 0 otherwise.
static inline uint32_t xnFvIntFormat(uint32_t nch, uint32_t cls) {
  if (cls == XN_FV_CLS_UINT) return nch == 1u ? XN_FV_PF_R32UINT : nch == 2u ? XN_FV_PF_RG32UINT : nch == 4u ? XN_FV_PF_RGBA32UINT : 0u;
  if (cls == XN_FV_CLS_SINT) return nch == 1u ? XN_FV_PF_R32SINT : nch == 2u ? XN_FV_PF_RG32SINT : nch == 4u ? XN_FV_PF_RGBA32SINT : 0u;
  return 0u;
}

// src_pf: the bound texture's MTLPixelFormat; want_cls: the shader's declared class; usage: the bound texture's
// MTLTextureUsage; tex_ty: its MTLTextureType; samples: sampleCount; fb_only: isFramebufferOnly. On XN_FV_OK *out_pf
// is the view format (same channel count, wanted integer class); on XN_FV_SAME it is src_pf; else 0.
static inline int xnMscFmtViewPlan(uint32_t src_pf, uint32_t want_cls, uint32_t usage, uint32_t tex_ty,
                                   uint32_t samples, int fb_only, uint32_t *out_pf) {
  if (out_pf) *out_pf = 0u;
  uint32_t cls = 0u, nch = 0u;
  if (!xnFvFormatInfo(src_pf, &cls, &nch)) return XN_FV_PAIR;
  if (want_cls > XN_FV_CLS_SINT) return XN_FV_PAIR;
  if (cls == want_cls) { if (out_pf) *out_pf = src_pf; return XN_FV_SAME; }
  const uint32_t pf = xnFvIntFormat(nch, want_cls);
  if (!pf) return XN_FV_PAIR;   // float target
  if (tex_ty == XN_FV_TT_1D || tex_ty == XN_FV_TT_1D_ARRAY || tex_ty == XN_FV_TT_2D_MS ||
      tex_ty == XN_FV_TT_2D_MS_ARRAY || tex_ty >= XN_FV_TT_BUFFER || samples > 1u)
    return XN_FV_TYPE;
  if (!(usage & XN_FV_TU_PFV) || !(usage & XN_FV_TU_SHADER_WRITE) || fb_only) return XN_FV_USAGE;
  if (out_pf) *out_pf = pf;
  return XN_FV_OK;
}

// Per view row cache (two ways; exec_metal.m MscFvRow holds the retained views). A cached view is valid only for the exact bound texture
// it was derived from (src: the row's write gpuResourceID when made) and its format. A row whose storage changed binds another ID, so a
// stale entry can never hit; it is replaced (and its view retired after the queued work) and every view of a row is dropped whenever the
// row is rewritten.
typedef struct {
  uint64_t src[2];
  uint32_t pf[2];
  uint8_t live[2];
  uint8_t next;
} XnFvWays;

// The way holding (src, pf), or -1. On a miss *victim is the way to fill: a way with the same format over another
// source (stale: *stale = 1), else an empty way, else the round-robin way (*stale = 0: a format eviction).
static inline int xnFvFind(const XnFvWays *w, uint64_t src, uint32_t pf, int *victim, int *stale) {
  int same_pf = -1;
  for (int k = 0; k < 2; k++) {
    if (!w->live[k] || w->pf[k] != pf) continue;
    if (w->src[k] == src) return k;
    same_pf = k;
  }
  if (victim) *victim = same_pf >= 0 ? same_pf : !w->live[0] ? 0 : !w->live[1] ? 1 : (int)(w->next & 1u);
  if (stale) *stale = same_pf >= 0;
  return -1;
}
static inline void xnFvFill(XnFvWays *w, int way, uint64_t src, uint32_t pf) {
  w->src[way] = src;
  w->pf[way] = pf;
  w->live[way] = 1u;
  w->next = (uint8_t)(way ^ 1);
}

#endif
