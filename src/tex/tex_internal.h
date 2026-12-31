// What the files of tex share; not for other layers.
#ifndef TEX_INTERNAL_H
#define TEX_INTERNAL_H
#include "tex.h"
typedef struct { uint8_t mode, d3, samples, e; uint32_t axis[3][12]; } TexEq;
enum { TEX_LINEAR = 255 };                          // TexPlane.eq of mode 0
typedef struct { uint64_t base, bytes; uint32_t pitch, tx, ty, w, h, d, row, in_tail; uint64_t tail_bytes; } TexLevel; // pitch in blocks; tx, ty: place in the tail; w h d in elements
typedef struct {                                    // one plane: a chain of levels per slab; a slab is an array slice, or `1 << bd` depths of a volume
  uint64_t at, slab, bytes;                         // of the layout; bytes of one chain; of all chains
  uint32_t eq, e, log2, bw, bh, bd, block, tail, levels, slabs; // log2s of: element, block, its elements each way. block: texels of an element
  TexLevel level[15];
} TexPlane;
typedef struct { TexPlane plane[2]; uint32_t planes, mode, d3, nmeta; uint64_t bytes, align, meta_at[2], meta_bytes[2]; } TexAll;
TexErr texAll(const TexDesc *, TexAll *, char why[96]);
// Formats. bytes 0: no layout known. family: what Metal can view as each other (0: plain colour)
typedef struct { uint8_t bytes, block, stencil, depth, family; } TexBits;
TexBits texBits(uint32_t title_format);
// Every conversion that touches bytes [lo, hi) of the layout. level, slice, param and the range are filled in; put it somewhere.
typedef void (*TexPut)(void *ctx, TexJob *);
void texJobs(const TexAll *, uint64_t va, uint64_t lo, uint64_t hi, int to_title, TexPut, void *ctx);
uint32_t texEndedEmit(Tex *t, uint64_t ticket, void (*emit)(void *ctx, const GpuConvertJob *jobs, uint32_t n), void *ctx);

#endif
