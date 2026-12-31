// xn_stand_in.h: what a row shows while its texture has nothing to show: a 1x1 texture for each Metal type and each kind of format,
// zero in all channels. Filled by the GPU when they are made: that new Metal memory is zero is nowhere promised.
#ifndef XN_STAND_IN_H
#define XN_STAND_IN_H
#import <Metal/Metal.h>
enum { XN_STAND_IN_TYPES = 8, XN_STAND_IN_KINDS = 4 };   // MTLTextureType; float, uint, sint, depth
// nil where Metal has no such texture (multisample; depth in 1D and 3D), or on failure. Waits for the GPU once. NO: not all are filled.
BOOL xnStandInsMake(id<MTLDevice>, id<MTLTexture> __strong out[XN_STAND_IN_TYPES][XN_STAND_IN_KINDS]);
// How many stand-ins there must be.
uint32_t xnStandInsWanted(void);
#endif
