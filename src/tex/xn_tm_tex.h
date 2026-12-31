// What the texture memory owner (include/xn_tm.h) has to be told about a texture, and what its byte ranges
// mean for the executor: conversion jobs. Nothing here takes a lock or calls Metal.
//
// Only read-only textures: no render target, depth or storage flag, one sample. A stencil format has two planes: both in one
// Metal texture (DXGI 19 to 22), or the stencil in a second one (118 to 120, TexFormat.metal_stencil).
#ifndef XN_TM_TEX_H
#define XN_TM_TEX_H
#include "tex.h"
#include "xn_tm.h"

// The key of xnTmAdd and xnTmFind. Every field of the desc that reaches the layout or the Metal format, packed, not hashed:
// two descs have the same key only when all of them are equal. Returns 0 for a texture the owner does not take.
// The flags are not in it: without the three flags above none of them changes the layout or the format.
int xnTmTexKey(const TexDesc *, uint64_t key[4]);

// The layout of one texture, computed once. It never changes, so any thread may read it. NULL = refused (why) or no memory.
typedef struct XnTmTex XnTmTex;
XnTmTex *xnTmTexMake(const TexDesc *, char why[96]);
void     xnTmTexFree(XnTmTex *);
uint64_t xnTmTexBytes(const XnTmTex *);
uint32_t xnTmTexFormat(const XnTmTex *); // the desc's DXGI format, below 256 (XnTmCheck.format)

// The four lists below return how many entries there are and write the first `cap` of them.

// Which bytes hold which mip, for xnTmAdd: every slice, both planes. The mip tail is listed once for each mip in it.
// Whole blocks of the tiling without a texel are left out.
uint32_t xnTmTexMips(const XnTmTex *, XnTmMip *out, uint32_t cap);

// The conversions guest -> copy of the bytes [r->lo, r->hi), into r->handle (plane 0, or the only one) and `stencil`
// (plane 1; 0 = `handle` has both). They write the texels that lie in the range and no others.
uint32_t xnTmTexJobs(const XnTmTex *, const XnTmRange *r, uint32_t stencil, GpuConvertJob *out, uint32_t cap);

// The conversions copy -> guest of the guest addresses [lo_va, hi_va), for XnTmCheck.jobs: what the old engine's
// xn_coh_h_jobs returns. The texture starts at `va`; what lies outside it is left out. Like there, src_kind is 0: xn_h.c sets
// it. A job stored as it is would write to guest memory.
// They write the bytes in the range that hold a texel of `handle`. Not among them is a stencil with a Metal texture of its
// own: this call cannot name that one, so parts with nothing else in them have no job and are not compared.
uint32_t xnTmTexBackJobs(const XnTmTex *, uint64_t va, uint32_t handle, uint64_t lo_va, uint64_t hi_va, GpuConvertJob *out,
                         uint32_t max);

// A box of one level, as a copy command writes it. x y w h in elements (blocks of a block format); z d: depths of a volume,
// else the array slice and 1. What lies outside the level is left out.
typedef struct { uint32_t plane, level, x, y, z, w, h, d; } XnTmBox;
// The conversions copy -> guest that write the bytes of the box and no others: one for each slice or depth.
// Returns how many entries `out` needs, which can be more than there are jobs; above max nothing in `out` is of use. *n: the jobs.
uint32_t xnTmTexBoxJobs(const XnTmTex *, uint64_t va, uint32_t handle, const XnTmBox *, GpuConvertJob *out, uint32_t max, uint32_t *n);
// The bytes of the texture that the box has in its i-th row of tiling blocks, at depth or slice z: [*lo, *hi), which can hold
// bytes of others as well (a tail block holds every level of the tail). 0 = no such row.
int xnTmTexBoxRow(const XnTmTex *, const XnTmBox *, uint32_t z, uint32_t i, uint64_t *lo, uint64_t *hi);
#endif
