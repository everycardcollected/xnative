// Descriptor heaps, native V# / self-validating image and sampler words, lifetime of the interned view rows.
//
// - CBV_SRV_UAV and SAMPLER heaps hold NO per-slot shadow array (`h->slots == NULL`); guest memory is
//   the sole descriptor store and CopyDescriptors* is a direct guest memory copy.
// - RTV and DSV heaps keep a small CPU-only `h->slots` table for target metadata and RA pins.
// - Image view rows are content-interned by (surface, view content) inside Rust ResourceAuthority (`d->ra`)
//   and live until the resource/placement dies (`gfxRowsForgetLocked`); `execRowReleaseAfterQueuedGen`
//   retires rows in GPU order. Samplers are interned permanently for device lifetime.
#pragma clang diagnostic ignored "-Wunused-parameter"
#include <stdio.h>
#include "gfx_internal.h"
#include "xn_alarm.h"
#include "xn_pool_view.h"
#include "exec_dev.h"
#include "xn_mc2rec.h"
#include "xn_prof.h"

void gfxImageWords(uint32_t w[8], uint32_t row, uint32_t gen, uint32_t word1, uint32_t word2, uint32_t word3) {
  w[0] = XN_DESC_IMAGE_W0; w[1] = word1; w[2] = word2; w[3] = word3;
  w[4] = row; w[5] = gen; w[6] = ~row; w[7] = XN_DESC_IMAGE_W7;
}
void gfxSamplerWords(uint32_t w[4], uint32_t row) {
  uint32_t rk = (uint32_t)XN_DESC_SAMPLER_TAG << 24 | row;
  w[0] = rk; w[1] = ~rk; w[2] = 0; w[3] = XN_DESC_SAMPLER_W3;
}

// DXGI -> RDNA2 unified format (public AMD RDNA2 ISA numbering). 0 = no encoding.
static uint32_t rdnaFormat(uint32_t f) {
  static const uint8_t t[128] = {
    [2] = 77, [3] = 75, [4] = 76, [6] = 74, [7] = 72, [8] = 73, [10] = 71, [11] = 65, [12] = 69, [13] = 66, [14] = 70,
    [16] = 64, [17] = 62, [18] = 63, [20] = 22, [21] = 22, [22] = 5, [24] = 50, [25] = 54, [26] = 36,
    [28] = 56, [29] = 130, [30] = 60, [31] = 57, [32] = 61, [34] = 29, [35] = 23, [36] = 27, [37] = 24, [38] = 28,
    [40] = 22, [41] = 22, [42] = 20, [43] = 21, [49] = 14, [50] = 18, [51] = 15, [52] = 19,
    [54] = 13, [55] = 7, [56] = 7, [57] = 11, [58] = 8, [59] = 12, [61] = 1, [62] = 5, [63] = 2, [64] = 6, [65] = 1, [67] = 132,
    [71] = 169, [72] = 170, [74] = 171, [75] = 172, [77] = 173, [78] = 174, [80] = 175, [81] = 176, [83] = 177, [84] = 178,
    [85] = 133, [86] = 134, [87] = 56, [88] = 56, [89] = 50, [91] = 130, [93] = 130, [95] = 179, [96] = 180, [98] = 181, [99] = 182,
    [115] = 136, [118] = 7, [119] = 7, [120] = 5};
  return f < 128 ? t[f] : 0;
}
// Element bytes for typed buffer views; 0 = not a buffer format.
uint32_t gfxElementBytes(uint32_t f) {
  if (f >= 2 && f <= 4) return 16;
  if (f >= 6 && f <= 8) return 12;
  if ((f >= 10 && f <= 14) || (f >= 16 && f <= 18)) return 8;
  if ((f >= 24 && f <= 26) || (f >= 28 && f <= 32) || (f >= 34 && f <= 38) || (f >= 41 && f <= 43)) return 4;
  if ((f >= 49 && f <= 52) || f == 54 || (f >= 56 && f <= 59)) return 2;
  if (f >= 61 && f <= 65) return 1;
  return f == 87 || f == 88 ? 4 : 0;
}
static uint32_t swizzle(uint32_t map) {     // D3D12 3-bit selectors -> RDNA dst_sel
  static const uint8_t sel[8] = {4, 5, 6, 7, 0, 1, 0, 0};
  uint32_t r = 0;
  for (int i = 0; i < 4; i++) r |= (uint32_t)sel[map >> (3 * i) & 7] << (3 * i);
  return r;
}
static uint32_t formatSwizzle(uint32_t dxgi, uint32_t map) {  // formats whose memory order is not RGBA
  uint32_t s = swizzle(map), r = 0, sel[4];
  for (int i = 0; i < 4; i++) sel[i] = s >> (3 * i) & 7;
  for (int i = 0; i < 4; i++) {
    uint32_t c = sel[i];
    if ((dxgi == 87 || dxgi == 88 || dxgi == 91 || dxgi == 93) && (c == 4 || c == 6)) c = 10 - c;
    if ((dxgi == 88 || dxgi == 93) && c == 7) c = 1;
    if (dxgi == 65) c = c == 7 ? 4 : c == 1 ? 1 : 0;
    if (dxgi == 22 || dxgi == 47 || dxgi == 120) c = c == 5 ? 4 : (c == 7 || c == 1) ? 1 : 0;
    r |= c << (3 * i);
  }
  return r;
}

int gfxBufferWords(uint32_t w[4], uint64_t va, uint32_t stride, uint32_t records, uint32_t dxgi, int raw, uint32_t map) {
  uint32_t fmt = raw || dxgi == 0 ? 20 : rdnaFormat(dxgi);   // raw/structured read as 32_UINT
  if (!fmt || fmt >= 128 || stride > 0x3fff || va >> 48) return 0;
  xnPoolViewUseOf(XN_PV_DESC, va, (uint64_t)records * (stride ? stride : 1));
  w[0] = (uint32_t)va;
  w[1] = (uint32_t)(va >> 32) | stride << 16;
  w[2] = records;
  w[3] = formatSwizzle(dxgi, map) | fmt << 12 | 1u << 24 | (raw ? 3u : 1u) << 28;  // resource level, OOB select
  return 1;
}

// Validate a 32-byte buffer UAV descriptor's native RDNA2 V# (w[0..3]) and internal metadata (w[4..7])
// together against canonical raw, structured, and typed encoder rules (matching memory.metal 14-bit stride).
int gfxDecodeBufUavDesc(const uint32_t w[8], uint64_t res_va, uint64_t res_bytes,
                        uint32_t *dxgi_fmt, uint32_t *raw, uint32_t *stride,
                        uint32_t *res_serial, uint64_t *va, uint64_t *bytes) {
  if (w[4] != XN_DESC_BUFUAV_W4) return 0;
  if (w[7] != gfxBufUavChecksum(w)) return 0;
  if ((w[5] >> 18) != 0u) return 0;             // unknown metadata bits
  if ((w[1] >> 30) != 0u) return 0;             // bits above 14-bit stride must be 0
  uint32_t fmt = w[5] & 0xffffu;
  uint32_t is_raw = (w[5] >> 16) & 1u;
  uint32_t is_str = (w[5] >> 17) & 1u;
  if (is_raw && is_str) return 0;
  uint32_t el = (w[1] >> 16) & 0x3fffu;         // 14-bit stride, as in memory.metal
  uint64_t bva = (uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32);
  uint32_t align_el = 0u;
  uint64_t bbytes = 0u;
  if (is_raw) {
    if (fmt != DXGI_FORMAT_R32_TYPELESS || el != 0u || (w[2] & 3u) != 0u) return 0;
    align_el = 4u;
    bbytes = (uint64_t)w[2];
  } else if (is_str) {
    if (fmt != 0u || el == 0u) return 0;
    align_el = el;
    bbytes = (uint64_t)w[2] * (uint64_t)el;
  } else {
    uint32_t fmt_el = gfxElementBytes(fmt);
    if (!fmt || !fmt_el || el != fmt_el) return 0;
    align_el = fmt_el;
    bbytes = (uint64_t)w[2] * (uint64_t)el;
  }
  uint32_t expect[4] = {0};
  if (!gfxBufferWords(expect, bva, is_raw ? 0u : el, w[2], (is_raw || is_str) ? 0u : fmt, (int)is_raw,
                      D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING))
    return 0;
  if (memcmp(w, expect, 16) != 0) return 0;
  if (bva < res_va) return 0;
  uint64_t off = bva - res_va;
  if (off > res_bytes || bbytes > res_bytes - off) return 0;
  if ((off % align_el) != 0u) return 0;
  *dxgi_fmt = fmt;
  *raw = is_raw;
  *stride = is_str ? el : 0u;
  *res_serial = w[6];
  *va = bva;
  *bytes = bbytes;
  return 1;
}

uint32_t gfxStride(uint32_t type) { return type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 16 : type <= D3D12_DESCRIPTOR_HEAP_TYPE_DSV ? 32 : 0; }

// rows (kept by Rust's Resource Authority d->ra)
static void uavListAdd(GfxDevice *d, GfxResource *r) {
  if (r->in_uav_list) return;
  r->uav_prev = NULL; r->uav_next = d->uav_res;
  if (d->uav_res) d->uav_res->uav_prev = r;
  d->uav_res = r; r->in_uav_list = 1;
}
static void uavListDel(GfxDevice *d, GfxResource *r) {
  if (!r->in_uav_list) return;
  if (r->uav_prev) r->uav_prev->uav_next = r->uav_next; else d->uav_res = r->uav_next;
  if (r->uav_next) r->uav_next->uav_prev = r->uav_prev;
  r->uav_prev = r->uav_next = NULL; r->in_uav_list = 0;
}
// row_uav[row] bit flags: bit 0 = UAV row, bit 1 = requests ShaderAtomic, bit 2 = stencil plane.
enum { ROW_UAV_BIT = 1u, ROW_UAV_ATOMIC = 2u, ROW_UAV_STENCIL = 4u };

// A UAV requires write access before publication, even in a CPU heap (the
// guest can memcpy the descriptor). On ordinary 2D color textures let
// execTextureViewTyped decide whether the actual storage needs a format
// reinterpretation. Keep PFV for read-through's independent uint views.
// XNATIVE_MSC_STATS (any value) enables gfx-side atomic UAV diagnostics.
static int gfxMscStats(void) {
  static int v = -1;
  if (v < 0) v = getenv("XNATIVE_MSC_STATS") != NULL;
  return v;
}

static uint32_t uavUsage(const GfxDevice *d, const GfxResource *r, int atomic_tex) {
  int color2d = r->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && !r->tf.depth && !r->tf.stencil;
  int pfv = !color2d || atomic_tex || xnReadthroughFlag();
  return 2u | (pfv ? 16u : 0u) | (atomic_tex ? 32u : 0u);
}

static void ensureUavRowUsageLocked(GfxDevice *d, uint32_t row) {
  if (!row || row >= d->cfg.view_rows) return;
  uint8_t flags = d->row_uav[row];
  if (!(flags & ROW_UAV_BIT)) return;
  GfxResource *r = d->row_res[row];
  if (!r) return;
  ExecHandle base_h = ((flags & ROW_UAV_STENCIL) && r->stencil) ? r->stencil : r->tex;
  if (!base_h) return;
  uint32_t need = uavUsage(d, r, flags & ROW_UAV_ATOMIC);
  if ((execTextureUsage(base_h) & need) != need) {
    if (!execTextureEnsureUsage(d->exec, base_h, need)) {
      gfxFault(d, "device-lost", "ensureUavRowUsage", "execTextureEnsureUsage failed for row=%u base=%u", row, base_h);
    }
  }
}

static void applyRaRowEffects(GfxDevice *d, const XnRaOut *out) {
  for (uint32_t i = 0; i < out->n_effects; i++) {
    const XnRaEffect *fx = &out->effects[i];
    if (fx->kind == XN_RA_FX_CLEAR_ROW) {
      uint32_t r = fx->u32_a, gen = fx->u32_b;
      if (r && r < d->cfg.view_rows) {
        GfxResource *res = d->row_res[r];
        uint8_t was_uav = d->row_uav[r];
        d->row_res[r] = NULL;
        d->row_uav[r] = 0;
        memset(&d->row_meta[r], 0, sizeof d->row_meta[r]);
        if ((was_uav & ROW_UAV_BIT) && res && res->uav_rows && --res->uav_rows == 0) uavListDel(d, res);
      }
      // Leave VIEWS[r] intact while queued GPU work drains; Exec's t_row clears it on retire
      // and notifies RA via onExecRowFreed so in-flight draws/copies never hit a premature dummy.
      // If execute() is currently between gfxUnlock and submit(), defer execRowReleaseAfterQueuedGen
      // until after execute() submits its streams so its tickets are included in the retire fence.
      if (d->exec_submitting) {
        if (d->ndefer_rows == d->cap_defer_rows) {
          uint32_t ncap = d->cap_defer_rows ? d->cap_defer_rows * 2u : 64u;
          void *nb = realloc(d->defer_rows, ncap * sizeof *d->defer_rows);
          if (!nb) abort();
          d->defer_rows = nb;
          d->cap_defer_rows = ncap;
        }
        d->defer_rows[d->ndefer_rows].row = r;
        d->defer_rows[d->ndefer_rows].gen = gen;
        d->ndefer_rows++;
      } else {
        execRowReleaseAfterQueuedGen(d->exec, r, gen);
      }
    }
  }
}
void gfxRowsForgetLocked(GfxDevice *d, GfxResource *res) {
  if (d->ra && res->ra_tex_id) {
    XnRaEffect fx[32];
    XnRaOut out = {0};
    if (xn_ra_release_texture(d->ra, res->ra_tex_id, fx, 32, &out) == XN_RA_OK) applyRaRowEffects(d, &out);
    xn_ra_out_free(&out);
    res->ra_tex_id = 0;
  }
  if (res->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
    for (GfxDHeap *h = d->dheaps; h; h = h->dh_next) {
      if ((h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) || !h->slots) continue;
      for (uint32_t i = 0; i < h->desc.NumDescriptors; i++) if (h->slots[i].res == res) memset(&h->slots[i], 0, sizeof h->slots[i]);
    }
  }
}

// sampler rows (permanently interned by native 16 B words; never dropped/reused)
HRESULT gfxSampInternRun(GfxDevice *d, const uint32_t (*words)[4], uint32_t n, uint32_t *first, const char *where) {
  if (!n) { *first = 0; return S_OK; }
  if (n >= d->cfg.sampler_rows) return gfxRefuse(d, E_OUTOFMEMORY, where, "all %u sampler rows are in use", d->cfg.sampler_rows);
  // 1. Scan existing permanent live non-reserved rows for an exact contiguous match of length n.
  uint32_t max_start = d->cfg.sampler_rows - n;
  for (uint32_t start = 1; start <= max_start; start++) {
    int match = 1;
    for (uint32_t k = 0; k < n; k++) {
      const GfxSamp *sp = &d->samps[start + k];
      if (!sp->live || sp->reserved || memcmp(sp->words, words[k], 16) != 0) { match = 0; break; }
    }
    if (match) { *first = start; return S_OK; }
  }
  // 2. Allocate the first contiguous free run of length n and install via execSamplerRow.
  uint32_t run = 0, run_start = 0;
  for (uint32_t r = 1; r < d->cfg.sampler_rows; r++) {
    run = d->samps[r].live ? 0 : run + 1;
    if (run == n) { run_start = r - n + 1; break; }
  }
  if (!run_start) return gfxRefuse(d, E_OUTOFMEMORY, where, "all %u sampler rows are in use", d->cfg.sampler_rows);
  for (uint32_t k = 0; k < n; k++) {
    char why[96] = "";
    if (execSamplerRow(d->exec, run_start + k, words[k], why) != EXEC_OK) {
      // Roll back C bookkeeping for rows allocated in this call only.
      for (uint32_t j = 0; j < k; j++) memset(&d->samps[run_start + j], 0, sizeof d->samps[run_start + j]);
      return gfxRefuse(d, E_INVALIDARG, where, "execSamplerRow: %s", why);
    }
    d->samps[run_start + k].live = 1;
    d->samps[run_start + k].reserved = 0;
    memcpy(d->samps[run_start + k].words, words[k], 16);
  }
  *first = run_start;
  return S_OK;
}

// heaps
static void dheapDestroy(GfxObj *o) {
  GfxDHeap *h = (GfxDHeap *)o; GfxDevice *d = o->dev;
  if ((h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || h->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) && h->slots) {
    gfxLock(d);
    for (uint32_t i = 0; i < h->desc.NumDescriptors; i++) {
      GfxSlot *s = &h->slots[i];
      if ((s->kind == SLOT_RTV || s->kind == SLOT_DSV) && s->res && s->res->ra_tex_id && d->ra)
        xn_ra_unpin_target(d->ra, s->res->ra_tex_id);
    }
    gfxUnlock(d);
  }
  if (atomic_load_explicit(&d->late_n, memory_order_acquire)) { gfxLock(d); gfxLateOverLocked(d, h->va, h->bytes); gfxUnlock(d); }
  if (!h->external_va) gfxVaFree(d, h->va, h->bytes);
  free(h->slots); free(h);
}
static D3D12_DESCRIPTOR_HEAP_DESC *dhDesc(void *t, D3D12_DESCRIPTOR_HEAP_DESC *r) { *r = ((GfxDHeap *)t)->desc; return r; }
static D3D12_CPU_DESCRIPTOR_HANDLE *dhCpu(void *t, D3D12_CPU_DESCRIPTOR_HANDLE *r) { r->ptr = ((GfxDHeap *)t)->va; return r; }
static D3D12_GPU_DESCRIPTOR_HANDLE *dhGpu(void *t, D3D12_GPU_DESCRIPTOR_HANDLE *r) {
  GfxDHeap *h = t;
  r->ptr = h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE ? h->va : 0;
  return r;
}
static const ID3D12DescriptorHeapVtbl vt = {GFX_VT_CHILD, dhDesc, dhCpu, dhGpu};

HRESULT gfxCreateDescHeapAtVa(void *dev_ptr, const D3D12_DESCRIPTOR_HEAP_DESC *p, uint64_t external_va, REFIID id, void **out) {
  static const char W[] = "ID3D12Device::CreateDescriptorHeap";
  GfxDevice *d = (GfxDevice *)dev_ptr;
  if (!out) return S_FALSE;
  *out = NULL;
  if (!p || p->Type > D3D12_DESCRIPTOR_HEAP_TYPE_DSV || !p->NumDescriptors || p->NumDescriptors > 1u << 24 || p->Flags & ~1u || p->NodeMask > 1)
    return gfxRefuse(d, E_INVALIDARG, W, "bad desc");
  if (p->Flags && p->Type >= D3D12_DESCRIPTOR_HEAP_TYPE_RTV) return gfxRefuse(d, E_INVALIDARG, W, "shader-visible RTV/DSV heap");
  GfxDHeap *h = calloc(1, sizeof *h);
  if (!h) return E_OUTOFMEMORY;
  h->desc = *p; h->stride = gfxStride(p->Type); h->bytes = (uint64_t)h->stride * p->NumDescriptors;
  // ONLY CPU-only RTV/DSV heaps keep a shadow slot table; CBV_SRV_UAV and SAMPLER
  // heaps store descriptors solely in guest memory (a shadow would cost >100 MB per bindless heap).
  if (p->Type >= D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
    h->slots = calloc(p->NumDescriptors, sizeof *h->slots);
    if (!h->slots) { free(h); return E_OUTOFMEMORY; }
  }
  if (external_va) {
    h->va = external_va;
    h->external_va = 1;
  } else {
    // Co-locate shader-visible view & sampler heaps inside the same 4 GiB band [MEM_LO + 64 KiB, MEM_LO + 4 GiB)
    // so 32-bit FSSM rt=5/6 descriptor table bases share addr_hi[0] and NEVER have low-32 == 0 (NULL).
    HRESULT hr = (p->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
                     ? gfxVaAllocInBand(d, h->bytes, MEM_PAGE, MEM_R | MEM_W | MEM_GPU_R, MEM_LO + MEM_PAGE, MEM_LO + (1ull << 32), &h->va)
                     : gfxVaAlloc(d, h->bytes, MEM_PAGE, MEM_R | MEM_W | MEM_GPU_R, &h->va);
    if (hr != S_OK) { free(h->slots); free(h); return hr; }
  }
  gfxObjInit(&h->o, d, K_DHEAP, &vt, dheapDestroy);
  // Recording only: its descriptor writes from now on are the heap's descriptors.
  if (xnrecOn() && p->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && (p->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
    xnrecDescHeap(h->va, p->NumDescriptors);
  return gfxObjOut(&h->o, id, out);
}

HRESULT gfxCreateDescHeap(GfxDevice *d, const D3D12_DESCRIPTOR_HEAP_DESC *p, REFIID id, void **out) {
  return gfxCreateDescHeapAtVa(d, p, 0, id, out);
}

static inline int heapIndex(const GfxDHeap *h, uint64_t ptr, uint32_t *index) {
  uint64_t off = ptr - h->va;
  if (off & (h->stride - 1u)) return 0;
  if (index) *index = (uint32_t)(off >> (h->stride == 16u ? 4u : 5u));
  return 1;
}

GfxDHeap *gfxHeapAt(GfxDevice *d, uint64_t ptr, uint32_t *index) {
  for (GfxDHeap *h = d->dheaps; h; h = h->dh_next) {
    if (ptr < h->va || ptr >= h->va + h->bytes) continue;
    if (!heapIndex(h, ptr, index)) return NULL;
    if (h->dh_prev && !h->external_va) {
      h->dh_prev->dh_next = h->dh_next;
      if (h->dh_next) h->dh_next->dh_prev = h->dh_prev;
      h->dh_prev = NULL;
      h->dh_next = d->dheaps;
      d->dheaps->dh_prev = h;
      d->dheaps = h;
    }
    return h;
  }
  return NULL;
}

static inline GfxDHeap *gfxHeapAtHint(GfxDevice *d, uint64_t ptr, GfxDHeap **hint, uint32_t *index) {
  GfxDHeap *h = *hint;
  if (h && ptr >= h->va && ptr < h->va + h->bytes) return heapIndex(h, ptr, index) ? h : NULL;
  h = gfxHeapAt(d, ptr, index);
  *hint = h;
  return h;
}

GfxSlot *gfxSlotAt(GfxDevice *d, uint64_t ptr, GfxDHeap **heap, uint32_t *index) {
  uint32_t idx = 0;
  GfxDHeap *h = gfxHeapAt(d, ptr, &idx);
  if (!h || !h->slots) return NULL;
  if (heap) *heap = h;
  if (index) *index = idx;
  return &h->slots[idx];
}

static int destHeap(GfxDevice *d, D3D12_CPU_DESCRIPTOR_HANDLE at, uint32_t type, const char *where, GfxDHeap **heap, uint32_t *index) {
  uint32_t idx = 0;
  GfxDHeap *h = gfxHeapAt(d, at.ptr, &idx);
  if (!h || h->desc.Type != type) {
    gfxFault(d, "descriptor", where, "handle %llx is outside every heap of type %u", (unsigned long long)at.ptr, type);
    return 0;
  }
  *heap = h;
  *index = idx;
  return 1;
}

// Every descriptor write is announced to the texture memory owner first, under the same gfxLock.
static inline void tmName(GfxDevice *d, const GfxDHeap *h, const uint32_t *w, uint32_t n) {
  if (d->tm && h->stride == 32u) (void)d->tm->name(d->tm->g, w, n | (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE ? 0 : XN_TM_NAME_UNSEEN));
}
// The n bytes of slots at va are written now: what was to go in there later (lateAdd) is out of date.
static int lateIn(const GfxDevice *d, uint64_t va, uint64_t bytes) {
  uint32_t in = 0;
  for (uint32_t i = 0, n = atomic_load_explicit(&d->late_n, memory_order_relaxed); i < n; i++) in |= d->late_va[i] - va < bytes;
  return (int)in;
}
static inline void lateOver(GfxDevice *d, uint64_t va, uint64_t bytes) {
  if (__builtin_expect(atomic_load_explicit(&d->late_n, memory_order_relaxed) != 0u, 0) && lateIn(d, va, bytes)) gfxLateOverLocked(d, va, bytes);
}
static void writeDescWords(GfxDevice *d, const GfxDHeap *h, uint32_t idx, const uint32_t *w, const char *where) {
  lateOver(d, h->va + (uint64_t)idx * h->stride, h->stride);
  tmName(d, h, w, 1u);
  if (!gfxGuestWrite(d, h->va + (uint64_t)idx * h->stride, w, h->stride))
    gfxFault(d, "descriptor", where, "descriptor memory is not writable");
}

static GfxSlot *destTarget(GfxDevice *d, D3D12_CPU_DESCRIPTOR_HANDLE at, uint32_t type, const char *where, GfxDHeap **heap) {
  GfxDHeap *h = NULL;
  GfxSlot *s = gfxSlotAt(d, at.ptr, &h, NULL);
  if (!s || h->desc.Type != type) {
    gfxFault(d, "descriptor", where, "handle %llx is outside every heap of type %u", (unsigned long long)at.ptr, type);
    return NULL;
  }
  *heap = h;
  return s;
}
static inline void targetDropOnly(GfxDevice *d, const GfxSlot *s) {
  if ((s->kind == SLOT_RTV || s->kind == SLOT_DSV) && s->res && s->res->ra_tex_id && d->ra)
    xn_ra_unpin_target(d->ra, s->res->ra_tex_id);
}
static inline int targetSameRef(const GfxSlot *a, const GfxSlot *b) {
  if (a->kind != b->kind) return 0;
  if (a->kind == SLOT_RTV || a->kind == SLOT_DSV)
    return a->res != NULL && a->res == b->res && a->res_serial == b->res_serial && a->res->ra_tex_id != 0;
  return 0;
}
static void putTarget(GfxDevice *d, GfxDHeap *h, GfxSlot *s, GfxSlot n, const char *where) {
  targetDropOnly(d, s);
  if (!gfxGuestWrite(d, h->va + (uint64_t)(s - h->slots) * h->stride, n.w, h->stride))
    gfxFault(d, "descriptor", where, "descriptor memory is not writable");
  *s = n;
}

// CBV / SRV / UAV
// A buffer descriptor is just 32 guest bytes. Like CopyDescriptors, its
// caller owns the heap for the duration of the call. Cache only immutable
// bounds, never a heap pointer. Overlapping external heaps must continue
// through gfxHeapAt because its search order can change on a lookup.
typedef struct { uint64_t generation, va, bytes; int visible; } BufferRange;
static _Thread_local BufferRange buffer_ranges[8];
static _Thread_local unsigned next_buffer_range;

static void rememberBufferRange(GfxDevice *d, const GfxDHeap *h) {
  for (GfxDHeap *other = d->dheaps; other; other = other->dh_next)
    if (other != h && (other->va - h->va < h->bytes || h->va - other->va < other->bytes)) return;
  buffer_ranges[next_buffer_range++ % 8] = (BufferRange){
    atomic_load_explicit(&d->heap_generation, memory_order_relaxed), h->va,
    (uint64_t)h->desc.NumDescriptors * h->stride, !!(h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
  };
}

static const BufferRange *bufferRange(uint64_t gen, uint64_t ptr) {
  for (unsigned i = 0; i < 8; ++i) {
    const BufferRange *r = &buffer_ranges[(next_buffer_range - i - 1) % 8];
    uint64_t off = ptr - r->va;
    if (r->generation == gen && off < r->bytes && !(off & 31u)) return r;
  }
  return NULL;
}

static int bufferDestination(GfxDevice *d, D3D12_CPU_DESCRIPTOR_HANDLE at, const char *where) {
  if (bufferRange(atomic_load_explicit(&d->heap_generation, memory_order_acquire), at.ptr)) return 1;
  gfxLock(d);
  GfxDHeap *h;
  uint32_t index;
  int ok = destHeap(d, at, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, where, &h, &index);
  if (ok) rememberBufferRange(d, h);
  gfxUnlock(d);
  return ok;
}

static void writeBufferDescriptor(GfxDevice *d, uint64_t va, const uint32_t w[8], const char *where) {
  if (!gfxGuestWrite(d, va, w, 32)) gfxFault(d, "descriptor", where, "descriptor memory is not writable");
}

void gfxCBV(void *This, const D3D12_CONSTANT_BUFFER_VIEW_DESC *p, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  static const char W[] = "ID3D12Device::CreateConstantBufferView";
  GfxDevice *d = This;
  if (!bufferDestination(d, at, W)) return;
  uint32_t w[8] = {0};
  if (p && p->BufferLocation) {
    uint32_t cbv_sz = p->SizeInBytes;
    if (d->cfg.lazy_pso && cbv_sz > 65536u) cbv_sz = 65536u;
    if (p->BufferLocation & 15 || cbv_sz & 15 || !cbv_sz || cbv_sz > 65536) {
      gfxFault(d, "descriptor", W, "va %llx size %u", (unsigned long long)p->BufferLocation, p->SizeInBytes);
      return;
    }
    // console CBVs use 16-byte records for indexed buffer_load_dwordx4.
    if (d->cfg.lazy_pso)
      gfxBufferWords(w, p->BufferLocation, 16u, cbv_sz / 16u, 0, 0, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    else
      gfxBufferWords(w, p->BufferLocation, 0, cbv_sz, 0, 1, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
  }
  writeBufferDescriptor(d, at.ptr, w, W);
}

static int bufferDescWords(GfxDevice *d, GfxResource *r, uint64_t first, uint32_t num, uint32_t stride, int raw, uint32_t fmt, uint32_t map, int uav, uint32_t w[8], const char *where) {
  uint32_t el = raw ? 4 : stride ? stride : gfxElementBytes(fmt);
  if (raw && fmt != DXGI_FORMAT_R32_TYPELESS) { gfxFault(d, "descriptor", where, "raw view format %u", fmt); return 0; }
  if (stride && fmt) { gfxFault(d, "descriptor", where, "structured view with format %u", fmt); return 0; }
  if (!el) { gfxFault(d, "notimpl", where, "buffer view format %u", fmt); return 0; }
  uint64_t off, bytes = (uint64_t)num * el;
  if (__builtin_mul_overflow(first, el, &off) || off > r->desc.Width || bytes > r->desc.Width - off) {
    gfxFault(d, "descriptor", where, "view [%llu +%u] exceeds buffer", (unsigned long long)first, num); return 0; }
  if (raw && bytes > 0xffffffffull) {
    gfxFault(d, "notimpl", where, "raw buffer view exceeds 4 GiB"); return 0; }
  memset(w, 0, 32);
  if (!gfxBufferWords(w, r->va + off, raw ? 0 : el, raw ? (uint32_t)bytes : num, raw || stride ? 0 : fmt, raw, map)) {
    gfxFault(d, "notimpl", where, "no V# encoding for format %u stride %u", fmt, el); return 0; }
  if (uav) gfxStampBufUavWords(w, fmt, raw, stride != 0, r->serial);
  return 1;
}

static int imageTagged(const uint32_t w[8]);
static int wordsLive(GfxDevice *d, const uint32_t w[8]);
typedef struct { uint32_t fmt, type, level, levels, slice, slices, map, stencil; } ImgView;
// A row that no slot ever had. Both Rust's interning and row state and Exec's ownership are undone. `xn_ra_drop_row` removes the key from
// `intern_map` at once, under `gfxLock(d)`, so no future bind can hit an unpublished row; if Exec already claimed `row` (`!execRowFree`), it is
// retired via `applyRaRowEffects` -> `execRowReleaseAfterQueuedGen`, so Exec clears `rows[row]` and notifies Rust via `onExecRowFreed`.
static void dropRow(GfxDevice *d, uint32_t row, uint32_t gen) {
  XnRaEffect fx[4];
  XnRaOut out = {0};
  int32_t rc = xn_ra_drop_row(d->ra, row, gen, fx, 4, &out);
  if (!execRowFree(d->exec, row)) {
    if (rc == XN_RA_OK) applyRaRowEffects(d, &out);
  } else {
    xn_ra_exec_row_freed(d->ra, row, gen);
  }
  xn_ra_out_free(&out);
}
static int imageDescWords(GfxDevice *d, GfxResource *r, const ImgView *v, int uav, uint32_t w[8], const char *where) {
  uint32_t layers = gfxLayers(r), fmt = rdnaFormat(v->fmt);
  if (!fmt) { gfxFault(d, "notimpl", where, "no T# format for DXGI %u", v->fmt); return 0; }
  if (!v->levels || v->level >= r->desc.MipLevels || v->levels > r->desc.MipLevels - v->level ||
      !v->slices || v->slice >= layers || v->slices > layers - v->slice) {
    gfxFault(d, "descriptor", where, "mips %u+%u slices %u+%u outside resource", v->level, v->levels, v->slice, v->slices); return 0; }
  TexFormat tf; char why[96] = "";
  if (texFormat(v->fmt, &tf, why) != TEX_OK) { gfxFault(d, "notimpl", where, "texFormat %u: %s", v->fmt, why); return 0; }
  if (v->stencil && !r->tf.stencil) { gfxFault(d, "descriptor", where, "stencil view of a resource without stencil"); return 0; }
  uint32_t view_metal = v->stencil ? (r->tf.metal_stencil ? r->tf.metal_stencil : 261u) : r->tf.depth ? r->tf.metal : tf.metal;
  // R32: check the original DXGI resource, not its integer copy view or a joined twin.
  // RG32: key on the UAV view format and the ACTUAL backing storage (a typed R32G32_UINT base, a
  // typeless resource joined to an RG32Uint twin, or the RG32Uint twin makeTwin gives typeless R32G32 UAV resources).
  // Metal only allows ShaderAtomic on R32Uint/R32Sint/RG32Uint (NOT RG32Sint), and only on Apple9 (upgrade_tex_usage).
  uint32_t base = r->desc.Format;
  ExecHandle base_h0 = (v->stencil && r->stencil) ? r->stencil : r->tex;
  uint32_t bf = (uav && base_h0 && v->fmt == 17u) ? execTextureFormat(base_h0) : 0u;
  int atomic_tex = r->td.samples == 1 &&
      ((base == 42u && r->tf.metal == 53u) || (base == 43u && r->tf.metal == 54u) ||
       (v->fmt == 17u && bf == 103u));
  if (uav && !r->atom_diag_done && (v->fmt == 16u || v->fmt == 17u || v->fmt == 18u || v->fmt == 42u || v->fmt == 43u) && gfxMscStats()) {
    // Report typeless / joined / typed for RG32 and R32 atomic-capable UAVs, once per resource.
    r->atom_diag_done = 1;
    fprintf(stderr, "[GFX_ATOM_DIAG] res=%p view_fmt=%u desc_fmt=%u tf_metal=%u base_h=%u exec_fmt=%u exec_usage=0x%x has_id=%d atomic_tex=%d samples=%u\n",
            (void *)r, v->fmt, base, r->tf.metal, base_h0, base_h0 ? execTextureFormat(base_h0) : 0u,
            base_h0 ? execTextureUsage(base_h0) : 0u, r->has_id, atomic_tex, (unsigned)r->td.samples);
  }
  // Always upgrade on UAV creation regardless of heap visibility so direct memory-store descriptor copies
  // into SHADER_VISIBLE heaps never write to a lossless texture lacking MTLTextureUsageShaderWrite.
  if (uav) {
    ExecHandle base_h = base_h0;
    uint32_t need = uavUsage(d, r, atomic_tex);
    if (base_h && (execTextureUsage(base_h) & need) != need) {
      if (!execTextureEnsureUsage(d->exec, base_h, need)) {
        gfxFault(d, "device-lost", where, "execTextureEnsureUsage failed for UAV base=%u need=0x%x", base_h, need);
        return 0;
      }
    }
  }
  // Map RDNA T# view type (8..15) to Metal MTLTextureType so Cube/CubeArray (11 -> 6) and 2D<->2DArray views match shader texture declarations.
  static const uint32_t mtl_ty[16] = {
    [8] = 0u,  // 1D
    [9] = 2u,  // 2D
    [10] = 7u, // 3D
    [11] = 6u, // Cube / CubeArray -> MTLTextureTypeCubeArray (matches gpuc DIM[3]="cube_array")
    [12] = 1u, // 1DArray
    [13] = 3u, // 2DArray
    [14] = 4u, // 2DMS
    [15] = 8u, // 2DMSArray
  };
  uint32_t view_type = (v->type >= 8u && v->type <= 15u) ? mtl_ty[v->type] : ~0u;
  ExecHandle h = gfxViewOfTypedLocked(r, (int)v->stencil, view_metal, view_type, v->level, v->levels, v->slice, v->slices);
  if (!h) { gfxFault(d, "descriptor", where, "execTextureView refused format %u", v->fmt); return 0; }
  // Materialize a lazy UAV target BEFORE binding/interning a view row so execViewRow cannot fail
  // mid-publication after execRowTake().
  {
    ExecHandle uav_base = (v->stencil && r->stencil) ? r->stencil : r->tex;
    if (uav && (execTextureIsLazy(h) || (uav_base && execTextureIsLazy(uav_base))) &&
        !execTextureMaterialize(d->exec, h)) {
      gfxFault(d, "device-lost", where, "execTextureMaterialize failed for UAV view=%u", h);
      return 0;
    }
  }
  uint32_t tw = (uint32_t)r->desc.Width, th = r->desc.Height;
  uint32_t word1 = fmt << 20 | ((tw - 1u) & 3u) << 30;
  uint32_t word2 = (((tw - 1u) >> 2) & 0xfffu) | (((th - 1u) & 0x3fffu) << 14);
  uint32_t word3 = formatSwizzle(v->fmt, v->map) | v->level << 12 | (v->level + v->levels - 1) << 16 | v->type << 28;
  XnRaViewDesc vd = {
    // Pack both view_metal and DXGI format so distinct DXGI formats sharing a Metal format never alias.
    .format = ((uint32_t)view_metal << 16) | (v->fmt & 0xffffu), .view_type = view_type,
    .base_level = (uint16_t)v->level, .levels = (uint16_t)v->levels,
    .base_slice = (uint16_t)v->slice, .slices = (uint16_t)v->slices,
    .is_stencil = (uint8_t)(v->stencil ? 1 : 0),
  };
  XnRaEffect fx[16];
  XnRaOut out = {0};
  int32_t rc = xn_ra_bind_view_row(d->ra, r->ra_tex_id, &vd, (uint8_t)(uav ? 1 : 0), word1, word3, fx, 16, &out);
  if (rc == XN_RA_ERR_ROW_FULL) {
    xn_ra_out_free(&out);
    gfxReap(d);
    rc = xn_ra_bind_view_row(d->ra, r->ra_tex_id, &vd, (uint8_t)(uav ? 1 : 0), word1, word3, fx, 16, &out);
    // Last resort when the rows are full, safe while already holding gfxLock(d).
    if (rc == XN_RA_ERR_ROW_FULL) {
      xn_ra_out_free(&out);
      XnRaEffect rfx[64];
      XnRaOut rout = {0};
      uint32_t sup = 0, gen = 0;
      if (xn_ra_reclaim_stale_rows(d->ra, 0, 16u, 2u, 4096u, 1u, rfx, 64u, &rout, &sup, &gen) == XN_RA_OK &&
          rout.n_effects > 0) {
        applyRaRowEffects(d, &rout);
        static _Atomic uint32_t emg_log = 0;
        if (atomic_fetch_add(&emg_log, 1) < 16u) {
          fprintf(stderr, "[VIEW_ROW_RECLAIM emergency] sup=%u gen=%u live=%u/%u\n",
                  sup, gen, xn_ra_live_row_count(d->ra), d->cfg.view_rows);
        }
      }
      xn_ra_out_free(&rout);
      gfxReap(d);
      rc = xn_ra_bind_view_row(d->ra, r->ra_tex_id, &vd, (uint8_t)(uav ? 1 : 0), word1, word3, fx, 16, &out);
    }
  }
  if (rc != XN_RA_OK || !out.row_id) {
    xn_ra_out_free(&out);
    if (rc == XN_RA_ERR_INVALID_TEX)
      gfxFault(d, "descriptor", where, "texture resource has no live RA handle (ra=%d)", rc);
    else
      gfxFault(d, "descriptor", where, "all %u view rows are in use (ra=%d)", d->cfg.view_rows, rc);
    return 0;
  }
  int is_new_row = 0;
  for (uint32_t fi = 0; fi < out.n_effects; fi++) {
    if (out.effects[fi].kind == XN_RA_FX_PUBLISH_ROW) { is_new_row = 1; break; }
  }
  uint32_t row = out.row_id, row_gen = out.row_gen;
  xn_ra_out_free(&out);
  if (is_new_row) {
    // A storage view can also be loaded from, so UAV rows expose both.
    if (!execViewRow(d->exec, row, row_gen, h, uav ? h : 0, word1, word3)) {
      dropRow(d, row, row_gen);
      return 0;
    }
    if (xnrecGameOn()) {
      const XnrecView rv = {.serial = r->serial, .va = r->va, .row = row, .gen = row_gen, .format = v->fmt,
                            .level = (uint16_t)v->level, .levels = (uint16_t)v->levels, .slice = (uint16_t)v->slice,
                            .slices = (uint16_t)v->slices, .flags = (uav ? XNREC_VF_UAV : 0u) | (v->stencil ? XNREC_VF_STENCIL : 0u)};
      xnrecEmit(XNREC_VIEW, &rv, sizeof rv);
    }
    d->row_res[row] = r;
    d->row_uav[row] = uav ? (uint8_t)(ROW_UAV_BIT | (atomic_tex ? ROW_UAV_ATOMIC : 0u) | (v->stencil ? ROW_UAV_STENCIL : 0u)) : 0u;
    d->row_meta[row] = (GfxRowMeta){
      .res = r, .res_serial = r->serial, .view = h, .format = v->fmt, .row_gen = row_gen,
      .ro_tex = (r->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) ? 0 : r->tex,
      .level = v->level, .slice = v->slice, .slices = v->slices,
      .stencil = (uint8_t)(v->stencil ? 1 : 0),
    };
    if (d->tm) d->tm->row(d->tm->g, row, row_gen, uav ? 0u : r->tm_id);
    if (uav && ++r->uav_rows == 1) uavListAdd(d, r);
  }
  gfxImageWords(w, row, row_gen, word1, word2, word3);
  return 1;
}

static void emit_sync_one_cb(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  execConvertMaintUpload((Exec *)ctx, jobs, n); // signalless upload scope
}
static void emit_sync_one_revive_cb(void *ctx, const GpuConvertJob *jobs, uint32_t n) {
  execConvertMaintRevive((Exec *)ctx, jobs, n); // priority RO revive upload ahead of queued draws
}

// The row goes into a shader-visible slot: since when it has been in one, before this time. d's lock is held.
static uint64_t rowShown(GfxDevice *d, uint32_t row) {
  const uint64_t was = d->row_meta[row].shown;
  if (!was) d->row_meta[row].shown = execArrivalEpoch(d->exec) + 1u;
  return was;
}
// Subsequent submissions inherit the upload through MAINT. Only an older
// reader of this slot needs extra ordering. An uninitialized or expired
// descriptor cannot be sampled legally, and re-publishing the same row
// does not expose a new texture. A tagged null IS a readable descriptor.
static int waitForSvImage(GfxDevice *d, ExecHandle upload, uint64_t va, const uint32_t w[8],
                          uint32_t *out_old_row, uint32_t *out_old_gen) {
  if (out_old_row) *out_old_row = 0;
  if (out_old_gen) *out_old_gen = 0;
  if (!upload || !execTexUploadNeedsWait(d->exec, upload)) return 0;
  uint32_t old[8];
  if (!gfxGuestRead(d, va, old, sizeof old)) { if (out_old_gen) *out_old_gen = 1; return 1; }   // without an old row only [PUB_WHY] looks at the generation
  if (old[0] != XN_DESC_IMAGE_W0 || (old[7] != XN_DESC_IMAGE_W7 && old[7] != XN_DESC_IMAGE_W7_FAILED) || old[6] != ~old[4]) return 0;
  if (!old[4]) return 1;
  if (old[4] == w[4] && old[5] == w[5]) return 0;
  if (!d->ra || xn_ra_row_is_live(d->ra, old[4], old[5], NULL)) {
    if (out_old_row) *out_old_row = old[4];
    if (out_old_gen) *out_old_gen = old[5];
    return 1;
  }
  return 0;
}

// a row of the slot's own (XNATIVE_TEXMEM=...-ownrow)
// A row belongs to a texture, and all slots with this view share it. If unfinished work may read it, it cannot show the slot's old texture until
// the new one's upload is in, and the game's thread would wait. Then the slot gets a second row of the same view instead: nothing
// has read it, so it is staged as any new row, and the GPU changes it behind the older work and before the later. It stays in this one slot: a
// copy gets the shared row or one of its own, and the slot goes back to the shared row at the game's next write. It ends with its
// texture, or when no slot has named it for a while and there are many (gfxOwnRowReclaim). All with d's lock held.
static struct { _Atomic uint64_t made, empty, refused, none, kept, resolved, dropped, again, most, reclaimed, back_by_copy, back_in_slot, raced; } g_own;
void gfxOwnRows(void *device, int on) {
  GfxDevice *d = device;
  if (on && !d->own_of && !(d->own_of = calloc(d->cfg.view_rows, sizeof *d->own_of))) on = 0;
  d->own_rows = on;
  execStageOwnWrites(d->exec, on);
}
void gfxOwnRowStats(void *device, GfxOwnRowStats *out) {
  GfxDevice *d = device;
  *out = (GfxOwnRowStats){g_own.made, g_own.empty, g_own.refused, g_own.none, g_own.kept, g_own.resolved, g_own.dropped, g_own.again, g_own.most, xn_ra_own_row_count(d->ra), g_own.reclaimed, g_own.back_by_copy, g_own.back_in_slot, g_own.raced};
}
static int ownWords(const GfxDevice *d, const uint32_t w[8]) {
  return w[0] == XN_DESC_IMAGE_W0 && w[4] && w[4] < d->cfg.view_rows && w[6] == ~w[4] && d->row_meta[w[4]].own && d->row_meta[w[4]].row_gen == w[5];
}
// Another row of the view that w names: a new one, or the shared one, made again if it is gone. 0: neither.
static int siblingRow(GfxDevice *d, const uint32_t w[8], int own, uint32_t *row, uint32_t *gen) {
  const GfxRowMeta from = d->row_meta[w[4]];
  GfxResource *r = d->row_res[w[4]];
  if (!r || from.row_gen != w[5] || !from.view || !from.ro_tex) return 0;
  XnRaEffect fx[4];
  XnRaOut out = {0};
  const int32_t rc = xn_ra_sibling_row(d->ra, w[4], w[5], (uint8_t)own, fx, 4, &out);
  int fresh = 0;
  for (uint32_t i = 0; rc == XN_RA_OK && i < out.n_effects; i++) fresh |= out.effects[i].kind == XN_RA_FX_PUBLISH_ROW;
  *row = out.row_id; *gen = out.row_gen;
  xn_ra_out_free(&out);
  if (rc != XN_RA_OK || !*row) return 0;
  if (!fresh) return 1;
  if (!execViewRow(d->exec, *row, *gen, from.view, 0, w[1], w[3])) { dropRow(d, *row, *gen); return 0; }
  d->row_res[*row] = r;
  d->row_uav[*row] = 0u;
  d->row_meta[*row] = from;
  d->row_meta[*row].row_gen = *gen;
  d->row_meta[*row].own = own != 0;
  d->row_meta[*row].shown = 0;
  if (d->tm) d->tm->row(d->tm->g, *row, *gen, r->tm_id);
  if (xnrecGameOn()) {
    const uint32_t first = w[3] >> 12 & 15u, last = w[3] >> 16 & 15u;
    const XnrecView rv = {.serial = r->serial, .va = r->va, .row = *row, .gen = *gen, .format = from.format, .level = (uint16_t)first,
                          .levels = (uint16_t)(last - first + 1u), .slice = (uint16_t)from.slice, .slices = (uint16_t)from.slices,
                          .flags = from.stencil ? XNREC_VF_STENCIL : 0u};
    xnrecEmit(XNREC_VIEW, &rv, sizeof rv);
  }
  return 1;
}
static void nameRow(uint32_t w[8], uint32_t row, uint32_t gen) { w[4] = row; w[5] = gen; w[6] = ~row; }
// w names an own row that was taken back while the game still had these bytes somewhere: the shared row it came from, if that is still there. A row
// number is given out again only after all others had their turn (RowTable.cursor), so this is known for a long time.
static int takenBack(const GfxDevice *d, const uint32_t w[8], uint32_t *row, uint32_t *gen) {
  if (w[0] != XN_DESC_IMAGE_W0 || !w[4] || w[4] >= d->cfg.view_rows || w[6] != ~w[4] || d->row_meta[w[4]].row_gen == w[5] || !d->own_of) return 0;
  const GfxOwnOf o = d->own_of[w[4]];
  if (!w[5] || o.gen != w[5] || !d->row_res[o.shared] || d->row_meta[o.shared].row_gen != o.shared_gen) return 0;
  *row = o.shared; *gen = o.shared_gen;
  return 1;
}
// Words that were read out of a slot, before anything else looks at them: a slot's own row stays there, the copy names the shared one.
static void sharedWords(GfxDevice *d, uint32_t *w, uint32_t n) {
  if (!d->own_rows) return;
  for (uint32_t k = 0, row, gen; k < n; k++, w += 8) {
    if (ownWords(d, w) && siblingRow(d, w, 0, &row, &gen)) { nameRow(w, row, gen); g_own.resolved++; }
    else if (takenBack(d, w, &row, &gen)) { nameRow(w, row, gen); g_own.back_by_copy++; }
  }
}
// The slot at va already has a row of its own for this very view: it stays until its change to the new texture has run.
static int keepOwn(GfxDevice *d, ExecHandle upload, uint64_t va, uint32_t w[8]) {
  uint32_t old[8], row, gen;
  if (ownWords(d, w) || !gfxGuestRead(d, va, old, sizeof old) || !ownWords(d, old) || !xn_ra_row_is_live(d->ra, old[4], old[5], NULL)) return 0;
  if (!siblingRow(d, old, 0, &row, &gen) || row != w[4] || gen != w[5]) return 0;
  if (!execTexUploadNeedsWait(d->exec, upload) && !execRowChanging(d->exec, old[4], old[5])) return 0;
  nameRow(w, old[4], old[5]);
  xn_ra_touch_row(d->ra, w[4], w[5]);
  g_own.kept++;
  return 1;
}
static int ownRow(GfxDevice *d, ExecHandle upload, uint32_t w[8], uint32_t old_row, uint32_t old_gen) {
  uint32_t row, gen;
  for (int k = 0;; k++) {
    if (!siblingRow(d, w, 1, &row, &gen)) { g_own.none++; return 0; }
    if (execStageViewRowForUpload(d->exec, upload, row, gen, old_row, old_gen, 0)) break;
    dropRow(d, row, gen);
    // A new row with a change of its own: between its making and its staging the encoder gave all rows of the texture to an open ticket (exec's lock
    // is let go there). The next new row is behind that. This happens just when the shared row is refused for such a change.
    if (execStageWhy() != EXEC_NS_NEW_PATCH || k == 3) { g_own.refused++; return 0; }
    g_own.raced++;
  }
  __atomic_store_n(&d->own_of[row].taken, 0u, __ATOMIC_RELAXED);
  d->own_of[row].shared = w[4]; d->own_of[row].shared_gen = w[5]; d->own_of[row].gen = gen;
  nameRow(w, row, gen);
  g_own.made++;
  if (!old_row) g_own.empty++;
  const uint64_t n = xn_ra_own_row_count(d->ra);
  if (n > g_own.most) g_own.most = n;
  return 1;
}
// Counts only ([ROW_LATE]): w goes into the slot at va unstaged, because its upload is over. Does its row show that already? Until its own change has run,
// older work finds there what the row had before, and that can be nothing at all.
static void lateRowLook(GfxDevice *d, uint64_t va, const uint32_t w[8]) {
  uint32_t old[8];
  if (__builtin_expect(!execRowLate(d->exec, w[4], w[5]), 1) || !gfxGuestRead(d, va, old, sizeof old)) return;
  if (old[0] != XN_DESC_IMAGE_W0 || (old[7] != XN_DESC_IMAGE_W7 && old[7] != XN_DESC_IMAGE_W7_FAILED) || old[6] != ~old[4] || !old[4] || (old[4] == w[4] && old[5] == w[5])) return;
  if (!d->ra || xn_ra_row_is_live(d->ra, old[4], old[5], NULL)) execRowLateNote(d->exec, w[4], w[5], old[4], old[5], va);
}
// w's upload is over, but its row shows nothing until its change has run, and older work reads the slot: it is staged over what the slot has, with w's
// row or one of the slot's own. If neither can be, it goes in as it is: nobody waits for this. All that decides is asked under exec's lock again.
static int lateRowStage(GfxDevice *d, ExecHandle upload, uint64_t va, uint32_t w[8], uint64_t shown) {
  uint32_t old[8];
  if (__builtin_expect(!execRowLate(d->exec, w[4], w[5]), 1) || !gfxGuestRead(d, va, old, sizeof old)) return 0;
  if (old[0] != XN_DESC_IMAGE_W0 || (old[7] != XN_DESC_IMAGE_W7 && old[7] != XN_DESC_IMAGE_W7_FAILED) || old[6] != ~old[4] || (old[4] == w[4] && old[5] == w[5])) return 0;
  if (old[4] && d->ra && !xn_ra_row_is_live(d->ra, old[4], old[5], NULL)) return 0;
  const uint32_t row = w[4], gen = w[5];
  const int yes = execRowLateBlack(d->exec, row, gen, old[4], old[4] ? old[5] : 0, 0);
  if (!yes) return 0;
  const uint32_t o = yes == 2 ? 0 : old[4], og = yes == 2 ? 0 : old[5];   // 2: over the empty view
  // Is the row in a slot already, and not staged? That slot would change with it, also when no work was handed over since: this one gets a row of its own.
  const int in_slot = shown && !execRowChanging(d->exec, row, gen);
  const int ok = (!in_slot && execStageViewRowForUpload(d->exec, upload, row, gen, o, og, shown)) || (d->own_rows && (in_slot || execStageOwnHelps()) && ownRow(d, upload, w, o, og));
  (void)execRowLateBlack(d->exec, row, gen, old[4], old[5], ok ? 1 : 2);
  return ok;
}
// w can go into the slot at va now, perhaps with a row of the slot's own. 0: the upload has to be waited for first. From here to the slot's
// write the lock has to stay held: what is handed over from now on finds the new texture.
static int placeWords(GfxDevice *d, ExecHandle upload, uint64_t va, uint32_t w[8]) {
  uint32_t old_row = 0, old_gen = 0;
  if (d->own_rows && keepOwn(d, upload, va, w)) return 1;
  const uint64_t shown = rowShown(d, w[4]);
  if (!waitForSvImage(d, upload, va, w, &old_row, &old_gen)) { if (!lateRowStage(d, upload, va, w, shown)) lateRowLook(d, va, w); return 1; }
  if (execStageViewRowForUpload(d->exec, upload, w[4], w[5], old_row, old_gen, shown)) return 1;
  return d->own_rows && execStageOwnHelps() && ownRow(d, upload, w, old_row, old_gen);
}
// a view that goes in a little later
// The game writes a slot once more while the row O in it is still on its way itself: O is staged with work behind it, or the ticket that changes O has
// not ended. (Or w's row and new ones of the slot's own all have a change under way, NEW_PATCH.) No row can be staged over O then, so the game's thread would wait until the new texture's upload is in, up to a whole frame. But when the
// slot shows this very texture already and only the levels differ, nobody has to wait: the slot keeps O, which is right for all work, and the new
// words go in with the first submission that finds O settled, or the upload over, as if the game had written them there and then. The work in between
// sees the texture with the levels it had, for a frame or two. Every write to the slot meanwhile wins, and a copy out of the slot gets the new words.
// All with d's lock held.
uint32_t g_xn_late_view = 1;
static struct { _Atomic uint64_t why[4], placed, over, gone, copied, tries, most, ns, ns_most, no[4], waits, wait_ns; } g_late;   // no: another texture, another look, its resource ends, the table is full
static uint64_t lateNow(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void lateEnd(GfxDevice *d, uint32_t i) {        // the last one takes its place
  const uint32_t n = atomic_load_explicit(&d->late_n, memory_order_relaxed) - 1u;
  gfxLifeDropLater(d, d->late[i].keeps);
  d->late_va[i] = d->late_va[n]; d->late[i] = d->late[n];
  atomic_store_explicit(&d->late_n, n, memory_order_release);
}
void gfxLateOverLocked(GfxDevice *d, uint64_t va, uint64_t bytes) {
  for (uint32_t i = atomic_load_explicit(&d->late_n, memory_order_relaxed); i--;)
    if (d->late_va[i] - va < bytes) { g_late.over++; lateEnd(d, i); }
}
// w was read out of the n slots at va, for a copy.
static void lateWords(GfxDevice *d, uint64_t va, uint32_t *w, uint32_t n) {
  if (!lateIn(d, va, 32ull * n)) return;
  for (uint32_t i = atomic_load_explicit(&d->late_n, memory_order_relaxed); i--;) {
    const GfxLate *l = &d->late[i];
    const uint64_t at = (d->late_va[i] - va) / 32u;
    if (at < n && !memcmp(w + 8u * at, l->old, sizeof l->old)) { memcpy(w + 8u * at, l->w, sizeof l->w); g_late.copied++; }
  }
}
// placeWords has just said no on this thread. 1: the slot at va keeps what it has, and w goes in later. 0: the upload has to be waited for.
// shown: that of w's row before placeWords looked at it. It is in no slot yet through this call.
static int lateAdd(GfxDevice *d, uint64_t va, const uint32_t w[8], uint64_t shown) {
  const uint32_t why = execStageWhy(), n = atomic_load_explicit(&d->late_n, memory_order_relaxed);
  if (!__atomic_load_n(&g_xn_late_view, __ATOMIC_RELAXED) || (why != EXEC_NS_OLD_STAGED && why != EXEC_NS_OLD_PATCH && why != EXEC_NS_OLD_CHANGES && why != EXEC_NS_NEW_PATCH)) return 0;
  uint32_t old[8];
  if (va & 15u || !gfxGuestRead(d, va, old, sizeof old) || !imageTagged(old) || !old[4] || !wordsLive(d, old)) return 0;
  const GfxRowMeta *o = &d->row_meta[old[4]], *m = &d->row_meta[w[4]];
  if (!m->ro_tex || o->ro_tex != m->ro_tex) { g_late.no[0]++; return 0; }
  const uint32_t levels = 0xffu << 12;                 // of word 3
  if (o->format != m->format || o->stencil != m->stencil || o->slice != m->slice || o->slices != m->slices || old[1] != w[1] || old[2] != w[2] || ((old[3] ^ w[3]) & ~levels)) { g_late.no[1]++; return 0; }
  if (n == GFX_LATE_MAX) { g_late.no[3]++; return 0; }
  // Another resource on the same texture may have made O. The game can release that one now, and O would end with it.
  GfxObj *keeps = d->row_res[old[4]] ? &d->row_res[old[4]]->o : NULL;
  uint32_t life = keeps ? atomic_load(&keeps->life) : 0u;
  while (life && !atomic_compare_exchange_weak(&keeps->life, &life, life + 1u)) {}
  if (!life) { g_late.no[2]++; return 0; }
  GfxLate *l = &d->late[n];
  const uint64_t t = lateNow();
  *l = (GfxLate){.keeps = keeps, .since = t, .named = t};
  memcpy(l->old, old, sizeof l->old); memcpy(l->w, w, sizeof l->w);
  d->late_va[n] = va;
  d->row_meta[w[4]].shown = shown;
  xn_ra_touch_row(d->ra, w[4], w[5]);
  g_late.why[why == EXEC_NS_OLD_STAGED ? 0 : why == EXEC_NS_OLD_PATCH ? 1 : why == EXEC_NS_OLD_CHANGES ? 2 : 3]++;
  if (n + 1u > g_late.most) g_late.most = n + 1u;
  atomic_store_explicit(&d->late_n, n + 1u, memory_order_release);
  return 1;
}
// The slot's words from `was` to `to`: each half in one piece, and only if nobody has written it meanwhile: the game itself, and our writes of buffers
// (writeBufferDescriptor, gfxCopyDescsSimple), do not take the lock. The half with the row first.
static int slotSwap(GfxDevice *d, uint64_t va, const uint32_t was[8], const uint32_t to[8]) {
  uint64_t bad;
  uint8_t *p = memHostBegin(d->mem, va, 32u, MEM_W, &bad);
  if (!p) return 0;
  int done = 1;
  for (int half = 1; half >= 0 && done; half--) {
    unsigned __int128 old, new;
    memcpy(&old, was + 4 * half, sizeof old); memcpy(&new, to + 4 * half, sizeof new);
    done = __atomic_compare_exchange_n((unsigned __int128 *)(void *)(p + 16 * half), &old, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  }
  memHostEnd(d->mem, va, 32u);
  if (done && xnrecOn()) xnrecDescWriteBytes(va, to, 32u);
  return done;
}
void gfxLateViewsLocked(GfxDevice *d) {
  uint32_t i = atomic_load_explicit(&d->late_n, memory_order_relaxed);
  if (__builtin_expect(!i, 1)) return;
  const uint64_t t = lateNow();
  while (i--) {
    GfxLate *l = &d->late[i];
    const uint64_t va = d->late_va[i];
    uint32_t w[8], at;
    if (!gfxHeapAt(d, va, &at) || !gfxGuestRead(d, va, w, sizeof w) || memcmp(w, l->old, sizeof w) || !wordsLive(d, l->w)) { g_late.gone++; lateEnd(d, i); continue; }
    if (t - l->named > 250000000ull) {                 // no slot names the row, and it is needed all the same
      l->named = t;
      xn_ra_touch_row(d->ra, l->w[4], l->w[5]);
      if (d->tm) (void)d->tm->name(d->tm->g, l->w, 1u);
      if (t - l->since > 1000000000ull && !l->told++)
        fprintf(stderr, "[LATE_VIEW] f3d=%llu the view for slot 0x%llx waits for more than a second: row %u over row %u, settled %d\n", (unsigned long long)xnProf3dFrame(), (unsigned long long)va, l->w[4], l->old[4], execRowSettled(d->exec, l->old[4], l->old[5]));
    }
    memcpy(w, l->w, sizeof w);
    const ExecHandle upload = d->row_meta[w[4]].ro_tex;
    if (execTexUploadNeedsWait(d->exec, upload) && !execRowSettled(d->exec, l->old[4], l->old[5])) continue;   // once the upload is over it needs no staging (waitForSvImage)
    g_late.tries++;
    if (d->tm && d->tm->name(d->tm->g, w, 1u) && l->stale++ < 3u) continue;   // written again since: this submission brings it up to date, the next one looks again
    if (d->own_rows) execPromoteDsEarlyForTex(d->exec, upload);
    const uint64_t shown = d->row_meta[w[4]].shown;
    if (!placeWords(d, upload, va, w)) { d->row_meta[w[4]].shown = shown; continue; }
    xn_ra_touch_row(d->ra, w[4], w[5]);
    if (d->tm) (void)d->tm->name(d->tm->g, w, 1u);
    if (slotSwap(d, va, l->old, w)) {
      atomic_fetch_add_explicit(&d->late_moves, 1u, memory_order_release);
      const uint64_t ns = t - l->since;
      g_late.placed++; g_late.ns += ns;
      if (ns > g_late.ns_most) g_late.ns_most = ns;
      if (d->own_rows) (void)rowShown(d, w[4]);
    } else g_late.gone++;
    lateEnd(d, i);
  }
}
static void lateWaited(uint64_t since, uint32_t why) {   // somebody waited for an upload after all
  const uint64_t ns = lateNow() - since;
  g_late.waits++; g_late.wait_ns += ns;
  static _Atomic uint32_t said;
  if (ns >= 8000000ull && atomic_fetch_add(&said, 1u) < 400u)
    fprintf(stderr, "[LATE_VIEW] f3d=%llu waited %.1f ms for an upload, not staged because of %u, switch %u\n", (unsigned long long)xnProf3dFrame(), (double)ns / 1e6, why, g_xn_late_view);
}
void gfxLateStats(void *device, GfxLateStats *out) {
  GfxDevice *d = device;
  *out = (GfxLateStats){g_late.why[0] + g_late.why[1] + g_late.why[2] + g_late.why[3], g_late.placed, g_late.over, g_late.gone, g_late.copied, g_late.no[0] + g_late.no[1] + g_late.no[2] + g_late.no[3], g_late.waits, d->late_n};
}
void gfxOwnRowReport(void *device, const char *why) {
  GfxDevice *d = device;
  if (!d || !d->own_rows) return;
  fprintf(stderr, "[LATE_VIEW] %s: taken: old row staged=%llu its change running=%llu its levels changing=%llu the new row's change running=%llu | placed=%llu written_over=%llu gone=%llu open=%u copied_out=%llu most_at_once=%llu tries=%llu age_ms=%.1f most_ms=%.1f | "
          "not taken: another texture=%llu another look=%llu resource ends=%llu full=%llu | waits for an upload=%llu, %.0f ms\n", why, (unsigned long long)g_late.why[0], (unsigned long long)g_late.why[1], (unsigned long long)g_late.why[2], (unsigned long long)g_late.why[3],
          (unsigned long long)g_late.placed, (unsigned long long)g_late.over, (unsigned long long)g_late.gone, atomic_load(&d->late_n), (unsigned long long)g_late.copied, (unsigned long long)g_late.most, (unsigned long long)g_late.tries,
          g_late.placed ? (double)g_late.ns / 1e6 / (double)g_late.placed : 0.0, (double)g_late.ns_most / 1e6,
          (unsigned long long)g_late.no[0], (unsigned long long)g_late.no[1], (unsigned long long)g_late.no[2], (unsigned long long)g_late.no[3], (unsigned long long)g_late.waits, (double)g_late.wait_ns / 1e6);
  ExecLevelsStats b;
  execLevelsStats(d->exec, &b);
  fprintf(stderr, "[OWN_ROW] %s: made=%llu over_empty=%llu live=%u most=%llu reclaimed=%llu back_by_copy=%llu back_in_slot=%llu refused=%llu made_again=%llu none_left=%llu kept=%llu resolved=%llu dropped=%llu passes_again=%llu early_brought_back=%llu | only our conversions write: let=%llu written_by_game_later=%llu copied_into=%llu, kept waiting: writable_view=%llu target=%llu shared_with_writable=%llu from_the_start=%llu | row changes: "
          "staged_through=%llu tickets=%llu rows=%llu most_in_ticket=%llu most_in_frame=%llu\n", why, (unsigned long long)g_own.made, (unsigned long long)g_own.empty, xn_ra_own_row_count(d->ra),
          (unsigned long long)g_own.most, (unsigned long long)g_own.reclaimed, (unsigned long long)g_own.back_by_copy, (unsigned long long)g_own.back_in_slot, (unsigned long long)g_own.refused, (unsigned long long)g_own.raced, (unsigned long long)g_own.none, (unsigned long long)g_own.kept, (unsigned long long)g_own.resolved,
          (unsigned long long)g_own.dropped, (unsigned long long)g_own.again, (unsigned long long)execDsEarlyForTex(d->exec),
          (unsigned long long)b.ours_let, (unsigned long long)b.ours_written, (unsigned long long)b.ours_copied,
          (unsigned long long)b.ours_no[0], (unsigned long long)b.ours_no[1], (unsigned long long)b.ours_no[2], (unsigned long long)b.ours_no[3],
          (unsigned long long)b.staged_through, (unsigned long long)b.staged_tickets, (unsigned long long)b.staged_rows, (unsigned long long)b.staged_most, (unsigned long long)b.staged_frame_most);
  fprintf(stderr, "[STAGE_KEPT] %s: staged over the view a change of the old row keeps=%llu, of those running=%llu, refused because the old row's change waits or runs=%llu, of those running=%llu\n", why, (unsigned long long)b.staged_kept, (unsigned long long)b.staged_kept_runs,
          (unsigned long long)b.staged_late, (unsigned long long)b.staged_late_runs);
  uint64_t same_no = 0;
  for (uint32_t i = 0; i < 8; i++) same_no += b.same_no[i];
  if (b.same_staged | same_no)   // XNATIVE_MEMGATE=1. "no": asked once for the shared row and, if that is in use, once more for a row of the slot's own
    fprintf(stderr, "[SAME_STAGED] %s: written again while the slot's row was staged and work had come: without a wait=%llu | no: another texture=%llu made_anew=%llu slices_or_format=%llu coarser_levels=%llu whole_with_other_levels=%llu staged_at_another_time=%llu\n", why,
            (unsigned long long)b.same_staged, (unsigned long long)b.same_no[1], (unsigned long long)b.same_no[2], (unsigned long long)b.same_no[3], (unsigned long long)b.same_no[4], (unsigned long long)b.same_no[5], (unsigned long long)b.same_no[6]);
}

// A view that was asked for and is not there: counted where it is made, so that a buffer's shows up too (its empty words
// are the same as the game's own empty slot).
static __attribute__((noinline, cold)) void viewFailed(GfxDevice *d, const GfxResource *r, uint32_t fmt, uint32_t dim, const char *why) {
  const GfxRefusal ref = why ? (GfxRefusal){0} : gfxLastRefusal(d);
  xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
  if (r) xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "view: could not be made, the slot is empty", 1, "format %u type %u of 0x%llx, %ux%u format %u: %.44s", fmt, dim,
                    (unsigned long long)r->va, (unsigned)r->desc.Width, (unsigned)r->desc.Height, (unsigned)r->desc.Format, why ? why : ref.why);
  else xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "view: could not be made, the slot is empty", 1, "format %u type %u: %.80s", fmt, dim, why ? why : ref.why);
}
static __attribute__((noinline, cold)) void viewKept(uint32_t fmt, uint32_t dim) {
  xnAlarmLooked(XN_ALARM_REPLACED_AT_CREATION, 1);
  xnAlarmBad(XN_ALARM_REPLACED_AT_CREATION, "view: not made, the slot keeps its old words", 1, "format %u type %u", fmt, dim);
}
void gfxFailedView(void *device, int is_uav, const void *view, D3D12_CPU_DESCRIPTOR_HANDLE at, const char *why) {
  GfxDevice *d = gfxAs(device, K_DEVICE);
  if (!d || !view) return;
  uint32_t v[2], w[8] = {0}, idx = 0;   // Format and ViewDimension: the first two words of both descs
  memcpy(v, view, sizeof v);
  GfxDHeap *h = NULL;
  gfxLock(d);
  viewFailed(d, NULL, v[0], v[1], why);
  if (destHeap(d, at, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, is_uav ? "ID3D12Device::CreateUnorderedAccessView" : "ID3D12Device::CreateShaderResourceView", &h, &idx)) {
    if (v[1] != 1u) { gfxImageWords(w, 0, 0, 0, 0, 0); w[7] = XN_DESC_IMAGE_W7_FAILED; }   // 1: a buffer view, in both
    writeDescWords(d, h, idx, w, "gfxFailedView");
  }
  gfxUnlock(d);
}

void gfxSRV(void *This, void *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *p, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  static const char W[] = "ID3D12Device::CreateShaderResourceView";
  GfxDevice *d = This; GfxResource *r = gfxAs(res, K_RESOURCE);
  if ((res && !r) || (!r && !p)) { viewKept(p ? p->Format : 0u, p ? p->ViewDimension : 0u); gfxFault(d, "descriptor", W, "bad resource"); return; }
  // Flush any lazy OR read-only placed texture BEFORE acquiring gfxLock and publishing its descriptor into the bindless heap.
  // Do NOT call CPU-side execTextureMaterialize() here: t_jobs_live() atomically runs
  // materialize_lazy -> upload -> point -> patchViewRows in one GPU ticket.
  // Compute the viewed mip mask first so texSyncOneMipsCause leaves
  // unviewed higher-res mips `PartState::Cpu` until referenced, and ALWAYS queue RO texture uploads
  // via `execConvertMaintRevive` (`revive_prio = 1`, coalesced in `maint_tail_item`) or boost any
  // already-queued upload: queued behind 1-3 frames of MAINT uploads, re-added BC textures (`row_pub_arrival == 0`)
  // would show unmapped `(0,0,0,0)` texels, bright green in YCbCr.
  const int ro_tex = r && !(r->desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                             D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
  const uint32_t pre_mip_mask = (r && r->has_id && r->tex) ? gfxSrvMipMaskPre(r, p) : UINT32_MAX;
  if (r && r->has_id && r->tex) {
    const int lazy = execTextureIsLazy(r->tex);
    if (ro_tex || lazy) {
      texRevive(d->tex, r->id);
      uint32_t nj = texSyncOneMipsCause(d->tex, r->id, pre_mip_mask, TEX_REVIVE_SRV,
                                        ro_tex ? emit_sync_one_revive_cb : emit_sync_one_cb, d->exec);
      if (!nj && ro_tex) (void)execBoostMaintUploadForTex(d->exec, r->tex);
    }
  }
  if (d->tm && r && r->tm_id) d->tm->home(d->tm->g, r->tm_id, gfxSrvMipMaskPre(r, p) & 0xffffu);   // as texRevive above
  gfxLock(d);
  GfxDHeap *h = NULL; uint32_t idx = 0; uint32_t w[8] = {0};
  int have = destHeap(d, at, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, W, &h, &idx);
  int wrote = 0, pinned_h = 0;
  uint32_t note_mask = 0;
  if (!have) goto out;
  if (p && p->ViewDimension == 11) { // D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE
    uint64_t va = p->Buffer.FirstElement; // RaytracingAccelerationStructure.Location
    w[0] = (uint32_t)va;
    w[1] = (uint32_t)(va >> 32) & 0xffffu;
    w[2] = va ? 0xffffffffu : 0u;
    w[3] = 0;
    static _Atomic uint32_t as_log = 0;
    const uint32_t nth = atomic_fetch_add(&as_log, 1);
    if (nth < 256) fprintf(stderr, "[AS_SRV] 0x%llx%s\n", (unsigned long long)va, nth == 255 ? " (the last one printed)" : "");
    writeDescWords(d, h, idx, w, W); wrote = 1; goto out;
  }
  if (!r) {
    if (p->ViewDimension != D3D12_SRV_DIMENSION_BUFFER) gfxImageWords(w, 0, 0, 0, 0, 0);
    writeDescWords(d, h, idx, w, W); wrote = 1; goto out;
  }
  int buf = r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
  if (r->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) { gfxFault(d, "descriptor", W, "resource denies SRVs"); goto out; }
  if (buf) {
    if (!p || p->ViewDimension != D3D12_SRV_DIMENSION_BUFFER || p->Buffer.Flags & ~1u) { gfxFault(d, "descriptor", W, "buffer needs a buffer view"); goto out; }
    if (bufferDescWords(d, r, p->Buffer.FirstElement, p->Buffer.NumElements, p->Buffer.StructureByteStride, p->Buffer.Flags & 1, p->Format,
                        p->Shader4ComponentMapping, 0, w, W)) { writeDescWords(d, h, idx, w, W); wrote = 1; }
    goto out;
  }
  ImgView v = {p && p->Format ? p->Format : r->desc.Format, 0, 0, 0, 0, gfxLayers(r), p ? p->Shader4ComponentMapping : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, 0};
  float clamp = 0; uint32_t dim = p ? p->ViewDimension : 0, plane = 0, dimres = r->desc.Dimension, ms = r->desc.SampleDesc.Count > 1;
  if (!p) { dim = dimres == 2 ? (v.slices > 1 ? 3 : 2) : dimres == 4 ? 8 : ms ? (v.slices > 1 ? 7 : 6) : v.slices > 1 ? 5 : 4; v.levels = r->desc.MipLevels; }
  static const uint8_t ty[11] = {0, 0, 8, 12, 9, 13, 14, 15, 10, 11, 11};
  static const uint8_t of[11] = {0, 0, 2, 2, 3, 3, 3, 3, 4, 3, 3};
  if (dim < 2 || dim > 10) { gfxFault(d, "notimpl", W, "view dimension %u", dim); goto out; }
  if (of[dim] != dimres || (dim == 6 || dim == 7) != (int)ms) { gfxFault(d, "descriptor", W, "view dimension %u does not match the resource", dim); goto out; }
  v.type = ty[dim];
  if (p) switch (dim) {
    case 2: v.level = p->Texture1D.MostDetailedMip; v.levels = p->Texture1D.MipLevels; v.slices = 1; clamp = p->Texture1D.ResourceMinLODClamp; break;
    case 3: v.level = p->Texture1DArray.MostDetailedMip; v.levels = p->Texture1DArray.MipLevels; v.slice = p->Texture1DArray.FirstArraySlice;
      v.slices = p->Texture1DArray.ArraySize; clamp = p->Texture1DArray.ResourceMinLODClamp; break;
    case 4: v.level = p->Texture2D.MostDetailedMip; v.levels = p->Texture2D.MipLevels; v.slices = 1; plane = p->Texture2D.PlaneSlice; clamp = p->Texture2D.ResourceMinLODClamp; break;
    case 5: v.level = p->Texture2DArray.MostDetailedMip; v.levels = p->Texture2DArray.MipLevels; v.slice = p->Texture2DArray.FirstArraySlice;
      v.slices = p->Texture2DArray.ArraySize; plane = p->Texture2DArray.PlaneSlice; clamp = p->Texture2DArray.ResourceMinLODClamp; break;
    case 6: v.levels = 1; v.slices = 1; break;
    case 7: v.levels = 1; v.slice = p->Texture2DMSArray.FirstArraySlice; v.slices = p->Texture2DMSArray.ArraySize; break;
    case 8: v.level = p->Texture3D.MostDetailedMip; v.levels = p->Texture3D.MipLevels; clamp = p->Texture3D.ResourceMinLODClamp; break;
    case 9: v.level = p->TextureCube.MostDetailedMip; v.levels = p->TextureCube.MipLevels; v.slices = 6; clamp = p->TextureCube.ResourceMinLODClamp; break;
    case 10: v.level = p->TextureCubeArray.MostDetailedMip; v.levels = p->TextureCubeArray.MipLevels; v.slice = p->TextureCubeArray.First2DArrayFace;
      if (p->TextureCubeArray.NumCubes > 0xffffffffu / 6) { gfxFault(d, "descriptor", W, "cube count"); goto out; }
      v.slices = p->TextureCubeArray.NumCubes * 6; clamp = p->TextureCubeArray.ResourceMinLODClamp; break;
  }
  if (clamp != 0) { gfxFault(d, "notimpl", W, "ResourceMinLODClamp %g", (double)clamp); goto out; }
  if (v.level < r->desc.MipLevels && v.levels == 0xffffffffu) v.levels = r->desc.MipLevels - v.level;
  if (v.slice < gfxLayers(r) && v.slices == 0xffffffffu) v.slices = gfxLayers(r) - v.slice;
  v.stencil = r->tf.depth && (v.fmt == 22 || v.fmt == 47 || v.fmt == 120);
  if (plane != v.stencil) { gfxFault(d, "descriptor", W, "plane %u with format %u", plane, v.fmt); goto out; }
  if (imageDescWords(d, r, &v, 0, w, W)) {
    const int is_sv = (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    ExecHandle upload = (is_sv && w[4]) ? d->row_meta[w[4]].ro_tex : 0;
    if (r->has_id) {
      note_mask = (v.level >= 32u || v.levels >= 32u)
                      ? 0xffffffffu
                      : (((1u << v.levels) - 1u) << v.level);
    }
    // Close the race with a concurrent mapped_apply_page BEFORE publishing into a
    // shader-visible heap (async at revive_prio=1, no CPU wait).
    if (is_sv && ro_tex && r->has_id && r->tex && texHasMappedCpu(d->tex, r->id)) {
      if (d->ra && w[0] == XN_DESC_IMAGE_W0 && w[4] != 0u && w[5] != 0u)
        xn_ra_touch_row(d->ra, w[4], w[5]);
      gfxLifeAdd(&h->o);
      pinned_h = 1;
      gfxUnlock(d);
      texRevive(d->tex, r->id);
      (void)texSyncOneMipsCause(d->tex, r->id, note_mask ? note_mask : pre_mip_mask, TEX_REVIVE_SRV, emit_sync_one_revive_cb, d->exec);
      gfxLock(d);
    }
    if (is_sv && d->tm && r->tm_id && d->tm->name(d->tm->g, w, 1u)) {   // named again in writeDescWords
      if (!pinned_h) { gfxLifeAdd(&h->o); pinned_h = 1; }
      gfxUnlock(d);
      d->tm->sync_words(d->tm->g, w, 1u);
      gfxLock(d);
    }
    // Always boost any pending MAINT upload for an SV-published RO texture to revive_prio=1
    // BEFORE waitForSvImage / writeDescWords, even when the target SV slot is uninitialized or
    // PLACED_SWEEP-evicted (waitForSvImage == 0) or staged (execStageViewRowForUpload == 1).
    if (upload) (void)execBoostMaintUploadForTex(d->exec, upload);
    if (upload && d->own_rows) execPromoteDsEarlyForTex(d->exec, upload);
    // Staged publication happens in host-owned VIEWS[] (zero GPU writes to guest descriptor heap RAM), so older in-flight draws keep
    // sampling the slot's old row until upload's GPU ticket runs patch_view_rows.
    lateOver(d, h->va + (uint64_t)idx * h->stride, h->stride);
    const uint64_t shown = d->row_meta[w[4]].shown;
    if (upload && !placeWords(d, upload, h->va + (uint64_t)idx * h->stride, w)) {
      if (lateAdd(d, h->va + (uint64_t)idx * h->stride, w, shown)) { wrote = 1; goto out; }
      const uint32_t why = execStageWhy();
      const uint64_t since = lateNow();
      // Touch the row before releasing the lock for upload completion.
      if (d->ra && w[0] == XN_DESC_IMAGE_W0 && w[4] != 0u && w[5] != 0u)
        xn_ra_touch_row(d->ra, w[4], w[5]);
      if (!pinned_h) { gfxLifeAdd(&h->o); pinned_h = 1; }
      gfxUnlock(d);
      (void)execBoostMaintUploadForTex(d->exec, upload);
      (void)execWaitTexPublication(d->exec, upload);
      lateWaited(since, why);
      gfxLock(d);
      lateRowLook(d, h->va + (uint64_t)idx * h->stride, w);
      writeDescWords(d, h, idx, w, W);
      wrote = 1;
      gfxUnlock(d);
      gfxLifeDrop(&h->o);
      // Close the race with a concurrent mapped_apply_page (mip-masked to viewed mips).
      if (ro_tex && r->has_id && r->tex && texHasMappedCpu(d->tex, r->id))
        (void)texSyncOneMipsCause(d->tex, r->id, note_mask ? note_mask : pre_mip_mask, TEX_REVIVE_SRV, emit_sync_one_revive_cb, d->exec);
      return;
    }
    if (upload && d->ra) xn_ra_touch_row(d->ra, w[4], w[5]);
    writeDescWords(d, h, idx, w, W);
    if (upload && d->own_rows) (void)rowShown(d, w[4]);
    wrote = 1;
  }
out:
  if (have && !wrote) viewFailed(d, r, p ? p->Format : 0u, p ? p->ViewDimension : 0u, NULL);
  if (have && !wrote && d->cfg.lazy_pso) { uint32_t z[8] = {0}; writeDescWords(d, h, idx, z, W); }
  gfxUnlock(d);
  if (pinned_h) gfxLifeDrop(&h->o);
  if (wrote && ro_tex && r && r->has_id && r->tex && texHasMappedCpu(d->tex, r->id))
    (void)texSyncOneMipsCause(d->tex, r->id, note_mask ? note_mask : pre_mip_mask, TEX_REVIVE_SRV, emit_sync_one_revive_cb, d->exec);
}

void gfxUAV(void *This, void *res, void *counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *p, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  static const char W[] = "ID3D12Device::CreateUnorderedAccessView";
  GfxDevice *d = This; GfxResource *r = gfxAs(res, K_RESOURCE);
  if (counter) { viewKept(p ? p->Format : 0u, p ? p->ViewDimension : 0u); gfxFault(d, "notimpl", W, "counter resource"); return; }
  if ((res && !r) || (!r && !p)) { viewKept(p ? p->Format : 0u, p ? p->ViewDimension : 0u); gfxFault(d, "descriptor", W, "bad resource"); return; }
  gfxLock(d);
  GfxDHeap *h = NULL; uint32_t idx = 0; uint32_t w[8] = {0};
  int have = destHeap(d, at, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, W, &h, &idx);
  int wrote = 0;
  if (!have) goto out;
  if (!r) {
    if (p->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) gfxImageWords(w, 0, 0, 0, 0, 0);
    writeDescWords(d, h, idx, w, W); wrote = 1; goto out;
  }
  if (!(r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) { gfxFault(d, "descriptor", W, "resource lacks ALLOW_UNORDERED_ACCESS"); goto out; }
  if (r->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    if (!p || p->ViewDimension != D3D12_UAV_DIMENSION_BUFFER || p->Buffer.Flags & ~1u) { gfxFault(d, "descriptor", W, "buffer needs a buffer view"); goto out; }
    if (bufferDescWords(d, r, p->Buffer.FirstElement, p->Buffer.NumElements, p->Buffer.StructureByteStride, p->Buffer.Flags & 1, p->Format,
                        D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, 1, w, W)) { writeDescWords(d, h, idx, w, W); wrote = 1; }
    goto out;
  }
  ImgView v = {p && p->Format ? p->Format : r->desc.Format, 0, 0, 1, 0, gfxLayers(r), D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, 0};
  uint32_t dimres = r->desc.Dimension, dim = p ? p->ViewDimension : dimres == 2 ? (v.slices > 1 ? 3u : 2u) : dimres == 4 ? 8u : v.slices > 1 ? 5u : 4u, plane = 0;
  uint32_t zfirst = 0, zn = 0xffffffffu;
  static const uint8_t ty[9] = {0, 0, 8, 12, 9, 13, 0, 0, 10}, of[9] = {0, 0, 2, 2, 3, 3, 0, 0, 4};
  if (dim < 2 || dim > 8 || !ty[dim]) { gfxFault(d, "notimpl", W, "view dimension %u", dim); goto out; }
  if (of[dim] != dimres || r->desc.SampleDesc.Count > 1) { gfxFault(d, "descriptor", W, "view dimension %u does not match the resource", dim); goto out; }
  v.type = ty[dim];
  if (p) switch (dim) {
    case 2: v.level = p->Texture1D.MipSlice; v.slices = 1; break;
    case 3: v.level = p->Texture1DArray.MipSlice; v.slice = p->Texture1DArray.FirstArraySlice; v.slices = p->Texture1DArray.ArraySize; break;
    case 4: v.level = p->Texture2D.MipSlice; v.slices = 1; plane = p->Texture2D.PlaneSlice; break;
    case 5: v.level = p->Texture2DArray.MipSlice; v.slice = p->Texture2DArray.FirstArraySlice; v.slices = p->Texture2DArray.ArraySize; plane = p->Texture2DArray.PlaneSlice; break;
    case 8: v.level = p->Texture3D.MipSlice; zfirst = p->Texture3D.FirstWSlice; zn = p->Texture3D.WSize; break;
  }
  if (plane) {
    if (plane == 1 && r->tf.stencil) { // write directly to stencil plane view
      v.stencil = 1;
      if (v.fmt == 0 || v.fmt == 118 || v.fmt == 120 || v.fmt == 22 || v.fmt == 47) v.fmt = 62;
    } else {
      gfxFault(d, "notimpl", W, "plane %u (res_fmt=%u view_fmt=%u %llux%u flags=0x%x stencil=%u)",
               plane, r->desc.Format, v.fmt, (unsigned long long)r->desc.Width, r->desc.Height, r->desc.Flags, r->tf.stencil);
      goto out;
    }
  }
  if (zfirst || (zn != 0xffffffffu && zn != gfxMip(r->desc.DepthOrArraySize, v.level))) { gfxFault(d, "notimpl", W, "partial W range"); goto out; }
  if (v.slice < gfxLayers(r) && v.slices == 0xffffffffu) v.slices = gfxLayers(r) - v.slice;
  if (imageDescWords(d, r, &v, 1, w, W)) {
    writeDescWords(d, h, idx, w, W);
    wrote = 1;
  }
out:
  if (have && !wrote) viewFailed(d, r, p ? p->Format : 0u, p ? p->ViewDimension : 0u, NULL);
  if (have && !wrote && d->cfg.lazy_pso) { uint32_t z[8] = {0}; writeDescWords(d, h, idx, z, W); }
  gfxUnlock(d);
}

void gfxPlacedBufferView(void *device, int is_uav, uint64_t gpu_va, uint64_t width_bytes,
                         const uint32_t view_words[10], D3D12_CPU_DESCRIPTOR_HANDLE at) {
  static const char W[] = "ID3D12Device::CreatePlacedBufferView";
  GfxDevice *d = gfxAs(device, K_DEVICE);
  if (!d || !view_words) return;
  if (!bufferDestination(d, at, W)) return;
  uint32_t w[8] = {0};
  if (!gpu_va || !width_bytes) goto out;
  uint64_t first = 0; uint32_t num = 0, stride = 0, raw = 0, fmt = 0, map = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  if (is_uav) {
    const D3D12_UNORDERED_ACCESS_VIEW_DESC *p = (const D3D12_UNORDERED_ACCESS_VIEW_DESC *)view_words;
    fmt = p->Format; first = p->Buffer.FirstElement; num = p->Buffer.NumElements;
    stride = p->Buffer.StructureByteStride; raw = (p->Buffer.Flags & 1u) != 0;
  } else {
    const D3D12_SHADER_RESOURCE_VIEW_DESC *p = (const D3D12_SHADER_RESOURCE_VIEW_DESC *)view_words;
    fmt = p->Format; map = p->Shader4ComponentMapping; first = p->Buffer.FirstElement;
    num = p->Buffer.NumElements; stride = p->Buffer.StructureByteStride; raw = (p->Buffer.Flags & 1u) != 0;
  }
  uint32_t el = raw ? 4u : stride ? stride : gfxElementBytes(fmt);
  if ((raw && (fmt != DXGI_FORMAT_R32_TYPELESS || stride)) || (stride && fmt) || !el) {
    xnAlarmBad(XN_ALARM_LIMIT_CUT, "buffer view, combination not supported: empty view", 1, "raw %d format %u stride %u", (int)raw, (unsigned)fmt, stride);
    goto out;
  }
  uint64_t off = 0, bytes = (uint64_t)num * el;
  xnAlarmLooked(XN_ALARM_LIMIT_CUT, 1);
  if (__builtin_mul_overflow(first, el, &off) || off > width_bytes) {
    xnAlarmBad(XN_ALARM_LIMIT_CUT, "buffer view starts behind its buffer: empty view", 1, "first %llu of %u bytes, buffer %llu", (unsigned long long)first, el, (unsigned long long)width_bytes);
    goto out;
  }
  if (bytes > el && bytes <= width_bytes - off && xnAlarmPlant("limit")) width_bytes = off + bytes / 2u;   // half the view is really cut off
  if (bytes > width_bytes - off) {
    xnAlarmBad(XN_ALARM_LIMIT_CUT, "buffer view cut to its buffer", 1, "%u elements of %u bytes from %llu, buffer %llu", num, el, (unsigned long long)off, (unsigned long long)width_bytes);
    num = (uint32_t)((width_bytes - off) / el);
    bytes = (uint64_t)num * el;
  }
  uint64_t bva = 0;
  if ((raw && bytes > 0xffffffffull) || __builtin_add_overflow(gpu_va, off, &bva)) { viewFailed(d, NULL, fmt, 1u, "placed buffer view, range too large"); goto out; }
  if (gfxBufferWords(w, bva, raw ? 0u : el, raw ? (uint32_t)bytes : num, raw || stride ? 0u : fmt, (int)raw, map)) {
    if (is_uav) gfxStampBufUavWords(w, fmt, (int)raw, stride != 0, 0u);
  } else {
    memset(w, 0, sizeof w);
    viewFailed(d, NULL, fmt, 1u, "placed buffer view, format or stride without an encoding");
  }
out:
  writeBufferDescriptor(d, at.ptr, w, W);
}

// RTV / DSV
static ExecHandle targetOf(GfxResource *r, int st, uint32_t metal, uint32_t native, uint32_t level, uint32_t slice, uint32_t *tl, uint32_t *ts) {
  if (metal == native) { *tl = level; *ts = slice; return st ? r->stencil : r->tex; }
  *tl = *ts = 0;
  // 3D slices are picked by ExecTarget.slice, not by the view.
  if (r->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) { *ts = slice; return gfxViewOfLocked(r, st, metal, level, 1, 0, 1); }
  return gfxViewOfLocked(r, st, metal, level, 1, slice, gfxLayers(r) - slice);
}
static int targetRange(GfxDevice *d, GfxResource *r, GfxSlot *n, const char *where) {
  uint32_t total = r->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? gfxMip(r->desc.DepthOrArraySize, n->level) : gfxLayers(r);
  if (n->level < r->desc.MipLevels && n->slice < total && n->slices == 0xffffffffu) n->slices = total - n->slice;
  if (n->level >= r->desc.MipLevels || !n->slices || n->slice >= total || n->slices > total - n->slice) {
    gfxFault(d, "descriptor", where, "mip %u slices %u+%u outside resource", n->level, n->slice, n->slices); return 0; }
  return 1;
}
void gfxRTV(void *This, void *res, const D3D12_RENDER_TARGET_VIEW_DESC *p, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  static const char W[] = "ID3D12Device::CreateRenderTargetView";
  GfxDevice *d = This; GfxDHeap *h; GfxResource *r = gfxAs(res, K_RESOURCE);
  if ((res && !r) || (!r && !p)) { gfxFault(d, "descriptor", W, "bad resource"); return; }
  gfxLock(d);
  GfxSlot *s = destTarget(d, at, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, W, &h), n = {.kind = SLOT_RTV, .slices = 1};
  if (!s) goto out;
  if (!r) { n.kind = SLOT_NULL; n.format = p->Format; putTarget(d, h, s, n, W); goto out; }
  if (!(r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) { gfxFault(d, "descriptor", W, "resource lacks ALLOW_RENDER_TARGET"); goto out; }
  n.res = r; n.res_serial = r->serial; n.format = p && p->Format ? p->Format : r->desc.Format;
  if (!p) n.slices = 0xffffffffu;
  else switch (p->ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D: n.level = p->Texture1D.MipSlice; break;
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY: n.level = p->Texture1DArray.MipSlice; n.slice = p->Texture1DArray.FirstArraySlice; n.slices = p->Texture1DArray.ArraySize; break;
    case D3D12_RTV_DIMENSION_TEXTURE2D: n.level = p->Texture2D.MipSlice; if (p->Texture2D.PlaneSlice) { gfxFault(d, "notimpl", W, "plane"); goto out; } break;
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: n.level = p->Texture2DArray.MipSlice; n.slice = p->Texture2DArray.FirstArraySlice; n.slices = p->Texture2DArray.ArraySize;
      if (p->Texture2DArray.PlaneSlice) { gfxFault(d, "notimpl", W, "plane"); goto out; } break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMS: break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY: n.slice = p->Texture2DMSArray.FirstArraySlice; n.slices = p->Texture2DMSArray.ArraySize; break;
    case D3D12_RTV_DIMENSION_TEXTURE3D: n.level = p->Texture3D.MipSlice; n.slice = p->Texture3D.FirstWSlice; n.slices = p->Texture3D.WSize; break;
    default: gfxFault(d, "notimpl", W, "view dimension %u", p->ViewDimension); goto out;
  }
  if (!targetRange(d, r, &n, W)) goto out;
  TexFormat tf; char why[96] = "";
  if (texFormat(n.format, &tf, why) != TEX_OK || tf.depth) { gfxFault(d, "notimpl", W, "format %u: %s", n.format, why); goto out; }
  // A typeless R32G32 resource can be backed by RG32Uint/Sint (its own UAV twin or a joined one). Then an
  // RG32Float RTV is a view, not the storage itself: compare against the actual backing format for that family.
  uint32_t native = r->tf.metal, rbf = r->tex ? execTextureFormat(r->tex) : 0u;
  if ((rbf == 103u || rbf == 104u) && rbf != native) native = rbf;
  n.h = targetOf(r, 0, tf.metal, native, n.level, n.slice, &n.tlevel, &n.tslice);
  if (!n.h) { gfxFault(d, "descriptor", W, "no view of format %u", n.format); goto out; }
  if (r->ra_tex_id && d->ra) xn_ra_pin_target(d->ra, r->ra_tex_id);
  putTarget(d, h, s, n, W);
out:
  gfxUnlock(d);
}
void gfxDSV(void *This, void *res, const D3D12_DEPTH_STENCIL_VIEW_DESC *p, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  static const char W[] = "ID3D12Device::CreateDepthStencilView";
  GfxDevice *d = This; GfxDHeap *h; GfxResource *r = gfxAs(res, K_RESOURCE);
  if ((res && !r) || (!r && !p)) { gfxFault(d, "descriptor", W, "bad resource"); return; }
  gfxLock(d);
  GfxSlot *s = destTarget(d, at, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, W, &h), n = {.kind = SLOT_DSV, .slices = 1};
  if (!s) goto out;
  if (!r) { n.kind = SLOT_NULL; n.format = p->Format; putTarget(d, h, s, n, W); goto out; }
  if (!(r->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) { gfxFault(d, "descriptor", W, "resource lacks ALLOW_DEPTH_STENCIL"); goto out; }
  n.res = r; n.res_serial = r->serial; n.format = p && p->Format ? p->Format : r->desc.Format;
  if (!p) n.slices = 0xffffffffu;
  else {
    if (p->Flags & ~3u) { gfxFault(d, "notimpl", W, "flags %x", p->Flags); goto out; }
    n.flags = (uint8_t)p->Flags;
    switch (p->ViewDimension) {
      case D3D12_DSV_DIMENSION_TEXTURE1D: n.level = p->Texture1D.MipSlice; break;
      case D3D12_DSV_DIMENSION_TEXTURE1DARRAY: n.level = p->Texture1DArray.MipSlice; n.slice = p->Texture1DArray.FirstArraySlice; n.slices = p->Texture1DArray.ArraySize; break;
      case D3D12_DSV_DIMENSION_TEXTURE2D: n.level = p->Texture2D.MipSlice; break;
      case D3D12_DSV_DIMENSION_TEXTURE2DARRAY: n.level = p->Texture2DArray.MipSlice; n.slice = p->Texture2DArray.FirstArraySlice; n.slices = p->Texture2DArray.ArraySize; break;
      case D3D12_DSV_DIMENSION_TEXTURE2DMS: break;
      case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY: n.slice = p->Texture2DMSArray.FirstArraySlice; n.slices = p->Texture2DMSArray.ArraySize; break;
      default: gfxFault(d, "notimpl", W, "view dimension %u", p->ViewDimension); goto out;
    }
  }
  if (!targetRange(d, r, &n, W)) goto out;
  TexFormat tf; char why[96] = "";
  if (texFormat(n.format, &tf, why) != TEX_OK || !tf.depth || tf.metal != r->tf.metal) { gfxFault(d, "notimpl", W, "depth format %u: %s", n.format, why); goto out; }
  n.h = r->tex; n.hs = tf.stencil ? (r->stencil ? r->stencil : r->tex) : 0; n.tlevel = n.level; n.tslice = n.slice;
  if (r->ra_tex_id && d->ra) xn_ra_pin_target(d->ra, r->ra_tex_id);
  putTarget(d, h, s, n, W);
out:
  gfxUnlock(d);
}

// samplers
static int fixed(float v, float lo, float hi, uint32_t bits, uint32_t *out) {
  if (!(v >= lo)) v = lo;
  if (v > hi) v = hi;
  *out = (uint32_t)(int32_t)(v * 256.0f) & ((1u << bits) - 1);
  return 1;
}
static int samplerNative(const D3D12_SAMPLER_DESC *p, uint32_t w[4], const char **why) {
  static const uint8_t wrap[6] = {0, 0, 1, 2, 6, 3};
  uint32_t red = p->Filter >> 7 & 3, aniso = p->Filter >> 6 & 1, mag = p->Filter >> 2 & 1, min = p->Filter >> 4 & 1, mip = p->Filter & 1;
  if (p->Filter & ~0x1d5u) { *why = "filter bits"; return 0; }
  for (int i = 0; i < 3; i++) { UINT a = (&p->AddressU)[i]; if (a < 1 || a > 5) { *why = "address mode"; return 0; } }
  uint32_t cmp = 0, an = 0, border = 0, lo, hi, bias;
  if (red == 1) { if (p->ComparisonFunc < 1 || p->ComparisonFunc > 8) { *why = "comparison function"; return 0; } cmp = p->ComparisonFunc - 1; }
  if (aniso) { if (p->MaxAnisotropy < 1 || p->MaxAnisotropy > 16) { *why = "anisotropy"; return 0; } while (2u << an <= p->MaxAnisotropy) an++; }
  if (p->AddressU == 4 || p->AddressV == 4 || p->AddressW == 4) {
    const float *c = p->BorderColor;
    if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0) border = 0;
    else if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 1) border = 1;
    else if (c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1) border = 2;
    else { *why = "custom border color"; return 0; }
  }
  fixed(p->MinLOD, 0, 15.996f, 12, &lo); fixed(p->MaxLOD, 0, 15.996f, 12, &hi); fixed(p->MipLODBias, -16, 15.99f, 14, &bias);
  w[0] = wrap[p->AddressU] | (uint32_t)wrap[p->AddressV] << 3 | (uint32_t)wrap[p->AddressW] << 6 | an << 9 | cmp << 12 | (red == 2 ? 1u : red == 3 ? 2u : 0u) << 29;
  w[1] = lo | hi << 12;
  w[2] = bias | (mag + 2 * aniso) << 20 | (min + 2 * aniso) << 22 | (mip + 1) << 26;
  w[3] = border << 30;
  return 1;
}
void gfxSampler(void *This, const D3D12_SAMPLER_DESC *p, D3D12_CPU_DESCRIPTOR_HANDLE at) {
  static const char W[] = "ID3D12Device::CreateSampler";
  GfxDevice *d = This; GfxDHeap *h = NULL; uint32_t idx = 0; const char *why = "null desc"; uint32_t w[4];
  if (!p || !samplerNative(p, w, &why)) { gfxFault(d, p ? "notimpl" : "descriptor", W, "%s", why); return; }
  gfxLock(d);
  if (destHeap(d, at, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, W, &h, &idx)) {
    uint32_t row = 0;
    const uint32_t w1[1][4] = {{w[0], w[1], w[2], w[3]}};
    HRESULT hr = gfxSampInternRun(d, w1, 1, &row, W);
    if (hr == S_OK && row) {
      uint32_t sw[4];
      gfxSamplerWords(sw, row);
      writeDescWords(d, h, idx, sw, W);
    } else if (hr == E_OUTOFMEMORY) {
      gfxFault(d, "descriptor", W, "all %u sampler rows are in use", d->cfg.sampler_rows);
    } else {
      gfxFault(d, "descriptor", W, "sampler refused");
    }
  }
  gfxUnlock(d);
}

// copies
static int imageTagged(const uint32_t w[8]) {
  if (w[4] == XN_DESC_BUFUAV_W4 && w[7] == gfxBufUavChecksum(w)) return 0;
  return w[0] == XN_DESC_IMAGE_W0 && (w[7] == XN_DESC_IMAGE_W7 || w[6] == ~w[4]);
}
static int wordsLive(GfxDevice *d, const uint32_t w[8]) {
  if (!imageTagged(w)) return 1;
  if (w[4] == 0) return w[5] == 0 && w[6] == ~0u;
  return w[6] == ~w[4] && w[4] < d->cfg.view_rows && xn_ra_row_is_live(d->ra, w[4], w[5], NULL) != 0;
}
HRESULT gfxCheckViewWords(void *device, const uint32_t w[8]) {
  GfxDevice *d = device;
  gfxLock(d);
  int ok = wordsLive(d, w);
  gfxUnlock(d);
  if (ok) return S_OK;
  gfxFault(d, "stale-view", "gfxCheckViewWords", "row %u generation %u is not live", w[4], w[5]);
  return E_FAIL;
}

// O(1) UAV usage check when copying CBV_SRV_UAV descriptors into a shader-visible heap.
// Requires wordsLive() (generation match) so stale descriptors referencing a recycled row slot never
// touch the unrelated live occupant, while still copying the descriptor bytes verbatim with zero refusal.
// The slots' own rows (gfxOwnRows), after everything that lets go of the lock. If one of the slots has to wait after all, the rows made so far are
// taken back and it starts again: work handed over during the wait still means the old textures.
static void placeOwnLocked(GfxDevice *d, uint64_t dst, uint32_t *buf, uint32_t count) {
  uint32_t k = 0, waits = 0;
  while (k < count) {
    uint32_t *w = buf + (size_t)k * 8u;
    const GfxRowMeta *m = imageTagged(w) && w[4] && w[4] < d->cfg.view_rows && w[6] == ~w[4] ? &d->row_meta[w[4]] : NULL;
    const ExecHandle upload = m && m->ro_tex && m->row_gen == w[5] ? m->ro_tex : 0;
    if (!upload || placeWords(d, upload, dst + (uint64_t)k * 32u, w)) { k++; continue; }
    const int again = waits++ < 8u;                    // else this slot is written after its wait, and the others keep what they have
    for (uint32_t i = 0, row, gen; again && i < k; i++) {
      uint32_t *x = buf + (size_t)i * 8u;
      if (!ownWords(d, x)) continue;
      const uint32_t was = x[4], was_gen = x[5];
      const int fresh = !d->row_meta[was].shown;       // made here, so it is in no slot
      if (!siblingRow(d, x, 0, &row, &gen)) continue;
      nameRow(x, row, gen);
      if (fresh) { dropRow(d, was, was_gen); g_own.dropped++; }
    }
    const uint32_t why = execStageWhy();
    const uint64_t since = lateNow();
    gfxUnlock(d);
    (void)execBoostMaintUploadForTex(d->exec, upload);
    (void)execWaitTexPublication(d->exec, upload);
    lateWaited(since, why);
    gfxLock(d);
    if (again) { k = 0; g_own.again++; } else { lateRowLook(d, dst + (uint64_t)k * 32u, w); k++; }
  }
  for (k = 0; k < count; k++) if (ownWords(d, buf + (size_t)k * 8u)) (void)rowShown(d, buf[(size_t)k * 8u + 4u]);
}
static inline void prepareSvWordsLocked(GfxDevice *d, uint64_t dst, uint32_t *buf, uint32_t count) {
  for (uint32_t k = 0; k < count; k++) {
    uint32_t *w = buf + (size_t)k * 8u;
    if (imageTagged(w) && w[4] && w[4] < d->cfg.view_rows && w[6] == ~w[4]) {
      if (d->ra) xn_ra_touch_row(d->ra, w[4], w[5]);
      if ((d->row_uav[w[4]] & ROW_UAV_BIT) && wordsLive(d, w))
        ensureUavRowUsageLocked(d, w[4]);
      // Match the generation before consulting the immutable handle, never
      // dereference a stale resource pointer. The caller owns the heaps for
      // the duration of CopyDescriptors and buf is a private snapshot.
      {
        const GfxRowMeta *m = &d->row_meta[w[4]];
        if (m->ro_tex && m->row_gen == w[5]) {
          ExecHandle upload = m->ro_tex;
          // Sync/revive mapped PartState::Cpu pages of ro_tex onto MAINT at
          // revive_prio=1 BEFORE publishing into the shader-visible heap (async, no CPU wait).
          GfxResource *r = d->row_res[w[4]];
          if (r && r == m->res && r->serial == m->res_serial && r->has_id &&
              wordsLive(d, w) && texHasMappedCpu(d->tex, r->id)) {
            const TexId sync_tid = r->id;
            const uint32_t base_lvl = (w[3] >> 12) & 0xfu;
            const uint32_t last_lvl = (w[3] >> 16) & 0xfu;
            const uint32_t nlvl = (last_lvl >= base_lvl) ? (last_lvl - base_lvl + 1u) : 32u;
            const uint32_t sync_mask = (nlvl >= 32u) ? UINT32_MAX : (((1u << nlvl) - 1u) << base_lvl);
            gfxUnlock(d);
            texRevive(d->tex, sync_tid);
            (void)texSyncOneMipsCause(d->tex, sync_tid, sync_mask, TEX_REVIVE_COPYDESC, emit_sync_one_revive_cb, d->exec);
            gfxLock(d);
          }
          if (d->tm && d->tm->name(d->tm->g, w, 1u)) {   // named again right before the write, see tmName
            gfxUnlock(d);
            d->tm->sync_words(d->tm->g, w, 1u);
            gfxLock(d);
          }
          // Boost any pending MAINT upload (including early-RO / normal uploads) to revive_prio=1
          // before SV publication, even when waitForSvImage == 0 or execStageViewRowForUpload succeeds.
          (void)execBoostMaintUploadForTex(d->exec, upload);
          if (d->own_rows) { execPromoteDsEarlyForTex(d->exec, upload); continue; }
          if (!placeWords(d, upload, dst + (uint64_t)k * 32u, w)) {
            gfxUnlock(d);
            (void)execBoostMaintUploadForTex(d->exec, upload);
            (void)execWaitTexPublication(d->exec, upload);
            gfxLock(d);
          }
        }
      }
    }
  }
  if (d->own_rows) placeOwnLocked(d, dst, buf, count);
}

// CBV_SRV_UAV and SAMPLER copies are direct guest-memory copies (no shadow slots,
// no RA row refcounting, no stale-view refusal; shaders self-validate generations via g_view / g_sampler).
static void copyDescMemOne(GfxDevice *d, const GfxDHeap *dh, uint32_t di, const GfxDHeap *sh, uint32_t si, int dst_sv_uav, const char *where) {
  uint32_t stride = dh->stride;
  uint64_t dva = dh->va + (uint64_t)di * stride;
  uint64_t sva = sh->va + (uint64_t)si * stride;
  if (dva == sva) return;
  uint32_t w[8] = {0};
  if (!gfxGuestRead(d, sva, w, stride)) { gfxFault(d, "descriptor", where, "source heap unreadable"); return; }
  if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) { lateWords(d, sva, w, 1u); lateOver(d, dva, stride); }
  if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) sharedWords(d, w, 1u);
  if (dst_sv_uav) prepareSvWordsLocked(d, dva, w, 1u);
  if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) tmName(d, dh, w, 1u);
  if (!gfxGuestWrite(d, dva, w, stride)) gfxFault(d, "descriptor", where, "descriptor memory is not writable");
}

static void copyDescMemRun(GfxDevice *d, const GfxDHeap *dh, uint32_t di, const GfxDHeap *sh, uint32_t si, uint32_t count, const char *where) {
  uint32_t stride = dh->stride;
  uint64_t dva = dh->va + (uint64_t)di * stride;
  uint64_t sva = sh->va + (uint64_t)si * stride;
  if (!count || dva == sva) return;
  int dst_sv_uav = (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) &&
                   ((dh->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0);
  if (count == 1u) {
    copyDescMemOne(d, dh, di, sh, si, dst_sv_uav, where);
    return;
  }
  uint64_t total_bytes = (uint64_t)count * stride;
  int copy_backward = (dva > sva && dva < sva + total_bytes);
  uint32_t buf[128 * 8];
  uint32_t rem = count;
  while (rem) {
    uint32_t chunk = rem > 128u ? 128u : rem;
    uint32_t off = copy_backward ? (rem - chunk) : (count - rem);
    size_t cbytes = (size_t)chunk * stride;
    if (!gfxGuestRead(d, sva + (uint64_t)off * stride, buf, cbytes)) {
      if (copy_backward) {
        for (uint32_t k = chunk; k > 0u; k--) copyDescMemOne(d, dh, di + off + k - 1u, sh, si + off + k - 1u, dst_sv_uav, where);
      } else {
        for (uint32_t k = 0; k < chunk; k++) copyDescMemOne(d, dh, di + off + k, sh, si + off + k, dst_sv_uav, where);
      }
      rem -= chunk;
      continue;
    }
    if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) { lateWords(d, sva + (uint64_t)off * stride, buf, chunk); lateOver(d, dva + (uint64_t)off * stride, cbytes); }
    if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) sharedWords(d, buf, chunk);
    if (dst_sv_uav) prepareSvWordsLocked(d, dva + (uint64_t)off * stride, buf, chunk);
    if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) tmName(d, dh, buf, chunk);
    if (!gfxGuestWrite(d, dva + (uint64_t)off * stride, buf, cbytes)) {
      if (copy_backward) {
        for (uint32_t k = chunk; k > 0u; k--) {
          if (!gfxGuestWrite(d, dva + (uint64_t)(off + k - 1u) * stride, buf + (size_t)(k - 1u) * (stride >> 2), stride))
            gfxFault(d, "descriptor", where, "descriptor memory is not writable");
        }
      } else {
        for (uint32_t k = 0; k < chunk; k++) {
          if (!gfxGuestWrite(d, dva + (uint64_t)(off + k) * stride, buf + (size_t)k * (stride >> 2), stride))
            gfxFault(d, "descriptor", where, "descriptor memory is not writable");
        }
      }
    }
    rem -= chunk;
  }
}

static void copyDescMemGather(GfxDevice *d, const GfxDHeap *dh, uint32_t di, GfxDHeap *const *shs, const uint32_t *sats, uint32_t count, const char *where) {
  uint32_t stride = dh->stride;
  uint32_t wstride = stride >> 2;
  uint64_t dva = dh->va + (uint64_t)di * stride;
  int dst_sv_uav = (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) &&
                   ((dh->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0);
  uint32_t buf[128 * 8];
  for (uint32_t k = 0; k < count;) {
    const GfxDHeap *sh = shs[k];
    uint32_t sat = sats[k], run = 1u;
    while (k + run < count && shs[k + run] == sh && sats[k + run] == sat + run) run++;
    if (!gfxGuestRead(d, sh->va + (uint64_t)sat * stride, buf + (size_t)k * wstride, (size_t)run * stride)) {
      for (uint32_t j = 0; j < count; j++) copyDescMemOne(d, dh, di + j, shs[j], sats[j], dst_sv_uav, where);
      return;
    }
    if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) lateWords(d, sh->va + (uint64_t)sat * stride, buf + (size_t)k * wstride, run);
    k += run;
  }
  lateOver(d, dva, (uint64_t)count * stride);
  if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) sharedWords(d, buf, count);
  if (dst_sv_uav) prepareSvWordsLocked(d, dva, buf, count);
  if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) tmName(d, dh, buf, count);
  if (!gfxGuestWrite(d, dva, buf, (size_t)count * stride)) {
    for (uint32_t k = 0; k < count; k++) {
      if (!gfxGuestWrite(d, dva + (uint64_t)k * stride, buf + (size_t)k * wstride, stride))
        gfxFault(d, "descriptor", where, "descriptor memory is not writable");
    }
  }
}

// CPU-only RTV/DSV slot copies (preserve RA target pin refcounts).
static void copyTargetOne(GfxDevice *d, GfxDHeap *dh, uint32_t di, const GfxDHeap *sh, uint32_t si, const char *where) {
  if (dh == sh && di == si) return;
  GfxSlot n = sh->slots[si];
  GfxSlot *dst = &dh->slots[di];
  if (targetSameRef(dst, &n)) {
    if (!gfxGuestWrite(d, dh->va + (uint64_t)di * dh->stride, n.w, dh->stride))
      gfxFault(d, "descriptor", where, "descriptor memory is not writable");
    *dst = n;
    return;
  }
  if ((n.kind == SLOT_RTV || n.kind == SLOT_DSV) && n.res && n.res->ra_tex_id && d->ra)
    xn_ra_pin_target(d->ra, n.res->ra_tex_id);
  putTarget(d, dh, dst, n, where);
}

static void copyTargetRun(GfxDevice *d, GfxDHeap *dh, uint32_t di, const GfxDHeap *sh, uint32_t si, uint32_t count, const char *where) {
  if (!count || (dh == sh && di == si)) return;
  if (dh == sh && di > si && di < si + count) {
    for (uint32_t k = count; k > 0u; k--) copyTargetOne(d, dh, di + k - 1u, sh, si + k - 1u, where);
  } else {
    for (uint32_t k = 0; k < count; k++) copyTargetOne(d, dh, di + k, sh, si + k, where);
  }
}

typedef struct { GfxDHeap *h; uint32_t at; } CopyRangeRef;

void gfxCopyDescs(void *This, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE *ds, const UINT *dn, UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE *ss, const UINT *sn, UINT type) {
  static const char W[] = "ID3D12Device::CopyDescriptors";
  GfxDevice *d = This;
  uint64_t a = 0, b = 0;
  if ((nd && !ds) || (ns && !ss)) { gfxFault(d, "descriptor", W, "null range"); return; }
  if (!nd && !ns) return;
  gfxLock(d);
  // Validate every range before touching anything, retaining the validated (heap, at) for ALL nd/ns ranges
  // (stack <= 128, heap fallback > 128) so replay never re-resolves heaps on overlapping external ranges,
  // and tracking source/dest VA bounding boxes to detect multi-range overlap in O(nd + ns).
  CopyRangeRef dstack[128], sstack[128];
  CopyRangeRef *drefs = dstack, *srefs = sstack;
  if (nd > 128u) {
    if ((size_t)nd > SIZE_MAX / sizeof *drefs || !(drefs = (CopyRangeRef *)malloc((size_t)nd * sizeof *drefs))) {
      drefs = dstack;
      gfxFault(d, "descriptor", W, "out of memory caching %u dest ranges", nd); goto out;
    }
  }
  if (ns > 128u) {
    if ((size_t)ns > SIZE_MAX / sizeof *srefs || !(srefs = (CopyRangeRef *)malloc((size_t)ns * sizeof *srefs))) {
      srefs = sstack;
      gfxFault(d, "descriptor", W, "out of memory caching %u source ranges", ns); goto out;
    }
  }
  uint64_t dst_min = UINT64_MAX, dst_max = 0, src_min = UINT64_MAX, src_max = 0;
  int dst_has_sv_uav = 0;
  for (int side = 0; side < 2; side++) {
    GfxDHeap *hint = NULL;
    UINT cnt = side ? ns : nd;
    CopyRangeRef *refs = side ? srefs : drefs;
    for (UINT i = 0; i < cnt; i++) {
      uint32_t n = side ? (sn ? sn[i] : 1u) : (dn ? dn[i] : 1u), at = 0;
      if (!n) { refs[i] = (CopyRangeRef){NULL, 0}; continue; }
      uint64_t p = side ? ss[i].ptr : ds[i].ptr;
      if (!gfxHeapAtHint(d, p, &hint, &at) || hint->desc.Type != type || n > hint->desc.NumDescriptors - at) {
        gfxFault(d, "descriptor", W, "%s range %u (%llx +%u) is out of bounds", side ? "source" : "dest", i, (unsigned long long)p, n); goto out; }
      if (side && !d->cfg.lazy_pso && (hint->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
        gfxFault(d, "descriptor", W, "source heap is shader visible"); goto out; }
      refs[i] = (CopyRangeRef){hint, at};
      uint64_t rlo = hint->va + (uint64_t)at * hint->stride;
      uint64_t rhi = rlo + (uint64_t)n * hint->stride;
      if (side) {
        if (rlo < src_min) src_min = rlo;
        if (rhi > src_max) src_max = rhi;
        b += n;
      } else {
        if (rlo < dst_min) dst_min = rlo;
        if (rhi > dst_max) dst_max = rhi;
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            (hint->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
          dst_has_sv_uav = 1;
        a += n;
      }
    }
  }
  if (a != b) { gfxFault(d, "descriptor", W, "%llu destinations but %llu sources", (unsigned long long)a, (unsigned long long)b); goto out; }
  if (!a) goto out;
  int is_rtv_dsv = (type >= D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  // Multi-range overlap safety (memmove semantics across scatter & gather): if multiple ranges have
  // overlapping source/destination VA extents, snapshot ALL source descriptors before any write.
  if ((nd > 1u || ns > 1u) && dst_max > src_min && src_max > dst_min) {
    if (is_rtv_dsv) {
      GfxSlot sstack_slots[64];
      if (a > SIZE_MAX / sizeof *sstack_slots) { gfxFault(d, "descriptor", W, "overlapping RTV/DSV copy too large"); goto out; }
      GfxSlot *snap = a <= 64u ? sstack_slots : (GfxSlot *)malloc((size_t)a * sizeof *snap);
      if (!snap) { gfxFault(d, "descriptor", W, "out of memory snapshotting overlapping RTV/DSV copy"); goto out; }
      uint64_t pos = 0;
      for (UINT i = 0; i < ns; i++) {
        uint32_t n = sn ? sn[i] : 1u;
        if (!n) continue;
        GfxDHeap *sh = srefs[i].h;
        uint32_t at = srefs[i].at;
        memcpy(snap + pos, sh->slots + at, (size_t)n * sizeof *snap);
        // Pin all snapshotted targets BEFORE any overwrite so no target pin count dips to 0 mid-swap.
        for (uint32_t k = 0; k < n; k++) {
          GfxSlot *sn_k = &snap[pos + k];
          if ((sn_k->kind == SLOT_RTV || sn_k->kind == SLOT_DSV) && sn_k->res && sn_k->res->ra_tex_id && d->ra)
            xn_ra_pin_target(d->ra, sn_k->res->ra_tex_id);
        }
        pos += n;
      }
      pos = 0;
      for (UINT i = 0; i < nd; i++) {
        uint32_t n = dn ? dn[i] : 1u;
        if (!n) continue;
        GfxDHeap *dh = drefs[i].h;
        uint32_t at = drefs[i].at;
        // Transfer each snapshotted pin directly into dst while putTarget drops dst's previous pin.
        for (uint32_t k = 0; k < n; k++) putTarget(d, dh, &dh->slots[at + k], snap[pos + k], W);
        pos += n;
      }
      if (snap != sstack_slots) free(snap);
    } else {
      uint32_t stride = gfxStride(type);
      uint32_t wstride = stride >> 2;
      uint32_t wstack[128 * 8];
      if (!stride || a > SIZE_MAX / stride) { gfxFault(d, "descriptor", W, "overlapping copy too large"); goto out; }
      uint32_t *snap = a <= 128u ? wstack : (uint32_t *)malloc((size_t)a * stride);
      if (!snap) { gfxFault(d, "descriptor", W, "out of memory snapshotting overlapping copy"); goto out; }
      int read_ok = 1;
      uint64_t pos = 0;
      for (UINT i = 0; i < ns && read_ok; i++) {
        uint32_t n = sn ? sn[i] : 1u;
        if (!n) continue;
        GfxDHeap *sh = srefs[i].h;
        uint32_t at = srefs[i].at;
        if (!gfxGuestRead(d, sh->va + (uint64_t)at * stride, snap + pos * wstride, (size_t)n * stride)) {
          gfxFault(d, "descriptor", W, "source heap unreadable");
          read_ok = 0;
        } else if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) lateWords(d, sh->va + (uint64_t)at * stride, snap + pos * wstride, n);
        pos += n;
      }
      if (read_ok && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) sharedWords(d, snap, (uint32_t)a);
      if (read_ok) {
        pos = 0;
        for (UINT i = 0; i < nd; i++) {
          uint32_t n = dn ? dn[i] : 1u;
          if (!n) continue;
          GfxDHeap *dh = drefs[i].h;
          uint32_t at = drefs[i].at;
          lateOver(d, dh->va + (uint64_t)at * stride, (uint64_t)n * stride);
          if (dst_has_sv_uav && (dh->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
            prepareSvWordsLocked(d, dh->va + (uint64_t)at * stride, snap + pos * wstride, n);
          if (dh->desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) tmName(d, dh, snap + pos * wstride, n);
          uint64_t dva = dh->va + (uint64_t)at * stride;
          if (!gfxGuestWrite(d, dva, snap + pos * wstride, (size_t)n * stride)) {
            for (uint32_t k = 0; k < n; k++) {
              if (!gfxGuestWrite(d, dva + (uint64_t)k * stride, snap + (pos + k) * wstride, stride))
                gfxFault(d, "descriptor", W, "descriptor memory is not writable");
            }
          }
          pos += n;
        }
      }
      if (snap != wstack) free(snap);
    }
    goto out;
  }
  UINT di = 0, si = 0, dk = 0, sk = 0;
  GfxDHeap *dh = NULL, *sh = NULL;
  uint32_t dat = 0, sat = 0;
  while (a) {
    uint32_t dlen = dn ? dn[di] : 1u;
    if (dk >= dlen) { di++; dk = 0; dh = NULL; continue; }
    uint32_t slen = sn ? sn[si] : 1u;
    if (sk >= slen) { si++; sk = 0; sh = NULL; continue; }
    if (!dh) { dh = drefs[di].h; dat = drefs[di].at; }
    if (!sh) { sh = srefs[si].h; sat = srefs[si].at; }
    uint32_t rem_d = dlen - dk, rem_s = slen - sk;
    // Fast gather path: contiguous dest receiving >= 2 consecutive single-descriptor sources (bindless table assembly).
    if (!is_rtv_dsv && rem_d >= 2u && slen == 1u && sk == 0u) {
      GfxDHeap *gsh[128];
      uint32_t gsat[128];
      uint32_t lim = rem_d < 128u ? rem_d : 128u;
      if (ns - si < lim) lim = ns - si;
      uint32_t batch = 0;
      uint64_t dst_lo = dh->va + (uint64_t)(dat + dk) * dh->stride;
      uint64_t dst_hi = dst_lo + (uint64_t)lim * dh->stride;
      for (uint32_t k = 0; k < lim; k++) {
        uint32_t s_len_k = sn ? sn[si + k] : 1u;
        if (s_len_k != 1u) break;
        GfxDHeap *sk_h = srefs[si + k].h;
        uint32_t sk_at = srefs[si + k].at;
        uint64_t s_va = sk_h->va + (uint64_t)sk_at * sk_h->stride;
        if (s_va >= dst_lo && s_va < dst_hi) break; // overlap with dest range: fall back to sequential
        gsh[batch] = sk_h;
        gsat[batch] = sk_at;
        batch++;
      }
      if (batch >= 2u) {
        copyDescMemGather(d, dh, dat + dk, gsh, gsat, batch, W);
        dk += batch; si += batch; sk = 0; sh = NULL; a -= batch;
        continue;
      }
    }
    uint32_t run = rem_d < rem_s ? rem_d : rem_s;
    if (is_rtv_dsv) copyTargetRun(d, dh, dat + dk, sh, sat + sk, run, W);
    else            copyDescMemRun(d, dh, dat + dk, sh, sat + sk, run, W);
    dk += run; sk += run; a -= run;
  }
out:
  if (drefs != dstack) free(drefs);
  if (srefs != sstack) free(srefs);
  gfxUnlock(d);
}
void gfxCopyDescsSimple(void *This, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, UINT type) {
  static const char W[] = "ID3D12Device::CopyDescriptorsSimple";
  if (!n) return;
  GfxDevice *d = This;
  // The caller owns both heap ranges. Copy a single buffer descriptor
  // directly from an immutable, generation-checked range pair. Image rows
  // still need the full UAV preparation and texture publication protocol.
  if (n == 1 && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
    uint64_t gen = atomic_load_explicit(&d->heap_generation, memory_order_acquire);
    const BufferRange *to = bufferRange(gen, dst.ptr), *from = bufferRange(gen, src.ptr);
    if (to && from && (d->cfg.lazy_pso || !from->visible)) {
      if (dst.ptr == src.ptr) return;
      int visible = to->visible;
      uint32_t words[8];
      const uint32_t moves = atomic_load_explicit(&d->late_moves, memory_order_acquire);
      if (!gfxGuestRead(d, src.ptr, words, sizeof words)) {
        gfxFault(d, "descriptor", W, "source heap unreadable");
        return;
      }
      int image = (visible || d->tm || d->own_rows) && imageTagged(words);
      if (image) {
        gfxLock(d);
        if (__builtin_expect(atomic_load_explicit(&d->late_n, memory_order_relaxed) || d->late_moves != moves, 0)) {   // what was read without the lock may be out of date
          (void)gfxGuestRead(d, src.ptr, words, sizeof words);
          lateWords(d, src.ptr, words, 1u); lateOver(d, dst.ptr, sizeof words);
        }
        sharedWords(d, words, 1u);
        if (visible) prepareSvWordsLocked(d, dst.ptr, words, 1);
        if (d->tm) (void)d->tm->name(d->tm->g, words, 1u | (visible ? 0 : XN_TM_NAME_UNSEEN));
      }
      if (!gfxGuestWrite(d, dst.ptr, words, sizeof words))
        gfxFault(d, "descriptor", W, "descriptor memory is not writable");
      if (image) gfxUnlock(d);
      return;
    }
  }
  gfxLock(d);
  GfxDHeap *dh = NULL, *sh = NULL;
  uint32_t dat = 0, sat = 0;
  dh = gfxHeapAt(d, dst.ptr, &dat);
  if (!dh || dh->desc.Type != type || n > dh->desc.NumDescriptors - dat) {
    gfxFault(d, "descriptor", W, "dest range 0 (%llx +%u) is out of bounds", (unsigned long long)dst.ptr, n);
    goto out;
  }
  sh = dh;
  if (!gfxHeapAtHint(d, src.ptr, &sh, &sat) || sh->desc.Type != type || n > sh->desc.NumDescriptors - sat) {
    gfxFault(d, "descriptor", W, "source range 0 (%llx +%u) is out of bounds", (unsigned long long)src.ptr, n);
    goto out;
  }
  if (!d->cfg.lazy_pso && (sh->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
    gfxFault(d, "descriptor", W, "source heap is shader visible");
    goto out;
  }
  if (n == 1 && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
    rememberBufferRange(d, dh);
    if (sh != dh) rememberBufferRange(d, sh);
  }
  if (type >= D3D12_DESCRIPTOR_HEAP_TYPE_RTV) copyTargetRun(d, dh, dat, sh, sat, n, W);
  else                                        copyDescMemRun(d, dh, dat, sh, sat, n, W);
out:
  gfxUnlock(d);
}

// Slots that name an own row which was taken back: the game wrote bytes there that it had kept. The slot gets the shared row, once nothing is under
// way for that. The game may write the slot at the same moment, so the row's name is exchanged in one piece, and only if it is still there.
typedef struct { uint64_t va; uint32_t row, gen; } GoneSlot;
enum { GONE_AT_ONCE = 64 };                            // the others come with the next look
static inline void goneNamed(const GfxDevice *d, GoneSlot *g, uint32_t *n, uint64_t va, uint32_t row, uint32_t gen) {
  if (__builtin_expect(__atomic_load_n(&d->own_taken, __ATOMIC_RELAXED), 0) && __atomic_load_n(&d->own_of[row].taken, __ATOMIC_RELAXED) == gen && *n < GONE_AT_ONCE) g[(*n)++] = (GoneSlot){va, row, gen};
}
static void putBack(GfxDevice *d, const GoneSlot *g, uint32_t n) {
  gfxLock(d);
  for (uint32_t i = 0; i < n; i++) for (int synced = 0; synced < 2; synced++) {
    uint32_t w[8], to[8], row, gen, at;
    const GfxDHeap *h = gfxHeapAt(d, g[i].va, &at);
    if (!h || !gfxGuestRead(d, g[i].va, w, sizeof w) || w[4] != g[i].row || w[5] != g[i].gen || !takenBack(d, w, &row, &gen)) break;
    const ExecHandle tex = d->row_meta[row].ro_tex;
    if (!tex || execTexUploadNeedsWait(d->exec, tex) || execRowChanging(d->exec, row, gen)) break;
    memcpy(to, w, sizeof to);
    nameRow(to, row, gen);
    const int seen = (h->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    if (d->tm && d->tm->name(d->tm->g, to, seen ? 1u : 1u | XN_TM_NAME_UNSEEN) && seen && !synced) {
      gfxUnlock(d);
      d->tm->sync_words(d->tm->g, to, 1u);
      gfxLock(d);
      continue;
    }
    if (seen) { execPromoteDsEarlyForTex(d->exec, tex); (void)rowShown(d, row); }   // as for a slot the game writes: its early upload's ticket may be left out
    xn_ra_touch_row(d->ra, row, gen);
    uint64_t bad;
    unsigned __int128 *p = memHostBegin(d->mem, g[i].va + 16u, 16u, MEM_W, &bad), old, new;
    if (!p) break;
    memcpy(&old, w + 4, sizeof old); memcpy(&new, to + 4, sizeof new);
    const int done = __atomic_compare_exchange_n(p, &old, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    memHostEnd(d->mem, g[i].va + 16u, 16u);
    if (done) { g_own.back_in_slot++; if (xnrecOn()) xnrecDescWriteBytes(g[i].va, to, sizeof to); }
    break;
  }
  gfxUnlock(d);
}

uint32_t gfxDeviceTouchLiveDescRows(void *device, uint32_t *out_slots_scanned, int *out_exact) {
  if (out_slots_scanned) *out_slots_scanned = 0;
  if (out_exact) *out_exact = 0;
  GfxDevice *d = (GfxDevice *)device;
  if (!d || !d->ra || !d->mem) return 0;
  const uint32_t nviews = d->cfg.view_rows;
  // Mark an active census on `d->ra` BEFORE releasing `gfxLock` so concurrent
  // emergency reclamation in `imageDescWords` cannot race this scan and drop a row mid-census.
  xn_ra_desc_census_begin(d->ra);
  typedef struct { uint64_t va, bytes; } HeapSpan;
  HeapSpan stack_heaps[64];
  HeapSpan *heaps = stack_heaps;
  uint32_t nh = 0, cap = 64u;
  int exact = 1;
  gfxLock(d);
  for (GfxDHeap *h = d->dheaps; h; h = h->dh_next) {
    if (h->desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || h->bytes < 32u) continue;
    if (nh == cap) {
      uint32_t ncap = cap * 2u;
      HeapSpan *nb = (heaps == stack_heaps) ? malloc((size_t)ncap * sizeof *nb) : realloc(heaps, (size_t)ncap * sizeof *nb);
      if (!nb) { exact = 0; break; }
      if (heaps == stack_heaps) memcpy(nb, stack_heaps, (size_t)nh * sizeof *nb);
      heaps = nb; cap = ncap;
    }
    heaps[nh].va = h->va;
    heaps[nh].bytes = h->bytes;
    nh++;
  }
  gfxUnlock(d);
  uint32_t live = 0, scanned = 0, ngone = 0;
  GoneSlot gone[GONE_AT_ONCE];
  const int rec = xnrecGameOn() && xnrecScanBegin(nviews);
  uint8_t *host_buf = NULL;
  for (uint32_t hi = 0; hi < nh; hi++) {
    uint64_t cur = heaps[hi].va, end = heaps[hi].va + heaps[hi].bytes;
    while (cur < end) {
      uint64_t page_va = cur & ~(uint64_t)(MEM_PAGE - 1u);
      uint64_t page_end = page_va + MEM_PAGE;
      uint64_t seg_end = page_end < end ? page_end : end;
      uint32_t off0 = (uint32_t)(cur - page_va);
      uint32_t off1 = (uint32_t)(seg_end - page_va);
      uint32_t seg_len = off1 - off0;
      uint32_t pg = memPageAt(d->mem, page_va);
      const uint8_t *base = (pg != MEM_NONE) ? (const uint8_t *)memPagePinRead(d->mem, pg, off0, seg_len) : NULL;
      if (base) {
        if ((off0 & 3u) == 0u) {
          for (uint32_t off = off0; off + 32u <= off1; off += 32u) {
            scanned++;
            const _Atomic uint32_t *aw = (const _Atomic uint32_t *)(base + off);
            uint32_t w0 = atomic_load_explicit(&aw[0], memory_order_relaxed);
            if (__builtin_expect(w0 == XN_DESC_IMAGE_W0, 0)) {
              // Match `g_view` (src/gpuc/compile/images.metal) exactly:
              // `w0 == XN_DESC_IMAGE_W0`, `w6 == ~w4`, `row = w4 & 0xffffffu` in `1..nviews`, `w5 != 0` (`w7` ignored).
              uint32_t w4 = atomic_load_explicit(&aw[4], memory_order_relaxed);
              uint32_t w5 = atomic_load_explicit(&aw[5], memory_order_relaxed);
              uint32_t w6 = atomic_load_explicit(&aw[6], memory_order_relaxed);
              uint32_t row = w4 & 0xffffffu;
              if (w6 == ~w4 && row != 0u && row < nviews && w5 != 0u) {
                xn_ra_touch_row(d->ra, row, w5);
                goneNamed(d, gone, &ngone, page_va + off, row, w5);
                if (rec) xnrecScanRow(row, w5);
                live++;
              }
            }
          }
        } else {
          for (uint32_t off = off0; off + 32u <= off1; off += 32u) {
            scanned++;
            uint32_t w[8];
            memcpy(w, base + off, sizeof w);
            uint32_t row = w[4] & 0xffffffu;
            if (__builtin_expect(w[0] == XN_DESC_IMAGE_W0, 0) &&
                w[6] == ~w[4] && row != 0u && row < nviews && w[5] != 0u) {
              xn_ra_touch_row(d->ra, row, w[5]);
              goneNamed(d, gone, &ngone, page_va + off, row, w[5]);
              if (rec) xnrecScanRow(row, w[5]);
              live++;
            }
          }
        }
        memPageUnpin(d->mem, pg);
      } else if (pg != MEM_NONE) {
        // Read a CPU-only descriptor heap on a host-only page through memHostRead.
        if (!host_buf) host_buf = malloc(MEM_PAGE);
        if (host_buf && gfxGuestRead(d, cur, host_buf, seg_len)) {
          for (uint32_t off = 0; off + 32u <= seg_len; off += 32u) {
            scanned++;
            const uint32_t *w = (const uint32_t *)(host_buf + off);
            uint32_t row = w[4] & 0xffffffu;
            if (__builtin_expect(w[0] == XN_DESC_IMAGE_W0, 0) &&
                w[6] == ~w[4] && row != 0u && row < nviews && w[5] != 0u) {
              xn_ra_touch_row(d->ra, row, w[5]);
              goneNamed(d, gone, &ngone, cur + off, row, w[5]);
              if (rec) xnrecScanRow(row, w[5]);
              live++;
            }
          }
        } else {
          exact = 0;
        }
      }
      cur = seg_end;
    }
  }
  free(host_buf);
  if (heaps != stack_heaps) free(heaps);
  xn_ra_desc_census_end(d->ra);
  if (ngone) putBack(d, gone, ngone);
  if (rec) xnrecScanEnd(exact && nh > 0);
  if (out_slots_scanned) *out_slots_scanned = scanned;
  if (out_exact) *out_exact = (exact && nh > 0) ? 1 : 0;
  return live;
}

uint32_t gfxDeviceReclaimStaleViewRows(void *device, uint64_t now_frame,
                                       uint32_t min_stale_frames, uint32_t min_missed_censuses,
                                       uint32_t max_drop, int allow_general,
                                       uint32_t *out_superseded, uint32_t *out_general) {
  if (out_superseded) *out_superseded = 0;
  if (out_general) *out_general = 0;
  GfxDevice *d = (GfxDevice *)device;
  if (!d || !d->ra || !max_drop) return 0;
  XnRaEffect fx[128];
  XnRaOut out = {0};
  uint32_t sup = 0, gen = 0;
  gfxLock(d);
  int32_t rc = xn_ra_reclaim_stale_rows(
      d->ra, now_frame, min_stale_frames, min_missed_censuses, max_drop,
      allow_general ? 1u : 0u, fx, 128u, &out, &sup, &gen);
  if (rc == XN_RA_OK && out.n_effects > 0) {
    applyRaRowEffects(d, &out);
  }
  xn_ra_out_free(&out);
  gfxUnlock(d);
  if (out_superseded) *out_superseded = sup;
  if (out_general) *out_general = gen;
  return sup + gen;
}

uint32_t gfxOwnRowReclaim(void *device, uint64_t now_frame, uint32_t keep) {
  GfxDevice *d = (GfxDevice *)device;
  if (!d || !d->ra || !d->own_rows) return 0;
  XnRaEffect fx[256];
  XnRaOut out = {0};
  uint32_t n = 0;
  gfxLock(d);   // held for all of them, and the game's binding threads want it: few at a time
  const uint32_t have = xn_ra_own_row_count(d->ra), most = have <= keep ? 0u : have - keep < GFX_OWN_ROWS_AT_ONCE ? have - keep : GFX_OWN_ROWS_AT_ONCE;
  if (most && xn_ra_reclaim_own_rows(d->ra, now_frame, 60u, 3u, most, fx, 256u, &out, &n) == XN_RA_OK && out.n_effects > 0) {
    for (uint32_t i = 0; i < out.n_effects; i++) {
      const uint32_t r = out.effects[i].u32_a, gen = out.effects[i].u32_b;
      if (out.effects[i].kind == XN_RA_FX_CLEAR_ROW && r < d->cfg.view_rows && d->own_of[r].gen == gen) __atomic_store_n(&d->own_of[r].taken, gen, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&d->own_taken, 1, __ATOMIC_RELAXED);
    applyRaRowEffects(d, &out);
  }
  xn_ra_out_free(&out);
  gfxUnlock(d);
  g_own.reclaimed += n;
  return n;
}
