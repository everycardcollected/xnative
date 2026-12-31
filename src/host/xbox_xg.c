// xg_xs.dll over tex.h: console XGCreateTextureComputer / XGSuggestSwizzleMode for a real D3D12_RESOURCE_DESC (56B) and the full
// XGTextureAddressComputer vtable (slots 0..9); also the synthetic TexDesc (40B) of the unit tests.
#include "host_int.h"
#include "tex.h"
#include "../tex/tex_internal.h"
#include "xg_suggest.h"
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(TexDesc) == 40, "ten dwords");
enum { SLOTS = 16, XG_LAYOUT_BYTES = 0x1b40, XG_PLANE_BASE = 0x18, XG_PLANE_BYTES = 0x6c8, XG_MIP_OFF = 0x38, XG_MIP_BYTES = 0x70 };

typedef struct {
  uint32_t dimension, pad0;
  uint64_t alignment, width;
  uint32_t height;
  uint16_t depth_or_array, mip_levels;
  uint32_t format, sample_count, sample_quality, layout, flags;
} XgD3dDesc;
_Static_assert(sizeof(XgD3dDesc) == 56, "D3D12_RESOURCE_DESC ABI");

typedef struct {
  uint64_t vtable;
  uint32_t refs, is_d3d;
  TexDesc d;
  TexLayout l;
} Computer;

// The D3D12 desc is read once; *raw (optional) gets it as read, for XGSuggestSwizzleMode.
static int parseDesc(HostCall *c, uint64_t va, TexDesc *out, int *is_d3d, XgD3dDesc *raw) {
  uint32_t w[14] = {0};
  if (!gread(c, va, w, 40)) return 0;
  // Detect real D3D12_RESOURCE_DESC (56 bytes): Dimension in 2..4, Width > 0 at +16 (hi=0),
  // and either DepthOrArray/MipLevels packed at w[7] > 8 or w[1] outside valid TexDesc.dimension (1..3).
  if (w[0] >= 2u && w[0] <= 4u && w[4] > 0u && w[5] == 0u &&
      (w[7] > 8u || w[1] == 0u || w[1] > 3u) && gread(c, va + 40, w + 10, 16)) {
    XgD3dDesc g;
    memcpy(&g, w, sizeof g);
    uint32_t dim = g.dimension - 1u; // 2->1D(1), 3->2D(2), 4->3D(3)
    uint32_t mips = g.mip_levels;
    if (!mips) {
      uint32_t big = (uint32_t)g.width > g.height ? (uint32_t)g.width : g.height;
      if (dim == 3u && g.depth_or_array > big) big = g.depth_or_array;
      mips = 1;
      while (big >> mips) mips++;
    }
    uint32_t mode = (g.layout >= 0x100u && g.layout <= 0x11fu) ? (g.layout & 0x1fu)
                  : (g.layout == 1u) ? 0u
                  : (g.sample_count > 1u) ? TEX_MODE_NONE
                  : xgSuggestMode(g.dimension, g.width, g.height, g.format, g.flags);
    if (raw) *raw = g;
    *out = (TexDesc){
      .format    = g.format,
      .dimension = dim,
      .width     = (uint32_t)g.width,
      .height    = dim == 1u ? 1u : g.height,
      .depth     = dim == 3u ? (g.depth_or_array ? g.depth_or_array : 1u) : 1u,
      .levels    = mips,
      .slices    = dim == 3u ? 1u : (g.depth_or_array ? g.depth_or_array : 1u),
      .samples   = g.sample_count ? g.sample_count : 1u,
      .mode      = mode,
      .flags     = g.flags,
    };
    *is_d3d = 1;
    return 1;
  }
  memcpy(out, w, sizeof *out);
  *is_d3d = 0;
  return 1;
}

static uint32_t count(HostCall *c, int by) {
  uint64_t at = hostArg(c, 0) + offsetof(Computer, refs);
  pthread_mutex_lock(&c->rt->mu);
  uint32_t n = g32(c, at) + (uint32_t)by;
  p32(c, at, n);
  pthread_mutex_unlock(&c->rt->mu);
  return n;
}
static void addref(HostCall *c) { ret32(c, count(c, 1)); }
static void release(HostCall *c) { uint32_t n = count(c, -1); if (ok(c) && !n) hostFree(c->rt, hostArg(c, 0)); ret32(c, n); }

static void query(HostCall *c) {
  uint8_t id[16];
  static const uint8_t unknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
  if (!gread(c, hostArg(c, 1), id, 16)) return;
  if (memcmp(id, unknown, 16)) { p64(c, hostArg(c, 2), 0); ret32(c, 0x80004002u); return; }
  count(c, 1); p64(c, hostArg(c, 2), hostArg(c, 0)); ret32(c, 0);
}

static int readComp(HostCall *c, Computer *k) {
  return gread(c, hostArg(c, 0), k, sizeof *k) ? 1 : 0;
}

static uint32_t xgTailSwizzle(uint32_t mode) {
  switch (mode) {
    case 2: case 6: case 10: case 18: case 22: case 26: return 2u; // SW_256B_D
    case 23: case 27: return 3u;
    case 24: return 24u;
    default: return 1u; // SW_256B_S
  }
}

static int xgHasHtile(const TexAll *a, const TexDesc *d) {
  return (a->nmeta > 0 && a->meta_at[0] == 0 && a->mode == 24u && (d->flags & 2u)) ? 1 : 0;
}

static int xgDataPlane(const TexAll *a, const TexDesc *d, uint32_t xg_plane) {
  uint32_t ht = (uint32_t)xgHasHtile(a, d);
  if (xg_plane < ht) return -1;
  uint32_t dp = xg_plane - ht;
  return (dp < a->planes) ? (int)dp : -1;
}

static void getLayout(HostCall *c) { // (this, XG_RESOURCE_LAYOUT *out) -> HRESULT
  Computer k;
  uint64_t out_va = hostArg(c, 1);
  if (!readComp(c, &k)) return;
  if (!out_va) { ret32(c, 0x80070057u); return; }
  TexAll a;
  if (texAll(&k.d, &a, NULL) != TEX_OK) { ret32(c, 0x80070057u); return; }
  uint8_t *buf = calloc(1, XG_LAYOUT_BYTES);
  if (!buf) { ret32(c, 0x8007000eu); return; }

  uint32_t mips = k.d.levels ? k.d.levels : 1u;
  uint32_t slices = k.d.slices ? k.d.slices : 1u;
  uint32_t samples = k.d.samples ? k.d.samples : 1u;
  uint32_t total_planes = a.planes + a.nmeta;
  if (total_planes > 4u) total_planes = 4u;
  uint32_t dim_d3d = k.d.dimension + 1u; // 1->2(1D), 2->3(2D), 3->4(3D)
  int has_htile = xgHasHtile(&a, &k.d);

  // LayoutOut header (0x00..0x18), plane[4] at 0x18 (each 0x6c8), dimension at 0x1b38
  memcpy(buf + 0x00, &a.bytes, 8);
  memcpy(buf + 0x08, &a.align, 8);
  memcpy(buf + 0x10, &mips, 4);
  memcpy(buf + 0x14, &total_planes, 4);
  memcpy(buf + 0x1b38, &dim_d3d, 4);

  // Metadata planes: HTILE at index 0; DCC/CMASK/FMASK after data planes
  for (uint32_t mi = 0; mi < a.nmeta; mi++) {
    uint32_t idx = has_htile ? 0u : (a.planes + mi);
    if (idx >= 4u) continue;
    uint8_t *pb = buf + XG_PLANE_BASE + (size_t)idx * XG_PLANE_BYTES;
    uint32_t usage, elem_b, swiz, msamp = 0;
    uint64_t malign;
    int is_dcc = 0;
    if (has_htile) {
      usage = 4u; elem_b = 4u; malign = 65536ull; swiz = 24u;
    } else if (k.d.flags & 0x400000u) {
      usage = 9u; elem_b = 1u; malign = 65536ull; swiz = 27u; is_dcc = 1; msamp = samples;
    } else if (mi == 0) {
      usage = 2u; elem_b = 1u; malign = 8192ull; swiz = 0u;
    } else {
      usage = 3u; elem_b = (samples == 2u) ? 1u : (samples == 4u) ? 2u : 4u;
      malign = 65536ull; swiz = 27u;
    }
    uint64_t msz = a.meta_bytes[mi];
    uint64_t mslice = msz / slices;
    uint64_t moff = a.meta_at[mi];
    uint64_t m0sz = is_dcc ? mslice : msz;
    uint32_t malign32 = (uint32_t)malign;
    memcpy(pb + 0x00, &usage, 4);
    memcpy(pb + 0x08, &msz, 8);
    memcpy(pb + 0x10, &mslice, 8);
    memcpy(pb + 0x18, &moff, 8);
    memcpy(pb + 0x20, &malign, 8);
    memcpy(pb + 0x28, &elem_b, 4);
    uint8_t *m0 = pb + XG_MIP_OFF;
    memcpy(m0 + 0x00, &m0sz, 8);
    memcpy(m0 + 0x20, &malign32, 4);
    memcpy(m0 + 0x44, &msamp, 4);
    memcpy(m0 + 0x48, &swiz, 4);
  }

  // Data planes (color/depth and optional stencil)
  int is_depth_usage = (k.d.flags & 2u) && (a.planes > 1u || mips == 1u);
  int is3d = (k.d.dimension == 3u);
  for (uint32_t dp = 0; dp < a.planes; dp++) {
    uint32_t idx = dp + (uint32_t)has_htile;
    if (idx >= 4u) continue;
    const TexPlane *pl = &a.plane[dp];
    uint8_t *pb = buf + XG_PLANE_BASE + (size_t)idx * XG_PLANE_BYTES;
    uint32_t usage = (dp == 1u) ? 8u : (is_depth_usage ? 7u : 1u);
    uint64_t palign = 1ull << pl->log2;
    uint32_t bpe = 1u << pl->e;
    uint32_t std_mips = pl->tail;
    uint32_t tail_mips = (mips > std_mips) ? (mips - std_mips) : 0u;
    memcpy(pb + 0x00, &usage, 4);
    memcpy(pb + 0x08, &pl->bytes, 8);
    memcpy(pb + 0x10, &pl->slab, 8);
    memcpy(pb + 0x18, &pl->at, 8);
    memcpy(pb + 0x20, &palign, 8);
    memcpy(pb + 0x28, &bpe, 4);
    memcpy(pb + 0x2c, &std_mips, 4);
    memcpy(pb + 0x30, &tail_mips, 4);

    uint32_t slice_d = 1u << pl->bd;
    uint32_t thick = (pl->bd > 0) ? 1u : 0u;
    for (uint32_t m = 0; m < mips && m < 15u; m++) {
      const TexLevel *lv = &pl->level[m];
      uint8_t *row = pb + XG_MIP_OFF + (size_t)m * XG_MIP_BYTES;
      uint32_t in_tail = (m >= pl->tail) ? 1u : 0u;
      uint32_t pitch_el = in_tail ? (lv->row >> pl->e) : (lv->pitch << pl->bw);
      uint32_t pitch_b = pitch_el << pl->e;
      uint32_t pitch_tx = pitch_el * pl->block;
      uint32_t rows_el = in_tail ? (lv->row ? (uint32_t)(lv->tail_bytes / lv->row) : 1u)
                                 : (((lv->h + (1u << pl->bh) - 1u) >> pl->bh) << pl->bh);
      uint32_t d_pad = is3d ? (((lv->d + slice_d - 1u) >> pl->bd) << pl->bd) : slices;
      uint32_t d_or_a = is3d ? lv->d : slices;
      uint32_t tex_w = k.d.width >> m;  if (!tex_w) tex_w = 1u;
      uint32_t tex_h = k.d.height >> m; if (!tex_h) tex_h = 1u;
      uint64_t slice_b = 0, mip_sz = 0, mip_off = 0;
      uint32_t malign32 = 0, mswiz = 0, tail_pos = 0;
      uint64_t dmul = is3d ? (uint64_t)d_pad : 1ull;
      if (!in_tail) {
        mip_off = lv->base;
        slice_b = (uint64_t)pitch_el * (uint64_t)rows_el * (uint64_t)bpe * (uint64_t)samples;
        mip_sz = is3d ? (lv->bytes * ((uint64_t)(lv->d + slice_d - 1u) >> pl->bd)) : slice_b;
        malign32 = (uint32_t)palign;
        mswiz = a.mode;
      } else {
        malign32 = 256u;
        mswiz = xgTailSwizzle(a.mode);
        if (thick) {
          slice_b = palign >> pl->bd;
          tail_pos = lv->tx | (lv->ty << 11);
          mip_sz = slice_b * dmul;
        } else {
          mip_off = lv->in_tail;
          slice_b = lv->tail_bytes;
          mip_sz = slice_b * (is3d ? (uint64_t)lv->d : 1ull);
        }
      }
      memcpy(row + 0x00, &mip_sz, 8);        // size
      memcpy(row + 0x08, &mip_off, 8);       // offset
      memcpy(row + 0x10, &slice_b, 8);       // slice_size
      memcpy(row + 0x18, &pitch_tx, 4);      // pitch_texels
      memcpy(row + 0x1c, &pitch_b, 4);       // pitch_bytes
      memcpy(row + 0x20, &malign32, 4);      // alignment
      memcpy(row + 0x24, &pitch_el, 4);      // padded[0]
      memcpy(row + 0x28, &rows_el, 4);       // padded[1]
      memcpy(row + 0x2c, &d_pad, 4);         // padded[2]
      memcpy(row + 0x30, &lv->w, 4);         // elements[0]
      memcpy(row + 0x34, &lv->h, 4);         // elements[1]
      memcpy(row + 0x38, &tex_w, 4);         // texels[0]
      memcpy(row + 0x3c, &tex_h, 4);         // texels[1]
      memcpy(row + 0x40, &d_or_a, 4);        // depth_or_array
      memcpy(row + 0x44, &samples, 4);       // samples
      memcpy(row + 0x48, &mswiz, 4);         // swizzle
      memcpy(row + 0x60, &slice_d, 4);       // slice_depth
      memcpy(row + 0x64, &in_tail, 4);       // in_tail
      memcpy(row + 0x68, &tail_pos, 4);      // tail_position
    }
  }
  gwrite(c, out_va, buf, XG_LAYOUT_BYTES);
  free(buf);
  ret32(c, 0);
}

static void getSize(HostCall *c) {
  Computer k;
  if (!readComp(c, &k)) return;
  ret(c, k.l.bytes);
}

static void getAlign(HostCall *c) {
  Computer k;
  if (!readComp(c, &k)) return;
  ret(c, k.l.align);
}

static void getMipOffset(HostCall *c) { // (this, plane, mip) -> UINT64
  Computer k;
  if (!readComp(c, &k)) return;
  TexAll a;
  if (texAll(&k.d, &a, NULL) != TEX_OK) { ret(c, 0); return; }
  int dp = xgDataPlane(&a, &k.d, argU(c, 1));
  if (dp < 0) { ret(c, 0); return; }
  TexSub sub = {0};
  if (texSub(&k.d, &k.l, (uint32_t)dp, argU(c, 2), &sub) != TEX_OK) { ret(c, 0); return; }
  ret(c, sub.offset);
}

static void getTexel(HostCall *c) { // (this, plane, mip, x, y, z, sample, *outBitShift) -> UINT64
  Computer k;
  if (!readComp(c, &k)) return;
  uint64_t shift_va = hostArg(c, 7);
  if (shift_va) p32(c, shift_va, 0);
  TexAll a;
  if (texAll(&k.d, &a, NULL) != TEX_OK) { ret(c, 0); return; }
  int dp = xgDataPlane(&a, &k.d, argU(c, 1));
  if (dp < 0) { ret(c, 0); return; }
  uint32_t mip = argU(c, 2), x = (uint32_t)hostArg(c, 3), y = argU(c, 4), z = argU(c, 5);
  uint32_t sub = (k.d.dimension == 3u) ? mip : (z * (k.d.levels ? k.d.levels : 1u) + mip);
  uint32_t tz = (k.d.dimension == 3u) ? z : 0u;
  uint64_t off = texTexel(&k.d, &k.l, (uint32_t)dp, sub, x, y, tz);
  if (off == UINT64_MAX) { ret(c, 0); return; }
  // XG GetTexelElementOffsetBytes returns offset relative to the selected data plane
  ret(c, off >= a.plane[dp].at ? (off - a.plane[dp].at) : 0);
}

// One subresource between a linear buffer and the tiled resource.
typedef struct { Computer k; TexSub si; uint32_t plane, sub, row_pitch; size_t lin_bytes; bool span; } Copy;

// The checks both directions share. false: E_INVALIDARG.
static bool copyPrepare(Copy *y, uint32_t xg_plane, uint32_t sub, uint32_t row_pitch, uint32_t slice_pitch) {
  TexAll a;
  if (texAll(&y->k.d, &a, NULL) != TEX_OK) return false;
  int dp = xgDataPlane(&a, &y->k.d, xg_plane);
  if (dp < 0) return false;
  y->plane = (uint32_t)dp;
  y->sub = sub;
  if (texSub(&y->k.d, &y->k.l, y->plane, sub, &y->si) != TEX_OK) return false;
  TexFormat tf = {0};
  char why[96] = "";
  if (texFormat(y->k.d.format, &tf, why) != TEX_OK) return false;
  uint32_t bh = tf.block_h ? tf.block_h : 1u;
  uint32_t rows = (y->si.height + bh - 1u) / bh;
  y->row_pitch = row_pitch ? row_pitch : y->si.row_pitch;
  y->lin_bytes = (size_t)y->row_pitch * rows * (y->si.depth ? y->si.depth : 1u);
  if (slice_pitch && y->si.depth > 1u && (size_t)slice_pitch * y->si.depth > y->lin_bytes)
    y->lin_bytes = (size_t)slice_pitch * y->si.depth;
  y->span = y->si.span_bytes && y->si.span_offset + y->si.span_bytes <= y->k.l.bytes;
  return y->lin_bytes && y->lin_bytes <= (256u << 20) && y->k.l.bytes <= (256u << 20);
}

static void copyInto(HostCall *c) { // (this, dstRes, plane, sub, srcLinear, srcRowPitch, srcSlicePitch) -> HRESULT
  Copy y = {0};
  if (!readComp(c, &y.k)) return;
  uint64_t dst_va = hostArg(c, 1);
  uint32_t xg_plane = argU(c, 2), sub = argU(c, 3);
  uint64_t src_va = hostArg(c, 4);
  uint32_t row_pitch = argU(c, 5), slice_pitch = argU(c, 6);
  if (!dst_va || !src_va || !copyPrepare(&y, xg_plane, sub, row_pitch, slice_pitch)) { ret32(c, 0x80070057u); return; }

  uint8_t *lin = malloc(y.lin_bytes);
  uint8_t *res = calloc(1, (size_t)y.k.l.bytes);
  if (!lin || !res) { free(lin); free(res); ret32(c, 0x8007000eu); return; }
  if (!gread(c, src_va, lin, y.lin_bytes) ||
      (y.span && !gread(c, dst_va + y.si.span_offset, res + y.si.span_offset, y.si.span_bytes))) { free(lin); free(res); return; }
  TexErr te = texTile(&y.k.d, &y.k.l, y.plane, y.sub, lin, y.row_pitch, res);
  if (te == TEX_OK && y.span) gwrite(c, dst_va + y.si.span_offset, res + y.si.span_offset, y.si.span_bytes);
  free(lin);
  free(res);
  ret32(c, te == TEX_OK ? 0u : 0x80070057u);
}

static void copyFrom(HostCall *c) { // (this, dstLinear, plane, sub, sample, srcTiled, rowPitch, slicePitch) -> HRESULT
  Copy y = {0};
  if (!readComp(c, &y.k)) return;
  uint64_t dst_va = hostArg(c, 1);
  uint32_t xg_plane = argU(c, 2), sub = argU(c, 3);
  uint64_t src_va = hostArg(c, 5);
  uint32_t row_pitch = argU(c, 6), slice_pitch = argU(c, 7);
  if (!dst_va || !src_va || !copyPrepare(&y, xg_plane, sub, row_pitch, slice_pitch)) { ret32(c, 0x80070057u); return; }

  uint8_t *lin = calloc(1, y.lin_bytes);
  uint8_t *res = calloc(1, (size_t)y.k.l.bytes);
  if (!lin || !res) { free(lin); free(res); ret32(c, 0x8007000eu); return; }
  if (y.span && !gread(c, src_va + y.si.span_offset, res + y.si.span_offset, y.si.span_bytes)) { free(lin); free(res); return; }
  TexErr te = texUntile(&y.k.d, &y.k.l, y.plane, y.sub, res, lin, y.row_pitch);
  if (te == TEX_OK) gwrite(c, dst_va, lin, y.lin_bytes);
  free(lin);
  free(res);
  ret32(c, te == TEX_OK ? 0u : 0x80070057u);
}

static void getResourceTiling(HostCall *c) {
  // Slot 10: GetResourceTiling(this, *pNumTilesForEntireResource, *pPackedMipDesc,
  //   *pStandardTileShapeForNonPackedMips, *pNumSubresourceTilings, FirstSubresourceTilingToGet,
  //   *pSubresourceTilingsForNonPackedMips)
  Computer k;
  if (!gread(c, hostArg(c, 0), &k, sizeof k)) return;
  TexAll a;
  if (texAll(&k.d, &a, NULL) != TEX_OK) { ret32(c, 0x80004005u); return; }
  const TexPlane *pl = &a.plane[0];
  if ((1ull << pl->log2) != 65536ull) { ret32(c, 0x80004005u); return; } // E_FAIL for non-64KB modes
  if (pl->bd > 0) { ret32(c, 0x80004001u); return; } // E_NOTIMPL for thick 3D

  uint64_t p_total  = hostArg(c, 1);
  uint64_t p_packed = hostArg(c, 2);
  uint64_t p_shape  = hostArg(c, 3);
  uint64_t p_nsub   = hostArg(c, 4);
  uint32_t first    = (uint32_t)hostArg(c, 5);
  uint64_t p_subs   = hostArg(c, 6);

  uint32_t mips = k.d.levels ? k.d.levels : 1u;
  uint32_t std_mips = pl->tail;
  uint32_t has_tail = (std_mips < mips) ? 1u : 0u;
  uint32_t tail_tiles = 0u;
  if (std_mips == 0u) tail_tiles = (uint32_t)(pl->slab / 65536ull);
  else if (has_tail)  tail_tiles = (uint32_t)(pl->level[std_mips - 1u].base / 65536ull);

  if (p_total) p32(c, p_total, (uint32_t)(pl->bytes / 65536ull));
  if (p_packed) {
    struct { uint8_t nstd, npack, pad[2]; uint32_t ntiles, start; } pk = {
      (uint8_t)std_mips, (uint8_t)(mips - std_mips), {0, 0}, tail_tiles, 0u
    };
    gwrite(c, p_packed, &pk, sizeof pk);
  }
  if (p_shape) {
    uint32_t sh[3] = { (1u << pl->bw) * pl->block, (1u << pl->bh) * pl->block, 1u << pl->bd };
    gwrite(c, p_shape, sh, sizeof sh);
  }
  if (p_nsub) {
    uint32_t cap = 0;
    if (gread(c, p_nsub, &cap, 4)) {
      uint32_t slices = k.d.slices ? k.d.slices : 1u;
      if (has_tail && slices > 2u) slices = 2u;
      uint32_t total_std = std_mips * slices;
      uint32_t avail = (first < total_std) ? (total_std - first) : 0u;
      uint32_t wanted = cap < avail ? cap : avail;
      typedef struct { uint32_t w; uint16_t h, d; uint32_t start; } SubTiling;
      if (p_subs && wanted && std_mips) {
        SubTiling *out = calloc(wanted, sizeof *out);
        if (out) {
          for (uint32_t i = 0; i < wanted; i++) {
            uint32_t slice = (first + i) / std_mips;
            uint32_t mip   = (first + i) % std_mips;
            if (!(has_tail && slice > 0u)) {
              const TexLevel *lv = &pl->level[mip];
              uint32_t ht = (lv->h + (1u << pl->bh) - 1u) >> pl->bh;
              out[i] = (SubTiling){ lv->pitch, (uint16_t)ht, 1u,
                                    (uint32_t)(((uint64_t)slice * pl->slab + lv->base) / 65536ull) };
            }
          }
          gwrite(c, p_subs, out, (size_t)wanted * sizeof *out);
          free(out);
        }
      }
      p32(c, p_nsub, wanted);
    }
  }
  ret32(c, 0);
}

static void slot(HostCall *c) { hostTrap(c, "unimplemented XGTextureComputer vtable slot"); }

static void create(HostCall *c) { // (const D3D12_RESOURCE_DESC *, Computer **) -> HRESULT
  Computer k = {0};
  char why[96] = "";
  uint64_t out = hostArg(c, 1);
  if (!parseDesc(c, hostArg(c, 0), &k.d, (int *)&k.is_d3d, NULL)) return;
  p64(c, out, 0);
  if (k.is_d3d && k.d.mode == 0u && texBits(k.d.format).block > 1u) { // XG: E_INVALIDARG for every BC format in SW_LINEAR
    fprintf(stderr, "host_rt: XGCreateTextureComputer: block-compressed format %u in SW_LINEAR\n", k.d.format);
    ret32(c, 0x80070057u);
    return;
  }
  TexErr e = texLayout(&k.d, &k.l, why);
  if (e) {
    fprintf(stderr, "host_rt: XGCreateTextureComputer: %s\n", why);
    ret32(c, 0x80070057u);
    return;
  }
  uint64_t t[SLOTS];
  if (k.is_d3d) {
    static const char *const names[11] = {
      "XGTextureComputer::AddRef",
      "XGTextureComputer::Release",
      "XGTextureComputer::GetResourceLayout",
      "XGTextureComputer::GetResourceSizeBytes",
      "XGTextureComputer::GetResourceBaseAlignmentBytes",
      "XGTextureComputer::GetMipLevelOffsetBytes",
      "XGTextureComputer::GetTexelElementOffsetBytes",
      "XGTextureComputer::slot7",
      "XGTextureComputer::CopyIntoSubresource",
      "XGTextureComputer::CopyFromSubresource",
      "XGTextureComputer::GetResourceTiling",
    };
    for (int i = 0; i < SLOTS; i++) {
      char n[48];
      snprintf(n, sizeof n, "XGTextureComputer::slot%d", i);
      t[i] = hostThunk(c->rt, "xg_xs.dll", i < 11 ? names[i] : n);
    }
  } else {
    static const char *const named[3] = {"XGTextureComputer::QueryInterface", "XGTextureComputer::AddRef", "XGTextureComputer::Release"};
    for (int i = 0; i < SLOTS; i++) {
      char n[48];
      snprintf(n, sizeof n, "XGTextureComputer::slot%d", i);
      t[i] = hostThunk(c->rt, "xg_xs.dll", i < 3 ? named[i] : n);
    }
  }
  k.refs = 1;
  uint64_t v = hostMalloc(c->rt, sizeof k + SLOTS * 8);
  if (!v) { ret32(c, 0x8007000eu); return; }
  k.vtable = v + sizeof k;
  gwrite(c, v, &k, sizeof k);
  gwrite(c, k.vtable, t, SLOTS * 8);
  p64(c, out, v);
  ret32(c, 0);
}

static void suggest(HostCall *c) {
  // Console: HRESULT XGSuggestSwizzleMode(const D3D12_RESOURCE_DESC *, UINT flags, UINT *outLayout). Unit tests: (const TexDesc *, uint32_t *mode)
  TexDesc d; TexLayout l; char why[96] = "";
  int is_d3d = 0;
  XgD3dDesc g; // the desc as parseDesc read it: title memory is read once
  if (!parseDesc(c, hostArg(c, 0), &d, &is_d3d, &g)) return;
  if (is_d3d) {
    uint32_t sm = xgSuggestMode(g.dimension, g.width, g.height, g.format, g.flags);
    uint64_t out_va = hostArg(c, 2) ? hostArg(c, 2) : hostArg(c, 1);
    if (out_va) p32(c, out_va, 0x100u | sm);
    ret32(c, 0);
    return;
  }
  if (texLayout(&d, &l, why)) { ret32(c, 0x80070057u); return; }
  if (hostArg(c, 1)) p32(c, hostArg(c, 1), l.mode);
  ret32(c, 0);
}

#define X(n, f) {"xg_xs.dll", n, f, HOST_F_ASSUMED_ABI, "M3.5 graphics: confirm the prototype"}
#define M(n, f) {"xg_xs.dll", n, f, HOST_F_ASSUMED_ABI | HOST_F_HOOK, NULL}
#define S(n) {"xg_xs.dll", "XGTextureComputer::slot" #n, slot, HOST_F_ASSUMED_ABI | HOST_F_HOOK, NULL}
const HostDef host_xg_defs[] = {
  X("XGCreateTextureComputer", create),
  X("XGSuggestSwizzleMode", suggest),
  M("XGTextureComputer::QueryInterface", query),
  M("XGTextureComputer::AddRef", addref),
  M("XGTextureComputer::Release", release),
  M("XGTextureComputer::GetResourceLayout", getLayout),
  M("XGTextureComputer::GetResourceSizeBytes", getSize),
  M("XGTextureComputer::GetResourceBaseAlignmentBytes", getAlign),
  M("XGTextureComputer::GetMipLevelOffsetBytes", getMipOffset),
  M("XGTextureComputer::GetTexelElementOffsetBytes", getTexel),
  M("XGTextureComputer::CopyIntoSubresource", copyInto),
  M("XGTextureComputer::CopyFromSubresource", copyFrom),
  M("XGTextureComputer::GetResourceTiling", getResourceTiling),
  S(3), S(4), S(5), S(6), S(7), S(8), S(9), S(10), S(11), S(12), S(13), S(14), S(15),
  {0}
};
