// Shader stores behind a conversion that nobody reported. Only with XNATIVE_MEMGATE=2. It counts and names, and
// changes nothing.
//
// The executor tells of each batch of conversions, and of the physical ranges that a dispatch may write through its bound
// buffers, when it encodes them. A clock goes on by one with each batch. Each 16 KiB part of each texture keeps the time of its last
// conversion, each page (each part where a range covers a page only partly, each 4 MiB where it covers them wholly) the time and the shader of its last store. No bytes
// are read. A part whose page has a store as new as its conversion or newer is a candidate; it is a case when the owner still takes
// the copy for up to date some 3D frames later, after all work queued by then was encoded, and it was not converted again.
// A case says MAY be old: the ranges are those of the bound views, not of the bytes stored.
// What it misses: stores whose ranges the executor does not know (`blind`, `draws`); a part that is converted again before it is looked
// at; and a part with several levels has one time, that of the last level converted.
#ifndef XN_TM_LATE_H
#define XN_TM_LATE_H
#include <stdint.h>
#include "gpu_abi.h"
#include "xn_tm.h"

typedef struct XnTmLate XnTmLate;
typedef struct {
  void *ctx;
  uint32_t (*page_at)(void *ctx, uint64_t va);   // XN_TM_NO_PAGE = none
  uint64_t (*queued)(void *ctx);                 // the queue position after everything queued so far
  uint64_t (*executed)(void *ctx);               // everything up to here has been encoded
  void (*about)(void *ctx, uint32_t id, uint64_t at, char *out, uint32_t cap);   // the texture with guest address `at`, for the log
} XnTmLateHost;

XnTmLate *xnTmLateCreate(XnTm *, const XnTmLateHost *);   // NULL = no memory
void xnTmLateDestroy(XnTmLate *);                         // nobody may call the others any more
void xnTmLateMade(XnTmLate *, uint32_t handle, uint32_t id, uint64_t va, uint64_t bytes);   // before its first conversion is queued
void xnTmLateEnded(XnTmLate *, uint32_t handle);
// The executor's thread, in the order of encoding.
void xnTmLateConverted(XnTmLate *, const GpuConvertJob *, uint32_t n);
void xnTmLateStore(XnTmLate *, const uint64_t (*phys)[2], uint32_t n, uint32_t flags, uint32_t shader);   // g_exec_store_note (xn_prof.h)
void xnTmLateFrame(XnTmLate *, uint64_t f3d);             // each present, any thread; it looks once for each 3D frame
int  xnTmLateLine(XnTmLate *, uint64_t f3d, char *out, uint32_t cap);   // the [TM_LATE] line, sums over the run; any thread
#endif
