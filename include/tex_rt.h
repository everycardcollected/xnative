// Read access to the layout of plane 0 that exports use (src/tex/tex_layout.c texAll).
#ifndef XNATIVE_TEX_RT_H
#define XNATIVE_TEX_RT_H
#include "tex.h"
#include "xn_rt.h"
// The layout of `plane` of `d` exactly as texTile / texJobs place it, with its swizzle equation row (eq 255: linear).
TexErr texRtPlane(const TexDesc *d, uint32_t plane, XnRtPlane *out, char why[96]);
#endif
