// Committed/placed resources, heaps, layouts, copyable footprints.
#pragma clang diagnostic ignored "-Wunused-parameter"
#include <stdio.h>
#include "gfx_internal.h"
#include "xn_alarm.h"
#include "xn_pool_view.h"
#include "gfx_front.h"
#include "exec_dev.h"
#include "xn_mc2rec.h"
#include "../host/xg_suggest.h"
#include "xn_tm_game.h"
#include "xn_hunt.h"
#include "xn_prof.h"

_Atomic uint64_t g_xn_tm_joined[2], g_xn_tm_events[XN_TM_EVENTS];

uint32_t gfxSubCount(const GfxResource *r) {
  return r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 1 : r->desc.MipLevels * gfxLayers(r) * (r->tf.stencil ? 2u : 1u);
}

ExecHandle gfxViewOfTypedLocked(GfxResource *r, int st, uint32_t metal, uint32_t mtl_type, uint32_t level, uint32_t levels, uint32_t slice, uint32_t slices) {
  // Views are cached per resource and live as long as it does: a recorded list may outlive the descriptor it was read from.
  GfxDevice *d = r->o.dev;
  ExecHandle h = 0;
  for (GfxView *v = r->views; v && !h; v = v->next)
    if (v->stencil == (uint32_t)st && v->format == metal && v->type == mtl_type && v->level == level && v->levels == levels && v->slice == slice && v->slices == slices) h = v->h;
  GfxView *v = h ? NULL : malloc(sizeof *v);
  if (v) {
    ExecHandle src = st && r->stencil ? r->stencil : r->tex;
    h = execTextureViewTyped(d->exec, src, metal, mtl_type, level, levels, slice, slices);
    if (h) { *v = (GfxView){r->views, h, (uint32_t)st, metal, mtl_type, level, levels, slice, slices}; r->views = v; }
    else free(v);
  }
  return h;
}
ExecHandle gfxViewOfLocked(GfxResource *r, int st, uint32_t metal, uint32_t level, uint32_t levels, uint32_t slice, uint32_t slices) {
  return gfxViewOfTypedLocked(r, st, metal, ~0u, level, levels, slice, slices);
}

static void deferResLocked(GfxDevice *d, GfxResource *r) {
  if (d->ndefer_res == d->cap_defer_res) {
    uint32_t ncap = d->cap_defer_res ? d->cap_defer_res * 2u : 64u;
    void *nb = realloc(d->defer_res, ncap * sizeof *d->defer_res);
    if (!nb) abort();
    d->defer_res = nb;
    d->cap_defer_res = ncap;
  }
  d->defer_res[d->ndefer_res++] = r;
}

static int retireResNowOrDefer(GfxDevice *d, GfxResource *r, int already_has_dev_ref) {
  gfxLock(d);
  if (d->exec_submitting) {
    // ExecuteCommandLists is in its unlocked texActivate/sync_tex_all interval before submit();
    // defer ENTIRE retirement (rows + typed views + texture/texRemove) so all three retire against
    // the exact same Exec arrival frontier strictly AFTER execute() submits its streams.
    // Still scrub any CPU RTV/DSV descriptor slots pointing to dying `r` (magic==0) immediately.
    if (r->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
      for (GfxDHeap *h = d->dheaps; h; h = h->dh_next) {
        if ((h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) || !h->slots) continue;
        for (uint32_t i = 0; i < h->desc.NumDescriptors; i++) {
          if (h->slots[i].res == r) memset(&h->slots[i], 0, sizeof h->slots[i]);
        }
      }
    }
    if (!already_has_dev_ref) gfxLifeAdd(&d->o);
    deferResLocked(d, r);
    gfxUnlock(d);
    return 0;
  }
  gfxRowsForgetLocked(d, r);
  for (GfxView *v = r->views, *n; v; v = n) { n = v->next; execReleaseAfterQueued(d->exec, v->h); free(v); }
  r->views = NULL;
  gfxUnlock(d);
  if (r->tm_id) d->tm->give(d->tm->g, r->tm_id);
  if (r->has_id) {
    if (d->tm) d->tm->surface(d->tm->g, r->id, 0, 0);   // before the id can be used again
    texRemove(d->tex, r->id, 0);   // hands tex/stencil back through texSetGone -> execReleaseAfterQueued
    if (!r->heap) texRetire(d->tex, r->va, r->bytes);
  }
  if (!r->has_id && !r->tm_id) {   // more than one sample: no store took it (makeTwin), so it is ours to give back. A buffer has none
    if (r->tex) execReleaseAfterQueued(d->exec, r->tex);
    if (r->stencil) execReleaseAfterQueued(d->exec, r->stencil);
  }
  if (r->heap) gfxLifeDrop(&r->heap->o);
  else if (!r->external_va) gfxVaFree(d, r->va, r->bytes);
  free(r);
  return 1;
}

void gfxResourceFinishDeferred(GfxResource *r) {
  if (!r) return;
  GfxDevice *d = r->o.dev;
  if (retireResNowOrDefer(d, r, 1)) {
    gfxLifeDrop(&d->o);
  }
}

static void resDestroy(GfxObj *o) {
  GfxResource *r = (GfxResource *)o; GfxDevice *d = o->dev;
  (void)retireResNowOrDefer(d, r, 0);
}

static HRESULT resMap(void *t, UINT sub, const D3D12_RANGE *range, void **out) {
  GfxResource *r = t;
  static const char W[] = "ID3D12Resource::Map";
  if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
    // console unified memory: CPU-accessible textures expose their backing VA directly.
    if (!r->va) return gfxRefuse(r->o.dev, E_NOTIMPL, W, "unbacked texture mapping");
    if (out) *out = (void *)(uintptr_t)r->va;
    return S_OK;
  }
  if (sub) return gfxRefuse(r->o.dev, E_INVALIDARG, W, "subresource %u", sub);
  if (!r->o.dev->cfg.lazy_pso && r->props.Type == D3D12_HEAP_TYPE_DEFAULT) return gfxRefuse(r->o.dev, E_INVALIDARG, W, "DEFAULT heap");
  if (range && (range->Begin > range->End || range->End > r->desc.Width)) return gfxRefuse(r->o.dev, E_INVALIDARG, W, "bad range");
  if (out) *out = (void *)(uintptr_t)r->va;     // one-copy address space: title VA is the pointer
  return S_OK;
}
static void resUnmap(void *t, UINT sub, const D3D12_RANGE *range) {  // coherent memory: validation only, nothing to flush
  GfxResource *r = t;
  if (r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
  if (sub || (range && (range->Begin > range->End || range->End > r->desc.Width)))
    gfxFault(r->o.dev, "invalid", "ID3D12Resource::Unmap", "bad subresource or range");
}
static D3D12_RESOURCE_DESC *resDesc(void *t, D3D12_RESOURCE_DESC *o) { *o = ((GfxResource *)t)->desc; return o; }
static UINT64 resVa(void *t) { GfxResource *r = t; return (r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || r->o.dev->cfg.lazy_pso) ? r->va : 0; }
static HRESULT resWrite(void *t, UINT s, const D3D12_BOX *b, const void *p, UINT row, UINT depth) {
  return gfxRefuse(((GfxObj *)t)->dev, E_NOTIMPL, "ID3D12Resource::WriteToSubresource", "not implemented");
}
static HRESULT resRead(void *t, void *p, UINT row, UINT depth, UINT s, const D3D12_BOX *b) {
  return gfxRefuse(((GfxObj *)t)->dev, E_NOTIMPL, "ID3D12Resource::ReadFromSubresource", "not implemented");
}
static HRESULT resProps(void *t, D3D12_HEAP_PROPERTIES *p, UINT *flags) {
  GfxResource *r = t;
  if (p) *p = r->props;
  if (flags) *flags = r->heap_flags;
  return S_OK;
}
static const ID3D12ResourceVtbl vt = {GFX_VT_CHILD, resMap, resUnmap, resDesc, resVa, resWrite, resRead, resProps};

// Fills desc defaults, TexDesc, layout and format. S_OK, or a refusal naming `where`.
static HRESULT describe(GfxDevice *d, GfxResource *r, const D3D12_RESOURCE_DESC *p, const char *where) {
  if (!p) return gfxRefuse(d, E_INVALIDARG, where, "null desc");
  r->desc = *p;
  if (!d->cfg.lazy_pso && (p->Flags & ~0xFu)) return gfxRefuse(d, E_NOTIMPL, where, "resource flags %x", p->Flags);
  if (p->Alignment != 0 && p->Alignment != 4096 && p->Alignment != 65536 && p->Alignment != 4u << 20) return gfxRefuse(d, E_INVALIDARG, where, "alignment");
  if (p->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    if (!p->Width || p->Height != 1 || p->DepthOrArraySize != 1 || p->MipLevels != 1 || p->Format || p->SampleDesc.Count != 1 ||
        p->SampleDesc.Quality || p->Layout != 1 || p->Flags & 3 || p->Width > MEM_HI - MEM_LO)
      return gfxRefuse(d, E_INVALIDARG, where, "bad buffer desc");
    r->bytes = (p->Width + MEM_PAGE - 1) & ~(MEM_PAGE - 1);
    r->layout.align = MEM_PAGE;
    return S_OK;
  }
  if (p->Dimension < 2 || p->Dimension > 4) return gfxRefuse(d, E_INVALIDARG, where, "dimension %u", p->Dimension);
  int is_xs_layout = d->cfg.lazy_pso && ((p->Layout >= 0x100u && p->Layout <= 0x11Fu) || p->Layout == 1u || p->Layout == 2u || p->Layout == 3u);
  if (p->Layout != 0 && !is_xs_layout) return gfxRefuse(d, E_NOTIMPL, where, "texture layout %u", p->Layout);
  if (!p->Width || p->Width > 16384 || !p->Height || p->Height > 16384 || !p->DepthOrArraySize || !p->SampleDesc.Count ||
      (p->Dimension == 2 && p->Height != 1)) return gfxRefuse(d, E_INVALIDARG, where, "bad texture size");
  if (p->SampleDesc.Quality) return gfxRefuse(d, E_NOTIMPL, where, "sample quality %u", p->SampleDesc.Quality);
  uint32_t big = (uint32_t)p->Width > p->Height ? (uint32_t)p->Width : p->Height, full = 1;
  if (p->Dimension == 4 && p->DepthOrArraySize > big) big = p->DepthOrArraySize;
  while (big >> full) full++;
  if (!p->MipLevels) r->desc.MipLevels = (uint16_t)full;
  if (r->desc.MipLevels > full || (p->SampleDesc.Count > 1 && r->desc.MipLevels != 1)) return gfxRefuse(d, E_INVALIDARG, where, "mip count");
  char why[96] = "";
  uint32_t tfmt = (p->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
                    ? (p->Format == 39u ? 40u : p->Format == 53u ? 55u : p->Format)
                    : p->Format;
  TexErr e = texFormat(tfmt, &r->tf, why);
  if (e != TEX_OK) return gfxRefuse(d, e == TEX_REFUSED ? E_NOTIMPL : E_INVALIDARG, where, "format %u: %s", p->Format, why);
  if ((p->Flags & 2) && !r->tf.depth) return gfxRefuse(d, E_INVALIDARG, where, "depth flag on format %u", p->Format);
  // Layout 0 on the console path, single-sample: the mode xg_xs.dll's XGSuggestSwizzleMode gives this desc
  // (src/host/xg_suggest.h), so a texture the title sizes with XG gets XG's layout.
  const int xg_layout0 = d->cfg.lazy_pso && p->Layout == 0u && p->SampleDesc.Count == 1u;
  uint32_t mode = (p->Layout >= 0x100u && p->Layout <= 0x11Fu) ? (p->Layout & 0x1Fu)
                : xg_layout0 ? xgSuggestModeSized(p->Dimension, p->Width, p->Height, p->Format, p->Flags, r->tf.bytes, r->tf.block_w)
                : (p->Layout == 1u || p->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 0u
                : (p->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? 24u
                : (p->SampleDesc.Count > 1 ? TEX_MODE_NONE
                   : (d->cfg.lazy_pso ? ((p->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ? 27u : 5u) : 0u));
  r->td = (TexDesc){tfmt, p->Dimension - 1u, (uint32_t)p->Width, p->Height, p->Dimension == 4 ? p->DepthOrArraySize : 1u,
                    r->desc.MipLevels, p->Dimension == 4 ? 1u : p->DepthOrArraySize, p->SampleDesc.Count, mode, p->Flags};
  e = texLayout(&r->td, &r->layout, why);
  if (e != TEX_OK && is_xs_layout && mode != 0u) {
    // Fallback to standard linear/default mode if explicit console swizzle isn't valid for this dimension/bpp
    r->td.mode = (p->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? 24u : 0u;
    xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
    xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "texture: the game's tiling refused, another is used", 1, "mode %u to %u, format %u, %ux%u: %.40s", mode, r->td.mode, (unsigned)p->Format, (unsigned)p->Width, p->Height, why);
    e = texLayout(&r->td, &r->layout, why);
  }
  if (e != TEX_OK) return gfxRefuse(d, e == TEX_REFUSED ? E_NOTIMPL : E_INVALIDARG, where, "texLayout: %s", why);
  // On console (d3d12_xs), ID3D12Resource::GetDesc() returns the resolved console
  // swizzle layout (0x100 | mode) rather than UNKNOWN (0). Titles rely on this when aliasing an
  // RT/UAV resource to a format that cannot carry RT/UAV flags (e.g. R32_UINT RT|UAV ->
  // R9G9B9E5_SHAREDEXP SRV via CreatePlacedRawShaderResourceViewX) so the placed SRV keeps the
  // writer's tile mode (e.g. 0x11B SW_64KB_R_X) instead of re-suggesting SW_4KB_S (0x105) and
  // splitting into a separate all-zero twin.
  if (d->cfg.lazy_pso && p->Layout == 0u && r->layout.mode <= 31u) {
    r->desc.Layout = 0x100u | (r->layout.mode & 0x1Fu);
  }
  r->bytes = r->layout.bytes;
  if (!d->cfg.lazy_pso && r->layout.align < MEM_PAGE) r->layout.align = MEM_PAGE;
  if (p->Alignment > r->layout.align) r->layout.align = p->Alignment;
  return S_OK;
}

static uint32_t twinType(const GfxResource *r) {   // MTLTextureType raw values
  uint32_t a = r->td.slices > 1, ms = r->td.samples > 1;
  return r->td.dimension == 1 ? (a ? 1 : 0) : r->td.dimension == 3 ? 7 : ms ? (a ? 8 : 4) : a ? 3 : 2;
}
static int isTypelessDxgi(uint32_t f) {
  switch (f) {
  case 1: case 9: case 15: case 19: case 23: case 27: case 33: case 39:
  case 44: case 48: case 53: case 60: case 70: case 73: case 76: case 79:
  case 82: case 90: case 92: case 94: case 97: case 119: return 1;
  default: return 0;
  }
}
static void registerRaSurface(GfxDevice *d, GfxResource *r) {
  if (d && r->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
    if (r->tex) execTextureGameWrites(d->exec, r->tex);   // others may join its storage, or it theirs
    if (r->stencil) execTextureGameWrites(d->exec, r->stencil);
  }
  if (!d || !d->ra || r->ra_tex_id || r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return;
  XnRaPlacedKey key = {
    .va = r->va,
    .bytes = r->bytes ? r->bytes : MEM_PAGE,
    .width = (uint32_t)r->desc.Width,
    .height = r->desc.Height,
    .format = r->desc.Format,
    .layout = r->desc.Layout,
    .flags = r->desc.Flags,
    .depth = r->desc.DepthOrArraySize,
    .mips = r->desc.MipLevels,
    .dim = (uint8_t)r->desc.Dimension,
    .samples = (uint8_t)(r->desc.SampleDesc.Count ? r->desc.SampleDesc.Count : 1),
    .has_stencil = (uint8_t)(r->tf.stencil ? 1 : 0),
  };
  XnRaEffect fx[8];
  XnRaOut out = {0};
  // Register as lazy=1: RA owns rows, UAV tags, target pins, and placed cache,
  // while tex_store/exec_metal own the Metal texture allocation.
  uint8_t writable = (r->desc.Flags & 7u) != 0 ? 1u : 0u;
  if (xn_ra_create_texture(d->ra, &key, writable, 1, 0, fx, 8, &out) == XN_RA_OK) {
    r->ra_tex_id = out.tex_id;
    if (r->has_id) xn_ra_set_user_data(d->ra, r->ra_tex_id, r->id, 0);
    else if (r->tm_id) xn_ra_set_user_data(d->ra, r->ra_tex_id, XN_RA_TAG_TEXMEM | r->tm_id, 0);
  }
  xn_ra_out_free(&out);
  if (d->tm && r->has_id && writable) {
    d->tm->surface(d->tm->g, r->id, r->va, r->bytes);
    if (r->td.samples == 1) d->tm->made(d->tm->g, &r->td, r->va);
  }
}


// The Metal format of a resource's own twin. A typeless R32G32 (DXGI 15) resource that can be a UAV gets
// an RG32Uint twin on Apple9 so its R32G32_UINT UAV views carry ShaderAtomic (64-bit ulong texture atomics need
// RG32Uint storage; RG32Float/RG32Sint cannot hold ShaderAtomic). The texel bits are identical: float SRV/RTV views go
// through the PFV view path, copies by bits, clears by raw words of the backing format.
static uint32_t twinMetal(GfxDevice *d, const GfxResource *r) {
  if (r->desc.Format == 15u && (r->desc.Flags & 4u) && r->td.samples == 1 && r->tf.metal == 105u &&
      execSupportsAtomic64(d->exec))
    return 103u;
  return r->tf.metal;
}

// How many different (format, type, size, mips) textures have been made so far: what shared arrays would have to be made for.
static pthread_mutex_t g_class_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_class[1 << 14];
static uint32_t g_classes[2];   // read-only, writable
static void noteClass(const GfxResource *r, uint32_t metal, int wr) {
  uint64_t h = metal | (uint64_t)r->td.dimension << 16 | (uint64_t)r->td.levels << 24 | (uint64_t)r->td.samples << 32 | (uint64_t)!!wr << 40;
  h = (h * 0x9e3779b97f4a7c15ull) ^ ((uint64_t)r->td.width << 32 | (uint64_t)r->td.height << 12 | r->td.depth);
  h = (h ^ h >> 29) * 0xbf58476d1ce4e5b9ull;
  h = (h ^ h >> 32) | 1u;
  pthread_mutex_lock(&g_class_mu);
  uint32_t i = (uint32_t)(h >> 40) & 16383u;
  while (g_class[i] && g_class[i] != h) i = (i + 1) & 16383u;
  if (!g_class[i] && g_classes[0] + g_classes[1] < 12000u) { g_class[i] = h; g_classes[!!wr]++; }
  pthread_mutex_unlock(&g_class_mu);
}
void gfxTexClasses(uint32_t *read_only, uint32_t *writable) {
  pthread_mutex_lock(&g_class_mu);
  *read_only = g_classes[0]; *writable = g_classes[1];
  pthread_mutex_unlock(&g_class_mu);
}

// XNATIVE_MEMGATE=1, [LINEAR]: each linear texture that the GPU may write, as it was made: whether it lies on guest memory itself, and what
// speaks against it (TEX_LIN_REJ_*, tex.h; 0: nothing). flags: 1 colour target, 2 depth, 4 shaders write. The first 512.
static void linearMade(const GfxResource *r) {
  static _Atomic int on = -1; static _Atomic uint32_t told;
  if (!(r->desc.Flags & 7u) || r->layout.mode != 0 || r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return;
  if (on < 0) { const char *e = getenv("XNATIVE_MEMGATE"); on = e && (e[0] == '1' || e[0] == '3'); }
  if (!on || atomic_load_explicit(&told, memory_order_relaxed) >= 512u) return;
  const uint32_t n = atomic_fetch_add_explicit(&told, 1, memory_order_relaxed);
  if (n >= 512u) return;
  uint32_t metal = 0, why = 0;
  uint64_t pitch = 0, bytes = 0;
  const int ok = texLinearPlan(&r->td, r->va, &metal, &pitch, &bytes, &why);
  fprintf(stderr, "[LINEAR] n=%u on_guest=%d against=%u va=0x%llx bytes=%llu pitch=%llu dxgi=%u metal=%u %ux%ux%u dim=%u levels=%u slices=%u samples=%u flags=0x%x by_address=%d heap=%d\n",
          n + 1u, r->on_guest, ok ? 0u : why, (unsigned long long)r->va, (unsigned long long)r->bytes, (unsigned long long)pitch, (unsigned)r->desc.Format, r->tf.metal,
          r->td.width, r->td.height, r->td.depth, (unsigned)r->td.dimension, r->td.levels, r->td.slices, r->td.samples, (unsigned)r->desc.Flags, r->external_va != 0, r->heap != NULL);
}

// Scattered reads are slower on compressed textures. PixelFormatView disables lossless compression.
// Read-only volumes and flat images written only by compute shaders are made with it.
static int readScattered(const GfxResource *r) {
  const uint32_t f = r->desc.Flags;
  if (r->td.samples != 1 || r->tf.block_w > 1 || r->td.dimension == 1 || (f & 2u) || r->tf.depth || r->tf.stencil) return 0;
  return r->td.dimension == 3 ? !(f & 5u) : (f & 5u) == 4u;
}

static HRESULT makeTwin(GfxDevice *d, GfxResource *r, const char *where) {
  if (r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return S_OK;
  uint32_t f = r->desc.Flags;
  int wr = (f & 7) ? ((r->external_va || r->heap) ? 2 : 1) : 0;
  // MTLTextureUsage raw bits: read 1, write 2, render target 4, pixel-format view 16, atomic 32.
  // Extra usage flags can cost bandwidth, especially PixelFormatView on correlated color data.
  // - Read-only textures (f & 7 == 0): ShaderRead only (1u).
  // - Color RTs & Depth/Stencil targets without UAV (f & 3 && !(f & 4)): ShaderRead | RenderTarget (1u | 4u)
  //   sRGB<->UNORM pairs need no PFV. Other format views can upgrade on demand in
  //   execTextureViewTyped with a GPU-ordered copy and row patch.
  // - UAV-flagged textures (f & 4): omit eager ShaderWrite (2u),
  //   PixelFormatView (16u), and ShaderAtomic (32u). Creating a UAV descriptor in any heap
  //   requests write access via execTextureEnsureUsage. MetalFX can also request outputTextureUsage.
  //   Grant RenderTarget (4u) on full_color so ClearUnorderedAccessView uses hardware MTLLoadActionClear
  //   and RT twins aliasing this VA via texJoin reuse the same lossless Metal texture.
  // - BCn typeless textures (block_w > 1): fixed-rate block compressed (not AFBC), so grant PixelFormatView upfront.
  int is_srgb = r->tf.metal == 71u || r->tf.metal == 81u;
  int is_depth = r->tf.stencil || r->tf.metal == 250u || r->tf.metal == 252u || r->tf.metal == 260u;
  int is_packed16 = r->tf.metal >= 40u && r->tf.metal <= 43u;
  int need_pfv = r->tf.block_w > 1 && isTypelessDxgi(r->desc.Format);
  uint32_t pfv = need_pfv || readScattered(r) ? 16u : 0u;
  int full_color = !is_depth && !is_srgb && !is_packed16 && r->tf.block_w == 1 && r->td.samples == 1;
  uint32_t base_use = 1u | (f & 3 ? 4u : 0u) | pfv;
  uint32_t use = (full_color && (f & 4u)) ? (base_use | 4u) : base_use;
  // The coherence key is a guest layout and excludes attachment usage.
  // Never join a packed SRV to a promoted RT (or upgrade it in place).
  int packed4444 = r->desc.Format == 115u;
  uint32_t twin_fmt = twinMetal(d, r);
  noteClass(r, twin_fmt, wr);
  int join_refused = 0;
  if (r->td.samples == 1 && texJoin(d->tex, &r->td, r->va, wr, &r->id, &r->tex, &r->stencil) == TEX_OK) {
    uint32_t cur_use = execTextureUsage(r->tex);
    int compatible = (!packed4444 || (cur_use && !((cur_use ^ base_use) & 4u))) &&
                     !(twin_fmt == 103u && execTextureFormat(r->tex) == 105u); // never an RG32Float atomic UAV
    if (compatible && (!cur_use || (cur_use & base_use) == base_use || execTextureEnsureUsage(d->exec, r->tex, base_use))) {
      r->has_id = 1;
      gfx_uav_forget(&d->uav_levels, r->id);
      if (d->tm && !wr) {
        TexLayout l; char why[96];
        atomic_fetch_add_explicit(&g_xn_tm_joined[0], 1, memory_order_relaxed);
        if (texLayout(&r->td, &l, why) == TEX_OK) atomic_fetch_add_explicit(&g_xn_tm_joined[1], l.bytes, memory_order_relaxed);
      }
      registerRaSurface(d, r);
      return S_OK;
    }
    // Joined twin lacks required usage and could not upgrade — undo join and allocate fresh twin.
    texRemove(d->tex, r->id, 0);
    r->id = 0; r->tex = 0; r->stencil = 0;
    join_refused = 1;
    xnHuntCase(XN_HUNT_A23, r->va, r->desc.Format);
  }
  // A read-only texture on the bytes of a live target of the same desc has joined that target above.
  if (d->tm && !wr && r->td.samples == 1) {
    const ExecTextureDesc ro = {twin_fmt, twinType(r), r->td.width, r->td.height, r->td.depth, r->td.levels, r->td.slices, r->td.samples, use};
    if (d->tm->take(d->tm->g, &r->td, r->va, &ro, r->tf.stencil ? r->tf.metal_stencil : 0u, &r->tm_id, &r->tex, &r->stencil)) {
      registerRaSurface(d, r);
      return S_OK;
    }
  }
  // SharedLinear: a GPU-writable
  // linear 2D colour surface whose guest bytes one dense extent holds gets a texture made ON those bytes
  // (execTextureShared): no upload / export jobs, CPU faults wait only its producers. Not for depth / stencil / sRGB /
  // packed 16-bit / the RG32Uint atomic64 twin, MSAA, a refused join or packed 4444. Any refusal (layout, memory
  // placement, Metal) falls through to the private twin below. The fresh storage must be SharedLinear: a join of an
  // existing storage (or a refusal) gives the texture back.
  if (!join_refused && !packed4444 && wr && r->td.samples == 1 && !is_depth && !is_srgb && !is_packed16 &&
      twin_fmt == r->tf.metal && !r->tf.stencil && gfxSharedLinearOn(d)) {
    uint32_t metal = 0, lrej = 0;
    uint64_t pitch = 0, lbytes = 0;
    if (!texLinearPlan(&r->td, r->va, &metal, &pitch, &lbytes, &lrej) || metal != twin_fmt) {
      atomic_fetch_add_explicit(&d->sl_rej_tex, 1, memory_order_relaxed);
    } else if (use & ~execSharedLinUsage(twin_fmt)) {
      atomic_fetch_add_explicit(&d->sl_rej_usage, 1, memory_order_relaxed);
    } else {
      ExecTextureDesc st = {twin_fmt, 2u /* MTLTextureType2D */, r->td.width, r->td.height, 1, 1, 1, 1, use};
      uint32_t srej = 0;
      const ExecHandle h = execTextureShared(d->exec, &st, r->va, pitch, lbytes, &srej);
      if (h) {
        r->tex = h; r->stencil = 0;
        TexErr se = texAddOrJoinEx(d->tex, &r->td, r->va, &r->tex, &r->stencil, wr, TEX_ADD_SHARED_LINEAR, &r->id);
        if (se == TEX_OK && r->tex == h && texIsSharedLinear(d->tex, r->id)) {
          r->has_id = 1;
          gfx_uav_forget(&d->uav_levels, r->id);
          r->on_guest = 1;
          registerRaSurface(d, r);
          return S_OK;
        }
        if (se == TEX_OK) texRemove(d->tex, r->id, 0);
        execReleaseAfterQueued(d->exec, h);
        r->id = 0; r->tex = 0; r->stencil = 0;
        atomic_fetch_add_explicit(&d->sl_rej_join, 1, memory_order_relaxed);
      } else if (srej == EXEC_SL_REJ_MEM) {
        atomic_fetch_add_explicit(&d->sl_rej_mem, 1, memory_order_relaxed);
      } else {
        atomic_fetch_add_explicit(&d->sl_rej_mtl, 1, memory_order_relaxed);
      }
    }
  }
  ExecTextureDesc t = {twin_fmt, twinType(r), r->td.width, r->td.height, r->td.depth, r->td.levels, r->td.slices, r->td.samples, use};
  const int is_rt_alias_cand = (!r->tex && (r->external_va || r->heap) && wr && !join_refused &&
                                !packed4444 && r->va && r->bytes && ((t.usage & 4u) || is_depth));
  if (is_rt_alias_cand) {
    r->tex = execTexturePlaced(d->exec, &t, r->va, r->bytes, f);
    if (!r->tex && use != base_use) {
      t.usage = base_use;
      r->tex = execTexturePlaced(d->exec, &t, r->va, r->bytes, f);
    }
  }
  if (!r->tex && !(r->tex = execTexture(d->exec, &t)) && use != base_use) {
    t.usage = base_use;
    r->tex = execTexture(d->exec, &t);
  }
  if (!r->tex) return gfxRefuse(d, E_OUTOFMEMORY, where, "execTexture refused format %u", r->desc.Format);
  if (r->tf.stencil && r->tf.metal_stencil) {
    t.format = r->tf.metal_stencil; t.usage = 1u | 4u;
    if (!(r->stencil = execTexture(d->exec, &t))) { execReleaseAfterQueued(d->exec, r->tex); return gfxRefuse(d, E_OUTOFMEMORY, where, "execTexture refused stencil plane"); }
  }
  if (r->td.samples > 1) {
    static _Atomic uint32_t told;   // does the game make any?
    if (atomic_load_explicit(&told, memory_order_relaxed) < 4u) {
      const uint32_t n = atomic_fetch_add_explicit(&told, 1, memory_order_relaxed);
      if (n < 4u) fprintf(stderr, "[MS_TEXTURE] n=%u f3d=%llu samples=%u %ux%u slices=%u dxgi=%u metal=%u stencil=%d flags=0x%x bytes=%llu by_address=%d (the first 4 are named)\n", n + 1u, (unsigned long long)xnProf3dFrame(),
                          r->td.samples, r->td.width, r->td.height, r->td.slices, (unsigned)r->desc.Format, twin_fmt, r->stencil != 0, (unsigned)r->desc.Flags, (unsigned long long)r->bytes, r->external_va != 0);
    }
    registerRaSurface(d, r);
    return S_OK;
  }
  uint32_t req_tex = r->tex, req_st = r->stencil;
  TexErr e = (join_refused || packed4444)
      ? texAdd(d->tex, &r->td, r->va, r->tex, r->stencil, wr, &r->id)
      : texAddOrJoin(d->tex, &r->td, r->va, &r->tex, &r->stencil, wr, &r->id);
  if (e != TEX_OK) {
    execReleaseAfterQueued(d->exec, req_tex); if (req_st) execReleaseAfterQueued(d->exec, req_st);
    return gfxRefuse(d, e == TEX_E_FULL ? E_OUTOFMEMORY : E_INVALIDARG, where, "texAdd error %d", e);
  }
  if (r->tex != req_tex) {
    uint32_t cur_use = execTextureUsage(r->tex);
    int fmt_refused = twin_fmt == 103u && execTextureFormat(r->tex) == 105u; // keep our RG32Uint twin
    if (fmt_refused || (cur_use && (cur_use & base_use) != base_use && !execTextureEnsureUsage(d->exec, r->tex, base_use))) {
      texRemove(d->tex, r->id, 0);
      r->id = 0; r->tex = req_tex; r->stencil = req_st;
      e = texAdd(d->tex, &r->td, r->va, r->tex, r->stencil, wr, &r->id);
      if (e != TEX_OK) {
        execReleaseAfterQueued(d->exec, req_tex); if (req_st) execReleaseAfterQueued(d->exec, req_st);
        return gfxRefuse(d, e == TEX_E_FULL ? E_OUTOFMEMORY : E_INVALIDARG, where, "texAdd error %d", e);
      }
    } else {
      execReleaseAfterQueued(d->exec, req_tex);
      if (req_st && req_st != r->stencil) execReleaseAfterQueued(d->exec, req_st);
    }
  }
  r->has_id = 1;
  gfx_uav_forget(&d->uav_levels, r->id);
  registerRaSurface(d, r);
  return S_OK;
}
static HRESULT checkState(GfxDevice *d, const D3D12_HEAP_PROPERTIES *h, UINT flags, UINT state, const char *where) {
  if (h->Type < 1 || h->Type > 4) return gfxRefuse(d, E_INVALIDARG, where, "heap type %u", h->Type);
  if (flags & ~0xFCCu) return gfxRefuse(d, E_NOTIMPL, where, "heap flags %x", flags);
  if (h->CreationNodeMask > 1 || h->VisibleNodeMask > 1) return gfxRefuse(d, E_INVALIDARG, where, "node mask");
  if (!d->cfg.lazy_pso && h->Type == D3D12_HEAP_TYPE_UPLOAD && state != 0xAC3) return gfxRefuse(d, E_INVALIDARG, where, "UPLOAD resources start in GENERIC_READ");
  if (!d->cfg.lazy_pso && h->Type == D3D12_HEAP_TYPE_READBACK && state != D3D12_RESOURCE_STATE_COPY_DEST) return gfxRefuse(d, E_INVALIDARG, where, "READBACK resources start in COPY_DEST");
  return S_OK;
}
// Game recording: the texture the title created, with the guest bytes of every mip (XNREC_RES).
static void recordTexture(const GfxResource *r) {
  struct { XnrecRes h; XnrecResMip m[XNREC_RES_MIPS]; } rec = {0};
  const uint32_t nm = r->td.levels < XNREC_RES_MIPS ? r->td.levels : XNREC_RES_MIPS;
  TexSub s;
  rec.h = (XnrecRes){.va = r->va, .bytes = r->bytes, .serial = r->serial, .format = r->desc.Format, .width = r->td.width,
                     .height = r->td.height, .depth = r->td.depth, .levels = r->td.levels, .slices = r->td.slices,
                     .samples = r->td.samples, .flags = r->desc.Flags, .mode = r->layout.mode};
  for (; rec.h.nmip < nm && texSub(&r->td, &r->layout, 0, rec.h.nmip, &s) == TEX_OK; rec.h.nmip++)
    rec.m[rec.h.nmip] = (XnrecResMip){s.span_offset, s.span_bytes};
  if (r->td.slices > 1 && rec.h.nmip && texSub(&r->td, &r->layout, 0, r->td.levels, &s) == TEX_OK)
    rec.h.slice_stride = s.span_offset - rec.m[0].off;
  xnrecEmit(XNREC_RES, &rec, (uint32_t)(sizeof rec.h + rec.h.nmip * sizeof rec.m[0]));
}

static HRESULT finish(GfxDevice *d, GfxResource *r, REFIID id, void **out) {
  gfxLock(d); r->serial = ++d->serial; gfxUnlock(d);
  if (xnrecGameOn() && r->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) recordTexture(r);
  linearMade(r);
  gfxObjInit(&r->o, d, K_RESOURCE, &vt, resDestroy);
  return out ? gfxObjOut(&r->o, id, out) : (gfxRelease(r), S_FALSE);
}

HRESULT gfxCommitted(void *This, const D3D12_HEAP_PROPERTIES *hp, UINT hf, const D3D12_RESOURCE_DESC *p, UINT state, const D3D12_CLEAR_VALUE *cv, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateCommittedResource";
  GfxDevice *d = This;
  if (out) *out = NULL;
  if (!hp) return gfxRefuse(d, E_INVALIDARG, W, "null heap properties");
  HRESULT hr = checkState(d, hp, hf, state, W);
  GfxResource *r = hr == S_OK ? calloc(1, sizeof *r) : NULL;
  if (!r) return hr == S_OK ? E_OUTOFMEMORY : hr;
  r->props = *hp; r->heap_flags = hf;
  hr = describe(d, r, p, W);
  if (hr == S_OK) {
    uint64_t va_align = r->layout.align < MEM_PAGE ? MEM_PAGE : r->layout.align;
    r->bytes = (r->bytes + MEM_PAGE - 1) & ~(MEM_PAGE - 1);
    hr = gfxVaAlloc(d, r->bytes, va_align, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_RW, &r->va);
  }
  if (hr == S_OK && (hr = makeTwin(d, r, W)) != S_OK) gfxVaFree(d, r->va, r->bytes);
  if (hr != S_OK) { free(r); return hr; }
  return finish(d, r, id, out);
}

// heaps
static void heapDestroy(GfxObj *o) { GfxHeap *h = (GfxHeap *)o; texRetire(o->dev->tex, h->va, h->bytes); gfxVaFree(o->dev, h->va, h->bytes); free(h); }
static D3D12_HEAP_DESC *heapDesc(void *t, D3D12_HEAP_DESC *r) { *r = ((GfxHeap *)t)->desc; return r; }
static const ID3D12HeapVtbl hvt = {GFX_VT_CHILD, heapDesc};
HRESULT gfxHeapCreate(void *This, const D3D12_HEAP_DESC *p, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateHeap";
  GfxDevice *d = This;
  if (out) *out = NULL;
  if (!p || !p->SizeInBytes || (p->Alignment && p->Alignment != MEM_PAGE && p->Alignment != 4u << 20)) return gfxRefuse(d, E_INVALIDARG, W, "bad desc");
  if (p->Properties.Type < 1 || p->Properties.Type > 4) return gfxRefuse(d, E_INVALIDARG, W, "heap type %u", p->Properties.Type);
  if (p->Flags & ~0xFCCu) return gfxRefuse(d, E_NOTIMPL, W, "heap flags %x", p->Flags);
  GfxHeap *h = calloc(1, sizeof *h);
  if (!h) return E_OUTOFMEMORY;
  h->desc = *p; h->bytes = p->SizeInBytes;
  if (!h->desc.Alignment) h->desc.Alignment = MEM_PAGE;
  HRESULT hr = gfxVaAlloc(d, h->bytes, h->desc.Alignment, MEM_R | MEM_W | MEM_COHERENT | MEM_GPU_RW, &h->va);
  if (hr != S_OK) { free(h); return hr; }
  gfxObjInit(&h->o, d, K_HEAP, &hvt, heapDestroy);
  return out ? gfxObjOut(&h->o, id, out) : (gfxRelease(h), S_FALSE);
}
HRESULT gfxPlaced(void *This, void *heap, UINT64 off, const D3D12_RESOURCE_DESC *p, UINT state, const D3D12_CLEAR_VALUE *cv, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreatePlacedResource";
  GfxDevice *d = This; GfxHeap *h = gfxAs(heap, K_HEAP);
  if (out) *out = NULL;
  if (!h) return gfxRefuse(d, E_INVALIDARG, W, "bad heap");
  HRESULT hr = checkState(d, &h->desc.Properties, h->desc.Flags, state, W);
  if (hr != S_OK) return hr;
  GfxResource *r = calloc(1, sizeof *r);
  if (!r) return E_OUTOFMEMORY;
  r->props = h->desc.Properties; r->heap_flags = h->desc.Flags;
  hr = describe(d, r, p, W);
  uint32_t buf = r->desc.Dimension == 1, rt = r->desc.Flags & 3, deny = h->desc.Flags;
  if (hr == S_OK && ((buf && deny & 4) || (!buf && rt && deny & 0x40) || (!buf && !rt && deny & 0x80)))
    hr = gfxRefuse(d, E_INVALIDARG, W, "heap flags %x deny this resource", deny);
  if (hr == S_OK && (off > h->bytes || r->bytes > h->bytes - off || (h->va + off) % r->layout.align))
    hr = gfxRefuse(d, E_INVALIDARG, W, "offset %llu size %llu align %llu does not fit the heap", (unsigned long long)off,
                   (unsigned long long)r->bytes, (unsigned long long)r->layout.align);
  if (hr == S_OK) { r->va = h->va + off; hr = makeTwin(d, r, W); }
  if (hr != S_OK) { free(r); return hr; }
  if (!buf && rt) xnHuntCase(XN_HUNT_A27H, r->va, r->bytes);
  r->heap = h; gfxLifeAdd(&h->o);
  return finish(d, r, id, out);
}

HRESULT gfxCreatePlacedResourceAtVa(void *device, uint64_t gpu_va, const D3D12_RESOURCE_DESC *p,
                                    UINT state, const D3D12_CLEAR_VALUE *cv, REFIID id, void **out) {
  (void)state; (void)cv;
  static const char W[] = "ID3D12DeviceX::CreatePlacedResourceX";
  GfxDevice *d = gfxAs(device, K_DEVICE);
  if (out) *out = NULL;
  if (!d || !gpu_va || !p) return E_INVALIDARG;
  GfxResource *r = calloc(1, sizeof *r);
  if (!r) return E_OUTOFMEMORY;
  r->props = (D3D12_HEAP_PROPERTIES){D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1};
  r->external_va = 1;
  HRESULT hr = describe(d, r, p, W);
  xnPoolViewUseOf(XN_PV_PLACED, gpu_va, hr == S_OK ? r->bytes : 0);
  if (hr == S_OK) { r->va = gpu_va; hr = makeTwin(d, r, W); }
  if (hr != S_OK) { free(r); return hr; }
  return finish(d, r, id, out);
}

D3D12_RESOURCE_ALLOCATION_INFO *gfxAllocInfo(void *This, D3D12_RESOURCE_ALLOCATION_INFO *o, UINT mask, UINT n, const D3D12_RESOURCE_DESC *p) {
  static const char W[] = "ID3D12Device::GetResourceAllocationInfo";
  GfxDevice *d = This;
  o->SizeInBytes = 0; o->Alignment = d->cfg.lazy_pso ? 0 : MEM_PAGE;
  for (UINT i = 0; i < n; i++) {
    GfxResource r = {0};
    if (describe(d, &r, p ? &p[i] : NULL, W) != S_OK) { o->SizeInBytes = ~0ull; return o; }   // the API's documented error value
    uint64_t a = r.layout.align ? r.layout.align : 1u;
    if (a > o->Alignment) o->Alignment = a;
    o->SizeInBytes = ((o->SizeInBytes + a - 1) & ~(a - 1)) + r.bytes;
  }
  if (!o->Alignment) o->Alignment = MEM_PAGE;
  o->SizeInBytes = (o->SizeInBytes + o->Alignment - 1) & ~(o->Alignment - 1);
  return o;
}

void gfxFootprints(void *This, const D3D12_RESOURCE_DESC *p, UINT first, UINT n, UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *out, UINT *rows, UINT64 *rowb, UINT64 *total) {
  static const char W[] = "ID3D12Device::GetCopyableFootprints";
  GfxDevice *d = This;
  GfxResource r = {0};
  int ok = describe(d, &r, p, W) == S_OK;
  uint32_t layers = ok ? gfxLayers(&r) : 0, buf = ok && r.desc.Dimension == 1;
  uint32_t per = ok ? r.desc.MipLevels * layers : 0, count = buf ? 1 : per * (r.tf.stencil ? 2 : 1);
  if (ok && (first > count || n > count - first)) { gfxRefuse(d, E_INVALIDARG, W, "subresources %u+%u of %u", first, n, count); ok = 0; }
  if (!ok) {   // documented failure result: all ones
    if (out) memset(out, 0xff, n * sizeof *out);
    if (rows) memset(rows, 0xff, n * sizeof *rows);
    if (rowb) memset(rowb, 0xff, n * sizeof *rowb);
    if (total) *total = ~0ull;
    return;
  }
  uint64_t at = base, end = base;
  for (UINT i = 0; i < n; i++) {
    uint32_t s = first + i, l, w, h, z, bw = 1, bh = 1, fmt;
    uint64_t bytes, width;
    if (buf) { l = 0; w = 0; width = r.desc.Width; h = z = 1; bytes = 1; fmt = 0; }
    else {
      uint32_t plane = s / per;
      l = s % r.desc.MipLevels; w = gfxMip(r.td.width, l); h = gfxMip(r.td.height, l); z = gfxMip(r.td.depth, l);
      bw = r.tf.block_w; bh = r.tf.block_h;
      w = (w + bw - 1) / bw * bw; h = (h + bh - 1) / bh * bh; width = w;
      bytes = plane ? 1 : r.tf.depth && r.tf.stencil ? 4 : r.tf.bytes;
      fmt = plane ? DXGI_FORMAT_R8_TYPELESS : r.tf.depth && r.tf.stencil ? DXGI_FORMAT_R32_TYPELESS : r.desc.Format;
    }
    uint64_t row = width / bw * bytes, pitch = (row + 255) & ~255ull, nrow = h / bh;
    at = (at + 511) & ~511ull;
    if (out) out[i] = (D3D12_PLACED_SUBRESOURCE_FOOTPRINT){at, {fmt, (uint32_t)width, h, z, (uint32_t)pitch}};
    if (rows) rows[i] = (uint32_t)nrow;
    if (rowb) rowb[i] = row;
    end = at + pitch * (nrow * z - 1) + row;
    at += pitch * nrow * z;
  }
  if (total) *total = end - base;
}

ExecHandle gfxResourceTex(void *resource, uint32_t *out_w, uint32_t *out_h, uint32_t *out_dxgi_fmt) {
  GfxResource *r = gfxAs(resource, K_RESOURCE);
  if (!r || !r->tex) return 0;
  if (out_w) *out_w = (uint32_t)r->desc.Width;
  if (out_h) *out_h = r->desc.Height;
  if (out_dxgi_fmt) *out_dxgi_fmt = r->desc.Format;
  return r->tex;
}
static void emit_res_sync_cb(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  execConvertMaintUpload((Exec *)ctx, jobs, n); // signalless upload scope
}
static void emit_res_sync_revive_cb(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  execConvertMaintRevive((Exec *)ctx, jobs, n); // priority RO revive upload ahead of queued draws
}
void gfxResourceReviveMips(void *resource, uint32_t mip_mask) {
  GfxResource *r = gfxAs(resource, K_RESOURCE);
  if (r && r->tm_id && r->o.dev && r->o.dev->tm) r->o.dev->tm->home(r->o.dev->tm->g, r->tm_id, mip_mask & 0xffffu);   // as texRevive below
  // Queue lazy / read-only (including placement-sparse BC1-BC7 with lazy==0) revive uploads at
  // priority on MAINT without premature CPU-side execTextureMaterialize() so t_jobs_live()
  // atomically runs materialize_lazy / sparse_ensure_mapped -> upload -> point -> patchViewRows
  // ahead of queued non-map draws.
  // texRevive runs unconditionally (safe under the held pin for RO and RW alike), while
  // texSyncOneMipsCause restricts RO/lazy uploads to the viewed mip_mask (UINT32_MAX for UAV/full).
  if (r && r->has_id && r->o.dev && r->o.dev->tex) {
    texRevive(r->o.dev->tex, r->id);
    if (r->tex && r->o.dev->exec) {
      const int ro_tex = !(r->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
      const int lazy = execTextureIsLazy(r->tex);
      if (ro_tex || lazy) {
        uint32_t nj = texSyncOneMipsCause(r->o.dev->tex, r->id, mip_mask, TEX_REVIVE_BRIDGE,
                                          ro_tex ? emit_res_sync_revive_cb : emit_res_sync_cb, r->o.dev->exec);
        if (!nj && ro_tex) (void)execBoostMaintUploadForTex(r->o.dev->exec, r->tex);
      }
    }
  }
}
void gfxResourceReviveSrv(void *resource, const D3D12_SHADER_RESOURCE_VIEW_DESC *srv_desc) {
  GfxResource *r = gfxAs(resource, K_RESOURCE);
  const uint32_t mip_mask = (r && (r->has_id || r->tm_id) && r->tex) ? gfxSrvMipMaskPre(r, srv_desc) : UINT32_MAX;
  gfxResourceReviveMips(resource, mip_mask);
}
void gfxResourceRevive(void *resource) {
  GfxResource *r = gfxAs(resource, K_RESOURCE);
  if (r && r->tm_id && r->o.dev && r->o.dev->tm) {   // a plane of a present: no descriptor names it, so it is named and converted here
    const XnTmOps *tm = r->o.dev->tm;
    atomic_fetch_add_explicit(&g_xn_tm_events[XN_TM_PLANES], 1, memory_order_relaxed);
    tm->hold(tm->g, &r->tm_id, 1);
    tm->sync(tm->g);
    tm->let_go(tm->g, &r->tm_id, 1);
    return;
  }
  gfxResourceReviveMips(resource, UINT32_MAX);
}
uint64_t gfxResourceRaId(void *resource) {
  GfxResource *r = gfxAs(resource, K_RESOURCE);
  return r ? r->ra_tex_id : 0ull;
}
